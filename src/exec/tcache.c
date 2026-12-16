/*
 * tcache.c - Translation cache (uam/exec.h).
 */
#include <stdlib.h>

#include "uam/exec.h"

#include "spin.h"
#include "uam/hot.h"

#define TC_INITIAL_BUCKETS 4096u
#define TC_MAX_BLOCKS      (1u << 18)   /* flush everything beyond this */
#define TC_RECENT          4096u        /* direct-mapped cache in front of the buckets */
#define TC_CODE_BITS       12u          /* the code-page filter's counters */
#define TC_PER_PC          8u           /* entries one pc keeps (address spaces, keys) */

struct uam_tc_entry {
    uint64_t             pc;
    uam_block           *blk;
    unsigned             priv;       /* privilege level the block was translated at */
    uint64_t             code_key;   /* the ISA's code key it was translated under (cpu.h) */
    bool                 mapped;     /* fetched through a non-fixed translation */
    bool                 remappable; /* may be revalidated through tc->page_of */
    uint32_t             xlate_gen;  /* cpu->xlate_gen at translation (if mapped) */
    uint32_t             checked;    /* bus->code_gen when its pages were last found valid */
    int8_t               spin;       /* spin.h: 0 undecided, 1 spin-loop candidate, -1 not */
    /* A kept hart's (uam_cpu_keep_holds): the scopes its pages were last found through
     * (ksc[0] 0: not found so, or not all through kept scopes), and the stamp then */
    uint8_t              ksc[2];
    struct uam_tc_entry *next;
    uint64_t             kstamp;
};

static uint32_t recent_slot(uint64_t pc) { return (uint32_t)(pc >> 1) & (TC_RECENT - 1); }

static uint32_t hash_pc(uint64_t pc, uint32_t n)
{
    uint64_t h = (pc >> 1) * UINT64_C(0x9E3779B97F4A7C15);
    return (uint32_t)(h >> 32) & (n - 1);
}

uam_status uam_tcache_init(uam_tcache *tc, uam_bus *bus)
{
    tc->n_buckets = TC_INITIAL_BUCKETS;
    tc->kept_any = false;
    tc->n_blocks = 0;
    tc->bus = bus;
    tc->retired = NULL;
    tc->cpu = NULL;
    tc->dropped = 0;
    tc->code_shifts = 0;
    tc->n_unbounded = 0;
    tc->remaps_held = tc->remaps_failed = tc->dropped_key = tc->dropped_code = 0;
    tc->replaced = tc->flushes = tc->flushes_full = tc->max_blocks = 0;
    tc->buckets = calloc(tc->n_buckets, sizeof(*tc->buckets));
    tc->recent = calloc(TC_RECENT, sizeof(*tc->recent));
    tc->code_count = calloc(1u << TC_CODE_BITS, sizeof(*tc->code_count));
    return tc->buckets && tc->recent && tc->code_count ? UAM_OK : UAM_ERR_NOMEM;
}

/* ---- the code-page filter ---- */

static unsigned code_shift(const uam_block *blk)
{
    return blk->page_shift > UAM_PAGE_SHIFT ? blk->page_shift : UAM_PAGE_SHIFT;
}

static uint32_t code_slot(uint64_t va, unsigned shift)
{
    uint64_t h = ((va >> shift) * 64 + shift) * UINT64_C(0x9E3779B97F4A7C15);
    return (uint32_t)(h >> (64 - TC_CODE_BITS));
}

/* Count the block blk of an entry in (d = 1) or out (d = -1). A mapped block counts each
 * distinct mapping unit of the virtual pages it covers (the first instruction's, and the
 * next for a block that crosses into it), at the largest mapping size its code came
 * through; one that is not remappable counts as anywhere (n_unbounded). */
static void code_count(uam_tcache *tc, const uam_block *blk, bool mapped, bool remappable, int d)
{
    if (!mapped)
        return;
    if (!remappable) {
        tc->n_unbounded += (uint32_t)d;
        return;
    }
    if (blk->n_pages == 0)
        return;
    const unsigned sh = code_shift(blk);
    const uint64_t va = blk->guest_pc & UAM_PAGE_MASK;
    const uint32_t a = code_slot(va, sh);
    tc->code_count[a] += (uint32_t)d;
    if (blk->n_pages == 2 && ((va + UAM_PAGE_SIZE) >> sh) != (va >> sh)) {
        const uint32_t b = code_slot(va + UAM_PAGE_SIZE, sh);
        tc->code_count[b] += (uint32_t)d;
    }
    if (d > 0)
        tc->code_shifts |= UINT64_C(1) << (sh & 63);
}

UAM_HOT("50_tcache")
bool uam_tcache_code_at(const uam_tcache *tc, uint64_t vaddr)
{
    return tc->n_unbounded || uam_tcache_code_pages_at(tc, vaddr);
}

bool uam_tcache_code_pages_at(const uam_tcache *tc, uint64_t vaddr)
{
    for (uint64_t m = tc->code_shifts; m; m &= m - 1) {
        const unsigned sh = (unsigned)__builtin_ctzll(m);
        if (tc->code_count[code_slot(vaddr, sh)])
            return true;
    }
    return false;
}

/* Free a list of entries chained through next, with their blocks. */
static void free_entries(struct uam_tc_entry *e)
{
    while (e) {
        struct uam_tc_entry *n = e->next;
        uam_block_free(e->blk);
        free(e);
        e = n;
    }
}

void uam_tcache_flush(uam_tcache *tc)
{
    /* The block running now may be among these (a flush from a device, a helper or a
     * hook it called): it reads its IR to the end, so nothing is freed until the
     * executor is between blocks (uam_tcache_reap). */
    for (uint32_t i = 0; i < tc->n_buckets; i++) {
        struct uam_tc_entry *e = tc->buckets[i];
        while (e) {
            struct uam_tc_entry *n = e->next;
            e->next = tc->retired;
            tc->retired = e;
            e = n;
        }
        tc->buckets[i] = NULL;
    }
    for (uint32_t i = 0; i < TC_RECENT; i++)
        tc->recent[i] = NULL;
    for (uint32_t i = 0; i < 1u << TC_CODE_BITS; i++)
        tc->code_count[i] = 0;
    tc->code_shifts = 0;
    tc->n_unbounded = 0;
    tc->n_blocks = 0;
    tc->gen++;
    tc->flushes++;
}

void uam_tcache_reap(uam_tcache *tc)
{
    free_entries(tc->retired);
    tc->retired = NULL;
}

void uam_tcache_fini(uam_tcache *tc)
{
    if (tc->buckets && tc->recent && tc->code_count)
        uam_tcache_flush(tc);
    uam_tcache_reap(tc);
    free(tc->buckets);
    free(tc->recent);
    free(tc->code_count);
    tc->buckets = NULL;
    tc->recent = NULL;
    tc->code_count = NULL;
}

/* The code key current now (cpu.h): what blocks are looked up and inserted under. */
static uint64_t code_key(const uam_tcache *tc)
{
    return tc->cpu ? tc->cpu->code_key : 0;
}

/* Has a code page of the entry's block been written since it was translated? */
static __attribute__((noinline)) bool code_pages_changed(uam_tcache *tc, struct uam_tc_entry *e)
{
    const uam_block *blk = e->blk;
    for (uint32_t i = 0; i < blk->n_pages; i++)
        if (uam_bus_page_gen(tc->bus, blk->page[i]) != blk->page_gen[i])
            return true;
    e->checked = tc->bus->code_gen;
    return false;
}

static inline bool code_changed(uam_tcache *tc, struct uam_tc_entry *e)
{
    /* no code page changed since it was last checked: skip the lookups */
    return e->checked != tc->bus->code_gen && code_pages_changed(tc, e);
}

const struct uam_tc_entry *uam_tcache_entry_of(const uam_tcache *tc, const uam_block *blk)
{
    for (const struct uam_tc_entry *e = tc->buckets[hash_pc(blk->guest_pc, tc->n_buckets)]; e;
         e = e->next)
        if (e->blk == blk)
            return e;
    return NULL;
}

bool uam_tcache_kept(const uam_tcache *tc, const struct uam_tc_entry *e)
{
    return e->mapped && e->ksc[0] && tc->cpu && tc->cpu->dtlb_scope
        && uam_cpu_keep_holds(tc->cpu, e->ksc[0], e->ksc[1], e->kstamp, e->xlate_gen);
}

uam_block *uam_tcache_lookup(uam_tcache *tc, uint64_t pc, unsigned priv, uint32_t xlate_gen)
{
    return uam_tcache_find(tc, pc, priv, xlate_gen, NULL);
}

/* Unlink the entry *pp (at pc) and free it with its block (only the run loop looks blocks
 * up and inserts them, between blocks: none of this executor's is running). */
static void drop_entry(uam_tcache *tc, struct uam_tc_entry **pp)
{
    struct uam_tc_entry *e = *pp;
    if (tc->recent[recent_slot(e->pc)] == e)
        tc->recent[recent_slot(e->pc)] = NULL;
    *pp = e->next;
    code_count(tc, e->blk, e->mapped, e->remappable, -1);
    uam_block_free(e->blk);
    free(e);
    tc->n_blocks--;
    tc->gen++;
}

/* The lookup past the recent slot: the pc's entries in chain order (most recently returned
 * first). One of the current key that needs no revalidation is returned at once; else the
 * first of the key whose pages translate where its code was fetched from now, re-stamped.
 * The pc's pages are translated at most once each, and only for such an entry. Entries of
 * another key or another space stay; those whose code was written, or that can never be
 * revalidated, go. The entry returned moves to the front of its chain. */
UAM_HOT("50_tcache")
static __attribute__((noinline)) struct uam_tc_entry *
find_slow(uam_tcache *tc, uint64_t pc, unsigned priv, uint64_t key, uint32_t xlate_gen)
{
    struct uam_tc_entry **head = &tc->buckets[hash_pc(pc, tc->n_buckets)];
    struct uam_tc_entry **pp = head, *found = NULL;
    uint64_t page[2];
    uint8_t scope[2] = { 0, 0 };
    int have = 0;   /* pages translated: bit i set when page[i] holds page i */
    const uam_cpu *kept = tc->cpu && tc->cpu->dtlb_scope ? tc->cpu : NULL;
    bool fail0 = false, fail1 = false, tried = false;
    while (*pp) {
        struct uam_tc_entry *e = *pp;
        if (e->pc != pc) {
            pp = &e->next;
            continue;
        }
        if (code_changed(tc, e)) {
            tc->dropped_code++;
            tc->dropped++;
            drop_entry(tc, pp);
            continue;
        }
        const bool stale = e->mapped && e->xlate_gen != xlate_gen;
        if (stale && (!e->remappable || !tc->page_of)) {
            /* stopped at a failed fetch: it depends on a page it was not fetched from */
            tc->remaps_failed++;
            tc->dropped++;
            drop_entry(tc, pp);
            continue;
        }
        if (e->priv != priv || e->code_key != key) {
            pp = &e->next;
            continue;
        }
        if (!stale) {
            found = e;
            break;
        }
        if (kept && e->ksc[0] && uam_cpu_keep_holds(kept, e->ksc[0], e->ksc[1], e->kstamp,
                                                     e->xlate_gen)) {
            /* found through kept scopes no change has touched since: still there */
            e->xlate_gen = xlate_gen;
            e->kstamp = uam_cpu_keep_stamp(kept);
            found = e;
            break;
        }
        const uam_block *blk = e->blk;
        bool ok = true;
        if (blk->n_pages > 0) {
            tried = true;
            if (!(have & 1) && !fail0) {
                fail0 = !tc->page_of(tc->page_ctx, pc, 0, &page[0], &scope[0]);
                have |= fail0 ? 0 : 1;
            }
            ok = (have & 1) && page[0] == blk->page[0];
            if (ok && blk->n_pages > 1) {
                if (!(have & 2) && !fail1) {
                    fail1 = !tc->page_of(tc->page_ctx, pc, 1, &page[1], &scope[1]);
                    have |= fail1 ? 0 : 2;
                }
                ok = (have & 2) && page[1] == blk->page[1];
            }
        }
        if (ok) {
            tc->remaps_held++;
            e->xlate_gen = xlate_gen;
            if (kept) {   /* a page not translated (no pages) or of scope 0: not kept */
                const bool two = blk->n_pages > 1;
                const bool all = blk->n_pages > 0 && scope[0] && (!two || scope[1]);
                e->ksc[0] = all ? scope[0] : 0;
                e->ksc[1] = all && two ? scope[1] : 0;
                if (all) {
                    e->kstamp = uam_cpu_keep_stamp(kept);
                    tc->kept_any = true;
                }
            }
            found = e;
            break;
        }
        pp = &e->next;   /* another space's: left in place */
    }
    if (!found) {
        if (tried)
            tc->remaps_failed++;
        return NULL;
    }
    if (pp != head) {   /* to the front: the chain's order is the order of use */
        *pp = found->next;
        found->next = *head;
        *head = found;
    }
    tc->recent[recent_slot(pc)] = found;
    return found;
}

UAM_HOT("50_tcache")
uam_block *uam_tcache_find(uam_tcache *tc, uint64_t pc, unsigned priv, uint32_t xlate_gen,
                           int8_t **spin)
{
    const uint64_t key = code_key(tc);
    struct uam_tc_entry *r = tc->recent[recent_slot(pc)];
    if (!(r && r->pc == pc && r->priv == priv && r->code_key == key
          && (!r->mapped || r->xlate_gen == xlate_gen) && !code_changed(tc, r))) {
        r = find_slow(tc, pc, priv, key, xlate_gen);
        if (!r)
            return NULL;
    }
    if (spin)
        *spin = &r->spin;
    return r->blk;
}

uam_status uam_tcache_insert(uam_tcache *tc, uam_block *blk, unsigned priv, bool mapped,
                             uint32_t xlate_gen)
{
    return uam_tcache_insert_ex(tc, blk, priv, mapped, xlate_gen, true);
}

/* Double the buckets (keeping chains short as blocks accumulate). Each chain keeps its
 * order: it is the order in which a pc's entries were last used. */
static void grow_buckets(uam_tcache *tc)
{
    uint32_t n = tc->n_buckets * 2;
    struct uam_tc_entry **nb = calloc(n, sizeof(*nb));
    if (!nb)
        return;   /* keep the longer chains */
    for (uint32_t i = 0; i < tc->n_buckets; i++) {
        /* bucket i's entries go to i and i + n_buckets of the new table */
        struct uam_tc_entry **tail[2] = { &nb[i], &nb[i + tc->n_buckets] };
        for (struct uam_tc_entry *e = tc->buckets[i]; e; e = e->next) {
            const uint32_t h = hash_pc(e->pc, n);
            struct uam_tc_entry ***t = &tail[h != i];
            **t = e;
            *t = &e->next;
        }
        *tail[0] = NULL;
        *tail[1] = NULL;
    }
    free(tc->buckets);
    tc->buckets = nb;
    tc->n_buckets = n;
}

uam_status uam_tcache_insert_ex(uam_tcache *tc, uam_block *blk, unsigned priv, bool mapped,
                                uint32_t xlate_gen, bool remappable)
{
    if (tc->n_blocks >= TC_MAX_BLOCKS) {
        uam_tcache_flush(tc);
        tc->flushes_full++;
    }
    if (tc->n_blocks >= 2 * tc->n_buckets)
        grow_buckets(tc);
    struct uam_tc_entry **head = &tc->buckets[hash_pc(blk->guest_pc, tc->n_buckets)];
    /* The pc keeps the entries of other keys and other spaces: at its most, the one used
     * least recently (the last of the pc's in its chain) makes room. */
    struct uam_tc_entry **last = NULL;
    unsigned at_pc = 0;
    for (struct uam_tc_entry **pp = head; *pp; pp = &(*pp)->next)
        if ((*pp)->pc == blk->guest_pc) {
            at_pc++;
            last = pp;
        }
    if (at_pc >= TC_PER_PC) {
        drop_entry(tc, last);   /* translate() inserts between blocks */
        tc->replaced++;
    }
    struct uam_tc_entry *e = malloc(sizeof(*e));
    if (!e)
        return UAM_ERR_NOMEM;
    e->pc = blk->guest_pc;
    e->blk = blk;
    e->priv = priv;
    e->code_key = code_key(tc);
    e->mapped = mapped;
    e->remappable = remappable;
    e->xlate_gen = xlate_gen;
    e->checked = tc->bus->code_gen;
    e->spin = 0;
    e->ksc[0] = e->ksc[1] = 0;   /* its lift's translations' scopes are not known */
    e->kstamp = 0;
    e->next = *head;
    *head = e;
    tc->n_blocks++;
    if (tc->n_blocks > tc->max_blocks)
        tc->max_blocks = tc->n_blocks;
    code_count(tc, blk, mapped, remappable, 1);
    return UAM_OK;
}
