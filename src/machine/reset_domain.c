/*
 * reset_domain.c - Reset domains (uam/machine.h), and the machine's resets as the guest
 * requests them: the run state's reset handler, and a reset performed at once.
 *
 * Which domain a brick is under is its recorded join (seal.c, UAM_JOIN_DOMAIN): the
 * joins stay in the machine once carried out, so the domain reads them and keeps no list
 * of its own. A reset walks the machine's bricks in the order placed; it is rare, and
 * nothing of it is on a run's way between blocks.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"

typedef struct reset_domain {
    uam_brick brick;
    bool      pending;   /* its reset requested and not yet performed */
    bool      covered;   /* while requests are performed: a domain above it is requested */
    char      name[];
} reset_domain;

static void domain_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx);

static const uam_brick_type domain_type = { .kind = UAM_KIND_MACHINE, .type = "reset-domain",
                                            .describe = domain_describe };

bool uam_brick_is_reset_domain(const uam_brick *b) { return b && b->type == &domain_type; }

static reset_domain *as_domain(const uam_brick *b)
{
    return uam_brick_is_reset_domain(b) ? (reset_domain *)(void *)b : NULL;
}

uam_brick *uam_reset_domain_of(const uam_brick *b)
{
    const uam_machine *m = b ? b->machine : NULL;
    for (uint32_t k = 0; m && k < m->n_joins; k++)
        if (m->joins[k].kind == UAM_JOIN_DOMAIN && m->joins[k].from == b)
            return m->joins[k].domain;
    return NULL;
}

uam_brick *uam_reset_domain_member(const uam_brick *domain, unsigned i)
{
    if (!as_domain(domain) || !domain->machine)
        return NULL;
    for (uam_brick *b = domain->machine->bricks; b; b = b->next)
        if (uam_reset_domain_of(b) == domain && !i--)
            return b;
    return NULL;
}

/* Whether brick b is under domain d: put under it, or under a domain below it. The walk
 * is bounded: domains that nest in a cycle are refused at sealing. */
static bool under(const uam_machine *m, const uam_brick *b, const uam_brick *d)
{
    uint32_t steps = 0;
    for (const uam_brick *x = uam_reset_domain_of(b); x && steps <= m->n_joins;
         x = uam_reset_domain_of(x), steps++)
        if (x == d)
            return true;
    return false;
}

/* "under blk; hart1 uart1 sub" */
static void domain_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const reset_domain *d = as_domain(b);
    const uam_brick *up = uam_reset_domain_of(b);
    char t[512];
    size_t n = (size_t)snprintf(t, sizeof(t), "under %s; members:", up ? up->name : "the machine");
    unsigned count = 0;
    for (uam_brick *x; n < sizeof(t) && (x = uam_reset_domain_member(b, count)); count++)
        n += (size_t)snprintf(t + n, sizeof(t) - n, " %s", x->name);
    if (!count && n < sizeof(t))
        snprintf(t + n, sizeof(t) - n, " none");
    line(ctx, t);
    if (d->pending)
        line(ctx, "its reset is requested");
}

/* Its state: whether its reset is requested (a request made between a device access and
 * the next block, saved by a snapshot taken there). */
static void domain_save(void *ctx, uam_state_writer *w)
{
    uam_state_put_bool(w, ((const reset_domain *)ctx)->pending);
}

static void domain_restore(void *ctx, uam_state_reader *r)
{
    ((reset_domain *)ctx)->pending = uam_state_get_bool(r);
}

void uam_reset_domain_pulse(uam_brick *b)
{
    reset_domain *d = as_domain(b);
    if (!d || !d->brick.machine || d->brick.machine->restoring)   /* (a restore asks for none: state.h) */
        return;
    uam_machine_touch_(d->brick.machine);
    d->pending = true;
    uam_run_request_reset(&d->brick.machine->run, UAM_RESET_DOMAIN);
}

/* Its "reset" input: the sink sees changes only (signal.h), so a high level is a rising
 * edge. */
static void domain_sink(void *ctx, unsigned input, int level)
{
    (void)input;
    if (level)
        uam_reset_domain_pulse(&((reset_domain *)ctx)->brick);
}

uam_brick *uam_reset_domain(uam_machine *m, const char *name, uam_brick *parent)
{
    if (!m)
        return NULL;
    if (parent && !as_domain(parent)) {
        uam_log(UAM_LOG_ERROR, "machine", "placing reset-domain \"%s\" in %s: its parent %s is "
                "a %s, not a reset domain", name ? name : "", uam_machine_name(m),
                parent->name ? parent->name : "?",
                parent->type->type ? parent->type->type : uam_kind_name(parent->type->kind));
        return NULL;
    }
    const size_t len = name ? strlen(name) + 1 : 1;
    reset_domain *d = calloc(1, sizeof(*d) + len);
    if (!d) {
        uam_log(UAM_LOG_ERROR, "machine", "placing reset-domain \"%s\" in %s: out of memory",
                name ? name : "", uam_machine_name(m));
        return NULL;
    }
    if (name)
        memcpy(d->name, name, len);
    d->brick = (uam_brick){ .type = &domain_type, .name = d->name };
    if (uam_machine_place_brick(m, &d->brick) != UAM_OK) {
        free(d);
        return NULL;
    }
    /* Placed, the domain is the machine's, freed with it, whatever fails below. */
    uam_line_in(&d->brick, "reset", domain_sink, d, 0);
    char key[300];
    snprintf(key, sizeof(key), "reset-domain/%s", d->name);
    if (uam_machine_add_state(m, key, domain_save, domain_restore, d) != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "machine", "placing reset-domain \"%s\" in %s: its state cannot "
                "be registered", d->name, uam_machine_name(m));
        return NULL;
    }
    if (parent && uam_reset_domain_add(parent, &d->brick) != UAM_OK)
        return NULL;
    return &d->brick;
}

void uam_reset_domain_free(uam_brick *b) { free(as_domain(b)); }

/* ---- resets --------------------------------------------------------------------------- */

static void call_hooks(uam_machine *m, uam_reset_kind kind, uam_brick *domain)
{
    if (!m->reset_hooks.live)
        return;
    uam_subs *l = &m->reset_hooks;
    for (uint32_t i = 0, n = uam_subs_begin(l); i < n; i++) {
        uam_sub e;
        if (uam_subs_at(l, i, &e))
            ((uam_machine_reset_hook)e.fn)(m, kind, domain, e.ctx);
    }
    uam_subs_end(l);
}

/* Every device and hart under domain d, in the order placed. */
static void domain_reset(uam_machine *m, uam_brick *d)
{
    for (uam_brick *b = m->bricks; b; b = b->next) {
        const uam_kind kind = b->type->kind;
        if ((kind != UAM_KIND_DEVICE && kind != UAM_KIND_HART) || !under(m, b, d)
            || uam_brick_parked(b))
            continue;
        uam_hart *h = uam_brick_hart(b);
        if (h)
            uam_hart_cpu_reset(h);
        else if (b->type->reset)
            b->type->reset(b, UAM_RESET_DOMAIN);
    }
}

void uam_machine_reset_now(uam_machine *m, uam_reset_kind kind, uam_brick *domain)
{
    m->snap_touched = true;
    call_hooks(m, kind, kind == UAM_RESET_DOMAIN ? domain : NULL);
    if (kind == UAM_RESET_SYSTEM) {
        uam_machine_reset(m, m->reset_pc);
    } else if (kind == UAM_RESET_CPU) {
        for (uint32_t i = 0; i < m->nharts; i++)
            uam_hart_cpu_reset(m->harts[i]);
    } else {
        domain_reset(m, domain);
    }
}

void uam_machine_reset_requested(uam_machine *m, uam_reset_kind kind)
{
    /* A system reset resets what every domain requested would. */
    if (kind == UAM_RESET_SYSTEM) {
        for (uam_brick *b = m->bricks; b; b = b->next)
            if (as_domain(b))
                as_domain(b)->pending = false;
        uam_machine_reset_now(m, UAM_RESET_SYSTEM, NULL);
        return;
    }
    if (kind == UAM_RESET_CPU)
        uam_machine_reset_now(m, UAM_RESET_CPU, NULL);
    /* The domains requested, in the order placed, but one inside another requested. */
    for (uam_brick *b = m->bricks; b; b = b->next) {
        reset_domain *d = as_domain(b);
        if (!d || !d->pending)
            continue;
        d->covered = false;
        uint32_t steps = 0;
        for (const uam_brick *x = uam_reset_domain_of(b); x && steps <= m->n_joins && !d->covered;
             x = uam_reset_domain_of(x), steps++)
            d->covered = as_domain(x) && as_domain(x)->pending;
    }
    for (uam_brick *b = m->bricks; b; b = b->next) {
        reset_domain *d = as_domain(b);
        if (!d || !d->pending)
            continue;
        d->pending = false;   /* a hook that requests it again gets another reset */
        if (!d->covered)
            uam_machine_reset_now(m, UAM_RESET_DOMAIN, b);
    }
}

uam_status uam_machine_perform_reset(uam_machine *m, uam_reset_kind kind, uam_brick *domain)
{
    if (!uam_world_sealed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "resetting %s: its world is not sealed",
                uam_machine_name(m));
        return UAM_ERR_INVALID;
    }
    if (uam_machine_reset_refused(m))
        return UAM_ERR_INVALID;
    if (kind == UAM_RESET_DOMAIN && (!as_domain(domain) || domain->machine != m)) {
        uam_log(UAM_LOG_ERROR, "machine", "resetting a domain of %s: %s is not one",
                uam_machine_name(m), domain && domain->name ? domain->name : "no brick");
        return UAM_ERR_INVALID;
    }
    uam_machine_reset_now(m, kind, domain);
    return UAM_OK;
}
