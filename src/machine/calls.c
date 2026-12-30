/*
 * calls.c - The instrument that answers calls (uam/calls.h): placing and removing it. What
 * asks it as the hart runs is exec/call.c.
 */
#include <string.h>

#include "uam/calls.h"
#include "uam/exec.h"
#include "uam/machine_core.h"

/* The ISA has call instructions: some that trap, or some its lifter offers. */
static bool has_calls(const uam_isa *isa) { return isa->call_of || isa->lifts_calls; }

static void calls_destroy(uam_brick *b)
{
    uam_calls *c = (uam_calls *)(void *)b;
    for (uint32_t i = c->lo; i < c->hi; i++) {
        uam_exec *x = uam_machine_exec(b->machine, i);
        for (uint32_t k = 0; k < x->call_subs.n; k++)
            if (x->call_subs.v[k].ctx == c && x->call_subs.v[k].id >= 0) {
                uam_subs_remove(&x->call_subs, x->call_subs.v[k].id);
                break;
            }
        uam_exec_calls_changed(x);
    }
}

static void calls_save(uam_brick *b, uam_state_writer *w)
{
    const uam_calls *c = (const uam_calls *)(void *)b;
    c->cfg.save(c->cfg.ctx, w);
}

static void calls_restore(uam_brick *b, uam_state_reader *r)
{
    uam_calls *c = (uam_calls *)(void *)b;
    c->cfg.restore(c->cfg.ctx, r);
}

/* By [uses_host][has save and restore]: a type without them has no record to name
 * (uam_instrument_save_as refuses it). */
static const uam_instrument_ops calls_ops[2][2] = {
    { { .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "calls", .flags = UAM_BRICK_ALTERING,
                   .destroy = calls_destroy } },
      { .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "calls", .flags = UAM_BRICK_ALTERING,
                   .destroy = calls_destroy, .save = calls_save, .restore = calls_restore } } },
    { { .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "calls-host",
                   .flags = UAM_BRICK_ALTERING | UAM_BRICK_NONDETERMINISTIC,
                   .destroy = calls_destroy } },
      { .brick = { .kind = UAM_KIND_INSTRUMENT, .type = "calls-host",
                   .flags = UAM_BRICK_ALTERING | UAM_BRICK_NONDETERMINISTIC,
                   .destroy = calls_destroy, .save = calls_save, .restore = calls_restore } } },
};

uam_instrument *uam_calls_create(uam_machine *m, const char *name, uam_brick *target,
                                 const uam_calls_config *cfg)
{
    const unsigned all = UAM_CALL_SYSTEM | UAM_CALL_BREAK | UAM_CALL_TRAP;
    const char *nm = name ? name : "?", *why = NULL;
    uint32_t lo = 0, hi = 0;
    if (!m || !uam_instrument_harts(m, target, &lo, &hi))
        why = "no machine, or a target that is not a hart of it";
    else if (!cfg || !cfg->fn)
        why = "no handler";
    else if (cfg->classes & ~all)
        why = "a class of calls that does not exist";
    else if (!cfg->save != !cfg->restore)
        why = "save and restore go together";
    if (why) {
        uam_log(UAM_LOG_ERROR, "machine", "calls %s: %s", nm, why);
        return NULL;
    }
    unsigned with = 0;
    for (uint32_t i = lo; i < hi; i++)
        with += has_calls(uam_hart_isa(uam_machine_hart(m, i)));
    if (!with) {
        if (target)
            uam_log(UAM_LOG_ERROR, "machine", "calls %s: %s (%s): its ISA has no call "
                    "instruction", nm, uam_brick_name(target), target->type->type);
        else
            uam_log(UAM_LOG_ERROR, "machine", "calls %s: machine %s has no hart whose ISA has "
                    "a call instruction", nm, uam_machine_name(m));
        return NULL;
    }
    uam_calls *c = uam_instrument_new(m, name, sizeof(*c),
                                      &calls_ops[cfg->uses_host][cfg->save != NULL], target);
    if (!c)
        return NULL;
    c->cfg = *cfg;
    if (!c->cfg.classes)
        c->cfg.classes = UAM_CALL_SYSTEM;
    c->lo = c->hi = lo;
    for (uint32_t i = lo; i < hi; i++) {
        uam_exec *x = uam_machine_exec(m, i);
        if (has_calls(x->cpu->isa) && uam_subs_add(&x->call_subs, NULL, NULL, c) < 0) {
            uam_log(UAM_LOG_ERROR, "machine", "calls %s: out of memory", nm);
            uam_instrument_remove(&c->base);   /* off the harts it is on so far */
            return NULL;
        }
        c->hi = i + 1;
        uam_exec_calls_changed(x);
    }
    return &c->base;
}

uint64_t uam_calls_answered(const uam_instrument *i)
{
    if (!i || i->brick.type->destroy != calls_destroy)
        return 0;
    return ((const uam_calls *)(const void *)i)->answered;
}
