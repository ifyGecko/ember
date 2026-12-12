/*
 * plic.c - RISC-V PLIC (uam/dev/plic.h).
 *
 * Gateway model (level-triggered): a source becomes pending while its input
 * is high and it is not already being serviced. A claim returns the highest
 * priority pending source enabled for the context with priority > threshold
 * (ties go to the lowest id), clears its pending bit and marks it in
 * service. A complete ends service; if the input is still high, the source
 * becomes pending again. A complete naming a source the context does not
 * enable is ignored.
 *
 * The registers are a table (uam/regs.h) built for each PLIC's shape, its sources and
 * contexts: reset, peek and the names tools show come from it. Every register a guest
 * reaches is served by the device's own read and write ops in front of the table (they
 * are the interrupt path); what they do not serve goes to the table, which reads 0 and
 * ignores writes there.
 */
#include <stdio.h>
#include <stdlib.h>

#include "uam/dev/plic.h"
#include "uam/regs.h"

#define OFF_PRIORITY  0x000000u
#define OFF_PENDING   0x001000u
#define OFF_ENABLE    0x002000u
#define ENABLE_STRIDE 0x80u
#define OFF_CONTEXT   0x200000u
#define CTX_STRIDE    0x1000u

#define WORDS(n) (((n) + 31) / 32)
#define MAX_WORDS WORDS(UAM_PLIC_MAX_SOURCES)

typedef struct plic {
    uam_reg_device rd;      /* first: a table device is a device */
    unsigned    n_sources, n_contexts;
    uam_reg_table *table;   /* this PLIC's (its counts follow the shape); destroy frees it */
    /* At the largest shape, so that the table finds them at fixed offsets in the
     * device; only the first n_sources, WORDS(n_sources) and n_contexts are used. */
    uint32_t    level[MAX_WORDS];       /* input levels, bitmap */
    uint32_t    pending[MAX_WORDS];     /* bitmap */
    uint32_t    in_service[MAX_WORDS];  /* bitmap */
    uint32_t    threshold[UAM_PLIC_MAX_CONTEXTS];
    uam_signal  out[UAM_PLIC_MAX_CONTEXTS];
    uint32_t    enable[UAM_PLIC_MAX_CONTEXTS][MAX_WORDS];
    uint32_t    priority[UAM_PLIC_MAX_SOURCES];
} plic;

static plic *to_plic(uam_device *d) { return UAM_CONTAINER_OF(d, plic, rd.dev); }
static plic *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, plic, rd); }

static bool bit(const uint32_t *bm, unsigned i) { return (bm[i / 32] >> (i % 32)) & 1; }
static void set_bit(uint32_t *bm, unsigned i, bool v)
{
    if (v)
        bm[i / 32] |= 1u << (i % 32);
    else
        bm[i / 32] &= ~(1u << (i % 32));
}

/* Best claimable source for a context, or 0. (The arrays through locals: read through p,
 * the loop measured a third slower.) */
static unsigned best_source(const plic *p, unsigned ctx)
{
    const uint32_t *en = p->enable[ctx], *pending = p->pending, *priority = p->priority;
    unsigned best = 0;
    uint32_t best_prio = p->threshold[ctx];
    for (unsigned s = 1; s < p->n_sources; s++) {
        if (bit(pending, s) && bit(en, s) && priority[s] > best_prio) {
            best = s;
            best_prio = priority[s];
        }
    }
    return best;
}

static void update(plic *p)
{
    for (unsigned c = 0; c < p->n_contexts; c++)
        uam_signal_set(&p->out[c], best_source(p, c) != 0);
}

void uam_plic_input(void *ctx, unsigned src, int level)
{
    plic *p = to_plic(ctx);
    if (src == 0 || src >= p->n_sources)
        return;
    set_bit(p->level, src, level);
    if (level && !bit(p->in_service, src))
        set_bit(p->pending, src, true);
    update(p);
}

/* A claim: the best source for context c leaves pending and enters service. */
static unsigned claim(plic *p, unsigned c)
{
    unsigned s = best_source(p, c);
    if (s) {
        set_bit(p->pending, s, false);
        set_bit(p->in_service, s, true);
        update(p);
    }
    return s;
}

/* A complete; one of a source the context does not enable is ignored. */
static void complete(plic *p, unsigned c, uint32_t s)
{
    if (s > 0 && s < p->n_sources && bit(p->enable[c], s)) {
        set_bit(p->in_service, s, false);
        if (bit(p->level, s))
            set_bit(p->pending, s, true);
    }
}

/* ---- the table ---------------------------------------------------------------------- */

/* PRIORITY: 3 bits; source 0's is reserved and stays 0. */
static uam_status prio_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)old; (void)val; (void)mask;
    plic *p = of_rd(rd);
    if (i == 0)
        p->priority[0] = 0;
    update(p);
    return UAM_OK;
}

/* ENABLEc: source 0's bit is reserved and stays 0. */
static uam_status enable_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                               uint64_t val, uint64_t mask)
{
    (void)old; (void)val; (void)mask;
    plic *p = of_rd(rd);
    if (i == 0)
        p->enable[(r->off - OFF_ENABLE) / ENABLE_STRIDE][0] &= ~1u;
    update(p);
    return UAM_OK;
}

static uam_status threshold_write(uam_reg_device *rd, const uam_reg *r, unsigned i,
                                  uint64_t old, uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    update(of_rd(rd));
    return UAM_OK;
}

/* CLAIM: a read claims; a write completes. */
static uam_status claim_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r;
    *val = claim(of_rd(rd), i);
    return UAM_OK;
}

static uam_status claim_peek(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r;
    *val = best_source(of_rd(rd), i);
    return UAM_OK;
}

static uam_status complete_write(uam_reg_device *rd, const uam_reg *r, unsigned i,
                                 uint64_t old, uint64_t val, uint64_t mask)
{
    (void)r; (void)old; (void)mask;
    plic *p = of_rd(rd);
    complete(p, i, (uint32_t)val);
    update(p);
    return UAM_OK;
}

static const char *const enable_names[UAM_PLIC_MAX_CONTEXTS] = {
    "ENABLE0", "ENABLE1", "ENABLE2", "ENABLE3", "ENABLE4", "ENABLE5", "ENABLE6", "ENABLE7",
    "ENABLE8", "ENABLE9", "ENABLE10", "ENABLE11", "ENABLE12", "ENABLE13", "ENABLE14",
    "ENABLE15",
};

/* The table of a PLIC of this shape: PRIORITY, PENDING, ENABLE0.., THRESHOLD, CLAIM. */
static uam_reg_table *table_new(unsigned n_sources, unsigned n_contexts)
{
    const unsigned w = WORDS(n_sources), n = 4 + n_contexts;
    uam_reg_table *t = calloc(1, sizeof(*t) + n * sizeof(uam_reg));
    if (!t)
        return NULL;
    uam_reg *r = (uam_reg *)(t + 1);
    r[0] = (uam_reg){ .name = "PRIORITY", .off = OFF_PRIORITY, .width = 4,
                      .count = (uint16_t)n_sources, .stride = 4,
                      UAM_REG_ARRAY_AT(plic, priority), .wmask = 7, .write = prio_write };
    r[1] = (uam_reg){ .name = "PENDING", .off = OFF_PENDING, .width = 4, .count = (uint16_t)w,
                      .stride = 4, UAM_REG_ARRAY_AT(plic, pending) };
    for (unsigned c = 0; c < n_contexts; c++)
        r[2 + c] = (uam_reg){ .name = enable_names[c], .off = OFF_ENABLE + c * ENABLE_STRIDE,
                              .width = 4, .count = (uint16_t)w, .stride = 4,
                              .store = UAM_REG_INT, .swidth = 4,
                              .at = offsetof(plic, enable) + c * sizeof(((plic *)0)->enable[0]),
                              .wmask = 0xFFFFFFFFu, .write = enable_write };
    r[2 + n_contexts] = (uam_reg){ .name = "THRESHOLD", .off = OFF_CONTEXT, .width = 4,
                                   .count = (uint16_t)n_contexts, .stride = CTX_STRIDE,
                                   UAM_REG_ARRAY_AT(plic, threshold), .wmask = 7,
                                   .write = threshold_write };
    r[3 + n_contexts] = (uam_reg){ .name = "CLAIM", .off = OFF_CONTEXT + 4, .width = 4,
                                   .count = (uint16_t)n_contexts, .stride = CTX_STRIDE,
                                   .read = claim_read, .peek = claim_peek,
                                   .write = complete_write };
    t->name = "plic";
    t->regs = r;
    t->nregs = (uint16_t)n;
    t->flags = UAM_REGS_WHOLE;
    return t;
}

/* ---- the ops: the interrupt path in front of the table ------------------------------ */

/* Every register of this PLIC's shape is served here, as a guest's interrupt path goes
 * through them all; an offset past them goes to the table, which reads 0 and ignores a
 * write there. Within a context only offsets 0 (threshold) and 4 (claim) decode: its
 * other bytes read 0, where the table's whole-register rule would serve the register
 * they fall in. */
static uam_status plic_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    plic *p = to_plic(d);
    if (off < OFF_PENDING) {
        unsigned s = (unsigned)(off / 4);
        if (s < p->n_sources) {
            *val = p->priority[s];
            return UAM_OK;
        }
    } else if (off < OFF_ENABLE) {
        unsigned w = (unsigned)((off - OFF_PENDING) / 4);
        if (w < WORDS(p->n_sources)) {
            *val = p->pending[w];
            return UAM_OK;
        }
    } else if (off < OFF_CONTEXT) {
        unsigned c = (unsigned)((off - OFF_ENABLE) / ENABLE_STRIDE);
        unsigned w = (unsigned)((off - OFF_ENABLE) % ENABLE_STRIDE / 4);
        if (c < p->n_contexts && w < WORDS(p->n_sources)) {
            *val = p->enable[c][w];
            return UAM_OK;
        }
    } else {
        unsigned c = (unsigned)((off - OFF_CONTEXT) / CTX_STRIDE);
        unsigned r = (unsigned)((off - OFF_CONTEXT) % CTX_STRIDE);
        if (c < p->n_contexts && r < 8) {
            *val = r == 0 ? p->threshold[c] : r == 4 ? claim(p, c) : 0;
            return UAM_OK;
        }
    }
    return uam_regs_read(d, off, size, val);
}

static uam_status plic_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    plic *p = to_plic(d);
    uint32_t v32 = (uint32_t)v;
    if (off < OFF_PENDING) {
        unsigned s = (unsigned)(off / 4);
        if (s >= p->n_sources)
            return uam_regs_write(d, off, size, v);
        if (s > 0)   /* source 0 is reserved */
            p->priority[s] = v32 & 7;
    } else if (off < OFF_ENABLE) {
        if ((off - OFF_PENDING) / 4 >= WORDS(p->n_sources))
            return uam_regs_write(d, off, size, v);
        /* pending bits are read-only */
    } else if (off < OFF_CONTEXT) {
        unsigned c = (unsigned)((off - OFF_ENABLE) / ENABLE_STRIDE);
        unsigned w = (unsigned)((off - OFF_ENABLE) % ENABLE_STRIDE / 4);
        if (c >= p->n_contexts || w >= WORDS(p->n_sources))
            return uam_regs_write(d, off, size, v);
        p->enable[c][w] = w == 0 ? (v32 & ~1u) : v32; /* source 0 is reserved */
    } else {
        unsigned c = (unsigned)((off - OFF_CONTEXT) / CTX_STRIDE);
        unsigned r = (unsigned)((off - OFF_CONTEXT) % CTX_STRIDE);
        if (c >= p->n_contexts || r >= 8)
            return uam_regs_write(d, off, size, v);
        if (r == 0)
            p->threshold[c] = v32 & 7;
        else if (r == 4)
            complete(p, c, v32);
    }
    update(p);
    return UAM_OK;
}

/* After the registers' reset values (priorities, pending, enables, thresholds 0): nothing
 * in service, and inputs still high are pending again. */
static void plic_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    plic *p = of_rd(rd);
    for (unsigned i = 0; i < WORDS(p->n_sources); i++) {
        p->in_service[i] = 0;
        p->pending[i] = p->level[i];
    }
    update(p);
}

static void plic_destroy(uam_brick *brick)
{
    free(to_plic(uam_device_of(brick))->table);
}

static void put_words(uam_state_writer *w, const uint32_t *v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        uam_state_put_u32(w, v[i]);
}

static void get_words(uam_state_reader *r, uint32_t *v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        v[i] = uam_state_get_u32(r);
}

static void plic_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    plic *p = to_plic(d);
    const unsigned words = WORDS(p->n_sources);
    uam_state_put_u32(w, p->n_sources);
    uam_state_put_u32(w, p->n_contexts);
    put_words(w, p->priority, p->n_sources);
    put_words(w, p->level, words);
    put_words(w, p->pending, words);
    put_words(w, p->in_service, words);
    for (unsigned c = 0; c < p->n_contexts; c++)
        put_words(w, p->enable[c], words);
    put_words(w, p->threshold, p->n_contexts);
    for (unsigned c = 0; c < p->n_contexts; c++)
        uam_state_put_signal(w, &p->out[c]);
}

static void plic_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    plic *p = to_plic(d);
    const unsigned words = WORDS(p->n_sources);
    uam_state_expect_u32(r, p->n_sources, "PLIC source count");
    uam_state_expect_u32(r, p->n_contexts, "PLIC context count");
    if (!uam_state_ok(r))
        return;
    get_words(r, p->priority, p->n_sources);
    get_words(r, p->level, words);
    get_words(r, p->pending, words);
    get_words(r, p->in_service, words);
    for (unsigned c = 0; c < p->n_contexts; c++)
        get_words(r, p->enable[c], words);
    get_words(r, p->threshold, p->n_contexts);
    for (unsigned c = 0; c < p->n_contexts; c++)
        uam_state_get_signal(r, &p->out[c]);
}

static const uam_device_ops plic_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "riscv,plic0", .reset = uam_regs_reset,
               .save = plic_save, .restore = plic_restore, .describe = uam_regs_describe,
               .destroy = plic_destroy },
    .read = plic_read, .write = plic_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *uam_plic_create(uam_machine *m, const char *name, unsigned n_sources,
                            unsigned n_contexts)
{
    if (n_sources < 2 || n_sources > UAM_PLIC_MAX_SOURCES || n_contexts == 0
        || n_contexts > UAM_PLIC_MAX_CONTEXTS) {
        uam_log(UAM_LOG_ERROR, "plic", "%s: %u sources (2..%u), %u contexts (1..%u)",
                name ? name : "", n_sources, UAM_PLIC_MAX_SOURCES, n_contexts,
                UAM_PLIC_MAX_CONTEXTS);
        return NULL;
    }
    uam_reg_table *t = table_new(n_sources, n_contexts);
    if (!t)
        return NULL;
    t->reset = plic_reset_hook;
    plic *p = uam_reg_device_new(m, name, sizeof(*p), &plic_ops, t);
    if (!p) {
        free(t);
        return NULL;
    }
    p->n_sources = n_sources;
    p->n_contexts = n_contexts;
    p->table = t;
    for (unsigned c = 0; c < n_contexts; c++)
        uam_signal_init(&p->out[c]);
    uam_line_outs(&p->rd.dev.brick, "ctx", p->out, n_contexts);
    char nm[24];
    for (unsigned s = 1; s < n_sources; s++) {   /* source 0 is reserved */
        snprintf(nm, sizeof(nm), "in%u", s);
        uam_line_in(&p->rd.dev.brick, nm, uam_plic_input, &p->rd.dev, s);
    }
    return &p->rd.dev;
}
