/*
 * x86.h - Internal definitions shared by the x86-64 decoder, lifter and system
 * code. Not part of the public interface.
 *
 * Register file layout (IR-visible state, reached by GET/PUT):
 *
 *   off 0   : 16 GPRs, 8 bytes each (rax rcx rdx rbx rsp rbp rsi rdi r8..r15),
 *             indexed by the architectural register number.
 *   off 128 : 6 segment caches, 16 bytes each (ES CS SS DS FS GS), each
 *             { base:u64, limit:u32, sel:u16, attr:u16 }. In real mode
 *             base = sel << 4; protected/long mode load it from a descriptor.
 *             attr is the descriptor's access byte (bits 0-7) and flags nibble
 *             (bits 12-15: AVL L D/B G), the layout of a descriptor's bytes 5-6.
 *   off 224 : 8 flag bytes (CF PF AF ZF SF OF DF IF), the way ARM keeps NZCV.
 *             Each is 0 or 1, except PF, which holds the low byte of the last
 *             result: PF is its even parity, computed only when read (Jp,
 *             PUSHF), so arithmetic does not pay for a population count.
 *   off 232 : the remaining RFLAGS bits (TF IOPL NT RF VM AC VIF VIP ID) as an
 *             image; only system instructions touch them.
 *   off 256 : 16 XMM registers, 16 bytes each (low quadword first).
 *   off 512 : MXCSR (u32), x87 control word (u16), status word (u16), tag (u8).
 *
 * RIP is not in the register file: cpu->pc is the *linear* address of the
 * next instruction (CS.base + RIP), so translated code is keyed by where the
 * bytes are. RIP = pc - CS.base is recovered where software can observe it
 * (CALL, exception frames, the debugger). Privileged and rarely-touched state
 * (CR0/2/3/4/8, EFER, XCR0, the descriptor-table registers, the MSRs, and the
 * SMM save state) lives in x86_state and is reached by SYSRD/SYSWR and
 * helpers, never by GET/PUT.
 */
#ifndef UAM_X86_INTERNAL_H
#define UAM_X86_INTERNAL_H

#include "uam/bus.h"
#include "uam/isa/x86.h"
#include "uam/clock.h"
#include "uam/fp.h"

/* ---- register file layout ------------------------------------------------ */

#define X86_OFF_GPR(i)    ((uint32_t)(i) * 8u)       /* 0..127 */
#define X86_NGPR          16u
enum { X86_RAX = 0, X86_RCX, X86_RDX, X86_RBX, X86_RSP, X86_RBP, X86_RSI, X86_RDI,
       X86_R8, X86_R9, X86_R10, X86_R11, X86_R12, X86_R13, X86_R14, X86_R15 };

/* Segment caches. seg indices use the x86 sreg encoding. */
enum { X86_SEG_ES = 0, X86_SEG_CS = 1, X86_SEG_SS = 2, X86_SEG_DS = 3,
       X86_SEG_FS = 4, X86_SEG_GS = 5, X86_NSEG = 6 };
#define X86_OFF_SEG(s)      (128u + (uint32_t)(s) * 16u)
#define X86_OFF_SEG_BASE(s) (X86_OFF_SEG(s) + 0u)    /* u64 */
#define X86_OFF_SEG_LIMIT(s)(X86_OFF_SEG(s) + 8u)    /* u32 byte-granular limit */
#define X86_OFF_SEG_SEL(s)  (X86_OFF_SEG(s) + 12u)   /* u16 selector */
#define X86_OFF_SEG_ATTR(s) (X86_OFF_SEG(s) + 14u)   /* u16, see above */

/* Segment attribute bits (descriptor bytes 5-6). */
enum {
    SEGA_TYPE   = 0x000Fu,   /* type field; bit 0 accessed, bit 3 code */
    SEGA_S      = 0x0010u,   /* code/data (1) vs system (0) */
    SEGA_DPL    = 0x0060u,
    SEGA_P      = 0x0080u,   /* present */
    SEGA_AVL    = 0x1000u,
    SEGA_L      = 0x2000u,   /* 64-bit code segment */
    SEGA_DB     = 0x4000u,   /* default operand size 32 / stack 32 */
    SEGA_G      = 0x8000u,   /* 4 KiB granularity */
};

/* Flag bytes. */
enum { X86_F_CF = 0, X86_F_PF, X86_F_AF, X86_F_ZF, X86_F_SF, X86_F_OF, X86_F_DF, X86_F_IF,
       X86_NFLAG };
#define X86_OFF_FLAG(f)   (224u + (uint32_t)(f))
#define X86_OFF_RFLAGS_HI 232u    /* u32: RFLAGS bits not kept as flag bytes */

#define X86_OFF_XMM(i)    (256u + (uint32_t)(i) * 16u)
#define X86_OFF_MXCSR     512u
#define X86_OFF_FCW       516u
#define X86_OFF_FSW       518u
#define X86_OFF_FTW       520u

#define X86_REGFILE_SIZE  528u

/* Bit positions in an assembled RFLAGS image. */
enum {
    RFLAGS_CF = 1u << 0,  RFLAGS_PF = 1u << 2,  RFLAGS_AF = 1u << 4,
    RFLAGS_ZF = 1u << 6,  RFLAGS_SF = 1u << 7,  RFLAGS_TF = 1u << 8,
    RFLAGS_IF = 1u << 9,  RFLAGS_DF = 1u << 10, RFLAGS_OF = 1u << 11,
    RFLAGS_IOPL = 3u << 12, RFLAGS_NT = 1u << 14, RFLAGS_RF = 1u << 16,
    RFLAGS_VM = 1u << 17, RFLAGS_AC = 1u << 18, RFLAGS_VIF = 1u << 19,
    RFLAGS_VIP = 1u << 20, RFLAGS_ID = 1u << 21,
};
#define RFLAGS_ALWAYS_1   (1u << 1)   /* bit 1 reads as 1 */
#define RFLAGS_HI_MASK    (RFLAGS_TF | RFLAGS_IOPL | RFLAGS_NT | RFLAGS_RF | RFLAGS_VM | \
                           RFLAGS_AC | RFLAGS_VIF | RFLAGS_VIP | RFLAGS_ID)

/* ---- operating mode ------------------------------------------------------ */

/*
 * cpu->priv encodes everything decoding and translation depend on, so
 * translated code is never reused across a change of any of them:
 *   bits 0-1  CPL
 *   bits 2-3  mode (real / protected / IA-32e / virtual-8086)
 *   bit  4    SMM
 *   bits 5-6  default code size: 0 = 16, 1 = 32, 2 = 64 (CS.D / CS.L)
 *   bit  7    32-bit stack (SS.B), outside 64-bit code
 *   bit  8    paging enabled (CR0.PG)
 *   bit  9    A20M# in effect (physical address bit 20 forced to 0)
 *   bit 10    the block's first instruction is in an interrupt shadow (a MOV SS or
 *             POP SS that had to end the block before it): no interrupt before it
 *   bit 11    in SMM with the SMM code-fetch check in force (x86_smm_fetch_checked)
 */
enum x86_mode {
    X86_MODE_REAL = 0,   /* real mode (reset state) */
    X86_MODE_PROT,       /* protected mode */
    X86_MODE_LONG,       /* IA-32e: 64-bit or compatibility submode */
    X86_MODE_V86,        /* virtual-8086: protected mode with EFLAGS.VM, CPL 3 */
};
enum { X86_CODE16 = 0, X86_CODE32 = 1, X86_CODE64 = 2 };

#define X86_PRIV_MODE_SHIFT 2
#define X86_PRIV_SMM        (1u << 4)
#define X86_PRIV_CODE_SHIFT 5
#define X86_PRIV_STACK32    (1u << 7)
#define X86_PRIV_PG         (1u << 8)
#define X86_PRIV_A20M       (1u << 9)
#define X86_PRIV_SHADOW     (1u << 10)
#define X86_PRIV_SMMCHK     (1u << 11)

/* cpu->code_key (x86_update_code_key): the CS base the lifter bakes into 16- and 32-bit
 * code, and this bit: MXCSR unmasks an SSE exception, so the SSE float forms stay on the
 * X86_H_SSE helper (REDESIGN 20.16 decision 5) instead of becoming F ops. Kept current
 * where the guest writes MXCSR (LDMXCSR, FXRSTOR), at reset and restore, and after a write
 * from outside the guest (uam_isa.regs_written: x86_update_priv). */
#define X86_KEY_SSE_TRAP    (UINT64_C(1) << 63)

/* The hart's register spaces (uam_isa.reg_spaces): the MSRs, 8 bytes each. */
enum { X86_REG_SPACE_MSR };
/* X86_H_LOAD_SEG's segment argument: also open an interrupt shadow (MOV SS, POP SS). */
#define X86_LOAD_SEG_SHADOW 0x100u

static inline enum x86_mode x86_priv_mode(unsigned priv)
{
    return (enum x86_mode)((priv >> X86_PRIV_MODE_SHIFT) & 3u);
}
static inline unsigned x86_priv_cpl(unsigned priv)   { return priv & 3u; }
/* Segment registers load as in real mode (base = selector << 4): real and
 * virtual-8086 mode. */
static inline bool x86_priv_realseg(unsigned priv)
{
    return x86_priv_mode(priv) == X86_MODE_REAL || x86_priv_mode(priv) == X86_MODE_V86;
}
static inline bool x86_priv_smm(unsigned priv)       { return (priv & X86_PRIV_SMM) != 0; }
static inline unsigned x86_priv_code(unsigned priv)  { return (priv >> X86_PRIV_CODE_SHIFT) & 3u; }
/* stack-pointer width in bits */
static inline unsigned x86_priv_stack(unsigned priv)
{
    if (x86_priv_code(priv) == X86_CODE64) return 64;
    return (priv & X86_PRIV_STACK32) ? 32 : 16;
}

/* ---- control-register, EFER and other architectural bits ----------------- */

enum {
    CR0_PE = 1u << 0, CR0_MP = 1u << 1, CR0_EM = 1u << 2, CR0_TS = 1u << 3,
    CR0_ET = 1u << 4, CR0_NE = 1u << 5, CR0_WP = 1u << 16, CR0_AM = 1u << 18,
    CR0_NW = 1u << 29, CR0_CD = 1u << 30, CR0_PG = 1u << 31,
};
enum {
    CR4_VME = 1u << 0, CR4_PVI = 1u << 1, CR4_TSD = 1u << 2, CR4_DE = 1u << 3,
    CR4_PSE = 1u << 4, CR4_PAE = 1u << 5, CR4_MCE = 1u << 6, CR4_PGE = 1u << 7,
    CR4_PCE = 1u << 8, CR4_OSFXSR = 1u << 9, CR4_OSXMMEXCPT = 1u << 10,
    CR4_LA57 = 1u << 12, CR4_FSGSBASE = 1u << 16, CR4_PCIDE = 1u << 17,
    CR4_OSXSAVE = 1u << 18, CR4_SMEP = 1u << 20, CR4_SMAP = 1u << 21,
};
enum { EFER_SCE = 1u << 0, EFER_LME = 1u << 8, EFER_LMA = 1u << 10, EFER_NXE = 1u << 11 };
#define EFER_DEFINED (EFER_SCE | EFER_LME | EFER_LMA | EFER_NXE)

/* SMRAM protection. AMD (with the AMD64 map): SMM_MASK's valid and close bits, the
 * TSeg base/mask field of SMM_ADDR and SMM_MASK (bits 51:17), the ASeg, and
 * HWCR.SMMLOCK. Intel: MSR_SMM_MCA_CAP's SMM_Code_Access_Chk and
 * MSR_SMM_FEATURE_CONTROL's lock and SMM_Code_Chk_En. */
enum { SMMMASK_AVALID = 1u << 0, SMMMASK_TVALID = 1u << 1,
       SMMMASK_ACLOSE = 1u << 2, SMMMASK_TCLOSE = 1u << 3 };
#define SMM_TSEG_FIELD     0x000FFFFFFFFE0000ull
#define SMMMASK_DEFINED    (SMM_TSEG_FIELD | 0x770Full)   /* + AMemType 10:8, TMemType 14:12 */
#define SMM_ASEG_BASE      0xA0000ull
#define SMM_ASEG_SIZE      0x20000ull
#define HWCR_SMMLOCK       1ull
#define SMM_MCA_CODE_CHK   (1ull << 58)
#define SMM_MCA_LONG_FLOW  (1ull << 59)   /* MSR_SMM_DELAYED is there */
enum { SMM_FC_LOCK = 1u << 0, SMM_FC_CODE_CHK_EN = 1u << 2 };
/* IA32_MCG_STATUS */
enum { MCG_RIPV = 1u << 0, MCG_EIPV = 1u << 1, MCG_MCIP = 1u << 2 };

/* uam_xlate.fault of a fetch refused by the SMM code-fetch check: x86_translate
 * returns UAM_ERR_FAULT with it, and take_exception turns it into a machine check */
#define X86_XF_SMM_CODE    0x80000000u

/* Is a 64-bit address canonical: bits 63 to 48 copies of bit 47? (Paging has four levels at
 * most, x86_mmu.c.) */
static inline bool x86_canonical(uint64_t va) { return ((va + (UINT64_C(1) << 47)) >> 48) == 0; }

/* MSR numbers the core implements itself. */
enum {
    MSR_TSC              = 0x00000010,
    MSR_PLATFORM_ID      = 0x00000017,
    MSR_APIC_BASE        = 0x0000001B,
    MSR_FEATURE_CONTROL  = 0x0000003A,
    MSR_TSC_ADJUST       = 0x0000003B,
    MSR_BIOS_SIGN_ID     = 0x0000008B,
    MSR_SMBASE           = 0x0000009E,
    MSR_MTRRCAP          = 0x000000FE,
    MSR_SMRR_PHYSBASE    = 0x000001F2,
    MSR_SMRR_PHYSMASK    = 0x000001F3,
    MSR_SYSENTER_CS      = 0x00000174,
    MSR_SYSENTER_ESP     = 0x00000175,
    MSR_SYSENTER_EIP     = 0x00000176,
    MSR_MCG_CAP          = 0x00000179,
    MSR_MCG_STATUS       = 0x0000017A,
    MSR_SMM_MCA_CAP      = 0x0000017D,   /* with UAM_X86_FEAT_SMM_CODE_CHK; SMM only */
    MSR_SMM_FEATURE_CONTROL = 0x000004E0,/* with UAM_X86_FEAT_SMM_CODE_CHK; SMM only */
    MSR_SMM_DELAYED      = 0x000004E2,   /* with UAM_X86_FEAT_SMM_BLOCKED; SMM only */
    MSR_SMM_BLOCKED      = 0x000004E3,   /* with UAM_X86_FEAT_SMM_BLOCKED; SMM only */
    MSR_MISC_ENABLE      = 0x000001A0,
    MSR_MTRR_PHYSBASE0   = 0x00000200,
    MSR_MTRR_DEF_TYPE    = 0x000002FF,
    MSR_PAT              = 0x00000277,
    MSR_EFER             = 0xC0000080,
    MSR_STAR             = 0xC0000081,
    MSR_LSTAR            = 0xC0000082,
    MSR_CSTAR            = 0xC0000083,
    MSR_FMASK            = 0xC0000084,
    MSR_FS_BASE          = 0xC0000100,
    MSR_GS_BASE          = 0xC0000101,
    MSR_KERNEL_GS_BASE   = 0xC0000102,
    MSR_TSC_AUX          = 0xC0000103,
    MSR_AMD_HWCR         = 0xC0010015,   /* the AMD64 map: the core keeps it (SMMLOCK) */
    MSR_AMD_SMM_BASE     = 0xC0010111,   /* with the AMD64 save-state map */
    MSR_AMD_SMM_ADDR     = 0xC0010112,   /* the AMD64 map: TSeg base */
    MSR_AMD_SMM_MASK     = 0xC0010113,   /* the AMD64 map: TSeg mask, ASeg/TSeg valid/close */
};

/* ---- exception vectors --------------------------------------------------- */

enum {
    X86_EXC_DE = 0,   /* divide error */
    X86_EXC_DB = 1,   /* debug */
    X86_EXC_NMI = 2,
    X86_EXC_BP = 3,   /* int3 */
    X86_EXC_OF = 4,   /* into */
    X86_EXC_BR = 5,   /* bound */
    X86_EXC_UD = 6,   /* invalid opcode */
    X86_EXC_NM = 7,   /* device not available */
    X86_EXC_DF = 8,   /* double fault */
    X86_EXC_TS = 10,  /* invalid TSS */
    X86_EXC_NP = 11,  /* segment not present */
    X86_EXC_SS = 12,  /* stack fault */
    X86_EXC_GP = 13,  /* general protection */
    X86_EXC_PF = 14,  /* page fault */
    X86_EXC_MF = 16,  /* x87 FP */
    X86_EXC_AC = 17,  /* alignment check */
    X86_EXC_MC = 18,  /* machine check */
    X86_EXC_XM = 19,  /* SIMD FP */
};

/*
 * TRAP EXCEPTION cause encoding. Bits 0-7: vector. X86_TRAP_ERR: bits 32-63
 * carry an error code to push. X86_TRAP_SOFT: a software interrupt (INT n,
 * INT3, INTO, INT1): it returns past the instruction, whose next linear pc is
 * the trap's tval, and INT n checks the gate's DPL.
 */
#define X86_TRAP_ERR    (1ull << 8)
#define X86_TRAP_SOFT   (1ull << 9)
#define X86_TRAP_INTN   (1ull << 10)   /* INT n (with SOFT): gate DPL check applies */

/* #PF error-code bits; also the uam_xlate.fault sub-cause of a translation fault. */
enum { PFEC_P = 1u << 0, PFEC_W = 1u << 1, PFEC_U = 1u << 2, PFEC_RSVD = 1u << 3,
       PFEC_I = 1u << 4 };

/* ---- system-register ids (SYSRD/SYSWR aux) ------------------------------- */

enum {
    X86_SR_CR0 = 0, X86_SR_CR2, X86_SR_CR3, X86_SR_CR4, X86_SR_CR8,
    X86_SR_DR0, X86_SR_DR1, X86_SR_DR2, X86_SR_DR3, X86_SR_DR4, X86_SR_DR5,
    X86_SR_DR6, X86_SR_DR7,
    X86_SR_RFLAGS,       /* PUSHF (read) / POPF (write; privilege rules applied) */
    X86_SR_RFLAGS_INT,   /* write: IRET-style unrestricted RFLAGS write (helpers) */
    X86_SR_STI,          /* write: STI (IOPL check); value ignored */
    X86_SR_CLI,          /* write: CLI (IOPL check); value ignored */
    X86_SR_GDTR_BASE, X86_SR_GDTR_LIMIT, X86_SR_IDTR_BASE, X86_SR_IDTR_LIMIT,
    X86_SR_LDTR, X86_SR_TR,                  /* SLDT / STR selectors (read) */
    X86_SR_MSW,          /* SMSW read / LMSW write */
    X86_SR_CLTS,         /* write: clear CR0.TS */
    X86_SR_INVLPG,       /* write: invalidate the page of the linear address */
    X86_SR_TSC,          /* RDTSC */
    X86_SR_TSC_AUX,      /* RDTSCP / RDPID */
    X86_SR_XCR0,         /* XGETBV / XSETBV with ECX = 0 */
    X86_SR_RDRAND,       /* RDRAND / RDSEED */
    X86_SR_CPL0_CHECK,   /* read: faults #GP unless CPL 0 (HLT, INVD, ...) */
    X86_SR_SHADOW,       /* write: 1 = an interrupt shadow over the next block's first
                          * instruction (X86_PRIV_SHADOW), 0 = that instruction retired */
    X86_SR__COUNT
};

/* An I/O instruction as the SMRAM save state describes it. */
typedef struct x86_io {
    uint64_t misc;      /* IOMisc: SMI flag, length (1/2/4) << 1, type << 4, port << 16 */
    uint64_t rip;       /* the instruction's RIP */
    uint64_t mem;       /* INS/OUTS: the linear memory address */
    uint64_t rcx, rsi, rdi;   /* before the instruction (string restart) */
} x86_io;

/* IOMisc instruction types */
enum { X86_IO_OUT_DX = 0x0, X86_IO_IN_DX = 0x1, X86_IO_OUTS = 0x2, X86_IO_INS = 0x3,
       X86_IO_REP = 0x4, X86_IO_OUT_IMM = 0x8, X86_IO_IN_IMM = 0x9 };

/* ---- helper ids (index into x86_helpers) --------------------------------- */

enum {
    X86_H_LOAD_SEG = 0,  /* (seg, sel): MOV/POP Sreg, LDS..., protected mode */
    X86_H_FAR_JMP,       /* (sel, off, -) -> new linear pc */
    X86_H_FAR_CALL,      /* (sel | osz << 16, off, return rip) -> new linear pc */
    X86_H_RETF,          /* (osz, imm16) -> new linear pc */
    X86_H_IRET,          /* (osz) -> new linear pc */
    X86_H_CPUID,         /* reads EAX/ECX, writes EAX..EDX */
    X86_H_RDMSR,         /* ECX -> EDX:EAX */
    X86_H_WRMSR,         /* EDX:EAX -> MSR[ECX] */
    X86_H_LLDT,          /* (sel) */
    X86_H_LTR,           /* (sel) */
    X86_H_RSM,           /* -> new linear pc */
    X86_H_DIVQ,          /* (divisor): RDX:RAX / divisor, unsigned, 64-bit */
    X86_H_IDIVQ,         /* (divisor): signed */
    X86_H_FXSAVE,        /* (linear address) */
    X86_H_FXRSTOR,       /* (linear address) */
    X86_H_LAR,           /* (sel, is_lsl) -> value; sets ZF */
    X86_H_SYSCALL,       /* (next linear pc) -> new linear pc */
    X86_H_SYSRET,        /* (osz) -> new linear pc */
    X86_H_SWAPGS,
    X86_H_SSE,           /* (descriptor, linear address of a memory operand): see x86_sse.c */
    X86_H_X87,           /* (descriptor, linear address): the x87 control/status subset */
    X86_H_IO,            /* (IOMisc, rip, memory address): INS/OUTS begin their access */
    X86_H_IO_PORT,       /* (IOMisc, rip, value) -> value: IN/OUT, recorded and done */
    X86_H_SHADOW,        /* (): the next block starts in an interrupt shadow (cannot fault) */
    X86_H_STMXCSR,       /* () -> MXCSR, the F ops' flags folded in first (cannot fault) */
    X86_H_LDMXCSR,       /* (value): MXCSR = value, after the fold; #GP(0) for a reserved bit */
    X86_H_SSE_CHECK,     /* (): may SSE run? #UD (CR0.EM, no CR4.OSFXSR), #NM (CR0.TS) */
    X86_H_CALL,          /* (pc, next) SYSCALL offered to who answers calls; fails where answered,
                          * to leave the block (uam_cpu_offer_call) */
    X86_H__COUNT
};
extern const uam_helper_desc x86_helpers[X86_H__COUNT];

/*
 * X86_H_SSE descriptor: everything the helper needs to execute one SSE
 * instruction that the lifter does not inline. The memory operand (if any)
 * is the helper's second argument, as a linear address.
 */
enum { X86_PFX_NONE = 0, X86_PFX_66, X86_PFX_F3, X86_PFX_F2 };
#define X86_SSE_DESC(op, map, pfx, reg, rm, mem, rexw, imm8)                       \
    ((uint64_t)(op) | (uint64_t)(map) << 8 | (uint64_t)(pfx) << 10 |               \
     (uint64_t)(reg) << 12 | (uint64_t)(rm) << 16 | (uint64_t)(mem) << 20 |        \
     (uint64_t)(rexw) << 21 | (uint64_t)(imm8) << 24)
#define X86_SSE_OP(d)   ((unsigned)(d) & 0xFFu)
#define X86_SSE_MAP(d)  ((unsigned)((d) >> 8) & 3u)
#define X86_SSE_PFX(d)  ((unsigned)((d) >> 10) & 3u)
#define X86_SSE_REG(d)  ((unsigned)((d) >> 12) & 15u)
#define X86_SSE_RM(d)   ((unsigned)((d) >> 16) & 15u)
#define X86_SSE_MEM(d)  (((d) >> 20) & 1u)
#define X86_SSE_REXW(d) (((d) >> 21) & 1u)
#define X86_SSE_IMM(d)  ((unsigned)((d) >> 24) & 0xFFu)

/* X86_H_X87 descriptor: opcode byte (D8-DF, 9B) | ModRM << 8 | mem << 16. */
#define X86_X87_DESC(op, modrm, mem) ((uint64_t)(op) | (uint64_t)(modrm) << 8 | (uint64_t)(mem) << 16)

/* ---- ISA-private hart state ---------------------------------------------- */

typedef struct x86_dtr { uint64_t base; uint32_t limit; } x86_dtr;
typedef struct x86_sysseg { uint64_t base; uint32_t limit; uint16_t sel, attr; } x86_sysseg;

typedef struct x86_msr_ent { uint32_t msr; uint64_t val; } x86_msr_ent;

/* A tiny direct-mapped cache of page walks (non-architectural; flushed with
 * every uam_cpu_xlate_changed() through xlate_gen, a page's by x86_tlb_flush_page; on a
 * hart whose caches are kept, a CR3 load restamps the entries whose scope it keeps). */
#define X86_TLB_SIZE 256u
typedef struct x86_tlb_ent {
    uint64_t vpage;      /* linear page number, UINT64_MAX = invalid */
    uint64_t ppage;      /* physical page base */
    uint8_t  perm;       /* bit0 writable, bit1 user, bit2 executable */
    uint8_t  shift;      /* log2 of the size of the page the walk found */
    uint8_t  scope;      /* kept harts: the answer's scope (x86_mmu.c); unset on others */
    uint32_t gen;
} x86_tlb_ent;

/* The regions a kept hart's global answers belong to (x86_mmu.c): slot i is scope i + 1. */
#define X86_KEEP_REGIONS 64u

typedef struct x86_state {
    uint64_t cr0, cr2, cr3, cr4, cr8;
    uint64_t efer, xcr0;
    uint64_t dr[8];
    x86_dtr  gdtr, idtr;
    x86_sysseg ldtr, tr;
    uint64_t smbase;              /* SMRAM base; reset value 0x30000 */
    uint64_t smrr_base, smrr_mask;/* IA32_SMRR_PHYSBASE / PHYSMASK (bit 11: valid) */
    uint64_t smm_addr, smm_mask;  /* AMD SMM_ADDR / SMM_MASK (the AMD64 map) */
    uint64_t hwcr;                /* AMD HWCR (the AMD64 map); bit 0 SMMLOCK */
    uint64_t smm_fc;              /* Intel MSR_SMM_FEATURE_CONTROL */
    uint64_t mcg_status;          /* IA32_MCG_STATUS: a machine check the core raised */
    uint64_t apic_base;           /* IA32_APIC_BASE */
    uint64_t apic_base_before;    /* a restore's: the value it replaced (x86_restored) */
    uint64_t kernel_gs_base, star, lstar, cstar, fmask, tsc_aux, pat;
    uint64_t sysenter_cs, sysenter_esp, sysenter_eip;
    uint64_t misc_enable, feature_control;
    uint64_t tsc_offset;          /* TSC = icount + tsc_offset */
    uint64_t mtrr_def_type;
    uint64_t rng;                 /* RDRAND state (deterministic) */

    /* interrupts */
    uint32_t irq_lines;           /* input-line levels, by uam_x86_irq_line */
    bool     nmi_pending, smi_pending, init_pending;
    bool     nmi_blocked;         /* in an NMI handler, until IRET */
    bool     in_smm;
    bool     in_smm_before;       /* a restore's: the value it replaced (x86_restored) */
    bool     powered;             /* reset at least once (x86_reset; INIT keeps it) */
    bool     halted_in_smm;       /* auto-HALT restart in the save state */
    bool     shutdown;            /* triple fault: the hart stops */
    bool     wait_sipi;           /* an application processor waiting for a startup IPI */
    bool     int_shadow;          /* X86_PRIV_SHADOW: no event before the next instruction */
    /* How x86_translate translates: 0, or 1 on a hart whose caches are kept (each answer's
     * scope). Set with the power-on state from cpu->dtlb_scope, which sealing allocates
     * before the reset it does; in this line because translate reads in_smm. */
    uint8_t  xmode;
    /* SMM I/O state (I/O instruction restart): the I/O instruction executing
     * (recorded by X86_H_IO, valid while icount == io_icount), what an SMI
     * it raised latched, and what the SMM handler may restart */
    x86_io   io_cur, io_smi, io_smm;
    uint64_t io_icount;
    bool     smi_io, smm_io;
    bool     sipi_pending;
    uint8_t  sipi_vector;

    /* a fault raised by a helper or SYSRD/SYSWR: delivered by take_exception */
    bool     pend_valid;
    uint8_t  pend_vec;
    bool     pend_has_err;
    bool     pend_noncanon;       /* a #GP(0) of lin_access, for an address that is not canonical */
    uint32_t pend_err;
    /* ... raised after a task switch committed: it belongs to the new task,
     * whose instruction at pend_pc it is reported at */
    bool     pend_in_task;
    uint64_t pend_pc;
    unsigned exc_depth;           /* nesting while delivering (for #DF) */

    /* MSRs nobody implements, stored per the policy */
    x86_msr_ent *msrs; size_t n_msrs, cap_msrs;
    uam_x86_msr_policy msr_policy;
    bool     msr_trace;

    /* x87 register stack, by physical register number (ST(i) is
     * fpr[(TOP + i) & 7]); FCW/FSW/FTW live in the register file. */
    uam_fpv     fpr[8];   /* the 80-bit format (uam/fp.h) */
    uint64_t    fpu_ip, fpu_dp;   /* last instruction / operand pointers (FNSTENV) */
    uint16_t    fpu_op;
    /* MMX registers. They alias the x87 registers' significands on hardware;
     * here they are kept apart and FXSAVE/FXRSTOR carry them in the x87 slots
     * while MMX is in use (`mmx`: an MMX instruction ran since EMMS) */
    uint64_t    mm[8];
    bool        mmx;

    /* ports (uam/isa/x86.h): INTA, SMIACT#, the platform's CPUID */
    uam_port_irq_ack_ref   inta;
    uam_port_notify_ref    smm_port;
    uam_x86_port_cpuid_ref cpuid_port;
    uam_x86_cpuid_info cpuid;
    uam_x86_smm_map    smm_map;   /* the SMRAM save-state map (board-selected) */
    /* board-selected, kept across RESET: the AMD SMM configuration RESET loads
     * (uam_x86_preset_amd_smm) and the SMM code-fetch confinement */
    uint64_t           preset_smm_addr, preset_smm_mask, preset_hwcr;
    bool               smm_confine;
    /* the board's SMRAM windows (uam_x86_set_smram_window); size 0 = unused.
     * Kept across RESET, saved in snapshots */
    struct { uint64_t base, size, flags; } smram_win[UAM_X86_SMRAM_WINDOWS];
    /* the logical processors of this one's package (uam_x86_set_package), in
     * MSR_SMM_BLOCKED/DELAYED bit order; owned copy */
    uam_cpu          **pkg;
    unsigned           n_pkg;

    x86_tlb_ent tlb[X86_TLB_SIZE];
    /* Kept harts: the regions of the global answers (x86_mmu.c), slot i of scope i + 1,
     * assigned as they arrive; emptied with the walk cache (x86_tlb_flush). Not saved. */
    uint64_t keep_region[X86_KEEP_REGIONS];
    unsigned n_keep_regions;
} x86_state;

static inline x86_state *x86_st(uam_cpu *cpu) { return (x86_state *)cpu->isa_state; }

/* ---- shared functions ---------------------------------------------------- */

/* lift entry point (x86_lift.c) */
uam_status x86_lift(uam_lift_ctx *lc);

/* registers (x86_system.c) */
uint32_t x86_get_rflags(uam_cpu *cpu);
void     x86_set_rflags(uam_cpu *cpu, uint32_t v);   /* every bit, no checks */
void     x86_update_priv(uam_cpu *cpu);              /* recompute cpu->priv from state */
void     x86_update_code_key(uam_cpu *cpu);          /* recompute cpu->code_key (CS base) */
uint64_t x86_seg_base(uam_cpu *cpu, unsigned seg);
uint16_t x86_seg_sel(uam_cpu *cpu, unsigned seg);
uint16_t x86_seg_attr(uam_cpu *cpu, unsigned seg);
void     x86_seg_set(uam_cpu *cpu, unsigned seg, uint16_t sel, uint64_t base,
                     uint32_t limit, uint16_t attr);
void     x86_seg_set_real(uam_cpu *cpu, unsigned seg, uint16_t sel);
/* The time-stamp counter before the offset: virtual time (one count per
 * tick, idle time included), or the instruction count without a clock. */
static inline uint64_t x86_tsc_base(const uam_cpu *cpu)
{
    return cpu->clock ? uam_clock_now(cpu->clock) : cpu->icount;
}

static inline uint64_t x86_gpr(uam_cpu *cpu, unsigned r) { return uam_cpu_reg_read(cpu, X86_OFF_GPR(r), 64); }
static inline void x86_set_gpr(uam_cpu *cpu, unsigned r, uint64_t v) { uam_cpu_reg_write(cpu, X86_OFF_GPR(r), 64, v); }
/* current rIP (pc minus CS base) */
static inline uint64_t x86_rip(uam_cpu *cpu) { return cpu->pc - x86_seg_base(cpu, X86_SEG_CS); }

/* SSE float (x86_sse_fp.c). The F profile's fold (uam_isa.fp_fold): the IE ZE OE UE PE of
 * the flags the hart's F ops accumulated (cpu->fp.acc) ORed into MXCSR; both words cleared.
 * DE is not among them: the lifter puts it in MXCSR itself (x86_sse.c). */
void     x86_fp_fold(uam_cpu *cpu);
uint64_t x86_h_stmxcsr(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st);
uint64_t x86_h_ldmxcsr(void *env, uint64_t v, uint64_t b, uint64_t c, uam_status *st);
uint64_t x86_h_sse_check(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st);

/* Record a fault for take_exception (helpers / sysreg handlers); returns UAM_ERR_FAULT. */
uam_status x86_raise(uam_cpu *cpu, unsigned vec, bool has_err, uint32_t err);
/* The status of an access to a stack from C, passed on: a #GP(0) for an address that is not
 * canonical becomes #SS(0). */
uam_status x86_stack_status(uam_cpu *cpu, uam_status st);

/* exceptions and interrupts (x86_system.c) */
void x86_deliver(uam_cpu *cpu, unsigned vec, bool has_err, uint32_t err,
                 bool soft, uint64_t return_pc, bool intn);
/* The hart enters the shutdown state (until INIT or RESET); logs "x86: <why> at pc=...". */
void x86_shutdown(uam_cpu *cpu, const char *why);

/* paging and linear-address memory access from C (x86_mmu.c) */
uam_status x86_translate(uam_cpu *cpu, uint64_t vaddr, uam_xlate_kind kind, uam_xlate *out);
uam_status x86_view(uam_cpu *cpu, uint64_t vaddr, bool store, unsigned priv, uam_xlate *out);
/* Access `size` bytes at a linear address, translating each page. `kind` is LOAD,
 * STORE or DEBUG; `sup` forces a supervisor access (descriptor tables, the
 * interrupt stack frame). On a translation fault, records #PF (CR2 is set by
 * delivery) and returns UAM_ERR_FAULT; for an address that is not canonical #GP(0), with
 * pend_noncanon, before anything is written. */
uam_status x86_lin_read(uam_cpu *cpu, uint64_t lin, unsigned size, uint64_t *val, bool sup);
uam_status x86_lin_write(uam_cpu *cpu, uint64_t lin, unsigned size, uint64_t val, bool sup);
void       x86_tlb_flush(uam_cpu *cpu);
/* A CR3 load of v (MOV to CR3, a task switch): a switch. On a hart whose caches are kept,
 * the global answers of the regions whose path above the page tables is the same under
 * the new root stay, in the data TLB and the walk cache (REDESIGN 18.2.3); every other
 * hart drops everything, as at any change of translation. */
void       x86_cr3_load(uam_cpu *cpu, uint64_t v);
/* INVLPG: drop the cached walks of the page (of whatever size) holding linear address va. */
void       x86_tlb_flush_page(uam_cpu *cpu, uint64_t va);
/* A physical address as the processor emits it: bit 20 cleared under A20M#;
 * outside SMM the SMRR range and the AMD TSeg go to UAM_X86_SMRR_SINK; in SMM
 * an access to an SMRAM window goes to UAM_X86_SMM_VIEW + address (a fetch
 * always, data unless the window is closed for data), and a data access to a
 * TSeg closed by TClose to the sink. */
uint64_t   x86_smram_filter(uam_cpu *cpu, uint64_t pa, bool fetch);
/* In SMM, instruction fetches are checked against SMRAM: Intel's SMM_Code_Chk_En
 * (fetches must stay in the SMRR range), or the board's confinement
 * (uam_x86_set_smm_confine: SMRR, TSeg and ASeg). */
bool       x86_smm_fetch_checked(const x86_state *s);
/* ... and this fetch, at physical address pa, is outside the range allowed. */
bool       x86_smm_fetch_blocked(const x86_state *s, uint64_t pa);

/* descriptors and far transfers (x86_seg.c) */
uam_status x86_load_seg(uam_cpu *cpu, unsigned seg, uint16_t sel);   /* MOV/POP Sreg rules */
/* Load a segment register from its descriptor with only the present check
 * (interrupt delivery, far transfers after their own checks). */
uam_status x86_load_seg_nocheck(uam_cpu *cpu, unsigned seg, uint16_t sel);
/* Read the 8-byte (or, `wide`, 16-byte system) descriptor `sel` names in
 * the GDT or LDT; #GP(sel) if it lies outside the table. */
uam_status x86_read_desc(uam_cpu *cpu, uint16_t sel, uint64_t *lo, uint64_t *hi, bool wide);
void       x86_desc_unpack(uint64_t d, uint64_t *base, uint32_t *limit, uint16_t *attr);
/* Far transfers; each returns the new linear pc. */
/* next_lin: the linear pc after the JMP (where a task switch saves the old task). */
uam_status x86_far_jmp(uam_cpu *cpu, uint16_t sel, uint64_t off, uint64_t next_lin, uint64_t *pc);
uam_status x86_far_call(uam_cpu *cpu, uint16_t sel, unsigned osz, uint64_t off,
                        uint64_t ret_rip, uint64_t *pc);
uam_status x86_retf(uam_cpu *cpu, unsigned osz, unsigned imm16, uint64_t *pc);
uam_status x86_iret(uam_cpu *cpu, unsigned osz, uint64_t next_lin, uint64_t *pc);
uam_status x86_lldt(uam_cpu *cpu, uint16_t sel);
uam_status x86_ltr(uam_cpu *cpu, uint16_t sel);
/* The inner stack for `cpl` (or 64-bit IST slot `ist`) from the current TSS:
 * 64-bit, 32-bit or 16-bit. */
uam_status x86_tss_stack(uam_cpu *cpu, bool lm, unsigned cpl, unsigned ist, uint64_t *sp,
                         uint16_t *ss);
/* Null DS/ES/FS/GS where they name data the new (outer) CPL may not use. */
void       x86_null_outer_segs(uam_cpu *cpu);

/* task switches and the I/O permission bitmap (x86_task.c) */
enum x86_task_reason { X86_TASK_JMP, X86_TASK_CALL, X86_TASK_IRET, X86_TASK_INT };
/* Switch to the task whose TSS selector is `sel` (already found through a
 * gate, if any). `ret` is the linear pc the old task resumes at. For an
 * exception through a task gate, has_err/err is pushed on the new task's
 * stack. On success *pc is the new task's linear pc. */
uam_status x86_task_switch(uam_cpu *cpu, uint16_t sel, enum x86_task_reason why, uint64_t ret,
                           bool has_err, uint32_t err, uint64_t *pc);
/* IN/OUT/INS/OUTS permission: CPL <= IOPL outside virtual-8086 mode, else
 * the TSS I/O permission bitmap; #GP(0) if denied. */
uam_status x86_io_permitted(uam_cpu *cpu, unsigned port, unsigned size);
/* Load the six segment registers of virtual-8086 mode from selectors. */
void       x86_v86_segs(uam_cpu *cpu, const uint16_t sel[X86_NSEG]);
/* LAR (lsl = false) / LSL: sets ZF; the value is valid when ZF = 1 */
uint64_t   x86_lar(uam_cpu *cpu, uint16_t sel, bool lsl);

/* CPUID and MSRs (x86_msr.c) */
void       x86_cpuid(uam_cpu *cpu, uint32_t leaf, uint32_t sub, uint32_t r[4]);
uam_status x86_rdmsr(uam_cpu *cpu, uint32_t msr, uint64_t *val);
uam_status x86_wrmsr(uam_cpu *cpu, uint32_t msr, uint64_t val);
void       x86_cpuid_defaults(uam_x86_cpuid_info *info);
/* CR4's bits for the features CPUID reports (with the board's hook); the rest are reserved. */
uint64_t   x86_cr4_valid(uam_cpu *cpu);

/* x87 (x86_x87.c): the helper, and the 80-bit memory format (exact; FXSAVE, gdb, the state
 * record) */
uint64_t    x86_h_x87(void *env, uint64_t desc, uint64_t lin, uint64_t c, uam_status *st);
uam_fpv     x86_x87_load80(const uint8_t in[10]);
void        x86_x87_store80(uint8_t out[10], uam_fpv v);

/* SMM (x86_smm.c) */
void       x86_smm_enter(uam_cpu *cpu);
/* MSR_SMM_BLOCKED's value: the package's processors in wait-for-SIPI (x86_system.c). */
uint64_t   x86_smm_blocked(uam_cpu *cpu);
/* RSM at RIP rsm_rip; a saved state no processor could be in shuts the hart down. */
uam_status x86_smm_rsm(uam_cpu *cpu, uint64_t rsm_rip, uint64_t *new_pc);

/* the system-register handlers (x86_system.c), shared with helpers */
uam_status x86_sysreg_read(uam_cpu *cpu, uint32_t id, uint64_t *val);
uam_status x86_sysreg_write(uam_cpu *cpu, uint32_t id, uint64_t val);

/* debugger view (x86_gdb.c) */
extern const uam_gdb_arch x86_gdb;

#endif /* UAM_X86_INTERNAL_H */
