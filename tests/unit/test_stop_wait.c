/*
 * test_stop_wait.c - The run-loop quirk of REDESIGN 21.17, pinned for step 9's T1 (22.13):
 * a stop requested from a device's timer while every hart of the machine waits.
 *
 * Machine b sleeps in wfi with no interrupt enabled; a timer of its own device ("stopper")
 * calls uam_machine_stop(b, 5) at tick 1000 (1 us: every clock here runs at 1 GHz). Two
 * forms: with no later timer, and with a later one (a timer of the same device armed for
 * tick 2000 that does nothing). Two settings: a world of two machines under the turn
 * runner (a busy machine a and b on one bus, ports of 100 ns; UAM_WORLD_END_FIRST, as
 * uam-run runs a world), and a board of one (a world of b alone, run with uam_machine_run,
 * as uam-run runs a board of one machine; uam-run maps UAM_STOP_DEADLOCK to exit 125).
 * Each on the interpreter and on the JIT, alike. tests/runner/stop-wait-run.sh has the
 * board of one through uam-run itself.
 *
 * What is right (the default mode; the `stop-wait` test, registered as an expected failure
 * until T1 fixes the run loop): the stop is seen at the tick asked, wherever the turn was
 * cut. b stands at tick 1000 and stopped for the request with status 5; under END_FIRST the
 * world's run ends there, ended by b (under END_ALL a runs on to the bound); a board of one
 * returns UAM_STOP_REQUEST at tick 1000. (A stop stays pending after the run it stopped,
 * as any uam_machine_stop's does, until withdrawn.)
 *
 * What the tree does today (`today` mode, the `stop-wait-today` test: these exact values,
 * which T1 inverts; T1 deletes this mode and lets `stop-wait` pass): the run loop fires the
 * timer, then goes idle without looking at the request (src/exec/run.c, idle; run_loop.inc,
 * step 3).
 *   - No later timer: the idle finds nothing armed and returns UAM_STOP_DEADLOCK. In the
 *     world b's turn ends parked with the stop pending; END_FIRST does not end the run, a
 *     runs on to the 20 us bound, and b's reason stays UAM_STOP_NONE. A board of one gets
 *     UAM_STOP_DEADLOCK (exit 125, not the status 5), its stop still pending.
 *   - A later timer: the idle skips the clock to the least of that timer and the turn's
 *     limit before the request is seen. In the world b stands at its grant (1.2 us with
 *     ports of 100 ns: a runs first to 100 ns, then the two alternate in steps of 100 ns,
 *     and b's turn from 1.0 us runs to a's 1.1 us plus 100 ns); with ports of 400 ns at 1.6
 *     us (a to 0.4, b to 0.8, a to 1.2, b's turn from 0.8 to 1.6); with the run cut every
 *     333 ns (uam_world_run bounds) at 1.199 us (both at 0.999 at the third cut, a to
 *     1.099, b's turn from 0.999 to 1.199); under UAM_WORLD_END_ALL as under END_FIRST.
 *     The stop is "seen" wherever its turn happened to end: a function of the graph and of
 *     the cuts, which 2.1 says must not show. A board of one stands at the later timer's tick
 *     2000, or at its time limit when that comes first (1500).
 * Every value is the turn runner's and deterministic: a function of the graph and the cuts.
 * On threads (step 9) the cuts are host-timed, so the quirk would be a determinism defect.
 *
 * The same family, found by T0's tester (tests/threads/dtester.c): the idle's stall count
 * (max_stall, a livelock's detection; uam-run's default 4194304) counts a turn's end as a
 * round, so where a waiting machine is cut moves its livelock and its snapshot's digest.
 * Probed on a board of one (max_stall 50, a timer every 1000 ticks): right, the livelock at
 * the same tick in one run and cut every 333 ticks; today 50000 and 12654.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/clock.h"
#include "uam/device.h"
#include "uam/isa/riscv.h"
#include "uam/link.h"
#include "uam/machine.h"
#include "uam/space.h"
#include "uam/world.h"

static int n_checks, n_failed;
static bool use_jit;   /* every machine on the JIT (else the interpreter) */

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__,      \
                    use_jit ? "jit" : "interp");                           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

#define GHZ      UINT64_C(1000000000)
#define STOP_AT  UINT64_C(1000)          /* ticks: 1 us */
#define LATER_AT UINT64_C(2000)
#define STATUS   5
#define BOUND    UINT64_C(20000000)      /* 20 us, in picoseconds */
#define US(x)    ((uint64_t)((x) * 1000000.0 + 0.5))   /* microseconds as picoseconds */

/* ---- the stopper: a timer that stops its machine, and maybe a later one -------------- */

typedef struct stopper {
    uam_device   dev;
    uam_machine *m;
    uam_clock   *clock;
    uam_timer    stop, later;
    bool         has_stop, has_later;
    uint64_t     every;                  /* the later timer again every so many ticks (0: once) */
    uint64_t     fired_at;               /* the tick its stop was asked at (0: not yet) */
} stopper;

static void stopper_stop(void *ctx)
{
    stopper *s = ctx;
    s->fired_at = uam_clock_now(s->clock);
    uam_machine_stop(s->m, STATUS);
}

static void stopper_later(void *ctx)
{
    stopper *s = ctx;
    if (s->every)
        uam_clock_arm(s->clock, &s->later, uam_clock_now(s->clock) + s->every);
}

static void stopper_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    stopper *s = UAM_CONTAINER_OF(uam_device_of(brick), stopper, dev);
    if (s->has_stop)
        uam_clock_arm(s->clock, &s->stop, STOP_AT);
    if (s->has_later)
        uam_clock_arm(s->clock, &s->later, s->every ? s->every : LATER_AT);
}

static void stopper_destroy(uam_brick *brick)
{
    stopper *s = UAM_CONTAINER_OF(uam_device_of(brick), stopper, dev);
    uam_clock_cancel(s->clock, &s->stop);
    uam_clock_cancel(s->clock, &s->later);
}

static const uam_device_ops stopper_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-stopper", .flags = UAM_BRICK_STATELESS,
               .reset = stopper_reset, .destroy = stopper_destroy },
};

static void die(const char *what)
{
    fprintf(stderr, "test_stop_wait: %s\n", what);
    exit(2);
}

/* Machine `name` of w: one RV32 hart at 0x1000, 64 KiB of RAM, a clock of 1 GHz; asleep in
 * wfi (no interrupt enabled: it never wakes) or spinning in place. */
static uam_machine *machine(uam_world *w, const char *name, bool sleeps)
{
    uam_machine *m = uam_machine_new(w, name);
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32)
        || uam_space_map_ram(uam_machine_space(m), "ram", 0, 1u << 16) != UAM_OK
        || uam_clock_set_hz(uam_machine_clock(m), GHZ) != UAM_OK)
        die("cannot make a machine");
    static const uint32_t spin[1] = { 0x0000006Fu };                   /* j . */
    static const uint32_t sleep[2] = { 0x10500073u, 0xFFDFF06Fu };     /* wfi; j .-4 */
    if (uam_space_load_bytes(uam_machine_space(m), 0x1000, sleeps ? (const void *)sleep
                             : (const void *)spin, sleeps ? sizeof(sleep) : sizeof(spin)) != UAM_OK)
        die("cannot place the code");
    uam_machine_set_reset_pc(m, 0x1000);
    return m;
}

static stopper *stopper_new(uam_machine *m, bool later)
{
    stopper *s = uam_device_new(m, "stopper", sizeof(*s), &stopper_ops);
    if (!s)
        die("cannot make the stopper");
    s->m = m;
    s->clock = uam_machine_clock(m);
    s->has_stop = true;
    s->has_later = later;
    uam_timer_init(&s->stop, stopper_stop, s);
    uam_timer_init(&s->later, stopper_later, s);
    return s;
}

/* ---- a world of two ------------------------------------------------------------------ */

typedef struct outcome {
    bool            ended;         /* uam_world_run's result (the last piece's when cut) */
    int             ended_by;
    uam_stop_reason reason_b;
    bool            pending_b;     /* a stop still stands on b */
    int64_t         status_b;
    uint64_t        time_a, time_b;
    uint64_t        fired_at;
} outcome;

/* a (busy) and b (asleep, its stopper), ports of `lat_ps` on one bus; run to BOUND, in
 * pieces of `cut_ps` (0: one run), under `end`. */
static outcome world_of_two(bool later, uint64_t lat_ps, uint64_t cut_ps, uam_world_end end)
{
    uam_world *w = uam_world_new();
    uam_machine *a = machine(w, "a", false), *b = machine(w, "b", true);
    stopper *s = stopper_new(b, later);
    if (!uam_machine_add_link_port(a, "x", "x", lat_ps) || !uam_machine_add_link_port(b, "x", "x", lat_ps))
        die("cannot add the ports");
    if (uam_world_seal(w) != UAM_OK)
        die("cannot seal");
    uam_machine_set_jit(a, use_jit);
    uam_machine_set_jit(b, use_jit);
    uam_world_set_end(w, end);
    outcome o = { 0 };
    if (!cut_ps) {
        o.ended = uam_world_run(w, BOUND);
    } else {
        for (uint64_t t = cut_ps; ; t += cut_ps) {
            o.ended = uam_world_run(w, t < BOUND ? t : BOUND);
            if (o.ended || t >= BOUND)
                break;
        }
    }
    o.ended_by = uam_world_ended_by(w);
    o.reason_b = uam_world_reason(w, 1);
    o.pending_b = uam_machine_stop_pending(b);
    o.status_b = uam_machine_stop_status(b);
    o.time_a = uam_machine_world_time(a);
    o.time_b = uam_machine_world_time(b);
    o.fired_at = s->fired_at;
    uam_world_free(w);
    return o;
}

static const char *says(const outcome *o, char *buf, size_t n)
{
    snprintf(buf, n, "ended %d by %d, b's reason %d, pending %d, status %lld, a at %llu ps, "
             "b at %llu ps, asked at tick %llu", o->ended, o->ended_by, (int)o->reason_b,
             o->pending_b, (long long)o->status_b, (unsigned long long)o->time_a,
             (unsigned long long)o->time_b, (unsigned long long)o->fired_at);
    return buf;
}

/* ---- a board of one ------------------------------------------------------------------- */

typedef struct alone {
    uam_stop_reason res;
    uint64_t        tick;
    bool            pending;
    int64_t         status;
} alone;

/* b alone in its world, run with uam_machine_run (no instruction budget); `max_tick` its
 * time limit (0: none). */
static alone board_of_one(bool later, uint64_t max_tick)
{
    uam_world *w = uam_world_new();
    uam_machine *b = machine(w, "b", true);
    stopper_new(b, later);
    if (uam_world_seal(w) != UAM_OK)
        die("cannot seal");
    uam_machine_set_jit(b, use_jit);
    uam_machine_set_max_time(b, max_tick);
    alone o = { .res = uam_machine_run(b, 0) };
    o.tick = uam_clock_now(uam_machine_clock(b));
    o.pending = uam_machine_stop_pending(b);
    o.status = uam_machine_stop_status(b);
    uam_world_free(w);
    return o;
}

/* ---- the stall count: what a turn's end counts ------------------------------------------ */

#define STALLS 50   /* max_stall: rounds of timers with no instruction retired */

/* b alone, asleep, a timer every 1000 ticks and nothing else; max_stall STALLS. Run to its
 * stop in one uam_machine_run, or in pieces of `cut` ticks (uam_machine_set_max_time, as a
 * world's turns bound it); the tick it stopped at, its reason in *why. */
static uint64_t stall_run(uint64_t cut, uam_stop_reason *why)
{
    uam_world *w = uam_world_new();
    uam_machine *b = machine(w, "b", true);
    stopper *s = stopper_new(b, true);
    s->has_stop = false;
    s->every = 1000;
    if (uam_world_seal(w) != UAM_OK)
        die("cannot seal");
    uam_machine_set_jit(b, use_jit);
    uam_machine_set_max_stall(b, STALLS);
    uam_clock *c = uam_machine_clock(b);
    uam_stop_reason res;
    do {
        uam_machine_set_max_time(b, cut ? uam_clock_now(c) + cut : 0);
        res = uam_machine_run(b, 0);
    } while (res == UAM_STOP_TIME_LIMIT && uam_clock_now(c) < 1000000);
    *why = res;
    const uint64_t at = uam_clock_now(c);
    uam_world_free(w);
    return at;
}

/* ---- what is right ----------------------------------------------------------------------- */

static void right(void)
{
    char buf[256];
    for (int later = 0; later < 2; later++) {
        static const struct { uint64_t lat, cut; uam_world_end end; } cfgs[] = {
            { 100000, 0, UAM_WORLD_END_FIRST }, { 400000, 0, UAM_WORLD_END_FIRST },
            { 100000, 333000, UAM_WORLD_END_FIRST }, { 100000, 0, UAM_WORLD_END_ALL },
        };
        for (unsigned k = 0; k < sizeof(cfgs) / sizeof(cfgs[0]); k++) {
            outcome o = world_of_two(later, cfgs[k].lat, cfgs[k].cut, cfgs[k].end);
            const bool first = cfgs[k].end == UAM_WORLD_END_FIRST;
            CHECK(o.fired_at == STOP_AT && o.reason_b == UAM_STOP_REQUEST && o.status_b == STATUS && o.time_b == US(1.0)
                  && (first ? o.ended && o.ended_by == 1 : !o.ended && o.time_a == BOUND),
                  "world, %s later timer, ports %llu ps, cut %llu ps, %s: b stops at 1 us and "
                  "%s: %s", later ? "a" : "no", (unsigned long long)cfgs[k].lat,
                  (unsigned long long)cfgs[k].cut, first ? "END_FIRST" : "END_ALL",
                  first ? "ends the run" : "a runs on", says(&o, buf, sizeof(buf)));
        }
        for (int limit = 0; limit < 2; limit++) {
            alone o = board_of_one(later, limit ? 1500 : 0);
            CHECK(o.res == UAM_STOP_REQUEST && o.tick == STOP_AT && o.status == STATUS,
                  "board of one, %s later timer%s: the request at tick 1000 (got reason %d at "
                  "tick %llu, status %lld)", later ? "a" : "no", limit ? ", limit 1500" : "",
                  (int)o.res, (unsigned long long)o.tick, (long long)o.status);
        }
    }
}

/* ---- what the tree does today: exact values, to be inverted by T1 ------------------------- */

static void today(void)
{
    char buf[256];
    /* No later timer: parked with the stop pending; the run is not ended by it. */
    for (int first = 0; first < 2; first++) {
        outcome o = world_of_two(false, 100000, 0, first ? UAM_WORLD_END_FIRST : UAM_WORLD_END_ALL);
        CHECK(o.fired_at == STOP_AT && !o.ended && o.ended_by == -1 && o.reason_b == UAM_STOP_NONE
              && o.pending_b && o.time_b == US(1.0) && o.time_a == BOUND,
              "today, world, no later timer, %s: b parks at 1 us with its stop pending, a runs "
              "to the bound, the run is not ended: %s", first ? "END_FIRST" : "END_ALL",
              says(&o, buf, sizeof(buf)));
    }
    /* A later timer: b's clock skips to its turn's limit first. */
    static const struct { uint64_t lat, cut; uam_world_end end; uint64_t b_at; const char *why; } cfgs[] = {
        { 100000, 0, UAM_WORLD_END_FIRST, US(1.2), "ports 100 ns: its grant, 1.2 us" },
        { 400000, 0, UAM_WORLD_END_FIRST, US(1.6), "ports 400 ns: its grant, 1.6 us" },
        { 100000, 333000, UAM_WORLD_END_FIRST, US(1.199), "cut every 333 ns: its grant, 1.199 us" },
        { 100000, 0, UAM_WORLD_END_ALL, US(1.2), "END_ALL: as END_FIRST, 1.2 us" },
    };
    for (unsigned k = 0; k < sizeof(cfgs) / sizeof(cfgs[0]); k++) {
        outcome o = world_of_two(true, cfgs[k].lat, cfgs[k].cut, cfgs[k].end);
        const bool first = cfgs[k].end == UAM_WORLD_END_FIRST;
        CHECK(o.fired_at == STOP_AT && o.reason_b == UAM_STOP_REQUEST && o.status_b == STATUS
              && o.time_b == cfgs[k].b_at
              && (first ? o.ended && o.ended_by == 1 : !o.ended && o.time_a == BOUND),
              "today, world, a later timer, %s: b stands past the stop: %s", cfgs[k].why,
              says(&o, buf, sizeof(buf)));
    }
    /* A board of one. */
    alone o = board_of_one(false, 0);
    CHECK(o.res == UAM_STOP_DEADLOCK && o.tick == STOP_AT && o.pending && o.status == STATUS,
          "today, board of one, no later timer: UAM_STOP_DEADLOCK (exit 125) at tick 1000, the "
          "stop pending: reason %d at tick %llu, pending %d", (int)o.res,
          (unsigned long long)o.tick, o.pending);
    o = board_of_one(true, 0);
    CHECK(o.res == UAM_STOP_REQUEST && o.tick == LATER_AT && o.status == STATUS,
          "today, board of one, a later timer: the request seen at the later timer's tick 2000: "
          "reason %d at tick %llu", (int)o.res, (unsigned long long)o.tick);
    o = board_of_one(true, 1500);
    CHECK(o.res == UAM_STOP_REQUEST && o.tick == 1500 && o.status == STATUS,
          "today, board of one, a later timer, limit 1500: seen at the limit: reason %d at tick "
          "%llu", (int)o.res, (unsigned long long)o.tick);
}

/* Right: where the machine is cut changes nothing, its livelock's tick included. */
static void stall_right(void)
{
    uam_stop_reason w1, w2;
    const uint64_t whole = stall_run(0, &w1), cut = stall_run(333, &w2);
    CHECK(w1 == UAM_STOP_LIVELOCK && w2 == UAM_STOP_LIVELOCK && whole == cut,
          "max_stall %u: the livelock at the same tick whole and cut every 333 ticks: %llu "
          "(reason %d) and %llu (reason %d)", STALLS, (unsigned long long)whole, (int)w1,
          (unsigned long long)cut, (int)w2);
}

/* Today: the idle counts a stall round when it stops at the run's time limit short of the
 * next timer (src/exec/run.c, idle: to_timer is decided before the skip is cut to the
 * limit), so every turn that ends in the idle counts one more: the livelock comes at tick
 * 50000 in one run (the 50th timer) and at 12654 cut every 333 ticks (38 pieces: each cut
 * and each timer a round). The
 * count is in a machine's snapshot (its exec record), so world snapshot digests at a pause
 * point differ with the cuts for a machine that idles across them (tests/threads/dtester.c,
 * the relays world). */
static void stall_today(void)
{
    uam_stop_reason w1, w2;
    const uint64_t whole = stall_run(0, &w1), cut = stall_run(333, &w2);
    CHECK(w1 == UAM_STOP_LIVELOCK && w2 == UAM_STOP_LIVELOCK && whole == 50000 && cut == 12654,
          "today, max_stall %u: the livelock at tick 50000 whole and 12654 cut every 333 ticks: "
          "%llu (reason %d) and %llu (reason %d)", STALLS, (unsigned long long)whole, (int)w1,
          (unsigned long long)cut, (int)w2);
}

int main(int argc, char **argv)
{
    const bool pinned = argc > 1 && !strcmp(argv[1], "today");
    if (argc > 1 && !pinned) {
        fprintf(stderr, "usage: test_stop_wait [today]\n");
        return 2;
    }
    for (int jit = 0; jit < 2; jit++) {   /* the same on either backend */
        use_jit = jit;
        if (pinned)
            today(), stall_today();
        else
            right(), stall_right();
    }
    printf("test_stop_wait%s: %d/%d checks passed\n", pinned ? " today" : "",
           n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
