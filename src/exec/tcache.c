/*
 * tcache.c - Translation cache (uam/exec.h).
 */
#include <stdlib.h>

#include "uam/exec.h"

#include "spin.h"

#define TC_INITIAL_BUCKETS 4096u
#define TC_MAX_BLOCKS      (1u << 18)   /* flush everything beyond this */
#define TC_RECENT          4096u        /* direct-mapped cache in front of the buckets */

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
    tc->buckets = calloc(tc->n_buckets, sizeof(*tc->buckets));
    tc->recent = calloc(TC_RECENT, sizeof(*tc->recent));
    return tc->buckets && tc->recent ? UAM_OK : UAM_ERR_NOMEM;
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
    tc->n_blocks = 0;
    tc->gen++;
}

void uam_tcache_reap(uam_tcache *tc)
{
    free_entries(tc->retired);
    tc->retired = NULL;
}

void uam_tcache_fini(uam_tcache *tc)
{
    if (tc->buckets && tc->recent)
        uam_tcache_flush(tc);
    uam_tcache_reap(tc);
    free(tc->buckets);
    free(tc->recent);
    tc->buckets = NULL;
    tc->recent = NULL;
}

/* The code key current now (cpu.h): what blocks are looked up and inserted under. */
static uint64_t code_key(const uam_tcache *tc)
{
    return tc->code_key ? *tc->code_key : 0;
}

static bool still_valid(uam_tcache *tc, struct uam_tc_entry *e, unsigned priv, uint64_t key,
                        uint32_t xlate_gen)
{
    const uam_block *blk = e->blk;
    if (e->priv != priv || e->code_key != key)
        return false;
    if (e->checked != tc->bus->code_gen) {   /* no code page changed since: skip the lookups */
        for (uint32_t i = 0; i < blk->n_pages; i++)
            if (uam_bus_page_gen(tc->bus, blk->page[i]) != blk->page_gen[i])
                return false;
        e->checked = tc->bus->code_gen;
    }
    if (e->mapped && e->xlate_gen != xlate_gen) {
        /* The mappings may have changed: keep the block if its pages still
         * translate to where it was fetched from. */
        if (!e->remappable || !tc->remap || !tc->remap(tc->remap_ctx, blk))
            return false;
        e->xlate_gen = xlate_gen;
    }
    return true;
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
    if (r && r->pc == pc && still_valid(tc, r, priv, key, xlate_gen)) {
        if (spin)
            *spin = &r->spin;
        return r->blk;
    }
    struct uam_tc_entry **pp = &tc->buckets[hash_pc(pc, tc->n_buckets)];
    for (; *pp; pp = &(*pp)->next) {
        struct uam_tc_entry *e = *pp;
        if (e->pc != pc)
            continue;
        if (still_valid(tc, e, priv, key, xlate_gen)) {
            tc->recent[recent_slot(pc)] = e;
            if (spin)
                *spin = &e->spin;
            return e->blk;
        }
        /* Stale: its code was overwritten, its mapping changed, or it was
         * translated at another privilege level or code key. Drop it (only the run loop looks
         * blocks up, between blocks: none of this executor's is running). */
        if (tc->recent[recent_slot(pc)] == e)
            tc->recent[recent_slot(pc)] = NULL;
        *pp = e->next;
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
    if (tc->n_blocks >= TC_MAX_BLOCKS)
        uam_tcache_flush(tc);
    if (tc->n_blocks >= 2 * tc->n_buckets)
        grow_buckets(tc);
    struct uam_tc_entry **head = &tc->buckets[hash_pc(blk->guest_pc, tc->n_buckets)];
    for (struct uam_tc_entry *e = *head; e; e = e->next) {
        if (e->pc == blk->guest_pc) {
            uam_block_free(e->blk);   /* translate() inserts between blocks */
            tc->gen++;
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
    return UAM_OK;
}
