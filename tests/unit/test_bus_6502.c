/*
 * test_bus_6502.c - The 6502's differential bus-timing test (REDESIGN 23.6, 23.11, stage
 * T4): the bus-timed interpreter, the bus-timed JIT and the stepped interpreter
 * (src/include/uam/stepped.h), driven by an independent bus-cycle table
 * (unit/bus_table_6502.c), make the same device accesses at the same cycles with the same
 * values and end in the same state, on every model (NMOS 6502, 2A03, W65C02S, R65C02).
 *
 * The rig: one hart on a cycle clock (ratio 1), its memory two logging memory devices
 * (tests/boards/busram.h: every data access logged with its cycle, address, value, kind)
 * around a code RAM at 0x1000-0x1FFF (one whole page, laid out so in T4 when code in a
 * region that did not hold its page's base missed its own writes; it no longer does,
 * unit/test_code_pages.c, REDESIGN 23.18); the low device's line (a write of bit 0 at
 * 0x02FF, or its timer) on IRQ 1; the IRQ vector at 0x1700. Four executors: the bus-timed
 * interpreter (I), the bus-timed JIT (J), the stepped interpreter in its reference mode
 * (R: the table decides) and in its check mode (C: the IR decides where they disagree).
 *
 *   1. Every opcode of every model, from many states (registers, operands, pointers, the
 *      instruction's place: page crossings and not, branches taken and not and to another
 *      page, decimal mode and not), one instruction each: I = J = C exactly (log, cycles,
 *      registers, memory), R = I but for the accesses the accepted exceptions name, and
 *      every disagreement the stepped interpreter reports is one of them.
 *   2. The sample point: for every opcode and model, a line raised at each cycle of the
 *      instruction (the device's timer): the instruction after which the interrupt is
 *      taken, I = J = C, and R = I but where an accepted exception names the poll.
 *   3. Generated instruction sequences (seeded, deterministic), looping with a periodic
 *      interrupt and a handler: I = J = C over the whole run (log, state digest); cut by
 *      the time limit at several points, snapshotted and restored on a fresh machine of
 *      the same executor and of another (I's snapshot run on C, C's on I): the whole
 *      run's end each time; every disagreement C reports accepted.
 *
 * The accepted exceptions (each a named difference between the table, which is the
 * processor as documented, and the lifter, with its reason; REDESIGN 23.19 T4):
 *   stack-at-S   the read of the stack at S in the cycle S moves (PLA, PLP, PLX, PLY, RTS,
 *                RTI, and JSR's before its pushes): not lifted (T3, departure 2: 4 % of a
 *                bus-timed JIT's time, and only a device in page 1 sees it);
 *   branch-poll  a taken branch that crosses no page polls before its added cycle, so a
 *                line raised in its cycle 1 waits one more instruction: the core's sample
 *                point is one constant per ISA (T2; REDESIGN 23.18);
 *   bbr-reread   the second read of the zero page the table gives BBR and BBS in cycle 3
 *                (the documentation's listing of the mode is not established);
 *   wai-stp      WAI's and STP's cycles on the W65C02S: 3 in the table (its opcode
 *                matrix), 2 in the cost table and its second transcription
 *                (cycles_6502_manual.inc): which is right is for the owner.
 * Each must still be seen, as the kind of disagreement it is, or the test fails. What the
 * table does not give is checked on its own: every instruction retires, and an NMOS
 * read-modify-write writes back the byte it read.
 * Fetches (opcode, operand, the branch's and the implied instructions' reads of the code
 * stream, a 65C02's rereads of an instruction byte) are not accesses on either side
 * (REDESIGN 23.3): no exception needed, none compared.
 *
 *   4. Stalls and steals (REDESIGN 23.4, stage T5): every opcode of every model, a few
 *      states, with every access stalling a cycle (busram.h), then with a steal of 2 or 3
 *      cycles armed at each cycle of the instruction (uam_hart_steal), and the sample point
 *      with a steal early and late: I = J = C, R = I but for the accepted exceptions (the
 *      reference mode's own reads take no stall); by hand, where a steal lands on a
 *      read-modify-write's dummy cycle and write (the NMOS and the R65C02 halting on read
 *      cycles only, the W65C02S on any) and on an indexed read's dummy read; generated
 *      sequences with stalls and the memory's DMA (its timer, and a write of the handler's)
 *      as in part 3, cut and restored; an interrupt's entry (IRQ, NMI, WAI woken) held at the
 *      time limit where its stalled pushes and vector reads would not fit (REDESIGN 23.18,
 *      irq-entry-past), cut at every cycle and run on, on every executor and model; a
 *      steal inside a stall (LDA, INC and STA abs from a stalling device): where the line
 *      is still seen at the boundary and where the accesses after it fall, pinned, and cut
 *      at every cycle (NMOS and W65C02S; every model with --long); a steal due at each cycle
 *      across an entry (IRQ, NMI, BRK, a reset, WAI woken) whose accesses stall, cut and
 *      restored, and across WAI's wake-up, with an entry and without, by hand, cut at every
 *      cycle; a hold for one line
 *      holding another at that boundary (IRQ and NMI, one late), as it stands.
 * `test_bus_6502 --long` runs many more states and sequences; `--bench` reports the
 * stepped interpreter's speed against the bus-timed interpreter's; `--seed N` another
 * seed; `--image FILE [--model M] [--insns N]` runs a firmware image on 6502-test (bus=1)
 * on the four executors: I = J = C, the table's disagreements counted by kind.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "test_machine.h"
#include "uam/bus.h"
#include "uam/boards.h"
#include "uam/clock.h"
#include "uam/loader.h"
#include "uam/isa/m6502.h"
#include "uam/snapshot.h"
#include "uam/stepped.h"
#include "uam/world.h"

#include "../../isa/m6502/m6502.h"
#include "bus_calls.h"
#include "bus_table_6502.h"
#include "busram.h"
#include "test_boards.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            if (n_failed < 60) {                                           \
                fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);       \
                fprintf(stderr, __VA_ARGS__);                              \
                fputc('\n', stderr);                                       \
            }                                                              \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

typedef enum { MD_NMOS, MD_2A03, MD_W65, MD_R65, N_MODELS } model_id;
static const uam_m6502_config *const model_cfg[N_MODELS] = {
    &uam_m6502_nmos, &uam_m6502_2a03, &uam_m6502_w65c02, &uam_m6502_r65c02,
};
static const char *const model_name[N_MODELS] = { "nmos", "2a03", "w65c02", "r65c02" };

typedef enum { EX_I, EX_J, EX_R, EX_C, N_EX } exec_id;
static const char exec_letter[N_EX] = { 'I', 'J', 'R', 'C' };

/* ---- the accepted exceptions ---------------------------------------------------------- */

enum { XC_STACK, XC_BRANCH, XC_BBR, XC_WAI, N_XC };
static const char *const xc_name[N_XC] = { "stack-at-S", "branch-poll", "bbr-reread", "wai-stp" };
static uint64_t xc_seen[N_XC];
static unsigned xc_kind_seen[N_XC];   /* the kinds of disagreement each was seen as */
/* the kind each must be seen as (the stepped interpreter still compares that) */
static const unsigned xc_kind[N_XC] = { 1u << UAM_SD_TABLE_ONLY, 1u << UAM_SD_SAMPLE, 1u << UAM_SD_TABLE_ONLY,
                                        1u << UAM_SD_CYCLES };

static bool is_branch(model_id md, uint8_t op)
{
    return (op & 0x1F) == 0x10 || (md >= MD_W65 && op == 0x80);
}

/* Which accepted exception a disagreement is (-1: none). */
static int accept(model_id md, uint8_t op, const uam_stepped_diff *d)
{
    const bool cmos = md >= MD_W65;
    switch (d->kind) {
    case UAM_SD_TABLE_ONLY:
        if (d->what == BT_STACK && d->cycle == 2 && !d->write
            && (op == 0x68 || op == 0x28 || op == 0x60 || op == 0x40 || op == 0x20
                || (cmos && (op == 0xFA || op == 0x7A))))
            return XC_STACK;
        if (cmos && (op & 0x0F) == 0x0F && d->what == BT_ZP && d->cycle == 3 && !d->write)
            return XC_BBR;
        return -1;
    case UAM_SD_SAMPLE:   /* (WAI's and STP's poll follows from their count) */
        if (md == MD_W65 && (op == 0xCB || op == 0xDB))
            return XC_WAI;
        return is_branch(md, op) ? XC_BRANCH : -1;
    case UAM_SD_CYCLES:
        return md == MD_W65 && (op == 0xCB || op == 0xDB) && d->cycle == 3 && d->ir == 2 ? XC_WAI : -1;
    default:
        return -1;
    }
}

/* ---- the rig -------------------------------------------------------------------------- */

#define CODE_BASE 0x1000u
#define CODE_SIZE 0x1000u
#define LINE_AT   0x02FFu
#define HANDLER   0x1700u
#define DMA_AT    0x02FEu   /* T5: a write there steals its value's cycles (g_dma) */
#define MAX_DIFF  256

/* Stalls and steals (T5, REDESIGN 23.4): rig_make makes both memories stall each access
 * g_stall cycles and, with g_dma, the low one a DMA-like master (a write at DMA_AT, its
 * steal timer). case_steal_n: run_case and run_sample arm a steal of so many cycles from
 * cycle case_steal_k of the instruction (uam_hart_steal), as a device would. */
static uint64_t g_stall, case_steal_k, case_steal_n;
static bool g_dma;
static bool g_nmi;   /* the high device's line on NMI too (test_irq_entry_held) */
/* test_irq_entry_held: g_one, the low device alone stalling, mirrored at 0xF000 over the
 * vectors (the high one mapped to 0xEFFF), so that an entry's every access stalls in one
 * device and the allowance is one stall; g_reset, the high device's line requests a reset
 * of the hart (the machine's "reset" brick, its input "cpu"), counted as an entry. */
static bool g_one, g_reset;

/* With g_calls, an instrument answers the rig's calls (bus_calls.h), and the generated programs
 * have some; with g_calls_plain every one, charging g_calls_charge. */
static bool g_calls, g_calls_plain, g_calls_raise;   /* (raise: and driving the line) */
static uint32_t g_calls_charge;
static uint64_t calls_answered, calls_declined;
#define SEQ_AT    0x1400u   /* the generated sequences */
#define CALL_MARK 0x02F0u   /* the handler's bytes */

typedef struct rig {
    uam_machine *m;
    uam_hart    *h;
    uam_device  *lo, *hi;   /* 0x0000-0x0FFF, 0x2000-0xFFFF */
    model_id     md;
    exec_id      ex;
    uam_stepped_diff diff[MAX_DIFF];
    uint8_t      diff_op[MAX_DIFF];   /* the opcode then (a sequence may write over its code later) */
    unsigned     n_diff;
    uint64_t     irq_icount, n_irq;
    bus_calls    calls;
} rig;

static uint8_t mem_of(rig *g, uint32_t a);

static void on_diff(rig *g, const uam_stepped_diff *d)
{
    if (g->n_diff < MAX_DIFF)
        g->diff_op[g->n_diff] = mem_of(g, (uint32_t)d->pc), g->diff[g->n_diff++] = *d;
}

/* The interrupts taken, in order (test_hold_every_line): their lines and instruction. */
static uint64_t g_took_lines[8], g_took_ic[8];
static unsigned g_took_n;

static uam_hook_action on_irq(rig *g, const uam_interrupt *irq)
{
    if (g_took_n < 8) {
        g_took_lines[g_took_n] = irq ? irq->lines : 0;
        g_took_ic[g_took_n++] = uam_hart_icount(g->h);
    }
    if (!g->n_irq++)
        g->irq_icount = uam_hart_icount(g->h);
    return UAM_HOOK_CONTINUE;
}

static void rig_free(rig *g)
{
    tm_free(g->m);
    g->m = NULL;
}

static rig *cur_rig[N_EX];
static void diff_to_cur(void *ctx, const uam_stepped_diff *d) { on_diff(cur_rig[(uintptr_t)ctx], d); }
static uam_hook_action irq_to_cur(void *ctx, uam_cpu *cpu, const uam_interrupt *irq)
{
    (void)cpu;
    return on_irq(cur_rig[(uintptr_t)ctx], irq);
}

static void reset_to_cur(uam_machine *m, uam_reset_kind kind, uam_brick *domain, void *ctx)
{
    (void)m;
    (void)kind;
    (void)domain;
    (void)on_irq(cur_rig[(uintptr_t)ctx], NULL);
}

/* A rig whose callbacks reach it wherever it is kept (cur_rig[slot]). */
static void rig_make(rig *g, model_id md, exec_id ex, unsigned slot)
{
    *g = (rig){ .md = md, .ex = ex, .irq_icount = UINT64_MAX };
    cur_rig[slot] = g;
    g->m = tm_new(&uam_isa_m6502);
    if (!g->m)
        exit(1);
    g->h = uam_machine_hart(g->m, 0);
    CHECK(uam_m6502_configure(g->h, model_cfg[md]) == UAM_OK, "configure");
    uam_clock *root = uam_machine_clock(g->m);
    CHECK(uam_clock_set_hz(root, 1000000) == UAM_OK, "the clock");
    uam_clock *hc = uam_cycle_clock(g->m, "hart0.clock", root, 1, 1);
    CHECK(hc && uam_hart_set_clock(g->h, hc) == UAM_OK && uam_hart_set_unit_cost(g->h, false) == UAM_OK
          && uam_hart_set_bus_timing(g->h, true) == UAM_OK, "a bus-timed hart on a cycle clock");
    if (ex == EX_R || ex == EX_C)
        CHECK(uam_hart_set_stepped(g->h, &bus_table_6502, ex == EX_R ? UAM_STEPPED_REFERENCE : UAM_STEPPED_CHECK,
                                   diff_to_cur, (void *)(uintptr_t)slot) == UAM_OK, "stepped");
    uam_space *sp = uam_machine_space(g->m);
    CHECK(uam_space_map_ram(sp, "code", CODE_BASE, CODE_SIZE) == UAM_OK, "code RAM");
    g->lo = test_busram_create(g->m, "lo", 0x0000, 0x1000);
    g->hi = test_busram_create(g->m, "hi", 0x2000, 0xE000);
    CHECK(g->lo && g->hi && uam_space_map_device(sp, g->lo, 0x0000, 0x1000, NULL) == UAM_OK
          && uam_space_map_device(sp, g->hi, 0x2000, g_one ? 0xD000 : 0xE000, NULL) == UAM_OK
          && (!g_one || uam_space_map_device(sp, g->lo, 0xF000, 0x1000, NULL) == UAM_OK)
          && uam_device_set_clock(g->lo, hc) == UAM_OK && uam_device_set_clock(g->hi, hc) == UAM_OK
          && uam_wire_named(g->m, "lo:irq", "hart0:irq1") == UAM_OK, "the memory devices");
    test_busram_set_line_at(g->lo, LINE_AT);
    if (g_nmi)
        CHECK(uam_wire_named(g->m, "hi:irq", "hart0:nmi") == UAM_OK, "the NMI");
    if (g_reset)
        CHECK(uam_machine_resets(g->m) && uam_wire_named(g->m, "hi:irq", "reset:cpu") == UAM_OK, "the reset");
    if (g_stall)
        CHECK(test_busram_set_stall(g->lo, g_stall) == UAM_OK
                  && (g_one || test_busram_set_stall(g->hi, g_stall) == UAM_OK), "the stalls");
    if (g_dma)
        CHECK(test_busram_set_dma(g->lo, g->h, DMA_AT, 7) == UAM_OK, "the DMA");
    if (g_calls) {
        g->calls = (bus_calls){ .m = g->m, .acc = "a", .acc_mask = 0xFF, .line_at = LINE_AT, .mark = CALL_MARK, .elsewhere = SEQ_AT,
                                .plain = g_calls_plain, .raise = g_calls_raise, .charge = g_calls_charge };
        CHECK(bus_calls_place(&g->calls), "the instrument");
    }
    tm_seal_at(g->m, CODE_BASE);
    if (ex == EX_J)
        CHECK(uam_machine_set_jit(g->m, true), "the JIT");
    if (ex == EX_R || ex == EX_C)
        CHECK(!uam_machine_set_jit(g->m, true), "a stepped hart refuses the JIT");
    uam_hart_add_irq_hook(g->h, irq_to_cur, (void *)(uintptr_t)slot);
    if (g_reset)
        uam_machine_add_reset_hook(g->m, reset_to_cur, (void *)(uintptr_t)slot);
}

/* ---- memory and logs ------------------------------------------------------------------ */

static uint8_t mem_of(rig *g, uint32_t a)
{
    if (a < 0x1000)
        return test_busram_bytes(g->lo)[a];
    if (g_one && a >= 0xF000)
        return test_busram_bytes(g->lo)[a - 0xF000];
    if (a >= 0x2000)
        return test_busram_bytes(g->hi)[a - 0x2000];
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(g->m), a, 1, UAM_ACC_LE | UAM_ACC_DEBUG, &v);
    return (uint8_t)v;
}

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * UINT64_C(0x100000001b3);
    return h;
}

static uint64_t words(uint64_t h, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, p + i, 8);
        h = (h ^ w) * UINT64_C(0x9e3779b97f4a7c15);
        h ^= h >> 29;
    }
    return h;
}

static uint64_t mem_hash(rig *g)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    h = words(h, test_busram_bytes(g->lo), 0x1000);
    h = words(h, test_busram_bytes(g->hi), 0xE000);
    uam_bus *bus = uam_machine_bus(g->m);
    for (unsigned i = 0; i < CODE_SIZE; i += 8) {
        uint64_t v = 0;
        uam_bus_read(bus, CODE_BASE + i, 8, UAM_ACC_LE | UAM_ACC_DEBUG, &v);
        h = (h ^ v) * UINT64_C(0x9e3779b97f4a7c15);
        h ^= h >> 29;
    }
    return h;
}

typedef struct ent { uint64_t t; uint32_t addr; uint8_t v; uint8_t w; } ent;

static int ent_cmp(const void *a, const void *b)
{
    const ent *x = a, *y = b;
    if (x->t != y->t) return x->t < y->t ? -1 : 1;
    if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
    return (int)x->w - (int)y->w;
}

/* Both devices' logs, merged by time (times relative to t0). */
static size_t gather(rig *g, ent *out, size_t max, uint64_t t0)
{
    size_t n = 0;
    uam_device *d[2] = { g->lo, g->hi };
    for (int k = 0; k < 2; k++) {
        size_t m;
        const test_busram_entry *e = test_busram_log(d[k], &m, NULL);
        for (size_t i = 0; i < m && n < max; i++)
            out[n++] = (ent){ e[i].time - t0, e[i].addr, e[i].value, e[i].write };
    }
    qsort(out, n, sizeof *out, ent_cmp);
    return n;
}

static void clear_logs(rig *g)
{
    test_busram_clear(g->lo);
    test_busram_clear(g->hi);
    g->n_diff = 0;
    g->n_irq = 0;
    g->irq_icount = UINT64_MAX;
}

static void load_code(rig *g, uint16_t at, const uint8_t *b, size_t n)
{
    uam_bus_load_bytes(uam_machine_bus(g->m), at, b, n);
    uam_hart_flush(g->h);   /* (a load is no guest write: the translations of the code go here) */
}

/* ---- deterministic random numbers ------------------------------------------------------ */

static uint64_t rng_state;
static uint64_t rnd(void)
{
    uint64_t z = (rng_state += UINT64_C(0x9e3779b97f4a7c15));
    z = (z ^ (z >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94d049bb133111eb);
    return z ^ (z >> 31);
}
static unsigned rn(unsigned n) { return (unsigned)(rnd() % n); }
static uint8_t pick8(void)
{
    static const uint8_t v[] = { 0x00, 0x01, 0x10, 0x7F, 0x80, 0xF0, 0xFE, 0xFF };
    return rn(3) ? v[rn(sizeof v)] : (uint8_t)rnd();
}

/* ---- 1 and 2: one instruction ---------------------------------------------------------- */

#define MAX_ENT 64

typedef struct outcome {
    uint64_t cycles, icount, irq_at;
    uint64_t regs[6];
    uint64_t mem;
    size_t   n;
    ent      log[MAX_ENT];
} outcome;

static const char *const reg_names[6] = { "a", "x", "y", "sp", "p", "pc" };

/* A state: registers, the instruction at pc, and memory (the pattern, written into both
 * memories of every rig before each case: the bytes a case changed are put back). */
typedef struct state {
    uint8_t  a, x, y, s, p;
    uint16_t pc;
    uint8_t  code[3];
} state;

static uint8_t pattern[0x10000];

static void restore_memory(rig *g)
{
    memcpy(test_busram_bytes(g->lo), pattern, 0x1000);
    memcpy(test_busram_bytes(g->hi), pattern + 0x2000, 0xE000);
    if (g_one)   /* the vectors, in the low device's mirror */
        memcpy(test_busram_bytes(g->lo) + 0xFF0, pattern + 0xFFF0, 0x10);
}

static void set_state(rig *g, const state *s)
{
    uam_machine_reset(g->m, CODE_BASE);
    restore_memory(g);
    /* the code RAM all NOPs again: the 8-byte runs that are not */
    static const uint8_t nop[8] = { 0xEA, 0xEA, 0xEA, 0xEA, 0xEA, 0xEA, 0xEA, 0xEA };
    uam_bus *bus = uam_machine_bus(g->m);
    for (unsigned i = 0; i < CODE_SIZE; i += 8) {
        uint64_t v = 0;
        uam_bus_read(bus, CODE_BASE + i, 8, UAM_ACC_LE | UAM_ACC_DEBUG, &v);
        if (v != UINT64_C(0xEAEAEAEAEAEAEAEA))
            uam_bus_load_bytes(bus, CODE_BASE + i, nop, 8);
    }
    load_code(g, s->pc, s->code, 3);
    uam_hart_reg_write(g->h, "a", s->a);
    uam_hart_reg_write(g->h, "x", s->x);
    uam_hart_reg_write(g->h, "y", s->y);
    uam_hart_reg_write(g->h, "sp", s->s);
    uam_hart_reg_write(g->h, "p", s->p);
    uam_hart_set_pc(g->h, s->pc);
    clear_logs(g);
}

static void outcome_of(rig *g, outcome *o, uint64_t c0, uint64_t i0)
{
    o->cycles = uam_hart_cycles(g->h) - c0;
    o->icount = uam_hart_icount(g->h) - i0;
    o->irq_at = g->irq_icount == UINT64_MAX ? UINT64_MAX : g->irq_icount - i0;
    for (int k = 0; k < 6; k++)
        uam_hart_reg_read(g->h, reg_names[k], &o->regs[k]);
    o->mem = mem_hash(g);
    o->n = gather(g, o->log, MAX_ENT, c0);
}

/* R's log less the reads the accepted exceptions name (a table-only read the executor
 * made at its cycle). */
static void drop_accepted(rig *g, outcome *o, uint64_t c0)
{
    for (unsigned i = 0; i < g->n_diff; i++) {
        const uam_stepped_diff *d = &g->diff[i];
        if (d->kind != UAM_SD_TABLE_ONLY || accept(g->md, mem_of(g, (uint32_t)d->pc), d) < 0)
            continue;
        const uint64_t t = d->start + d->moved - c0 + (uint64_t)d->cycle;
        bool made = false;
        for (size_t k = 0; k < o->n && !made; k++)
            if (o->log[k].t == t && o->log[k].addr == (uint32_t)d->addr && !o->log[k].w) {
                memmove(&o->log[k], &o->log[k + 1], (o->n - k - 1) * sizeof o->log[0]);
                o->n--;
                made = true;
            }
        CHECK(made, "the reference mode made the table's read of %04llx at cycle %d", ULL(d->addr), d->cycle);
    }
}

static bool same_log(const outcome *a, const outcome *b)
{
    if (a->n != b->n)
        return false;
    for (size_t i = 0; i < a->n; i++)
        if (ent_cmp(&a->log[i], &b->log[i]) || a->log[i].v != b->log[i].v)
            return false;
    return true;
}

static void print_log(const char *who, const outcome *o)
{
    fprintf(stderr, "    %s: %llu cycles, irq at %lld:", who, ULL(o->cycles),
            o->irq_at == UINT64_MAX ? -1LL : (long long)o->irq_at);
    for (size_t i = 0; i < o->n; i++)
        fprintf(stderr, " %c%04x=%02x@%llu", o->log[i].w ? 'W' : 'R', o->log[i].addr, o->log[i].v,
                ULL(o->log[i].t));
    fputc('\n', stderr);
}

static unsigned unaccepted_report;
static bool quiet_diffs;   /* (a sequence's: told once it is known to be judged) */

/* Every disagreement the stepped rig reported is accepted; counted by name. */
static bool diffs_ok(rig *g, int op_or_mem, const char *what)
{
    bool ok = true;
    for (unsigned i = 0; i < g->n_diff; i++) {
        const uam_stepped_diff *d = &g->diff[i];
        const uint8_t op = op_or_mem >= 0 ? (uint8_t)op_or_mem : g->diff_op[i];
        const int x = accept(g->md, op, d);
        if (x >= 0) {
            xc_seen[x]++;
            xc_kind_seen[x] |= 1u << d->kind;
            continue;
        }
        ok = false;
        if (!quiet_diffs && unaccepted_report++ < 40)
            fprintf(stderr, "    %s on %s (%c): op %02x at %04llx: disagreement kind %u what %u %s cycle %d "
                    "ir %d addr %04llx\n", what, model_name[g->md], exec_letter[g->ex], op, ULL(d->pc),
                    d->kind, d->what, d->write ? "W" : "R", d->cycle, d->ir, ULL(d->addr));
    }
    return ok;
}

static unsigned n_cases_short = 8, n_cases;
static uint64_t cases_run, sample_runs;
static bool long_mode_g;
static uint32_t cyc_seen[N_MODELS][256];   /* the counts an opcode took, by bit */

/* One state on the four executors, one instruction: the comparison of part 1. */
static unsigned run_case(rig *r, const state *s, model_id md)
{
    outcome o[N_EX];
    const uint8_t op = s->code[0];
    char what[64];
    snprintf(what, sizeof what, "op %02x at %04x x=%02x y=%02x p=%02x", op, s->pc, s->x, s->y, s->p);
    for (int e = 0; e < N_EX; e++) {
        set_state(&r[e], s);
        const uint64_t c0 = uam_hart_cycles(r[e].h), i0 = uam_hart_icount(r[e].h);
        if (case_steal_n)
            CHECK(uam_hart_steal(r[e].h, c0 + case_steal_k, case_steal_n) == UAM_OK, "the steal");
        uam_machine_run(r[e].m, 1);
        outcome_of(&r[e], &o[e], c0, i0);
        if (e == EX_R)
            drop_accepted(&r[e], &o[e], c0);
    }
    cases_run++;
    /* the values the table does not give: an NMOS read-modify-write writes back what it read
     * (read at k, the same byte written at k + 1, the result at k + 2) */
    for (size_t i = 0; md <= MD_2A03 && i + 2 < o[EX_I].n; i++) {
        const ent *r0 = &o[EX_I].log[i], *w1 = &o[EX_I].log[i + 1], *w2 = &o[EX_I].log[i + 2];
        if (!r0->w && w1->w && w2->w && r0->addr == w1->addr && w1->addr == w2->addr && w1->t == r0->t + 1
            && w2->t == w1->t + 1)
            CHECK(w1->v == r0->v, "%s on %s: the byte read written back (%02x, %02x)", what, model_name[md], r0->v,
                  w1->v);
    }
    if (case_steal_n)
        snprintf(what + strlen(what), sizeof what - strlen(what), " steal %llu@%llu", ULL(case_steal_n),
                 ULL(case_steal_k));
    else if (g_stall)
        snprintf(what + strlen(what), sizeof what - strlen(what), " stall %llu", ULL(g_stall));
    CHECK(o[EX_I].icount == 1 && o[EX_I].cycles > 0, "%s on %s: the instruction retired (%llu, %llu cycles)", what,
          model_name[md], ULL(o[EX_I].icount), ULL(o[EX_I].cycles));
    for (int e = EX_J; e < N_EX; e++) {
        const bool log = same_log(&o[EX_I], &o[e]);
        const bool st = o[EX_I].cycles == o[e].cycles && o[EX_I].icount == o[e].icount
                        && !memcmp(o[EX_I].regs, o[e].regs, sizeof o[e].regs) && o[EX_I].mem == o[e].mem;
        CHECK(log && st, "%s on %s: %c %s I", what, model_name[md], exec_letter[e],
              !log ? "makes other accesses than" : "ends in another state than");
        if (!(log && st) && n_failed < 30) {
            print_log("I", &o[EX_I]);
            print_log(e == EX_J ? "J" : e == EX_R ? "R" : "C", &o[e]);
        }
    }
    CHECK(diffs_ok(&r[EX_R], -1, what) && diffs_ok(&r[EX_C], -1, what),
          "%s on %s: every disagreement of the table and the IR accepted", what, model_name[md]);
    return (unsigned)o[EX_I].cycles;
}

/* Part 2: a line raised at cycle k of the instruction (the device's timer), I clear; the
 * instruction count at which the interrupt is taken. */
static void run_sample(rig *r, const state *s0, model_id md, unsigned n_cyc)
{
    state s = *s0;
    s.p &= (uint8_t)~0x04;
    const uint8_t op = s.code[0];
    for (unsigned k = 0; k <= n_cyc; k++) {
        outcome o[N_EX];
        for (int e = 0; e < N_EX; e++) {
            set_state(&r[e], &s);
            /* the handler: lower the line, return */
            static const uint8_t h[] = { 0xA9, 0x00, 0x8D, LINE_AT & 0xFF, LINE_AT >> 8, 0x40 };
            load_code(&r[e], HANDLER, h, sizeof h);
            const uint64_t c0 = uam_hart_cycles(r[e].h), i0 = uam_hart_icount(r[e].h);
            test_busram_raise_at(r[e].lo, c0 + k);
            if (case_steal_n)
                CHECK(uam_hart_steal(r[e].h, c0 + case_steal_k, case_steal_n) == UAM_OK, "the steal");
            uam_machine_run(r[e].m, 3);
            outcome_of(&r[e], &o[e], c0, i0);
            if (e == EX_R)
                drop_accepted(&r[e], &o[e], c0);
        }
        sample_runs++;
        char what[80];
        snprintf(what, sizeof what, "op %02x at %04x p=%02x, the line raised at cycle %u%s", op, s.pc, s.p, k,
                 case_steal_n ? ", a steal" : g_stall ? ", stalls" : "");
        bool branch_poll = false;
        for (unsigned i = 0; i < r[EX_R].n_diff; i++)
            branch_poll |= r[EX_R].diff[i].kind == UAM_SD_SAMPLE && accept(md, mem_of(&r[EX_R], (uint32_t)r[EX_R].diff[i].pc), &r[EX_R].diff[i]) == XC_BRANCH;
        for (int e = EX_J; e < N_EX; e++) {
            if (e == EX_R && branch_poll) {
                /* the processor's poll: one instruction later than the core's */
                CHECK(o[EX_R].irq_at == UINT64_MAX || o[EX_I].irq_at == UINT64_MAX
                      || o[EX_R].irq_at == o[EX_I].irq_at + 1,
                      "%s on %s: R takes the interrupt one instruction after I (%lld, %lld)", what,
                      model_name[md], (long long)o[EX_R].irq_at, (long long)o[EX_I].irq_at);
                continue;
            }
            const bool same = o[EX_I].irq_at == o[e].irq_at && same_log(&o[EX_I], &o[e])
                              && !memcmp(o[EX_I].regs, o[e].regs, sizeof o[e].regs) && o[EX_I].mem == o[e].mem;
            CHECK(same, "%s on %s: %c takes the interrupt as I does (%lld, %lld)", what, model_name[md],
                  exec_letter[e], (long long)o[e].irq_at, (long long)o[EX_I].irq_at);
            if (!same && n_failed < 30) {
                print_log("I", &o[EX_I]);
                print_log("other", &o[e]);
            }
        }
        CHECK(diffs_ok(&r[EX_R], -1, what) && diffs_ok(&r[EX_C], -1, what),
              "%s on %s: every disagreement accepted", what, model_name[md]);
    }
}

static void fill_pattern(uint64_t seed)
{
    rng_state = seed;
    for (unsigned i = 0; i < 0x10000; i++)
        pattern[i] = (uint8_t)rnd();
    pattern[0xFFFE] = HANDLER & 0xFF;
    pattern[0xFFFF] = HANDLER >> 8;
    pattern[0xFFFA] = HANDLER & 0xFF;
    pattern[0xFFFB] = HANDLER >> 8;
    pattern[LINE_AT] = 0;
}

static void test_opcodes(uint64_t seed)
{
    for (unsigned md = 0; md < N_MODELS; md++) {
        rig r[N_EX];
        for (int e = 0; e < N_EX; e++)
            rig_make(&r[e], (model_id)md, (exec_id)e, (unsigned)e);
        for (unsigned op = 0; op < 256; op++) {
            rng_state = seed ^ (md * 0x10000 + op * 0x100);
            unsigned max_cyc = 0;
            for (unsigned c = 0; c < n_cases; c++) {
                static const uint16_t at[] = { 0x1500, 0x1580, 0x15FD, 0x1640 };
                state s = { .pc = at[c % 4], .code = { (uint8_t)op } };   /* a draw a statement */
                s.a = (uint8_t)rnd();
                s.x = pick8();
                s.y = pick8();
                s.s = (uint8_t)rnd();
                s.p = (uint8_t)(rnd() | 0x04);
                s.code[1] = pick8();
                s.code[2] = (uint8_t)rnd();
                if (c % 3 == 0)   /* the operand's page in the memory devices, at its end */
                    s.code[2] = (uint8_t)(0x08 + rn(0xF0));
                if (c < 4) {
                    /* the first four: every flag set (and decimal) or clear, so that every
                     * branch is taken in two of them and not in the others, to its page
                     * (c 0, 1) and to the next (c 2, 3); index registers and operands that
                     * cross a page (the indexed modes) */
                    s.p = c & 1 ? 0xCF : 0x04;
                    s.pc = c < 2 ? 0x1500 : 0x15F0;
                    s.x = s.y = 0xFF;
                    s.code[1] = c < 2 ? 0x10 : 0x30;
                    s.code[2] = c < 2 ? 0x41 : 0x1A;
                    if (!is_branch((model_id)md, (uint8_t)op) && (c & 1))
                        s.code[1] = 0xFF;   /* a pointer at a page's end (JMP (abs), (zp),Y) */
                }
                cyc_seen[md][op] |= 1u << (run_case(r, &s, (model_id)md) & 31);
                if (c < (long_mode_g ? 16u : 2u)) {
                    /* the sample point from the first few states */
                    outcome probe;
                    set_state(&r[EX_I], &s);
                    const uint64_t c0 = uam_hart_cycles(r[EX_I].h), i0 = uam_hart_icount(r[EX_I].h);
                    uam_machine_run(r[EX_I].m, 1);
                    outcome_of(&r[EX_I], &probe, c0, i0);
                    max_cyc = (unsigned)probe.cycles;
                    run_sample(r, &s, (model_id)md, max_cyc);
                }
            }
        }
        for (int e = 0; e < N_EX; e++)
            rig_free(&r[e]);
        /* every branch's three cases (BRA's two) and an indexed read's two seen */
        for (unsigned op = 0; op < 256; op++) {
            const unsigned k = (unsigned)__builtin_popcount(cyc_seen[md][op]);
            if (is_branch((model_id)md, (uint8_t)op))
                CHECK(k >= (op == 0x80 ? 2u : 3u), "op %02x on %s: a branch's cases (%u counts)", op, model_name[md], k);
            if (op == 0xBD || op == 0xB9 || op == 0xB1 || op == 0x7D)
                CHECK(k >= 2, "op %02x on %s: a crossing and not (%u counts)", op, model_name[md], k);
            if (md >= MD_W65 && (op == 0x69 || op == 0xE9))
                CHECK(k >= 2, "op %02x on %s: decimal mode and not (%u counts)", op, model_name[md], k);
        }
    }
}

/* ---- 3: generated sequences -------------------------------------------------------------- */

static bool safe_op(model_id md, uint8_t op)
{
    const bool cmos = md >= MD_W65;
    switch (op) {
    case 0x00: case 0x20: case 0x40: case 0x60: case 0x4C: case 0x6C:
    case 0x78: case 0x28:   /* (SEI and PLP: the interrupts stay on) */
        return false;
    case 0x7C:
        return !cmos;
    case 0xCB: case 0xDB:
        return md != MD_W65;
    default:
        break;
    }
    if (!cmos && (op & 0x1F) == 0x12)   /* the JAMs (02 12 .. F2, and 22 32 ..) */
        return false;
    if (!cmos && (op == 0x02 || op == 0x22 || op == 0x42 || op == 0x62))
        return false;
    return true;
}

#define SEQ_END 0x1680u

/* A sequence: random safe instructions with operands, branches forward a few bytes, then a
 * jump back to its start; the handler at HANDLER lowers the line and returns. */
static size_t gen_sequence(model_id md, uint8_t *code, size_t max)
{
    const uam_m6502_config *cfg = model_cfg[md];
    size_t n = 0;
    while (n + 12 < max) {
        uint8_t op;
        if (g_calls && !rn(8)) {   /* BRK and its signature */
            static const uint8_t sig[8] = { 0xEA, 0x18, 0x38, 0xD8, 0xE8, 0xC8, 0x88, 0xCA };   /* (a branch lands on it) */
            code[n++] = 0x00;
            code[n++] = sig[rn(8)];
        }
        do
            op = (uint8_t)rnd();
        while (!safe_op(md, op));
        const unsigned len = m6502_insn_len(cfg, op);
        code[n] = op;
        code[n + 1] = pick8();
        code[n + 2] = (uint8_t)(rn(4) ? 0x08 + rn(0xF8) : rn(4));   /* away from the code */
        if (is_branch(md, op))
            code[n + 1] = (uint8_t)rn(6);
        if (md >= MD_W65 && (op & 0x0F) == 0x0F)
            code[n + 2] = (uint8_t)rn(6);
        n += len;
    }
    for (int k = 0; k < 4; k++) {   /* the loop back (repeated: a branch lands on one) */
        code[n++] = 0x4C;
        code[n++] = SEQ_AT & 0xFF;
        code[n++] = SEQ_AT >> 8;
    }
    return n;
}

typedef struct seq_end {
    uint64_t digest, logs, n, cycles, icount, irqs;
} seq_end;

static seq_end end_of(rig *g)
{
    seq_end e = { .cycles = uam_hart_cycles(g->h), .icount = uam_hart_icount(g->h) };
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(g->m, &s) == UAM_OK, "a snapshot at the end");
    e.digest = s ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    uam_device *d[2] = { g->lo, g->hi };
    for (int k = 0; k < 2; k++) {
        size_t m;
        uint64_t total;
        const test_busram_entry *l = test_busram_log(d[k], &m, &total);
        for (size_t i = 0; i < m; i++) {
            const uint64_t f[4] = { l[i].time, l[i].addr, l[i].value, l[i].write };
            h = fnv(h, f, sizeof f);
        }
        e.n += total;
    }
    e.logs = h;
    e.irqs = g->n_irq;
    return e;
}

static bool seq_same(const seq_end *a, const seq_end *b)
{
    return a->digest == b->digest && a->logs == b->logs && a->n == b->n && a->cycles == b->cycles
           && a->icount == b->icount;
}

static uint8_t seq_code[SEQ_END - SEQ_AT];
static size_t seq_len;
static uint64_t seq_period, seq_first;
static uint8_t seq_regs[5];

static void seq_setup(rig *g)
{
    uam_machine_reset(g->m, SEQ_AT);
    restore_memory(g);
    load_code(g, SEQ_AT, seq_code, seq_len);
    static const uint8_t h[] = { 0x48, 0xA9, 0x00, 0x8D, LINE_AT & 0xFF, LINE_AT >> 8, 0x68, 0x40 };
    /* with the DMA: the handler starts a transfer of 3 cycles too */
    static const uint8_t hd[] = { 0x48, 0xA9, 0x00, 0x8D, LINE_AT & 0xFF, LINE_AT >> 8, 0xA9, 0x03,
                                  0x8D, DMA_AT & 0xFF, DMA_AT >> 8, 0x68, 0x40 };
    if (g_dma)
        load_code(g, HANDLER, hd, sizeof hd);
    else
        load_code(g, HANDLER, h, sizeof h);
    uam_hart_reg_write(g->h, "a", seq_regs[0]);
    uam_hart_reg_write(g->h, "x", seq_regs[1]);
    uam_hart_reg_write(g->h, "y", seq_regs[2]);
    uam_hart_reg_write(g->h, "sp", seq_regs[3]);
    uam_hart_reg_write(g->h, "p", seq_regs[4]);
    uam_hart_set_pc(g->h, SEQ_AT);
    clear_logs(g);
    test_busram_set_period(g->lo, uam_hart_cycles(g->h) + seq_first, seq_period);
    if (g_dma)   /* and steals of 2 cycles every 17 */
        test_busram_dma_every(g->lo, uam_hart_cycles(g->h) + seq_first / 2 + 3, 17, 2);
}

static uint64_t seqs_run, seq_cuts, seq_selfmod, seq_insns, seq_irqs;

static bool code_intact(rig *g)
{
    for (size_t i = 0; i < seq_len; i++)
        if (mem_of(g, SEQ_AT + (uint32_t)i) != seq_code[i])
            return false;
    return true;
}

static void test_sequences(uint64_t seed, unsigned per_model, uint64_t run_cycles)
{
    for (unsigned md = 0; md < N_MODELS; md++) {
        for (unsigned q = 0; q < per_model; q++) {
            rng_state = seed * 7919 + md * 1000003 + q;
            seq_len = gen_sequence((model_id)md, seq_code, 160 + rn(200));
            seq_period = 23 + rn(180);
            seq_first = 5 + rn(100);
            for (int k = 0; k < 5; k++)
                seq_regs[k] = (uint8_t)rnd();
            seq_regs[4] &= (uint8_t)~0x04;   /* interrupts on */
            seq_end whole[N_EX];
            bool intact = true, seq_diffs_ok[N_EX] = { true, true, true, true }, seq_forward[N_EX];
            for (int e = 0; e < N_EX; e++) {
                rig g;
                rig_make(&g, (model_id)md, (exec_id)e, 0);
                seq_setup(&g);
                const uint64_t t0 = uam_hart_cycles(g.h);
                uam_machine_set_max_time(g.m, t0 + run_cycles);
                uam_machine_run(g.m, 0);
                whole[e] = end_of(&g);
                intact &= code_intact(&g);
                seq_forward[e] = test_busram_backwards(g.lo) == 0 && test_busram_backwards(g.hi) == 0;
                if (e == EX_R || e == EX_C) {
                    uam_stepped_stats st;
                    uam_hart_stepped_stats(g.h, &st);
                    CHECK(test_busram_syncs(g.hi) >= st.cycles && st.cycles + st.answered * 1 >= whole[e].icount
                              && st.answered == g.calls.answered,
                          "sequence %u on %s (%c): the devices synced every cycle (%llu, %llu cycles stepped)", q,
                          model_name[md], exec_letter[e], ULL(test_busram_syncs(g.hi)), ULL(st.cycles));
                    /* (judged below, once the code is known to be intact) */
                    quiet_diffs = true;
                    seq_diffs_ok[e] = diffs_ok(&g, -1, "sequence");
                    quiet_diffs = false;
                }
                if (e == EX_I)
                    seq_insns += whole[e].icount;
                calls_answered += g.calls.answered;
                calls_declined += g.calls.declined;
                rig_free(&g);
            }
            if (!intact)   /* it wrote over its own code: judged as every other (code is tracked) */
                seq_selfmod++;
            CHECK(seq_diffs_ok[EX_R] && seq_diffs_ok[EX_C], "sequence %u on %s: every disagreement accepted", q,
                  model_name[md]);
            for (int e = 0; e < N_EX; e++)
                CHECK(seq_forward[e], "sequence %u on %s (%c): a sync's time never goes backwards", q, model_name[md],
                      exec_letter[e]);
            seqs_run++;
            seq_irqs += whole[EX_I].irqs;
            CHECK(seq_same(&whole[EX_I], &whole[EX_J]), "sequence %u on %s: J ends as I", q, model_name[md]);
            CHECK(seq_same(&whole[EX_I], &whole[EX_C]), "sequence %u on %s: C ends as I (%llu, %llu accesses)", q,
                  model_name[md], ULL(whole[EX_C].n), ULL(whole[EX_I].n));
            /* cuts: by the time limit, then a snapshot restored on a fresh machine, of the same
             * executor and of the other (I's on C, C's on I) */
            for (unsigned c = 0; c < 3; c++) {
                const uint64_t k = 1 + rn((unsigned)run_cycles - 1);
                static const exec_id pairs[][2] = { { EX_I, EX_I }, { EX_C, EX_C }, { EX_I, EX_C }, { EX_C, EX_I },
                                                    { EX_J, EX_C }, { EX_R, EX_R } };
                for (size_t p = 0; p < UAM_ARRAY_LEN(pairs); p++) {
                    const exec_id from = pairs[p][0], to = pairs[p][1];
                    rig a, b;
                    rig_make(&a, (model_id)md, from, 0);
                    seq_setup(&a);
                    const uint64_t t0 = uam_hart_cycles(a.h);
                    uam_machine_set_max_time(a.m, t0 + k);
                    uam_machine_run(a.m, 0);
                    CHECK(uam_hart_cycles(a.h) <= t0 + k, "cut at %llu: the hart not past it", ULL(k));
                    uam_snapshot *snap = NULL;
                    CHECK(uam_snapshot_take(a.m, &snap) == UAM_OK, "a snapshot at the cut");
                    const uint64_t irqs = a.n_irq;
                    if (from == to) {   /* run on from the cut: the whole run's end */
                        uam_machine_set_max_time(a.m, t0 + run_cycles);
                        uam_machine_run(a.m, 0);
                        seq_end e = end_of(&a);
                        CHECK(seq_same(&e, &whole[from]), "sequence %u on %s: cut at %llu on %c and run on: the "
                              "whole run's end", q, model_name[md], ULL(k), exec_letter[from]);
                    }
                    rig_free(&a);
                    rig_make(&b, (model_id)md, to, 1);
                    CHECK(snap && uam_snapshot_restore(b.m, snap) == UAM_OK, "restored");
                    b.n_irq = irqs;
                    uam_machine_set_max_time(b.m, t0 + run_cycles);
                    uam_machine_run(b.m, 0);
                    seq_end e = end_of(&b);
                    const seq_end *w = &whole[to];
                    CHECK(seq_same(&e, w), "sequence %u on %s: cut at %llu on %c, restored on %c: the whole run's end",
                          q, model_name[md], ULL(k), exec_letter[from], exec_letter[to]);
                    if (!seq_same(&e, w) && n_failed < 30)
                        fprintf(stderr, "    digest %llx/%llx logs %llx/%llx n %llu/%llu cycles %llu/%llu icount %llu/%llu\n",
                                ULL(e.digest), ULL(w->digest), ULL(e.logs), ULL(w->logs), ULL(e.n), ULL(w->n),
                                ULL(e.cycles), ULL(w->cycles), ULL(e.icount), ULL(w->icount));
                    uam_snapshot_free(snap);
                    rig_free(&b);
                    seq_cuts++;
                }
            }
        }
    }
}

/* ---- 4: stalls and steals (T5) -------------------------------------------------------- */

/* Every opcode of every model, a few states: with each access stalling a cycle; with a
 * steal of 2 or 3 cycles from each cycle of the instruction (on the NMOS and its kin taken
 * at a read cycle, a write's waiting for the next cycle that is none; on the W65C02S at any
 * cycle); the sample point with a steal before the poll and one after it. I = J = C, R = I
 * but for the accepted exceptions, as in parts 1 and 2. */
static uint64_t t5_cases, t5_samples;

static void test_stalls_steals(uint64_t seed)
{
    for (unsigned md = 0; md < N_MODELS; md++) {
        for (int pass = 0; pass < 3; pass++) {
            g_stall = pass == 0 ? 1 : pass == 2 ? 2 : 0;   /* (2: a steal inside a stall's cycles) */
            rig r[N_EX];
            for (int e = 0; e < N_EX; e++)
                rig_make(&r[e], (model_id)md, (exec_id)e, (unsigned)e);
            for (unsigned op = 0; op < 256; op++) {
                rng_state = seed ^ (md * 0x10000 + op * 0x100) ^ 0x7505;
                for (unsigned c = 0; c < (long_mode_g ? 8u : 2u); c++) {
                    static const uint16_t at[] = { 0x15F0, 0x1500, 0x15FD, 0x1640 };
                    state s = { .pc = at[c % 4], .code = { (uint8_t)op } };   /* a draw a statement */
                    s.a = (uint8_t)rnd();
                    s.x = c ? pick8() : 0xFF;
                    s.y = c ? pick8() : 0xFF;
                    s.s = (uint8_t)rnd();
                    s.p = (uint8_t)(rnd() | 0x04);
                    s.code[1] = c ? pick8() : 0x30;
                    s.code[2] = (uint8_t)(0x08 + rn(0xF0));
                    if (pass == 2) {   /* stalls and a steal: the poll, the steal in a stall */
                        if (c)
                            continue;
                        case_steal_n = 0;
                        const unsigned n = run_case(r, &s, (model_id)md);
                        for (unsigned k = 2; k + 1 < n; k += 2) {
                            case_steal_k = k;
                            case_steal_n = 2;
                            run_sample(r, &s, (model_id)md, n + 2);
                            t5_samples++;
                        }
                        case_steal_n = 0;
                        continue;
                    }
                    if (pass == 0) {   /* stalls */
                        const unsigned n = run_case(r, &s, (model_id)md);
                        t5_cases++;
                        if (!c)
                            run_sample(r, &s, (model_id)md, n);
                        continue;
                    }
                    g_stall = 0;
                    case_steal_n = 0;
                    const unsigned n = run_case(r, &s, (model_id)md);
                    for (unsigned k = 0; k <= n; k++) {
                        case_steal_k = k;
                        case_steal_n = 2 + (k + c) % 2;
                        run_case(r, &s, (model_id)md);
                        t5_cases++;
                    }
                    if (!c) {   /* the poll with a steal early and late in the instruction */
                        for (unsigned k = 1; k + 1 < n; k += n - 3 > 0 ? n - 3 : 1) {
                            case_steal_k = k;
                            case_steal_n = 3;
                            run_sample(r, &s, (model_id)md, n + 3);
                            t5_samples++;
                        }
                    }
                    case_steal_n = 0;
                }
            }
            for (int e = 0; e < N_EX; e++)
                rig_free(&r[e]);
        }
    }
    g_stall = 0;
    case_steal_n = 0;
}

/* On the NMOS: a steal due at the dummy write of a read-modify-write and at its write waits
 * for the next instruction's first cycle; on the W65C02S (its dummy cycle a read) one due
 * at the dummy cycle is taken there, the write moving. INC abs: cycles 0-2 the fetches, 3
 * the read, 4 the dummy, 5 the write. */
static void test_steal_kinds(void)
{
    static const struct { model_id md; unsigned k; uint64_t write_at; } c[] = {
        { MD_NMOS, 3, 8 },   /* at the read: everything after it moves */
        { MD_NMOS, 4, 5 },   /* at the dummy write: waits past the write */
        { MD_NMOS, 5, 5 },   /* at the write: the same */
        { MD_2A03, 4, 5 },
        { MD_W65, 4, 8 },    /* at the dummy cycle: taken there */
        { MD_W65, 5, 8 },    /* at the write: the W65C02S halts on writes */
        { MD_R65, 5, 5 },    /* the R65C02: on read cycles only */
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(c); i++) {
        for (int e = 0; e < N_EX; e++) {
            rig g;
            rig_make(&g, c[i].md, (exec_id)e, 0);
            const state s = { .s = 0xFF, .p = 0x04, .pc = 0x1500, .code = { 0xEE, 0x40, 0x03 } };
            set_state(&g, &s);
            load_code(&g, 0x1503, (const uint8_t[]){ 0xAD, 0x41, 0x03 }, 3);   /* LDA abs after it */
            const uint64_t c0 = uam_hart_cycles(g.h);
            CHECK(uam_hart_steal(g.h, c0 + c[i].k, 3) == UAM_OK, "the steal");
            uam_machine_run(g.m, 2);
            ent log[16];
            const size_t n = gather(&g, log, 16, c0);
            /* the INC's first read, its last write, the LDA's read (its cycle 3, from 6 + 3) */
            uint64_t write_at = 0;
            for (size_t j = 0; j < n; j++)
                if (log[j].w)
                    write_at = log[j].t;
            CHECK(n >= 3 && log[0].t == 3 + (c[i].k <= 3 ? 3u : 0u) && write_at == c[i].write_at
                  && log[n - 1].t == 12 && !log[n - 1].w && uam_hart_cycles(g.h) - c0 == 13,
                  "INC abs on %s (%c), a steal of 3 at cycle %u: the read at %llu, the write at %llu (want "
                  "%llu), the next instruction's read at %llu (want 12)", model_name[c[i].md], exec_letter[e],
                  c[i].k, ULL(n ? log[0].t : 0), ULL(write_at), ULL(c[i].write_at), ULL(n ? log[n - 1].t : 0));
            rig_free(&g);
        }
    }
    /* LDA abs,X across a page: the dummy read of the uncorrected address at 3 (an NMOS's;
     * a CMOS core reads an instruction byte again, no access), the read at 4; a steal of 3
     * at 3 halts there on every model (a read, or a cycle that is no access) */
    for (unsigned md = 0; md < N_MODELS; md++)
        for (int e = 0; e < N_EX; e++) {
            rig g;
            rig_make(&g, (model_id)md, (exec_id)e, 0);
            const state s = { .x = 0x01, .s = 0xFF, .p = 0x04, .pc = 0x1500, .code = { 0xBD, 0xFF, 0x03 } };
            set_state(&g, &s);
            const uint64_t c0 = uam_hart_cycles(g.h);
            CHECK(uam_hart_steal(g.h, c0 + 3, 3) == UAM_OK, "the steal");
            uam_machine_run(g.m, 1);
            ent log[8];
            const size_t n = gather(&g, log, 8, c0);
            const bool dummy = md <= MD_2A03;
            CHECK(n == (dummy ? 2u : 1u) && log[n - 1].t == 7 && log[n - 1].addr == 0x0400
                  && (!dummy || (log[0].t == 6 && log[0].addr == 0x0300)) && uam_hart_cycles(g.h) - c0 == 8,
                  "LDA abs,X across a page on %s (%c), a steal of 3 at the dummy cycle: %zu reads, the last at "
                  "%llu (want 7)", model_name[md], exec_letter[e], n, ULL(n ? log[n - 1].t : 0));
            rig_free(&g);
        }
}

/* Sequences with stalls and the DMA (its timer, and a write of the handler's), as part 3:
 * I = J = C, cut and restored, every disagreement accepted. */
static void test_dma_sequences(uint64_t seed, unsigned per_model, uint64_t run_cycles)
{
    g_dma = true;
    g_stall = 1;
    test_sequences(seed ^ 0xD3A, per_model, run_cycles);
    g_dma = false;
    g_stall = 0;
}

/* An interrupt's entry and the time limit (REDESIGN 23.18, irq-entry-past, closed): the
 * limit's rule foresees the accesses an interrupt's entry makes (the ISA's
 * entry_accesses: three pushes and two vector reads, 5), each with the machine's
 * declared stall allowance (two devices stalling a cycle each, 2), as it does an
 * instruction's: an interrupt whose entry would not fit before the limit is held, the hart
 * at the boundary with the interrupt pending, and taken at that boundary when the run goes
 * on. The stack (page 1) and the vectors in devices that stall every access a cycle, NOPs
 * from 0x1400, the line raised at the start: IRQ and NMI on every model, and the W65C02S's
 * WAI woken by IRQ raised at cycle 10 (the wake, then the entry). By hand, the limit a cycle
 * after the first NOP's end (3): the hart at 2, at 0x1401, nothing taken, the line
 * pending. And every limit from 1 to 39: the hart never past it, and the run going on from
 * there ends as the run that was not cut (cycles, count, state digest, every device access
 * and its cycle, the interrupt's instruction), on every executor. BRK is an instruction:
 * its pushes and vector reads are its IR's accesses, foreseen as every instruction's. */
typedef struct entry_run {
    uint64_t at, ic, irqs, pc;
    bool     pending, waiting;
    seq_end  end;
    uint64_t end_irq_at;
} entry_run;

enum { EC_IRQ, EC_NMI, EC_WAI, EC_RESET, N_EC };
static uint64_t n_entry_held, n_entry_cuts;

static void entry_run_one(model_id md, int e, int c, uint64_t k, uint64_t w, entry_run *o)
{
    g_stall = 1;
    g_nmi = c == EC_NMI;
    g_reset = c == EC_RESET;
    rig g;
    rig_make(&g, md, (exec_id)e, 0);
    state s = { .a = 0x12, .s = 0xF0, .p = 0x20, .pc = 0x1400 };
    s.code[0] = c == EC_WAI ? 0xCB : 0xEA;
    s.code[1] = s.code[2] = 0xEA;
    set_state(&g, &s);
    if (c == EC_RESET) {   /* the reset vector: the handler (NOPs); set_state's reset not counted */
        uint8_t *v = g_one ? test_busram_bytes(g.lo) + 0xFFC : test_busram_bytes(g.hi) + 0xFFFC - 0x2000;
        v[0] = HANDLER & 0xFF;
        v[1] = HANDLER >> 8;
        g.n_irq = 0;
        g.irq_icount = UINT64_MAX;
    }
    const uint64_t c0 = uam_hart_cycles(g.h), i0 = uam_hart_icount(g.h);
    test_busram_raise_at(c == EC_NMI || c == EC_RESET ? g.hi : g.lo, c0 + (c == EC_WAI ? 10 : 0));
    *o = (entry_run){ 0 };
    if (k) {
        uam_machine_set_max_time(g.m, c0 + k);
        uam_machine_run(g.m, 0);
        uam_cpu *cpu = uam_hart_cpu(g.h);
        o->at = uam_hart_cycles(g.h) - c0;
        o->ic = uam_hart_icount(g.h) - i0;
        o->irqs = g.n_irq;
        o->pc = uam_hart_pc(g.h);
        o->pending = c == EC_NMI ? m6502_st(cpu)->nmi_pending : test_busram_line(g.lo);
        o->waiting = cpu->waiting;
    }
    uam_machine_set_max_time(g.m, c0 + w);
    uam_machine_run(g.m, 0);
    o->end = end_of(&g);
    o->end_irq_at = g.irq_icount - i0;
    rig_free(&g);
    g_stall = 0;
    g_nmi = g_reset = false;
}

static void test_irq_entry_held(void)
{
    static const char *const cname[N_EC] = { "IRQ", "NMI", "WAI, IRQ", "a reset" };
    const uint64_t W = 40;
    for (int one = 0; one < 2; one++)
        for (unsigned md = 0; md < N_MODELS; md++)
            for (int e = 0; e < N_EX; e++)
                for (int c = 0; c < N_EC; c++) {
                    if (c == EC_WAI && md != MD_W65)
                        continue;
                    g_one = one;
                    const char *dv = one ? "one device" : "two devices";
                    entry_run whole;
                    entry_run_one((model_id)md, e, c, 0, W, &whole);
                    CHECK(whole.end.irqs >= 1, "%s on %s (%c, %s): the run not cut takes it (%llu)", cname[c],
                          model_name[md], exec_letter[e], dv, ULL(whole.end.irqs));
                    for (uint64_t k = 1; k < W; k++) {
                        entry_run r;
                        entry_run_one((model_id)md, e, c, k, W, &r);
                        CHECK(r.at <= k, "%s on %s (%c, %s): cut at %llu: the hart not past it (%llu, at %04llx)",
                              cname[c], model_name[md], exec_letter[e], dv, ULL(k), ULL(r.at), ULL(r.pc));
                        const bool held = !r.irqs && r.ic == whole.end_irq_at && r.at < k;
                        n_entry_held += held;
                        if (k == 3 && (c == EC_IRQ || c == EC_NMI))
                            CHECK(r.at == 2 && r.ic == 1 && r.pc == 0x1401 && held && r.pending,
                                  "%s on %s (%c, %s): the limit at 3, the entry not fitting: the hart at 2 (%llu), "
                                  "at 1401 (%04llx), nothing taken (%llu), the interrupt pending (%d)", cname[c],
                                  model_name[md], exec_letter[e], dv, ULL(r.at), ULL(r.pc), ULL(r.irqs), r.pending);
                        if (k == 11 && c == EC_WAI)
                            CHECK(r.at == 10 && held && r.waiting && r.pending,
                                  "%s on %s (%c, %s): the limit at 11: the hart waiting at 10 (%llu), nothing taken "
                                  "(%llu), the line pending (%d)", cname[c], model_name[md], exec_letter[e], dv,
                                  ULL(r.at), ULL(r.irqs), r.pending);
                        if (k == 3 && c == EC_RESET)   /* requested at 0: held there (2 reads, twice foreseen) */
                            CHECK(r.at == 0 && r.ic == 0 && held, "%s on %s (%c, %s): the limit at 3: the hart at 0 "
                                  "(%llu), nothing reset (%llu)", cname[c], model_name[md], exec_letter[e], dv,
                                  ULL(r.at), ULL(r.irqs));
                        CHECK(seq_same(&r.end, &whole.end) && r.end_irq_at == whole.end_irq_at
                                  && r.end.irqs == whole.end.irqs,
                              "%s on %s (%c, %s): cut at %llu and run on: the whole run's end (cycles %llu/%llu, the "
                              "entry at instruction %llu/%llu)", cname[c], model_name[md], exec_letter[e], dv, ULL(k),
                              ULL(r.end.cycles), ULL(whole.end.cycles), ULL(r.end_irq_at), ULL(whole.end_irq_at));
                        n_entry_cuts++;
                    }
                }
    g_one = false;
    CHECK(n_entry_held >= 2 * N_MODELS * N_EX * 3, "entries held at a limit: %llu", ULL(n_entry_held));
}

/* A steal that falls inside a stall (REDESIGN 23.18, decided 2026-12-25: kept): it lands
 * after the stall's last cycle plus one, so that it moves what comes after the stalled
 * access (and a poll that follows the stall) as one due at the access's own cycle does, the
 * access itself unmoved, and moves no poll that comes before the stall. From the low
 * device stalling every access `stall` cycles: LDA abs (its read at 3, the wait cycles 4 to
 * 3 + stall, the poll before them, at 2), INC abs (the read at 3, the dummy write and the
 * write each stalled: the poll after the read's stall) and STA abs (the write at 3), then
 * LDA abs of 0x0301 and NOPs; a steal of 3 due at cycle f; the line raised at cycle L. P is
 * the last L whose interrupt is taken at the first instruction's boundary. Pinned: without
 * a steal LDA and STA P0 = 2, INC P0 = 4 + 2 * stall, the second read at 7 + stall (LDA,
 * STA) or 9 + 3 * stall (INC); with the steal due at the access (f = 3) or inside its wait
 * cycles (4 <= f <= 3 + stall) the second read 3 later, P = P0 for LDA and STA (a landing
 * inside the wait cycles would move their poll) and P0 + 3 for INC; at f = 3 the read
 * moved by 3, inside the stall not. On every model and executor (I, J, the stepped
 * reference and the check), each case with a steal inside the stall and the line at P and
 * P + 1 cut at every limit and run on: the uncut run's end. */
enum { SIS_N = 3, SIS_W = 64 };
static uint64_t n_sis_cases, n_sis_cuts;

typedef struct sis_out {
    uint64_t irq_at, read1, read2;
    seq_end  end;
} sis_out;

static void sis_run(uint8_t op, model_id md, int e, uint64_t stall, int f, unsigned line, uint64_t cut,
                    sis_out *o)
{
    g_stall = stall;
    rig g;
    rig_make(&g, md, (exec_id)e, 0);
    const state s = { .a = 0x12, .s = 0xF0, .p = 0x20, .pc = 0x1500, .code = { op, 0x00, 0x03 } };
    set_state(&g, &s);
    load_code(&g, 0x1503, (const uint8_t[]){ 0xAD, 0x01, 0x03 }, 3);   /* then the code RAM's NOPs */
    static const uint8_t h[] = { 0xA9, 0x00, 0x8D, LINE_AT & 0xFF, LINE_AT >> 8, 0x40 };
    load_code(&g, HANDLER, h, sizeof h);
    const uint64_t c0 = uam_hart_cycles(g.h), i0 = uam_hart_icount(g.h);
    if (line != UINT32_MAX)
        test_busram_raise_at(g.lo, c0 + line);
    if (f >= 0)
        CHECK(uam_hart_steal(g.h, c0 + (unsigned)f, SIS_N) == UAM_OK, "the steal");
    if (cut) {
        uam_machine_set_max_time(g.m, c0 + cut);
        uam_machine_run(g.m, 0);
    }
    uam_machine_set_max_time(g.m, c0 + SIS_W);
    uam_machine_run(g.m, 0);
    o->end = end_of(&g);
    o->irq_at = g.irq_icount == UINT64_MAX ? UINT64_MAX : g.irq_icount - i0;
    ent log[64];
    const size_t n = gather(&g, log, 64, c0);
    o->read1 = o->read2 = UINT64_MAX;
    for (size_t j = 0; j < n; j++) {
        if (!log[j].w && log[j].addr == 0x0300 && o->read1 == UINT64_MAX)
            o->read1 = log[j].t;
        if (!log[j].w && log[j].addr == 0x0301 && o->read2 == UINT64_MAX)
            o->read2 = log[j].t;
    }
    rig_free(&g);
    g_stall = 0;
}

/* P (above), or UINT32_MAX: none */
static unsigned sis_poll(uint8_t op, model_id md, int e, uint64_t stall, int f)
{
    unsigned last = UINT32_MAX;
    for (unsigned L = 0; L < 24; L++) {
        sis_out o;
        sis_run(op, md, e, stall, f, L, 0, &o);
        n_sis_cases++;
        if (o.irq_at == 1)
            last = L;
    }
    return last;
}

static void test_steal_in_stall(void)
{
    static const uint8_t ops[] = { 0xAD, 0xEE, 0x8D };
    for (size_t oi = 0; oi < UAM_ARRAY_LEN(ops); oi++)
        for (unsigned md = 0; md < N_MODELS; md++)
            for (int e = 0; e < N_EX; e++)
                for (uint64_t stall = 1; stall <= 3; stall++) {
                    const uint8_t op = ops[oi];
                    const bool inc = op == 0xEE, reads = op != 0x8D;
                    sis_out base;
                    sis_run(op, (model_id)md, e, stall, -1, UINT32_MAX, 0, &base);
                    const unsigned p0 = sis_poll(op, (model_id)md, e, stall, -1);
                    const uint64_t want_p0 = inc ? 4 + 2 * stall : 2;
                    const uint64_t want_r2 = inc ? 9 + 3 * stall : 7 + stall;
                    CHECK(p0 == want_p0 && base.read2 == want_r2 && base.read1 == (reads ? 3 : UINT64_MAX),
                          "op %02x on %s (%c), stalls of %llu, no steal: P0 %u (want %llu), the reads at %llu, "
                          "%llu (want %llu)", op, model_name[md], exec_letter[e], ULL(stall), p0, ULL(want_p0),
                          ULL(base.read1), ULL(base.read2), ULL(want_r2));
                    for (int f = 3; f <= 3 + (int)stall; f++) {
                        sis_out o;
                        sis_run(op, (model_id)md, e, stall, f, UINT32_MAX, 0, &o);
                        const unsigned p = sis_poll(op, (model_id)md, e, stall, f);
                        const uint64_t want_p = want_p0 + (inc ? SIS_N : 0);
                        const uint64_t want_r1 = !reads ? UINT64_MAX : f == 3 ? 3 + SIS_N : 3;
                        CHECK(p == want_p && o.read2 == want_r2 + SIS_N && o.read1 == want_r1,
                              "op %02x on %s (%c), stalls of %llu, a steal of %d at %d (%s): P %u (want %llu), the "
                              "reads at %llu, %llu (want %llu, %llu)", op, model_name[md], exec_letter[e], ULL(stall),
                              SIS_N, f, f == 3 ? "at the access" : "inside its stall", p, ULL(want_p), ULL(o.read1),
                              ULL(o.read2), ULL(want_r1), ULL(want_r2 + SIS_N));
                        if (f == 3 || (!long_mode_g && md != MD_NMOS && md != MD_W65))
                            continue;
                        for (unsigned L = (unsigned)want_p; L <= want_p + 1; L++) {
                            sis_out whole;
                            sis_run(op, (model_id)md, e, stall, f, L, 0, &whole);
                            for (uint64_t k = 1; k < SIS_W; k++) {
                                sis_out r;
                                sis_run(op, (model_id)md, e, stall, f, L, k, &r);
                                CHECK(seq_same(&r.end, &whole.end) && r.irq_at == whole.irq_at
                                          && r.read1 == whole.read1 && r.read2 == whole.read2,
                                      "op %02x on %s (%c), stalls of %llu, a steal at %d, the line at %u, cut at "
                                      "%llu: the uncut run's end (cycles %llu/%llu, the interrupt after %llu/%llu)",
                                      op, model_name[md], exec_letter[e], ULL(stall), f, L, ULL(k), ULL(r.end.cycles),
                                      ULL(whole.end.cycles), ULL(r.irq_at), ULL(whole.irq_at));
                                n_sis_cuts++;
                            }
                        }
                    }
                }
}

/* A steal due inside an entry (REDESIGN 26.16, S2, 8). An interrupt's accesses are no
 * instruction's, and none looks for a steal: one that falls due in them (the stack and the
 * vectors stalling) is taken in the handler's first instruction, at its first access of a kind
 * the model halts on or, if it makes none, at its end. A NOP at 0x1400 (or BRK, or the W65C02S's
 * WAI), the line raised at the start (WAI: at cycle 10) for IRQ, NMI or a reset, a steal of 2 or
 * 3 due at every cycle across the first instruction, the entry and the handler, whose first
 * instruction reads, writes, pushes, reads and writes back or makes no access (then a JMP to
 * itself): every executor ends as the stepped interpreter's reference (cycles, count, state
 * digest, every device access and its cycle), and a run cut at a time limit, run on or
 * restored on another executor, as the run that was not cut. (The 6502's interrupt entry sets I,
 * which requests an exit, and accesses look under one: it was right before the run loop was.)
 * By hand, IRQ, every access
 * stalling a cycle, a handler that begins with LDA abs: the entry, whose cost is its five
 * stalls, from cycle 2 to 7, the read at 10 (cycle 3 of its instruction), and at 12 with a
 * steal of 2 due at any cycle from 0 to 10. */
enum { SE_IRQ, SE_NMI, SE_BRK, SE_RESET, SE_WAI, N_SE };
enum { SE_W = 56, SE_K = 36 };
static uint64_t n_se_runs, n_se_cuts;

typedef struct se_case {
    model_id md;
    int      entry;
    unsigned handler, stall, at, cycles;
} se_case;

static const struct { uint8_t code[10], n; } se_handler[] = {   /* (then JMP to itself) */
    { { 0xAD, 0x00, 0x03 }, 3 },                     /* LDA 0x0300 */
    { { 0x8D, 0x00, 0x03, 0xAD, 0x00, 0x03 }, 6 },   /* STA 0x0300; LDA 0x0300 */
    { { 0x48, 0xAD, 0x00, 0x03 }, 4 },               /* PHA; LDA 0x0300 */
    { { 0xEE, 0x00, 0x03 }, 3 },                     /* INC 0x0300 */
    { { 0xEA, 0xEA, 0xAD, 0x00, 0x03 }, 5 },         /* NOP; NOP; LDA 0x0300 */
};

static void se_make(rig *g, const se_case *c, exec_id e, unsigned slot)
{
    g_stall = c->stall;
    g_nmi = c->entry == SE_NMI;
    g_reset = c->entry == SE_RESET;
    rig_make(g, c->md, e, slot);
    g_stall = 0;
    g_nmi = g_reset = false;
}

static uint64_t se_start(rig *g, const se_case *c, exec_id e, unsigned slot)
{
    se_make(g, c, e, slot);
    const state s = { .a = 0x12, .s = 0xF0, .p = 0x20, .pc = 0x1400,
                      .code = { c->entry == SE_BRK ? 0x00 : c->entry == SE_WAI ? 0xCB : 0xEA, 0xEA, 0xEA } };
    set_state(g, &s);
    uint8_t *v = test_busram_bytes(g->hi) + 0xFFFA - 0x2000;   /* the three vectors: the handler */
    for (unsigned i = 0; i < 6; i += 2) {
        v[i] = HANDLER & 0xFF;
        v[i + 1] = HANDLER >> 8;
    }
    uint8_t h[13];
    const unsigned n = se_handler[c->handler].n;
    memcpy(h, se_handler[c->handler].code, n);
    h[n] = 0x4C;
    h[n + 1] = (uint8_t)((HANDLER & 0xFF) + n);
    h[n + 2] = HANDLER >> 8;
    load_code(g, HANDLER, h, n + 3);
    g->n_irq = 0;   /* (set_state's reset not counted) */
    const uint64_t c0 = uam_hart_cycles(g->h);
    if (c->entry != SE_BRK)
        test_busram_raise_at(c->entry == SE_NMI || c->entry == SE_RESET ? g->hi : g->lo, c0 + (c->entry == SE_WAI ? 10 : 0));
    CHECK(uam_hart_steal(g->h, c0 + c->at, c->cycles) == UAM_OK, "the steal");
    return c0;
}

static void se_to(rig *g, uint64_t t)
{
    uam_machine_set_max_time(g->m, t);
    uam_machine_run(g->m, 0);
}

static void test_steal_in_entry(void)
{
    static const char *const ename[N_SE] = { "IRQ", "NMI", "BRK", "a reset", "WAI, IRQ" };
    se_case c;
    for (unsigned at = 0; at <= 11; at++)   /* (11: past the read) */
        for (int e = 0; e < N_EX; e++) {
            c = (se_case){ .entry = SE_IRQ, .stall = 1, .at = at, .cycles = 2 };
            rig g;
            const uint64_t c0 = se_start(&g, &c, (exec_id)e, 0);
            se_to(&g, c0 + SE_W);
            ent log[8];
            const size_t n = gather(&g, log, 8, c0);
            CHECK(n == 6 && !log[5].w && log[5].addr == 0x0300 && log[5].t == (at < 11 ? 12 : 10),
                  "IRQ (%c), a steal of 2 at %u: the handler's read at %llu (want %u)", exec_letter[e], at,
                  ULL(n == 6 ? log[5].t : 0), at < 11 ? 12 : 10);
            rig_free(&g);
        }
    /* (short: the NMOS and the W65C02S, stalls of 1 and 2, a cut in every eleven) */
    const unsigned step = long_mode_g ? 1 : 11;
    for (unsigned v = 0; v < N_MODELS * N_SE * UAM_ARRAY_LEN(se_handler) * 3 * SE_K; v++) {
        unsigned w = v;
        c = (se_case){ .at = w % SE_K };
        c.cycles = 2 + c.at % 2;
        c.stall = (w /= SE_K) % 3;
        c.handler = (w /= 3) % UAM_ARRAY_LEN(se_handler);
        c.entry = (int)((w /= UAM_ARRAY_LEN(se_handler)) % N_SE);
        c.md = (model_id)(w / N_SE);
        if ((c.entry == SE_WAI && c.md != MD_W65)
            || (!long_mode_g && ((c.md != MD_NMOS && c.md != MD_W65) || !c.stall)))
            continue;
        char what[128];
        snprintf(what, sizeof what, "%s on %s, handler %u, stalls of %u, a steal of %u at %u", ename[c.entry],
                 model_name[c.md], c.handler, c.stall, c.cycles, c.at);
        seq_end whole[N_EX];
        for (int e = 0; e < N_EX; e++) {
            rig g;
            const uint64_t c0 = se_start(&g, &c, (exec_id)e, 0);
            se_to(&g, c0 + SE_W);
            whole[e] = end_of(&g);
            CHECK(diffs_ok(&g, -1, ename[c.entry]) && g.n_irq == (c.entry != SE_BRK),
                  "%s (%c): the entry made (%llu), every disagreement accepted", what, exec_letter[e], ULL(g.n_irq));
            rig_free(&g);
            n_se_runs++;
        }
        for (int e = 0; e < N_EX; e++)
            CHECK(seq_same(&whole[e], &whole[EX_R]), "%s: %c ends as the stepped reference (cycles %llu/%llu)", what,
                  exec_letter[e], ULL(whole[e].cycles), ULL(whole[EX_R].cycles));
        for (unsigned k = 1 + (step > 1 ? v % step : 0); k < SE_W; k += step) {
            const exec_id from = (exec_id)((k + c.at) % N_EX), to = (exec_id)((k / 5 + c.handler) % N_EX);
            rig a, b;
            const uint64_t c0 = se_start(&a, &c, from, 0);
            se_to(&a, c0 + k);
            const uint64_t stood = uam_hart_cycles(a.h) - c0;
            uam_snapshot *snap = NULL;
            CHECK(stood <= k && uam_snapshot_take(a.m, &snap) == UAM_OK, "%s: a snapshot at the cut", what);
            se_to(&a, c0 + SE_W);
            seq_end x = end_of(&a);
            CHECK(seq_same(&x, &whole[EX_R]), "%s, cut at %u (%c, at %llu): the uncut run's end (cycles %llu/%llu)",
                  what, k, exec_letter[from], ULL(stood), ULL(x.cycles), ULL(whole[EX_R].cycles));
            rig_free(&a);
            /* (a reset is not restored: the device's restore drives its line, still high, into a
             * fresh machine's reset input, which asks for the reset again) */
            if (c.entry != SE_RESET) {
                se_make(&b, &c, to, 1);
                CHECK(snap && uam_snapshot_restore(b.m, snap) == UAM_OK, "%s: restored", what);
                se_to(&b, c0 + SE_W);
                x = end_of(&b);
                CHECK(seq_same(&x, &whole[EX_R]), "%s, cut at %u on %c, restored on %c: the uncut run's end", what, k,
                      exec_letter[from], exec_letter[to]);
                rig_free(&b);
            }
            uam_snapshot_free(snap);
            n_se_cuts++;
        }
    }
}

/* The same where the interrupt wakes the hart (REDESIGN 26.16): it wakes at the cycle the
 * interrupt is seen at, and the steal is cut to what is left of it there, not behind the entry. The
 * W65C02S's WAI (0 to 3), every access stalling a cycle, IRQ at cycle 10: the entry's five
 * accesses end at 15, the handler's LDA abs reads at 18 (cycle 3 of its instruction). A steal of
 * 2 due up to 8 is over at the wake; of one due at 9 a cycle is left, the read at 19; one due from
 * 10 to 18, at the wake, in the entry or before the read, is taken whole, the read at 20.
 * WAI with IRQ masked wakes without an entry and goes on behind it: LDA abs from 10, the read
 * at 13, 14 and 15. On every executor, cut at every cycle, run on and restored on another, and
 * stopped by a hook behind the entry and run on. */
static uint64_t n_sk_cuts;

static uint64_t sk_start(rig *g, const se_case *c, exec_id e, unsigned slot, bool masked)
{
    const uint64_t c0 = se_start(g, c, e, slot);
    if (masked) {   /* I set, LDA 0x0300 and a JMP to itself behind the WAI */
        static const uint8_t code[] = { 0xCB, 0xAD, 0x00, 0x03, 0x4C, 0x04, 0x14 };
        load_code(g, 0x1400, code, sizeof code);
        uint64_t p = 0;
        uam_hart_reg_read(g->h, "p", &p);
        CHECK(uam_hart_reg_write(g->h, "p", p | UAM_M6502_P_I) == UAM_OK, "I set");
    }
    return c0;
}

static uint64_t sk_read_of(rig *g, uint64_t c0, size_t want_n)
{
    ent log[8];
    const size_t n = gather(g, log, 8, c0);
    return n == want_n && !log[n - 1].w && log[n - 1].addr == 0x0300 ? log[n - 1].t : 0;
}

static uam_hook_action sk_stop(void *ctx, uam_cpu *cpu, const uam_interrupt *irq)
{
    (void)ctx;
    (void)cpu;
    (void)irq;
    return UAM_HOOK_STOP;
}

static void test_steal_at_wake(void)
{
    enum { W = 40 };
    for (unsigned masked = 0; masked < 2; masked++)
        for (unsigned at = 0; at < 22; at++) {
            const se_case c = { .md = MD_W65, .entry = SE_WAI, .stall = 1, .at = at, .cycles = 2 };
            const unsigned read = masked ? 13 : 18, want = read + (at == 9 ? 1 : at >= 10 && at <= read ? 2 : 0);
            const char *const what = masked ? "WAI woken at 10, IRQ masked" : "WAI woken at 10";
            const size_t na = masked ? 1 : 6;
            seq_end whole[N_EX];
            for (int e = 0; e < N_EX; e++) {
                rig g;
                const uint64_t c0 = sk_start(&g, &c, (exec_id)e, 0, masked);
                se_to(&g, c0 + W);
                const uint64_t r = sk_read_of(&g, c0, na);
                whole[e] = end_of(&g);
                CHECK(r == want && g.n_irq == !masked && !uam_hart_steal_pending(g.h) && seq_same(&whole[e], &whole[0]),
                      "%s (%c), a steal of 2 at %u: the read at %llu (want %u)", what, exec_letter[e], at, ULL(r), want);
                rig_free(&g);
            }
            for (int e = 0; e < N_EX; e++) {   /* a hook that stops the run behind the entry, then on */
                rig g;
                const uint64_t c0 = sk_start(&g, &c, (exec_id)e, 0, masked);
                uam_hart_add_irq_hook(g.h, sk_stop, NULL);
                uam_machine_set_max_time(g.m, c0 + W);
                const bool stopped = uam_machine_run(g.m, 0) == UAM_STOP_IRQ_HOOK;
                se_to(&g, c0 + W);
                const seq_end x = end_of(&g);
                CHECK(stopped == !masked && seq_same(&x, &whole[0]),
                      "%s (%c), a steal at %u, a hook stopping the run behind the entry: the same end", what,
                      exec_letter[e], c.at);
                rig_free(&g);
            }
            for (int e = 0; e < N_EX; e++)
                for (unsigned k = 1; k < 28; k++) {
                    const exec_id to = (exec_id)(((unsigned)e + 1 + k % (N_EX - 1)) % N_EX);
                    rig a, b;
                    const uint64_t c0 = sk_start(&a, &c, (exec_id)e, 0, masked);
                    se_to(&a, c0 + k);
                    const uint64_t stood = uam_hart_cycles(a.h) - c0;
                    uam_snapshot *snap = NULL;
                    CHECK(stood <= k && uam_snapshot_take(a.m, &snap) == UAM_OK, "a snapshot at the cut");
                    se_to(&a, c0 + W);
                    seq_end x = end_of(&a);
                    CHECK(seq_same(&x, &whole[0]), "%s, a steal at %u, cut at %u (%c, at %llu): the uncut run's end (the "
                          "read at %llu, want %u)", what, at, k, exec_letter[e], ULL(stood), ULL(sk_read_of(&a, c0, na)),
                          want);
                    rig_free(&a);
                    se_make(&b, &c, to, 1);
                    CHECK(snap && uam_snapshot_restore(b.m, snap) == UAM_OK, "restored");
                    uam_snapshot_free(snap);
                    se_to(&b, c0 + W);
                    x = end_of(&b);
                    CHECK(seq_same(&x, &whole[0]), "%s, a steal at %u, cut at %u on %c, restored on %c: the uncut run's end",
                          what, at, k, exec_letter[e], exec_letter[to]);
                    rig_free(&b);
                    n_sk_cuts++;
                }
        }
}

/* A hold is for every line (REDESIGN 23.18, ruled 2026-12-25; measured, the mechanism kept):
 * a line that rises after an instruction's poll holds that instruction's boundary, and every
 * other line waits with it, also one raised in time. NOPs (two cycles, the poll at the
 * first), IRQ from the low device and NMI from the high one, each raised at a cycle: the
 * interrupts taken in order, by their line and the instruction after which each is taken.
 * The two cases where the hold for one line holds another (IRQ in time with NMI late, NMI
 * in time with IRQ late) are pinned as they stand, NMI after instruction 2 and no IRQ
 * before it: a hold per line would take IRQ after instruction 1 (then NMI), or NMI after
 * instruction 1. Two controls: both in time (NMI after 1, its priority), and NMI raised in
 * the next instruction (IRQ after 1, NMI after 3, a hold of the IRQ handler's first
 * instruction). Every model and executor. */
static void test_hold_every_line(void)
{
    enum { IRQ_L = 0x2, NMI_L = 0x40000000 };
    static const struct {
        unsigned irq_at, nmi_at, n;
        uint64_t lines[2], ic[2];
        const char *what;
    } c[] = {
        { 0, 1, 1, { NMI_L }, { 2 }, "IRQ in time, NMI late: the IRQ waits with the NMI's hold" },
        { 1, 0, 1, { NMI_L }, { 2 }, "NMI in time, IRQ late: the NMI waits with the IRQ's hold" },
        { 0, 0, 1, { NMI_L }, { 1 }, "both in time: the NMI first" },
        { 0, 3, 2, { IRQ_L, NMI_L }, { 1, 3 }, "IRQ in time, NMI in the next instruction" },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(c); i++)
        for (unsigned md = 0; md < N_MODELS; md++)
            for (int e = 0; e < N_EX; e++) {
                g_nmi = true;
                rig g;
                rig_make(&g, (model_id)md, (exec_id)e, 0);
                g_nmi = false;
                const state s = { .a = 0x12, .s = 0xF0, .p = 0x20, .pc = 0x1500, .code = { 0xEA, 0xEA, 0xEA } };
                set_state(&g, &s);
                static const uint8_t h[] = { 0xA9, 0x00, 0x8D, LINE_AT & 0xFF, LINE_AT >> 8, 0x40 };
                load_code(&g, HANDLER, h, sizeof h);
                const uint64_t c0 = uam_hart_cycles(g.h), i0 = uam_hart_icount(g.h);
                g_took_n = 0;
                test_busram_raise_at(g.lo, c0 + c[i].irq_at);
                test_busram_raise_at(g.hi, c0 + c[i].nmi_at);
                uam_machine_set_max_time(g.m, c0 + 30);
                uam_machine_run(g.m, 0);
                bool ok = g_took_n >= c[i].n;
                for (unsigned k = 0; ok && k < c[i].n; k++)
                    ok = g_took_lines[k] == c[i].lines[k] && g_took_ic[k] - i0 == c[i].ic[k];
                CHECK(ok, "%s on %s (%c): the first taken %s after instruction %llu (want %s after %llu)", c[i].what,
                      model_name[md], exec_letter[e], g_took_n ? (g_took_lines[0] == NMI_L ? "NMI" : "IRQ") : "none",
                      ULL(g_took_n ? g_took_ic[0] - i0 : 0), c[i].lines[0] == NMI_L ? "NMI" : "IRQ", ULL(c[i].ic[0]));
                rig_free(&g);
            }
}

/* ---- refusals ------------------------------------------------------------------------ */

static void test_refusals(void)
{
    /* without bus timing; a table of another ISA; after sealing; a tool's require */
    uam_machine *m = tm_new(&uam_isa_m6502);
    uam_hart *h = uam_machine_hart(m, 0);
    uam_clock *hc = uam_cycle_clock(m, "hart0.clock", uam_machine_clock(m), 1, 1);
    uam_hart_set_clock(h, hc);
    uam_hart_set_unit_cost(h, false);
    CHECK(uam_hart_set_stepped(h, &bus_table_6502, (uam_stepped_mode)7, NULL, NULL) == UAM_ERR_INVALID,
          "a mode that is none refused");
    CHECK(uam_hart_set_stepped(h, &bus_table_6502, UAM_STEPPED_REFERENCE, NULL, NULL) == UAM_OK, "placed");
    CHECK(uam_hart_stepped(h), "it is placed");
    uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x10000);
    CHECK(uam_world_seal(uam_machine_world(m)) != UAM_OK, "a stepped hart without bus timing refused at sealing");
    tm_free(m);

    static const uam_bus_table other = { .isa = "rv32" };
    m = tm_new(&uam_isa_m6502);
    h = uam_machine_hart(m, 0);
    hc = uam_cycle_clock(m, "hart0.clock", uam_machine_clock(m), 1, 1);
    uam_hart_set_clock(h, hc);
    uam_hart_set_unit_cost(h, false);
    uam_hart_set_bus_timing(h, true);
    CHECK(uam_hart_set_stepped(h, &other, UAM_STEPPED_REFERENCE, NULL, NULL) == UAM_OK, "placed");
    uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x10000);
    CHECK(uam_world_seal(uam_machine_world(m)) != UAM_OK, "a table of another ISA refused at sealing");
    tm_free(m);

    rig g;
    rig_make(&g, MD_NMOS, EX_R, 0);
    CHECK(uam_hart_set_stepped(g.h, NULL, UAM_STEPPED_REFERENCE, NULL, NULL) == UAM_ERR_SEALED,
          "the placement refused after sealing");
    uam_world *w = uam_machine_world(g.m);
    CHECK(uam_world_require(w, UAM_NEED_RESTORABLE | UAM_NEED_SNAPSHOT | UAM_NEED_ONE_THREAD, "the fuzz harness")
          != UAM_OK, "the fuzz harness's needs refuse a stepped hart");
    CHECK(uam_world_require(w, UAM_NEED_ONE_THREAD, "the monitor") != UAM_OK, "the monitor's refuse it");
    const char *why = uam_world_fit_error(w);
    CHECK(why && strstr(why, "stepped interpreter"), "the refusal names it (%s)", why ? why : "-");
    rig_free(&g);

    /* a bus-timed hart without the placement: nothing of it, the JIT taken */
    rig b;
    rig_make(&b, MD_NMOS, EX_J, 0);
    CHECK(!uam_hart_stepped(b.h), "a hart not placed");
    CHECK(uam_world_require(uam_machine_world(b.m), UAM_NEED_ONE_THREAD, "the monitor") == UAM_OK,
          "a tool takes a machine without it");
    uam_stepped_stats st;
    uam_hart_stepped_stats(b.h, &st);
    CHECK(st.insns == 0, "nothing stepped");
    rig_free(&b);
}

/* ---- the speed ------------------------------------------------------------------------ */

/* Sequences with calls in them, an instrument answering most (bus_calls.h; REDESIGN 26.16,
 * S2), as part 3 and as the DMA's: I = J = C over the whole run, cut and restored. */
static void test_call_sequences(uint64_t seed, unsigned per_model, uint64_t run_cycles)
{
    g_calls = true;
    test_sequences(seed ^ 0xCA11, per_model, run_cycles);
    test_dma_sequences(seed ^ 0xCA12, per_model, run_cycles);
    g_calls = false;
    CHECK(calls_answered > 20 * per_model && calls_declined > 2 * per_model, "the sequences made calls: %llu "
          "answered, %llu declined", ULL(calls_answered), ULL(calls_declined));
}

/* One answered call: every executor makes the same of it, with a steal from each of its cycles,
 * with a line raised in each, both. It takes its own cycles and its charge and makes no access
 * of its own (the one logged is the handler's, at the instruction's end); a line raised in it
 * is polled where every instruction's is. */
static void test_answered_call(void)
{
    g_calls = g_calls_plain = true;
    for (unsigned md = 0; md < N_MODELS; md++)
        for (unsigned charge = 0; charge < 6; charge += 5)
            for (unsigned st = 0; st < 2; st++) {
                g_calls_charge = charge;
                g_stall = st;
                rig r[N_EX];
                for (int e = 0; e < N_EX; e++)
                    rig_make(&r[e], (model_id)md, (exec_id)e, (unsigned)e);
                for (unsigned c = 0; c < 4; c++) {
                    static const uint16_t at[4] = { 0x1500, 0x15FE, 0x15FF, 0x1640 };
                    state s = { .a = 0x11, .x = 0x22, .y = 0x33, .s = (uint8_t)(c * 0x55), .p = c & 1 ? 0xCF : 0x04,
                                .pc = at[c], .code = { 0x00, (uint8_t)(0x40 + c), 0xEA } };
                    case_steal_n = 0;
                    run_case(r, &s, (model_id)md);
                    for (int e = 0; e < N_EX; e++) {
                        outcome o;
                        set_state(&r[e], &s);
                        const uint64_t c0 = uam_hart_cycles(r[e].h), i0 = uam_hart_icount(r[e].h);
                        uam_machine_run(r[e].m, 2);   /* and the NOP behind the signature */
                        outcome_of(&r[e], &o, c0, i0);
                        CHECK(o.cycles == 7 + charge + 2 && o.n == 1 && o.log[0].addr == CALL_MARK && o.log[0].t == 7
                                  && o.log[0].v == 0x40 + c && o.regs[3] == s.s && o.regs[5] == s.pc + 3u,
                              "BRK answered on %s (%c), charge %u: %llu cycles, %zu accesses, the first at %llu, S %02llx, "
                              "pc %04llx", model_name[md], exec_letter[e], charge, ULL(o.cycles), o.n,
                              ULL(o.n ? o.log[0].t : 0), ULL(o.regs[3]), ULL(o.regs[5]));
                    }
                    for (unsigned k = 0; k <= 8 + charge; k++) {
                        case_steal_n = 2 + k % 2;
                        case_steal_k = k;
                        run_case(r, &s, (model_id)md);
                        run_sample(r, &s, (model_id)md, 9 + charge);
                    }
                    case_steal_n = 0;
                    run_sample(r, &s, (model_id)md, 9 + charge);
                    s.p &= (uint8_t)~0x04;
                    for (unsigned k = 0; k <= 8; k++) {   /* the poll: a line up to cycle 5 of the 7 */
                        outcome o;
                        set_state(&r[EX_I], &s);
                        const uint64_t c0 = uam_hart_cycles(r[EX_I].h), i0 = uam_hart_icount(r[EX_I].h);
                        test_busram_raise_at(r[EX_I].lo, c0 + k);
                        uam_machine_run(r[EX_I].m, 4);
                        outcome_of(&r[EX_I], &o, c0, i0);
                        CHECK(charge || o.irq_at == (k <= 5 ? 1 : k <= 7 ? 2 : 3), "BRK answered on %s, the line at "
                              "cycle %u: taken after %lld", model_name[md], k, (long long)o.irq_at);
                    }
                }
                for (int e = 0; e < N_EX; e++)
                    rig_free(&r[e]);
            }
    /* a handler that raises the line itself, beside a device that raises it in each cycle, before
     * the call among them */
    g_calls_raise = true;
    g_calls_charge = 0;
    for (unsigned md = 0; md < N_MODELS; md++)
        for (g_stall = 0; g_stall < 2; g_stall++) {
            rig r[N_EX];
            for (int e = 0; e < N_EX; e++)
                rig_make(&r[e], (model_id)md, (exec_id)e, (unsigned)e);
            const state s = { .s = 0x80, .p = 0, .pc = 0x1500, .code = { 0x00, 0x40, 0xEA } };
            case_steal_n = 0;
            run_sample(r, &s, (model_id)md, 12);
            for (int e = 0; e < N_EX; e++)
                rig_free(&r[e]);
        }
    g_calls_raise = false;
    g_calls = g_calls_plain = false;
    g_calls_charge = 0;
    g_stall = 0;
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void bench(uint64_t seed)
{
    rng_state = seed;
    fill_pattern(seed);
    seq_len = gen_sequence(MD_NMOS, seq_code, 300);
    seq_period = 0;
    seq_first = 0;
    memset(seq_regs, 0, sizeof seq_regs);
    seq_regs[4] = 0x04;
    const exec_id ex[] = { EX_I, EX_R, EX_C };
    for (size_t i = 0; i < UAM_ARRAY_LEN(ex); i++) {
        double best = 1e9;
        uint64_t insns = 0;
        for (int k = 0; k < 5; k++) {
            rig g;
            rig_make(&g, MD_NMOS, ex[i], 0);
            seq_setup(&g);
            test_busram_set_period(g.lo, 0, 0);
            const uint64_t i0 = uam_hart_icount(g.h);
            const double t = now_s();
            uam_machine_run(g.m, 2000000);
            const double dt = now_s() - t;
            insns = uam_hart_icount(g.h) - i0;
            if (dt < best)
                best = dt;
            if (k == 0) {
                uam_exec_stats es;
                uam_hart_get_stats(g.h, &es);
                printf("bench %c: %llu blocks translated, %llu run, %.1f ms translating\n", exec_letter[ex[i]],
                       ULL(es.blocks_translated), ULL(es.blocks_executed), es.translate_ns / 1e6);
            }
            rig_free(&g);
        }
        printf("bench %c: %llu instructions, %.1f ns an instruction (best of 5)\n", exec_letter[ex[i]], ULL(insns),
               best * 1e9 / (double)insns);
    }
}

/* ---- a firmware image on 6502-test ------------------------------------------------------ */

typedef struct image_run {
    uint64_t digest, cycles, icount, n_diff, by_kind[6], own_reads;
    double   seconds;
} image_run;

static uint64_t img_diffs[6];
static uam_stepped_diff img_first[6];
static uam_hart *img_hart;
static model_id img_model;
static uint64_t img_unaccepted;
static void img_diff(void *ctx, const uam_stepped_diff *d)
{
    (void)ctx;
    if (!img_diffs[d->kind]++)
        img_first[d->kind] = *d;
    if (accept(img_model, uam_stepped_peek(img_hart, d->pc), d) < 0 && !img_unaccepted++)
        fprintf(stderr, "image: a disagreement not accepted: kind %u at %04llx, table cycle %d, IR %d, address %04llx\n",
                d->kind, ULL(d->pc), d->cycle, d->ir, ULL(d->addr));
}

/* The image run on 6502-test (bus=1) to `insns` instructions on executor e. */
static bool image_once(const char *path, const char *model, exec_id e, uint64_t insns, image_run *out)
{
    uam_board_option o[3] = { { "clock", "cycle" }, { "bus", "1" }, { "model", model } };
    const uam_board_config cfg = { .options = o, .n_options = model ? 3 : 2 };
    uam_world *w = uam_world_new();
    if (test_board_m6502.build(w, &cfg) != UAM_OK) {
        uam_world_free(w);
        return false;
    }
    uam_machine *m = uam_world_machine(w, 0);
    uam_hart *h = uam_machine_hart(m, 0);
    memset(img_diffs, 0, sizeof img_diffs);
    img_hart = h;
    img_model = !model ? MD_NMOS : !strcmp(model, "65c02") ? MD_W65 : !strcmp(model, "r65c02") ? MD_R65
              : !strcmp(model, "2a03") ? MD_2A03 : MD_NMOS;
    if ((e == EX_R || e == EX_C)
        && uam_hart_set_stepped(h, &bus_table_6502, e == EX_R ? UAM_STEPPED_REFERENCE : UAM_STEPPED_CHECK,
                                img_diff, NULL) != UAM_OK) {
        uam_world_free(w);
        return false;
    }
    uam_image_info info = { 0 };
    if (uam_world_seal(w) != UAM_OK
        || uam_load_image(uam_hart_space(h), h, path, uam_machine_reset_pc(m), &info) != UAM_OK) {
        uam_world_free(w);
        return false;
    }
    uam_machine_reset(m, info.entry);
    if (e == EX_J && !uam_machine_set_jit(m, true)) {
        uam_world_free(w);
        return false;
    }
    const double t = now_s();
    uam_machine_run(m, insns);
    out->seconds = now_s() - t;
    uam_snapshot *snap = NULL;
    out->digest = uam_snapshot_take(m, &snap) == UAM_OK ? uam_snapshot_digest(snap) : 0;
    uam_snapshot_free(snap);
    out->cycles = uam_hart_cycles(h);
    out->icount = uam_hart_icount(h);
    out->n_diff = 0;
    for (int k = 0; k < 6; k++)
        out->n_diff += out->by_kind[k] = img_diffs[k];
    uam_stepped_stats st = { 0 };
    uam_hart_stepped_stats(h, &st);
    out->own_reads = st.own_reads;
    uam_world_free(w);
    return true;
}

/* `--image FILE [--model M] [--insns N]`: the firmware on the bus-timed interpreter, the
 * JIT and the stepped interpreter in both modes: I = J = C (the state digest, cycles,
 * instructions), every disagreement of the table told by kind, and the speed of each. */
static int image_mode(const char *path, const char *model, uint64_t insns)
{
    static const char *const kind[6] = { "table-only", "unmade-write", "ir-only", "offset", "cycles", "sample" };
    image_run r[N_EX];
    for (int e = 0; e < N_EX; e++) {
        if (!image_once(path, model, (exec_id)e, insns, &r[e])) {
            fprintf(stderr, "test_bus_6502: %s: the image does not run on 6502-test\n", path);
            return 1;
        }
        printf("image %c: digest %016llx, %llu instructions, %llu cycles, %.1f ns an instruction", exec_letter[e],
               ULL(r[e].digest), ULL(r[e].icount), ULL(r[e].cycles), r[e].seconds * 1e9 / (double)r[e].icount);
        if (e == EX_R || e == EX_C) {
            printf("; disagreements:");
            for (int k = 0; k < 6; k++)
                if (r[e].by_kind[k])
                    printf(" %s %llu (first at %04llx, table cycle %d, IR %d)", kind[k], ULL(r[e].by_kind[k]),
                           ULL(img_first[k].pc), img_first[k].cycle, img_first[k].ir);
            printf("; own reads %llu", ULL(r[e].own_reads));
        }
        printf("\n");
    }
    for (int e = EX_J; e < N_EX; e++)
        if (e != EX_R)
            CHECK(r[e].digest == r[EX_I].digest && r[e].cycles == r[EX_I].cycles && r[e].icount == r[EX_I].icount,
                  "image: %c ends as I", exec_letter[e]);
    CHECK(img_unaccepted == 0, "image: every disagreement accepted (%llu not)", ULL(img_unaccepted));
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

int main(int argc, char **argv)
{
    uint64_t seed = 0x6502;
    uam_log_set_threshold(UAM_LOG_ERROR);
    bool long_mode = false, do_bench = false;
    const char *image = NULL, *model = NULL;
    uint64_t insns = 2000000;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--long"))
            long_mode = true;
        else if (!strcmp(argv[i], "--bench"))
            do_bench = true;
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)
            seed = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--image") && i + 1 < argc)
            image = argv[++i];
        else if (!strcmp(argv[i], "--model") && i + 1 < argc)
            model = argv[++i];
        else if (!strcmp(argv[i], "--insns") && i + 1 < argc)
            insns = strtoull(argv[++i], NULL, 0);
    }
    if (image)
        return image_mode(image, model, insns);
    if (do_bench) {
        bench(seed);
        return 0;
    }
    n_cases = long_mode ? 96 : n_cases_short;
    long_mode_g = long_mode;
    fill_pattern(seed);
    const double t0 = now_s();
    test_refusals();
    test_opcodes(seed);
    const double t1 = now_s();
    fill_pattern(seed + 1);
    test_sequences(seed, long_mode ? 64 : 6, long_mode ? 6000 : 2500);
    const double t2 = now_s();
    const uint64_t seqs0 = seqs_run;
    test_stalls_steals(seed);
    test_steal_kinds();
    test_irq_entry_held();
    test_steal_in_stall();
    test_steal_in_entry();
    test_steal_at_wake();
    test_hold_every_line();
    test_dma_sequences(seed, long_mode ? 32 : 4, long_mode ? 6000 : 2500);
    const uint64_t seqs1 = seqs_run;
    test_answered_call();
    test_call_sequences(seed, long_mode ? 24 : 3, long_mode ? 6000 : 2500);
    printf("test_bus_6502: %llu sequences with calls (%llu answered, %llu declined)\n", ULL(seqs_run - seqs1),
           ULL(calls_answered), ULL(calls_declined));
    printf("test_bus_6502: %.1f s on single instructions, %.1f s on sequences, %.1f s on stalls and steals\n",
           t1 - t0, t2 - t1, now_s() - t2);
    printf("test_bus_6502: %llu stall and steal states, %llu sample-point sweeps with a steal, %llu sequences "
           "with the DMA, %llu cuts of an entry, an interrupt's or a reset's (%llu holding it at the limit)\n",
           ULL(t5_cases), ULL(t5_samples), ULL(seqs1 - seqs0), ULL(n_entry_cuts), ULL(n_entry_held));
    printf("test_bus_6502: a steal inside a stall: %llu runs sweeping the line, %llu cut runs\n", ULL(n_sis_cases),
           ULL(n_sis_cuts));
    printf("test_bus_6502: %llu runs with a steal across an entry, %llu cut\n", ULL(n_se_runs), ULL(n_se_cuts));
    printf("test_bus_6502: %llu cuts of a steal across the wake-up\n", ULL(n_sk_cuts));
    printf("test_bus_6502: %llu single-instruction states, %llu sample-point runs, %llu sequences (%llu "
           "writing over their code), %llu instructions and %llu interrupts in I's runs, %llu cut runs\n",
           ULL(cases_run), ULL(sample_runs), ULL(seqs_run), ULL(seq_selfmod), ULL(seq_insns), ULL(seq_irqs),
           ULL(seq_cuts));
    CHECK(seq_irqs > 10 * seqs_run, "the sequences took %llu interrupts", ULL(seq_irqs));
    for (int x = 0; x < N_XC; x++)   /* each accepted exception still is one (seen) */
        CHECK(xc_seen[x] > 0 && (xc_kind_seen[x] & xc_kind[x]) == xc_kind[x], "the accepted exception %s seen",
              xc_name[x]);
    printf("accepted:");
    for (int x = 0; x < N_XC; x++)
        printf(" %s %llu", xc_name[x], ULL(xc_seen[x]));
    printf("\n%d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
