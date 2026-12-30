/*
 * change.c - How a change of what is in a slot or a drive is asked for, in the run and from
 * outside it, and when it is made (uam/change.h).
 */
#include <stdio.h>
#include <string.h>

#include "uam/change.h"

static void make_fire(void *ctx)
{
    uam_change *c = ctx;
    c->pending = false;   /* a request made while the change runs is a new one */
    c->ops->make(c, c->want);
}

/* The change asked for from outside enters: the last thing of its tick, as live input under a
 * recorder does; under one it is written to the log. */
static void in_fire(void *ctx)
{
    uam_change *c = ctx;
    const uint32_t want = c->in_want;
    const uint64_t at = c->in_t.when;
    c->ops->make(c, want);
    if (c->m->world->rec)
        uam_record_change_(c, at, want);
}

void uam_change_init(uam_change *c, uam_machine *m, const uam_change_ops *ops, const char *name)
{
    *c = (uam_change){ .ops = ops, .m = m, .name = name };
    uam_timer_init(&c->t, make_fire, c);
    uam_timer_init(&c->in_t, in_fire, c);
    c->in_t.host = true;   /* input: no snapshot holds it, no other timer's rank counts it */
    c->in_t.order = UAM_TIMER_ORDER_INPUT;
    uam_change **at = &m->changes;
    while (*at)
        at = &(*at)->next;
    *at = c;
}

void uam_change_fini(uam_change *c)
{
    uam_clock_cancel(&c->m->clock, &c->t);
    c->pending = false;
    uam_change_forget(c);
    for (uam_change **at = &c->m->changes; *at; at = &(*at)->next)
        if (*at == c) {
            *at = c->next;
            break;
        }
}

uint32_t uam_change_find(const uam_change *c, const char *name)
{
    const char *n;
    for (uint32_t k = 1; name && (n = c->ops->name(c, k)); k++)
        if (!strcmp(n, name))
            return k;
    return 0;
}

void uam_change_unknown(const uam_change *c, const char *what)
{
    char list[256] = "";
    size_t n = 0;
    const char *name;
    for (uint32_t k = 1; n < sizeof(list) && (name = c->ops->name(c, k)); k++)
        n += (size_t)snprintf(list + n, sizeof(list) - n, "%s%s", k > 1 ? ", " : "", name);
    uam_log(UAM_LOG_ERROR, "machine", "%s: %s is not one of its %s (%s)", c->name,
            what ? what : "none", c->ops->items, *list ? list : "it has none");
}

/* Sealed, or the reason logged. */
static bool sealed(const uam_change *c, const char *what)
{
    if (uam_world_sealed(c->m->world))
        return true;
    uam_log(UAM_LOG_ERROR, "machine", "%s: a %s before the world is sealed (%s says what is in "
            "at power-on)", c->name, what, c->ops->at_power_on);
    return false;
}

uam_status uam_change_request(uam_change *c, uint32_t k, uint64_t when)
{
    if (!sealed(c, "request"))
        return UAM_ERR_INVALID;
    uam_clock *clk = &c->m->clock;
    /* (in rounds the clock stands at the hart furthest on: a timer's callback is at its own) */
    const uint64_t now = uam_sched_due_now(&c->m->sched, uam_clock_now(clk));
    c->want = k;
    c->pending = true;
    uam_machine_touch_(c->m);
    uam_clock_arm(clk, &c->t, when > now ? when : now + 1);
    return UAM_OK;
}

/* ---- from outside -------------------------------------------------------------------------- */

static void in_arm(uam_change *c)
{
    c->in_waits = false;
    uam_clock_arm(&c->m->clock, &c->in_t, uam_clock_now(&c->m->clock) + 1);
}

uam_status uam_change_outside(uam_change *c, uint32_t k)
{
    uam_machine *m = c->m;
    uam_world *w = m->world;
    if (!sealed(c, "change"))
        return UAM_ERR_INVALID;
    if (w->runner && w->runner->thr) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: a change from outside on threads is refused, as "
                "live input is (REDESIGN 25.9: the turn runner takes it)", c->name);
        return UAM_ERR_ILLEGAL;
    }
    char why[200];
    if (w->rec && uam_record_no_input_(m, why, sizeof(why))) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: a change from outside is refused: %s", c->name,
                why);
        return UAM_ERR_ILLEGAL;
    }
    c->in_want = k;
    uam_machine_touch_(m);   /* a restore drops it, so it must reach this machine */
    if (w->n > 1)
        m->run.host_input = true;   /* as a console's: its idle, or the world's runner, looks */
    if (uam_world_machine_parked_(m))
        c->in_waits = true;   /* its time stands behind the others': woken first */
    else if (!c->in_t.armed)
        in_arm(c);
    return UAM_OK;
}

bool uam_change_asked(const uam_change *c, uint32_t *k, uint64_t *when)
{
    if (!c->in_waits && !c->in_t.armed)
        return false;
    if (k)
        *k = c->in_want;
    if (when)
        *when = c->in_waits ? UINT64_MAX : c->in_t.when;
    return true;
}

void uam_change_forget(uam_change *c)
{
    uam_clock_cancel(&c->m->clock, &c->in_t);
    c->in_waits = false;
}

bool uam_machine_changes_wait_(const uam_machine *m)
{
    for (const uam_change *c = m->changes; c; c = c->next)
        if (c->in_waits)
            return true;
    return uam_machine_tools_wait_(m);
}

void uam_machine_changes_woken_(uam_machine *m)
{
    for (uam_change *c = m->changes; c; c = c->next)
        if (c->in_waits)
            in_arm(c);
    uam_machine_tools_woken_(m);
}

/* ---- the record ------------------------------------------------------------------------------ */

void uam_change_save(const uam_change *c, uam_state_writer *w)
{
    uam_state_put_bool(w, c->pending);
    uam_state_put_u32(w, c->want);
    uam_state_put_timer(w, &c->t);
}

void uam_change_restore(uam_change *c, uam_state_reader *r, uint32_t n)
{
    uam_change_forget(c);   /* asked of the run that is undone */
    const bool pending = uam_state_get_bool(r);
    const uint32_t want = uam_state_get_u32(r);
    if (uam_state_ok(r) && want > n) {
        uam_state_fail(r, "%s %u of %u", c->ops->item, (unsigned)want, (unsigned)n);
        return;
    }
    c->pending = pending;
    c->want = want;
    uam_state_get_timer(r, &c->t);
}
