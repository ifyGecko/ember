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

#include "uam/bus.h"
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

static uam_node_clock *as_node(uam_brick *b)
{
    return uam_node_of(UAM_CONTAINER_OF(b, uam_clock, brick));
}

/* The root's rate, which every node's rate in Hz is a fraction of. */
static uint64_t root_hz(const uam_clock *c) { return c->brick.machine->clock.hz; }

static void node_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const uam_node_clock *c = as_node(b);
    uint64_t num, den;
    uam_clock_rate(&c->clock, &num, &den);
    char t[256];
    snprintf(t, sizeof(t), "%s * %u / %u, %s; %llu/%llu Hz; now %llu", c->parent->brick.name,
             (unsigned)c->mul, (unsigned)c->div, !c->open ? "gated"
             : c->running ? "running" : "stopped by a gate above", (unsigned long long)num,
             (unsigned long long)den, (unsigned long long)uam_clock_now(&c->clock));
    line(ctx, t);
}

/* The fit rules of a node (REDESIGN 19.3), each refusal naming the node and the other
 * brick. */
static void node_fit(uam_brick *b, uam_fit *f)
{
    const uam_node_clock *c = as_node(b);
    uam_machine *m = b->machine;
    if (c->parent->brick.machine != m) {
        uam_fit_refuse(f, b, &c->parent->brick, "a clock node's parent is a clock of its own "
                       "machine");
        return;
    }
    uint64_t num, den;
    bool run;
    const uam_clock_why w = uam_clock_derive(&c->clock, NULL, m->clock.hz, &num, &den, &run);
    if (w != UAM_CLOCK_FITS) {
        uam_fit_refuse(f, b, w == UAM_CLOCK_CYCLE ? &c->parent->brick : &m->clock.brick,
                       "a clock node: %s", why_text(w));
        return;
    }
    for (uint32_t h = 0; !c->open && h < m->nharts; h++) {
        const uam_clock *hc = m->harts[h]->cpu->clock;
        if (hc && uam_clock_below(hc, &c->clock, NULL))
            uam_fit_refuse(f, b, &m->harts[h]->brick, "a clock node's gate is closed above the "
                           "clock a hart counts on");
    }
}

const uam_brick_type uam_clock_node_type = { .kind = UAM_KIND_CLOCK, .type = "clock-node",
                                             .fit = node_fit, .describe = node_describe };

static void cycle_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    node_describe(b, line, ctx);
    const uam_cycle_node *cc = uam_cycle_of(&as_node(b)->clock);
    char t[128];
    snprintf(t, sizeof(t), "its hart's time; %llu cycles skipped while it waited",
             (unsigned long long)cc->idle);
    line(ctx, t);
}

/* A node's fit rules, and a cycle clock's own (REDESIGN 19.3): exactly one hart counts on
 * it, and every hart of its machine counts on a cycle clock (the instruction clock follows
 * whichever hart runs and cannot stand beside a hart counting its own time); the cycle
 * clock of the first hart on one says so, once. */
static void cycle_fit(uam_brick *b, uam_fit *f)
{
    node_fit(b, f);
    const uam_clock *c = &as_node(b)->clock;
    uam_machine *m = b->machine;
    const uam_hart *first = NULL, *first_cycle = NULL;
    for (uint32_t h = 0; h < m->nharts; h++) {
        const uam_clock *hc = m->harts[h]->cpu->clock;
        if (!first_cycle && hc && uam_clock_is_cycle(hc))
            first_cycle = m->harts[h];
        if (hc != c)
            continue;
        if (first)
            uam_fit_refuse(f, b, &m->harts[h]->brick, "a cycle clock is counted on by one "
                           "hart, and %s counts on it too", first->name);
        else
            first = m->harts[h];
    }
    if (!first) {
        uam_fit_refuse(f, b, m->nharts ? &m->harts[0]->brick : NULL, "a cycle clock is counted "
                       "on by one hart (uam_hart_set_clock), and no hart does");
        return;
    }
    for (uint32_t h = 0; first == first_cycle && h < m->nharts; h++) {
        const uam_clock *hc = m->harts[h]->cpu->clock;
        if (!hc || !uam_clock_is_cycle(hc))
            uam_fit_refuse(f, b, &m->harts[h]->brick, "every hart of a machine counts on a "
                           "cycle clock, or none does, and %s counts on %s", m->harts[h]->name,
                           hc ? hc->brick.name : "none");
    }
}

const uam_brick_type uam_cycle_clock_type = { .kind = UAM_KIND_CLOCK, .type = "cycle-clock",
                                              .fit = cycle_fit, .describe = cycle_describe };

/* A node or a cycle clock (`type`, allocated `size` bytes, the node first) placed in m. */
static uam_clock *place_clock(uam_machine *m, const char *name, uam_clock *parent, uint32_t mul,
                              uint32_t div, const uam_brick_type *type, size_t size)
{
    const char *why = !m ? "no machine" : !parent ? "no parent clock"
                    : !mul || !div ? "a multiplier and a divider are at least 1"
                    : m->clock_nodes.n >= UINT16_MAX - 1 ? "too many clock nodes" : NULL;
    if (why) {
        uam_log(UAM_LOG_ERROR, "machine", "placing %s \"%s\": %s", type->type,
                name ? name : "", why);
        return NULL;
    }
    uam_clock_nodes *all = &m->clock_nodes;
    uam_node_clock **v = realloc(all->v, sizeof(*v) * (all->n + 1));
    uam_node_clock *c = calloc(1, size);
    char *nm = name ? strdup(name) : NULL;
    if (v)
        all->v = v;
    if (!v || !c || !nm) {
        uam_log(UAM_LOG_ERROR, "machine", "placing %s \"%s\": out of memory", type->type,
                name ? name : "");
        free(c);
        free(nm);
        return NULL;
    }
    *c = (uam_node_clock){ .clock = { .brick = { .type = type, .name = nm },
                                      .sched = &m->sched },
                           .parent = parent, .mul = mul, .div = div, .open = true,
                           .running = true, .num = 1, .den = 1, .name = nm, .all = all };
    if (uam_machine_place_brick(m, &c->clock.brick) != UAM_OK) {
        free(c);
        free(nm);
        return NULL;
    }
    all->v[all->n++] = c;
    c->index = (uint16_t)all->n;
    return &c->clock;
}

uam_clock *uam_clock_node(uam_machine *m, const char *name, uam_clock *parent, uint32_t mul,
                          uint32_t div)
{
    return place_clock(m, name, parent, mul, div, &uam_clock_node_type, sizeof(uam_node_clock));
}

uam_clock *uam_cycle_clock(uam_machine *m, const char *name, uam_clock *parent, uint32_t mul,
                           uint32_t div)
{
    return place_clock(m, name, parent, mul, div, &uam_cycle_clock_type,
                       sizeof(uam_cycle_node));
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
static uam_status node_try(uam_clock *cl, const uam_clock_try *tr, const char *what)
{
    uam_machine *m = cl ? cl->brick.machine : NULL;
    uam_machine_touch_(m);   /* a ratio, gate or parent set from outside a run: restore_changed */
    uam_node_clock *c = cl && uam_clock_is_node(cl) ? uam_node_of(cl) : NULL;
    const char *why = !cl ? "no clock" : !c ? "the root has no ratio, gate or parent (its rate is "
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
                m ? uam_machine_name(m) : "?", cl ? cl->brick.name : "?", what, why);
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
    for (uint32_t i = 0; i < m->clock_nodes.n; i++) {
        const uam_clock *y = &m->clock_nodes.v[i]->clock;
        if (!uam_clock_below(y, cl, NULL))
            continue;
        uint64_t num, den;
        bool run;
        const uam_clock_why w = uam_clock_derive(y, tr, m->clock.hz, &num, &den, &run);
        if (w != UAM_CLOCK_FITS) {
            uam_log(UAM_LOG_DEBUG, "machine", "%s/%s: %s: refused, %s %s", uam_machine_name(m),
                    cl->brick.name, what, y == cl ? "it:" : y->brick.name, why_text(w));
            return UAM_ERR_INVALID;
        }
    }
    for (uint32_t h = 0; h < m->nharts; h++) {
        const uam_clock *hc = m->harts[h]->cpu->clock;
        uint64_t num, den;
        bool run = true;
        if (hc && uam_clock_below(hc, cl, NULL)
            && uam_clock_derive(hc, tr, m->clock.hz, &num, &den, &run) == UAM_CLOCK_FITS && !run) {
            uam_log(UAM_LOG_DEBUG, "machine", "%s/%s: %s: refused, a gate would close above the "
                    "clock of %s", uam_machine_name(m), cl->brick.name, what, m->harts[h]->name);
            return UAM_ERR_INVALID;
        }
    }
    uam_machine_time_sync(m);   /* a change from a device: at the time of its access */
    uam_sched_change(&m->sched, c, tr, uam_sched_now(&m->sched));
    /* The hart on a cycle clock below took its epoch at its own time: the timeline follows
     * it under the new ratio from here, if it runs (else from its next run). */
    if (m->cycle && m->run.running && uam_clock_below(&m->cycle->node.clock, cl, NULL))
        uam_cycle_follow(&m->sched, m->cycle);
    harts_leave(m, cl);
    return UAM_OK;
}

/* c's settings as a try on it (nothing, the root's: node_try refuses them). */
static uam_clock_try as_set(uam_clock *c)
{
    if (!c || !uam_clock_is_node(c))
        return (uam_clock_try){ .x = c };
    const uam_node_clock *n = uam_node_of(c);
    return (uam_clock_try){ .x = c, .parent = n->parent, .mul = n->mul, .div = n->div,
                            .open = n->open };
}

uam_status uam_clock_node_set(uam_clock *c, uint32_t mul, uint32_t div)
{
    uam_clock_try tr = as_set(c);
    tr.mul = mul;
    tr.div = div;
    return node_try(c, &tr, "setting its ratio");
}

uam_status uam_clock_gate(uam_clock *c, bool running)
{
    uam_clock_try tr = as_set(c);
    tr.open = running;
    return node_try(c, &tr, running ? "opening its gate" : "closing its gate");
}

uam_status uam_clock_node_set_parent(uam_clock *c, uam_clock *parent)
{
    uam_clock_try tr = as_set(c);
    tr.parent = parent;
    return node_try(c, &tr, "setting its parent");
}

uam_clock *uam_clock_parent(const uam_clock *c)
{
    return uam_clock_is_node(c) ? uam_node_of(c)->parent : NULL;
}

void uam_clock_rate(const uam_clock *c, uint64_t *num, uint64_t *den)
{
    if (!uam_clock_is_node(c)) {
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
/* The most cycles one access can add to a hart of m inside an instruction: the sum of its
 * devices' declarations (uam_device_max_stall), saturated. */
static uint64_t stall_allowance(const uam_machine *m)
{
    uint64_t sum = 0;
    for (uint32_t i = 0; i < m->n_stall_decl; i++)
        sum = m->stall_decl[i].cycles > UINT64_MAX - sum ? UINT64_MAX : sum + m->stall_decl[i].cycles;
    return sum;
}

/* n accesses each with the allowance `allow`, saturated. */
static uint64_t allowed(uint64_t n, uint64_t allow)
{
    return n && allow > UINT64_MAX / n ? UINT64_MAX : n * allow;
}

static uint64_t sat_add(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }

/*
 * The most cycles one access of 2^i bytes of kind k (bus.h, UAM_BUS_CALLS_*) can add to a
 * hart of m (exec.h, bt.acc; REDESIGN 23.18). Each call into a device's op is one of its
 * accesses (uam_device_max_stall: its declaration bounds what one adds, the device's
 * timers' steals at the access among it), and every device's declaration once is
 * `allow`. An access whose calls are c_d into each declaring device d adds at most
 * allow + sum over the d it reaches of (c_d - 1) decl_d. One region serves it whole (c_d
 * at most uam_bus_dev_calls(d, 2^i, k)), or it is made a byte at a time (an access across
 * regions, a page-crossing one whose pages are apart: execops.h), each byte at most
 * uam_bus_dev_calls(d, 1, k) calls into one device; either way the sum is at most the
 * larger of max_d c_d(2^i) decl_d and 2^i max_d c_d(1) decl_d, less the smallest
 * declaration (one device is reached, its first call in `allow`). 0 where allow is.
 */
static void piece_allowances(const uam_machine *m, uint64_t allow, uint64_t acc[3][4])
{
    for (unsigned k = 0; k < 3; k++)
        for (unsigned i = 0; i < 4; i++) {
            const unsigned size = 1u << i;
            uint64_t whole = 0, byte = 0, dmin = UINT64_MAX;
            for (uint32_t j = 0; allow && j < m->n_stall_decl; j++) {
                const uint64_t d = m->stall_decl[j].cycles;
                if (!d)
                    continue;
                const uam_device_ops *o = uam_device_ops_of(m->stall_decl[j].dev);
                const uint64_t w = allowed(uam_bus_dev_calls(o, size, k), d);
                const uint64_t b = allowed(uam_bus_dev_calls(o, 1, k), d);
                whole = w > whole ? w : whole;
                byte = b > byte ? b : byte;
                dmin = d < dmin ? d : dmin;
            }
            const uint64_t most = allowed(size, byte) > whole ? allowed(size, byte) : whole;
            acc[k][i] = dmin == UINT64_MAX ? 0 : sat_add(allow, most - dmin);
        }
}

/* The most a read's or a write's acc of up to `widest` bytes (isa.h, widest_access; 0: 8). */
static uint64_t any_access(const uint64_t acc[3][4], unsigned widest)
{
    uint64_t most = 0;
    for (unsigned i = 0; i < 4 && (!widest || (1u << i) <= widest); i++)
        for (unsigned k = UAM_BUS_CALLS_READ; k <= UAM_BUS_CALLS_WRITE; k++)
            most = acc[k][i] > most ? acc[k][i] : most;
    return most;
}

void uam_machine_clocks_seal(uam_machine *m)
{
    uam_clock_nodes *all = &m->clock_nodes;
    if (!all->n)
        return;
    const uint64_t now = m->sched.icount ? uam_sched_now(&m->sched) : 0;
    (void)uam_sched_derive_all(all, m->clock.hz, NULL, NULL);
    for (uint32_t i = 0; i < all->n; i++) {
        all->v[i]->t0 = now;
        all->v[i]->c0 = 0;
    }
    /* A cycle clock: bound to its hart (fit found exactly one), its epoch at the hart's
     * time; the root becomes the timeline; the hart's blocks charge costs unless it is on
     * unit cost. With several harts (each on a cycle clock: fit) the harts keep time apart
     * (sched.h, `shared`) and m->cycle names the running hart's clock, the first's until
     * one runs. */
    for (uint32_t i = 0; i < all->n; i++) {
        if (!uam_clock_is_cycle(&all->v[i]->clock))
            continue;
        uam_cycle_node *cc = uam_cycle_of(&all->v[i]->clock);
        for (uint32_t h = 0; h < m->nharts; h++) {
            uam_hart *hart = m->harts[h];
            if (hart->cpu->clock != &cc->node.clock)
                continue;
            cc->cycles = &hart->cpu->cycles;
            cc->node.c0 = hart->cpu->cycles;
            hart->exec->b.costs = !hart->unit_cost;
            hart->exec->b.bus = hart->bus_timing;   /* refused but on cost (fit_rules) */
            /* its sample point, as its model was sealed (isa.h, irq_sample) */
            const uam_isa *isa = hart->cpu->isa;
            hart->exec->bt = (uam_bus_hart){
                .sample = hart->bus_timing && isa->irq_sample ? isa->irq_sample(hart->cpu) : 0,
                /* what its devices declared they can add to an access (uam_device_max_stall),
                 * and the cycles a steal halts it on (isa.h, steal_halts) */
                .allow = stall_allowance(m),
                .halts = (uint8_t)(hart->bus_timing && isa->steal_halts
                                   ? isa->steal_halts(hart->cpu) & UAM_STEAL_ANY : UAM_STEAL_ANY) };
            /* on a cost table, what an access the bus serves in pieces can add (each further
             * call into a declaring device its declaration; REDESIGN 23.18), and what an
             * entry can add (isa.h, entry_accesses: each of its accesses an access's of up to
             * the ISA's widest): an interrupt's, an exception's, and a reset's, which the
             * running hart masters for every hart it resets */
            uam_bus_hart *bt = &hart->exec->bt;
            if (hart->exec->b.costs && bt->allow) {
                piece_allowances(m, bt->allow, bt->acc);
                bt->any = any_access(bt->acc, isa->widest_access);
            }
            if (hart->exec->b.costs && bt->allow && isa->entry_accesses) {
                bt->entry = allowed(isa->entry_accesses(hart->cpu, UAM_ENTRY_IRQ), bt->any);
                bt->exc = allowed(isa->entry_accesses(hart->cpu, UAM_ENTRY_EXC), bt->any);
            }
            if (hart->exec->b.costs && bt->allow) {
                uint64_t r = 0;
                for (uint32_t k = 0; k < m->nharts; k++) {
                    const uam_cpu *ck = m->harts[k]->cpu;
                    const uint64_t n = ck->isa->entry_accesses
                                     ? ck->isa->entry_accesses(ck, UAM_ENTRY_RESET) : 0;
                    /* twice (machine.c), each an access of up to that hart's widest */
                    r = sat_add(r, allowed(2 * n, any_access(bt->acc, ck->isa->widest_access)));
                }
                bt->reset = r;
            }
            bt->boundary = bt->sample != 0 || bt->entry != 0;
            m->cycle = cc;
            if (m->nharts > 1) {
                cc->shared = true;
                cc->cur = &m->cycle;
            }
        }
    }
    if (m->cycle && m->nharts > 1)
        m->cycle = uam_cycle_of(m->harts[0]->cpu->clock);
    if (m->cycle)
        uam_machine_clock_timeline(m);
    uam_sched_retime(&m->sched);
}

void uam_machine_clocks_free(uam_machine *m)
{
    uam_clock_nodes *all = &m->clock_nodes;
    for (uint32_t i = 0; i < all->n; i++) {
        free(all->v[i]->name);
        free(all->v[i]);
    }
    free(all->v);
    all->v = NULL;
    all->n = 0;
}
