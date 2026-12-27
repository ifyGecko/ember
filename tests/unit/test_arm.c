/*
 * test_arm.c - The ARMv7-A module's parts the self-test firmware cannot reach on arm-ref:
 * the reset state in both byte orders and the CPU model (uam_arm_configure, MPIDR per
 * processor), the register banks of every mode seen through the system registers (User
 * registers from FIQ mode, the banked SPs, SPSRs, reserved modes, User mode's writes), the
 * entry of each exception in ARM and Thumb state (mode, SPSR, the LR offset, the A/I/F
 * masks, IFSR/IFAR on a fetch bus error, DFSR/DFAR, SPSR.IT after an SVC in an IT block),
 * the vector base (VBAR, SCTLR.V), SCTLR.TE and EE at entry, CP15 from User mode, the IRQ
 * and FIQ inputs through the board's API (masks, FIQ above IRQ, WFI waking regardless of
 * CPSR.I, the lines reported), an interrupt return through SPSR, the generic timer's
 * outputs (the sink, IMASK, CNTVOFF, CNTKCTL), translation table formats the self-test
 * does not build (supersections, large pages, the TTBR0/TTBR1 split, PD1, manager domains,
 * walks that hit nothing, big-endian tables), the debugger view, the dump, a snapshot of
 * the ISA state, BE8 data against little-endian code, and the arm-ref board's GIC: SPI
 * priorities, the priority mask and running priority, level inputs after EOI, and the
 * generic timer's PPI.
 *
 * Each test runs on a bare machine: RAM at 0 (the vectors) and at 0xFFFF0000 (the high
 * vectors), every vector a branch to itself, so an exception or interrupt leaves the hart
 * spinning where it was delivered. The tests that execute code run interpreted and under
 * the JIT.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../isa/arm/arm.h"
#include "test_machine.h"
#include "uam/boards.h"
#include "uam/dev/gic.h"
#include "uam/isa/arm.h"
#include "uam/isa/z80.h"
#include "uam/snapshot.h"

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

#define EQ64(got, want, what) do {                                         \
        uint64_t g_ = (got), w_ = (want);                                  \
        CHECK(g_ == w_, "%s: got 0x%llx want 0x%llx", what,                \
              (unsigned long long)g_, (unsigned long long)w_);             \
    } while (0)

#define RAM_SIZE 0x00100000u
#define HIVEC    0xFFFF0000u
#define CODE     0x00001000u
#define DATA     0x00008000u
#define NOWHERE  0x20000000u   /* nothing mapped */

/* ---- instruction encodings (each checked with objdump) ------------------------------ */

#define A_UDF      0xE7F000F0u   /* udf #0 */
#define A_SVC      0xEF000012u   /* svc #0x12 */
#define A_BKPT     0xE1200073u   /* bkpt #3 */
#define A_LDR      0xE5921000u   /* ldr r1, [r2] */
#define A_STR4     0xE5821004u   /* str r1, [r2, #4] */
#define A_LDREX    0xE1921F9Fu   /* ldrex r1, [r2] */
#define A_BX_R2    0xE12FFF12u   /* bx r2 */
#define A_SPIN     0xEAFFFFFEu   /* b . */
#define A_WFI      0xE320F003u
#define A_WFINE    0x1320F003u
#define A_ERET     0xE25EF004u   /* subs pc, lr, #4 */
#define A_SPSR_C   0xE361F09Fu   /* msr spsr_c, #0x9f (System, I set) */
#define A_STR3     0xE5823000u   /* str r3, [r2] */
#define A_LDRB4    0xE5D24000u   /* ldrb r4, [r2] */
#define A_LDRH5    0xE1D250B0u   /* ldrh r5, [r2] */
#define A_LDR6     0xE5926000u   /* ldr r6, [r2] */
/* mrc/mcr p15, opc1, rt, CRn, CRm, opc2 */
static uint32_t MRC(unsigned o1, unsigned rt, unsigned n, unsigned m, unsigned o2)
{
    return 0xEE100F10u | o1 << 21 | n << 16 | rt << 12 | o2 << 5 | m;
}
static uint32_t MCR(unsigned o1, unsigned rt, unsigned n, unsigned m, unsigned o2)
{
    return MRC(o1, rt, n, m, o2) & ~(1u << 20);
}
#define T_UDF      0xDE00u       /* udf #0 */
#define T_UDF_W    0xF7F0A000u   /* udf.w #0 */
#define T_SVC      0xDF12u       /* svc #0x12 */
#define T_BKPT     0xBE03u       /* bkpt #3 */
#define T_LDR      0x6811u       /* ldr r1, [r2] */
#define T_STR4     0x6051u       /* str r1, [r2, #4] */
#define T_BX_R2    0x4710u       /* bx r2 */
#define T_SPIN     0xE7FEu       /* b.n . */
#define T_WFI      0xBF30u
#define T_ITT_EQ   0xBF04u       /* itt eq */
#define T_SVC1     0xDF01u       /* svc #1 */
#define T_ADD1     0x3101u       /* add(s) r1, #1 */

/* CP15 registers by system register id. */
#define SCTLR    ARM_SR_CP(15, 0, 1, 0, 0)
#define MIDR     ARM_SR_CP(15, 0, 0, 0, 0)
#define MPIDR    ARM_SR_CP(15, 0, 0, 0, 5)
#define TTBR0    ARM_SR_CP(15, 0, 2, 0, 0)
#define TTBR1    ARM_SR_CP(15, 0, 2, 0, 1)
#define TTBCR    ARM_SR_CP(15, 0, 2, 0, 2)
#define DACR     ARM_SR_CP(15, 0, 3, 0, 0)
#define DFSR     ARM_SR_CP(15, 0, 5, 0, 0)
#define IFSR     ARM_SR_CP(15, 0, 5, 0, 1)
#define DFAR     ARM_SR_CP(15, 0, 6, 0, 0)
#define IFAR     ARM_SR_CP(15, 0, 6, 0, 2)
#define PAR      ARM_SR_CP(15, 0, 7, 4, 0)
#define ATS1CUR  ARM_SR_CP(15, 0, 7, 8, 2)
#define VBAR     ARM_SR_CP(15, 0, 12, 0, 0)
#define ISR      ARM_SR_CP(15, 0, 12, 1, 0)
#define TPIDRURW ARM_SR_CP(15, 0, 13, 0, 2)
#define TPIDRPRW ARM_SR_CP(15, 0, 13, 0, 4)
#define CNTFRQ   ARM_SR_CP(15, 0, 14, 0, 0)
#define CNTKCTL  ARM_SR_CP(15, 0, 14, 1, 0)
#define CNTP_CTL ARM_SR_CP(15, 0, 14, 2, 1)
#define CNTV_CTL ARM_SR_CP(15, 0, 14, 3, 1)
#define CNTV_TVAL ARM_SR_CP(15, 0, 14, 3, 0)
#define CNTPCT   ARM_SR_CP64(15, 0, 14)
#define CNTVCT   ARM_SR_CP64(15, 1, 14)
#define CNTP_CVAL ARM_SR_CP64(15, 2, 14)
#define CNTV_CVAL ARM_SR_CP64(15, 3, 14)
#define CNTVOFF  ARM_SR_CP64(15, 4, 14)
#define CPSR_W   (ARM_SR_CPSR | 3)          /* the c and x fields: mode, A, I, F, E */
#define SPSR_W   (ARM_SR_SPSR | 0xF)

/* ---- the machine ----------------------------------------------------------------- */

static bool is_be(uam_machine *m) { return uam_hart_big_endian(uam_machine_hart(m, 0)); }

/* Instructions are little-endian in both byte orders (BE8). */
static uint32_t a32(uam_machine *m, uint32_t a, uint32_t w)
{
    const uint8_t b[4] = { (uint8_t)w, (uint8_t)(w >> 8), (uint8_t)(w >> 16), (uint8_t)(w >> 24) };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, 4) == UAM_OK, "load at 0x%x", (unsigned)a);
    return a + 4;
}
static uint32_t t16(uam_machine *m, uint32_t a, uint32_t hw)
{
    const uint8_t b[2] = { (uint8_t)hw, (uint8_t)(hw >> 8) };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, 2) == UAM_OK, "load at 0x%x", (unsigned)a);
    return a + 2;
}
static uint32_t t32(uam_machine *m, uint32_t a, uint32_t w) { return t16(m, t16(m, a, w >> 16), w & 0xFFFF); }
/* A data word in the hart's reset byte order. */
static void data32(uam_machine *m, uint32_t a, uint32_t v)
{
    uam_bus_write(uam_machine_bus(m), a, 4, is_be(m) ? UAM_ACC_BE : UAM_ACC_LE, v);
}
static uint8_t mem8(uam_machine *m, uint32_t a)
{
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(m), a, 1, UAM_ACC_LE, &v);
    return (uint8_t)v;
}
static uint32_t r(uam_machine *m, unsigned n) { return (uint32_t)uam_cpu_reg_read(uam_machine_cpu(m, 0), ARM_REG_OFF(n), 32); }
static void setr(uam_machine *m, unsigned n, uint32_t v) { uam_cpu_reg_write(uam_machine_cpu(m, 0), ARM_REG_OFF(n), 32, v); }
static void sysw(uam_machine *m, uint32_t id, uint64_t v)
{
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_write(uam_machine_cpu(m, 0), id, v) == UAM_OK, "write sysreg 0x%x", (unsigned)id);
}
static uint64_t sysr(uam_machine *m, uint32_t id)
{
    uint64_t v = 0;
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_read(uam_machine_cpu(m, 0), id, &v) == UAM_OK, "read sysreg 0x%x", (unsigned)id);
    return v;
}
static unsigned mode(uam_machine *m) { return (unsigned)sysr(m, ARM_SR_CPSR) & CPSR_M_MASK; }
/* Switch mode (and set A, I, F, E) through the CPSR's control fields. */
static void to_mode(uam_machine *m, uint32_t cpsr) { sysw(m, CPSR_W, cpsr); }
static uint32_t cpsr_e(uam_machine *m) { return is_be(m) ? CPSR_E : 0; }
static void line(uam_machine *m, unsigned n, int level) { uam_cpu_irq_sink(uam_machine_hart(m, 0), n, level); }
static bool take(uam_machine *m) { return uam_machine_cpu(m, 0)->isa->irq_take(uam_machine_cpu(m, 0)); }
static bool wake(uam_machine *m) { return uam_machine_cpu(m, 0)->isa->irq_wakeup(uam_machine_cpu(m, 0)); }
static void run(uam_machine *m, uint32_t pc, uint64_t n)
{
    uam_machine_cpu(m, 0)->pc = pc;
    uam_machine_run(m, n);
}
static void tick(uam_machine *m, uint64_t n)
{
    uam_machine_sched(m)->idle += n;
    uam_sched_run_due(uam_machine_sched(m));
}
static void vectors(uam_machine *m, uint32_t base, bool thumb)
{
    for (uint32_t v = 0; v < 0x20; v += 4)
        thumb ? (void)t16(m, base + v, T_SPIN) : (void)a32(m, base + v, A_SPIN);
}

/* A hart reset at CODE, the vectors at 0 and HIVEC spinning, in System mode with A, I and
 * F clear and N and C set. */
/* The hart's reset byte order: big-endian (BE8) or little (LE). */
enum { LE = false, BE = true };

static uam_machine *machine(bool be, bool jit)
{
    uam_machine *m = tm_new_order(&uam_isa_arm, be);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, RAM_SIZE) == UAM_OK, "map RAM");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "hivec", HIVEC, 0x10000) == UAM_OK, "map the high vectors");
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    tm_seal_at(m, CODE);
    vectors(m, 0, false);
    vectors(m, HIVEC, false);
    to_mode(m, ARM_MODE_SYS | cpsr_e(m));
    uam_machine_cpu(m, 0)->regfile[ARM_N_OFF] = uam_machine_cpu(m, 0)->regfile[ARM_C_OFF] = 1;
    return m;
}
#define SPSR0 (CPSR_N | CPSR_C | ARM_MODE_SYS)   /* the CPSR the tests start with */

/* The hart entered `mode` at vector `pc` with LR, SPSR and the CPSR given. */
static void expect_entry(uam_machine *m, unsigned md, uint32_t pc, uint32_t lr, uint32_t spsr,
                         uint32_t cpsr, const char *what)
{
    CHECK(uam_machine_cpu(m, 0)->pc == pc, "%s: at 0x%x (pc 0x%llx)", what, (unsigned)pc, (unsigned long long)uam_machine_cpu(m, 0)->pc);
    CHECK(mode(m) == md, "%s: mode 0x%x want 0x%x", what, mode(m), md);
    CHECK(r(m, ARM_LR) == lr, "%s: LR 0x%x want 0x%x", what, (unsigned)r(m, ARM_LR), (unsigned)lr);
    CHECK(sysr(m, ARM_SR_SPSR) == spsr, "%s: SPSR 0x%llx want 0x%x", what,
          (unsigned long long)sysr(m, ARM_SR_SPSR), (unsigned)spsr);
    CHECK(sysr(m, ARM_SR_CPSR) == (cpsr | md), "%s: CPSR 0x%llx want 0x%x", what,
          (unsigned long long)sysr(m, ARM_SR_CPSR), (unsigned)(cpsr | md));
    CHECK(ARM_PRIV_IT(uam_machine_cpu(m, 0)->priv) == 0, "%s: outside any IT block", what);
}

/* ---- reset and the CPU model ------------------------------------------------------ */

static void test_reset(void)
{
    for (unsigned k = 0; k < 2; k++) {
        const bool be = k == 1;
        uam_machine *m = tm_new_order(&uam_isa_arm, be);
        CHECK(m, "init");
        tm_seal_at(m, 0x8001);
        EQ64(uam_machine_cpu(m, 0)->pc, 0x8001, "an entry with bit 0 starts in Thumb state");
        EQ64(sysr(m, ARM_SR_CPSR), ARM_MODE_SVC | CPSR_A | CPSR_I | CPSR_F | (be ? CPSR_E : 0),
             "reset CPSR: SVC, A I F masked, E = CFGEND");
        EQ64(sysr(m, SCTLR), 0x00C50078u | (be ? SCTLR_EE : 0), "reset SCTLR");
        EQ64(sysr(m, VBAR), 0, "VBAR 0");
        EQ64(sysr(m, MIDR), uam_arm_ref.midr, "MIDR of uam_arm_ref");
        EQ64(sysr(m, MPIDR), uam_arm_ref.mpidr, "MPIDR of processor 0");
        EQ64(sysr(m, CNTFRQ), uam_arm_ref.cntfrq, "CNTFRQ");
        EQ64(sysr(m, ARM_SR_SPSR), 0, "SPSR_svc 0");
        EQ64(uam_machine_cpu(m, 0)->priv, ARM_PRIV_IT(0) | (be ? ARM_PRIV_BE : 0), "privileged, data order tag");
        tm_free(m);
    }

    /* a board's model: in effect after reset, the identity per processor */
    uam_arm_config cfg = uam_arm_ref;
    cfg.name = "board";
    cfg.midr = 0x410FC075u;
    cfg.mpidr = 0x80000F00u;
    cfg.cntfrq = 24000000u;
    uam_machine *m = tm_new(&uam_isa_arm);
    CHECK(m, "init");
    CHECK(uam_machine_add_harts(m, &uam_isa_arm, 1) == UAM_OK, "a second processor");
    CHECK(uam_arm_configure(uam_machine_hart(m, 0), NULL) == UAM_ERR_INVALID, "configure needs a model");
    CHECK(uam_arm_configure(NULL, &cfg) == UAM_ERR_INVALID, "and a hart");
    for (unsigned i = 0; i < 2; i++)
        CHECK(uam_arm_configure(uam_machine_hart(m, i), &cfg) == UAM_OK, "configure %u", i);
    tm_seal_at(m, 0);
    EQ64(sysr(m, MIDR), 0x410FC075u, "the board's MIDR");
    EQ64(sysr(m, CNTFRQ), 24000000u, "the board's CNTFRQ");
    uint64_t v = 0;
    uam_cpu *c1 = uam_machine_cpu(m, 1);
    CHECK(c1->isa->sysreg_read(c1, MPIDR, &v) == UAM_OK && v == 0x80000F01u, "MPIDR.Aff0 of processor 1");
    sysw(m, CNTFRQ, 1000);
    uam_machine_reset(m, 0);
    EQ64(sysr(m, CNTFRQ), 24000000u, "CNTFRQ back to the model's at reset");
    tm_free(m);

    m = tm_new(&uam_isa_z80);

    CHECK(m, "a Z80");
    CHECK(uam_arm_configure(uam_machine_hart(m, 0), &cfg) == UAM_ERR_INVALID, "an ARM model on a Z80");
    uam_brick *zh = uam_hart_brick(uam_machine_hart(m, 0));
    CHECK(uam_brick_nlines(zh) == 2 && strcmp(uam_line_name(uam_brick_line_at(zh, 0)), "cntp")
          && strcmp(uam_line_name(uam_brick_line_at(zh, 1)), "cntp"), "no timer outputs on a Z80");
    tm_free(m);
}

/* ---- modes and banked registers ---------------------------------------------------- */

static void test_banks(void)
{
    static const unsigned modes[] = { ARM_MODE_USR, ARM_MODE_FIQ, ARM_MODE_IRQ, ARM_MODE_SVC,
                                      ARM_MODE_ABT, ARM_MODE_UND, ARM_MODE_SYS };
    const unsigned nm = UAM_ARRAY_LEN(modes);
    /* User mode cannot leave by writing the CPSR */
    uam_machine *m = machine(LE, false);
    to_mode(m, ARM_MODE_USR);
    to_mode(m, ARM_MODE_SVC | CPSR_I);
    EQ64(sysr(m, ARM_SR_CPSR), ARM_MODE_USR, "User mode ignores writes to the CPSR's mode and masks");
    tm_free(m);

    /* r8-r14 and the SPSR set in each mode, User's through System and ARM_SR_USRREG */
    m = machine(LE, false);
    setr(m, 0, 0x1234);
    for (unsigned i = 1; i < nm; i++) {
        to_mode(m, modes[i] | CPSR_I | CPSR_F);
        for (unsigned n = 8; n < 15; n++)
            setr(m, n, i << 8 | n);
        sysw(m, SPSR_W, 0xF0000000u | i);
    }
    to_mode(m, ARM_MODE_FIQ | CPSR_I | CPSR_F);
    for (unsigned n = 8; n < 15; n++)
        EQ64(sysr(m, ARM_SR_USRREG | n), (6u << 8) | n, "User r8-r14 from FIQ mode (System's)");
    sysw(m, ARM_SR_USRREG | 14, 0xAAAA);
    EQ64(r(m, 14), 1u << 8 | 14, "FIQ lr kept");
    for (unsigned i = 1; i < nm; i++) {
        to_mode(m, modes[i] | CPSR_I | CPSR_F);
        char what[64];
        snprintf(what, sizeof(what), "mode 0x%x", modes[i]);
        const unsigned lo = modes[i] == ARM_MODE_FIQ ? 1 : 6;      /* r8-r12: FIQ's or the rest's */
        for (unsigned n = 8; n < 13; n++)
            EQ64(r(m, n), lo << 8 | n, what);
        EQ64(r(m, 13), i << 8 | 13, what);
        EQ64(r(m, 14), modes[i] == ARM_MODE_SYS ? 0xAAAA : (i << 8 | 14), what);
        EQ64(sysr(m, ARM_SR_SPSR), modes[i] == ARM_MODE_SYS ? 0 : 0xF0000000u | i, what);
        EQ64(r(m, 0), 0x1234, "r0 is not banked");
        EQ64(sysr(m, ARM_SR_BANKSP | ARM_MODE_ABT), 4u << 8 | 13, "the Abort SP from any mode");
    }
    sysw(m, ARM_SR_BANKSP | ARM_MODE_UND, 0x5000);
    to_mode(m, ARM_MODE_UND | CPSR_I);
    EQ64(r(m, 13), 0x5000, "the Undefined SP written from System mode");
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_read(uam_machine_cpu(m, 0), ARM_SR_BANKSP | 0x1A, &(uint64_t){0}) == UAM_ERR_ILLEGAL,
          "no bank for a reserved mode");
    to_mode(m, 0x1A | CPSR_I);
    EQ64(mode(m), ARM_MODE_UND, "a reserved mode is ignored");
    tm_free(m);
}

/* ---- exception entry ---------------------------------------------------------------- */

/* One instruction at CODE that raises an exception; r2 = base. Returns the machine. */
static uam_machine *raise1(bool jit, bool thumb, uint32_t insn, uint32_t base)
{
    uam_machine *m = machine(LE, jit);
    if (!thumb)
        a32(m, a32(m, CODE, insn), A_SPIN);
    else if (insn > 0xFFFF)
        t16(m, t32(m, CODE, insn), T_SPIN);
    else
        t16(m, t16(m, CODE, insn), T_SPIN);
    setr(m, 2, base);
    run(m, CODE | thumb, 8);
    return m;
}

static void test_exceptions(bool jit)
{
    uam_machine *m;
    for (unsigned t = 0; t < 2; t++) {
        const uint32_t T = t ? CPSR_T : 0, sp = SPSR0 | T;
        char what[80];
#define CASE(s) snprintf(what, sizeof(what), "%s %s", t ? "thumb" : "arm", s)
        CASE("udf");
        m = raise1(jit, t, t ? T_UDF : A_UDF, 0);
        expect_entry(m, ARM_MODE_UND, 0x04, CODE + (t ? 2 : 4), sp, CPSR_I, what);
        tm_free(m);
        if (t) {
            /* a 32-bit Thumb UDF: the link is still the instruction + 2 */
            m = raise1(jit, t, T_UDF_W, 0);
            expect_entry(m, ARM_MODE_UND, 0x04, CODE + 2, sp, CPSR_I, "thumb udf.w");
            tm_free(m);
        }
        CASE("svc");
        m = raise1(jit, t, t ? T_SVC : A_SVC, 0);
        expect_entry(m, ARM_MODE_SVC, 0x08, CODE + (t ? 2 : 4), sp, CPSR_I, what);
        tm_free(m);
        CASE("bkpt");
        m = raise1(jit, t, t ? T_BKPT : A_BKPT, 0);
        expect_entry(m, ARM_MODE_ABT, 0x0C, CODE + 4, sp, CPSR_A | CPSR_I, what);
        EQ64(sysr(m, IFSR), ARM_FS_DEBUG, "bkpt: IFSR debug event");
        tm_free(m);
        CASE("load from nothing");
        m = raise1(jit, t, t ? T_LDR : A_LDR, NOWHERE);
        expect_entry(m, ARM_MODE_ABT, 0x10, CODE + 8, sp, CPSR_A | CPSR_I, what);
        EQ64(sysr(m, DFSR), ARM_FS_EXT, "load: DFSR external abort, read");
        EQ64(sysr(m, DFAR), NOWHERE, "load: DFAR");
        tm_free(m);
        CASE("store to nothing");
        m = raise1(jit, t, t ? T_STR4 : A_STR4, NOWHERE);
        expect_entry(m, ARM_MODE_ABT, 0x10, CODE + 8, sp, CPSR_A | CPSR_I, what);
        EQ64(sysr(m, DFSR), ARM_FS_EXT | 1u << 11, "store: DFSR WnR");
        EQ64(sysr(m, DFAR), NOWHERE + 4, "store: DFAR");
        tm_free(m);
        /* a branch to nothing: the prefetch abort is the target's, in the target's state */
        CASE("fetch from nothing");
        m = raise1(jit, t, t ? T_BX_R2 : A_BX_R2, NOWHERE | t);
        expect_entry(m, ARM_MODE_ABT, 0x0C, NOWHERE + 4, sp, CPSR_A | CPSR_I, what);
        EQ64(sysr(m, IFSR), ARM_FS_EXT, "fetch: IFSR external abort");
        EQ64(sysr(m, IFAR), NOWHERE, "fetch: IFAR");
        tm_free(m);
#undef CASE
    }
    /* an unaligned LDREX: alignment fault, DFAR the address */
    m = raise1(jit, false, A_LDREX, DATA + 1);
    expect_entry(m, ARM_MODE_ABT, 0x10, CODE + 8, SPSR0, CPSR_A | CPSR_I, "ldrex misaligned");
    EQ64(sysr(m, DFSR), ARM_FS_ALIGN, "ldrex: DFSR alignment");
    EQ64(sysr(m, DFAR), DATA + 1, "ldrex: DFAR");
    tm_free(m);

    /* an SVC inside an IT block: SPSR.IT holds the state of the instruction after it */
    m = machine(LE, jit);
    t16(m, t16(m, t16(m, t16(m, CODE, T_ITT_EQ), T_SVC1), T_ADD1), T_SPIN);
    uam_machine_cpu(m, 0)->regfile[ARM_Z_OFF] = 1;
    run(m, CODE | 1, 8);
    expect_entry(m, ARM_MODE_SVC, 0x08, CODE + 4, SPSR0 | CPSR_Z | CPSR_T | 0x08u << 8, CPSR_I,
                 "svc in an IT block");
    tm_free(m);

    /* the vector base: VBAR (bits 4:0 ignored), SCTLR.V over it; SCTLR.TE: Thumb handlers;
     * SCTLR.EE: the handler's data byte order */
    m = machine(LE, jit);
    vectors(m, 0x4000, false);
    a32(m, CODE, A_SVC);
    sysw(m, VBAR, 0x401Fu);
    EQ64(sysr(m, VBAR), 0x4000, "VBAR bits 4:0 RES0");
    run(m, CODE, 4);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x4008, "svc through VBAR");
    to_mode(m, ARM_MODE_SYS);
    sysw(m, SCTLR, sysr(m, SCTLR) | SCTLR_V | SCTLR_EE);
    run(m, CODE, 4);
    EQ64(uam_machine_cpu(m, 0)->pc, HIVEC + 8, "SCTLR.V: the high vectors, VBAR ignored");
    EQ64(sysr(m, ARM_SR_CPSR), ARM_MODE_SVC | CPSR_I | CPSR_E, "SCTLR.EE: entered big-endian");
    EQ64(uam_machine_cpu(m, 0)->priv & ARM_PRIV_BE, ARM_PRIV_BE, "and translated as such");
    to_mode(m, ARM_MODE_SYS);
    sysw(m, SCTLR, (sysr(m, SCTLR) & ~(SCTLR_V | SCTLR_EE)) | SCTLR_TE);
    vectors(m, 0x4000, true);
    run(m, CODE, 4);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x4008 | 1, "SCTLR.TE: the handler runs in Thumb state");
    EQ64(sysr(m, ARM_SR_SPSR), SPSR0, "from ARM state");
    tm_free(m);

    /* CP15 from User mode: the thread registers it may use, Undefined for the rest */
    m = machine(LE, jit);
    uint32_t a = a32(m, CODE, MRC(0, 0, 13, 0, 2));            /* TPIDRURW */
    a = a32(m, a, MCR(0, 3, 13, 0, 2));
    a32(m, a32(m, a, MRC(0, 0, 1, 0, 0)), A_SPIN);            /* SCTLR */
    sysw(m, TPIDRURW, 0x7777);
    setr(m, 3, 0x8888);
    to_mode(m, ARM_MODE_USR);
    run(m, CODE, 8);
    expect_entry(m, ARM_MODE_UND, 0x04, a + 4, CPSR_N | CPSR_C | ARM_MODE_USR, CPSR_I, "user mrc SCTLR");
    EQ64(r(m, 0), 0x7777, "user mrc TPIDRURW");
    EQ64(sysr(m, TPIDRURW), 0x8888, "user mcr TPIDRURW");
    tm_free(m);
    m = machine(LE, jit);
    a32(m, a32(m, CODE, MCR(0, 0, 13, 0, 3)), A_SPIN);       /* TPIDRURO is read-only there */
    to_mode(m, ARM_MODE_USR);
    run(m, CODE, 8);
    expect_entry(m, ARM_MODE_UND, 0x04, CODE + 4, CPSR_N | CPSR_C | ARM_MODE_USR, CPSR_I, "user mcr TPIDRURO");
    tm_free(m);
}

/* ---- interrupts --------------------------------------------------------------------- */

static void test_irq_lines(void)
{
    for (unsigned t = 0; t < 2; t++) {
        uam_machine *m = machine(LE, false);
        const uint32_t T = t ? CPSR_T : 0, at = 0x3000 | t;
        to_mode(m, ARM_MODE_SYS | CPSR_I | CPSR_F);
        uam_machine_cpu(m, 0)->pc = at;
        CHECK(!take(m) && !wake(m), "nothing raised");
        line(m, UAM_ARM_IRQ, 1);
        CHECK(!take(m), "IRQ held by CPSR.I");
        CHECK(wake(m), "but it wakes a WFI");
        EQ64(sysr(m, ISR), 0x80, "ISR.I");
        to_mode(m, ARM_MODE_SYS | CPSR_F);
        CHECK(take(m), "IRQ taken with CPSR.I clear");
        expect_entry(m, ARM_MODE_IRQ, 0x18, 0x3004, SPSR0 | T | CPSR_F, CPSR_A | CPSR_I | CPSR_F, "irq");
        EQ64(uam_machine_cpu(m, 0)->isa->irq_lines(uam_machine_cpu(m, 0)), 1u << UAM_ARM_IRQ, "the IRQ line reported");
        CHECK(!take(m), "not again inside the handler");
        /* FIQ: above IRQ, taken from the IRQ handler */
        line(m, UAM_ARM_FIQ, 1);
        EQ64(sysr(m, ISR), 0xC0, "ISR.I and ISR.F");
        CHECK(!take(m), "FIQ held by CPSR.F");
        to_mode(m, ARM_MODE_IRQ | CPSR_A | CPSR_I);
        setr(m, 8, 0x0808);
        CHECK(take(m), "FIQ preempts the IRQ handler");
        expect_entry(m, ARM_MODE_FIQ, 0x1C, 0x1C, ARM_MODE_IRQ | CPSR_A | CPSR_I | CPSR_N | CPSR_C,
                     CPSR_A | CPSR_I | CPSR_F, "fiq");
        EQ64(uam_machine_cpu(m, 0)->isa->irq_lines(uam_machine_cpu(m, 0)), 1u << UAM_ARM_FIQ, "the FIQ line reported");
        CHECK(r(m, 8) != 0x0808, "FIQ mode has its own r8");
        /* both lines, both unmasked: FIQ first */
        to_mode(m, ARM_MODE_SYS);
        uam_machine_cpu(m, 0)->pc = at;
        CHECK(take(m) && mode(m) == ARM_MODE_FIQ, "FIQ before IRQ");
        to_mode(m, ARM_MODE_SYS | CPSR_F);
        uam_machine_cpu(m, 0)->pc = at;
        CHECK(take(m) && mode(m) == ARM_MODE_IRQ, "IRQ with FIQ masked");
        line(m, UAM_ARM_IRQ, 0);
        line(m, UAM_ARM_FIQ, 0);
        to_mode(m, ARM_MODE_SYS);
        CHECK(!take(m) && !wake(m), "lines lowered");
        EQ64(sysr(m, ISR), 0, "ISR clear");
        tm_free(m);
    }
}

/* An interrupt taken between blocks, its handler setting SPSR.I and returning. */
static void test_irq_return(bool jit)
{
    uam_machine *m = machine(LE, jit);
    a32(m, a32(m, 0x4018, A_SPSR_C), A_ERET);
    a32(m, CODE, A_SPIN);
    sysw(m, VBAR, 0x4000);
    setr(m, 13, 0x1313);
    setr(m, 14, 0x1414);
    line(m, UAM_ARM_IRQ, 1);
    run(m, CODE, 20);
    uam_exec_stats st;
    uam_machine_get_stats(m, &st);
    EQ64(st.interrupts, 1, "one interrupt");
    EQ64(uam_machine_cpu(m, 0)->pc, CODE, "returned to the loop");
    EQ64(sysr(m, ARM_SR_CPSR), ARM_MODE_SYS | CPSR_I, "CPSR from the edited SPSR");
    CHECK(uam_machine_cpu(m, 0)->regfile[ARM_N_OFF] == 1 && uam_machine_cpu(m, 0)->regfile[ARM_C_OFF] == 1, "flags from SPSR (msr spsr_c leaves them)");
    EQ64(r(m, 13), 0x1313, "System sp back");
    EQ64(r(m, 14), 0x1414, "System lr back");
    to_mode(m, ARM_MODE_IRQ | CPSR_I);
    EQ64(r(m, 14), CODE + 4, "the IRQ lr");
    tm_free(m);
}

/* RFE loads the pc and the CPSR from memory in every privileged mode, System mode
 * included (it has no SPSR, but RFE does not read one). */
static void test_rfe(bool jit)
{
    static const struct { unsigned from; const char *name; } from[] = {
        { ARM_MODE_SYS, "System" }, { ARM_MODE_SVC, "Supervisor" },
    };
    for (unsigned k = 0; k < 2; k++) {
        char what[96];
        uam_machine *m = machine(LE, jit);
        to_mode(m, from[k].from);
        a32(m, CODE, 0xF8920A00u);                       /* rfeia r2 */
        a32(m, 0x2000, A_SPIN);
        data32(m, DATA, 0x2000);
        data32(m, DATA + 4, CPSR_Z | CPSR_I | ARM_MODE_UND);
        setr(m, 2, DATA);
        run(m, CODE, 4);
        snprintf(what, sizeof(what), "%s: rfe from %s mode: pc", jit ? "jit" : "interp", from[k].name);
        EQ64(uam_machine_cpu(m, 0)->pc, 0x2000, what);
        snprintf(what, sizeof(what), "%s: rfe from %s mode: CPSR", jit ? "jit" : "interp", from[k].name);
        EQ64(sysr(m, ARM_SR_CPSR), CPSR_I | ARM_MODE_UND, what);
        snprintf(what, sizeof(what), "%s: rfe from %s mode: flags", jit ? "jit" : "interp", from[k].name);
        const uint8_t *rf = uam_machine_cpu(m, 0)->regfile;
        EQ64((unsigned)rf[ARM_N_OFF] << 3 | rf[ARM_Z_OFF] << 2 | rf[ARM_C_OFF] << 1 | rf[ARM_V_OFF], 4, what);
        tm_free(m);
    }
}

/* WFI waits; an IRQ line wakes it with CPSR.I set (no interrupt) or enters the handler. */
static void test_wfi(bool jit)
{
    for (unsigned t = 0; t < 2; t++) {
        uam_machine *m = machine(LE, jit);
        const uint32_t w = t ? t16(m, CODE, T_WFI) : a32(m, CODE, A_WFI);
        t ? (void)t16(m, w, T_SPIN) : (void)a32(m, w, A_SPIN);
        to_mode(m, ARM_MODE_SYS | CPSR_I);
        run(m, CODE | t, 10);
        CHECK(uam_machine_cpu(m, 0)->waiting, "WFI waits");
        EQ64(uam_machine_cpu(m, 0)->pc, w | t, "after the WFI");
        line(m, UAM_ARM_IRQ, 1);
        uam_machine_run(m, 10);
        CHECK(!uam_machine_cpu(m, 0)->waiting, "a masked IRQ wakes it");
        EQ64(uam_machine_cpu(m, 0)->pc, w | t, "and it goes on (no interrupt)");
        EQ64(mode(m), ARM_MODE_SYS, "still System");
        line(m, UAM_ARM_IRQ, 0);
        to_mode(m, ARM_MODE_SYS);
        run(m, CODE | t, 10);
        CHECK(uam_machine_cpu(m, 0)->waiting, "waits again");
        line(m, UAM_ARM_IRQ, 1);
        uam_machine_run(m, 10);
        expect_entry(m, ARM_MODE_IRQ, 0x18, w + 4, SPSR0 | (t ? CPSR_T : 0), CPSR_A | CPSR_I,
                     t ? "thumb wfi irq" : "arm wfi irq");
        tm_free(m);
    }
    /* a WFI whose condition fails does not wait */
    uam_machine *m = machine(LE, jit);
    a32(m, a32(m, CODE, A_WFINE), A_SPIN);
    uam_machine_cpu(m, 0)->regfile[ARM_Z_OFF] = 1;
    run(m, CODE, 10);
    CHECK(!uam_machine_cpu(m, 0)->waiting && uam_machine_cpu(m, 0)->pc == CODE + 4, "WFINE with Z set");
    tm_free(m);
}

/* ---- pc hooks inside an IT block ----------------------------------------------------- */

/* A hook on an instruction an IT instruction governs ends the block before it, the IT
 * state carried in cpu->priv: the hook fires there, sees the state of the instructions
 * before it, and the run goes on as if nothing had stopped it. */

#define T_ITTEE_EQ 0xBF07u       /* ittee eq */
#define T_ITTTT_EQ 0xBF01u       /* itttt eq */
#define T_ADD(n)   (0x3001u | (n) << 8)   /* add(s) rn, #1 */
static uint32_t t_b(uint32_t at, uint32_t to) { return 0xE000u | (((to - at - 4) >> 1) & 0x7FFu); }
/* The CPSR bits of the IT state of the k-th instruction (from 1) an IT instruction with
 * firstcond:mask `it` governs: IT[1:0] at 26:25, IT[7:2] at 15:10. */
static uint32_t it_bits(uint8_t it, unsigned k)
{
    for (unsigned i = 1; i < k; i++)
        it = (it & 7) ? (uint8_t)((it & 0xE0) | ((it << 1) & 0x1F)) : 0;
    return ((uint32_t)(it & 3) << 25) | ((uint32_t)(it >> 2) << 10);
}

/* What a run leaves: the registers, CPSR (with the IT bits), mode, pc and icount. */
typedef struct arm_end {
    uint32_t r[16], cpsr, spsr;
    uint64_t pc, icount;
    bool     waiting;
} arm_end;

static arm_end end_of(uam_machine *m)
{
    arm_end e = { .pc = uam_machine_cpu(m, 0)->pc, .icount = uam_machine_cpu(m, 0)->icount, .waiting = uam_machine_cpu(m, 0)->waiting };
    for (unsigned i = 0; i < 16; i++) {
        uint64_t v = 0;
        uam_machine_cpu(m, 0)->isa->gdb->read_reg(uam_machine_cpu(m, 0), i, &v);
        e.r[i] = (uint32_t)v;
    }
    uint64_t c = 0;
    uam_machine_cpu(m, 0)->isa->gdb->read_reg(uam_machine_cpu(m, 0), 16, &c);
    e.cpsr = (uint32_t)c;
    e.spsr = mode(m) == ARM_MODE_SYS ? 0 : (uint32_t)sysr(m, ARM_SR_SPSR);
    return e;
}

static void same_end(const arm_end *a, const arm_end *b, const char *what)
{
    for (unsigned i = 0; i < 16; i++)
        CHECK(a->r[i] == b->r[i], "%s: r%u 0x%x, unhooked 0x%x", what, i, (unsigned)a->r[i],
              (unsigned)b->r[i]);
    CHECK(a->cpsr == b->cpsr, "%s: cpsr 0x%x, unhooked 0x%x", what, (unsigned)a->cpsr,
          (unsigned)b->cpsr);
    CHECK(a->spsr == b->spsr, "%s: spsr 0x%x, unhooked 0x%x", what, (unsigned)a->spsr,
          (unsigned)b->spsr);
    CHECK(a->pc == b->pc, "%s: pc 0x%llx, unhooked 0x%llx", what, (unsigned long long)a->pc,
          (unsigned long long)b->pc);
    CHECK(a->icount == b->icount, "%s: icount %llu, unhooked %llu", what,
          (unsigned long long)a->icount, (unsigned long long)b->icount);
    CHECK(a->waiting == b->waiting, "%s: waiting %d, unhooked %d", what, a->waiting, b->waiting);
}

/* A hook that records what it saw, and may move the pc or stop. */
typedef struct it_hook {
    unsigned hits;
    arm_end  seen;
    uint32_t move_to;    /* non-zero: set the pc there */
    bool     stop;
    unsigned raise;      /* non-zero: raise the IRQ line (1) or lower it (2) */
} it_hook;

static uam_machine *hook_m;

static uam_hook_action it_hook_fn(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)pc;
    it_hook *h = ctx;
    if (!h->hits++)
        h->seen = end_of(hook_m);
    if (h->raise)
        uam_cpu_irq_sink(uam_cpu_hart(cpu), UAM_ARM_IRQ, h->raise == 1);
    if (h->move_to)
        cpu->pc = h->move_to;
    return h->stop ? UAM_HOOK_STOP : UAM_HOOK_CONTINUE;
}

/* backend: 0 the interpreter, 1 the JIT, 2 the JIT without chaining */
static uam_machine *it_machine(unsigned backend, bool z)
{
    uam_machine *m = machine(LE, backend != 0);
    if (backend == 2)
        uam_machine_set_chain(m, false);
    uam_machine_cpu(m, 0)->regfile[ARM_Z_OFF] = z;
    hook_m = m;
    return m;
}

/* The program at CODE: ittee eq; add r1..r4; add r5; b . (one Thumb instruction each). */
static void it_program(uam_machine *m)
{
    uint32_t a = t16(m, CODE, T_ITTEE_EQ);
    for (unsigned k = 1; k <= 4; k++)
        a = t16(m, a, T_ADD(k));
    t16(m, t16(m, a, T_ADD(5)), T_SPIN);
}

static void test_it_hooks(unsigned backend)
{
    static const char *const be[] = { "interp", "jit", "jit no-chain" };
    char what[120];
    for (int z = 0; z < 2; z++) {
        /* the reference: no hook */
        uam_machine *m = it_machine(backend, z);
        it_program(m);
        run(m, CODE | 1, 40);
        arm_end ref = end_of(m);
        EQ64(ref.r[1] + ref.r[2], z ? 2 : 0, "the then-instructions ran as Z says");
        EQ64(ref.r[3] + ref.r[4], z ? 0 : 2, "the else-instructions ran as Z says");
        tm_free(m);

        /* a hook on each governed instruction, alone and together with the IT instruction */
        for (unsigned k = 1; k <= 4; k++) {
            for (int with_it = 0; with_it < 2; with_it++) {
                snprintf(what, sizeof(what), "%s Z=%d hook on governed %u%s", be[backend], z, k,
                         with_it ? " and on the IT" : "");
                m = it_machine(backend, z);
                it_program(m);
                it_hook h = { 0 }, hi = { 0 };
                uint32_t at = CODE + 2 * k;
                CHECK(uam_machine_add_pc_hook(m, at | 1, it_hook_fn, &h) == UAM_OK, "%s: add", what);
                if (with_it)
                    CHECK(uam_machine_add_pc_hook(m, CODE | 1, it_hook_fn, &hi) == UAM_OK, "%s: add", what);
                run(m, CODE | 1, 40);
                EQ64(h.hits, 1, what);
                if (with_it)
                    EQ64(hi.hits, 1, "the IT instruction's hook too");
                EQ64(h.seen.pc, at | 1, "the hook's pc");
                /* the instructions before it have run, none after */
                for (unsigned i = 1; i <= 4; i++)
                    CHECK(h.seen.r[i] == (i < k ? ref.r[i] : 0), "%s: r%u 0x%x at the hook", what, i,
                          (unsigned)h.seen.r[i]);
                /* the IT bits at the hook are the governed instruction's */
                EQ64(h.seen.cpsr & CPSR_IT_MASK, it_bits(0x07, k), "the IT bits at the hook");
                arm_end e = end_of(m);
                same_end(&e, &ref, what);
                EQ64(ARM_PRIV_IT(uam_machine_cpu(m, 0)->priv), 0, "the IT state is gone after the block");
                tm_free(m);
            }
        }
    }

    /* the last governed instruction a branch: taken (Z set) or not, the IT block ends */
    for (int z = 0; z < 2; z++) {
        snprintf(what, sizeof(what), "%s Z=%d hook on a governed branch", be[backend], z);
        arm_end ref = { 0 };
        for (int hooked = 0; hooked < 2; hooked++) {
            uam_machine *m = it_machine(backend, z);
            uint32_t a = t16(m, CODE, T_ITTTT_EQ);
            a = t16(m, t16(m, t16(m, a, T_ADD(1)), T_ADD(2)), T_ADD(3));
            uint32_t br = a;
            a = t16(m, a, t_b(br, CODE + 0x40));
            t16(m, t16(m, a, T_ADD(4)), T_SPIN);           /* not taken: here */
            t16(m, t16(m, CODE + 0x40, T_ADD(5)), T_SPIN);  /* taken: here */
            it_hook h = { 0 };
            if (hooked)
                CHECK(uam_machine_add_pc_hook(m, br | 1, it_hook_fn, &h) == UAM_OK, "add");
            run(m, CODE | 1, 40);
            arm_end e = end_of(m);
            if (!hooked) {
                ref = e;
                EQ64(e.r[5], z, "taken with Z set");
                EQ64(e.r[4], !z, "not taken with Z clear");
            } else {
                EQ64(h.hits, 1, what);
                same_end(&e, &ref, what);
            }
            tm_free(m);
        }
    }

    /* a fault in the instruction after the hook: SPSR.IT, LR and the handler as unhooked */
    {
        arm_end ref = { 0 };
        for (int hooked = 0; hooked < 2; hooked++) {
            snprintf(what, sizeof(what), "%s abort in a split IT block%s", be[backend],
                     hooked ? " (hooked)" : "");
            uam_machine *m = it_machine(backend, true);
            uint32_t a = t16(m, CODE, T_ITTEE_EQ);
            t16(m, t16(m, t16(m, t16(m, t16(m, a, T_ADD(1)), T_LDR), T_ADD(3)), T_ADD(4)), T_SPIN);
            setr(m, 2, NOWHERE);
            it_hook h = { 0 };
            if (hooked)
                CHECK(uam_machine_add_pc_hook(m, (CODE + 4) | 1, it_hook_fn, &h) == UAM_OK, "add");
            run(m, CODE | 1, 6);
            arm_end e = end_of(m);
            if (!hooked) {
                ref = e;
                EQ64(mode(m), ARM_MODE_ABT, "the load aborts");
                EQ64(e.spsr & CPSR_IT_MASK, it_bits(0x07, 2), "SPSR.IT: the load's own state");
            } else {
                EQ64(h.hits, 1, what);
                same_end(&e, &ref, what);
            }
            tm_free(m);
        }
    }

    /* an interrupt raised at the hook: taken after the hooked instruction, with the IT
     * state of the next one in SPSR; the return finishes the IT block as it says */
    for (int z = 0; z < 2; z++) {
        snprintf(what, sizeof(what), "%s Z=%d irq at a hook in an IT block", be[backend], z);
        uam_machine *m = it_machine(backend, z);
        it_program(m);
        a32(m, 0x4018, A_ERET);
        sysw(m, VBAR, 0x4000);
        it_hook h = { .raise = 1 }, low = { .raise = 2 };
        CHECK(uam_machine_add_pc_hook(m, (CODE + 4) | 1, it_hook_fn, &h) == UAM_OK, "add");
        CHECK(uam_machine_add_pc_hook(m, 0x4018, it_hook_fn, &low) == UAM_OK, "add");
        run(m, CODE | 1, 40);
        EQ64(low.hits, 1, "the handler ran once");
        EQ64(low.seen.r[14], (CODE + 6) + 4, "LR: the instruction after the hooked one, + 4");
        EQ64(low.seen.spsr & CPSR_IT_MASK, it_bits(0x07, 3), "SPSR.IT: the third instruction's");
        arm_end e = end_of(m);
        EQ64(e.r[1] + e.r[2], z ? 2 : 0, "then-instructions after the return");
        EQ64(e.r[3] + e.r[4], z ? 0 : 2, "else-instructions after the return");
        EQ64(e.r[5], 1, "and the instruction after the IT block");
        EQ64(e.pc, (CODE + 12) | 1, "at the spin");
        EQ64(mode(m), ARM_MODE_SYS, "back in System mode");
        tm_free(m);
    }

    /* a hook that moves the pc out of the IT block: the IT state goes, the instruction it
     * moves to is not conditional */
    {
        snprintf(what, sizeof(what), "%s a hook moves the pc out of an IT block", be[backend]);
        uam_machine *m = it_machine(backend, true);
        it_program(m);
        t16(m, t16(m, CODE + 0x40, T_ADD(6)), T_SPIN);
        it_hook h = { .move_to = (CODE + 0x40) | 1 };   /* from the first else-instruction */
        CHECK(uam_machine_add_pc_hook(m, (CODE + 6) | 1, it_hook_fn, &h) == UAM_OK, "add");
        run(m, CODE | 1, 40);
        EQ64(h.hits, 1, what);
        EQ64(r(m, 6), 1, "the instruction moved to ran unconditionally");
        EQ64(ARM_PRIV_IT(uam_machine_cpu(m, 0)->priv), 0, "no IT state");
        tm_free(m);
    }

    /* stopped at the hook: a debugger writes the same pc (the IT state stays) or another
     * (it goes); a snapshot taken there resumes in a machine without the hook */
    {
        snprintf(what, sizeof(what), "%s stopped at a hook in an IT block", be[backend]);
        uam_machine *m = it_machine(backend, false), *m2;
        it_program(m);
        run(m, CODE | 1, 40);
        arm_end ref = end_of(m);
        tm_free(m);

        m = it_machine(backend, false);
        it_program(m);
        it_hook h = { .stop = true };
        CHECK(uam_machine_add_pc_hook(m, (CODE + 6) | 1, it_hook_fn, &h) == UAM_OK, "add");
        uam_machine_cpu(m, 0)->pc = CODE | 1;
        EQ64(uam_machine_run(m, 40), UAM_STOP_HOOK, "stops at the hook");
        uint8_t it = (uint8_t)ARM_PRIV_IT(uam_machine_cpu(m, 0)->priv);
        CHECK(it != 0, "%s: IT state carried to the hook", what);
        CHECK(uam_machine_cpu(m, 0)->isa->gdb->write_reg(uam_machine_cpu(m, 0), 15, CODE + 6), "gdb pc write");
        EQ64(ARM_PRIV_IT(uam_machine_cpu(m, 0)->priv), it, "the same pc keeps the IT state");
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "snapshot at the hook");
        m2 = it_machine(backend, false);
        it_program(m2);
        CHECK(s && uam_snapshot_restore(m2, s) == UAM_OK, "restore without the hook");
        uam_machine_run(m2, 40 - uam_machine_cpu(m2, 0)->icount);
        arm_end e = end_of(m2);
        same_end(&e, &ref, "resumed from a snapshot at the hook");
        tm_free(m2);
        CHECK(uam_machine_cpu(m, 0)->isa->gdb->write_reg(uam_machine_cpu(m, 0), 15, CODE + 0x40), "gdb pc write elsewhere");
        EQ64(ARM_PRIV_IT(uam_machine_cpu(m, 0)->priv), 0, "another pc ends the IT block");
        uam_snapshot_free(s);
        tm_free(m);
    }

    /* WFI inside an IT block: the instructions after it keep their conditions, hooked
     * or not (WFI used to leave the IT state behind) */
    for (int hooked = 0; hooked < 2; hooked++) {
        snprintf(what, sizeof(what), "%s wfi inside an IT block%s", be[backend], hooked ? " (hooked)" : "");
        uam_machine *m = it_machine(backend, true);
        uint32_t a = t16(m, CODE, T_ITTEE_EQ);
        t16(m, t16(m, t16(m, t16(m, t16(m, t16(m, a, T_ADD(1)), T_WFI), T_ADD(3)), T_ADD(4)), T_ADD(5)), T_SPIN);
        to_mode(m, ARM_MODE_SYS | CPSR_I);
        it_hook h = { 0 };
        if (hooked)
            CHECK(uam_machine_add_pc_hook(m, (CODE + 6) | 1, it_hook_fn, &h) == UAM_OK, "add");
        run(m, CODE | 1, 40);
        CHECK(uam_machine_cpu(m, 0)->waiting, "%s: waits", what);
        line(m, UAM_ARM_IRQ, 1);          /* masked: it only wakes the WFI */
        uam_machine_run(m, 40);
        EQ64(r(m, 1), 1, "the then-instruction before the WFI");
        EQ64(r(m, 3) + r(m, 4), 0, "the else-instructions after it are skipped");
        EQ64(r(m, 5), 1, "the instruction after the IT block");
        if (hooked)
            EQ64(h.hits, 1, what);
        tm_free(m);
    }
}

/* ---- the generic timer -------------------------------------------------------------- */

static int sink_calls, sink_level[2];
static void sink(void *ctx, unsigned timer, int level)
{
    (void)ctx;
    sink_calls++;
    sink_level[timer & 1] = level;
}

/* The hart's timer outputs "cntp" and "cntv", connected to `sink` (the machine is sealed:
 * the test joins the signals itself). */
static bool timer_sink(uam_machine *m)
{
    uam_brick *h = uam_hart_brick(uam_machine_hart(m, 0));
    uam_line *p = uam_line_of(h, "cntp"), *v = uam_line_of(h, "cntv");
    if (!p || !v || !uam_line_is_out(p) || !uam_line_is_out(v))
        return false;
    uam_signal_connect(p->signal, sink, NULL, UAM_ARM_TIMER_PHYS);
    uam_signal_connect(v->signal, sink, NULL, UAM_ARM_TIMER_VIRT);
    return true;
}

static void test_timer(void)
{
    uam_machine *m = machine(LE, false);
    CHECK(timer_sink(m), "the timer outputs cntp and cntv");
    sink_calls = 0;
    const uint64_t now = sysr(m, CNTPCT);
    sysw(m, CNTP_CVAL, now + 100);
    sysw(m, CNTP_CTL, 1);
    tick(m, 99);
    CHECK(sink_calls == 0 && (sysr(m, CNTP_CTL) & 4) == 0, "not before the compare value");
    tick(m, 1);
    CHECK(sink_calls == 1 && sink_level[UAM_ARM_TIMER_PHYS] == 1, "the physical timer's output at CVAL");
    EQ64(sysr(m, CNTP_CTL), 5, "ENABLE, ISTATUS");
    sysw(m, CNTP_CTL, 3);
    CHECK(sink_calls == 2 && sink_level[UAM_ARM_TIMER_PHYS] == 0, "IMASK lowers the output");
    EQ64(sysr(m, CNTP_CTL), 7, "ISTATUS still set");
    sysw(m, CNTP_CTL, 0);
    EQ64(sysr(m, CNTP_CTL), 0, "disabled: no ISTATUS");
    /* the virtual timer counts CNTPCT - CNTVOFF */
    tick(m, 5000);
    sysw(m, CNTVOFF, 1000);
    EQ64(sysr(m, CNTVCT), sysr(m, CNTPCT) - 1000, "CNTVCT");
    sysw(m, CNTV_TVAL, 20);
    EQ64(sysr(m, CNTV_CVAL), sysr(m, CNTVCT) + 20, "TVAL sets CVAL");
    sysw(m, CNTV_CTL, 1);
    tick(m, 19);
    CHECK(sink_level[UAM_ARM_TIMER_VIRT] == 0, "virtual: not yet");
    tick(m, 1);
    CHECK(sink_level[UAM_ARM_TIMER_VIRT] == 1, "virtual: fires");
    EQ64(sysr(m, CNTV_TVAL), 0, "TVAL 0 at the deadline");
    tick(m, 3);
    EQ64(sysr(m, CNTV_TVAL), 0xFFFFFFFDu, "TVAL counts down past it");
    sysw(m, CNTVOFF, 0);
    CHECK(sink_level[UAM_ARM_TIMER_VIRT] == 1, "a smaller offset keeps it firing");
    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "snapshot with cntv high");
    uam_machine_reset(m, CODE);
    CHECK(sink_level[UAM_ARM_TIMER_VIRT] == 0, "a reset lowers the output");
    uam_line *cntv = uam_line_of(uam_hart_brick(uam_machine_hart(m, 0)), "cntv");
    sink_calls = 0;
    CHECK(uam_snapshot_restore(m, snap) == UAM_OK && sink_calls == 0 && uam_line_level(cntv) == 1,
          "restored: cntv is high again, nothing called (the receiver restores its own input)");
    sysw(m, CNTV_CTL, 0);
    CHECK(sink_calls == 1 && sink_level[UAM_ARM_TIMER_VIRT] == 0, "and falls when disabled");
    uam_snapshot_free(snap);
    uam_machine_reset(m, CODE);
    /* User mode reaches the counters only as CNTKCTL allows */
    uint64_t v;
    to_mode(m, ARM_MODE_USR);
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_read(uam_machine_cpu(m, 0), CNTPCT, &v) == UAM_ERR_ILLEGAL, "CNTPCT: not from User mode");
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_read(uam_machine_cpu(m, 0), CNTP_CTL, &v) == UAM_ERR_ILLEGAL, "CNTP_CTL: not from User mode");
    uam_machine_reset(m, CODE);
    sysw(m, CNTKCTL, 1u | 1u << 9);
    to_mode(m, ARM_MODE_USR);
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_read(uam_machine_cpu(m, 0), CNTPCT, &v) == UAM_OK, "CNTKCTL.PL0PCTEN");
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_read(uam_machine_cpu(m, 0), CNTVCT, &v) == UAM_ERR_ILLEGAL, "but not CNTVCT");
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_write(uam_machine_cpu(m, 0), CNTP_CTL, 0) == UAM_OK, "CNTKCTL.PL0PTEN");
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_write(uam_machine_cpu(m, 0), CNTV_CTL, 0) == UAM_ERR_ILLEGAL, "but not the virtual timer");
    tm_free(m);
}

/* ---- translation -------------------------------------------------------------------- */

#define L1A 0x10000u   /* TTBR0's table (TTBCR.N = 1: 8 KiB) */
#define L1B 0x14000u   /* TTBR1's */
#define L2  0x18000u

static bool xl(uam_machine *m, uint32_t va, uam_xlate_kind k, uint64_t *pa, uint32_t *fault)
{
    uam_xlate x = { 0 };
    bool ok = uam_machine_cpu(m, 0)->isa->translate(uam_machine_cpu(m, 0), va, k, &x) == UAM_OK;
    *pa = x.paddr;
    *fault = x.fault;
    return ok;
}

static void test_mmu(bool be, bool jit)
{
    uam_machine *m = machine(be, jit);
    uint64_t pa;
    uint32_t f;
    CHECK(xl(m, 0x12345678u, UAM_XLATE_LOAD, &pa, &f) && pa == 0x12345678u, "MMU off: flat");
    /* tables in the hart's byte order (SCTLR.EE) */
    data32(m, L1A + 0 * 4, 0x00000000u | 3u << 10 | 2u);                 /* identity section */
    data32(m, L1A + 1 * 4, 0x05000000u | 1u << 18 | 3u << 10 | 2u);      /* supersection */
    data32(m, L1A + 2 * 4, L2 | 2u << 5 | 1u);                           /* page table, domain 2 */
    data32(m, L1A + 3 * 4, NOWHERE | 1u);                                /* a table in nothing */
    data32(m, L2 + 0x0A * 4, 0x06010000u | 3u << 4 | 1u);                /* large page */
    data32(m, L2 + 0x0B * 4, 0x07000000u | 3u << 4 | 2u | 1u);           /* small page, XN */
    data32(m, L1B + 0x800 * 4, 0x08000000u | 1u << 10 | 3u << 5 | 2u);   /* priv only, domain 3 */
    sysw(m, TTBR0, L1A);
    sysw(m, TTBR1, L1B);
    sysw(m, TTBCR, 1);
    sysw(m, DACR, 1u | 1u << 4 | 1u << 6);                               /* 0, 2, 3 clients */
    sysw(m, SCTLR, sysr(m, SCTLR) | SCTLR_M);
    CHECK(xl(m, 0x00101234u, UAM_XLATE_LOAD, &pa, &f) && pa == 0x05101234u, "supersection 0x%llx",
          (unsigned long long)pa);
    CHECK(xl(m, 0x0020ABCDu, UAM_XLATE_STORE, &pa, &f) && pa == 0x0601ABCDu, "large page 0x%llx",
          (unsigned long long)pa);
    CHECK(xl(m, 0x0020B010u, UAM_XLATE_LOAD, &pa, &f) && pa == 0x07000010u, "small page");
    CHECK(!xl(m, 0x0020B010u, UAM_XLATE_FETCH, &pa, &f) && f == ARM_XF(ARM_FS_PERM_PAGE, 2), "XN page fetch 0x%x", f);
    CHECK(!xl(m, 0x0020C000u, UAM_XLATE_LOAD, &pa, &f) && f == ARM_XF(ARM_FS_XLATE_PAGE, 2), "no page");
    CHECK(!xl(m, 0x00300000u, UAM_XLATE_LOAD, &pa, &f) && f == ARM_XF(0x0E, 0), "L2 walk in nothing 0x%x", f);
    CHECK(xl(m, 0x80000ABCu, UAM_XLATE_LOAD, &pa, &f) && pa == 0x08000ABCu, "TTBR1 above the split");
    sysw(m, ATS1CUR, 0x80000ABCu);
    EQ64(sysr(m, PAR), 1u | ARM_FS_PERM_SEC << 1, "ATS1CUR: User has no access, PAR fault");
    sysw(m, DACR, 1u | 1u << 4 | 3u << 6);
    sysw(m, ATS1CUR, 0x80000ABCu);
    EQ64(sysr(m, PAR), 0x08000000u, "a manager domain is not checked");
    sysw(m, TTBCR, 1u | 1u << 5);
    CHECK(!xl(m, 0x80000ABCu, UAM_XLATE_LOAD, &pa, &f) && f == ARM_XF(ARM_FS_XLATE_SEC, 0), "TTBCR.PD1");
    sysw(m, TTBR0, NOWHERE);
    CHECK(!xl(m, 0x00001000u, UAM_XLATE_LOAD, &pa, &f) && f == ARM_XF(0x0C, 0), "L1 walk in nothing");
    sysw(m, TTBR0, L1A);
    /* a fetch through a section that is not there: prefetch abort, IFSR, IFAR */
    a32(m, CODE, A_BX_R2);
    setr(m, 2, 0x00400010u);
    run(m, CODE, 8);
    expect_entry(m, ARM_MODE_ABT, 0x0C, 0x00400014u, SPSR0 | cpsr_e(m), CPSR_A | CPSR_I | cpsr_e(m),
                 "fetch translation fault");
    EQ64(sysr(m, IFSR), ARM_FS_XLATE_SEC, "IFSR translation fault");
    EQ64(sysr(m, IFAR), 0x00400010u, "IFAR");
    tm_free(m);
}

/* The inner-shareable TLB operations (c8, c3: TLBIALLIS, TLBIMVAIS, TLBIASIDIS,
 * TLBIMVAAIS) reach every processor: hart 1 reads a page through its TLB, hart 0 moves the
 * page and issues the operation, and hart 1's next read sees the new page. */
static void test_tlb_is(bool jit)
{
    for (unsigned op2 = 0; op2 < 4; op2++) {
        uam_machine *m = tm_new_order(&uam_isa_arm, LE);
        CHECK(m && uam_machine_add_harts(m, &uam_isa_arm, 1) == UAM_OK, "two harts");
        CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, RAM_SIZE) == UAM_OK, "map RAM");
        if (jit)
            CHECK(uam_machine_set_jit(m, true), "JIT");
        uam_machine_set_quantum(m, 4);
        tm_seal_at(m, 0x3200);
        vectors(m, 0, false);
        const uint32_t va = 0x00100000u;
        data32(m, L1A + 0 * 4, 0x00000000u | 3u << 10 | 2u);              /* identity section */
        data32(m, L1A + 1 * 4, L2 | 1u);                                  /* va's page table */
        data32(m, L2, 0x9000u | 3u << 4 | 2u);                            /* va -> 0x9000 */
        data32(m, 0x9000, 0x11111111u);
        data32(m, 0xA000, 0x22222222u);
        a32(m, a32(m, 0x3000, A_LDR), A_SPIN);                            /* hart 1 */
        a32(m, a32(m, 0x3010, 0xE5923000u), A_SPIN);                      /* ldr r3, [r2] */
        a32(m, a32(m, a32(m, 0x3100, MCR(0, 0, 8, 3, op2)), 0xF57FF04Fu), A_SPIN); /* hart 0: dsb */
        a32(m, 0x3200, A_SPIN);
        for (unsigned h = 0; h < 2; h++) {
            uam_cpu *c = uam_machine_cpu(m, h);
            c->isa->sysreg_write(c, TTBR0, L1A);
            c->isa->sysreg_write(c, DACR, 1u);
            uint64_t sc = 0;
            c->isa->sysreg_read(c, SCTLR, &sc);
            c->isa->sysreg_write(c, SCTLR, sc | SCTLR_M);
            uam_cpu_reg_write(c, ARM_REG_OFF(2), 32, va);
            uam_cpu_reg_write(c, ARM_REG_OFF(0), 32, op2 & 1 ? va : 0);
        }
        uam_cpu *h0 = uam_machine_cpu(m, 0), *h1 = uam_machine_cpu(m, 1);
        h0->pc = 0x3200, h1->pc = 0x3000;
        uam_machine_run(m, 20);
        EQ64(uam_cpu_reg_read(h1, ARM_REG_OFF(1), 32), 0x11111111u, "hart 1 reads the old page");
        data32(m, L2, 0xA000u | 3u << 4 | 2u);                            /* va -> 0xA000 */
        h0->pc = 0x3100, h1->pc = 0x3004;
        uam_machine_run(m, 20);
        h0->pc = 0x3200, h1->pc = 0x3010;
        uam_machine_run(m, 20);
        char what[64];
        snprintf(what, sizeof(what), "%s: c8, c3, %u reaches hart 1", jit ? "jit" : "interp", op2);
        EQ64(uam_cpu_reg_read(h1, ARM_REG_OFF(3), 32), 0x22222222u, what);
        tm_free(m);
    }
}

/* ---- byte order ---------------------------------------------------------------------- */

static void test_endian(bool be, bool jit)
{
    uam_machine *m = machine(be, jit);
    CHECK(is_be(m) == be, "the hart's order");
    const char *name = be ? "BE8" : "LE";
    uint32_t a = a32(m, CODE, A_STR3);
    a = a32(m, a, A_LDRB4);
    a = a32(m, a, A_LDRH5);
    a = a32(m, a, A_LDR6);
    a32(m, a, A_SPIN);
    setr(m, 2, DATA);
    setr(m, 3, 0x11223344u);
    run(m, CODE, 20);
    CHECK(uam_machine_cpu(m, 0)->pc == a, "%s: ran to the end (pc 0x%llx)", name, (unsigned long long)uam_machine_cpu(m, 0)->pc);
    EQ64(mem8(m, DATA), be ? 0x11 : 0x44, be ? "BE8 str: big-endian data" : "LE str");
    EQ64(r(m, 4), be ? 0x11 : 0x44, "ldrb");
    EQ64(r(m, 5), be ? 0x1122 : 0x3344, "ldrh");
    EQ64(r(m, 6), 0x11223344u, "ldr");
    char *buf = NULL;
    size_t len = 0;
    FILE *fp = open_memstream(&buf, &len);
    uam_machine_cpu(m, 0)->isa->dump_state(uam_machine_cpu(m, 0), fp);
    fclose(fp);
    CHECK(buf && strstr(buf, be ? "data=big" : "data=little"), "%s: the dump says the byte order", name);
    free(buf);
    tm_free(m);
}

/* ---- the debugger view --------------------------------------------------------------- */

static void test_gdb(void)
{
    uam_machine *m = machine(BE, false);
    const uam_gdb_arch *g = uam_machine_cpu(m, 0)->isa->gdb;
    CHECK(g && g->n_regs == 17 && g->reg_bytes == 4 && g->pc_state_bits == 1, "17 registers, Thumb in pc bit 0");
    CHECK(strstr(g->target_xml, "<architecture>arm</architecture>") && strstr(g->target_xml, "org.gnu.gdb.arm.core"),
          "target description");
    uint64_t v = 0;
    setr(m, 3, 0x3333);
    setr(m, 13, 0x5555);
    uam_machine_cpu(m, 0)->pc = 0x2001;
    CHECK(g->read_reg(uam_machine_cpu(m, 0), 3, &v) && v == 0x3333, "gdb r3");
    CHECK(g->read_reg(uam_machine_cpu(m, 0), 15, &v) && v == 0x2000, "gdb pc without the Thumb bit");
    CHECK(g->read_reg(uam_machine_cpu(m, 0), 16, &v) && v == (SPSR0 | CPSR_T | CPSR_E), "gdb cpsr 0x%llx", (unsigned long long)v);
    CHECK(!g->read_reg(uam_machine_cpu(m, 0), 17, &v), "no register 17");
    CHECK(g->write_reg(uam_machine_cpu(m, 0), 15, 0x3000) && uam_machine_cpu(m, 0)->pc == 0x3001, "gdb pc keeps the state");
    /* cpsr: IRQ mode in ARM state, Z and V, an IT state */
    const uint32_t c = CPSR_Z | CPSR_V | CPSR_I | CPSR_E | ARM_MODE_IRQ | 0x04u << 10 | 1u << 25;
    setr(m, 13, 0x5555);
    CHECK(g->write_reg(uam_machine_cpu(m, 0), 16, c), "gdb write cpsr");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x3000, "T clear: ARM state");
    EQ64(mode(m), ARM_MODE_IRQ, "the mode");
    CHECK(r(m, 13) != 0x5555, "the IRQ bank is in");
    CHECK(uam_machine_cpu(m, 0)->regfile[ARM_Z_OFF] == 1 && uam_machine_cpu(m, 0)->regfile[ARM_V_OFF] == 1 && uam_machine_cpu(m, 0)->regfile[ARM_N_OFF] == 0,
          "the flags");
    EQ64(ARM_PRIV_IT(uam_machine_cpu(m, 0)->priv), 0x11, "the IT state");
    CHECK(g->read_reg(uam_machine_cpu(m, 0), 16, &v) && v == c, "gdb cpsr round trip 0x%llx", (unsigned long long)v);
    CHECK(g->write_reg(uam_machine_cpu(m, 0), 16, CPSR_T | ARM_MODE_SYS | CPSR_E) && uam_machine_cpu(m, 0)->pc == 0x3001 && r(m, 13) == 0x5555,
          "back to System, Thumb");
    CHECK(!g->write_reg(uam_machine_cpu(m, 0), 17, 0), "no register 17 to write");
    char *buf = NULL;
    size_t len = 0;
    to_mode(m, ARM_MODE_IRQ | CPSR_E);
    FILE *fp = open_memstream(&buf, &len);
    uam_machine_cpu(m, 0)->isa->dump_state(uam_machine_cpu(m, 0), fp);
    fclose(fp);
    CHECK(buf && strstr(buf, "pc=00003000") && strstr(buf, "state=thumb mode=irq data=big"), "dump: %s", buf);
    free(buf);
    tm_free(m);
}

/* ---- snapshots ----------------------------------------------------------------------- */

static void test_snapshot(void)
{
    uam_machine *m = machine(LE, false);
    CHECK(timer_sink(m), "the timer outputs cntp and cntv");
    to_mode(m, ARM_MODE_FIQ | CPSR_I | CPSR_F);
    setr(m, 8, 0xF8);
    setr(m, 13, 0xF13);
    sysw(m, SPSR_W, 0x600001D0u);
    to_mode(m, ARM_MODE_ABT | CPSR_I);
    sysw(m, SPSR_W, 0x80000017u);
    to_mode(m, ARM_MODE_IRQ | CPSR_A | CPSR_I);
    setr(m, 8, 0x88);
    setr(m, 14, 0x1E14);
    sysw(m, SCTLR, sysr(m, SCTLR) | SCTLR_V | SCTLR_TE);
    sysw(m, VBAR, 0x4000);
    sysw(m, TTBR0, 0x10000);
    sysw(m, DACR, 0x55);
    sysw(m, DFSR, 0x808);
    sysw(m, DFAR, 0xDFA);
    sysw(m, IFSR, 0x5);
    sysw(m, IFAR, 0x1FA);
    sysw(m, TPIDRPRW, 0x7EAD);
    sysw(m, CNTKCTL, 3);
    sysw(m, CNTVOFF, 77);
    sysw(m, CNTP_CVAL, sysr(m, CNTPCT) + 500);
    sysw(m, CNTP_CTL, 1);
    line(m, UAM_ARM_FIQ, 1);
    uam_machine_cpu(m, 0)->pc = 0x2001;
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "take");

    /* scramble */
    line(m, UAM_ARM_FIQ, 0);
    uam_machine_reset(m, 0);
    sysw(m, CNTP_CVAL, 5000);
    sysw(m, CNTP_CTL, 1);
    setr(m, 8, 0);
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x2001, "pc and Thumb state");
    EQ64(sysr(m, ARM_SR_CPSR), ARM_MODE_IRQ | CPSR_A | CPSR_I, "CPSR");
    EQ64(r(m, 8), 0x88, "r8");
    EQ64(r(m, 14), 0x1E14, "IRQ lr");
    EQ64(sysr(m, SCTLR), 0x00C50078u | SCTLR_V | SCTLR_TE, "SCTLR");
    EQ64(sysr(m, VBAR), 0x4000, "VBAR");
    EQ64(sysr(m, TTBR0), 0x10000, "TTBR0");
    EQ64(sysr(m, DACR), 0x55, "DACR");
    CHECK(sysr(m, DFSR) == 0x808 && sysr(m, DFAR) == 0xDFA && sysr(m, IFSR) == 5 && sysr(m, IFAR) == 0x1FA,
          "fault status and address registers");
    EQ64(sysr(m, TPIDRPRW), 0x7EAD, "TPIDRPRW");
    EQ64(sysr(m, CNTKCTL), 3, "CNTKCTL");
    EQ64(sysr(m, CNTVOFF), 77, "CNTVOFF");
    EQ64(sysr(m, ARM_SR_BANKSP | ARM_MODE_FIQ), 0xF13, "the FIQ sp in its bank");
    to_mode(m, ARM_MODE_ABT | CPSR_A | CPSR_I);
    EQ64(sysr(m, ARM_SR_SPSR), 0x80000017u, "SPSR_abt");
    to_mode(m, ARM_MODE_SYS | CPSR_I);
    CHECK(wake(m) && take(m), "the FIQ line came back");
    expect_entry(m, ARM_MODE_FIQ, HIVEC + 0x1C + 1, 0x2004, SPSR0 | CPSR_I | CPSR_T,
                 CPSR_A | CPSR_I | CPSR_F, "FIQ after restore: high vectors, Thumb");
    EQ64(r(m, 8), 0xF8, "FIQ r8 in its bank");
    sink_calls = 0;
    const uint64_t left = sysr(m, CNTP_CVAL) - sysr(m, CNTPCT);
    tick(m, left - 1);
    CHECK(sink_calls == 0, "the restored timer not before its deadline");
    tick(m, 1);
    CHECK(sink_calls == 1 && sink_level[UAM_ARM_TIMER_PHYS] == 1, "the timer fires at the restored deadline");

    /* a snapshot of another CPU model does not restore (the core logs the mismatch) */
    uam_arm_config other = uam_arm_ref;
    other.midr = 0x410FC090u;
    uam_machine *m2 = tm_new(&uam_isa_arm);
    CHECK(m2, "init");
    CHECK(uam_bus_map_ram(uam_machine_bus(m2), "ram", 0, RAM_SIZE) == UAM_OK && uam_bus_map_ram(uam_machine_bus(m2), "hivec", HIVEC, 0x10000) == UAM_OK,
          "map");
    tm_seal_at(m2, 0);
    CHECK(uam_snapshot_restore(m2, s) == UAM_OK, "restores into a machine of the same model");
    tm_free(m2);
    /* The model is set before sealing: the same machine of the other model. */
    m2 = tm_new(&uam_isa_arm);
    if (!m2 || uam_bus_map_ram(uam_machine_bus(m2), "ram", 0, RAM_SIZE) != UAM_OK
        || uam_bus_map_ram(uam_machine_bus(m2), "hivec", HIVEC, 0x10000) != UAM_OK)
        exit(1);
    CHECK(uam_arm_configure(uam_machine_hart(m2, 0), &other) == UAM_OK, "another model");
    tm_seal_at(m2, 0);
    CHECK(uam_snapshot_restore(m2, s) != UAM_OK, "a different MIDR is refused");
    tm_free(m2);
    uam_snapshot_free(s);
    tm_free(m);
}

/* ---- arm-ref's GIC ------------------------------------------------------------------- */

#define GICD 0x1c010000u
#define GICC 0x1c020000u

static void gw(uam_machine *m, uint32_t a, uint32_t v) { uam_bus_write(uam_machine_bus(m), a, 4, UAM_ACC_LE, v); }
static uint32_t gr(uam_machine *m, uint32_t a)
{
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(m), a, 4, UAM_ACC_LE, &v);
    return (uint32_t)v;
}

static void test_gic(void)
{
    uam_board_config cfg = { 0 };
    uam_world *w = uam_world_new();
    uam_machine *m = w && uam_board_arm_ref.build(w, &cfg) == UAM_OK && uam_world_seal(w) == UAM_OK
                     ? uam_world_machine(w, 0) : NULL;
    CHECK(m, "build and seal arm-ref");
    if (!m) {
        uam_world_free(w);
        return;
    }
    uam_device *gic = uam_brick_device(uam_machine_find(m, "gic"));
    CHECK(gic != NULL, "the GIC");
    if (!gic) {
        tm_free(m);
        return;
    }
    EQ64(gr(m, GICD + 0x004), 2, "TYPER: 96 ids, one CPU");
    gw(m, GICD + 0x000, 1);
    gw(m, GICD + 0x104, 1u << 8 | 1u << 9);           /* SPIs 40, 41 */
    gw(m, GICD + 0x428, 0x00004080u);                  /* 40: 0x80, 41: 0x40 */
    gw(m, GICC + 0x004, 0xF0);
    gw(m, GICC + 0x000, 1);
    uam_gic_input(gic, 40, 1);
    CHECK(wake(m), "SPI 40 raises the CPU's IRQ");
    EQ64(sysr(m, ISR), 0x80, "ISR.I");
    uam_gic_input(gic, 41, 1);
    EQ64(gr(m, GICC + 0x018), 41, "HPPIR: the higher priority");
    EQ64(gr(m, GICC + 0x00C), 41, "IAR 41 first");
    EQ64(gr(m, GICC + 0x014), 0x40, "running priority 0x40");
    CHECK(!wake(m), "40 does not preempt 41");
    uam_gic_input(gic, 41, 0);
    gw(m, GICC + 0x010, 41);
    CHECK(wake(m), "after EOI, 40 is signalled");
    EQ64(gr(m, GICC + 0x00C), 40, "IAR 40");
    gw(m, GICC + 0x010, 40);
    CHECK(wake(m), "a level input still high is pending again after EOI");
    gw(m, GICC + 0x004, 0x80);
    CHECK(!wake(m), "PMR 0x80 masks priority 0x80");
    EQ64(gr(m, GICC + 0x00C), 1023, "IAR: spurious");
    uam_gic_input(gic, 40, 0);
    gw(m, GICC + 0x004, 0xF0);
    CHECK(!wake(m), "input lowered");

    /* the physical timer reaches PPI 30, the virtual timer PPI 27 */
    gw(m, GICD + 0x100, 1u << 30 | 1u << 27);
    gw(m, GICD + 0x41C, 0x00A00000u);                  /* 30: 0xA0 */
    gw(m, GICD + 0x418, 0x90000000u);                  /* 27: 0x90 */
    sysw(m, CNTP_CVAL, sysr(m, CNTPCT) + 10);
    sysw(m, CNTP_CTL, 1);
    tick(m, 9);
    CHECK(!wake(m), "timer: not yet");
    tick(m, 1);
    CHECK(wake(m), "the physical timer interrupts through the GIC");
    EQ64(gr(m, GICC + 0x00C), 30, "IAR: PPI 30");
    sysw(m, CNTP_CTL, 0);
    gw(m, GICC + 0x010, 30);
    CHECK(!wake(m), "timer stopped, EOI: quiet");
    sysw(m, CNTV_TVAL, 5);
    sysw(m, CNTV_CTL, 1);
    tick(m, 5);
    EQ64(gr(m, GICC + 0x00C), 27, "IAR: PPI 27, the virtual timer");
    tm_free(m);
}

int main(void)
{
    test_reset();
    test_banks();
    test_irq_lines();
    test_timer();
    test_gdb();
    test_snapshot();
    test_gic();
    for (int jit = 0; jit < 2; jit++) {
        test_exceptions(jit);
        test_irq_return(jit);
        test_rfe(jit);
        test_wfi(jit);
        test_mmu(LE, jit);
        test_mmu(BE, jit);
        test_tlb_is(jit);
        test_endian(LE, jit);
        test_endian(BE, jit);
    }
    for (unsigned backend = 0; backend < 3; backend++)
        test_it_hooks(backend);
    printf("test_arm: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
