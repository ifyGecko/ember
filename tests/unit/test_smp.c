/*
 * test_smp.c - Observers on a multiprocessor machine (uam_machine_add_harts).
 *
 * Two RV32 harts run different loops (they branch on mhartid). The machine-level
 * observers (machine.h) must see both: PC hooks report the hart that arrived, the
 * exception observer the hart that faulted, and coverage counts each hart in its own
 * history - so a site map does not depend on where the slices end, and comes out the
 * same on every backend. The fuzz harness reports the hart that ended an iteration.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/coverage.h"
#include "uam/fuzz.h"
#include "uam/isa/mips32.h"
#include "uam/isa/riscv.h"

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

#define BASE      0x1000u
#define HART0_PC  0x100Cu   /* hart 0's loop */
#define HART0_J   0x101Cu   /* its jump back, every fourth round */
#define HART1_PC  0x1020u   /* hart 1's loop */
#define FAULT_PC  0x1034u   /* hart 1's load from an unmapped address, after 2000 rounds */
#define MAP_SIZE  4096u

static const uint32_t prog[] = {
    0xF14022F3u, /* csrr t0, mhartid */
    0x000104B7u, /* lui  s1, 0x10            shared data at 0x10000 */
    0x00029C63u, /* bnez t0, 0x1020 */
    0x00140413u, /* addi s0, s0, 1           hart 0 (0x100c) */
    0x0084A023u, /* sw   s0, 0(s1) */
    0x00347313u, /* andi t1, s0, 3 */
    0xFE031AE3u, /* bnez t1, 0x100c */
    0xFF1FF06Fu, /* j    0x100c              (0x101c) */
    0x00140413u, /* addi s0, s0, 1           hart 1 (0x1020) */
    0x0084A223u, /* sw   s0, 4(s1) */
    0x7D000393u, /* addi t2, zero, 2000 */
    0xFE741AE3u, /* bne  s0, t2, 0x1020 */
    0x00F00E37u, /* lui  t3, 0xf00 */
    0x000E2E03u, /* lw   t3, 0(t3)           unmapped: load fault (0x1034) */
    0xFE9FF06Fu, /* j    0x1020 */
};

typedef enum { INTERP, JIT, JIT_NOCHAIN } backend;
static const char *const bk_name[] = { "interp", "jit", "jit-nochain" };

static uam_machine *build_isa(backend bk, uint32_t quantum, const uam_isa *isa)
{
    uam_machine *m = tm_new(isa);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    uam_machine_set_board_name(m, "smp-test");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1u << 20) == UAM_OK, "map ram");
    CHECK(uam_machine_add_harts(m, isa, 1) == UAM_OK, "second hart");
    const uam_region *ram = uam_bus_region(uam_machine_bus(m), "ram");
    for (size_t i = 0; i < UAM_ARRAY_LEN(prog); i++)
        memcpy(ram->host + BASE + 4 * i, &prog[i], 4);
    uam_machine_set_quantum(m, quantum);
    tm_seal_at(m, BASE);
    if (bk != INTERP)
        CHECK(uam_machine_set_jit(m, true), "jit available");
    uam_machine_set_chain(m, bk != JIT_NOCHAIN);
    return m;
}

static uam_machine *build(backend bk, uint32_t quantum)
{
    return build_isa(bk, quantum, &uam_isa_rv32);
}

/* ---- PC hooks and the exception observer ------------------------------- */

typedef struct hits {
    uint64_t per_hart[2];
    unsigned stop_hart, stop_after;   /* stop at that hart's stop_after-th arrival */
} hits;

static uam_hook_action count_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)pc;
    hits *h = ctx;
    if (cpu->index < 2)
        h->per_hart[cpu->index]++;
    return h->stop_after && cpu->index == h->stop_hart && h->per_hart[cpu->index] == h->stop_after
         ? UAM_HOOK_STOP : UAM_HOOK_CONTINUE;
}

typedef struct exc_seen {
    unsigned n, hart;
    uam_exception e;
} exc_seen;

static uam_hook_action exc_fn(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    exc_seen *s = ctx;
    if (s->n++ == 0) {
        s->hart = cpu->index;
        s->e = *e;
    }
    return UAM_HOOK_STOP;
}

static void test_hooks(backend bk)
{
    const char *b = bk_name[bk];
    uam_machine *m = build(bk, 300);

    /* A machine hook sees both harts; an executor hook only its own. */
    hits both = { 0 }, own = { 0 };
    CHECK(uam_machine_add_pc_hook(m, BASE + 4, count_hook, &both) == UAM_OK, "%s: hook", b);
    uam_exec *x0 = uam_machine_exec(m, 0);
    CHECK(uam_exec_add_pc_hook(x0, BASE + 4, count_hook, &own) == UAM_OK, "%s: hook", b);
    uam_machine_run(m, 2000);
    CHECK(both.per_hart[0] == 1 && both.per_hart[1] == 1, "%s: machine hook on both harts "
          "(%llu, %llu)", b, (unsigned long long)both.per_hart[0], (unsigned long long)both.per_hart[1]);
    CHECK(own.per_hart[0] == 1 && own.per_hart[1] == 0, "%s: executor hook on hart 0 only", b);

    /* A hook on hart 1 stops the run, with hart 1 at the hooked pc. */
    hits stop = { .stop_hart = 1, .stop_after = 100 };
    uam_machine_add_pc_hook(m, HART1_PC, count_hook, &stop);
    CHECK(uam_machine_run(m, 0) == UAM_STOP_HOOK, "%s: hart 1's hook stopped the run", b);
    CHECK(stop.per_hart[1] == 100 && uam_machine_cpu(m, 1)->pc == HART1_PC,
          "%s: hart 1 stopped at its hook", b);
    CHECK(uam_machine_remove_pc_hook(m, HART1_PC, count_hook, &stop), "%s: remove", b);
    CHECK(!uam_machine_remove_pc_hook(m, HART1_PC, count_hook, &stop), "%s: removed once", b);

    /* Hart 1's load fault reaches the exception observer, attributed to hart 1. */
    exc_seen ex = { 0 };
    const int exc_id = uam_machine_add_exc_hook(m, exc_fn, &ex);
    CHECK(exc_id >= 0, "%s: add the exception observer", b);
    CHECK(uam_machine_run(m, 0) == UAM_STOP_EXC_HOOK, "%s: exception observer stopped", b);
    CHECK(ex.n == 1 && ex.hart == 1 && ex.e.pc == FAULT_PC && ex.e.kind == UAM_EXC_LOAD_FAULT,
          "%s: hart 1's load fault at 0x%llx", b, (unsigned long long)ex.e.pc);
    uam_machine_remove_exc_hook(m, exc_id);
    CHECK(!x0->exc_hooks.live && !uam_machine_exec(m, 1)->exc_hooks.live, "%s: removed", b);

    uam_exec_stats st;
    uam_machine_get_stats(m, &st);
    CHECK(st.blocks_executed > x0->stats.blocks_executed, "%s: stats add up both harts", b);
    CHECK(uam_machine_icount(m) == uam_machine_cpu(m, 0)->icount + uam_machine_cpu(m, 1)->icount,
          "%s: icount", b);
    tm_free(m);
}

/* ---- requests are the machine's ------------------------------------------- */

typedef struct stopper {
    uam_machine *m;
    unsigned     writes, at;
} stopper;

static void stop_on_write(void *ctx, uint64_t addr, unsigned size, bool is_write, uint64_t val)
{
    (void)addr; (void)size; (void)is_write; (void)val;
    stopper *s = ctx;
    if (++s->writes == s->at)
        uam_machine_stop(s->m, 7);
}

/* A stop requested while hart 1 runs (by a watch on its store) ends hart 1's block at
 * once: hart 1 stands at the instruction after the store, not at the end of its block. */
static void test_stop_on_hart1(backend bk)
{
    const char *b = bk_name[bk];
    uam_machine *m = build(bk, 300);
    stopper s = { .m = m, .at = 50 };
    const int id = uam_space_add_watch(uam_machine_space(m), 0x10004, 4, UAM_WATCH_WRITE,
                                       stop_on_write, &s);
    CHECK(id > 0, "%s: watch", b);
    CHECK(uam_machine_run(m, 0) == UAM_STOP_REQUEST, "%s: the stop ended the run", b);
    CHECK(uam_machine_stop_status(m) == 7, "%s: its status", b);
    CHECK(uam_machine_current_cpu(m) == 0, "%s: no hart runs after the run", b);
    CHECK(uam_machine_cpu(m, 1)->pc == HART1_PC + 8, "%s: hart 1 stopped after its store "
          "(pc 0x%llx)", b, (unsigned long long)uam_machine_cpu(m, 1)->pc);
    CHECK(uam_machine_ended_by(m) == uam_machine_hart(m, 1), "%s: hart 1 ended the run", b);
    tm_free(m);

    /* a limit is no hart's, whichever ran at it; nor has a hart ended a run not made */
    m = build(bk, 300);
    CHECK(!uam_machine_ended_by(m), "%s: no run yet", b);
    for (uint64_t n = 1; n < 1000; n += 299)
        CHECK(uam_machine_run(m, n) == UAM_STOP_INSN_LIMIT && !uam_machine_ended_by(m),
              "%s: %llu instructions: no hart ended the run", b, (unsigned long long)n);
    hits h = { .stop_hart = 0, .stop_after = 2 };
    CHECK(uam_machine_add_pc_hook(m, HART0_PC, count_hook, &h) == UAM_OK, "%s: hook", b);
    CHECK(uam_machine_run(m, 0) == UAM_STOP_HOOK
          && uam_machine_ended_by(m) == uam_machine_hart(m, 0), "%s: hart 0 ended the run", b);
    CHECK(uam_machine_run(m, 1) == UAM_STOP_INSN_LIMIT && !uam_machine_ended_by(m),
          "%s: and not the next one", b);
    tm_free(m);
}

/* ---- settings are each hart's ---------------------------------------------- */

typedef struct outcome {
    uint64_t pc[2], icount[2], regs[2];   /* regs: a hash of the register file */
    uint32_t data[2];
    uam_stop_reason why;
} outcome;

/* Run the program for 12000 instructions (past hart 1's first load fault) on a machine
 * whose hart i is on the JIT when jit[i]. */
static outcome run_mixed(const bool jit[2], uam_exec_stats st[2])
{
    uam_machine *m = build(INTERP, 300);
    for (unsigned i = 0; i < 2; i++)
        if (jit[i])
            CHECK(uam_hart_set_jit(uam_machine_hart(m, i), true), "jit on hart %u", i);
    outcome o;
    memset(&o, 0, sizeof(o));   /* padding too: outcomes are compared whole */
    o.why = uam_machine_run(m, 12000);
    for (unsigned i = 0; i < 2; i++) {
        o.pc[i] = uam_machine_cpu(m, i)->pc;
        o.icount[i] = uam_machine_cpu(m, i)->icount;
        const uam_cpu *cpu = uam_machine_cpu(m, i);
        o.regs[i] = 1469598103934665603ull;
        for (size_t k = 0; k < cpu->regfile_size; k++)
            o.regs[i] = (o.regs[i] ^ ((const uint8_t *)cpu->regfile)[k]) * 1099511628211ull;
        uint64_t v = 0;
        uam_space_read(uam_machine_space(m), 0x10000 + 4 * i, 4, 0, &v);
        o.data[i] = (uint32_t)v;
        uam_hart_get_stats(uam_machine_hart(m, i), &st[i]);
    }
    tm_free(m);
    return o;
}

/* One hart on the JIT and one interpreted run as both interpreted do: each hart runs
 * the way it was set, and nothing brings one in line with the other. */
static void test_settings_per_hart(void)
{
    uam_exec_stats st[2];
    const outcome ref = run_mixed((const bool[2]){ false, false }, st);
    CHECK(ref.why == UAM_STOP_INSN_LIMIT, "reference run (%s)", uam_stop_reason_str(ref.why));
    for (unsigned j = 0; j < 2; j++) {
        bool jit[2] = { j == 0, j == 1 };
        const outcome o = run_mixed(jit, st);
        CHECK(!memcmp(&o, &ref, sizeof(o)), "hart %u on the JIT, the other interpreted: the "
              "same pcs, counts, registers and memory", j);
        CHECK(st[j].blocks_native > 0 && st[!j].blocks_native == 0,
              "hart %u ran native code, the other none (%llu, %llu)", j,
              (unsigned long long)st[j].blocks_native, (unsigned long long)st[!j].blocks_native);
    }
}

/* ---- switch_in ------------------------------------------------------------ */

/* RV32 with a switch_in that records which hart it was called for. */
static uam_isa rv32_switched;
static unsigned switched[64], n_switched;

static void record_switch_in(uam_cpu *cpu)
{
    if (n_switched < UAM_ARRAY_LEN(switched))
        switched[n_switched] = cpu->index;
    n_switched++;
}

/* switch_in is called for the hart about to run whenever the hart running changes, the
 * first hart like any other, and for nothing else: with a quantum of 300, 2000
 * instructions are seven slices, 0 1 0 1 0 1 0, so seven calls. A run that resumes
 * mid-slice switches the hart it resumes with in again. */
static void test_switch_in(void)
{
    rv32_switched = uam_isa_rv32;
    rv32_switched.switch_in = record_switch_in;
    uam_machine *m = build_isa(INTERP, 300, &rv32_switched);
    n_switched = 0;
    uam_machine_run(m, 2000);
    bool order = n_switched == 7;
    for (unsigned k = 0; order && k < n_switched; k++)
        order = switched[k] == k % 2;
    CHECK(order, "switch_in for harts 0 1 0 1 0 1 0 (%u calls)", n_switched);
    /* 2000 = 6 * 300 + 200: hart 0 has 100 left of its slice, then hart 1 runs 300 and
     * hart 0 the last 100. */
    n_switched = 0;
    uam_machine_run(m, 500);
    CHECK(n_switched == 3 && switched[0] == 0 && switched[1] == 1 && switched[2] == 0,
          "the next run switches hart 0 in again, then 1, then 0 (%u calls)", n_switched);
    tm_free(m);
}

/* ---- coverage ------------------------------------------------------------ */

/* A site at every instruction of both loops. */
static void sites(uam_cov_site *s, size_t *n)
{
    *n = 0;
    for (uint32_t pc = HART0_PC; pc <= FAULT_PC; pc += 4) {
        uint32_t a = (pc * 2654435761u) >> 20;
        s[(*n)++] = (uam_cov_site){ .pc = pc, .a = a & (MAP_SIZE - 1), .b = (a >> 1) & (MAP_SIZE - 1) };
    }
}

/* The map after `insns` instructions of both harts, with hart 1 short of its fault. */
static void cov_map(backend bk, uint32_t quantum, uint8_t *map)
{
    uam_machine *m = build(bk, quantum);
    memset(map, 0, MAP_SIZE);
    uam_cov_state cs;
    uam_cov_state_init(&cs, map, MAP_SIZE, NULL);
    uam_cov_site s[32];
    size_t n;
    sites(s, &n);
    char err[128];
    uam_instrument *cov = uam_coverage_create(m, "cov", NULL, s, n, &cs, err, sizeof(err));
    CHECK(cov, "coverage: %s", err);
    CHECK(uam_coverage_state(cov, 0) == &cs, "hart 0 counts in the caller's state");
    uam_cov_state *c1 = uam_coverage_state(cov, 1);
    CHECK(c1 && c1 != &cs && c1->map == map, "hart 1 has its own state on the same map");
    /* hart 0 and hart 1 run exactly 6000 instructions each */
    uam_machine_run(m, 12000);
    CHECK(uam_machine_cpu(m, 0)->icount + uam_machine_cpu(m, 1)->icount == 12000, "%s: ran 12000",
          bk_name[bk]);
    uam_instrument_remove(cov);
    CHECK(!uam_machine_cpu(m, 0)->cov && !uam_machine_cpu(m, 1)->cov, "coverage off");
    tm_free(m);
}

static void test_coverage(void)
{
    static uint8_t ref[MAP_SIZE], map[MAP_SIZE];
    cov_map(INTERP, 4096, ref);
    unsigned hit = 0;
    for (unsigned i = 0; i < MAP_SIZE; i++)
        hit += ref[i] != 0;
    CHECK(hit >= 8, "both loops covered (%u buckets)", hit);
    for (int bk = INTERP; bk <= JIT_NOCHAIN; bk++) {
        static const uint32_t quanta[] = { 4096, 1000, 37, 1 };
        for (size_t q = 0; q < UAM_ARRAY_LEN(quanta); q++) {
            cov_map((backend)bk, quanta[q], map);
            /* each hart runs 6000 instructions whatever the slicing: its own history
             * makes its edges independent of the other's */
            CHECK(!memcmp(map, ref, MAP_SIZE), "%s, quantum %u: same map", bk_name[bk],
                  (unsigned)quanta[q]);
        }
    }
}

/* ---- the fuzz harness ------------------------------------------------------ */

static uam_status no_input(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)ctx; (void)m; (void)data; (void)len;
    return UAM_OK;
}

static void test_fuzz(backend bk)
{
    const char *b = bk_name[bk];
    uam_machine *m = build(bk, 500);
    static const uint64_t never[] = { 0xFFF0 };
    static const uint64_t crash[] = { FAULT_PC };
    uam_fuzz_config cfg = { .begin_pc = HART0_PC, .end_pcs = never, .n_end_pcs = 1,
                            .crash_pcs = crash, .n_crash_pcs = 1,
                            .crash_exc = UAM_FUZZ_EXC_DEFAULT, .map_size = MAP_SIZE };
    char err[128];
    uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
    CHECK(f, "%s: fuzz create: %s", b, err);
    if (!f) {
        tm_free(m);
        return;
    }
    uam_cov_site s[32];
    size_t n;
    sites(s, &n);
    CHECK(uam_fuzz_set_sites(f, s, n, "test", err, sizeof(err)) == UAM_OK, "%s: sites", b);
    CHECK(uam_fuzz_add_route(f, "none", no_input, NULL) == UAM_OK &&
          uam_fuzz_select_route(f, "none", err, sizeof(err)) == UAM_OK, "%s: route", b);
    uam_fuzz_result r;
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK && r.pc == HART0_PC, "%s: booted at hart 0's begin", b);
    uint8_t first[MAP_SIZE];
    for (int i = 0; i < 3; i++) {
        CHECK(uam_fuzz_run_one(f, (const uint8_t *)"", 0, &r) == UAM_OK, "%s: run %d", b, i);
        /* hart 1 reaches the crash pc: its pc is reported, the insns are both harts' */
        CHECK(r.verdict == UAM_FUZZ_CRASH_ORACLE && r.detail == FAULT_PC && r.pc == FAULT_PC,
              "%s: run %d: hart 1's crash pc (%s, pc 0x%llx)", b, i,
              uam_fuzz_verdict_str(r.verdict), (unsigned long long)r.pc);
        CHECK(r.insns > 2 * 2000 * 4, "%s: insns count both harts (%llu)", b,
              (unsigned long long)r.insns);
        size_t sz;
        const uint8_t *mp = uam_fuzz_map(f, &sz);
        if (i == 0)
            memcpy(first, mp, MAP_SIZE);
        else
            CHECK(!memcmp(first, mp, MAP_SIZE), "%s: run %d: same map every iteration", b, i);
    }
    uam_fuzz_destroy(f);
    CHECK(uam_machine_exec(m, 0)->n_hooks == 0 && uam_machine_exec(m, 1)->n_hooks == 0,
          "%s: hooks removed", b);
    tm_free(m);
}

/* ---- each hart's id and reset pc -------------------------------------------------- */

/* Each hart stores the id it reads (mhartid) and parks: hart 0 at 0x2000 into 0x100,
 * hart 1, from a reset pc of its own, at 0x3000 into 0x104. */
static void test_ids_and_reset_pcs(void)
{
    static const uint32_t code0[] = { 0xF14022F3u /* csrr t0, mhartid */,
                                      0x10502023u /* sw t0, 0x100(zero) */, 0x0000006Fu /* j . */ };
    static const uint32_t code1[] = { 0xF14022F3u, 0x10502223u /* sw t0, 0x104(zero) */,
                                      0x0000006Fu };
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m && uam_machine_add_harts(m, &uam_isa_rv32, 1) == UAM_OK, "two harts");
    if (!m)
        exit(1);
    uam_hart *h0 = uam_machine_hart(m, 0), *h1 = uam_machine_hart(m, 1);
    CHECK(uam_hart_arch_id(h0) == 0 && uam_hart_arch_id(h1) == 1, "the ids are the indexes");
    uam_hart_set_arch_id(h0, 3);
    uam_hart_set_arch_id(h1, 7);
    uam_hart_set_reset_pc(h1, 0x3000);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1u << 16) == UAM_OK, "map ram");
    const uam_region *ram = uam_bus_region(uam_machine_bus(m), "ram");
    memcpy(ram->host + 0x2000, code0, sizeof(code0));
    memcpy(ram->host + 0x3000, code1, sizeof(code1));
    uam_machine_set_quantum(m, 10);
    tm_seal_at(m, 0x2000);
    CHECK(uam_hart_pc(h0) == 0x2000 && uam_hart_pc(h1) == 0x3000,
          "sealing's reset: each hart at its reset pc (0x%llx, 0x%llx)",
          (unsigned long long)uam_hart_pc(h0), (unsigned long long)uam_hart_pc(h1));
    CHECK(uam_hart_reset_pc(h0) == 0x2000 && uam_hart_reset_pc(h1) == 0x3000, "the reset pcs");
    uam_machine_run(m, 100);
    uint64_t v0 = 0, v1 = 0;
    uam_space_read(uam_machine_space(m), 0x100, 4, 0, &v0);
    uam_space_read(uam_machine_space(m), 0x104, 4, 0, &v1);
    CHECK(v0 == 3 && v1 == 7, "each hart read its own id (%llu, %llu)", (unsigned long long)v0,
          (unsigned long long)v1);
    CHECK(uam_hart_index(h1) == 1 && uam_machine_cpu(m, 1)->index == 1, "the index stays 1");
    uam_hart_set_arch_id(h1, 9);   /* refused: the world is sealed */
    CHECK(uam_hart_arch_id(h1) == 7, "an id set after sealing is refused");
    /* A reset at another entry moves the harts that have no reset pc of their own. */
    uam_machine_reset(m, 0x2004);
    CHECK(uam_hart_pc(h0) == 0x2004 && uam_hart_pc(h1) == 0x3000,
          "a reset at 0x2004: hart 0 there, hart 1 at its own (0x%llx, 0x%llx)",
          (unsigned long long)uam_hart_pc(h0), (unsigned long long)uam_hart_pc(h1));
    tm_free(m);
}

/* ---- the instruction limit on several harts ------------------------------ */

/* Every MIPS hart counts round a loop of three: addiu t0,t0,1; b .-4; nop. The branch and
 * its delay slot retire as one, so a limit that falls between them carries the run one
 * instruction past it. uam_machine_run(m, n) stops at the first boundary at which n or more
 * instructions in all have retired (machine.h): with UAM_STOP_INSN_LIMIT, at most a group's
 * rest past n, however the slices end, and at the same point on every run and backend. */
#define LOOP_PC 0x80001000u

typedef struct stop_point {
    uam_stop_reason why;
    uint64_t pc[3], icount[3], total;
} stop_point;

static stop_point run_limited(backend bk, unsigned harts, uint32_t quantum, uint64_t n,
                              unsigned runs)
{
    uam_machine *m = tm_new(&uam_isa_mips32);
    CHECK(m, "mips machine");
    if (!m)
        exit(1);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1u << 20) == UAM_OK, "map ram");
    CHECK(uam_machine_add_harts(m, &uam_isa_mips32, harts - 1) == UAM_OK, "%u harts", harts);
    const bool be = uam_hart_big_endian(uam_machine_hart(m, 0));
    for (unsigned h = 1; h < harts; h++)
        CHECK(uam_hart_big_endian(uam_machine_hart(m, h)) == be, "hart %u's byte order", h);
    static const uint32_t loop[] = { 0x25080001u /* addiu t0,t0,1 */,
                                     0x1000FFFEu /* b LOOP_PC */, 0x00000000u /* nop */ };
    for (size_t i = 0; i < UAM_ARRAY_LEN(loop); i++) {
        uint8_t b[4];
        for (unsigned k = 0; k < 4; k++)
            b[k] = (uint8_t)(loop[i] >> (be ? 24 - 8 * k : 8 * k));
        CHECK(uam_bus_load_bytes(uam_machine_bus(m), 0x1000 + 4 * i, b, 4) == UAM_OK, "load");
    }
    uam_machine_set_quantum(m, quantum);
    tm_seal_at(m, LOOP_PC);
    if (bk != INTERP)
        CHECK(uam_machine_set_jit(m, true), "jit available");
    uam_machine_set_chain(m, bk != JIT_NOCHAIN);
    stop_point p = { 0 };
    /* A backstop: a limit missed ends at this time bound rather than never. */
    uam_machine_set_max_time(m, uam_clock_now(uam_machine_clock(m)) + 8 * n * runs + 100000);
    uint64_t done = 0;
    for (unsigned r = 0; r < runs; r++) {   /* split into `runs` runs of n */
        const uint64_t before = uam_machine_icount(m);
        p.why = uam_machine_run(m, n);
        const uint64_t ran = uam_machine_icount(m) - before;
        CHECK(p.why == UAM_STOP_INSN_LIMIT && ran >= n && ran <= n + 1,
              "%s, %u harts, quantum %u, -n %llu (run %u): stop %d after %llu instructions",
              bk_name[bk], harts, quantum, (unsigned long long)n, r, (int)p.why,
              (unsigned long long)ran);
        done += ran;
        if (p.why != UAM_STOP_INSN_LIMIT)
            break;
    }
    for (unsigned h = 0; h < harts; h++) {
        p.pc[h] = uam_hart_pc(uam_machine_hart(m, h));
        p.icount[h] = uam_hart_icount(uam_machine_hart(m, h));
    }
    p.total = done;
    tm_free(m);
    return p;
}

static void test_insn_limit(void)
{
    static const uint64_t ns[] = { 1, 2, 5, 7, 1001, 1002, 4097, 99998, 99999 };
    static const uint32_t quanta[] = { 0, 7, 97 };
    for (unsigned harts = 2; harts <= 3; harts++)
        for (size_t qi = 0; qi < UAM_ARRAY_LEN(quanta); qi++)
            for (size_t ni = 0; ni < UAM_ARRAY_LEN(ns); ni++) {
                const unsigned runs = ns[ni] < 10000 ? 3 : 1;
                stop_point ref = { 0 };
                for (int bk = INTERP; bk <= JIT_NOCHAIN; bk++)
                    for (int again = 0; again < 2; again++) {
                        stop_point p = run_limited((backend)bk, harts, quanta[qi], ns[ni], runs);
                        if (bk == INTERP && !again) {
                            ref = p;
                            continue;
                        }
                        CHECK(!memcmp(&p, &ref, sizeof(p)),
                              "%s, %u harts, quantum %u, -n %llu: the stop point of the "
                              "interpreter's first run", bk_name[bk], harts, quanta[qi],
                              (unsigned long long)ns[ni]);
                    }
            }
}

int main(void)
{
    test_insn_limit();
    for (int bk = INTERP; bk <= JIT; bk++) {
        test_hooks((backend)bk);
        test_fuzz((backend)bk);
    }
    for (int bk = INTERP; bk <= JIT_NOCHAIN; bk++)
        test_stop_on_hart1((backend)bk);
    test_settings_per_hart();
    test_switch_in();
    test_coverage();
    test_ids_and_reset_pcs();
    printf("test_smp: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
