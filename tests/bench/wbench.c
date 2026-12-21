/*
 * wbench.c - What several machines in one world cost (REDESIGN 21.1 and 21.10).
 *
 * The shapes of step 8's sizing study, one per run of the program, each printing one line
 * that tools/xbench.sh --world reads (it runs every shape several times, interleaved,
 * pinned to one processor, and prints medians, ratios and 21.10's bars):
 *
 *   wbench one T            one machine, one RV32 hart in a busy counting loop (four
 *                           instructions, no idle), 2T instructions
 *   wbench harts Q T        one machine, two such harts, quantum Q, 2T instructions
 *   wbench free S T         two machines of one hart each and no link between them, the
 *                           bench turning them itself (uam_machine_run, S instructions a
 *                           turn, the first created first): free turns, the baseline of a
 *                           turn's cost; T instructions each
 *   wbench exact L T        two machines on the world's hub, its port's latency L ticks each
 *                           (exact time, kept by the world's runner, uam_world_run), T
 *                           instructions each
 *   wbench freen N S T      N machines, free turns of S instructions, T each
 *   wbench exactn N L T     N machines on one bus, latency L ticks, T each
 *   wbench beacon L P K     two machines whose harts idle (j .), each with a timer sending
 *                           a 4-byte message every P ticks (P + 1 on the second), K each
 *                           way, exact, latency L ticks
 *   wbench beaconbusy L P K the same with busy harts
 *   wbench wire L P K       two machines whose harts idle (j .), each with a timer changing a
 *                           line every P ticks (P + 1 on the second), a cross wire of latency
 *                           L ticks carrying it to the other, K changes each way
 *   wbench ownram K         a machine loads and stores a word of its own RAM in a loop of
 *                           four instructions, 5K instructions (the study's count; the
 *                           line gives the accesses made)
 *   wbench window K         the same through a remote window onto another machine's RAM
 *                           (uam_space_map_remote), the owner waiting for ever (wfi, no
 *                           interrupt enabled): nothing to catch up
 *   wbench catchup K        the window onto a busy owner, caught up to the reader's time at
 *                           every access (a run of the owner from inside the access)
 *   wbench catchup2 K       the same, the owner of two harts
 *   wbench chain K          b reads m through a window and m reads a through another: each
 *                           catch-up of m catches a up from inside it
 *   wbench snap BOARD IMAGE N WARM K R
 *                           N worlds of BOARD with IMAGE loaded, WARM instructions run and
 *                           a snapshot taken in each; then R rounds of: machine 0 runs K
 *                           instructions, every machine is restored (machines 1 to N-1
 *                           never ran since their snapshot)
 *   wbench wsnap N K R LINK one world of N machines, and N worlds of one machine each, the
 *                           same machines (an RV32 hart storing a word every four
 *                           instructions, 64 KiB of RAM of which 56 KiB is not zero; with
 *                           LINK 1 each with a link port on one bus of its world's hub,
 *                           latency 1000 ticks); the world's snapshot against the N
 *                           machines' own: R takes each, then R rounds of: every world runs
 *                           K instructions a machine past the snapshot and is restored
 *
 * Clocks run at 1 GHz (a tick an instruction), every hart on the JIT. A timed shape prints
 *
 *   wbench: SHAPE ARGS time=SECONDS insns=GUEST_INSTRUCTIONS [NAME=VALUE ...]
 *
 * and `snap` prints take_ms, file (bytes), state (bytes), run_us, restore_ran_us and
 * restore_idle_us (the medians of the R rounds); `wsnap` the medians take_sum_ms (the N
 * machines' takes added up), take_world_ms, restore_sum_us and restore_world_us. The program uses only the public API, sets
 * no processor affinity and writes no file but the snapshot `snap` measures (in TMPDIR,
 * removed again).
 *   wbench fuzz MODE TARGET PEER N
 *                           the fuzz harness (uam/fuzz.h; REDESIGN 21.8) on TARGET's
 *                           fuzz_iteration (begin-only, route uart0, block coverage), N
 *                           inputs that end ok, TARGET on machine a of pair-test
 *                           (tests/boards/test_boards.c) and PEER on b. MODE alone: a alone
 *                           (-o only=a); idle: a and b side by side (-o join=none), b
 *                           waiting for ever; whole: the same, every input from a restore
 *                           of the whole world (the cost before partial restores); joined:
 *                           idle on pair-test as joined, inputs that do not reach b; live:
 *                           the same, every input asking b ("Q" and a byte:
 *                           tests/firmware/fuzzpair.c as TARGET). Prints execs, execs_s and
 *                           the machines restored and kept
 *
 * Step 9's shapes (REDESIGN 22.11 and 22.12), each run under a RUNNER: `turn` (the
 * default: the turn runner, the twin every threaded figure is set against) or
 * `threads[=K][,group=TICKS]` (the threaded runner of 22.8 with K workers, 0 or none the
 * default, and machines joined by an edge below TICKS in one thread group). A runner that
 * cannot be placed prints
 *   wbench: SHAPE ARGS RUNNER not built
 * and exits 3 (tools/xbench.sh --threads shows "not built" for it). A run prints time= (wall)
 * and cpu= (the processor time of every thread of the process: what a crossing event costs
 * in thread time, 22.11) beside insns=. Busy machines run the
 * busy loop above; the others a loop of five that adds a RAM word their device folds what
 * arrives into (its value and its tick), so every arrival's time reaches the guest:
 *
 *   wbench tbusy N L T [RUNNER]     N machines on one broadcast bus of the world's hub, a
 *                                   port of latency L ticks each, T ticks (= instructions)
 *                                   each (exactn's world)
 *   wbench tapart N T [RUNNER]      N machines with no link, T ticks each; N = 1 is a world of
 *                                   one machine
 *   wbench tbeacon N L P T [RUNNER] N machines of the folding loop on one broadcast bus,
 *                                   latency L ticks; each one's device sends its guest's word
 *                                   every P ticks (0: never, the baseline), which reaches
 *                                   every other machine; T ticks each; prints events (the
 *                                   messages delivered) and digest (of every guest's word)
 *   wbench twire N L P T [RUNNER]   N machines of the folding loop in a ring of cross wires
 *                                   (machine i's line to machine i + 1's, latency L ticks),
 *                                   each changing its line every P ticks (0: never); events
 *                                   and digest likewise
 *   wbench tsmoke                   every one of these, small, on the turn runner: the
 *                                   instructions each asks for, events where there are
 *                                   some, the same digest on the interpreter and the JIT and
 *                                   when run again, and on the threaded runner (a worker a
 *                                   machine, and two workers) the same instructions, events
 *                                   and digest as the turn runner; the unit suite's
 *                                   world-threads-shapes test
 *
 *   wbench smoke            sixteen machines in one world under the turn runner, on the
 *                           interpreter and the JIT, each run twice: on one bus of the
 *                           world's hub (exact time, the only time between machines of one
 *                           process), and apart (no link: each runs to the bound in one
 *                           turn); in each the same digest every time and on both backends,
 *                           and a hub set to free or loose time refused at sealing (the
 *                           unit suite's world-smoke test). Exit status 0 when it holds.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "queued.h"   /* the -queued build: crossing queues (tests/unit/queued.h) */
#include "uam/boards.h"
#include "uam/clock.h"
#include "uam/device.h"
#include "uam/fuzz.h"
#include "uam/host.h"
#include "uam/isa/riscv.h"
#include "uam/link.h"
#include "uam/loader.h"
#include "uam/machine.h"
#include "uam/snapshot.h"
#include "uam/space.h"
#include "uam/wire.h"
#include "uam/world.h"

#include "../boards/test_boards.h"

/* ---- RV32 encodings ---------------------------------------------------------------- */

enum { X0 = 0, T0 = 5, T1 = 6, T2 = 7, S1 = 9, A0 = 10, S2 = 18 };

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
static uint32_t rv_j(int off)                /* jal x0, off */
{
    uint32_t u = (uint32_t)off;
    return (u >> 20 & 1) << 31 | (u >> 1 & 0x3FF) << 21 | (u >> 11 & 1) << 20
           | (u >> 12 & 0xFF) << 12 | 0x6F;
}

#define CODE   0x1000u
#define DEV    0x10000000u
#define WINDOW 0x20000000u

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static double cpu_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t);
    return (double)t.tv_sec + (double)t.tv_nsec * 1e-9;
}

static void die(const char *what)
{
    fprintf(stderr, "wbench: %s\n", what);
    exit(1);
}

static void put_code(uam_machine *m, const uint32_t *p, size_t n)
{
    if (uam_space_load_bytes(uam_machine_space(m), CODE, p, n * 4) != UAM_OK)
        die("cannot place the code");
}

/* The busy loop: addi t0,t0,1; addi t1,t1,3; xor t2,t0,t1; bne t0,x0,loop. */
static void put_loop(uam_machine *m)
{
    const uint32_t p[] = { rv_i(0x13, 0, T0, T0, 1), rv_i(0x13, 0, T1, T1, 3),
                           0x0062c3b3u, rv_b(1, T0, X0, -12) };
    put_code(m, p, 4);
}

/* A machine of `nharts` RV32 harts, 64 KiB of RAM at 0, a clock of `hz`; with a link port
 * "p0" on bus "wire" of `lat_ticks` (in ticks of 1 GHz) when port is set. */
static uam_machine *mk(uam_world *w, const char *name, unsigned nharts, bool port,
                       uint64_t lat_ticks, uint64_t hz)
{
    uam_machine *m = uam_machine_new(w, name);
    if (!m || uam_machine_add_harts(m, &uam_isa_rv32, nharts) != UAM_OK
        || uam_space_map_ram(uam_machine_space(m), "ram", 0, 1u << 16) != UAM_OK)
        die("cannot make a machine");
    uam_machine_set_reset_pc(m, CODE);
    if (port && !uam_machine_add_link_port(m, "p0", "wire", lat_ticks * 1000))
        die("cannot add a link port");
    if (uam_clock_set_hz(uam_machine_clock(m), hz) != UAM_OK)
        die("cannot set the clock");
    return m;
}

static void hub_mode(uam_world *w, uam_link_sync sync)
{
    uam_link_hub_config cfg = { .sync = sync, .skew = sync == UAM_LINK_LOOSE ? 20000000 : 0 };
    if (uam_link_hub_set_config(uam_world_link_hub(w), &cfg) != UAM_OK)
        die("cannot configure the hub");
}

/* Free turns: the machines in turn, `slice` instructions each, until each has run `t`. */
static void free_turns(uam_machine **ms, unsigned n, uint64_t slice, uint64_t t)
{
    for (bool more = true; more;) {
        more = false;
        for (unsigned i = 0; i < n; i++) {
            uint64_t done = uam_machine_icount(ms[i]);
            if (done >= t)
                continue;
            uam_machine_run(ms[i], t - done < slice ? t - done : slice);
            more = true;
        }
    }
}

static void seal(uam_world *w)
{
    if (uam_world_seal(w) != UAM_OK)
        die(uam_world_fit_error(w) ? uam_world_fit_error(w) : "sealing failed");
}

/* ---- beacon: a timer every `period` ticks sends a message ---------------------------- */

typedef struct beacon {
    uam_device     dev;
    uam_machine   *m;
    uam_clock     *clock;
    uam_link_port *port;
    uam_timer      t;
    uint64_t       period, hash;            /* hash: of what arrived when (logging set) */
    uint64_t       last;                    /* the tick the last message arrived at */
    unsigned       id, sent, got, limit;    /* limit 0: for ever */
    bool           logging;
} beacon;

static void beacon_done(beacon *b)
{
    if (b->limit && b->sent >= b->limit && b->got >= b->limit)
        uam_machine_stop(b->m, 0);
}

static void beacon_tick(void *ctx)
{
    beacon *b = ctx;
    const uint8_t f[4] = { (uint8_t)b->id, (uint8_t)b->sent, (uint8_t)(b->sent >> 8), 0x5A };
    uam_link_send(b->port, b->sent, 0, UAM_LINK_DATA, f, sizeof(f));
    b->sent++;
    if (!b->limit || b->sent < b->limit)
        uam_clock_arm(b->clock, &b->t, uam_clock_now(b->clock) + b->period);
    beacon_done(b);
}

static bool beacon_can(void *ctx) { (void)ctx; return true; }

static uint64_t fnv(uint64_t h, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++, v >>= 8)
        h = (h ^ (v & 0xFF)) * UINT64_C(0x100000001B3);
    return h;
}

static void beacon_rx(void *ctx, const uam_link_msg *msg)
{
    beacon *b = ctx;
    if (b->logging) {
        uint64_t v = 0;
        memcpy(&v, msg->data, msg->len < 8 ? msg->len : 8);
        b->hash = fnv(fnv(b->hash, v), uam_clock_now(b->clock));
    }
    b->got++;
    b->last = uam_clock_now(b->clock);
    beacon_done(b);
}

static void beacon_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    beacon *b = UAM_CONTAINER_OF(uam_device_of(brick), beacon, dev);
    uam_clock_arm(b->clock, &b->t, uam_clock_now(b->clock) + b->period);
}

static void beacon_destroy(uam_brick *brick)
{
    beacon *b = UAM_CONTAINER_OF(uam_device_of(brick), beacon, dev);
    uam_clock_cancel(b->clock, &b->t);
}

/* Offset 0: the messages received so far. */
static uam_status beacon_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    beacon *b = UAM_CONTAINER_OF(dev, beacon, dev);
    *val = off == 0 ? b->got : 0;
    return UAM_OK;
}

static uam_status beacon_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)dev, (void)off, (void)size, (void)val;
    return UAM_OK;
}

static const uam_device_ops beacon_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "wbench-beacon", .flags = UAM_BRICK_STATELESS,
               .reset = beacon_reset, .destroy = beacon_destroy },
    .read = beacon_read, .write = beacon_write,
};

static beacon *beacon_mk(uam_world *w, const char *name, unsigned id, uint64_t period,
                         uint64_t lat_ticks, unsigned limit, uint64_t hz)
{
    uam_machine *m = mk(w, name, 1, false, 0, hz);
    beacon *b = uam_device_new(m, "beacon", sizeof(*b), &beacon_ops);
    if (!b)
        die("cannot make a beacon");
    b->m = m;
    b->clock = uam_machine_clock(m);
    b->period = period;
    b->limit = limit;
    b->id = id;
    b->hash = UINT64_C(0xCBF29CE484222325);
    uam_timer_init(&b->t, beacon_tick, b);
    if (!lat_ticks)
        return b;                       /* no link: what it sends goes nowhere */
    if (!(b->port = uam_machine_add_link_port(m, "net", "wire", lat_ticks * 1000)))
        die("cannot add a link port");
    uam_link_port_set_frontend(b->port, beacon_can, beacon_rx, NULL, b);
    return b;
}

/* ---- toggler: a timer every `period` ticks changes a line ------------------------------ */

typedef struct toggler {
    uam_device   dev;
    uam_machine *m;
    uam_clock   *clock;
    uam_signal   out;
    uam_timer    t;
    uint64_t     period, last;              /* last: the tick the last change arrived at */
    unsigned     sent, got, limit;
} toggler;

static void toggler_done(toggler *g)
{
    if (g->sent >= g->limit && g->got >= g->limit)
        uam_machine_stop(g->m, 0);
}

static void toggler_tick(void *ctx)
{
    toggler *g = ctx;
    uam_signal_set(&g->out, !g->out.level);
    g->sent++;
    if (g->sent < g->limit)
        uam_clock_arm(g->clock, &g->t, uam_clock_now(g->clock) + g->period);
    toggler_done(g);
}

static void toggler_in(void *ctx, unsigned input, int level)
{
    (void)input, (void)level;
    toggler *g = ctx;
    if (!uam_world_sealed(uam_machine_world(g->m)))
        return;                         /* sealing hands the input its level */
    g->got++;
    g->last = uam_clock_now(g->clock);
    toggler_done(g);
}

static void toggler_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    toggler *g = UAM_CONTAINER_OF(uam_device_of(brick), toggler, dev);
    uam_clock_arm(g->clock, &g->t, uam_clock_now(g->clock) + g->period);
}

static void toggler_destroy(uam_brick *brick)
{
    toggler *g = UAM_CONTAINER_OF(uam_device_of(brick), toggler, dev);
    uam_clock_cancel(g->clock, &g->t);
}

static const uam_device_ops toggler_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "wbench-toggler", .flags = UAM_BRICK_STATELESS,
               .reset = toggler_reset, .destroy = toggler_destroy },
};

static toggler *toggler_mk(uam_world *w, const char *name, uint64_t period, unsigned limit,
                           uint64_t hz)
{
    uam_machine *m = mk(w, name, 1, false, 0, hz);
    toggler *g = uam_device_new(m, "tog", sizeof(*g), &toggler_ops);
    if (!g)
        die("cannot make a toggler");
    g->m = m;
    g->clock = uam_machine_clock(m);
    g->period = period;
    g->limit = limit;
    uam_signal_init(&g->out);
    uam_timer_init(&g->t, toggler_tick, g);
    uam_line_out(&g->dev.brick, "out", &g->out);
    uam_line_in(&g->dev.brick, "in", toggler_in, g, 0);
    return g;
}

/* ---- window: the reader's accesses made in the owner's space ------------------------- */

static uam_remote_stats window_stats(uam_machine *m)
{
    uam_remote_stats st = { 0 };
    if (uam_remote_get_stats(uam_space_region(uam_machine_space(m), "window"), &st) != UAM_OK)
        die("no window");
    return st;
}

/* lui s1,BASE; loop: lw t1,0x100(s1); addi t1,t1,1; sw t1,0x100(s1); bne t1,x0,loop:
 * one load and one store every four instructions, after the lui. */
static void put_rw_loop(uam_machine *m, uint32_t base)
{
    const uint32_t p[] = { rv_lui(S1, base), rv_i(0x03, 2, T1, S1, 0x100), rv_i(0x13, 0, T1, T1, 1),
                           rv_s(T1, S1, 0x100), rv_b(1, T1, X0, -12) };
    put_code(m, p, 5);
}

/* ---- snap: snapshot take and restore per machine ------------------------------------ */

static int cmp_d(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return x < y ? -1 : x > y;
}

static int snap(const char *board, const char *image, unsigned n, uint64_t warm, uint64_t k,
                unsigned rounds)
{
    uam_boards_register_stock();
    const uam_board *b = uam_board_find(board);
    if (!b || !n || !rounds)
        die("snap: no such board, or no machine or round");
    uam_world **w = calloc(n, sizeof(*w));
    uam_machine **m = calloc(n, sizeof(*m));
    uam_snapshot **s = calloc(n, sizeof(*s));
    double *r0 = calloc(rounds, sizeof(double)), *ri = calloc(rounds, sizeof(double));
    double *run = calloc(rounds, sizeof(double));
    if (!w || !m || !s || !r0 || !ri || !run)
        die("out of memory");
    double take = 0;
    for (unsigned i = 0; i < n; i++) {
        w[i] = uam_world_new();
        uam_board_config cfg = { .console = uam_chardev_null_create(w[i], "console") };
        if (b->build(w[i], &cfg) != UAM_OK)
            die("snap: the board was not built");
        seal(w[i]);
        m[i] = uam_world_machine(w[i], 0);
        uam_hart *h = uam_machine_default_hart(m[i]);
        uam_image_info info = { 0 };
        if (uam_load_image(uam_hart_space(h), h, image, uam_machine_reset_pc(m[i]), &info) != UAM_OK)
            die("snap: the image was not loaded");
        uam_machine_reset(m[i], info.entry);
        uam_machine_set_jit(m[i], true);
        uam_machine_run(m[i], warm);
        double t0 = now_s();
        if (uam_snapshot_take(m[i], &s[i]) != UAM_OK)
            die("snap: no snapshot");
        take += now_s() - t0;
    }
    const char *dir = getenv("TMPDIR");
    char path[4096];
    snprintf(path, sizeof(path), "%s/wbench-%ld.snap", dir && *dir ? dir : "/tmp", (long)getpid());
    long long file = -1;
    struct stat st;
    if (uam_snapshot_save(s[0], path) == UAM_OK && stat(path, &st) == 0)
        file = (long long)st.st_size;
    remove(path);
    uam_snapshot_info si;
    uam_snapshot_get_info(s[0], &si);
    for (unsigned r = 0; r < rounds; r++) {
        double t0 = now_s();
        uam_machine_run(m[0], k);
        double t1 = now_s();
        uam_snapshot_restore(m[0], s[0]);
        double t2 = now_s();
        for (unsigned i = 1; i < n; i++)
            uam_snapshot_restore(m[i], s[i]);
        double t3 = now_s();
        run[r] = t1 - t0;
        r0[r] = t2 - t1;
        ri[r] = n > 1 ? (t3 - t2) / (n - 1) : 0;
    }
    qsort(run, rounds, sizeof(double), cmp_d);
    qsort(r0, rounds, sizeof(double), cmp_d);
    qsort(ri, rounds, sizeof(double), cmp_d);
    printf("wbench: snap %s %u %llu %llu %u take_ms=%.3f file=%lld state=%zu run_us=%.3f "
           "restore_ran_us=%.3f restore_idle_us=%.3f\n", board, n, (unsigned long long)warm,
           (unsigned long long)k, rounds, take / n * 1e3, file, si.state_bytes,
           run[rounds / 2] * 1e6, r0[rounds / 2] * 1e6, ri[rounds / 2] * 1e6);
    for (unsigned i = 0; i < n; i++) {
        uam_snapshot_free(s[i]);
        uam_world_free(w[i]);
    }
    free(w), free(m), free(s), free(r0), free(ri), free(run);
    return 0;
}

/* ---- wsnap: a world's snapshot against its machines' ---------------------------------- */

/* Machine `name` of w as wsnap makes it: the store loop, RAM pages 2 to 15 not zero. */
static uam_machine *wsnap_mk(uam_world *w, const char *name, bool link)
{
    uam_machine *m = mk(w, name, 1, link, 1000, 1000000000u);
    return m;
}

static void wsnap_ready(uam_machine *m)
{
    put_rw_loop(m, 0x8000);
    static uint8_t fill[0xE000];
    for (size_t i = 0; i < sizeof(fill); i++)
        fill[i] = (uint8_t)(i * 7 + 1);
    if (uam_space_load_bytes(uam_machine_space(m), 0x2000, fill, sizeof(fill)) != UAM_OK)
        die("cannot fill the RAM");
    uam_machine_set_jit(m, true);
}

static double med_d(double *v, unsigned n)
{
    qsort(v, n, sizeof(double), cmp_d);
    return v[n / 2];
}

static int wsnap(unsigned n, uint64_t k, unsigned rounds, bool link)
{
    if (n < 2 || n > 64 || !rounds)
        die("wsnap: between 2 and 64 machines, a round at least");
    uam_world *one[64], *all = uam_world_new();
    uam_machine *m1[64];
    for (unsigned i = 0; i < n; i++) {
        char name[8];
        snprintf(name, sizeof(name), "m%u", i);
        one[i] = uam_world_new();
        m1[i] = wsnap_mk(one[i], name, link);
        seal(one[i]);
        wsnap_ready(m1[i]);
        wsnap_mk(all, name, link);
    }
    seal(all);
    for (unsigned i = 0; i < n; i++)
        wsnap_ready(uam_world_machine(all, i));
    /* On a little, every machine alike. */
    const uint64_t warm = 100000000;   /* 100 us of world time: 100000 instructions */
    for (unsigned i = 0; i < n; i++)
        uam_world_run(one[i], warm);
    uam_world_run(all, warm);

    double *ts = calloc(rounds, sizeof(double)), *tw = calloc(rounds, sizeof(double));
    double *rs = calloc(rounds, sizeof(double)), *rw = calloc(rounds, sizeof(double));
    uam_snapshot *s[64];
    uam_world_snapshot *ws = NULL;
    if (!ts || !tw || !rs || !rw)
        die("out of memory");
    for (unsigned r = 0; r < rounds; r++) {
        for (unsigned i = 0; i < n && r; i++) {
            uam_snapshot_forget(m1[i], s[i]);
            uam_snapshot_free(s[i]);
        }
        if (r) {
            uam_world_snapshot_forget(all, ws);
            uam_world_snapshot_free(ws);
        }
        double t0 = now_s();
        for (unsigned i = 0; i < n; i++)
            if (uam_snapshot_take(m1[i], &s[i]) != UAM_OK)
                die("wsnap: no snapshot");
        double t1 = now_s();
        if (uam_world_snapshot_take(all, &ws) != UAM_OK)
            die("wsnap: no world snapshot");
        double t2 = now_s();
        ts[r] = t1 - t0;
        tw[r] = t2 - t1;
    }
    /* Each round: every world on K instructions a machine, then restored; the two kinds in
     * turn first. */
    const uint64_t until = warm + k * 1000;
    for (unsigned r = 0; r < rounds; r++) {
        for (unsigned i = 0; i < n; i++)
            uam_world_run(one[i], until);
        uam_world_run(all, until);
        double a0, a1, b0, b1;
        if (r & 1) {
            a0 = now_s();
            for (unsigned i = 0; i < n; i++)
                uam_snapshot_restore(m1[i], s[i]);
            a1 = b0 = now_s();
            uam_world_snapshot_restore(all, ws);
            b1 = now_s();
        } else {
            b0 = now_s();
            uam_world_snapshot_restore(all, ws);
            b1 = a0 = now_s();
            for (unsigned i = 0; i < n; i++)
                uam_snapshot_restore(m1[i], s[i]);
            a1 = now_s();
        }
        rs[r] = a1 - a0;
        rw[r] = b1 - b0;
    }
    uint64_t ran = 0;
    for (unsigned i = 0; i < n; i++)
        ran += uam_machine_icount(m1[i]);
    printf("wbench: wsnap %u %llu %u %d take_sum_ms=%.4f take_world_ms=%.4f restore_sum_us=%.3f "
           "restore_world_us=%.3f insns=%llu\n", n, (unsigned long long)k, rounds, link,
           med_d(ts, rounds) * 1e3, med_d(tw, rounds) * 1e3, med_d(rs, rounds) * 1e6,
           med_d(rw, rounds) * 1e6, (unsigned long long)ran);
    for (unsigned i = 0; i < n; i++) {
        uam_snapshot_free(s[i]);
        uam_world_free(one[i]);
    }
    uam_world_snapshot_free(ws);
    uam_world_free(all);
    free(ts), free(tw), free(rs), free(rw);
    return 0;
}

/* ---- smoke: sixteen machines, every mode, twice ------------------------------------- */

#define SMOKE_N     16
#define SMOKE_UNTIL UINT64_C(1000000000)      /* 1 ms of world time, in picoseconds */

/* lui s1,DEV; lui a0,0x8; loop: lw t1,0(s1); add s2,s2,t1; addi t0,t0,1; sw s2,0(a0);
 * j loop: what the guest stores depends on when each message arrived. */
static void put_smoke_loop(uam_machine *m)
{
    const uint32_t p[] = { rv_lui(S1, DEV), rv_lui(A0, 0x8000), rv_i(0x03, 2, T1, S1, 0),
                           rv_add(S2, S2, T1), rv_i(0x13, 0, T0, T0, 1), rv_s(S2, A0, 0),
                           rv_j(-16) };
    put_code(m, p, 7);
}

/* One world of SMOKE_N machines (every second one at half the rate), each a busy hart and
 * a beacon, all on one broadcast bus (`linked`) or on no link at all; run to SMOKE_UNTIL;
 * the digest of what every machine ran, received and stored. */
static uint64_t smoke_once(bool linked, bool jit, uint64_t *msgs, uint64_t *insns)
{
    uam_world *w = uam_world_new();
    beacon *b[SMOKE_N];
    for (unsigned i = 0; i < SMOKE_N; i++) {
        char name[8];
        snprintf(name, sizeof(name), "m%u", i);
        uint64_t hz = i & 1 ? 500000000u : 1000000000u;
        b[i] = beacon_mk(w, name, i, 3000 + 97 * i, linked ? 10000 : 0, 0, hz);
        b[i]->logging = true;
        if (uam_space_map_device(uam_machine_space(b[i]->m), &b[i]->dev, DEV, 0x1000, NULL) != UAM_OK)
            die("cannot map the beacon");
    }
    seal(w);
    for (unsigned i = 0; i < SMOKE_N; i++) {
        put_smoke_loop(b[i]->m);
        uam_machine_set_jit(b[i]->m, jit);
    }
    if (uam_world_run(w, SMOKE_UNTIL))
        die("smoke: the world ended before its bound");
    uint64_t h = UINT64_C(0xCBF29CE484222325);
    *msgs = *insns = 0;
    for (unsigned i = 0; i < SMOKE_N; i++) {
        uam_machine *m = b[i]->m;
        uint64_t stored = 0;
        uam_space_read(uam_machine_space(m), 0x8000, 4, 0, &stored);
        h = fnv(h, uam_machine_icount(m));
        h = fnv(h, uam_clock_now(uam_machine_clock(m)));
        h = fnv(h, stored);
        h = fnv(h, b[i]->sent);
        h = fnv(h, b[i]->got);
        h = fnv(h, b[i]->hash);
        *msgs += b[i]->got;
        *insns += uam_machine_icount(m);
    }
    uam_world_free(w);
    return h;
}

/* A world of two linked beacons whose hub is set to `sync`: sealing refuses it, naming the
 * hub and exact time. */
static bool smoke_refused(uam_link_sync sync)
{
    uam_world *w = uam_world_new();
    hub_mode(w, sync);
    beacon_mk(w, "a", 0, 3000, 10000, 0, 1000000000u);
    beacon_mk(w, "b", 1, 3000, 10000, 0, 1000000000u);
    uam_status st = uam_world_seal(w);   /* its "fit:" line goes to the log */
    const char *why = uam_world_fit_error(w);
    bool ok = st != UAM_OK && why && strstr(why, "world's hub") && strstr(why, "exact");
    uam_world_free(w);
    return ok;
}

static int smoke(void)
{
    static const struct { bool linked; const char *name; } kinds[] = {
        { true, "exact" }, { false, "apart" },
    };
    int bad = 0;
    for (unsigned i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
        uint64_t first = 0;
        for (int jit = 0; jit < 2; jit++) {
            uint64_t m1, i1, m2, i2;
            uint64_t d1 = smoke_once(kinds[i].linked, jit, &m1, &i1);
            uint64_t d2 = smoke_once(kinds[i].linked, jit, &m2, &i2);
            bool ok = d1 == d2 && m1 == m2 && i1 == i2 && (m1 > 0) == kinds[i].linked
                      && (!jit || d1 == first);
            first = d1;
            printf("smoke: %u machines %s %s digest=%016llx messages=%llu insns=%llu%s\n",
                   SMOKE_N, kinds[i].name, jit ? "jit" : "interp", (unsigned long long)d1,
                   (unsigned long long)m1, (unsigned long long)i1,
                   ok ? "" : " DIFFERS");
            if (!ok)
                printf("smoke: second run digest=%016llx messages=%llu insns=%llu\n",
                       (unsigned long long)d2, (unsigned long long)m2, (unsigned long long)i2);
            bad |= !ok;
        }
    }
    static const struct { uam_link_sync sync; const char *name; } refused[] = {
        { UAM_LINK_FREE, "free" }, { UAM_LINK_LOOSE, "loose" },
    };
    for (unsigned i = 0; i < sizeof(refused) / sizeof(refused[0]); i++) {
        bool ok = smoke_refused(refused[i].sync);
        printf("smoke: %s time between machines of one process refused at sealing%s\n",
               refused[i].name, ok ? "" : ": NOT REFUSED");
        bad |= !ok;
    }
    printf("smoke: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}

/* ---- fuzz: the harness beside an idle or a live machine ------------------------------- */

static int fuzz(const char *mode, const char *target, const char *peer, unsigned n)
{
    const bool alone = !strcmp(mode, "alone"), whole = !strcmp(mode, "whole"),
               live = !strcmp(mode, "live"), joined = live || !strcmp(mode, "joined");
    if (!alone && !whole && !joined && strcmp(mode, "idle"))
        die("fuzz: MODE is alone, idle, whole, joined or live");
    uam_world *w = uam_world_new();
    uam_board_image images[2] = { { "a", target }, { "b", peer } };
    uam_board_option opt = alone ? (uam_board_option){ "only", "a" }
                                 : (uam_board_option){ "join", "none" };
    uam_board_config cfg = { .options = &opt, .n_options = joined ? 0 : 1,
                             .images = images, .n_images = 2 };
    if (test_board_pair.build(w, &cfg) != UAM_OK)
        die("fuzz: the board was not built");
    seal(w);
    uam_machine *m = uam_world_machine(w, 0);
    for (unsigned k = 0; k < uam_world_nmachines(w); k++)
        uam_machine_set_jit(uam_world_machine(w, k), true);
    uint64_t begin, sz;
    if (uam_elf_symbol(target, "fuzz_iteration", &begin, &sz, NULL) != UAM_OK)
        die("fuzz: no fuzz_iteration in the target");
    uam_fuzz_config fc = { .begin_pc = begin, .iter_insns = 200000, .boot_insns = 10000000,
                           .crash_exc = UAM_FUZZ_EXC_DEFAULT };
    char err[300];
    uam_fuzz *f = uam_fuzz_create(m, &fc, err, sizeof(err));
    uam_fuzz_result r;
    if (!f || uam_fuzz_set_block_coverage(f) != UAM_OK
        || uam_fuzz_select_route(f, "uart0", err, sizeof(err)) != UAM_OK
        || uam_fuzz_boot(f, &r) != UAM_OK)
        die("fuzz: the harness did not boot");
    /* inputs of 2 to 17 bytes that reach none of the targets' planted bugs */
    uint8_t in[17];
    uint32_t x = 2463534242u;
    double t0 = now_s();
    for (unsigned i = 0; i < n; i++) {
        x ^= x << 13; x ^= x >> 17; x ^= x << 5;
        const size_t len = 2 + x % 16;
        for (size_t k = 0; k < len; k++) {
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            in[k] = (uint8_t)('a' + x % 26);
        }
        if (live) {
            in[0] = 'Q';
            in[1] = (uint8_t)(in[1] == 9 ? 10 : in[1]);
        }
        if (whole && uam_world_snapshot_restore(w, uam_fuzz_world_snapshot(f)) != UAM_OK)
            die("fuzz: no restore");
        if (uam_fuzz_run_one(f, in, len, &r) != UAM_OK || r.verdict != UAM_FUZZ_OK)
            die("fuzz: an input did not end ok");
    }
    double t1 = now_s();
    const uam_fuzz_stats *st = uam_fuzz_get_stats(f);
    printf("wbench: fuzz %s time=%.6f insns=0 execs=%u execs_s=%.1f restored=%llu kept=%llu\n",
           mode, t1 - t0, n, n / (t1 - t0), (unsigned long long)st->machines_restored,
           (unsigned long long)st->machines_kept);
    uam_fuzz_destroy(f);
    uam_world_free(w);
    return 0;
}

/* ---- step 9: the threaded runner's shapes (REDESIGN 22.11, 22.12) ------------------- */

/* The runner a shape runs under. */
typedef struct runner_spec {
    bool     threads;       /* the threaded runner (22.8); else the turn runner */
    unsigned workers;       /* threads=K: 0, the default */
    uint64_t group_ticks;   /* group=TICKS: 0, windows only */
} runner_spec;

static bool runner_parse(const char *s, runner_spec *r)
{
    *r = (runner_spec){ 0 };
    if (!strcmp(s, "turn"))
        return true;
    if (strncmp(s, "threads", 7))
        return false;
    r->threads = true;
    s += 7;
    if (*s == '=') {
        char *end;
        r->workers = (unsigned)strtoul(s + 1, &end, 0);
        s = end;
    }
    if (!strncmp(s, ",group=", 7)) {
        char *end;
        r->group_ticks = strtoull(s + 7, &end, 0);
        s = end;
    }
    return !*s;
}

/* Place the runner before sealing; false: the runner is not built. The turn runner is the
 * world's own (placed by sealing when none is); the threaded runner (step 9's T3) with K
 * workers and group_below in world units (the shapes' machines run at 1 GHz: a tick is
 * 1000 ps). */
static bool runner_place(uam_world *w, const runner_spec *r)
{
    if (!r->threads)
        return true;
    return uam_world_add_threaded_runner(w, "runner", &(uam_threaded_runner_config){
               .threads = r->workers, .group_below = r->group_ticks * 1000 }) != NULL;
}

typedef enum { T_BUSY, T_APART, T_BEACON, T_WIRE } tkind;

/* What one run of a shape gave. */
typedef struct tresult {
    bool     built;          /* false: its runner is not built */
    double   secs, cpu;      /* wall time; the process's processor time (every thread's) */
    uint64_t insns, events, digest;
} tresult;

/* The device of tbeacon and twire: every `period` ticks it sends its guest's word on its
 * port, or changes its line; what arrives (a message's word, a change's level) it folds,
 * with the tick it arrived at, into the RAM word its guest adds into its loop. */
#define T_WORD 0x8000u   /* the guest's word (sw s2) */
#define T_FOLD 0x8100u   /* what arrived, folded */

typedef struct tdev {
    uam_device     dev;
    uam_machine   *m;
    uam_clock     *clock;
    uam_space     *space;
    uam_link_port *port;
    uam_signal     out;
    uam_timer      t;
    uint64_t       period, got;
    uint32_t       fold;
} tdev;

static void tdev_take(tdev *d, uint32_t v)
{
    d->got++;
    d->fold = (d->fold * 0x9E3779B1u) ^ (v + (uint32_t)uam_clock_now(d->clock));
    uam_space_write(d->space, T_FOLD, 4, 0, d->fold);
}

static void tdev_tick(void *ctx)
{
    tdev *d = ctx;
    if (d->port) {
        uint64_t v = 0;
        uam_space_read(d->space, T_WORD, 4, 0, &v);
        const uint8_t f[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
        uam_link_send(d->port, 0, 0, UAM_LINK_DATA, f, sizeof(f));
    } else {
        uam_signal_set(&d->out, !d->out.level);
    }
    uam_clock_arm(d->clock, &d->t, uam_clock_now(d->clock) + d->period);
}

static void tdev_rx(void *ctx, const uam_link_msg *msg)
{
    uint32_t v = 0;
    memcpy(&v, msg->data, msg->len < 4 ? msg->len : 4);
    tdev_take(ctx, v);
}

static void tdev_in(void *ctx, unsigned input, int level)
{
    (void)input;
    tdev *d = ctx;
    if (uam_world_sealed(uam_machine_world(d->m)))   /* sealing hands the input its level */
        tdev_take(d, (uint32_t)level + 1);
}

static void tdev_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    tdev *d = UAM_CONTAINER_OF(uam_device_of(brick), tdev, dev);
    if (d->period)
        uam_clock_arm(d->clock, &d->t, uam_clock_now(d->clock) + d->period);
}

static void tdev_destroy(uam_brick *brick)
{
    tdev *d = UAM_CONTAINER_OF(uam_device_of(brick), tdev, dev);
    uam_clock_cancel(d->clock, &d->t);
}

static const uam_device_ops tdev_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "wbench-fold", .flags = UAM_BRICK_STATELESS,
               .reset = tdev_reset, .destroy = tdev_destroy },
};

/* lui s1,0x8; loop: lw t1,0x100(s1); add s2,s2,t1; addi t0,t0,1; sw s2,0(s1); j loop:
 * five instructions, every one of RAM, adding what arrived. */
static void put_fold_loop(uam_machine *m)
{
    const uint32_t p[] = { rv_lui(S1, T_WORD), rv_i(0x03, 2, T1, S1, T_FOLD - T_WORD),
                           rv_add(S2, S2, T1), rv_i(0x13, 0, T0, T0, 1), rv_s(S2, S1, 0),
                           rv_j(-16) };
    put_code(m, p, 6);
}

/* One run of a shape: n machines, latency `lat` ticks, period `period` ticks, `t` ticks
 * each, under runner r, on the JIT or the interpreter. */
static tresult tshape(tkind kind, unsigned n, uint64_t lat, uint64_t period, uint64_t t,
                      const runner_spec *r, bool jit)
{
    const uint64_t ghz = 1000000000u;
    tresult res = { .built = true };
    if (n < 1 || n > 64 || (kind != T_APART && n < 2))
        die("between 1 (tapart) or 2 and 64 machines");
    uam_world *w = uam_world_new();
    if (!runner_place(w, r)) {
        uam_world_free(w);
        res.built = false;
        return res;
    }
    uam_machine *ms[64];
    tdev *ds[64] = { 0 };
    for (unsigned i = 0; i < n; i++) {
        char name[8];
        snprintf(name, sizeof(name), "m%u", i);
        ms[i] = mk(w, name, 1, kind == T_BUSY, lat, ghz);
        if (kind != T_BEACON && kind != T_WIRE)
            continue;
        tdev *d = ds[i] = uam_device_new(ms[i], "fold", sizeof(*d), &tdev_ops);
        if (!d)
            die("cannot make a device");
        d->m = ms[i];
        d->clock = uam_machine_clock(ms[i]);
        d->space = uam_machine_space(ms[i]);
        d->period = period;
        uam_timer_init(&d->t, tdev_tick, d);
        if (kind == T_BEACON) {
            if (!(d->port = uam_machine_add_link_port(ms[i], "net", "wire", lat * 1000)))
                die("cannot add a link port");
            uam_link_port_set_frontend(d->port, beacon_can, tdev_rx, NULL, d);
        } else {
            uam_signal_init(&d->out);
            uam_line_out(&d->dev.brick, "out", &d->out);
            uam_line_in(&d->dev.brick, "in", tdev_in, d, 0);
        }
    }
    for (unsigned i = 0; kind == T_WIRE && i < n; i++) {
        char out[32], in[32];
        snprintf(out, sizeof(out), "m%u/fold:out", i);
        snprintf(in, sizeof(in), "m%u/fold:in", (i + 1) % n);
        if (uam_wire_cross_named(w, out, in, lat * 1000) != UAM_OK)
            die("cannot draw a cross wire");
    }
    seal(w);
    for (unsigned i = 0; i < n; i++) {
        if (kind == T_BUSY || kind == T_APART)
            put_loop(ms[i]);
        else
            put_fold_loop(ms[i]);
        uam_machine_set_jit(ms[i], jit);
    }
    double t0 = now_s(), c0 = cpu_s();
    if (uam_world_run(w, t * 1000))
        die("the world ended before its bound");
    res.secs = now_s() - t0;
    res.cpu = cpu_s() - c0;
    res.digest = UINT64_C(0xCBF29CE484222325);
    for (unsigned i = 0; i < n; i++) {
        uint64_t word = 0;
        uam_space_read(uam_machine_space(ms[i]), T_WORD, 4, 0, &word);
        res.insns += uam_machine_icount(ms[i]);
        res.events += ds[i] ? ds[i]->got : 0;
        res.digest = fnv(fnv(res.digest, word), uam_machine_icount(ms[i]));
    }
    uam_world_free(w);
    return res;
}

static int tsmoke(void)
{
    static const struct { tkind kind; const char *name; unsigned n; uint64_t lat, period; bool events; } shapes[] = {
        { T_BUSY, "tbusy", 4, 1024, 0, false },     { T_BUSY, "tbusy", 2, 4096, 0, false },
        { T_APART, "tapart", 1, 0, 0, false },      { T_APART, "tapart", 3, 0, 0, false },
        { T_BEACON, "tbeacon", 4, 1024, 1000, true }, { T_BEACON, "tbeacon", 3, 1024, 0, false },
        { T_WIRE, "twire", 4, 1024, 1000, true },   { T_WIRE, "twire", 3, 1024, 0, false },
    };
    const uint64_t t = 2000000;
    const runner_spec turn = { 0 }, thr = { .threads = true }, two = { .threads = true, .workers = 2 };
    int bad = 0;
    for (unsigned i = 0; i < sizeof(shapes) / sizeof(shapes[0]); i++) {
        tresult a = tshape(shapes[i].kind, shapes[i].n, shapes[i].lat, shapes[i].period, t, &turn, false);
        tresult b = tshape(shapes[i].kind, shapes[i].n, shapes[i].lat, shapes[i].period, t, &turn, true);
        tresult c = tshape(shapes[i].kind, shapes[i].n, shapes[i].lat, shapes[i].period, t, &turn, true);
        tresult d = tshape(shapes[i].kind, shapes[i].n, shapes[i].lat, shapes[i].period, t, &thr, true);
        tresult e = tshape(shapes[i].kind, shapes[i].n, shapes[i].lat, shapes[i].period, t, &two, true);
        bool ok = a.insns == shapes[i].n * t && b.insns == a.insns && c.insns == a.insns
                  && a.digest == b.digest && b.digest == c.digest && a.events == b.events
                  && b.events == c.events && (a.events > 0) == shapes[i].events && d.built
                  && d.insns == b.insns && d.digest == b.digest && d.events == b.events
                  && e.built && e.insns == b.insns && e.digest == b.digest && e.events == b.events;
        printf("tsmoke: %s %u %llu %llu %llu insns=%llu events=%llu digest=%016llx "
               "threads=%s%s\n", shapes[i].name, shapes[i].n, (unsigned long long)shapes[i].lat,
               (unsigned long long)shapes[i].period, (unsigned long long)t,
               (unsigned long long)a.insns, (unsigned long long)a.events,
               (unsigned long long)a.digest,
               !d.built ? "not built" : d.digest == b.digest && e.digest == b.digest ? "equal"
                                                                                    : "differs",
               ok ? "" : " WRONG");
        bad |= !ok;
    }
    printf("tsmoke: %s\n", bad ? "FAIL" : "PASS");
    return bad;
}

/* tbusy N L T, tapart N T, tbeacon N L P T, twire N L P T, each [RUNNER]. */
static int tmain(int argc, char **argv)
{
    const char *shape = argv[1];
    tkind kind;
    int nargs;
    if (!strcmp(shape, "tbusy"))
        kind = T_BUSY, nargs = 3;
    else if (!strcmp(shape, "tapart"))
        kind = T_APART, nargs = 2;
    else if (!strcmp(shape, "tbeacon"))
        kind = T_BEACON, nargs = 4;
    else if (!strcmp(shape, "twire"))
        kind = T_WIRE, nargs = 4;
    else
        return -1;
    if (argc < 2 + nargs || argc > 3 + nargs) {
        fprintf(stderr, "usage: wbench %s %s [RUNNER] (see tests/bench/wbench.c)\n", shape,
                nargs == 2 ? "N T" : nargs == 3 ? "N L T" : "N L P T");
        return 2;
    }
    uint64_t a[4] = { 0 };
    for (int i = 0; i < nargs; i++)
        a[i] = strtoull(argv[2 + i], NULL, 0);
    runner_spec r;
    const char *rs = argc > 2 + nargs ? argv[2 + nargs] : "turn";
    if (!runner_parse(rs, &r)) {
        fprintf(stderr, "wbench: runner %s: turn or threads[=K][,group=TICKS]\n", rs);
        return 2;
    }
    const unsigned n = (unsigned)a[0];
    const uint64_t lat = kind == T_APART ? 0 : a[1];
    const uint64_t period = kind == T_BEACON || kind == T_WIRE ? a[2] : 0;
    const uint64_t t = a[nargs - 1];
    tresult res = tshape(kind, n, lat, period, t, &r, true);
    printf("wbench: %s", shape);
    for (int i = 2; i < 2 + nargs; i++)
        printf(" %s", argv[i]);
    printf(" %s", rs);
    if (!res.built) {
        printf(" not built\n");
        return 3;
    }
    printf(" time=%.6f cpu=%.6f insns=%llu", res.secs, res.cpu, (unsigned long long)res.insns);
    if (kind == T_BEACON || kind == T_WIRE)
        printf(" events=%llu digest=%016llx", (unsigned long long)res.events,
               (unsigned long long)res.digest);
    printf("\n");
    return 0;
}

/* ---- the timed shapes ------------------------------------------------------------ */

int main(int argc, char **argv)
{
    if (argc >= 2 && !strcmp(argv[1], "smoke"))
        return smoke();
    if (argc >= 2 && !strcmp(argv[1], "tsmoke"))
        return tsmoke();
    if (argc >= 2 && argv[1][0] == 't') {
        int rc = tmain(argc, argv);
        if (rc >= 0)
            return rc;
    }
    if (argc >= 6 && !strcmp(argv[1], "wsnap"))
        return wsnap((unsigned)strtoul(argv[2], NULL, 0), strtoull(argv[3], NULL, 0),
                     (unsigned)strtoul(argv[4], NULL, 0), atoi(argv[5]) != 0);
    if (argc >= 6 && !strcmp(argv[1], "fuzz"))
        return fuzz(argv[2], argv[3], argv[4], (unsigned)strtoul(argv[5], NULL, 0));
    if (argc >= 8 && !strcmp(argv[1], "snap"))
        return snap(argv[2], argv[3], (unsigned)strtoul(argv[4], NULL, 0),
                    strtoull(argv[5], NULL, 0), strtoull(argv[6], NULL, 0),
                    (unsigned)strtoul(argv[7], NULL, 0));
    if (argc < 3) {
        fprintf(stderr, "usage: wbench SHAPE ARGS... (see tests/bench/wbench.c)\n");
        return 2;
    }
    const char *mode = argv[1];
    uint64_t a1 = strtoull(argv[2], NULL, 0), a2 = argc > 3 ? strtoull(argv[3], NULL, 0) : 0;
    uint64_t a3 = argc > 4 ? strtoull(argv[4], NULL, 0) : 0;
    const uint64_t ghz = 1000000000u;
    uam_world *w = uam_world_new();
    double t0 = 0, t1 = 0;
    uint64_t insns = 0;
    char extra[128] = "";
    if (!strcmp(mode, "one") || !strcmp(mode, "harts")) {
        bool one = !strcmp(mode, "one");
        uint64_t t = one ? a1 : a2;
        uam_machine *m = mk(w, "a", one ? 1 : 2, false, 0, ghz);
        seal(w);
        put_loop(m);
        uam_machine_set_jit(m, true);
        if (!one)
            uam_machine_set_quantum(m, (uint32_t)a1);
        t0 = now_s();
        uam_machine_run(m, 2 * t);
        t1 = now_s();
        insns = uam_machine_icount(m);
    } else if (!strcmp(mode, "free") || !strcmp(mode, "exact")
               || !strcmp(mode, "freen") || !strcmp(mode, "exactn")) {
        bool n_form = mode[strlen(mode) - 1] == 'n';
        bool exact = mode[0] == 'e';
        unsigned n = n_form ? (unsigned)a1 : 2;
        uint64_t q = n_form ? a2 : a1, t = n_form ? a3 : a2;
        if (n < 2 || n > 64)
            die("between 2 and 64 machines");
        if (exact && !n_form)
            uam_link_hub_add_bus(uam_world_link_hub(w), "wire", UAM_LINK_POINT_TO_POINT, 0);
        uam_machine *ms[64];
        for (unsigned i = 0; i < n; i++) {
            char name[8];
            if (n_form)
                snprintf(name, sizeof(name), "m%u", i);
            else
                snprintf(name, sizeof(name), "%c", 'a' + i);
            ms[i] = mk(w, name, 1, exact, q, ghz);
        }
        seal(w);
        for (unsigned i = 0; i < n; i++) {
            put_loop(ms[i]);
            uam_machine_set_jit(ms[i], true);
        }
        t0 = now_s();
        if (exact)
            uam_world_run(w, t * 1000);
        else
            free_turns(ms, n, q, t);
        t1 = now_s();
        for (unsigned i = 0; i < n; i++)
            insns += uam_machine_icount(ms[i]);
    } else if (!strcmp(mode, "beacon") || !strcmp(mode, "beaconbusy")) {
        uam_link_hub_add_bus(uam_world_link_hub(w), "wire", UAM_LINK_POINT_TO_POINT, 0);
        beacon *a = beacon_mk(w, "a", 0, a2, a1, (unsigned)a3, ghz);
        beacon *b = beacon_mk(w, "b", 1, a2 + 1, a1, (unsigned)a3, ghz);
        seal(w);
        static const uint32_t spin[] = { 0x0000006Fu };
        if (!strcmp(mode, "beaconbusy"))
            put_loop(a->m), put_loop(b->m);
        else
            put_code(a->m, spin, 1), put_code(b->m, spin, 1);
        uam_machine_set_jit(a->m, true);
        uam_machine_set_jit(b->m, true);
        t0 = now_s();
        uam_world_run(w, UAM_LINK_NEVER);
        t1 = now_s();
        insns = uam_machine_icount(a->m) + uam_machine_icount(b->m);
        /* now: when the last message arrived (a machine that stops from a timer while
         * its hart idles may stand later, its clock skipped ahead) */
        snprintf(extra, sizeof(extra), " msgs=%u now=%llu", a->got + b->got,
                 (unsigned long long)(a->last > b->last ? a->last : b->last));
    } else if (!strcmp(mode, "wire")) {
        toggler *a = toggler_mk(w, "a", a2, (unsigned)a3, ghz);
        toggler *b = toggler_mk(w, "b", a2 + 1, (unsigned)a3, ghz);
        if (uam_wire_cross_named(w, "a/tog:out", "b/tog:in", a1 * 1000) != UAM_OK
            || uam_wire_cross_named(w, "b/tog:out", "a/tog:in", a1 * 1000) != UAM_OK)
            die("cannot draw the cross wires");
        seal(w);
        static const uint32_t spin[] = { 0x0000006Fu };
        put_code(a->m, spin, 1), put_code(b->m, spin, 1);
        uam_machine_set_jit(a->m, true);
        uam_machine_set_jit(b->m, true);
        t0 = now_s();
        uam_world_run(w, UAM_LINK_NEVER);
        t1 = now_s();
        insns = uam_machine_icount(a->m) + uam_machine_icount(b->m);
        snprintf(extra, sizeof(extra), " changes=%u now=%llu", a->got + b->got,
                 (unsigned long long)(a->last > b->last ? a->last : b->last));
    } else if (!strcmp(mode, "window") || !strcmp(mode, "ownram") || !strcmp(mode, "catchup")
               || !strcmp(mode, "catchup2") || !strcmp(mode, "chain")) {
        /* b reads a through its window; chain: b reads m, which reads a in turn */
        const bool chain = !strcmp(mode, "chain"), idle = !strcmp(mode, "window")
                           || !strcmp(mode, "ownram");
        uam_machine *a = mk(w, "a", !strcmp(mode, "catchup2") ? 2 : 1, false, 0, ghz);
        uam_machine *mid = chain ? mk(w, "m", 1, false, 0, ghz) : NULL;
        uam_machine *b = mk(w, "b", 1, false, 0, ghz);
        uam_machine *own = chain ? mid : a;
        if (uam_space_map_remote(uam_machine_space(b), "window", WINDOW, 0x1000,
                                 uam_machine_space(own), 0, NULL) != UAM_OK
            || (chain && uam_space_map_remote(uam_machine_space(mid), "window", WINDOW, 0x1000,
                                              uam_machine_space(a), 0, NULL) != UAM_OK))
            die("cannot map the window");
        seal(w);
        static const uint32_t wait[] = { 0x10500073u, 0xFFDFF06Fu };   /* wfi; j .-4 */
        if (idle)
            put_code(a, wait, 2);            /* waits for ever: nothing to catch up */
        else
            put_loop(a);
        if (chain)
            put_rw_loop(mid, WINDOW);
        put_rw_loop(b, strcmp(mode, "ownram") ? WINDOW : 0x8000);
        uam_machine_set_jit(a, true);
        if (mid)
            uam_machine_set_jit(mid, true);
        uam_machine_set_jit(b, true);
        t0 = now_s();
        uam_world_run(w, 5 * a1 * (1000000000000u / ghz));   /* the study's count: 5K ticks */
        t1 = now_s();
        insns = uam_machine_icount(b);
        uam_remote_stats st = window_stats(b);
        snprintf(extra, sizeof(extra), " accesses=%llu catchups=%llu owner_insns=%llu ahead=%llu",
                 (unsigned long long)((insns - 1) / 4 * 2), (unsigned long long)st.catch_ups,
                 (unsigned long long)uam_machine_icount(own), (unsigned long long)st.ahead);
    } else {
        fprintf(stderr, "wbench: unknown shape %s\n", mode);
        return 2;
    }
    printf("wbench: %s", mode);
    for (int i = 2; i < argc; i++)
        printf(" %s", argv[i]);
    printf(" time=%.6f insns=%llu%s\n", t1 - t0, (unsigned long long)insns, extra);
    uam_world_free(w);
    return 0;
}
