/*
 * turn_runner.c - The world's runner (world.h): the turn runner, a brick of the world
 * and of no machine. It runs one machine's harts in instruction slices
 * (uam_machine_run) and the machines of a world in turn (uam_world_run), keeps where
 * each machine's turns stand, and holds the host loop attached to the world.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/machine_core.h"

static void runner_destroy(uam_brick *b)
{
    uam_runner *r = (uam_runner *)(void *)b;
    free(r->turns);
    free(r->groups);
    free(r->gmembers);
    free(r->mgroups);
    free(r->mact);
    free(r->win);
    free(r->xb);
    free(r->pub);
    r->pub = NULL;
    r->win = NULL;
    r->xb = NULL;
    r->n_win = 0;
    r->turns = NULL;
    r->groups = NULL;
    r->gmembers = NULL;
    r->mgroups = NULL;
    r->mact = NULL;
    r->n_turns = r->n_groups = r->n_mact = 0;
}

static const uam_brick_type turn_runner_type = {
    .kind = UAM_KIND_RUNNER, .type = "turn-runner", .flags = UAM_BRICK_STATELESS,
    .destroy = runner_destroy,
};

/* The threaded runner (threaded_runner.c): the same runner, its turns kept alike, with its
 * workers beside (r->thr). */
static void threaded_destroy(uam_brick *b)
{
    uam_runner *r = (uam_runner *)(void *)b;
    uam_threaded_free(r);
    runner_destroy(b);
}

static const uam_brick_type threaded_runner_type = {
    .kind = UAM_KIND_RUNNER, .type = "threaded-runner", .flags = UAM_BRICK_STATELESS,
    .destroy = threaded_destroy,
};

/* ---- placing --------------------------------------------------------------------------- */

static uam_runner *runner_new(uam_world *w, const char *name, const uam_brick_type *type)
{
    if (w->runner) {
        uam_log(UAM_LOG_ERROR, "world", "placing runner \"%s\" (%s): the world has runner "
                "\"%s\" (%s) already: one runner runs a world", name ? name : "",
                type->type, w->runner->brick.name, w->runner->brick.type->type);
        return NULL;
    }
    if (w->phase != UAM_SEAL_OPEN) {
        uam_log(UAM_LOG_ERROR, "world", "placing runner \"%s\": the world is sealed",
                name ? name : "");
        return NULL;
    }
    if (!uam_brick_name_valid(name)) {
        uam_log(UAM_LOG_ERROR, "world", "placing runner \"%s\": a name is [a-z0-9_.-]+",
                name ? name : "");
        return NULL;
    }
    for (const uam_brick *had = w->own; had; had = had->next) {
        if (!strcmp(had->name, name)) {
            uam_log(UAM_LOG_ERROR, "world", "placing runner \"%s\" (%s): the world has \"/%s\" "
                    "(%s) already", name, type->type, had->name, had->type->type);
            return NULL;
        }
    }
    uam_runner *r = calloc(1, sizeof(*r));
    char *nm = strdup(name);
    if (!r || !nm) {
        free(r);
        free(nm);
        uam_log(UAM_LOG_ERROR, "world", "placing runner \"%s\": out of memory", name);
        return NULL;
    }
    r->brick = (uam_brick){ .type = type, .name = nm };
    r->running = r->ended_by = r->end_pending = r->caught_stop = r->step_i = -1;
    w->runner = r;
    uam_world_own_add(w, &r->brick);
    return r;
}

uam_brick *uam_world_add_turn_runner(uam_world *w, const char *name)
{
    uam_runner *r = w ? runner_new(w, name, &turn_runner_type) : NULL;
    return r ? &r->brick : NULL;
}

uam_brick *uam_world_add_threaded_runner(uam_world *w, const char *name,
                                         const uam_threaded_runner_config *cfg)
{
    uam_runner *r = w ? runner_new(w, name, &threaded_runner_type) : NULL;
    if (r && !(r->thr = uam_threaded_new(w, cfg))) {
        uam_log(UAM_LOG_ERROR, "world", "placing runner \"%s\": out of memory", name);
        uam_world_runner_free(w);
        return NULL;
    }
    return r ? &r->brick : NULL;
}

bool uam_world_fill_runner(uam_world *w)
{
    return w->runner || runner_new(w, "runner", &turn_runner_type);
}

void uam_world_runner_free(uam_world *w)
{
    if (!w->runner)
        return;
    uam_world_own_remove(w, &w->runner->brick);
    w->runner->brick.type->destroy(&w->runner->brick);
    free((char *)w->runner->brick.name);
    free(w->runner);
    w->runner = NULL;
}

uam_brick *uam_world_runner(uam_world *w)
{
    return w && w->runner ? &w->runner->brick : NULL;
}

/* ---- the host loop --------------------------------------------------------------------- */

uam_status uam_world_take_host(uam_world *w, void *host, void (*gone)(void *host))
{
    if (!w || w->phase != UAM_SEAL_FIXED || !w->runner)
        return UAM_ERR_INVALID;
    if (w->runner->thr) {
        uam_log(UAM_LOG_ERROR, "world", "attaching the host loop: runner \"%s\" (%s) runs the "
                "machines on several host threads, which host input does not take (REDESIGN "
                "22.9: the turn runner gives the same result)", w->runner->brick.name,
                w->runner->brick.type->type);
        return UAM_ERR_INVALID;
    }
    if (w->runner->host && w->runner->host != host)
        return UAM_ERR_EXISTS;
    w->runner->host = host;
    w->runner->host_gone = gone;
    return UAM_OK;
}

void uam_world_drop_host(uam_world *w, void *host)
{
    if (w && w->runner && w->runner->host == host) {
        w->runner->host = NULL;
        w->runner->host_wait = NULL;
        w->runner->host_gone = NULL;
    }
}

void uam_world_host_gone(uam_world *w)
{
    void *host = w && w->runner ? w->runner->host : NULL;
    if (host && w->runner->host_gone)
        w->runner->host_gone(host);
    uam_world_drop_host(w, host);
}

void uam_world_set_host_wait(uam_world *w, void *host, bool (*fn)(void *host))
{
    if (w && w->runner && w->runner->host == host)
        w->runner->host_wait = fn;
}

bool uam_world_machine_parked_(const uam_machine *m)
{
    const uam_world *w = m->world;
    const uam_runner *r = w->runner;
    for (unsigned i = 0; r && w->n > 1 && i < r->n_turns; i++)
        if (r->turns[i].m == m)
            return r->turns[i].parked && !r->turns[i].done;
    return false;
}

bool uam_world_turn_ending(const uam_world *w)
{
    return w && w->runner && w->runner->stop_injected;
}

bool uam_world_stop_pending(const uam_world *w, int64_t *status)
{
    const uam_runner *r = w ? w->runner : NULL;
    if (r && r->thr)
        return uam_threaded_stop_pending(w, status);
    const bool asked = r && atomic_load_explicit(&r->stop, memory_order_acquire);
    if (status)
        *status = asked ? r->stop_status : 0;
    return asked;
}

/* ---- one machine ----------------------------------------------------------------------- */

uam_stop_reason uam_machine_run(uam_machine *m, uint64_t max_insns)
{
    if (!uam_world_sealed(m->world)) {
        uam_log(UAM_LOG_ERROR, "machine", "running %s: its world is not sealed (uam_world_seal)",
                uam_machine_name(m));
        return UAM_STOP_ERROR;
    }
    if (m->remote_busy) {
        uam_log(UAM_LOG_ERROR, "machine", "running %s: it is in the middle of an access through a "
                "remote window, whose owner runs", uam_machine_name(m));
        return UAM_STOP_ERROR;
    }
    uam_machine_touch_(m);   /* run alone, outside the world's runner: restore_changed */
    return m->cycle ? uam_run_harts_cycles(&m->run, max_insns) : uam_run_harts(&m->run, max_insns);
}


/* ---- world time ---------------------------------------------------------------------- */

static uint64_t sat_add(uint64_t a, uint64_t b)
{
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

uint64_t uam_world_unit(const uam_world *w)
{
    return w->hub ? uam_link_hub_get_config(w->hub)->unit_hz : UAM_LINK_UNIT_HZ;
}

uint64_t uam_machine_world_time(const uam_machine *m)
{
    uam_clock *c = uam_machine_clock((uam_machine *)m);
    uint64_t hz = uam_clock_hz(c), unit = uam_world_unit(m->world);
    return uam_world_from_ticks(uam_clock_now(c), hz, hz && unit % hz == 0 ? unit / hz : 0, unit);
}

uint64_t uam_world_time(const uam_world *w)
{
    uint64_t t = w->n ? UINT64_MAX : 0;
    for (unsigned i = 0; i < w->n; i++) {
        uint64_t v = uam_machine_world_time(w->machines[i]);
        if (v < t)
            t = v;
    }
    return t;
}

/* ---- the lookahead graph, made at sealing ---------------------------------------------- */

/* Machine m's index in w (in the order created). */
static unsigned world_index(const uam_world *w, const uam_machine *m)
{
    unsigned i = 0;
    while (i < w->n && w->machines[i] != m)
        i++;
    return i;
}

/* Find, or add, bus `name`; its index (-1: out of memory). */
static int bus_index(char (**names)[UAM_LINK_NAME_MAX], unsigned *n, const char *name)
{
    for (unsigned i = 0; i < *n; i++)
        if (!strcmp((*names)[i], name))
            return (int)i;
    char (*nn)[UAM_LINK_NAME_MAX] = realloc(*names, (*n + 1) * sizeof(*nn));
    if (!nn)
        return -1;
    *names = nn;
    snprintf(nn[*n], UAM_LINK_NAME_MAX, "%s", name);
    return (int)(*n)++;
}

void uam_world_turns_members(uam_world *w)
{
    uam_runner *r = w->runner;
    unsigned top = 0;
    for (unsigned i = 0; r && i < r->n_turns; i++) {
        uam_turn *t = &r->turns[i];
        t->member = w->hub && t->m->link_node ? uam_link_hub_member_of(w->hub, t->m->link_node)
                                              : -1;
        if (t->member >= 0 && (unsigned)t->member + 1 > top)
            top = (unsigned)t->member + 1;
    }
    if (r && top > r->n_mact) {
        uint64_t *a = realloc(r->mact, top * sizeof(*a));
        if (a) {
            r->mact = a;
            r->n_mact = top;
        }
    }
}

/* The world's windows as pairs of reader and owner, in the order the readers were created
 * and their windows placed, then ordered so that an owner that reads another comes after
 * it (the bound of catching a machine up takes in the bounds of the machines it reads). */
static uam_status windows_find(uam_world *w, uam_runner *r)
{
    const unsigned n = w->n;
    for (unsigned i = 0; i < n; i++)
        for (const uam_brick *b = w->machines[i]->bricks; b; b = b->next) {
            const uam_machine *o = uam_brick_remote_owner(b);
            if (!o)
                continue;
            const unsigned oi = world_index(w, o);
            bool had = false;
            for (unsigned k = 0; k < r->n_win && !had; k++)
                had = r->win[k].reader == i && r->win[k].owner == oi;
            if (had)
                continue;
            struct uam_turn_window *v = realloc(r->win, (r->n_win + 1) * sizeof(*v));
            if (!v)
                return UAM_ERR_NOMEM;
            r->win = v;
            r->win[r->n_win++] = (struct uam_turn_window){ .reader = i, .owner = oi };
        }
    if (!r->n_win)
        return UAM_OK;
    if (!(r->xb = calloc(n, sizeof(*r->xb))))
        return UAM_ERR_NOMEM;
    /* depth of an owner: the longest chain of windows below it (no cycle: fit refused it) */
    unsigned *depth = calloc(n, sizeof(*depth));
    if (!depth)
        return UAM_ERR_NOMEM;
    for (unsigned round = 0; round < n; round++)
        for (unsigned k = 0; k < r->n_win; k++) {
            unsigned d = depth[r->win[k].owner] + 1;
            if (d > depth[r->win[k].reader] && d <= n)
                depth[r->win[k].reader] = d;
        }
    for (unsigned a = 1; a < r->n_win; a++)   /* stable: by the owner's depth */
        for (unsigned b = a; b > 0 && depth[r->win[b - 1].owner] > depth[r->win[b].owner]; b--) {
            struct uam_turn_window t = r->win[b];
            r->win[b] = r->win[b - 1];
            r->win[b - 1] = t;
        }
    free(depth);
    return UAM_OK;
}

uam_status uam_world_turns_seal(uam_world *w)
{
    uam_runner *r = w->runner;
    const unsigned n = w->n;
    r->turns = aligned_alloc(_Alignof(uam_turn), (n ? n : 1) * sizeof(*r->turns));
    if (r->turns)
        memset(r->turns, 0, (n ? n : 1) * sizeof(*r->turns));
    r->pub = aligned_alloc(_Alignof(uam_pub), (n ? n : 1) * sizeof(*r->pub));
    if (!r->turns || !r->pub)
        return UAM_ERR_NOMEM;
    for (unsigned i = 0; i < (n ? n : 1); i++) {
        atomic_init(&r->pub[i].act, 0);
        atomic_init(&r->pub[i].state, UAM_PUB_RUNNING);
        atomic_init(&r->pub[i].sleepers, 0);
        atomic_init(&r->pub[i].park, 0);
    }
    r->n_turns = n;
    r->unit_hz = uam_world_unit(w);
    for (unsigned i = 0; i < n; i++) {
        uam_turn *t = &r->turns[i];
        t->m = w->machines[i];
        t->reason = UAM_STOP_NONE;
        t->hz = uam_clock_hz(uam_machine_clock(t->m));
        t->per_tick = t->hz && r->unit_hz % t->hz == 0 ? r->unit_hz / t->hz : 0;
        t->member = -1;
    }

    /* The buses, in the order first named (the machines in the order created, their ports
     * in the order added); a group of the machines on each that has two at least. */
    char (*names)[UAM_LINK_NAME_MAX] = NULL;
    unsigned n_names = 0;
    uam_status st = UAM_OK;
    for (unsigned i = 0; i < n && st == UAM_OK; i++) {
        uam_link_node *node = w->machines[i]->link_node;
        for (unsigned k = 0; node && k < uam_link_node_ports(node); k++)
            if (bus_index(&names, &n_names, uam_link_port_bus(uam_link_node_port(node, k))) < 0)
                st = UAM_ERR_NOMEM;
    }
    unsigned cap = 0, n_cross = 0;
    for (unsigned i = 0; i < n; i++) {
        cap += w->machines[i]->link_node ? uam_link_node_ports(w->machines[i]->link_node) : 0;
        for (uint32_t k = 0; k < w->machines[i]->n_joins; k++)
            n_cross += w->machines[i]->joins[k].cross != NULL;
    }
    cap += 2 * n_cross;
    /* Remote windows: each pair of reader and owner once (sealing refused two readers of
     * one owner and cycles). */
    if (windows_find(w, r) != UAM_OK) {
        free(names);
        return UAM_ERR_NOMEM;
    }
    cap += 2 * r->n_win;
    r->groups = calloc(n_names + n_cross + r->n_win ? n_names + n_cross + r->n_win : 1,
                       sizeof(*r->groups));
    r->gmembers = calloc(cap ? cap : 1, sizeof(*r->gmembers));
    r->mgroups = calloc(cap ? cap : 1, sizeof(*r->mgroups));
    if (st != UAM_OK || !r->groups || !r->gmembers || !r->mgroups) {
        free(names);
        return UAM_ERR_NOMEM;
    }
    unsigned used = 0;
    for (unsigned b = 0; b < n_names; b++) {
        uam_turn_group *g = &r->groups[r->n_groups];
        g->first = used;
        g->n = 0;
        for (unsigned i = 0; i < n; i++) {
            uam_link_node *node = w->machines[i]->link_node;
            uint64_t lat = UAM_LINK_NEVER;
            for (unsigned k = 0; node && k < uam_link_node_ports(node); k++) {
                const uam_link_port *p = uam_link_node_port(node, k);
                if (!strcmp(uam_link_port_bus(p), names[b]) && uam_link_port_latency_units(p) < lat)
                    lat = uam_link_port_latency_units(p);
            }
            if (lat != UAM_LINK_NEVER)
                r->gmembers[used + g->n++] = (uam_turn_member){ .machine = i, .lat = lat };
        }
        if (g->n >= 2) {
            used += g->n;
            r->n_groups++;
        }
    }
    free(names);
    /* A cross wire is an edge from its output's machine to its input's: a group of the two
     * in which only the sender is heard (the receiver's latency never ends), one per pair
     * of machines at the least latency of the wires between them, in the order drawn. */
    for (unsigned i = 0; i < n; i++) {
        const uam_machine *m = w->machines[i];
        for (uint32_t k = 0; k < m->n_joins; k++) {
            const uam_cross_wire *x = m->joins[k].cross;
            if (!x)
                continue;
            const unsigned to = world_index(w, x->in->brick->machine);
            uam_turn_member *had = NULL;
            for (unsigned g = 0; g < r->n_groups && !had; g++) {
                uam_turn_member *e = &r->gmembers[r->groups[g].first];
                if (r->groups[g].n == 2 && e[0].machine == i && e[1].machine == to
                    && e[1].lat == UAM_LINK_NEVER)
                    had = &e[0];
            }
            if (had) {
                if (x->lat < had->lat)
                    had->lat = x->lat;
                continue;
            }
            uam_turn_group *g = &r->groups[r->n_groups++];
            g->first = used;
            g->n = 2;
            r->gmembers[used++] = (uam_turn_member){ .machine = i, .lat = x->lat };
            r->gmembers[used++] = (uam_turn_member){ .machine = to, .lat = UAM_LINK_NEVER };
        }
    }
    /* A window is an edge of latency 0 from its reader to its owner: a group of the two in
     * which only the reader is heard. The owner never passes its reader's time; what bounds
     * the owner bounds the reader too (grants_all, windows_bound). */
    for (unsigned k = 0; k < r->n_win; k++) {
        uam_turn_group *g = &r->groups[r->n_groups++];
        g->first = used;
        g->n = 2;
        r->gmembers[used++] = (uam_turn_member){ .machine = r->win[k].reader, .lat = 0 };
        r->gmembers[used++] = (uam_turn_member){ .machine = r->win[k].owner,
                                                 .lat = UAM_LINK_NEVER };
    }
    /* Each machine's groups. */
    unsigned at = 0;
    for (unsigned i = 0; i < n; i++) {
        uam_turn *t = &r->turns[i];
        t->g_first = at;
        for (unsigned g = 0; g < r->n_groups; g++)
            for (unsigned k = 0; k < r->groups[g].n; k++)
                if (r->gmembers[r->groups[g].first + k].machine == i)
                    r->mgroups[at++] = g;
        t->g_n = at - t->g_first;
    }
    uam_world_turns_members(w);
    if (st == UAM_OK && r->thr)
        st = uam_threaded_seal(w);

    return st;
}

/* ---- grants ----------------------------------------------------------------------------- */

/* A group's two least act + lat. */
static void group_best(uam_runner *r, uam_turn_group *g)
{
    uint64_t b1 = UAM_LINK_NEVER, b2 = UAM_LINK_NEVER;
    unsigned of = UINT32_MAX;
    for (unsigned k = 0; k < g->n; k++) {
        const uam_turn_member *e = &r->gmembers[g->first + k];
        uint64_t v = sat_add(r->turns[e->machine].act, e->lat);
        if (v < b1) {
            b2 = b1;
            b1 = v;
            of = e->machine;
        } else if (v < b2) {
            b2 = v;
        }
    }
    g->best1 = b1;
    g->best2 = b2;
    g->best1_of = of;
}

/* The earliest time a message from another machine can reach machine i. */
static uint64_t heard(const uam_runner *r, unsigned i)
{
    const uam_turn *t = &r->turns[i];
    uint64_t v = UAM_LINK_NEVER;
    for (unsigned k = 0; k < t->g_n; k++) {
        const uam_turn_group *g = &r->groups[r->mgroups[t->g_first + k]];
        uint64_t c = g->best1_of == i ? g->best2 : g->best1;
        if (c < v)
            v = c;
    }
    return v;
}

/*
 * Remote windows. A reader's access at world time t brings its owner up to t, so the
 * owner may then act at any time before t: t must not pass what bounds the owner from
 * every machine but the reader (a message, a cross-wire change or another window's
 * catch-up can reach the owner no sooner: a machine's in-edges, each its act plus the
 * latency; what the hub holds for it; and, through the windows the owner reads in turn,
 * the bounds of those owners). That bound, xb, is the owner's grant less its reader's own
 * edges; it bounds the reader's grant. The owner's own grant has the reader's edge of
 * latency 0, so the owner never stands past its reader's time. A stopped owner is never
 * run again: nothing bounds a catch-up of it.
 */
static void windows_bound(uam_runner *r, uam_link_hub *held)
{
    for (unsigned k = 0; k < r->n_win; k++) {
        const unsigned rd = r->win[k].reader, o = r->win[k].owner;
        const uam_turn *t = &r->turns[o];
        uint64_t b = UAM_LINK_NEVER;
        if (!t->done) {
            for (unsigned j = 0; j < t->g_n; j++) {
                const uam_turn_group *g = &r->groups[r->mgroups[t->g_first + j]];
                for (unsigned e = 0; e < g->n; e++) {
                    const uam_turn_member *m = &r->gmembers[g->first + e];
                    if (m->machine == o || m->machine == rd)
                        continue;
                    uint64_t v = sat_add(r->turns[m->machine].act, m->lat);
                    if (v < b)
                        b = v;
                }
            }
            if (held && t->member >= 0) {
                uint64_t l = uam_link_hub_held_limit(held, (unsigned)t->member);
                if (l < b)
                    b = l;
            }
            for (unsigned q = 0; q < k; q++)   /* the owners it reads, bounded before it */
                if (r->win[q].reader == o && r->xb[r->win[q].owner] < b)
                    b = r->xb[r->win[q].owner];
        }
        r->xb[o] = b;
        if (b < r->turns[rd].grant)
            r->turns[rd].grant = b;
    }
}

/* Every machine's act and grant, from where every machine stands; what the hub holds on
 * an arbitrated bus released where it can be, and the rest bounding the grants. */
static void grants_all(uam_world *w, uam_runner *r)
{
    const unsigned n = r->n_turns;
    for (unsigned i = 0; i < n; i++) {
        uam_turn *t = &r->turns[i];
        t->act = t->done || t->parked ? UAM_LINK_NEVER : t->time;
    }
    /* A waiting machine acts when a message reaches it: relax to a fixed point (at most
     * one round per machine, the latencies being positive). */
    bool fresh = false;
    for (unsigned round = 0; r->n_parked && round <= n; round++) {
        for (unsigned g = 0; g < r->n_groups; g++)
            group_best(r, &r->groups[g]);
        fresh = true;
        bool changed = false;
        for (unsigned i = 0; i < n; i++) {
            uam_turn *t = &r->turns[i];
            if (t->parked && !t->done) {
                uint64_t v = heard(r, i);
                if (v < t->act) {
                    t->act = v;
                    changed = true;
                    fresh = false;
                }
            }
        }
        if (!changed)
            break;
    }
    if (!fresh)
        for (unsigned g = 0; g < r->n_groups; g++)
            group_best(r, &r->groups[g]);
    uam_link_hub *h = w->hub;
    bool holds = h && uam_link_hub_holds(h);
    if (holds) {
        for (unsigned k = 0; k < r->n_mact; k++)
            r->mact[k] = UAM_LINK_NEVER;
        for (unsigned i = 0; i < n; i++)
            if (r->turns[i].member >= 0)
                r->mact[r->turns[i].member] = r->turns[i].act;
        uam_link_hub_release(h, r->mact);
        holds = uam_link_hub_holds(h);
    }
    for (unsigned i = 0; i < n; i++) {
        uam_turn *t = &r->turns[i];
        t->grant = heard(r, i);
        if (holds && t->member >= 0) {
            uint64_t l = uam_link_hub_held_limit(h, (unsigned)t->member);
            if (l < t->grant)
                t->grant = l;
        }
    }
    if (r->n_win)
        windows_bound(r, holds ? h : NULL);
}

/* Machine k ran: only the machines that hear from it have a new grant. */
static void grants_after(uam_runner *r, unsigned k)
{
    uam_turn *t = &r->turns[k];
    t->act = t->time;
    for (unsigned j = 0; j < t->g_n; j++) {
        uam_turn_group *g = &r->groups[r->mgroups[t->g_first + j]];
        group_best(r, g);
        for (unsigned e = 0; e < g->n; e++) {
            unsigned i = r->gmembers[g->first + e].machine;
            r->turns[i].grant = heard(r, i);
        }
    }
}

static void publish(uam_runner *r, unsigned i);

static void hold_fire(void *ctx) { (void)ctx; }

/* A machine whose harts all wait, with nothing armed before tick `to` (later than its clock):
 * run on, waiting, to that tick, as its turn would run it, the timers due there not fired. The
 * host is not looked at: input read here would enter where the machine slept, which the
 * others may be past already, and what it did in answer would reach them late. */
static void wait_to(uam_machine *m, uint64_t to)
{
    uam_clock *c = uam_machine_clock(m);
    const uint64_t saved = uam_machine_max_time(m);
    const uam_run_host host = m->run.host;
    uam_timer hold;
    uam_timer_init(&hold, hold_fire, NULL);
    hold.host = true;
    uam_clock_arm(c, &hold, to + 1);
    m->run.host.poll = NULL;
    m->run.host.idle = NULL;
    uam_machine_set_max_time(m, to);
    m->snap_touched = true;
    uam_machine_run(m, 0);
    uam_machine_set_max_time(m, saved);
    m->run.host = host;
    uam_clock_cancel(c, &hold);
}

/* A machine that was parked runs (woken by a message handed over, caught up for a window
 * access, or run on to a pause of a recorded run): a change of a slot or a drive asked for
 * meanwhile, which waits for the machine to be woken (change.h), enters after where it now
 * stands, or waits on if it parked again. */
static void changes_after(uam_turn *t)
{
    if (!uam_machine_changes_wait_(t->m))
        return;
    if (t->parked)
        t->m->run.host_input = true;   /* (its idle may have taken the mark) */
    else
        uam_machine_changes_woken_(t->m);
}

/* Waiting machines that something woke: a timer armed (a message in flight is one), a
 * message handed over at once, or host input (hostloop.c marks the machine's run). Host
 * input comes from outside the world's time: a machine it wakes first skips to the time of
 * the machine furthest on, as if it had waited until then, so that what it does in answer
 * reaches every machine no sooner than where it stands (the others ran on grants that took
 * it to be asleep). Its input is then read in its own run. A change of a slot or a drive
 * asked for from outside meanwhile (change.h), and what a tool entered into an input stream
 * (input.h), enter the tick after, wherever the machine stands then. A machine a timer woke,
 * where host input is recorded, skips the same way, up to the timer. */
static bool wake(uam_world *w, uam_runner *r)
{
    bool any = false;
    for (unsigned i = 0; i < r->n_turns; i++) {
        uam_turn *t = &r->turns[i];
        if (!t->parked || t->done)
            continue;
        uam_machine_take_in(t->m);   /* what reached it through its crossing queues */
        uam_link_node *node = t->m->link_node;
        uam_clock *c = uam_machine_clock(t->m);
        const bool handed = node && uam_link_node_received(node) != t->seen;
        const bool woken = handed || uam_clock_next(c) != UINT64_MAX;
        /* Its input is recorded or replayed, or the host may change its slots or drives, or
         * a tool enter input: when what comes from outside enters matters to the others
         * (below). */
        const bool kept = (__builtin_expect(w->rec != NULL, 0) && uam_record_takes_(w, t->m))
                          || ((t->m->changes || t->m->tools) && t->m->run.host.poll);
        if (handed || (woken && !kept)) {
            t->parked = false;
            changes_after(t);
            r->n_parked--;
            any = true;
        } else if (woken || t->m->run.host_input) {
            const bool asked = t->m->run.host_input;
            if (asked && !t->m->run.host.poll) {
                /* No poll takes the mark: a change asked for set it (change.h), which enters
                 * below, or which a restore dropped. */
                t->m->run.host_input = false;
                if (!woken && !uam_machine_changes_wait_(t->m))
                    continue;
            }
            uint64_t far = 0;
            for (unsigned k = 0; k < r->n_turns; k++) {
                uint64_t v = uam_machine_world_time(r->turns[k].m);
                if (v > far)
                    far = v;
            }
            /* No further than the earliest time a message can still reach it (its act in the
             * grants: the others ran on that), so that none reaches it late and the replay,
             * its entry armed, goes the same way; nor than what is armed on it: woken by a
             * timer or a message it waits on until then, but its run may look at the host
             * first, and what it read would enter where it slept. */
            if (kept) {
                const uint64_t h = heard(r, i);
                if (h < far)
                    far = h > t->time ? h : t->time;
            }
            uint64_t at = uam_world_to_ticks(far, t->hz, t->per_tick, r->unit_hz);
            if (at > uam_clock_next(c))
                at = uam_clock_next(c);
            if (at > uam_clock_now(c) && at != UINT64_MAX)
                wait_to(t->m, at);
            if (asked && uam_machine_changes_wait_(t->m))
                uam_machine_changes_woken_(t->m);
            t->now = uam_clock_now(c);
            t->time = uam_world_from_ticks(t->now, t->hz, t->per_tick, r->unit_hz);
            t->need = uam_turn_need(t, UAM_STOP_NONE, r->unit_hz);
            t->parked = false;
            r->n_parked--;
            any = true;
        }
        if (!t->parked)
            publish(r, i);
    }
    return any;
}

/* ---- the machines of a world in turn --------------------------------------------------- */

/* Machine t->m ran (a turn, or a catch-up from a window access): where it stands now, and
 * whether it stopped or waits; `saved` is its own time limit. True: its state changed. */
static bool turn_ran(uam_runner *r, uam_turn *t, uam_stop_reason res, uint64_t saved)
{
    uam_machine *m = t->m;
    t->now = uam_clock_now(uam_machine_clock(m));
    t->time = uam_world_from_ticks(t->now, t->hz, t->per_tick, r->unit_hz);
    t->need = uam_turn_need(t, res, r->unit_hz);
    switch (res) {
    case UAM_STOP_NONE:
    case UAM_STOP_INSN_LIMIT:
        return false;
    case UAM_STOP_TIME_LIMIT:
        /* at its own limit, or short of it before an instruction that would end past it */
        if (saved && (t->now >= saved || uam_run_hold(&m->run) > saved)) {
            t->done = true;
            t->reason = res;
            return true;
        }
        return false;
    case UAM_STOP_DEADLOCK:
        t->parked = true;   /* only a message can wake it */
        t->seen = m->link_node ? uam_link_node_received(m->link_node) : 0;
        r->n_parked++;      /* (the turn runner's; the threaded runner keeps its own) */
        return true;
    default:
        t->done = true;
        t->reason = res;
        return true;
    }
}

/* Machine i's turn ended (or it was caught up, woken, or a run began): what it publishes
 * (uam_pub), one release store of its act, and its state when that changed. */
static void publish(uam_runner *r, unsigned i)
{
    const uam_turn *t = &r->turns[i];
    atomic_store_explicit(&r->pub[i].act, t->done ? UAM_LINK_NEVER : t->time,
                          memory_order_release);
    const uint32_t st = t->parked && !t->done ? UAM_PUB_PARKED : UAM_PUB_RUNNING;
    if (atomic_load_explicit(&r->pub[i].state, memory_order_relaxed) != st)
        atomic_store_explicit(&r->pub[i].state, st, memory_order_release);
}

uint64_t uam_world_published(const uam_world *w, unsigned i, bool *parked)
{
    const uam_runner *r = w ? w->runner : NULL;
    if (!r || !r->pub || i >= r->n_turns) {
        if (parked)
            *parked = false;
        return 0;
    }
    if (parked)
        *parked = atomic_load_explicit(&r->pub[i].state, memory_order_acquire) == UAM_PUB_PARKED;
    return atomic_load_explicit(&r->pub[i].act, memory_order_acquire);
}

/* End the turn of the machine running, as a stop does (uam_world_stop; it does not count as
 * that machine's stop). */
static void end_turn(uam_runner *r)
{
    int i = r->running;
    if (i < 0 || r->stop_injected)
        return;
    uam_machine *m = r->turns[i].m;
    if (uam_machine_stop_pending(m))
        return;
    r->stop_had = uam_machine_stop_status(m);
    r->stop_injected = true;
    uam_machine_request_stop(m);
    if (m->run.running)
        uam_cpu_request_exit(m->run.running);
}

void uam_world_end_turn(uam_world *w)
{
    end_turn(w->runner);
}

/*
 * A window access of `reader` needs machine `oi` up to tick `target` (its clock's): run it
 * there, its events at that tick excluded, on this thread, from inside the access. Nothing
 * of the reader is touched: the owner's run is its own run state, executors and clock, the
 * origin provider is put back when it ends, and what it sends the reader (a cross-wire
 * change, a message) is a timer of the reader due no sooner than the reader's turn ends
 * (the reader's grant is bounded by the owner's edges to it). While it runs the reader is
 * marked busy: running it or taking or restoring its snapshot is refused. A waiting owner
 * that nothing woke stays where it is (it would stop at once), as does a stopped one.
 */
uam_status uam_world_catch_up(uam_world *w, unsigned oi, uint64_t target, uam_machine *reader)
{
    uam_runner *r = w->runner;
    uam_turn *t = &r->turns[oi];
    uam_machine *o = t->m;
    if (t->done)
        return UAM_OK;
    uam_machine_take_in(o);   /* what other machines sent it, before it runs */
    if (t->parked) {
        uam_link_node *node = o->link_node;
        if (uam_clock_next(uam_machine_clock(o)) == UINT64_MAX
            && !(node && uam_link_node_received(node) != t->seen))
            return UAM_OK;   /* (host input waiting does not count: the runner wakes it) */
        t->parked = false;
        if (r->threads_on)
            uam_threaded_owner_woken(w, oi);
        else
            r->n_parked--;
    }
    if (o->run.in_run || o->remote_busy)
        return UAM_ERR_INVALID;
    const uint64_t saved = uam_machine_max_time(o);
    uam_machine_set_max_time(o, saved && saved < target ? saved : target);
    reader->remote_busy++;
    o->snap_touched = true;   /* uam_world_snapshot_restore_changed */
    uam_stop_reason res = uam_machine_run(o, 0);
    reader->remote_busy--;
    uam_machine_set_max_time(o, saved);
    if (r->threads_on) {   /* the owner's worker is the reader's: its own bookkeeping */
        uam_threaded_caught(w, oi, res, saved);
        return UAM_OK;
    }
    turn_ran(r, t, res, saved);
    changes_after(t);
    publish(r, oi);
    r->caught = true;
    if (t->done && r->end == UAM_WORLD_END_FIRST && r->running >= 0 && r->end_pending < 0) {
        r->end_pending = (int)oi;
        end_turn(r);
    }
    return UAM_OK;
}

int uam_world_caught_stop(const uam_world *w)
{
    return w && w->runner ? w->runner->caught_stop : -1;
}

/* The tools' calls refuse the threaded runner (REDESIGN 22.8, decision 8), with a line. */
static bool tools_refused(const uam_runner *r, const char *call)
{
    if (!r || !r->thr)
        return false;
    uam_log(UAM_LOG_ERROR, "world", "%s: runner \"%s\" (%s) runs the machines on several host "
            "threads, which the tools' calls do not take (REDESIGN 22.9: place the turn runner "
            "for a tool; the result is the same)", call, r->brick.name, r->brick.type->type);
    return true;
}

bool uam_world_resume(uam_world *w, unsigned i)
{
    uam_runner *r = w ? w->runner : NULL;
    if (tools_refused(r, "uam_world_resume"))
        return false;
    if (!r || i >= r->n_turns || !r->turns[i].done || r->caught_stop >= 0)
        return false;
    r->turns[i].done = false;
    r->turns[i].reason = UAM_STOP_NONE;
    if (r->ended_by == (int)i)
        r->ended_by = -1;
    r->resumed = true;
    return true;
}

bool uam_world_step(uam_world *w, unsigned i, uint64_t insns, bool *done)
{
    *done = false;
    if (tools_refused(w ? w->runner : NULL, "uam_world_step"))
        return true;
    if (!insns)
        return false;
    uam_world_step_until(w, i, insns, UAM_LINK_NEVER, done);
    return *done;
}

bool uam_world_step_until(uam_world *w, unsigned i, uint64_t insns, uint64_t until_time,
                          bool *done)
{
    uam_runner *r = w ? w->runner : NULL;
    *done = false;
    if (tools_refused(r, "uam_world_step_until"))
        return true;
    if (!r || i >= r->n_turns || r->turns[i].done)
        return true;
    if (!insns)
        return uam_world_run(w, until_time);
    r->step_i = (int)i;
    r->step_left = insns;
    const bool ended = uam_world_run(w, until_time);
    *done = !r->step_left && !r->turns[i].done && !r->stopped && r->caught_stop < 0
            && r->ended_by < 0;
    r->step_i = -1;
    r->step_left = 0;
    return ended;
}

uint64_t uam_machine_world_span(const uam_machine *m, uint64_t ticks)
{
    uam_clock *c = uam_machine_clock((uam_machine *)m);
    const uint64_t hz = uam_clock_hz(c), unit = uam_world_unit(m->world);
    if (!hz)
        return ticks;
    const unsigned __int128 t = ((unsigned __int128)ticks * unit + hz - 1) / hz;
    return t > UINT64_MAX ? UINT64_MAX : (uint64_t)t;
}

void uam_world_set_end(uam_world *w, uam_world_end end)
{
    if (w && w->runner)
        w->runner->end = end;
}

void uam_world_stop(uam_world *w, int64_t status)
{
    uam_runner *r = w ? w->runner : NULL;
    if (!r)
        return;
    if (r->thr) {   /* any thread, a signal handler */
        uam_threaded_stop(w, status);
        return;
    }
    r->stop_status = status;
    atomic_store_explicit(&r->stop, true, memory_order_release);   /* after the status */
    end_turn(r);   /* the running turn ends as a stop does; the machine does not count as stopped */
}

bool uam_world_stopped(const uam_world *w, int64_t *status)
{
    const uam_runner *r = w ? w->runner : NULL;
    if (status)
        *status = r && r->stopped ? r->stop_status : 0;
    return r && r->stopped;
}

int uam_world_ended_by(const uam_world *w)
{
    return w && w->runner ? w->runner->ended_by : -1;
}

uam_stop_reason uam_world_reason(const uam_world *w, unsigned i)
{
    const uam_runner *r = w->runner;
    return r && i < r->n_turns && r->turns[i].done ? r->turns[i].reason : UAM_STOP_NONE;
}

static bool world_run(uam_world *w, uint64_t until_time);

/* The runner's type tested once a call: the threaded runner's own run, or the turn
 * runner's. */
/*
 * A run under a recorder or a replayer ended at a time bound (record.h, "Worlds"): its
 * until_time, or under UAM_WORLD_END_FIRST the first stop's time. A machine taking a
 * recorded or replayed stream that waits parked (nothing armed) is run on, waiting, to the
 * bound, as the turn would have run it with its next entry armed past the bound (the
 * replay's case): so a pause point of a recording and of its replay stand alike.
 */
static void record_paused(uam_world *w, uint64_t until_time, bool ended)
{
    uam_runner *r = w->runner;
    uint64_t bound = until_time;
    if (ended) {
        if (r->ended_by < 0 || r->stopped || r->caught_stop >= 0)
            return;
        bound = r->turns[r->ended_by].time;
    }
    for (unsigned i = 0; i < r->n_turns; i++) {
        uam_turn *t = &r->turns[i];
        if (!t->parked || t->done || t->time >= bound || !uam_record_takes_(w, t->m))
            continue;
        uam_machine *m = t->m;
        uam_clock *c = uam_machine_clock(m);
        const uint64_t saved = uam_machine_max_time(m);
        uint64_t limit = uam_world_to_ticks(bound, t->hz, t->per_tick, r->unit_hz);
        if (saved && saved < limit)
            limit = saved;
        if (limit == UINT64_MAX || limit <= t->now)
            continue;
        wait_to(m, limit);
        t->now = uam_clock_now(c);
        t->time = uam_world_from_ticks(t->now, t->hz, t->per_tick, r->unit_hz);
        t->need = uam_turn_need(t, UAM_STOP_NONE, r->unit_hz);
        t->parked = false;
        changes_after(t);
        if (!r->threads_on && r->n_parked)
            r->n_parked--;
        publish(r, i);
    }
}

bool uam_world_run(uam_world *w, uint64_t until_time)
{
    const bool ended = w->runner && w->runner->thr ? uam_threaded_run(w, until_time)
                                                   : uam_world_turns_run(w, until_time);
    if (w->runner) {
        w->runner->last_until = until_time;
        w->runner->last_bounded = !ended;
        if (__builtin_expect(w->rec != NULL, 0))
            record_paused(w, until_time, ended);
    }
    return ended;
}

/* A pause point holds nothing in a crossing queue: every machine takes its queues in
 * before the run returns (crossing.c). */
bool uam_world_turns_run(uam_world *w, uint64_t until_time)
{
    const bool ended = world_run(w, until_time);
    if (w->xq_on)
        uam_world_take_in(w);
    return ended;
}

/*
 * No machine can take a turn (REDESIGN 22.17): may one be made to? A machine with a hart on
 * a cost table that stopped short of its turn's limit, before an instruction that would end
 * past it, runs only on a grant that reaches its need. Where instructions are longer than
 * the latencies between machines, every machine may be held so at once, each waiting for
 * another to move. Then, and only then, the machine furthest behind (ties: the first
 * created) takes one turn to its need, past its grant by that one instruction: the one
 * place a machine stands past a grant. Not while a machine is held only by `bound` (it would
 * run on in a run not cut there) or the one furthest behind needs to pass the bound: the
 * run ends there, and the next goes on. So whether and where it happens depends only on
 * where the machines stand when none can move, not on where runs are cut, nor on the
 * runner: the threaded runner, finding its workers all waiting, asks the same (`fresh`:
 * the grants made again here from the turn records). Its index; -1: none (the run ends);
 * -2: a machine can take a turn.
 */
int uam_world_turns_forced(uam_world *w, uint64_t bound, bool fresh)
{
    uam_runner *r = w->runner;
    if (fresh) {
        r->n_parked = 0;
        for (unsigned i = 0; i < r->n_turns; i++)
            r->n_parked += r->turns[i].parked && !r->turns[i].done;
        grants_all(w, r);
    }
    int least = -1;
    for (unsigned i = 0; i < r->n_turns; i++) {
        const uam_turn *t = &r->turns[i];
        if (t->done || t->parked)
            continue;
        if (t->grant >= t->need)
            return t->need <= bound ? -2 : -1;   /* it may run, or only the bound holds it */
        if (t->time < bound && (least < 0 || t->time < r->turns[least].time))
            least = (int)i;
    }
    if (least < 0)
        return -1;
    const uam_turn *t = &r->turns[least];
    return t->need <= bound && t->need > sat_add(t->time, 1) ? least : -1;
}

static bool world_run(uam_world *w, uint64_t until_time)
{
    uam_runner *r = w->runner;
    if (w->phase != UAM_SEAL_FIXED || !r || r->n_turns != w->n) {
        uam_log(UAM_LOG_ERROR, "world", "running a world: it is not sealed yet (uam_world_seal)");
        return true;
    }
    r->stopped = false;
    r->ended_by = r->end_pending = r->caught_stop = -1;
    r->caught = false;
    const unsigned n = r->n_turns;
    const uint64_t unit = r->unit_hz;
    r->n_parked = 0;
    for (unsigned i = 0; i < n; i++) {
        uam_turn *t = &r->turns[i];
        t->now = uam_clock_now(uam_machine_clock(t->m));
        t->time = uam_world_from_ticks(t->now, t->hz, t->per_tick, unit);
        t->need = uam_turn_need(t, UAM_STOP_NONE, unit);
        r->n_parked += t->parked && !t->done;
        publish(r, i);   /* (a restore may have moved it back) */
    }
    grants_all(w, r);
    /* UAM_WORLD_END_FIRST: once a machine has stopped, the run ends at the stop first in
     * world time: the machines behind it run up to its time (`bound`), and one that stops
     * before it is the first. */
    uint64_t bound = until_time, first_at = UINT64_MAX;
    if (r->resumed && r->end == UAM_WORLD_END_FIRST) {
        /* A tool took back some machines' stops (uam_world_resume): a machine still stopped
         * is the first stop, as it was before they were taken back. */
        for (unsigned i = 0; i < n; i++) {
            const uam_turn *t = &r->turns[i];
            if (t->done && t->reason != UAM_STOP_NONE && t->time < first_at) {
                first_at = bound = t->time;
                r->ended_by = (int)i;
            }
        }
    }
    r->resumed = false;
    for (;;) {
        /* once a turn: a relaxed look, the exchange's acquire pairing with the release */
        if (atomic_load_explicit(&r->stop, memory_order_relaxed)
            && atomic_exchange_explicit(&r->stop, false, memory_order_acquire)) {
            r->stopped = true;
            return true;
        }
        if (r->n_parked && wake(w, r))
            grants_all(w, r);
        /* The machine furthest behind whose grant is ahead of it; ties: the first created. */
        int pick = -1;
        uint64_t pick_time = UINT64_MAX;
        bool any = false;
        for (unsigned i = 0; i < n; i++) {
            const uam_turn *t = &r->turns[i];
            if (t->done || t->parked)
                continue;
            any = true;
            if (t->need > bound || t->grant < t->need)
                continue;
            if (t->time < pick_time) {
                pick_time = t->time;
                pick = (int)i;
            }
        }
        bool forced = false;
        if (pick < 0 && (pick = uam_world_turns_forced(w, bound, false)) >= 0)
            forced = true;
        if (pick < 0) {
            /* Every machine waits (or has stopped): host input may still wake one, the host
             * loop's wait says (none for a world without host input: such a run ends). */
            if (!any && r->n_parked && r->ended_by < 0 && r->host_wait && r->host_wait(r->host))
                continue;
            return !any || r->ended_by >= 0;   /* true: every machine stopped or waits for
                                                * ever, or the first stop ended the run */
        }

        uam_turn *t = &r->turns[pick];
        uam_machine *m = t->m;
        uint64_t saved = uam_machine_max_time(m);
        uint64_t limit = uam_world_to_ticks(forced ? t->need : t->grant, t->hz, t->per_tick,
                                            unit);
        uint64_t until_tick = uam_world_to_ticks(bound, t->hz, t->per_tick, unit);
        if (until_tick < limit)
            limit = until_tick;
        if (saved && saved < limit)
            limit = saved;
        uam_machine_set_max_time(m, limit == UINT64_MAX ? 0 : limit);
        r->running = pick;
        const bool stepping = pick == r->step_i;
        const uint64_t from = stepping ? uam_machine_icount(m) : 0;
        /* 0: no instruction budget */
        uam_machine_take_in(m);   /* its crossing queues, before it runs */
        m->snap_touched = true;   /* uam_world_snapshot_restore_changed */
        uam_stop_reason res = uam_machine_run(m, stepping ? r->step_left : 0);
        r->running = -1;
        uam_machine_set_max_time(m, saved);
        if (r->stop_injected) {
            /* The world's stop ended the turn: withdrawn, unless the machine stopped
             * itself meanwhile (its status moved). */
            r->stop_injected = false;
            if (uam_machine_stop_status(m) == r->stop_had) {
                uam_machine_cancel_stop(m);
                if (res == UAM_STOP_REQUEST)
                    res = UAM_STOP_NONE;
            }
        }
        bool changed = turn_ran(r, t, res, saved);
        publish(r, (unsigned)pick);   /* one release store a turn (22.3) */
        if (stepping) {
            const uint64_t ran = uam_machine_icount(m) - from;
            r->step_left -= ran < r->step_left ? ran : r->step_left;
        }
        if (t->done && r->end == UAM_WORLD_END_FIRST && t->time < first_at) {
            r->ended_by = pick;            /* the first stop in world time so far */
            first_at = bound = t->time;
        }
        if (r->caught) {
            /* Owners ran in the turn (window accesses caught them up): where they stand */
            r->caught = false;
            for (unsigned k = 0; k < r->n_win; k++) {
                uam_turn *o = &r->turns[r->win[k].owner];
                o->now = uam_clock_now(uam_machine_clock(o->m));
                o->time = uam_world_from_ticks(o->now, o->hz, o->per_tick, unit);
            }
            if (r->end_pending >= 0) {   /* one stopped in a catch-up: the run ends now (its
                                          * reader's access saw it short of its time) */
                if (r->turns[r->end_pending].time < first_at)
                    r->ended_by = r->end_pending;
                r->end_pending = -1;
                r->caught_stop = pick;
                return true;
            }
        }
        if (stepping && !r->step_left && !t->done && r->ended_by < 0)
            return true;   /* uam_world_step: its machine retired what it was to */
        if (changed || r->n_parked || r->n_win || (w->hub && uam_link_hub_holds(w->hub)))
            grants_all(w, r);
        else
            grants_after(r, (unsigned)pick);
    }
}
