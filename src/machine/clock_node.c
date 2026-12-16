/*
 * clock_node.c - Clock nodes (uam/clock.h, REDESIGN 19.3, 19.11): a clock derived from its
 * parent by a multiplier and a divider, behind a gate, on any machine; placed before
 * sealing, its ratio, gate and parent changed at any time. The arithmetic and the
 * rescale are the scheduler's (src/core/sched.c); here are the brick, its fit rules, and
 * the checks a change passes before it is carried out.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"

static const char *why_text(uam_clock_why w)
{
    switch (w) {
    case UAM_CLOCK_FITS:   return "fits";
    case UAM_CLOCK_CYCLE:  return "its parents form a cycle or leave its machine";
    case UAM_CLOCK_WIDE:   return "its ratio to the root or its rate in Hz needs more than 64 bits";
    case UAM_CLOCK_FASTER: return "it would run faster than the root";
    }
    return "?";
}

static uam_clock *as_node(uam_brick *b) { return UAM_CONTAINER_OF(b, uam_clock, brick); }

/* The root's rate, which every node's rate in Hz is a fraction of. */
static uint64_t root_hz(const uam_clock *c) { return c->brick.machine->clock.hz; }

static void node_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const uam_clock *c = as_node(b);
    uint64_t num, den;
    uam_clock_rate(c, &num, &den);
    char t[256];
    snprintf(t, sizeof(t), "%s * %u / %u, %s; %llu/%llu Hz; now %llu", c->parent->brick.name,
             (unsigned)c->mul, (unsigned)c->div, !c->open ? "gated"
             : c->running ? "running" : "stopped by a gate above", (unsigned long long)num,
             (unsigned long long)den, (unsigned long long)uam_clock_now(c));
    line(ctx, t);
}

/* The fit rules of a node (REDESIGN 19.3), each refusal naming the node and the other
 * brick. */
static void node_fit(uam_brick *b, uam_fit *f)
{
    const uam_clock *c = as_node(b);
    uam_machine *m = b->machine;
    if (c->parent->brick.machine != m) {
        uam_fit_refuse(f, b, &c->parent->brick, "a clock node's parent is a clock of its own "
                       "machine");
        return;
    }
    uint64_t num, den;
    bool run;
    const uam_clock_why w = uam_clock_derive(c, NULL, m->clock.hz, &num, &den, &run);
    if (w != UAM_CLOCK_FITS) {
        uam_fit_refuse(f, b, w == UAM_CLOCK_CYCLE ? &c->parent->brick : &m->clock.brick,
                       "a clock node: %s", why_text(w));
        return;
    }
    for (uint32_t h = 0; !c->open && h < m->nharts; h++) {
        const uam_clock *hc = m->harts[h]->cpu->clock;
        if (hc && uam_clock_below(hc, c, NULL))
            uam_fit_refuse(f, b, &m->harts[h]->brick, "a clock node's gate is closed above the "
                           "clock a hart counts on");
    }
}

static const uam_brick_type node_type = { .kind = UAM_KIND_CLOCK, .type = "clock-node",
                                          .fit = node_fit, .describe = node_describe };

uam_clock *uam_clock_node(uam_machine *m, const char *name, uam_clock *parent, uint32_t mul,
                          uint32_t div)
{
    const char *why = !m ? "no machine" : !parent ? "no parent clock"
                    : !mul || !div ? "a multiplier and a divider are at least 1"
                    : m->sched.n_nodes >= UINT16_MAX - 1 ? "too many clock nodes" : NULL;
    if (why) {
        uam_log(UAM_LOG_ERROR, "machine", "placing clock-node \"%s\": %s", name ? name : "", why);
        return NULL;
    }
    uam_clock **v = realloc(m->sched.nodes, sizeof(*v) * (m->sched.n_nodes + 1));
    uam_clock *c = calloc(1, sizeof(*c));
    char *nm = name ? strdup(name) : NULL;
    if (v)
        m->sched.nodes = v;
    if (!v || !c || !nm) {
        uam_log(UAM_LOG_ERROR, "machine", "placing clock-node \"%s\": out of memory",
                name ? name : "");
        free(c);
        free(nm);
        return NULL;
    }
    *c = (uam_clock){ .brick = { .type = &node_type, .name = nm }, .sched = &m->sched,
                      .parent = parent, .mul = mul, .div = div, .open = true, .running = true,
                      .num = 1, .den = 1, .name = nm };
    if (uam_machine_place_brick(m, &c->brick) != UAM_OK) {
        free(c);
        free(nm);
        return NULL;
    }
    m->sched.nodes[m->sched.n_nodes++] = c;
    c->index = (uint16_t)m->sched.n_nodes;
    return c;
}

/* Every hart whose clock is x or below it. */
static void harts_leave(uam_machine *m, const uam_clock *x)
{
    for (uint32_t h = 0; h < m->nharts; h++) {
        uam_cpu *cpu = m->harts[h]->cpu;
        if (cpu->clock && uam_clock_below(cpu->clock, x, NULL))
            uam_cpu_request_exit(cpu);
    }
}

/* Try setting `tr` on node c: before sealing it is recorded (sealing checks it), after
 * sealing it is checked and carried out at the timeline's now, or refused. */
static uam_status node_try(uam_clock *c, const uam_clock_try *tr, const char *what)
{
    uam_machine *m = c ? c->brick.machine : NULL;
    const char *why = !c ? "no clock" : !c->parent ? "the root has no ratio, gate or parent (its rate is "
                      "uam_clock_set_hz's)"
                    : !tr->parent ? "no parent clock"
                    : !tr->mul || !tr->div ? "a multiplier and a divider are at least 1" : NULL;
    const bool sealed = m && uam_world_sealed(m->world);
    if (!why && m && uam_world_closed(m->world) && !sealed)
        why = "the world was refused at sealing";
    if (!why && sealed && tr->parent->brick.machine != m)
        why = "its parent is a clock of another machine";
    if (why) {
        uam_log(sealed ? UAM_LOG_DEBUG : UAM_LOG_ERROR, "machine", "%s/%s: %s: %s",
                m ? uam_machine_name(m) : "?", c ? c->brick.name : "?", what, why);
        return UAM_ERR_INVALID;
    }
    if (tr->parent == c->parent && tr->mul == c->mul && tr->div == c->div && tr->open == c->open)
        return UAM_OK;   /* nothing changes: no epoch, the cycle in progress goes on */
    if (!sealed) {
        c->parent = (uam_clock *)tr->parent;
        c->mul = tr->mul;
        c->div = tr->div;
        c->open = tr->open;
        return UAM_OK;
    }
    /* Every clock below c as it would be, and every hart's clock below c. */
    for (uint32_t i = 0; i < m->sched.n_nodes; i++) {
        const uam_clock *y = m->sched.nodes[i];
        if (!uam_clock_below(y, c, NULL))
            continue;
        uint64_t num, den;
        bool run;
        const uam_clock_why w = uam_clock_derive(y, tr, m->clock.hz, &num, &den, &run);
        if (w != UAM_CLOCK_FITS) {
            uam_log(UAM_LOG_DEBUG, "machine", "%s/%s: %s: refused, %s %s", uam_machine_name(m),
                    c->brick.name, what, y == c ? "it:" : y->brick.name, why_text(w));
            return UAM_ERR_INVALID;
        }
    }
    for (uint32_t h = 0; h < m->nharts; h++) {
        const uam_clock *hc = m->harts[h]->cpu->clock;
        uint64_t num, den;
        bool run = true;
        if (hc && uam_clock_below(hc, c, NULL)
            && uam_clock_derive(hc, tr, m->clock.hz, &num, &den, &run) == UAM_CLOCK_FITS && !run) {
            uam_log(UAM_LOG_DEBUG, "machine", "%s/%s: %s: refused, a gate would close above the "
                    "clock of %s", uam_machine_name(m), c->brick.name, what, m->harts[h]->name);
            return UAM_ERR_INVALID;
        }
    }
    uam_sched_change(&m->sched, c, tr, uam_sched_now(&m->sched));
    harts_leave(m, c);
    return UAM_OK;
}

uam_status uam_clock_node_set(uam_clock *c, uint32_t mul, uint32_t div)
{
    const uam_clock_try tr = { .x = c, .parent = c ? c->parent : NULL, .mul = mul, .div = div,
                               .open = c && c->open };
    return node_try(c, &tr, "setting its ratio");
}

uam_status uam_clock_gate(uam_clock *c, bool running)
{
    const uam_clock_try tr = { .x = c, .parent = c ? c->parent : NULL, .mul = c ? c->mul : 0,
                               .div = c ? c->div : 0, .open = running };
    return node_try(c, &tr, running ? "opening its gate" : "closing its gate");
}

uam_status uam_clock_node_set_parent(uam_clock *c, uam_clock *parent)
{
    const uam_clock_try tr = { .x = c, .parent = parent, .mul = c ? c->mul : 0,
                               .div = c ? c->div : 0, .open = c && c->open };
    return node_try(c, &tr, "setting its parent");
}

uam_clock *uam_clock_parent(const uam_clock *c) { return c->parent; }

void uam_clock_rate(const uam_clock *c, uint64_t *num, uint64_t *den)
{
    if (!c->parent) {
        *num = c->hz;
        *den = 1;
        return;
    }
    const uint64_t hz = root_hz(c);
    uint64_t rn, rd;
    bool run;
    if (uam_clock_derive(c, NULL, hz, &rn, &rd, &run) != UAM_CLOCK_FITS) {
        *num = 0;
        *den = 1;
        return;
    }
    uint64_t a = hz, b = rd;          /* gcd(hz, rd): the rate's terms reduced */
    while (b) {
        const uint64_t t = a % b;
        a = b;
        b = t;
    }
    *num = hz / a * rn;               /* fits: uam_clock_derive checked it */
    *den = rd / a;
}

/* Sealing, once every join is carried out and before any brick's seal op: every node's
 * ratio derived (fit has checked each), its epoch at the timeline's now with count 0, and
 * a timer armed on a node before it moved to its deadline. */
void uam_machine_clocks_seal(uam_machine *m)
{
    if (!m->sched.n_nodes)
        return;
    const uint64_t now = m->sched.icount ? uam_sched_now(&m->sched) : 0;
    (void)uam_sched_derive_all(&m->sched, m->clock.hz, NULL, NULL);
    for (uint32_t i = 0; i < m->sched.n_nodes; i++) {
        m->sched.nodes[i]->t0 = now;
        m->sched.nodes[i]->c0 = 0;
    }
    uam_sched_retime(&m->sched);
}

void uam_machine_clocks_free(uam_machine *m)
{
    for (uint32_t i = 0; i < m->sched.n_nodes; i++) {
        free(m->sched.nodes[i]->name);
        free(m->sched.nodes[i]);
    }
    free(m->sched.nodes);
    m->sched.nodes = NULL;
    m->sched.n_nodes = 0;
}
