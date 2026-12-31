/*
 * ppc.h - Internal definitions shared by the PowerPC lifter, the floating-point
 * unit and the system code. Not part of the public interface.
 *
 * Bits are named as the PowerPC books number them (bit 0 is the most significant
 * of a 32-bit register); the constants below are the C values.
 */
#ifndef UAM_PPC_INTERNAL_H
#define UAM_PPC_INTERNAL_H

#include "uam/isa/ppc.h"
#include "uam/clock.h"

/*
 * Register file of the 32-bit descriptor: the 32 GPRs, LR, CTR, FPSCR, the XER split
 * into SO, OV, CA (one byte each, 0 or 1) and the string byte count, the eight CR fields
 * (one byte each, LT GT EQ SO in bits 3..0), then the 32 FPRs (IEEE double bits). The pc
 * lives in uam_cpu.
 */
#define PPC_GPR_OFF(i)   ((uint32_t)(i) * 4u)
#define PPC_LR_OFF       128u
#define PPC_CTR_OFF      132u
#define PPC_FPSCR_OFF    136u
#define PPC_SO_OFF       140u
#define PPC_OV_OFF       141u
#define PPC_CA_OFF       142u
#define PPC_BC_OFF       143u   /* XER[25:31]: the lswx/stswx byte count */
#define PPC_CR_OFF(f)    (144u + (uint32_t)(f))
#define PPC_FPR_OFF(i)   (152u + (uint32_t)(i) * 8u)
#define PPC_REGFILE_SIZE (152u + 32u * 8u)
/* The 32-bit descriptor with the vector facility (ppc32v): the same, then the VSCR, VRSAVE
 * and the 32 vector registers, each a 128-bit little-endian integer on a 16-byte boundary. */
#define PPC_VSCR_OFF     408u
#define PPC_VRSAVE_OFF   412u
#define PPC_VR_OFF(i)    (416u + (uint32_t)(i) * 16u)
#define PPCV_REGFILE_SIZE (416u + 32u * 16u)

/*
 * A descriptor's register layout: the width of a GPR, LR and CTR (and of the MSR, SRR0,
 * SRR1, DAR and the SPRGs, which live in ppc_sys) and where each register lies in the
 * register file. The FPSCR is 32 bits, an FPR 64, the XER's parts and the CR fields one
 * byte each in every layout. The lifter, the FPU and the system code find the registers
 * of a hart through ppc_state.lay; the offsets above are the 32-bit layout's, for what
 * only that descriptor has (its register table, Book E).
 */
typedef struct ppc_layout {
    unsigned reg_bits;      /* 32 or 64 */
    uint32_t gpr;           /* GPR0; GPR n lies n * reg_bits / 8 bytes on */
    uint32_t lr, ctr, fpscr;
    uint32_t so, ov, ca, bc;
    uint32_t cr;            /* CR0; field n lies n bytes on */
    uint32_t fpr;           /* FPR0; FPR n lies 8 * n bytes on */
    uint32_t vscr, vrsave;  /* 32 bits each */
    uint32_t vr;            /* VR0; VR n lies 16 * n bytes on. 0: no vector registers */
} ppc_layout;

extern const ppc_layout ppc_layout32, ppc_layout32v, ppc_layout64;   /* ppc_system.c */

/*
 * Register file of the 64-bit descriptor: the same registers in the same order, GPRs, LR
 * and CTR 8 bytes each, then the vector facility's, which are there whether the model has
 * the facility or not.
 */
#define PPC64_GPR_OFF(i)   ((uint32_t)(i) * 8u)
#define PPC64_LR_OFF       256u
#define PPC64_CTR_OFF      264u
#define PPC64_FPSCR_OFF    272u
#define PPC64_SO_OFF       276u
#define PPC64_OV_OFF       277u
#define PPC64_CA_OFF       278u
#define PPC64_BC_OFF       279u
#define PPC64_CR_OFF(f)    (280u + (uint32_t)(f))
#define PPC64_FPR_OFF(i)   (288u + (uint32_t)(i) * 8u)
#define PPC64_VSCR_OFF     544u
#define PPC64_VRSAVE_OFF   548u
#define PPC64_VR_OFF(i)    (560u + (uint32_t)(i) * 16u)
#define PPC64_REGFILE_SIZE (560u + 32u * 16u)

static inline uint32_t ppc_gpr_off(const ppc_layout *l, unsigned n) { return l->gpr + n * (l->reg_bits / 8); }
static inline uint32_t ppc_cr_off(const ppc_layout *l, unsigned f) { return l->cr + f; }
static inline uint32_t ppc_fpr_off(const ppc_layout *l, unsigned n) { return l->fpr + n * 8; }
/* VR n: its doubleword 0 (the most significant) at + 8, its byte element k at + 15 - k. */
static inline uint32_t ppc_vr_off(const ppc_layout *l, unsigned n) { return l->vr + n * 16; }
static inline uint32_t ppc_vr_byte(const ppc_layout *l, unsigned n, unsigned k) { return ppc_vr_off(l, n) + 15 - k; }

/* The VSCR's defined bits, NJ and SAT; the others are kept 0. */
#define PPC_VSCR_NJ   0x00010000u
#define PPC_VSCR_SAT  0x00000001u
#define PPC_VSCR_MASK (PPC_VSCR_NJ | PPC_VSCR_SAT)

/* CR field bits (in a field's byte). */
#define CR_LT 8u
#define CR_GT 4u
#define CR_EQ 2u
#define CR_SO 1u

/* MSR bits: 64-bit constants, so that the complement of one keeps the high half of a
 * 64-bit MSR. */
#define MSR_SF  (UINT64_C(1) << 63)   /* 64-bit mode */
#define MSR_HV  (UINT64_C(1) << 60)   /* hypervisor state */
#define MSR_VEC (UINT64_C(1) << 25)   /* the vector facility is available */
#define MSR_POW (UINT64_C(1) << 18)
#define MSR_ILE (UINT64_C(1) << 16)
#define MSR_EE  (UINT64_C(1) << 15)
#define MSR_PR  (UINT64_C(1) << 14)
#define MSR_FP  (UINT64_C(1) << 13)
#define MSR_ME  (UINT64_C(1) << 12)
#define MSR_FE0 (UINT64_C(1) << 11)
#define MSR_SE  (UINT64_C(1) << 10)
#define MSR_BE  (UINT64_C(1) << 9)
#define MSR_FE1 (UINT64_C(1) << 8)
#define MSR_IP  (UINT64_C(1) << 6)
#define MSR_IR  (UINT64_C(1) << 5)
#define MSR_DR  (UINT64_C(1) << 4)
#define MSR_RI  (UINT64_C(1) << 1)
#define MSR_LE  (UINT64_C(1) << 0)
/* Book E MSR bits (where they differ from the classic ones; IS and DS sit where IR
 * and DR do, WE where POW does). */
#define MSR_WE  (UINT64_C(1) << 18)
#define MSR_CE  (UINT64_C(1) << 17)
#define MSR_DE  (UINT64_C(1) << 9)
#define MSR_IS  (UINT64_C(1) << 5)
#define MSR_DS  (UINT64_C(1) << 4)
/* MSR bits saved in SRR1 by an interrupt and restored by rfi: 16-23, 25-27, 30-31 (and 6,
 * VEC, on a hart with the vector facility: ppc_srr1_mask). */
#define MSR_SRR1_MASK UINT64_C(0xFF73)
/* The same on the 64-bit descriptor: bits 0-32, 37-41 (VEC, 38, among them), 48-63 (33-36
 * and 42-47 are the interrupt's own). */
#define MSR_SRR1_MASK64 (~UINT64_C(0x783F0000))

/* SRR1 bits an interrupt sets besides the MSR copy. */
#define SRR1_ISI_NOPTE  0x40000000u   /* ISI: no translation */
#define SRR1_ISI_NOEXEC 0x10000000u   /* ISI: direct-store segment, N or guarded page */
#define SRR1_ISI_PROT   0x08000000u   /* ISI: protection */
#define SRR1_PROG_FP    0x00100000u   /* program: floating-point enabled exception */
#define SRR1_PROG_ILL   0x00080000u   /* program: illegal instruction */
#define SRR1_PROG_PRIV  0x00040000u   /* program: privileged instruction */
#define SRR1_PROG_TRAP  0x00020000u   /* program: trap */

/* DSISR bits for a DSI. */
#define DSISR_NOPTE  0x40000000u
#define DSISR_PROT   0x08000000u
#define DSISR_DS     0x04000000u      /* direct-store segment */
#define DSISR_STORE  0x02000000u

/*
 * cpu->priv tags translated code with the MSR bits lifted code depends on:
 * problem state (privileged instructions), floating point available, the 64-bit
 * descriptor's computation mode (which data addresses depend on too), and single
 * step / branch trace (one instruction per block, then the trace exception); and
 * with the bits translation depends on besides the mappings: problem state and
 * instruction and data relocation (classic IR and DR, Book E's address spaces IS and
 * DS). A change of these bits alone keeps every mapping.
 */
#define PPC_PRIV_PR 1u
#define PPC_PRIV_FP 2u
#define PPC_PRIV_SE 4u
#define PPC_PRIV_BE 8u
#define PPC_PRIV_IR 16u   /* MSR[IR], Book E MSR[IS] */
#define PPC_PRIV_DR 32u   /* MSR[DR], Book E MSR[DS] */
#define PPC_PRIV_SF 64u   /* MSR[SF]: 64-bit mode; never set on the 32-bit descriptor */
#define PPC_PRIV_VEC 128u /* MSR[VEC]: the vector facility is available */

/* cpu->code_key (ppc_update_code_key): the FPSCR enables an exception (VE, OE, UE, ZE or
 * XE), so the floating-point forms stay on the PPC_HELPER_FP helper (REDESIGN 20.16
 * decision 5) instead of becoming F ops. Kept current where the guest writes the FPSCR
 * (the helper's mtfsf, mtfsfi, mtfsb0, mtfsb1), at reset and restore, and by the
 * debugger's FPSCR write; a write from elsewhere outside (a register write by name) is
 * seen at the next of these, and until then the F ops, which give what the helper gives
 * with nothing enabled, run. */
#define PPC_KEY_FPTRAP (UINT64_C(1) << 0)

/* Special purpose registers the architecture defines. */
enum {
    SPR_XER = 1, SPR_LR = 8, SPR_CTR = 9, SPR_DSISR = 18, SPR_DAR = 19, SPR_DEC = 22,
    SPR_SDR1 = 25, SPR_SRR0 = 26, SPR_SRR1 = 27, SPR_TBL_R = 268, SPR_TBU_R = 269,
    SPR_SPRG0 = 272, SPR_SPRG3 = 275, SPR_EAR = 282, SPR_TBL_W = 284, SPR_TBU_W = 285,
    SPR_PVR = 287, SPR_IBAT0U = 528, SPR_DBAT3L = 543, SPR_IBAT4U = 560, SPR_DBAT7L = 575,
    SPR_PIR = 1023,
    SPR_VRSAVE = 256,        /* the vector facility's (Book E: USPRG0) */
    /* Book E */
    SPR_PID0 = 48, SPR_DECAR = 54, SPR_CSRR0 = 58, SPR_CSRR1 = 59, SPR_DEAR = 61, SPR_ESR = 62,
    SPR_IVPR = 63, SPR_USPRG0 = 256, SPR_SPRG4_R = 260, SPR_SPRG7_R = 263, SPR_SPRG4_W = 276,
    SPR_SPRG7_W = 279, SPR_PIR_BOOKE = 286, SPR_DBSR = 304, SPR_DBCR0 = 308, SPR_DBCR1 = 309,
    SPR_DBCR2 = 310, SPR_TSR = 336, SPR_TCR = 340, SPR_IVOR0 = 400, SPR_IVOR15 = 415,
    SPR_MCSRR0 = 570, SPR_MCSRR1 = 571, SPR_MCSR = 572, SPR_MCAR = 573, SPR_DSRR0 = 574,
    SPR_DSRR1 = 575, SPR_MAS0 = 624, SPR_MAS4 = 628, SPR_MAS6 = 630, SPR_PID1 = 633,
    SPR_PID2 = 634, SPR_TLB0CFG = 688, SPR_TLB1CFG = 689, SPR_MAS7 = 944, SPR_MMUCSR0 = 1012,
    SPR_MMUCFG = 1015,
};
#define SPR_PRIVILEGED(n) (((n) >> 4) & 1u)   /* spr[0] of the instruction field */

/* System register ids (SYSRD/SYSWR aux): an SPR number, or one of these. */
enum {
    PPC_SR_MSR = 0x1000u,
    PPC_SR_SR0 = 0x1100u,   /* + n: segment register n */
};

/* Exception causes carried by TRAP (uam_exception.cause), tval as noted. */
enum {
    PPC_TRAP_ILLEGAL = 1,   /* program, illegal instruction; tval = the instruction */
    PPC_TRAP_PRIV,          /* program, privileged instruction; tval = the instruction */
    PPC_TRAP_TRAP,          /* program, trap (tw/twi) */
    PPC_TRAP_SC,            /* system call; tval = its LEV on the 64-bit descriptor (else 0) */
    PPC_TRAP_FPU,           /* floating point unavailable */
    PPC_TRAP_VEC,           /* vector facility unavailable */
};

/* Translation fault sub-causes (uam_xlate.fault): DSISR-style bits. */
#define PPC_XF_NOPTE  0x40000000u
#define PPC_XF_NOEXEC 0x10000000u
#define PPC_XF_PROT   0x08000000u
#define PPC_XF_DS     0x04000000u
#define PPC_XF_TLBMISS 0x00000001u   /* Book E: no TLB entry (TLB error interrupt) */
#define PPC_XF_SEGMENT 0x00000002u   /* 64-bit: no SLB entry (segment interrupts) */

/* Helper ids. */
enum {
    PPC_HELPER_RFI = 0,     /* rfi; rfid on the 64-bit descriptor */
    PPC_HELPER_FP,          /* a floating-point arithmetic, compare or FPSCR instruction */
    PPC_HELPER_SP2DP,       /* single bits -> double bits (lfs) */
    PPC_HELPER_DP2SP,       /* double bits -> single bits (stfs) */
    PPC_HELPER_MFSRIN,
    PPC_HELPER_MTSRIN,
    PPC_HELPER_TLBIE,
    PPC_HELPER_TLBIA,
    PPC_HELPER_LSWX,
    PPC_HELPER_STSWX,
    PPC_HELPER_TRACE,       /* arm the trace exception after this instruction */
    /* Book E */
    PPC_HELPER_RFCI,        /* return from a critical interrupt */
    PPC_HELPER_RFMCI,       /* ... a machine check (MCSRR0/1) */
    PPC_HELPER_RFDI,        /* ... a debug interrupt (DSRR0/1) */
    PPC_HELPER_TLBWE,       /* (insn) */
    PPC_HELPER_TLBRE,       /* (insn) */
    PPC_HELPER_TLBSX,       /* (insn, EA) */
    PPC_HELPER_TLBIVAX,     /* (EA) */
    PPC_HELPER_MFDCR,       /* (dcrn) -> value */
    PPC_HELPER_MTDCR,       /* (dcrn, value) */
    PPC_HELPER_VEC,         /* (insn): a vector instruction (ppc_vec.h) */
    /* 64-bit (ppc64_mmu.c) */
    PPC_HELPER_SLBMTE,      /* (RS, RB) */
    PPC_HELPER_SLBMF,       /* (RB, 0: slbmfev, 1: slbmfee) -> value */
    PPC_HELPER_SLBIE,       /* (RB, PPC64_SLBIE, _SLBIA or _TLBIEL) */
    PPC_HELPER__COUNT
};

/* Why a helper failed (ppc_state.hfault), for take_exception. */
enum {
    PPC_HF_NONE = 0,
    PPC_HF_FP_ENABLED,      /* program: floating-point enabled exception */
    PPC_HF_PRIV,            /* program: privileged instruction */
    PPC_HF_ILLEGAL,         /* program: illegal instruction */
    PPC_HF_DSI,             /* data storage: hf_ea, hf_dsisr */
    PPC_HF_ALIGN,           /* alignment: hf_ea */
    PPC_HF_MCHECK,          /* bus error: machine check */
};

/* The software TLB: recent page-table and BAT translations (direct mapped). */
#define PPC_TLB_SETS 256u
typedef struct ppc_tlb_entry {
    uint32_t vpage;         /* EA >> 12, or PPC_TLB_NONE */
    uint32_t ppage;         /* real address >> 12 (36-bit real addresses fit) */
    bool     read_ok;       /* a load may use it */
    bool     write_ok;      /* a store may use it (permitted, C already set) */
    bool     regs;          /* from registers (a BAT, a Book E TLB entry), not the page table */
    uint8_t  key;           /* PPC_TLB_KEY of the state it was filled in */
} ppc_tlb_entry;
/* The MSR state an entry's answer depends on: problem state, and (Book E) the
 * translation space of its kind of access. */
#define PPC_TLB_KEY(pr, ts) ((unsigned)(pr) | (unsigned)(ts) << 1)
#define PPC_TLB_NONE 0xFFFFFFFFu
/* The scopes of classic answers (uam_xlate.scope, REDESIGN 18.2.3): through segment
 * register n, n + 1; through a BAT or with translation off, 17. */
#define PPC_SCOPE_SEG(ea)  ((uint8_t)(((uint32_t)(ea) >> 28) + 1u))
#define PPC_SCOPE_REGS     17u

/* Architected state cleared by a reset. */
typedef struct ppc_sys {
    /* As wide as a GPR (ppc_layout.reg_bits): */
    uint64_t msr;
    uint64_t srr0, srr1, dar, sdr1;
    uint64_t sprg[4];
    /* 32 bits everywhere: */
    uint32_t dsisr, ear;
    uint32_t ibat[8][2], dbat[8][2];   /* [n][0] upper, [n][1] lower */
    uint32_t sr[16];
    uint64_t tb_bias;       /* TB = ticks + tb_bias */
    uint32_t dec;           /* DEC as last written ... */
    uint64_t dec_ticks;     /* ... at this tick count */
    uint64_t dec_next;      /* tick count of its next change from 0 to -1 */
    bool     dec_pending;   /* the decrementer exception is pending (latched) */
    bool     sreset_pending, mcp_pending;
    bool     trace_pending;
    bool     checkstop;
} ppc_sys;

/* Book E state cleared by a reset (the TLB arrays are separate). */
#define PPC_BOOKE_TLB_MAX 1024u
typedef struct ppc_booke {
    uint32_t csrr0, csrr1, mcsrr0, mcsrr1, dsrr0, dsrr1;
    uint32_t dear, esr, ivpr, ivor[16], mcsr, mcar;
    uint32_t pid[3];
    uint32_t mas[8];        /* MAS0-MAS7 (MAS5 unused) */
    uint32_t tcr, tsr, decar;
    uint32_t dbcr0, dbsr;
    uint32_t sprg47[4], usprg0;
    uint64_t fit_tb, wdt_tb;  /* time base when the FIT / watchdog bits were last looked at */
    uint32_t victim[2];     /* next replacement way of each TLB array */
} ppc_booke_regs;

/* The hart's register spaces (uam_isa.reg_spaces): implementation SPRs and DCRs, 4 bytes
 * each; on the 64-bit descriptor SPRs alone, 8 bytes each. */
enum { PPC_REG_SPACE_SPR, PPC_REG_SPACE_DCR };

typedef struct ppc64_mmu ppc64_mmu;   /* ppc64_mmu.c: the SLB and the 64-bit software TLB */

typedef struct ppc_state {
    const ppc_layout      *lay;       /* the descriptor's; set by init */
    uam_ppc_config         cfg;       /* chosen by the board; survives reset */
    uam_timer              dec_timer;
    uint8_t                intlines;  /* levels of UAM_PPC_IRQ_INT(0..7) */
    bool                   sreset_level, mcp_level;
    /* How ppc_translate translates (ppc_xmode_update): PPC_XMODE_CLASSIC, _BOOKE, _OEA64
     * (the model), or _KEPT (classic, on a hart whose caches are kept: each answer's
     * scope). */
    uint8_t                xmode;
    uint64_t               taken_lines;  /* irq_lines: what the last interrupt came from */
    unsigned               hfault;    /* PPC_HF_*, for the failing helper */
    uint64_t               hf_ea;
    uint32_t               hf_dsisr;
    ppc_tlb_entry          itlb[PPC_TLB_SETS], dtlb[PPC_TLB_SETS];
    uint64_t               impl_spr[1024];   /* SPRs left to the default */
    ppc_sys                s;
    /* Book E */
    ppc_booke_regs         bk;
    uam_ppc_tlbe           tlb[2][PPC_BOOKE_TLB_MAX];
    uam_timer              fit_timer, wdt_timer;
    bool                   cint_level;
    uint8_t                wrs_latched;   /* TSR[WRS]: the last watchdog reset survives it */
    uam_ppc_tlb_ref        tlb_port;     /* ports "tlb" and the watchdog's resets */
    uam_port_notify_ref    wdt_reset[3]; /* WRC 1, 2, 3 (uam/isa/ppc.h) */
    uam_cpu               *cpu;
    ppc64_mmu             *m64;          /* the 64-bit descriptor's, else NULL */
} ppc_state;

static inline ppc_state *ppc_st(uam_cpu *cpu) { return (ppc_state *)cpu->isa_state; }

/* The 64-bit descriptor's hart. */
static inline bool ppc_is64(const ppc_state *s) { return s->lay->reg_bits == 64; }

/* v as a register of the hart holds it: reg_bits wide. */
static inline uint64_t ppc_reg_val(const ppc_state *s, uint64_t v) { return v & uam_mask(s->lay->reg_bits); }

/* The hart runs in 32-bit mode of a 64-bit processor. */
static inline bool ppc_narrow(const ppc_state *s) { return ppc_is64(s) && !(s->s.msr & MSR_SF); }

/* v as a pc or an effective address in the mode the hart runs in: in 32-bit mode the high
 * half is cleared for every use but an update form's rA. */
static inline uint64_t ppc_ea_val(const ppc_state *s, uint64_t v)
{
    return ppc_narrow(s) ? (uint32_t)v : ppc_reg_val(s, v);
}

/* The MSR bits an interrupt saves in SRR1 and rfi restores. */
static inline uint64_t ppc_srr1_mask(const ppc_state *s)
{
    return ppc_is64(s) ? MSR_SRR1_MASK64 : MSR_SRR1_MASK | (s->cfg.altivec ? MSR_VEC : 0);
}

/* ppc_lift.c */
uam_status ppc_lift(uam_lift_ctx *lc);

/* ppc_vec.c: the vector facility */
typedef enum ppc_vec_form {
    PPC_VEC_NONE,     /* not a vector instruction, or one that is not implemented */
    PPC_VEC_STREAM,   /* a data-stream touch: never unavailable */
    PPC_VEC_REG,      /* works on registers alone */
    PPC_VEC_EA,       /* has an effective address (rA|0) + rB */
} ppc_vec_form;
/* What instruction i, of primary opcode 4 or 31, is on a processor with `extras`
 * (UAM_PPC_EXTRA_*). */
ppc_vec_form ppc_vec_decode(uint32_t i, unsigned extras);
/* Emit i, whose form is not PPC_VEC_NONE; helpers: the descriptor's; ea: its address, a
 * register wide (PPC_VEC_EA). */
void         ppc_vec_lift(uam_builder *b, const ppc_layout *lay, const uam_helper_table *helpers,
                          uint32_t i, uam_ref ea);
void         ppc_vec_dump(uam_cpu *cpu, FILE *out);
/* The descriptors' views and the vector registers. */
extern const uam_gdb_arch ppc_vec_gdb, ppc64_vec_gdb;

/* ppc_fpu.c */
uint64_t ppc_helper_fp(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st);
uint64_t ppc_helper_sp2dp(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st);
uint64_t ppc_helper_dp2sp(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st);
uint64_t ppc_sp_to_dp(uint32_t s);
uint32_t ppc_dp_to_sp(uint64_t d);
/* The F profile's fold (uam_isa.fp_fold): the flags and reports of the hart's F ops into
 * the FPSCR; the words cleared. */
void     ppc_fp_fold(uam_cpu *cpu);

/* ppc_mmu.c */
uam_status ppc_translate(uam_cpu *cpu, uint64_t vaddr, uam_xlate_kind kind, uam_xlate *out);
uam_status ppc_view(uam_cpu *cpu, uint64_t vaddr, bool store, unsigned priv, uam_xlate *out);
void       ppc_tlb_flush(ppc_state *s);
void       ppc_tlb_flush_page(ppc_state *s, uint64_t ea);
void       ppc_tlb_flush_segment(ppc_state *s, unsigned n);
uam_status ppc_mem_rw(uam_cpu *cpu, uint64_t ea, unsigned size, bool store, uint64_t *val);
bool       ppc_peek_insn(uam_cpu *cpu, uint64_t pc, uint32_t *insn);

/* ppc64_mmu.c: the 64-bit descriptor's SLB and hashed page table */
typedef struct ppc64_slbe { uint64_t esid, vsid; } ppc64_slbe;   /* as slbmfee and slbmfev give them */
enum { PPC64_SLBIE, PPC64_SLBIA, PPC64_TLBIEL };   /* tlbia is tlbiel here */
ppc64_mmu  *ppc64_mmu_new(void);   /* NULL: no memory; free() ends it */
bool        ppc64_config_ok(const uam_ppc_config *c);
uam_status  ppc64_translate(uam_cpu *cpu, uint64_t ea, bool fetch, bool store, bool debug,
                            uam_xlate *out);
uam_status  ppc64_view(uam_cpu *cpu, uint64_t ea, bool store, bool pr, uam_xlate *out);
void        ppc64_tlb_flush(ppc64_mmu *m);
void        ppc64_tlb_flush_va(uam_cpu *cpu, uint64_t rb);   /* tlbie, on one hart */
void        ppc64_slb_clear(ppc64_mmu *m);
void        ppc64_mmu_save(const ppc_state *s, uam_state_writer *w);
void        ppc64_mmu_restore(ppc_state *s, uam_state_reader *r);
void        ppc64_mmu_dump(const ppc_state *s, FILE *out);
uint64_t    ppc64_helper_slbmte(void *env, uint64_t rs, uint64_t rb, uint64_t c, uam_status *st);
uint64_t    ppc64_helper_slbmf(void *env, uint64_t rb, uint64_t esid, uint64_t c, uam_status *st);
uint64_t    ppc64_helper_slbie(void *env, uint64_t rb, uint64_t what, uint64_t c, uam_status *st);

/* ppc_system.c */
extern const uam_helper_desc ppc_helpers[PPC_HELPER__COUNT], ppc64_helpers[PPC_HELPER__COUNT];
#define PPC_GDB_NREGS 71u   /* the debugger view without the vector registers */
bool       ppc_gdb_read(uam_cpu *cpu, unsigned n, uint64_t *v);
bool       ppc_gdb_write(uam_cpu *cpu, unsigned n, uint64_t v);
void       ppc_msr_write(uam_cpu *cpu, uint64_t v);
uint64_t   ppc_ticks_now(uam_cpu *cpu);
uint64_t   ppc_tb_now(uam_cpu *cpu);
void       ppc_tb_set(uam_cpu *cpu, uint64_t tb);
uam_status ppc_impl_read(uam_cpu *cpu, unsigned spr, uint64_t *val);
uam_status ppc_impl_write(uam_cpu *cpu, unsigned spr, uint64_t v);
void       ppc_checkstop(uam_cpu *cpu, uint64_t pc);
uam_cpu   *ppc_next_hart(uam_cpu *cpu);
void       ppc_update_code_key(uam_cpu *cpu);   /* PPC_KEY_FPTRAP from the FPSCR */

static inline bool ppc_booke(const ppc_state *s) { return s->cfg.model == UAM_PPC_MODEL_BOOKE; }
enum { PPC_XMODE_CLASSIC, PPC_XMODE_BOOKE, PPC_XMODE_KEPT, PPC_XMODE_OEA64 };
/* Set xmode from the model and from whether the hart's caches are kept (cpu->dtlb_scope,
 * allocated at sealing before the reset sealing does): at init, at uam_ppc_configure and
 * at every reset. */
void ppc_xmode_update(uam_cpu *cpu);

/* ppc_booke.c: the Book E operating environment */
bool       ppc_booke_config_ok(const uam_ppc_config *c);
unsigned   ppc_booke_priv(const ppc_state *s);
void       ppc_booke_msr_write(uam_cpu *cpu, uint32_t v);
void       ppc_booke_reset(uam_cpu *cpu);
void       ppc_booke_take_exception(uam_cpu *cpu, const uam_exception *e);
bool       ppc_booke_irq_take(uam_cpu *cpu);
bool       ppc_booke_irq_wakeup(uam_cpu *cpu);
uam_status ppc_booke_sysreg_read(uam_cpu *cpu, uint32_t id, uint64_t *val);
uam_status ppc_booke_sysreg_write(uam_cpu *cpu, uint32_t id, uint32_t v);
uam_status ppc_booke_translate(uam_cpu *cpu, uint32_t ea, bool fetch, bool store, bool debug,
                               uam_xlate *out);
uam_status ppc_booke_view(uam_cpu *cpu, uint32_t ea, bool store, bool pr, unsigned ts, uam_xlate *out);
void       ppc_booke_timer_fire(void *ctx);
void       ppc_booke_save(uam_cpu *cpu, uam_state_writer *w);
void       ppc_booke_restore(uam_cpu *cpu, uam_state_reader *r);
void       ppc_booke_dump(uam_cpu *cpu, FILE *out);
uint64_t   ppc_helper_rfci(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st);
uint64_t   ppc_helper_rfmci(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st);
uint64_t   ppc_helper_rfdi(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st);
uint64_t   ppc_helper_tlbwe(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st);
uint64_t   ppc_helper_tlbre(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st);
uint64_t   ppc_helper_tlbsx(void *env, uint64_t insn, uint64_t ea, uint64_t c, uam_status *st);
uint64_t   ppc_helper_tlbivax(void *env, uint64_t ea, uint64_t b, uint64_t c, uam_status *st);
uint64_t   ppc_helper_mfdcr(void *env, uint64_t dcrn, uint64_t b, uint64_t c, uam_status *st);
uint64_t   ppc_helper_mtdcr(void *env, uint64_t dcrn, uint64_t v, uint64_t c, uam_status *st);

#endif /* UAM_PPC_INTERNAL_H */
