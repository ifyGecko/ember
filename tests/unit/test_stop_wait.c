/*
 * test_stop_wait.c - A stop requested from a device's timer, or from the host, while every
 * hart of the machine waits or spins (REDESIGN 21.17's run-loop quirk, fixed by step 9's T1,
 * 22.13): seen at the tick it was asked, wherever a run is cut.
 *
 * Machine b sleeps in wfi with no interrupt enabled; a timer of its own device ("stopper")
 * calls uam_machine_stop(b, 5) at tick 1000 (1 us: every clock here runs at 1 GHz). Two
 * forms: with no later timer, and with a later one (a timer of the same device armed for
 * tick 2000 that does nothing). Two settings: a world of two machines under the turn
 * runner (a busy machine a and b on one bus, ports of 100 or 400 ns, whole and cut every
 * 333 ns; UAM_WORLD_END_FIRST, as uam-run runs a world, and UAM_WORLD_END_ALL), and a board
 * of one (a world of b alone, run with uam_machine_run, as uam-run runs a board of one
 * machine, with and without a time limit). Every check under each variant of b: one hart
 * or two, on the instruction clock or each on a cycle clock of its own, asleep or spinning
 * on a jump to itself (the run loop skips its passes); on the interpreter and on the JIT,
 * alike. tests/runner/stop-wait-run.sh has the board of one through uam-run itself.
 *
 * What is right: b stands at tick 1000, stopped for the request with status 5; under
 * END_FIRST the world's run ends there, ended by b (under END_ALL a runs on to the bound); a
 * board of one returns UAM_STOP_REQUEST at tick 1000. (A stop stays pending after the run it
 * stopped, as any uam_machine_stop's does, until withdrawn.) Before T1 the run loop fired
 * the timer and then went idle (or skipped the spin's passes) without looking at the
 * request: with no later timer the idle returned UAM_STOP_DEADLOCK (a world's machine parked
 * with its stop pending, END_FIRST not ended; uam-run's exit 125, not the status 5), and
 * with one the clock moved to the least of that timer and the turn's limit first (1.2 us,
 * 1.6 us, 1.199 us cut, a board of one 2000): a function of the cuts.
 *
 * A host event (host_right): a host bridge (uam_run_host) whose idle or poll stops the
 * machine; the stop is seen at the tick of that call, before the idle or a spin skip moves
 * the clock.
 *
 * The idle's stall count (max_stall, a livelock's detection; uam-run's default 4194304)
 * counts a round only when the idle reached the timer, not a turn's end short of it (before
 * T1 it counted both, found by T0's tester, tests/threads/dtester.c): on a board of one
 * (max_stall 50, a timer every 1000 ticks) the livelock comes at the same tick, 50000, in
 * one run and cut every 333 ticks (before: 12654 cut). And a timer armed only after a run
 * stopped short of the next timer at its limit, due at that very tick (as a world's
 * message taken in after the turn that ended there, due at its grant: T4b's tester found
 * the threaded runner's relay one round short): the round is counted when it fires, as
 * the idle counted it when the timer was there to reach; the livelock comes at 50000 too
 * (before: never; the count is now taken where the timers fire; not on several harts on
 * cycle clocks, which count at the idle as before).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/clock.h"
#include "uam/device.h"
#include "uam/exec.h"
#include "uam/hart.h"
#include "uam/isa/riscv.h"
#include "uam/link.h"
#include "uam/machine.h"
#include "uam/machine_core.h"
#include "uam/space.h"
#include "uam/world.h"

static int n_checks, n_failed;
static bool use_jit;   /* every machine on the JIT (else the interpreter) */

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s; b: %s): ", __FILE__, __LINE__, \
                    use_jit ? "jit" : "interp", variant());                \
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
/* What machine b is made of (the variants `right` runs under): harts, each on a cycle clock
 * of its own at the root's rate or on the instruction clock, and asleep in wfi or spinning in
 * place on a jump to itself (whose passes the run loop skips: spin.h). */
static unsigned b_harts = 1;
static bool     b_cycle, b_spins;

static const char *variant(void)
{
    static char buf[64];
    snprintf(buf, sizeof(buf), "%u hart%s, %s clock%s", b_harts, b_harts > 1 ? "s" : "",
             b_cycle ? "cycle" : "instruction", b_spins ? ", spinning" : "");
    return buf;
}

static uam_machine *machine(uam_world *w, const char *name, bool sleeps)
{
    const bool is_b = sleeps;   /* b: the variant's harts */
    if (is_b && b_spins)
        sleeps = false;
    const unsigned harts = is_b ? b_harts : 1;
    uam_machine *m = uam_machine_new(w, name);
    if (!m || uam_clock_set_hz(uam_machine_clock(m), GHZ) != UAM_OK
        || uam_space_map_ram(uam_machine_space(m), "ram", 0, 1u << 16) != UAM_OK)
        die("cannot make a machine");
    for (unsigned i = 0; i < harts; i++) {
        char hn[16];
        snprintf(hn, sizeof(hn), "hart%u", i);
        uam_hart *h = uam_machine_add_hart(m, hn, &uam_isa_rv32);
        if (!h)
            die("cannot add a hart");
        if (is_b && b_cycle) {
            char cn[32];
            snprintf(cn, sizeof(cn), "hart%u.cycles", i);
            uam_clock *cc = uam_cycle_clock(m, cn, uam_machine_clock(m), 1, 1);
            if (!cc || uam_hart_set_clock(h, cc) != UAM_OK)
                die("cannot put a hart on a cycle clock");
        }
    }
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

/* b alone, asleep, a timer far off, run in pieces of 1000 ticks and a timer at the tick each
 * piece ends on: armed before the piece runs (`after` false: its idle stops on it) or only
 * after it ran (its idle stopped at its limit short of the far one; the timer due at once);
 * max_stall STALLS. The tick it stopped at, its reason in *why. */
static uint64_t stall_armed_run(bool after, uam_stop_reason *why)
{
    uam_world *w = uam_world_new();
    uam_machine *b = machine(w, "b", true);
    stopper *s = stopper_new(b, false);
    s->has_stop = false;
    if (uam_world_seal(w) != UAM_OK)
        die("cannot seal");
    uam_machine_set_jit(b, use_jit);
    uam_machine_set_max_stall(b, STALLS);
    uam_clock *c = uam_machine_clock(b);
    uam_clock_arm(c, &s->stop, 1000000000);   /* far off: never reached here */
    if (!after) {   /* armed before: the timer again every 1000 ticks, from where it fires */
        s->every = 1000;
        uam_clock_arm(c, &s->later, 1000);
    }
    uam_stop_reason res;
    do {
        const uint64_t end = uam_clock_now(c) + 1000;
        uam_machine_set_max_time(b, end);
        res = uam_machine_run(b, 0);
        if (after && res == UAM_STOP_TIME_LIMIT)
            uam_clock_arm(c, &s->later, uam_clock_now(c));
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

/* Right: where the machine is cut changes nothing, its livelock's tick included. */
static void stall_right(void)
{
    uam_stop_reason w1, w2;
    const uint64_t whole = stall_run(0, &w1), cut = stall_run(333, &w2);
    /* (several harts on cycle clocks idle once a round of 4096 ticks in which none ran: the
     * 50th round's idle reaches the timer at 212992; T1 made it the same when cut, before
     * which a cut inside the idle lost the round's count and the livelock never came) */
    const uint64_t want = b_cycle && b_harts > 1 ? 212992 : 50000;
    CHECK(w1 == UAM_STOP_LIVELOCK && w2 == UAM_STOP_LIVELOCK && whole == want && cut == whole,
          "max_stall %u: the livelock at tick %llu whole and cut every 333 ticks: %llu "
          "(reason %d) and %llu (reason %d)", STALLS, (unsigned long long)want,
          (unsigned long long)whole, (int)w1,
          (unsigned long long)cut, (int)w2);
    /* (not several harts on cycle clocks, whose rounds count a stall at the idle, as before:
     * REDESIGN 22.17) */
    if (b_cycle && b_harts > 1)
        return;
    uam_stop_reason w3, w4;
    const uint64_t before = stall_armed_run(false, &w3), after = stall_armed_run(true, &w4);
    const uint64_t want2 = 50000;
    CHECK(w3 == UAM_STOP_LIVELOCK && w4 == UAM_STOP_LIVELOCK && before == want2
          && after == before,
          "max_stall %u, a timer at each piece's end armed before it ran and after: the "
          "livelock at tick %llu: %llu (reason %d) and %llu (reason %d)", STALLS,
          (unsigned long long)want2, (unsigned long long)before, (int)w3,
          (unsigned long long)after, (int)w4);
}

/* ---- a stop from a host event ------------------------------------------------------------ */

typedef struct host_ev {
    uam_machine *m;
    uam_clock   *clock;
    uint64_t     from;       /* stop at the first call at or past this tick */
    uint64_t     asked_at;   /* the tick it stopped at (UINT64_MAX: not yet) */
} host_ev;

static void host_ask(host_ev *h)
{
    const uint64_t now = uam_clock_now(h->clock);
    if (h->asked_at == UINT64_MAX && now >= h->from) {
        h->asked_at = now;
        uam_machine_stop(h->m, STATUS);
    }
}

static void host_poll(void *ctx) { host_ask(ctx); }

static bool host_idle(void *ctx, uint64_t ticks, uint64_t *skip)
{
    host_ask(ctx);
    *skip = ticks;   /* as a host that is not paced does: the idle costs nothing */
    return true;
}

/* b alone, a timer every 1000 ticks and no stop of its own, a host bridge (uam_run_host:
 * a poll every 16 blocks, an idle) that stops the machine at its first call at or past tick
 * 1500: while b sleeps that is the idle at tick 2000, before it skips to the timer at 3000;
 * while it spins, a poll, before a spin skip of up to 16 passes. Seen where it was asked.
 * (Harts on cycle clocks, several: they wait by rounds of time, and the idle comes only at a
 * round's end in which none ran, 4096 ticks; the stop is seen at that idle's tick.) */
static void host_right(void)
{
    uam_world *w = uam_world_new();
    uam_machine *b = machine(w, "b", true);
    stopper *s = stopper_new(b, true);
    s->has_stop = false;
    s->every = 1000;
    if (uam_world_seal(w) != UAM_OK)
        die("cannot seal");
    uam_machine_set_jit(b, use_jit);
    host_ev h = { .m = b, .clock = uam_machine_clock(b), .from = 1500, .asked_at = UINT64_MAX };
    const uam_run_host bridge = { .poll = host_poll, .poll_interval = 16, .idle = host_idle,
                                  .ctx = &h };
    uam_run_set_host(uam_machine_run_state(b), &bridge);
    uam_machine_set_max_time(b, 100000);
    const uam_stop_reason res = uam_machine_run(b, 0);
    const uint64_t at = uam_clock_now(uam_machine_clock(b));
    CHECK(res == UAM_STOP_REQUEST && h.asked_at != UINT64_MAX && at == h.asked_at
          && (b_spins || (b_cycle && b_harts > 1) || at == 2000)
          && uam_machine_stop_status(b) == STATUS,
          "a stop from the host bridge (asked at tick %llu) seen there: reason %d at tick %llu",
          (unsigned long long)h.asked_at, (int)res, (unsigned long long)at);
    uam_world_free(w);
}

int main(int argc, char **argv)
{
    (void)argv;
    if (argc > 1) {
        fprintf(stderr, "usage: test_stop_wait\n");
        return 2;
    }
    static const struct { unsigned harts; bool cycle, spins; } variants[] = {
        { 1, false, false }, { 2, false, false }, { 1, true, false }, { 2, true, false },
        { 1, false, true }, { 2, false, true }, { 1, true, true },
    };
    for (int jit = 0; jit < 2; jit++) {   /* the same on either backend */
        use_jit = jit;
        for (unsigned v = 0; v < sizeof(variants) / sizeof(variants[0]); v++) {
            b_harts = variants[v].harts;
            b_cycle = variants[v].cycle;
            b_spins = variants[v].spins;
            right();
            host_right();
            if (!b_spins)   /* a spinning hart retires instructions: no stall */
                stall_right();
        }
    }
    printf("test_stop_wait: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
