/*
 * coverage.c - Edge coverage as an observing instrument on a hart or on every hart of
 * the machine (uam/coverage.h).
 *
 * The instrument holds the harts it covers and the copies of the caller's state the
 * harts after the first count in; the executor of each covered hart owns its coverage
 * pass (uam_exec_set_coverage). Removing it turns coverage off on those harts.
 */
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/coverage.h"
#include "uam/exec.h"
#include "uam/machine_core.h"

typedef struct coverage {
    uam_instrument  base;
    uint32_t        nharts;   /* the machine's harts when it was placed */
    uam_cov_state **state;    /* hart i's state; NULL where not covered */
    uam_cov_state  *copies;   /* the states of the covered harts after the first */
} coverage;

/* How a hart is set to count: sites, plain blocks or blocks with options. */
typedef struct cov_how {
    const uam_cov_site       *sites;
    size_t                    n;
    const uam_cov_block_opts *opts;
    bool                      blocks;
} cov_how;

static coverage *of_brick(uam_brick *b) { return (coverage *)(void *)b; }

/* Coverage off on every hart it covers. */
static void coverage_destroy(uam_brick *b)
{
    coverage *c = of_brick(b);
    for (uint32_t i = 0; c->state && i < c->nharts; i++)
        if (c->state[i])
            uam_exec_set_coverage(uam_machine_exec(b->machine, i), NULL, 0, NULL, NULL, 0);
    free(c->state);
    free(c->copies);
}

static const uam_instrument_ops coverage_ops = {
    .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "coverage", .destroy = coverage_destroy },
};

/* Why it is refused: into err, or as an error line where err is NULL. */
static void say(char *err, size_t errlen, const char *name, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void say(char *err, size_t errlen, const char *name, const char *fmt, ...)
{
    char line[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (err && errlen)
        snprintf(err, errlen, "%s", line);
    else
        uam_log(UAM_LOG_ERROR, "coverage", "%s: %s", name ? name : "coverage", line);
}

static uam_instrument *place(uam_machine *m, const char *name, uam_brick *target,
                             uam_cov_state *state, const cov_how *how, char *err, size_t errlen)
{
    if (err && errlen)
        err[0] = '\0';
    if (!m || !state || (!how->blocks && (!how->sites || !how->n))) {
        say(err, errlen, name, "no machine, no state or no site");
        return NULL;
    }
    uam_hart *th = target ? uam_brick_hart(target) : NULL;
    if (target && (!th || target->machine != m)) {
        say(err, errlen, name, "its target %s is not a hart of the machine",
            target->name ? target->name : "?");
        return NULL;
    }
    const uint32_t n = m->nharts;
    const uint32_t lo = th ? uam_hart_index(th) : 0, hi = th ? lo + 1 : n;
    for (uint32_t i = lo; i < hi; i++)
        if (uam_machine_cpu(m, i)->cov) {
            say(err, errlen, name, "hart %s has coverage already",
                uam_brick_name((uam_brick *)(void *)m->harts[i]));
            return NULL;
        }
    coverage *c = uam_instrument_new(m, name, sizeof(*c), &coverage_ops, target);
    if (!c) {
        say(err, errlen, name, "cannot place it (see the log)");
        return NULL;
    }
    c->nharts = n;
    c->state = calloc(n ? n : 1, sizeof(*c->state));
    c->copies = hi - lo > 1 ? calloc(hi - lo - 1, sizeof(*c->copies)) : NULL;
    if (!c->state || (hi - lo > 1 && !c->copies)) {
        uam_instrument_remove(&c->base);
        say(err, errlen, name, "out of memory");
        return NULL;
    }
    if (how->opts)
        state->contexts = how->opts->contexts;   /* before the copies are made */
    for (uint32_t i = lo; i < hi; i++) {
        uam_cov_state *s = state;
        if (i > lo) {
            s = &c->copies[i - lo - 1];
            *s = *state;
            uam_cov_reset_prev(s);
            s->last_pc = UAM_COV_NO_PC;
        }
        uam_exec *x = uam_machine_exec(m, i);
        uam_status st = !how->blocks ? uam_exec_set_coverage(x, how->sites, how->n, s, err, errlen)
                        : how->opts ? uam_exec_set_block_coverage_ex(x, s, how->opts)
                                    : uam_exec_set_block_coverage(x, s);
        if (st != UAM_OK) {
            if (!err || !errlen || !err[0])
                say(err, errlen, name, "the coverage state or options are not usable");
            uam_instrument_remove(&c->base);   /* off on the harts set so far */
            return NULL;
        }
        c->state[i] = s;
    }
    return &c->base;
}

uam_instrument *uam_coverage_create(uam_machine *m, const char *name, uam_brick *target,
                                    const uam_cov_site *sites, size_t n,
                                    uam_cov_state *state, char *err, size_t errlen)
{
    const cov_how how = { .sites = sites, .n = n };
    return place(m, name, target, state, &how, err, errlen);
}

uam_instrument *uam_coverage_create_blocks(uam_machine *m, const char *name,
                                           uam_brick *target, uam_cov_state *state,
                                           const uam_cov_block_opts *o)
{
    const cov_how how = { .opts = o, .blocks = true };
    return place(m, name, target, state, &how, NULL, 0);
}

uam_cov_state *uam_coverage_state(const uam_instrument *cov, unsigned i)
{
    if (!cov || cov->brick.type != &coverage_ops.brick)
        return NULL;
    const coverage *c = (const coverage *)(const void *)cov;
    return i < c->nharts ? c->state[i] : NULL;
}

uam_status uam_coverage_set_groups(uam_instrument *cov, const unsigned *group)
{
    if (!cov || cov->brick.type != &coverage_ops.brick || !group)
        return UAM_ERR_INVALID;
    const coverage *c = (const coverage *)(const void *)cov;
    for (uint32_t i = 0; i < c->nharts; i++)
        if (c->state[i])
            uam_exec_set_coverage_group(uam_machine_exec(cov->brick.machine, i), group[i]);
    return UAM_OK;
}

unsigned uam_cov_groups(uam_machine *m, uam_group_by by, const uam_hart *first,
                        unsigned *group)
{
    const unsigned n = uam_machine_nharts(m), none = UINT_MAX;
    unsigned groups = 0;
    for (unsigned i = 0; i < n; i++)
        group[i] = by == UAM_GROUP_BY_SHARED ? 0 : none;
    if (by == UAM_GROUP_BY_SHARED)
        return n ? 1 : 0;
    for (unsigned k = 0; k <= n; k++) {   /* first, then every hart */
        const uam_hart *of = k ? uam_machine_hart(m, k - 1) : first;
        if (!of || group[uam_hart_index(of)] != none)
            continue;
        for (unsigned i = 0; i < n; i++) {
            const uam_hart *h = uam_machine_hart(m, i);
            if (h == of || (by == UAM_GROUP_BY_ISA && uam_hart_isa(h) == uam_hart_isa(of)))
                group[i] = groups;
        }
        groups++;
    }
    return groups;
}
