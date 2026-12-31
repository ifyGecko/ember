/*
 * ppc_system.c - PowerPC operating environment and the uam_isa descriptor.
 *
 * The MSR and the privilege it gives (cpu->priv carries PR, FP, SE and BE for the
 * lifter), the supervisor SPRs (SRR0/SRR1, DAR, DSISR, SPRG0-3, EAR, SDR1, PVR,
 * the BATs, the time base and the decrementer), the segment registers, the
 * exception model (vectors at 0 or, with MSR[IP], 0xFFF00000; SRR0/SRR1; the MSR
 * an interrupt leaves; rfi), the interrupt inputs (external, soft reset, machine
 * check) and the trace exception, the decrementer and time base driven by the
 * hart's clock, the helpers the lifter calls, snapshots and the gdb view.
 *
 * Synchronous exceptions:
 *   0x200 machine check     a bus error on fetch or data access (checkstop if MSR[ME] = 0)
 *   0x300 DSI               data translation or protection fault (DAR, DSISR)
 *   0x400 ISI               fetch translation, no-execute or protection fault (SRR1)
 *   0x600 alignment         lwarx/stwcx./lmw/stmw on a misaligned address (DAR, DSISR)
 *   0x700 program           illegal or privileged instruction, trap, FP enabled (SRR1)
 *   0x800 FP unavailable    an FP instruction with MSR[FP] = 0
 *   0xC00 system call       sc (SRR0 = the next instruction)
 *   0xD00 trace             after an instruction with MSR[SE] (a branch with MSR[BE])
 *   0xF20 vector unavailable  a vector instruction with MSR[VEC] = 0 (ppc_vec.c)
 * Asynchronous: 0x100 soft reset, 0x200 machine check pin, 0x500 external, 0x900
 * decrementer (the last two while MSR[EE] is set, external first).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/clock.h"
#include "uam/fp.h"

#include "ppc_vec.h"
#include "uam/bus.h"
#include "uam/calls.h"
#include "uam/dma_map.h"
#include "uam/wire.h"

/* ------------------------------------------------------------------------ */
/* Register layout and descriptors                                           */
/* ------------------------------------------------------------------------ */

const ppc_layout ppc_layout32 = {
    .reg_bits = 32,
    .gpr = PPC_GPR_OFF(0), .lr = PPC_LR_OFF, .ctr = PPC_CTR_OFF, .fpscr = PPC_FPSCR_OFF,
    .so = PPC_SO_OFF, .ov = PPC_OV_OFF, .ca = PPC_CA_OFF, .bc = PPC_BC_OFF,
    .cr = PPC_CR_OFF(0), .fpr = PPC_FPR_OFF(0),
};

const ppc_layout ppc_layout64 = {
    .reg_bits = 64,
    .gpr = PPC64_GPR_OFF(0), .lr = PPC64_LR_OFF, .ctr = PPC64_CTR_OFF, .fpscr = PPC64_FPSCR_OFF,
    .so = PPC64_SO_OFF, .ov = PPC64_OV_OFF, .ca = PPC64_CA_OFF, .bc = PPC64_BC_OFF,
    .cr = PPC64_CR_OFF(0), .fpr = PPC64_FPR_OFF(0),
    .vscr = PPC64_VSCR_OFF, .vrsave = PPC64_VRSAVE_OFF, .vr = PPC64_VR_OFF(0),
};

const ppc_layout ppc_layout32v = {
    .reg_bits = 32,
    .gpr = PPC_GPR_OFF(0), .lr = PPC_LR_OFF, .ctr = PPC_CTR_OFF, .fpscr = PPC_FPSCR_OFF,
    .so = PPC_SO_OFF, .ov = PPC_OV_OFF, .ca = PPC_CA_OFF, .bc = PPC_BC_OFF,
    .cr = PPC_CR_OFF(0), .fpr = PPC_FPR_OFF(0),
    .vscr = PPC_VSCR_OFF, .vrsave = PPC_VRSAVE_OFF, .vr = PPC_VR_OFF(0),
};

#define G(n, i) { n, PPC_GPR_OFF(i), 32, UAM_REG_GPR }
#define F(n, i) { n, PPC_FPR_OFF(i), 64, UAM_REG_OTHER }
/* A vector register's doublewords, the accesses lifted code makes. */
#define V(n) { "vr" #n ".hi", PPC_VR_OFF(n) + 8, 64, UAM_REG_OTHER }, { "vr" #n ".lo", PPC_VR_OFF(n), 64, UAM_REG_OTHER }
#define PPC_NREGS_VEC 66u   /* the last ones, which only ppc32v has */
static const uam_regdesc ppc_regs[] = {
    G("r0", 0),   G("r1", 1),   G("r2", 2),   G("r3", 3),   G("r4", 4),   G("r5", 5),
    G("r6", 6),   G("r7", 7),   G("r8", 8),   G("r9", 9),   G("r10", 10), G("r11", 11),
    G("r12", 12), G("r13", 13), G("r14", 14), G("r15", 15), G("r16", 16), G("r17", 17),
    G("r18", 18), G("r19", 19), G("r20", 20), G("r21", 21), G("r22", 22), G("r23", 23),
    G("r24", 24), G("r25", 25), G("r26", 26), G("r27", 27), G("r28", 28), G("r29", 29),
    G("r30", 30), G("r31", 31),
    { "lr", PPC_LR_OFF, 32, UAM_REG_OTHER }, { "ctr", PPC_CTR_OFF, 32, UAM_REG_OTHER },
    { "fpscr", PPC_FPSCR_OFF, 32, UAM_REG_OTHER },
    { "so", PPC_SO_OFF, 8, UAM_REG_FLAG }, { "ov", PPC_OV_OFF, 8, UAM_REG_FLAG },
    { "ca", PPC_CA_OFF, 8, UAM_REG_FLAG }, { "xer_bc", PPC_BC_OFF, 8, UAM_REG_OTHER },
    { "cr0", PPC_CR_OFF(0), 8, UAM_REG_FLAG }, { "cr1", PPC_CR_OFF(1), 8, UAM_REG_FLAG },
    { "cr2", PPC_CR_OFF(2), 8, UAM_REG_FLAG }, { "cr3", PPC_CR_OFF(3), 8, UAM_REG_FLAG },
    { "cr4", PPC_CR_OFF(4), 8, UAM_REG_FLAG }, { "cr5", PPC_CR_OFF(5), 8, UAM_REG_FLAG },
    { "cr6", PPC_CR_OFF(6), 8, UAM_REG_FLAG }, { "cr7", PPC_CR_OFF(7), 8, UAM_REG_FLAG },
    F("f0", 0),   F("f1", 1),   F("f2", 2),   F("f3", 3),   F("f4", 4),   F("f5", 5),
    F("f6", 6),   F("f7", 7),   F("f8", 8),   F("f9", 9),   F("f10", 10), F("f11", 11),
    F("f12", 12), F("f13", 13), F("f14", 14), F("f15", 15), F("f16", 16), F("f17", 17),
    F("f18", 18), F("f19", 19), F("f20", 20), F("f21", 21), F("f22", 22), F("f23", 23),
    F("f24", 24), F("f25", 25), F("f26", 26), F("f27", 27), F("f28", 28), F("f29", 29),
    F("f30", 30), F("f31", 31),
    { "vscr", PPC_VSCR_OFF, 32, UAM_REG_OTHER }, { "vrsave", PPC_VRSAVE_OFF, 32, UAM_REG_OTHER },
    V(0),  V(1),  V(2),  V(3),  V(4),  V(5),  V(6),  V(7),  V(8),  V(9),  V(10), V(11), V(12), V(13), V(14), V(15),
    V(16), V(17), V(18), V(19), V(20), V(21), V(22), V(23), V(24), V(25), V(26), V(27), V(28), V(29), V(30), V(31),
};
#undef G
#undef F
#undef V

#define G(n, i) { n, PPC64_GPR_OFF(i), 64, UAM_REG_GPR }
#define F(n, i) { n, PPC64_FPR_OFF(i), 64, UAM_REG_OTHER }
#define V(n) { "vr" #n ".hi", PPC64_VR_OFF(n) + 8, 64, UAM_REG_OTHER }, { "vr" #n ".lo", PPC64_VR_OFF(n), 64, UAM_REG_OTHER }
static const uam_regdesc ppc64_regs[] = {
    G("r0", 0),   G("r1", 1),   G("r2", 2),   G("r3", 3),   G("r4", 4),   G("r5", 5),
    G("r6", 6),   G("r7", 7),   G("r8", 8),   G("r9", 9),   G("r10", 10), G("r11", 11),
    G("r12", 12), G("r13", 13), G("r14", 14), G("r15", 15), G("r16", 16), G("r17", 17),
    G("r18", 18), G("r19", 19), G("r20", 20), G("r21", 21), G("r22", 22), G("r23", 23),
    G("r24", 24), G("r25", 25), G("r26", 26), G("r27", 27), G("r28", 28), G("r29", 29),
    G("r30", 30), G("r31", 31),
    { "lr", PPC64_LR_OFF, 64, UAM_REG_OTHER }, { "ctr", PPC64_CTR_OFF, 64, UAM_REG_OTHER },
    { "fpscr", PPC64_FPSCR_OFF, 32, UAM_REG_OTHER },
    { "so", PPC64_SO_OFF, 8, UAM_REG_FLAG }, { "ov", PPC64_OV_OFF, 8, UAM_REG_FLAG },
    { "ca", PPC64_CA_OFF, 8, UAM_REG_FLAG }, { "xer_bc", PPC64_BC_OFF, 8, UAM_REG_OTHER },
    { "cr0", PPC64_CR_OFF(0), 8, UAM_REG_FLAG }, { "cr1", PPC64_CR_OFF(1), 8, UAM_REG_FLAG },
    { "cr2", PPC64_CR_OFF(2), 8, UAM_REG_FLAG }, { "cr3", PPC64_CR_OFF(3), 8, UAM_REG_FLAG },
    { "cr4", PPC64_CR_OFF(4), 8, UAM_REG_FLAG }, { "cr5", PPC64_CR_OFF(5), 8, UAM_REG_FLAG },
    { "cr6", PPC64_CR_OFF(6), 8, UAM_REG_FLAG }, { "cr7", PPC64_CR_OFF(7), 8, UAM_REG_FLAG },
    F("f0", 0),   F("f1", 1),   F("f2", 2),   F("f3", 3),   F("f4", 4),   F("f5", 5),
    F("f6", 6),   F("f7", 7),   F("f8", 8),   F("f9", 9),   F("f10", 10), F("f11", 11),
    F("f12", 12), F("f13", 13), F("f14", 14), F("f15", 15), F("f16", 16), F("f17", 17),
    F("f18", 18), F("f19", 19), F("f20", 20), F("f21", 21), F("f22", 22), F("f23", 23),
    F("f24", 24), F("f25", 25), F("f26", 26), F("f27", 27), F("f28", 28), F("f29", 29),
    F("f30", 30), F("f31", 31),
    { "vscr", PPC64_VSCR_OFF, 32, UAM_REG_OTHER }, { "vrsave", PPC64_VRSAVE_OFF, 32, UAM_REG_OTHER },
    V(0),  V(1),  V(2),  V(3),  V(4),  V(5),  V(6),  V(7),  V(8),  V(9),  V(10), V(11), V(12), V(13), V(14), V(15),
    V(16), V(17), V(18), V(19), V(20), V(21), V(22), V(23), V(24), V(25), V(26), V(27), V(28), V(29), V(30), V(31),
};
#undef G
#undef F
#undef V

/* ------------------------------------------------------------------------ */
/* CPU models                                                                */
/* ------------------------------------------------------------------------ */

const uam_ppc_config uam_ppc_ref = {
    .name        = "ppc32-ref",
    .model       = UAM_PPC_MODEL_OEA,
    .pvr         = 0x00FF0000u,   /* version 0x00FF: no implementation, revision 0 */
    .fpu         = true,
    .bat_pairs   = 4,
    .cache_block = 32,
    .reset_ip    = true,
    .tb_div      = 1,
};

const uam_ppc_config uam_ppc_vec_ref = {
    .name        = "ppc32v-ref",
    .model       = UAM_PPC_MODEL_OEA,
    .pvr         = 0x00FC0000u,   /* version 0x00FC: no implementation, revision 0 */
    .fpu         = true,
    .altivec     = true,
    .bat_pairs   = 4,
    .cache_block = 32,
    .reset_ip    = true,
    .tb_div      = 1,
};

/* Book E page sizes of the MAS v1 interface: 4^n KiB, 4 KiB .. 1 GiB. */
#define SIZES_4N_4K_1G 0x0000000055555000ull

const uam_ppc_config uam_ppc_booke_ref = {
    .name        = "ppc32-booke-ref",
    .model       = UAM_PPC_MODEL_BOOKE,
    .pvr         = 0x00FE0000u,   /* version 0x00FE: no implementation, revision 0 */
    .fpu         = true,
    .isel        = true,
    .cache_block = 32,
    .tb_div      = 1,
    .booke = {
        .tlb = {
            { .entries = 512, .ways = 4, .page_sizes = UINT64_C(1) << 12 },
            { .entries = 16, .ways = 16, .page_sizes = SIZES_4N_4K_1G, .iprot = true },
        },
        .pids         = 1,
        .mcheck_mcsrr = true,
        .fit_bit      = { 12, 16, 20, 24 },
        .wdt_bit      = { 16, 20, 24, 28 },
        .boot = {
            .valid = true, .iprot = true, .size_log2 = 12, .epn = 0xFFFFF000u,
            .rpn = 0xFFFFF000u, .wimge = 0x0A,   /* I, G */
            .perm = UAM_PPC_TLB_SR | UAM_PPC_TLB_SW | UAM_PPC_TLB_SX,
        },
    },
};

const uam_ppc_config uam_ppc64_ref = {
    .name        = "ppc64-ref",
    .model       = UAM_PPC_MODEL_OEA64,
    .pvr         = 0x00FD0000u,   /* version 0x00FD: no implementation, revision 0 */
    .fpu         = true,
    .isel        = true,
    .cache_block = 128,
    .tb_div      = 1,
    .slb_entries = 64,
    .large_pages = { 24 },
};

static uint32_t four(const uint8_t v[4])
{
    return (uint32_t)v[0] << 24 | (uint32_t)v[1] << 16 | (uint32_t)v[2] << 8 | v[3];
}

/* A model of the descriptor whose layout is `lay`. */
static bool valid_config(const ppc_layout *lay, const uam_ppc_config *c)
{
    if (c->altivec && !lay->vr)   /* only where there are registers for it */
        return false;
    unsigned extras = (c->altivec ? UAM_PPC_EXTRA_VLX : 0)
                    | (lay->reg_bits == 64 ? UAM_PPC_EXTRA_DBRX : 0);
    if (c->extras & ~extras)
        return false;
    if (c->cache_block < 16 || c->cache_block > 128 || (c->cache_block & (c->cache_block - 1))
        || c->tb_div < 1)
        return false;
    if (lay->reg_bits == 64)
        return c->model == UAM_PPC_MODEL_OEA64 && c->bat_pairs == 0 && !c->reset_ip && ppc64_config_ok(c);
    if (c->slb_entries || four(c->large_pages) || four(c->large_pte_lp))
        return false;
    if (c->model == UAM_PPC_MODEL_BOOKE)
        return !lay->vr && ppc_booke_config_ok(c);
    return c->model == UAM_PPC_MODEL_OEA && (c->bat_pairs == 4 || c->bat_pairs == 8);
}

uam_status uam_ppc_configure(uam_hart *hart, const uam_ppc_config *cfg)
{
    uam_cpu *cpu = uam_hart_cpu(hart);
    if (!cpu || !cfg || !uam_ppc_is(cpu->isa) || !cpu->isa_state
        || !valid_config(ppc_st(cpu)->lay, cfg))
        return UAM_ERR_INVALID;
    uam_status model = uam_cpu_model_check(cpu, "uam_ppc_configure");
    if (model != UAM_OK)
        return model;
    ppc_st(cpu)->cfg = *cfg;
    ppc_xmode_update(cpu);
    return UAM_OK;
}

/* The next hart of cpu's machine (uam_cpu.next_hart), cpu itself when it is alone. */
uam_cpu *ppc_next_hart(uam_cpu *cpu) { return cpu->next_hart ? cpu->next_hart : cpu; }

/* ------------------------------------------------------------------------ */
/* MSR                                                                       */
/* ------------------------------------------------------------------------ */

static unsigned priv_of(uint64_t msr)
{
    return ((msr & MSR_PR) ? PPC_PRIV_PR : 0) | ((msr & MSR_FP) ? PPC_PRIV_FP : 0)
         | ((msr & MSR_SE) ? PPC_PRIV_SE : 0) | ((msr & MSR_BE) ? PPC_PRIV_BE : 0)
         | ((msr & MSR_IR) ? PPC_PRIV_IR : 0) | ((msr & MSR_DR) ? PPC_PRIV_DR : 0)
         | ((msr & MSR_SF) ? PPC_PRIV_SF : 0) | ((msr & MSR_VEC) ? PPC_PRIV_VEC : 0);
}

/* Loads and stores translate by MSR[PR], MSR[DR] (Book E: DS) and MSR[SF] among the bits of
 * cpu->priv: in 32-bit mode an access that runs past 4 GiB goes on at 0 (ppc_translate). */
static unsigned ppc_xlate_class(unsigned priv)
{
    return priv & (PPC_PRIV_PR | PPC_PRIV_DR | PPC_PRIV_SF);
}

/* The classic models keep across a segment register write (sr_write); Book E keeps
 * nothing (its TLB writes and PID changes stay full changes), nor does the 64-bit
 * descriptor (the same of its SLB writes and tlbie). */
static bool ppc_keeps_scopes(const uam_cpu *cpu)
{
    const ppc_state *s = cpu->isa_state;
    return !ppc_booke(s) && !ppc_is64(s);
}

static void dec_timer_update(uam_cpu *cpu);

/* Set the MSR. Writes to LE and ILE are ignored (the processor is big-endian), and
 * so are FP without an FPU and VEC without the vector facility. The 64-bit descriptor's has
 * SF, no IP, and an HV that stays 1. */
void ppc_msr_write(uam_cpu *cpu, uint64_t v)
{
    ppc_state *s = ppc_st(cpu);
    if (ppc_booke(s)) {
        ppc_booke_msr_write(cpu, (uint32_t)v);
        return;
    }
    uint64_t mask = MSR_POW | MSR_EE | MSR_PR | MSR_ME | MSR_FE0 | MSR_SE | MSR_BE | MSR_FE1
                  | MSR_IP | MSR_IR | MSR_DR | MSR_RI | (s->cfg.fpu ? MSR_FP : 0)
                  | (s->cfg.altivec ? MSR_VEC : 0);
    uint64_t old = s->s.msr;
    s->s.msr = v & mask;
    if (ppc_is64(s))
        s->s.msr = (s->s.msr & ~MSR_IP) | (v & MSR_SF) | MSR_HV;
    /* IR, DR, PR and SF choose among translations without changing any: cpu->priv carries
     * them, and the software TLB's entries are keyed by PR. */
    cpu->priv = priv_of(s->s.msr);
    if ((old ^ s->s.msr) & MSR_EE)
        dec_timer_update(cpu);
    uam_cpu_request_exit(cpu);   /* EE may have enabled a pending interrupt */
}

/* ------------------------------------------------------------------------ */
/* Time base and decrementer                                                 */
/* ------------------------------------------------------------------------ */

uint64_t ppc_ticks_now(uam_cpu *cpu)
{
    return uam_clock_now(cpu->clock) / ppc_st(cpu)->cfg.tb_div;
}

#define ticks_now ppc_ticks_now

uint64_t ppc_tb_now(uam_cpu *cpu) { return ticks_now(cpu) + ppc_st(cpu)->s.tb_bias; }

#define tb_now ppc_tb_now

void ppc_tb_set(uam_cpu *cpu, uint64_t tb) { ppc_st(cpu)->s.tb_bias = tb - ticks_now(cpu); }

static uint32_t dec_now(uam_cpu *cpu)
{
    const ppc_state *s = ppc_st(cpu);
    return s->s.dec - (uint32_t)(ticks_now(cpu) - s->s.dec_ticks);
}

/*
 * The decrementer raises its exception when its most significant bit changes from 0
 * to 1, at tick dec_next and every 2^32 ticks after. The request is latched
 * (dec_pending) when time reaches it; a timer on the clock marks that moment only while
 * MSR[EE] lets the exception be taken, and otherwise the latch catches up whenever
 * EE is set again or DEC is written.
 */
static void dec_sync(uam_cpu *cpu)
{
    ppc_state *s = ppc_st(cpu);
    if (!cpu->clock)
        return;
    uint64_t now = ticks_now(cpu);
    if (now >= s->s.dec_next) {
        s->s.dec_pending = true;
        s->s.dec_next += (((now - s->s.dec_next) >> 32) + 1) << 32;
    }
}

static void dec_timer_update(uam_cpu *cpu)
{
    ppc_state *s = ppc_st(cpu);
    if (!cpu->clock)
        return;
    dec_sync(cpu);
    if ((s->s.msr & MSR_EE) && !s->s.checkstop)
        uam_clock_arm(cpu->clock, &s->dec_timer, s->s.dec_next * s->cfg.tb_div);
    else
        uam_clock_cancel(cpu->clock, &s->dec_timer);
}

static void dec_fire(void *ctx)
{
    uam_cpu *cpu = ctx;
    if (ppc_booke(ppc_st(cpu))) {
        ppc_booke_timer_fire(ctx);
        return;
    }
    dec_timer_update(cpu);
    uam_cpu_request_exit(cpu);
}

static void dec_write(uam_cpu *cpu, uint32_t v)
{
    ppc_state *s = ppc_st(cpu);
    dec_sync(cpu);
    s->s.dec = v;
    s->s.dec_ticks = cpu->clock ? ticks_now(cpu) : 0;
    s->s.dec_next = s->s.dec_ticks + (uint64_t)v + 1;
    dec_timer_update(cpu);
}

/* ------------------------------------------------------------------------ */
/* Exceptions and interrupts                                                 */
/* ------------------------------------------------------------------------ */

enum {
    VEC_SRESET = 0x100, VEC_MCHECK = 0x200, VEC_DSI = 0x300, VEC_ISI = 0x400, VEC_EXT = 0x500,
    VEC_ALIGN = 0x600, VEC_PROGRAM = 0x700, VEC_FPU = 0x800, VEC_DEC = 0x900, VEC_SC = 0xC00,
    VEC_TRACE = 0xD00, VEC_VECTOR = 0xF20,
    VEC_DSEG = 0x380, VEC_ISEG = 0x480,   /* the 64-bit descriptor's */
};

/* Enter the interrupt at `vec`: SRR0 = srr0, SRR1 = the MSR's saved bits | extra. A
 * reservation survives it on a 64-bit processor (the handler's to clear, with a
 * store-conditional), and rfid too. */
static void enter(uam_cpu *cpu, uint32_t vec, uint64_t srr0, uint32_t extra)
{
    ppc_state *s = ppc_st(cpu);
    uint64_t msr = s->s.msr;
    s->s.srr0 = srr0;
    s->s.srr1 = (msr & ppc_srr1_mask(s)) | extra;
    s->s.trace_pending = false;
    if (!ppc_is64(s))
        cpu->resv.valid = false;
    uint64_t keep = MSR_IP | (vec == VEC_MCHECK ? 0 : MSR_ME);
    cpu->pc = ((msr & MSR_IP) ? 0xFFF00000u : 0) | vec;
    ppc_msr_write(cpu, (msr & keep) | (ppc_is64(s) ? MSR_SF : 0));   /* 64-bit mode, whatever it was */
}

/* The processor stops for good: a machine check while MSR[ME] is clear. */
void ppc_checkstop(uam_cpu *cpu, uint64_t pc)
{
    ppc_state *s = ppc_st(cpu);
    uam_log(UAM_LOG_ERROR, cpu->isa->name, "cpu %u: checkstop (machine check with MSR[ME] = 0) at 0x%0*llx",
            cpu->index, (int)s->lay->reg_bits / 4, (unsigned long long)pc);
    s->s.checkstop = true;
    cpu->pc = pc;                /* stopped at the instruction (or boundary) concerned */
    cpu->waiting = true;
    if (cpu->clock) {
        uam_clock_cancel(cpu->clock, &s->dec_timer);
        uam_clock_cancel(cpu->clock, &s->fit_timer);
        uam_clock_cancel(cpu->clock, &s->wdt_timer);
    }
}

/* A machine check: taken with MSR[ME] set, else the processor checkstops. */
static void machine_check(uam_cpu *cpu, uint64_t srr0)
{
    if (ppc_st(cpu)->s.msr & MSR_ME)
        enter(cpu, VEC_MCHECK, srr0, 0);
    else
        ppc_checkstop(cpu, srr0);
}

/* DSISR of an alignment exception: the instruction's opcode and register fields. */
static uint32_t align_dsisr(uam_cpu *cpu, uint64_t pc)
{
    uint32_t i = 0;
    if (!ppc_peek_insn(cpu, pc, &i))
        return 0;
    uint32_t d = ((i >> 21) & 31) << 5 | ((i >> 16) & 31);
    if ((i >> 26) == 31)   /* X form: XO bits 29-30, 25, 21-24 */
        return d | ((i >> 1) & 3) << 15 | ((i >> 6) & 1) << 14 | ((i >> 7) & 0xF) << 10;
    return d | ((i >> 26) & 1) << 14 | ((i >> 27) & 0xF) << 10;   /* D form: bits 5, 1-4 */
}

static void data_exception(uam_cpu *cpu, uint64_t pc, uint64_t ea, uint32_t dsisr)
{
    ppc_state *s = ppc_st(cpu);
    s->s.dar = ea;
    if (dsisr & PPC_XF_SEGMENT) {   /* leaves DSISR as it was */
        enter(cpu, VEC_DSEG, pc, 0);
        return;
    }
    s->s.dsisr = dsisr;
    enter(cpu, VEC_DSI, pc, 0);
}

static void alignment(uam_cpu *cpu, uint64_t pc, uint64_t ea)
{
    ppc_state *s = ppc_st(cpu);
    s->s.dar = ea;
    s->s.dsisr = align_dsisr(cpu, pc);
    enter(cpu, VEC_ALIGN, pc, 0);
}

/* sc, and the trap instructions (isa.h, call_of), on classic and Book E models alike. */
static bool ppc_call_of(uam_cpu *cpu, const uam_exception *e, uam_call *c, uint64_t *rest)
{
    (void)rest;
    const ppc_state *s = ppc_st(cpu);
    if (e->cause == PPC_TRAP_SC) {
        c->cls = UAM_CALL_SYSTEM;
        c->number = e->tval;                /* LEV (ppc64) */
    } else if (e->cause == PPC_TRAP_TRAP) {
        const uint32_t i = (uint32_t)e->tval, op = i >> 26;
        c->cls = UAM_CALL_TRAP;
        c->number = op == 2 || op == 3 ? i & 0xFFFF : 0;   /* tdi, twi: SIMM */
    } else {
        return false;
    }
    c->next = ppc_ea_val(s, ppc_ea_val(s, e->pc) + 4);
    c->next_known = true;
    return true;
}

static void ppc_take_exception(uam_cpu *cpu, const uam_exception *e)
{
    ppc_state *s = ppc_st(cpu);
    if (ppc_booke(s)) {
        ppc_booke_take_exception(cpu, e);
        return;
    }
    const uint64_t pc = ppc_ea_val(s, e->pc), va = ppc_ea_val(s, e->tval);
    switch (e->kind) {
    case UAM_EXC_TRAP:
        switch (e->cause) {
        case PPC_TRAP_SC:   enter(cpu, VEC_SC, ppc_ea_val(s, pc + 4), 0); break;
        case PPC_TRAP_FPU:  enter(cpu, VEC_FPU, pc, 0); break;
        case PPC_TRAP_VEC:  enter(cpu, VEC_VECTOR, pc, 0); break;
        case PPC_TRAP_PRIV: enter(cpu, VEC_PROGRAM, pc, SRR1_PROG_PRIV); break;
        case PPC_TRAP_TRAP: enter(cpu, VEC_PROGRAM, pc, SRR1_PROG_TRAP); break;
        default:            enter(cpu, VEC_PROGRAM, pc, SRR1_PROG_ILL); break;
        }
        break;
    case UAM_EXC_FETCH_XLATE:
        enter(cpu, e->cause & PPC_XF_SEGMENT ? VEC_ISEG : VEC_ISI, pc, (uint32_t)e->cause & (SRR1_ISI_NOPTE | SRR1_ISI_NOEXEC | SRR1_ISI_PROT));
        break;
    case UAM_EXC_LOAD_XLATE:  data_exception(cpu, pc, va, (uint32_t)e->cause); break;
    case UAM_EXC_STORE_XLATE: data_exception(cpu, pc, va, (uint32_t)e->cause | DSISR_STORE); break;
    case UAM_EXC_LOAD_MISALIGNED:
    case UAM_EXC_STORE_MISALIGNED:
        alignment(cpu, pc, va);
        break;
    case UAM_EXC_FETCH_FAULT:
    case UAM_EXC_LOAD_FAULT:
    case UAM_EXC_STORE_FAULT:
        machine_check(cpu, pc);
        break;
    case UAM_EXC_HELPER: {
        unsigned hf = s->hfault;
        s->hfault = PPC_HF_NONE;
        switch (hf) {
        case PPC_HF_FP_ENABLED: enter(cpu, VEC_PROGRAM, pc, SRR1_PROG_FP); break;
        case PPC_HF_PRIV:       enter(cpu, VEC_PROGRAM, pc, SRR1_PROG_PRIV); break;
        case PPC_HF_DSI:        data_exception(cpu, pc, s->hf_ea, s->hf_dsisr); break;
        case PPC_HF_ALIGN:      alignment(cpu, pc, s->hf_ea); break;
        case PPC_HF_MCHECK:     machine_check(cpu, pc); break;
        default:                enter(cpu, VEC_PROGRAM, pc, SRR1_PROG_ILL); break;
        }
        break;
    }
    default:   /* UAM_EXC_SYSREG: an SPR the processor does not have */
        enter(cpu, VEC_PROGRAM, pc, SRR1_PROG_ILL);
        break;
    }
}

static bool ext_pending(const ppc_state *s) { return s->intlines != 0; }

static bool ppc_irq_take(uam_cpu *cpu)
{
    ppc_state *s = ppc_st(cpu);
    if (ppc_booke(s))
        return ppc_booke_irq_take(cpu);
    const uint64_t pc = ppc_ea_val(s, cpu->pc);
    if (s->s.checkstop)
        return false;
    if (s->s.sreset_pending) {
        s->s.sreset_pending = false;
        s->taken_lines = UINT64_C(1) << UAM_PPC_IRQ_SRESET;
        enter(cpu, VEC_SRESET, pc, 0);
        return true;
    }
    if (s->s.mcp_pending) {
        s->s.mcp_pending = false;
        s->taken_lines = UINT64_C(1) << UAM_PPC_IRQ_MCP;
        machine_check(cpu, pc);
        return !s->s.checkstop;
    }
    if (s->s.trace_pending) {
        s->taken_lines = 0;
        enter(cpu, VEC_TRACE, pc, 0);
        return true;
    }
    if (!(s->s.msr & MSR_EE))
        return false;
    if (ext_pending(s)) {
        s->taken_lines = s->intlines;
        enter(cpu, VEC_EXT, pc, 0);
        return true;
    }
    if (s->s.dec_pending) {
        s->s.dec_pending = false;   /* taking it cancels the request */
        s->taken_lines = 0;
        enter(cpu, VEC_DEC, pc, 0);
        return true;
    }
    return false;
}

static uint64_t ppc_irq_lines(uam_cpu *cpu) { return ppc_st(cpu)->taken_lines; }

/* A sleeping processor (MSR[POW]) wakes by taking an exception: soft reset and machine
 * check always, the external interrupt and the decrementer while MSR[EE] is set. */
static bool ppc_irq_wakeup(uam_cpu *cpu)
{
    const ppc_state *s = ppc_st(cpu);
    if (ppc_booke(s))
        return ppc_booke_irq_wakeup(cpu);
    if (s->s.checkstop)
        return false;
    if (s->s.sreset_pending || s->s.mcp_pending)
        return true;
    return (s->s.msr & MSR_EE) && (ext_pending(s) || s->s.dec_pending);
}

static void ppc_irq_input(uam_cpu *cpu, unsigned line, int level)
{
    ppc_state *s = ppc_st(cpu);
    if (line < UAM_PPC_IRQ_INT_LINES) {
        if (level)
            s->intlines |= (uint8_t)(1u << line);
        else
            s->intlines &= (uint8_t)~(1u << line);
    } else if (line == UAM_PPC_IRQ_SRESET) {
        if (level && !s->sreset_level)
            s->s.sreset_pending = true;
        s->sreset_level = level;
    } else if (line == UAM_PPC_IRQ_MCP) {
        if (level && !s->mcp_level)
            s->s.mcp_pending = true;
        s->mcp_level = level;
    } else if (line == UAM_PPC_IRQ_CINT) {
        s->cint_level = level;
    }
}

/* ------------------------------------------------------------------------ */
/* Special purpose and segment registers                                     */
/* ------------------------------------------------------------------------ */

/* A BAT register by SPR number: &bat[n][0 upper / 1 lower], or NULL (every number, where
 * the model has none). */
static uint32_t *bat_reg(ppc_state *s, unsigned spr)
{
    unsigned k;
    if (!s->cfg.bat_pairs)
        return NULL;
    if (spr >= SPR_IBAT0U && spr <= SPR_DBAT3L)
        k = spr - SPR_IBAT0U;
    else if (spr >= SPR_IBAT4U && spr <= SPR_DBAT7L && s->cfg.bat_pairs == 8)
        k = spr - SPR_IBAT4U;
    else
        return NULL;
    unsigned base = spr >= SPR_IBAT4U ? 4 : 0;
    uint32_t (*bat)[2] = (k & 8) ? s->s.dbat : s->s.ibat;
    return &bat[base + ((k & 7) >> 1)][k & 1];
}

/* An SPR the architecture does not define: what the board maps in the hart's "spr"
 * space, else plain storage (supervisor) or illegal (problem state). */
uam_status ppc_impl_read(uam_cpu *cpu, unsigned spr, uint64_t *val)
{
    ppc_state *s = ppc_st(cpu);
    uint64_t v = 0;
    uam_status st = uam_cpu_reg_space_read(cpu, PPC_REG_SPACE_SPR, spr, &v);
    if (st != UAM_ERR_INVALID) {
        *val = ppc_reg_val(s, v);
        return st == UAM_OK ? UAM_OK : UAM_ERR_ILLEGAL;
    }
    if (s->s.msr & MSR_PR)
        return UAM_ERR_ILLEGAL;
    *val = s->impl_spr[spr & 1023];
    return UAM_OK;
}

uam_status ppc_impl_write(uam_cpu *cpu, unsigned spr, uint64_t v)
{
    ppc_state *s = ppc_st(cpu);
    uam_status st = uam_cpu_reg_space_write(cpu, PPC_REG_SPACE_SPR, spr, v);
    if (st != UAM_ERR_INVALID)
        return st == UAM_OK ? UAM_OK : UAM_ERR_ILLEGAL;
    if (s->s.msr & MSR_PR)
        return UAM_ERR_ILLEGAL;
    s->impl_spr[spr & 1023] = v;
    return UAM_OK;
}

static uam_status ppc_sysreg_read(uam_cpu *cpu, uint32_t id, uint64_t *val)
{
    ppc_state *s = ppc_st(cpu);
    if (id == PPC_SR_MSR) {
        *val = s->s.msr;
        return UAM_OK;
    }
    if (ppc_booke(s)) {
        uam_status st = ppc_booke_sysreg_read(cpu, id, val);
        if (st != UAM_ERR_INVALID)
            return st;
        switch (id) {   /* what Book E shares with the classic architecture */
        case SPR_SRR0:  *val = s->s.srr0; return UAM_OK;
        case SPR_SRR1:  *val = s->s.srr1; return UAM_OK;
        case SPR_SPRG0: case SPR_SPRG0 + 1: case SPR_SPRG0 + 2: case SPR_SPRG3:
            *val = s->s.sprg[id - SPR_SPRG0];
            return UAM_OK;
        case SPR_PVR:   *val = s->cfg.pvr; return UAM_OK;
        default:        return ppc_impl_read(cpu, id, val);
        }
    }
    if (id >= PPC_SR_SR0 && id < PPC_SR_SR0 + 16) {
        *val = s->s.sr[id - PPC_SR_SR0];
        return UAM_OK;
    }
    uint32_t *bat = bat_reg(s, id);
    if (bat) {
        *val = *bat;
        return UAM_OK;
    }
    switch (id) {
    case SPR_DSISR: *val = s->s.dsisr; break;
    case SPR_DAR:   *val = s->s.dar; break;
    case SPR_DEC:   *val = dec_now(cpu); break;
    case SPR_SDR1:  *val = s->s.sdr1; break;
    case SPR_SRR0:  *val = s->s.srr0; break;
    case SPR_SRR1:  *val = s->s.srr1; break;
    case SPR_SPRG0: case SPR_SPRG0 + 1: case SPR_SPRG0 + 2: case SPR_SPRG3:
        *val = s->s.sprg[id - SPR_SPRG0];
        break;
    case SPR_EAR:   *val = s->s.ear; break;
    case SPR_TBL_R: /* the whole time base, where a register holds it */
        *val = ppc_reg_val(s, tb_now(cpu));
        break;
    case SPR_TBL_W: *val = (uint32_t)tb_now(cpu); break;
    case SPR_TBU_R: case SPR_TBU_W: *val = (uint32_t)(tb_now(cpu) >> 32); break;
    case SPR_PVR:   *val = s->cfg.pvr; break;
    case SPR_PIR:   *val = (uint32_t)uam_cpu_arch_id(cpu); break;
    default:        return ppc_impl_read(cpu, id, val);
    }
    return UAM_OK;
}

/*
 * A write of segment register n (mtsr, mtsrin, a debugger's): an address-space switch.
 * On a hart whose caches are flushed, a full change, as for any value. On one whose
 * caches are kept (cpu->dtlb_scope, REDESIGN 18.2.3): only segment n's answers can change,
 * and only if the value does; BAT answers in segment n stay.
 */
static void sr_write(uam_cpu *cpu, unsigned n, uint32_t v)
{
    ppc_state *s = ppc_st(cpu);
    cpu->xlate_switches++;
    if (!cpu->dtlb_scope) {
        s->s.sr[n] = v;
        ppc_tlb_flush(s);
        uam_cpu_xlate_changed(cpu);
        return;
    }
    if (s->s.sr[n] == v)
        return;
    s->s.sr[n] = v;
    ppc_tlb_flush_segment(s, n);
    uam_cpu_xlate_changed_scopes(cpu, UINT64_C(1) << n);   /* scope n + 1: bit n */
}

/* The MSR an instruction of a 64-bit processor sets from v: with PR come EE, IR and DR
 * (problem state is never untranslated, nor closed to interrupts). */
static uint64_t ppc64_msr_guest(uint64_t v)
{
    return (v & MSR_PR) ? v | MSR_EE | MSR_IR | MSR_DR : v;
}

static uam_status ppc_sysreg_write(uam_cpu *cpu, uint32_t id, uint64_t v64)
{
    ppc_state *s = ppc_st(cpu);
    const uint64_t v = ppc_reg_val(s, v64);   /* a register's value ... */
    const uint32_t w = (uint32_t)v64;         /* ... and that of a 32-bit one */
    if (id == PPC_SR_MSR) {
        ppc_msr_write(cpu, ppc_is64(s) ? ppc64_msr_guest(v) : v);
        return UAM_OK;
    }
    if (ppc_booke(s)) {
        uam_status st = ppc_booke_sysreg_write(cpu, id, w);
        if (st != UAM_ERR_INVALID)
            return st;
        switch (id) {
        case SPR_SRR0:  s->s.srr0 = v; return UAM_OK;
        case SPR_SRR1:  s->s.srr1 = v; return UAM_OK;
        case SPR_SPRG0: case SPR_SPRG0 + 1: case SPR_SPRG0 + 2: case SPR_SPRG3:
            s->s.sprg[id - SPR_SPRG0] = v;
            return UAM_OK;
        case SPR_PVR:   return UAM_OK;
        default:        return ppc_impl_write(cpu, id, v);
        }
    }
    if (id >= PPC_SR_SR0 && id < PPC_SR_SR0 + 16) {
        sr_write(cpu, id - PPC_SR_SR0, w);
        return UAM_OK;
    }
    uint32_t *bat = bat_reg(s, id);
    if (bat) {
        *bat = w;
        ppc_tlb_flush(s);
        uam_cpu_xlate_changed(cpu);
        return UAM_OK;
    }
    switch (id) {
    case SPR_DSISR: s->s.dsisr = w; break;
    case SPR_DAR:   s->s.dar = v; break;
    case SPR_DEC:
        if (ppc_is64(s) && !(dec_now(cpu) >> 31) && (w >> 31)) {   /* its sign set by software: a request too */
            s->s.dec_pending = true;
            uam_cpu_request_exit(cpu);
        }
        dec_write(cpu, w);
        break;
    case SPR_SDR1:
        s->s.sdr1 = v;
        ppc_tlb_flush(s);
        uam_cpu_xlate_changed(cpu);
        break;
    case SPR_SRR0:  s->s.srr0 = v; break;
    case SPR_SRR1:  s->s.srr1 = v; break;
    case SPR_SPRG0: case SPR_SPRG0 + 1: case SPR_SPRG0 + 2: case SPR_SPRG3:
        s->s.sprg[id - SPR_SPRG0] = v;
        break;
    case SPR_EAR:   s->s.ear = w & 0x8000003Fu; break;
    case SPR_TBL_W: {
        uint64_t tb = (tb_now(cpu) & ~UINT64_C(0xFFFFFFFF)) | w;
        s->s.tb_bias = tb - ticks_now(cpu);
        break;
    }
    case SPR_TBU_W: {
        uint64_t tb = (tb_now(cpu) & UINT64_C(0xFFFFFFFF)) | ((uint64_t)w << 32);
        s->s.tb_bias = tb - ticks_now(cpu);
        break;
    }
    case SPR_TBL_R: case SPR_TBU_R:
        return UAM_ERR_ILLEGAL;      /* the user view of the time base is read only */
    case SPR_PVR: case SPR_PIR:
        break;                       /* read only */
    default:
        return ppc_impl_write(cpu, id, v);
    }
    return UAM_OK;
}

/* ------------------------------------------------------------------------ */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------ */

static uint64_t helper_rfi(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)a; (void)b; (void)c; (void)st;
    uam_cpu *cpu = env;
    ppc_state *s = ppc_st(cpu);
    if (ppc_booke(s))   /* Book E: SRR1 is the whole MSR */
        ppc_msr_write(cpu, s->s.srr1);
    else
        ppc_msr_write(cpu, (s->s.msr & ~ppc_srr1_mask(s)) | (s->s.srr1 & ppc_srr1_mask(s)));
    return s->s.srr0 & ~UINT64_C(3);
}

/* rfid: SRR1's bits but the interrupt's own (33-36, 42-47: MSR[POW] stays as it is); SF from
 * bit 0 or bit 1, HV stays 1, and ME comes back, as it does in hypervisor state. The next
 * instruction is SRR0's, its high half cleared where 32-bit mode begins. */
static uint64_t helper_rfid(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)a; (void)b; (void)c; (void)st;
    uam_cpu *cpu = env;
    ppc_state *s = ppc_st(cpu);
    const uint64_t v = s->s.srr1;
    ppc_msr_write(cpu, ppc64_msr_guest((s->s.msr & ~MSR_SRR1_MASK64) | (v & MSR_SRR1_MASK64)
                                       | (v << 1 & MSR_SF)));
    return ppc_ea_val(s, s->s.srr0) & ~UINT64_C(3);
}

static uint64_t helper_mfsrin(void *env, uint64_t rb, uint64_t b, uint64_t c, uam_status *st)
{
    (void)b; (void)c; (void)st;
    return ppc_st(env)->s.sr[(uint32_t)rb >> 28];
}

static uint64_t helper_mtsrin(void *env, uint64_t rs, uint64_t rb, uint64_t c, uam_status *st)
{
    (void)c; (void)st;
    sr_write(env, (uint32_t)rb >> 28, (uint32_t)rs);
    return 0;
}

/* tlbie / tlbia: on every hart of this machine (the 64-bit tlbia is ppc64_mmu.c's). */
static void tlb_invalidate(uam_cpu *cpu, bool all, uint64_t ea)
{
    uam_cpu *c = cpu;
    do {
        ppc_state *h = ppc_st(c);
        if (all) {
            ppc_tlb_flush(h);
            uam_cpu_xlate_changed(c);
        } else {
            ppc_tlb_flush_page(h, ea);
            uam_cpu_xlate_changed_page(c, ea);   /* page-table pages are 4 KiB; BATs stay */
        }
        c = ppc_next_hart(c);
    } while (c != cpu);
}

static uint64_t helper_tlbie(void *env, uint64_t rb, uint64_t b, uint64_t c, uam_status *st)
{
    (void)b; (void)c; (void)st;
    uam_cpu *cpu = env, *h = cpu;
    if (!ppc_is64(ppc_st(cpu))) {
        tlb_invalidate(cpu, false, rb);
        return 0;
    }
    do {
        ppc64_tlb_flush_va(h, rb);
        h = ppc_next_hart(h);
    } while (h != cpu);
    return 0;
}

static uint64_t helper_tlbia(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)a; (void)b; (void)c; (void)st;
    tlb_invalidate(env, true, 0);
    return 0;
}

/* lswx: XER[BC] bytes from EA into rD, rD+1, ... (wrapping), zero-filling the last
 * register. Loads everything before writing a register, so a fault is precise. */
static uint64_t helper_lswx(void *env, uint64_t ea, uint64_t regs, uint64_t c, uam_status *st)
{
    (void)c;
    uam_cpu *cpu = env;
    const ppc_state *s = ppc_st(cpu);
    const ppc_layout *l = s->lay;
    unsigned n = uam_cpu_reg_read(cpu, l->bc, 8) & 0x7F, rd = ((uint32_t)regs >> 10) & 31;
    uint32_t w[32] = { 0 };
    for (unsigned k = 0; k < n; k++) {
        uint64_t byte = 0;
        uam_status r = ppc_mem_rw(cpu, ppc_ea_val(s, ea + k), 1, false, &byte);
        if (r != UAM_OK) {
            *st = r;
            return 0;
        }
        w[k / 4] |= (uint32_t)byte << (24 - 8 * (k & 3));
    }
    for (unsigned k = 0; k < (n + 3) / 4; k++)
        uam_cpu_reg_write(cpu, ppc_gpr_off(l, (rd + k) & 31), l->reg_bits, w[k]);
    return 0;
}

static uint64_t helper_stswx(void *env, uint64_t ea, uint64_t regs, uint64_t c, uam_status *st)
{
    (void)c;
    uam_cpu *cpu = env;
    const ppc_state *s = ppc_st(cpu);
    const ppc_layout *l = s->lay;
    unsigned n = uam_cpu_reg_read(cpu, l->bc, 8) & 0x7F, rs = ((uint32_t)regs >> 10) & 31;
    for (unsigned k = 0; k < n; k++) {
        uint64_t byte = (uam_cpu_reg_read(cpu, ppc_gpr_off(l, (rs + k / 4) & 31), 32)
                         >> (24 - 8 * (k & 3))) & 0xFF;
        uam_status r = ppc_mem_rw(cpu, ppc_ea_val(s, ea + k), 1, true, &byte);
        if (r != UAM_OK) {
            *st = r;
            return 0;
        }
    }
    return 0;
}

static uint64_t helper_trace(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)a; (void)b; (void)c; (void)st;
    uam_cpu *cpu = env;
    ppc_st(cpu)->s.trace_pending = true;
    uam_cpu_request_exit(cpu);
    return 0;
}

#define RW (UAM_HELPER_READS_STATE | UAM_HELPER_WRITES_STATE)

/* `.accesses` (ir.h): lswx and stswx move up to 127 bytes, each one bus access: 127 (the
 * page table entry's write a translation makes to set a referenced or changed bit is the
 * walk's, UAM_ACC_WALK, which stalls nothing: ppc_mmu.c); mfdcr and mtdcr, what the board
 * maps in the hart's "dcr" register space, a bus of its own: 1. */
const uam_helper_desc ppc_helpers[PPC_HELPER__COUNT] = {
    [PPC_HELPER_RFI]    = { .name = "ppc_rfi", .n_args = 0, .result_width = 32, .effect = RW,
                            .fn = helper_rfi },
    [PPC_HELPER_FP]     = { .name = "ppc_fp", .n_args = 1, .arg_width = { 32 }, .result_width = 0,
                            .effect = RW | UAM_HELPER_MAY_FAULT, .fn = ppc_helper_fp },
    [PPC_HELPER_SP2DP]  = { .name = "ppc_sp2dp", .n_args = 1, .arg_width = { 32 }, .result_width = 64,
                            .effect = UAM_HELPER_PURE, .fn = ppc_helper_sp2dp },
    [PPC_HELPER_DP2SP]  = { .name = "ppc_dp2sp", .n_args = 1, .arg_width = { 64 }, .result_width = 32,
                            .effect = UAM_HELPER_PURE, .fn = ppc_helper_dp2sp },
    [PPC_HELPER_MFSRIN] = { .name = "ppc_mfsrin", .n_args = 1, .arg_width = { 32 }, .result_width = 32,
                            .effect = UAM_HELPER_READS_STATE, .fn = helper_mfsrin },
    [PPC_HELPER_MTSRIN] = { .name = "ppc_mtsrin", .n_args = 2, .arg_width = { 32, 32 }, .result_width = 0,
                            .effect = RW, .fn = helper_mtsrin },
    [PPC_HELPER_TLBIE]  = { .name = "ppc_tlbie", .n_args = 1, .arg_width = { 32 }, .result_width = 0,
                            .effect = RW, .fn = helper_tlbie },
    [PPC_HELPER_TLBIA]  = { .name = "ppc_tlbia", .n_args = 0, .result_width = 0, .effect = RW,
                            .fn = helper_tlbia },
    [PPC_HELPER_LSWX]   = { .name = "ppc_lswx", .n_args = 2, .arg_width = { 32, 32 }, .result_width = 0,
                            .effect = RW | UAM_HELPER_MAY_FAULT, .fn = helper_lswx, .accesses = 127 },
    [PPC_HELPER_STSWX]  = { .name = "ppc_stswx", .n_args = 2, .arg_width = { 32, 32 }, .result_width = 0,
                            .effect = RW | UAM_HELPER_MAY_FAULT, .fn = helper_stswx, .accesses = 127 },
    [PPC_HELPER_TRACE]  = { .name = "ppc_trace", .n_args = 0, .result_width = 0, .effect = RW,
                            .fn = helper_trace },
    [PPC_HELPER_RFCI]   = { .name = "ppc_rfci", .n_args = 0, .result_width = 32, .effect = RW,
                            .fn = ppc_helper_rfci },
    [PPC_HELPER_RFMCI]  = { .name = "ppc_rfmci", .n_args = 0, .result_width = 32, .effect = RW,
                            .fn = ppc_helper_rfmci },
    [PPC_HELPER_RFDI]   = { .name = "ppc_rfdi", .n_args = 0, .result_width = 32, .effect = RW,
                            .fn = ppc_helper_rfdi },
    [PPC_HELPER_TLBWE]  = { .name = "ppc_tlbwe", .n_args = 1, .arg_width = { 32 }, .result_width = 0,
                            .effect = RW | UAM_HELPER_MAY_FAULT, .fn = ppc_helper_tlbwe },
    [PPC_HELPER_TLBRE]  = { .name = "ppc_tlbre", .n_args = 1, .arg_width = { 32 }, .result_width = 0,
                            .effect = RW | UAM_HELPER_MAY_FAULT, .fn = ppc_helper_tlbre },
    [PPC_HELPER_TLBSX]  = { .name = "ppc_tlbsx", .n_args = 2, .arg_width = { 32, 32 }, .result_width = 0,
                            .effect = RW | UAM_HELPER_MAY_FAULT, .fn = ppc_helper_tlbsx },
    [PPC_HELPER_TLBIVAX] = { .name = "ppc_tlbivax", .n_args = 1, .arg_width = { 32 }, .result_width = 0,
                             .effect = RW, .fn = ppc_helper_tlbivax },
    [PPC_HELPER_MFDCR]  = { .name = "ppc_mfdcr", .n_args = 1, .arg_width = { 32 }, .result_width = 32,
                            .effect = RW | UAM_HELPER_MAY_FAULT, .fn = ppc_helper_mfdcr, .accesses = 1 },
    [PPC_HELPER_MTDCR]  = { .name = "ppc_mtdcr", .n_args = 2, .arg_width = { 32, 32 }, .result_width = 0,
                            .effect = RW | UAM_HELPER_MAY_FAULT, .fn = ppc_helper_mtdcr, .accesses = 1 },
    [PPC_HELPER_VEC]    = { .name = "ppc_vec", .n_args = 1, .arg_width = { 32 }, .result_width = 0,
                            .effect = RW, .fn = ppc_helper_vec },
};

/*
 * The 64-bit descriptor's: effective addresses 64 bits wide, rfid in rfi's place, and none
 * of what its lifter never calls (the segment registers, Book E).
 */
const uam_helper_desc ppc64_helpers[PPC_HELPER__COUNT] = {
    [PPC_HELPER_RFI]    = { .name = "ppc_rfid", .n_args = 0, .result_width = 64, .effect = RW,
                            .fn = helper_rfid },
    [PPC_HELPER_FP]     = { .name = "ppc_fp", .n_args = 1, .arg_width = { 32 }, .result_width = 0,
                            .effect = RW | UAM_HELPER_MAY_FAULT, .fn = ppc_helper_fp },
    [PPC_HELPER_SP2DP]  = { .name = "ppc_sp2dp", .n_args = 1, .arg_width = { 32 }, .result_width = 64,
                            .effect = UAM_HELPER_PURE, .fn = ppc_helper_sp2dp },
    [PPC_HELPER_DP2SP]  = { .name = "ppc_dp2sp", .n_args = 1, .arg_width = { 64 }, .result_width = 32,
                            .effect = UAM_HELPER_PURE, .fn = ppc_helper_dp2sp },
    [PPC_HELPER_TLBIE]  = { .name = "ppc_tlbie", .n_args = 1, .arg_width = { 64 }, .result_width = 0,
                            .effect = RW, .fn = helper_tlbie },
    [PPC_HELPER_SLBMTE] = { .name = "ppc_slbmte", .n_args = 2, .arg_width = { 64, 64 }, .result_width = 0,
                            .effect = RW, .fn = ppc64_helper_slbmte },
    [PPC_HELPER_SLBMF]  = { .name = "ppc_slbmf", .n_args = 2, .arg_width = { 64, 8 }, .result_width = 64,
                            .effect = RW, .fn = ppc64_helper_slbmf },
    [PPC_HELPER_SLBIE]  = { .name = "ppc_slbie", .n_args = 2, .arg_width = { 64, 8 }, .result_width = 0,
                            .effect = RW, .fn = ppc64_helper_slbie },
    [PPC_HELPER_LSWX]   = { .name = "ppc_lswx", .n_args = 2, .arg_width = { 64, 32 }, .result_width = 0,
                            .effect = RW | UAM_HELPER_MAY_FAULT, .fn = helper_lswx, .accesses = 127 },
    [PPC_HELPER_STSWX]  = { .name = "ppc_stswx", .n_args = 2, .arg_width = { 64, 32 }, .result_width = 0,
                            .effect = RW | UAM_HELPER_MAY_FAULT, .fn = helper_stswx, .accesses = 127 },
    [PPC_HELPER_TRACE]  = { .name = "ppc_trace", .n_args = 0, .result_width = 0, .effect = RW,
                            .fn = helper_trace },
    [PPC_HELPER_VEC]    = { .name = "ppc_vec", .n_args = 1, .arg_width = { 32 }, .result_width = 0,
                            .effect = RW, .fn = ppc_helper_vec },
};

/* ------------------------------------------------------------------------ */
/* Lifecycle                                                                 */
/* ------------------------------------------------------------------------ */

/* A hart of the descriptor whose layout is `lay`, its CPU model `cfg` until the board
 * chooses one. */
static uam_status init_hart(uam_cpu *cpu, const ppc_layout *lay, const uam_ppc_config *cfg)
{
    ppc_state *s = calloc(1, sizeof(ppc_state));
    if (!s)
        return UAM_ERR_NOMEM;
    cpu->isa_state = s;
    s->lay = lay;
    s->cfg = *cfg;
    ppc_xmode_update(cpu);
    s->cpu = cpu;
    if (lay->reg_bits == 64 && !(s->m64 = ppc64_mmu_new())) {
        free(s);
        cpu->isa_state = NULL;
        return UAM_ERR_NOMEM;
    }
    uam_timer_init(&s->dec_timer, dec_fire, cpu);
    uam_timer_init(&s->fit_timer, ppc_booke_timer_fire, cpu);
    uam_timer_init(&s->wdt_timer, ppc_booke_timer_fire, cpu);
    ppc_tlb_flush(s);
    /* The hart's inputs: int0 .. int7 (wired-OR into the external interrupt), the soft
     * reset and machine-check pins; on the 32-bit descriptor Book E's critical input. */
    uam_brick *b = uam_cpu_brick(cpu);
    uam_line_ins(b, "int", uam_cpu_irq_sink, uam_cpu_hart(cpu), UAM_PPC_IRQ_INT(0), UAM_PPC_IRQ_INT_LINES);
    uam_line_in(b, "sreset", uam_cpu_irq_sink, uam_cpu_hart(cpu), UAM_PPC_IRQ_SRESET);
    uam_line_in(b, "mcp", uam_cpu_irq_sink, uam_cpu_hart(cpu), UAM_PPC_IRQ_MCP);
    if (lay->reg_bits == 64)
        return UAM_OK;
    uam_line_in(b, "cint", uam_cpu_irq_sink, uam_cpu_hart(cpu), UAM_PPC_IRQ_CINT);
    /* Its ports (Book E): another TLB interface, and the watchdog's three resets. */
    uam_ppc_need_tlb(b, "tlb", &s->tlb_port, 0);
    uam_port_need_notify(b, "reset-core", &s->wdt_reset[0], 0);
    uam_port_need_notify(b, "reset-chip", &s->wdt_reset[1], 0);
    uam_port_need_notify(b, "reset-system", &s->wdt_reset[2], 0);
    return UAM_OK;
}

static uam_status ppc_init(uam_cpu *cpu) { return init_hart(cpu, &ppc_layout32, &uam_ppc_ref); }
static uam_status ppc64_init(uam_cpu *cpu) { return init_hart(cpu, &ppc_layout64, &uam_ppc64_ref); }
static uam_status ppc32v_init(uam_cpu *cpu) { return init_hart(cpu, &ppc_layout32v, &uam_ppc_vec_ref); }

static void ppc_fini(uam_cpu *cpu)
{
    ppc_state *s = ppc_st(cpu);
    if (cpu->clock) {
        uam_clock_cancel(cpu->clock, &s->dec_timer);
        uam_clock_cancel(cpu->clock, &s->fit_timer);
        uam_clock_cancel(cpu->clock, &s->wdt_timer);
    }
    free(s->m64);
    free(s);
    cpu->isa_state = NULL;
}

/* The code key: PPC_KEY_FPTRAP while the FPSCR enables an exception (VE, OE, UE, ZE, XE:
 * its float forms are lifted to the helper then). A change requests an exit, as one of
 * priv does. */
void ppc_update_code_key(uam_cpu *cpu)
{
    const uint64_t k = (uam_cpu_reg_read(cpu, ppc_st(cpu)->lay->fpscr, 32) & 0xF8u) ? PPC_KEY_FPTRAP : 0;
    if (k != cpu->code_key) {
        cpu->code_key = k;
        uam_cpu_request_exit(cpu);
    }
}

/* Registers written from outside the guest (uam_isa.regs_written): the MSR's bits in
 * cpu->priv and the FPSCR's enables, as the guest's writes keep them. */
static void ppc_regs_written(uam_cpu *cpu)
{
    ppc_state *s = ppc_st(cpu);
    const unsigned priv = ppc_booke(s) ? ppc_booke_priv(s) : priv_of(s->s.msr);
    if (priv != cpu->priv) {
        cpu->priv = priv;
        uam_cpu_request_exit(cpu);
    }
    ppc_update_code_key(cpu);
}

static void ppc_reset(uam_cpu *cpu, uint64_t entry)
{
    ppc_state *s = ppc_st(cpu);
    if (cpu->clock)
        uam_clock_cancel(cpu->clock, &s->dec_timer);
    memset(&s->s, 0, sizeof(s->s));
    memset(s->impl_spr, 0, sizeof(s->impl_spr));
    s->hfault = PPC_HF_NONE;
    ppc_xmode_update(cpu);
    if (s->m64)
        ppc64_slb_clear(s->m64);
    ppc_tlb_flush(s);
    for (size_t i = 0; i < cpu->regfile_size; i++)
        cpu->regfile[i] = 0;
    ppc_update_code_key(cpu);   /* the FPSCR is 0 */
    /* The time base starts at zero; the decrementer at -1, so that it raises
     * nothing until software writes it. */
    if (cpu->clock)
        s->s.tb_bias = (uint64_t)0 - ticks_now(cpu);
    if (ppc_booke(s)) {
        ppc_booke_reset(cpu);       /* MSR 0, the boot page mapped, timers stopped */
        cpu->priv = ppc_booke_priv(s);
    } else {
        if (cpu->clock) {
            uam_clock_cancel(cpu->clock, &s->fit_timer);
            uam_clock_cancel(cpu->clock, &s->wdt_timer);
        }
        s->s.msr = ppc_is64(s) ? MSR_SF | MSR_HV : s->cfg.reset_ip ? MSR_IP : 0;
        s->s.dec_next = UINT64_MAX;     /* nothing to catch up on */
        dec_write(cpu, 0xFFFFFFFFu);
        cpu->priv = priv_of(s->s.msr);
    }
    uam_cpu_xlate_changed(cpu);
    cpu->pc = entry;
    cpu->waiting = false;
    cpu->resv.valid = false;
}

static uint32_t cr_value(uam_cpu *cpu)
{
    const ppc_layout *l = ppc_st(cpu)->lay;
    uint32_t cr = 0;
    for (unsigned f = 0; f < 8; f++)
        cr |= (uint32_t)(uam_cpu_reg_read(cpu, ppc_cr_off(l, f), 8) & 0xF) << (28 - 4 * f);
    return cr;
}

static uint32_t xer_value(uam_cpu *cpu)
{
    const ppc_layout *l = ppc_st(cpu)->lay;
    return (uint32_t)(uam_cpu_reg_read(cpu, l->so, 8) & 1) << 31
         | (uint32_t)(uam_cpu_reg_read(cpu, l->ov, 8) & 1) << 30
         | (uint32_t)(uam_cpu_reg_read(cpu, l->ca, 8) & 1) << 29
         | (uint32_t)(uam_cpu_reg_read(cpu, l->bc, 8) & 0x7F);
}

static void ppc_dump_state(uam_cpu *cpu, FILE *out)
{
    ppc_state *s = ppc_st(cpu);
    const ppc_layout *l = s->lay;
    const int d = (int)l->reg_bits / 4;   /* hex digits of a register */
    fprintf(out, "pc=%0*llx icount=%llu msr=%0*llx %s\n", d, (unsigned long long)cpu->pc,
            (unsigned long long)cpu->icount, d, (unsigned long long)s->s.msr,
            (s->s.msr & MSR_PR) ? "problem" : "supervisor");
    for (unsigned i = 0; i < 32; i++)
        fprintf(out, "r%-2u=%0*llx%s", i, d,
                (unsigned long long)uam_cpu_reg_read(cpu, ppc_gpr_off(l, i), l->reg_bits),
                (i % 4 == 3) ? "\n" : "  ");
    fprintf(out, "cr=%08x lr=%0*llx ctr=%0*llx xer=%08x fpscr=%08llx\n", cr_value(cpu),
            d, (unsigned long long)uam_cpu_reg_read(cpu, l->lr, l->reg_bits),
            d, (unsigned long long)uam_cpu_reg_read(cpu, l->ctr, l->reg_bits), xer_value(cpu),
            (unsigned long long)uam_cpu_reg_read(cpu, l->fpscr, 32));
    if (ppc_booke(s)) {
        ppc_booke_dump(cpu, out);
        return;
    }
    fprintf(out, "srr0=%0*llx srr1=%0*llx dar=%0*llx dsisr=%08x dec=%08x tb=%016llx sdr1=%0*llx\n",
            d, (unsigned long long)s->s.srr0, d, (unsigned long long)s->s.srr1,
            d, (unsigned long long)s->s.dar, s->s.dsisr, dec_now(cpu),
            (unsigned long long)tb_now(cpu), d, (unsigned long long)s->s.sdr1);
    if (s->m64)
        ppc64_mmu_dump(s, out);
    if (s->cfg.altivec)
        ppc_vec_dump(cpu, out);
}

/* ------------------------------------------------------------------------ */
/* Snapshots                                                                 */
/* ------------------------------------------------------------------------ */

/* A register as wide as a GPR: 4 bytes of the record on a 32-bit descriptor, 8 on a 64-bit
 * one. A restore cannot mix the two: the register file's size, checked before, differs. */
static void put_reg(uam_state_writer *w, const ppc_state *s, uint64_t v)
{
    if (s->lay->reg_bits == 32)
        uam_state_put_u32(w, (uint32_t)v);
    else
        uam_state_put_u64(w, v);
}

static uint64_t get_reg(uam_state_reader *r, const ppc_state *s)
{
    return s->lay->reg_bits == 32 ? uam_state_get_u32(r) : uam_state_get_u64(r);
}

/* The 64-bit descriptor's record has the model's extras, vector facility and page sizes and
 * the SLB, and neither BATs, segment registers nor the Book E part. */
static void ppc_save(uam_cpu *cpu, uam_state_writer *w)
{
    const ppc_state *s = ppc_st(cpu);
    const ppc_sys *y = &s->s;
    uam_state_put_u32(w, s->cfg.pvr);
    uam_state_put_u32(w, s->cfg.model);
    uam_state_put_u32(w, ppc_is64(s) ? s->cfg.extras : s->cfg.bat_pairs);
    if (ppc_is64(s)) {
        uam_state_put_u32(w, s->cfg.altivec);
        uam_state_put_u32(w, s->cfg.slb_entries);
        uam_state_put_u32(w, four(s->cfg.large_pages));
        uam_state_put_u32(w, four(s->cfg.large_pte_lp));
        ppc64_mmu_save(s, w);
    }
    uam_state_put_u8(w, s->intlines);
    uam_state_put_bool(w, s->sreset_level);
    uam_state_put_bool(w, s->mcp_level);
    put_reg(w, s, y->msr);
    put_reg(w, s, y->srr0);
    put_reg(w, s, y->srr1);
    put_reg(w, s, y->dar);
    uam_state_put_u32(w, y->dsisr);
    uam_state_put_u32(w, y->ear);
    put_reg(w, s, y->sdr1);
    for (unsigned n = 0; n < 4; n++)
        put_reg(w, s, y->sprg[n]);
    uam_state_put_u32(w, y->dec);
    if (!ppc_is64(s)) {
        for (unsigned n = 0; n < 8; n++)
            for (unsigned k = 0; k < 2; k++) {
                uam_state_put_u32(w, y->ibat[n][k]);
                uam_state_put_u32(w, y->dbat[n][k]);
            }
        for (unsigned n = 0; n < 16; n++)
            uam_state_put_u32(w, y->sr[n]);
    }
    uam_state_put_u64(w, y->tb_bias);
    uam_state_put_u64(w, y->dec_ticks);
    uam_state_put_u64(w, y->dec_next);
    uam_state_put_bool(w, y->dec_pending);
    uam_state_put_bool(w, y->sreset_pending);
    uam_state_put_bool(w, y->mcp_pending);
    uam_state_put_bool(w, y->trace_pending);
    uam_state_put_bool(w, y->checkstop);
    for (unsigned n = 0; n < 1024; n++)
        put_reg(w, s, s->impl_spr[n]);
    uam_state_put_timer(w, &s->dec_timer);
    if (!ppc_is64(s))
        ppc_booke_save(cpu, w);
}

static void ppc_restore(uam_cpu *cpu, uam_state_reader *r)
{
    ppc_state *s = ppc_st(cpu);
    ppc_sys *y = &s->s;
    uam_state_expect_u32(r, s->cfg.pvr, "PowerPC PVR");
    uam_state_expect_u32(r, s->cfg.model, "PowerPC model");
    if (ppc_is64(s)) {
        uam_state_expect_u32(r, s->cfg.extras, "PowerPC extra instructions");
        uam_state_expect_u32(r, s->cfg.altivec, "PowerPC vector facility");
        uam_state_expect_u32(r, s->cfg.slb_entries, "PowerPC SLB entries");
        uam_state_expect_u32(r, four(s->cfg.large_pages), "PowerPC large page sizes");
        uam_state_expect_u32(r, four(s->cfg.large_pte_lp), "PowerPC large page encodings");
        ppc64_mmu_restore(s, r);
    } else
        uam_state_expect_u32(r, s->cfg.bat_pairs, "PowerPC BAT pairs");
    s->intlines = uam_state_get_u8(r);
    s->sreset_level = uam_state_get_bool(r);
    s->mcp_level = uam_state_get_bool(r);
    y->msr = get_reg(r, s);
    y->srr0 = get_reg(r, s);
    y->srr1 = get_reg(r, s);
    y->dar = get_reg(r, s);
    y->dsisr = uam_state_get_u32(r);
    y->ear = uam_state_get_u32(r);
    y->sdr1 = get_reg(r, s);
    for (unsigned n = 0; n < 4; n++)
        y->sprg[n] = get_reg(r, s);
    y->dec = uam_state_get_u32(r);
    if (!ppc_is64(s)) {
        for (unsigned n = 0; n < 8; n++)
            for (unsigned k = 0; k < 2; k++) {
                y->ibat[n][k] = uam_state_get_u32(r);
                y->dbat[n][k] = uam_state_get_u32(r);
            }
        for (unsigned n = 0; n < 16; n++)
            y->sr[n] = uam_state_get_u32(r);
    }
    y->tb_bias = uam_state_get_u64(r);
    y->dec_ticks = uam_state_get_u64(r);
    y->dec_next = uam_state_get_u64(r);
    y->dec_pending = uam_state_get_bool(r);
    y->sreset_pending = uam_state_get_bool(r);
    y->mcp_pending = uam_state_get_bool(r);
    y->trace_pending = uam_state_get_bool(r);
    y->checkstop = uam_state_get_bool(r);
    for (unsigned n = 0; n < 1024; n++)
        s->impl_spr[n] = get_reg(r, s);
    uam_state_get_timer(r, &s->dec_timer);
    if (!ppc_is64(s))
        ppc_booke_restore(cpu, r);
    s->hfault = PPC_HF_NONE;
    ppc_tlb_flush(s);
    cpu->priv = ppc_booke(s) ? ppc_booke_priv(s) : priv_of(y->msr);
    ppc_update_code_key(cpu);   /* the FPSCR's enables (the register file is restored first) */
}

/* ------------------------------------------------------------------------ */
/* Debugger view (gdb: powerpc:common[64], registers numbered as gdb's rs6000 port) */
/* ------------------------------------------------------------------------ */

/* r0-r31 (0-31), f0-f31 (32-63), pc msr cr lr ctr xer (64-69), fpscr (70). */

#define GDB_R(n) "<reg name=\"r" #n "\" bitsize=\"32\" type=\"uint32\" regnum=\"" #n "\"/>"
#define GDB_F(n, num) "<reg name=\"f" #n "\" bitsize=\"64\" type=\"ieee_double\" regnum=\"" #num "\"/>"
static const char ppc_target_xml[] =
    "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\">"
    "<target><architecture>powerpc:common</architecture>"
    "<feature name=\"org.gnu.gdb.power.core\">"
    GDB_R(0) GDB_R(1) GDB_R(2) GDB_R(3) GDB_R(4) GDB_R(5) GDB_R(6) GDB_R(7)
    GDB_R(8) GDB_R(9) GDB_R(10) GDB_R(11) GDB_R(12) GDB_R(13) GDB_R(14) GDB_R(15)
    GDB_R(16) GDB_R(17) GDB_R(18) GDB_R(19) GDB_R(20) GDB_R(21) GDB_R(22) GDB_R(23)
    GDB_R(24) GDB_R(25) GDB_R(26) GDB_R(27) GDB_R(28) GDB_R(29) GDB_R(30) GDB_R(31)
    "<reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\" regnum=\"64\"/>"
    "<reg name=\"msr\" bitsize=\"32\" type=\"uint32\" regnum=\"65\"/>"
    "<reg name=\"cr\" bitsize=\"32\" type=\"uint32\" regnum=\"66\"/>"
    "<reg name=\"lr\" bitsize=\"32\" type=\"code_ptr\" regnum=\"67\"/>"
    "<reg name=\"ctr\" bitsize=\"32\" type=\"uint32\" regnum=\"68\"/>"
    "<reg name=\"xer\" bitsize=\"32\" type=\"uint32\" regnum=\"69\"/>"
    "</feature><feature name=\"org.gnu.gdb.power.fpu\">"
    GDB_F(0, 32) GDB_F(1, 33) GDB_F(2, 34) GDB_F(3, 35) GDB_F(4, 36) GDB_F(5, 37)
    GDB_F(6, 38) GDB_F(7, 39) GDB_F(8, 40) GDB_F(9, 41) GDB_F(10, 42) GDB_F(11, 43)
    GDB_F(12, 44) GDB_F(13, 45) GDB_F(14, 46) GDB_F(15, 47) GDB_F(16, 48) GDB_F(17, 49)
    GDB_F(18, 50) GDB_F(19, 51) GDB_F(20, 52) GDB_F(21, 53) GDB_F(22, 54) GDB_F(23, 55)
    GDB_F(24, 56) GDB_F(25, 57) GDB_F(26, 58) GDB_F(27, 59) GDB_F(28, 60) GDB_F(29, 61)
    GDB_F(30, 62) GDB_F(31, 63)
    "<reg name=\"fpscr\" bitsize=\"32\" group=\"float\" regnum=\"70\"/>"
    "</feature></target>";
#undef GDB_R
#undef GDB_F

static const uint8_t ppc_gdb_sizes[PPC_GDB_NREGS] = {
    4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4,
    8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
    4, 4, 4, 4, 4, 4, 4,
};

bool ppc_gdb_read(uam_cpu *cpu, unsigned n, uint64_t *v)
{
    const ppc_state *s = ppc_st(cpu);
    const ppc_layout *l = s->lay;
    if (n < 32)       *v = uam_cpu_reg_read(cpu, ppc_gpr_off(l, n), l->reg_bits);
    else if (n < 64)  *v = uam_cpu_reg_read(cpu, ppc_fpr_off(l, n - 32), 64);
    else if (n == 64) *v = ppc_reg_val(s, cpu->pc);
    else if (n == 65) *v = s->s.msr;
    else if (n == 66) *v = cr_value(cpu);
    else if (n == 67) *v = uam_cpu_reg_read(cpu, l->lr, l->reg_bits);
    else if (n == 68) *v = uam_cpu_reg_read(cpu, l->ctr, l->reg_bits);
    else if (n == 69) *v = xer_value(cpu);
    else if (n == 70) *v = uam_cpu_reg_read(cpu, l->fpscr, 32);
    else return false;
    return true;
}

bool ppc_gdb_write(uam_cpu *cpu, unsigned n, uint64_t v)
{
    const ppc_state *s = ppc_st(cpu);
    const ppc_layout *l = s->lay;
    if (n < 32)       uam_cpu_reg_write(cpu, ppc_gpr_off(l, n), l->reg_bits, v);
    else if (n < 64)  uam_cpu_reg_write(cpu, ppc_fpr_off(l, n - 32), 64, v);
    else if (n == 64) cpu->pc = ppc_reg_val(s, v) & ~UINT64_C(3);
    else if (n == 65) ppc_msr_write(cpu, ppc_reg_val(s, v));
    else if (n == 66) {
        for (unsigned f = 0; f < 8; f++)
            uam_cpu_reg_write(cpu, ppc_cr_off(l, f), 8, (v >> (28 - 4 * f)) & 0xF);
    } else if (n == 67) uam_cpu_reg_write(cpu, l->lr, l->reg_bits, v);
    else if (n == 68) uam_cpu_reg_write(cpu, l->ctr, l->reg_bits, v);
    else if (n == 69) {
        uam_cpu_reg_write(cpu, l->so, 8, (v >> 31) & 1);
        uam_cpu_reg_write(cpu, l->ov, 8, (v >> 30) & 1);
        uam_cpu_reg_write(cpu, l->ca, 8, (v >> 29) & 1);
        uam_cpu_reg_write(cpu, l->bc, 8, v & 0x7F);
    } else if (n == 70) {
        uam_cpu_reg_write(cpu, l->fpscr, 32, v);   /* the key: ppc_regs_written */
    } else return false;
    return true;
}

static const uam_gdb_arch ppc_gdb = {
    .target_xml = ppc_target_xml,
    .n_regs = PPC_GDB_NREGS,
    .reg_bytes = 4,
    .read_reg = ppc_gdb_read,
    .write_reg = ppc_gdb_write,
    .reg_sizes = ppc_gdb_sizes,
};

/* ------------------------------------------------------------------------ */
/* Descriptor                                                                */
/* ------------------------------------------------------------------------ */

/* The register spaces a board serves (uam_hart_reg_space): implementation SPRs ("spr",
 * SPR n at 4 * n) and, on Book E, device control registers ("dcr", DCR n at 4 * n). */
static const uam_isa_reg_space ppc_reg_spaces[] = {
    [PPC_REG_SPACE_SPR] = { "spr", 4 },
    [PPC_REG_SPACE_DCR] = { "dcr", 4 },
};

/* The 64-bit descriptor's: an SPR is 8 bytes, SPR n at 8 * n. */
static const uam_isa_reg_space ppc64_reg_spaces[] = {
    [PPC_REG_SPACE_SPR] = { "spr", 8 },
};

/* A system register op's accesses (isa.h, sysreg_accesses; REDESIGN 23.18): an SPR (an id
 * below 1024: MSR's and the segment registers' are above) that neither model serves itself
 * is read or written in the hart's "spr" space (ppc_impl_read, ppc_impl_write), one access;
 * every SPR is counted so, the architected ones too: a bound, kept with the models' tables
 * rather than beside them. */
static uint32_t ppc_sysreg_accesses(const uam_cpu *cpu, uint32_t id, bool write)
{
    (void)cpu;
    (void)write;
    return id < 1024 ? 1 : 0;
}

/* Problem state (MSR[PR]) is the user state. */
static unsigned ppc_access_state(const uam_cpu *cpu)
{
    const ppc_state *s = cpu->isa_state;
    return (s->s.msr & MSR_PR) ? UAM_ACC_USER : 0;
}

static unsigned ppc_view_privs(const uam_cpu *cpu)
{
    const ppc_state *s = cpu->isa_state;
    return UAM_DMA_VIEW_USER | (ppc_booke(s) ? UAM_PPC_VIEW_DS : 0);
}

const uam_isa uam_isa_ppc32 = {
    .name           = "ppc32",
    .addr_width     = 32,
    .byte_order = UAM_ORDER_BIG,
    .regfile_size   = PPC_REGFILE_SIZE,
    .regs           = ppc_regs,
    .n_regs         = UAM_ARRAY_LEN(ppc_regs) - PPC_NREGS_VEC,
    .helpers        = { ppc_helpers, PPC_HELPER__COUNT },
    .init           = ppc_init,
    .fini           = ppc_fini,
    .reset          = ppc_reset,
    .lift           = ppc_lift,
    .take_exception = ppc_take_exception,
    .call_of        = ppc_call_of,
    .irq_take       = ppc_irq_take,
    .irq_wakeup     = ppc_irq_wakeup,
    .irq_input      = ppc_irq_input,
    .sysreg_read    = ppc_sysreg_read,
    .sysreg_write   = ppc_sysreg_write,
    .translate      = ppc_translate,
    .xlate_class    = ppc_xlate_class,
    .view           = ppc_view,
    .view_privs     = ppc_view_privs,
    .keeps_scopes   = ppc_keeps_scopes,
    .gdb            = &ppc_gdb,
    .dump_state     = ppc_dump_state,
    .regs_written   = ppc_regs_written,
    .save           = ppc_save,
    .restore        = ppc_restore,
    .irq_lines      = ppc_irq_lines,
    .access_state   = ppc_access_state,
    .reg_spaces     = ppc_reg_spaces,
    .n_reg_spaces   = UAM_ARRAY_LEN(ppc_reg_spaces),
    .profiles       = UAM_PROFILE_F,
    .fp_arch        = &uam_fp_ppc,
    .fp_fold        = ppc_fp_fold,
    .sysreg_accesses = ppc_sysreg_accesses,
    .widest_access  = 4,   /* an SPR's or a DCR's register (isa.h) */
};

/* The same with the vector facility (classic models only). */
const uam_isa uam_isa_ppc32v = {
    .name           = "ppc32v",
    .addr_width     = 32,
    .byte_order = UAM_ORDER_BIG,
    .regfile_size   = PPCV_REGFILE_SIZE,
    .regs           = ppc_regs,
    .n_regs         = UAM_ARRAY_LEN(ppc_regs),
    .helpers        = { ppc_helpers, PPC_HELPER__COUNT },
    .init           = ppc32v_init,
    .fini           = ppc_fini,
    .reset          = ppc_reset,
    .lift           = ppc_lift,
    .take_exception = ppc_take_exception,
    .call_of        = ppc_call_of,
    .irq_take       = ppc_irq_take,
    .irq_wakeup     = ppc_irq_wakeup,
    .irq_input      = ppc_irq_input,
    .sysreg_read    = ppc_sysreg_read,
    .sysreg_write   = ppc_sysreg_write,
    .translate      = ppc_translate,
    .xlate_class    = ppc_xlate_class,
    .view           = ppc_view,
    .view_privs     = ppc_view_privs,
    .keeps_scopes   = ppc_keeps_scopes,
    .gdb            = &ppc_vec_gdb,
    .dump_state     = ppc_dump_state,
    .regs_written   = ppc_regs_written,
    .save           = ppc_save,
    .restore        = ppc_restore,
    .irq_lines      = ppc_irq_lines,
    .access_state   = ppc_access_state,
    .reg_spaces     = ppc_reg_spaces,
    .n_reg_spaces   = UAM_ARRAY_LEN(ppc_reg_spaces),
    .profiles       = UAM_PROFILE_F | UAM_PROFILE_V,
    .fp_arch        = &uam_fp_ppc,
    .fp_fold        = ppc_fp_fold,
    .sysreg_accesses = ppc_sysreg_accesses,
    .widest_access  = 4,   /* an SPR's or a DCR's register (isa.h) */
};

const uam_isa uam_isa_ppc64 = {
    .name           = "ppc64",
    .addr_width     = 64,
    .byte_order = UAM_ORDER_BIG,
    .regfile_size   = PPC64_REGFILE_SIZE,
    .regs           = ppc64_regs,
    .n_regs         = UAM_ARRAY_LEN(ppc64_regs),
    .helpers        = { ppc64_helpers, PPC_HELPER__COUNT },
    .init           = ppc64_init,
    .fini           = ppc_fini,
    .reset          = ppc_reset,
    .lift           = ppc_lift,
    .take_exception = ppc_take_exception,
    .call_of        = ppc_call_of,
    .irq_take       = ppc_irq_take,
    .irq_wakeup     = ppc_irq_wakeup,
    .irq_input      = ppc_irq_input,
    .sysreg_read    = ppc_sysreg_read,
    .sysreg_write   = ppc_sysreg_write,
    .translate      = ppc_translate,
    .xlate_class    = ppc_xlate_class,
    .view           = ppc_view,
    .view_privs     = ppc_view_privs,
    .keeps_scopes   = ppc_keeps_scopes,
    .gdb            = &ppc64_vec_gdb,
    .dump_state     = ppc_dump_state,
    .regs_written   = ppc_regs_written,
    .save           = ppc_save,
    .restore        = ppc_restore,
    .irq_lines      = ppc_irq_lines,
    .access_state   = ppc_access_state,
    .reg_spaces     = ppc64_reg_spaces,
    .n_reg_spaces   = UAM_ARRAY_LEN(ppc64_reg_spaces),
    .profiles       = UAM_PROFILE_F | UAM_PROFILE_V,
    .fp_arch        = &uam_fp_ppc,
    .fp_fold        = ppc_fp_fold,
    .sysreg_accesses = ppc_sysreg_accesses,
    .widest_access  = 8,   /* an SPR's register (isa.h) */
};
