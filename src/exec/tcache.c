/*
 * tcache.c - Translation cache (uam/exec.h).
 */
#include <stdlib.h>

#include "uam/exec.h"

#include "spin.h"

#define TC_INITIAL_BUCKETS 4096u
#define TC_MAX_BLOCKS      (1u << 18)   /* flush everything beyond this */
#define TC_RECENT          4096u        /* direct-mapped cache in front of the buckets */
#define TC_CODE_BITS       12u          /* the code-page filter's counters */

struct uam_tc_entry {
    uint64_t             pc;
    uam_block           *blk;
    unsigned             priv;       /* privilege level the block was translated at */
    uint64_t             code_key;   /* the ISA's code key it was translated under (cpu.h) */
    bool                 mapped;     /* fetched through a non-fixed translation */
    bool                 remappable; /* may be revalidated through tc->remap */
    uint32_t             xlate_gen;  /* cpu->xlate_gen at translation (if mapped) */
    uint32_t             checked;    /* bus->code_gen when its pages were last found valid */
    int8_t               spin;       /* spin.h: 0 undecided, 1 spin-loop candidate, -1 not */
    struct uam_tc_entry *next;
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
    tc->n_blocks = 0;
    tc->bus = bus;
    tc->retired = NULL;
    tc->code_key = NULL;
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
    return tc->code_key ? *tc->code_key : 0;
}

/* Why an entry cannot serve a lookup (0: it can). */
enum { TC_VALID, TC_OTHER_KEY, TC_CODE_CHANGED, TC_UNMAPPED };

static int still_valid(uam_tcache *tc, struct uam_tc_entry *e, unsigned priv, uint64_t key,
                       uint32_t xlate_gen)
{
    const uam_block *blk = e->blk;
    if (e->priv != priv || e->code_key != key)
        return TC_OTHER_KEY;
    if (e->checked != tc->bus->code_gen) {   /* no code page changed since: skip the lookups */
        for (uint32_t i = 0; i < blk->n_pages; i++)
            if (uam_bus_page_gen(tc->bus, blk->page[i]) != blk->page_gen[i])
                return TC_CODE_CHANGED;
        e->checked = tc->bus->code_gen;
    }
    if (e->mapped && e->xlate_gen != xlate_gen) {
        /* The mappings may have changed: keep the block if its pages still
         * translate to where it was fetched from. */
        if (!e->remappable || !tc->remap || !tc->remap(tc->remap_ctx, blk))
            return TC_UNMAPPED;
        tc->remaps_held++;
        e->xlate_gen = xlate_gen;
    }
    return TC_VALID;
}

uam_block *uam_tcache_lookup(uam_tcache *tc, uint64_t pc, unsigned priv, uint32_t xlate_gen)
{
    return uam_tcache_find(tc, pc, priv, xlate_gen, NULL);
}

uam_block *uam_tcache_find(uam_tcache *tc, uint64_t pc, unsigned priv, uint32_t xlate_gen,
                           int8_t **spin)
{
    const uint64_t key = code_key(tc);
    struct uam_tc_entry *r = tc->recent[recent_slot(pc)];
    if (r && r->pc == pc && still_valid(tc, r, priv, key, xlate_gen) == TC_VALID) {
        if (spin)
            *spin = &r->spin;
        return r->blk;
    }
    struct uam_tc_entry **pp = &tc->buckets[hash_pc(pc, tc->n_buckets)];
    for (; *pp; pp = &(*pp)->next) {
        struct uam_tc_entry *e = *pp;
        if (e->pc != pc)
            continue;
        const int why = still_valid(tc, e, priv, key, xlate_gen);
        if (why == TC_VALID) {
            tc->recent[recent_slot(pc)] = e;
            if (spin)
                *spin = &e->spin;
            return e->blk;
        }
        if (why == TC_UNMAPPED)
            tc->remaps_failed++;
        else if (why == TC_OTHER_KEY)
            tc->dropped_key++;
        else
            tc->dropped_code++;
        /* Stale: its code was overwritten, its mapping changed, or it was
         * translated at another privilege level or code key. Drop it (only the run loop looks
         * blocks up, between blocks: none of this executor's is running). */
        if (tc->recent[recent_slot(pc)] == e)
            tc->recent[recent_slot(pc)] = NULL;
        *pp = e->next;
        code_count(tc, e->blk, e->mapped, e->remappable, -1);
        uam_block_free(e->blk);
        free(e);
        tc->n_blocks--;
        tc->gen++;
        tc->dropped++;
        return NULL;
    }
    return NULL;
}

uam_status uam_tcache_insert(uam_tcache *tc, uam_block *blk, unsigned priv, bool mapped,
                             uint32_t xlate_gen)
{
    return uam_tcache_insert_ex(tc, blk, priv, mapped, xlate_gen, true);
}

/* Double the buckets (keeping chains short as blocks accumulate). */
static void grow_buckets(uam_tcache *tc)
{
    uint32_t n = tc->n_buckets * 2;
    struct uam_tc_entry **nb = calloc(n, sizeof(*nb));
    if (!nb)
        return;   /* keep the longer chains */
    for (uint32_t i = 0; i < tc->n_buckets; i++) {
        struct uam_tc_entry *e = tc->buckets[i];
        while (e) {
            struct uam_tc_entry *next = e->next;
            struct uam_tc_entry **head = &nb[hash_pc(e->pc, n)];
            e->next = *head;
            *head = e;
            e = next;
        }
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
    for (struct uam_tc_entry *e = *head; e; e = e->next) {
        if (e->pc == blk->guest_pc) {
            code_count(tc, e->blk, e->mapped, e->remappable, -1);
            code_count(tc, blk, mapped, remappable, 1);
            uam_block_free(e->blk);   /* translate() inserts between blocks */
            tc->gen++;
            tc->replaced++;
            e->blk = blk;
            e->priv = priv;
            e->code_key = code_key(tc);
            e->mapped = mapped;
            e->remappable = remappable;
            e->xlate_gen = xlate_gen;
            e->checked = tc->bus->code_gen;
            e->spin = 0;
            return UAM_OK;
        }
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
    e->next = *head;
    *head = e;
    tc->n_blocks++;
    if (tc->n_blocks > tc->max_blocks)
        tc->max_blocks = tc->n_blocks;
    code_count(tc, blk, mapped, remappable, 1);
    return UAM_OK;
}
