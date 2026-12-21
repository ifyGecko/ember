/*
 * dtester.c - The determinism tester of REDESIGN 22.10: its reference half (step 9, T0).
 *
 * Rule 9: a run on several host threads gives the state of the run on one. The tester
 * runs worlds built so that the time of every crossing event (a link message, a cross
 * wire's change, a window's access) reaches their guests' state, to pause points
 * t1 < t2 < ... < tk bounded in world time (uam_world_run returned false), and keeps at
 * each a RECORD: the world snapshot's digest (uam_world_snapshot_digest), each machine's
 * own (uam_snapshot_digest of its part), and each machine's EVENT ORDER: how many crossing
 * events its devices took in so far and a hash of them in the order taken, each event
 * (its tick, where it came from, what it carried). A run is compared with the reference
 * point by point; a mismatch names the world, the run, the pause point and the first
 * machine whose digest or event order differs. At the end every link port's late count
 * and every machine's cross wires' (uam_machine_cross_late) must be 0.
 *
 * This half runs on the turn runner only: the reference (the pause points reached in one
 * uam_world_run each), and the runs it must equal, 2.1's promise checked on the way:
 *   repeat     the reference run again
 *   fine       every pause point reached through bounds every 333 ns
 *   random     through 48 bounds drawn from the world's seed
 *   events     through bounds on event ticks and a picosecond either side of them
 *   restored   to the middle pause point, a world snapshot taken, on to the end, restored,
 *              and run again from there (the second half's records again)
 * The threaded half (step 9's T3): the same worlds on the threaded runner, compared with
 * the same reference the same way, at every pause point (the record, not the route, is what
 * a threaded run must give):
 *   threads    a worker a thread group (as many as the host's processors), whole route
 *   two        two workers, the random route
 *   restored   the restored run on the threaded runner
 *   seeds      perturbed schedules (uam_threaded_runner_config.perturb_seed): the workers
 *              and the deal of groups drawn, yields and sleeps of up to 63 us between a
 *              look's steps, turns cut short at random; on the whole and events routes
 * The planted race (`dtester planted`): the runner's test hook takes a machine's queues in
 * before its grants are read (22.3's order reversed), on two workers that step by a token
 * with each other's step between a take-in and its read, so the race bites whatever the
 * host's timing and a seed's run is the same every time (beacons, seed 1, on every host);
 * the tester must find a difference or a late event within its seeds, and the check fails
 * if it does not.
 *
 * The worlds (every machine RV32 on the JIT, the guests' loops of tests/bench/wbench.c):
 *   beacons   sixteen machines on one broadcast bus of the world's hub, ports of 800 to
 *             1550 ns; each one's device sends its guest's word every 700 to 895 ticks and
 *             folds what arrives (with its tick) into a RAM word its guest adds in its loop
 *   wires     eight machines at unlike rates (1 GHz to 100 MHz, some not dividing a
 *             picosecond) whose devices change a line every few hundred ticks; each line
 *             goes by cross wires to the next two machines (1 us), folded likewise
 *   relays    a busy source sends every 4000 ticks to a machine asleep in wfi, whose device
 *             passes it on to a second asleep, then to a busy sink: machines that wait with
 *             nothing armed, woken by messages
 *   windows   b reads and writes through a remote window onto m, which does the same onto
 *             a (a chain), beside two machines exchanging messages with b
 * Not here yet (T4, the tester as a suite): the test boards pair-test and
 * rv32-mips-pair-test with their firmware, machines on cycle clocks.
 *
 *   dtester check          every world's reference, and every run above equal to it; exit 0
 *                          when all are (the unit suite's tester-reference test)
 *   dtester threaded [SEEDS]  the threaded half (SEEDS perturbed seeds a world, default 4:
 *                          the unit suite's tester-threaded test; more in the threads-long
 *                          suite)
 *   dtester planted [SEEDS]   the planted race found (exit 0) within SEEDS seeds a world
 *   dtester ref [WORLD [ROUTE]]  print the records (ROUTE: whole, the reference; fine,
 *                                random or events: the same reached through those bounds)
 */
#define _POSIX_C_SOURCE 200809L
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "queued.h"   /* the -queued build: crossing queues (tests/unit/queued.h) */
#include "uam/clock.h"
#include "uam/device.h"
#include "uam/isa/riscv.h"
#include "uam/link.h"
#include "uam/machine.h"
#include "uam/snapshot.h"
#include "uam/space.h"
#include "uam/state.h"
#include "uam/wire.h"
#include "uam/world.h"

/* The runner's test hook (src/include/uam/machine_core.h; the library's own symbol). */
void uam_world_threaded_test_hooks(uam_world *w, unsigned hooks);
#define DT_TAKE_IN_FIRST 1u

#define DT_MACHINES 16
#define DT_POINTS   8

static void die(const char *what)
{
    fprintf(stderr, "dtester: %s\n", what);
    exit(2);
}

static uint64_t fnv(uint64_t h, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++, v >>= 8)
        h = (h ^ (v & 0xFF)) * UINT64_C(0x100000001B3);
    return h;
}

static uint64_t xs(uint64_t *s)   /* xorshift64 */
{
    uint64_t x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *s = x;
}

/* ---- guests ------------------------------------------------------------------------------ */

enum { X0 = 0, T0 = 5, T1 = 6, S1 = 9, S2 = 18, S3 = 19 };

static uint32_t rv_i(unsigned op, unsigned f3, unsigned rd, unsigned rs1, int imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}
static uint32_t rv_s(unsigned rs2, unsigned rs1, int imm)
{
    uint32_t u = (uint32_t)imm;
    return (u >> 5 & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | 2u << 12 | (u & 0x1F) << 7 | 0x23;
}
static uint32_t rv_b(unsigned f3, unsigned rs1, unsigned rs2, int off)
{
    uint32_t u = (uint32_t)off;
    return (u >> 12 & 1) << 31 | (u >> 5 & 0x3F) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12
           | (u >> 1 & 0xF) << 8 | (u >> 11 & 1) << 7 | 0x63;
}
static uint32_t rv_lui(unsigned rd, uint32_t v) { return (v & 0xFFFFF000u) | rd << 7 | 0x37; }
static uint32_t rv_add(unsigned rd, unsigned rs1, unsigned rs2)
{
    return rs2 << 20 | rs1 << 15 | rd << 7 | 0x33;
}
static uint32_t rv_j(int off)
{
    uint32_t u = (uint32_t)off;
    return (u >> 20 & 1) << 31 | (u >> 1 & 0x3FF) << 21 | (u >> 11 & 1) << 20
           | (u >> 12 & 0xFF) << 12 | 0x6F;
}

#define CODE   0x1000u
#define WORD   0x8000u     /* the guest's word */
#define FOLD   0x8100u     /* what arrived, folded by the device */
#define WINDOW 0x20000000u

typedef enum { G_BUSY, G_FOLD, G_WAIT, G_WINDOW } guest;

static void put_guest(uam_machine *m, guest g)
{
    uint32_t p[10];
    size_t n = 0;
    switch (g) {
    case G_BUSY:     /* addi t0,t0,1; addi t1,t1,3; xor t2,t0,t1; bne t0,x0,loop */
        p[n++] = rv_i(0x13, 0, T0, T0, 1);
        p[n++] = rv_i(0x13, 0, T1, T1, 3);
        p[n++] = 0x0062c3b3u;
        p[n++] = rv_b(1, T0, X0, -12);
        break;
    case G_FOLD:     /* lui s1,WORD; loop: lw t1,FOLD; add s2,s2,t1; addi t0,t0,1; sw s2,WORD; j */
        p[n++] = rv_lui(S1, WORD);
        p[n++] = rv_i(0x03, 2, T1, S1, FOLD - WORD);
        p[n++] = rv_add(S2, S2, T1);
        p[n++] = rv_i(0x13, 0, T0, T0, 1);
        p[n++] = rv_s(S2, S1, 0);
        p[n++] = rv_j(-16);
        break;
    case G_WAIT:     /* wfi; j .-4: no interrupt is enabled, it waits for ever */
        p[n++] = 0x10500073u;
        p[n++] = 0xFFDFF06Fu;
        break;
    case G_WINDOW:   /* lui s1,WINDOW; lui s3,WORD; loop: lw t1,0x100(s1); addi t1,t1,1;
                      * sw t1,0x100(s1); lw t0,FOLD; add s2,s2,t1; add s2,s2,t0; sw s2,WORD;
                      * j loop: a load and a store through the window every eight */
        p[n++] = rv_lui(S1, WINDOW);
        p[n++] = rv_lui(S3, WORD);
        p[n++] = rv_i(0x03, 2, T1, S1, 0x100);
        p[n++] = rv_i(0x13, 0, T1, T1, 1);
        p[n++] = rv_s(T1, S1, 0x100);
        p[n++] = rv_i(0x03, 2, T0, S3, FOLD - WORD);
        p[n++] = rv_add(S2, S2, T1);
        p[n++] = rv_add(S2, S2, T0);
        p[n++] = rv_s(S2, S3, 0);
        p[n++] = rv_j(-28);
        break;
    }
    if (uam_space_load_bytes(uam_machine_space(m), CODE, p, n * 4) != UAM_OK)
        die("cannot place the code");
}

/* ---- the devices: send, change, pass on, and record what arrives ------------------------ */

typedef struct dtdev {
    uam_device     dev;
    uam_machine   *m;
    uam_clock     *clock;
    uam_space     *space;
    uam_link_port *port, *fwd;      /* fwd: a relay's onward port */
    uam_signal     out;
    uam_timer      t;
    unsigned       id;
    uint64_t       period;          /* 0: sends nothing of its own */
    uint32_t       fold;
    uint64_t       events, order;   /* the event order: a count and a hash */
} dtdev;

static void take(dtdev *d, uint64_t from, uint64_t seq, uint64_t value)
{
    const uint64_t now = uam_clock_now(d->clock);
    d->events++;
    d->order = fnv(fnv(fnv(fnv(d->order, now), from), seq), value);
    d->fold = (d->fold * 0x9E3779B1u) ^ (uint32_t)(value + now);
    uam_space_write(d->space, FOLD, 4, 0, d->fold);
}

static void dt_tick(void *ctx)
{
    dtdev *d = ctx;
    if (d->port) {
        uint64_t v = 0;
        uam_space_read(d->space, WORD, 4, 0, &v);
        const uint8_t f[8] = { (uint8_t)d->id, (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
                               (uint8_t)(v >> 24), 0, 0, 0 };
        uam_link_send(d->port, 0, 0, UAM_LINK_DATA, f, sizeof(f));
    } else {
        uam_signal_set(&d->out, !d->out.level);
    }
    uam_clock_arm(d->clock, &d->t, uam_clock_now(d->clock) + d->period);
}

static bool dt_can(void *ctx) { (void)ctx; return true; }

static _Atomic uint64_t late_msgs;   /* messages delivered flagged late (any worker) */

static void dt_rx(void *ctx, const uam_link_msg *msg)
{
    dtdev *d = ctx;
    uint64_t v = 0;
    memcpy(&v, msg->data, msg->len < 8 ? msg->len : 8);
    if (msg->flags & UAM_LINK_F_LATE)
        atomic_fetch_add_explicit(&late_msgs, 1, memory_order_relaxed);
    take(d, msg->src, msg->seq, v);
    if (d->fwd)   /* a relay passes it on, with its own mark */
        uam_link_send(d->fwd, 0, 0, UAM_LINK_DATA, msg->data, msg->len);
}

static void dt_in(void *ctx, unsigned input, int level)
{
    dtdev *d = ctx;
    if (uam_world_sealed(uam_machine_world(d->m)))   /* sealing hands an input its level */
        take(d, input, 0, (uint64_t)level);
}

static void dt_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    dtdev *d = UAM_CONTAINER_OF(uam_device_of(brick), dtdev, dev);
    if (d->period)
        uam_clock_arm(d->clock, &d->t, uam_clock_now(d->clock) + d->period);
}

static void dt_destroy(uam_brick *brick)
{
    dtdev *d = UAM_CONTAINER_OF(uam_device_of(brick), dtdev, dev);
    uam_clock_cancel(d->clock, &d->t);
}

/* Its state: the timer, the fold, its line's level and its event order (count and hash),
 * so that a world snapshot holds the event order too and a restore puts it back. */
static void dt_save(uam_brick *brick, uam_state_writer *w)
{
    dtdev *d = UAM_CONTAINER_OF(uam_device_of(brick), dtdev, dev);
    uam_state_put_timer(w, &d->t);
    uam_state_put_u32(w, d->fold);
    uam_state_put_u32(w, (uint32_t)d->out.level);
    uam_state_put_u64(w, d->events);
    uam_state_put_u64(w, d->order);
}

static void dt_restore(uam_brick *brick, uam_state_reader *r)
{
    dtdev *d = UAM_CONTAINER_OF(uam_device_of(brick), dtdev, dev);
    uam_state_get_timer(r, &d->t);
    d->fold = uam_state_get_u32(r);
    d->out.level = (int)uam_state_get_u32(r);
    d->events = uam_state_get_u64(r);
    d->order = uam_state_get_u64(r);
}

static const uam_device_ops dt_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "dtester-dev", .save = dt_save,
               .restore = dt_restore, .reset = dt_reset, .destroy = dt_destroy },
};

/* ---- the worlds ---------------------------------------------------------------------------- */

typedef struct dt_world {
    uam_world *w;
    unsigned   n;
    dtdev     *dev[DT_MACHINES];          /* NULL: a machine without one */
} dt_world;

typedef struct dt_spec {
    const char *name;
    void      (*build)(dt_world *dw);      /* before sealing */
    void      (*ready)(dt_world *dw);      /* after sealing: the guests */
    uint64_t    end;                       /* world time of the last pause point, ps */
    uint64_t    seed;
    uint64_t  (*event_time)(uint64_t *seed);   /* a world time some event happens at */
} dt_spec;

static uam_machine *dt_machine(dt_world *dw, uint64_t hz)
{
    char name[8];
    snprintf(name, sizeof(name), "m%u", dw->n);
    uam_machine *m = uam_machine_new(dw->w, name);
    if (!m || uam_machine_add_harts(m, &uam_isa_rv32, 1) != UAM_OK
        || uam_space_map_ram(uam_machine_space(m), "ram", 0, 1u << 16) != UAM_OK
        || uam_clock_set_hz(uam_machine_clock(m), hz) != UAM_OK)
        die("cannot make a machine");
    uam_machine_set_reset_pc(m, CODE);
    dw->dev[dw->n++] = NULL;
    return m;
}

static dtdev *dt_device(dt_world *dw, uam_machine *m, uint64_t period)
{
    dtdev *d = uam_device_new(m, "dev", sizeof(*d), &dt_ops);
    if (!d)
        die("cannot make a device");
    d->m = m;
    d->clock = uam_machine_clock(m);
    d->space = uam_machine_space(m);
    d->period = period;
    d->id = dw->n - 1;
    d->order = UINT64_C(0xCBF29CE484222325);
    uam_timer_init(&d->t, dt_tick, d);
    dw->dev[dw->n - 1] = d;
    return d;
}

static uam_link_port *dt_port(dtdev *d, const char *name, const char *bus, uint64_t lat_ps)
{
    uam_link_port *p = uam_machine_add_link_port(d->m, name, bus, lat_ps);
    if (!p)
        die("cannot add a link port");
    uam_link_port_set_frontend(p, dt_can, dt_rx, NULL, d);
    return p;
}

/* beacons */
#define B_N 16
static void beacons_build(dt_world *dw)
{
    for (unsigned i = 0; i < B_N; i++) {
        uam_machine *m = dt_machine(dw, 1000000000u);
        dtdev *d = dt_device(dw, m, 700 + 13 * i);
        d->port = dt_port(d, "net", "bus", (800 + 50 * i) * 1000);
    }
}
static void fold_all(dt_world *dw)
{
    for (unsigned i = 0; i < dw->n; i++)
        put_guest(uam_world_machine(dw->w, i), G_FOLD);
}
static uint64_t beacons_event(uint64_t *s)   /* machine j's k-th message reaching the bus */
{
    const unsigned j = (unsigned)(xs(s) % B_N);
    const uint64_t k = 1 + xs(s) % 600;
    return (k * (700 + 13 * j) + 800 + 50 * j) * 1000;
}

/* wires: eight rates, the line of machine i to machines i+1 and i+2 */
#define W_N 8
static const uint64_t w_hz[W_N] = { 1000000000u, 500000000u, 300000000u, 250000000u,
                                    700000000u, 125000000u, 100000000u, 800000000u };
static void wires_build(dt_world *dw)
{
    for (unsigned i = 0; i < W_N; i++) {
        uam_machine *m = dt_machine(dw, w_hz[i]);
        dtdev *d = dt_device(dw, m, 150 + 37 * i);
        uam_signal_init(&d->out);
        uam_line_out(&d->dev.brick, "out", &d->out);
        uam_line_in(&d->dev.brick, "in0", dt_in, d, 0);
        uam_line_in(&d->dev.brick, "in1", dt_in, d, 1);
    }
    for (unsigned i = 0; i < W_N; i++)
        for (unsigned k = 1; k <= 2; k++) {
            char out[24], in[24];
            snprintf(out, sizeof(out), "m%u/dev:out", i);
            snprintf(in, sizeof(in), "m%u/dev:in%u", (i + k) % W_N, k - 1);
            if (uam_wire_cross_named(dw->w, out, in, 1000000) != UAM_OK)
                die("cannot draw a cross wire");
        }
}
static uint64_t wires_event(uint64_t *s)   /* a change of machine j at machine j+1's tick */
{
    const unsigned j = (unsigned)(xs(s) % W_N), r = (j + 1) % W_N;
    const uint64_t sent = (1 + xs(s) % 400) * (150 + 37 * j);          /* j's ticks */
    const uint64_t due = sent * 1000000000000u / w_hz[j] + 1000000;     /* world time */
    const uint64_t tick = (due * w_hz[r] + 999999999999u) / 1000000000000u;
    return tick * 1000000000000u / w_hz[r];
}

/* relays: s (busy, sends) -> r1 (asleep) -> r2 (asleep) -> c (busy, folds) */
static void relays_build(dt_world *dw)
{
    dtdev *s = dt_device(dw, dt_machine(dw, 1000000000u), 4000);
    dtdev *r1 = dt_device(dw, dt_machine(dw, 1000000000u), 0);
    dtdev *r2 = dt_device(dw, dt_machine(dw, 500000000u), 0);
    dtdev *c = dt_device(dw, dt_machine(dw, 1000000000u), 0);
    s->port = dt_port(s, "x", "x", 1200000);
    dt_port(r1, "x", "x", 1200000);
    r1->fwd = dt_port(r1, "y", "y", 700000);
    dt_port(r2, "y", "y", 700000);
    r2->fwd = dt_port(r2, "z", "z", 400000);
    dt_port(c, "z", "z", 400000);
}
static void relays_ready(dt_world *dw)
{
    put_guest(uam_world_machine(dw->w, 0), G_FOLD);
    put_guest(uam_world_machine(dw->w, 1), G_WAIT);
    put_guest(uam_world_machine(dw->w, 2), G_WAIT);
    put_guest(uam_world_machine(dw->w, 3), G_FOLD);
}
static uint64_t relays_event(uint64_t *s)
{
    const uint64_t k = 1 + xs(s) % 200;
    static const uint64_t hop[3] = { 1200000, 1900000, 2300000 };
    return k * 4000000 + hop[xs(s) % 3];
}

/* windows: b reads m through a window, m reads a; p and q exchange messages with b */
static void windows_build(dt_world *dw)
{
    uam_machine *a = dt_machine(dw, 1000000000u);
    uam_machine *m = dt_machine(dw, 1000000000u);
    uam_machine *b = dt_machine(dw, 1000000000u);
    dtdev *db = dt_device(dw, b, 1100);
    db->port = dt_port(db, "net", "bus", 1500000);
    for (unsigned k = 0; k < 2; k++) {
        dtdev *d = dt_device(dw, dt_machine(dw, 1000000000u), 800 + 300 * k);
        d->port = dt_port(d, "net", "bus", 1500000 + 500000 * k);
    }
    if (uam_space_map_remote(uam_machine_space(b), "window", WINDOW, 0x1000, uam_machine_space(m),
                             0x4000, NULL) != UAM_OK
        || uam_space_map_remote(uam_machine_space(m), "window", WINDOW, 0x1000,
                                uam_machine_space(a), 0x4000, NULL) != UAM_OK)
        die("cannot map the windows");
}
static void windows_ready(dt_world *dw)
{
    put_guest(uam_world_machine(dw->w, 0), G_BUSY);
    put_guest(uam_world_machine(dw->w, 1), G_WINDOW);
    put_guest(uam_world_machine(dw->w, 2), G_WINDOW);
    put_guest(uam_world_machine(dw->w, 3), G_FOLD);
    put_guest(uam_world_machine(dw->w, 4), G_FOLD);
}
static uint64_t windows_event(uint64_t *s)
{
    static const uint64_t per[3] = { 1100, 800, 1100 }, lat[3] = { 1500000, 1500000, 2000000 };
    const unsigned j = (unsigned)(xs(s) % 3);
    return (1 + xs(s) % 500) * per[j] * 1000 + lat[j];
}

static const dt_spec worlds[] = {
    { "beacons", beacons_build, fold_all, 600000000, 0x9E3779B97F4A7C15u, beacons_event },
    { "wires", wires_build, fold_all, 600000000, 0xD1B54A32D192ED03u, wires_event },
    { "relays", relays_build, relays_ready, 900000000, 0xA0761D6478BD642Fu, relays_event },
    { "windows", windows_build, windows_ready, 500000000, 0xE7037ED1A0B428DBu, windows_event },
};

/* ---- records ------------------------------------------------------------------------------- */

typedef struct dt_point {
    uint64_t time;                                   /* the pause point, world time in ps */
    uint64_t digest;                                 /* the world snapshot's */
    uint64_t mdigest[DT_MACHINES];                   /* each machine's part */
    uint64_t events[DT_MACHINES], order[DT_MACHINES];   /* each machine's event order */
} dt_point;

typedef struct dt_record {
    unsigned n, k;                                   /* machines, pause points */
    dt_point pt[DT_POINTS];
    uint64_t late;          /* link ports' and cross wires' late counts at the end */
    unsigned workers;       /* the threaded runner's (1: the turn runner) */
} dt_record;

/* The pause points of spec: DT_POINTS times in (0, end], half drawn on event times, half
 * anywhere, sorted and distinct, the last `end`. */
static void dt_points(const dt_spec *spec, uint64_t *t)
{
    uint64_t s = spec->seed;
    unsigned k = 0;
    while (k < DT_POINTS - 1) {
        uint64_t v = k & 1 ? spec->event_time(&s) : 1 + xs(&s) % spec->end;
        if (v == 0 || v >= spec->end)
            continue;
        bool had = false;
        for (unsigned i = 0; i < k; i++)
            had |= t[i] == v;
        if (!had)
            t[k++] = v;
    }
    t[k++] = spec->end;
    for (unsigned a = 1; a < k; a++)
        for (unsigned b = a; b > 0 && t[b - 1] > t[b]; b--) {
            uint64_t x = t[b];
            t[b] = t[b - 1];
            t[b - 1] = x;
        }
}

static void dt_note(dt_world *dw, dt_point *p, uint64_t time)
{
    uam_world_snapshot *ws = NULL;
    if (uam_world_snapshot_take(dw->w, &ws) != UAM_OK)
        die("no world snapshot");
    p->time = time;
    p->digest = uam_world_snapshot_digest(ws);
    for (unsigned i = 0; i < dw->n; i++) {
        p->mdigest[i] = uam_snapshot_digest(uam_world_snapshot_machine(ws, i));
        p->events[i] = dw->dev[i] ? dw->dev[i]->events : 0;
        p->order[i] = dw->dev[i] ? dw->dev[i]->order : 0;
    }
    uam_world_snapshot_forget(dw->w, ws);
    uam_world_snapshot_free(ws);
}

/* A run's route: the bounds of its uam_world_run calls (the pause points among them). */
typedef enum { R_WHOLE, R_FINE, R_RANDOM, R_EVENTS } route;

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static size_t dt_route(const dt_spec *spec, const uint64_t *pts, route r, uint64_t **out)
{
    size_t cap = DT_POINTS + 4096, n = 0;
    uint64_t *b = malloc(cap * sizeof(*b)), s = spec->seed ^ 0x5DEECE66Du;
    if (!b)
        die("out of memory");
    for (unsigned i = 0; i < DT_POINTS; i++)
        b[n++] = pts[i];
    switch (r) {
    case R_WHOLE:
        break;
    case R_FINE:
        for (uint64_t t = 333000; t < spec->end; t += 333000) {
            if (n == cap && !(b = realloc(b, (cap *= 2) * sizeof(*b))))
                die("out of memory");
            b[n++] = t;
        }
        break;
    case R_RANDOM:
        for (unsigned i = 0; i < 48; i++)
            b[n++] = 1 + xs(&s) % spec->end;
        break;
    case R_EVENTS:
        for (unsigned i = 0; i < 64; i++) {
            uint64_t t = spec->event_time(&s);
            b[n++] = t;
            b[n++] = t - 1;
            b[n++] = t + 1;
        }
        break;
    }
    qsort(b, n, sizeof(*b), cmp_u64);
    size_t m = 0;
    for (size_t i = 0; i < n; i++)
        if (b[i] && b[i] <= spec->end && (!m || b[m - 1] != b[i]))
            b[m++] = b[i];
    *out = b;
    return m;
}

/*
 * Run spec's world to its pause points, through the bounds of `r`, recording at each. The
 * runner is the turn runner, or with `thr` the threaded runner (`hooks`: its test hooks).
 * `restored`: at the
 * middle pause point take a world snapshot, run on to the end, restore it and run the
 * second half again (rec then holds the second half's records from the second run; the
 * devices' event orders come back with the snapshot, which holds them).
 */
static void dt_run_on(const dt_spec *spec, route r, bool restored, dt_record *rec,
                      const uam_threaded_runner_config *thr, unsigned hooks)
{
    uint64_t pts[DT_POINTS], *bounds;
    dt_points(spec, pts);
    const size_t nb = dt_route(spec, pts, r, &bounds);
    dt_world dw = { .w = uam_world_new() };
    spec->build(&dw);
    if (thr) {
        if (!uam_world_add_threaded_runner(dw.w, "runner", thr))
            die("cannot place the threaded runner");
        uam_world_threaded_test_hooks(dw.w, hooks);
    }
    if (uam_world_seal(dw.w) != UAM_OK)
        die(uam_world_fit_error(dw.w) ? uam_world_fit_error(dw.w) : "sealing failed");
    spec->ready(&dw);
    for (unsigned i = 0; i < dw.n; i++)
        uam_machine_set_jit(uam_world_machine(dw.w, i), true);
    memset(rec, 0, sizeof(*rec));
    rec->n = dw.n;
    rec->k = DT_POINTS;
    const unsigned mid = DT_POINTS / 2;
    uam_world_snapshot *ws = NULL;
    for (int pass = 0; pass < (restored ? 2 : 1); pass++) {
        unsigned p = pass ? mid + 1 : 0;
        for (size_t i = 0; i < nb; i++) {
            if (pass && bounds[i] <= pts[mid])
                continue;
            if (uam_world_run(dw.w, bounds[i]))
                die("a world ended before its bound");
            if (p < DT_POINTS && bounds[i] == pts[p]) {
                dt_note(&dw, &rec->pt[p], pts[p]);
                if (restored && !pass && p == mid && uam_world_snapshot_take(dw.w, &ws) != UAM_OK)
                    die("no world snapshot");
                p++;
            }
        }
        if (restored && !pass && uam_world_snapshot_restore(dw.w, ws) != UAM_OK)
            die("no restore");
    }
    for (unsigned i = 0; i < dw.n; i++) {
        if (dw.dev[i]) {
            if (dw.dev[i]->port)
                rec->late += uam_link_port_stats(dw.dev[i]->port)->late;
            if (dw.dev[i]->fwd)
                rec->late += uam_link_port_stats(dw.dev[i]->fwd)->late;
        }
        rec->late += uam_machine_cross_late(uam_world_machine(dw.w, i));   /* cross wires' */
    }
    if (ws) {
        uam_world_snapshot_forget(dw.w, ws);
        uam_world_snapshot_free(ws);
    }
    rec->workers = thr ? uam_world_workers(dw.w) : 1;
    uam_world_free(dw.w);
    free(bounds);
}

static void dt_run(const dt_spec *spec, route r, bool restored, dt_record *rec)
{
    dt_run_on(spec, r, restored, rec, NULL, 0);
}

/* Equal records, or the first difference into why. */
static bool dt_equal(const dt_record *a, const dt_record *b, char *why, size_t n)
{
    for (unsigned p = 0; p < a->k; p++) {
        const dt_point *x = &a->pt[p], *y = &b->pt[p];
        if (x->time != y->time) {
            snprintf(why, n, "pause point %u: at %llu ps, not %llu", p,
                     (unsigned long long)y->time, (unsigned long long)x->time);
            return false;
        }
        for (unsigned i = 0; i < a->n; i++)
            if (x->mdigest[i] != y->mdigest[i] || x->events[i] != y->events[i]
                || x->order[i] != y->order[i]) {
                snprintf(why, n, "pause point %u (%llu ps): machine m%u first differs: digest "
                         "%016llx not %016llx, %llu events not %llu, order %016llx not %016llx",
                         p, (unsigned long long)x->time, i, (unsigned long long)y->mdigest[i],
                         (unsigned long long)x->mdigest[i], (unsigned long long)y->events[i],
                         (unsigned long long)x->events[i], (unsigned long long)y->order[i],
                         (unsigned long long)x->order[i]);
                return false;
            }
        if (x->digest != y->digest) {
            snprintf(why, n, "pause point %u (%llu ps): the world's digest %016llx not %016llx "
                     "(every machine's equal: the world's own state)", p,
                     (unsigned long long)x->time, (unsigned long long)y->digest,
                     (unsigned long long)x->digest);
            return false;
        }
    }
    return true;
}

static void dt_print(const dt_spec *spec, const dt_record *r)
{
    for (unsigned p = 0; p < r->k; p++) {
        uint64_t ev = 0, ord = UINT64_C(0xCBF29CE484222325);
        for (unsigned i = 0; i < r->n; i++) {
            ev += r->pt[p].events[i];
            ord = fnv(ord, r->pt[p].order[i]);
        }
        printf("ref: %s point %u time=%llu digest=%016llx events=%llu orders=%016llx\n",
               spec->name, p, (unsigned long long)r->pt[p].time,
               (unsigned long long)r->pt[p].digest, (unsigned long long)ev,
               (unsigned long long)ord);
    }
    printf("ref: %s machines=%u late=%llu\n", spec->name, r->n, (unsigned long long)r->late);
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static int check(void)
{
    static const struct { route r; bool restored; const char *name; } runs[] = {
        { R_WHOLE, false, "repeat" }, { R_FINE, false, "fine" }, { R_RANDOM, false, "random" },
        { R_EVENTS, false, "events" }, { R_WHOLE, true, "restored" },
    };
    int bad = 0;
    for (unsigned w = 0; w < sizeof(worlds) / sizeof(worlds[0]); w++) {
        const double t0 = now_s();
        dt_record ref, got;
        atomic_store(&late_msgs, 0);
        dt_run(&worlds[w], R_WHOLE, false, &ref);
        uint64_t events = 0;
        for (unsigned i = 0; i < ref.n; i++)
            events += ref.pt[DT_POINTS - 1].events[i];
        bool ok = ref.late == 0 && events > 0;
        if (!ok)
            printf("dtester: %s: the reference: %llu late, %llu events\n", worlds[w].name,
                   (unsigned long long)ref.late, (unsigned long long)events);
        for (unsigned k = 0; k < sizeof(runs) / sizeof(runs[0]); k++) {
            char why[400];
            dt_run(&worlds[w], runs[k].r, runs[k].restored, &got);
            if (!dt_equal(&ref, &got, why, sizeof(why))) {
                printf("dtester: %s, %s run: %s\n", worlds[w].name, runs[k].name, why);
                ok = false;
            }
            if (got.late) {
                printf("dtester: %s, %s run: %llu late events\n", worlds[w].name, runs[k].name,
                       (unsigned long long)got.late);
                ok = false;
            }
        }
        ok = ok && atomic_load(&late_msgs) == 0;
        printf("dtester: %s: %u machines, %u pause points, %llu events, digest %016llx at "
               "the last, %zu runs compared with the reference: %s (%.2f s)\n", worlds[w].name,
               ref.n, ref.k, (unsigned long long)events,
               (unsigned long long)ref.pt[DT_POINTS - 1].digest,
               sizeof(runs) / sizeof(runs[0]), ok ? "ok" : "DIFFERS", now_s() - t0);
        bad |= !ok;
    }
    printf("dtester: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}

/* One threaded run compared with the reference: true when equal with nothing late. */
static bool dt_compare(const dt_spec *spec, const dt_record *ref, route r, bool restored,
                       const uam_threaded_runner_config *cfg, unsigned hooks, const char *what,
                       bool quiet)
{
    dt_record got;
    char why[400];
    atomic_store(&late_msgs, 0);
    dt_run_on(spec, r, restored, &got, cfg, hooks);
    const uint64_t late = got.late + atomic_load(&late_msgs);
    const bool eq = dt_equal(ref, &got, why, sizeof(why));
    if (!quiet && !eq)
        printf("dtester: %s, %s (%u workers): %s\n", spec->name, what, got.workers, why);
    if (!quiet && late)
        printf("dtester: %s, %s (%u workers): %llu late events\n", spec->name, what,
               got.workers, (unsigned long long)late);
    return eq && !late;
}

static int threaded(unsigned seeds)
{
    int bad = 0;
    for (unsigned w = 0; w < sizeof(worlds) / sizeof(worlds[0]); w++) {
        const dt_spec *spec = &worlds[w];
        const double t0 = now_s();
        dt_record ref;
        dt_run(spec, R_WHOLE, false, &ref);
        unsigned runs = 0;
        bool ok = true;
        const uam_threaded_runner_config all = { 0 }, two = { .threads = 2 };
        ok &= dt_compare(spec, &ref, R_WHOLE, false, &all, 0, "threads run", false), runs++;
        ok &= dt_compare(spec, &ref, R_RANDOM, false, &two, 0, "two-worker run", false), runs++;
        ok &= dt_compare(spec, &ref, R_WHOLE, true, &all, 0, "restored run", false), runs++;
        for (unsigned s = 0; s < seeds; s++) {
            const uam_threaded_runner_config c = { .perturb_seed = spec->seed + 7919u * (s + 1) };
            char what[48];
            snprintf(what, sizeof(what), "seed %u run", s);
            ok &= dt_compare(spec, &ref, s & 1 ? R_EVENTS : R_WHOLE, false, &c, 0, what, false);
            runs++;
        }
        printf("dtester: %s threaded: %u runs compared with the reference: %s (%.2f s)\n",
               spec->name, runs, ok ? "ok" : "DIFFERS", now_s() - t0);
        bad |= !ok;
    }
    printf("dtester: threaded %s\n", bad ? "FAIL" : "PASS");
    return bad;
}

/* The planted race: some seed of some world must show it. */
static int planted(unsigned seeds)
{
    for (unsigned w = 0; w < sizeof(worlds) / sizeof(worlds[0]); w++) {
        const dt_spec *spec = &worlds[w];
        dt_record ref;
        dt_run(spec, R_WHOLE, false, &ref);
        for (unsigned s = 0; s < seeds; s++) {
            const uam_threaded_runner_config c = { .threads = 2,
                                                   .perturb_seed = spec->seed + 104729u * (s + 1) };
            if (!dt_compare(spec, &ref, R_WHOLE, false, &c, DT_TAKE_IN_FIRST, "planted", true)) {
                printf("dtester: the planted race (queues taken in before the grants are read) "
                       "found: world %s, seed %u\n", spec->name, s);
                printf("dtester: planted PASS\n");
                return 0;
            }
        }
    }
    printf("dtester: the planted race was not found in %u seeds a world\ndtester: planted "
           "FAIL\n", seeds);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "check"))
        return check();
    if (argc >= 2 && !strcmp(argv[1], "threaded"))
        return threaded(argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 4);
    if (argc >= 2 && !strcmp(argv[1], "planted"))
        return planted(argc > 2 ? (unsigned)strtoul(argv[2], NULL, 0) : 16);
    if (argc >= 2 && !strcmp(argv[1], "ref")) {
        static const char *const routes[] = { "whole", "fine", "random", "events" };
        route r = R_WHOLE;
        while (argc > 3 && strcmp(argv[3], routes[r]) && r < R_EVENTS)
            r++;
        if (argc > 3 && strcmp(argv[3], routes[r])) {
            fprintf(stderr, "dtester: a route is whole, fine, random or events\n");
            return 2;
        }
        for (unsigned w = 0; w < sizeof(worlds) / sizeof(worlds[0]); w++) {
            if (argc > 2 && strcmp(argv[2], worlds[w].name))
                continue;
            dt_record ref;
            dt_run(&worlds[w], r, false, &ref);
            dt_print(&worlds[w], &ref);
        }
        return 0;
    }
    fprintf(stderr, "usage: dtester check | threaded [SEEDS] | planted [SEEDS] | ref [WORLD "
            "[ROUTE]] (see tests/threads/dtester.c)\n");
    return 2;
}
