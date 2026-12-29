/*
 * uam/ir.h - UAM-IR: the Universal Abstract Machine instruction set.
 *
 * This header is the single contract between frontends (ISA modules that
 * lift guest code) and backends (interpreter, JIT, analysis passes).
 * The normative specification is docs/uam-isa.md; section numbers in the
 * comments below refer to it.
 *
 * Contents:
 *   - opcode table (one X-macro, the only list of opcodes in the code base)
 *   - operand references, instruction and block representation
 *   - register descriptors and helper descriptors
 *   - block builder API (used by lifters and passes)
 *   - verifier and printer
 *
 * Dependencies: common.h, access.h. Nothing else: the IR knows nothing about
 * CPUs, buses, or devices.
 */
#ifndef UAM_IR_H
#define UAM_IR_H

#include <stdio.h>

#include "uam/access.h"
#include "uam/common.h"

/* ------------------------------------------------------------------------ */
/* Opcode table (section 5)                                                  */
/* ------------------------------------------------------------------------ */

/* Result kind of an opcode. */
enum uam_result_kind {
    UAM_RK_NONE,    /* no destination */
    UAM_RK_W,       /* destination has the operating width W */
    UAM_RK_BOOL,    /* destination is 1 bit */
    UAM_RK_SPECIAL, /* depends on flags/descriptor: ST.X -> bool, HELPER -> descriptor */
};

/* Opcode properties (bitmask). */
enum uam_op_prop {
    UAM_P_GUARD  = 1u << 0, /* accepts a guard operand (section 4.1) */
    UAM_P_FAULT  = 1u << 1, /* may fault; constrained by the commit rule (section 8.5) */
    UAM_P_EFFECT = 1u << 2, /* has side effects; never removed or reordered freely */
    UAM_P_TERM   = 1u << 3, /* terminates the block (EXIT only when unguarded) */
    UAM_P_PROF_F = 1u << 4, /* belongs to the F profile (section 7.8): only in blocks of an
                             * ISA that declares UAM_PROFILE_F */
    UAM_P_PROF_V = 1u << 5, /* belongs to the V profile (section 7.9): UAM_PROFILE_V */
};

/*
 * IR profiles (section 11): sets of opcodes beyond the base set, each named by a bit. An
 * ISA module declares the profiles its lifter may emit (uam_isa.profiles), a pass those it
 * knows (uam_pass.profiles); the verifier rejects an op of a profile the block's ISA did
 * not declare (uam_verify_ctx.profiles).
 */
#define UAM_PROFILE_F (1u << 0)   /* scalar binary32 and binary64 floating point */
#define UAM_PROFILE_V (1u << 1)   /* integer vectors in 128-bit slots of the register file */

/*
 * X(name, mnemonic, n_src, result_kind, props)
 *   n_src: number of value operands (a, b, c) the op consumes.
 *
 * New opcodes go at the end, so existing values keep their numbers. The interpreter jumps
 * by opcode number (op_at, src/exec/interp.c): its asserts fail the build when the order
 * here is no longer the one its table has.
 */
#define UAM_OPCODES(X)                                                          \
    /* instruction marker */                                                    \
    X(IMARK,   "imark",   1, UAM_RK_NONE, UAM_P_EFFECT)                         \
    /* register file */                                                         \
    X(GET,     "get",     0, UAM_RK_W,    0)                                    \
    X(PUT,     "put",     1, UAM_RK_NONE, UAM_P_GUARD | UAM_P_EFFECT)           \
    /* memory */                                                                \
    X(LD,      "ld",      1, UAM_RK_W,    UAM_P_GUARD | UAM_P_FAULT | UAM_P_EFFECT) \
    X(ST,      "st",      2, UAM_RK_SPECIAL, UAM_P_GUARD | UAM_P_FAULT | UAM_P_EFFECT) \
    X(AMO,     "amo",     2, UAM_RK_W,    UAM_P_GUARD | UAM_P_FAULT | UAM_P_EFFECT) \
    X(CAS,     "cas",     3, UAM_RK_W,    UAM_P_GUARD | UAM_P_FAULT | UAM_P_EFFECT) \
    X(FENCE,   "fence",   0, UAM_RK_NONE, UAM_P_EFFECT)                         \
    /* arithmetic */                                                            \
    X(ADD,     "add",     2, UAM_RK_W,    0)                                    \
    X(SUB,     "sub",     2, UAM_RK_W,    0)                                    \
    X(MUL,     "mul",     2, UAM_RK_W,    0)                                    \
    X(MULHU,   "mulhu",   2, UAM_RK_W,    0)                                    \
    X(MULHS,   "mulhs",   2, UAM_RK_W,    0)                                    \
    X(UDIV,    "udiv",    2, UAM_RK_W,    0)                                    \
    X(SDIV,    "sdiv",    2, UAM_RK_W,    0)                                    \
    X(UREM,    "urem",    2, UAM_RK_W,    0)                                    \
    X(SREM,    "srem",    2, UAM_RK_W,    0)                                    \
    /* logic */                                                                 \
    X(AND,     "and",     2, UAM_RK_W,    0)                                    \
    X(OR,      "or",      2, UAM_RK_W,    0)                                    \
    X(XOR,     "xor",     2, UAM_RK_W,    0)                                    \
    /* shift / rotate */                                                        \
    X(SHL,     "shl",     2, UAM_RK_W,    0)                                    \
    X(LSHR,    "lshr",    2, UAM_RK_W,    0)                                    \
    X(ASHR,    "ashr",    2, UAM_RK_W,    0)                                    \
    X(ROTR,    "rotr",    2, UAM_RK_W,    0)                                    \
    /* compare */                                                               \
    X(EQ,      "eq",      2, UAM_RK_BOOL, 0)                                    \
    X(NE,      "ne",      2, UAM_RK_BOOL, 0)                                    \
    X(ULT,     "ult",     2, UAM_RK_BOOL, 0)                                    \
    X(ULE,     "ule",     2, UAM_RK_BOOL, 0)                                    \
    X(SLT,     "slt",     2, UAM_RK_BOOL, 0)                                    \
    X(SLE,     "sle",     2, UAM_RK_BOOL, 0)                                    \
    /* carry / overflow */                                                      \
    X(CARRY,   "carry",   2, UAM_RK_BOOL, 0)                                    \
    X(SCARRY,  "scarry",  2, UAM_RK_BOOL, 0)                                    \
    X(SBORROW, "sborrow", 2, UAM_RK_BOOL, 0)                                    \
    /* bit manipulation */                                                      \
    X(CLZ,     "clz",     1, UAM_RK_W,    0)                                    \
    X(CTZ,     "ctz",     1, UAM_RK_W,    0)                                    \
    X(POPCNT,  "popcnt",  1, UAM_RK_W,    0)                                    \
    X(BSWAP,   "bswap",   1, UAM_RK_W,    0)                                    \
    /* conversion */                                                            \
    X(ZEXT,    "zext",    1, UAM_RK_W,    0)                                    \
    X(SEXT,    "sext",    1, UAM_RK_W,    0)                                    \
    X(TRUNC,   "trunc",   1, UAM_RK_W,    0)                                    \
    /* select */                                                                \
    X(SELECT,  "select",  3, UAM_RK_W,    0)                                    \
    /* control */                                                               \
    X(EXIT,    "exit",    1, UAM_RK_NONE, UAM_P_GUARD | UAM_P_EFFECT | UAM_P_TERM) \
    /* system / escape */                                                       \
    X(SYSRD,   "sysrd",   0, UAM_RK_W,    UAM_P_GUARD | UAM_P_FAULT | UAM_P_EFFECT) \
    X(SYSWR,   "syswr",   1, UAM_RK_NONE, UAM_P_GUARD | UAM_P_FAULT | UAM_P_EFFECT) \
    X(TRAP,    "trap",    2, UAM_RK_NONE, UAM_P_GUARD | UAM_P_FAULT | UAM_P_EFFECT | UAM_P_TERM) \
    X(WAIT,    "wait",    1, UAM_RK_NONE, UAM_P_EFFECT | UAM_P_TERM)            \
    X(HELPER,  "helper",  3, UAM_RK_SPECIAL, UAM_P_GUARD | UAM_P_EFFECT)      \
    /* instrumentation (inserted by passes, never by lifters) */                \
    X(COV,     "cov",     2, UAM_RK_NONE, UAM_P_EFFECT)                         \
    X(CMPLOG,  "cmplog",  2, UAM_RK_NONE, UAM_P_EFFECT)                         \
    X(FRAME,   "frame",   3, UAM_RK_NONE, UAM_P_EFFECT)                         \
    /* time (a hart on a cycle clock only) */                                   \
    X(COST,    "cost",    1, UAM_RK_NONE, UAM_P_GUARD | UAM_P_EFFECT)           \
    /* F profile: scalar floating point on base values (section 7.8) */         \
    X(FADD,    "fadd",    3, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_F)       \
    X(FSUB,    "fsub",    3, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_F)       \
    X(FMUL,    "fmul",    3, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_F)       \
    X(FDIV,    "fdiv",    3, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_F)       \
    X(FSQRT,   "fsqrt",   3, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_F)       \
    X(FMA,     "fma",     3, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_F)       \
    X(FCVT,    "fcvt",    3, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_F)       \
    X(FTOI,    "ftoi",    3, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_F)       \
    X(FFROMI,  "ffromi",  3, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_F)       \
    X(FCMP,    "fcmp",    3, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_F)       \
    X(FCLASS,  "fclass",  1, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_F)       \
    X(FENV,    "fenv",    1, UAM_RK_NONE,    UAM_P_EFFECT | UAM_P_PROF_F)       \
    /* V profile: lanes of 128-bit register file slots (section 7.9) */         \
    X(VOP,     "vop",     0, UAM_RK_SPECIAL, UAM_P_EFFECT | UAM_P_PROF_V)

typedef enum uam_opcode {
#define UAM_X_ENUM(name, mn, nsrc, rk, props) UAM_OP_##name,
    UAM_OPCODES(UAM_X_ENUM)
#undef UAM_X_ENUM
    UAM_OP__COUNT
} uam_opcode;

/* Static description of an opcode, indexed by uam_opcode. */
typedef struct uam_opinfo {
    const char *mnemonic;
    uint8_t n_src;
    uint8_t result;   /* enum uam_result_kind */
    uint8_t props;    /* enum uam_op_prop */
} uam_opinfo;

extern const uam_opinfo uam_opinfo_table[UAM_OP__COUNT];

/* ------------------------------------------------------------------------ */
/* Auxiliary-field enumerations                                              */
/* ------------------------------------------------------------------------ */

/* AMO sub-operations (section 6.2). */
typedef enum uam_amo_op {
    UAM_AMO_XCHG, UAM_AMO_ADD, UAM_AMO_AND, UAM_AMO_OR, UAM_AMO_XOR,
    UAM_AMO_SMIN, UAM_AMO_SMAX, UAM_AMO_UMIN, UAM_AMO_UMAX,
    UAM_AMO__COUNT
} uam_amo_op;

/* FENCE kinds (section 6.2). */
typedef enum uam_fence_kind {
    UAM_FENCE_ACQ, UAM_FENCE_REL, UAM_FENCE_FULL, UAM_FENCE_INSN,
} uam_fence_kind;

/* EXIT kinds: analysis hints only (section 7.3). RETRY: no guest control transfer, but
 * the block sending the hart back to run its own code another way (Xtensa's loop-end
 * check stepping instead); block coverage does not take it for a branch. */
typedef enum uam_exit_kind {
    UAM_EXIT_JUMP, UAM_EXIT_CALL, UAM_EXIT_RET, UAM_EXIT_EXC_RETURN, UAM_EXIT_RETRY,
} uam_exit_kind;

/*
 * IMARK flags (the `flags` field on an IMARK instruction).
 *
 * UAM_IMARK_CONT marks an instruction as a *continuation* of the previous one:
 * the executor must not take an asynchronous exit (interrupt / deadline) at
 * this boundary. It is how a frontend keeps an instruction group atomic with
 * respect to interrupts - chiefly a branch and the instruction in its delay
 * slot (MIPS, SPARC), which must retire together or the pending control
 * transfer would be lost. A CONT imark still ends the previous instruction for
 * fault precision and still advances icount.
 */
#define UAM_IMARK_CONT 0x1u

/*
 * COV flags (the `flags` field on a COV instruction; docs/uam-isa.md section 7.5).
 *
 * UAM_COV_SPLIT marks no count but the end of a block cut by a limit: operand a is the
 * pc of the next instruction (any width), and the COV that comes next, if at that pc,
 * does not count (the core's uam_cov_skip_at). It stands right before the block's final
 * EXIT, or before the fences that must directly precede it. b is 0.
 *
 * UAM_COV_ERET marks no count either, but an exception return: it stands before an EXIT
 * of kind EXC_RETURN (fences between), and the COV that comes next may restore an
 * interrupt context (the core's uam_cov_eret; uam_cov_irq_ctx, cpu.h). a and b are 0. The two flags exclude each
 * other.
 */
#define UAM_COV_SPLIT 0x1u
#define UAM_COV_ERET  0x2u

/*
 * FRAME flags (the `flags` field on a FRAME instruction; docs/uam-isa.md section 7.7):
 * exactly one. A FRAME stands before the EXIT it describes (fences and other markers
 * between) and reports that exit to the call tracker (frames.h) when operand b, the
 * exit's guard as a 1-bit value (the immediate 1 if it has none), is 1.
 *   UAM_FRAME_CALL  a = the address the call returns to, c = the call's target;
 *   UAM_FRAME_RET   a = the return's target, c = the pc of the returning instruction;
 *   UAM_FRAME_ERET  an exception return; a and c are 0.
 */
#define UAM_FRAME_CALL 0x1u
#define UAM_FRAME_RET  0x2u
#define UAM_FRAME_ERET 0x4u

/*
 * UAM_IMARK_BREAK asks the executor to stop *before* this instruction, as if
 * an asynchronous exit were pending (it is ignored on the first instruction of
 * a block and on CONT boundaries, where a pc hook fails translation instead:
 * docs/uam-isa.md section 10a). Lifters never set it: the executor sets it
 * on translated blocks to end them at instrumented addresses (PC hooks,
 * breakpoints), so that the hook runs at a block boundary with precise state.
 */
#define UAM_IMARK_BREAK 0x2u

/*
 * Bits 4..15 of an IMARK's flags: the instruction's static cost in cycles of the hart's
 * clock, 1 to UAM_IMARK_COST_MAX; 0 means 1. Set only on blocks of a hart that charges
 * costs on a cycle clock (uam_cost); an instruction-clock hart's blocks never carry it.
 */
#define UAM_IMARK_COST_SHIFT 4
#define UAM_IMARK_COST_MAX   4095u
#define UAM_IMARK_COST_MASK  (UAM_IMARK_COST_MAX << UAM_IMARK_COST_SHIFT)

/*
 * UAM_OP_COST a: the hart's time advances by the value of a (a temp or an immediate of
 * the op's width, 1..64 bits, zero-extended), there. Guardable; an effect: never removed,
 * never moved across an IMARK or an EXIT. Emitted only on blocks of a hart that charges
 * costs on a cycle clock (uam_cost_dyn): a cost known only at run time (a taken branch, a
 * skip, a page crossing), added to the instruction's static cost.
 */

/*
 * An access's offset (bus timing, REDESIGN 23.3): the aux of UAM_OP_LD and of a UAM_OP_ST
 * that is not a store-conditional is the cycle inside its instruction at which the access
 * is made, plus one; 0 is the rule of every other block, the access at the instruction's
 * start plus its static cost plus the dynamic costs that ran before it (its end as then
 * known). The offset counts from the instruction's start plus the dynamic costs (COST ops,
 * a static cost's rest above UAM_IMARK_COST_MAX among them) that ran before the access in
 * IR order, and plus any stall an earlier access of the instruction returned. Set only on
 * blocks of a bus-timed hart (uam_lift_bus); on a cycle clock the executors make the
 * access at that time and then carry on from the instruction's end, a stall the access
 * returned added; the instruction clock's executors ignore it. uam_insn_offset reads it.
 */

/*
 * CMPLOG kind flags (the `flags` field on a CMPLOG instruction, section 7.6): what the
 * guest compared. A difference tested for zero (a flags ISA's compare) is EQ; a sign or
 * overflow test of it is ORDER | SIGNED.
 */
#define UAM_CMP_EQ        0x1u   /* equality: EQ, NE, or a difference tested for zero */
#define UAM_CMP_ORDER     0x2u   /* ordering: ULT, ULE, SLT, SLE, or a borrow/sign test */
#define UAM_CMP_SIGNED    0x4u   /* the ordering is signed */
#define UAM_CMP_IMM       0x8u   /* b is a constant of the code (an immediate) */
#define UAM_CMP_KIND_MASK 0xFu

/*
 * The F profile (docs/uam-isa.md section 7.8). An F op's width W is its operand format: 32
 * (binary32 in 32 bits) or 64 (binary64 in 64 bits); FFROMI's is its result format. Every
 * F op computes as the software float core (uam/fp.h) under the hart's architecture rules
 * (cpu->fp.arch) and ORs the flags it raised into cpu->fp.acc. Every F op is an effect: never
 * removed, merged, folded or moved past an IMARK, an EXIT or another F op; none takes a
 * guard, none faults.
 *
 *   FADD/FSUB/FMUL/FDIV a, b, env   result W, or 32 with UAM_F_RF32 (W 64: rounded once to
 *                                   binary32; 64 again with UAM_F_WIDEN)
 *   FSQRT a, _, env                 as FADD
 *   FMA a, b, c                     a*b + c, one rounding, result as FADD; its environment
 *                                   is the operand of the FENV directly before it; the
 *                                   negations and the NaN order in UAM_F_FMA(neg)
 *   FCVT a, _, env                  to the other format (W 32: a 64-bit result; W 64: a
 *                                   32-bit one, widened again to 64 bits with UAM_F_WIDEN);
 *                                   with UAM_F_EXACT (W 32 only) exact, no env,
 *                                   no flags (a signalling NaN stays signalling)
 *   FTOI a, b, env                  to an integer of 32 bits, or 64 with UAM_F_I64; signed
 *                                   with UAM_F_SIGNED; rounded toward zero with UAM_F_TRUNC,
 *                                   else in env's mode; scaled by 2^UAM_F_SCALE first. An
 *                                   invalid conversion gives the core's saturated value, or
 *                                   with UAM_F_INVCONST operand b (of the result's width;
 *                                   empty otherwise)
 *   FFROMI a, _, env                from the integer a of 32 bits (64 with UAM_F_I64), signed
 *                                   with UAM_F_SIGNED, times 2^UAM_F_SCALE; result W
 *   FCMP a, b [, env]               8 bits: 0 less, 1 equal, 2 greater, 3 unordered;
 *                                   UAM_F_SIGNALLING: every NaN raises INVALID. env may be
 *                                   empty (env 0: only its daz field matters to a compare)
 *   FCLASS a                        8 bits: the class (UAM_FP_C_*, uam/fp.h); no flags
 *   FENV a                          a is the environment of the FMA right after it
 *
 * env, a 32-bit value: rounding mode (enum uam_fp_rm) in bits 0..2, the flush rule (enum
 * uam_fp_ftz_rule) in bits 3..4, denormals-are-zero in bit 5, the wrapped results
 * (UAM_FP_WRAP_*) in bits 6..7; bits 8..31 are ignored. Env 0 is round to nearest, no flush,
 * no wrap.
 *
 * Reports (none on FCLASS, FENV or an exact FCVT), each done inside the op's call of the
 * core (cpu.h, uam_cpu_fp):
 *   UAM_F_REPORT     the op's flags also replace cpu->fp.last (with UAM_FP_LAST_SET)
 *   UAM_F_REPORT_OR  the op's flags are also ORed into cpu->fp.last (with UAM_FP_LAST_SET),
 *                    for a guest instruction made of several rounding steps; not with REPORT
 *   UAM_F_RCLASS     FADD..FMA, FCVT, FFROMI: the class of the result (UAM_FP_C_*, of the
 *                    result's format) replaces cpu->fp.res's class and clears its compare
 *                    outcome (with REPORT: a result report)
 *   UAM_F_RCMP       FCMP: the outcome replaces cpu->fp.res's compare outcome; its class is
 *                    kept (a compare report)
 * UAM_F_WIDEN (with UAM_F_RF32 on FADD..FMA at W 64, and on FCVT at W 64): the binary32
 * result is delivered as the binary64 of the same value (exact, no flags), a 64-bit result.
 */
#define UAM_F_ENV(rm, ftz, daz, wrap) \
    ((uint32_t)(rm) | (uint32_t)(ftz) << 3 | (uint32_t)(daz) << 5 | (uint32_t)(wrap) << 6)
#define UAM_F_RF32         0x1u       /* FADD..FDIV, FSQRT, FMA at W 64: a binary32 result */
#define UAM_F_REPORT       0x2u       /* the flags also go to cpu->fp.last */
#define UAM_F_EXACT        0x4u       /* FCVT at W 32: exact widening */
#define UAM_F_SIGNALLING   0x8u       /* FCMP: a signalling compare */
#define UAM_F_SIGNED       0x10u      /* FTOI, FFROMI: a signed integer */
#define UAM_F_TRUNC        0x20u      /* FTOI: toward zero, whatever env's mode */
#define UAM_F_I64          0x40u      /* FTOI: a 64-bit result; FFROMI: a 64-bit source */
#define UAM_F_INVCONST     0x80u      /* FTOI: an invalid conversion gives operand b */
#define UAM_F_FMA_SHIFT    4u         /* FMA: UAM_FP_NEG_* and UAM_FP_ORDER_ADB (uam/fp.h) */
#define UAM_F_FMA(neg)     (((uint32_t)(neg) & 0xFu) << UAM_F_FMA_SHIFT)
#define UAM_F_SCALE_SHIFT  8u         /* FTOI, FFROMI: the scale, a signed byte */
#define UAM_F_SCALE(s)     (((uint32_t)(s) & 0xFFu) << UAM_F_SCALE_SHIFT)
#define UAM_F_REPORT_OR    0x10000u   /* the flags ORed into cpu->fp.last */
#define UAM_F_RCLASS       0x20000u   /* the result's class to cpu->fp.res */
#define UAM_F_RCMP         0x40000u   /* FCMP: the outcome to cpu->fp.res */
#define UAM_F_WIDEN        0x80000u   /* with RF32: the result widened to binary64 */
/* The aux bits an op's entry point reads at run time (uam_fpj_*_x, fp_call.h). */
#define UAM_F_XBITS        (UAM_F_REPORT_OR | UAM_F_RCLASS | UAM_F_RCMP | UAM_F_WIDEN)
static inline int uam_f_scale(uint32_t aux) { return (int8_t)(uint8_t)(aux >> UAM_F_SCALE_SHIFT); }

/* The width of an F op's result (0: none) from its opcode, width W and aux. */
unsigned uam_fop_dst_width(uam_opcode op, unsigned w, uint32_t aux);

/*
 * The V profile (docs/uam-isa.md section 7.9): one opcode, VOP, whose operands and result are
 * 128-bit slots of the register file, not temporaries. A slot is 16 bytes at a multiple of 16,
 * a little-endian 128-bit integer; it holds 128 / W lanes of W bits, W the op's width.
 *
 *   flags   the operation (uam_vop_op) in bits 0..7, its immediate in bits 8..15
 *   aux     four slot numbers (offset / 16), a byte each: d in bits 0..7, then a, b, c; the
 *           slots an operation does not read are 0
 *   dst     empty, or a 32-bit summary of the result, where the operation has one
 *
 * It reads its sources whole before it writes d, which may be one of them, and touches
 * nothing else of the register file. It is an effect in the block's order, as a PUT is (so
 * nothing that may fault follows it in an instruction); it takes no guard and never faults.
 * There is no 128-bit access: uam_vld and uam_vst emit two 64-bit ones.
 *
 * X(name, mnemonic, sources, lane widths, immediate, summary), of which
 *   lane widths   the sum of W / 8 over those it has
 *   immediate     UAM_VI_*: what it may be (0 where there is none)
 *   summary       1: UAM_V_SATURATED if a lane was limited; 2: UAM_V_ALL if every bit of the
 *                 result is 1, UAM_V_NONE if none is
 *
 * x, y, z are the same lane of a, b, c. Lanes and bytes are numbered from the most significant
 * end, 0 first. Every sum, difference and product is cut to its lane unless it says
 * otherwise; "limited" is replaced by the nearest value the lane can hold, as an unsigned or
 * a signed number.
 */
#define UAM_VOPS(X)                                                                             \
    X(AND,     "and",     2, 8,  NONE,    0)  /* x & y */                                       \
    X(ANDC,    "andc",    2, 8,  NONE,    0)  /* x & ~y */                                      \
    X(OR,      "or",      2, 8,  NONE,    0)  /* x | y */                                       \
    X(XOR,     "xor",     2, 8,  NONE,    0)  /* x ^ y */                                       \
    X(NOR,     "nor",     2, 8,  NONE,    0)  /* ~(x | y) */                                    \
    X(SEL,     "sel",     3, 8,  NONE,    0)  /* y's bit where z's is 1, else x's */            \
    X(ADD,     "add",     2, 15, NONE,    0)  /* x + y */                                       \
    X(SUB,     "sub",     2, 15, NONE,    0)  /* x - y */                                       \
    X(ADDUS,   "addus",   2, 15, NONE,    1)  /* x + y, limited, unsigned */                    \
    X(ADDSS,   "addss",   2, 15, NONE,    1)  /* ... signed */                                  \
    X(SUBUS,   "subus",   2, 15, NONE,    1)  /* x - y, limited, unsigned */                    \
    X(SUBSS,   "subss",   2, 15, NONE,    1)  /* ... signed */                                  \
    X(ADDC,    "addc",    2, 15, NONE,    0)  /* the carry out of x + y: 1 or 0 */              \
    X(SUBC,    "subc",    2, 15, NONE,    0)  /* that of x + ~y + 1: 1 if x >= y, unsigned */   \
    X(AVGU,    "avgu",    2, 15, NONE,    0)  /* (x + y + 1) >> 1, the sum whole, unsigned */   \
    X(AVGS,    "avgs",    2, 15, NONE,    0)  /* ... signed */                                  \
    X(MINU,    "minu",    2, 15, NONE,    0)  /* the lesser, unsigned */                        \
    X(MINS,    "mins",    2, 15, NONE,    0)  /* ... signed */                                  \
    X(MAXU,    "maxu",    2, 15, NONE,    0)  /* the greater, unsigned */                       \
    X(MAXS,    "maxs",    2, 15, NONE,    0)  /* ... signed */                                  \
    X(CMPEQ,   "cmpeq",   2, 15, NONE,    2)  /* all ones if x == y, else 0 */                  \
    X(CMPGTU,  "cmpgtu",  2, 15, NONE,    2)  /* ... x > y, unsigned */                         \
    X(CMPGTS,  "cmpgts",  2, 15, NONE,    2)  /* ... signed */                                  \
    /* by the count y: as SHL, LSHR and ASHR take one (W or more shifts every bit out, SAR     \
     * leaving the sign), or as the immediate says: by y mod W, y mod 2W or -y mod 2W */        \
    X(SHL,     "shl",     2, 15, MODULO,  0)  /* x << y */                                      \
    X(SHR,     "shr",     2, 15, MODULO,  0)  /* x >> y, zeros in */                            \
    X(SAR,     "sar",     2, 15, MODULO,  0)  /* x >> y, the sign in */                         \
    X(ROTL,    "rotl",    2, 15, NONE,    0)  /* x rotated left by y mod W */                   \
    X(SHLI,    "shli",    1, 15, SHIFT,   0)  /* the same by the immediate, below W */          \
    X(SHRI,    "shri",    1, 15, SHIFT,   0)                                                    \
    X(SARI,    "sari",    1, 15, SHIFT,   0)                                                    \
    X(ROTLI,   "rotli",   1, 15, SHIFT,   0)                                                    \
    X(BSHL,    "bshl",    1, 1,  BYTES,   0)  /* a << 8 * imm, as one integer */                \
    X(BSHR,    "bshr",    1, 1,  BYTES,   0)  /* a >> 8 * imm, zeros in */                      \
    X(CONCAT,  "concat",  2, 1,  BYTES,   0)  /* the 16 bytes from byte imm of a, b on */       \
    X(SPLAT,   "splat",   1, 15, LANE,    0)  /* lane imm of a in every lane */                 \
    /* byte by byte: of the 32 bytes of a, then b, the one z's low five bits number; with the  \
     * immediate UAM_V_CONSTANTS a z from 0x80 up stands for a byte itself: 0 below 0xC0,       \
     * 0xFF below 0xE0, else 0x80 */                                                            \
    X(PERM,    "perm",    3, 1,  PERM,    0)                                                    \
    X(MERGEH,  "mergeh",  2, 15, NONE,    0)  /* a's lane 0, b's 0, a's 1, b's 1, ... */        \
    X(MERGEL,  "mergel",  2, 15, NONE,    0)  /* the same of the lanes of the lower halves */   \
    /* a's lanes, then b's, each in W / 2 bits */                                               \
    X(PACK,    "pack",    2, 14, NONE,    0)  /* the low half of the lane */                    \
    X(PACKUU,  "packuu",  2, 14, NONE,    1)  /* unsigned, limited to unsigned */               \
    X(PACKSU,  "packsu",  2, 14, NONE,    1)  /* signed, limited to unsigned */                 \
    X(PACKSS,  "packss",  2, 14, NONE,    1)  /* signed, limited to signed */                   \
    X(UNPACKH, "unpackh", 1, 7,  NONE,    0)  /* a's upper half's lanes, signed, in 2 * W bits */ \
    X(UNPACKL, "unpackl", 1, 7,  NONE,    0)  /* ... its lower half's */                        \
    X(MUL,     "mul",     2, 15, NONE,    0)  /* x * y */                                       \
    X(MULADD,  "muladd",  3, 15, NONE,    0)  /* x * y + z */                                   \
    /* whole products, in 2 * W bits, of every second lane */                                   \
    X(MULEU,   "muleu",   2, 7,  NONE,    0)  /* the lanes 0, 2, ..., unsigned */               \
    X(MULES,   "mules",   2, 7,  NONE,    0)  /* ... signed */                                  \
    X(MULOU,   "mulou",   2, 7,  NONE,    0)  /* the lanes 1, 3, ..., unsigned */               \
    X(MULOS,   "mulos",   2, 7,  NONE,    0)  /* ... signed */                                  \
    /* in each 32 bits: c's and the products of a's and b's lanes there, the sum exact before  \
     * it is cut, or limited with UAM_V_SATURATE, as signed as a's lanes */                     \
    X(MSUM,    "msum",    3, 3,  MSUM,    1)                                                    \
    X(ABSDU,   "absdu",   2, 15, NONE,    0)  /* the greater less the lesser, unsigned */       \
    /* the products of MULEU, MULES, MULOU and MULOS plus c's lanes of 2 * W bits, cut */       \
    X(MULAEU,  "mulaeu",  3, 7,  NONE,    0)                                                    \
    X(MULAES,  "mulaes",  3, 7,  NONE,    0)                                                    \
    X(MULAOU,  "mulaou",  3, 7,  NONE,    0)                                                    \
    X(MULAOS,  "mulaos",  3, 7,  NONE,    0)

typedef enum uam_vop_op {
#define UAM_X_ENUM(name, mn, nsrc, widths, imm, sum) UAM_V_##name,
    UAM_VOPS(UAM_X_ENUM)
#undef UAM_X_ENUM
    UAM_V__COUNT
} uam_vop_op;

/* What an operation's immediate may be. */
enum uam_vop_imm {
    UAM_VI_NONE,     /* 0 */
    UAM_VI_MODULO,   /* 0, UAM_V_MODULO, UAM_V_MODULO_2W or UAM_V_NEGATED_2W */
    UAM_VI_SHIFT,    /* a count below the lane width */
    UAM_VI_BYTES,    /* a number of bytes, 0 to 15 */
    UAM_VI_LANE,     /* the number of a lane */
    UAM_VI_MSUM,     /* any of UAM_V_A_SIGNED, _B_SIGNED and _SATURATE */
    UAM_VI_PERM,     /* 0 or UAM_V_CONSTANTS */
};
/* SHL, SHR, SAR: the count is y modulo the lane width; or y, or -y, modulo twice that, of
 * which the upper half shifts every bit out. One of them, not a mask. */
#define UAM_V_MODULO     1u
#define UAM_V_MODULO_2W  2u
#define UAM_V_NEGATED_2W 3u
#define UAM_V_CONSTANTS 1u   /* PERM: bytes of c from 0x80 up stand for 0, 0xFF and 0x80 */
#define UAM_V_A_SIGNED  1u   /* MSUM: a's lanes and c's are signed */
#define UAM_V_B_SIGNED  2u   /* MSUM: b's lanes are signed */
#define UAM_V_SATURATE  4u   /* MSUM: the sums are limited */

/* The summary. UAM_V_SATURATED is made to be ORed into a sticky flag. */
#define UAM_V_SATURATED 1u
#define UAM_V_ALL       1u
#define UAM_V_NONE      2u

/* Static description of an operation, indexed by uam_vop_op. */
typedef struct uam_vopinfo {
    const char *name;
    uint8_t n_src;     /* the slots it reads: a, a and b, or all three */
    uint8_t widths;    /* W / 8 of each lane width it has, ORed */
    uint8_t imm;       /* enum uam_vop_imm */
    uint8_t summary;   /* 0: none; 1, 2: above */
} uam_vopinfo;

extern const uam_vopinfo uam_vopinfo_table[UAM_V__COUNT];

#define UAM_VOP_SLOT_BYTES 16u

/* May operation op at lane width w have the immediate imm? */
bool uam_vop_imm_ok(uam_vop_op op, unsigned w, unsigned imm);

/* TRAP classes (section 7.3). */
typedef enum uam_trap_class {
    UAM_TRAP_EXCEPTION, /* guest exception: isa->take_exception(cause, tval) */
    UAM_TRAP_DEBUG,     /* stop into the emulator's debugger */
    UAM_TRAP_HALT,      /* stop emulation; cause is the exit status */
} uam_trap_class;

/* ------------------------------------------------------------------------ */
/* Operands, instructions, blocks (sections 3, 4, appendix A)                */
/* ------------------------------------------------------------------------ */

/*
 * An operand reference: none, a temporary index, or an immediate (index into
 * the block's immediate pool, tagged with UAM_IMM_BIT).
 */
typedef uint32_t uam_ref;
#define UAM_REF_NONE  0xFFFFFFFFu
#define UAM_IMM_BIT   0x80000000u

static inline bool uam_ref_is_none(uam_ref r) { return r == UAM_REF_NONE; }
static inline bool uam_ref_is_imm(uam_ref r)  { return r != UAM_REF_NONE && (r & UAM_IMM_BIT); }
static inline bool uam_ref_is_temp(uam_ref r) { return !(r & UAM_IMM_BIT); }
static inline uint32_t uam_ref_index(uam_ref r) { return r & ~UAM_IMM_BIT; }

typedef struct uam_insn {
    uint8_t  op;      /* uam_opcode */
    uint8_t  width;   /* operating width W: 1, 8, 16, 32, 64 */
    uint16_t flags;   /* memory access attributes (access.h) */
    uint32_t aux;     /* opcode-specific: reg offset, sysreg/helper id, subop, kind, len */
    uam_ref  guard, dst, a, b, c;
} uam_insn;

/* An LD's or ST's offset plus one (above, "An access's offset"), 0 if it has none. */
static inline unsigned uam_insn_offset(const uam_insn *in)
{
    return (in->op == UAM_OP_LD || (in->op == UAM_OP_ST && !(in->flags & UAM_ACC_X)))
         ? in->aux : 0;
}

/* A VOP's operation, immediate, and the register file offset of a slot: 0 d, 1 a, 2 b, 3 c. */
static inline uam_vop_op uam_vop_kind(const uam_insn *in) { return (uam_vop_op)(in->flags & 0xFFu); }
static inline unsigned uam_vop_imm(const uam_insn *in) { return in->flags >> 8; }
static inline uint32_t uam_vop_slot(const uam_insn *in, unsigned k)
{
    return (in->aux >> 8 * k & 0xFFu) * UAM_VOP_SLOT_BYTES;
}

typedef struct uam_block {
    uint64_t  guest_pc;     /* address of the first guest instruction */
    uint8_t   addr_width;   /* guest address width AW (32 or 64) */
    uint32_t  n_insn;
    uint32_t  n_temp;
    uint32_t  n_imm;
    uint32_t  n_guest;      /* number of guest instructions (IMARKs) */
    uam_insn *insn;
    uint8_t  *temp_width;   /* width of each temporary */
    uint64_t *imm;          /* immediate pool */
    uint32_t  n_pages;      /* code pages covered (section 8.6), at most 2 */
    uint64_t  page[2];
    uint64_t  page_gen[2];  /* bus page generations when translated */
    uint8_t   page_shift;   /* the largest uam_xlate.page_shift its code was fetched through */
    /* Opaque per-block state owned by an execution backend (e.g. the JIT's
     * compiled code or a "do not compile" marker). Freed with the block. */
    void     *backend;
    void    (*backend_free)(void *backend);
} uam_block;

void uam_block_free(uam_block *blk);

/* An IMARK's static cost in cycles (UAM_IMARK_COST_SHIFT): 1 unless it carries another. */
static inline uint32_t uam_imark_cost(const uam_insn *in)
{
    const uint32_t c = (uint32_t)in->flags >> UAM_IMARK_COST_SHIFT;
    return c ? c : 1;
}

/* ------------------------------------------------------------------------ */
/* Register and helper descriptors (sections 3.2, 7.4)                       */
/* ------------------------------------------------------------------------ */

typedef enum uam_reg_class {
    UAM_REG_GPR, UAM_REG_FLAG, UAM_REG_SYS_SHADOW, UAM_REG_OTHER,
} uam_reg_class;

typedef struct uam_regdesc {
    const char *name;
    uint32_t offset;   /* byte offset in the register file */
    uint8_t  width;    /* bits */
    uint8_t  cls;      /* uam_reg_class */
} uam_regdesc;

enum uam_helper_effect {
    UAM_HELPER_PURE         = 0,
    UAM_HELPER_READS_STATE  = 1u << 0,
    UAM_HELPER_WRITES_STATE = 1u << 1,
    UAM_HELPER_MAY_FAULT    = 1u << 2,
};

/*
 * A helper implementation. `env` is the executing hart (opaque to the IR).
 * On failure the helper stores a non-OK status in *st and the instruction
 * faults precisely.
 */
typedef uint64_t (*uam_helper_fn)(void *env, uint64_t a, uint64_t b, uint64_t c,
                                  uam_status *st);

typedef struct uam_helper_desc {
    const char   *name;
    uint8_t       n_args;        /* 0..3 */
    uint8_t       arg_width[3];
    uint8_t       result_width;  /* 0 = no result */
    uint8_t       effect;        /* enum uam_helper_effect */
    uam_helper_fn fn;
    /* The most bus accesses one call makes as the hart (uam_bus_read, uam_bus_write; a read
     * as a debugger reads, UAM_ACC_DEBUG, stalls nothing and is not counted), whatever its
     * arguments: on a hart on a cost table whose machine declares stalls, the time limit's
     * rule adds the stall allowance for each, as for an LD or ST (REDESIGN 23.18). An
     * exception the helper raises is its ISA's entry_accesses (isa.h), not counted here. */
    uint32_t      accesses;
} uam_helper_desc;

/* A table of helpers; HELPER's aux field indexes into it. */
typedef struct uam_helper_table {
    const uam_helper_desc *desc;
    uint32_t count;
} uam_helper_table;

/* ------------------------------------------------------------------------ */
/* Block builder                                                             */
/* ------------------------------------------------------------------------ */

/*
 * The builder accumulates one block. Usage:
 *
 *     uam_builder b;
 *     uam_builder_init(&b, 32);
 *     uam_builder_begin(&b, pc);
 *     uam_imark(&b, pc, 4);
 *     uam_ref x = uam_get(&b, 32, OFF_A0);
 *     uam_put(&b, 32, OFF_A1, uam_binop(&b, UAM_OP_ADD, 32, x, uam_imm(&b, 1)), UAM_REF_NONE);
 *     uam_exit(&b, UAM_REF_NONE, uam_imm(&b, pc + 4), UAM_EXIT_JUMP);
 *     uam_block *blk = uam_builder_finish(&b);
 *
 * The builder does not validate. Run uam_verify() on the finished block.
 */
typedef struct uam_builder {
    uint64_t  guest_pc;
    uint8_t   addr_width;
    uint32_t  n_guest;
    uam_insn *insn;  uint32_t n_insn, cap_insn;
    uint8_t  *tw;    uint32_t n_temp, cap_temp;
    uint64_t *imm;   uint32_t n_imm,  cap_imm;
    uint32_t  n_pages;
    uint64_t  page[2];
    bool      oom;   /* sticky allocation failure; finish() returns NULL */
    /* The block is for a hart that charges costs on a cycle clock (uam_lift_cycles): set by
     * the executor at sealing, kept by uam_builder_begin. In what was the struct's tail
     * padding: its size and every other member's offset are as they were. */
    bool      costs;
    /* The block is for a bus-timed hart (uam_lift_bus): set by the executor at sealing, kept
     * by uam_builder_begin; bus_off, the offset plus one uam_bus_at gave the next access (0:
     * none). In the tail padding too. */
    bool      bus;
    uint16_t  bus_off;
} uam_builder;

void      uam_builder_init(uam_builder *b, unsigned addr_width);
void      uam_builder_free(uam_builder *b);
void      uam_builder_begin(uam_builder *b, uint64_t guest_pc);
uam_block *uam_builder_finish(uam_builder *b);

/* Record that the block's code lies on the page containing `page_addr`.
 * Returns false if the block would cover more than two pages. */
bool      uam_builder_add_page(uam_builder *b, uint64_t page_base);

/* Allocate a temporary of the given width without emitting anything. */
uam_ref   uam_builder_new_temp(uam_builder *b, unsigned width);
unsigned  uam_builder_ref_width(const uam_builder *b, uam_ref r); /* 0 for immediates */

/* Immediate operand. The value is stored as given; it must fit its use. */
uam_ref   uam_imm(uam_builder *b, uint64_t value);

/* Generic emitter. dst_width = 0 means no destination. Returns dst or NONE. */
uam_ref uam_emit(uam_builder *b, uam_opcode op, unsigned width, unsigned flags,
                 uint32_t aux, uam_ref guard, uam_ref a, uam_ref bb, uam_ref c,
                 unsigned dst_width);

/* Convenience emitters; each maps 1:1 onto an opcode. */
void    uam_imark(uam_builder *b, uint64_t pc, unsigned len);
void    uam_imark_cont(uam_builder *b, uint64_t pc, unsigned len); /* UAM_IMARK_CONT (delay slots) */
uam_ref uam_get(uam_builder *b, unsigned w, uint32_t reg_off);
void    uam_put(uam_builder *b, unsigned w, uint32_t reg_off, uam_ref v, uam_ref guard);
uam_ref uam_ld(uam_builder *b, unsigned w, unsigned flags, uam_ref addr, uam_ref guard);
void    uam_st(uam_builder *b, unsigned w, unsigned flags, uam_ref addr, uam_ref v, uam_ref guard);
uam_ref uam_stx(uam_builder *b, unsigned w, unsigned flags, uam_ref addr, uam_ref v, uam_ref guard);
uam_ref uam_amo(uam_builder *b, unsigned w, unsigned flags, uam_amo_op sub, uam_ref addr, uam_ref v, uam_ref guard);
uam_ref uam_cas(uam_builder *b, unsigned w, unsigned flags, uam_ref addr, uam_ref expect, uam_ref nv, uam_ref guard);
void    uam_fence(uam_builder *b, uam_fence_kind kind);
uam_ref uam_binop(uam_builder *b, uam_opcode op, unsigned w, uam_ref x, uam_ref y);
uam_ref uam_unop(uam_builder *b, uam_opcode op, unsigned w, uam_ref x);
uam_ref uam_select(uam_builder *b, unsigned w, uam_ref cond, uam_ref x, uam_ref y);
void    uam_exit(uam_builder *b, uam_ref guard, uam_ref target, uam_exit_kind kind);
uam_ref uam_sysrd(uam_builder *b, unsigned w, uint32_t id, uam_ref guard);
void    uam_syswr(uam_builder *b, unsigned w, uint32_t id, uam_ref v, uam_ref guard);
void    uam_trap(uam_builder *b, uam_ref guard, uam_trap_class cls, uam_ref cause, uam_ref tval);
void    uam_wait(uam_builder *b, uam_ref next_pc);
uam_ref uam_helper(uam_builder *b, const uam_helper_table *ht, uint32_t id,
                   uam_ref a, uam_ref bb, uam_ref c, uam_ref guard);
/* F profile (section 7.8). uam_fop: any F op but FMA and FENV, its destination sized by
 * uam_fop_dst_width (NONE for an operand the op leaves empty). uam_fma: FENV env, then
 * FMA a, b, c. */
uam_ref uam_fop(uam_builder *b, uam_opcode op, unsigned w, uint32_t aux, uam_ref a,
                uam_ref bb, uam_ref env);
uam_ref uam_fma(uam_builder *b, unsigned w, uint32_t aux, uam_ref a, uam_ref bb, uam_ref c,
                uam_ref env);

/* V profile (section 7.9). uam_vop: d, a, bb and c are offsets of slots in the register file
 * (multiples of 16 below 4096: others make a block the verifier refuses), 0 for those the
 * operation does not read; its summary if asked for, else NONE. */
uam_ref uam_vop(uam_builder *b, uam_vop_op op, unsigned w, unsigned imm, uint32_t d, uint32_t a,
                uint32_t bb, uint32_t c, bool summary);
/* 16 bytes at addr to slot `off` or from it: two 64-bit accesses with `flags` (big-endian with
 * UAM_ACC_BE: the first byte in memory is the slot's most significant), the one at addr
 * first, each with every rule of an LD or ST. A load writes the slot after both. addr is of
 * the block's address width; the caller sees to it that addr + 8 does not wrap where its
 * architecture says something else. */
void    uam_vld(uam_builder *b, unsigned flags, uint32_t off, uam_ref addr);
void    uam_vst(uam_builder *b, unsigned flags, uam_ref addr, uint32_t off);

/*
 * Costs (a hart on a cycle clock). uam_lift_cycles: does this block charge costs (a hart
 * on a cycle clock that charges its model's costs, not one cycle per instruction)? A
 * lifter computes a dynamic cost's operand only when it does. uam_cost: the static cost
 * of the last IMARK, in cycles (0 and 1 both mean one; a cost above UAM_IMARK_COST_MAX is
 * the IMARK's maximum and a COST of the rest, emitted where the call stands). uam_cost_dyn: emit
 * UAM_OP_COST a under `guard` (UAM_REF_NONE: always). Both do nothing on a block that does
 * not charge costs, so a lifter calls them unconditionally and the blocks of every other
 * hart are what they would be without the calls.
 */
bool    uam_lift_cycles(const uam_builder *b);
void    uam_cost(uam_builder *b, uint32_t cycles);
void    uam_cost_dyn(uam_builder *b, uam_ref a, uam_ref guard);

/*
 * Bus timing (REDESIGN 23.3; "An access's offset" above). uam_lift_bus: is the block
 * translated with offsets (a bus-timed hart, uam_hart_set_bus_timing; its blocks charge
 * costs too)? uam_bus_at: the next uam_ld or uam_st (not a store-conditional) of the
 * instruction is made at cycle `offset` of it (below 65535); uam_imark drops one not
 * taken. It does nothing on a block without bus timing, but a lifter calls it, and
 * computes what it needs for it, only behind uam_lift_bus, so that every other block is
 * what it was. A dummy access (one the processor makes and discards) is lifted, behind
 * uam_lift_bus, as an access like any other.
 */
bool    uam_lift_bus(const uam_builder *b);
void    uam_bus_at(uam_builder *b, unsigned offset);

/* ------------------------------------------------------------------------ */
/* Optimizer                                                                 */
/* ------------------------------------------------------------------------ */

/*
 * Local, semantics-preserving optimization of a verified block, in place: constant
 * and copy propagation, constant folding, algebraic identities and peepholes,
 * common-subexpression elimination, register forwarding (GET after GET/PUT of the
 * same register), constant guards, unreachable-code and dead-code removal, and
 * removal of a PUT that a later PUT of the same guest instruction overwrites before
 * anything can observe it. Other side effects, IMARKs and the order of the remaining
 * PUTs are kept, so the result still verifies and behaves identically. Returns false on allocation failure (the
 * block is then unusable).
 */
bool uam_optimize(uam_block *blk);

/* ------------------------------------------------------------------------ */
/* Verifier (section 8) and printer (section 12)                             */
/* ------------------------------------------------------------------------ */

typedef struct uam_verify_ctx {
    size_t                  regfile_size;   /* bound for GET/PUT */
    const uam_helper_table *helpers;        /* may be NULL if no HELPER ops */
    uint32_t                max_guest_insns;/* 0 = unlimited */
    uint32_t                profiles;       /* UAM_PROFILE_*: what the block's ISA declared */
    /* The block was built with bus timing (uam_lift_bus): only then may an LD or ST carry
     * an offset, which must be below its instruction's static cost plus the dynamic costs
     * that can run after it in the instruction (its last access is before its end). */
    bool                    bus;
} uam_verify_ctx;

/* Returns true if the block is well formed; otherwise writes a reason. */
bool uam_verify(const uam_block *blk, const uam_verify_ctx *ctx, char *err, size_t errlen);

typedef struct uam_print_ctx {
    const uam_regdesc      *regs;     /* optional: names for GET/PUT offsets */
    size_t                  n_regs;
    const uam_helper_table *helpers;  /* optional: names for HELPER ids */
} uam_print_ctx;

void uam_print_insn(FILE *out, const uam_block *blk, const uam_insn *in, const uam_print_ctx *ctx);
void uam_print_block(FILE *out, const uam_block *blk, const uam_print_ctx *ctx);

#endif /* UAM_IR_H */
