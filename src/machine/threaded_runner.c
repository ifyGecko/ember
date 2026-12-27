/*
 * threaded_runner.c - The threaded runner (world.h, REDESIGN 22): the machines of a world
 * on several host threads, giving the turn runner's result.
 *
 * Thread groups (22.2) are dealt to workers; the calling thread is worker 0. Each worker
 * runs its own machines by the turn runner's rule: the one furthest behind whose grant is
 * ahead of it, ties to the first created. The turn records (r->turns) are the turn
 * runner's; a machine's is written only by its worker during a run, and every one is read
 * by the calling thread once the workers have parked.
 *
 * The order of one look of a worker (22.3; 22.1's lesson):
 *   1. its own machines: a parked one a sender woke counts again (a sender of its own
 *      thread group, whose events take no queue, woke it at the end of its turn:
 *      wake_mates); one past the bound (the run's, or the first stop's) counts out;
 *   2. READ: the published acts of the machines it depends on (acquire), then their
 *      park and state, and its parked machines' park;
 *   3. TAKE IN: its machines' crossing queues (a woken parked machine published running
 *      before); never before 2 (an event queued after the take-in, its sender publishing
 *      before the read, would be passed: late);
 *   4. grants from what was read; the pick; a turn to the least of the grant, the bound,
 *      the machine's own limit and its time plus half the least latency of its edges from
 *      other groups; publish (a release store, a fence, then the waiting workers in
 *      `sleepers` kicked). Where the grants of the last read still give the machine it
 *      would pick a whole turn (half its lookahead, or the bound), 2 is left out (a grant
 *      read before a take-in is good after it; a grant only grows);
 *   5. none to run: wait, spinning `spin_ns`, then asleep on the worker's word, kicked by
 *      a publish of a machine it depends on, a sender waking its parked machine, the first
 *      stop, the run's end or a stop.
 *
 * Parked machines and the end of a run (22.3): `active` counts the machines that may run
 * (not stopped, not parked with nothing in flight, not at the bound). A worker counts its
 * parked machine out only after it saw nothing queued to it (the park protocol below); a
 * sender that queues to a machine counted out counts it in again before it clears its
 * `park` (an exchange; the count taken back where another sender was first), so before the
 * machine's worker can run it and count it out, and before its own machine can count out:
 * `active` reaches 0 only with nothing in flight, and whoever takes it to 0 ends the run.
 *
 * Several are store-then-load pairs between two threads (one stores x then loads y, the
 * other stores y then loads x: one of the two must see the other's store). Where one side
 * runs every turn or every send and the other seldom, the frequent side has a compiler
 * barrier (light) and the seldom side the host's heavy fence (hostwait.h: every running
 * thread of the process passes a full barrier); a host without it has full fences both
 * sides. The cross-thread reads and writes, and why each is ordered as it is:
 *   act, state     its worker's release stores; read with acquire: a reader that sees an
 *                  act sees what its machine queued before it (and the park its sends
 *                  cleared). Publisher: act, light fence, sleepers loaded; a waiting
 *                  worker: its sleepers bit, heavy fence, the acts looked at again.
 *   park, state    park 1 by its worker when it parks the machine, then (heavy fence) its
 *                  queues' flag looked at, and only if nothing is in them its state PARKED
 *                  published (that publish kicks the slot's sleepers); a sender stores the
 *                  flag (release), light fence, then looks at park: one of the two sees the
 *                  other (the parker takes its park back, the machine counted still, or the
 *                  sender wakes it: counted in, then park 1 -> 0 by exchange). A reader
 *                  takes a machine as parked only from park 1 and then state PARKED, read
 *                  after the acts (acquire all). A park taken back is never published with
 *                  PARKED (its state stays RUNNING), so a reader that read a sender's act
 *                  from after a send never takes the machine parked with that send in
 *                  flight: sent before the park, the parker saw the flag; after it, the
 *                  sender cleared park before its act. And one that reads both read every
 *                  sender's act from before its send, which with its latency bounds the
 *                  parked machine's earliest action (the relaxation in grants), so no due
 *                  time of what is in flight needs keeping. (T4b: the state was published
 *                  PARKED before park was set, and a park taken back was seen meanwhile.)
 *   inj, running   uam_world_stop: the stop, heavy fence, then each worker's running
 *                  machine; a worker stores running, light fence, then looks at the stop: a
 *                  turn begun after the stop is not run, one begun before is asked to end.
 *   wseq, sleeping the worker's word: a kicker adds to it then looks at sleeping; the
 *                  sleeper sets sleeping then compares the word (both seq_cst) and sleeps
 *                  in the kernel only on the value it saw.
 *   first          lowered (acq_rel) before the stopped machine's act NEVER is published; a
 *                  look reads it again after the acts (acquire): one that read NEVER bounds
 *                  its turns at the stop (no machine runs past it on a grant it gave).
 *   gen, busy      a run's start: its parameters, then gen (release) and a kick; its end:
 *                  each worker's busy decrement (acq_rel), the last kicking worker 0.
 */
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uam/hostwait.h"
#include "uam/link_route.h"
#include "uam/machine_core.h"

#define NEVER          UAM_LINK_NEVER
#define TR_MAX_WORKERS 64u
#define TR_SPIN_NS     50000u
/* One worker: the blocks between two looks at a stop from another thread, inside a turn (a
 * few milliseconds of guest code at most), and so the most native code chains through
 * without coming back to the run loop (4096 without a poll: a signal handler's stop on that
 * thread is seen within as many). A poll ends a spin's skip: on wbench's busy world of one
 * thread group a poll every 1024 blocks cost 4 %, every 4096 2.5 %, every 2^20 0.3 %. */
#define TR_SOLO_POLL   (1u << 20)

typedef struct uam_threaded tr;

typedef struct tr_worker {
    /* touched by other threads */
    _Alignas(64) _Atomic uint32_t wseq;   /* bumped by every kick: the word it sleeps on */
    _Atomic uint32_t sleeping;            /* asleep (or about to be) on wseq */
    _Atomic uint32_t slept_on;            /* the wseq it sleeps on, counted in `asleep` */
    _Atomic int      running;             /* the machine in a turn (-1: none) */
    /* its own */
    _Alignas(64) tr *t;
    unsigned   id;
    pthread_t  th;
    bool       started;
    unsigned  *ms, n_ms;         /* its machines, in the order created */
    unsigned  *deps, n_deps;     /* the machines of other workers it reads */
    uint64_t  *view;             /* by machine: the earliest it can act, as seen */
    uint64_t  *rd_act;           /* by machine: act as read */
    uint32_t  *rd_state, *rd_park;
    bool      *vpark;            /* by machine: seen parked with nothing in flight */
    uint64_t   bound;            /* the bound of its last look */
    uint64_t   rng;              /* perturbation (cfg.perturb_seed) */
    uint64_t   look_x;           /* the draw of its look */
    uint64_t   draws[UAM_THREADED_DRAW_KINDS];   /* what it drew (machine_core.h) */
    uint64_t   dlog[UAM_THREADED_DRAW_LOG];      /* its first draws */
    bool       caught;           /* a catch-up ran in the turn */
    int        end_pending;      /* an owner stopped in a catch-up under END_FIRST (-1) */
    uint32_t   gen;              /* the last run it took part in */
    uam_threaded_stats st;
} tr_worker;

typedef struct tr_mach {         /* by machine; written by its worker during a run */
    unsigned group, worker;
    uint64_t half;               /* half the least latency of its in-edges from other
                                  * groups, world units (0: none) */
    bool     counted, stopped_now, ahead;
    bool     mates;              /* its thread group has other machines */
    uint32_t state;              /* what it published last (UAM_PUB_*) */
} tr_mach;

struct uam_threaded {
    uam_threaded_runner_config cfg;
    uam_world    *w;
    unsigned      n, n_groups, n_workers;
    tr_mach      *m;
    tr_worker    *wk;
    _Atomic bool *inj;           /* by machine: a world stop asked its turn to end */
    unsigned      hooks;         /* uam_world_threaded_test_hooks */
    bool          sealed, in_run, any_ahead;
    bool          asym;          /* the host's asymmetric fence (hostwait.h) */
    uint64_t      until;
    _Alignas(64) _Atomic uint32_t gen;
    _Atomic bool  quit;
    _Alignas(64) _Atomic unsigned active;
    _Alignas(64) _Atomic bool end;
    _Atomic uint64_t first;      /* UAM_WORLD_END_FIRST: the earliest stop so far */
    _Atomic unsigned busy;       /* workers other than 0 still in the run */
    _Atomic bool  saw_stop;
    _Atomic int   caught_stop;
    _Atomic int64_t stop_status;
    _Alignas(64) _Atomic unsigned token;   /* the planted race's schedule: whose step it is */
    /* REDESIGN 22.17: a world with a hart on a cost table (`holds`) may have every machine
     * held at once, each waiting for another to move (uam_world_turns_forced). Then every
     * worker sleeps: `asleep` counts those about to, and the last ends the run (`stuck`);
     * the calling thread finds the machine made to move (`force`, -1: none), whose worker
     * gives it its need for a grant until it has moved. */
    bool          holds;
    _Alignas(64) _Atomic unsigned asleep;
    _Atomic bool  stuck;
    _Atomic int   force;
};

/* The worker running a turn on this thread (NULL: none). */
static _Thread_local tr_worker *tr_self;
/* On one worker: the runner whose run (the turn runner's code) this thread is in (NULL:
 * none). */
static _Thread_local tr *tr_solo;

/* size bytes (> 0), zeroed, in cache lines of their own: a worker's arrays, which it writes
 * at every look, share no line with another worker's (NULL: out of memory). Packed by
 * malloc one worker's after another's, which of them shared a line was the luck of where
 * the heap stood: a few bytes more in an earlier allocation (uam_runner's) cost eight busy
 * machines a fifth of their time on threads. */
static void *line_alloc(size_t size)
{
    const size_t n = (size + 63) / 64 * 64;
    void *p = aligned_alloc(64, n);
    if (p)
        memset(p, 0, n);
    return p;
}

static uint64_t sat_add(uint64_t a, uint64_t b)
{
    return a > UINT64_MAX - b ? UINT64_MAX : a + b;
}

static uint64_t rnd(uint64_t *s)   /* xorshift64 */
{
    uint64_t x = *s ? *s : 0x9E3779B97F4A7C15u;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *s = x;
}

bool uam_world_threaded(const uam_world *w)
{
    return w && w->runner && w->runner->thr;
}

/* ---- placing ----------------------------------------------------------------------------- */

tr *uam_threaded_new(uam_world *w, const uam_threaded_runner_config *cfg)
{
    tr *t = aligned_alloc(64, (sizeof(*t) + 63) / 64 * 64);
    if (!t)
        return NULL;
    memset(t, 0, sizeof(*t));
    if (cfg)
        t->cfg = *cfg;
    if (!t->cfg.spin_ns)
        t->cfg.spin_ns = TR_SPIN_NS;
    t->w = w;
    atomic_init(&t->gen, 0);
    atomic_init(&t->quit, false);
    atomic_init(&t->active, 0);
    atomic_init(&t->end, false);
    atomic_init(&t->first, NEVER);
    atomic_init(&t->busy, 0);
    atomic_init(&t->saw_stop, false);
    atomic_init(&t->caught_stop, -1);
    atomic_init(&t->token, 0);
    atomic_init(&t->stop_status, 0);
    atomic_init(&t->asleep, 0);
    atomic_init(&t->stuck, false);
    atomic_init(&t->force, -1);
    return t;
}

static void kick(tr *t, unsigned w)
{
    tr_worker *k = &t->wk[w];
    atomic_fetch_add_explicit(&k->wseq, 1, memory_order_seq_cst);
    if (atomic_load_explicit(&k->sleeping, memory_order_seq_cst))
        uam_hostwait_wake(&k->wseq);
}

static void kick_all(tr *t)
{
    for (unsigned k = 0; k < t->n_workers; k++)
        kick(t, k);
}

void uam_threaded_free(uam_runner *r)
{
    tr *t = r ? r->thr : NULL;
    if (!t)
        return;
    if (t->wk) {
        atomic_store(&t->quit, true);
        kick_all(t);
        for (unsigned k = 1; k < t->n_workers; k++)
            if (t->wk[k].started)
                pthread_join(t->wk[k].th, NULL);
        for (unsigned k = 0; k < t->n_workers; k++) {
            tr_worker *wk = &t->wk[k];
            free(wk->ms);
            free(wk->deps);
            free(wk->view);
            free(wk->rd_act);
            free(wk->rd_state);
            free(wk->rd_park);
            free(wk->vpark);
        }
        free(t->wk);
    }
    free(t->m);
    free((void *)t->inj);
    free(t);
    r->thr = NULL;
    r->threads_on = false;
}

void uam_world_threaded_test_hooks(uam_world *w, unsigned hooks)
{
    if (uam_world_threaded(w))
        w->runner->thr->hooks = hooks;
}

/* ---- thread groups ------------------------------------------------------------------------ */

static unsigned index_of(const uam_world *w, const uam_machine *m)
{
    unsigned i = 0;
    while (i < w->n && w->machines[i] != m)
        i++;
    return i;
}

static unsigned uf_find(unsigned *p, unsigned i)
{
    while (p[i] != i)
        i = p[i] = p[p[i]];
    return i;
}

static void uf_join(unsigned *p, unsigned a, unsigned b)
{
    a = uf_find(p, a);
    b = uf_find(p, b);
    if (a != b)
        p[a > b ? a : b] = a < b ? a : b;
}

/* Picoseconds in world units, rounding up (as a cross wire's latency is made). */
static uint64_t ps_units(uint64_t ps, uint64_t unit)
{
    unsigned __int128 v = ((unsigned __int128)ps * unit + UAM_LINK_UNIT_HZ - 1) / UAM_LINK_UNIT_HZ;
    return v > UINT64_MAX ? UINT64_MAX : (uint64_t)v;
}

/* Each machine's thread group into g (numbered in the order of their first machines), from
 * what the board recorded (before sealing as after): windows; with `below`, a bus both
 * machines are on where either has a port below it, and a cross wire below it. The number
 * of groups. */
static unsigned groups_make(const uam_world *w, uint64_t below, unsigned *g)
{
    const unsigned n = w->n;
    const uint64_t unit = uam_world_unit(w);
    for (unsigned i = 0; i < n; i++)
        g[i] = i;
    for (unsigned i = 0; i < n; i++)
        for (const uam_brick *b = w->machines[i]->bricks; b; b = b->next) {
            const uam_machine *o = uam_brick_remote_owner(b);
            const unsigned oi = o ? index_of(w, o) : n;
            if (oi < n)
                uf_join(g, i, oi);
        }
    for (unsigned i = 0; below && i < n; i++) {
        const uam_machine *m = w->machines[i];
        for (uint32_t k = 0; k < m->n_joins; k++) {
            const uam_cross_wire *x = m->joins[k].cross;
            const unsigned j = x ? index_of(w, x->in->brick->machine) : n;
            if (j < n && ps_units(x->latency_ps, unit) < below)
                uf_join(g, i, j);
        }
        const uam_link_node *a = m->link_node;
        for (unsigned j = i + 1; a && j < n; j++) {
            const uam_link_node *b = w->machines[j]->link_node;
            for (unsigned p = 0; b && p < uam_link_node_ports(a); p++)
                for (unsigned q = 0; q < uam_link_node_ports(b); q++) {
                    const uam_link_port *pp = uam_link_node_port(a, p), *qq = uam_link_node_port(b, q);
                    if (strcmp(uam_link_port_bus(pp), uam_link_port_bus(qq)))
                        continue;
                    if (ps_units(uam_link_port_latency(pp), unit) < below
                        || ps_units(uam_link_port_latency(qq), unit) < below)
                        uf_join(g, i, j);
                }
        }
    }
    unsigned groups = 0;
    for (unsigned i = 0; i < n; i++) {
        const unsigned root = uf_find(g, i);
        g[i] = root == i ? groups++ : g[root];   /* a root comes first: its own index */
    }
    return groups;
}

/* The workers a world of `groups` thread groups gets: the least of the groups, the online
 * processors, `threads` and 64; with a perturbation seed and no `threads`, drawn from 1 to
 * the least of the groups, the processors and 64 (a seed with `threads` draws the rest of
 * its choices on that many). */
static unsigned workers_of(const tr *t, unsigned groups, uint64_t *seed)
{
    unsigned procs = uam_host_processors();
    unsigned most = groups < procs ? groups : procs;
    if (most > TR_MAX_WORKERS)
        most = TR_MAX_WORKERS;
    if (!most)
        most = 1;
    if (t->cfg.perturb_seed && !t->cfg.threads)
        return 1 + (unsigned)(rnd(seed) % most);
    if (t->cfg.threads)
        return t->cfg.threads < groups ? t->cfg.threads : (groups ? groups : 1);
    return most;
}

/* ---- fit and sealing --------------------------------------------------------------------- */

void uam_threaded_fit(uam_world *w, uam_fit *f)
{
    uam_runner *r = w->runner;
    tr *t = r->thr;
    const unsigned procs = uam_host_processors();
    if (t->cfg.threads > TR_MAX_WORKERS)
        uam_fit_refuse(f, &r->brick, NULL, "threads %u: at most %u workers", t->cfg.threads,
                       TR_MAX_WORKERS);
    else if (t->cfg.threads > procs)
        uam_fit_refuse(f, &r->brick, NULL, "threads %u is more than the host's %u online "
                       "processors: a worker each, never more (REDESIGN 22.1: more threads "
                       "than processors run many times slower)", t->cfg.threads, procs);
    const unsigned n = w->n;
    unsigned *g = calloc(n ? n : 1, sizeof(*g));
    if (!g) {
        uam_fit_refuse(f, &r->brick, NULL, "out of memory");
        return;
    }
    const unsigned groups = groups_make(w, t->cfg.group_below, g);
    uint64_t seed = t->cfg.perturb_seed;
    const bool threads = t->cfg.perturb_seed || workers_of(t, groups, &seed) >= 2;
    /* An arbitrated or custom bus holds and settles in the hub (decision 7): on threads,
     * none (where the runner runs on one worker it is the turn runner, which takes them). */
    for (unsigned i = 0; threads && w->hub && i < n; i++) {
        const uam_link_node *a = w->machines[i]->link_node;
        for (unsigned p = 0; a && p < uam_link_node_ports(a); p++) {
            const char *bus = uam_link_port_bus(uam_link_node_port(a, p));
            const uam_link_medium med = uam_link_hub_bus_medium(w->hub, bus);
            if (med != UAM_LINK_ARBITRATED && med != UAM_LINK_CUSTOM)
                continue;
            bool told = false;   /* once a bus: at its first machine */
            for (unsigned j = 0; j < i && !told; j++) {
                const uam_link_node *b = w->machines[j]->link_node;
                for (unsigned q = 0; b && q < uam_link_node_ports(b); q++)
                    told |= !strcmp(uam_link_port_bus(uam_link_node_port(b, q)), bus);
            }
            for (unsigned q = 0; q < p; q++)
                told |= !strcmp(uam_link_port_bus(uam_link_node_port(a, q)), bus);
            if (!told)
                uam_fit_refuse(f, &r->brick, NULL, "bus %s of the world's hub is %s, with "
                               "machine %s on it: such a bus holds and settles in the hub, "
                               "which the threaded runner's workers do not share (REDESIGN "
                               "22.4, decision 7; the turn runner takes it)", bus,
                               med == UAM_LINK_ARBITRATED ? "arbitrated" : "custom",
                               uam_machine_name(w->machines[i]));
        }
    }
    free(g);
    /* Host input (decision 8): a live backend a device of a machine took, refused once the
     * seal ops ran (seal.c: a stream's taker is set by its device's seal op). */
}

/* The machines worker k reads: every machine of another worker from which one of its own
 * can be reached along the lookahead graph's edges (a parked machine's earliest action is
 * its in-edges', followed back). */
static uam_status deps_make(tr *t, tr_worker *k)
{
    const uam_runner *r = t->w->runner;
    const unsigned n = t->n;
    unsigned *stack = malloc((n ? n : 1) * sizeof(*stack)), top = 0;
    bool *mark = calloc(n ? n : 1, sizeof(*mark));
    k->deps = line_alloc((n ? n : 1) * sizeof(*k->deps));
    if (!stack || !mark || !k->deps) {
        free(stack);
        free(mark);
        return UAM_ERR_NOMEM;
    }
    for (unsigned i = 0; i < n; i++)
        if (t->m[i].worker == k->id) {
            mark[i] = true;
            stack[top++] = i;
        }
    while (top) {
        const unsigned x = stack[--top];
        const uam_turn *tt = &r->turns[x];
        for (unsigned a = 0; a < tt->g_n; a++) {
            const uam_turn_group *g = &r->groups[r->mgroups[tt->g_first + a]];
            for (unsigned e = 0; e < g->n; e++) {
                const uam_turn_member *mb = &r->gmembers[g->first + e];
                if (mb->machine == x || mb->lat == NEVER || mark[mb->machine])
                    continue;
                mark[mb->machine] = true;
                stack[top++] = mb->machine;
            }
        }
    }
    k->n_deps = 0;
    for (unsigned i = 0; i < n; i++)
        if (mark[i] && t->m[i].worker != k->id)
            k->deps[k->n_deps++] = i;
    free(stack);
    free(mark);
    return UAM_OK;
}

/*
 * One worker (22.2): the turn runner's code on the calling thread, which writes the turn
 * records and the running machine's run state without atomics. A stop from another thread
 * (uam_threaded_stop) only stores the world's stop and its status (atomics); the thread
 * running the world looks at the stop once a turn (world_run) and, inside a turn, at every
 * machine's host poll (every TR_SOLO_POLL blocks: the run state's host bridge, which
 * nothing else takes on a world of this runner, the host loop refused), where it ends the
 * turn as the turn runner's stop does, on its own thread. A stop from that thread (a device,
 * a hook, its signal handler) ends the turn at once, as on the turn runner. A poll is seen by
 * nothing else, so where a turn ends unstopped, and the world's state, are the turn
 * runner's; only the run loop's statistics move (a chain or a spin's skip ends at a poll).
 */
static void solo_poll(void *ctx)
{
    uam_world *w = ctx;
    const uam_runner *r = w->runner;
    if (r && atomic_load_explicit(&r->stop, memory_order_relaxed) && tr_solo && tr_solo == r->thr)
        uam_world_end_turn(w);
}

static void solo_seal(uam_world *w)
{
    const uam_run_host poll = { .poll = solo_poll, .ctx = w, .poll_interval = TR_SOLO_POLL };
    for (unsigned i = 0; i < w->n; i++)
        uam_run_set_host(uam_machine_run_state(w->machines[i]), &poll);
}

static bool solo_run(uam_world *w, uint64_t until)
{
    uam_runner *r = w->runner;
    tr *const prev = tr_solo;
    tr_solo = r->thr;
    const bool ended = uam_world_turns_run(w, until);
    tr_solo = prev;
    if (r->stopped)   /* (the stop's exchange, acquire, read it after its status) */
        r->stop_status = atomic_load_explicit(&r->thr->stop_status, memory_order_relaxed);
    return ended;
}

uam_status uam_threaded_seal(uam_world *w)
{
    uam_runner *r = w->runner;
    tr *t = r->thr;
    const unsigned n = w->n;
    t->n = n;
    if (!(t->m = calloc(n ? n : 1, sizeof(*t->m))))
        return UAM_ERR_NOMEM;
    unsigned *g = calloc(n ? n : 1, sizeof(*g)), *order = NULL;
    if (!g)
        return UAM_ERR_NOMEM;
    t->n_groups = groups_make(w, t->cfg.group_below, g);
    uint64_t seed = t->cfg.perturb_seed;
    t->n_workers = workers_of(t, t->n_groups, &seed);
    t->sealed = true;
    for (unsigned i = 0; i < n; i++) {
        t->m[i].group = g[i];
        for (unsigned j = 0; j < i; j++)
            if (g[j] == g[i])
                t->m[i].mates = t->m[j].mates = true;
    }
    /* Groups to workers: round robin in the order created; with a perturbation seed, in a
     * drawn order. */
    if (!(order = malloc((t->n_groups ? t->n_groups : 1) * sizeof(*order)))) {
        free(g);
        return UAM_ERR_NOMEM;
    }
    for (unsigned a = 0; a < t->n_groups; a++)
        order[a] = a;
    for (unsigned a = t->n_groups; t->cfg.perturb_seed && a > 1; a--) {
        const unsigned b = (unsigned)(rnd(&seed) % a), x = order[a - 1];
        order[a - 1] = order[b];
        order[b] = x;
    }
    for (unsigned i = 0; i < n; i++) {
        unsigned pos = 0;
        while (order[pos] != g[i])
            pos++;
        t->m[i].worker = pos % t->n_workers;
    }
    free(order);
    if (t->n_workers < 2 && !t->cfg.perturb_seed) {   /* the turn runner on this thread */
        free(g);
        solo_seal(w);
        return UAM_OK;
    }
    bool nodes = false;
    for (unsigned i = 0; i < n; i++)
        nodes |= w->machines[i]->link_node != NULL;
    if (nodes && w->hub && !uam_link_hub_routed(w->hub)) {
        uam_log(UAM_LOG_ERROR, "world", "sealing: runner \"%s\" (threaded-runner): the "
                "world's hub has no routing table, through which its messages between thread "
                "groups would go", r->brick.name);
        free(g);
        return UAM_ERR_INVALID;
    }
    /* The crossings between groups through queues; crossings_seal takes these groups. */
    r->threads_on = true;
    w->xq_on = true;
    t->asym = uam_host_fence_asym();
    free(w->xgroup);
    w->xgroup = g;
    /* Half the least latency of each machine's in-edges from other groups. */
    for (unsigned i = 0; i < n; i++) {
        const uam_turn *tt = &r->turns[i];
        uint64_t least = NEVER;
        for (unsigned a = 0; a < tt->g_n; a++) {
            const uam_turn_group *gr = &r->groups[r->mgroups[tt->g_first + a]];
            for (unsigned e = 0; e < gr->n; e++) {
                const uam_turn_member *mb = &r->gmembers[gr->first + e];
                if (mb->machine != i && t->m[mb->machine].group != t->m[i].group && mb->lat < least)
                    least = mb->lat;
            }
        }
        t->m[i].half = least == NEVER ? 0 : least / 2 ? least / 2 : 1;
    }
    t->inj = calloc(n ? n : 1, sizeof(*t->inj));
    t->wk = aligned_alloc(64, t->n_workers * sizeof(*t->wk));
    if (!t->inj || !t->wk)
        return UAM_ERR_NOMEM;
    for (unsigned i = 0; i < n; i++)
        atomic_init(&t->inj[i], false);
    memset(t->wk, 0, t->n_workers * sizeof(*t->wk));
    const size_t nn = n ? n : 1;
    for (unsigned k = 0; k < t->n_workers; k++) {
        tr_worker *wk = &t->wk[k];
        atomic_init(&wk->wseq, 0);
        atomic_init(&wk->sleeping, 0);
        atomic_init(&wk->slept_on, 0);
        atomic_init(&wk->running, -1);
        wk->t = t;
        wk->id = k;
        wk->rng = t->cfg.perturb_seed ? t->cfg.perturb_seed * 0x9E3779B97F4A7C15u + k + 1 : 0;
        wk->ms = line_alloc(nn * sizeof(*wk->ms));
        wk->view = line_alloc(nn * sizeof(*wk->view));
        wk->rd_act = line_alloc(nn * sizeof(*wk->rd_act));
        wk->rd_state = line_alloc(nn * sizeof(*wk->rd_state));
        wk->rd_park = line_alloc(nn * sizeof(*wk->rd_park));
        wk->vpark = line_alloc(nn * sizeof(*wk->vpark));
        if (!wk->ms || !wk->view || !wk->rd_act || !wk->rd_state || !wk->rd_park
            || !wk->vpark)
            return UAM_ERR_NOMEM;
        for (unsigned i = 0; i < n; i++)
            if (t->m[i].worker == k)
                wk->ms[wk->n_ms++] = i;
        if (deps_make(t, wk) != UAM_OK)
            return UAM_ERR_NOMEM;
    }
    return UAM_OK;
}

/* ---- publishing, counting ------------------------------------------------------------------ */

static void publish(tr *t, unsigned i, uint64_t act, uint32_t state)
{
    uam_pub *p = &t->w->runner->pub[i];
    atomic_store_explicit(&p->act, act, memory_order_release);
    if (t->m[i].state != state)   /* (its own copy: no load of the line it writes) */
        atomic_store_explicit(&p->state, t->m[i].state = state, memory_order_release);
    uam_host_fence_light(t->asym);
    uint64_t mask = atomic_load_explicit(&p->sleepers, memory_order_relaxed);
    while (mask) {
        kick(t, (unsigned)__builtin_ctzll(mask));
        mask &= mask - 1;
    }
}

static void end_run(tr *t)
{
    atomic_store_explicit(&t->end, true, memory_order_release);
    kick_all(t);
}

static void count_out(tr *t, unsigned i)
{
    t->m[i].counted = false;
    if (atomic_fetch_sub_explicit(&t->active, 1, memory_order_acq_rel) == 1)
        end_run(t);
}

static void lower_first(tr *t, uint64_t time)
{
    uint64_t cur = atomic_load_explicit(&t->first, memory_order_relaxed);
    while (time < cur)
        if (atomic_compare_exchange_weak_explicit(&t->first, &cur, time, memory_order_acq_rel,
                                                  memory_order_relaxed)) {
            kick_all(t);   /* every worker's bound moves */
            return;
        }
}

/* A drawn pause of a perturbed run (cfg.perturb_seed): spun, counted as kind d. */
static void pause_drawn(tr_worker *k, unsigned d, unsigned us)
{
    k->draws[d]++;
    const uint64_t until = uam_host_now_ns() + 1000u * us;
    while (uam_host_now_ns() < until)
        uam_host_pause();
}

/* Machine i, parked by its worker (its turn ended waiting with nothing armed): park set,
 * then unless something reached it meanwhile published parked and counted out; else its
 * park taken back, published running at its time, counted still (the orders: above). */
static void park(tr_worker *k, unsigned i)
{
    tr *t = k->t;
    uam_runner *r = t->w->runner;
    uam_pub *p = &r->pub[i];
    if (k->rng && UAM_THREADED_PARK_PAUSES(k->look_x))   /* perturbed: a sender's push and
                                                        * its look at park meanwhile */
        pause_drawn(k, UAM_THREADED_DRAW_PARK_PAUSES, UAM_THREADED_PARK_PAUSE_US(k->look_x));
    atomic_store_explicit(&p->park, 1, memory_order_seq_cst);
    uam_host_fence_heavy(t->asym);
    if (atomic_load_explicit(&r->turns[i].m->xin_dirty, memory_order_acquire)) {
        uint32_t one = 1;
        if (!atomic_compare_exchange_strong_explicit(&p->park, &one, 0, memory_order_seq_cst,
                                                     memory_order_relaxed))
            atomic_fetch_sub_explicit(&t->active, 1, memory_order_acq_rel);   /* a sender
                                                                               * counted it */
        publish(t, i, r->turns[i].time, UAM_PUB_RUNNING);
        return;   /* counted still: woken at the next look */
    }
    publish(t, i, r->turns[i].time, UAM_PUB_PARKED);   /* (its sleepers kicked) */
    count_out(t, i);
}

/* A sender on another worker queued something to machine `to`: parked, it is woken, counted in
 * BEFORE its park is cleared. The other way round its worker, seeing the park cleared, could
 * run it and count it out before the sender had counted it in: `active` one short, taken to 0
 * with the sender's own machine still in its turn, and the run over with that machine short of
 * the bound (REDESIGN 22.17). The sender's machine counts while it runs, so taking the count
 * back where another sender woke it first never reaches 0. */
void uam_threaded_sent(tr *t, unsigned to)
{
    uam_pub *p = &t->w->runner->pub[to];
    uam_host_fence_light(t->asym);
    if (atomic_load_explicit(&p->park, memory_order_relaxed)) {
        uint32_t one = 1;
        atomic_fetch_add_explicit(&t->active, 1, memory_order_acq_rel);
        if (!atomic_compare_exchange_strong_explicit(&p->park, &one, 0, memory_order_seq_cst,
                                                     memory_order_relaxed)) {
            atomic_fetch_sub_explicit(&t->active, 1, memory_order_acq_rel);
            return;
        }
        tr_worker *k = tr_self;
        if (k && k->rng && UAM_THREADED_WAKE_PAUSES(k->look_x))   /* perturbed: the woken
                                                                   * machine's worker meanwhile */
            pause_drawn(k, UAM_THREADED_DRAW_WAKE_PAUSES, UAM_THREADED_WAKE_PAUSE_US(k->look_x));
        kick(t, t->m[to].worker);
    }
}

/* Machine i's turn (or a catch-up) may have handed a mate of its thread group an event the
 * sender's way (a message, a cross-wire change: within a group no queue is taken). A mate
 * parked and counted out learns of nothing else (only a queue's sender clears park), and the
 * others would take it to wait for what reaches it, its event in flight unseen: as the turn
 * runner's wake, it counts again and runs at its next look. Before i publishes: a reader
 * that sees i's act sees the park cleared (as for a queue's sender). */
static void wake_mates(tr_worker *k, unsigned i)
{
    tr *t = k->t;
    uam_runner *r = t->w->runner;
    for (unsigned a = 0; a < k->n_ms; a++) {
        const unsigned j = k->ms[a];
        const uam_turn *tj = &r->turns[j];
        if (j == i || t->m[j].group != t->m[i].group || !tj->parked || tj->done
            || t->m[j].counted)
            continue;
        const uam_link_node *node = tj->m->link_node;
        if (uam_clock_next(uam_machine_clock(tj->m)) == UINT64_MAX
            && !(node && uam_link_node_received(node) != tj->seen))
            continue;
        uint32_t one = 1;
        if (atomic_compare_exchange_strong_explicit(&r->pub[j].park, &one, 0, memory_order_seq_cst,
                                                    memory_order_relaxed))
            atomic_fetch_add_explicit(&t->active, 1, memory_order_acq_rel);
        t->m[j].counted = true;   /* (a queue's sender that cleared park counted it) */
    }
}

/* Machine i's turn (or a catch-up of it) ended with `res`; `saved` its own time limit: its
 * turn record (as turn_runner.c's turn_ran), what it publishes and whether it counts. */
static void ran(tr_worker *k, unsigned i, uam_stop_reason res, uint64_t saved)
{
    tr *t = k->t;
    uam_runner *r = t->w->runner;
    uam_turn *tt = &r->turns[i];
    uam_machine *m = tt->m;
    tt->now = uam_clock_now(uam_machine_clock(m));
    tt->time = uam_world_from_ticks(tt->now, tt->hz, tt->per_tick, r->unit_hz);
    /* (no hart on a cost table or a cycle clock: no hold, so its time + 1, without reading
     * the machine) */
    tt->need = t->holds ? uam_turn_need(tt, res, r->unit_hz) : sat_add(tt->time, 1);
    if (t->m[i].mates)
        wake_mates(k, i);
    bool done = false;
    switch (res) {
    case UAM_STOP_NONE:
    case UAM_STOP_INSN_LIMIT:
        break;
    case UAM_STOP_TIME_LIMIT:   /* (as turn_runner.c's turn_ran) */
        done = saved && (tt->now >= saved || uam_run_hold(&m->run) > saved);
        break;
    case UAM_STOP_DEADLOCK:
        tt->parked = true;
        tt->seen = m->link_node ? uam_link_node_received(m->link_node) : 0;
        park(k, i);
        return;
    default:
        done = true;
        break;
    }
    if (done) {
        tt->done = true;
        tt->reason = res;
        t->m[i].stopped_now = true;
        if (r->end == UAM_WORLD_END_FIRST)   /* before the act: a reader that sees NEVER */
            lower_first(t, tt->time);         /* sees the bound (work_looks) */
        publish(t, i, NEVER, UAM_PUB_RUNNING);
        if (k->rng && UAM_THREADED_PUBLISH_PAUSES(k->look_x))   /* perturbed: readers of the
                                                               * act meanwhile */
            pause_drawn(k, UAM_THREADED_DRAW_PUBLISH_PAUSES,
                        UAM_THREADED_PUBLISH_PAUSE_US(k->look_x));
        if (t->m[i].counted)
            count_out(t, i);
        return;
    }
    publish(t, i, tt->time, UAM_PUB_RUNNING);
    if (k->rng && UAM_THREADED_PUBLISH_PAUSES(k->look_x))
        pause_drawn(k, UAM_THREADED_DRAW_PUBLISH_PAUSES, UAM_THREADED_PUBLISH_PAUSE_US(k->look_x));
    if (t->m[i].counted && tt->need > k->bound)
        count_out(t, i);
}

void uam_threaded_owner_woken(uam_world *w, unsigned oi)
{
    tr *t = w->runner->thr;
    uam_pub *p = &w->runner->pub[oi];
    uint32_t one = 1;
    if (atomic_compare_exchange_strong_explicit(&p->park, &one, 0, memory_order_seq_cst,
                                                memory_order_relaxed))
        atomic_fetch_add_explicit(&t->active, 1, memory_order_acq_rel);   /* (its reader
                                                                           * counts: not 0) */
    t->m[oi].counted = true;
    publish(t, oi, w->runner->turns[oi].time, UAM_PUB_RUNNING);
}

void uam_threaded_caught(uam_world *w, unsigned oi, uam_stop_reason res, uint64_t saved)
{
    tr *t = w->runner->thr;
    tr_worker *k = tr_self;
    if (!k || k->t != t)
        return;   /* (a catch-up runs only in a turn of the reader, on its worker) */
    ran(k, oi, res, saved);
    k->caught = true;
    const int rd = atomic_load_explicit(&k->running, memory_order_relaxed);
    if (w->runner->turns[oi].done && w->runner->end == UAM_WORLD_END_FIRST && k->end_pending < 0
        && rd >= 0) {
        /* The run ends at once, the reader's turn first (its access saw the owner short of
         * its time): as a world stop would end it, withdrawn after the turn. */
        k->end_pending = (int)oi;
        uam_machine *rm = w->runner->turns[rd].m;
        atomic_store_explicit(&t->inj[rd], true, memory_order_seq_cst);
        uam_machine_request_stop(rm);
        if (rm->run.running)
            uam_cpu_request_exit(rm->run.running);
    }
}

/* ---- a worker's look ---------------------------------------------------------------------- */

/* The earliest a message from another machine can reach machine i, from the view. */
static uint64_t vheard(const uam_runner *r, const uint64_t *view, unsigned i)
{
    const uam_turn *tt = &r->turns[i];
    uint64_t v = NEVER;
    for (unsigned a = 0; a < tt->g_n; a++) {
        const uam_turn_group *g = &r->groups[r->mgroups[tt->g_first + a]];
        for (unsigned e = 0; e < g->n; e++) {
            const uam_turn_member *mb = &r->gmembers[g->first + e];
            if (mb->machine == i)
                continue;
            const uint64_t c = sat_add(view[mb->machine], mb->lat);
            if (c < v)
                v = c;
        }
    }
    return v;
}

/* 2: the slots of the machines it depends on, acts first. */
static void read_slots(tr_worker *k)
{
    tr *t = k->t;
    const uam_runner *r = t->w->runner;
    const uam_pub *pub = r->pub;
    for (unsigned d = 0; d < k->n_deps; d++) {
        const unsigned j = k->deps[d];
        k->rd_act[j] = atomic_load_explicit(&pub[j].act, memory_order_acquire);
    }
    if (k->rng && UAM_THREADED_SLOT_PAUSES(k->look_x))   /* perturbed: a pause between the
                                                        * two, where their order matters */
        pause_drawn(k, UAM_THREADED_DRAW_SLOT_PAUSES, UAM_THREADED_SLOT_PAUSE_US(k->look_x));
    for (unsigned d = 0; d < k->n_deps; d++) {
        const unsigned j = k->deps[d];
        k->rd_park[j] = atomic_load_explicit(&pub[j].park, memory_order_acquire);
        k->rd_state[j] = atomic_load_explicit(&pub[j].state, memory_order_acquire);
        k->vpark[j] = k->rd_state[j] == UAM_PUB_PARKED && k->rd_park[j];
    }
    for (unsigned a = 0; a < k->n_ms; a++) {
        const unsigned i = k->ms[a];
        if (!r->turns[i].parked || r->turns[i].done)
            continue;
        k->rd_park[i] = atomic_load_explicit(&pub[i].park, memory_order_acquire);
    }
}

/* 3: its machines' queues; a parked machine a sender woke runs again where it took
 * something in (else it parks again). */
static void take_in(tr_worker *k)
{
    tr *t = k->t;
    uam_runner *r = t->w->runner;
    for (unsigned a = 0; a < k->n_ms; a++) {
        const unsigned i = k->ms[a];
        uam_turn *tt = &r->turns[i];
        if (tt->done)
            continue;
        if (!tt->parked) {
            uam_machine_take_in(tt->m);
            continue;
        }
        if (!t->m[i].counted)
            continue;   /* not woken: a sender's exchange of park comes with what it sent */
        publish(t, i, tt->time, UAM_PUB_RUNNING);
        uam_machine_take_in(tt->m);
        uam_link_node *node = tt->m->link_node;
        if (uam_clock_next(uam_machine_clock(tt->m)) != UINT64_MAX
            || (node && uam_link_node_received(node) != tt->seen)) {
            tt->parked = false;
            if (tt->need > k->bound)
                count_out(t, i);
        } else {
            park(k, i);   /* woken by what it had already taken in */
        }
    }
}

/* 4: the grants of its machines from the view (as turn_runner.c's grants_all and
 * windows_bound). */
static void grants(tr_worker *k)
{
    tr *t = k->t;
    uam_runner *r = t->w->runner;
    const unsigned n = t->n;
    uint64_t *view = k->view;
    for (unsigned d = 0; d < k->n_deps; d++) {
        const unsigned j = k->deps[d];
        view[j] = k->vpark[j] ? NEVER : k->rd_act[j];
    }
    bool parked = false;
    for (unsigned a = 0; a < k->n_ms; a++) {
        const unsigned i = k->ms[a];
        const uam_turn *tt = &r->turns[i];
        k->vpark[i] = tt->parked && !tt->done && k->rd_park[i];
        view[i] = tt->done || k->vpark[i] ? NEVER : tt->time;
        parked |= k->vpark[i];
    }
    for (unsigned d = 0; d < k->n_deps && !parked; d++)
        parked |= k->vpark[k->deps[d]];
    /* A parked machine acts when something reaches it: its in-edges' earliest action plus
     * latency, relaxed to a fixed point. */
    for (unsigned round = 0; parked && round <= n; round++) {
        bool changed = false;
        for (unsigned a = 0; a < k->n_ms + k->n_deps; a++) {
            const unsigned j = a < k->n_ms ? k->ms[a] : k->deps[a - k->n_ms];
            if (!k->vpark[j])
                continue;
            const uint64_t v = vheard(r, view, j);
            if (v < view[j]) {
                view[j] = v;
                changed = true;
            }
        }
        if (!changed)
            break;
    }
    const int force = t->holds ? atomic_load_explicit(&t->force, memory_order_relaxed) : -1;
    for (unsigned a = 0; a < k->n_ms; a++) {
        const unsigned i = k->ms[a];
        uam_turn *tt = &r->turns[i];
        if (!tt->done && !tt->parked) {
            tt->grant = vheard(r, view, i);
            if ((int)i == force && tt->grant < tt->need)   /* made to move: its need */
                tt->grant = tt->need;
        }
    }
    /* Remote windows: the reader is bounded by what bounds its owner but the reader (both
     * of this worker's group). */
    for (unsigned q = 0; q < r->n_win; q++) {
        const unsigned rd = r->win[q].reader, o = r->win[q].owner;
        if (t->m[rd].worker != k->id)
            continue;
        const uam_turn *to = &r->turns[o];
        uint64_t b = NEVER;
        if (!to->done) {
            for (unsigned a = 0; a < to->g_n; a++) {
                const uam_turn_group *g = &r->groups[r->mgroups[to->g_first + a]];
                for (unsigned e = 0; e < g->n; e++) {
                    const uam_turn_member *mb = &r->gmembers[g->first + e];
                    if (mb->machine == o || mb->machine == rd)
                        continue;
                    const uint64_t v = sat_add(view[mb->machine], mb->lat);
                    if (v < b)
                        b = v;
                }
            }
            for (unsigned p = 0; p < q; p++)
                if (r->win[p].reader == o && r->xb[r->win[p].owner] < b)
                    b = r->xb[r->win[p].owner];
        }
        r->xb[o] = b;
        if (b < r->turns[rd].grant)
            r->turns[rd].grant = b;
    }
}

/* Whether a slot it read moved since (relaxed while spinning; seq_cst after it said it
 * sleeps). */
static bool slots_moved(const tr_worker *k, memory_order mo)
{
    const uam_pub *pub = k->t->w->runner->pub;
    for (unsigned d = 0; d < k->n_deps; d++) {
        const unsigned j = k->deps[d];
        if (atomic_load_explicit(&pub[j].act, mo) != k->rd_act[j]
            || atomic_load_explicit(&pub[j].state, mo) != k->rd_state[j]
            || atomic_load_explicit(&pub[j].park, mo) != k->rd_park[j])
            return true;
    }
    return false;
}

/* Every worker about to sleep on the word it was last kicked to (`asleep` all of them, none
 * kicked since): nothing runs, so nothing will publish, send or kick (a stop, the first stop
 * and the run's end kick: seen as a word moved, or after, harmlessly). */
static bool all_asleep(tr *t)
{
    for (unsigned j = 0; j < t->n_workers; j++)
        if (atomic_load_explicit(&t->wk[j].wseq, memory_order_seq_cst)
            != atomic_load_explicit(&t->wk[j].slept_on, memory_order_seq_cst))
            return false;
    return atomic_load_explicit(&t->asleep, memory_order_seq_cst) == t->n_workers
        && !atomic_load_explicit(&t->end, memory_order_seq_cst);
}

/* Asleep on wseq at s0. In a world with a hart on a cost table, the last worker to go to
 * sleep with every other asleep and none kicked ends the run instead (`stuck`): every
 * machine that may run waits for a grant only another's move can give (22.17), which the
 * calling thread looks into (uam_threaded_run). A false alarm (a worker woken without a
 * kick) only ends the run early: the calling thread runs it on. */
static void sleep_on(tr_worker *k, uint32_t s0)
{
    tr *t = k->t;
    if (!t->holds) {
        uam_hostwait_wait(&k->wseq, s0);
        return;
    }
    atomic_store_explicit(&k->slept_on, s0, memory_order_seq_cst);
    if (atomic_fetch_add_explicit(&t->asleep, 1, memory_order_seq_cst) + 1 == t->n_workers
        && all_asleep(t)) {
        atomic_store_explicit(&t->stuck, true, memory_order_relaxed);
        end_run(t);   /* (kicks this worker too: the wait returns at once) */
    }
    uam_hostwait_wait(&k->wseq, s0);
    atomic_fetch_sub_explicit(&t->asleep, 1, memory_order_seq_cst);
}

/* 5: nothing of its own to run. `blocked`: a machine of it waits for its grant (the slots
 * it read must move); else only a kick can give it work. */
static void wait_look(tr_worker *k, uint32_t s0, bool blocked)
{
    tr *t = k->t;
    uam_pub *pub = t->w->runner->pub;
    k->st.waits++;
    const uint64_t start = uam_host_now_ns();
    for (unsigned it = 1;; it++) {
        uam_host_pause();
        if (atomic_load_explicit(&k->wseq, memory_order_acquire) != s0)
            return;
        if (blocked && slots_moved(k, memory_order_relaxed))
            return;
        if (!(it & 15) && uam_host_now_ns() - start >= t->cfg.spin_ns)
            break;
    }
    k->st.sleeps++;
    const uint64_t bit = UINT64_C(1) << k->id;
    for (unsigned d = 0; blocked && d < k->n_deps; d++)
        atomic_fetch_or_explicit(&pub[k->deps[d]].sleepers, bit, memory_order_relaxed);
    if (blocked)
        uam_host_fence_heavy(t->asym);
    if (!(blocked && slots_moved(k, memory_order_acquire))) {
        atomic_store_explicit(&k->sleeping, 1, memory_order_seq_cst);
        if (atomic_load_explicit(&k->wseq, memory_order_seq_cst) == s0)
            sleep_on(k, s0);
        atomic_store_explicit(&k->sleeping, 0, memory_order_relaxed);
    }
    for (unsigned d = 0; blocked && d < k->n_deps; d++)
        atomic_fetch_and_explicit(&pub[k->deps[d]].sleepers, ~bit, memory_order_relaxed);
}

/* The perturbation of a look (22.10): a yield one look in eight, a sleep of up to 63 us one
 * in 256 (the word's other choices: machine_core.h); each counted. */
static uint64_t perturb(tr_worker *k)
{
    if (!k->rng)
        return 0;
    const uint64_t x = k->look_x = rnd(&k->rng);
    if (k->draws[UAM_THREADED_DRAW_LOOKS] < UAM_THREADED_DRAW_LOG)
        k->dlog[k->draws[UAM_THREADED_DRAW_LOOKS]] = x;
    k->draws[UAM_THREADED_DRAW_LOOKS]++;
    if (UAM_THREADED_YIELDS(x)) {
        k->draws[UAM_THREADED_DRAW_YIELDS]++;
        sched_yield();
    }
    if (UAM_THREADED_SLEEPS(x)) {
        k->draws[UAM_THREADED_DRAW_SLEEPS]++;
        usleep(UAM_THREADED_SLEEP_US(x));
    }
    return x;
}

/* One turn of machine i of worker k. */
static void turn(tr_worker *k, unsigned i, uint64_t x)
{
    tr *t = k->t;
    uam_runner *r = t->w->runner;
    uam_turn *tt = &r->turns[i];
    uam_machine *m = tt->m;
    const uint64_t unit = r->unit_hz, saved = uam_machine_max_time(m);
    uint64_t limit = uam_world_to_ticks(tt->grant, tt->hz, tt->per_tick, unit);
    const uint64_t until_tick = uam_world_to_ticks(k->bound, tt->hz, tt->per_tick, unit);
    if (until_tick < limit)
        limit = until_tick;
    if (t->m[i].half) {   /* (never short of its need: it would not move) */
        uint64_t to = sat_add(tt->time, t->m[i].half);
        to = to < tt->need ? tt->need : to;
        const uint64_t h = uam_world_to_ticks(to, tt->hz, tt->per_tick, unit);
        if (h < limit)
            limit = h;
    }
    if (saved && saved < limit)
        limit = saved;
    if (k->rng && UAM_THREADED_CUTS(x) && limit != UINT64_MAX && limit > tt->now + 1) {
        limit = tt->now + 1 + UAM_THREADED_CUT_AT(x, limit - tt->now);   /* a cut: never seen */
        k->draws[UAM_THREADED_DRAW_CUTS]++;
    }
    atomic_store_explicit(&k->running, (int)i, memory_order_relaxed);
    uam_host_fence_light(t->asym);
    if (atomic_load_explicit(&r->stop, memory_order_relaxed)) {
        atomic_store_explicit(&k->running, -1, memory_order_relaxed);
        return;   /* the look sees the stop */
    }
    uam_machine_set_max_time(m, limit == UINT64_MAX ? 0 : limit);
    const int64_t status = uam_machine_stop_status(m);
    m->snap_touched = true;   /* uam_world_snapshot_restore_changed */
    k->caught = false;
    uam_stop_reason res = uam_machine_run(m, 0);
    atomic_store_explicit(&k->running, -1, memory_order_release);
    uam_machine_set_max_time(m, saved);
    k->st.turns++;
    if (atomic_load_explicit(&t->inj[i], memory_order_acquire)
        && atomic_exchange_explicit(&t->inj[i], false, memory_order_seq_cst)
        && uam_machine_stop_status(m) == status) {
        /* the world's stop ended the turn: withdrawn, unless the machine stopped itself
         * meanwhile (its status moved) */
        uam_machine_cancel_stop(m);
        if (res == UAM_STOP_REQUEST)
            res = UAM_STOP_NONE;
    }
    const uint64_t was = tt->now;
    ran(k, i, res, saved);
    if (t->holds && (int)i == atomic_load_explicit(&t->force, memory_order_relaxed)
        && (tt->now != was || tt->done || tt->parked))
        atomic_store_explicit(&t->force, -1, memory_order_relaxed);   /* it moved */
    if (k->end_pending >= 0) {
        k->end_pending = -1;
        atomic_store_explicit(&t->caught_stop, (int)i, memory_order_relaxed);
        end_run(t);
    }
}

/* The machine a look would run on the grants it read last, where those still give it a whole
 * turn: half its least lookahead from other groups, or up to the bound; -1: read again. */
static int quick_pick(const tr_worker *k)
{
    const tr *t = k->t;
    const uam_runner *r = t->w->runner;
    int pick = -1;
    uint64_t best = UINT64_MAX;
    for (unsigned a = 0; a < k->n_ms; a++) {
        const unsigned i = k->ms[a];
        const uam_turn *tt = &r->turns[i];
        if (tt->done || tt->parked || !t->m[i].counted || tt->need > k->bound)
            continue;
        if (tt->time < best) {
            best = tt->time;
            pick = (int)i;
        }
    }
    if (pick < 0)
        return -1;
    const uam_turn *tt = &r->turns[pick];
    const uint64_t half = t->m[pick].half;
    if (tt->grant < tt->need)
        return -1;
    return tt->grant >= k->bound || (half && tt->grant >= sat_add(tt->time, half)) ? pick : -1;
}

/* 1: the bound of the look; its own machines, a parked one a sender woke counted again,
 * one at the bound counted out. Whether any of them counts. */
static bool look_count(tr_worker *k)
{
    tr *t = k->t;
    uam_runner *r = t->w->runner;
    const uint64_t first = atomic_load_explicit(&t->first, memory_order_acquire);
    k->bound = first < t->until ? first : t->until;
    bool counted = false;
    for (unsigned a = 0; a < k->n_ms; a++) {
        const unsigned i = k->ms[a];
        const uam_turn *tt = &r->turns[i];
        if (tt->done)
            continue;
        if (tt->parked && !t->m[i].counted
            && !atomic_load_explicit(&r->pub[i].park, memory_order_acquire))
            t->m[i].counted = true;   /* a sender woke it and counted it */
        if (t->m[i].counted && !tt->parked && tt->need > k->bound)
            count_out(t, i);
        counted |= t->m[i].counted;
    }
    return counted;
}

/* 4: the grants, the pick: the furthest behind of its machines whose grant is ahead of it
 * (-1: none; `blocked`: one waits for its grant). */
static int look_pick(tr_worker *k, bool *blocked)
{
    tr *t = k->t;
    uam_runner *r = t->w->runner;
    grants(k);
    int pick = -1;
    uint64_t best = UINT64_MAX;
    *blocked = false;
    for (unsigned a = 0; a < k->n_ms; a++) {
        const unsigned i = k->ms[a];
        const uam_turn *tt = &r->turns[i];
        if (tt->done || tt->parked || !t->m[i].counted || tt->need > k->bound)
            continue;
        if (tt->grant < tt->need) {
            *blocked = true;
            continue;
        }
        if (tt->time < best) {
            best = tt->time;
            pick = (int)i;
        }
    }
    return pick;
}

/* 2: the slots read; a stop read in them (NEVER) has lowered the bound before it (ran). */
static void look_read(tr_worker *k)
{
    read_slots(k);
    const uint64_t f2 = atomic_load_explicit(&k->t->first, memory_order_acquire);
    if (f2 < k->bound)
        k->bound = f2;
}

/* The run's end, or a stop, as a look sees it. */
static bool look_over(tr_worker *k)
{
    tr *t = k->t;
    if (atomic_load_explicit(&t->w->runner->stop, memory_order_relaxed)) {
        atomic_store_explicit(&t->saw_stop, true, memory_order_relaxed);
        return true;
    }
    return atomic_load_explicit(&t->end, memory_order_acquire);
}

/*
 * The planted race (UAM_THREADED_TAKE_IN_FIRST, the determinism tester's self-test): a
 * look's queues taken in before its grants are read, the order 22.1 found wrong, made to
 * bite at every look whatever the host's timing. The workers take steps by a token passed
 * round in worker order; a step is the second half of one look (the read, the grants, the
 * turn) and the first half of its next (the count, the queues taken in). So between a
 * worker's take-in and its read every other worker reads, runs a turn (sends, publishes)
 * and takes in: an event sent then, before an act the read then sees, is not taken in
 * before the turn that act allows. And the run is one order of the workers' steps, the
 * same on every host and every run of a seed (the perturbation's cut turns and deal of
 * groups drawn from it; its yields and sleeps only slow it).
 */
static void planted_looks(tr_worker *k)
{
    tr *t = k->t;
    const unsigned next = (k->id + 1) % t->n_workers;
    bool pending = false;   /* a look taken in: its read and turn are the next step's */
    uint64_t x = 0;
    for (;;) {
        for (;;) {   /* the token */
            const uint32_t s0 = atomic_load_explicit(&k->wseq, memory_order_seq_cst);
            if (look_over(k))
                return;
            if (atomic_load_explicit(&t->token, memory_order_acquire) == k->id)
                break;
            wait_look(k, s0, false);
        }
        if (pending) {
            pending = false;
            look_read(k);
            bool blocked;
            const int pick = look_pick(k, &blocked);
            if (pick >= 0)
                turn(k, (unsigned)pick, x);
        }
        if (!look_over(k) && look_count(k)) {
            x = perturb(k);
            take_in(k);
            pending = true;
        }
        atomic_store_explicit(&t->token, next, memory_order_release);
        kick(t, next);
    }
}

/* A worker's part of a run: looks until the run ends, the world is stopped or the first
 * stop's bound is reached. */
static void work_looks(tr_worker *k)
{
    tr *t = k->t;
    if (t->hooks & UAM_THREADED_TAKE_IN_FIRST) {
        planted_looks(k);
        return;
    }
    for (;;) {
        if (look_over(k))
            return;
        const uint32_t s0 = atomic_load_explicit(&k->wseq, memory_order_seq_cst);
        /* 1 */
        const bool counted = look_count(k);
        if (!counted) {
            if (atomic_load_explicit(&t->end, memory_order_acquire))
                return;
            wait_look(k, s0, false);
            continue;
        }
        const uint64_t x = perturb(k);
        /* Its grants of the last read are still enough (a grant only grows): no read, the
         * queues taken in, the turn. */
        const int quick = quick_pick(k);
        if (quick >= 0) {
            take_in(k);
            turn(k, (unsigned)quick, x);
            continue;
        }
        /* 2, 3 */
        look_read(k);
        if (k->rng && UAM_THREADED_READ_YIELDS(x)) {
            k->draws[UAM_THREADED_DRAW_READ_YIELDS]++;
            sched_yield();   /* between the read and the take-in: where an order matters */
        }
        take_in(k);
        /* 4 */
        bool blocked;
        const int pick = look_pick(k, &blocked);
        if (pick >= 0) {
            turn(k, (unsigned)pick, x);
            continue;
        }
        /* 5 */
        wait_look(k, s0, blocked);
    }
}

static void work(tr_worker *k)
{
    k->st.runs++;
    k->end_pending = -1;
    tr_self = k;   /* (a catch-up and a stop from its own thread ask) */
    work_looks(k);
    tr_self = NULL;
}

/* ---- workers ------------------------------------------------------------------------------ */

static void *worker_main(void *arg)
{
    tr_worker *k = arg;
    tr *t = k->t;
    for (;;) {
        const uint64_t start = uam_host_now_ns();
        for (unsigned it = 1;; it++) {
            const uint32_t s = atomic_load_explicit(&k->wseq, memory_order_seq_cst);
            if (atomic_load_explicit(&t->quit, memory_order_acquire))
                return NULL;
            const uint32_t g = atomic_load_explicit(&t->gen, memory_order_acquire);
            if (g != k->gen) {
                k->gen = g;
                break;
            }
            if ((it & 15) || uam_host_now_ns() - start < t->cfg.spin_ns) {
                uam_host_pause();
                continue;
            }
            atomic_store_explicit(&k->sleeping, 1, memory_order_seq_cst);
            if (atomic_load_explicit(&k->wseq, memory_order_seq_cst) == s)
                uam_hostwait_wait(&k->wseq, s);
            atomic_store_explicit(&k->sleeping, 0, memory_order_relaxed);
        }
        work(k);
        if (atomic_fetch_sub_explicit(&t->busy, 1, memory_order_acq_rel) == 1)
            kick(t, 0);
    }
}

/* Start workers 1 on (the first run), every signal blocked in them so that a signal's
 * handler runs on the calling thread, as on the turn runner. false: they could not be. */
static bool workers_start(tr *t)
{
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_BLOCK, &all, &old);
    bool ok = true;
    for (unsigned k = 1; k < t->n_workers && ok; k++) {
        ok = pthread_create(&t->wk[k].th, NULL, worker_main, &t->wk[k]) == 0;
        t->wk[k].started = ok;
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    return ok;
}

/* ---- a run -------------------------------------------------------------------------------- */

bool uam_threaded_run(uam_world *w, uint64_t until)
{
    uam_runner *r = w->runner;
    tr *t = r->thr;
    if (w->phase != UAM_SEAL_FIXED || r->n_turns != w->n) {
        uam_log(UAM_LOG_ERROR, "world", "running a world: it is not sealed yet (uam_world_seal)");
        return true;
    }
    if (!r->threads_on)
        return solo_run(w, until);
    if (t->in_run) {
        uam_log(UAM_LOG_ERROR, "world", "running a world: a run of it is in progress");
        return true;
    }
    const unsigned n = t->n;
    t->any_ahead = false;
    r->stopped = false;
    r->ended_by = r->end_pending = r->caught_stop = -1;
    r->caught = false;
    if (atomic_load_explicit(&r->stop, memory_order_relaxed)
        && atomic_exchange_explicit(&r->stop, false, memory_order_acquire)) {
        r->stopped = true;   /* asked between runs: this one returns at once */
        r->stop_status = atomic_load_explicit(&t->stop_status, memory_order_relaxed);
        return true;
    }
    if (!t->wk[t->n_workers - 1].started && t->n_workers > 1 && !workers_start(t)) {
        uam_log(UAM_LOG_ERROR, "world", "runner \"%s\": its worker threads cannot be started; "
                "the world runs on the turn runner's code on this thread", r->brick.name);
        atomic_store(&t->quit, true);
        kick_all(t);
        for (unsigned k = 1; k < t->n_workers; k++)
            if (t->wk[k].started) {
                pthread_join(t->wk[k].th, NULL);
                t->wk[k].started = false;
            }
        r->threads_on = false;
        solo_seal(w);
        return solo_run(w, until);
    }
    t->holds = false;   /* a hart on a cost table (22.17), or one a steal can hold (23.4) */
    for (unsigned i = 0; i < n && !t->holds; i++) {
        const uam_run *run = &r->turns[i].m->run;
        for (uint32_t h = 0; h < run->n_harts && !t->holds; h++)
            t->holds = run->harts[h]->b.costs || (run->harts[h]->cpu->clock
                                                 && uam_clock_is_cycle(run->harts[h]->cpu->clock));
    }
    atomic_store_explicit(&t->force, -1, memory_order_relaxed);
    bool again = false;   /* the run goes on after all its workers waited (22.17) */
    for (;;) {
        /* Where every machine stands; a parked one something reached runs; what each
         * publishes; which may run. Nothing is in a queue at a pause point. */
        unsigned active = 0;
        for (unsigned i = 0; i < n; i++) {
            uam_turn *tt = &r->turns[i];
            tr_mach *mm = &t->m[i];
            tt->now = uam_clock_now(uam_machine_clock(tt->m));
            tt->time = uam_world_from_ticks(tt->now, tt->hz, tt->per_tick, r->unit_hz);
            if (!again)   /* (going on: where its last turn left it; else a turn finds it) */
                tt->need = uam_turn_need(tt, UAM_STOP_NONE, r->unit_hz);
            if (tt->parked && !tt->done) {
                uam_link_node *node = tt->m->link_node;
                if (uam_clock_next(uam_machine_clock(tt->m)) != UINT64_MAX
                    || (node && uam_link_node_received(node) != tt->seen))
                    tt->parked = false;
            }
            const bool parked = tt->parked && !tt->done;
            uam_pub *p = &r->pub[i];
            atomic_store_explicit(&p->act, tt->done ? NEVER : tt->time, memory_order_relaxed);
            mm->state = parked ? UAM_PUB_PARKED : UAM_PUB_RUNNING;
            atomic_store_explicit(&p->state, mm->state, memory_order_relaxed);
            atomic_store_explicit(&p->park, parked, memory_order_relaxed);
            atomic_store_explicit(&p->sleepers, 0, memory_order_relaxed);
            atomic_store_explicit(&t->inj[i], false, memory_order_relaxed);
            mm->counted = !tt->done && !parked && tt->need <= until;
            tt->grant = 0;   /* the first look reads: a restore may have moved every machine */
            mm->stopped_now = false;
            /* A machine an earlier run left ahead of its first stop stays marked while it stands
             * past this run's bound: where it stands is still host timing's */
            mm->ahead = mm->ahead && tt->now > uam_world_to_ticks(until, tt->hz, tt->per_tick,
                                                                   r->unit_hz);
            t->any_ahead |= mm->ahead;
            active += mm->counted;
        }
        if (!active) {   /* nothing may run: as the turn runner, which finds no turn */
            bool any = false;
            for (unsigned i = 0; i < n; i++)
                any |= !r->turns[i].done && !r->turns[i].parked;
            return !any;
        }
        t->until = until;
        atomic_store_explicit(&t->active, active, memory_order_relaxed);
        atomic_store_explicit(&t->end, false, memory_order_relaxed);
        atomic_store_explicit(&t->first, NEVER, memory_order_relaxed);
        atomic_store_explicit(&t->saw_stop, false, memory_order_relaxed);
        atomic_store_explicit(&t->caught_stop, -1, memory_order_relaxed);
        atomic_store_explicit(&t->token, 0, memory_order_relaxed);
        atomic_store_explicit(&t->asleep, 0, memory_order_relaxed);
        atomic_store_explicit(&t->stuck, false, memory_order_relaxed);
        atomic_store_explicit(&t->busy, t->n_workers - 1, memory_order_relaxed);
        t->in_run = true;
        atomic_fetch_add_explicit(&t->gen, 1, memory_order_release);
        for (unsigned k = 1; k < t->n_workers; k++)
            kick(t, k);
        tr_worker *k0 = &t->wk[0];
        work(k0);
        /* Every other worker parked (its busy decrement, acquire), the last kicking worker 0. */
        const uint64_t start = uam_host_now_ns();
        for (unsigned it = 1;; it++) {
            const uint32_t s = atomic_load_explicit(&k0->wseq, memory_order_seq_cst);
            if (!atomic_load_explicit(&t->busy, memory_order_acquire))
                break;
            if ((it & 15) || uam_host_now_ns() - start < t->cfg.spin_ns) {
                uam_host_pause();
                continue;
            }
            atomic_store_explicit(&k0->sleeping, 1, memory_order_seq_cst);
            if (atomic_load_explicit(&k0->wseq, memory_order_seq_cst) == s
                && atomic_load_explicit(&t->busy, memory_order_acquire))
                uam_hostwait_wait(&k0->wseq, s);
            atomic_store_explicit(&k0->sleeping, 0, memory_order_relaxed);
        }
        t->in_run = false;

        /* The pause point: every queue taken in by its receiver, the stops withdrawn, the turn
         * records read. */
        uam_world_take_in(w);
        for (unsigned i = 0; i < n; i++)
            if (atomic_exchange_explicit(&t->inj[i], false, memory_order_relaxed)
                && !r->turns[i].done)
                uam_machine_cancel_stop(r->turns[i].m);
        if (atomic_load_explicit(&t->saw_stop, memory_order_relaxed)
            && atomic_exchange_explicit(&r->stop, false, memory_order_acquire)) {
            r->stopped = true;
            r->stop_status = atomic_load_explicit(&t->stop_status, memory_order_relaxed);
        }
        r->caught_stop = atomic_load_explicit(&t->caught_stop, memory_order_relaxed);
        if (r->end == UAM_WORLD_END_FIRST) {   /* the first stop in world time; ties: the first
                                                * created */
            for (unsigned i = 0; i < n; i++)
                if (t->m[i].stopped_now
                    && (r->ended_by < 0 || r->turns[i].time < r->turns[r->ended_by].time))
                    r->ended_by = (int)i;
            if (r->ended_by >= 0) {   /* ahead: past the stop's first tick of its clock */
                const uint64_t at = r->turns[r->ended_by].time;
                for (unsigned i = 0; i < n; i++) {
                    const uam_turn *tt = &r->turns[i];
                    if ((int)i != r->ended_by
                        && tt->now > uam_world_to_ticks(at, tt->hz, tt->per_tick, r->unit_hz))
                        t->any_ahead |= t->m[i].ahead = true;
                }
            }
        }
        if (r->stopped || r->caught_stop >= 0)
            return true;
        if (atomic_load_explicit(&t->stuck, memory_order_relaxed) && r->ended_by < 0) {
            /* Every worker waited (sleep_on): the machine made to move, as the turn runner
             * would make it (its worker gives it the grant), or, a false alarm, the run on. */
            const int f = uam_world_turns_forced(w, until, true);
            if (f != -1) {
                atomic_store_explicit(&t->force, f, memory_order_relaxed);
                again = true;
                continue;
            }
        }
        bool any = false;
        for (unsigned i = 0; i < n; i++)
            any |= !r->turns[i].done && !r->turns[i].parked;
        return r->ended_by >= 0 || !any;
    }
}

/* ---- stops -------------------------------------------------------------------------------- */

/* Any thread, a signal handler: atomics only, and a wake. On one worker the stop, and from
 * the thread running the world its turn ended there (solo_poll). */
void uam_threaded_stop(uam_world *w, int64_t status)
{
    uam_runner *r = w->runner;
    tr *t = r->thr;
    atomic_store_explicit(&t->stop_status, status, memory_order_relaxed);
    atomic_store_explicit(&r->stop, true, memory_order_seq_cst);
    if (!r->threads_on) {
        if (tr_solo == t)
            uam_world_end_turn(w);
        return;
    }
    uam_host_fence_heavy(t->asym);
    for (unsigned k = 0; k < t->n_workers; k++) {
        const int i = atomic_load_explicit(&t->wk[k].running, memory_order_acquire);
        if (i < 0)
            continue;
        uam_machine *m = r->turns[i].m;
        atomic_store_explicit(&t->inj[i], true, memory_order_seq_cst);
        uam_machine_request_stop(m);
        if (tr_self == &t->wk[k] && m->run.running)   /* its own thread: at the next
                                                       * instruction boundary */
            uam_cpu_request_exit(m->run.running);
    }
    for (unsigned k = 0; k < t->n_workers; k++) {
        atomic_fetch_add_explicit(&t->wk[k].wseq, 1, memory_order_seq_cst);
        uam_hostwait_wake_signal_safe(&t->wk[k].wseq);
    }
}

bool uam_threaded_stop_pending(const uam_world *w, int64_t *status)
{
    const uam_runner *r = w->runner;
    const bool asked = atomic_load_explicit(&r->stop, memory_order_acquire);
    if (status)
        *status = asked ? atomic_load_explicit(&r->thr->stop_status, memory_order_relaxed) : 0;
    return asked;
}

/* ---- queries ------------------------------------------------------------------------------ */

const char *uam_threaded_snapshot_refusal(const uam_world *w, const char *what, char *buf,
                                          size_t n)
{
    const tr *t = uam_world_threaded(w) ? w->runner->thr : NULL;
    if (!t)
        return NULL;
    const tr_worker *k = tr_self;
    const int rd = k && k->t == t ? atomic_load_explicit(&k->running, memory_order_relaxed) : -1;
    if (rd >= 0) {   /* from inside a turn on this thread: as the turn runner says it */
        snprintf(buf, n, "a world snapshot is %s between two runs of the world: machine %s "
                 "is in its turn (uam_world_run)", what, uam_machine_name(w->machines[rd]));
        return buf;
    }
    if (t->in_run) {
        snprintf(buf, n, "a world snapshot is %s between two runs of the world: a run of "
                 "it is in progress (runner \"%s\", threaded-runner)", what,
                 w->runner->brick.name);
        return buf;
    }
    for (unsigned i = 0; t->any_ahead && !strcmp(what, "taken") && i < t->n; i++)
        if (t->m[i].ahead) {
            snprintf(buf, n, "machine %s stands ahead of the stop that ended the last run "
                     "(UAM_WORLD_END_FIRST on runner \"%s\", threaded-runner): where host "
                     "timing left it, which a snapshot would keep (docs/threads.md); run the "
                     "world on to a bound at or past the machines ahead (uam_world_run), or "
                     "restore a snapshot",
                     uam_machine_name(w->machines[i]), w->runner->brick.name);
            return buf;
        }
    return NULL;
}

void uam_threaded_restored(uam_world *w)
{
    tr *t = uam_world_threaded(w) ? w->runner->thr : NULL;
    if (!t || !t->m)
        return;
    t->any_ahead = false;
    for (unsigned i = 0; i < t->n; i++)
        t->m[i].ahead = false;
}

bool uam_world_threaded_draws(const uam_world *w, uint64_t count[UAM_THREADED_DRAW_KINDS])
{
    const tr *t = uam_world_threaded(w) ? w->runner->thr : NULL;
    memset(count, 0, UAM_THREADED_DRAW_KINDS * sizeof(*count));
    for (unsigned k = 0; t && t->wk && k < t->n_workers; k++)
        for (unsigned d = 0; d < UAM_THREADED_DRAW_KINDS; d++)
            count[d] += t->wk[k].draws[d];
    return t && t->wk;
}

unsigned uam_world_threaded_draw_log(const uam_world *w, unsigned k, uint64_t *x, unsigned max)
{
    const tr *t = uam_world_threaded(w) ? w->runner->thr : NULL;
    if (!t || !t->wk || k >= t->n_workers)
        return 0;
    const uint64_t have = t->wk[k].draws[UAM_THREADED_DRAW_LOOKS];
    unsigned n = have < UAM_THREADED_DRAW_LOG ? (unsigned)have : UAM_THREADED_DRAW_LOG;
    if (n > max)
        n = max;
    memcpy(x, t->wk[k].dlog, n * sizeof(*x));
    return n;
}

int uam_world_threaded_worker(const uam_world *w, unsigned i)
{
    const tr *t = uam_world_threaded(w) ? w->runner->thr : NULL;
    return t && t->sealed && i < t->n ? (int)t->m[i].worker : -1;
}

unsigned uam_world_workers(const uam_world *w)
{
    const tr *t = uam_world_threaded(w) ? w->runner->thr : NULL;
    return t && t->sealed ? t->n_workers : 0;
}

unsigned uam_world_thread_groups(const uam_world *w)
{
    const tr *t = uam_world_threaded(w) ? w->runner->thr : NULL;
    return t && t->sealed ? t->n_groups : 0;
}

int uam_world_thread_group(const uam_world *w, unsigned i)
{
    const tr *t = uam_world_threaded(w) ? w->runner->thr : NULL;
    return t && t->sealed && i < t->n ? (int)t->m[i].group : -1;
}

bool uam_world_ahead(const uam_world *w, unsigned i)
{
    const tr *t = uam_world_threaded(w) ? w->runner->thr : NULL;
    return t && t->m && i < t->n && t->m[i].ahead;
}

bool uam_world_worker_stats(const uam_world *w, unsigned k, uam_threaded_stats *out)
{
    const tr *t = uam_world_threaded(w) ? w->runner->thr : NULL;
    if (!t || !t->wk || k >= t->n_workers)
        return false;
    *out = t->wk[k].st;
    return true;
}
