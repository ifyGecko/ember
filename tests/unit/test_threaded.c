/*
 * test_threaded.c - The threaded runner (world.h, REDESIGN 22.12, step 9's T3).
 *
 * The world tests run again on it (tests/unit/threaded.h: the `-threaded` tests) for the
 * turn runner's shapes; this test has what is the threaded runner's own:
 *   workers    a world of six machines (messages on one bus, cross wires in a ring at
 *              unlike rates, one machine with no edge, one asleep woken by messages) on 1
 *              to 6 workers and on perturbed schedules: at every pause point the turn
 *              runner's world digest
 *   groups     group_below: machines joined by a fast edge share a group (and so a worker),
 *              the result the same; a window chain is one group; a machine asleep woken by
 *              a mate of its group
 *   takeback   a machine that parks while a message is already queued to it takes its park
 *              back: no reader may take it asleep meanwhile (T4b: one did, and the machine
 *              after it ran past what it passed on, late)
 *   cuts       a run cut at many bounds: one run's result
 *   first      UAM_WORLD_END_FIRST: the first stop in world time ends the run, the machines
 *              behind it stand at its time, those ahead are marked (uam_world_ahead) and a
 *              world snapshot there is refused naming them; run on, a mark goes once a
 *              run's bound reaches its machine
 *   stop       uam_world_stop from another thread and from a signal handler: the run
 *              returns stopped, and run on gives the uninterrupted result
 *   stop_one   the same from another thread at drawn times on a world that runs on one
 *              worker (threads 1, one thread group, one machine): prompt, nothing left
 *              standing, run on the turn runner's result
 *   snapshots  a world snapshot at a pause point on either runner is the other's, and each
 *              restores into a world of the other runner, which runs on to the same end
 *   refusals   threads above the processors, an arbitrated bus, a live backend at sealing;
 *              the fuzz harness, the monitor, the gdb stub, the host loop and the tools'
 *              calls on a threaded world: each refused, naming the runner and the other
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "uam/chardev.h"
#include "uam/device.h"
#include "uam/fuzz.h"
#include "uam/gdbstub.h"
#include "uam/host.h"
#include "uam/isa/riscv.h"
#include "uam/link.h"
#include "uam/machine.h"
#include "uam/monitor.h"
#include "uam/snapshot.h"
#include "uam/space.h"
#include "uam/state.h"
#include "uam/dev/uart16550.h"
#include "uam/wire.h"
#include "uam/world.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

static FILE *log_file;
static int saved_stderr;

static void log_capture(void)
{
    fflush(stderr);
    log_file = tmpfile();
    saved_stderr = dup(2);
    dup2(fileno(log_file), 2);
}

static const char *log_release(void)
{
    static char buf[8192];
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    size_t n = fread(buf, 1, sizeof(buf) - 1, log_file);
    buf[n] = 0;
    fclose(log_file);
    return buf;
}

/* ---- guests and devices ------------------------------------------------------------------ */

enum { X0 = 0, T0 = 5, T1 = 6, S1 = 9, S2 = 18 };
#define CODE 0x1000u
#define WORD 0x8000u
#define FOLD 0x8100u
#define WINDOW 0x20000000u

static uint32_t rv_i(unsigned op, unsigned f3, unsigned rd, unsigned rs1, int imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}
static uint32_t rv_s(unsigned rs2, unsigned rs1, int imm)
{
    uint32_t u = (uint32_t)imm;
    return (u >> 5 & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | 2u << 12 | (u & 0x1F) << 7 | 0x23;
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

/* The folding loop (what arrived reaches the guest's word), or asleep in wfi. */
static void put_guest(uam_machine *m, bool wait)
{
    uint32_t p[6];
    size_t n = 0;
    if (wait) {
        p[n++] = 0x10500073u;   /* wfi; j .-4 */
        p[n++] = 0xFFDFF06Fu;
    } else {
        p[n++] = rv_lui(S1, WORD);
        p[n++] = rv_i(0x03, 2, T1, S1, FOLD - WORD);
        p[n++] = rv_add(S2, S2, T1);
        p[n++] = rv_i(0x13, 0, T0, T0, 1);
        p[n++] = rv_s(S2, S1, 0);
        p[n++] = rv_j(-16);
    }
    uam_space_load_bytes(uam_machine_space(m), CODE, p, n * 4);
}

typedef struct tdev {
    uam_device     dev;
    uam_machine   *m;
    uam_clock     *clock;
    uam_space     *space;
    uam_link_port *port, *fwd;
    uam_signal     out;
    uam_timer      t;
    uint64_t       period, stop_at;
    uint32_t       fold;
} tdev;

static void take(tdev *d, uint64_t v)
{
    const uint64_t now = uam_clock_now(d->clock);
    d->fold = (d->fold * 0x9E3779B1u) ^ (uint32_t)(v + now);
    uam_space_write(d->space, FOLD, 4, 0, d->fold);
}

static void one_meet(tdev *d, uint64_t now);   /* (test_stop_one) */

static void d_tick(void *ctx)
{
    tdev *d = ctx;
    const uint64_t now = uam_clock_now(d->clock);
    one_meet(d, now);
    if (d->stop_at && now >= d->stop_at) {
        d->stop_at = 0;
        uam_machine_stop(d->m, 5);
        return;
    }
    if (d->port) {
        uint64_t v = 0;
        uam_space_read(d->space, WORD, 4, 0, &v);
        const uint8_t f[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
        uam_link_send(d->port, 0, 0, UAM_LINK_DATA, f, sizeof(f));
    }
    uam_signal_set(&d->out, !d->out.level);
    uam_clock_arm(d->clock, &d->t, now + d->period);
}

static bool d_can(void *ctx) { (void)ctx; return true; }

static void d_rx(void *ctx, const uam_link_msg *msg)
{
    tdev *d = ctx;
    uint64_t v = 0;
    memcpy(&v, msg->data, msg->len < 8 ? msg->len : 8);
    take(d, v ^ msg->src << 24);
    if (d->fwd)
        uam_link_send(d->fwd, 0, 0, UAM_LINK_DATA, msg->data, msg->len);
}

static void d_in(void *ctx, unsigned input, int level)
{
    tdev *d = ctx;
    if (uam_world_sealed(uam_machine_world(d->m)))
        take(d, 1000u + input * 2 + (unsigned)level);
}

static void d_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    tdev *d = UAM_CONTAINER_OF(uam_device_of(brick), tdev, dev);
    if (d->period)
        uam_clock_arm(d->clock, &d->t, uam_clock_now(d->clock) + d->period);
}

static void d_destroy(uam_brick *brick)
{
    tdev *d = UAM_CONTAINER_OF(uam_device_of(brick), tdev, dev);
    uam_clock_cancel(d->clock, &d->t);
}

static void d_save(uam_brick *brick, uam_state_writer *w)
{
    tdev *d = UAM_CONTAINER_OF(uam_device_of(brick), tdev, dev);
    uam_state_put_timer(w, &d->t);
    uam_state_put_u32(w, d->fold);
    uam_state_put_u32(w, (uint32_t)d->out.level);
    uam_state_put_u64(w, d->stop_at);
}

static void d_restore(uam_brick *brick, uam_state_reader *r)
{
    tdev *d = UAM_CONTAINER_OF(uam_device_of(brick), tdev, dev);
    uam_state_get_timer(r, &d->t);
    d->fold = uam_state_get_u32(r);
    d->out.level = (int)uam_state_get_u32(r);
    d->stop_at = uam_state_get_u64(r);
}

static const uam_device_ops d_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-threaded-dev", .save = d_save,
               .restore = d_restore, .reset = d_reset, .destroy = d_destroy },
};

/* ---- the world ------------------------------------------------------------------------------ */

#define NM 6
typedef struct tw {
    uam_world *w;
    tdev      *d[NM];
    unsigned   n;
} tw;

static uam_machine *mk(tw *x, uint64_t hz, uint64_t period)
{
    char name[8];
    snprintf(name, sizeof(name), "m%u", x->n);
    uam_machine *m = uam_machine_new(x->w, name);
    if (!m || uam_machine_add_harts(m, &uam_isa_rv32, 1) != UAM_OK
        || uam_space_map_ram(uam_machine_space(m), "ram", 0, 1u << 16) != UAM_OK
        || uam_clock_set_hz(uam_machine_clock(m), hz) != UAM_OK) {
        fprintf(stderr, "test_threaded: cannot make a machine\n");
        exit(1);
    }
    uam_machine_set_reset_pc(m, CODE);
    tdev *d = uam_device_new(m, "dev", sizeof(*d), &d_ops);
    d->m = m;
    d->clock = uam_machine_clock(m);
    d->space = uam_machine_space(m);
    d->period = period;
    uam_timer_init(&d->t, d_tick, d);
    uam_signal_init(&d->out);
    uam_line_out(&d->dev.brick, "out", &d->out);
    uam_line_in(&d->dev.brick, "in", d_in, d, 0);
    x->d[x->n++] = d;
    return m;
}

static uam_link_port *port(tdev *d, const char *name, const char *bus, uint64_t lat_ps)
{
    uam_link_port *p = uam_machine_add_link_port(d->m, name, bus, lat_ps);
    if (p)
        uam_link_port_set_frontend(p, d_can, d_rx, NULL, d);
    return p;
}

/*
 * The six machines: m0..m2 on bus "net" (900 ns to 1.3 us) sending every 700 to 830 ticks,
 * m0 at 1 GHz, m1 at 700 MHz, m2 at 300 MHz; m3 asleep in wfi, hearing m0 on bus "p"
 * (400 ns) and passing it on to m4 on bus "q" (250 ns); m4 folding; m0..m2 and m4 in a ring
 * of cross wires (1.5 us); m5 alone, with no edge. With `fast` m0 and m1 also share bus
 * "f" of 30 ns (a group_below of 100 ns joins them). `stop`: m2 stops itself at its tick
 * stop (0: never), m1 at stop2.
 */
typedef struct shape {
    bool     fast;
    uint64_t stop, stop2;
} shape;

static tw build(const shape *sh, const uam_threaded_runner_config *thr)
{
    tw x = { .w = uam_world_new() };
    if (thr)
        uam_world_add_threaded_runner(x.w, "runner", thr);
    static const uint64_t hz[NM] = { 1000000000u, 700000000u, 300000000u, 1000000000u,
                                     500000000u, 800000000u };
    for (unsigned i = 0; i < NM; i++)
        mk(&x, hz[i], i < 3 ? 700 + 65 * i : i == 4 ? 900 : 0);
    for (unsigned i = 0; i < 3; i++)
        x.d[i]->port = port(x.d[i], "net", "net", (900 + 200 * i) * 1000);
    port(x.d[0], "p", "p", 400000);
    port(x.d[3], "p", "p", 400000);
    x.d[3]->fwd = port(x.d[3], "q", "q", 250000);
    port(x.d[4], "q", "q", 250000);
    if (sh->fast) {
        port(x.d[0], "f", "f", 30000);
        port(x.d[1], "f", "f", 30000);
    }
    static const unsigned ring[4] = { 0, 1, 2, 4 };
    for (unsigned k = 0; k < 4; k++) {
        char out[24], in[24];
        snprintf(out, sizeof(out), "m%u/dev:out", ring[k]);
        snprintf(in, sizeof(in), "m%u/dev:in", ring[(k + 1) % 4]);
        uam_wire_cross_named(x.w, out, in, 1500000);
    }
    x.d[2]->stop_at = sh->stop;
    x.d[1]->stop_at = sh->stop2;
    return x;
}

static bool ready(tw *x)
{
    if (uam_world_seal(x->w) != UAM_OK)
        return false;
    for (unsigned i = 0; i < x->n; i++) {
        put_guest(uam_world_machine(x->w, i), i == 3);
        uam_machine_set_jit(uam_world_machine(x->w, i), true);
    }
    return true;
}

static uint64_t digest(tw *x)
{
    uam_world_snapshot *ws = NULL;
    if (uam_world_snapshot_take(x->w, &ws) != UAM_OK)
        return 0;
    const uint64_t d = uam_world_snapshot_digest(ws);
    uam_world_snapshot_forget(x->w, ws);
    uam_world_snapshot_free(ws);
    return d;
}

#define PTS 5
static const uint64_t points[PTS] = { 3000000, 77777777, 400000001, 610000000, 900000000 };

/* The digests at the pause points (and the ended flags). */
static void run_points(const shape *sh, const uam_threaded_runner_config *thr, uint64_t *dg,
                       unsigned *workers)
{
    tw x = build(sh, thr);
    if (!ready(&x)) {
        memset(dg, 0, PTS * sizeof(*dg));
        uam_world_free(x.w);
        return;
    }
    if (workers)
        *workers = uam_world_workers(x.w);
    for (unsigned p = 0; p < PTS; p++) {
        uam_world_run(x.w, points[p]);
        dg[p] = digest(&x);
    }
    uam_world_free(x.w);
}

static unsigned procs(void)
{
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (unsigned)n : 1;
}

/* ---- the tests --------------------------------------------------------------------------- */

static void test_workers(void)
{
    const shape sh = { 0 };
    uint64_t ref[PTS], got[PTS];
    run_points(&sh, NULL, ref, NULL);
    CHECK(ref[0] && ref[PTS - 1], "the turn runner's reference");
    const unsigned most = procs() < NM ? procs() : NM;
    for (unsigned k = 1; k <= most; k++) {
        unsigned workers = 0;
        run_points(&sh, &(uam_threaded_runner_config){ .threads = k }, got, &workers);
        CHECK(workers == k, "%u workers asked, %u made", k, workers);
        for (unsigned p = 0; p < PTS; p++)
            CHECK(got[p] == ref[p], "%u workers, pause point %u: %016llx, the turn runner's "
                  "%016llx", k, p, (unsigned long long)got[p], (unsigned long long)ref[p]);
    }
    for (uint64_t seed = 1; seed <= 6; seed++) {
        run_points(&sh, &(uam_threaded_runner_config){ .perturb_seed = seed * 0x9E3779B9u }, got,
                   NULL);
        for (unsigned p = 0; p < PTS; p++)
            CHECK(got[p] == ref[p], "seed %llu, pause point %u: %016llx, not %016llx",
                  (unsigned long long)seed, p, (unsigned long long)got[p],
                  (unsigned long long)ref[p]);
    }
    /* The machines stopping: the run goes on with those left (a stopped machine holds
     * nobody back). */
    const shape st = { .stop = 4000, .stop2 = 21000 };
    run_points(&st, NULL, ref, NULL);
    run_points(&st, &(uam_threaded_runner_config){ 0 }, got, NULL);
    for (unsigned p = 0; p < PTS; p++)
        CHECK(got[p] == ref[p], "machines stopping, pause point %u", p);
}

static void test_groups(void)
{
    const shape sh = { .fast = true };
    tw x = build(&sh, &(uam_threaded_runner_config){ .group_below = 100000 });
    CHECK(ready(&x), "sealed");
    CHECK(uam_world_thread_groups(x.w) == NM - 1 && uam_world_thread_group(x.w, 0) == 0
          && uam_world_thread_group(x.w, 1) == 0 && uam_world_thread_group(x.w, 2) == 1
          && uam_world_thread_group(x.w, 5) == 4 && uam_world_thread_group(x.w, 6) == -1,
          "m0 and m1 (30 ns) in one group, the others alone: %u groups",
          uam_world_thread_groups(x.w));
    uam_world_free(x.w);
    uint64_t ref[PTS], got[PTS];
    run_points(&sh, NULL, ref, NULL);
    run_points(&sh, &(uam_threaded_runner_config){ .group_below = 100000 }, got, NULL);
    for (unsigned p = 0; p < PTS; p++)
        CHECK(got[p] == ref[p], "grouped, pause point %u", p);
    run_points(&sh, &(uam_threaded_runner_config){ .group_below = 10000000 }, got, NULL);
    for (unsigned p = 0; p < PTS; p++)
        CHECK(got[p] == ref[p], "grouped below 10 us, pause point %u", p);
    x = build(&sh, &(uam_threaded_runner_config){ .group_below = 10000000 });
    CHECK(ready(&x) && uam_world_thread_groups(x.w) == 2 && uam_world_workers(x.w) <= 2,
          "below 10 us: m5 alone, the rest one group (%u groups, %u workers)",
          uam_world_thread_groups(x.w), uam_world_workers(x.w));
    uam_world_free(x.w);

    /* A window chain is one group: b reads a, c reads b. */
    uam_world *w = uam_world_new();
    uam_world_add_threaded_runner(w, "runner", NULL);
    tw y = { .w = w };
    uam_machine *a = mk(&y, 1000000000u, 0), *b = mk(&y, 1000000000u, 0),
                *c = mk(&y, 1000000000u, 0), *d = mk(&y, 1000000000u, 0);
    (void)d;
    CHECK(uam_space_map_remote(uam_machine_space(b), "win", WINDOW, 0x1000, uam_machine_space(a),
                               0x4000, NULL) == UAM_OK
          && uam_space_map_remote(uam_machine_space(c), "win", WINDOW, 0x1000,
                                  uam_machine_space(b), 0x4000, NULL) == UAM_OK, "windows");
    CHECK(uam_world_seal(w) == UAM_OK && uam_world_thread_groups(w) == 2
          && uam_world_thread_group(w, 0) == 0 && uam_world_thread_group(w, 2) == 0
          && uam_world_thread_group(w, 3) == 1, "the chain a, b, c one group, d another");
    uam_world_free(w);
}

/* A machine of a thread group asleep with nothing armed, woken by a mate of its group: within
 * a group an event takes the sender's way (no queue), so the runner itself must count the
 * sleeper again, as the turn runner's wake does (before, it ran only at the next
 * uam_world_run, what it passed on late). m0 sends every 4000 ticks (400 ns) to m1, asleep,
 * which passes it on (250 ns) to m2, folding; m3 alone. Grouped below 500 ns (m0, m1, m2 one
 * group), on its own workers and perturbed, against the turn runner at every pause point. */
static void wake_points(const uam_threaded_runner_config *thr, uint64_t *dg, unsigned *workers)
{
    tw x = { .w = uam_world_new() };
    if (thr)
        uam_world_add_threaded_runner(x.w, "runner", thr);
    mk(&x, 1000000000u, 4000);
    mk(&x, 1000000000u, 0);
    mk(&x, 500000000u, 0);
    mk(&x, 800000000u, 0);
    x.d[0]->port = port(x.d[0], "p", "p", 400000);
    port(x.d[1], "p", "p", 400000);
    x.d[1]->fwd = port(x.d[1], "q", "q", 250000);
    port(x.d[2], "q", "q", 250000);
    bool ok = uam_world_seal(x.w) == UAM_OK;
    for (unsigned i = 0; ok && i < x.n; i++) {
        put_guest(uam_world_machine(x.w, i), i == 1);
        uam_machine_set_jit(uam_world_machine(x.w, i), true);
    }
    *workers = uam_world_workers(x.w);
    for (unsigned p = 0; p < PTS; p++) {
        if (ok)
            uam_world_run(x.w, points[p]);
        dg[p] = ok ? digest(&x) : 0;
    }
    uam_world_free(x.w);
}

static void test_group_wake(void)
{
    uint64_t ref[PTS], got[PTS];
    unsigned workers = 0;
    wake_points(NULL, ref, &workers);
    for (unsigned v = 0; v < 6; v++) {
        const uam_threaded_runner_config c = { .group_below = 500000,
                                               .perturb_seed = v ? 0x51ED270Bu * v : 0 };
        wake_points(&c, got, &workers);
        for (unsigned p = 0; p < PTS; p++)
            CHECK(ref[p] && got[p] == ref[p], "a sleeper woken by its group (seed %llu, %u "
                  "workers), pause point %u: %016llx, not %016llx",
                  (unsigned long long)c.perturb_seed, workers, p, (unsigned long long)got[p],
                  (unsigned long long)ref[p]);
    }
}

/* A relay asleep in wfi (m2, 700 MHz) hearing two senders on one bus (m0 every 397 ticks at
 * 1 GHz, m1 every 461 at 500 MHz: messages often queued to it as it parks) and passing each
 * on (600 ns) to m3, folding, each machine a group of its own. A parking machine that finds
 * something queued to it takes its park back; before the fix the state PARKED was published
 * first, and a reader that saw a sender's act from after its send with park 1 took the
 * relay asleep, the message in flight unseen: m3 ran past what the relay passed on (late,
 * m3's digest not the turn runner's). Compared: m3's own digest at every pause point and
 * every late count (the relay's stall count is not: REDESIGN 22.17, a stall round's count
 * under cuts). */
static void takeback_points(const uam_threaded_runner_config *thr, uint64_t *dg, uint64_t *late)
{
    tw x = { .w = uam_world_new() };
    if (thr)
        uam_world_add_threaded_runner(x.w, "runner", thr);
    mk(&x, 1000000000u, 397);
    mk(&x, 500000000u, 461);
    mk(&x, 700000000u, 0);
    mk(&x, 800000000u, 0);
    x.d[0]->port = port(x.d[0], "net", "net", 800000);
    x.d[1]->port = port(x.d[1], "net", "net", 900000);
    port(x.d[2], "net", "net", 1000000);
    x.d[2]->fwd = port(x.d[2], "y", "y", 600000);
    port(x.d[3], "y", "y", 600000);
    bool ok = uam_world_seal(x.w) == UAM_OK;
    for (unsigned i = 0; ok && i < x.n; i++) {
        put_guest(uam_world_machine(x.w, i), i == 2);
        uam_machine_set_jit(uam_world_machine(x.w, i), true);
    }
    *late = 0;
    for (unsigned p = 0; p < PTS; p++) {
        uam_world_snapshot *ws = NULL;
        if (ok)
            uam_world_run(x.w, points[p]);
        dg[p] = ok && uam_world_snapshot_take(x.w, &ws) == UAM_OK
                    ? uam_snapshot_digest(uam_world_snapshot_machine(ws, 3)) : 0;
        if (ws) {
            uam_world_snapshot_forget(x.w, ws);
            uam_world_snapshot_free(ws);
        }
    }
    for (unsigned i = 0; ok && i < x.n; i++) {
        const uam_link_node *node = uam_machine_link_node(uam_world_machine(x.w, i));
        for (unsigned k = 0; node && k < uam_link_node_ports(node); k++)
            *late += uam_link_port_stats(uam_link_node_port(node, k))->late;
    }
    uam_world_free(x.w);
}

static void test_takeback(void)
{
    uint64_t ref[PTS], got[PTS], late = 0;
    takeback_points(NULL, ref, &late);
    CHECK(ref[0] && !late, "the turn runner's reference");
    unsigned bad = 0, runs = 0;
    for (unsigned v = 0; v < 24; v++) {
        const uam_threaded_runner_config c = { .threads = v < 8 ? 0 : 2 + v % 3,
                                               .perturb_seed = v % 8 ? 0x2545F491u * v : 0 };
        if (c.threads > procs())
            continue;
        takeback_points(&c, got, &late);
        runs++;
        bool eq = !late;
        for (unsigned p = 0; p < PTS; p++)
            eq &= got[p] == ref[p];
        bad += !eq;
        if (!eq)
            fprintf(stderr, "takeback: seed %llu, threads %u: %llu late\n",
                    (unsigned long long)c.perturb_seed, c.threads, (unsigned long long)late);
    }
    CHECK(!bad, "a relay that takes its park back: %u of %u runs late or not the turn "
          "runner's", bad, runs);
}

static void test_cuts(void)
{
    const shape sh = { 0 };
    uint64_t ref[PTS];
    run_points(&sh, NULL, ref, NULL);
    tw x = build(&sh, &(uam_threaded_runner_config){ 0 });
    CHECK(ready(&x), "sealed");
    unsigned p = 0;
    uint64_t s = 12345;
    for (uint64_t t = 0; p < PTS;) {
        s ^= s << 13, s ^= s >> 7, s ^= s << 17;
        t += 1 + s % 23000000;
        if (t >= points[p])
            t = points[p];
        CHECK(!uam_world_run(x.w, t), "a bound reached (%llu)", (unsigned long long)t);
        if (t == points[p]) {
            CHECK(digest(&x) == ref[p], "cut at many bounds, pause point %u", p);
            p++;
        }
    }
    uam_world_free(x.w);
}

static void test_first(void)
{
    /* m2 stops at its tick 4000 (13.3 us), m1 at its 21000 (30 us): under END_FIRST the run
     * ends at m2's stop; the machines behind it stand at its time, those ahead are marked. */
    const shape sh = { .stop = 4000, .stop2 = 21000 };
    for (int thr = 0; thr < 2; thr++) {
        for (unsigned rep = 0; rep < (thr ? 8u : 1u); rep++) {
            tw x = build(&sh, thr ? &(uam_threaded_runner_config){ 0 } : NULL);
            CHECK(ready(&x), "sealed");
            uam_world_set_end(x.w, UAM_WORLD_END_FIRST);
            CHECK(uam_world_run(x.w, 90000000) && uam_world_ended_by(x.w) == 2
                  && uam_world_reason(x.w, 2) == UAM_STOP_REQUEST,
                  "m2's stop ends the run (%d)", uam_world_ended_by(x.w));
            const uint64_t at = uam_machine_world_time(uam_world_machine(x.w, 2));
            bool any_ahead = false, behind_ok = true;
            for (unsigned i = 0; i < NM; i++) {
                const uint64_t t = uam_machine_world_time(uam_world_machine(x.w, i));
                if (i == 2 || i == 3)   /* (m3 sleeps where it parked) */
                    continue;
                if (uam_world_ahead(x.w, i)) {   /* threaded: where host timing left it */
                    any_ahead = true;
                    behind_ok &= t > at + 1000 && thr;
                } else if (thr) {   /* at its time: its first tick at or past it */
                    behind_ok &= t >= at && t < at + 3400;
                } else {            /* the turn runner's: at it, or where its turn left it */
                    behind_ok &= t >= at;
                }
                behind_ok &= uam_world_reason(x.w, i) == UAM_STOP_NONE || i == 1;
            }
            CHECK(behind_ok, "%s: every other machine at m2's stop or marked ahead",
                  thr ? "threaded" : "turn");
            uam_world_snapshot *ws = NULL;
            log_capture();
            const uam_status st = uam_world_snapshot_take(x.w, &ws);
            const char *log = log_release();
            if (any_ahead)
                CHECK(st != UAM_OK && strstr(log, "stands ahead of the stop")
                      && strstr(log, "threaded-runner"), "a snapshot with machines ahead "
                      "refused, naming one and the runner: %s", log);
            else
                CHECK(st == UAM_OK, "nobody ahead: a snapshot taken");
            uam_world_snapshot_free(ws);
            /* Run on to a bound, then past every machine: the digest is the turn runner's
             * (the first pass's). */
            CHECK(!uam_world_run(x.w, 50000000) || uam_world_ended_by(x.w) == 1,
                  "run on (m1 stops at 30 us)");
            while (uam_world_run(x.w, 50000000))
                ;
            /* a machine past 50 us (m5, alone, may stand anywhere up to 90 us) keeps its mark */
            bool marks_ok = true;
            for (unsigned i = 0; i < NM; i++)
                marks_ok &= uam_world_ahead(x.w, i)
                            == (thr && uam_machine_world_time(uam_world_machine(x.w, i))
                                > 50000000 && uam_world_reason(x.w, i) == UAM_STOP_NONE);
            CHECK(marks_ok, "a run to a bound clears the marks of the machines it reaches");
            uam_world_snapshot *w50 = NULL;
            log_capture();
            const uam_status s50 = uam_world_snapshot_take(x.w, &w50);
            log_release();
            uam_world_snapshot_free(w50);
            CHECK((s50 == UAM_OK) == !uam_world_ahead(x.w, 5), "a snapshot refused while m5 "
                  "stands ahead past the bound");
            while (uam_world_run(x.w, 100000000))   /* past every machine */
                ;
            for (unsigned i = 0; i < NM; i++)
                CHECK(!uam_world_ahead(x.w, i), "at 100 us no mark is left");
            static uint64_t ref;
            const uint64_t d = digest(&x);
            if (!thr)
                ref = d;
            CHECK(d && d == ref, "%s: at 100 us the turn runner's digest", thr ? "threaded" : "turn");
            uam_world_free(x.w);
        }
    }
}

/* ---- stops from elsewhere ---------------------------------------------------------------- */

static uam_world *sig_world;

static void on_signal(int sig)
{
    (void)sig;
    uam_world_stop(sig_world, 11);
}

typedef struct stopper {
    uam_world *w;
    pthread_t  target;   /* signal it (else stop the world directly) */
    bool       signal;
    unsigned   us;
} stopper;

static void *stop_later(void *arg)
{
    stopper *s = arg;
    struct timespec ts = { 0, (long)s->us * 1000 };
    nanosleep(&ts, NULL);
    if (s->signal)
        pthread_kill(s->target, SIGUSR1);
    else
        uam_world_stop(s->w, 9);
    return NULL;
}

#define STOP_END UINT64_C(8000000000)   /* 8 ms: long enough to stop in the middle */

static void test_stop(void)
{
    const shape sh = { 0 };
    tw r = build(&sh, NULL);
    CHECK(ready(&r) && !uam_world_run(r.w, STOP_END), "the turn runner's reference");
    const uint64_t ref = digest(&r);
    uam_world_free(r.w);
    struct sigaction sa = { .sa_handler = on_signal };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
    for (int sig = 0; sig < 2; sig++) {
        unsigned stopped = 0;
        for (unsigned rep = 0; rep < 6; rep++) {
            tw x = build(&sh, &(uam_threaded_runner_config){ 0 });
            CHECK(ready(&x), "sealed");
            uam_world_run(x.w, 1000000);   /* the workers started */
            sig_world = x.w;
            stopper s = { .w = x.w, .target = pthread_self(), .signal = sig, .us = 100 + 300 * rep };
            pthread_t th;
            pthread_create(&th, NULL, stop_later, &s);
            int64_t status = 0;
            bool ended = uam_world_run(x.w, STOP_END);
            pthread_join(th, NULL);
            if (ended) {
                CHECK(uam_world_stopped(x.w, &status) && status == (sig ? 11 : 9),
                      "%s: the run returned stopped, its status given (%lld)",
                      sig ? "a signal handler" : "another thread", (long long)status);
                stopped++;
            } else {   /* the run reached the bound first: the stop waits for the next */
                CHECK(uam_world_run(x.w, STOP_END) && uam_world_stopped(x.w, NULL),
                      "a stop after the run: the next returns at once");
            }
            for (unsigned i = 0; i < NM; i++)
                CHECK(uam_world_reason(x.w, i) == UAM_STOP_NONE
                      && !uam_machine_stop_pending(uam_world_machine(x.w, i)),
                      "machine %u not stopped, no stop standing on it", i);
            CHECK(!uam_world_run(x.w, STOP_END) && digest(&x) == ref,
                  "run on: the uninterrupted run's digest");
            uam_world_free(x.w);
        }
        CHECK(stopped > 0, "%s: some runs stopped in the middle (%u of 6)",
              sig ? "a signal handler" : "another thread", stopped);
    }
    signal(SIGUSR1, SIG_DFL);
}

/* ---- stops on one worker ----------------------------------------------------------------- */

/* Three machines on bus "net", grouped below 10 us: one thread group. */
static tw trio(const uam_threaded_runner_config *thr)
{
    tw x = { .w = uam_world_new() };
    if (thr)
        uam_world_add_threaded_runner(x.w, "runner", thr);
    static const uint64_t hz[3] = { 1000000000u, 700000000u, 300000000u };
    for (unsigned i = 0; i < 3; i++) {
        mk(&x, hz[i], 700 + 65 * i);
        x.d[i]->port = port(x.d[i], "net", "net", (900 + 200 * i) * 1000);
    }
    return x;
}

/* One machine, alone. */
static tw solo(const uam_threaded_runner_config *thr)
{
    tw x = { .w = uam_world_new() };
    if (thr)
        uam_world_add_threaded_runner(x.w, "runner", thr);
    mk(&x, 1000000000u, 700);
    return x;
}

enum { ONE_WORKER, ONE_GROUP, ONE_MACHINE };

static tw one_build(int kind, bool threaded)
{
    static const uam_threaded_runner_config one = { .threads = 1 },
                                            grouped = { .group_below = 10000000 },
                                            dflt = { 0 };
    const shape sh = { 0 };
    switch (kind) {
    case ONE_WORKER:  return build(&sh, threaded ? &one : NULL);
    case ONE_GROUP:   return trio(threaded ? &grouped : NULL);
    default:          return solo(threaded ? &dflt : NULL);
    }
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

/*
 * The stopper of a run, on a thread of its own. Where the stop lands is placed, not left to
 * the host's timing: a stop asked between a sleep and a run of a few hundred microseconds
 * lands inside it only as the host schedules the two threads (under load most stops came
 * after the run had ended). In the middle: m0's device, inside the run on the thread running
 * the world, lets the stopper go at its tick `go` (none: 0) and, at its first tick at or
 * past `hold`, waits until the stop has been asked, so the stop is asked while the run is
 * in progress, at a host moment anywhere between the two ticks, and before the run can end.
 */
typedef struct one_stopper {
    uam_world       *w;
    tdev            *dev;         /* m0's device */
    uint64_t         go, hold;    /* m0's ticks (go 0: the stopper is not waiting) */
    _Atomic bool     going, asked;
    _Atomic uint64_t at;          /* when it called uam_world_stop */
} one_stopper;

static one_stopper *_Atomic one_rdv;   /* the run's stopper, met by d_tick (NULL: none) */

static void *one_stop(void *arg)
{
    one_stopper *s = arg;
    while (s->go && !atomic_load(&s->going))
        sched_yield();
    atomic_store(&s->at, now_ns());
    uam_world_stop(s->w, 9);
    atomic_store(&s->asked, true);
    return NULL;
}

/* d_tick of m0's device in a run with a stopper in the middle. */
static void one_meet(tdev *d, uint64_t now)
{
    one_stopper *s = atomic_load_explicit(&one_rdv, memory_order_relaxed);
    if (!s || s->dev != d || !s->go)
        return;
    if (now >= s->go)
        atomic_store(&s->going, true);
    if (now >= s->hold)
        while (!atomic_load(&s->asked))
            sched_yield();
}

static char one_what[200];   /* what the watchdog says: the run in progress */

static void on_alarm(int sig)
{
    (void)sig;
    if (write(2, one_what, strlen(one_what)) < 0)
        _exit(1);
    _exit(1);
}

#define ONE_END   UINT64_C(1000000000)   /* 1 ms */
#define ONE_TICKS UINT64_C(1000000)      /* m0's ticks (1 GHz) to ONE_END */
#define ONE_REPS  40u
#define ONE_LATE  UINT64_C(20000000000)  /* a stopped run returns within 20 s of the stop: a
                                          * wake missed is far longer, a busy host shorter */

/*
 * uam_world_stop from another thread on a threaded world that runs on one worker: the six
 * machines with threads 1, three machines in one thread group, one machine alone. Before
 * the fix the stop took the turn runner's path there, writing the running machine's run
 * state from the other thread (the thread sanitizer's report). The stop is placed: one run
 * in eight before the run (it returns at once), one in eight after it (it stands, and the
 * next returns at once), the rest in the middle (one_stopper: asked from the other thread
 * at a host moment between two drawn ticks of m0, the run in progress), every such run
 * ending stopped, promptly. Each time no machine stopped and no stop left standing; run on
 * to the bound, the turn runner's digest. (The stops were drawn over the run's host time
 * until 2026-12-21, and a quarter of the runs had to end stopped: under load the stopper's
 * sleep often outlasted a run of a few hundred microseconds, and the count fell short.)
 */
static void test_stop_one(void)
{
    static const char *const names[3] = { "one worker", "one thread group", "one machine" };
    struct sigaction sa = { .sa_handler = on_alarm };
    sigemptyset(&sa.sa_mask);
    sigaction(SIGALRM, &sa, NULL);
    uint64_t s = 0x6A09E667F3BCC909u;
    for (int kind = ONE_WORKER; kind <= ONE_MACHINE; kind++) {
        tw r = one_build(kind, false);
        const bool ok = ready(&r);
        CHECK(ok && !uam_world_run(r.w, ONE_END), "%s: the turn runner's reference",
              names[kind]);
        const uint64_t ref = digest(&r);
        uam_world_free(r.w);
        unsigned stopped = 0, after = 0, middle = 0;
        for (unsigned rep = 0; rep < ONE_REPS; rep++) {
            tw x = one_build(kind, true);
            CHECK(ready(&x), "%s: sealed", names[kind]);
            CHECK(uam_world_workers(x.w) == 1 && (kind == ONE_WORKER
                                                  || uam_world_thread_groups(x.w) == 1),
                  "%s: %u workers, %u thread groups", names[kind], uam_world_workers(x.w),
                  uam_world_thread_groups(x.w));
            const int where = rep % 8 == 0 ? 0 : rep % 8 == 7 ? 2 : 1;   /* before, in, after */
            one_stopper st = { .w = x.w, .dev = x.d[0] };
            if (where == 1) {   /* m0's device ticks every 700 of its ticks, from 700 */
                s ^= s << 13, s ^= s >> 7, s ^= s << 17;
                st.go = 700 + s % (ONE_TICKS - 1400);
                s ^= s << 13, s ^= s >> 7, s ^= s << 17;
                st.hold = st.go + s % (ONE_TICKS - 700 - st.go);
                middle++;
            }
            atomic_init(&st.going, false);
            atomic_init(&st.asked, false);
            atomic_init(&st.at, 0);
            snprintf(one_what, sizeof(one_what), "FAIL test_threaded: %s, run %u: the run did "
                     "not end within 120 s (watchdog; the stop asked %s, m0's ticks %llu to "
                     "%llu)\n", names[kind], rep, where == 0 ? "before the run" : where == 1
                     ? "in the run" : "after it", (unsigned long long)st.go,
                     (unsigned long long)st.hold);
            alarm(120);
            pthread_t th;
            if (where == 0) {
                pthread_create(&th, NULL, one_stop, &st);
                pthread_join(th, NULL);
            }
            atomic_store(&one_rdv, where == 1 ? &st : NULL);
            if (where == 1)
                pthread_create(&th, NULL, one_stop, &st);
            const bool ended = uam_world_run(x.w, ONE_END);
            const uint64_t back = now_ns();
            if (where == 1)
                pthread_join(th, NULL);
            atomic_store(&one_rdv, NULL);
            if (where == 2) {
                pthread_create(&th, NULL, one_stop, &st);
                pthread_join(th, NULL);
            }
            int64_t status = 0;
            if (ended) {
                const uint64_t at = atomic_load(&st.at);
                CHECK(where < 2 && uam_world_stopped(x.w, &status) && status == 9,
                      "%s: the run returned stopped, its status given (%lld)", names[kind],
                      (long long)status);
                CHECK(back < at || back - at < ONE_LATE, "%s: the run ended %llu us after the "
                      "stop", names[kind], (unsigned long long)((back - at) / 1000));
                stopped++;
            } else {   /* the bound reached first: the stop waits for the next run */
                CHECK(where == 2, "%s: a stop asked %s the run did not end it", names[kind],
                      where ? "in the middle of" : "before");
                CHECK(uam_world_stop_pending(x.w, &status) && status == 9,
                      "%s: a stop after the run stands (%lld)", names[kind], (long long)status);
                CHECK(uam_world_run(x.w, ONE_END) && uam_world_stopped(x.w, &status)
                      && status == 9, "%s: a stop after the run: the next returns at once",
                      names[kind]);
                after++;
            }
            CHECK(!uam_world_stop_pending(x.w, NULL), "%s: no stop left standing", names[kind]);
            for (unsigned i = 0; i < x.n; i++)
                CHECK(uam_world_reason(x.w, i) == UAM_STOP_NONE
                      && !uam_machine_stop_pending(uam_world_machine(x.w, i)),
                      "%s: machine %u not stopped, no stop standing on it", names[kind], i);
            CHECK(!uam_world_run(x.w, ONE_END) && !uam_world_stopped(x.w, NULL)
                  && digest(&x) == ref, "%s: run on, the turn runner's digest", names[kind]);
            alarm(0);
            uam_world_free(x.w);
        }
        CHECK(stopped == ONE_REPS - ONE_REPS / 8 && middle == ONE_REPS - 2 * (ONE_REPS / 8),
              "%s: runs stopped before or in the middle: %u of %u, %u of them in the middle "
              "(%u after the bound)", names[kind], stopped, ONE_REPS, middle, after);
    }
    signal(SIGALRM, SIG_DFL);
}

static void test_snapshots(void)
{
    const shape sh = { 0 };
    for (int from = 0; from < 2; from++) {   /* 0: taken on the turn runner */
        const uam_threaded_runner_config cfg = { 0 };
        tw a = build(&sh, from ? &cfg : NULL), b = build(&sh, from ? NULL : &cfg);
        CHECK(ready(&a) && ready(&b), "sealed");
        uam_world_run(a.w, points[1]);
        uam_world_run(b.w, points[1]);
        uam_world_snapshot *sa = NULL, *sb = NULL;
        CHECK(uam_world_snapshot_take(a.w, &sa) == UAM_OK
              && uam_world_snapshot_take(b.w, &sb) == UAM_OK, "taken on both");
        CHECK(sa && sb && uam_world_snapshot_digest(sa) == uam_world_snapshot_digest(sb),
              "the snapshots of both runners at a pause point are one");
        uam_world_run(a.w, points[3]);
        uam_world_run(b.w, points[3]);
        const uint64_t end = digest(&a);
        CHECK(end && end == digest(&b), "both at the same end");
        /* each restores the other's and runs on to the end again */
        CHECK(uam_world_snapshot_restore(b.w, sa) == UAM_OK
              && uam_world_snapshot_restore(a.w, sb) == UAM_OK, "each restores the other's: %s",
              uam_snapshot_error());
        uam_world_run(a.w, points[3]);
        uam_world_run(b.w, points[3]);
        CHECK(digest(&a) == end && digest(&b) == end, "%s: restored and run on, the same end",
              from ? "from the threaded runner" : "from the turn runner");
        uam_world_snapshot_forget(a.w, NULL);
        uam_world_snapshot_forget(b.w, NULL);
        uam_world_snapshot_free(sa);
        uam_world_snapshot_free(sb);
        uam_world_free(a.w);
        uam_world_free(b.w);
    }
}

/* ---- refusals ---------------------------------------------------------------------------- */

static uam_world *two(const uam_threaded_runner_config *cfg)
{
    tw x = { .w = uam_world_new() };
    uam_world_add_threaded_runner(x.w, "runner", cfg);
    mk(&x, 1000000000u, 0);
    mk(&x, 1000000000u, 0);
    port(x.d[0], "net", "net", 1000000);
    port(x.d[1], "net", "net", 1000000);
    return x.w;
}

static void test_refusals(void)
{
    /* threads above the processors */
    uam_world *w = two(&(uam_threaded_runner_config){ .threads = procs() + 1 });
    log_capture();
    uam_status st = uam_world_seal(w);
    const char *log = log_release();
    CHECK(st != UAM_OK && strstr(log, "/runner (threaded-runner)") && strstr(log, "processors"),
          "threads above the processors refused at sealing: %s", log);
    uam_world_free(w);

    /* an arbitrated bus */
    if (procs() >= 2) {
        w = two(NULL);
        uam_link_hub *hub = uam_world_link_hub(w);
        CHECK(hub && uam_link_hub_add_bus(hub, "net", UAM_LINK_ARBITRATED, 0) == UAM_OK,
              "bus net arbitrated");
        log_capture();
        st = uam_world_seal(w);
        log = log_release();
        CHECK(st != UAM_OK && strstr(log, "/runner (threaded-runner)") && strstr(log, "net")
              && strstr(log, "arbitrated"), "an arbitrated bus refused: %s", log);
        uam_world_free(w);
    }

    /* a live backend taken by a device */
    char sock[80];
    snprintf(sock, sizeof(sock), "unix:/tmp/uam-test-threaded-%d.sock", (int)getpid());
    w = two(NULL);
    log_capture();
    uam_chardev *live = uam_chardev_open(w, "sock", sock);
    uam_device *u = live ? uam_uart16550_create(uam_world_machine(w, 0), "uart0", live) : NULL;
    st = uam_world_seal(w);
    log = log_release();
    CHECK(live && u && st != UAM_OK && strstr(log, "/runner (threaded-runner)")
          && strstr(log, "/sock (chardev-socket)") && strstr(log, "m0"),
          "a live backend refused at sealing, naming the runner and the backend: %s", log);
    uam_world_free(w);
    unlink(sock + 5);   /* (the socket's file) */

    /* the tools on a sealed threaded world */
    w = two(NULL);
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    uam_machine *m0 = uam_world_machine(w, 0);
    uam_fuzz_config fc = { .begin_pc = CODE };
    char err[512] = "";
    log_capture();
    uam_fuzz *fz = uam_fuzz_create(m0, &fc, err, sizeof(err));
    log = log_release();
    CHECK(!fz && strstr(err, "/runner (threaded-runner)") && strstr(err, "the fuzz harness"),
          "the fuzz harness refused: %s", err);
    uam_host *h = uam_host_create();
    log_capture();
    uam_monitor *mon = h ? uam_monitor_create_world(w, h, NULL) : NULL;
    log = log_release();
    CHECK(h && !mon && strstr(log, "/runner (threaded-runner)") && strstr(log, "the monitor"),
          "the monitor refused: %s", log);
    uam_gdb *g[2] = { uam_gdb_create(m0, NULL), uam_gdb_create(uam_world_machine(w, 1), NULL) };
    log_capture();
    const uam_stop_reason gr = g[0] && g[1] ? uam_gdb_serve_world(w, h, g, 2) : UAM_STOP_NONE;
    log = log_release();
    CHECK(gr == UAM_STOP_ERROR && strstr(log, "/runner (threaded-runner)")
          && strstr(log, "the gdb stub"), "the gdb stub refused: %s", log);
    uam_gdb_destroy(g[0]);
    uam_gdb_destroy(g[1]);
    log_capture();
    st = uam_host_attach(h, w);
    log = log_release();
    CHECK(st != UAM_OK && strstr(log, "\"runner\" (threaded-runner)") && strstr(log, "host"),
          "the host loop refused: %s", log);
    uam_host_destroy(h);
    bool done = false;
    log_capture();
    uam_world_step(w, 0, 100, &done);
    uam_world_step_until(w, 0, 1000, UAM_LINK_NEVER, &done);
    const bool resumed = uam_world_resume(w, 0);
    log = log_release();
    CHECK(!done && !resumed && strstr(log, "uam_world_step: runner \"runner\" (threaded-runner)")
          && strstr(log, "uam_world_step_until: runner") && strstr(log, "uam_world_resume: runner"),
          "the tools' calls refused, a line each: %s", log);
    CHECK(uam_machine_icount(m0) == 0, "nothing ran");
    uam_world_free(w);
}

int main(void)
{
    test_workers();
    test_groups();
    test_group_wake();
    test_takeback();
    test_cuts();
    test_first();
    test_stop();
    test_stop_one();
    test_snapshots();
    test_refusals();
    printf("test_threaded: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
