/*
 * test_entry_held.c - Entries, accesses the bus serves in pieces, walks, system registers,
 * hooks and the time limit (REDESIGN 23.18): a hart on a cost table (a cycle clock, not
 * unit cost) whose machine declares stalls never ends past its time limit, or a world's
 * grant, entering an exception or an interrupt or making an access the bus splits, and a
 * run cut anywhere ends as the run that was not cut.
 *
 * Every case: a hart on a cycle clock with its ISA's costs (an ISA without a cost table
 * costs a cycle an instruction), its stack, or the memory or registers an instruction
 * reaches, in a logging device that stalls every access a cycle (boards/busram.c, the only
 * device that declares a stall: the allowance is 1, so that what an entry or an access is
 * foreseen to need is its calls into the device alone and a count one short is caught),
 * NOPs, then an instruction that raises an exception (or the device's line raised for an
 * interrupt) or makes the access, then a spin (the handler's, or its own):
 *
 *   x86 (real mode)  #DE of a register divide, #DE of a divide whose operand is in the
 *                    device (an access before the fault), INT3, UD2, and an NMI: the entry
 *                    pushes FLAGS, CS and IP into the device (3 stalls); a 4-byte store into
 *                    a device served a byte at a time (4 calls: 4 stalls), one across the
 *                    device's end (3 bytes in it, made a byte at a time: 3), a byte stored
 *                    into a device served 4 bytes at a time (read to merge, then written: 2);
 *   AVR32A           a misaligned LD.W's address exception, SCALL and a fetch from nothing
 *                    (the NOPs run on to an address nothing maps: the fault is the run
 *                    loop's, at a block's start) push the return address and SR (2 stalls),
 *                    INT0 (8 pushes), and XCHG into a device served a byte at a time (an AMO:
 *                    4 reads and 4 writes);
 *   Xtensa           RER of an external register the device serves (a helper's access,
 *                    ir.h uam_helper_desc.accesses: no exception, no stack);
 *   PowerPC          an LWZ through the hashed page table, which is in the device with the
 *                    word loaded (the walk writes the entry's referenced bit, UAM_ACC_WALK:
 *                    no stall; the load 1), the same for a fetch's translation (a branch to
 *                    a page whose entry is unreferenced: the walk's write at that block's
 *                    translation, at a boundary the limit can fall on), and MFSPR of an SPR
 *                    the device serves in the hart's "spr" space (isa.h, sysreg_accesses: 1), of
 *                    4 bytes and on the 64-bit descriptor of 8, a byte at a time;
 *   6502, Z80        a byte stored into a device served 4 bytes at a time (2 calls), and on
 *                    the 6502 an IRQ whose stack is in it (each push read to merge: 3 x 2
 *                    and the vector's two reads in RAM), on every executor: the interpreter,
 *                    the JIT, both bus-timed, and the stepped interpreter (check mode).
 *
 * Each on its executors, cut at every limit from 1 to W - 1 (x86: near the start, near the
 * end and every 37th between: its entries are foreseen at 544 accesses of up to 8 bytes,
 * and every cut between is held at the same boundary) and run on to W: the hart never past
 * the limit at the cut, and the run that goes on ends as the run that was not cut (cycles,
 * count, pc, the state's digest, every device access and its cycle, the exceptions and
 * interrupts taken). The entries held at a cut are counted. And the same in a world, the
 * machine linked on exact time to a second one (grants of a few ticks), on the turn runner
 * and the threaded runner: every interrupt taken (its hook, after the entry) and every
 * exception's handler reached (a pc hook) with the machine's time at or before the grant in
 * force when the entry began, and the run ends as the run alone (a case that makes no entry:
 * the end alone).
 *
 * Then a board's reset hook (a reset the device's line requests): its reads and writes of
 * the stalling device (uam_space_read, uam_space_write: a tool's, no master) stall nothing,
 * cut at every limit; and a reset requested from the host poll is taken at that boundary,
 * before another instruction runs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bus_table_6502.h"
#include "bus_table_z80.h"
#include "busram.h"
#include "test_machine.h"
#include "uam/exec.h"
#include "uam/isa/avr32.h"
#include "uam/isa/m6502.h"
#include "uam/isa/ppc.h"
#include "uam/isa/riscv.h"
#include "uam/isa/x86.h"
#include "uam/isa/xtensa.h"
#include "uam/isa/z80.h"
#include "uam/link.h"
#include "uam/machine_core.h"
#include "uam/snapshot.h"
#include "uam/stepped.h"
#include "uam/wire.h"
#include "uam/world.h"

#include "../../isa/x86/x86.h"
#include "../../isa/xtensa/xtensa.h"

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
#define ULL(x) ((unsigned long long)(x))

/* ---- the cases ----------------------------------------------------------------------- */

enum {
    C_X86_DE, C_X86_DE_MEM, C_X86_INT3, C_X86_UD2, C_X86_NMI, C_X86_UNITS, C_X86_SPAN, C_X86_MERGE,
    C_A32_ADDR, C_A32_SCALL, C_A32_FETCH, C_A32_INT0, C_A32_XCHG,
    C_XT_RER,
    C_RV_UNITS, C_RV_SPAN, C_RV_AMO,
    C_PPC_RC, C_PPC_RCF, C_PPC_SPR, C_PPC64_SPR,
    C_6502_MERGE, C_6502_IRQ, C_Z80_MERGE,
    N_CASES
};
static const char *const case_name[N_CASES] = {
    "x86 #DE", "x86 #DE (operand in the device)", "x86 INT3", "x86 UD2", "x86 NMI",
    "x86 store in byte units", "x86 store across the device's end", "x86 byte store merged",
    "AVR32A address exception", "AVR32A SCALL", "AVR32A fetch fault", "AVR32A INT0", "AVR32A XCHG in byte units",
    "Xtensa RER",
    "RISC-V load in byte units", "RISC-V load across the device's end", "RISC-V AMO in byte units",
    "PowerPC load's walk", "PowerPC fetch's walk", "PowerPC MFSPR", "64-bit PowerPC MFSPR",
    "6502 byte store merged", "6502 IRQ, its pushes merged", "Z80 byte store merged",
};
static bool is_x86(int c) { return c <= C_X86_MERGE; }
static bool is_a32(int c) { return c >= C_A32_ADDR && c <= C_A32_XCHG; }
static bool is_ppc(int c) { return c >= C_PPC_RC && c <= C_PPC64_SPR; }
static bool is_rv(int c) { return c >= C_RV_UNITS && c <= C_RV_AMO; }
static bool is_8bit(int c) { return c >= C_6502_MERGE; }
/* The limits cut at: 1 .. W - 1. The x86 hart foresees an entry of 544 accesses (isa/x86,
 * x86_entry_accesses), each up to 8 bytes, which the bus may serve a byte at a time (8
 * calls; into the device served 4 bytes at a time, each byte read to merge: 16): W leaves
 * room for one after the NOPs. */
static uint64_t case_w(int c) { return c == C_X86_MERGE ? 9000 : is_x86(c) ? 4600 : is_8bit(c) ? 60 : 40; }
static bool is_irq(int c) { return c == C_X86_NMI || c == C_A32_INT0 || c == C_6502_IRQ; }
/* No exception or interrupt: an access the limit's rule foresees, then a spin. */
static bool no_entry(int c)
{
    return c == C_X86_UNITS || c == C_X86_SPAN || c == C_X86_MERGE || c == C_A32_XCHG || c == C_XT_RER
        || is_rv(c) || is_ppc(c) || c == C_6502_MERGE || c == C_Z80_MERGE;
}
/* The cuts made: every one, but on x86 between its first and last 400 every 37th. */
static bool cut_at(int c, uint64_t k)
{
    const uint64_t W = case_w(c);
    return !is_x86(c) || k < 400 || k + 400 > W || k % 37 == 0;
}

/* The executors: the interpreter and the JIT on every case; on the 6502's and the Z80's the
 * bus-timed interpreter and JIT and the stepped interpreter (check mode) too. */
enum { EX_I, EX_J, EX_BI, EX_BJ, EX_S, N_EX };
static const char ex_letter[N_EX] = { 'I', 'J', 'b', 'j', 'S' };
static int case_execs(int c) { return is_8bit(c) ? N_EX : 2; }

#define NOPS 5        /* NOPs before the instruction */
#define RAISE 3       /* an interrupt's line raised at cycle 3, inside the NOPs */

/* x86: real mode at CODE, the IVT at 0 to handlers at HANDLERS + 16 v (jmp $), SS:SP 0:9000
 * into the device at 8000-8FFF, DS:SI 0:8100 (a 0 byte in the device). */
#define X_CODE     0x1000u
#define X_HANDLERS 0x3000u
#define X_DEV      0x8000u
#define X_STACK    0x9000u
#define X_RAM      0x00400000u
/* AVR32A: code at 0x1000 (the fetch fault's at DFF6, running on to E000, where nothing is
 * mapped up to the device), the event table at 0x4000 (each rjmp .), the system stack at
 * 0x10000 into the device at F000-FFFF. */
#define A_CODE  0x1000u
#define A_HOLE  0xE000u
#define A_EVBA  0x4000u
#define A_DATA  0x8000u
#define A_DEV   0xF000u
#define A_STACK 0x10000u
#define A_RAM   0x00100000u
/* Xtensa: RAM at 0x40000000, the external registers' device at 0x3FF00000 of "eri". */
#define XT_RAM   0x40000000u
#define XT_CODE  0x40001000u
#define XT_STACK 0x40080000u
#define XT_ERI   0x3FF00000u

typedef struct rig {
    uam_machine *m;
    uam_hart    *h;
    uam_device  *dev;
    uint64_t     handler;   /* where the entry goes, or the spin after the access (a pc hook) */
} rig;

/* The world's case (before sealing, see test_world): a second machine on exact time. And
 * the reset cases' (test_reset_hook): the 6502 IRQ case's line into "reset:cpu" instead. */
static bool g_world, g_threaded, g_reset;
static void world_before(uam_machine *m)
{
    uam_world *w = uam_machine_world(m);
    CHECK(uam_link_hub_set_config(uam_world_link_hub(w), &(uam_link_hub_config){ .sync = UAM_LINK_EXACT })
              == UAM_OK, "the hub keeps exact time");
    CHECK(uam_machine_add_link_port(m, "net", "wire", 1000000) != NULL, "the rig's port");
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

/* The hart on a cycle clock with costs, the device on its clock stalling every access. */
static void on_cost_table(rig *g)
{
    uam_clock *root = uam_machine_clock(g->m);
    uam_clock *hc = uam_cycle_clock(g->m, "hart0.clock", root, 1, 1);
    CHECK(uam_clock_set_hz(root, 1000000) == UAM_OK && hc && uam_hart_set_clock(g->h, hc) == UAM_OK
              && uam_hart_set_unit_cost(g->h, false) == UAM_OK && uam_device_set_clock(g->dev, hc) == UAM_OK
              && test_busram_set_stall(g->dev, 1) == UAM_OK, "a hart on a cost table, the device stalling");
}

static void seal(rig *g, uint64_t entry, int ex)
{
    if (g_world)
        world_before(g->m);
    tm_seal_at(g->m, entry);
    if (ex == EX_J || ex == EX_BJ)
        CHECK(uam_machine_set_jit(g->m, true), "the JIT");
}

static void load(uam_machine *m, uint64_t a, const uint8_t *b, size_t n)
{
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, n) == UAM_OK, "load at 0x%llx", ULL(a));
}

static void make_x86(rig *g, int c, int ex)
{
    g->m = tm_new(&uam_isa_x86_64);
    if (!g->m)
        exit(1);
    g->h = uam_machine_hart(g->m, 0);
    uam_bus *bus = uam_machine_bus(g->m);
    g->dev = test_busram_create_units(g->m, "dev", X_DEV, 0x1000,
                                      c == C_X86_UNITS ? 1 : c == C_X86_MERGE ? 4 : 0);
    CHECK(uam_bus_map_ram(bus, "ram", 0, X_DEV) == UAM_OK
              && uam_bus_map_ram(bus, "ram2", X_DEV + 0x1000, X_RAM - X_DEV - 0x1000) == UAM_OK
              && uam_bus_map_ram(bus, "rom", 0xFFFF0000u, 0x10000) == UAM_OK
              && uam_bus_map_ram(bus, "ports", UAM_X86_PIO_BASE, UAM_X86_PIO_SIZE) == UAM_OK && g->dev
              && uam_space_map_device(uam_machine_space(g->m), g->dev, X_DEV, 0x1000, NULL) == UAM_OK,
          "x86: the memory");
    on_cost_table(g);
    if (c == C_X86_NMI)
        CHECK(uam_wire_named(g->m, "dev:irq", "hart0:nmi") == UAM_OK, "x86: the NMI");
    seal(g, X_CODE, ex);
    static uint8_t ivt[1024], handlers[16 * 256];
    for (unsigned v = 0; v < 256; v++) {
        const uint32_t hv = X_HANDLERS + 16 * v;
        ivt[4 * v] = (uint8_t)hv;
        ivt[4 * v + 1] = (uint8_t)(hv >> 8);
        handlers[16 * v] = 0xEB;   /* jmp $ */
        handlers[16 * v + 1] = 0xFE;
    }
    load(g->m, 0, ivt, sizeof(ivt));
    load(g->m, X_HANDLERS, handlers, sizeof(handlers));
    uint8_t code[16];
    size_t n = 0;
    for (unsigned i = 0; i < NOPS; i++)
        code[n++] = 0x90;
    unsigned vec = 2;
    uint32_t si = X_DEV + 0x100;
    switch (c) {
    case C_X86_DE:     code[n++] = 0xF6; code[n++] = 0xF3; vec = 0; break;   /* div bl */
    case C_X86_DE_MEM: code[n++] = 0xF6; code[n++] = 0x34; vec = 0; break;   /* div byte [si] */
    case C_X86_INT3:   code[n++] = 0xCC; vec = 3; break;
    case C_X86_UD2:    code[n++] = 0x0F; code[n++] = 0x0B; vec = 6; break;
    case C_X86_UNITS:  code[n++] = 0x66; code[n++] = 0x89; code[n++] = 0x04; break;   /* mov [si], eax */
    case C_X86_SPAN:   code[n++] = 0x66; code[n++] = 0x89; code[n++] = 0x04; si = X_DEV + 0xFFD; break;
    case C_X86_MERGE:  code[n++] = 0x88; code[n++] = 0x04; si = X_DEV + 0x101; break;   /* mov [si], al */
    default:           code[n++] = 0x90; break;
    }
    const uint32_t spin = X_CODE + (uint32_t)n;
    code[n++] = 0xEB;   /* jmp $ */
    code[n++] = 0xFE;
    load(g->m, X_CODE, code, n);
    uam_cpu *cpu = uam_machine_cpu(g->m, 0);
    x86_set_gpr(cpu, X86_RSP, X_STACK);
    x86_set_gpr(cpu, X86_RAX, 0x12345678);
    x86_set_gpr(cpu, X86_RBX, 0);
    x86_set_gpr(cpu, X86_RSI, si);
    g->handler = no_entry(c) ? spin : X_HANDLERS + 16 * vec;
}

/* AVR32's system registers and SR's fields (Architecture Manual, chapter 2). */
#define A32_SR    0u
#define A32_EVBA  4u
#define A32_MODE_SUP (1u << 22)

static void a32_sysw(uam_machine *m, uint32_t a, uint32_t v)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    CHECK(c->isa->sysreg_write(c, a / 4, v) == UAM_OK, "AVR32: write sysreg %u", (unsigned)a);
}

static uint32_t autovector(void *ctx, unsigned level)
{
    (void)ctx;
    return (0x200u + 0x10u * level) | 0xC000u;
}
static const uam_port_irq_ack_ops autovector_ops = { .ack = autovector };

static void make_avr32(rig *g, int c, int ex)
{
    g->m = tm_new(&uam_isa_avr32);
    if (!g->m)
        exit(1);
    g->h = uam_machine_hart(g->m, 0);
    CHECK(uam_avr32_configure(g->h, &uam_avr32a_ref) == UAM_OK, "AVR32A: configure");
    uam_bus *bus = uam_machine_bus(g->m);
    g->dev = test_busram_create_units(g->m, "dev", A_DEV, 0x1000, 1);   /* each word in 4 calls */
    CHECK(uam_bus_map_ram(bus, "ram", 0, A_HOLE) == UAM_OK
              && uam_bus_map_ram(bus, "ram2", A_STACK, A_RAM - A_STACK) == UAM_OK && g->dev
              && uam_space_map_device(uam_machine_space(g->m), g->dev, A_DEV, 0x1000, NULL) == UAM_OK,
          "AVR32A: the memory");
    uam_brick *intc = tm_receiver(g->m, "intc", NULL, NULL, 0);
    uam_port_offer_irq_ack(intc, "autovector", &autovector_ops, NULL);
    CHECK(uam_port_join_named(g->m, "hart0:autovector", "intc:autovector") == UAM_OK, "AVR32A: the autovector");
    on_cost_table(g);
    if (c == C_A32_INT0)
        CHECK(uam_wire_named(g->m, "dev:irq", "hart0:int0") == UAM_OK, "AVR32A: INT0");
    const uint32_t at = c == C_A32_FETCH ? A_HOLE - 2 * NOPS : A_CODE;
    seal(g, at, ex);
    static uint8_t table[0x400];
    for (size_t i = 0; i < sizeof(table); i += 2) {
        table[i] = 0xC0;   /* rjmp . */
        table[i + 1] = 0x08;
    }
    load(g->m, A_EVBA, table, sizeof(table));
    a32_sysw(g->m, A32_EVBA, A_EVBA);
    a32_sysw(g->m, A32_SR, A32_MODE_SUP);   /* GM, EM and the levels' masks clear */
    uint8_t code[32];
    size_t n = 0;
    for (unsigned i = 0; i < NOPS; i++) {
        code[n++] = 0xD7;   /* nop */
        code[n++] = 0x03;
    }
    switch (c) {
    case C_A32_ADDR:  code[n++] = 0x62; code[n++] = 0x00; g->handler = A_EVBA + 0x34; break;   /* ld.w r0, r1[0] */
    case C_A32_SCALL: code[n++] = 0xD7; code[n++] = 0x33; g->handler = A_EVBA + 0x100; break; /* scall */
    case C_A32_FETCH: g->handler = A_EVBA + 0x0C; break;   /* (nothing more: E000 is unmapped) */
    case C_A32_XCHG:   /* xchg r3, r1, r2: the word at r1 swapped with r2 */
        code[n++] = 0xE2; code[n++] = 0x02; code[n++] = 0x0B; code[n++] = 0x43;
        g->handler = at + (uint32_t)n;
        break;
    default:          code[n++] = 0xD7; code[n++] = 0x03; g->handler = A_EVBA + 0x200; break;
    }
    if (c != C_A32_FETCH) {
        code[n++] = 0xC0;   /* rjmp . */
        code[n++] = 0x08;
    }
    load(g->m, at, code, n);
    uam_cpu *cpu = uam_machine_cpu(g->m, 0);
    uam_cpu_reg_write(cpu, 4 * 1, 32, c == C_A32_XCHG ? A_DEV + 0x100 : A_DATA + 2);   /* r1 */
    uam_cpu_reg_write(cpu, 4 * 2, 32, 0x11223344u);   /* r2 */
    uam_cpu_reg_write(cpu, 4 * 13, 32, A_STACK);     /* SP */
}

static void make_xtensa(rig *g, int c, int ex)
{
    (void)c;
    g->m = tm_new_order(&uam_isa_xtensa, false);
    if (!g->m)
        exit(1);
    g->h = uam_machine_hart(g->m, 0);
    CHECK(uam_xtensa_configure(g->h, &uam_xtensa_lx6) == UAM_OK, "Xtensa: configure");
    CHECK(uam_bus_map_ram(uam_machine_bus(g->m), "ram", XT_RAM, 0x00100000u) == UAM_OK, "Xtensa: RAM");
    g->dev = test_busram_create(g->m, "dev", XT_ERI, 0x1000);
    uam_space *eri = uam_hart_reg_space(g->h, "eri");
    CHECK(eri && g->dev && uam_space_map_device(eri, g->dev, XT_ERI, 0x1000, NULL) == UAM_OK,
          "Xtensa: the external registers");
    on_cost_table(g);
    seal(g, XT_CODE, ex);
    uint8_t code[32];
    size_t n = 0;
    for (unsigned i = 0; i < NOPS; i++) {   /* nop */
        code[n++] = 0xF0;
        code[n++] = 0x20;
        code[n++] = 0x00;
    }
    code[n++] = 0x30;   /* rer a3, a2 */
    code[n++] = 0x62;
    code[n++] = 0x40;
    const uint32_t spin = XT_CODE + (uint32_t)n;
    const uint32_t j = (0x3FFFFu & (uint32_t)-4) << 6 | 0x06;   /* j . */
    code[n++] = (uint8_t)j;
    code[n++] = (uint8_t)(j >> 8);
    code[n++] = (uint8_t)(j >> 16);
    load(g->m, XT_CODE, code, n);
    uam_cpu *cpu = uam_machine_cpu(g->m, 0);
    CHECK(cpu->isa->sysreg_write(cpu, 230, PS_WOE) == UAM_OK, "Xtensa: PS");
    xt_set_reg(cpu, XT_A(1), XT_STACK);
    xt_set_reg(cpu, XT_A(2), XT_ERI + 0x10);
    g->handler = spin;
}

/* RISC-V (no entry makes an access: what the rule foresees is the access's alone): RAM at
 * 0, the device at R_DEV (served a byte at a time, or at any width for the load across its
 * end into RAM after it); LUI a0, NOPs, then LW a1 or AMOSWAP.W a1, a2, (a0); a spin. */
#define R_CODE 0x1000u
#define R_DEV  0x10000u

static void put_le32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void make_rv(rig *g, int c, int ex)
{
    g->m = tm_new(&uam_isa_rv32);
    if (!g->m)
        exit(1);
    g->h = uam_machine_hart(g->m, 0);
    uam_space *sp = uam_machine_space(g->m);
    g->dev = test_busram_create_units(g->m, "dev", R_DEV, 0x1000, c == C_RV_SPAN ? 0 : 1);
    CHECK(uam_space_map_ram(sp, "ram", 0, R_DEV) == UAM_OK
              && uam_space_map_ram(sp, "ram2", R_DEV + 0x1000, 0x10000) == UAM_OK && g->dev
              && uam_space_map_device(sp, g->dev, R_DEV, 0x1000, NULL) == UAM_OK, "RISC-V: the memory");
    on_cost_table(g);
    seal(g, R_CODE, ex);
    uint8_t code[64];
    size_t n = 0;
    put_le32(code + n, c == C_RV_SPAN ? 0x00011537u : 0x00010537u);   /* lui a0, 0x11 or 0x10 */
    n += 4;
    for (unsigned i = 0; i < NOPS; i++, n += 4)
        put_le32(code + n, 0x00000013u);   /* nop */
    put_le32(code + n, c == C_RV_UNITS ? 0x10052583u      /* lw a1, 0x100(a0) */
                     : c == C_RV_SPAN  ? 0xFFE52583u      /* lw a1, -2(a0): 2 bytes in the device */
                                       : 0x08C525AFu);    /* amoswap.w a1, a2, (a0) */
    n += 4;
    g->handler = R_CODE + (uint32_t)n;
    put_le32(code + n, 0x0000006Fu);   /* j . */
    n += 4;
    load(g->m, R_CODE, code, n);
}

/* PowerPC (the classic model): RAM at 0, the device at P_DEV (64 KiB: the hashed page
 * table at its base, SDR1's HTABORG with a mask of 0; the page P_DATA maps), code at P_CODE
 * with translation off for fetches, or at P_EA (page A, its entry referenced) branching to
 * page B (its entry not) with it on. The system register ids (isa/ppc32/ppc.h): MSR 0x1000,
 * segment register n 0x1100 + n, SPR n n. */
#define P_CODE  0x00001000u
#define P_DEV   0x00300000u
#define P_DATA  0x00301000u   /* the physical page, in the device */
#define P_DEA   0x00200000u   /* the data's effective address */
#define P_EA    0x00400000u   /* the code's effective address (page A; B follows) */
#define P_SPR   1008u         /* an SPR the model leaves to the board */

static void pte(uint8_t *mem, uint32_t ea, uint32_t pa, bool referenced)
{
    const uint32_t pidx = (ea >> 12) & 0xFFFF, hash = pidx;   /* VSID 0 */
    const uint32_t pteg = (hash & 0x3FF) << 6;
    const uint32_t w0 = 0x80000000u | (pidx >> 10), w1 = (pa & 0xFFFFF000u) | (referenced ? 0x100 : 0) | 2;
    for (unsigned i = 0; i < 4; i++) {
        mem[pteg + i] = (uint8_t)(w0 >> (24 - 8 * i));
        mem[pteg + 4 + i] = (uint8_t)(w1 >> (24 - 8 * i));
    }
}

static void put_be32(uint8_t *p, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        p[i] = (uint8_t)(v >> (24 - 8 * i));
}

static void make_ppc(rig *g, int c, int ex)
{
    const bool wide = c == C_PPC64_SPR, spr_case = wide || c == C_PPC_SPR;
    g->m = tm_new(wide ? &uam_isa_ppc64 : &uam_isa_ppc32);
    if (!g->m)
        exit(1);
    g->h = uam_machine_hart(g->m, 0);
    uam_bus *bus = uam_machine_bus(g->m);
    CHECK(uam_bus_map_ram(bus, "ram", 0, 0x00100000u) == UAM_OK, "PowerPC: RAM");
    if (spr_case) {
        const unsigned size = wide ? 0x2000 : 0x1000;
        g->dev = test_busram_create_units(g->m, "dev", 0, size, 1);   /* an SPR in 4 calls, or 8 */
        uam_space *spr = uam_hart_reg_space(g->h, "spr");
        CHECK(spr && g->dev && uam_space_map_device(spr, g->dev, 0, size, NULL) == UAM_OK, "PowerPC: the SPRs");
    } else {
        g->dev = test_busram_create(g->m, "dev", P_DEV, 0x10000);
        CHECK(g->dev && uam_space_map_device(uam_machine_space(g->m), g->dev, P_DEV, 0x10000, NULL) == UAM_OK,
              "PowerPC: the device");
    }
    on_cost_table(g);
    const uint32_t at = c == C_PPC_RCF ? P_EA : P_CODE;
    seal(g, at, ex);
    uam_cpu *cpu = uam_machine_cpu(g->m, 0);
    uint8_t code[64];
    size_t n = 0;
    for (unsigned i = 0; i < NOPS; i++, n += 4)
        put_be32(code + n, 0x60000000u);   /* nop */
    if (c == C_PPC_RC)
        put_be32(code + (n += 4) - 4, 0x80640000u);   /* lwz r3, 0(r4) */
    else if (spr_case)
        put_be32(code + (n += 4) - 4, 0x7C0002A6u | 3u << 21 | (P_SPR & 31) << 16 | (P_SPR >> 5) << 11);
    if (c == C_PPC_RCF) {   /* b to page B, which spins */
        put_be32(code + n, 0x48000000u | (0x1000u - (uint32_t)n));
        n += 4;
        load(g->m, 0x2000, code, n);
        uint8_t spin[8];
        put_be32(spin, 0x60000000u);
        put_be32(spin + 4, 0x48000000u);   /* b . */
        load(g->m, 0x3000, spin, sizeof(spin));
        g->handler = P_EA + 0x1004;
    } else {
        g->handler = at + (uint32_t)n;
        put_be32(code + n, 0x48000000u);   /* b . */
        n += 4;
        load(g->m, at, code, n);
    }
    uint8_t *mem = test_busram_bytes(g->dev);
    if (c == C_PPC_RC) {
        pte(mem, P_DEA, P_DATA, false);
        put_be32(mem + (P_DATA - P_DEV), 0xCAFEF00Du);
    } else if (c == C_PPC_RCF) {
        pte(mem, P_EA, 0x2000, true);
        pte(mem, P_EA + 0x1000, 0x3000, false);
    }
    CHECK(cpu->isa->sysreg_write(cpu, 25, P_DEV) == UAM_OK                    /* SDR1 */
              && cpu->isa->sysreg_write(cpu, 0x1100, 0) == UAM_OK              /* SR0: VSID 0, keys 0 */
              && cpu->isa->sysreg_write(cpu, 0x1000, c == C_PPC_RCF ? 0x30 : c == C_PPC_RC ? 0x10 : 0) == UAM_OK,
          "PowerPC: SDR1, SR0, MSR");   /* MSR: IR 0x20, DR 0x10 */
    if (!wide)
        uam_cpu_reg_write(cpu, 4 * 4, 32, P_DEA);   /* r4 */
}

/* The 6502 and the Z80: RAM, the device (served 4 bytes at a time) over the 6502's zero
 * page and stack (0x0000-0x0FFF) or the Z80's 0x8000-0x8FFF. The 6502: CLI, NOPs, then STA
 * $0201 or another NOP (the IRQ raised at cycle 3: its pushes into the stack), the handler
 * at E_HANDLER; the Z80: NOPs, LD HL,0x8001 and LD (HL),A. */
#define E_CODE    0x1000u
#define E_HANDLER 0x1800u
#define Z_DEV     0x8000u

static void make_8bit(rig *g, int c, int ex)
{
    const bool z80 = c == C_Z80_MERGE;
    g->m = tm_new(z80 ? &uam_isa_z80 : &uam_isa_m6502);
    if (!g->m)
        exit(1);
    g->h = uam_machine_hart(g->m, 0);
    CHECK(z80 ? uam_z80_configure(g->h, &uam_z80_nmos_ref) == UAM_OK
              : uam_m6502_configure(g->h, &uam_m6502_nmos) == UAM_OK, "configure");
    uam_space *sp = uam_machine_space(g->m);
    const uint32_t dev = z80 ? Z_DEV : 0;
    g->dev = test_busram_create_units(g->m, "dev", dev, 0x1000, 4);
    CHECK(g->dev && uam_space_map_device(sp, g->dev, dev, 0x1000, NULL) == UAM_OK
              && (z80 ? uam_space_map_ram(sp, "ram", 0, Z_DEV) == UAM_OK
                            && uam_space_map_ram(sp, "ram2", Z_DEV + 0x1000, 0x10000 - Z_DEV - 0x1000) == UAM_OK
                      : uam_space_map_ram(sp, "ram", 0x1000, 0xF000) == UAM_OK),
          "the memory");
    on_cost_table(g);
    if (ex >= EX_BI)
        CHECK(uam_hart_set_bus_timing(g->h, true) == UAM_OK, "bus timing");
    if (ex == EX_S)
        CHECK(uam_hart_set_stepped(g->h, z80 ? &bus_table_z80 : &bus_table_6502, UAM_STEPPED_CHECK, NULL, NULL)
                  == UAM_OK, "the stepped interpreter");
    if (c == C_6502_IRQ && g_reset)
        CHECK(uam_machine_resets(g->m) && uam_wire_named(g->m, "dev:irq", "reset:cpu") == UAM_OK, "the reset");
    else if (c == C_6502_IRQ)
        CHECK(uam_wire_named(g->m, "dev:irq", "hart0:irq1") == UAM_OK, "the IRQ");
    seal(g, E_CODE, ex);
    uint8_t code[32];
    size_t n = 0;
    if (!z80)
        code[n++] = 0x58;   /* cli */
    for (unsigned i = 0; i < NOPS; i++)
        code[n++] = z80 ? 0x00 : 0xEA;
    if (z80) {
        code[n++] = 0x21; code[n++] = 0x01; code[n++] = 0x80;   /* ld hl, 0x8001 */
        code[n++] = 0x77;                                       /* ld (hl), a */
    } else if (c == C_6502_MERGE) {
        code[n++] = 0x8D; code[n++] = 0x01; code[n++] = 0x02;   /* sta $0201 */
    } else {
        code[n++] = 0xEA;
    }
    const uint32_t spin = E_CODE + (uint32_t)n;
    if (z80) {
        code[n++] = 0x18; code[n++] = 0xFE;   /* jr $ */
    } else {
        code[n++] = 0x4C; code[n++] = (uint8_t)spin; code[n++] = (uint8_t)(spin >> 8);   /* jmp spin */
    }
    load(g->m, E_CODE, code, n);
    if (!z80) {
        const uint8_t h[3] = { 0x4C, (uint8_t)E_HANDLER, (uint8_t)(E_HANDLER >> 8) };   /* jmp $ */
        const uint8_t v[6] = { 0, 0, (uint8_t)E_CODE, (uint8_t)(E_CODE >> 8), (uint8_t)E_HANDLER,
                               (uint8_t)(E_HANDLER >> 8) };
        load(g->m, E_HANDLER, h, sizeof(h));
        load(g->m, 0xFFFA, v, sizeof(v));
    }
    uam_hart_set_pc(g->h, E_CODE);   /* (sealed before the vectors were there) */
    g->handler = c == C_6502_IRQ ? E_HANDLER : spin;
}

static void make(rig *g, int c, int ex)
{
    *g = (rig){ 0 };
    if (is_x86(c))
        make_x86(g, c, ex);
    else if (is_a32(c))
        make_avr32(g, c, ex);
    else if (c == C_XT_RER)
        make_xtensa(g, c, ex);
    else if (is_rv(c))
        make_rv(g, c, ex);
    else if (is_ppc(c))
        make_ppc(g, c, ex);
    else
        make_8bit(g, c, ex);
}

/* ---- one run --------------------------------------------------------------------------- */

typedef struct ends {
    uint64_t at, ic, entries, n_at;           /* at the cut */
    uint64_t cycles, icount, pc, digest, logs, n, entries_end, entry_at, handler;
} ends;

/* What the hooks count: exceptions and interrupts taken, the first one's instruction, and
 * (a world) the entries checked against the machine's limit (its grant inside a turn) and
 * those that ended past it: an interrupt's in its hook (after the entry), an exception's at
 * the handler's arrival against the limit in force when it was raised (its hook comes
 * before the entry). */
static uint64_t n_entries, entry_at, i0_now, n_arrivals, n_past, exc_grant;
static bool exc_armed;
static rig *cur;
static void past_check(uint64_t limit)
{
    n_arrivals++;
    n_past += limit && uam_clock_now(uam_machine_clock(cur->m)) > limit;
    if (getenv("EH_DEBUG"))
        fprintf(stderr, "arrival at %llu, limit %llu, now %llu, limit now %llu\n", ULL(uam_hart_cycles(cur->h)),
                ULL(limit), ULL(uam_clock_now(uam_machine_clock(cur->m))), ULL(uam_machine_max_time(cur->m)));
}
static uam_hook_action on_exc(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    (void)ctx;
    (void)e;
    if (!n_entries++)
        entry_at = cpu->icount - i0_now;
    exc_grant = uam_machine_max_time(cur->m);
    exc_armed = true;
    return UAM_HOOK_CONTINUE;
}
static uam_hook_action on_irq(void *ctx, uam_cpu *cpu, const uam_interrupt *irq)
{
    (void)ctx;
    (void)irq;
    if (!n_entries++)
        entry_at = cpu->icount - i0_now;
    past_check(uam_machine_max_time(cur->m));
    return UAM_HOOK_CONTINUE;
}
static uam_hook_action on_handler(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx;
    (void)cpu;
    (void)pc;
    if (exc_armed)
        past_check(exc_grant);
    exc_armed = false;
    return UAM_HOOK_CONTINUE;
}
/* (A world, a case without an entry: the limit in force at the access's last byte the
 * device logs, checked at the spin it goes on to: the instruction ends in that turn.) */
static void on_access(void *ctx, uam_device *dev)
{
    (void)ctx;
    (void)dev;
    exc_grant = uam_machine_max_time(cur->m);
    exc_armed = true;
}

/* The reset cases: a board's reset hook reading and writing the stalling device (a tool's
 * accesses, uam_space_read and _write: no master) g_hook_accesses times, the hart's count
 * when it runs, and the host poll's (test_host_reset) request at that count. */
static unsigned g_hook_accesses;
static uint64_t reset_icount, n_resets;
static void on_reset(uam_machine *m, uam_reset_kind kind, uam_brick *domain, void *ctx)
{
    (void)kind;
    (void)domain;
    rig *g = ctx;
    uam_space *sp = uam_machine_space(m);
    for (unsigned i = 0; i < g_hook_accesses; i++) {
        uint64_t v = 0;
        CHECK(uam_space_read(sp, 0x0400 + 4 * i, 4, UAM_ACC_LE, &v) == UAM_OK
                  && uam_space_write(sp, 0x0400 + 4 * i, 4, UAM_ACC_LE, v + 1) == UAM_OK, "the hook's accesses");
    }
    if (!n_resets++)
        reset_icount = uam_hart_icount(g->h);
}

static void run_one(int c, int ex, uint64_t k, uint64_t w, ends *o)
{
    rig g;
    make(&g, c, ex);
    cur = &g;
    const uint64_t c0 = uam_hart_cycles(g.h), i0 = uam_hart_icount(g.h);
    i0_now = i0;
    n_entries = 0;
    entry_at = UINT64_MAX;
    exc_armed = false;
    uam_hart_add_exc_hook(g.h, on_exc, NULL);
    uam_hart_add_irq_hook(g.h, on_irq, NULL);
    CHECK(uam_hart_add_pc_hook(g.h, g.handler, on_handler, NULL) == UAM_OK, "the handler's hook");
    if (g_world && no_entry(c))
        test_busram_set_observer(g.dev, on_access, NULL);
    if (g_reset)
        uam_machine_add_reset_hook(g.m, on_reset, &g);
    if (is_irq(c))
        test_busram_raise_at(g.dev, c0 + RAISE);
    *o = (ends){ 0 };
    if (k) {
        uam_machine_set_max_time(g.m, c0 + k);
        uam_machine_run(g.m, 0);
        o->at = uam_hart_cycles(g.h) - c0;
        o->ic = uam_hart_icount(g.h) - i0;
        o->entries = n_entries;
        (void)test_busram_log(g.dev, NULL, &o->n_at);
    }
    if (g_world) {
        uam_world *wd = uam_machine_world(g.m);
        CHECK(!uam_world_run(wd, uam_machine_world_span(g.m, c0 + w)), "%s: the world's run ends at its span",
              case_name[c]);
    } else {
        uam_machine_set_max_time(g.m, c0 + w);
        const int why = uam_machine_run(g.m, 0);
        if (getenv("EH_DEBUG"))
            fprintf(stderr, "%s: run ends %d\n", case_name[c], why);
    }
    o->cycles = uam_hart_cycles(g.h) - c0;
    o->icount = uam_hart_icount(g.h) - i0;
    o->pc = uam_hart_pc(g.h);
    o->entries_end = n_entries;
    o->entry_at = entry_at;
    o->handler = g.handler;
    if (!g_world) {   /* (the world's machine has a port: another digest) */
        uam_snapshot *snap = NULL;
        CHECK(uam_snapshot_take(g.m, &snap) == UAM_OK, "a snapshot");
        o->digest = snap ? uam_snapshot_digest(snap) : 0;
        uam_snapshot_free(snap);
    }
    size_t n;
    const test_busram_entry *l = test_busram_log(g.dev, &n, &o->n);
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < n; i++)
        h = (h ^ (l[i].time * 31 + l[i].addr * 7 + l[i].value * 3 + l[i].write)) * UINT64_C(0x100000001b3);
    o->logs = h;
    cur = NULL;
    tm_free(g.m);
}

static bool same_end(const ends *a, const ends *b, bool digest)
{
    return a->cycles == b->cycles && a->icount == b->icount && a->pc == b->pc && (!digest || a->digest == b->digest)
        && a->logs == b->logs && a->n == b->n && a->entries_end == b->entries_end && a->entry_at == b->entry_at;
}

/* ---- the tests ------------------------------------------------------------------------- */

static uint64_t n_cuts, n_held[N_CASES];

static void test_cuts(int c, int ex)
{
    const uint64_t W = case_w(c);
    const char x = ex_letter[ex];
    ends whole;
    run_one(c, ex, 0, W, &whole);
    CHECK((whole.entries_end >= 1 || no_entry(c)) && whole.n >= 1 && whole.cycles <= W
              && whole.pc == whole.handler,
          "%s (%c): the run not cut makes the entry (%llu), the device reached (%llu), at %llu <= %llu, ends at "
          "0x%llx", case_name[c], x, ULL(whole.entries_end), ULL(whole.n), ULL(whole.cycles), ULL(W), ULL(whole.pc));
    for (uint64_t k = 1; k < W; k++) {
        if (!cut_at(c, k))
            continue;
        ends r;
        run_one(c, ex, k, W, &r);
        CHECK(r.at <= k, "%s (%c): cut at %llu: the hart not past it (%llu)", case_name[c], x, ULL(k), ULL(r.at));
        /* held: short of the limit, before the entry or the access, the instructions before it run */
        n_held[c] += !r.entries && r.at < k && r.ic >= (is_irq(c) ? RAISE : NOPS) && r.n_at < whole.n;
        CHECK(same_end(&r, &whole, true),
              "%s (%c): cut at %llu and run on: the whole run's end (cycles %llu/%llu, count %llu/%llu, entries "
              "%llu/%llu at %llu/%llu, device accesses %llu/%llu)",
              case_name[c], x, ULL(k), ULL(r.cycles), ULL(whole.cycles), ULL(r.icount), ULL(whole.icount),
              ULL(r.entries_end), ULL(whole.entries_end), ULL(r.entry_at), ULL(whole.entry_at), ULL(r.n),
              ULL(whole.n));
        n_cuts++;
    }
}

static void test_world(int c, int ex, bool threaded)
{
    const uint64_t W = case_w(c);
    ends whole;
    run_one(c, ex, 0, W, &whole);
    g_world = true;
    g_threaded = threaded;
    const uint64_t a0 = n_arrivals, p0 = n_past;
    ends r;
    run_one(c, ex, 0, W, &r);
    g_world = g_threaded = false;
    CHECK(n_arrivals > a0 && n_past == p0, "%s (%c, %s runner): every entry or access inside its grant (%llu, %llu past)",
          case_name[c], ex_letter[ex], threaded ? "threaded" : "turn", ULL(n_arrivals - a0), ULL(n_past - p0));
    CHECK(same_end(&r, &whole, false), "%s (%c, %s runner): the world's run ends as the run alone (cycles %llu/%llu)",
          case_name[c], ex_letter[ex], threaded ? "threaded" : "turn", ULL(r.cycles), ULL(whole.cycles));
}

/* A reset the device's line requests, its hook making accesses of the stalling device:
 * they stall nothing (the run as the run whose hook makes none), and a run cut anywhere is
 * never past its limit and ends as the run not cut. */
static void test_reset_hook(int ex)
{
    const int c = C_6502_IRQ;
    const uint64_t W = case_w(c);
    const char x = ex_letter[ex];
    g_reset = true;
    ends none, whole;
    g_hook_accesses = 0;
    n_resets = 0;
    run_one(c, ex, 0, W, &none);
    g_hook_accesses = 8;
    n_resets = 0;
    run_one(c, ex, 0, W, &whole);
    CHECK(n_resets >= 1 && whole.cycles == none.cycles && whole.icount == none.icount && whole.pc == none.pc,
          "reset hook (%c): a reset taken (%llu), the hook's 16 accesses stall nothing (cycles %llu/%llu, count "
          "%llu/%llu)", x, ULL(n_resets), ULL(whole.cycles), ULL(none.cycles), ULL(whole.icount), ULL(none.icount));
    for (uint64_t k = 1; k < W; k++) {
        ends r;
        run_one(c, ex, k, W, &r);
        CHECK(r.at <= k, "reset hook (%c): cut at %llu: the hart not past it (%llu)", x, ULL(k), ULL(r.at));
        CHECK(same_end(&r, &whole, true), "reset hook (%c): cut at %llu and run on: the whole run's end (cycles "
              "%llu/%llu, count %llu/%llu)", x, ULL(k), ULL(r.cycles), ULL(whole.cycles), ULL(r.icount),
              ULL(whole.icount));
        n_cuts++;
    }
    g_reset = false;
    g_hook_accesses = 0;
}

/* A reset the host poll requests (uam_run_request_reset, its bridge polled every block):
 * taken at that boundary, before another instruction runs (the reset hook sees the count
 * the poll saw). */
static uam_machine *poll_m;
static uint64_t poll_icount;
static void reset_poll(void *ctx)
{
    rig *g = ctx;
    if (poll_icount == UINT64_MAX && uam_hart_icount(g->h) >= 3) {
        poll_icount = uam_hart_icount(g->h);
        uam_run_request_reset(uam_machine_run_state(poll_m), UAM_RESET_CPU);
    }
}

static void test_host_reset(int ex)
{
    rig g;
    g_reset = true;
    make(&g, C_6502_MERGE, ex);
    g_reset = false;
    cur = &g;
    poll_m = g.m;
    poll_icount = reset_icount = UINT64_MAX;
    n_resets = 0;
    const uam_run_host bridge = { .poll = reset_poll, .poll_interval = 1, .ctx = &g };
    uam_run_set_host(uam_machine_run_state(g.m), &bridge);
    uam_machine_add_reset_hook(g.m, on_reset, &g);
    uam_machine_set_max_time(g.m, uam_hart_cycles(g.h) + 60);
    uam_machine_run(g.m, 0);
    CHECK(n_resets >= 1 && poll_icount != UINT64_MAX && reset_icount == poll_icount,
          "host reset (%c): taken at the poll's boundary (%llu resets, polled at count %llu, reset at %llu)",
          ex_letter[ex], ULL(n_resets), ULL(poll_icount), ULL(reset_icount));
    cur = NULL;
    tm_free(g.m);
}

int main(void)
{
    const char *only = getenv("EH_ONLY");   /* (debugging: one case, by number) */
    for (int c = 0; c < N_CASES; c++)
        for (int ex = 0; ex < case_execs(c); ex++)
            if (!only || atoi(only) == c)
                test_cuts(c, ex);
    for (int c = 0; c < N_CASES; c++) {
        if (only && atoi(only) != c)
            continue;
        /* (The fetch's walk: its write stalls nothing, foreseen as nothing: nothing to hold.) */
        CHECK(n_held[c] >= 2 || c == C_PPC_RCF, "%s: entries or accesses held at a limit (%llu)", case_name[c],
              ULL(n_held[c]));
        for (int ex = 0; ex < case_execs(c); ex++)
            for (int t = 0; t < 2; t++)
                test_world(c, ex, t);
    }
    for (int ex = 0; ex < N_EX; ex++)
        test_reset_hook(ex);
    for (int ex = 0; ex < N_EX; ex++)
        test_host_reset(ex);
    printf("test_entry_held: %d checks, %d failed (%llu cuts)\n", n_checks, n_failed, ULL(n_cuts));
    return n_failed ? 1 : 0;
}
