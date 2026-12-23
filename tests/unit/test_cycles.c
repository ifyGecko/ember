/*
 * test_cycles.c - A hart on a cycle clock (clock.h, hart.h; REDESIGN section 19, C3).
 *
 * A toy instruction set (rv32's hart with a lifter of its own) whose instructions carry
 * their costs through each of the IR's ways (ir.h): an IMARK's static cost, a cost above
 * what an IMARK holds, a guarded UAM_OP_COST and a computed one. Checked, to the cycle:
 *   - what each costs, and that a hart on unit cost pays one cycle per instruction;
 *   - a timer's deadline and the time limit, on a clock of ratio 1 and of 2/3 (the first
 *     cycle at whose tick they are due, and the conversions both ways);
 *   - the instruction bound (-n) exact whatever the costs, and anchored: the same stops on
 *     both backends; at costs above one, stops at the ends of blocks but the last, as many
 *     blocks as the instruction clock runs; on the JIT a chain under that bound refilled in
 *     native code, coming back to the run loop only for the last blocks;
 *   - a taken branch's cost added on its EXIT's way out by the JIT, stopped anywhere;
 *   - an idle skip to a timer, and a spin loop skipped at its own pass cost in time;
 *   - a device's stall, real for the hart's accesses and not a tool's;
 *   - the time read from within a block (the root's, a node's, a device's), every ratio;
 *   - snapshots taken mid-run restoring to the run's continuation, on both ratios, and
 *     refused across a default machine and a cycle machine both ways;
 *   - several harts each on a cycle clock (REDESIGN 19.9): a timer fires once every hart
 *     has reached it, each at the first cycle of its own clock there, whatever the
 *     quantum; a waiting hart catches up to it; every hart waiting skips to it; the time
 *     devices read never goes back; two rates; snapshots mid-round and the two backends
 *     ending alike;
 *   - sealing's refusals (no hart on a cycle clock, one of two harts on one, two harts on
 *     one, another machine's clock).
 * Every case runs on the interpreter and on the JIT (whose cycle form compiles the hart's
 * blocks, REDESIGN 19.7), to the same cycle.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/isa/riscv.h"
#include "uam/snapshot.h"

static int n_checks, n_failed;
static bool jit_on;          /* the cases' machines run on the JIT */
static uint64_t n_native;    /* blocks the JIT ran natively, over the JIT's cases */

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__,       \
                    jit_on ? "jit" : "interpreter");                       \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

/* ---- the toy instruction set --------------------------------------------------------- */

/* One 32-bit little-endian word per instruction: op | r << 8 | imm << 16. Registers are
 * rv32's x1..x15 (4 bytes each from offset 0). */
enum { NOP, ADDI, DBNZ, J, ST, LD, WAIT, HALT, CYC, BIG, CYCG, JR };

#define INSN(op, r, imm) ((uint32_t)(op) | (uint32_t)(r) << 8 | (uint32_t)((imm) & 0xffff) << 16)
#define DEV_BASE 0x8000u

static uam_status toy_lift(uam_lift_ctx *lc)
{
    uam_builder *b = lc->b;
    uint64_t pc = lc->pc;
    for (unsigned n = 0; n < lc->max_insns && n < 8; n++, pc += 4) {
        uint64_t w;
        if (lc->fetch(lc, pc, 4, &w) != UAM_OK) {
            if (!n)
                return UAM_ERR_FAULT;
            break;
        }
        const unsigned op = w & 0xff, r = (w >> 8) & 0xf;
        const uint32_t imm = (uint32_t)(w >> 16) & 0xffff;
        const int32_t simm = (int16_t)imm;
        uam_imark(b, pc, 4);
        switch (op) {
        case NOP:
            uam_cost(b, imm);   /* 0 and 1: one cycle */
            break;
        case ADDI:
            uam_put(b, 32, 4 * r, uam_binop(b, UAM_OP_ADD, 32, uam_get(b, 32, 4 * r),
                                            uam_imm(b, (uint32_t)simm)), UAM_REF_NONE);
            break;
        case DBNZ: {   /* x[r]--, and to pc + 4 * simm while not 0; taken costs 2 more */
            uam_ref v = uam_binop(b, UAM_OP_SUB, 32, uam_get(b, 32, 4 * r), uam_imm(b, 1));
            uam_put(b, 32, 4 * r, v, UAM_REF_NONE);
            uam_ref taken = uam_binop(b, UAM_OP_NE, 32, v, uam_imm(b, 0));
            uam_cost_dyn(b, uam_imm(b, 2), taken);
            uam_exit(b, taken, uam_imm(b, pc + 4 * (int64_t)simm), UAM_EXIT_JUMP);
            uam_exit(b, UAM_REF_NONE, uam_imm(b, pc + 4), UAM_EXIT_JUMP);
            return UAM_OK;
        }
        case J:
            uam_exit(b, UAM_REF_NONE, uam_imm(b, pc + 4 * (int64_t)simm), UAM_EXIT_JUMP);
            return UAM_OK;
        case JR:    /* to x[r], computed */
            uam_exit(b, UAM_REF_NONE, uam_get(b, 32, 4 * r), UAM_EXIT_JUMP);
            return UAM_OK;
        case ST:
            uam_st(b, 32, UAM_ACC_LE, uam_imm(b, DEV_BASE + 4 * imm), uam_get(b, 32, 4 * r),
                   UAM_REF_NONE);
            break;
        case LD:
            uam_put(b, 32, 4 * r, uam_ld(b, 32, UAM_ACC_LE, uam_imm(b, DEV_BASE + 4 * imm),
                                         UAM_REF_NONE), UAM_REF_NONE);
            break;
        case WAIT:
            uam_wait(b, uam_imm(b, pc + 4));
            return UAM_OK;
        case HALT:
            uam_trap(b, UAM_REF_NONE, UAM_TRAP_HALT, uam_get(b, 32, 4 * r), uam_imm(b, 0));
            return UAM_OK;
        case CYC:   /* costs x[r] more, computed only where costs are charged */
            if (uam_lift_cycles(b))
                uam_cost_dyn(b, uam_get(b, 32, 4 * r), UAM_REF_NONE);
            break;
        case CYCG:  /* costs imm more while x[r] is not 0: a guarded constant */
            uam_cost_dyn(b, uam_imm(b, imm), uam_binop(b, UAM_OP_NE, 32, uam_get(b, 32, 4 * r),
                                                       uam_imm(b, 0)));
            break;
        case BIG:   /* imm thousand cycles: above what an IMARK holds */
            uam_cost(b, imm * 1000u);
            break;
        default:
            return UAM_ERR_INVALID;
        }
    }
    uam_exit(b, UAM_REF_NONE, uam_imm(b, pc), UAM_EXIT_JUMP);
    return UAM_OK;
}

static bool woken;   /* the wake condition a timer sets */

static bool toy_wakeup(uam_cpu *cpu)
{
    (void)cpu;
    return woken;
}

static bool toy_take(uam_cpu *cpu)
{
    (void)cpu;
    return false;
}

static uam_isa toy;

static void toy_init(void)
{
    toy = uam_isa_rv32;
    toy.name = "toy";
    toy.lift = toy_lift;
    toy.irq_take = toy_take;
    toy.irq_wakeup = toy_wakeup;
}

/* ---- a device: reads record their time and stall; its timer -------------------------- */

typedef struct probedev {
    uam_device  dev;
    uam_machine *m;
    uam_clock  *clk;          /* its timer's clock */
    uam_timer   t;
    uint64_t    period;       /* re-arms every period counts of clk; 0: once */
    bool        stop;         /* a firing stops the run */
    uint64_t    stall;        /* cycles each read stalls */
    uam_clock  *retime;       /* the first write sets it to 1/2 of its parent, then 1/1 */
    unsigned    writes;
    uint64_t    reads, read_at[4], fires, fired_cycles, fired_now;
    uint64_t    fired_c1;     /* hart 1's cycles at the last firing (several harts) */
    uam_clock  *node;         /* a plain node: reads record the root's and its now too */
    uint64_t    root_at[4], node_at[4];
    uint64_t    arm_on_write; /* write arm_write (0: the first) arms its timer this many */
    unsigned    arm_write;    /* counts of clk on */
} probedev;

static uint64_t fire_log[256];   /* the hart's cycles at each firing (test_bound_blocks) */
static unsigned n_fire_log;

static void probe_fire(void *ctx)
{
    probedev *p = ctx;
    p->fires++;
    p->fired_cycles = uam_hart_cycles(uam_machine_hart(p->m, 0));
    if (n_fire_log < UAM_ARRAY_LEN(fire_log))
        fire_log[n_fire_log++] = p->fired_cycles;
    p->fired_now = uam_clock_now(uam_machine_clock(p->m));
    if (uam_machine_nharts(p->m) > 1)
        p->fired_c1 = uam_hart_cycles(uam_machine_hart(p->m, 1));
    woken = true;
    if (p->period)
        uam_clock_arm(p->clk, &p->t, uam_clock_now(p->clk) + p->period);
    if (p->stop)
        uam_machine_stop(p->m, 7);
}

static uint64_t read_log[512];   /* every read's time (test_rounds) */
static unsigned n_read_log;

static uam_status probe_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    probedev *p = UAM_CONTAINER_OF(dev, probedev, dev);
    (void)off;
    (void)size;
    if (n_read_log < UAM_ARRAY_LEN(read_log))
        read_log[n_read_log++] = uam_device_now(dev);
    if (p->reads < 4) {
        p->read_at[p->reads] = uam_device_now(dev);
        if (p->node) {
            p->root_at[p->reads] = uam_clock_now(uam_machine_clock(p->m));
            p->node_at[p->reads] = uam_clock_now(p->node);
        }
    }
    p->reads++;
    *val = p->reads;
    if (p->stall)
        uam_device_stall(dev, p->stall);
    return UAM_OK;
}

static uam_status probe_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    probedev *p = UAM_CONTAINER_OF(dev, probedev, dev);
    (void)off; (void)size; (void)val;
    if (p->arm_on_write && p->writes++ == p->arm_write)
        uam_clock_arm(p->clk, &p->t, uam_clock_now(p->clk) + p->arm_on_write);
    if (p->retime) {   /* 1/2, then 1/1 again (an epoch whose t0 and c0 differ) */
        const uint32_t div = ++p->writes == 1 ? 2 : 1;
        CHECK(uam_clock_node_set(p->retime, 1, div) == UAM_OK, "the ratio changed");
    }
    return UAM_OK;
}

static void probe_save(uam_brick *b, uam_state_writer *w)
{
    probedev *p = UAM_CONTAINER_OF(b, probedev, dev.brick);
    uam_state_put_timer(w, &p->t);
    uam_state_put_u64(w, p->fires);
    uam_state_put_u64(w, p->reads);
    uam_state_put_bool(w, woken);
}

static void probe_restore(uam_brick *b, uam_state_reader *r)
{
    probedev *p = UAM_CONTAINER_OF(b, probedev, dev.brick);
    uam_state_get_timer(r, &p->t);
    p->fires = uam_state_get_u64(r);
    p->reads = uam_state_get_u64(r);
    woken = uam_state_get_bool(r);
}

static void probe_destroy(uam_brick *b)
{
    probedev *p = UAM_CONTAINER_OF(b, probedev, dev.brick);
    uam_clock_cancel(p->clk, &p->t);
}

static const uam_device_ops probe_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-probe", .save = probe_save,
               .restore = probe_restore, .destroy = probe_destroy },
    .read = probe_read, .write = probe_write,
};

/* ---- machines ------------------------------------------------------------------------ */

typedef struct rig {
    uam_machine *m;
    uam_hart    *h;
    uam_clock   *cc;    /* the cycle clock; NULL: the hart is on the instruction clock */
    probedev    *p;
} rig;

/* The toy on a cycle clock at root * mul / div (mul 0: on the instruction clock), unit cost
 * or not, its program at 0, the probe at DEV_BASE; sealed. With `node_div`, a plain node at
 * 1/node_div of the root (the probe's `node`), the probe's clock if `join`. */
static rig rig_node(uint32_t mul, uint32_t div, bool unit, const uint32_t *code, size_t n,
                    uint32_t node_div, bool join)
{
    rig g = { 0 };
    woken = false;
    g.m = tm_new(&toy);
    CHECK(g.m, "the machine");
    g.h = uam_machine_hart(g.m, 0);
    uam_space *sp = uam_machine_space(g.m);
    CHECK(uam_space_map_ram(sp, "ram", 0, 0x4000) == UAM_OK, "ram");
    g.p = uam_device_new(g.m, "probe", sizeof(probedev), &probe_ops);
    g.p->m = g.m;
    uam_timer_init(&g.p->t, probe_fire, g.p);
    CHECK(uam_space_map_device(sp, &g.p->dev, DEV_BASE, 0x100, NULL) == UAM_OK, "probe");
    uam_clock *root = uam_machine_clock(g.m);
    if (mul) {
        g.cc = uam_cycle_clock(g.m, "hart0.cycles", root, mul, div);
        CHECK(g.cc && uam_hart_set_clock(g.h, g.cc) == UAM_OK, "the hart on a cycle clock");
        CHECK(uam_hart_set_unit_cost(g.h, unit) == UAM_OK, "unit cost %d", unit);
    }
    g.p->clk = root;
    if (node_div) {
        g.p->node = uam_clock_node(g.m, "slow", root, 1, node_div);
        CHECK(g.p->node, "the node");
        if (join)
            CHECK(uam_device_set_clock(&g.p->dev, g.p->node) == UAM_OK, "the probe on the node");
    }
    if (!tm_seal_at(g.m, 0)) {
        fprintf(stderr, "FAIL: sealing the test's machine\n");
        exit(1);
    }
    for (size_t i = 0; i < n; i++)
        uam_space_write(sp, 4 * i, 4, UAM_ACC_LE, code[i]);
    if (jit_on)
        CHECK(uam_machine_set_jit(g.m, true), "the JIT");
    return g;
}

static rig rig_new(uint32_t mul, uint32_t div, bool unit, const uint32_t *code, size_t n)
{
    return rig_node(mul, div, unit, code, n, 0, false);
}

static void rig_free(rig *g)
{
    uam_exec_stats st;
    uam_hart_get_stats(g->h, &st);
    n_native += st.blocks_native;
    tm_free(g->m);
    g->m = NULL;
}

static uint64_t cycles(const rig *g) { return uam_hart_cycles(g->h); }
static uint64_t icount(const rig *g) { return uam_hart_icount(g->h); }
static uint64_t now(const rig *g)    { return uam_clock_now(uam_machine_clock(g->m)); }

/* tick(c) and first(T) of a clock at mul/div of the root from 0, 0 (the model). */
static uint64_t m_tick(uint64_t c, uint32_t mul, uint32_t div)
{
    return (c * div + mul - 1) / mul;
}
static uint64_t m_first(uint64_t T, uint32_t mul, uint32_t div)
{
    return T ? (T - 1) * mul / div + 1 : 0;
}

/* ---- costs ----------------------------------------------------------------------------- */

static void test_costs(void)
{
    const uint32_t code[] = {
        INSN(NOP, 0, 5),      /* 5 */
        INSN(NOP, 0, 0),      /* 1 */
        INSN(ADDI, 1, 3),     /* 1 */
        INSN(CYC, 1, 0),      /* 1 + x1 = 4 */
        INSN(BIG, 0, 5),      /* 5000: 4095 in the IMARK, 905 a COST */
        INSN(ADDI, 2, 3),     /* 1 */
        INSN(DBNZ, 2, 0),     /* x2 3 -> 0: taken twice (3 each), then 1 */
        INSN(HALT, 0, 0),     /* 1 */
    };
    const uint64_t want = 5 + 1 + 1 + 4 + 5000 + 1 + 7 + 1;
    {
        rig g = rig_new(1, 1, false, code, UAM_ARRAY_LEN(code));
        uam_machine_set_verify(g.m, true);
        uam_stop_reason why = uam_machine_run(g.m, 0);
        CHECK(why == UAM_STOP_HALT, "halts (%s)", uam_stop_reason_str(why));
        CHECK(cycles(&g) == want, "costs %llu, want %llu", ULL(cycles(&g)), ULL(want));
        CHECK(icount(&g) == 10, "icount %llu", ULL(icount(&g)));
        CHECK(now(&g) == want, "the timeline at ratio 1: %llu", ULL(now(&g)));
        uam_exec_stats st;
        uam_hart_get_stats(g.h, &st);
        /* on the JIT every block natively, costs of each kind included */
        CHECK(jit_on ? st.blocks_native > 0 && st.blocks_compiled > 0 && !st.blocks_interp
                     : st.blocks_native == 0 && st.blocks_compiled == 0,
              "compiled and run natively on the JIT only (%llu, %llu, %llu interpreted)",
              ULL(st.blocks_native), ULL(st.blocks_compiled), ULL(st.blocks_interp));
        rig_free(&g);
    }
    /* unit cost: one per instruction */
    rig g = rig_new(1, 1, true, code, UAM_ARRAY_LEN(code));
    uam_machine_set_verify(g.m, true);
    CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT, "halts");
    CHECK(cycles(&g) == 10 && icount(&g) == 10, "unit cost: %llu cycles", ULL(cycles(&g)));
    rig_free(&g);
    /* the instruction clock: no cycles */
    g = rig_new(0, 0, false, code, UAM_ARRAY_LEN(code));
    CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT, "halts");
    CHECK(cycles(&g) == 0 && icount(&g) == 10 && now(&g) == 10, "instruction clock: %llu %llu",
          ULL(cycles(&g)), ULL(now(&g)));
    rig_free(&g);
}

/* ---- deadlines, the time limit, the instruction bound, spin ----------------------------- */

/* A loop of `cost` + 1 cycles a pass, NOP then J: a spin loop (a pass changes nothing). */
static void test_deadlines(void)
{
    const uint32_t code[] = { INSN(NOP, 0, 3), INSN(J, 0, -1) };
    /* boundaries at 4k and 4k + 3: a timer due at T fires at the first at or past T */
    const uint64_t Ts[] = { 100, 101, 102, 103, 104, 1000000000ull };
    for (size_t i = 0; i < UAM_ARRAY_LEN(Ts); i++) {
        rig g = rig_new(1, 1, false, code, 2);
        g.p->stop = true;
        uam_clock_arm(uam_machine_clock(g.m), &g.p->t, Ts[i]);
        uam_stop_reason why = uam_machine_run(g.m, 0);
        uint64_t want = Ts[i] % 4 == 0 || Ts[i] % 4 == 3 ? Ts[i] : Ts[i] + (Ts[i] % 4 == 1 ? 2 : 1);
        CHECK(why == UAM_STOP_REQUEST || why == UAM_STOP_HALT, "stops (%s)", uam_stop_reason_str(why));
        CHECK(g.p->fires == 1 && g.p->fired_cycles == want && g.p->fired_now == want,
              "T %llu: fired at cycles %llu now %llu, want %llu", ULL(Ts[i]),
              ULL(g.p->fired_cycles), ULL(g.p->fired_now), ULL(want));
        uam_exec_stats st;
        uam_hart_get_stats(g.h, &st);
        if (Ts[i] > 1000000)   /* in time: the passes counted, not run */
            CHECK(st.blocks_executed > Ts[i] / 4 - 4, "%llu blocks", ULL(st.blocks_executed));
        rig_free(&g);
    }
    /* spin loops whose pass has a guarded cost, its guard false (x7 0) or true (x7 1):
     * passes of 2 or 7 cycles, skipped at their own cost */
    for (int on = 0; on < 2; on++) {
        const uint32_t g[] = { INSN(ADDI, 7, on), INSN(CYCG, 7, 5), INSN(J, 0, -1) };
        const uint64_t T = 100000001, pass = on ? 7 : 2;
        rig q = rig_new(1, 1, false, g, 3);
        uam_clock_arm(uam_machine_clock(q.m), &q.p->t, T);
        uam_machine_set_max_time(q.m, T + 100);
        CHECK(uam_machine_run(q.m, 0) == UAM_STOP_TIME_LIMIT, "to the time limit");
        /* boundaries: 1, then 1 + k * pass and 1 + k * pass + pass - 1 */
        uint64_t want = 1;
        while (want < T) {
            const uint64_t r = (want - 1) % pass;
            want += r == 0 ? pass - 1 : 1;
        }
        /* cycles and instructions agree: 1, then CYCG (1 or 6) and J (1) a pass */
        const uint64_t n = icount(&q) - 1;
        CHECK(cycles(&q) == 1 + n / 2 * pass + (n % 2) * (pass - 1),
              "guarded spin %d: %llu cycles for %llu instructions", on, ULL(cycles(&q)),
              ULL(icount(&q)));
        CHECK(q.p->fired_cycles == want && q.p->fired_now == want,
              "guarded spin %d: fired at %llu, want %llu", on, ULL(q.p->fired_cycles), ULL(want));
        rig_free(&q);
    }

    /* ratio 2/3, one cycle per instruction: deadline first(T), conversions exact */
    const uint32_t one[] = { INSN(NOP, 0, 0), INSN(J, 0, -1) };
    for (uint64_t T = 1; T < 40; T++) {
        rig g = rig_new(2, 3, false, one, 2);
        g.p->stop = true;
        uam_clock_arm(uam_machine_clock(g.m), &g.p->t, T);
        uam_machine_run(g.m, 0);
        const uint64_t c = m_first(T, 2, 3);
        CHECK(g.p->fired_cycles == c && g.p->fired_now == m_tick(c, 2, 3),
              "2/3, T %llu: fired at %llu (now %llu), want %llu (%llu)", ULL(T),
              ULL(g.p->fired_cycles), ULL(g.p->fired_now), ULL(c), ULL(m_tick(c, 2, 3)));
        CHECK(m_tick(c, 2, 3) >= T && (c == 0 || m_tick(c - 1, 2, 3) < T), "the model's first");
        rig_free(&g);
    }
    /* the time limit, at ratio 1 and 2/3: before the first instruction that would end past
     * its last cycle at 1001 (a cost table: REDESIGN 22.17; test_limit_ends) */
    for (int r = 0; r < 2; r++) {
        const uint32_t mul = r ? 2 : 1, div = r ? 3 : 1;
        rig g = rig_new(mul, div, false, code, 2);
        uam_machine_set_max_time(g.m, 1001);
        uam_stop_reason why = uam_machine_run(g.m, 0);
        const uint64_t end = 1001 * mul / div;   /* count(1001) */
        uint64_t want = 0;   /* the boundaries: 4k (NOP, 3) and 4k + 3 (J, 1) */
        while (want + (want % 4 == 0 ? 3 : 1) <= end)
            want += want % 4 == 0 ? 3 : 1;
        CHECK(why == UAM_STOP_TIME_LIMIT && cycles(&g) == want && now(&g) == m_tick(want, mul, div),
              "time limit %u/%u: %s at %llu (now %llu), want %llu", mul, div,
              uam_stop_reason_str(why), ULL(cycles(&g)), ULL(now(&g)), ULL(want));
        rig_free(&g);
    }
    /* the instruction bound: exact, whatever the costs, in one run and in pieces */
    for (uint64_t n = 1; n < 30; n++) {
        rig g = rig_new(1, 1, false, code, 2);
        uam_stop_reason why = uam_machine_run(g.m, n);
        CHECK(why == UAM_STOP_INSN_LIMIT && icount(&g) == n, "-n %llu: %llu", ULL(n), ULL(icount(&g)));
        CHECK(cycles(&g) == (n / 2) * 4 + (n % 2) * 3, "-n %llu: %llu cycles", ULL(n), ULL(cycles(&g)));
        rig_free(&g);
    }
    rig g = rig_new(1, 1, false, code, 2);
    for (int i = 0; i < 100; i++)
        uam_machine_run(g.m, 7);
    CHECK(icount(&g) == 700 && cycles(&g) == 350 * 4, "pieces: %llu %llu", ULL(icount(&g)),
          ULL(cycles(&g)));
    rig_free(&g);
}

/* The instruction bound, anchored (run_loop.inc): where a block stops for it depends on what
 * the hart ran, not on where the run loop came round. The interpreter comes round after
 * every block, the JIT after a chain of them; both stop at the same instructions, so they
 * execute the same blocks, and every run ends at exactly its bound. With a timer firing
 * on the way (the loop comes round for it too), at ratio 1 and 1/12; at a cost of one the
 * stops are the instruction clock's. */
static void test_bound(void)
{
    const uint32_t code[] = { INSN(NOP, 0, 3), INSN(NOP, 0, 2), INSN(ADDI, 1, 1),
                              INSN(NOP, 0, 4), INSN(CYC, 1, 0), INSN(J, 0, -5) };
    static const uint32_t ratio[][2] = { { 1, 1 }, { 1, 12 } };
    const bool was = jit_on;
    unsigned differ = 0;
    for (size_t r = 0; r < UAM_ARRAY_LEN(ratio); r++) {
        for (int timer = 0; timer < 2; timer++) {
            for (uint64_t n = 1; n < 400; n += 1 + n / 8) {
                uam_exec_stats st[2];
                uint64_t cyc[2];
                for (int b = 0; b < 2; b++) {
                    jit_on = b;
                    rig g = rig_new(ratio[r][0], ratio[r][1], false, code, UAM_ARRAY_LEN(code));
                    if (timer) {
                        g.p->period = 97;
                        uam_clock_arm(g.p->clk, &g.p->t, 97);
                    }
                    const uam_stop_reason why = uam_machine_run(g.m, n);
                    CHECK(why == UAM_STOP_INSN_LIMIT && icount(&g) == n,
                          "%u/%u timer %d -n %llu: %s at %llu", ratio[r][0], ratio[r][1], timer,
                          ULL(n), uam_stop_reason_str(why), ULL(icount(&g)));
                    uam_hart_get_stats(g.h, &st[b]);
                    cyc[b] = cycles(&g);
                    rig_free(&g);
                }
                differ += st[0].blocks_executed != st[1].blocks_executed;
                CHECK(cyc[0] == cyc[1] && st[0].blocks_executed == st[1].blocks_executed,
                      "%u/%u timer %d -n %llu: %llu cycles, %llu blocks on the interpreter, "
                      "%llu and %llu on the JIT", ratio[r][0], ratio[r][1], timer, ULL(n),
                      ULL(cyc[0]), ULL(st[0].blocks_executed), ULL(cyc[1]),
                      ULL(st[1].blocks_executed));
                /* at a cost of one, cycles - icount stays put: the bound's deadline is the
                 * bound, and a run stops only at the ends of the loop's six-instruction block
                 * and at its bound, as on the instruction clock */
                for (int b = 0; !timer && b < 2; b++) {
                    jit_on = b;
                    rig g = rig_new(ratio[r][0], ratio[r][1], true, code, UAM_ARRAY_LEN(code));
                    CHECK(uam_machine_run(g.m, n) == UAM_STOP_INSN_LIMIT && icount(&g) == n,
                          "unit cost -n %llu", ULL(n));
                    uam_hart_get_stats(g.h, &st[b]);
                    CHECK(st[b].blocks_executed == (n + 5) / 6,
                          "%u/%u unit cost %s -n %llu: %llu blocks", ratio[r][0], ratio[r][1],
                          b ? "jit" : "interp", ULL(n), ULL(st[b].blocks_executed));
                    rig_free(&g);
                }
            }
        }
    }
    jit_on = was;
    printf("bound: the same stops on both backends (%u differ)\n", differ);
}

/* The cycles of the first n instructions of a loop of six whose pass p (from 1) costs
 * cost[i] + (i == dyn ? p : 0) for its instruction i (the model). */
static uint64_t loop_cycles(const unsigned cost[6], unsigned dyn, uint64_t n)
{
    uint64_t c = 0;
    for (uint64_t i = 0; i < n; i++)
        c += cost[i % 6] + (i % 6 == dyn ? i / 6 + 1 : 0);
    return c;
}

/* The instruction bound by whole blocks (run.c, bound_by_blocks): at costs above one, a
 * dynamic one among them, a run to n stops at the ends of blocks only and, the last time, at
 * n, so it runs as many blocks as the instruction clock does, the cycles those instructions
 * cost, on both backends and at both ratios; a hop counts at the size of the largest block
 * (a block of eight and one of three). A dynamic cost before the last instruction may stop
 * the last block sooner (the second loop): then the run goes on from there, as exact. A timer
 * fires at the cycles it fires at with no bound. */
static void test_bound_blocks(void)
{
    /* x1 counts the passes; CYC costs one more than x1 */
    const uint32_t loop[] = { INSN(NOP, 0, 3), INSN(NOP, 0, 2), INSN(ADDI, 1, 1),
                              INSN(NOP, 0, 4), INSN(CYC, 1, 0), INSN(J, 0, -5) };
    static const unsigned loop_cost[6] = { 3, 2, 1, 4, 1, 1 };
    const uint32_t early[] = { INSN(ADDI, 1, 1), INSN(CYC, 1, 0), INSN(NOP, 0, 3),
                               INSN(NOP, 0, 2), INSN(NOP, 0, 5), INSN(J, 0, -5) };
    static const unsigned early_cost[6] = { 1, 1, 3, 2, 5, 1 };
    /* eight NOPs (one block, the toy's longest), then ADDI, CYC, J back: 8 + 3 */
    const uint32_t two[] = { INSN(NOP, 0, 2), INSN(NOP, 0, 3), INSN(NOP, 0, 2), INSN(NOP, 0, 5),
                             INSN(NOP, 0, 2), INSN(NOP, 0, 2), INSN(NOP, 0, 7), INSN(NOP, 0, 2),
                             INSN(ADDI, 1, 1), INSN(CYC, 1, 0), INSN(J, 0, -10) };
    static const uint32_t ratio[][2] = { { 1, 1 }, { 1, 12 } };
    const bool was = jit_on;
    for (size_t r = 0; r < UAM_ARRAY_LEN(ratio); r++) {
        for (uint64_t n = 1; n < 500; n += 1 + n / 7) {
            for (int b = 0; b < 2; b++) {
                jit_on = b;
                uam_exec_stats st;
                rig g = rig_new(ratio[r][0], ratio[r][1], false, loop, UAM_ARRAY_LEN(loop));
                uam_stop_reason why = uam_machine_run(g.m, n);
                uam_hart_get_stats(g.h, &st);
                CHECK(why == UAM_STOP_INSN_LIMIT && icount(&g) == n
                      && cycles(&g) == loop_cycles(loop_cost, 4, n)
                      && st.blocks_executed == (n + 5) / 6,
                      "%u/%u loop -n %llu: %s at %llu, %llu cycles (%llu), %llu blocks",
                      ratio[r][0], ratio[r][1], ULL(n), uam_stop_reason_str(why), ULL(icount(&g)),
                      ULL(cycles(&g)), ULL(loop_cycles(loop_cost, 4, n)),
                      ULL(st.blocks_executed));
                rig_free(&g);

                g = rig_new(ratio[r][0], ratio[r][1], false, early, UAM_ARRAY_LEN(early));
                why = uam_machine_run(g.m, n);
                CHECK(why == UAM_STOP_INSN_LIMIT && icount(&g) == n
                      && cycles(&g) == loop_cycles(early_cost, 1, n),
                      "%u/%u early -n %llu: %s at %llu, %llu cycles (%llu)", ratio[r][0],
                      ratio[r][1], ULL(n), uam_stop_reason_str(why), ULL(icount(&g)),
                      ULL(cycles(&g)), ULL(loop_cycles(early_cost, 1, n)));
                rig_free(&g);

                g = rig_new(ratio[r][0], ratio[r][1], false, two, UAM_ARRAY_LEN(two));
                why = uam_machine_run(g.m, n);
                uam_hart_get_stats(g.h, &st);
                uint64_t c = 0;
                for (uint64_t i = 0; i < n; i++)
                    c += i % 11 < 8 ? ((const unsigned[]){ 2, 3, 2, 5, 2, 2, 7, 2 })[i % 11]
                       : i % 11 == 9 ? 1 + i / 11 + 1 : 1;
                CHECK(why == UAM_STOP_INSN_LIMIT && icount(&g) == n && cycles(&g) == c
                      && st.blocks_executed == n / 11 * 2 + (n % 11 > 8 ? 2 : n % 11 > 0),
                      "%u/%u two blocks -n %llu: %s at %llu, %llu cycles (%llu), %llu blocks",
                      ratio[r][0], ratio[r][1], ULL(n), uam_stop_reason_str(why),
                      ULL(icount(&g)), ULL(cycles(&g)), ULL(c), ULL(st.blocks_executed));
                rig_free(&g);
            }
        }
        /* with a timer: it fires where it fires in a run with no bound, as many times as
         * that run's firings come before the bound's cycles (the loop fires what is due
         * after it checks the bound) */
        for (int b = 0; b < 2; b++) {
            jit_on = b;
            uint64_t ref[256];
            unsigned n_ref;
            {
                rig g = rig_new(ratio[r][0], ratio[r][1], false, loop, UAM_ARRAY_LEN(loop));
                g.p->period = 97;
                uam_clock_arm(g.p->clk, &g.p->t, 97);
                n_fire_log = 0;
                uam_machine_run(g.m, 600);
                n_ref = n_fire_log;
                memcpy(ref, fire_log, sizeof(ref));
                rig_free(&g);
            }
            CHECK(n_ref > 4 && n_ref < UAM_ARRAY_LEN(fire_log), "%u firings", n_ref);
            for (uint64_t n = 1; n < 500; n += 1 + n / 9) {
                rig g = rig_new(ratio[r][0], ratio[r][1], false, loop, UAM_ARRAY_LEN(loop));
                g.p->period = 97;
                uam_clock_arm(g.p->clk, &g.p->t, 97);
                n_fire_log = 0;
                const uam_stop_reason why = uam_machine_run(g.m, n);
                unsigned want = 0;
                while (want < n_ref && ref[want] < cycles(&g))
                    want++;
                CHECK(why == UAM_STOP_INSN_LIMIT && icount(&g) == n
                      && cycles(&g) == loop_cycles(loop_cost, 4, n) && n_fire_log == want
                      && !memcmp(fire_log, ref, want * sizeof(*ref)),
                      "%u/%u timer -n %llu: %s at %llu, %llu cycles, %u firings (%u)",
                      ratio[r][0], ratio[r][1], ULL(n), uam_stop_reason_str(why),
                      ULL(icount(&g)), ULL(cycles(&g)), n_fire_log, want);
                rig_free(&g);
            }
        }
        /* in pieces: every piece ends at its bound */
        for (int b = 0; b < 2; b++) {
            jit_on = b;
            rig g = rig_new(ratio[r][0], ratio[r][1], false, two, UAM_ARRAY_LEN(two));
            bool exact = true;
            for (uint64_t i = 1; i <= 60 && exact; i++)
                exact = uam_machine_run(g.m, i) == UAM_STOP_INSN_LIMIT
                        && icount(&g) == i * (i + 1) / 2;
            CHECK(exact, "%u/%u pieces: at %llu", ratio[r][0], ratio[r][1], ULL(icount(&g)));
            rig_free(&g);
        }
    }
    jit_on = was;
}

/* The chain's budget under the bound by whole blocks refilled in native code (jit.c,
 * jit_br_refill): long runs of a loop of a block of eight and one of three, and of a
 * block of eight once and then a loop of two by a computed jump, end at their bound with the cycles they
 * cost and as many blocks as the instruction clock runs, on both backends and at both
 * ratios, and on the JIT the second comes back to the run loop a few times only (the last
 * blocks before the bound, one at a time, and once per CHAIN_MAX hops as on the instruction
 * clock) where with a budget given per pass of the run loop it came back each time that ran
 * out (a hop counted at eight, a pass of two). A store in such a chain that arms a timer,
 * in any pass up to past the one whose exit finds the first budget spent: the timer fires
 * (if before the bound) at the cycles it fires at on the interpreter. */
static void test_bound_refill(void)
{
    const uint32_t two[] = { INSN(NOP, 0, 2), INSN(NOP, 0, 3), INSN(NOP, 0, 2), INSN(NOP, 0, 5),
                             INSN(NOP, 0, 2), INSN(NOP, 0, 2), INSN(NOP, 0, 7), INSN(NOP, 0, 2),
                             INSN(ADDI, 1, 1), INSN(CYC, 1, 0), INSN(J, 0, -10) };
    /* x2 = 32 and seven NOPs, then the loop of two at 32 by a computed jump */
    const uint32_t once[] = { INSN(ADDI, 2, 32), INSN(NOP, 0, 3), INSN(NOP, 0, 2), INSN(NOP, 0, 5),
                              INSN(NOP, 0, 2), INSN(NOP, 0, 2), INSN(NOP, 0, 7), INSN(NOP, 0, 2),
                              INSN(ADDI, 1, 1), INSN(JR, 2, 0) };
    const uint32_t arm[] = { INSN(NOP, 0, 2), INSN(NOP, 0, 3), INSN(NOP, 0, 2), INSN(NOP, 0, 5),
                             INSN(NOP, 0, 2), INSN(NOP, 0, 2), INSN(NOP, 0, 7), INSN(NOP, 0, 2),
                             INSN(ADDI, 1, 1), INSN(ST, 1, 0), INSN(J, 0, -10) };
    static const uint64_t ns[] = { 97, 1000, 4321, 20000, 65537 };
    static const uint32_t ratio[][2] = { { 1, 1 }, { 1, 12 } };
    const bool was = jit_on;
    for (size_t r = 0; r < UAM_ARRAY_LEN(ratio); r++)
        for (size_t i = 0; i < UAM_ARRAY_LEN(ns); i++)
            for (int b = 0; b < 2; b++) {
                const uint64_t n = ns[i];
                jit_on = b;
                rig g = rig_new(ratio[r][0], ratio[r][1], false, two, UAM_ARRAY_LEN(two));
                const uam_stop_reason why = uam_machine_run(g.m, n);
                uam_exec_stats st;
                uam_hart_get_stats(g.h, &st);
                uint64_t c = 0;
                for (uint64_t k = 0; k < n; k++)
                    c += k % 11 < 8 ? ((const unsigned[]){ 2, 3, 2, 5, 2, 2, 7, 2 })[k % 11]
                       : k % 11 == 9 ? 1 + k / 11 + 1 : 1;
                CHECK(why == UAM_STOP_INSN_LIMIT && icount(&g) == n && cycles(&g) == c
                      && st.blocks_executed == n / 11 * 2 + (n % 11 > 8 ? 2 : n % 11 > 0),
                      "%u/%u refill -n %llu (%s): %s at %llu, %llu cycles (%llu), %llu blocks",
                      ratio[r][0], ratio[r][1], ULL(n), b ? "jit" : "interp",
                      uam_stop_reason_str(why), ULL(icount(&g)), ULL(cycles(&g)), ULL(c),
                      ULL(st.blocks_executed));
                rig_free(&g);

                g = rig_new(ratio[r][0], ratio[r][1], false, once, UAM_ARRAY_LEN(once));
                const uam_stop_reason w2 = uam_machine_run(g.m, n);
                uam_hart_get_stats(g.h, &st);
                const uint64_t rounds = st.blocks_executed - st.blocks_chained;
                c = 24 + (n - 8);
                CHECK(w2 == UAM_STOP_INSN_LIMIT && icount(&g) == n && cycles(&g) == c
                      && st.blocks_executed == 1 + (n - 8 + 1) / 2 && (!b || rounds <= 8 + st.blocks_executed / 4096),
                      "%u/%u refill once -n %llu (%s): %s at %llu, %llu cycles (%llu), %llu "
                      "blocks, %llu from the run loop", ratio[r][0], ratio[r][1], ULL(n),
                      b ? "jit" : "interp", uam_stop_reason_str(w2), ULL(icount(&g)),
                      ULL(cycles(&g)), ULL(c), ULL(st.blocks_executed), ULL(rounds));
                rig_free(&g);
            }
    for (size_t r = 0; r < UAM_ARRAY_LEN(ratio); r++)
        for (unsigned w = 0; w < 480; w += w < 400 ? 37 : 1)
        for (uint64_t d = 1; d < 3000; d += w ? 2 + d : 1 + d / 3) {
            uint64_t fired[2], at[2];
            for (int b = 0; b < 2; b++) {
                jit_on = b;
                rig g = rig_new(ratio[r][0], ratio[r][1], false, arm, UAM_ARRAY_LEN(arm));
                g.p->arm_on_write = d;
                g.p->arm_write = w;
                uam_machine_run(g.m, 5000);
                fired[b] = g.p->fires ? g.p->fired_cycles : 0;
                at[b] = cycles(&g);
                rig_free(&g);
            }
            CHECK((fired[0] || w) && fired[0] == fired[1] && at[0] == at[1],
                  "%u/%u armed %llu on at write %u: fired at %llu and %llu, ended at %llu and %llu",
                  ratio[r][0], ratio[r][1], ULL(d), w, ULL(fired[0]), ULL(fired[1]), ULL(at[0]),
                  ULL(at[1]));
        }
    jit_on = was;
}

/* A taken branch's cycles, a guarded constant COST right before its guarded EXIT, which the
 * JIT adds on that EXIT's way out (jit_cost_folds): in a loop of such branches a timer due
 * at every tick in turn fires at the same cycle on both backends, and the bound at every
 * count stops it with the cycles the branches cost, at ratio 1 and 1/12; run whole,
 * chained, it costs what it costs. */
static void test_fold(void)
{
    const uint32_t code[] = { INSN(ADDI, 2, 40), INSN(NOP, 0, 3), INSN(DBNZ, 2, -1),
                              INSN(ADDI, 3, 1), INSN(DBNZ, 3, -1), INSN(HALT, 0, 0) };
    /* the ADDI, 40 NOPs of 3, 39 DBNZ taken (3) and the last (1), ADDI, DBNZ not taken, HALT: 242 */
    const uint64_t whole = 1 + 40 * 3 + 39 * 3 + 1 + 1 + 1 + 1;
    static const uint32_t ratio[][2] = { { 1, 1 }, { 1, 12 } };
    const bool was = jit_on;
    for (size_t r = 0; r < UAM_ARRAY_LEN(ratio); r++) {
        for (int b = 0; b < 2; b++) {
            jit_on = b;
            rig g = rig_new(ratio[r][0], ratio[r][1], false, code, UAM_ARRAY_LEN(code));
            CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT && cycles(&g) == whole
                  && icount(&g) == 1 + 80 + 3, "%u/%u fold whole (%s): %llu cycles (%llu), %llu",
                  ratio[r][0], ratio[r][1], b ? "jit" : "interp", ULL(cycles(&g)), ULL(whole),
                  ULL(icount(&g)));
            rig_free(&g);
        }
        const uint64_t ticks = m_tick(whole - 8, ratio[r][0], ratio[r][1]);   /* all before HALT */
        for (uint64_t t = 1; t <= ticks; t++) {
            uint64_t f[2], end[2];
            for (int b = 0; b < 2; b++) {
                jit_on = b;
                rig g = rig_new(ratio[r][0], ratio[r][1], false, code, UAM_ARRAY_LEN(code));
                uam_clock_arm(g.p->clk, &g.p->t, t);
                const uam_stop_reason why = uam_machine_run(g.m, 0);
                f[b] = g.p->fires == 1 ? g.p->fired_cycles : 0;
                end[b] = why == UAM_STOP_HALT ? cycles(&g) : 0;
                rig_free(&g);
            }
            CHECK(f[0] == f[1] && f[0] >= m_first(t, ratio[r][0], ratio[r][1])
                  && end[0] == whole && end[1] == whole,
                  "%u/%u fold timer at %llu: fired at %llu and %llu, ended at %llu and %llu",
                  ratio[r][0], ratio[r][1], ULL(t), ULL(f[0]), ULL(f[1]), ULL(end[0]), ULL(end[1]));
        }
        for (uint64_t k = 1; k < 84; k++) {
            uint64_t c[2];
            for (int b = 0; b < 2; b++) {
                jit_on = b;
                rig g = rig_new(ratio[r][0], ratio[r][1], false, code, UAM_ARRAY_LEN(code));
                const uam_stop_reason why = uam_machine_run(g.m, k);
                CHECK(why == UAM_STOP_INSN_LIMIT && icount(&g) == k, "fold -n %llu: %s at %llu",
                      ULL(k), uam_stop_reason_str(why), ULL(icount(&g)));
                c[b] = cycles(&g);
                rig_free(&g);
            }
            /* k instructions: the ADDI, then NOP 3 and DBNZ (3 taken, 1 the last) */
            uint64_t want = 1;
            for (uint64_t q = 1; q < k; q++)
                want += q <= 80 ? (q % 2 ? 3 : q < 80 ? 3 : 1) : 1;
            CHECK(c[0] == c[1] && c[0] == want, "%u/%u fold -n %llu: %llu and %llu cycles (%llu)",
                  ratio[r][0], ratio[r][1], ULL(k), ULL(c[0]), ULL(c[1]), ULL(want));
        }
    }
    jit_on = was;
}

/* ---- idle and stall --------------------------------------------------------------------- */

static void test_idle_stall(void)
{
    const uint32_t code[] = { INSN(WAIT, 0, 0), INSN(HALT, 0, 0) };
    for (int r = 0; r < 2; r++) {
        const uint32_t mul = r ? 2 : 1, div = r ? 3 : 1;
        rig g = rig_new(mul, div, false, code, 2);
        uam_clock_arm(uam_machine_clock(g.m), &g.p->t, 500);
        CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT, "halts");
        const uint64_t c = m_first(500, mul, div);
        CHECK(g.p->fired_cycles == c && g.p->fired_now == m_tick(c, mul, div),
              "%u/%u: woken at %llu (now %llu)", mul, div, ULL(g.p->fired_cycles),
              ULL(g.p->fired_now));
        CHECK(cycles(&g) == c + 1 && now(&g) == m_tick(c + 1, mul, div) && icount(&g) == 2,
              "%u/%u: halted at %llu (now %llu)", mul, div, ULL(cycles(&g)), ULL(now(&g)));
        CHECK(uam_hart_idle_cycles(g.h) == c - 1, "%u/%u: idle %llu", mul, div,
              ULL(uam_hart_idle_cycles(g.h)));
        rig_free(&g);
    }
    /* stalls: the hart's, at ratio 1 and 2/3 and on unit cost; a tool's read is free */
    const uint32_t ld[] = { INSN(LD, 1, 0), INSN(LD, 2, 0), INSN(HALT, 0, 0) };
    for (int r = 0; r < 3; r++) {
        const uint32_t mul = r == 1 ? 2 : 1, div = r == 1 ? 3 : 1;
        rig g = rig_new(mul, div, r == 2, ld, 3);
        g.p->stall = 10;
        uint64_t v;
        uam_space_read(uam_machine_space(g.m), DEV_BASE, 4, UAM_ACC_LE, &v);
        CHECK(cycles(&g) == 0, "a tool's access does not stall the hart");
        CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT, "halts");
        CHECK(cycles(&g) == 23 && icount(&g) == 3, "%u/%u: stalled to %llu", mul, div,
              ULL(cycles(&g)));
        CHECK(g.p->read_at[1] == m_tick(1, mul, div) && g.p->read_at[2] == m_tick(12, mul, div),
              "%u/%u: the reads' times %llu %llu", mul, div, ULL(g.p->read_at[1]),
              ULL(g.p->read_at[2]));
        rig_free(&g);
    }
    /* the hart's clock's ratio changed by its own store: the timeline follows it at once */
    const uint32_t rt[] = { INSN(NOP, 0, 0), INSN(ST, 0, 0), INSN(LD, 1, 0), INSN(LD, 1, 0),
                            INSN(ST, 0, 0), INSN(LD, 1, 0), INSN(HALT, 0, 0) };
    rig q = rig_new(1, 1, false, rt, UAM_ARRAY_LEN(rt));
    q.p->retime = q.cc;
    CHECK(uam_machine_run(q.m, 0) == UAM_STOP_HALT, "halts");
    /* the store at cycle 2: epoch (2, 2) at 1/2; the loads at cycles 3 and 4; the store at
     * cycle 5 (tick 8): epoch (8, 5) at 1/1; the load at cycle 6 */
    CHECK(q.p->read_at[0] == 4 && q.p->read_at[1] == 6 && q.p->read_at[2] == 9,
          "ratio changed: reads at %llu %llu %llu", ULL(q.p->read_at[0]),
          ULL(q.p->read_at[1]), ULL(q.p->read_at[2]));
    CHECK(cycles(&q) == 7 && now(&q) == 10, "ratio changed: %llu cycles, now %llu",
          ULL(cycles(&q)), ULL(now(&q)));
    rig_free(&q);

    /* a stall in the last instruction of a run, at 2/3: the timeline stands after it */
    q = rig_new(2, 3, false, ld, 3);
    q.p->stall = 10;
    CHECK(uam_machine_run(q.m, 1) == UAM_STOP_INSN_LIMIT, "one instruction");
    CHECK(cycles(&q) == 11 && now(&q) == m_tick(11, 2, 3), "after a stall: %llu, now %llu",
          ULL(cycles(&q)), ULL(now(&q)));
    rig_free(&q);

    /* on the instruction clock a stall changes nothing */
    rig g = rig_new(0, 0, false, ld, 3);
    g.p->stall = 10;
    CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT && now(&g) == 3, "no stall: %llu", ULL(now(&g)));
    rig_free(&g);
}

/* ---- reading the time from within an instruction ------------------------------------------ */

/* Native code does not bring the timeline up to the hart's cycles as it runs (sched.h, the
 * shadow at a ratio other than 1): every reader a device access can reach does, so that a
 * load in the middle of a block reads the time of its cycle. The root's now, a plain node's
 * count, uam_device_now on the machine's clock and on a node joined, at a whole divider
 * (1/12), another ratio (2/3) and ratio 1, after costs added in the same block. */
static void test_readers(void)
{
    const uint32_t code[] = { INSN(NOP, 0, 3), INSN(LD, 1, 0), INSN(NOP, 0, 5), INSN(LD, 2, 0),
                              INSN(LD, 3, 0), INSN(HALT, 0, 0) };
    const uint64_t at[3] = { 4, 10, 11 };   /* the loads' cycles: their costs charged */
    static const uint32_t ratio[][2] = { { 1, 12 }, { 2, 3 }, { 1, 1 } };
    for (size_t r = 0; r < UAM_ARRAY_LEN(ratio); r++) {
        const uint32_t mul = ratio[r][0], div = ratio[r][1];
        for (int join = 0; join < 2; join++) {
            rig g = rig_node(mul, div, false, code, UAM_ARRAY_LEN(code), 3, join);
            CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT, "halts");
            CHECK(g.p->reads == 3, "three reads: %llu", ULL(g.p->reads));
            for (unsigned k = 0; k < 3; k++) {
                const uint64_t T = m_tick(at[k], mul, div);
                CHECK(g.p->root_at[k] == T && g.p->node_at[k] == T / 3
                      && g.p->read_at[k] == (join ? T / 3 : T),
                      "%u/%u%s: load %u at cycle %llu: root %llu, node %llu, device %llu; want "
                      "%llu, %llu", mul, div, join ? " (joined)" : "", k, ULL(at[k]),
                      ULL(g.p->root_at[k]), ULL(g.p->node_at[k]), ULL(g.p->read_at[k]), ULL(T),
                      ULL(T / 3));
            }
            CHECK(cycles(&g) == 12 && now(&g) == m_tick(12, mul, div), "%u/%u: %llu cycles, now %llu",
                  mul, div, ULL(cycles(&g)), ULL(now(&g)));
            uam_exec_stats st;
            uam_hart_get_stats(g.h, &st);
            CHECK(!jit_on || (st.blocks_native == 1 && !st.blocks_interp),
                  "%u/%u: one block, native on the JIT (%llu)", mul, div, ULL(st.blocks_native));
            rig_free(&g);
        }
    }
}

/* ---- snapshots ---------------------------------------------------------------------------- */

typedef struct ending {
    uint64_t cycles, icount, now, fires, x2, idle;
} ending;

static ending end_of(const rig *g)
{
    return (ending){ cycles(g), icount(g), now(g), g->p->fires,
                     uam_cpu_reg_read(uam_machine_cpu(g->m, 0), 8, 32),
                     uam_hart_idle_cycles(g->h) };
}

static bool same(ending a, ending b)
{
    return a.cycles == b.cycles && a.icount == b.icount && a.now == b.now && a.fires == b.fires
        && a.x2 == b.x2;
}

/* A loop with costs, a load, a computed cost and a wait, woken by a periodic timer on the
 * cycle clock (or the root). */
static const uint32_t snap_code[] = {
    INSN(NOP, 0, 3), INSN(ADDI, 2, 1), INSN(CYC, 2, 0), INSN(LD, 3, 0), INSN(BIG, 0, 0),
    INSN(WAIT, 0, 0), INSN(J, 0, -6),
};

static rig snap_rig(uint32_t mul, uint32_t div, bool on_cycles)
{
    rig g = rig_new(mul, div, false, snap_code, UAM_ARRAY_LEN(snap_code));
    g.p->clk = on_cycles ? g.cc : uam_machine_clock(g.m);
    g.p->period = 37;
    g.p->stall = 2;
    uam_clock_arm(g.p->clk, &g.p->t, 37);
    return g;
}

typedef struct hook_state {
    uam_machine  *m;
    unsigned      at, n, back;   /* take at arrival `at`; restore at arrival `back` (0: never) */
    uam_snapshot *s;
    uint64_t      icount;
} hook_state;

static hook_state hook_snap;

static uam_hook_action snap_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    hook_state *h = ctx;
    (void)pc;
    if (++h->n == h->at) {
        CHECK(uam_snapshot_take(h->m, &h->s) == UAM_OK, "taken from a hook");
        h->icount = cpu->icount;
    } else if (h->n == h->back) {
        CHECK(uam_snapshot_restore(h->m, h->s) == UAM_OK, "restored from a hook");
    }
    return UAM_HOOK_CONTINUE;
}

static void test_snapshots(void)
{
    for (int r = 0; r < 4; r++) {
        const uint32_t mul = r & 1 ? 2 : 1, div = r & 1 ? 3 : 1;
        const bool on_cycles = r & 2;
        rig whole = snap_rig(mul, div, on_cycles);
        woken = false;
        uam_machine_run(whole.m, 3000);
        const ending w = end_of(&whole);
        rig_free(&whole);

        for (uint64_t cut = 1; cut < 3000; cut += 211) {
            rig g = snap_rig(mul, div, on_cycles);
            woken = false;
            uam_machine_run(g.m, cut);
            uam_snapshot *s = NULL;
            CHECK(uam_snapshot_take(g.m, &s) == UAM_OK, "taken at %llu", ULL(cut));
            uam_machine_run(g.m, 3000 - cut);
            const ending a = end_of(&g);
            CHECK(same(a, w), "%u/%u%s cut %llu: the run in two (%llu %llu %llu %llu) is the "
                  "whole (%llu %llu %llu %llu)", mul, div, on_cycles ? " (timer on cycles)" : "",
                  ULL(cut), ULL(a.cycles), ULL(a.icount), ULL(a.now), ULL(a.fires), ULL(w.cycles),
                  ULL(w.icount), ULL(w.now), ULL(w.fires));
            CHECK(uam_snapshot_restore(g.m, s) == UAM_OK, "restored");
            uam_machine_run(g.m, 3000 - cut);
            const ending b = end_of(&g);
            CHECK(same(b, w), "%u/%u%s cut %llu: restored and run (%llu %llu %llu %llu)", mul,
                  div, on_cycles ? " (timer on cycles)" : "", ULL(cut), ULL(b.cycles),
                  ULL(b.icount), ULL(b.now), ULL(b.fires));
            uam_snapshot_free(s);
            rig_free(&g);
        }
    }
    /* taken from a pc hook while the hart runs (the timeline following its cycles), and
     * restored after the run, on both ratios */
    for (int r = 0; r < 2; r++) {
        const uint32_t mul = r ? 2 : 1, div = r ? 3 : 1;
        rig whole = snap_rig(mul, div, true);
        woken = false;
        uam_machine_run(whole.m, 3000);
        const ending w = end_of(&whole);
        rig_free(&whole);
        rig g = snap_rig(mul, div, true);
        hook_snap = (hook_state){ .m = g.m, .at = 40 };
        CHECK(uam_hart_add_pc_hook(g.h, 12, snap_hook, &hook_snap) == UAM_OK, "hook");
        woken = false;
        uam_machine_run(g.m, 3000);
        CHECK(same(end_of(&g), w), "%u/%u: a hook changes nothing", mul, div);
        CHECK(hook_snap.s && uam_snapshot_restore(g.m, hook_snap.s) == UAM_OK, "restored");
        uam_machine_run(g.m, 3000 - hook_snap.icount);
        const ending b = end_of(&g);
        CHECK(same(b, w), "%u/%u: from a hook's snapshot (%llu %llu %llu %llu) to the whole "
              "(%llu %llu %llu %llu)", mul, div, ULL(b.cycles), ULL(b.icount), ULL(b.now),
              ULL(b.fires), ULL(w.cycles), ULL(w.icount), ULL(w.now), ULL(w.fires));
        uam_snapshot_free(hook_snap.s);
        rig_free(&g);

        /* restored from a hook while the hart runs: the run goes on from there to the end */
        g = snap_rig(mul, div, true);
        hook_snap = (hook_state){ .m = g.m, .at = 40, .back = 70 };
        CHECK(uam_hart_add_pc_hook(g.h, 12, snap_hook, &hook_snap) == UAM_OK, "hook");
        woken = false;
        uam_machine_run(g.m, 3000);
        const ending c = end_of(&g);
        CHECK(same(c, w), "%u/%u: restored from a hook (%llu %llu %llu %llu) to the whole "
              "(%llu %llu %llu %llu)", mul, div, ULL(c.cycles), ULL(c.icount), ULL(c.now),
              ULL(c.fires), ULL(w.cycles), ULL(w.icount), ULL(w.now), ULL(w.fires));
        uam_snapshot_free(hook_snap.s);
        rig_free(&g);
    }

    /* across a default machine and a cycle machine: refused both ways */
    rig a = snap_rig(1, 1, false), d = rig_new(0, 0, false, snap_code, UAM_ARRAY_LEN(snap_code));
    uam_snapshot *sa = NULL, *sd = NULL;
    uam_machine_run(a.m, 100);
    uam_machine_run(d.m, 100);
    CHECK(uam_snapshot_take(a.m, &sa) == UAM_OK && uam_snapshot_take(d.m, &sd) == UAM_OK, "taken");
    fflush(stderr);
    const int saved = dup(2);
    FILE *null = fopen("/dev/null", "w");
    dup2(fileno(null), 2);
    const uam_status x = uam_snapshot_restore(d.m, sa), y = uam_snapshot_restore(a.m, sd);
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    fclose(null);
    CHECK(x != UAM_OK, "a cycle machine's snapshot on a default machine: refused");
    CHECK(y != UAM_OK, "a default machine's snapshot on a cycle machine: refused");
    uam_snapshot_free(sa);
    uam_snapshot_free(sd);
    rig_free(&a);
    rig_free(&d);
}

/* ---- several harts ------------------------------------------------------------------------ */

typedef struct rig2 {
    uam_machine *m;
    uam_hart    *h[2];
    probedev    *p;
} rig2;

/* Two toys, hart i on a cycle clock at root * mul[i] / div[i], costs as lifted, hart 0 from
 * 0 and hart 1 from `entry1`, in rounds of `quantum` ticks; the probe at DEV_BASE, its timer
 * on the root; sealed. */
static rig2 rig2_new(const uint32_t mul[2], const uint32_t div[2], const uint32_t *code,
                     size_t n, uint64_t entry1, uint32_t quantum)
{
    rig2 g = { 0 };
    woken = false;
    n_read_log = 0;
    g.m = tm_new(&toy);
    CHECK(g.m && uam_machine_add_hart(g.m, "hart1", &toy), "the machine");
    uam_space *sp = uam_machine_space(g.m);
    CHECK(uam_space_map_ram(sp, "ram", 0, 0x4000) == UAM_OK, "ram");
    g.p = uam_device_new(g.m, "probe", sizeof(probedev), &probe_ops);
    g.p->m = g.m;
    g.p->clk = uam_machine_clock(g.m);
    uam_timer_init(&g.p->t, probe_fire, g.p);
    CHECK(uam_space_map_device(sp, &g.p->dev, DEV_BASE, 0x100, NULL) == UAM_OK, "probe");
    for (unsigned i = 0; i < 2; i++) {
        g.h[i] = uam_machine_hart(g.m, i);
        char name[16];
        snprintf(name, sizeof(name), "hart%u.cycles", i);
        uam_clock *c = uam_cycle_clock(g.m, name, uam_machine_clock(g.m), mul[i], div[i]);
        CHECK(c && uam_hart_set_clock(g.h[i], c) == UAM_OK, "hart %u on a cycle clock", i);
    }
    uam_hart_set_reset_pc(g.h[1], entry1);
    uam_machine_set_quantum(g.m, quantum);
    if (!tm_seal_at(g.m, 0)) {
        fprintf(stderr, "FAIL: sealing the test's machine of two harts\n");
        exit(1);
    }
    for (size_t i = 0; i < n; i++)
        uam_space_write(sp, 4 * i, 4, UAM_ACC_LE, code[i]);
    if (jit_on)
        CHECK(uam_machine_set_jit(g.m, true), "the JIT");
    return g;
}

static uint64_t cyc2(const rig2 *g, unsigned i) { return uam_hart_cycles(g->h[i]); }

static void rig2_free(rig2 *g)
{
    for (unsigned i = 0; i < 2; i++) {
        uam_exec_stats st;
        uam_hart_get_stats(g->h[i], &st);
        n_native += st.blocks_native;
    }
    tm_free(g->m);
    g->m = NULL;
}

typedef struct ending2 {
    uint64_t c[2], ic[2], now, fires, reads, x2[2];
} ending2;

static ending2 end2_of(const rig2 *g)
{
    ending2 e = { .now = uam_clock_now(uam_machine_clock(g->m)), .fires = g->p->fires,
                  .reads = g->p->reads };
    for (unsigned i = 0; i < 2; i++) {
        e.c[i] = cyc2(g, i);
        e.ic[i] = uam_hart_icount(g->h[i]);
        e.x2[i] = uam_cpu_reg_read(uam_machine_cpu(g->m, i), 8, 32);
    }
    return e;
}

static bool same2(ending2 a, ending2 b)
{
    return !memcmp(&a, &b, sizeof(a));
}

#define E2(e) ULL((e).c[0]), ULL((e).c[1]), ULL((e).ic[0]), ULL((e).ic[1]), ULL((e).now), \
              ULL((e).fires), ULL((e).reads)
#define E2F "cycles %llu %llu, icount %llu %llu, now %llu, fires %llu, reads %llu"

static void test_rounds(void)
{
    static const uint32_t quanta[] = { 7, 97, 4096 };
    /* A timer is a barrier: neither hart passes it, it fires once both have reached it, each
     * at its own clock's first cycle there (hart 1 at half the rate, then 2/3), whatever the
     * round. */
    const uint32_t spin[] = { INSN(NOP, 0, 0), INSN(J, 0, -1) };
    static const uint32_t rates[][2] = { { 1, 2 }, { 2, 3 } };
    /* (a round's end at 1000 and the timer at 1001, past it: at 2/3 hart 1 stands at tick
     * 1001 when the round ends, hart 0 at 1000; the timer waits for hart 0) */
    static const uint32_t bq[] = { 7, 97, 1000, 4096 };
    for (size_t r = 0; r < UAM_ARRAY_LEN(rates); r++)
    for (uint64_t T = 1000; T <= 1001; T++) {
        const uint32_t mul[2] = { 1, rates[r][0] }, div[2] = { 1, rates[r][1] };
        for (size_t q = 0; q < UAM_ARRAY_LEN(bq); q++) {
            rig2 g = rig2_new(mul, div, spin, 2, 0, bq[q]);
            g.p->stop = true;
            uam_clock_arm(g.p->clk, &g.p->t, T);
            uam_machine_run(g.m, 0);
            /* (now: the later of the harts' ticks, hart 1's first cycle past T at 2/3) */
            const uint64_t c1 = m_first(T, mul[1], div[1]), t1 = m_tick(c1, mul[1], div[1]);
            CHECK(g.p->fires == 1 && g.p->fired_cycles == T && g.p->fired_c1 == c1
                  && g.p->fired_now == (t1 > T ? t1 : T),
                  "%u/%u, quantum %u: the timer at %llu fired with the harts at %llu and %llu "
                  "(want %llu, %llu), now %llu", mul[1], div[1], bq[q], ULL(T),
                  ULL(g.p->fired_cycles), ULL(g.p->fired_c1), ULL(T), ULL(c1),
                  ULL(g.p->fired_now));
            rig2_free(&g);
        }
    }

    /* A hart that waits catches up to the barrier (counted idle), and is woken there. The
     * time limit is no barrier (REDESIGN 19.9): it pauses the running hart inside its turn,
     * hart 0 at 2000, and hart 1 (half the rate, after it in the round) stands where its
     * last turn ended: the end of the round before the one 2000 falls in (1995 at quantum
     * 7, 1940 at 97: its first cycles there, 998 and 970), or at quantum 4096 the timer at
     * 1000 that woke it (500). The machine's time is the timeline, 2000. */
    const uint32_t wait[] = { INSN(NOP, 0, 0), INSN(J, 0, -1), INSN(WAIT, 0, 0),
                              INSN(NOP, 0, 0), INSN(J, 0, -1) };
    const uint32_t half[2] = { 1, 1 }, halfd[2] = { 1, 2 };
    for (size_t q = 0; q < UAM_ARRAY_LEN(quanta); q++) {
        rig2 g = rig2_new(half, halfd, wait, 5, 8, quanta[q]);
        uam_clock_arm(g.p->clk, &g.p->t, 1000);
        uam_machine_set_max_time(g.m, 2000);
        CHECK(uam_machine_run(g.m, 0) == UAM_STOP_TIME_LIMIT, "quantum %u: the time limit",
              quanta[q]);
        CHECK(g.p->fired_cycles == 1000 && g.p->fired_c1 == 500,
              "quantum %u: woken at %llu, %llu", quanta[q], ULL(g.p->fired_cycles),
              ULL(g.p->fired_c1));
        CHECK(uam_hart_idle_cycles(g.h[1]) == 499 && uam_hart_idle_cycles(g.h[0]) == 0,
              "quantum %u: idle %llu %llu", quanta[q], ULL(uam_hart_idle_cycles(g.h[0])),
              ULL(uam_hart_idle_cycles(g.h[1])));
        const uint64_t from = 2000 / quanta[q] * quanta[q];   /* the paused round's start */
        const uint64_t c1 = from > 1000 ? m_first(from, 1, 2) : 500;
        CHECK(cyc2(&g, 0) == 2000 && cyc2(&g, 1) == c1 && now(&(rig){ .m = g.m }) == 2000,
              "quantum %u: stopped at %llu, %llu (want 2000, %llu)", quanta[q], ULL(cyc2(&g, 0)),
              ULL(cyc2(&g, 1)), ULL(c1));
        rig2_free(&g);
    }

    /* Every hart waits: time skips to the timer, which wakes both there (at 4, a cycle
     * past where the waits leave them: the catch-up of one cycle). */
    const uint32_t both[] = { INSN(WAIT, 0, 0), INSN(HALT, 0, 0) };
    static const uint64_t wake_at[] = { 5000, 4 };
    for (size_t q = 0; q < UAM_ARRAY_LEN(quanta); q++)
    for (size_t k = 0; k < UAM_ARRAY_LEN(wake_at); k++) {
        const uint64_t T = wake_at[k];
        rig2 g = rig2_new(half, halfd, both, 2, 0, quanta[q]);
        uam_clock_arm(g.p->clk, &g.p->t, T);
        uam_machine_set_max_time(g.m, 100000);
        CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT, "quantum %u: halts", quanta[q]);
        CHECK(g.p->fired_cycles == T && g.p->fired_c1 == T / 2 && g.p->fired_now == T,
              "quantum %u: both waiting, woken at %llu, %llu (now %llu; want %llu)", quanta[q],
              ULL(g.p->fired_cycles), ULL(g.p->fired_c1), ULL(g.p->fired_now), ULL(T));
        rig2_free(&g);
    }

    /* A device's stall lengthens the time of the hart whose access it is (hart 1 here),
     * not another's. */
    const uint32_t stl[] = { INSN(WAIT, 0, 0), INSN(J, 0, -1), INSN(LD, 1, 0), INSN(HALT, 0, 0) };
    {
        rig2 g = rig2_new(half, half, stl, 4, 8, 97);
        g.p->stall = 10;
        CHECK(uam_machine_run(g.m, 0) == UAM_STOP_HALT, "halts");
        CHECK(cyc2(&g, 1) == 12 && cyc2(&g, 0) == 97, "the stall: hart 1 at %llu (want 12), "
              "hart 0 at %llu (want 97)", ULL(cyc2(&g, 1)), ULL(cyc2(&g, 0)));
        rig2_free(&g);
    }

    /* Hart 1 changes its own clock's rate (its store: 1/2) while behind the timeline that
     * hart 0 has run ahead: the new epoch is at hart 1's own time (cycle 2, tick 2), so the
     * timer at 1000 finds it at 2 + 998 / 2. */
    const uint32_t rt[] = { INSN(NOP, 0, 0), INSN(J, 0, -1), INSN(NOP, 0, 0), INSN(ST, 0, 0),
                            INSN(NOP, 0, 0), INSN(J, 0, -1) };
    for (size_t q = 0; q < UAM_ARRAY_LEN(quanta); q++) {
        rig2 g = rig2_new(half, half, rt, UAM_ARRAY_LEN(rt), 8, quanta[q]);
        g.p->retime = uam_hart_clock(g.h[1]);
        g.p->stop = true;
        uam_clock_arm(g.p->clk, &g.p->t, 1000);
        uam_machine_run(g.m, 0);
        CHECK(g.p->fired_cycles == 1000 && g.p->fired_c1 == 501,
              "quantum %u: rate changed behind the timeline: fired at %llu, %llu (want 1000, "
              "501)", quanta[q], ULL(g.p->fired_cycles), ULL(g.p->fired_c1));
        rig2_free(&g);
    }

    /* Loads in the middle of a block, after costs, by the hart whose turn begins the round
     * (past where the timeline stood): the device reads its time, on the JIT's native code
     * too (readers sync the running hart's clock, followed through its shadow at ratio 1
     * on a machine of several harts). A later hart's reads in the round see the timeline
     * as the first left it (the monotone timeline). */
    const uint32_t mid[] = { INSN(NOP, 0, 3), INSN(LD, 1, 0), INSN(NOP, 0, 5), INSN(LD, 2, 0),
                             INSN(WAIT, 0, 0), INSN(J, 0, -1), INSN(LD, 1, 0), INSN(WAIT, 0, 0),
                             INSN(J, 0, -1) };
    {
        rig2 g = rig2_new(half, half, mid, UAM_ARRAY_LEN(mid), 24, 97);
        uam_machine_set_max_time(g.m, 500);
        uam_machine_run(g.m, 0);
        CHECK(n_read_log == 3 && read_log[0] == 4 && read_log[1] == 10 && read_log[2] == 97,
              "loads read at %llu %llu %llu (want 4 10 97; %u reads)", ULL(read_log[0]),
              ULL(read_log[1]), ULL(read_log[2]), n_read_log);
        rig2_free(&g);
    }

    /* The time devices read never goes back, though the harts' times interleave: hart 1, at
     * half the rate, reads behind where hart 0 has shown it. At quantum 4096 the limit
     * pauses hart 0 at 600 inside the first round's first turn (the limit is no barrier,
     * REDESIGN 19.9), so hart 1 has not run: hart 0's 300 reads alone. */
    const uint32_t loads[] = { INSN(LD, 1, 0), INSN(J, 0, -1) };
    for (size_t q = 0; q < UAM_ARRAY_LEN(quanta); q++) {
        rig2 g = rig2_new(half, halfd, loads, 2, 0, quanta[q]);
        uam_machine_set_max_time(g.m, 600);
        CHECK(uam_machine_run(g.m, 0) == UAM_STOP_TIME_LIMIT, "quantum %u: the time limit",
              quanta[q]);
        bool mono = quanta[q] < 600 ? n_read_log > 300 : n_read_log == 300;
        for (unsigned k = 1; k < n_read_log; k++)
            mono = mono && read_log[k] >= read_log[k - 1];
        CHECK(mono, "quantum %u: %u reads, the time never back", quanta[q], n_read_log);
        CHECK(now(&(rig){ .m = g.m }) == 600, "quantum %u: now %llu", quanta[q],
              ULL(now(&(rig){ .m = g.m })));
        rig2_free(&g);
    }

    /* Snapshots mid-round, a hart at 2/3 and one at 1/2 with costs, loads that stall, waits
     * and a periodic timer: a run cut and resumed, and restored, ends as the whole run, on
     * this backend and on the other. */
    const uint32_t m3[2] = { 2, 1 }, d3[2] = { 3, 2 };
    rig2 whole = rig2_new(m3, d3, snap_code, UAM_ARRAY_LEN(snap_code), 4, 97);
    whole.p->period = 37;
    whole.p->stall = 2;
    uam_clock_arm(whole.p->clk, &whole.p->t, 37);
    uam_machine_run(whole.m, 6000);
    const ending2 w = end2_of(&whole);
    rig2_free(&whole);
    {
        const bool was = jit_on;
        jit_on = !jit_on;
        rig2 o = rig2_new(m3, d3, snap_code, UAM_ARRAY_LEN(snap_code), 4, 97);
        o.p->period = 37;
        o.p->stall = 2;
        uam_clock_arm(o.p->clk, &o.p->t, 37);
        uam_machine_run(o.m, 6000);
        const ending2 e = end2_of(&o);
        rig2_free(&o);
        jit_on = was;
        CHECK(same2(e, w), "the other backend: " E2F " (want " E2F ")", E2(e), E2(w));
    }
    CHECK(w.fires > 50 && w.reads > 50, "the timer and the loads: %llu, %llu", ULL(w.fires),
          ULL(w.reads));
    for (uint64_t cut = 1; cut < 6000; cut += 487) {
        rig2 g = rig2_new(m3, d3, snap_code, UAM_ARRAY_LEN(snap_code), 4, 97);
        g.p->period = 37;
        g.p->stall = 2;
        uam_clock_arm(g.p->clk, &g.p->t, 37);
        uam_machine_run(g.m, cut);
        const uint64_t done = uam_hart_icount(g.h[0]) + uam_hart_icount(g.h[1]);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(g.m, &s) == UAM_OK, "taken at %llu", ULL(cut));
        uam_machine_set_jit(g.m, !jit_on);   /* the rest on the other backend */
        uam_machine_run(g.m, 6000 - done);
        const ending2 a = end2_of(&g);
        CHECK(same2(a, w), "cut %llu: " E2F " (want " E2F ")", ULL(cut), E2(a), E2(w));
        CHECK(uam_snapshot_restore(g.m, s) == UAM_OK, "restored");
        uam_machine_run(g.m, 6000 - done);
        const ending2 b = end2_of(&g);
        CHECK(same2(b, w), "cut %llu, restored: " E2F " (want " E2F ")", ULL(cut), E2(b), E2(w));
        uam_snapshot_free(s);
        rig2_free(&g);
    }
    /* Taken from a pc hook mid-turn (hart 1's), and restored from a later one, the run going
     * on from there; and that snapshot restored after the run, run to the end. */
    for (int back = 0; back < 2; back++) {
        rig2 g = rig2_new(m3, d3, snap_code, UAM_ARRAY_LEN(snap_code), 4, 97);
        g.p->period = 37;
        g.p->stall = 2;
        uam_clock_arm(g.p->clk, &g.p->t, 37);
        hook_snap = (hook_state){ .m = g.m, .at = 30, .back = back ? 61 : 0 };
        CHECK(uam_hart_add_pc_hook(g.h[1], 12, snap_hook, &hook_snap) == UAM_OK, "hook");
        uam_machine_run(g.m, 6000);
        CHECK(hook_snap.s && hook_snap.n > (back ? 61u : 30u), "the hook ran %u times",
              hook_snap.n);
        if (back) {   /* (the restore gave back what ran between: 6000 counts it) */
            const uint64_t done = uam_hart_icount(g.h[0]) + uam_hart_icount(g.h[1]);
            if (done < 6000)
                uam_machine_run(g.m, 6000 - done);
        }
        const ending2 a = end2_of(&g);
        CHECK(same2(a, w), "a hook's snapshot%s: " E2F " (want " E2F ")",
              back ? " restored mid-run" : "", E2(a), E2(w));
        if (!back) {
            CHECK(hook_snap.s && uam_snapshot_restore(g.m, hook_snap.s) == UAM_OK, "restored");
            const uint64_t done = uam_hart_icount(g.h[0]) + uam_hart_icount(g.h[1]);
            uam_machine_run(g.m, 6000 - done);
            const ending2 b = end2_of(&g);
            CHECK(same2(b, w), "from a hook's snapshot: " E2F " (want " E2F ")", E2(b), E2(w));
        }
        uam_snapshot_free(hook_snap.s);
        rig2_free(&g);
    }
}

/* ---- sealing ------------------------------------------------------------------------------ */

static bool seals_quietly(uam_machine *m)
{
    fflush(stderr);
    const int saved = dup(2);
    FILE *null = fopen("/dev/null", "w");
    dup2(fileno(null), 2);
    const bool ok = uam_world_seal(uam_machine_world(m)) == UAM_OK;
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    fclose(null);
    return ok;
}

static void test_fit(void)
{
    /* a cycle clock no hart counts on */
    uam_machine *m = tm_new(&toy);
    CHECK(uam_cycle_clock(m, "c", uam_machine_clock(m), 1, 1), "placed");
    CHECK(!seals_quietly(m), "a cycle clock without a hart: refused");
    tm_free(m);
    /* two harts, one on a cycle clock */
    m = tm_new(&toy);
    CHECK(uam_machine_add_hart(m, "hart1", &toy), "a second hart");
    uam_clock *c = uam_cycle_clock(m, "c", uam_machine_clock(m), 1, 1);
    CHECK(uam_hart_set_clock(uam_machine_hart(m, 0), c) == UAM_OK, "on c");
    CHECK(!seals_quietly(m), "two harts, one on a cycle clock: refused");
    tm_free(m);
    /* two harts, each on a cycle clock of its own: sealed */
    m = tm_new(&toy);
    CHECK(uam_machine_add_hart(m, "hart1", &toy), "a second hart");
    for (unsigned i = 0; i < 2; i++)
        uam_hart_set_clock(uam_machine_hart(m, i),
                           uam_cycle_clock(m, i ? "c1" : "c0", uam_machine_clock(m), 1, 1 + i));
    CHECK(seals_quietly(m), "two harts, each on a cycle clock: sealed");
    tm_free(m);
    /* two harts on one cycle clock */
    m = tm_new(&toy);
    CHECK(uam_machine_add_hart(m, "hart1", &toy), "a second hart");
    c = uam_cycle_clock(m, "c", uam_machine_clock(m), 1, 1);
    uam_hart_set_clock(uam_machine_hart(m, 0), c);
    uam_hart_set_clock(uam_machine_hart(m, 1), c);
    CHECK(!seals_quietly(m), "two harts on one cycle clock: refused");
    tm_free(m);
    /* a clock of another machine */
    m = tm_new(&toy);
    uam_machine *o = uam_machine_new(uam_machine_world(m), "other");
    c = uam_cycle_clock(o, "c", uam_machine_clock(o), 1, 1);
    uam_hart_set_clock(uam_machine_hart(m, 0), c);
    CHECK(!seals_quietly(m), "another machine's clock: refused");
    tm_free(m);
    /* after sealing: refused */
    rig g = rig_new(1, 1, false, snap_code, 1);
    fflush(stderr);
    const int saved = dup(2);
    FILE *null = fopen("/dev/null", "w");
    dup2(fileno(null), 2);
    CHECK(uam_hart_set_clock(g.h, uam_machine_clock(g.m)) == UAM_ERR_SEALED, "set_clock sealed");
    CHECK(uam_hart_set_unit_cost(g.h, true) == UAM_ERR_SEALED, "unit cost sealed");
    CHECK(uam_clock_set_hz(g.cc, 5) == UAM_ERR_INVALID, "a cycle clock's rate is its ratio");
    fflush(stderr);
    dup2(saved, 2);
    close(saved);
    fclose(null);
    rig_free(&g);
}

/* ---- the time limit on a cost table (REDESIGN 22.17) ------------------------------------ */

/* count(T) of a clock at mul/div of the root from 0, 0: its last cycle at or before T. */
static uint64_t m_count(uint64_t T, uint32_t mul, uint32_t div)
{
    return T * mul / div;
}

/* Where the model stops: from cycle `at`, instruction after instruction (`step` gives the
 * next one's actual cost and its worst, advancing the program's state), the last boundary
 * before an instruction whose end at its worst would pass `end`. */
typedef struct lmodel {
    unsigned pc;      /* the program's instruction index */
    bool     guard;   /* x7 not 0 (the CYCG program) */
} lmodel;

/* program A: NOP 3, J -1 (costs 3 and 1, no dynamic cost) */
static void step_a(lmodel *m, uint64_t *cost, uint64_t *worst)
{
    *cost = *worst = m->pc == 0 ? 3 : 1;
    m->pc ^= 1;
}
/* program B: ADDI x7 (0 or 1), then CYCG x7 5, J -1 (CYCG: 1, 6 when x7 is not 0; worst 6) */
static void step_b(lmodel *m, uint64_t *cost, uint64_t *worst)
{
    if (m->pc == 0 || m->pc == 2) {
        *cost = *worst = 1;
        m->pc = 1;
        return;
    }
    *cost = m->guard ? 6 : 1;
    *worst = 6;
    m->pc = 2;
}
/* program C: BIG 1 (1000 cycles), J -1 */
static void step_c(lmodel *m, uint64_t *cost, uint64_t *worst)
{
    *cost = *worst = m->pc == 0 ? 1000 : 1;
    m->pc ^= 1;
}

static uint64_t model_stop(void (*step)(lmodel *, uint64_t *, uint64_t *), bool guard,
                           uint64_t end)
{
    lmodel m = { .pc = 0, .guard = guard };
    uint64_t at = 0;
    for (;;) {
        lmodel n = m;
        uint64_t cost, worst;
        step(&n, &cost, &worst);
        if (at + worst > end)
            return at;
        at += cost;
        m = n;
    }
}

static void test_limit_ends(void)
{
    const uint32_t a[] = { INSN(NOP, 0, 3), INSN(J, 0, -1) };
    const uint32_t b0[] = { INSN(ADDI, 7, 0), INSN(CYCG, 7, 5), INSN(J, 0, -1) };
    const uint32_t b1[] = { INSN(ADDI, 7, 1), INSN(CYCG, 7, 5), INSN(J, 0, -1) };
    static const struct { uint32_t mul, div; } ratios[] = { { 1, 1 }, { 2, 3 }, { 1, 12 } };
    static const uint64_t far[] = { 1000001, 123456789, 999999999 };
    /* One run to each limit T: the hart stands at the last instruction boundary before one
     * whose end at its worst passes T (its last cycle at T, count(T)); never past T. The
     * guarded cost counts at its worst: with x7 0 the hart stops before a CYCG that would
     * take one cycle, where six would not fit. */
    for (size_t r = 0; r < UAM_ARRAY_LEN(ratios); r++)
    for (int prog = 0; prog < 3; prog++)
    for (uint64_t k = 1; k < 60 + UAM_ARRAY_LEN(far); k++) {
        const uint32_t mul = ratios[r].mul, div = ratios[r].div;
        const uint64_t T = k < 60 ? k * div : far[k - 60];
        rig g = prog == 0 ? rig_new(mul, div, false, a, 2)
              : rig_new(mul, div, false, prog == 1 ? b0 : b1, 3);
        uam_machine_set_max_time(g.m, T);
        const uam_stop_reason why = uam_machine_run(g.m, 0);
        const uint64_t want = model_stop(prog == 0 ? step_a : step_b, prog == 2,
                                         m_count(T, mul, div));
        CHECK(why == UAM_STOP_TIME_LIMIT && cycles(&g) == want && now(&g) == m_tick(want, mul, div)
              && now(&g) <= T,
              "limit %u/%u program %d T %llu: %s at %llu (now %llu), want %llu", mul, div, prog,
              ULL(T), uam_stop_reason_str(why), ULL(cycles(&g)), ULL(now(&g)), ULL(want));
        rig_free(&g);
    }
    /* In pieces: run on to limits a few ticks apart, each stop where one run there stops; a
     * run to the limit it stands short of again moves nothing. */
    for (size_t r = 0; r < UAM_ARRAY_LEN(ratios); r++)
    for (int prog = 0; prog < 3; prog++) {
        const uint32_t mul = ratios[r].mul, div = ratios[r].div;
        rig g = prog == 0 ? rig_new(mul, div, false, a, 2)
              : rig_new(mul, div, false, prog == 1 ? b0 : b1, 3);
        bool ok = true;
        for (uint64_t T = 1; T < 400 && ok; T += 1 + T % 5) {
            uam_machine_set_max_time(g.m, T);
            for (int again = 0; again < 2 && ok; again++) {
                const uam_stop_reason why = uam_machine_run(g.m, 0);
                const uint64_t want = model_stop(prog == 0 ? step_a : step_b, prog == 2,
                                                 m_count(T, mul, div));
                ok = why == UAM_STOP_TIME_LIMIT && cycles(&g) == want;
                CHECK(ok, "pieces %u/%u program %d T %llu (%d): %s at %llu, want %llu", mul,
                      div, prog, ULL(T), again, uam_stop_reason_str(why), ULL(cycles(&g)),
                      ULL(want));
            }
        }
        rig_free(&g);
    }
    /* Progress: an instruction of 1000 cycles, longer than each run's limit is ahead of the
     * hart. Each run stops short at once until a limit reaches its end, then runs it; the
     * hart never passes a limit, and every run returns. */
    const uint32_t c[] = { INSN(BIG, 0, 1), INSN(J, 0, -1) };
    for (size_t r = 0; r < UAM_ARRAY_LEN(ratios); r++) {
        const uint32_t mul = ratios[r].mul, div = ratios[r].div;
        rig g = rig_new(mul, div, false, c, 2);
        bool ok = true;
        unsigned moves = 0;
        uint64_t last = 0;
        for (uint64_t T = 100; T <= 12000 * div && ok; T += 100) {
            uam_machine_set_max_time(g.m, T);
            const uam_stop_reason why = uam_machine_run(g.m, 0);
            const uint64_t want = model_stop(step_c, false, m_count(T, mul, div));
            ok = why == UAM_STOP_TIME_LIMIT && cycles(&g) == want && now(&g) <= T;
            CHECK(ok, "progress %u/%u T %llu: %s at %llu (now %llu), want %llu", mul, div, ULL(T),
                  uam_stop_reason_str(why), ULL(cycles(&g)), ULL(now(&g)), ULL(want));
            moves += cycles(&g) != last;
            last = cycles(&g);
        }
        CHECK(moves >= 11 && last >= 11011, "progress %u/%u: %u moves, at %llu", mul, div, moves,
              ULL(last));
        rig_free(&g);
    }
    /* Two harts on cost tables, in rounds (hart 1 at half the rate, an instruction of 1000
     * cycles): the time limit stops each where it falls in its own time, by the ends of its
     * instructions, and the run returns (a hart short of the limit holds the round's timer,
     * the other at its barrier); run on in pieces, they end where one run ends them. */
    static const uint32_t quanta[] = { 7, 97, 4096 };
    const uint32_t two[] = { INSN(NOP, 0, 3), INSN(J, 0, -1), INSN(BIG, 0, 1), INSN(J, 0, -1) };
    const uint32_t m2[2] = { 1, 1 }, d2[2] = { 1, 2 };
    for (size_t q = 0; q < UAM_ARRAY_LEN(quanta); q++) {
        rig2 one = rig2_new(m2, d2, two, 4, 8, quanta[q]);
        uam_clock_arm(one.p->clk, &one.p->t, 1500);   /* a timer: a barrier of both */
        uam_machine_set_max_time(one.m, 9000);
        CHECK(uam_machine_run(one.m, 0) == UAM_STOP_TIME_LIMIT, "two harts: one run");
        rig2 g = rig2_new(m2, d2, two, 4, 8, quanta[q]);
        uam_clock_arm(g.p->clk, &g.p->t, 1500);
        bool ok = true;
        for (uint64_t T = 1000; T <= 9000 && ok; T = T + 777 < 9000 ? T + 777 : T == 9000 ? T + 1 : 9000) {
            uam_machine_set_max_time(g.m, T);
            const uam_stop_reason why = uam_machine_run(g.m, 0);
            const uint64_t c0 = cyc2(&g, 0), c1 = cyc2(&g, 1);
            ok = why == UAM_STOP_TIME_LIMIT && c0 <= T && 2 * c1 <= T
                 && uam_clock_now(uam_machine_clock(g.m)) <= T;
            CHECK(ok, "two harts, quantum %u, T %llu: %s at %llu, %llu", quanta[q], ULL(T),
                  uam_stop_reason_str(why), ULL(c0), ULL(c1));
        }
        CHECK(cyc2(&g, 0) == cyc2(&one, 0) && cyc2(&g, 1) == cyc2(&one, 1)
              && g.p->fires == 1 && one.p->fires == 1,
              "two harts, quantum %u: in pieces at %llu, %llu (fired %llu), one run %llu, %llu",
              quanta[q], ULL(cyc2(&g, 0)), ULL(cyc2(&g, 1)), ULL(g.p->fires), ULL(cyc2(&one, 0)),
              ULL(cyc2(&one, 1)));
        rig2_free(&g);
        rig2_free(&one);
    }
}

int main(void)
{
    toy_init();
    for (int b = 0; b < 2; b++) {
        jit_on = b;
        test_costs();
        test_deadlines();
        test_idle_stall();
        test_readers();
        test_snapshots();
        test_rounds();
        test_limit_ends();
    }
    test_bound();
    test_bound_blocks();
    test_bound_refill();
    test_fold();
    test_fit();
    CHECK(n_native > 0, "blocks run natively on the JIT: %llu", ULL(n_native));
    printf("test_cycles: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
