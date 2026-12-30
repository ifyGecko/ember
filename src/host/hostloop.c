/*
 * hostloop.c - The host loop (uam/host.h): attached to a world, whose runner holds it,
 * it polls backend file descriptors between the blocks of every machine and, in
 * real-time mode, paces virtual time against the host clock.
 */
#include <errno.h>
#include <poll.h>
#include <stdlib.h>
#include <time.h>

#include "uam/host.h"
#include "uam/input.h"
#include "uam/machine_core.h"

#define MAX_SOURCES 32u

/* A machine of the world attached: what its run state's host bridge is called with. */
typedef struct host_seat {
    struct uam_host *h;
    uam_run         *run;
    uam_clock       *clock;   /* the machine's: its timeline */
} host_seat;

struct uam_host {
    uam_chardev *cds[MAX_SOURCES];
    unsigned     n_cds;
    uam_netdev  *nds[MAX_SOURCES];
    unsigned     n_nds;
    uam_input   *ins[MAX_SOURCES];
    unsigned     n_ins;
    uam_link_node *links[MAX_SOURCES];
    unsigned     n_links;
    struct host_fd {
        int            fd;
        uam_host_fd_fn fn;
        void          *ctx;
    }            fds[MAX_SOURCES];  /* uam_host_add_fd: polled, never wakes the hart */
    unsigned     n_fds;
    uam_subs     ticks;             /* uam_host_add_tick */
    uam_pacing   pacing;
    uint64_t     ticks_per_sec;
    uint64_t     max_ahead;    /* ticks */
    uam_world   *world;        /* the world attached (uam_host_attach) */
    host_seat   *seats;        /* one per machine of it, in the order created */
    unsigned     n_seats;
    bool         started;
    uint64_t     t0_ns;        /* host time at the pacing origin */
    uint64_t     v0;           /* virtual time at the pacing origin */
    uint32_t     idle_skips;   /* virtual pacing: idle skips since the last host poll */
};

/* Virtual pacing: an idle hart skips to its next timer in a few nanoseconds, while
 * looking for host input costs a poll() system call (~1 us). Look once every this
 * many skips, so that a hart idling through a stream of timer events (and, when
 * those cannot wake it, the max_stall livelock count) runs at the skip's speed.
 * Input still arrives within microseconds of host time. */
#define IDLE_POLL_EVERY 64u

static uint64_t host_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

uam_host *uam_host_create(void)
{
    uam_host *h = calloc(1, sizeof(*h));
    if (h) {
        h->ticks_per_sec = 100000000u;   /* 100 M instructions per second */
        h->max_ahead = 1000000u;         /* 10 ms at that rate */
    }
    return h;
}

/* Let go of the world attached: no machine's run calls the host loop any more. */
static void host_detach(uam_host *h)
{
    if (h->world)
        uam_world_set_host_wait(h->world, h, NULL);
    for (unsigned i = 0; i < h->n_seats; i++)
        uam_run_set_host(h->seats[i].run, NULL);
    free(h->seats);
    h->seats = NULL;
    h->n_seats = 0;
    uam_world_drop_host(h->world, h);
    h->world = NULL;
}

/* The world attached is being freed before the host loop (uam_world_take_host): let go of
 * it, and of the chardevs, netdevs and input streams added, which are its own (host.h). */
static void host_world_gone(void *host)
{
    uam_host *h = host;
    host_detach(h);
    h->n_cds = h->n_nds = h->n_ins = 0;
}

void uam_host_destroy(uam_host *h)
{
    if (!h)
        return;
    host_detach(h);
    for (unsigned i = 0; i < h->n_links; i++)
        uam_link_node_set_waiter(h->links[i], NULL, NULL);
    uam_subs_free(&h->ticks);
    free(h);
}

uam_status uam_host_add_chardev(uam_host *h, uam_chardev *cd)
{
    if (!cd)
        return UAM_ERR_INVALID;
    if (h->n_cds == MAX_SOURCES)
        return UAM_ERR_NOMEM;
    h->cds[h->n_cds++] = cd;
    return UAM_OK;
}

uam_status uam_host_add_netdev(uam_host *h, uam_netdev *nd)
{
    if (!nd)
        return UAM_ERR_INVALID;
    if (h->n_nds == MAX_SOURCES)
        return UAM_ERR_NOMEM;
    h->nds[h->n_nds++] = nd;
    return UAM_OK;
}

uam_status uam_host_add_input(uam_host *h, uam_input *in)
{
    if (!in)
        return UAM_ERR_INVALID;
    if (h->n_ins == MAX_SOURCES)
        return UAM_ERR_NOMEM;
    h->ins[h->n_ins++] = in;
    return UAM_OK;
}

uam_status uam_host_add_fd(uam_host *h, int fd, uam_host_fd_fn fn, void *ctx)
{
    if (fd < 0 || !fn)
        return UAM_ERR_INVALID;
    if (h->n_fds == MAX_SOURCES)
        return UAM_ERR_NOMEM;
    h->fds[h->n_fds++] = (struct host_fd){ .fd = fd, .fn = fn, .ctx = ctx };
    return UAM_OK;
}

void uam_host_remove_fd(uam_host *h, int fd)
{
    for (unsigned i = 0; i < h->n_fds; i++)
        if (h->fds[i].fd == fd) {
            h->fds[i] = h->fds[--h->n_fds];
            return;
        }
}

int uam_host_add_tick(uam_host *h, uam_host_tick_fn fn, void *ctx)
{
    return fn ? uam_subs_add(&h->ticks, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_host_remove_tick(uam_host *h, int id)
{
    uam_subs_remove(&h->ticks, id);
}

void uam_host_resync(uam_host *h)
{
    h->started = false;
}

/* A node waits for its hub: keep the other sources serviced meanwhile, and
 * give up when the run is asked to stop. */
static bool link_wait(void *ctx, uam_link_node *n)
{
    uam_host *h = ctx;
    (void)n;
    uam_host_poll(h, 1000);
    for (unsigned i = 0; i < h->n_seats; i++)
        if (uam_run_stop_asked(h->seats[i].run))
            return false;
    return true;
}

uam_status uam_host_add_link(uam_host *h, uam_link_node *n)
{
    if (!n)
        return UAM_ERR_INVALID;
    if (h->n_links == MAX_SOURCES)
        return UAM_ERR_NOMEM;
    h->links[h->n_links++] = n;
    uam_link_node_set_waiter(n, link_wait, h);
    return UAM_OK;
}

void uam_host_set_pacing(uam_host *h, uam_pacing pacing, uint64_t ticks_per_sec,
                         uint64_t max_ahead_ticks)
{
    h->pacing = pacing;
    if (ticks_per_sec)
        h->ticks_per_sec = ticks_per_sec;
    if (max_ahead_ticks)
        h->max_ahead = max_ahead_ticks;
    h->started = false;
}

/* Host input that can wake the machine by itself (not a hub's messages). */
static bool has_input_fds(uam_host *h)
{
    for (unsigned i = 0; i < h->n_cds; i++)
        if (uam_chardev_fd(h->cds[i]) >= 0)
            return true;
    for (unsigned i = 0; i < h->n_nds; i++)
        if (uam_netdev_fd(h->nds[i]) >= 0)
            return true;
    for (unsigned i = 0; i < h->n_ins; i++)
        if (uam_input_fd(h->ins[i]) >= 0)
            return true;
    return false;
}

static bool has_fds(uam_host *h)
{
    for (unsigned i = 0; i < h->n_links; i++)
        if (uam_link_node_fd(h->links[i]) >= 0)
            return true;
    for (unsigned i = 0; i < h->n_cds; i++)
        if (uam_chardev_fd(h->cds[i]) >= 0)
            return true;
    for (unsigned i = 0; i < h->n_nds; i++)
        if (uam_netdev_fd(h->nds[i]) >= 0)
            return true;
    for (unsigned i = 0; i < h->n_ins; i++)
        if (uam_input_fd(h->ins[i]) >= 0)
            return true;
    return false;
}

/* Whether anything can still wake a machine that waits with nothing armed: a source with a
 * descriptor, or, where the loop serves an owner's descriptor (a monitor's client), an input
 * stream such a tool enters into (input.h, uam_input_tool_open). */
static bool input_may_come(uam_host *h)
{
    for (unsigned i = 0; h->n_fds && i < h->n_ins; i++)
        if (uam_input_tool_feeds_(h->ins[i]))
            return true;
    return has_fds(h);
}

/* The run of the machine whose device took backend b (NULL: none took it). */
static uam_run *source_run(const uam_backend *b)
{
    const uam_brick *by = b->taker;
    return by && by->machine ? uam_machine_run_state(by->machine) : NULL;
}

/* The run of the machine node n is bound to, whose clock it keeps (NULL: none). */
static uam_run *link_run(const uam_link_node *n)
{
    const uam_clock *c = uam_link_node_clock(n);
    return c && c->brick.machine ? uam_machine_run_state(c->brick.machine) : NULL;
}

/*
 * Service the sources; wait up to timeout_ms for one with a host fd. In a world of several
 * machines (REDESIGN 21.6, W6) a console's or network port's host input, and what a hub of
 * another process sends a node bound to a machine, reaches its machine only from that machine's own run, at its time, never inside another machine's
 * turn nor between turns: `only` (a machine's seat: its run calls the host loop) services
 * that machine's sources and those of no machine; every other source with input waiting
 * marks its machine's run (uam_run.host_input), which the world's runner wakes. With `only`
 * NULL (uam_host_poll: between turns, between runs) only the sources of no machine are
 * serviced. A world of one machine: every source, as always.
 */
static void host_poll(uam_host *h, int timeout_ms, const host_seat *only)
{
    const bool several = h->n_seats > 1;
    struct pollfd pfd[5 * MAX_SOURCES];
    int cd_at[MAX_SOURCES], nd_at[MAX_SOURCES], in_at[MAX_SOURCES];   /* each source's pfd
                                                                     * (-1: not polled) */
    int ln_at[MAX_SOURCES];
    unsigned n = 0;
    for (unsigned i = 0; i < h->n_cds; i++) {
        int fd = uam_chardev_fd(h->cds[i]);
        cd_at[i] = fd >= 0 ? (int)n : -1;
        if (fd >= 0)
            pfd[n++] = (struct pollfd){ .fd = fd, .events = POLLIN };
    }
    /* A netdev whose guest queue is full is not watched: the host kernel holds
     * its frames until the guest takes some (backpressure). */
    for (unsigned i = 0; i < h->n_nds; i++) {
        int fd = uam_netdev_fd(h->nds[i]);
        const bool watch = fd >= 0 && uam_netdev_can_input(h->nds[i]);
        nd_at[i] = watch ? (int)n : -1;
        if (watch)
            pfd[n++] = (struct pollfd){ .fd = fd, .events = POLLIN };
    }
    /* An input stream whose queue is full is not watched either. */
    for (unsigned i = 0; i < h->n_ins; i++) {
        int fd = uam_input_fd(h->ins[i]);
        const bool watch = fd >= 0 && uam_input_room(h->ins[i]);
        in_at[i] = watch ? (int)n : -1;
        if (watch)
            pfd[n++] = (struct pollfd){ .fd = fd, .events = POLLIN };
    }
    for (unsigned i = 0; i < h->n_links; i++) {
        int fd = uam_link_node_fd(h->links[i]);
        ln_at[i] = fd >= 0 ? (int)n : -1;
        if (fd >= 0)
            pfd[n++] = (struct pollfd){ .fd = fd, .events = POLLIN };
    }
    if (!n && timeout_ms < 0 && has_fds(h))
        timeout_ms = 100;   /* every source is held back: wait without spinning */
    /* Owner fds come last, after the sources counted above; a callback may add or
     * remove them, so it is called from a copy. */
    const unsigned n_src = n;
    struct host_fd own[MAX_SOURCES];
    const unsigned n_own = h->n_fds;
    for (unsigned i = 0; i < n_own; i++) {
        own[i] = h->fds[i];
        pfd[n++] = (struct pollfd){ .fd = own[i].fd, .events = POLLIN };
    }
    int rc = 0;
    if (n || timeout_ms > 0)
        rc = poll(pfd, n, timeout_ms);   /* EINTR (e.g. SIGINT -> uam_machine_stop) returns early */
    for (unsigned i = 0; rc > 0 && i < n_own; i++)
        if (pfd[n_src + i].revents)
            own[i].fn(own[i].ctx, own[i].fd);
    /* Polling a backend with nothing to read is a cheap non-blocking no-op. */
    if (!several) {
        for (unsigned i = 0; i < h->n_cds; i++)
            uam_chardev_poll(h->cds[i]);
        for (unsigned i = 0; i < h->n_nds; i++)
            uam_netdev_poll(h->nds[i]);
        for (unsigned i = 0; i < h->n_ins; i++)
            uam_input_poll(h->ins[i]);
    } else {
        for (unsigned i = 0; i < h->n_cds; i++) {
            uam_run *r = source_run(&h->cds[i]->backend);
            const bool ready = rc > 0 && cd_at[i] >= 0 && pfd[cd_at[i]].revents;
            if (r && ready)
                r->host_input = true;
            if (!r || (only && r == only->run))
                uam_chardev_poll(h->cds[i]);
        }
        for (unsigned i = 0; i < h->n_nds; i++) {
            uam_run *r = source_run(&h->nds[i]->backend);
            const bool ready = rc > 0 && nd_at[i] >= 0 && pfd[nd_at[i]].revents;
            if (r && ready)
                r->host_input = true;
            if (!r || (only && r == only->run))
                uam_netdev_poll(h->nds[i]);
        }
        for (unsigned i = 0; i < h->n_ins; i++) {
            uam_run *r = source_run(&h->ins[i]->backend);
            const bool ready = rc > 0 && in_at[i] >= 0 && pfd[in_at[i]].revents;
            if (r && ready)
                r->host_input = true;
            if (!r || (only && r == only->run))
                uam_input_poll(h->ins[i]);
        }
    }
    for (unsigned i = 0; i < h->n_links; i++) {
        uam_run *r = several ? link_run(h->links[i]) : NULL;
        if (r && rc > 0 && ln_at[i] >= 0 && pfd[ln_at[i]].revents)
            r->host_input = true;
        if (!r || (only && r == only->run))
            uam_link_node_poll(h->links[i]);
    }
    if (h->ticks.live) {
        for (uint32_t i = 0, nt = uam_subs_begin(&h->ticks); i < nt; i++) {
            uam_sub e;
            if (uam_subs_at(&h->ticks, i, &e))
                ((uam_host_tick_fn)e.fn)(e.ctx);
        }
        uam_subs_end(&h->ticks);
    }
}

void uam_host_poll(uam_host *h, int timeout_ms)
{
    host_poll(h, timeout_ms, NULL);
}

/* A world of several machines: whether a console, a network port or a link node of seat's
 * machine reads host input. */
static bool seat_has_input(const uam_host *h, const host_seat *seat)
{
    for (unsigned i = 0; i < h->n_cds; i++)
        if (uam_chardev_fd(h->cds[i]) >= 0 && source_run(&h->cds[i]->backend) == seat->run)
            return true;
    for (unsigned i = 0; i < h->n_nds; i++)
        if (uam_netdev_fd(h->nds[i]) >= 0 && source_run(&h->nds[i]->backend) == seat->run)
            return true;
    for (unsigned i = 0; i < h->n_ins; i++)
        if (uam_input_fd(h->ins[i]) >= 0 && source_run(&h->ins[i]->backend) == seat->run)
            return true;
    for (unsigned i = 0; i < h->n_links; i++)
        if (uam_link_node_fd(h->links[i]) >= 0 && link_run(h->links[i]) == seat->run)
            return true;
    return false;
}

/* The world's runner finds every machine waiting (uam_world_set_host_wait): wait for host
 * input, servicing every source. false: no source reads host input, nothing can come. */
static bool world_wait(void *ctx)
{
    uam_host *h = ctx;
    if (!input_may_come(h))
        return false;
    host_poll(h, -1, NULL);
    return true;
}

/* ---- real-time pacing ------------------------------------------------------ */

/* The pacing origin: the host clock now, and the virtual time of the machine whose run
 * started it (a world's machines keep one another's time through their hub). */
static void pacing_start(uam_host *h, const host_seat *seat)
{
    if (!h->started) {
        h->started = true;
        h->t0_ns = host_ns();
        h->v0 = uam_clock_now(seat->clock);
    }
}

/* Host time (ns) at which virtual time `v` is due. */
static uint64_t due_ns(const uam_host *h, uint64_t v)
{
    uint64_t dv = v > h->v0 ? v - h->v0 : 0;
    return h->t0_ns + (uint64_t)((double)dv * 1e9 / (double)h->ticks_per_sec);
}

/* Virtual time corresponding to the host clock now. */
static uint64_t host_virtual_now(const uam_host *h)
{
    uint64_t dt = host_ns() - h->t0_ns;
    return h->v0 + (uint64_t)((double)dt * (double)h->ticks_per_sec / 1e9);
}

static int ms_until(uint64_t when_ns)
{
    uint64_t now = host_ns();
    if (when_ns <= now)
        return 0;
    uint64_t ms = (when_ns - now + 999999u) / 1000000u;
    return ms > 1000 ? 1000 : (int)ms;   /* wake at least once a second */
}

static void bridge_poll(void *ctx)
{
    const host_seat *seat = ctx;
    uam_host *h = seat->h;
    const uam_run *run = seat->run;
    if (h->n_seats > 1) {   /* a world of several machines: paced virtually */
        host_poll(h, 0, seat);
        return;
    }
    uam_host_poll(h, 0);
    if (h->pacing != UAM_PACE_REALTIME)
        return;
    pacing_start(h, seat);
    uint64_t v = uam_clock_now(seat->clock);
    /* Ahead of the host clock by more than allowed: wait, servicing input. */
    while (!uam_run_stop_asked(run) && v > host_virtual_now(h) + h->max_ahead)
        uam_host_poll(h, ms_until(due_ns(h, v - h->max_ahead)));
}

/*
 * A machine of a world of several idles (REDESIGN 21.6, W6). Its own host input is looked
 * at here and between turns; it never blocks the thread that runs the world (the turn
 * runner's: the threaded runner refuses a host loop). With a timer armed it
 * skips to it, as a machine of one does under virtual pacing. With none, it waits (false:
 * its turn ends, it parks) unless host input just reached it; the world's runner waits for
 * host input when every machine waits, and wakes the machine whose input came. Timers armed
 * that cannot wake its harts (asked with ticks UINT64_MAX after max_stall rounds): with host
 * input of its own, time goes on (the timers' skips) instead of blocking; without, as a
 * machine of one. A stop the world asked for (uam_world_stop: a tool's, the end of a
 * catch-up's run) is seen before any skip.
 */
static bool world_idle(const host_seat *seat, uint64_t ticks, uint64_t *skip)
{
    uam_host *h = seat->h;
    uam_run *run = seat->run;
    if (ticks != UINT64_MAX) {
        if (++h->idle_skips >= IDLE_POLL_EVERY) {
            h->idle_skips = 0;
            host_poll(h, 0, seat);
        }
        *skip = uam_run_stop_asked(run) && uam_world_turn_ending(h->world) ? 0 : ticks;
        return true;
    }
    const bool had = run->host_input;   /* marked by a poll of another seat, or between turns */
    run->host_input = false;
    host_poll(h, 0, seat);
    const bool got = had || run->host_input;
    run->host_input = false;
    *skip = 0;
    if (got || (uam_run_stop_asked(run) && uam_world_turn_ending(h->world)))
        return true;
    /* stalled timers: they go on skipping while host input may come */
    return uam_clock_next(seat->clock) != UINT64_MAX && seat_has_input(h, seat);
}

static bool bridge_idle(void *ctx, uint64_t ticks, uint64_t *skip)
{
    const host_seat *seat = ctx;
    uam_host *h = seat->h;
    const uam_run *run = seat->run;
    if (h->n_seats > 1)
        return world_idle(seat, ticks, skip);
    /* A node whose hub keeps time: wait for the grant here, where an idle
     * machine can tell the hub how long it stays quiet. Nothing but a message
     * or a timer wakes it unless host input can. */
    bool timed = false;
    for (unsigned i = 0; i < h->n_links; i++) {
        if (!uam_link_node_timed(h->links[i]))
            continue;
        timed = true;
        uint64_t limit = run->max_time && run->max_time < UAM_SCHED_TIME_MAX
                       ? run->max_time : UAM_SCHED_TIME_MAX;
        int r = uam_link_node_idle(h->links[i], limit, !has_input_fds(h));
        if (r < 0)
            return false;            /* every node is quiet: nothing will ever happen */
        if (r > 0) {
            *skip = 0;
            return true;
        }
    }
    /* Asked to wait for host input alone (the executor gave up on the timers)
     * while timers are armed: the other nodes wait for this one's time to
     * move, so let it. */
    if (timed && ticks == UINT64_MAX && uam_clock_next(seat->clock) != UINT64_MAX) {
        *skip = 0;
        return true;
    }
    if (h->pacing != UAM_PACE_REALTIME) {
        if (ticks != UINT64_MAX) {
            if (++h->idle_skips >= IDLE_POLL_EVERY) {
                h->idle_skips = 0;
                uam_host_poll(h, 0);
            }
            *skip = ticks;           /* deterministic: idle time costs nothing */
            return true;
        }
        if (!input_may_come(h))
            return false;            /* nothing can ever wake the hart */
        uam_host_poll(h, -1);        /* wait for host input */
        *skip = 0;
        return true;
    }

    pacing_start(h, seat);
    uint64_t now_v = uam_clock_now(seat->clock);
    if (ticks == UINT64_MAX && !input_may_come(h))
        return false;
    int timeout = ticks == UINT64_MAX ? 1000 : ms_until(due_ns(h, now_v + ticks));
    uam_host_poll(h, timeout);
    /* Advance virtual time by the host time that passed, up to the next event. */
    uint64_t hv = host_virtual_now(h);
    uint64_t passed = hv > now_v ? hv - now_v : 0;
    *skip = passed < ticks ? passed : ticks;
    return true;
}

uam_status uam_host_attach(uam_host *h, uam_world *w)
{
    if (h->world == w && w)
        return UAM_OK;
    uam_status st = uam_world_take_host(w, h, host_world_gone);
    if (st != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "host", "attaching the host loop: %s",
                st == UAM_ERR_EXISTS ? "the world has another host loop attached"
                                     : "the world is not sealed (uam_world_seal)");
        return st;
    }
    host_seat *seats = calloc(uam_world_nmachines(w) ? uam_world_nmachines(w) : 1,
                              sizeof(*seats));
    if (!seats) {
        uam_world_drop_host(w, h);
        return UAM_ERR_NOMEM;
    }
    host_detach(h);
    h->world = w;
    h->seats = seats;
    h->n_seats = uam_world_nmachines(w);
    h->started = false;
    for (unsigned i = 0; i < h->n_seats; i++) {
        uam_machine *m = uam_world_machine(w, i);
        h->seats[i] = (host_seat){ .h = h, .run = uam_machine_run_state(m), .clock = &m->clock };
        uam_run_host bridge = { .poll = bridge_poll, .idle = bridge_idle, .ctx = &h->seats[i],
                                .poll_interval = 1024 };
        uam_run_set_host(h->seats[i].run, &bridge);
    }
    if (h->n_seats > 1)
        uam_world_set_host_wait(w, h, world_wait);
    return UAM_OK;
}
