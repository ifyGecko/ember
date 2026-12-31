/*
 * hart_tools.c - The instruments a hart's executor carries: compare logging (uam/cmp.h),
 * the history, the executor traces and a board's altering pc hooks (uam/hart.h).
 *
 * Each is placed on one hart or on every hart of the machine, keeps the range of harts it
 * covers (no hart is placed once it is there, so the range stays the machine's), and
 * takes off what it set on each of them when it is removed.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/cmp.h"
#include "uam/exec.h"
#include "uam/machine_core.h"

/* The harts an instrument covers, by index: [lo, hi). */
typedef struct hart_span {
    uam_instrument base;
    uint32_t       lo, hi;
} hart_span;

/* The span of harts `target` names, or false with an error line under `tag`. */
static bool span_of(uam_machine *m, const char *tag, const char *name, uam_brick *target,
                    uint32_t *lo, uint32_t *hi)
{
    if (!m || !uam_instrument_harts(m, target, lo, hi)) {
        uam_log(UAM_LOG_ERROR, tag, "%s: no machine, or a target that is not a hart of it",
                name ? name : tag);
        return false;
    }
    return true;
}

/* ---- compare logging -------------------------------------------------------------- */

static void cmp_destroy(uam_brick *b)
{
    const hart_span *c = (const hart_span *)(const void *)b;
    for (uint32_t i = c->lo; i < c->hi; i++)
        uam_exec_set_cmp(uam_machine_exec(b->machine, i), NULL);
}

static const uam_instrument_ops cmp_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "cmp", .destroy = cmp_destroy },
};

uam_instrument *uam_cmp_create(uam_machine *m, const char *name, uam_brick *target,
                               uam_cmp_state *s)
{
    uint32_t lo, hi;
    if (!span_of(m, "cmp", name, target, &lo, &hi))
        return NULL;
    if (!s) {
        uam_log(UAM_LOG_ERROR, "cmp", "%s: no state to report to", name ? name : "cmp");
        return NULL;
    }
    for (uint32_t i = lo; i < hi; i++)
        if (uam_machine_exec(m, i)->cmp_state) {
            uam_log(UAM_LOG_ERROR, "cmp", "%s: hart %s logs its compares already",
                    name ? name : "cmp", uam_brick_name(uam_hart_brick(uam_machine_hart(m, i))));
            return NULL;
        }
    hart_span *c = uam_instrument_new(m, name, sizeof(*c), &cmp_ops, target);
    if (!c)
        return NULL;
    c->lo = lo;
    for (uint32_t i = lo; i < hi; i++) {
        if (uam_exec_set_cmp(uam_machine_exec(m, i), s) != UAM_OK) {
            uam_log(UAM_LOG_ERROR, "cmp", "%s: out of memory", name);
            uam_instrument_remove(&c->base);   /* off on the harts set so far */
            return NULL;
        }
        c->hi = i + 1;
    }
    return &c->base;
}

void uam_cmp_set_groups(uam_instrument *i, const unsigned *group)
{
    if (!i || i->brick.type != &cmp_ops.brick)
        return;
    const hart_span *c = (const hart_span *)(const void *)i;
    for (uint32_t k = c->lo; k < c->hi; k++)
        uam_exec_set_cmp_group(uam_machine_exec(i->brick.machine, k), group[k]);
}

void uam_cmp_attach(uam_instrument *i, bool on)
{
    if (!i || i->brick.type != &cmp_ops.brick)
        return;
    const hart_span *c = (const hart_span *)(const void *)i;
    for (uint32_t k = c->lo; k < c->hi; k++)
        uam_exec_cmp_attach(uam_machine_exec(i->brick.machine, k), on);
}

/* ---- history ----------------------------------------------------------------------- */

static void history_destroy(uam_brick *b)
{
    const hart_span *c = (const hart_span *)(const void *)b;
    for (uint32_t i = c->lo; i < c->hi; i++)
        uam_exec_set_history(uam_machine_exec(b->machine, i), 0);
}

static const uam_instrument_ops history_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "history", .destroy = history_destroy },
};

uam_instrument *uam_history_create(uam_machine *m, const char *name, uam_brick *target,
                                   uint32_t n)
{
    uint32_t lo, hi;
    if (!span_of(m, "history", name, target, &lo, &hi))
        return NULL;
    if (!n) {
        uam_log(UAM_LOG_ERROR, "history", "%s: a history keeps at least one event",
                name ? name : "history");
        return NULL;
    }
    for (uint32_t i = lo; i < hi; i++)
        if (uam_hart_history_on(uam_machine_hart(m, i))) {
            uam_log(UAM_LOG_ERROR, "history", "%s: hart %s keeps a history already",
                    name ? name : "history",
                    uam_brick_name(uam_hart_brick(uam_machine_hart(m, i))));
            return NULL;
        }
    hart_span *c = uam_instrument_new(m, name, sizeof(*c), &history_ops, target);
    if (!c)
        return NULL;
    c->lo = lo;
    for (uint32_t i = lo; i < hi; i++) {
        if (uam_exec_set_history(uam_machine_exec(m, i), n) != UAM_OK) {
            uam_log(UAM_LOG_ERROR, "history", "%s: out of memory", name);
            uam_instrument_remove(&c->base);
            return NULL;
        }
        c->hi = i + 1;
    }
    return &c->base;
}

void uam_history_clear(uam_instrument *i)
{
    if (!i || i->brick.type != &history_ops.brick)
        return;
    const hart_span *c = (const hart_span *)(const void *)i;
    for (uint32_t k = c->lo; k < c->hi; k++)
        uam_exec_history_clear(uam_machine_exec(i->brick.machine, k));
}

/* ---- executor traces --------------------------------------------------------------- */

static void trace_destroy(uam_brick *b)
{
    const hart_span *c = (const hart_span *)(const void *)b;
    for (uint32_t i = c->lo; i < c->hi; i++) {
        uam_exec *x = uam_machine_exec(b->machine, i);
        x->trace = 0;
        x->trace_lo = x->trace_hi = x->trace_after = 0;
        uam_exec_calls_changed(x);
    }
}

static const uam_instrument_ops trace_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "trace", .destroy = trace_destroy },
};

static const hart_span *trace_of(const uam_instrument *i)
{
    return i && i->brick.type == &trace_ops.brick ? (const hart_span *)(const void *)i : NULL;
}

uam_instrument *uam_trace_create(uam_machine *m, const char *name, uam_brick *target,
                                 unsigned flags)
{
    uint32_t lo, hi;
    if (!span_of(m, "trace", name, target, &lo, &hi))
        return NULL;
    /* One trace per hart: a second would change what the first prints. */
    for (unsigned k = 0; k < uam_machine_ninstruments(m); k++) {
        const hart_span *o = trace_of(uam_machine_instrument_at(m, k));
        if (o && o->lo < hi && lo < o->hi) {
            const uint32_t i = lo > o->lo ? lo : o->lo;
            uam_log(UAM_LOG_ERROR, "trace", "%s: hart %s is traced already (\"%s\")",
                    name ? name : "trace",
                    uam_brick_name(uam_hart_brick(uam_machine_hart(m, i))), o->base.brick.name);
            return NULL;
        }
    }
    hart_span *c = uam_instrument_new(m, name, sizeof(*c), &trace_ops, target);
    if (!c)
        return NULL;
    c->lo = lo;
    c->hi = hi;
    uam_trace_set_flags(&c->base, flags);
    return &c->base;
}

void uam_trace_set_flags(uam_instrument *i, unsigned flags)
{
    const hart_span *c = trace_of(i);
    for (uint32_t k = c ? c->lo : 0; c && k < c->hi; k++) {
        uam_exec *x = uam_machine_exec(i->brick.machine, k);
        x->trace = flags;
        uam_exec_calls_changed(x);
    }
}

unsigned uam_trace_flags(const uam_instrument *i)
{
    const hart_span *c = trace_of(i);
    return c && c->lo < c->hi ? uam_machine_exec(i->brick.machine, c->lo)->trace : 0;
}

void uam_trace_set_range(uam_instrument *i, uint64_t lo, uint64_t hi, uint64_t after)
{
    const hart_span *c = trace_of(i);
    for (uint32_t k = c ? c->lo : 0; c && k < c->hi; k++) {
        uam_exec *x = uam_machine_exec(i->brick.machine, k);
        x->trace_lo = lo;
        x->trace_hi = hi;
        x->trace_after = after;
    }
}

/* ---- a board's own altering hook ----------------------------------------------------- */

typedef struct hook_pc {
    uint64_t       pc;
    uam_pc_hook_fn fn;
    void          *ctx;
} hook_pc;

typedef struct hook {
    hart_span base;
    bool      one;     /* on one hart (base.lo), not every hart */
    hook_pc  *at;
    uint32_t  n, cap;
} hook;

static void hook_destroy(uam_brick *b)
{
    hook *k = (hook *)(void *)b;
    for (uint32_t i = 0; i < k->n; i++) {
        if (k->one)
            uam_hart_remove_pc_hook(uam_machine_hart(b->machine, k->base.lo), k->at[i].pc,
                                    k->at[i].fn, k->at[i].ctx);
        else
            uam_machine_remove_pc_hook(b->machine, k->at[i].pc, k->at[i].fn, k->at[i].ctx);
    }
    free(k->at);
}

static const uam_instrument_ops hook_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "hook", .flags = UAM_BRICK_ALTERING,
               .destroy = hook_destroy },
};

uam_instrument *uam_hook_create(uam_machine *m, const char *name, uam_brick *target)
{
    uint32_t lo, hi;
    if (!span_of(m, "hook", name, target, &lo, &hi))
        return NULL;
    hook *k = uam_instrument_new(m, name, sizeof(*k), &hook_ops, target);
    if (!k)
        return NULL;
    k->base.lo = lo;
    k->base.hi = hi;
    k->one = target != NULL;
    return &k->base.base;
}

uam_status uam_hook_add(uam_instrument *i, uint64_t pc, uam_pc_hook_fn fn, void *ctx)
{
    if (!i || i->brick.type != &hook_ops.brick || !fn)
        return UAM_ERR_INVALID;
    hook *k = (hook *)(void *)i;
    if (k->n == k->cap) {
        const uint32_t cap = k->cap ? k->cap * 2 : 4;
        hook_pc *at = realloc(k->at, sizeof(*at) * cap);
        if (!at)
            return UAM_ERR_NOMEM;
        k->at = at;
        k->cap = cap;
    }
    const uam_status st = k->one ? uam_hart_add_pc_hook(uam_machine_hart(i->brick.machine,
                                                                          k->base.lo), pc, fn, ctx)
                                 : uam_machine_add_pc_hook(i->brick.machine, pc, fn, ctx);
    if (st == UAM_OK)
        k->at[k->n++] = (hook_pc){ pc, fn, ctx };
    return st;
}
