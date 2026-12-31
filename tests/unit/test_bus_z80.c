/*
 * test_bus_z80.c - The Z80's differential bus-timing test (REDESIGN 23.6, 23.11, stage T6):
 * the bus-timed interpreter, the bus-timed JIT and the stepped interpreter
 * (src/include/uam/stepped.h), driven by an independent bus-cycle table
 * (unit/bus_table_z80.c), make the same device accesses at the same T-states with the
 * same values and end in the same state, on both models (NMOS, CMOS); and the schedule's
 * T-states against an expectation derived by hand from the Z80 CPU user manual (part 5).
 *
 * The rig: one hart on a cycle clock (ratio 1), a code RAM at 0x0000-0x0FFF (one whole
 * page, laid out so in T4 when code in a region that did not hold its page's base missed
 * its own writes, which it no longer does: unit/test_code_pages.c; the interrupt entries
 * 0x0038 and 0x0066 in it), two logging memory devices
 * (tests/boards/busram.h: every data access logged with its T-state, address, value,
 * kind) at 0x1000-0x1FFF and 0x2000-0xFFFF, and a third over the whole I/O space
 * (UAM_Z80_IO_BASE, the port address decoded whole). The low device's line (a write of
 * bit 0 at LINE_AT, or its timer) is /INT; the I/O device's (a write at port NMI_PORT, or
 * its timer) is /NMI. Four executors: the bus-timed interpreter (I), the bus-timed JIT
 * (J), the stepped interpreter in its reference mode (R: the table decides) and in its
 * check mode (C: the IR decides where they disagree).
 *
 *   1. Every opcode of every page (main, CB, ED, DD, FD, DD CB, FD CB) on both models,
 *      from several states (every flag set or clear: conditions taken and not; BC and B
 *      at 1 and not: block instructions ending and repeating; A equal to the byte CPIR
 *      reads or not; IX/IY displacements of both signs; addresses at a region's edges),
 *      one instruction each (an instruction and its continuation where the core runs them
 *      as one: an ignored prefix, EI): I = J = C exactly (log, T-states, registers,
 *      interrupt state, memory), R = I but for what the accepted exceptions name, and
 *      every disagreement the stepped interpreter reports is one of them.
 *   2. The sample point: for every opcode of every page (two states), /INT raised at each
 *      T-state of the instruction (the device's timer), interrupts enabled in IM 1: the
 *      instruction after which the interrupt is taken, I = J = C = R; EI with interrupts
 *      off (its one-instruction latency) in each interrupt mode, and /NMI raised at each
 *      T-state of the main page's instructions.
 *   3. Generated instruction sequences (seeded, deterministic), looping with a periodic
 *      interrupt in IM 0, 1 and 2 and a handler: I = J = C over the whole run (log, state
 *      digest); cut by the time limit at several points, snapshotted and restored on a
 *      fresh machine of the same executor and of another: the whole run's end each time;
 *      every disagreement C reports accepted.
 *   4. Stalls and steals (REDESIGN 23.4, T5's cases): every opcode with every access
 *      stalling a T-state (a device's WAIT), with a steal of 2 or 3 T-states armed at each
 *      T-state of the instruction (uam_hart_steal: a bus request), the sample point with
 *      both; by hand, where a steal lands (each cut at every limit); sequences with the
 *      DMA, cut and restored; a steal due at each T-state across an interrupt's entry whose
 *      accesses stall, cut and restored, and across the entry that wakes HALT, by hand, cut at
 *      every T-state, in a world on both runners, recorded and replayed; a hold for one line
 *      holding another at that boundary (/INT and /NMI, one late), as it stands.
 *   5. Probes: an instruction of each machine-cycle pattern against T-states derived by
 *      hand from the manual (the reasoning beside each), on I and J with the brick, and on
 *      a hart without it (every access at the instruction's static end, as before step 10);
 *      EI's latency by hand (the instruction after which /INT is taken, for the line raised
 *      at each T-state, uncut, cut by the time limit and with a pc hook ending the block at
 *      EI) on every executor; an interrupt's entry held at the time limit where its
 *      stalled pushes and vector reads would not fit (REDESIGN 23.18, irq-entry-past),
 *      cut at every T-state and run on, on every executor.
 *   6. Refusals; a bus-timed hart without the placement; z80-test's bus option.
 *
 * The accepted exceptions: none. The table and the lifter agree on every access, T-state,
 * count and poll the test reaches (REDESIGN 23.19 T6); an exception would be named in
 * accept() with its reason and would have to be seen.
 *
 * `test_bus_z80 --long` runs many more states and sequences; `--bench` reports the
 * stepped interpreter's speed against the bus-timed interpreter's; `--seed N` another
 * seed; `--image FILE [--insns N]` runs a firmware image on z80-test (bus=1) on the four
 * executors: I = J = C, the table's disagreements counted by kind.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/boards.h"
#include "uam/bus.h"
#include "uam/clock.h"
#include "uam/isa/riscv.h"
#include "uam/isa/z80.h"
#include "uam/link.h"
#include "uam/loader.h"
#include "uam/record.h"
#include "uam/snapshot.h"
#include "uam/stepped.h"
#include "uam/world.h"

#include "../../isa/z80/z80.h"
#include "bus_calls.h"
#include "bus_table_z80.h"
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

typedef enum { MD_NMOS, MD_CMOS, N_MODELS } model_id;
static const uam_z80_config *const model_cfg[N_MODELS] = { &uam_z80_nmos_ref, &uam_z80_cmos_ref };
static const char *const model_name[N_MODELS] = { "nmos", "cmos" };

typedef enum { EX_I, EX_J, EX_R, EX_C, N_EX } exec_id;
static const char exec_letter[N_EX] = { 'I', 'J', 'R', 'C' };

/* ---- the accepted exceptions (none) ------------------------------------------------ */

/* Which accepted exception a disagreement is (-1: none). */
static int accept(const uam_stepped_diff *d)
{
    (void)d;
    return -1;
}

/* ---- the rig -------------------------------------------------------------------------- */

#define CODE_SIZE 0x1000u
#define LO_BASE   0x1000u
#define HI_BASE   0x2000u
#define LINE_AT   0x1FFFu   /* /INT: a write of bit 0 there (the low device) */
#define DMA_AT    0x1FFEu   /* a write there steals its value's T-states (g_dma) */
#define NMI_PORT  0x00F0u   /* /NMI: a write of bit 0 to the port (the I/O device) */
#define IM2_I     0x30u     /* IM 2: the vector at 0x30FF (the bus reads 0xFF in acknowledge) */
#define INT_AT    0x0038u
#define NMI_AT    0x0066u
#define MAX_DIFF  256

static uint64_t g_stall, case_steal_k, case_steal_n;
static bool g_stall_hi;   /* the stalls in `hi` alone (the stack and IM 2's vector): an allowance of 1 */
static bool g_dma;

/* With g_calls, an instrument answers the rig's calls (bus_calls.h), and the generated programs
 * have some; with g_calls_plain every one, charging g_calls_charge. */
static bool g_calls, g_calls_plain, g_calls_raise;   /* (raise: and driving the line) */
static uint32_t g_calls_charge;
static uint64_t calls_answered, calls_declined;
#define SEQ_AT    0x0200u   /* the generated sequences */
#define CALL_MARK 0x1FF0u   /* the handler's bytes */

typedef struct rig {
    uam_machine *m;
    uam_hart    *h;
    uam_device  *lo, *hi, *io;
    bool         whole;     /* the devices' bytes to be copied whole at the next state */
    model_id     md;
    exec_id      ex;
    uam_stepped_diff diff[MAX_DIFF];
    unsigned     n_diff;
    uint64_t     irq_icount, n_irq;
    bus_calls    calls;
} rig;

static rig *cur_rig[N_EX];
/* test_irq_entry_held's world: called before sealing (NULL: nothing); with g_grant_check
 * the interrupt hook counts the entries that left the machine past its time limit (a
 * world's grant inside a turn). */
static void (*g_before_seal)(rig *g);
static bool g_grant_check;
static uint64_t n_grant_checks, n_grant_past;
static void diff_to_cur(void *ctx, const uam_stepped_diff *d)
{
    rig *g = cur_rig[(uintptr_t)ctx];
    if (g->n_diff < MAX_DIFF)
        g->diff[g->n_diff++] = *d;
}
/* The interrupts taken, in order (test_hold_every_line): their lines and instruction. */
static uint64_t g_took_lines[8], g_took_ic[8];
static unsigned g_took_n;

static uam_hook_action irq_to_cur(void *ctx, uam_cpu *cpu, const uam_interrupt *irq)
{
    (void)cpu;
    rig *g = cur_rig[(uintptr_t)ctx];
    if (g_took_n < 8) {
        g_took_lines[g_took_n] = irq ? irq->lines : 0;
        g_took_ic[g_took_n++] = uam_hart_icount(g->h);
    }
    if (!g->n_irq++)
        g->irq_icount = uam_hart_icount(g->h);
    const uint64_t limit = g_grant_check ? uam_machine_max_time(g->m) : 0;
    if (limit) {   /* the entry made: the machine's time (the hart's) at or before its limit */
        n_grant_checks++;
        n_grant_past += uam_clock_now(uam_machine_clock(g->m)) > limit;
    }
    return UAM_HOOK_CONTINUE;
}

/* A fetch from a device, or an access nothing answers (a jump or a return to a random
 * address): the run stops there, quietly and alike on every executor (the core's message
 * and halt not reached). */
static uint64_t n_faults;
static uam_hook_action exc_stop(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    (void)ctx;
    (void)cpu;
    (void)e;
    n_faults++;
    return UAM_HOOK_STOP;
}

static void rig_free(rig *g)
{
    tm_free(g->m);
    g->m = NULL;
}

/* A rig whose callbacks reach it wherever it is kept (cur_rig[slot]); `bus`: the brick. */
static void rig_make_bus(rig *g, model_id md, exec_id ex, unsigned slot, bool bus)
{
    *g = (rig){ .md = md, .ex = ex, .irq_icount = UINT64_MAX, .whole = true };
    cur_rig[slot] = g;
    g->m = tm_new(&uam_isa_z80);
    if (!g->m)
        exit(1);
    g->h = uam_machine_hart(g->m, 0);
    CHECK(uam_z80_configure(g->h, model_cfg[md]) == UAM_OK, "configure");
    uam_clock *root = uam_machine_clock(g->m);
    CHECK(uam_clock_set_hz(root, 4000000) == UAM_OK, "the clock");
    uam_clock *hc = uam_cycle_clock(g->m, "hart0.clock", root, 1, 1);
    CHECK(hc && uam_hart_set_clock(g->h, hc) == UAM_OK && uam_hart_set_unit_cost(g->h, false) == UAM_OK
          && uam_hart_set_bus_timing(g->h, bus) == UAM_OK, "a hart on a cycle clock");
    if (ex == EX_R || ex == EX_C)
        CHECK(uam_hart_set_stepped(g->h, &bus_table_z80, ex == EX_R ? UAM_STEPPED_REFERENCE : UAM_STEPPED_CHECK,
                                   diff_to_cur, (void *)(uintptr_t)slot) == UAM_OK, "stepped");
    uam_space *sp = uam_machine_space(g->m);
    CHECK(uam_space_map_ram(sp, "code", 0, CODE_SIZE) == UAM_OK, "code RAM");
    g->lo = test_busram_create(g->m, "lo", LO_BASE, 0x1000);
    g->hi = test_busram_create(g->m, "hi", HI_BASE, 0xE000);
    g->io = test_busram_create(g->m, "io", (uint32_t)UAM_Z80_IO_BASE, 0x10000);
    CHECK(g->lo && g->hi && g->io && uam_space_map_device(sp, g->lo, LO_BASE, 0x1000, NULL) == UAM_OK
          && uam_space_map_device(sp, g->hi, HI_BASE, 0xE000, NULL) == UAM_OK
          && uam_space_map_device(sp, g->io, UAM_Z80_IO_BASE, 0x10000, NULL) == UAM_OK
          && uam_device_set_clock(g->lo, hc) == UAM_OK && uam_device_set_clock(g->hi, hc) == UAM_OK
          && uam_device_set_clock(g->io, hc) == UAM_OK
          && uam_wire_named(g->m, "lo:irq", "hart0:int") == UAM_OK
          && uam_wire_named(g->m, "io:irq", "hart0:nmi") == UAM_OK, "the devices");
    test_busram_set_line_at(g->lo, LINE_AT);
    test_busram_set_line_at(g->io, (uint32_t)UAM_Z80_IO_BASE + NMI_PORT);
    if (g_stall && g_stall_hi)
        CHECK(test_busram_set_stall(g->hi, g_stall) == UAM_OK, "the stalls");
    else if (g_stall)
        CHECK(test_busram_set_stall(g->lo, g_stall) == UAM_OK && test_busram_set_stall(g->hi, g_stall) == UAM_OK
              && test_busram_set_stall(g->io, g_stall) == UAM_OK, "the stalls");
    if (g_dma)
        CHECK(test_busram_set_dma(g->lo, g->h, DMA_AT, 7) == UAM_OK, "the DMA");
    if (g_calls) {
        g->calls = (bus_calls){ .m = g->m, .acc = "af", .acc_mask = 0xFFFF, .line_at = LINE_AT, .mark = CALL_MARK, .elsewhere = SEQ_AT,
                                .plain = g_calls_plain, .raise = g_calls_raise, .charge = g_calls_charge };
        CHECK(bus_calls_place(&g->calls), "the instrument");
    }
    if (g_before_seal)
        g_before_seal(g);
    tm_seal_at(g->m, 0x0100);
    if (ex == EX_J)
        CHECK(uam_machine_set_jit(g->m, true), "the JIT");
    if (ex == EX_R || ex == EX_C)
        CHECK(!uam_machine_set_jit(g->m, true), "a stepped hart refuses the JIT");
    uam_hart_add_irq_hook(g->h, irq_to_cur, (void *)(uintptr_t)slot);
    uam_hart_add_exc_hook(g->h, exc_stop, NULL);
}

static void rig_make(rig *g, model_id md, exec_id ex, unsigned slot) { rig_make_bus(g, md, ex, slot, true); }

/* ---- memory and logs ------------------------------------------------------------------ */

static uint8_t mem_of(rig *g, uint32_t a)
{
    a &= 0xFFFF;
    if (a >= HI_BASE)
        return test_busram_bytes(g->hi)[a - HI_BASE];
    if (a >= LO_BASE)
        return test_busram_bytes(g->lo)[a - LO_BASE];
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

/* The code RAM's bytes (the devices' writes are in their logs, with their values); with
 * `devices`, theirs too. */
static uint64_t mem_hash_of(rig *g, bool devices)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    if (devices) {
        h = words(h, test_busram_bytes(g->lo), 0x1000);
        h = words(h, test_busram_bytes(g->hi), 0xE000);
        h = words(h, test_busram_bytes(g->io), 0x10000);
    }
    return words(h, uam_bus_region(uam_machine_bus(g->m), "code")->host, CODE_SIZE);
}
static uint64_t mem_hash(rig *g) { return mem_hash_of(g, false); }

typedef struct ent { uint64_t t; uint32_t addr; uint8_t v; uint8_t w; } ent;

static int ent_cmp(const void *a, const void *b)
{
    const ent *x = a, *y = b;
    if (x->t != y->t) return x->t < y->t ? -1 : 1;
    if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
    return (int)x->w - (int)y->w;
}

/* The devices' logs, merged by time (times relative to t0). */
static size_t gather(rig *g, ent *out, size_t max, uint64_t t0)
{
    size_t n = 0;
    uam_device *d[3] = { g->lo, g->hi, g->io };
    for (int k = 0; k < 3; k++) {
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
    test_busram_clear(g->io);
    g->n_diff = 0;
    g->n_irq = 0;
    g->irq_icount = UINT64_MAX;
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
    static const uint8_t v[] = { 0x00, 0x01, 0x7F, 0x80, 0xFE, 0xFF };
    return rn(3) ? v[rn(sizeof v)] : (uint8_t)rnd();
}
/* An address in the memory devices, at their edges often. */
static uint16_t pick16(void)
{
    static const uint16_t v[] = { 0x1000, 0x1FFF, 0x2000, 0x7FFF, 0xFFFF, 0xFFFE, 0x1001 };
    return rn(3) ? v[rn(sizeof v / sizeof v[0])] : (uint16_t)(0x1000 + rn(0xF000));
}

/* ---- the code RAM ----------------------------------------------------------------------- */

/* The interrupt handlers: /INT's (at 0x0038; IM 2's vector points there too) lowers the
 * line and returns with interrupts on; /NMI's (0x0066) lowers its line and returns. With
 * the DMA, /INT's starts a transfer of 3 T-states too. */
static const uint8_t int_handler[] = {
    0xF5,                                   /* PUSH AF */
    0xAF,                                   /* XOR A */
    0x32, LINE_AT & 0xFF, LINE_AT >> 8,     /* LD (LINE_AT),A */
    0xF1,                                   /* POP AF */
    0xFB,                                   /* EI */
    0xED, 0x4D,                             /* RETI */
};
static const uint8_t int_handler_dma[] = {
    0xF5, 0x3E, 0x03, 0x32, DMA_AT & 0xFF, DMA_AT >> 8,   /* PUSH AF; LD A,3; LD (DMA_AT),A */
    0xAF, 0x32, LINE_AT & 0xFF, LINE_AT >> 8, 0xF1, 0xFB, 0xED, 0x4D,
};
static const uint8_t nmi_handler[] = {
    0xF5, 0xAF, 0xD3, NMI_PORT & 0xFF,      /* PUSH AF; XOR A; OUT (NMI_PORT),A (A = 0: port 0x00F0) */
    0xF1, 0xED, 0x45,                       /* POP AF; RETN */
};

static uint8_t code_image[CODE_SIZE];

static void code_base(void)
{
    memset(code_image, 0x00, sizeof code_image);   /* NOPs */
    memcpy(code_image + INT_AT, g_dma ? int_handler_dma : int_handler,
           g_dma ? sizeof int_handler_dma : sizeof int_handler);
    memcpy(code_image + NMI_AT, nmi_handler, sizeof nmi_handler);
}

static void load_image(rig *g)
{
    uam_bus_load_bytes(uam_machine_bus(g->m), 0, code_image, CODE_SIZE);
    uam_hart_flush(g->h);   /* (a load is no guest write: the translations of the code go here) */
}

/* ---- the state ---------------------------------------------------------------------------- */

typedef struct state {
    uint16_t af, bc, de, hl, ix, iy, sp, af2, bc2, de2, hl2, pc;
    uint8_t  i, im;
    bool     iff;
    uint8_t  code[6];
} state;

static uint8_t pattern[0x10000];
static uint8_t io_pattern[0x10000];

static void restore_memory(rig *g)
{
    memcpy(test_busram_bytes(g->lo), pattern + LO_BASE, 0x1000);
    memcpy(test_busram_bytes(g->hi), pattern + HI_BASE, 0xE000);
    memcpy(test_busram_bytes(g->io), io_pattern, 0x10000);
}

/* The devices back to the pattern: the bytes their logs say were written (all of them if a
 * log overflowed); a whole copy the first time. */
static void undo_writes(rig *g, bool *whole)
{
    if (*whole) {
        restore_memory(g);
        *whole = false;
        return;
    }
    uam_device *d[3] = { g->lo, g->hi, g->io };
    const uint8_t *from[3] = { pattern + LO_BASE, pattern + HI_BASE, io_pattern };
    const uint32_t base[3] = { LO_BASE, HI_BASE, (uint32_t)UAM_Z80_IO_BASE };
    for (int k = 0; k < 3; k++) {
        size_t n;
        uint64_t total;
        const test_busram_entry *e = test_busram_log(d[k], &n, &total);
        if (total > n) {
            restore_memory(g);
            return;
        }
        uint8_t *b = test_busram_bytes(d[k]);
        for (size_t i = 0; i < n; i++)
            if (e[i].write)
                b[e[i].addr - base[k]] = from[k][e[i].addr - base[k]];
    }
}

static void set_regs(rig *g, const state *s)
{
    uam_cpu *cpu = uam_hart_cpu(g->h);
    static const uint8_t off[11] = { Z80_AF, Z80_BC, Z80_DE, Z80_HL, Z80_IX, Z80_IY, Z80_SP, Z80_AF2, Z80_BC2,
                                     Z80_DE2, Z80_HL2 };
    const uint16_t v[11] = { s->af, s->bc, s->de, s->hl, s->ix, s->iy, s->sp, s->af2, s->bc2, s->de2, s->hl2 };
    for (int k = 0; k < 11; k++)
        uam_cpu_reg_write(cpu, off[k], 16, v[k]);
    cpu->regfile[Z80_I] = s->i;
    z80_state *zs = z80_st(cpu);
    zs->iff1 = zs->iff2 = s->iff;
    zs->im = s->im;
    uam_hart_set_pc(g->h, s->pc);
}

static void set_state(rig *g, const state *s)
{
    undo_writes(g, &g->whole);   /* (before the reset, which empties the logs) */
    uam_machine_reset(g->m, s->pc);
    code_base();
    memcpy(code_image + s->pc, s->code, sizeof s->code);
    load_image(g);
    set_regs(g, s);
    clear_logs(g);
}

/* ---- one instruction -------------------------------------------------------------------- */

#define MAX_ENT 96
#define N_REGS 16

typedef struct outcome {
    uint64_t cycles, icount, irq_at, irqs;
    uint64_t regs[N_REGS];
    uint64_t mem;
    size_t   n;
    ent      log[MAX_ENT];
} outcome;

static void outcome_of(rig *g, outcome *o, uint64_t c0, uint64_t i0)
{
    o->cycles = uam_hart_cycles(g->h) - c0;
    o->icount = uam_hart_icount(g->h) - i0;
    o->irq_at = g->irq_icount == UINT64_MAX ? UINT64_MAX : g->irq_icount - i0;
    o->irqs = g->n_irq;
    uam_cpu *cpu = uam_hart_cpu(g->h);
    static const uint8_t off[15] = { Z80_AF, Z80_BC, Z80_DE, Z80_HL, Z80_IX, Z80_IY, Z80_SP, Z80_AF2, Z80_BC2,
                                     Z80_DE2, Z80_HL2, Z80_I, Z80_RCNT, Z80_R7, Z80_WZ };
    for (int k = 0; k < 15; k++)
        o->regs[k] = uam_cpu_reg_read(cpu, off[k], k >= 11 && k <= 13 ? 8 : 16) | (uint64_t)cpu->regfile[Z80_QV] << 32 * (k == 14);
    const z80_state *zs = z80_st(cpu);
    o->regs[15] = uam_hart_pc(g->h) | (uint64_t)zs->iff1 << 16 | (uint64_t)zs->iff2 << 17 | (uint64_t)zs->im << 18
                  | (uint64_t)zs->ei_shadow << 20 | (uint64_t)zs->halted << 21 | (uint64_t)zs->nmi_pending << 22
                  | (uint64_t)uam_hart_cpu(g->h)->waiting << 23;
    o->mem = mem_hash(g);
    o->n = gather(g, o->log, MAX_ENT, c0);
}

/* R's log less the reads the accepted exceptions name (none today). */
static void drop_accepted(rig *g, outcome *o, uint64_t c0)
{
    for (unsigned i = 0; i < g->n_diff; i++) {
        const uam_stepped_diff *d = &g->diff[i];
        if (d->kind != UAM_SD_TABLE_ONLY || accept(d) < 0)
            continue;
        const uint64_t t = d->start + d->moved - c0 + (uint64_t)d->cycle;
        bool made = false;
        for (size_t k = 0; k < o->n && !made; k++)
            if (o->log[k].t == t && o->log[k].addr == (uint32_t)d->addr && !o->log[k].w) {
                memmove(&o->log[k], &o->log[k + 1], (o->n - k - 1) * sizeof o->log[0]);
                o->n--;
                made = true;
            }
        CHECK(made, "the reference mode made the table's read of %05llx at T-state %d", ULL(d->addr), d->cycle);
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
    fprintf(stderr, "    %s: %llu T-states, %llu insns, irq at %lld:", who, ULL(o->cycles), ULL(o->icount),
            o->irq_at == UINT64_MAX ? -1LL : (long long)o->irq_at);
    for (size_t i = 0; i < o->n; i++)
        fprintf(stderr, " %c%05x=%02x@%llu", o->log[i].w ? 'W' : 'R', o->log[i].addr, o->log[i].v,
                ULL(o->log[i].t));
    fputc('\n', stderr);
}

static unsigned unaccepted_report;
static bool quiet_diffs;
static uint64_t diff_kinds[6];

static bool diffs_ok(rig *g, const char *what)
{
    bool ok = true;
    for (unsigned i = 0; i < g->n_diff; i++) {
        const uam_stepped_diff *d = &g->diff[i];
        if (accept(d) >= 0)
            continue;
        ok = false;
        diff_kinds[d->kind]++;
        if (!quiet_diffs && unaccepted_report++ < 40)
            fprintf(stderr, "    %s on %s (%c): at %04llx (%02x %02x %02x %02x): disagreement kind %u what %u %s "
                    "table cycle %d ir %d addr %05llx\n", what, model_name[g->md], exec_letter[g->ex], ULL(d->pc),
                    mem_of(g, (uint32_t)d->pc), mem_of(g, (uint32_t)d->pc + 1), mem_of(g, (uint32_t)d->pc + 2),
                    mem_of(g, (uint32_t)d->pc + 3), d->kind, d->what, d->write ? "W" : "R", d->cycle, d->ir,
                    ULL(d->addr));
    }
    return ok;
}

static unsigned n_cases;
static uint64_t cases_run, sample_runs;
static bool long_mode_g;

static void describe(char *what, size_t n, const state *s)
{
    snprintf(what, n, "%02x %02x %02x %02x at %04x af=%04x bc=%04x", s->code[0], s->code[1], s->code[2], s->code[3],
             s->pc, s->af, s->bc);
}

/* One state on the four executors, `run` instructions (the comparison of part 1). Returns
 * I's T-states. */
static unsigned run_case(rig *r, const state *s, model_id md)
{
    outcome o[N_EX];
    char what[96];
    describe(what, sizeof what, s);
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
    if (case_steal_n)
        snprintf(what + strlen(what), sizeof what - strlen(what), " steal %llu@%llu", ULL(case_steal_n),
                 ULL(case_steal_k));
    else if (g_stall)
        snprintf(what + strlen(what), sizeof what - strlen(what), " stall %llu", ULL(g_stall));
    CHECK(o[EX_I].icount >= 1 && o[EX_I].cycles >= 4, "%s on %s: the instruction retired (%llu, %llu T)", what,
          model_name[md], ULL(o[EX_I].icount), ULL(o[EX_I].cycles));
    for (int e = EX_J; e < N_EX; e++) {
        const bool log = same_log(&o[EX_I], &o[e]);
        const bool st = o[EX_I].cycles == o[e].cycles && o[EX_I].icount == o[e].icount
                        && !memcmp(o[EX_I].regs, o[e].regs, sizeof o[e].regs) && o[EX_I].mem == o[e].mem;
        CHECK(log && st, "%s on %s: %c %s I", what, model_name[md], exec_letter[e],
              !log ? "makes other accesses than" : "ends in another state than");
        if (!(log && st) && n_failed < 30) {
            for (int k = 0; k < N_REGS; k++)
                if (o[EX_I].regs[k] != o[e].regs[k])
                    fprintf(stderr, "    reg %d: %llx / %llx\n", k, ULL(o[EX_I].regs[k]), ULL(o[e].regs[k]));
            if (o[EX_I].mem != o[e].mem)
                fprintf(stderr, "    memory differs\n");
            print_log("I", &o[EX_I]);
            print_log(e == EX_J ? "J" : e == EX_R ? "R" : "C", &o[e]);
        }
    }
    CHECK(diffs_ok(&r[EX_R], what) && diffs_ok(&r[EX_C], what),
          "%s on %s: every disagreement of the table and the IR accepted", what, model_name[md]);
    return (unsigned)o[EX_I].cycles;
}

/* Part 2: a line raised at T-state k of the instruction (a device's timer: `dev` 0 the low
 * device's /INT, 1 the I/O device's /NMI); the instruction count at which the interrupt is
 * taken, I = J = R = C. */
static void run_sample(rig *r, const state *s, model_id md, unsigned n_cyc, int dev)
{
    for (unsigned k = 0; k <= n_cyc; k++) {
        outcome o[N_EX];
        for (int e = 0; e < N_EX; e++) {
            set_state(&r[e], s);
            const uint64_t c0 = uam_hart_cycles(r[e].h), i0 = uam_hart_icount(r[e].h);
            test_busram_raise_at(dev ? r[e].io : r[e].lo, c0 + k);
            if (case_steal_n)
                CHECK(uam_hart_steal(r[e].h, c0 + case_steal_k, case_steal_n) == UAM_OK, "the steal");
            uam_machine_run(r[e].m, 8);   /* (past the line: a latched /NMI taken, not left pending) */
            outcome_of(&r[e], &o[e], c0, i0);
            if (e == EX_R)
                drop_accepted(&r[e], &o[e], c0);
        }
        sample_runs++;
        char what[128];
        describe(what, sizeof what, s);
        snprintf(what + strlen(what), sizeof what - strlen(what), " iff %d im %u, %s raised at T-state %u%s", s->iff,
                 s->im, dev ? "/NMI" : "/INT", k, case_steal_n ? ", a steal" : g_stall ? ", stalls" : "");
        for (int e = EX_J; e < N_EX; e++) {
            const bool same = o[EX_I].irq_at == o[e].irq_at && same_log(&o[EX_I], &o[e])
                              && !memcmp(o[EX_I].regs, o[e].regs, sizeof o[e].regs) && o[EX_I].mem == o[e].mem;
            CHECK(same, "%s on %s: %c takes the interrupt as I does (%lld, %lld)", what, model_name[md],
                  exec_letter[e], (long long)o[e].irq_at, (long long)o[EX_I].irq_at);
            if (!same && n_failed < 30) {
                for (int q = 0; q < N_REGS; q++)
                    if (o[EX_I].regs[q] != o[e].regs[q])
                        fprintf(stderr, "    reg %d: %llx / %llx\n", q, ULL(o[EX_I].regs[q]), ULL(o[e].regs[q]));
                if (o[EX_I].mem != o[e].mem)
                    fprintf(stderr, "    memory differs\n");
                print_log("I", &o[EX_I]);
                print_log("other", &o[e]);
            }
        }
        CHECK(diffs_ok(&r[EX_R], what) && diffs_ok(&r[EX_C], what), "%s on %s: every disagreement accepted", what,
              model_name[md]);
    }
}

static void fill_pattern(uint64_t seed)
{
    rng_state = seed;
    for (unsigned i = 0; i < 0x10000; i++) {
        pattern[i] = (uint8_t)rnd();
        io_pattern[i] = (uint8_t)rnd();
    }
    pattern[LINE_AT] = 0;
    pattern[DMA_AT] = 0;
    io_pattern[NMI_PORT] = 0;
    pattern[IM2_I << 8 | 0xFF] = INT_AT & 0xFF;   /* IM 2's vector: the /INT handler */
    pattern[(IM2_I + 1) << 8] = INT_AT >> 8;
}

/* The pages of opcodes: each instruction's bytes before its operands. */
enum { PG_MAIN, PG_CB, PG_ED, PG_DD, PG_FD, PG_DDCB, PG_FDCB, N_PAGES };
static const char *const page_name[N_PAGES] = { "main", "CB", "ED", "DD", "FD", "DDCB", "FDCB" };

static void code_of(unsigned pg, unsigned op, uint8_t *c)
{
    switch (pg) {
    case PG_MAIN: c[0] = (uint8_t)op; break;
    case PG_CB:   c[0] = 0xCB; c[1] = (uint8_t)op; break;
    case PG_ED:   c[0] = 0xED; c[1] = (uint8_t)op; break;
    case PG_DD:   c[0] = 0xDD; c[1] = (uint8_t)op; break;
    case PG_FD:   c[0] = 0xFD; c[1] = (uint8_t)op; break;
    case PG_DDCB: c[0] = 0xDD; c[1] = 0xCB; c[3] = (uint8_t)op; break;
    default:      c[0] = 0xFD; c[1] = 0xCB; c[3] = (uint8_t)op; break;
    }
}

/* Whether DD or FD changes what opcode op does (an index register, its halves or (IX+d)
 * in place of HL, H, L or (HL)); else the prefix is ignored. */
static bool idx_op(unsigned op)
{
    const unsigned x = op >> 6, y = (op >> 3) & 7, z = op & 7;
    if (op == 0x76)
        return false;
    if (x == 1)
        return (y >= 4 && y <= 6) || (z >= 4 && z <= 6);
    if (x == 2)
        return z >= 4 && z <= 6;
    if (x == 0)
        return (z == 1 && (y & 1)) || ((z == 1 || z == 2 || z == 3) && (y == 4 || y == 5))
               || (z >= 4 && z <= 6 && y >= 4 && y <= 6);
    return op == 0xE1 || op == 0xE3 || op == 0xE5 || op == 0xE9 || op == 0xF9 || op == 0xCB;
}

/* Whether an opcode gets the sweeps (sample points, steals at every T-state) in a short
 * run: every one of the main and ED pages; CB's (HL) forms and a register form of each
 * group; DD's and FD's that use the index register; an eighth of DD CB's and FD CB's (each
 * group's (IX+d) form, and one that copies to a register too). --long: every one. */
static bool wide(unsigned pg, unsigned op)
{
    if (long_mode_g || pg == PG_MAIN || pg == PG_ED)
        return true;
    if (pg == PG_CB)
        return (op & 7) == 6 || (op & 7) == 0;
    if (pg == PG_DD || pg == PG_FD)
        return idx_op(op);
    return (op & 7) == 6 || (pg == PG_DDCB && (op & 0x3F) == 0x01);
}

static uint32_t cyc_seen[N_PAGES][256];   /* the counts an opcode took, by bit */

static state random_state(unsigned pg, unsigned op, unsigned c)
{
    static const uint16_t at[] = { 0x0400, 0x0800, 0x0C00, 0x0A00 };
    state s = { .pc = at[c % 4], .im = 1 };   /* the draws one a statement, in this order */
    s.af = (uint16_t)rnd();
    s.bc = pick16();
    s.de = pick16();
    s.hl = pick16();
    s.ix = pick16();
    s.iy = pick16();
    s.sp = (uint16_t)(0x2002 + rn(0xDFF0));
    s.af2 = (uint16_t)rnd();
    s.bc2 = (uint16_t)rnd();
    s.de2 = (uint16_t)rnd();
    s.hl2 = (uint16_t)rnd();
    s.i = (uint8_t)rnd();
    for (int k = 0; k < 6; k++)
        s.code[k] = pick8();
    if (c % 4 == 3)
        s.sp = (uint16_t)(c & 4 ? 0x0001 : 0x2001);   /* the stack across a region's edge, and wrapping */
    code_of(pg, op, s.code);
    if (pg == PG_DDCB || pg == PG_FDCB || pg == PG_DD || pg == PG_FD) {
        static const uint8_t dv[] = { 0x00, 0x7F, 0x80, 0xFF, 0x01 };
        s.code[2] = dv[c % 5];   /* the displacement (DD CB d op, and DD op d ...) */
    }
    /* the first four: every flag set or clear (conditions taken and not), the block
     * instructions ending (BC, B at 1) or repeating */
    if (c < 4) {
        s.af = (uint16_t)((s.af & 0xFF00) | (c & 1 ? 0xFF : 0x00));
        if (c >= 2)
            s.bc = (uint16_t)(c == 2 ? 0x0101 : 0x0001);
        else
            s.bc = (uint16_t)(0x0300 | (s.bc & 0xFF));
    }
    if (c == 4 || c == 5)   /* CPIR finding the byte, or the A of the match */
        s.af = (uint16_t)(pattern[s.hl] << 8 | (s.af & 0xFF));
    if (c == 6)
        s.bc = 0x0000;   /* LDIR's 65536, INIR's 256 */
    return s;
}

static void test_opcodes(uint64_t seed)
{
    for (unsigned md = 0; md < N_MODELS; md++) {
        rig r[N_EX];
        for (int e = 0; e < N_EX; e++)
            rig_make(&r[e], (model_id)md, (exec_id)e, (unsigned)e);
        for (unsigned pg = 0; pg < N_PAGES; pg++) {
            for (unsigned op = 0; op < 256; op++) {
                rng_state = seed ^ (md * 0x100000 + pg * 0x10000 + op * 0x100);
                for (unsigned c = 0; c < n_cases; c++) {
                    const state s = random_state(pg, op, c);
                    const unsigned n = run_case(r, &s, (model_id)md);
                    cyc_seen[pg][op] |= 1u << (n & 31);
                    if (c < (long_mode_g ? 6u : 2u) && (c == 0 || wide(pg, op))) {
                        state si = s;
                        si.iff = true;
                        si.im = (uint8_t)(c % 3);
                        run_sample(r, &si, (model_id)md, n, 0);
                        if (pg == PG_MAIN && c == 0)
                            run_sample(r, &si, (model_id)md, n, 1);
                    }
                }
            }
        }
        /* EI with interrupts off, before each instruction of a few, in each mode: the
         * interrupt after the instruction after EI */
        for (unsigned im = 0; im < 3; im++)
            for (unsigned k = 0; k < 6; k++) {
                static const uint8_t after[6][4] = { { 0x00 }, { 0x7E }, { 0x34 }, { 0xED, 0xB0 },
                                                     { 0xDD, 0x34, 0x05 }, { 0xFB } };
                rng_state = seed ^ (im * 77 + k);
                state s = random_state(PG_MAIN, 0, 7);
                s.iff = false;
                s.im = (uint8_t)im;
                s.i = IM2_I;
                s.code[0] = 0xFB;
                memcpy(s.code + 1, after[k], 4);
                run_sample(r, &s, (model_id)md, 4 + 23, 0);
                run_sample(r, &s, (model_id)md, 4 + 23, 1);
            }
        for (int e = 0; e < N_EX; e++)
            rig_free(&r[e]);
    }
    /* the conditions' and the repeats' counts both seen */
    static const struct { unsigned pg, op; } two[] = {
        { PG_MAIN, 0x10 }, { PG_MAIN, 0x20 }, { PG_MAIN, 0x38 }, { PG_MAIN, 0xC0 }, { PG_MAIN, 0xC4 },
        { PG_MAIN, 0xF8 }, { PG_MAIN, 0xFC }, { PG_ED, 0xB0 }, { PG_ED, 0xB1 }, { PG_ED, 0xB2 }, { PG_ED, 0xB3 },
        { PG_ED, 0xB8 }, { PG_ED, 0xB9 }, { PG_ED, 0xBA }, { PG_ED, 0xBB }, { PG_DD, 0xC0 },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(two); i++)
        CHECK(__builtin_popcount(cyc_seen[two[i].pg][two[i].op]) >= 2, "%s %02x: taken and not (or repeating and not) "
              "seen", page_name[two[i].pg], two[i].op);
}

/* ---- 3: generated sequences -------------------------------------------------------------- */

/* The length of the instruction at c (an ignored DD/FD: 1). */
static unsigned insn_len(const uint8_t *c)
{
    unsigned p = 0;
    if (c[0] == 0xDD || c[0] == 0xFD) {
        if (c[1] == 0xDD || c[1] == 0xFD || c[1] == 0xED)
            return 1;
        p = 1;
    }
    const uint8_t op = c[p];
    if (op == 0xCB)
        return p ? 4 : 2;
    if (op == 0xED)
        return (c[1] & 0xC7) == 0x43 ? 4 : 2;
    const unsigned x = op >> 6, y = (op >> 3) & 7, z = op & 7;
    unsigned n = p + 1;
    if (p && op != 0x76 && ((x == 0 && y == 6 && z >= 4 && z <= 6) || (x == 1 && (y == 6 || z == 6)) || (x == 2 && z == 6)))
        n++;
    if (x == 0) {
        if ((z == 0 && y >= 2) || z == 6) n += 1;
        else if ((z == 1 && !(y & 1)) || (z == 2 && y >= 4)) n += 2;
    } else if (x == 3) {
        if (z == 2 || z == 4 || (z == 3 && y == 0) || (z == 5 && y == 1)) n += 2;
        else if (z == 6 || (z == 3 && (y == 2 || y == 3))) n += 1;
    }
    return n;
}

/* Whether a sequence takes the opcode op of page pg: no jumps away, no calls and returns,
 * no HALT, DI, IM, LD I,A, RETN/RETI, nothing that moves SP to code. */
static bool safe(unsigned pg, uint8_t op)
{
    if (pg == PG_CB || pg == PG_DDCB || pg == PG_FDCB)
        return true;
    if (pg == PG_ED)
        return (op & 0xC7) != 0x45 && (op & 0xC7) != 0x46 && op != 0x47 && !((op & 0xC7) == 0x43 && op == 0x7B);
    if (op == 0xDD || op == 0xFD || op == 0xED || op == 0xCB)
        return false;   /* (prefixes: their pages are chosen apart) */
    const unsigned x = op >> 6, z = op & 7;
    if (op == 0x76 || op == 0xF3 || op == 0xF9 || op == 0xE9 || op == 0xC9 || op == 0xC3 || op == 0xCD)
        return false;
    if (x == 3 && (z == 0 || z == 2 || z == 4 || z == 7))
        return false;
    return true;
}

static bool is_jr(const uint8_t *c) { return c[0] == 0x10 || c[0] == 0x18 || (c[0] & 0xE7) == 0x20; }

#define SEQ_MAX 0x0C00u

static uint8_t seq_code[SEQ_MAX];
static size_t seq_len;
static uint64_t seq_period, seq_first;
static state seq_regs;

/* A sequence: random safe instructions with operands, BC/DE/HL set before the block ones,
 * short forward relative jumps to an instruction's start, then a jump back to its start. */
static size_t gen_sequence(uint8_t *code, size_t max)
{
    size_t n = 0, starts[1024], ns = 0, jr[256], nj = 0;
    while (n + 24 < max && ns < 1000) {
        const unsigned r = rn(100);
        const unsigned pg = r < 62 ? PG_MAIN : r < 72 ? PG_CB : r < 82 ? PG_ED : r < 88 ? PG_DD : r < 94 ? PG_FD
                          : r < 97 ? PG_DDCB : PG_FDCB;
        uint8_t op;
        do
            op = (uint8_t)rnd();
        while (!safe(pg, op));
        if (g_calls && !rn(8)) {   /* RST, at times prefixed or behind EI */
            const unsigned how = rn(6);
            starts[ns++] = n;
            if (how < 2)
                code[n++] = how ? 0xDD : 0xFB;
            code[n++] = (uint8_t)(0xC7 | rn(8) << 3);
        }
        uint8_t c[6];
        for (int k = 0; k < 6; k++)
            c[k] = pick8();
        code_of(pg, op, c);
        if ((pg == PG_ED && (op & 0xE4) == 0xA0) ) {   /* a block instruction: short and in the devices */
            static const uint8_t pre[] = { 0x01, 0x03, 0x02, 0x11, 0x40, 0x30, 0x21, 0x80, 0x40 };
            starts[ns++] = n;
            memcpy(code + n, pre, 3);
            n += 3;
            starts[ns++] = n;
            memcpy(code + n, pre + 3, 3);
            code[n + 1] = (uint8_t)rnd();
            n += 3;
            starts[ns++] = n;
            memcpy(code + n, pre + 6, 3);
            code[n + 1] = (uint8_t)rnd();
            n += 3;
        }
        if ((pg == PG_MAIN && (op == 0x32 || op == 0x22 || op == 0x3A || op == 0x2A)) || (pg == PG_ED && (op & 0xC7) == 0x43))
            c[pg == PG_ED ? 3 : 2] |= 0x10;   /* (nn) in the devices */
        const unsigned len = insn_len(c);
        starts[ns++] = n;
        memcpy(code + n, c, len);
        if (pg == PG_MAIN && is_jr(c) && nj < 256)
            jr[nj++] = ns - 1;
        n += len;
    }
    starts[ns] = n;
    for (size_t k = 0; k < nj; k++) {   /* to the start of one of the next instructions */
        const size_t i = jr[k], to = i + 1 + rn(3);
        const size_t t = to <= ns ? starts[to] : starts[ns];
        code[starts[i] + 1] = (uint8_t)(t - (starts[i] + 2));
    }
    for (int k = 0; k < 4; k++) {   /* the loop back (repeated: a jump lands on one) */
        code[n++] = 0xC3;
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
    uam_device *d[3] = { g->lo, g->hi, g->io };
    for (int k = 0; k < 3; k++) {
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

static void seq_setup(rig *g)
{
    uam_machine_reset(g->m, SEQ_AT);
    restore_memory(g);
    code_base();
    memcpy(code_image + SEQ_AT, seq_code, seq_len);
    load_image(g);
    set_regs(g, &seq_regs);
    clear_logs(g);
    test_busram_set_period(g->lo, uam_hart_cycles(g->h) + seq_first, seq_period);
    if (g_dma)   /* and steals of 2 T-states every 17 */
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
            seq_len = gen_sequence(seq_code, 200 + rn(400));
            seq_period = 60 + rn(400);
            seq_first = 5 + rn(200);
            seq_regs = random_state(PG_MAIN, 0, 8);
            seq_regs.pc = SEQ_AT;
            seq_regs.sp = (uint16_t)(0xF000 + rn(0x800));
            seq_regs.iff = true;
            seq_regs.im = (uint8_t)(q % 3);
            seq_regs.i = IM2_I;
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
                seq_forward[e] = !test_busram_backwards(g.lo) && !test_busram_backwards(g.hi)
                                 && !test_busram_backwards(g.io);
                if (e == EX_R || e == EX_C) {
                    uam_stepped_stats st;
                    uam_hart_stepped_stats(g.h, &st);
                    CHECK(test_busram_syncs(g.hi) >= st.cycles && st.cycles + st.answered * 1 >= whole[e].icount
                              && st.answered == g.calls.answered,
                          "sequence %u on %s (%c): the devices synced every T-state (%llu, %llu stepped)", q,
                          model_name[md], exec_letter[e], ULL(test_busram_syncs(g.hi)), ULL(st.cycles));
                    quiet_diffs = true;
                    seq_diffs_ok[e] = diffs_ok(&g, "sequence");
                    quiet_diffs = false;
                }
                if (e == EX_I)
                    seq_insns += whole[e].icount;
                calls_answered += g.calls.answered;
                calls_declined += g.calls.declined;
                rig_free(&g);
            }
            if (!intact)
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
            CHECK(seq_same(&whole[EX_I], &whole[EX_R]), "sequence %u on %s: R ends as I", q, model_name[md]);
            for (unsigned c = 0; c < 3; c++) {
                const uint64_t k = 1 + rn((unsigned)run_cycles - 1);
                static const exec_id pairs[][2] = { { EX_I, EX_I }, { EX_C, EX_C }, { EX_I, EX_C }, { EX_C, EX_I },
                                                    { EX_J, EX_C }, { EX_R, EX_R }, { EX_J, EX_J } };
                for (size_t p = 0; p < UAM_ARRAY_LEN(pairs); p++) {
                    const exec_id from = pairs[p][0], to = pairs[p][1];
                    rig a, b;
                    rig_make(&a, (model_id)md, from, 0);
                    seq_setup(&a);
                    const uint64_t t0 = uam_hart_cycles(a.h);
                    uam_machine_set_max_time(a.m, t0 + k);
                    uam_machine_run(a.m, 0);
                    /* (an interrupt's entry too: held where its pushes and vector reads, to
                     * stalling devices, would not fit, test_irq_entry_held) */
                    const uint64_t at = uam_hart_cycles(a.h) - t0, hpc = uam_hart_pc(a.h);
                    CHECK(at <= k, "sequence %u on %s%s: cut at %llu on %c: the hart not past it (%llu, at %04llx)", q,
                          model_name[md], g_dma ? " with the DMA" : "", ULL(k), exec_letter[from], ULL(at), ULL(hpc));
                    uam_snapshot *snap = NULL;
                    CHECK(uam_snapshot_take(a.m, &snap) == UAM_OK, "a snapshot at the cut");
                    const uint64_t irqs = a.n_irq;
                    if (from == to) {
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

/* ---- 4: stalls and steals ---------------------------------------------------------------- */

static uint64_t t5_cases, t5_samples;

static void test_stalls_steals(uint64_t seed)
{
    for (unsigned md = 0; md < N_MODELS; md++) {
        for (int pass = 0; pass < 3; pass++) {
            g_stall = pass == 0 ? 1 : pass == 2 ? 2 : 0;   /* (2: a steal inside a WAIT's states) */
            rig r[N_EX];
            for (int e = 0; e < N_EX; e++)
                rig_make(&r[e], (model_id)md, (exec_id)e, (unsigned)e);
            for (unsigned pg = 0; pg < N_PAGES; pg++)
                for (unsigned op = 0; op < 256; op++) {
                    if (!wide(pg, op))
                        continue;
                    rng_state = seed ^ (md * 0x100000 + pg * 0x10000 + op * 0x100) ^ 0x7505;
                    for (unsigned c = 0; c < (long_mode_g ? 4u : 1u); c++) {
                        state s = random_state(pg, op, c);
                        if (pass == 2) {
                            if (!long_mode_g && pg != PG_MAIN && pg != PG_ED && !(pg == PG_DD && (op & 7) == 6))
                                continue;   /* (short: the main and ED pages, and DD's (IX+d) forms) */
                            case_steal_n = 0;
                            const unsigned n = run_case(r, &s, (model_id)md);
                            state si = s;
                            si.iff = true;
                            for (unsigned k = 3; k + 1 < n; k += 4) {
                                case_steal_k = k;
                                case_steal_n = 2;
                                run_sample(r, &si, (model_id)md, n + 4, 0);
                                t5_samples++;
                            }
                            case_steal_n = 0;
                            continue;
                        }
                        if (pass == 0) {
                            const unsigned n = run_case(r, &s, (model_id)md);
                            t5_cases++;
                            if (!c && pg == PG_MAIN) {
                                state si = s;
                                si.iff = true;
                                run_sample(r, &si, (model_id)md, n + 4, 0);
                            }
                            continue;
                        }
                        g_stall = 0;
                        case_steal_n = 0;
                        const unsigned n = run_case(r, &s, (model_id)md);
                        /* (short: every T-state on the main page, every other on the rest,
                         * the opcode's parity choosing which) */
                        const unsigned step = long_mode_g || pg == PG_MAIN ? 1 : 2;
                        for (unsigned k = step == 1 ? 0 : op & 1; k <= n; k += step) {
                            case_steal_k = k;
                            case_steal_n = 2 + (k + c) % 2;
                            run_case(r, &s, (model_id)md);
                            t5_cases++;
                        }
                        if (!c && pg == PG_MAIN) {
                            state si = s;
                            si.iff = true;
                            for (unsigned k = 1; k + 1 < n; k += n > 4 ? n - 3 : 1) {
                                case_steal_k = k;
                                case_steal_n = 3;
                                run_sample(r, &si, (model_id)md, n + 3, 0);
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

/* By hand: LD A,(nn) (3A nn: 13 T-states, the read at 12) then LD A,(nn) again; a steal of
 * 3 T-states due at T-state k of the first. The Z80 halts on any machine cycle: one due
 * before the read moves it (and the next instruction's) by 3; one due after it (at 13, the
 * instruction's end) is taken at the boundary, the read unmoved; with every access waiting
 * 2 T-states, one due inside the read's wait states lands after them (the end of that
 * machine cycle) and the read is not moved. */
/* A hold is for every line (REDESIGN 23.18, ruled 2026-12-25; measured, the mechanism kept):
 * a line that rises after an instruction's poll holds that instruction's boundary, and every
 * other line waits with it, also one raised in time. NOPs (four T-states, IM 1, IFF set),
 * /INT from the low device and /NMI from the I/O device, each raised at a T-state: the
 * interrupts taken in order, by their line and the instruction after which each is taken.
 * The two cases where the hold for one line holds another (/INT in time with /NMI late at
 * T-state 3, /NMI in time with /INT late) are pinned as they stand, /NMI after instruction
 * 2 and no /INT before it: a hold per line would take /INT after instruction 1 (then
 * /NMI), or /NMI after instruction 1. Two controls: both in time (/NMI after 1), and /NMI
 * raised in the next instruction (/INT after 1, /NMI after 2). Every model and executor. */
static void test_hold_every_line(void)
{
    enum { INT_L = 0x1, NMI_L = 0x2 };
    static const struct {
        unsigned int_at, nmi_at, n;
        uint64_t lines[2], ic[2];
        const char *what;
    } c[] = {
        { 0, 3, 1, { NMI_L }, { 2 }, "/INT in time, /NMI late: /INT waits with /NMI's hold" },
        { 3, 0, 1, { NMI_L }, { 2 }, "/NMI in time, /INT late: /NMI waits with /INT's hold" },
        { 0, 0, 1, { NMI_L }, { 1 }, "both in time: /NMI first" },
        { 0, 5, 2, { INT_L, NMI_L }, { 1, 2 }, "/INT in time, /NMI in the next instruction" },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(c); i++)
        for (unsigned md = 0; md < N_MODELS; md++)
            for (int e = 0; e < N_EX; e++) {
                rig g;
                rig_make(&g, (model_id)md, (exec_id)e, 0);
                const state s = { .af = 0x1200, .sp = 0xC000, .pc = 0x0400, .im = 1, .iff = true };
                set_state(&g, &s);
                const uint64_t c0 = uam_hart_cycles(g.h), i0 = uam_hart_icount(g.h);
                g_took_n = 0;
                test_busram_raise_at(g.lo, c0 + c[i].int_at);
                test_busram_raise_at(g.io, c0 + c[i].nmi_at);
                uam_machine_set_max_time(g.m, c0 + 30);
                uam_machine_run(g.m, 0);
                bool ok = g_took_n >= c[i].n;
                for (unsigned k = 0; ok && k < c[i].n; k++)
                    ok = g_took_lines[k] == c[i].lines[k] && g_took_ic[k] - i0 == c[i].ic[k];
                CHECK(ok, "%s on %s (%c): the first taken %s after instruction %llu (want %s after %llu)", c[i].what,
                      model_name[md], exec_letter[e], g_took_n ? (g_took_lines[0] == NMI_L ? "/NMI" : "/INT") : "none",
                      ULL(g_took_n ? g_took_ic[0] - i0 : 0), c[i].lines[0] == NMI_L ? "/NMI" : "/INT", ULL(c[i].ic[0]));
                rig_free(&g);
            }
}

enum { SBH_W = 40 };   /* (the two reads by 33; then the random code's first T-states) */
static uint64_t n_sbh_cuts;

static void test_steal_by_hand(void)
{
    static const struct { unsigned k; uint64_t stall, read1, read2, end; } c[] = {
        { 0, 0, 15, 31, 29 },   /* in M1: the read 12 + 3, the next 13 + 3 + 12 + 3? (next read at 28 + 3) */
        { 5, 0, 15, 31, 29 },
        { 12, 0, 15, 31, 29 },  /* at the read's own T-state: taken before it */
        { 13, 0, 12, 28, 29 },  /* at the end: the boundary; the next instruction moved */
        { 13, 2, 12, 30, 33 },  /* inside the read's two wait states (12 + 1, 12 + 2): after them */
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(c); i++)
        for (int e = 0; e < N_EX; e++) {
            g_stall = c[i].stall;
            rig g;
            rig_make(&g, MD_NMOS, (exec_id)e, 0);
            state s = random_state(PG_MAIN, 0, 7);
            s.code[0] = 0x3A; s.code[1] = 0x00; s.code[2] = 0x30;
            s.code[3] = 0x3A; s.code[4] = 0x01; s.code[5] = 0x30;
            set_state(&g, &s);
            const uint64_t c0 = uam_hart_cycles(g.h);
            CHECK(uam_hart_steal(g.h, c0 + c[i].k, 3) == UAM_OK, "the steal");
            uam_machine_run(g.m, 2);
            ent log[8];
            const size_t n = gather(&g, log, 8, c0);
            /* the first read at 12 (+3 if the steal came before it); the second at its 12 from
             * the second instruction's start (13, plus what was taken before it, plus its
             * own wait states) */
            const uint64_t want1 = c[i].k <= 12 ? 15 : 12;
            const uint64_t start2 = 13 + 3 + c[i].stall, want2 = start2 + 12;
            CHECK(n == 2 && log[0].t == want1 && log[1].t == want2 && uam_hart_cycles(g.h) - c0 == start2 + 13 + c[i].stall,
                  "LD A,(nn) twice (%c), a steal of 3 at T-state %u, waits %llu: reads at %llu and %llu (want %llu, "
                  "%llu), %llu T-states (want %llu)", exec_letter[e], c[i].k, ULL(c[i].stall), ULL(n ? log[0].t : 0),
                  ULL(n > 1 ? log[1].t : 0), ULL(want1), ULL(want2), ULL(uam_hart_cycles(g.h) - c0),
                  ULL(start2 + 13 + c[i].stall));
            rig_free(&g);
            g_stall = 0;
            /* cut at every limit and run on (REDESIGN 23.18, the steal inside a stall decided
             * 2026-12-25): the uncut run's end, the reads at their T-states */
            seq_end whole_end = { 0 };
            uint64_t whole_r[2] = { 0, 0 };
            for (uint64_t k = 0; k < SBH_W; k++) {
                g_stall = c[i].stall;
                rig_make(&g, MD_NMOS, (exec_id)e, 0);
                set_state(&g, &s);
                const uint64_t t0 = uam_hart_cycles(g.h);
                CHECK(uam_hart_steal(g.h, t0 + c[i].k, 3) == UAM_OK, "the steal");
                if (k) {
                    uam_machine_set_max_time(g.m, t0 + k);
                    uam_machine_run(g.m, 0);
                }
                uam_machine_set_max_time(g.m, t0 + SBH_W);
                uam_machine_run(g.m, 0);
                const seq_end end = end_of(&g);
                const size_t m = gather(&g, log, 8, t0);
                const uint64_t r[2] = { m > 0 ? log[0].t : 0, m > 1 ? log[1].t : 0 };
                if (!k) {
                    whole_end = end;
                    whole_r[0] = r[0];
                    whole_r[1] = r[1];
                    CHECK(r[0] == want1 && r[1] == want2, "LD A,(nn) twice (%c), a steal at %u, waits %llu, run to "
                          "%u: the reads at %llu, %llu (want %llu, %llu)", exec_letter[e], c[i].k, ULL(c[i].stall),
                          SBH_W, ULL(r[0]), ULL(r[1]), ULL(want1), ULL(want2));
                } else {
                    CHECK(seq_same(&end, &whole_end) && r[0] == whole_r[0] && r[1] == whole_r[1],
                          "LD A,(nn) twice (%c), a steal at %u, waits %llu, cut at %llu: the uncut run's end "
                          "(T-states %llu/%llu, the reads at %llu, %llu / %llu, %llu)", exec_letter[e], c[i].k,
                          ULL(c[i].stall), ULL(k), ULL(end.cycles), ULL(whole_end.cycles), ULL(r[0]), ULL(r[1]),
                          ULL(whole_r[0]), ULL(whole_r[1]));
                    n_sbh_cuts++;
                }
                rig_free(&g);
                g_stall = 0;
            }
        }
}

/* An interrupt's entry and the time limit (REDESIGN 23.18, irq-entry-past, found in T6 and
 * closed): the limit's rule foresees the accesses an interrupt's entry makes (the ISA's
 * entry_accesses: the Z80's two pushes of the pc and IM 2's two vector reads, 4), each
 * with the machine's declared stall allowance (here the stack's and the vector's device
 * alone stalling, a T-state each: 1, so that the entry's need is exactly its 4 T-states of
 * stalls and an ISA that declared one access fewer is caught; HALT's case with all three
 * devices stalling, the blanket sum 3), as it does an instruction's: an interrupt whose entry would not fit before the limit
 * is held, the hart at the boundary with the interrupt pending, and taken at that boundary
 * when the run goes on. With the stack and the vector in devices that stall every access a
 * T-state, NOPs from 0x0400 and the line raised at the start: /INT in IM 1 and IM 2 and
 * /NMI, and HALT woken by /INT raised at T-state 10 (the wake, then the entry). By hand,
 * the limit a T-state after the first NOP's end (5): the hart at 4, at 0x0401, nothing
 * taken, the line pending; then the whole run's end and the interrupt at the same
 * instruction. And every limit from 1 to 59: the hart never past it, and the run going on
 * from there ends as the run that was not cut (cycles, count, state digest, every
 * device access and its T-state, the interrupt's instruction), on every executor, and on
 * I and J without the brick (the cost table and the stalls alone hold it as well). */
static uint64_t n_entry_held, n_entry_cuts;

/* One run of test_irq_entry_held's case c on executor e, from a fresh rig: cut at c0 + k
 * (0: not cut), then on to c0 + w. */
typedef struct entry_run {
    uint64_t at, ic, irqs, pc, irq_at;   /* at the cut: T-states, instructions, interrupts, pc */
    bool     pending, waiting;
    seq_end  end;
    uint64_t end_irq_at;
} entry_run;

enum { EC_IM1, EC_IM2, EC_NMI, EC_HALT, N_EC };

static bool g_nobus;   /* the hart without the brick: its cost table and the stalls alone */
static bool g_blanket; /* the stalls in every device (the allowance 3, the entry's 12), as the world's case */

static void entry_run_one(int e, int c, uint64_t k, uint64_t w, entry_run *o)
{
    g_stall = 1;
    g_stall_hi = c != EC_HALT && !g_blanket;   /* (HALT's with the allowance of 3: the blanket sum) */
    rig g;
    rig_make_bus(&g, MD_NMOS, (exec_id)e, 0, !g_nobus);
    g_stall_hi = false;
    state s = { .af = 0x1200, .sp = 0xC000, .pc = 0x0400, .im = c == EC_IM2 ? 2 : 1, .i = IM2_I, .iff = true };
    if (c == EC_HALT)
        s.code[0] = 0x76;
    set_state(&g, &s);
    const uint64_t c0 = uam_hart_cycles(g.h), i0 = uam_hart_icount(g.h);
    test_busram_raise_at(c == EC_NMI ? g.io : g.lo, c0 + (c == EC_HALT ? 10 : 0));
    *o = (entry_run){ 0 };
    if (k) {
        uam_machine_set_max_time(g.m, c0 + k);
        uam_machine_run(g.m, 0);
        uam_cpu *cpu = uam_hart_cpu(g.h);
        o->at = uam_hart_cycles(g.h) - c0;
        o->ic = uam_hart_icount(g.h) - i0;
        o->irqs = g.n_irq;
        o->pc = uam_hart_pc(g.h);
        o->pending = c == EC_NMI ? z80_st(cpu)->nmi_pending : test_busram_line(g.lo);
        o->waiting = cpu->waiting;
    }
    uam_machine_set_max_time(g.m, c0 + w);
    uam_machine_run(g.m, 0);
    o->end = end_of(&g);
    o->end_irq_at = g.irq_icount - i0;
    rig_free(&g);
    g_stall = 0;
}

static void test_irq_entry_held(void)
{
    static const char *const cname[N_EC] = { "/INT in IM 1", "/INT in IM 2", "/NMI", "HALT, /INT in IM 1" };
    const uint64_t W = 60;
    /* (then I and J on a hart without the brick, the cost table and the stalls alone) */
    for (int ex = 0; ex < N_EX + 2; ex++)
        for (int c = 0; c < N_EC; c++) {
            const int e = ex < N_EX ? ex : ex - N_EX, nb = ex >= N_EX;
            g_nobus = nb;
            entry_run whole;
            entry_run_one(e, c, 0, W, &whole);
            CHECK(whole.end.irqs >= 1, "%s (%c): the run not cut takes the interrupt (%llu)", cname[c], exec_letter[e],
                  ULL(whole.end.irqs));
            for (uint64_t k = 1; k < W; k++) {
                entry_run r;
                entry_run_one(e, c, k, W, &r);
                CHECK(r.at <= k, "%s (%c): cut at %llu: the hart not past it (%llu, at %04llx)", cname[c],
                      exec_letter[e], ULL(k), ULL(r.at), ULL(r.pc));
                const bool held = !r.irqs && r.ic == whole.end_irq_at && r.at < k;
                n_entry_held += held;
                if (k == 5 && c != EC_HALT && !nb)
                    CHECK(r.at == 4 && r.ic == 1 && r.pc == 0x0401 && held && r.pending,
                          "%s (%c): the limit at 5, the entry not fitting: the hart at 4 (%llu), at 0401 (%04llx), "
                          "nothing taken (%llu), the interrupt pending (%d)", cname[c], exec_letter[e], ULL(r.at),
                          ULL(r.pc), ULL(r.irqs), r.pending);
                if (k == 11 && c == EC_HALT && !nb)
                    CHECK(r.at == 10 && held && r.waiting && r.pending,
                          "%s (%c): the limit at 11: the hart waiting at 10 (%llu), nothing taken (%llu), the line "
                          "pending (%d)", cname[c], exec_letter[e], ULL(r.at), ULL(r.irqs), r.pending);
                CHECK(seq_same(&r.end, &whole.end) && r.end_irq_at == whole.end_irq_at && r.end.irqs == whole.end.irqs,
                      "%s (%c): cut at %llu and run on: the whole run's end (cycles %llu/%llu, the interrupt at "
                      "instruction %llu/%llu)", cname[c], exec_letter[e], ULL(k), ULL(r.end.cycles),
                      ULL(whole.end.cycles), ULL(r.end_irq_at), ULL(whole.end_irq_at));
                n_entry_cuts++;
            }
            g_nobus = false;
        }
    CHECK(n_entry_held >= N_EX * N_EC, "interrupts held at a limit: %llu", ULL(n_entry_held));
}

/* The same in a world (REDESIGN 23.18): the rig's machine and a second one (a hart that
 * spins) joined by a link of 1 us both ways on exact time, so that the rig runs to grants
 * 4 T-states ahead of the other machine, shorter than an interrupt's entry with its
 * allowance (12): the entry is held at every grant short of it, the machine made to move
 * (the forced turn) to where it fits, never past it (the interrupt hook: the machine's time
 * at or before its turn's limit, every entry), on the turn runner and the threaded runner,
 * every executor and case, and the rig ends as the run without a world (cycles, count,
 * every device access and its T-state, the interrupt's instruction). */
static bool g_threaded;

static void entry_world_before(rig *g)
{
    uam_world *w = uam_machine_world(g->m);
    CHECK(uam_link_hub_set_config(uam_world_link_hub(w), &(uam_link_hub_config){ .sync = UAM_LINK_EXACT })
              == UAM_OK, "the hub keeps exact time");
    CHECK(uam_machine_add_link_port(g->m, "net", "wire", 1000000) != NULL, "the rig's port");
    uam_machine *b = uam_machine_new(w, "b");
    CHECK(b && uam_machine_add_hart(b, "hart0", &uam_isa_rv32)
              && uam_space_map_ram(uam_machine_space(b), "ram", 0, 0x2000) == UAM_OK
              && uam_machine_add_link_port(b, "net", "wire", 1000000) != NULL
              && uam_clock_set_hz(uam_machine_clock(b), 1000000000u) == UAM_OK, "machine b");
    uam_space_write(uam_machine_space(b), 0x1000, 4, UAM_ACC_LE, 0x6F);   /* j . */
    uam_machine_set_reset_pc(b, 0x1000);
    if (g_threaded)
        CHECK(uam_world_add_threaded_runner(w, "threads", &(uam_threaded_runner_config){ .threads = 2 }) != NULL,
              "the threaded runner");
}

static void test_irq_entry_world(void)
{
    static const char *const cname[N_EC] = { "/INT in IM 1", "/INT in IM 2", "/NMI", "HALT, /INT in IM 1" };
    const uint64_t W = 120;
    for (int th = 0; th < 2; th++)
        for (int e = 0; e < N_EX; e++)
            for (int c = 0; c < N_EC; c++) {
                entry_run whole;
                g_blanket = true;
                entry_run_one(e, c, 0, W, &whole);
                g_blanket = false;
                g_threaded = th;
                g_before_seal = entry_world_before;
                g_stall = 1;
                rig g;
                rig_make(&g, MD_NMOS, (exec_id)e, 0);
                g_before_seal = NULL;
                state s = { .af = 0x1200, .sp = 0xC000, .pc = 0x0400, .im = c == EC_IM2 ? 2 : 1, .i = IM2_I,
                            .iff = true };
                if (c == EC_HALT)
                    s.code[0] = 0x76;
                set_state(&g, &s);
                const uint64_t c0 = uam_hart_cycles(g.h), i0 = uam_hart_icount(g.h);
                test_busram_raise_at(c == EC_NMI ? g.io : g.lo, c0 + (c == EC_HALT ? 10 : 0));
                const uint64_t checks0 = n_grant_checks, past0 = n_grant_past;
                g_grant_check = true;
                uam_world *w = uam_machine_world(g.m);
                const bool bounded = !uam_world_run(w, uam_machine_world_span(g.m, c0 + W));
                g_grant_check = false;
                seq_end end = end_of(&g);
                end.digest = whole.end.digest;   /* (the world's machine has a port: another digest) */
                CHECK(bounded && n_grant_checks > checks0 && n_grant_past == past0,
                      "%s (%c, %s runner): every entry inside its grant (%llu entries, %llu past)", cname[c],
                      exec_letter[e], th ? "threaded" : "turn", ULL(n_grant_checks - checks0),
                      ULL(n_grant_past - past0));
                CHECK(seq_same(&end, &whole.end) && g.irq_icount - i0 == whole.end_irq_at && g.n_irq == whole.end.irqs,
                      "%s (%c, %s runner): the world's run ends as the run alone (cycles %llu/%llu, %llu/%llu "
                      "interrupts)", cname[c], exec_letter[e], th ? "threaded" : "turn", ULL(end.cycles),
                      ULL(whole.end.cycles), ULL(g.n_irq), ULL(whole.end.irqs));
                rig_free(&g);
                g_stall = 0;
                g_threaded = false;
            }
}

/* A steal due inside an interrupt's entry (REDESIGN 26.16, S2, 8). An entry's accesses are the
 * interrupt's, not an instruction's, and none looks for a steal: one that falls due in them (the
 * stack stalling) is taken in the handler's first instruction, at its first access or, if it
 * makes none, at its end. NOPs at 0x0400, the line raised at the start (HALT: at T-state 10),
 * a steal of 2 or 3 due at every T-state across the first instruction, the entry and the
 * handler, whose first instruction reads, writes, pushes or makes no access (then a JR to
 * itself): every executor ends as the stepped interpreter's reference (cycles, count, state
 * digest, every device access and its T-state), and a run cut at a time limit, run on or
 * restored on another executor, as the run that was not cut. On I and J
 * without the brick too, where it is taken at the boundary behind the entry. By
 * hand, IM 1, every access waiting a T-state, a handler that begins with LD A,(HL): the entry,
 * whose cost is its two stalls, from T-state 4 to 6, the read at 12 (T-state 6 of its
 * instruction), and at 14 with a steal of 2 due at any T-state from 0 to 12. */
enum { SE_IM0, SE_IM1, SE_IM2, SE_NMI, SE_HALT, N_SE };
enum { SE_W = 64, SE_K = 44 };
static uint64_t n_se_runs, n_se_cuts;

typedef struct se_case {
    model_id md;
    int      entry;
    unsigned handler, stall, at, cycles;
    bool     nobus;   /* without the brick (I and J) */
} se_case;

static const struct { uint8_t code[6], n; } se_handler[] = {
    { { 0x7E, 0x18, 0xFE }, 3 },                     /* LD A,(HL); JR $ */
    { { 0x77, 0x7E, 0x18, 0xFE }, 4 },               /* LD (HL),A; LD A,(HL); JR $ */
    { { 0xF5, 0xF1, 0x18, 0xFE }, 4 },               /* PUSH AF; POP AF; JR $ */
    { { 0x00, 0x00, 0x7E, 0x18, 0xFE }, 5 },         /* NOP; NOP; LD A,(HL); JR $ */
};

static uint64_t se_start(rig *g, const se_case *c, exec_id e, unsigned slot)
{
    g_stall = c->stall;
    rig_make_bus(g, c->md, e, slot, !c->nobus);
    g_stall = 0;
    state s = { .af = 0x1200, .hl = 0x3100, .sp = 0xC000, .pc = 0x0400, .i = IM2_I, .iff = true,
                .im = (uint8_t)(c->entry == SE_IM0 ? 0 : c->entry == SE_IM2 ? 2 : 1) };
    if (c->entry == SE_HALT)
        s.code[0] = 0x76;
    set_state(g, &s);
    memcpy(code_image + (c->entry == SE_NMI ? NMI_AT : INT_AT), se_handler[c->handler].code, se_handler[c->handler].n);
    load_image(g);
    const uint64_t c0 = uam_hart_cycles(g->h);
    test_busram_raise_at(c->entry == SE_NMI ? g->io : g->lo, c0 + (c->entry == SE_HALT ? 10 : 0));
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
    static const char *const ename[N_SE] = { "IM 0", "IM 1", "IM 2", "/NMI", "HALT, IM 1" };
    se_case c;
    for (unsigned at = 0; at <= 13; at++)   /* (13: past the read) */
        for (int e = 0; e < N_EX; e++) {
            c = (se_case){ .entry = SE_IM1, .stall = 1, .at = at, .cycles = 2 };
            rig g;
            const uint64_t c0 = se_start(&g, &c, (exec_id)e, 0);
            se_to(&g, c0 + SE_W);
            ent log[8];
            const size_t n = gather(&g, log, 8, c0);
            CHECK(n == 3 && !log[2].w && log[2].addr == 0x3100 && log[2].t == (at < 13 ? 14 : 12),
                  "IM 1 (%c), a steal of 2 at %u: the handler's read at %llu (want %u)", exec_letter[e], at,
                  ULL(n == 3 ? log[2].t : 0), at < 13 ? 14 : 12);
            rig_free(&g);
        }
    /* (short: each entry on one model, stalls of 1 and 2, a cut in every eleven) */
    const unsigned step = long_mode_g ? 1 : 11;
    for (unsigned v = 0; v < 2 * N_MODELS * N_SE * UAM_ARRAY_LEN(se_handler) * 3 * SE_K; v++) {
        unsigned w = v;
        c = (se_case){ .at = w % SE_K };
        c.cycles = 2 + c.at % 2;
        c.stall = (w /= SE_K) % 3;
        c.handler = (w /= 3) % UAM_ARRAY_LEN(se_handler);
        c.entry = (int)((w /= UAM_ARRAY_LEN(se_handler)) % N_SE);
        c.md = (model_id)((w /= N_SE) % N_MODELS);
        c.nobus = w / N_MODELS;
        if (!long_mode_g && (c.md != (model_id)(c.entry % N_MODELS) || !c.stall))
            continue;
        const int n_ex = c.nobus ? EX_J + 1 : N_EX, ref = c.nobus ? EX_I : EX_R;
        char what[128];
        snprintf(what, sizeof what, "%s on %s%s, handler %u, stalls of %u, a steal of %u at %u", ename[c.entry],
                 model_name[c.md], c.nobus ? " without the brick" : "", c.handler, c.stall, c.cycles, c.at);
        seq_end whole[N_EX];
        for (int e = 0; e < n_ex; e++) {
            rig g;
            const uint64_t c0 = se_start(&g, &c, (exec_id)e, 0);
            se_to(&g, c0 + SE_W);
            whole[e] = end_of(&g);
            CHECK(!g.n_diff && g.n_irq == 1, "%s (%c): the interrupt taken (%llu), no disagreement (%u)", what,
                  exec_letter[e], ULL(g.n_irq), g.n_diff);
            rig_free(&g);
            n_se_runs++;
        }
        for (int e = 0; e < n_ex; e++)
            CHECK(seq_same(&whole[e], &whole[ref]), "%s: %c ends as %c (T-states %llu/%llu)", what, exec_letter[e],
                  exec_letter[ref], ULL(whole[e].cycles), ULL(whole[ref].cycles));
        for (unsigned k = 1 + (step > 1 ? v % step : 0); k < SE_W; k += step) {
            const exec_id from = (exec_id)((k + c.at) % (unsigned)n_ex), to = (exec_id)((k / 5 + c.handler) % (unsigned)n_ex);
            rig a, b;
            const uint64_t c0 = se_start(&a, &c, from, 0);
            se_to(&a, c0 + k);
            const uint64_t stood = uam_hart_cycles(a.h) - c0;
            uam_snapshot *snap = NULL;
            CHECK(stood <= k && uam_snapshot_take(a.m, &snap) == UAM_OK, "%s: a snapshot at the cut", what);
            se_to(&a, c0 + SE_W);
            seq_end x = end_of(&a);
            CHECK(seq_same(&x, &whole[ref]), "%s, cut at %u (%c, at %llu): the uncut run's end (T-states %llu/%llu)",
                  what, k, exec_letter[from], ULL(stood), ULL(x.cycles), ULL(whole[ref].cycles));
            rig_free(&a);
            g_stall = c.stall;
            rig_make_bus(&b, c.md, to, 1, !c.nobus);
            g_stall = 0;
            CHECK(snap && uam_snapshot_restore(b.m, snap) == UAM_OK, "%s: restored", what);
            uam_snapshot_free(snap);
            se_to(&b, c0 + SE_W);
            x = end_of(&b);
            CHECK(seq_same(&x, &whole[ref]), "%s, cut at %u on %c, restored on %c: the uncut run's end", what, k,
                  exec_letter[from], exec_letter[to]);
            rig_free(&b);
            n_se_cuts++;
        }
    }
}

/* The same where the interrupt wakes the hart (REDESIGN 26.16): a hart that waits lets a steal go by
 * and takes what is left of it when it wakes, and it wakes at the cycle the interrupt is seen at,
 * not behind the entry. HALT (0 to 4), every access waiting two T-states, /INT raised at
 * T-state 10, IM 1: the hart wakes at 10, the entry's two pushes end at 14, the handler's LD
 * A,(HL) reads at 20 (T-state 6 of its instruction). A steal of 2 due up to 8 is over at the
 * wake; of one due at 9 a T-state is left, the read at 21; one due from 10 on, at the wake, in the
 * entry (11 to 14) or before the read, is taken whole, the read at 22; one due behind the read
 * leaves it. Without the brick (I and J), where the read stands at its instruction's end and a
 * steal is taken at the boundary behind the entry: 21, 22 for the one due at 9, 23 for 10 to 14.
 * On every executor; cut at every T-state across it, run on and restored on another executor;
 * stopped by a hook behind the entry and run on; in a world of two machines whose grants are shorter than the entry, on the turn runner and on
 * threads; and recorded in pieces, then replayed. */
enum { SK_W = 40, SK_K = 24 };
static uint64_t n_sk_cuts;

static unsigned sk_read(unsigned at, bool nobus)
{
    if (nobus)
        return at == 9 ? 22 : at >= 10 && at <= 14 ? 23 : 21;
    return at == 9 ? 21 : at >= 10 && at <= 20 ? 22 : 20;
}

static uint64_t sk_read_of(rig *g, uint64_t c0)
{
    ent log[8];
    const size_t n = gather(g, log, 8, c0);
    return n == 3 && !log[2].w && log[2].addr == 0x3100 ? log[2].t : 0;
}

static uam_recorder *g_rec;
static uam_replayer *g_rep;
static const char *g_log;
static bool g_replay;

static void sk_record_before(rig *g)
{
    uam_world *w = uam_machine_world(g->m);
    if (g_replay)
        CHECK((g_rep = uam_world_add_replayer(w, "rep", g_log)) != NULL, "the replayer");
    else
        CHECK((g_rec = uam_world_add_recorder(w, "rec", g_log)) != NULL, "the recorder");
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
    const char *d = getenv("TMPDIR");
    char path[512];
    snprintf(path, sizeof path, "%s/test_bus_z80-rec-%d.log", d && *d ? d : "/tmp", (int)getpid());
    g_log = path;
    for (unsigned v = 0; v < 2 * SK_K; v++) {
        const se_case c = { .entry = SE_HALT, .stall = 2, .at = v % SK_K, .cycles = 2, .nobus = v >= SK_K };
        const int n_ex = c.nobus ? EX_J + 1 : N_EX;
        const unsigned want = sk_read(c.at, c.nobus);
        const char *const bus = c.nobus ? " without the brick" : "";
        seq_end whole[N_EX];
        for (int e = 0; e < n_ex; e++) {
            rig g;
            const uint64_t c0 = se_start(&g, &c, (exec_id)e, 0);
            se_to(&g, c0 + SK_W);
            const uint64_t r = sk_read_of(&g, c0);
            whole[e] = end_of(&g);
            CHECK(r == want && !g.n_diff && g.n_irq == 1 && !uam_hart_steal_pending(g.h) && seq_same(&whole[e], &whole[0]),
                  "HALT woken at 10%s (%c), a steal of 2 at %u: the handler's read at %llu (want %u)", bus,
                  exec_letter[e], c.at, ULL(r), want);
            rig_free(&g);
        }
        for (int e = 0; e < n_ex; e++) {   /* a hook that stops the run behind the entry, then on */
            rig g;
            const uint64_t c0 = se_start(&g, &c, (exec_id)e, 0);
            uam_hart_add_irq_hook(g.h, sk_stop, NULL);
            uam_machine_set_max_time(g.m, c0 + SK_W);
            const bool stopped = uam_machine_run(g.m, 0) == UAM_STOP_IRQ_HOOK;
            se_to(&g, c0 + SK_W);
            const seq_end x = end_of(&g);
            CHECK(stopped && seq_same(&x, &whole[0]),
                  "HALT woken at 10%s (%c), a steal at %u, a hook stopping the run behind the entry: the same end", bus,
                  exec_letter[e], c.at);
            rig_free(&g);
        }
        for (int e = 0; e < n_ex; e++)
            for (unsigned k = 1; k < 28; k++) {
                const exec_id to = (exec_id)((e + 1 + k % (unsigned)(n_ex - 1)) % n_ex);
                rig a, b;
                const uint64_t c0 = se_start(&a, &c, (exec_id)e, 0);
                se_to(&a, c0 + k);
                const uint64_t stood = uam_hart_cycles(a.h) - c0;
                uam_snapshot *snap = NULL;
                CHECK(stood <= k && uam_snapshot_take(a.m, &snap) == UAM_OK, "a snapshot at the cut");
                se_to(&a, c0 + SK_W);
                seq_end x = end_of(&a);
                CHECK(seq_same(&x, &whole[0]), "HALT woken at 10%s, a steal at %u, cut at %u (%c, at %llu): the uncut "
                      "run's end (the read at %llu, want %u)", bus, c.at, k, exec_letter[e], ULL(stood),
                      ULL(sk_read_of(&a, c0)), want);
                rig_free(&a);
                g_stall = c.stall;
                rig_make_bus(&b, c.md, to, 1, !c.nobus);
                g_stall = 0;
                CHECK(snap && uam_snapshot_restore(b.m, snap) == UAM_OK, "restored");
                uam_snapshot_free(snap);
                se_to(&b, c0 + SK_W);
                x = end_of(&b);
                CHECK(seq_same(&x, &whole[0]), "HALT woken at 10%s, a steal at %u, cut at %u on %c, restored on %c: the "
                      "uncut run's end (the read at %llu, want %u)", bus, c.at, k, exec_letter[e], exec_letter[to],
                      ULL(sk_read_of(&b, c0)), want);
                rig_free(&b);
                n_sk_cuts++;
            }
        for (int e = 0; e < n_ex; e++)
            for (int th = 0; th < 2; th++) {   /* a world: grants of 4 T-states */
                g_threaded = th;
                g_before_seal = entry_world_before;
                rig g;
                const uint64_t c0 = se_start(&g, &c, (exec_id)e, 0);
                g_before_seal = NULL;
                g_threaded = false;
                uam_world *w = uam_machine_world(g.m);
                uam_world_run(w, uam_machine_world_span(g.m, c0 + SK_W));
                const uint64_t r = sk_read_of(&g, c0);
                seq_end x = end_of(&g);
                x.digest = whole[0].digest;   /* (a port more: another digest) */
                CHECK(r == want && seq_same(&x, &whole[0]), "HALT woken at 10%s (%c, %s runner), a steal at %u: the "
                      "read at %llu (want %u), the end the run's alone", bus, exec_letter[e], th ? "threaded" : "turn",
                      c.at, ULL(r), want);
                rig_free(&g);
            }
        for (int e = 0; e < n_ex; e++)
            for (g_replay = false;; g_replay = true) {   /* recorded in pieces of 3, replayed at once */
                g_before_seal = sk_record_before;
                rig g;
                const uint64_t c0 = se_start(&g, &c, (exec_id)e, 0);
                g_before_seal = NULL;
                if (!g_replay) {
                    CHECK(uam_recorder_begin(g_rec, UAM_RECORD_POWER_ON) == UAM_OK, "a recording begun");
                    for (unsigned k = 1 + c.at % 3; k < SK_W; k += 3)
                        se_to(&g, c0 + k);
                    se_to(&g, c0 + SK_W);
                    CHECK(uam_recorder_end(g_rec) == UAM_OK, "and ended");
                } else {
                    char why[300] = "";
                    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof why) == UAM_OK, "a replay: %s", why);
                    uam_machine_run(g.m, 0);
                    uam_replay_result res;
                    uam_replayer_result(g_rep, &res);
                    CHECK(res.agree && res.have_digests, "HALT woken at 10%s (%c), a steal at %u: the replay agrees (%s)",
                          bus, exec_letter[e], c.at, res.why);
                }
                const uint64_t r = sk_read_of(&g, c0);
                const seq_end x = end_of(&g);
                CHECK(r == want && x.logs == whole[0].logs && x.cycles == whole[0].cycles, "HALT woken at 10%s (%c), a "
                      "steal at %u, %s: the read at %llu (want %u)", bus, exec_letter[e], c.at,
                      g_replay ? "replayed" : "recorded", ULL(r), want);
                rig_free(&g);
                if (g_replay)
                    break;
            }
        g_replay = false;
    }
    remove(path);
}

static void test_dma_sequences(uint64_t seed, unsigned per_model, uint64_t run_cycles)
{
    g_dma = true;
    g_stall = 1;
    test_sequences(seed ^ 0xD3A, per_model, run_cycles);
    g_dma = false;
    g_stall = 0;
}

/* ---- 5: probes ------------------------------------------------------------------------- */

/*
 * Each probe: the instruction's bytes and its accesses (T-state, read or write, memory or
 * I/O, the address), derived by hand from the Z80 CPU user manual: its instruction
 * descriptions give the machine cycles with their T-states (in brackets below), its timing
 * chapter the T-state in which each machine cycle moves its data. An opcode fetch (M1) is
 * 4 T-states (more where the manual counts more: internal states after it), a memory read
 * or write 3 (T1 T2 T3; more: internal states after T3), an I/O read or write 4 (T1 T2 TW
 * T3, TW the automatic wait state). A read's data is sampled, a write's strobe ends, in T3:
 * a memory access at its machine cycle's start + 2, an I/O access at its start + 3.
 * Registers: BC=0x3040 DE=0x5060 HL=0x7080 IX=0x9000 IY=0xA000 SP=0xC000 A=0x12 F=0
 * (Z clear: NZ taken), the displacement +5.
 */
typedef struct probe_acc { uint8_t t, w, io; uint32_t addr; } probe_acc;
typedef struct probe {
    const char *name;
    uint8_t     code[5];
    uint8_t     n;          /* the instruction's T-states */
    uint8_t     n_acc;
    probe_acc   acc[4];
    uint8_t     st;         /* its static cost where a taken branch or a repeat adds (0: n) */
} probe;

#define M(t, w, a) { t, w, 0, a }
#define IO(t, w, p) { t, w, 1, (uint32_t)UAM_Z80_IO_BASE + (p) }
static const probe probes[] = {
    /* LD A,(HL) 7 (4,3): M1 0-3, the read's T3 at 4 + 2 */
    { "LD A,(HL)", { 0x7E }, 7, 1, { M(6, 0, 0x7080) }, 0 },
    /* LD (HL),A 7 (4,3): the write's T3 at 6 */
    { "LD (HL),A", { 0x77 }, 7, 1, { M(6, 1, 0x7080) }, 0 },
    /* LD (HL),n 10 (4,3,3): n read as code 4-6, the write 7-9: at 9 */
    { "LD (HL),n", { 0x36, 0x55 }, 10, 1, { M(9, 1, 0x7080) }, 0 },
    /* LD A,(BC) 7 (4,3) */
    { "LD A,(BC)", { 0x0A }, 7, 1, { M(6, 0, 0x3040) }, 0 },
    /* LD (DE),A 7 (4,3) */
    { "LD (DE),A", { 0x12 }, 7, 1, { M(6, 1, 0x5060) }, 0 },
    /* LD A,(nn) 13 (4,3,3,3): nn's two code reads 4-9, the read 10-12: at 12 */
    { "LD A,(nn)", { 0x3A, 0x34, 0x32 }, 13, 1, { M(12, 0, 0x3234) }, 0 },
    /* LD (nn),A 13 (4,3,3,3) */
    { "LD (nn),A", { 0x32, 0x34, 0x32 }, 13, 1, { M(12, 1, 0x3234) }, 0 },
    /* LD HL,(nn) 16 (4,3,3,3,3): nn then nn+1 at 12 and 15 */
    { "LD HL,(nn)", { 0x2A, 0x34, 0x32 }, 16, 2, { M(12, 0, 0x3234), M(15, 0, 0x3235) }, 0 },
    /* LD (nn),HL 16: L to nn, H to nn+1 */
    { "LD (nn),HL", { 0x22, 0x34, 0x32 }, 16, 2, { M(12, 1, 0x3234), M(15, 1, 0x3235) }, 0 },
    /* INC (HL) 11 (4,4,3): the read 4-7 (one internal state after T3): at 6; the write 8-10: at 10 */
    { "INC (HL)", { 0x34 }, 11, 2, { M(6, 0, 0x7080), M(10, 1, 0x7080) }, 0 },
    /* ADD A,(HL) 7 (4,3) */
    { "ADD A,(HL)", { 0x86 }, 7, 1, { M(6, 0, 0x7080) }, 0 },
    /* PUSH BC 11 (5,3,3): M1 0-4, B to SP-1 5-7: at 7, C to SP-2 8-10: at 10 */
    { "PUSH BC", { 0xC5 }, 11, 2, { M(7, 1, 0xBFFF), M(10, 1, 0xBFFE) }, 0 },
    /* POP BC 10 (4,3,3): SP at 6, SP+1 at 9 */
    { "POP BC", { 0xC1 }, 10, 2, { M(6, 0, 0xC000), M(9, 0, 0xC001) }, 0 },
    /* CALL nn 17 (4,3,4,3,3): nn 4-6, 7-10 (an internal state after it), PCH to SP-1 11-13,
     * PCL to SP-2 14-16 */
    { "CALL nn", { 0xCD, 0x00, 0x04 }, 17, 2, { M(13, 1, 0xBFFF), M(16, 1, 0xBFFE) }, 0 },
    /* CALL NZ,nn taken 17 (4,3,4,3,3): as CALL */
    { "CALL NZ,nn", { 0xC4, 0x00, 0x04 }, 17, 2, { M(13, 1, 0xBFFF), M(16, 1, 0xBFFE) }, 10 },
    /* CALL Z,nn not taken 10 (4,3,3): no access */
    { "CALL Z,nn", { 0xCC, 0x00, 0x04 }, 10, 0, { { 0 } }, 0 },
    /* RET 10 (4,3,3) */
    { "RET", { 0xC9 }, 10, 2, { M(6, 0, 0xC000), M(9, 0, 0xC001) }, 0 },
    /* RET NZ taken 11 (5,3,3): M1 of 5, the reads 5-7 and 8-10 */
    { "RET NZ", { 0xC0 }, 11, 2, { M(7, 0, 0xC000), M(10, 0, 0xC001) }, 5 },
    /* RET Z not taken 5 (5) */
    { "RET Z", { 0xC8 }, 5, 0, { { 0 } }, 0 },
    /* RST 38h 11 (5,3,3) */
    { "RST 38h", { 0xFF }, 11, 2, { M(7, 1, 0xBFFF), M(10, 1, 0xBFFE) }, 0 },
    /* EX (SP),HL 19 (4,3,4,3,5): SP read 4-6, SP+1 read 7-10, H to SP+1 11-13, L to SP 14-18
     * (two internal states after T3) */
    { "EX (SP),HL", { 0xE3 }, 19, 4, { M(6, 0, 0xC000), M(9, 0, 0xC001), M(13, 1, 0xC001), M(16, 1, 0xC000) }, 0 },
    /* IN A,(n) 11 (4,3,4): n 4-6, the input 7-10 (T1 T2 TW T3): at 10, the port A:n */
    { "IN A,(n)", { 0xDB, 0x44 }, 11, 1, { IO(10, 0, 0x1244) }, 0 },
    /* OUT (n),A 11 (4,3,4) */
    { "OUT (n),A", { 0xD3, 0x44 }, 11, 1, { IO(10, 1, 0x1244) }, 0 },
    /* IN B,(C) 12 (4,4,4): two M1, the input 8-11: at 11, the port BC */
    { "IN B,(C)", { 0xED, 0x40 }, 12, 1, { IO(11, 0, 0x3040) }, 0 },
    /* OUT (C),A 12 (4,4,4) */
    { "OUT (C),A", { 0xED, 0x79 }, 12, 1, { IO(11, 1, 0x3040) }, 0 },
    /* LD BC,(nn) 20 (4,4,3,3,3,3) */
    { "LD BC,(nn)", { 0xED, 0x4B, 0x34, 0x32 }, 20, 2, { M(16, 0, 0x3234), M(19, 0, 0x3235) }, 0 },
    /* RRD 18 (4,4,3,4,3): the read 8-10, four internal states, the write 15-17 */
    { "RRD", { 0xED, 0x67 }, 18, 2, { M(10, 0, 0x7080), M(17, 1, 0x7080) }, 0 },
    /* RETN 14 (4,4,3,3) */
    { "RETN", { 0xED, 0x45 }, 14, 2, { M(10, 0, 0xC000), M(13, 0, 0xC001) }, 0 },
    /* LDI 16 (4,4,3,5): (HL) read 8-10, (DE) written 11-15 (two internal states after T3) */
    { "LDI", { 0xED, 0xA0 }, 16, 2, { M(10, 0, 0x7080), M(13, 1, 0x5060) }, 0 },
    /* LDIR repeating 21 (4,4,3,5,5): as LDI, then five internal states */
    { "LDIR", { 0xED, 0xB0 }, 21, 2, { M(10, 0, 0x7080), M(13, 1, 0x5060) }, 16 },
    /* CPI 16 (4,4,3,5) */
    { "CPI", { 0xED, 0xA1 }, 16, 1, { M(10, 0, 0x7080) }, 0 },
    /* INI 16 (4,5,4,3): the second M1 of 5, the input 9-12 (port BC, before B is
     * decremented), (HL) written 13-15 */
    { "INI", { 0xED, 0xA2 }, 16, 2, { IO(12, 0, 0x3040), M(15, 1, 0x7080) }, 0 },
    /* OUTI 16 (4,5,3,4): (HL) read 9-11, the output 12-15 (B decremented first: port 0x2F40) */
    { "OUTI", { 0xED, 0xA3 }, 16, 2, { M(11, 0, 0x7080), IO(15, 1, 0x2F40) }, 0 },
    /* OTIR repeating 21 (4,5,3,4,5) */
    { "OTIR", { 0xED, 0xB3 }, 21, 2, { M(11, 0, 0x7080), IO(15, 1, 0x2F40) }, 16 },
    /* RLC (HL) 15 (4,4,4,3): the read 8-11 (an internal state after T3): at 10; the write 12-14 */
    { "RLC (HL)", { 0xCB, 0x06 }, 15, 2, { M(10, 0, 0x7080), M(14, 1, 0x7080) }, 0 },
    /* BIT 0,(HL) 12 (4,4,4) */
    { "BIT 0,(HL)", { 0xCB, 0x46 }, 12, 1, { M(10, 0, 0x7080) }, 0 },
    /* LD A,(IX+d) 19 (4,4,3,5,3): DD, op, d 8-10, five internal states 11-15, the read 16-18 */
    { "LD A,(IX+d)", { 0xDD, 0x7E, 0x05 }, 19, 1, { M(18, 0, 0x9005) }, 0 },
    /* LD (IY+d),n 19 (4,4,3,5,3): d 8-10, n 11-15 (two internal), the write 16-18 */
    { "LD (IY+d),n", { 0xFD, 0x36, 0x05, 0x66 }, 19, 1, { M(18, 1, 0xA005) }, 0 },
    /* INC (IX+d) 23 (4,4,3,5,4,3): the read 16-19: at 18, the write 20-22 */
    { "INC (IX+d)", { 0xDD, 0x34, 0x05 }, 23, 2, { M(18, 0, 0x9005), M(22, 1, 0x9005) }, 0 },
    /* PUSH IX 15 (4,5,3,3) */
    { "PUSH IX", { 0xDD, 0xE5 }, 15, 2, { M(11, 1, 0xBFFF), M(14, 1, 0xBFFE) }, 0 },
    /* EX (SP),IX 23 (4,4,3,4,3,5) */
    { "EX (SP),IX", { 0xDD, 0xE3 }, 23, 4, { M(10, 0, 0xC000), M(13, 0, 0xC001), M(17, 1, 0xC001), M(20, 1, 0xC000) }, 0 },
    /* RLC (IX+d) 23 (4,4,3,5,4,3): d 8-10, the opcode 11-15 (a code read, two internal),
     * the read 16-19: at 18, the write 20-22 */
    { "RLC (IX+d)", { 0xDD, 0xCB, 0x05, 0x06 }, 23, 2, { M(18, 0, 0x9005), M(22, 1, 0x9005) }, 0 },
    /* BIT 0,(IY+d) 20 (4,4,3,5,4) */
    { "BIT 0,(IY+d)", { 0xFD, 0xCB, 0x05, 0x46 }, 20, 1, { M(18, 0, 0xA005) }, 0 },
    /* LD A,(BC) behind an ignored prefix: DD 0A 11 (4,4,3) */
    { "DD LD A,(BC)", { 0xDD, 0x0A }, 11, 1, { M(10, 0, 0x3040) }, 0 },
    /* LD IX,(nn) 20 (4,4,3,3,3,3) */
    { "LD IX,(nn)", { 0xDD, 0x2A, 0x34, 0x32 }, 20, 2, { M(16, 0, 0x3234), M(19, 0, 0x3235) }, 0 },
};
#undef M
#undef IO

static uint64_t probes_run;

static void test_probes(void)
{
    for (unsigned md = 0; md < N_MODELS; md++)
        for (int bus = 1; bus >= 0; bus--)
            for (int e = EX_I; e <= EX_J; e++) {
                rig g;
                rig_make_bus(&g, (model_id)md, (exec_id)e, 0, bus);
                for (size_t i = 0; i < UAM_ARRAY_LEN(probes); i++) {
                    const probe *p = &probes[i];
                    state s = { .af = 0x1200, .bc = 0x3040, .de = 0x5060, .hl = 0x7080, .ix = 0x9000, .iy = 0xA000,
                                .sp = 0xC000, .pc = 0x0400, .im = 1 };
                    memcpy(s.code, p->code, sizeof p->code);
                    set_state(&g, &s);
                    const uint64_t c0 = uam_hart_cycles(g.h);
                    uam_machine_run(g.m, 1);
                    ent log[8];
                    const size_t n = gather(&g, log, 8, c0);
                    const uint64_t took = uam_hart_cycles(g.h) - c0;
                    bool ok = n == p->n_acc && took == p->n;
                    for (size_t k = 0; ok && k < n; k++) {
                        /* without the brick every access at the instruction's start plus its
                         * cost: its end (before step 10's rule), in the IR's order */
                        const uint64_t t = bus ? p->acc[k].t : p->st ? p->st : p->n;
                        ok = log[k].t == t && log[k].w == p->acc[k].w && log[k].addr == p->acc[k].addr;
                    }
                    if (!bus && n > 1) {   /* (sorted by time and address: the order is the IR's, not checked) */
                        ok = n == p->n_acc && took == p->n;
                        for (size_t k = 0; ok && k < n; k++)
                            ok = log[k].t == (p->st ? p->st : p->n);
                    }
                    probes_run++;
                    CHECK(ok, "probe %s on %s (%c, %s): %zu accesses, %llu T-states (want %u, %u)", p->name,
                          model_name[md], exec_letter[e], bus ? "bus-timed" : "no brick", n, ULL(took), p->n_acc, p->n);
                    if (!ok && n_failed < 30)
                        for (size_t k = 0; k < n; k++)
                            fprintf(stderr, "    %c%05x@%llu\n", log[k].w ? 'W' : 'R', log[k].addr, ULL(log[k].t));
                }
                rig_free(&g);
            }
}

/* EI's latency by hand, on every executor: EI (4 T-states, 0-3) then NOPs (4 each), /INT
 * raised at T-state k with interrupts off. The manual: no interrupt is accepted at the end
 * of EI, only after the instruction that follows it; the line is sampled at the rising edge
 * of an instruction's last T-state, so a change in that T-state is seen an instruction later.
 * After the first NOP (its end 8, its sample at the start of T-state 7) a line raised by
 * T-state 6 is taken: 2 instructions run; raised in 7 to 10, after the second NOP (3); 11 to
 * 14, after the third (4). A line raised in EI's own last T-state (3) is seen at the first
 * NOP's end like any before it: EI's latency and the late sample do not add up. Two EIs: no
 * interrupt after either; the NOP after them ends at 12 (seen by T-state 10: 3), then 4. */
static uam_hook_action pc_nothing(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx;
    (void)cpu;
    (void)pc;
    return UAM_HOOK_CONTINUE;
}

static void test_ei_by_hand(void)
{
    static const struct { uint8_t code[2]; unsigned k, want; } c[] = {
        { { 0xFB, 0x00 }, 0, 2 }, { { 0xFB, 0x00 }, 2, 2 }, { { 0xFB, 0x00 }, 3, 2 }, { { 0xFB, 0x00 }, 6, 2 },
        { { 0xFB, 0x00 }, 7, 3 }, { { 0xFB, 0x00 }, 10, 3 }, { { 0xFB, 0x00 }, 11, 4 }, { { 0xFB, 0x00 }, 14, 4 },
        { { 0xFB, 0xFB }, 0, 3 }, { { 0xFB, 0xFB }, 3, 3 }, { { 0xFB, 0xFB }, 7, 3 }, { { 0xFB, 0xFB }, 10, 3 },
        { { 0xFB, 0xFB }, 11, 4 },
    };
    for (unsigned md = 0; md < N_MODELS; md++)
        for (int e = 0; e < N_EX; e++) {
            rig g;
            rig_make(&g, (model_id)md, (exec_id)e, 0);
            for (size_t i = 0; i < UAM_ARRAY_LEN(c); i++)
                for (unsigned v = 0; v < 5; v++) {
                    /* IM 1 and 2; IM 1 cut by the time limit at EI's end (4) and at the second
                     * instruction's (8), run on; and with a pc hook after EI, which ends the
                     * block at EI (its latency then carried by the hart's state across a
                     * boundary, where a line raised in EI's last T-state is held): the same
                     * instruction each time */
                    const unsigned im = v == 1 ? 2 : 1, cut = v == 2 ? 4 : v == 3 ? 8 : 0;
                    if (v == 4)
                        CHECK(uam_hart_add_pc_hook(g.h, 0x0401, pc_nothing, NULL) == UAM_OK, "a pc hook");
                    state s = { .af = 0x1200, .sp = 0xC000, .pc = 0x0400, .im = (uint8_t)im, .i = IM2_I };
                    memcpy(s.code, c[i].code, 2);
                    set_state(&g, &s);
                    const uint64_t c0 = uam_hart_cycles(g.h), i0 = uam_hart_icount(g.h);
                    test_busram_raise_at(g.lo, c0 + c[i].k);
                    if (cut) {
                        uam_machine_set_max_time(g.m, c0 + cut);
                        uam_machine_run(g.m, 0);
                        uam_machine_set_max_time(g.m, UINT64_MAX);
                    }
                    uam_machine_run(g.m, 8 - (unsigned)(uam_hart_icount(g.h) - i0));
                    const uint64_t at = g.irq_icount == UINT64_MAX ? UINT64_MAX : g.irq_icount - i0;
                    probes_run++;
                    if (v == 4)
                        uam_hart_remove_pc_hook(g.h, 0x0401, pc_nothing, NULL);
                    CHECK(at == c[i].want, "%s, /INT at T-state %u, IM %u, cut at %u, hook %d, on %s (%c): the interrupt "
                          "after %lld instructions (want %u)", c[i].code[1] == 0xFB ? "EI; EI; NOP" : "EI; NOP",
                          c[i].k, im, cut, v == 4,
                          model_name[md], exec_letter[e], at == UINT64_MAX ? -1LL : (long long)at, c[i].want);
                }
            rig_free(&g);
        }
}

/* ---- 6: refusals ----------------------------------------------------------------------- */

static void test_refusals(void)
{
    uam_machine *m = tm_new(&uam_isa_z80);
    uam_hart *h = uam_machine_hart(m, 0);
    uam_clock *hc = uam_cycle_clock(m, "hart0.clock", uam_machine_clock(m), 1, 1);
    uam_hart_set_clock(h, hc);
    uam_hart_set_unit_cost(h, false);
    CHECK(uam_hart_set_stepped(h, &bus_table_z80, UAM_STEPPED_REFERENCE, NULL, NULL) == UAM_OK, "placed");
    uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x10000);
    CHECK(uam_world_seal(uam_machine_world(m)) != UAM_OK, "a stepped hart without bus timing refused at sealing");
    tm_free(m);

    /* bus timing on the instruction clock and on unit cost: refused at sealing */
    for (int k = 0; k < 2; k++) {
        m = tm_new(&uam_isa_z80);
        h = uam_machine_hart(m, 0);
        if (k) {
            hc = uam_cycle_clock(m, "hart0.clock", uam_machine_clock(m), 1, 1);
            uam_hart_set_clock(h, hc);
            uam_hart_set_unit_cost(h, true);
        }
        uam_hart_set_bus_timing(h, true);
        uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x10000);
        CHECK(uam_world_seal(uam_machine_world(m)) != UAM_OK, "bus timing on %s refused", k ? "unit cost" : "the instruction clock");
        tm_free(m);
    }

    static const uam_bus_table other = { .isa = "m6502" };
    m = tm_new(&uam_isa_z80);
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
    uam_world *w = uam_machine_world(g.m);
    CHECK(uam_world_require(w, UAM_NEED_RESTORABLE | UAM_NEED_SNAPSHOT | UAM_NEED_ONE_THREAD, "the fuzz harness")
          != UAM_OK, "the fuzz harness's needs refuse a stepped hart");
    rig_free(&g);

    rig b;
    rig_make(&b, MD_NMOS, EX_J, 0);
    CHECK(!uam_hart_stepped(b.h), "a hart not placed");
    CHECK(uam_world_require(uam_machine_world(b.m), UAM_NEED_ONE_THREAD, "the monitor") == UAM_OK,
          "a tool takes a machine without it");
    rig_free(&b);

    /* z80-test: bus=1 places the brick, nothing or bus=0 none, bus=2 refused */
    static const char *const v[] = { NULL, "0", "1", "2" };
    for (int k = 0; k < 4; k++) {
        uam_board_option o[2] = { { "clock", "cycle" }, { "bus", v[k] } };
        const uam_board_config cfg = { .options = o, .n_options = v[k] ? 2 : 1 };
        uam_world *ww = uam_world_new();
        const uam_status st = test_board_z80.build(ww, &cfg);
        if (k == 3)
            CHECK(st != UAM_OK, "z80-test bus=2 refused");
        else
            CHECK(st == UAM_OK && uam_hart_bus_timing(uam_machine_hart(uam_world_machine(ww, 0), 0)) == (k == 2)
                  && uam_world_seal(ww) == UAM_OK, "z80-test bus=%s", v[k] ? v[k] : "(none)");
        uam_world_free(ww);
    }
}

/* ---- the speed and a firmware image ------------------------------------------------------- */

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
                for (unsigned c = 0; c < 10; c++) {   /* each vector; prefixed; behind EI */
                    state s = { .pc = 0x0400, .sp = 0x4000, .af = 0x1234, .im = 1, .iff = true };
                    const unsigned v = (c & 7) * 8, len = c < 8 ? 1 : 2, n = 7 + 4 * len;
                    s.code[0] = (uint8_t)(c == 8 ? 0xDD : c == 9 ? 0xFB : 0xC7 | v);
                    if (c >= 8)
                        s.code[1] = (uint8_t)(0xC7 | v);
                    case_steal_n = 0;
                    run_case(r, &s, (model_id)md);
                    for (int e = 0; e < N_EX; e++) {
                        outcome o;
                        set_state(&r[e], &s);
                        const uint64_t c0 = uam_hart_cycles(r[e].h), i0 = uam_hart_icount(r[e].h);
                        uam_machine_run(r[e].m, c == 9 ? 3 : 2);   /* and the NOP behind it */
                        outcome_of(&r[e], &o, c0, i0);
                        uint64_t rr = 0, sp = 0;
                        rr = uam_hart_cpu(r[e].h)->regfile[Z80_RCNT];
                        uam_hart_reg_read(r[e].h, "sp", &sp);
                        CHECK(o.cycles == n + charge + 4 && o.n == 1 && o.log[0].addr == CALL_MARK && o.log[0].t == n
                                  && o.log[0].v == v && sp == s.sp && uam_hart_pc(r[e].h) == s.pc + len + 1u
                                  && (rr & 0x7F) == len + 1,
                              "RST %02x answered on %s (%c), case %u, charge %u: %llu T-states, %zu accesses, the first at "
                              "%llu, SP %04llx, pc %04llx, R %02llx", v, model_name[md], exec_letter[e], c, charge,
                              ULL(o.cycles), o.n, ULL(o.n ? o.log[0].t : 0), ULL(sp), ULL(uam_hart_pc(r[e].h)), ULL(rr));
                    }
                    /* (to past the entry of the interrupt behind it: test_steal_in_entry) */
                    for (unsigned k = 0; k <= n + charge + 4; k += c && !long_mode_g ? 3 : 1) {
                        case_steal_n = 2 + k % 2;
                        case_steal_k = k;
                        run_case(r, &s, (model_id)md);
                        run_sample(r, &s, (model_id)md, n + 2 + charge, 0);
                    }
                    case_steal_n = 0;
                    run_sample(r, &s, (model_id)md, n + 2 + charge, 0);
                    run_sample(r, &s, (model_id)md, n + 2 + charge, 1);
                }
                for (int e = 0; e < N_EX; e++)
                    rig_free(&r[e]);
            }
    /* a handler that raises the line itself, beside a device that raises it in each cycle, before
     * the call behind EI or an ignored prefix among them */
    g_calls_raise = true;
    g_calls_charge = 0;
    for (unsigned md = 0; md < N_MODELS; md++)
        for (g_stall = 0; g_stall < 2; g_stall++) {
            rig r[N_EX];
            for (int e = 0; e < N_EX; e++)
                rig_make(&r[e], (model_id)md, (exec_id)e, (unsigned)e);
            static const uint8_t code[][3] = { { 0xD7 }, { 0xDD, 0xD7 }, { 0xFB, 0xD7 }, { 0xDD, 0xFB, 0xD7 } };
            for (unsigned c = 0; c < 4; c++) {
                state s = { .pc = 0x0400, .sp = 0x4000, .af = 0x1234, .im = 1, .iff = true };
                memcpy(s.code, code[c], 3);
                for (unsigned k = 0; k < (c ? 12u : 4u); k++) {   /* (and a steal in the first cycles) */
                    case_steal_n = k ? 2 : 0;
                    case_steal_k = k - 1;
                    for (unsigned d = 0; d < 2; d++) {   /* answered, declined */
                        for (int e = 0; e < N_EX; e++)
                            r[e].calls.decline = d;
                        run_sample(r, &s, (model_id)md, 24, 0);
                    }
                }
            }
            case_steal_n = 0;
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
    seq_len = gen_sequence(seq_code, 600);
    seq_period = 0;
    seq_first = 0;
    seq_regs = random_state(PG_MAIN, 0, 8);
    seq_regs.pc = SEQ_AT;
    seq_regs.sp = 0xF000;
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
            rig_free(&g);
        }
        printf("bench %c: %llu instructions, %.1f ns an instruction (best of 5)\n", exec_letter[ex[i]], ULL(insns),
               best * 1e9 / (double)insns);
    }
}

static uint64_t img_diffs[6];
static uam_stepped_diff img_first[6];
static void img_diff(void *ctx, const uam_stepped_diff *d)
{
    (void)ctx;
    if (!img_diffs[d->kind]++)
        img_first[d->kind] = *d;
}

typedef struct image_run { uint64_t digest, cycles, icount, by_kind[6]; double seconds; } image_run;

static bool image_once(const char *path, exec_id e, uint64_t insns, image_run *out)
{
    uam_board_option o[2] = { { "clock", "cycle" }, { "bus", "1" } };
    const uam_board_config cfg = { .options = o, .n_options = 2 };
    uam_world *w = uam_world_new();
    if (test_board_z80.build(w, &cfg) != UAM_OK) {
        uam_world_free(w);
        return false;
    }
    uam_machine *m = uam_world_machine(w, 0);
    uam_hart *h = uam_machine_hart(m, 0);
    memset(img_diffs, 0, sizeof img_diffs);
    /* z80-test decodes the low byte of a port, as z80-ref does: the table told so */
    static uint16_t low_byte = 0x00FF;
    static uam_bus_table tbl;
    tbl = bus_table_z80;
    tbl.ctx = &low_byte;
    if ((e == EX_R || e == EX_C)
        && uam_hart_set_stepped(h, &tbl, e == EX_R ? UAM_STEPPED_REFERENCE : UAM_STEPPED_CHECK, img_diff,
                                NULL) != UAM_OK) {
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
    memcpy(out->by_kind, img_diffs, sizeof img_diffs);
    uam_world_free(w);
    return true;
}

static int image_mode(const char *path, uint64_t insns)
{
    static const char *const kind[6] = { "table-only", "unmade-write", "ir-only", "offset", "cycles", "sample" };
    image_run r[N_EX];
    uint64_t diffs = 0;
    for (int e = 0; e < N_EX; e++) {
        if (!image_once(path, (exec_id)e, insns, &r[e])) {
            fprintf(stderr, "test_bus_z80: %s: the image does not run on z80-test\n", path);
            return 1;
        }
        printf("image %c: digest %016llx, %llu instructions, %llu T-states, %.1f ns an instruction", exec_letter[e],
               ULL(r[e].digest), ULL(r[e].icount), ULL(r[e].cycles), r[e].seconds * 1e9 / (double)r[e].icount);
        if (e == EX_R || e == EX_C) {
            printf("; disagreements:");
            for (int k = 0; k < 6; k++)
                if (r[e].by_kind[k]) {
                    diffs += r[e].by_kind[k];
                    printf(" %s %llu (first at %04llx, table cycle %d, IR %d)", kind[k], ULL(r[e].by_kind[k]),
                           ULL(img_first[k].pc), img_first[k].cycle, img_first[k].ir);
                }
        }
        printf("\n");
    }
    for (int e = EX_J; e < N_EX; e++)
        CHECK(r[e].digest == r[EX_I].digest && r[e].cycles == r[EX_I].cycles && r[e].icount == r[EX_I].icount,
              "image: %c ends as I", exec_letter[e]);
    CHECK(diffs == 0, "image: no disagreement (%llu)", ULL(diffs));
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}

int main(int argc, char **argv)
{
    uint64_t seed = 0x2800;
    uam_log_set_threshold(UAM_LOG_ERROR);
    bool long_mode = false, do_bench = false;
    const char *image = NULL;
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
        else if (!strcmp(argv[i], "--insns") && i + 1 < argc)
            insns = strtoull(argv[++i], NULL, 0);
    }
    if (image)
        return image_mode(image, insns);
    if (do_bench) {
        bench(seed);
        return 0;
    }
    n_cases = long_mode ? 48 : 7;
    long_mode_g = long_mode;
    fill_pattern(seed);
    const double t0 = now_s();
    test_refusals();
    test_probes();
    test_ei_by_hand();
    test_opcodes(seed);
    const double t1 = now_s();
    fill_pattern(seed + 1);
    test_sequences(seed, long_mode ? 64 : 12, long_mode ? 12000 : 5000);
    const double t2 = now_s();
    const uint64_t seqs0 = seqs_run;
    test_stalls_steals(seed);
    test_steal_by_hand();
    test_hold_every_line();
    test_irq_entry_held();
    test_irq_entry_world();
    test_steal_in_entry();
    test_steal_at_wake();
    test_dma_sequences(seed, long_mode ? 24 : 3, long_mode ? 12000 : 4000);
    const uint64_t seqs1 = seqs_run;
    test_answered_call();
    test_call_sequences(seed, long_mode ? 24 : 3, long_mode ? 12000 : 4000);
    printf("test_bus_z80: %llu sequences with calls (%llu answered, %llu declined)\n", ULL(seqs_run - seqs1),
           ULL(calls_answered), ULL(calls_declined));
    printf("test_bus_z80: %.1f s on probes and single instructions, %.1f s on sequences, %.1f s on stalls and steals\n",
           t1 - t0, t2 - t1, now_s() - t2);
    printf("test_bus_z80: %llu probes, %llu single-instruction states, %llu sample-point runs, %llu sequences (%llu "
           "writing over their code), %llu instructions and %llu interrupts in I's runs, %llu cut runs, %llu runs stopped "
           "at a fault\n",
           ULL(probes_run), ULL(cases_run), ULL(sample_runs), ULL(seqs_run), ULL(seq_selfmod), ULL(seq_insns),
           ULL(seq_irqs), ULL(seq_cuts), ULL(n_faults));
    printf("test_bus_z80: %llu stall and steal states, %llu sample-point sweeps with a steal, %llu sequences with the DMA, "
           "%llu cuts of an interrupt's entry (%llu holding it at the limit)\n",
           ULL(t5_cases), ULL(t5_samples), ULL(seqs1 - seqs0), ULL(n_entry_cuts), ULL(n_entry_held));
    printf("test_bus_z80: %llu cut runs of a steal by hand (one inside a stall)\n", ULL(n_sbh_cuts));
    printf("test_bus_z80: %llu runs with a steal across an interrupt's entry, %llu cut\n", ULL(n_se_runs), ULL(n_se_cuts));
    printf("test_bus_z80: %llu cuts of a steal across the wake-up\n", ULL(n_sk_cuts));
    CHECK(seq_irqs > 5 * seqs_run, "the sequences took %llu interrupts", ULL(seq_irqs));
    printf("unaccepted disagreements by kind: table-only %llu, unmade-write %llu, ir-only %llu, offset %llu, cycles %llu, "
           "sample %llu\n", ULL(diff_kinds[0]), ULL(diff_kinds[1]), ULL(diff_kinds[2]), ULL(diff_kinds[3]),
           ULL(diff_kinds[4]), ULL(diff_kinds[5]));
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
