/*
 * test_waits.c - Waits (uam/wait.h, uam/input.h; REDESIGN 26.6, stage S8): frames a board
 * declares, the scripted input's `frame`, `wait N frames`, `on` and `poll`, and
 * uam_machine_run_until.
 *
 * The guests are loops of a few instructions that count in memory, on RV32, MIPS32
 * (big-endian) and the 6502, on the instruction clock, on cycle clocks and with a timed bus. A
 * device ("pad") prints a prompt at a tick and keeps every event a script enters with its tick.
 *
 * Where a wait passes is worked out apart from ember's waits: the same guest without a script
 * is run one instruction at a time, its time, pc and count noted at each boundary, and the
 * grammar's meaning applied to that list (the oracle). One hart, interpreter and JIT, is held
 * to it; two harts are held to one run on every backend. Then the run is cut at every tick:
 * a snapshot there, restored into a fresh world and into the machine that ran on, ends in the
 * whole run's state.
 *
 * uam_machine_run_until stands at the oracle's ticks, and the run through it ends in the state
 * of the run without; under a recorder it replays. A virtual range whose mapping changes in the
 * middle of a wait is watched where it was, cut or not. Machines asleep, livelocks, limits,
 * another hook's stop, threads and every refusal.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/host.h"
#include "uam/input.h"
#include "uam/isa/arm.h"
#include "uam/isa/m6502.h"
#include "uam/isa/mips32.h"
#include "uam/isa/riscv.h"
#include "uam/record.h"
#include "uam/runner.h"
#include "uam/snapshot.h"
#include "uam/wait.h"
#include "uam/world.h"

static int n_checks, n_failed;
static const char *where = "";

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__, where); \
            fprintf(stderr, __VA_ARGS__);                                  \
            fprintf(stderr, "\n");                                         \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

/* ---- the pad ------------------------------------------------------------------------------ */

#define PROMPT_AT 130u
#define PAD_LOG   64u

typedef struct pad {
    uam_device   dev;
    uam_input   *in;
    uam_chardev *cd;
    uint64_t     hash;      /* of the events and their ticks: the state */
    uint32_t     n;
    uam_timer    prompt;
    uint64_t     at[PAD_LOG];   /* not state: each event's tick */
} pad;

static pad *pad_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), pad, dev); }

static void pad_rx(void *ctx, const uam_input_event *ev, size_t n)
{
    pad *p = ctx;
    for (size_t i = 0; i < n; i++) {
        const uint64_t now = uam_clock_now(uam_machine_clock(p->dev.brick.machine));
        p->hash = (p->hash ^ now ^ (uint64_t)ev[i].code << 48 ^ (uint64_t)ev[i].value << 40)
                  * UINT64_C(0x9E3779B97F4A7C15);
        if (p->n < PAD_LOG)
            p->at[p->n] = now;
        p->n++;
    }
}

static size_t none_can(void *ctx) { (void)ctx; return 0; }
static void none_rx(void *ctx, const uint8_t *b, size_t n) { (void)ctx; (void)b; (void)n; }
static void pad_prompt(void *ctx) { uam_chardev_write(((pad *)ctx)->cd, "up\r\n> ", 6); }

static void pad_seal(uam_brick *b)
{
    pad *p = pad_of(b);
    if (p->cd)
        uam_chardev_set_frontend(p->cd, none_can, none_rx, p);
    if (p->in)
        uam_input_set_frontend(p->in, NULL, pad_rx, p);
}

static void pad_reset(uam_brick *b, uam_reset_kind kind)
{
    pad *p = pad_of(b);
    (void)kind;
    p->hash = p->n = 0;
    if (p->cd)
        uam_clock_arm(uam_machine_clock(b->machine), &p->prompt, PROMPT_AT);
}

static void pad_destroy(uam_brick *b)
{
    if (pad_of(b)->in)
        uam_input_set_frontend(pad_of(b)->in, NULL, NULL, NULL);
}

static void pad_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_u64(w, pad_of(b)->hash);
    uam_state_put_u32(w, pad_of(b)->n);
    uam_state_put_timer(w, &pad_of(b)->prompt);
}

static void pad_restore(uam_brick *b, uam_state_reader *r)
{
    pad_of(b)->hash = uam_state_get_u64(r);
    pad_of(b)->n = uam_state_get_u32(r);
    uam_state_get_timer(r, &pad_of(b)->prompt);
}

static const uam_device_ops pad_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,pad", .seal = pad_seal, .reset = pad_reset,
               .destroy = pad_destroy, .save = pad_save, .restore = pad_restore },
};

/* ---- the guests ----------------------------------------------------------------------------- */

#define FRAME_FIRST  20u
#define FRAME_PERIOD 45u
#define END          900u

typedef enum { G_RV, G_MIPS, G_M6502, G_RV_SLEEP, G_ARM_PAGED } guest;
typedef enum { K_INSN, K_UNIT, K_COST, K_BUS } clock_kind;

typedef struct shape {
    const char *name;
    guest       g;
    clock_kind  k;
    unsigned    harts;
    bool        jit;
} shape;

/* The loop's pc and the counter as a wait's words name them. */
static const char *loop_of(guest g) { return g == G_MIPS ? "0x80000004" : g == G_M6502 ? "0x400" : "0"; }
static const char *count_of(guest g) { return g == G_MIPS ? "0x80000200" : "0x200"; }
static unsigned width_of(guest g) { return g == G_M6502 ? 1 : 4; }

static void words(uint8_t *p, const uint32_t *w, size_t n, bool big)
{
    for (size_t i = 0; i < 4 * n; i++)
        p[i] = (uint8_t)(w[i / 4] >> 8 * (big ? 3 - i % 4 : i % 4));
}

static void program(uint8_t *ram, guest g)
{
    /* loop: lw t0, 0x200(x0); addi t0, t0, 1; sw t0, 0x200(x0); j loop */
    static const uint32_t rv[] = { 0x20002283, 0x00128293, 0x20502023, 0xFF5FF06F };
    /* lui t1, 0x8000; loop: lw t0, 0x200(t1); addiu t0, t0, 1; sw t0, 0x200(t1); j loop; nop */
    static const uint32_t mips[] = { 0x3C098000, 0x8D280200, 0x25080001, 0xAD280200, 0x08000001, 0 };
    /* loop: inc $0200; jmp loop */
    static const uint8_t m65[] = { 0xEE, 0x00, 0x02, 0x4C, 0x00, 0x04 };
    /* wfi; j . - 4 */
    static const uint32_t sleep[] = { 0x10500073, 0xFFDFF06F };
    /* The MMU on: TTBR0 = the table at 0x4000, every domain a manager; r8, r9 = pages 3, 4;
     * loop: ldr r0, [r8]; add r0, r0, #1; str r0, [r8]; str r0, [r9, #4]; TLBIALL; b loop */
    static const uint32_t paged[] = { 0xE3A00901, 0xEE020F10, 0xE3E00000, 0xEE030F10, 0xEE110F10,
                                      0xE3800001, 0xEE010F10, 0xF57FF06F, 0xE3A08A03, 0xE3A09901,
                                      0xE5980000, 0xE2800001, 0xE5880000, 0xE5890004, 0xEE080F17,
                                      0xEAFFFFF9 };
    switch (g) {
    case G_RV:       words(ram, rv, UAM_ARRAY_LEN(rv), false); break;
    case G_MIPS:     words(ram, mips, UAM_ARRAY_LEN(mips), true); break;
    case G_M6502:    memcpy(ram + 0x400, m65, sizeof(m65)); break;
    case G_RV_SLEEP: words(ram, sleep, UAM_ARRAY_LEN(sleep), false); break;
    case G_ARM_PAGED: {
        words(ram, paged, UAM_ARRAY_LEN(paged), false);
        const uint32_t l1[] = { 0x2000 | 1 };
        /* 0: itself; 3 and 4: the page at 0x5000 */
        const uint32_t l2[] = { 0x32, 0, 0, 0x5032, 0x5032 };
        words(ram + 0x4000, l1, 1, false);
        words(ram + 0x2000, l2, 5, false);
        break;
    }
    }
}

typedef struct rig {
    uam_world      *w;
    uam_machine    *m;
    uam_input      *in;
    pad            *p;
    uam_recorder   *rec;
    uam_replayer   *rep;
} rig;

typedef struct with {
    const char *script;     /* NULL: none */
    bool        held;       /* the script held from before sealing */
    bool        tool;       /* a tool's stream */
    const char *rec, *rep;  /* a log to write, to read */
    bool        no_frames, thr, unsealed;
} with;

static uint8_t *ram_of(uam_machine *m) { return uam_bus_region(uam_machine_bus(m), "ram")->host; }

static void rig_free(rig *g)
{
    uam_world_free(g->w);
    *g = (rig){ 0 };
}

static bool rig_make(rig *g, const shape *s, const with *o)
{
    char why[600] = "";
    *g = (rig){ .w = uam_world_new() };
    if (o->rec)
        g->rec = uam_world_add_recorder(g->w, "rec", o->rec);
    if (o->rep)
        g->rep = uam_world_add_replayer(g->w, "rep", o->rep);
    uam_chardev *cd = o->script ? uam_chardev_null_create(g->w, "console") : NULL;
    if (o->script) {
        g->in = uam_input_script_create(g->w, "input", o->script, strlen(o->script), "t.txt", why,
                                        sizeof(why));
        CHECK(g->in && uam_input_script_watch(g->in, cd) == UAM_OK, "the script: %s", why);
        if (!g->in)
            return false;
        uam_input_hold(g->in, o->held);
    } else if (o->tool) {
        g->in = uam_input_tool_open(g->w, "input");
    }
    uam_machine *m = g->m = uam_machine_new(g->w, "main");
    const uam_isa *isa = s->g == G_MIPS ? &uam_isa_mips32 : s->g == G_M6502 ? &uam_isa_m6502
                                                                           : s->g == G_ARM_PAGED ? &uam_isa_arm
                                                                           : &uam_isa_rv32;
    CHECK(uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x8000) == UAM_OK, "ram");
    program(ram_of(m), s->g);
    uam_clock *root = uam_machine_clock(m);
    if (s->k != K_INSN)
        CHECK(uam_clock_set_hz(root, 1000000) == UAM_OK, "the clock");
    for (unsigned h = 0; h < s->harts; h++) {
        char name[16], cname[24];
        snprintf(name, sizeof(name), "hart%u", h);
        snprintf(cname, sizeof(cname), "hart%u.clock", h);
        uam_hart *hart = uam_machine_add_hart(m, name, isa);
        CHECK(hart, "hart");
        if (s->g == G_MIPS)
            CHECK(uam_hart_set_big_endian(hart, true) == UAM_OK, "big-endian");
        if (s->g == G_M6502)
            CHECK(uam_m6502_configure(hart, &uam_m6502_nmos) == UAM_OK, "model");
        if (s->k == K_INSN)
            continue;
        uam_clock *hc = uam_cycle_clock(m, cname, root, 1, 1);
        CHECK(hc && uam_hart_set_clock(hart, hc) == UAM_OK
              && uam_hart_set_unit_cost(hart, s->k == K_UNIT) == UAM_OK, "a cycle clock");
        if (s->k == K_BUS)
            CHECK(uam_hart_set_bus_timing(hart, true) == UAM_OK, "the bus timed");
    }
    if (s->harts > 1)
        uam_machine_set_quantum(m, 13);
    pad *p = g->p = uam_device_new(m, "pad", sizeof(pad), &pad_ops);
    p->in = g->in;
    p->cd = cd;
    uam_timer_init(&p->prompt, pad_prompt, p);
    if (!o->no_frames)
        CHECK(uam_machine_set_frames(m, FRAME_FIRST, FRAME_PERIOD) == UAM_OK, "frames");
    uam_machine_set_reset_pc(m, s->g == G_MIPS ? 0x80000000 : s->g == G_M6502 ? 0x400 : 0);
    if (o->thr) {
        const uam_threaded_runner_config cfg = { .threads = 1 };
        CHECK(uam_world_add_threaded_runner(g->w, "threads", &cfg) != NULL, "threads");
    }
    if (!o->unsealed)
        CHECK(uam_world_seal(g->w) == UAM_OK, "sealed");
    if (s->jit)
        CHECK(uam_machine_set_jit(m, true), "the JIT");
    return true;
}

static uint64_t digest_of(uam_machine *m)
{
    uam_snapshot *s = NULL;
    if (uam_snapshot_take(m, &s) != UAM_OK)
        return 0;
    const uint64_t d = uam_snapshot_digest(s);
    uam_snapshot_free(s);
    return d;
}

static uint64_t now_of(uam_machine *m) { return uam_clock_now(uam_machine_clock(m)); }

static void run_to(uam_machine *m, uint64_t t)
{
    if (!t)
        return;   /* (a limit of 0 is none) */
    uam_machine_set_max_time(m, t);
    const uam_stop_reason why = uam_machine_run(m, 0);
    CHECK(why == UAM_STOP_TIME_LIMIT, "run to %llu: %s", ULL(t), uam_stop_reason_str(why));
    uam_machine_set_max_time(m, 0);
}

/* ---- the oracle ------------------------------------------------------------------------------ */

typedef struct edge { uint64_t t, pc, count; } edge;   /* a boundary between instructions */
static edge     trace[2 * END];
static unsigned n_trace;

static uint64_t counter(uam_machine *m, guest g)
{
    const uint8_t *c = ram_of(m) + 0x200;
    return g == G_M6502 ? c[0] : g == G_MIPS
           ? (uint64_t)c[0] << 24 | (uint64_t)c[1] << 16 | (uint64_t)c[2] << 8 | c[3]
           : (uint64_t)c[3] << 24 | (uint64_t)c[2] << 16 | (uint64_t)c[1] << 8 | c[0];
}

static void trace_make(const shape *s)
{
    rig g;
    shape one = *s;
    one.jit = false;
    n_trace = 0;
    if (!rig_make(&g, &one, &(with){ 0 }))
        return;
    while (n_trace < UAM_ARRAY_LEN(trace) && now_of(g.m) < END + 100) {
        trace[n_trace++] = (edge){ now_of(g.m), uam_hart_pc(uam_machine_hart(g.m, 0)),
                                   counter(g.m, s->g) };
        uam_machine_run(g.m, 1);
    }
    rig_free(&g);
}

/* The first boundary at or after t: where a timer due at t fires. */
static unsigned at_or_after(uint64_t t)
{
    unsigned i = 0;
    while (i < n_trace - 1 && trace[i].t < t)
        i++;
    return i;
}

typedef struct expectation {
    char     script[1024];
    uint64_t at[24];     /* each press's tick (a boundary's) */
    unsigned n;
} expectation;

static uint64_t frame_tick(uint64_t k) { return FRAME_FIRST + k * FRAME_PERIOD; }

static void line(expectation *e, const char *text)
{
    strncat(e->script, text, sizeof(e->script) - strlen(e->script) - 1);
}

/* The script of every wait, and where each passes, from the trace. */
static void expected(expectation *e, guest g)
{
    char b[200];
    unsigned i;          /* the boundary the script stands at */
    const uint64_t pc = strtoull(loop_of(g), NULL, 0);
    memset(e, 0, sizeof(*e));
#define PRESS() (line(e, "press a\n"), e->at[e->n++] = trace[i].t)
    line(e, "expect >\\x20\n");
    i = at_or_after(PROMPT_AT);
    PRESS();
    line(e, "frame 4\n");
    i = at_or_after(frame_tick(4));
    PRESS();
    line(e, "frame 1\n");     /* past */
    PRESS();
    line(e, "wait 3 frames\n");
    i = at_or_after(frame_tick((trace[i].t - FRAME_FIRST) / FRAME_PERIOD + 3));
    PRESS();
    snprintf(b, sizeof(b), "on pc=%s,count=5\n", loop_of(g));
    line(e, b);
    for (unsigned n = 0;; i++)
        if (trace[i].pc == pc && ++n == 5)
            break;
    i = at_or_after(trace[i].t + 1);
    PRESS();
    /* from the count then: a condition that holds a few passes on. (The 6502's INC writes
     * what it read before what it makes of it, and a rule sees an instruction's first access.) */
    const uint64_t c0 = trace[i].count;
    snprintf(b, sizeof(b), "on write=%s,if value>%llu,count=2\n", count_of(g), ULL(c0 + 3));
    line(e, b);
    for (unsigned n = 0;; i++)
        if (trace[i + 1].count != trace[i].count
            && trace[g == G_M6502 ? i : i + 1].count > c0 + 3 && ++n == 2)
            break;
    i = at_or_after(trace[i + 1].t + 1);
    PRESS();
    /* a look that finds it true at once, and one that does later */
    line(e, "poll 7 hart=hart0 1==1\n");
    i = at_or_after(trace[i].t + 7);
    PRESS();
    const uint64_t c1 = trace[i].count + 6;
    snprintf(b, sizeof(b), "poll 11 [%s]:%u>=%llu\n", count_of(g), width_of(g), ULL(c1));
    line(e, b);
    for (uint64_t due = trace[i].t + 11;; due += 11) {
        i = at_or_after(due);
        if (trace[i].count >= c1)
            break;
    }
    PRESS();
    /* frames apart from the scripts' times, then two that never pass */
    line(e, "wait 1 frames\n");
    i = at_or_after(frame_tick((trace[i].t - FRAME_FIRST) / FRAME_PERIOD + 1));
    PRESS();
    snprintf(b, sizeof(b), "poll 9 [%s]:1==0 && [%s]:1==1\npress a\n", count_of(g), count_of(g));
    line(e, b);
#undef PRESS
}

/* ---- the script ------------------------------------------------------------------------------ */

static void whole_run(const shape *s, const expectation *e, bool oracle, uint64_t *digest,
                      uint64_t *hash)
{
    rig g;
    if (!rig_make(&g, s, &(with){ .script = e->script }))
        return;
    run_to(g.m, END);
    CHECK(g.p->n == 2 * e->n, "%u events, want %u", g.p->n, 2 * e->n);
    for (unsigned i = 0; oracle && i < e->n && 2 * i < g.p->n; i++)
        CHECK(g.p->at[2 * i] == e->at[i], "wait %u passed at %llu, the oracle has %llu", i,
              ULL(g.p->at[2 * i]), ULL(e->at[i]));
    CHECK(uam_input_script_left(g.in) == 2, "the last wait stands (%zu)", uam_input_script_left(g.in));
    if (*digest)
        CHECK(digest_of(g.m) == *digest && g.p->hash == *hash, "the other backend's state");
    *digest = digest_of(g.m);
    *hash = g.p->hash;
    rig_free(&g);
}

/* Cut at tick t: on from a snapshot in a fresh world (held till restored), and in the machine
 * that ran on. */
static void cut_at(const shape *s, const char *script, uint64_t t, uint64_t digest, uint64_t hash)
{
    rig g, f;
    uam_snapshot *snap = NULL;
    if (!rig_make(&g, s, &(with){ .script = script }))
        return;
    run_to(g.m, t);
    CHECK(uam_snapshot_take(g.m, &snap) == UAM_OK, "cut at %llu: %s", ULL(t), uam_snapshot_error());
    if (rig_make(&f, s, &(with){ .script = script, .held = true }) && snap) {
        CHECK(uam_snapshot_restore(f.m, snap) == UAM_OK, "cut at %llu: %s", ULL(t),
              uam_snapshot_error());
        char why[600];
        CHECK(uam_input_script_check(f.in, why, sizeof(why)), "cut at %llu: %s", ULL(t), why);
        uam_input_hold(f.in, false);
        CHECK(digest_of(f.m) == uam_snapshot_digest(snap), "cut at %llu: the snapshot's own state "
              "back", ULL(t));
        run_to(f.m, END);
        CHECK(digest_of(f.m) == digest && f.p->hash == hash, "[hash %d n %u left %zu] cut at %llu: a fresh world ends "
              "elsewhere", f.p->hash == hash, f.p->n, uam_input_script_left(f.in), ULL(t));
        rig_free(&f);
    }
    if (t % 5 == 0 && snap) {
        run_to(g.m, t + 260 < END ? t + 260 : END);
        CHECK(uam_snapshot_restore(g.m, snap) == UAM_OK, "%s", uam_snapshot_error());
        run_to(g.m, END);
        CHECK(digest_of(g.m) == digest && g.p->hash == hash, "cut at %llu: the machine that ran "
              "on ends elsewhere", ULL(t));
    }
    uam_snapshot_free(snap);
    rig_free(&g);
}

static const shape shapes[] = {
    { "rv32", G_RV, K_INSN, 1, false },          { "rv32, JIT", G_RV, K_INSN, 1, true },
    { "mips32be", G_MIPS, K_INSN, 1, false },    { "mips32be, JIT", G_MIPS, K_INSN, 1, true },
    { "6502", G_M6502, K_INSN, 1, false },       { "6502, JIT", G_M6502, K_INSN, 1, true },
    { "6502, costs", G_M6502, K_COST, 1, false }, { "6502, costs, JIT", G_M6502, K_COST, 1, true },
    { "6502, timed bus", G_M6502, K_BUS, 1, false },
    { "rv32, unit cycles", G_RV, K_UNIT, 1, false },
    { "rv32, unit cycles, JIT", G_RV, K_UNIT, 1, true },
    { "rv32 x2, unit cycles", G_RV, K_UNIT, 2, false },
    { "rv32 x2, unit cycles, JIT", G_RV, K_UNIT, 2, true },
    { "6502 x2, costs", G_M6502, K_COST, 2, false },
    { "6502 x2, costs, JIT", G_M6502, K_COST, 2, true },
};

static void test_scripts(void)
{
    uint64_t digest = 0, hash = 0;
    expectation e;
    for (size_t i = 0; i < UAM_ARRAY_LEN(shapes); i++) {
        const shape *s = &shapes[i];
        const bool other = i && s->jit && !shapes[i - 1].jit && shapes[i - 1].g == s->g;
        where = s->name;
        if (!other) {
            shape one = *s;
            one.harts = 1;
            digest = hash = 0;
            trace_make(&one);
            expected(&e, s->g);
        }
        whole_run(s, &e, s->harts == 1, &digest, &hash);
        for (uint64_t t = 0; t < END; t++)
            cut_at(s, e.script, t, digest, hash);
    }
}

/* A script with more than one `on` of a virtual range, begun and not restored. */
static void test_ranges(void)
{
    where = "three ranges";
    static const shape s = { "", G_RV, K_INSN, 1, false };
    rig g;
    if (!rig_make(&g, &s, &(with){ .script = "on write=0x200\npress a\non write=0x200,count=2\n"
                                             "press a\non write=0x200,if value>30\npress a\n" }))
        return;
    run_to(g.m, END);
    CHECK(g.p->n == 6 && uam_input_script_left(g.in) == 0, "%u events, want 6", g.p->n);
    rig_free(&g);
}

/* Two harts: `on` takes any hart's arrivals, hart= one's, and the harts count together. */
static void test_harts(void)
{
    where = "two harts";
    static const shape s = { "", G_RV, K_UNIT, 2, false };
    uint64_t at[3] = { 0 };
    static const char *const text[] = { "on pc=0,count=6\npress a\n",
                                        "on pc=0,hart=hart1,count=3\npress a\n",
                                        "on pc=0,hart=hart0,count=3\npress a\n" };
    for (unsigned i = 0; i < 3; i++) {
        rig g;
        if (!rig_make(&g, &s, &(with){ .script = text[i] }))
            return;
        run_to(g.m, 200);
        CHECK(g.p->n == 2, "%s: %u events", text[i], g.p->n);
        at[i] = g.p->at[0];
        rig_free(&g);
    }
    CHECK(at[1] && at[2] && at[0], "each passes");
}

/* ---- a mapping changed in the middle of a wait -------------------------------------------------- */

#define REMAP_AT 100u

static void remap(uam_machine *m)
{
    const uint32_t to = 0x6032;   /* page 3: another page, which nobody watches */
    CHECK(uam_bus_write(uam_machine_bus(m), 0x2000 + 3 * 4, 4, UAM_ACC_LE | UAM_ACC_DEBUG, to)
          == UAM_OK, "remapped");
}

static void test_remapped(void)
{
    where = "a mapping changed";
    /* the range is virtual page 3's, at 0x5000 when the wait began; the guest writes 0x5004
     * through page 4 as well, before the change and after it. The first 40 ticks have the mapping
     * made: the script is held till then */
    static const char script[] = "on write=0x3000,len=8,count=60\npress a\n";
    uint64_t digest = 0, hash = 0, at = 0;
    for (unsigned jit = 0; jit < 2; jit++) {
        const shape s = { "", G_ARM_PAGED, K_INSN, 1, jit };
        rig g;
        if (!rig_make(&g, &s, &(with){ .script = script, .held = true }))
            return;
        run_to(g.m, 40);
        uam_input_hold(g.in, false);
        run_to(g.m, REMAP_AT);
        remap(g.m);
        uam_snapshot *snap[8] = { 0 };
        for (unsigned i = 0; i < 8; i++) {
            run_to(g.m, REMAP_AT + 10 + 20 * i);
            CHECK(uam_snapshot_take(g.m, &snap[i]) == UAM_OK, "%s", uam_snapshot_error());
        }
        run_to(g.m, END);
        CHECK(g.p->n == 2 && g.p->at[0] > REMAP_AT + 170, "%u events, at %llu, counter %u",
              g.p->n, ULL(g.p->at[0]), ram_of(g.m)[0x5000]);
        CHECK(!digest || (digest_of(g.m) == digest && g.p->at[0] == at), "the backends agree");
        digest = digest_of(g.m);
        hash = g.p->hash;
        at = g.p->at[0];
        for (unsigned i = 0; i < 8; i++) {
            rig f;
            if (!rig_make(&f, &s, &(with){ .script = script, .held = true }) || !snap[i])
                return;
            CHECK(uam_snapshot_restore(f.m, snap[i]) == UAM_OK, "%s", uam_snapshot_error());
            uam_input_hold(f.in, false);
            CHECK(digest_of(f.m) == uam_snapshot_digest(snap[i]), "the pieces are the record's");
            run_to(f.m, END);
            CHECK(digest_of(f.m) == digest && f.p->hash == hash, "cut %u: watched where it was", i);
            rig_free(&f);
            uam_snapshot_free(snap[i]);
        }
        rig_free(&g);
    }
}

/* ---- run until --------------------------------------------------------------------------------- */

static void until(uam_machine *m, const char *w, uint64_t limit, uam_stop_reason want, uint64_t at)
{
    char why[600];
    const uam_stop_reason r = uam_machine_run_until(m, w, limit, why, sizeof(why));
    CHECK(r == want && (at == UINT64_MAX || now_of(m) == at), "'%s': %s at %llu, want %s at %llu "
          "(%s)", w, uam_stop_reason_str(r), ULL(now_of(m)), uam_stop_reason_str(want), ULL(at), why);
    CHECK(!uam_machine_max_time(m), "'%s': the machine's own limit back", w);
}

static void test_until(void)
{
    for (size_t i = 0; i < UAM_ARRAY_LEN(shapes); i++) {
        const shape *s = &shapes[i];
        where = s->name;
        rig g;
        char b[128];
        uint64_t plain;
        if (!rig_make(&g, s, &(with){ 0 }))
            return;
        run_to(g.m, END);
        plain = digest_of(g.m);
        rig_free(&g);
        if (!rig_make(&g, s, &(with){ 0 }))
            return;
        const bool exact = s->k != K_COST && s->k != K_BUS;   /* (those stop short of a limit) */
        shape one = *s;
        one.harts = 1;
        trace_make(&one);
#define PAUSED(tick) (!exact ? UINT64_MAX : s->harts > 1 ? (tick) : trace[at_or_after(tick)].t)
        until(g.m, "frame 3", 0, UAM_STOP_NONE, PAUSED(frame_tick(3)));
        until(g.m, "frame 0", 0, UAM_STOP_NONE, UINT64_MAX);
        until(g.m, "at 1", 0, UAM_STOP_NONE, UINT64_MAX);
        until(g.m, "wait 2 frames", 0, UAM_STOP_NONE, PAUSED(frame_tick(5)));
        until(g.m, "wait 5", 0, UAM_STOP_NONE, PAUSED(now_of(g.m) + 5));
#undef PAUSED
        const uint64_t from = now_of(g.m);
        snprintf(b, sizeof(b), "on pc=%s,count=4", loop_of(s->g));
        until(g.m, b, 0, UAM_STOP_NONE, UINT64_MAX);
        if (s->harts == 1 && exact) {
            unsigned k = at_or_after(from);
            for (unsigned n = 0;; k++)
                if (trace[k].pc == strtoull(loop_of(s->g), NULL, 0) && ++n == 4)
                    break;
            CHECK(now_of(g.m) == trace[k].t + 1, "the fourth arrival: at %llu, the oracle has %llu",
                  ULL(now_of(g.m)), ULL(trace[k].t + 1));
        }
        const uint64_t c = counter(g.m, s->g) + 5;
        snprintf(b, sizeof(b), "poll 3 [%s]:%u>=%llu", count_of(s->g), width_of(s->g), ULL(c));
        until(g.m, b, 0, UAM_STOP_NONE, UINT64_MAX);
        CHECK(counter(g.m, s->g) >= c, "the condition holds");
        until(g.m, "on write=p:0x7000", 40, UAM_STOP_TIME_LIMIT, UINT64_MAX);
        until(g.m, "poll 3 0", 40, UAM_STOP_TIME_LIMIT, UINT64_MAX);
        run_to(g.m, END);
        CHECK(digest_of(g.m) == plain, "the run without waits ends alike");
        rig_free(&g);
    }

    /* the machine's own limit, another hook's stop, a stop asked for */
    where = "run until: other stops";
    rig g;
    if (!rig_make(&g, &shapes[0], &(with){ 0 }))
        return;
    uam_machine_set_max_time(g.m, 30);
    CHECK(uam_machine_run_until(g.m, "frame 2", 0, NULL, 0) == UAM_STOP_TIME_LIMIT
          && now_of(g.m) == 30 && uam_machine_max_time(g.m) == 30, "the machine's own limit first");
    uam_machine_set_max_time(g.m, 0);
    char err[200];
    uam_instrument *rules = uam_rules_create(g.m, "brk", NULL);
    CHECK(rules && uam_rules_add(rules, "pc=8,stop", err, sizeof(err)) >= 0, "%s", err);
    CHECK(uam_machine_run_until(g.m, "on pc=8", 0, NULL, 0) == UAM_STOP_HOOK, "a breakpoint at "
          "the same arrival is not swallowed");
    CHECK(uam_machine_run_until(g.m, "frame 9", 0, NULL, 0) == UAM_STOP_HOOK, "nor on the way");
    uam_instrument_remove(rules);
    uam_machine_stop(g.m, 7);
    CHECK(uam_machine_run_until(g.m, "frame 9", 0, NULL, 0) == UAM_STOP_REQUEST, "a stop asked for");
    uam_machine_cancel_stop(g.m);
    CHECK(uam_machine_run_until(g.m, "frame 9", 0, NULL, 0) == UAM_STOP_NONE
          && now_of(g.m) == frame_tick(9), "and on");
    rig_free(&g);
}

/* A program that waits and acts, recorded, and the log replayed in one run. */
static void test_until_recorded(const char *dir)
{
    char log[300];
    snprintf(log, sizeof(log), "%s/until.log", dir);
    for (unsigned k = 0; k < 5; k++) {
        static const shape ss[] = { { "recorded, asleep, two harts in slices", G_RV_SLEEP, K_INSN, 2, false },
                                    { "recorded", G_RV, K_INSN, 1, false },
                                    { "recorded, asleep", G_RV_SLEEP, K_INSN, 1, true },
                                    { "recorded, asleep, two harts", G_RV_SLEEP, K_UNIT, 2, false },
                                    { "recorded, two harts", G_RV, K_UNIT, 2, true } };
        const shape *s = &ss[k];
        const bool asleep = s->g == G_RV_SLEEP;
        where = s->name;
        rig g;
        uint64_t digest = 0, hash[2] = { 0 }, end = 0;
        for (unsigned rec = 0; rec < 2; rec++) {   /* without a recorder, then with one */
            if (!rig_make(&g, s, &(with){ .tool = true, .rec = rec ? log : NULL }) || (rec && !g.rec))
                return;
            if (rec)
                CHECK(uam_recorder_watch_all(g.rec) == 1
                      && uam_recorder_begin(g.rec, UAM_RECORD_POWER_ON) == UAM_OK, "begun");
            const uam_input_event ev = { 0, UAM_INPUT_KEY, UAM_KEY_A, 1 };
            until(g.m, "frame 2", 0, UAM_STOP_NONE, frame_tick(2));
            CHECK(uam_input_enter(g.in, &ev, 1, NULL) == UAM_OK, "entered");
            until(g.m, "wait 2 frames", 0, UAM_STOP_NONE, frame_tick(4));
            if (!asleep)
                until(g.m, "on write=0x200,count=3", 0, UAM_STOP_NONE, UINT64_MAX);
            CHECK(uam_input_enter(g.in, &ev, 1, NULL) == UAM_OK, "entered");
            until(g.m, asleep ? "poll 10 1" : "poll 10 [0x200]:4>=60", 0, UAM_STOP_NONE, UINT64_MAX);
            until(g.m, "frame 11", 0, UAM_STOP_NONE, frame_tick(11));
            CHECK(g.p->n == 2, "%u events", g.p->n);
            hash[rec] = g.p->hash;
            end = now_of(g.m);
            if (rec) {
                digest = digest_of(g.m);
                CHECK(uam_recorder_end(g.rec) == UAM_OK, "ended");
            }
            rig_free(&g);
        }
        CHECK(hash[0] == hash[1], "the same events with a recorder and without");
        if (!rig_make(&g, s, &(with){ .tool = true, .rep = log }) || !g.rep)
            return;
        char why[600] = "";
        CHECK(uam_replayer_begin(g.rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK, "%s", why);
        const uam_stop_reason r = uam_machine_run(g.m, 0);
        CHECK((r == UAM_STOP_TIME_LIMIT || (asleep && r == UAM_STOP_DEADLOCK)) && now_of(g.m) == end,
              "the replay ends at %llu (%s), the recording at %llu", ULL(now_of(g.m)),
              uam_stop_reason_str(r), ULL(end));
        uam_replay_result res;
        uam_replayer_result(g.rep, &res);
        CHECK(res.agree && digest_of(g.m) == digest, "agrees: %s", res.why);
        rig_free(&g);
        unlink(log);
    }
}

/* Harts that wait with nothing armed. */
static void test_asleep(void)
{
    where = "asleep";
    for (unsigned k = 0; k < 4; k++) {
        const shape s = { "", G_RV_SLEEP, k & 2 ? K_UNIT : K_INSN, k & 2 ? 2 : 1, k & 1 };
        rig g;
        if (!rig_make(&g, &s, &(with){ 0 }))
            return;
        until(g.m, "frame 5", 0, UAM_STOP_NONE, frame_tick(5));
        CHECK(uam_machine_run(g.m, 0) == UAM_STOP_DEADLOCK && now_of(g.m) == frame_tick(5),
              "a plain run ends as before");
        until(g.m, "on pc=0", 0, UAM_STOP_DEADLOCK, frame_tick(5));
        until(g.m, "on pc=0", 50, UAM_STOP_TIME_LIMIT, frame_tick(5) + 50);
        uam_machine_set_max_stall(g.m, 8);
        until(g.m, "poll 10 0", 0, UAM_STOP_LIVELOCK, UINT64_MAX);
        rig_free(&g);
        /* a script's: its timers are the guest's */
        if (!rig_make(&g, &s, &(with){ .script = "frame 5\npress a\npoll 10 0\n" }))
            return;
        uam_machine_set_max_stall(g.m, 8);
        CHECK(uam_machine_run(g.m, 0) == UAM_STOP_LIVELOCK, "a poll nothing answers is a livelock");
        CHECK(g.p->n == 2 && g.p->at[0] == frame_tick(5), "the frame before it passed");
        rig_free(&g);
    }
}

/* ---- worlds of two machines --------------------------------------------------------------------- */

/* Each machine with a script of its own; b also with a window onto a's memory, which a wait
 * does not read (it would run a). threads 0: in turn. */
static uam_world *pair_make(uam_machine *m[2], pad *p[2], uam_input *in[2], unsigned threads)
{
    static const char *const text[2] = {
        "frame 2\npress a\non pc=0,count=9\npress b\npoll 10 [0x200]:4>=40\npress a\n",
        "wait 3 frames\npress b\non write=0x200,if value>30\npress b\nat 300\npress b\n"
        "poll 10 [p:0x10200]:4!=0\npress a\n",
    };
    uam_world *w = uam_world_new();
    if (threads) {
        const uam_threaded_runner_config cfg = { .threads = threads };
        CHECK(uam_world_add_threaded_runner(w, "threads", &cfg), "threads");
    }
    for (unsigned i = 0; i < 2; i++) {
        char why[600] = "";
        in[i] = uam_input_script_create(w, i ? "in1" : "in0", text[i], strlen(text[i]), "t.txt", why,
                                        sizeof(why));
        CHECK(in[i], "%s", why);
        m[i] = uam_machine_new(w, i ? "b" : "a");
        uam_machine_add_hart(m[i], "hart0", &uam_isa_rv32);
        uam_space_map_ram(uam_machine_space(m[i]), "ram", 0, 0x8000);
        program(ram_of(m[i]), G_RV);
        p[i] = uam_device_new(m[i], "pad", sizeof(pad), &pad_ops);
        p[i]->in = in[i];
        uam_timer_init(&p[i]->prompt, pad_prompt, p[i]);
        uam_machine_set_frames(m[i], 5 * i, FRAME_PERIOD + i);
    }
    if (!threads)
        CHECK(uam_space_map_remote(uam_machine_space(m[1]), "win", 0x10000, 0x1000,
                                   uam_machine_space(m[0]), 0, NULL) == UAM_OK, "a window");
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    return w;
}

static void test_worlds(void)
{
    where = "two machines";
    uint64_t h[2] = { 0 };
    for (unsigned k = 0; k < 4; k++) {
        /* in turn, whole and in pieces, and on threads */
        uam_machine *m[2];
        pad *p[2];
        uam_input *in[2];
        if (k > 1 && sysconf(_SC_NPROCESSORS_ONLN) < 2)
            break;
        uam_world *w = pair_make(m, p, in, k > 1 ? 2 : 0);
        /* (world time: picoseconds) */
        const uint64_t tick = UINT64_C(1000000000000) / uam_clock_hz(uam_machine_clock(m[0]));
        for (uint64_t t = k & 1 ? 7 : END; t < END; t += 7)
            CHECK(!uam_world_run(w, t * tick), "bounded");
        CHECK(!uam_world_run(w, END * tick), "to the end");
        CHECK(p[0]->n == 6 && p[1]->n == 6, "%u and %u events", p[0]->n, p[1]->n);
        CHECK(p[0]->at[0] == 2 * FRAME_PERIOD && p[1]->at[0] == 5 + 2 * (FRAME_PERIOD + 1)   /* frames 0, 1, 2 begin */
              && p[1]->at[4] == 300, "at %llu, %llu, %llu", ULL(p[0]->at[0]), ULL(p[1]->at[0]),
              ULL(p[1]->at[4]));
        CHECK(uam_input_script_left(in[1]) == 2, "memory of another machine is not read");
        CHECK(!k || (p[0]->hash == h[0] && p[1]->hash == h[1]), "run %u: the same ticks", k);
        h[0] = p[0]->hash;
        h[1] = p[1]->hash;
        uam_world_free(w);
    }
}

/* ---- the refusals ------------------------------------------------------------------------------ */

static void no_script(const char *text, const char *want)
{
    char why[600] = "";
    uam_world *w = uam_world_new();
    CHECK(!uam_input_script_create(w, "input", text, strlen(text), "t.txt", why, sizeof(why))
          && !strcmp(why, want), "'%s': '%s', want '%s'", text, why, want);
    uam_world_free(w);
}

/* Read, and refused by the machine that takes it: the script does not begin. */
static void no_fit(const char *text, bool frames, const char *want)
{
    rig g;
    if (!rig_make(&g, &shapes[0], &(with){ .script = text, .held = true, .no_frames = !frames }))
        return;
    char why[600] = "";
    CHECK(!uam_input_script_check(g.in, why, sizeof(why)) && !strncmp(why, want, strlen(want)),
          "'%s': '%s', want '%s'", text, why, want);
    uam_input_hold(g.in, false);
    run_to(g.m, 100);
    CHECK(!g.p->n && uam_input_script_left(g.in) == 2, "'%s': it does not begin", text);
    rig_free(&g);
}

static void no_until(uam_machine *m, const char *w, const char *want)
{
    char why[600] = "";
    const uint64_t t = now_of(m);
    CHECK(uam_machine_run_until(m, w, 0, why, sizeof(why)) == UAM_STOP_ERROR
          && !strncmp(why, want, strlen(want)) && now_of(m) == t, "'%s': '%s', want '%s'", w, why, want);
}

static uam_stop_reason inner;
static uam_hook_action nested(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    char why[200] = "";
    (void)cpu;
    (void)pc;
    inner = uam_machine_run_until(ctx, "frame 9", 0, why, sizeof(why));
    CHECK(!strcmp(why, "machine main is in a run already"), "nested: %s", why);
    return UAM_HOOK_CONTINUE;
}

static void test_refusals(void)
{
    where = "refusals";
    no_script("press a\non pc=0,set a0=1\n", "t.txt:2: on: a wait takes no action (set)");
    no_script("on pc=0,log\n", "t.txt:1: on: a wait takes no action (log)");
    no_script("on pc=0,count=2,stop\n", "t.txt:1: on: a wait takes no action (stop)");
    no_script("on pc=0,delay=5\n", "t.txt:1: on: a wait takes no delay=");
    no_script("on pc=0,name=x\n", "t.txt:1: on: a wait takes no name=");
    no_script("on pc=0,count=0\n", "t.txt:1: on: bad 'count=0': count=N, N at least 1");
    no_script("on\n", "t.txt:1: on: a place is pc=ADDR, or read=, write= or access= and [p:]ADDR");
    no_script("frame\n", "t.txt:1: expected 'frame N' (N from 0, below 2^62)");
    no_script("frame -1\n", "t.txt:1: expected 'frame N' (N from 0, below 2^62)");
    no_script("wait 0 frames\n", "t.txt:1: frames: at least 1 of them");
    no_script("at 3 frames\n", "t.txt:1: a time is N (ticks) or N followed by ns, us, ms or s, not "
              "'3 frames'");
    no_script("poll 0 1\n", "t.txt:1: poll: a time of 0 between its looks");
    no_script("poll 10\n", "t.txt:1: poll: expected 'poll TIME [hart=NAME] COND'");
    no_script("poll 10ms\n", "t.txt:1: poll: expected 'poll TIME [hart=NAME] COND'");
    no_script("poll x 1\n", "t.txt:1: a time is N (ticks) or N followed by ns, us, ms or s");
    no_fit("frame 3\npress a\n", false,
           "t.txt:1: frame: machine main declares no frames (uam_machine_set_frames)");
    no_fit("wait 3 frames\npress a\n", false,
           "t.txt:1: frames: machine main declares no frames (uam_machine_set_frames)");
    no_fit("frame 4611686018427387903\npress a\n", true, "t.txt:1: frame: frame 4611686018427387903 "
           "of machine main begins past the horizon");
    no_fit("press a\non pc=nowhere\n", true, "t.txt:2: on: 'nowhere' is neither a register");
    no_fit("press a\non pc=0,hart=hart7\n", true, "t.txt:2: on: ");
    no_fit("press a\npoll 5 [nowhere]\n", true, "t.txt:2: poll: 'nowhere' is neither a register");
    no_fit("press a\npoll 5 addr\n", true, "t.txt:2: poll: 'addr' is neither a register");
    no_fit("press a\npoll 5 hart=hart7 1\n", true, "t.txt:2: poll: ");

    rig g;
    if (!rig_make(&g, &shapes[0], &(with){ .no_frames = true }))
        return;
    no_until(g.m, "frame 3", "frame: machine main declares no frames (uam_machine_set_frames)");
    no_until(g.m, "press a", "expected wait TIME, at TIME, frame N");
    no_until(g.m, "on pc=0,set a0=1", "on: a wait takes no action (set)");
    no_until(g.m, "on pc=nowhere", "on: 'nowhere' is neither a register");
    no_until(g.m, "poll 5 nowhere", "poll: 'nowhere' is neither a register");
    CHECK(uam_machine_run_until(NULL, "at 1", 0, NULL, 0) == UAM_STOP_ERROR, "no machine");
    CHECK(uam_machine_add_pc_hook(g.m, 12, nested, g.m) == UAM_OK, "a hook");
    run_to(g.m, 20);
    uam_machine_remove_pc_hook(g.m, 12, nested, g.m);
    CHECK(inner == UAM_STOP_ERROR && now_of(g.m) == 20, "refused inside a run, which goes on");
    CHECK(uam_machine_set_frames(g.m, 0, 10) == UAM_ERR_SEALED, "frames once sealed");
    CHECK(!uam_machine_frame_at(g.m, 0, NULL), "no frames");
    rig_free(&g);

    rig_make(&g, &shapes[0], &(with){ .unsealed = true });
    CHECK(uam_machine_set_frames(g.m, 0, 0) == UAM_ERR_INVALID, "a period of 0");
    uint64_t t = 0;
    CHECK(uam_machine_frame_at(g.m, 7, &t) && t == frame_tick(7), "frame 7 at %llu", ULL(t));
    CHECK(!uam_machine_frame_at(g.m, UINT64_MAX, &t), "past the horizon");
    CHECK(uam_machine_run_until(g.m, "at 1", 0, NULL, 0) == UAM_STOP_ERROR, "not sealed");
    rig_free(&g);

    rig_make(&g, &shapes[0], &(with){ .thr = true });
    no_until(g.m, "frame 3", "a run until a wait passes is refused on threads");
    rig_free(&g);

    uam_world *w = uam_world_new();
    uam_machine *m = NULL;
    for (unsigned i = 0; i < 2; i++) {
        m = uam_machine_new(w, i ? "b" : "a");
        uam_machine_add_hart(m, "hart0", &uam_isa_rv32);
        uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x1000);
    }
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    no_until(m, "at 1", "a run until a wait passes is for a world of one machine, and this has 2");
    uam_world_free(w);
}

/* Names: the machine's symbols. */
static bool a_symbol(void *ctx, const char *name, uint64_t *v)
{
    *v = *(const uint64_t *)ctx;
    return !strcmp(name, "bump");
}

static void test_symbols(void)
{
    where = "symbols";
    static const uint64_t bump = 4;
    rig g;
    if (!rig_make(&g, &shapes[0], &(with){ .script = "on pc=bump+4,count=2\npress a\n", .held = true }))
        return;
    uam_machine_set_wait_symbols(g.m, a_symbol, (void *)(uintptr_t)&bump);
    uam_input_hold(g.in, false);
    run_to(g.m, 50);
    CHECK(g.p->n == 2 && g.p->at[0] == 7, "at pc 8 for the second time: %llu", ULL(g.p->at[0]));
    until(g.m, "on pc=bump", 0, UAM_STOP_NONE, 54);
    rig_free(&g);
}

int main(void)
{
    char dir[256];
    snprintf(dir, sizeof(dir), "%s/uam-waits-XXXXXX",
             getenv("TMPDIR") && *getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (!mkdtemp(dir)) {
        fprintf(stderr, "test_waits: cannot make %s\n", dir);
        return 1;
    }
    uam_log_set_threshold(UAM_LOG_ERROR);   /* (a script closed with a wait left is no news here) */
    test_scripts();
    test_ranges();
    test_harts();
    test_remapped();
    test_until();
    test_until_recorded(dir);
    test_asleep();
    test_worlds();
    test_refusals();
    test_symbols();
    rmdir(dir);
    printf("test_waits: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
