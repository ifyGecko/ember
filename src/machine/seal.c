/*
 * seal.c - What joins two bricks, recorded and carried out when the world is sealed
 * (uam/world.h): mapping a device, the unmapped fallback, a device's clock, a wire between
 * line ends, a port between port ends, a brick put under a reset domain; sealing's phases;
 * fit (uam/brick.h) and what a tool requires of a world.
 */
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/backend.h"
#include "uam/machine_core.h"
#include "uam/slot.h"
#include "uam/name.h"
#include "uam/stepped.h"

struct uam_fit {
    uam_world   *w;
    uam_machine *m;          /* the machine of the brick being fitted; NULL: none */
    unsigned     refusals;
};

/* ---- names in lines -------------------------------------------------------------------- */

/* snprintf for a line that may be cut: a text longer than the buffer ends where the buffer
 * does, which these lines take (names and paths are short in practice). */
static void cut_printf(char *buf, size_t n, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

static void cut_printf(char *buf, size_t n, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, n, fmt, ap);
    va_end(ap);
}

const char *uam_brick_path(const uam_brick *b, char *buf, size_t n)
{
    if (b->machine)
        snprintf(buf, n, "%s/%s", uam_machine_name(b->machine), b->name ? b->name : "");
    else
        snprintf(buf, n, "/%s", b->name ? b->name : "");   /* a brick of the world */
    return buf;
}

/* "main/uart0 (16550a-uart)" */
static const char *brick_text(const uam_brick *b, char *buf, size_t n)
{
    char path[160];
    cut_printf(buf, n, "%s (%s)", uam_brick_path(b, path, sizeof(path)),
               b->type->type ? b->type->type : uam_kind_name(b->type->kind));
    return buf;
}

static const char *machine_text(const uam_machine *m, char *buf, size_t n)
{
    snprintf(buf, n, "%s (machine)", uam_machine_name(m));
    return buf;
}

/* Why the world takes nothing more, for a refusal's line. */
static const char *closed_why(const uam_world *w)
{
    return w->phase == UAM_SEAL_REFUSED ? "the world's sealing failed" : "the world is sealed";
}

/* One refusal: an error line, "fit: WHO and OTHER: REASON", and the first of a check kept
 * as the world's fit error. */
static void refuse_text(uam_world *w, unsigned *count, const char *who, const char *other,
                        const char *reason)
{
    char line[sizeof(w->fit_error)];
    if (other)
        cut_printf(line, sizeof(line), "%s and %s: %s", who, other, reason);
    else
        cut_printf(line, sizeof(line), "%s: %s", who, reason);
    uam_log(UAM_LOG_ERROR, "fit", "%s", line);
    if (!*count)
        snprintf(w->fit_error, sizeof(w->fit_error), "%s", line);
    (*count)++;
}

/* ---- fit ------------------------------------------------------------------------------- */

uam_brick *uam_fit_next(uam_fit *f, uam_brick *after, uam_kind kind)
{
    if (!f->m)
        return NULL;
    for (uam_brick *b = after ? after->next : f->m->bricks; b; b = b->next)
        if (b->type->kind == kind)
            return b;
    return NULL;
}

uam_brick *uam_fit_world_next(uam_fit *f, uam_brick *after, uam_kind kind)
{
    uam_world *w = f->w;
    unsigned i = 0;
    uam_brick *b = NULL;
    if (after) {
        while (i < w->n && w->machines[i] != after->machine)
            i++;
        b = after->next;
    } else if (w->n) {
        b = w->machines[0]->bricks;
    }
    while (i < w->n) {
        for (; b; b = b->next)
            if (b->type->kind == kind)
                return b;
        if (++i < w->n)
            b = w->machines[i]->bricks;
    }
    return NULL;
}

/* The two bricks a join joins: the brick it starts at (a device, the brick of a wire's
 * output or of a port's needing end), and the space, the clock, the brick of a wire's
 * input or of a port's offering end. */
static bool join_joins(const uam_join *j, const uam_brick *a, const uam_brick *b)
{
    const uam_brick *x = j->from, *y = NULL;
    switch (j->kind) {
    case UAM_JOIN_MAP:
    case UAM_JOIN_UNMAPPED: y = &j->space->brick; break;
    case UAM_JOIN_CLOCK:    y = &j->clock->brick; break;
    case UAM_JOIN_LINE:     y = j->in->brick; break;
    case UAM_JOIN_PORT:     y = j->offer->brick; break;
    case UAM_JOIN_DOMAIN:   y = j->domain; break;
    }
    return x && y && ((x == a && y == b) || (x == b && y == a));
}

bool uam_fit_joined(uam_fit *f, const uam_brick *a, const uam_brick *b)
{
    for (unsigned i = 0; a && b && i < f->w->n; i++) {
        const uam_machine *m = f->w->machines[i];
        for (uint32_t k = 0; k < m->n_joins; k++)
            if (join_joins(&m->joins[k], a, b))
                return true;
    }
    return false;
}

void uam_fit_refuse(uam_fit *f, const uam_brick *who, const uam_brick *other, const char *fmt, ...)
{
    char reason[256], a[200], b[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(reason, sizeof(reason), fmt, ap);
    va_end(ap);
    refuse_text(f->w, &f->refusals, who ? brick_text(who, a, sizeof(a)) : "the world",
                other ? brick_text(other, b, sizeof(b)) : NULL, reason);
}

/* What a tool needs (enum uam_world_need), each that does not hold refused. */
static void check_needs(uam_world *w, unsigned needs, const char *who, unsigned *count)
{
    char a[200], reason[256];
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        for (uint32_t k = 0; needs & UAM_NEED_RESTORABLE && k < m->n_unrestorable; k++) {
            const char *remedy;
            const char *what = uam_machine_unrestorable(m, k, &remedy);
            snprintf(reason, sizeof(reason), "%s, which a snapshot restore does not undo: %s",
                     what, remedy);
            refuse_text(w, count, machine_text(m, a, sizeof(a)), who, reason);
        }
        for (uam_brick *br = m->bricks; br; br = br->next) {
            const uam_brick_type *t = br->type;
            if (needs & UAM_NEED_DETERMINISTIC && t->flags & UAM_BRICK_NONDETERMINISTIC)
                refuse_text(w, count, brick_text(br, a, sizeof(a)), who,
                            "is nondeterministic, and determinism is needed");
            /* The harts, the space and the clock are saved by the machine itself. */
            if (needs & UAM_NEED_SNAPSHOT && t->kind == UAM_KIND_DEVICE
                && !(t->flags & UAM_BRICK_STATELESS) && !(t->save && t->restore))
                refuse_text(w, count, brick_text(br, a, sizeof(a)), who,
                            "has no save/restore; implement them (uam/state.h) or mark it "
                            "UAM_BRICK_STATELESS");
        }
        /* its altering instruments too: what they do is part of the run (calls.h) */
        for (uint32_t k = 0; needs & UAM_NEED_DETERMINISTIC && k < m->n_instr; k++)
            if (uam_instrument_unrepeatable(m->instr[k].i))
                refuse_text(w, count, brick_text(&m->instr[k].i->brick, a, sizeof(a)), who,
                            "is nondeterministic, and determinism is needed");
    }
    /* The stepped interpreter is a test executor (stepped.h): no tool takes it. */
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        for (uint32_t h = 0; h < m->nharts; h++)
            if (m->harts[h]->stepped)
                refuse_text(w, count, brick_text(&m->harts[h]->brick, a, sizeof(a)), who,
                            "is placed with the stepped interpreter (uam_hart_set_stepped), a "
                            "test executor, which no tool takes");
    }
    if (needs & UAM_NEED_ONE_THREAD && w->runner && w->runner->thr) {
        snprintf(reason, sizeof(reason), "runs the world's machines on several host threads, "
                 "which %s does not take (REDESIGN 22.9: the turn runner gives the same "
                 "result)", who);
        refuse_text(w, count, brick_text(&w->runner->brick, a, sizeof(a)), who, reason);
    }
    /* The world's backends a device of a machine took: a live stream's input comes from
     * the host as the machine runs. */
    for (uam_brick *br = w->own; needs & UAM_NEED_DETERMINISTIC && br; br = br->next) {
        const uam_backend *be = uam_brick_backend(br);
        if (!be || !be->taker || !be->taker->machine || !uam_backend_live(be))
            continue;
        char t[160];
        snprintf(reason, sizeof(reason), "is live (its input comes from the host as it runs), "
                 "taken by %.140s, and determinism is needed", brick_text(be->taker, t, sizeof(t)));
        refuse_text(w, count, brick_text(br, a, sizeof(a)), who, reason);
    }
}

uam_status uam_world_require(uam_world *w, unsigned needs, const char *who)
{
    unsigned count = 0;
    who = who ? who : "a tool";
    check_needs(w, needs, who, &count);
    if (w->phase == UAM_SEAL_OPEN) {
        uam_world_need_rec *n = realloc(w->needs, sizeof(*n) * (w->n_needs + 1));
        if (!n)
            return UAM_ERR_NOMEM;
        w->needs = n;
        w->needs[w->n_needs++] = (uam_world_need_rec){ .needs = needs, .who = who };
    }
    return count ? UAM_ERR_INVALID : UAM_OK;
}

const char *uam_world_fit_error(const uam_world *w)
{
    return w->fit_error[0] ? w->fit_error : NULL;
}

static bool overlap(uint64_t a, uint64_t an, uint64_t b, uint64_t bn)
{
    return a <= b + bn - 1 && b <= a + an - 1;
}

/* A wire's refusal: "fit: main/uart0:irq and main/plic:in10: REASON". */
static void refuse_wire(uam_fit *f, const uam_line *a, const uam_line *b, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void refuse_wire(uam_fit *f, const uam_line *a, const uam_line *b, const char *fmt, ...)
{
    char reason[256], x[200], y[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(reason, sizeof(reason), fmt, ap);
    va_end(ap);
    refuse_text(f->w, &f->refusals, uam_line_world_path(a, x, sizeof(x)),
                uam_line_world_path(b, y, sizeof(y)), reason);
}

/* Cross wire k of machine m (recorded in the machine of its output): into an input of
 * another machine, the latency a tick of that machine at least; the input driven by no
 * other wire (but where it takes many), the output by no wire within its machine. */
static void fit_cross(uam_machine *m, uint32_t k, uam_fit *f)
{
    const uam_join *j = &m->joins[k];
    const uam_line *o = j->out, *in = j->in;
    uam_machine *to = in->brick->machine;
    uam_world *w = m->world;
    char p[200];
    if (to == m) {
        refuse_wire(f, o, in, "a cross wire joins ends of two machines; these are both of %s "
                    "(uam_wire joins them)", uam_machine_name(m));
        return;
    }
    /* One tick of the receiving machine in world units: unit / hz. */
    const uint64_t unit = uam_world_unit(w), hz = uam_clock_hz(uam_machine_clock(to));
    const unsigned __int128 lat = ((unsigned __int128)j->cross->latency_ps * unit
                                   + UAM_LINK_UNIT_HZ - 1) / UAM_LINK_UNIT_HZ;
    if (lat * hz < unit)
        refuse_wire(f, o, in, "a latency of %llu ps is below one tick of %s (%llu Hz): a cross "
                    "wire takes a tick of the receiving machine at least",
                    (unsigned long long)j->cross->latency_ps, uam_machine_name(to),
                    (unsigned long long)hz);
    for (uint32_t e = 0; e < m->n_joins; e++) {
        const uam_join *x = &m->joins[e];
        if (e < k && x->kind == UAM_JOIN_LINE && !x->cross && x->out == o && !o->many)
            refuse_wire(f, o, in, "the output is wired twice (also to %s, in its machine: a "
                        "fan-out brick takes both)", uam_line_world_path(x->in, p, sizeof(p)));
    }
    if (in->many)
        return;
    /* A wire within the input's machine into it, or a cross wire drawn before this one (the
     * machines in the order created): each pair refused once. */
    bool before = true;
    for (unsigned i = 0; i < w->n; i++) {
        const uam_machine *mm = w->machines[i];
        for (uint32_t e = 0; e < mm->n_joins; e++) {
            const uam_join *x = &mm->joins[e];
            if (x == j)
                before = false;
            if (x == j || x->kind != UAM_JOIN_LINE || x->in != in || (x->cross && !before))
                continue;
            refuse_wire(f, o, in, "the input is driven already (also from %s%s)",
                        uam_line_world_path(x->out, p, sizeof(p)),
                        x->cross ? ", across machines" : "");
        }
    }
}

/* The wires of machine m (recorded in the machine of their output): from an output into
 * an input of the same machine, one wire per output and per input but where a wire brick
 * takes several. */
static void fit_wires(uam_machine *m, uam_fit *f)
{
    char p[200];
    for (uint32_t k = 0; k < m->n_joins; k++) {
        const uam_join *j = &m->joins[k];
        if (j->done || j->kind != UAM_JOIN_LINE)
            continue;
        const uam_line *o = j->out, *in = j->in;
        if (!o->out || in->out) {
            refuse_wire(f, o, in, "a wire runs from an output to an input; %s",
                        !o->out && in->out ? "these ends are the other way round"
                        : !o->out ? "the first is an input" : "the second is an output");
            continue;
        }
        if (j->cross) {
            fit_cross(m, k, f);
            continue;
        }
        if (in->brick->machine != m) {
            refuse_wire(f, o, in, "a wire joins two ends of one machine (a cross wire, "
                        "uam_wire_cross, joins two)");
            continue;
        }
        for (uint32_t e = 0; e < m->n_joins; e++) {
            const uam_join *x = &m->joins[e];
            if (e == k || x->kind != UAM_JOIN_LINE)
                continue;
            if (!o->many && e < k && x->out == o)
                refuse_wire(f, o, in, "the output is wired twice (also to %s%s)",
                            uam_line_world_path(x->in, p, sizeof(p)),
                            x->cross ? ", across machines: a fan-out brick takes both" : "");
            if (!in->many && e < k && x->in == in)
                refuse_wire(f, o, in, "the input is wired twice (also from %s)",
                            uam_line_world_path(x->out, p, sizeof(p)));
        }
    }
}

/* A port's refusal: "fit: main/hart0:inta and main/ctc:inta: REASON". */
static void refuse_port(uam_fit *f, const uam_port *a, const uam_port *b, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
static void refuse_port(uam_fit *f, const uam_port *a, const uam_port *b, const char *fmt, ...)
{
    char reason[256], x[200], y[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(reason, sizeof(reason), fmt, ap);
    va_end(ap);
    refuse_text(f->w, &f->refusals, uam_port_world_path(a, x, sizeof(x)),
                b ? uam_port_world_path(b, y, sizeof(y)) : NULL, reason);
}

/* Is needing end p joined by a join of the world? */
static bool port_joined(const uam_world *w, const uam_port *p)
{
    for (unsigned i = 0; i < w->n; i++) {
        const uam_machine *m = w->machines[i];
        for (uint32_t k = 0; k < m->n_joins; k++)
            if (m->joins[k].kind == UAM_JOIN_PORT && m->joins[k].need == p)
                return true;
    }
    return false;
}

/* The port joins of machine m (recorded in the machine of their needing end): from a
 * needing end to an offering end of one type and one machine, one join per needing end,
 * and per offering end where its type takes one peer; and m's required ends joined. */
static void fit_ports(uam_machine *m, uam_fit *f)
{
    char p[200];
    for (uint32_t k = 0; k < m->n_joins; k++) {
        const uam_join *j = &m->joins[k];
        if (j->done || j->kind != UAM_JOIN_PORT)
            continue;
        const uam_port *need = j->need, *offer = j->offer;
        if (need->offer || !offer->offer) {
            refuse_port(f, need, offer, "a port joins a needing end to an offering end; %s",
                        need->offer && !offer->offer ? "these ends are the other way round"
                        : need->offer ? "the first offers" : "the second needs");
            continue;
        }
        if (offer->brick->machine != m) {
            refuse_port(f, need, offer, "a port joins two ends of one machine");
            continue;
        }
        if (need->type != offer->type) {
            refuse_port(f, need, offer, "the ends are of unlike types (%s and %s)",
                        need->type->name, offer->type->name);
            continue;
        }
        if (need->flags & UAM_PORT_REQUIRED && uam_slot_port_outer(offer))
            refuse_port(f, need, offer, "a required end cannot run into a slot, which may be "
                        "empty");
        for (uint32_t e = 0; e < k; e++) {
            const uam_join *x = &m->joins[e];
            if (x->kind != UAM_JOIN_PORT)
                continue;
            if (x->need == need)
                refuse_port(f, need, offer, "the needing end is joined twice (also to %s)",
                            uam_port_world_path(x->offer, p, sizeof(p)));
            if (x->offer == offer && !(offer->type->flags & UAM_PORT_MANY))
                refuse_port(f, need, offer, "the offering end is joined twice (also from %s); "
                            "its type, %s, takes one need",
                            uam_port_world_path(x->need, p, sizeof(p)), offer->type->name);
        }
    }
    for (uam_brick *b = m->bricks; b; b = b->next)
        for (unsigned i = 0; i < uam_brick_nports(b); i++) {
            const uam_port *q = b->ports->v[i];
            if (q->offer || !(q->flags & UAM_PORT_REQUIRED))
                continue;
            /* An occupant's, joined to its slot: what counts is the slot's end behind it. */
            const uam_port *o = uam_port_peer(q, 0), *behind = o ? uam_slot_port_behind(o) : NULL;
            const uam_port *to = behind ? uam_port_peer(behind, 0) : NULL;
            if (!port_joined(f->w, q))
                refuse_port(f, q, NULL, "a required %s port is left open", q->type->name);
            else if (behind && !to)
                refuse_port(f, q, behind, "a required %s port is left open: nothing is joined "
                            "to the slot's end", q->type->name);
            else if (to && uam_slot_port_outer(to))
                refuse_port(f, q, to, "a required end cannot run into a slot, which may be "
                            "empty");
        }
}

/* The reset domain joins of machine m (recorded in the machine of the domain): a brick of
 * m under one domain at most, and domains that do not nest in a cycle. */
static void fit_domains(uam_machine *m, uam_fit *f)
{
    char p[200];
    for (uint32_t k = 0; k < m->n_joins; k++) {
        const uam_join *j = &m->joins[k];
        if (j->done || j->kind != UAM_JOIN_DOMAIN)
            continue;
        if (j->from->machine != m) {
            uam_fit_refuse(f, j->from, j->domain, "a reset domain holds bricks of its own machine");
            continue;
        }
        bool twice = false;
        for (uint32_t e = 0; e < k && !twice; e++) {
            const uam_join *x = &m->joins[e];
            if (x->kind == UAM_JOIN_DOMAIN && x->from == j->from) {
                uam_fit_refuse(f, j->from, j->domain, "a brick is under one reset domain; it is "
                               "put under %s too", uam_brick_path(x->domain, p, sizeof(p)));
                twice = true;
            }
        }
        if (twice || !uam_brick_is_reset_domain(j->from))
            continue;
        /* A domain put under a domain below it: the walk up comes back to it. */
        uint32_t steps = 0;
        for (const uam_brick *x = j->domain; x && steps <= m->n_joins;
             x = uam_reset_domain_of(x), steps++)
            if (x == j->from) {
                uam_fit_refuse(f, j->from, j->domain, "reset domains nest in a cycle");
                break;
            }
    }
}

/* A pass on a hart whose ISA declares a profile the pass does not know (UAM_PROFILE_*,
 * ir.h): the refusal's parts, "main/hart0 (x86-64)", "pass cmplog" and "profile F not
 * known"; false if the pass knows every profile the ISA declares. */
static bool pass_misfit(const uam_cpu *cpu, const uam_pass *p, char *who, char *other,
                        char *reason)
{
    const uint32_t unknown = cpu->isa->profiles & ~p->profiles;
    if (!unknown)
        return false;
    if (cpu->hart)
        brick_text(&cpu->hart->brick, who, 200);
    else
        snprintf(who, 200, "cpu%u", cpu->index);
    snprintf(other, 200, "pass %s", p->name ? p->name : "?");
    snprintf(reason, 200, "profile %s not known",
             (unknown & UAM_PROFILE_F) ? "F" : (unknown & UAM_PROFILE_V) ? "V" : "?");
    return true;
}

uam_status uam_fit_pass(const uam_cpu *cpu, const uam_pass *p)
{
    char who[200], other[200], reason[200];
    if (!cpu->model_fixed || !pass_misfit(cpu, p, who, other, reason))
        return UAM_OK;   /* before sealing, sealing checks it (fit_rules) */
    uam_log(UAM_LOG_ERROR, "fit", "%s and %s: %s", who, other, reason);
    return UAM_ERR_INVALID;
}

/* The world's own rules over what was placed and recorded. */
/* The links between the machines of the world: the world's hub keeps exact time where a
 * machine has a port, and no port of latency 0 is on a bus another machine is on. */
static void fit_links(uam_world *w, uam_fit *f)
{
    char a[200], b[200], reason[256];
    bool ports = false;
    for (unsigned i = 0; i < w->n; i++)
        ports |= w->machines[i]->link_node != NULL;
    if (!ports)
        return;
    uam_link_hub *hub = uam_world_link_hub(w);
    const uam_link_hub_config *cfg = hub ? uam_link_hub_get_config(hub) : NULL;
    if (cfg && cfg->sync != UAM_LINK_EXACT) {
        snprintf(reason, sizeof(reason), "it keeps %s time, and the machines of one process "
                 "keep exact time (UAM_LINK_EXACT, the world's runner keeps it); free and "
                 "loose time are for a hub of other processes (uam-link-hub)",
                 cfg->sync == UAM_LINK_FREE ? "free" : "loose");
        refuse_text(w, &f->refusals, "the world's hub (uam_world_link_hub)", NULL, reason);
    }
    for (unsigned i = 0; i < w->n; i++) {
        uam_link_node *n = w->machines[i]->link_node;
        for (unsigned k = 0; n && k < uam_link_node_ports(n); k++) {
            const uam_link_port *p = uam_link_node_port(n, k);
            if (uam_link_port_latency(p))
                continue;
            for (unsigned j = 0; j < w->n; j++) {
                uam_link_node *o = w->machines[j]->link_node;
                const uam_link_port *q = NULL;
                for (unsigned e = 0; j != i && o && !q && e < uam_link_node_ports(o); e++)
                    if (!strcmp(uam_link_port_bus(uam_link_node_port(o, e)), uam_link_port_bus(p)))
                        q = uam_link_node_port(o, e);
                if (!q)
                    continue;
                snprintf(a, sizeof(a), "%s:%s (link port)", uam_machine_name(w->machines[i]),
                         uam_link_port_name(p));
                snprintf(b, sizeof(b), "%s:%s (link port)", uam_machine_name(w->machines[j]),
                         uam_link_port_name(q));
                snprintf(reason, sizeof(reason), "the first has a latency of 0 on bus %s, "
                         "which the second is on: neither machine could run ahead of the "
                         "other (give the port a latency)", uam_link_port_bus(p));
                refuse_text(w, &f->refusals, a, b, reason);
                break;
            }
        }
    }
}

static void fit_rules(uam_world *w, uam_fit *f)
{
    char a[200], b[200], reason[256];
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        fit_wires(m, f);
        fit_ports(m, f);
        fit_domains(m, f);
        for (uint32_t h = 0; h < m->nharts; h++) {
            const uam_hart *hart = m->harts[h];
            if (hart->space && hart->space->brick.machine != m)
                uam_fit_refuse(f, &hart->brick, &hart->space->brick,
                               "a hart executes in an address space of its own machine");
            if (hart->cpu->clock != &m->clock && hart->cpu->clock->brick.machine != m)
                uam_fit_refuse(f, &hart->brick, &hart->cpu->clock->brick,
                               "a hart counts on a clock of its own machine");
            const uam_isa *isa = hart->cpu->isa;
            if (hart->caches == UAM_CACHES_KEPT
                && !(isa->keeps_scopes && isa->keeps_scopes(hart->cpu)))
                uam_fit_refuse(f, &hart->brick, NULL, "its caches are kept "
                               "(uam_hart_set_caches), and %s %s", isa->name,
                               isa->keeps_scopes ? "keeps none on this model"
                                                 : "keeps none (isa.h, keeps_scopes)");
            /* bus timing (REDESIGN 23.3, 23.16 decision 12): schedules, a cycle clock, the
             * model's costs, one hart */
            if (hart->bus_timing) {
                if (!isa->bus_timing)
                    uam_fit_refuse(f, &hart->brick, NULL, "it is bus-timed "
                                   "(uam_hart_set_bus_timing), and %s gives its accesses no "
                                   "offsets (isa.h, bus_timing)", isa->name);
                if (!uam_clock_is_cycle(hart->cpu->clock))
                    uam_fit_refuse(f, &hart->brick, NULL, "it is bus-timed "
                                   "(uam_hart_set_bus_timing), and counts on the instruction "
                                   "clock: bus timing is of a cycle clock (uam_hart_set_clock)");
                else if (hart->unit_cost)
                    uam_fit_refuse(f, &hart->brick, NULL, "it is bus-timed "
                                   "(uam_hart_set_bus_timing), and on unit cost "
                                   "(uam_hart_set_unit_cost): bus timing is of its model's costs");
                if (m->nharts > 1)
                    uam_fit_refuse(f, &hart->brick, NULL, "it is bus-timed "
                                   "(uam_hart_set_bus_timing), and its machine has %u harts: "
                                   "bus timing is of a machine of one hart", (unsigned)m->nharts);
            }
            uam_hart_views_fit(m->harts[h], f);
            /* the stepped interpreter (stepped.h): a bus-timed hart, a table of its ISA */
            const char *why_stepped = uam_stepped_misfit(hart);
            if (why_stepped)
                uam_fit_refuse(f, &hart->brick, NULL, "%s", why_stepped);
            /* every pass placed on the hart knows the profiles its ISA declares */
            for (uint32_t k = 0; isa->profiles && k < hart->exec->n_passes; k++) {
                char who[200], other[200], why[200];
                if (pass_misfit(hart->cpu, hart->exec->passes[k], who, other, why))
                    refuse_text(w, &f->refusals, who, other, why);
            }
        }
        for (uint32_t k = 0; k < m->n_joins; k++) {
            const uam_join *j = &m->joins[k];
            if (j->done)
                continue;
            if (j->kind == UAM_JOIN_CLOCK && j->clock->brick.machine != m)
                uam_fit_refuse(f, &j->dev->brick, &j->clock->brick,
                               "a device counts on a clock of its own machine");
            if (j->kind != UAM_JOIN_MAP)
                continue;
            if (j->dev->brick.machine && j->dev->brick.machine != m)
                uam_fit_refuse(f, &j->dev->brick, &j->space->brick,
                               "a device is mapped in its own machine's address space");
            if (j->attrs.disabled)
                continue;
            /* Two enabled regions at one priority may not overlap: against what the space
             * holds, and against the mappings recorded before this one. */
            const uam_bus *bus = j->space->bus;
            for (uint32_t r = 0; r < bus->n_regions; r++) {
                const uam_region *o = bus->regions[r];
                if (o->prio == j->attrs.prio && !o->disabled
                    && overlap(j->base, j->size, o->base, o->size)) {
                    snprintf(reason, sizeof(reason), "mapped at 0x%llx+0x%llx, overlapping "
                             "region %s at the same priority (%d)",
                             (unsigned long long)j->base, (unsigned long long)j->size,
                             o->name ? o->name : "?", o->prio);
                    if (o->dev && o->dev->brick.type)
                        uam_fit_refuse(f, &j->dev->brick, &o->dev->brick, "%s", reason);
                    else
                        refuse_text(w, &f->refusals, brick_text(&j->dev->brick, a, sizeof(a)),
                                    brick_text(&j->space->brick, b, sizeof(b)), reason);
                }
            }
            for (uint32_t e = 0; e < k; e++) {
                const uam_join *o = &m->joins[e];
                if (o->kind == UAM_JOIN_MAP && !o->done && o->space == j->space
                    && !o->attrs.disabled && o->attrs.prio == j->attrs.prio
                    && overlap(j->base, j->size, o->base, o->size))
                    uam_fit_refuse(f, &j->dev->brick, &o->dev->brick, "mapped at 0x%llx+0x%llx "
                                   "and 0x%llx+0x%llx, overlapping at the same priority (%d)",
                                   (unsigned long long)j->base, (unsigned long long)j->size,
                                   (unsigned long long)o->base, (unsigned long long)o->size,
                                   j->attrs.prio);
            }
        }
    }
    for (unsigned i = 0; i < w->n_needs; i++)
        check_needs(w, w->needs[i].needs, w->needs[i].who, &f->refusals);
}

/* ---- joins ----------------------------------------------------------------------------- */

static uam_status join_do(uam_join *j)
{
    uam_status st = UAM_OK;
    j->done = true;
    switch (j->kind) {
    case UAM_JOIN_MAP:
        st = j->romd ? uam_bus_map_romd(j->space->bus, j->attrs.name, j->base, j->size, j->dev,
                                        j->data, j->len, &j->attrs, NULL)
                     : uam_bus_map_mmio_ex(j->space->bus, j->attrs.name, j->base, j->size, j->dev,
                                           &j->attrs);
        free(j->data);
        j->data = NULL;
        if (st != UAM_OK) {
            char a[200];
            uam_log(UAM_LOG_ERROR, "machine", "mapping %s at 0x%llx+0x%llx: %s",
                    brick_text(&j->dev->brick, a, sizeof(a)), (unsigned long long)j->base,
                    (unsigned long long)j->size, uam_status_str(st));
        }
        break;
    case UAM_JOIN_UNMAPPED:
        uam_bus_set_unmapped(j->space->bus, j->dev);
        break;
    case UAM_JOIN_CLOCK:   /* uam_device_clock reads it */
        break;
    case UAM_JOIN_LINE:
        st = uam_wire_carry_out(j);
        break;
    case UAM_JOIN_PORT:
        st = uam_port_carry_out(j);
        break;
    case UAM_JOIN_DOMAIN:   /* the join is the record a reset reads (reset_domain.c) */
        break;
    }
    return st;
}

/* Record a join in m (what: what was tried, for the line of a refusal). While sealing
 * carries out the joins and runs the seal ops, one is carried out at once. The join takes
 * j->data and j->name, freeing them if it is refused. */
static uam_status record(uam_machine *m, const uam_join *j, const char *what)
{
    uam_world *w = m->world;
    if (uam_world_closed(w)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s: %s", uam_machine_name(m), what, closed_why(w));
        free(j->data);
        free(j->name);
        return UAM_ERR_SEALED;
    }
    if (m->n_joins == m->cap_joins) {
        uint32_t cap = m->cap_joins ? 2 * m->cap_joins : 16;
        uam_join *n = realloc(m->joins, sizeof(*n) * cap);
        if (!n) {
            uam_log(UAM_LOG_ERROR, "machine", "%s: %s: out of memory", uam_machine_name(m), what);
            free(j->data);
            free(j->name);
            return UAM_ERR_NOMEM;
        }
        m->joins = n;
        m->cap_joins = cap;
    }
    uam_join *r = &m->joins[m->n_joins++];
    *r = *j;
    r->done = false;
    return w->phase == UAM_SEAL_JOINING ? join_do(r) : UAM_OK;
}

/* A device mapping, recorded: uam_space_map_device and uam_space_map_romd. */
static uam_status map_join(uam_space *s, uam_device *dev, uint64_t base, uint64_t size,
                           const uam_map_attrs *attrs, bool romd, const void *data, size_t len)
{
    char what[200];
    uam_map_attrs at = attrs ? *attrs : (uam_map_attrs){ 0 };
    if (!at.name && dev)
        at.name = dev->brick.name;
    snprintf(what, sizeof(what), "mapping %s%s%s at 0x%llx+0x%llx", dev ? dev->brick.name : "no device",
             at.name && dev && strcmp(at.name, dev->brick.name) ? " as " : "",
             at.name && dev && strcmp(at.name, dev->brick.name) ? at.name : "",
             (unsigned long long)base, (unsigned long long)size);
    if (!s || !s->brick.machine || !dev || !at.name || !size || base + size - 1 < base) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s", what, !s || !s->brick.machine
                ? "no address space" : !dev ? "no device" : !at.name ? "no name" : "not a range");
        return UAM_ERR_INVALID;
    }
    /* The name is kept until sealing maps the region: the caller's may be in a buffer
     * gone once this returns. */
    char *name = strdup(at.name);
    uint8_t *copy = NULL;
    if (name && data && len) {
        len = len < size ? len : (size_t)size;
        copy = malloc(len);
        if (copy)
            memcpy(copy, data, len);
    }
    if (!name || (data && len && !copy)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: out of memory", what);
        free(name);
        return UAM_ERR_NOMEM;
    }
    at.name = name;
    return record(s->brick.machine, &(uam_join){ .kind = UAM_JOIN_MAP, .from = &dev->brick,
                                                 .dev = dev, .space = s, .base = base,
                                                 .size = size, .attrs = at, .romd = romd,
                                                 .data = copy, .len = copy ? len : 0,
                                                 .name = name },
                  what);
}

uam_status uam_space_map_device(uam_space *s, uam_device *dev, uint64_t base, uint64_t size,
                                const uam_map_attrs *attrs)
{
    return map_join(s, dev, base, size, attrs, false, NULL, 0);
}

uam_status uam_space_map_romd(uam_space *s, uam_device *dev, uint64_t base, uint64_t size,
                              const void *data, size_t len, const uam_map_attrs *attrs)
{
    if (uam_space_refuses_memory(s, "the ROM of", dev ? dev->brick.name : NULL))
        return UAM_ERR_INVALID;
    return map_join(s, dev, base, size, attrs, true, data, len);
}

uam_status uam_space_set_unmapped(uam_space *s, uam_device *dev)
{
    char what[200];
    snprintf(what, sizeof(what), "setting the unmapped device to %s", dev ? dev->brick.name : "none");
    if (!s || !s->brick.machine) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: no address space", what);
        return UAM_ERR_INVALID;
    }
    return record(s->brick.machine, &(uam_join){ .kind = UAM_JOIN_UNMAPPED,
                                                 .from = dev ? &dev->brick : NULL, .dev = dev,
                                                 .space = s }, what);
}

uam_status uam_wire(uam_line *out, uam_line *in)
{
    char what[440], a[200], b[200];
    snprintf(what, sizeof(what), "wiring %s to %s", out ? uam_line_world_path(out, a, sizeof(a))
             : "no line", in ? uam_line_world_path(in, b, sizeof(b)) : "no line");
    if (!out || !in || !out->brick->machine) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s", what, !out || !in ? "an end is missing"
                : "the output's brick is not placed in a machine");
        return UAM_ERR_INVALID;
    }
    return record(out->brick->machine, &(uam_join){ .kind = UAM_JOIN_LINE, .from = out->brick,
                                                    .out = out, .in = in }, what);
}

/* The brick of an end's path ("brick:end", or "machine/brick:end" in m's world), and in
 * *end the end's name; NULL, logged, if none. what: "line" or "port", for the line. */
static uam_brick *end_brick(uam_machine *m, const char *path, const char *what, const char **end)
{
    char brick[200];
    const char *colon = path ? strrchr(path, ':') : NULL;
    if (!colon || (size_t)(colon - path) >= sizeof(brick)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: \"%s\" is not a %s's path (brick:%s)",
                uam_machine_name(m), path ? path : "", what, what);
        return NULL;
    }
    memcpy(brick, path, (size_t)(colon - path));
    brick[colon - path] = 0;
    uam_name_ref ref;
    char err[400];
    if (uam_name_resolve(m->world, m, brick, UAM_NAME_BRICK, &ref, err, sizeof(err)) != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s %s: %s", uam_machine_name(m), what, path, err);
        return NULL;
    }
    *end = colon + 1;
    return ref.brick;
}

static uam_line *line_at(uam_machine *m, const char *path)
{
    const char *name;
    uam_brick *b = end_brick(m, path, "line", &name);
    return b ? uam_line_of(b, name) : NULL;
}

uam_status uam_wire_named(uam_machine *m, const char *out, const char *in)
{
    if (!m)
        return UAM_ERR_INVALID;
    uam_line *o = line_at(m, out), *i = line_at(m, in);
    return o && i ? uam_wire(o, i) : UAM_ERR_INVALID;
}

uam_status uam_wire_cross(uam_line *out, uam_line *in, uint64_t latency_ps)
{
    char what[440], a[200], b[200];
    snprintf(what, sizeof(what), "wiring %s to %s across machines",
             out ? uam_line_world_path(out, a, sizeof(a)) : "no line",
             in ? uam_line_world_path(in, b, sizeof(b)) : "no line");
    if (!out || !in || !out->brick->machine || !in->brick->machine) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s", what, !out || !in ? "an end is missing"
                : "an end's brick is not placed in a machine");
        return UAM_ERR_INVALID;
    }
    uam_machine *m = out->brick->machine;
    if (m->world->phase != UAM_SEAL_OPEN) {   /* its edge in the world's time is made then */
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s: %s", uam_machine_name(m), what,
                uam_world_closed(m->world) ? closed_why(m->world)
                : "a cross wire is drawn before sealing");
        return UAM_ERR_SEALED;
    }
    uam_cross_wire *x = NULL;
    uam_status st = uam_cross_wire_place(out, in, latency_ps, &x);
    if (st != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: its brick: %s", what, uam_status_str(st));
        return st;
    }
    return record(m, &(uam_join){ .kind = UAM_JOIN_LINE, .from = out->brick, .out = out,
                                  .in = in, .cross = x }, what);
}

uam_status uam_wire_cross_named(uam_world *w, const char *out, const char *in,
                                uint64_t latency_ps)
{
    uam_line *ends[2] = { NULL, NULL };
    const char *paths[2] = { out, in };
    for (int i = 0; i < 2; i++) {
        uam_name_ref ref;
        char err[400];
        if (!w || uam_name_resolve(w, NULL, paths[i] ? paths[i] : "", UAM_NAME_LINE, &ref, err,
                                   sizeof(err)) != UAM_OK) {
            uam_log(UAM_LOG_ERROR, "machine", "wiring %s to %s across machines: %s",
                    out ? out : "", in ? in : "", w ? err : "no world");
            return UAM_ERR_INVALID;
        }
        ends[i] = ref.line;
    }
    return uam_wire_cross(ends[0], ends[1], latency_ps);
}

uam_status uam_port_join(uam_port *need, uam_port *offer)
{
    char what[440], a[200], b[200];
    snprintf(what, sizeof(what), "joining port %s to %s",
             need ? uam_port_world_path(need, a, sizeof(a)) : "none",
             offer ? uam_port_world_path(offer, b, sizeof(b)) : "none");
    if (!need || !offer || !need->brick->machine) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s", what, !need || !offer ? "an end is missing"
                : "the needing end's brick is not placed in a machine");
        return UAM_ERR_INVALID;
    }
    return record(need->brick->machine, &(uam_join){ .kind = UAM_JOIN_PORT, .from = need->brick,
                                                     .need = need, .offer = offer }, what);
}

uam_status uam_reset_domain_add(uam_brick *domain, uam_brick *member)
{
    char what[440], a[200], b[200];
    snprintf(what, sizeof(what), "putting %s under reset domain %s",
             member ? uam_brick_path(member, a, sizeof(a)) : "no brick",
             domain ? uam_brick_path(domain, b, sizeof(b)) : "none");
    if (!domain || !member || !uam_brick_is_reset_domain(domain) || !domain->machine) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s%s", what, !domain || !member
                ? "a brick is missing" : !uam_brick_is_reset_domain(domain) ? b : "",
                !domain || !member ? "" : !uam_brick_is_reset_domain(domain)
                ? " is not a reset domain" : "the domain is not placed in a machine");
        return UAM_ERR_INVALID;
    }
    const uam_kind kind = member->type->kind;
    if (kind != UAM_KIND_DEVICE && kind != UAM_KIND_HART && !uam_brick_is_reset_domain(member)) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: a reset domain holds devices, harts and reset "
                "domains, not a %s", what, uam_kind_name(kind));
        return UAM_ERR_INVALID;
    }
    return record(domain->machine, &(uam_join){ .kind = UAM_JOIN_DOMAIN, .from = member,
                                                .domain = domain }, what);
}

static uam_port *port_at(uam_machine *m, const char *path)
{
    const char *name;
    uam_brick *b = end_brick(m, path, "port", &name);
    return b ? uam_port_of(b, name) : NULL;
}

uam_status uam_port_join_named(uam_machine *m, const char *need, const char *offer)
{
    if (!m)
        return UAM_ERR_INVALID;
    uam_port *n = port_at(m, need), *o = port_at(m, offer);
    return n && o ? uam_port_join(n, o) : UAM_ERR_INVALID;
}

uam_status uam_device_set_clock(uam_device *dev, uam_clock *clock)
{
    char what[200];
    snprintf(what, sizeof(what), "setting the clock of %s", dev && dev->brick.name
             ? dev->brick.name : "no device");
    if (!dev || !dev->brick.machine || !clock) {
        uam_log(UAM_LOG_ERROR, "machine", "%s: %s", what, !clock ? "no clock"
                : "the device is not placed in a machine");
        return UAM_ERR_INVALID;
    }
    uam_status st = record(dev->brick.machine, &(uam_join){ .kind = UAM_JOIN_CLOCK,
                                                            .from = &dev->brick, .dev = dev,
                                                            .clock = clock }, what);
    if (st == UAM_OK)
        dev->brick.machine->n_clock_joins++;
    return st;
}

uam_clock *uam_device_clock(const uam_device *dev)
{
    uam_machine *m = dev ? dev->brick.machine : NULL;
    if (!m || !m->joined)
        return NULL;
    /* A machine whose board set no device's clock answers at once: a device serving an
     * access asks through uam_device_now. */
    for (uint32_t k = m->n_clock_joins ? m->n_joins : 0; k-- > 0;) {
        const uam_join *j = &m->joins[k];
        if (j->kind == UAM_JOIN_CLOCK && j->done && j->dev == dev)
            return j->clock;
    }
    return &m->clock;
}

/* With the instruction clock the time of an access is its clock's now: the access is
 * made at the instruction boundary the count stands at. */
uint64_t uam_device_now(const uam_device *dev)
{
    const uam_machine *m = dev ? dev->brick.machine : NULL;
    if (m && m->joined && !m->n_clock_joins) {   /* the machine's clock: as reading it */
        uam_machine_time_sync(m);
        return uam_sched_now(&m->sched);
    }
    const uam_clock *c = uam_device_clock(dev);
    return c ? uam_clock_now(c) : 0;
}

/* The instruction clock counts instructions, not cycles: a stall has nothing to lengthen.
 * A hart on a cycle clock is `cycles` of its clock later when it masters the access; a
 * tool's access, a device's DMA and a table walk's write (UAM_ACC_WALK) are not. */
void uam_device_stall(uam_device *dev, uint64_t cycles)
{
    uam_machine *m = dev ? dev->brick.machine : NULL;
    if (!m || !m->cycle)
        return;
    const uam_access *a = uam_device_access(dev);
    if (!a || !a->master || (a->attrs & UAM_ACC_WALK))
        return;
    for (uint32_t h = 0; h < m->nharts; h++) {
        if (a->master != &m->harts[h]->brick)
            continue;
        uam_cycle_node *cc = uam_cycle_of(m->harts[h]->cpu->clock);
        /* where it lands, for the poll of a hart that samples early (bus_timing.c) */
        uam_bus_land(m->harts[h]->exec, *cc->cycles, cycles, true);
        m->harts[h]->stalled += cycles;
        *cc->cycles += cycles;
        uam_cycle_moved(cc);
        return;
    }
}

uam_status uam_device_max_stall(uam_device *dev, uint64_t cycles)
{
    uam_machine *m = dev ? dev->brick.machine : NULL;
    if (!m)
        return UAM_ERR_INVALID;
    if (uam_world_closed(m->world))
        return UAM_ERR_SEALED;
    for (uint32_t i = 0; i < m->n_stall_decl; i++)
        if (m->stall_decl[i].dev == dev) {
            m->stall_decl[i].cycles = cycles;
            return UAM_OK;
        }
    if (!cycles)
        return UAM_OK;
    struct uam_stall_decl *n = realloc(m->stall_decl, (m->n_stall_decl + 1) * sizeof *n);
    if (!n)
        return UAM_ERR_NOMEM;
    m->stall_decl = n;
    m->stall_decl[m->n_stall_decl++] = (struct uam_stall_decl){ dev, cycles };
    return UAM_OK;
}

/* Phase 4 for one machine: the seal op of every brick placed since the last time. */
static void machine_seal_ops(uam_machine *m)
{
    for (uam_brick *b = m->sealed_upto ? m->sealed_upto->next : m->bricks; b; b = b->next) {
        if (b->type->seal) {
            m->world->sealing = b;    /* a stream's frontend set now is taken by b */
            b->type->seal(b);
            m->world->sealing = NULL;
        }
        m->sealed_upto = b;
    }
}

/* ---- sealing --------------------------------------------------------------------------- */

bool uam_world_sealed(const uam_world *w) { return w->phase == UAM_SEAL_FIXED; }

/* Process-wide: worlds on several threads are sealed and freed at once. */
static atomic_uint g_sealed_worlds;

unsigned uam_sealed_worlds(void) { return atomic_load(&g_sealed_worlds); }

void uam_world_sealed_gone(const uam_world *w)
{
    if (w->phase == UAM_SEAL_FIXED)
        atomic_fetch_sub(&g_sealed_worlds, 1);
}

uam_status uam_world_seal(uam_world *w)
{
    if (w->phase != UAM_SEAL_OPEN) {
        uam_log(UAM_LOG_ERROR, "world", "sealing the world: %s", closed_why(w));
        return w->phase == UAM_SEAL_FIXED ? UAM_ERR_SEALED : UAM_ERR_INVALID;
    }
    uam_fit f = { .w = w };
    char a[200];

    /* 1. Fill: the default address space and clock where the board placed none, and the
     * turn runner where nobody placed a runner. */
    if (!uam_world_fill_runner(w))
        refuse_text(w, &f.refusals, "the world", NULL, "its runner cannot be made");
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        if (!m->nharts)
            refuse_text(w, &f.refusals, machine_text(m, a, sizeof(a)), NULL,
                        "a machine has a hart at least (uam_machine_add_hart)");
        else if (!uam_machine_space(m) || !uam_machine_clock(m))
            refuse_text(w, &f.refusals, machine_text(m, a, sizeof(a)), NULL,
                        "its default address space or clock cannot be placed");
    }

    /* 2. Fit: every brick's fit op in the order placed, then the world's rules. Every
     * refusal is reported, then sealing fails with nothing joined. */
    for (unsigned i = 0; i < w->n; i++) {
        f.m = w->machines[i];
        for (uam_brick *b = f.m->bricks; b; b = b->next)
            if (b->type->fit)
                b->type->fit(b, &f);
    }
    f.m = NULL;
    /* The world's own bricks that say what they need (a recorder, a replayer: record.h). */
    for (uam_brick *b = w->own; b; b = b->next)
        if (b->type->fit)
            b->type->fit(b, &f);
    fit_rules(w, &f);
    fit_links(w, &f);
    if (w->runner && w->runner->thr)
        uam_threaded_fit(w, &f);
    if (f.refusals) {
        w->phase = UAM_SEAL_REFUSED;
        uam_log(UAM_LOG_ERROR, "world", "sealing the world: %u refusal%s", f.refusals,
                f.refusals == 1 ? "" : "s");
        return UAM_ERR_INVALID;
    }

    /* A kept hart's scope state (cpu.h, dtlb_scope): a byte per data-TLB entry and the
     * lists of each scope's entries. */
    uam_status st = UAM_OK;
    for (unsigned i = 0; i < w->n && st == UAM_OK; i++)
        for (uint32_t h = 0; h < w->machines[i]->nharts && st == UAM_OK; h++)
            if (w->machines[i]->harts[h]->caches == UAM_CACHES_KEPT)
                st = uam_cpu_keep_alloc(w->machines[i]->harts[h]->cpu);

    /* Each hart executes in its space from here: what its executor binds to a bus (the
     * translation cache, the code-write subscription) is that space's. */
    for (unsigned i = 0; i < w->n && st == UAM_OK; i++)
        for (uint32_t h = 0; h < w->machines[i]->nharts && st == UAM_OK; h++) {
            const uam_hart *hart = w->machines[i]->harts[h];
            if (hart->space)
                st = uam_exec_set_bus(hart->exec, hart->space->bus);
        }
    if (st != UAM_OK) {
        w->phase = UAM_SEAL_REFUSED;
        return st;
    }

    /* 3. Connect: kind by kind across the world (maps, the unmapped fallbacks, clocks,
     * lines, ports), then the links. */
    w->phase = UAM_SEAL_JOINING;
    for (unsigned kind = 0; kind < UAM_JOIN_KINDS; kind++)
        for (unsigned i = 0; i < w->n; i++) {
            uam_machine *m = w->machines[i];
            for (uint32_t k = 0; k < m->n_joins; k++) {
                uam_join *j = &m->joins[k];
                if (!j->done && j->kind == kind) {
                    uam_status s = join_do(j);
                    if (st == UAM_OK)
                        st = s;
                }
            }
        }
    for (unsigned i = 0; i < w->n; i++) {
        w->machines[i]->joined = true;
        uam_machine_clocks_seal(w->machines[i]);
        uam_status s = uam_machine_slots_connect(w->machines[i]);
        if (st == UAM_OK)
            st = s;
    }
    if (st == UAM_OK)
        st = uam_world_bind_nodes(w);
    if (st == UAM_OK)
        st = uam_world_turns_seal(w);
    if (st == UAM_OK)
        st = uam_world_crossings_seal(w);
    if (st != UAM_OK) {
        w->phase = UAM_SEAL_REFUSED;
        return UAM_ERR_INVALID;
    }

    /* 4. Seal ops, in the order placed. */
    for (unsigned i = 0; i < w->n; i++) {
        machine_seal_ops(w->machines[i]);
        uam_machine_slots_park(w->machines[i]);
    }
    /* The threaded runner and host input (REDESIGN 22.9, decision 8): a live backend a
     * device of a machine took (a stream's taker is set by its device's seal op). */
    if (w->runner && w->runner->thr) {
        unsigned count = 0;
        for (uam_brick *br = w->own; br; br = br->next) {
            const uam_backend *be = uam_brick_backend(br);
            if (!be || !be->taker || !be->taker->machine || !uam_backend_live(be))
                continue;
            char ra[200], rb[200], t[160], reason[400];
            snprintf(reason, sizeof(reason), "is live (its input comes from the host as it "
                     "runs), taken by %.140s: host input does not take the machines on several "
                     "host threads (REDESIGN 22.9; scripted input does; the turn runner takes "
                     "it)", brick_text(be->taker, t, sizeof(t)));
            refuse_text(w, &count, brick_text(&w->runner->brick, ra, sizeof(ra)),
                        brick_text(br, rb, sizeof(rb)), reason);
        }
        if (count) {
            w->phase = UAM_SEAL_REFUSED;
            return UAM_ERR_INVALID;
        }
    }

    /* 5. Fix: no more bricks or joins; the CPU models stand. */
    w->phase = UAM_SEAL_FIXED;
    for (unsigned i = 0; i < w->n; i++)
        for (uint32_t h = 0; h < w->machines[i]->nharts; h++) {
            uam_cpu *cpu = w->machines[i]->harts[h]->cpu;
            cpu->model_fixed = true;
            cpu->fp.arch = cpu->isa->fp_arch;   /* the F profile's rules (cpu.h) */
        }

    /* 6. List: each machine's bricks in the order placed. */
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        uint32_t n = 0;
        for (uam_brick *b = m->bricks; b; b = b->next)
            n++;
        free(m->list);
        m->list = calloc(n ? n : 1, sizeof(*m->list));
        if (!m->list) {
            w->phase = UAM_SEAL_REFUSED;
            return UAM_ERR_NOMEM;
        }
        m->nlist = 0;
        for (uam_brick *b = m->bricks; b; b = b->next)
            m->list[m->nlist++] = b;
    }

    /* 7. Reset: each machine at its reset address, the first reset it sees. */
    for (unsigned i = 0; i < w->n; i++) {
        uam_machine *m = w->machines[i];
        uam_machine_reset(m, m->reset_pc);
        /* The places the regions decode at now are the sealed ones: a snapshot holds the
         * place of each region a run moves or enables away from it (snapshot.c). */
        uint32_t n = 0;
        for (unsigned k = 0; k < m->nspaces; k++)
            n += m->spaces[k]->bus->n_regions;
        free(m->seal_bases);
        if (!(m->seal_bases = malloc(sizeof(*m->seal_bases) * (n ? n : 1)))) {
            w->phase = UAM_SEAL_REFUSED;
            return UAM_ERR_NOMEM;
        }
        n = 0;
        for (unsigned k = 0; k < m->nspaces; k++)
            n += uam_bus_seal_places(m->spaces[k]->bus, m->seal_bases, n);
    }
    atomic_fetch_add(&g_sealed_worlds, 1);
    return UAM_OK;
}
