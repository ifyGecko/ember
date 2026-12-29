/*
 * jit_a64_vop.c - V ops as Advanced SIMD instructions (docs/uam-isa.md section 7.9) for the
 * AArch64 code generator (jit_a64.c). vop.c is the definition; test_vprofile and test_jitdiff
 * check that what is emitted here computes the same bits, and tests/unit/vop_enc.py that
 * every encoding is the instruction the tables below name.
 *
 * Advanced SIMD is part of the base architecture, and every operation has a sequence in it:
 * there is one level (UAM_JIT_V_NEON), and none (UAM_JIT_VNATIVE=0), for the tests.
 *
 * Registers: v0 to v7 are the templates' scratch, v16 to v31 hold slots (jit_vop.c); v8 to
 * v15, whose low halves a function has to keep, are not touched. Of the general registers
 * only x0 and x1 (scratch everywhere) are written, and the result's.
 *
 * Notation: lanes are numbered from the most significant end in the IR, so the "even" lane of
 * a pair is its upper half here, and a's lanes of a pack or merge are the upper ones.
 */
#if (defined(__aarch64__) && defined(__AARCH64EL__)) || defined(UAM_VOP_ENC_TEST)

#include "jit_impl.h"

#include <stdlib.h>
#include <string.h>

/* ---- instructions --------------------------------------------------------------- */

/* Every opcode is that of the 16-byte form, or of the one that reads or writes the lower
 * half, with 0 for the registers and the lanes' size. The last argument is the lane widths
 * there are, a bit each (1: 8, 2: 16, 4: 32, 8: 64 bits). */

/* X(name, mnemonic, opcode, widths): op d.T, n.T, m.T */
#define A64V_SAME(X)                                                                        \
    X(ADD, "add", 0x4E208400u, 15)       X(SUB, "sub", 0x6E208400u, 15)                     \
    X(SQADD, "sqadd", 0x4E200C00u, 15)   X(UQADD, "uqadd", 0x6E200C00u, 15)                 \
    X(SQSUB, "sqsub", 0x4E202C00u, 15)   X(UQSUB, "uqsub", 0x6E202C00u, 15)                 \
    X(SRHADD, "srhadd", 0x4E201400u, 7)  X(URHADD, "urhadd", 0x6E201400u, 7)                \
    X(SMAX, "smax", 0x4E206400u, 7)      X(UMAX, "umax", 0x6E206400u, 7)                    \
    X(SMIN, "smin", 0x4E206C00u, 7)      X(UMIN, "umin", 0x6E206C00u, 7)                    \
    X(UABD, "uabd", 0x6E207400u, 7)                                                         \
    X(CMEQ, "cmeq", 0x6E208C00u, 15)     X(CMHS, "cmhs", 0x6E203C00u, 15)                   \
    X(CMGT, "cmgt", 0x4E203400u, 15)     X(CMHI, "cmhi", 0x6E203400u, 15)                   \
    X(SSHL, "sshl", 0x4E204400u, 15)     X(USHL, "ushl", 0x6E204400u, 15)                   \
    X(MUL, "mul", 0x4E209C00u, 7)        X(MLA, "mla", 0x4E209400u, 7)                      \
    X(ADDP, "addp", 0x4E20BC00u, 15)     X(UMAXP, "umaxp", 0x6E20A400u, 7)                  \
    X(UMINP, "uminp", 0x6E20AC00u, 7)                                                       \
    X(ZIP1, "zip1", 0x4E003800u, 15)     X(ZIP2, "zip2", 0x4E007800u, 15)                   \
    X(UZP1, "uzp1", 0x4E001800u, 15)     X(UZP2, "uzp2", 0x4E005800u, 15)
/* X(name, mnemonic, opcode): op d.16b, n.16b, m.16b */
#define A64V_LOGIC(X)                                                                       \
    X(AND, "and", 0x4E201C00u)           X(BIC, "bic", 0x4E601C00u)                         \
    X(ORR, "orr", 0x4EA01C00u)           X(EOR, "eor", 0x6E201C00u)                         \
    X(BSL, "bsl", 0x6E601C00u)
/* op d.T, n.T */
#define A64V_TWO(X)                                                                         \
    X(REV64, "rev64", 0x4E200800u, 7)    X(NEG, "neg", 0x6E20B800u, 15)                     \
    X(USQADD, "usqadd", 0x6E203800u, 15) X(NOT, "mvn", 0x6E205800u, 1)
/* op d.2T, n.T, m.T of the lower halves; the upper ones' ("mnemonic2") with UPPER */
#define A64V_LONG(X)                                                                        \
    X(SMULL, "smull", 0x0E20C000u, 7)    X(UMULL, "umull", 0x2E20C000u, 7)                  \
    X(UMLAL, "umlal", 0x2E208000u, 7)    X(SMLAL, "smlal", 0x0E208000u, 7)
/* op d.2T, n.T: the sums of neighbours */
#define A64V_PAIRS(X)                                                                       \
    X(SADDLP, "saddlp", 0x4E202800u, 7)  X(UADDLP, "uaddlp", 0x6E202800u, 7)                \
    X(SADALP, "sadalp", 0x4E206800u, 7)  X(UADALP, "uadalp", 0x6E206800u, 7)
/* op d.T, n.2T into the lower half, the upper cleared; into the upper one with UPPER. The
 * widths are d's. */
#define A64V_NARROW(X)                                                                      \
    X(XTN, "xtn", 0x0E212800u, 7)        X(SQXTN, "sqxtn", 0x0E214800u, 7)                  \
    X(UQXTN, "uqxtn", 0x2E214800u, 7)    X(SQXTUN, "sqxtun", 0x2E212800u, 7)
/* op d.2T, n.T of the lower half, or with UPPER the upper: a shift left by 0 */
#define A64V_EXTEND(X)                                                                      \
    X(SXTL, "sxtl", 0x0F00A400u, 7)      X(UXTL, "uxtl", 0x2F00A400u, 7)
/* X(name, mnemonic, opcode, right): op d.T, n.T, #n; 0 to W - 1 left, 1 to W right */
#define A64V_SHIFTS(X)                                                                      \
    X(SHL_I, "shl", 0x4F005400u, 0)      X(SLI_I, "sli", 0x6F005400u, 0)                    \
    X(SSHR_I, "sshr", 0x4F000400u, 1)    X(USHR_I, "ushr", 0x6F000400u, 1)

#define UPPER (1u << 30)

enum {
#define X(name, mn, opc, ...) V_##name = (int)(opc),
    A64V_SAME(X) A64V_LOGIC(X) A64V_TWO(X) A64V_LONG(X) A64V_PAIRS(X) A64V_NARROW(X)
    A64V_EXTEND(X) A64V_SHIFTS(X)
#undef X
};

static void i32(uam_jit *j, uint32_t v)
{
    if (j->n + 4 <= CBUF_MAX)
        memcpy(&j->cb[j->n], &v, 4);
    else
        j->overflow = true;
    j->n += 4;
}

static unsigned lg(unsigned w) { return w == 8 ? 0 : w == 16 ? 1 : w == 32 ? 2 : 3; }

/* of lanes of w bits (a narrowing one: d's); the logical ones: w 8 */
static void op3(uam_jit *j, uint32_t opc, unsigned w, int d, int n, int m)
{
    i32(j, opc | lg(w) << 22 | (uint32_t)m << 16 | (uint32_t)n << 5 | (uint32_t)d);
}
static void op2(uam_jit *j, uint32_t opc, unsigned w, int d, int n) { op3(j, opc, w, d, n, 0); }
static void logic(uam_jit *j, uint32_t opc, int d, int n, int m) { op3(j, opc, 8, d, n, m); }
static void mov(uam_jit *j, int d, int n)
{
    if (d != n)
        logic(j, V_ORR, d, n, n);
}
static void extend(uam_jit *j, uint32_t opc, unsigned w, int d, int n)
{
    i32(j, opc | w << 16 | (uint32_t)n << 5 | (uint32_t)d);
}
static void left(uam_jit *j, uint32_t opc, unsigned w, int d, int n, unsigned by)
{
    i32(j, opc | (w + by) << 16 | (uint32_t)n << 5 | (uint32_t)d);
}
static void right(uam_jit *j, uint32_t opc, unsigned w, int d, int n, unsigned by)
{
    i32(j, opc | (2 * w - by) << 16 | (uint32_t)n << 5 | (uint32_t)d);
}
/* d = 16 bytes from byte `from` (0 to 15) of hi:lo on, counted from lo's least significant */
static void ext(uam_jit *j, int d, int lo, int hi, unsigned from)
{
    i32(j, 0x6E000000u | (uint32_t)hi << 16 | from << 11 | (uint32_t)lo << 5 | (uint32_t)d);
}
/* every lane of d = lane k of n, from the least significant on */
static void dup(uam_jit *j, unsigned w, int d, int n, unsigned k)
{
    i32(j, 0x4E000400u | (2 * k + 1) << lg(w) << 16 | (uint32_t)n << 5 | (uint32_t)d);
}
/* d's bytes = those of n (or of n and the register after it, `two`) that m's bytes number */
static void tbl(uam_jit *j, bool two, int d, int n, int m)
{
    i32(j, 0x4E000000u | (uint32_t)m << 16 | (uint32_t)two << 13 | (uint32_t)n << 5 | (uint32_t)d);
}
/* v, below 256, in every lane of 8, 16 or 32 bits */
static void movi(uam_jit *j, unsigned w, int d, unsigned v)
{
    i32(j, (w == 8 ? 0x4F00E400u : w == 16 ? 0x4F008400u : 0x4F000400u) | (v >> 5) << 16 | (v & 31) << 5
           | (uint32_t)d);
}
static void zero(uam_jit *j, int d) { movi(j, 32, d, 0); }

/* Between v_x and the register file at x22 + off: 16 bytes, or the lower 8 (the rest 0) */
#define LOAD_WHOLE  0x3DC00000u
#define STORE_WHOLE 0x3D800000u
#define LOAD_LOW    0xFD400000u
#define R_RF 22
static void mem(uam_jit *j, uint32_t opc, int x, uint32_t off)
{
    i32(j, opc | off / (opc == LOAD_LOW ? 8 : 16) << 10 | R_RF << 5 | (uint32_t)x);
}
/* the upper half of d = the lower one of n */
static void ins_high(uam_jit *j, int d, int n) { i32(j, 0x6E180400u | (uint32_t)n << 5 | (uint32_t)d); }

/* the general registers (x0, x1), for a summary and the constant 64 */
static void fmov_x(uam_jit *j, int rd, int n) { i32(j, 0x9E660000u | (uint32_t)n << 5 | (uint32_t)rd); }
static void cmp_0(uam_jit *j, int rn) { i32(j, 0xF100001Fu | (uint32_t)rn << 5); }
static void cmn_1(uam_jit *j, int rn) { i32(j, 0xB100041Fu | (uint32_t)rn << 5); }
static void cset(uam_jit *j, int rd, bool eq) { i32(j, (eq ? 0x1A9F17E0u : 0x1A9F07E0u) | (uint32_t)rd); }
static void add_twice(uam_jit *j, int rd, int rn, int rm)   /* add w_rd, w_rn, w_rm, lsl #1 */
{
    i32(j, 0x0B000400u | (uint32_t)rm << 16 | (uint32_t)rn << 5 | (uint32_t)rd);
}
static void mov_w(uam_jit *j, int rd, uint32_t v) { i32(j, 0x52800000u | v << 5 | (uint32_t)rd); }
static void dup_x(uam_jit *j, int d, int rn) { i32(j, 0x4E080C00u | (uint32_t)rn << 5 | (uint32_t)d); }

/* ---- pieces ------------------------------------------------------------------------ */

#define T0 0
#define T1 1
#define T2 2
#define T3 3
#define T4 4
#define T5 5

/* rd = 1 (UAM_V_SATURATED) if a bit of x is 1, else 0; x is written */
static void any(uam_jit *j, int rd, int x)
{
    op3(j, V_UMAXP, 32, x, x, x);
    fmov_x(j, 0, x);
    cmp_0(j, 0);
    cset(j, rd, false);
}
/* rd = UAM_V_ALL if every bit of x is 1, UAM_V_NONE if none is, else 0; T1 is written */
static void all_none(uam_jit *j, int rd, int x)
{
    _Static_assert(UAM_V_ALL == 1 && UAM_V_NONE == 2, "the summary's bits");
    op3(j, V_UMAXP, 32, T1, x, x);
    fmov_x(j, 0, T1);
    op3(j, V_UMINP, 32, T1, x, x);
    fmov_x(j, 1, T1);
    cmp_0(j, 0);
    cset(j, 0, true);
    cmn_1(j, 1);
    cset(j, 1, true);
    add_twice(j, rd, 1, 0);
}
/* x = 0 where the lanes of 2n bits in hi:lo fit n bits, as signed numbers (sgn) or unsigned;
 * t is written. The upper halves are 0, or the lower ones' signs. */
static void beyond(uam_jit *j, int x, int t, unsigned n, bool sgn, int lo, int hi)
{
    op3(j, V_UZP2, n, x, lo, hi);
    if (sgn) {
        op3(j, V_UZP1, n, t, lo, hi);
        right(j, V_SSHR_I, n, t, t, n - 1);
        logic(j, V_EOR, x, x, t);
    }
}

/* ---- the operations --------------------------------------------------------------------- */

static void shift(uam_jit *j, uam_vop_op k, unsigned w, unsigned imm, int d, int a, int b)
{
    /* The instructions take a lane's count from its low byte, as a signed number, negative
     * to the right; w or more gives 0, or the sign. T1 = the count, at most w. */
    if (imm == UAM_V_NEGATED_2W) {
        op2(j, V_NEG, 8, T1, b);
        movi(j, 8, T2, 2 * w - 1);
        logic(j, V_AND, T1, T1, T2);
    } else if (imm || k == UAM_V_ROTL) {
        movi(j, 8, T1, imm == UAM_V_MODULO_2W ? 2 * w - 1 : w - 1);
        logic(j, V_AND, T1, T1, b);
    } else if (w < 64) {
        movi(j, w, T1, w);
        op3(j, V_UMIN, w, T1, T1, b);
    } else {
        mov_w(j, 0, 64);
        dup_x(j, T2, 0);
        op3(j, V_CMHI, 64, T1, T2, b);
        logic(j, V_BSL, T1, b, T2);
    }
    switch (k) {
    case UAM_V_SHL:
        op3(j, V_USHL, w, d, a, T1);
        break;
    case UAM_V_ROTL:
        op3(j, V_USHL, w, d, a, T1);
        movi(j, 8, T2, w);
        op3(j, V_SUB, 8, T2, T1, T2);
        op3(j, V_USHL, w, T2, a, T2);
        logic(j, V_ORR, d, d, T2);
        break;
    default:
        op2(j, V_NEG, 8, T1, T1);
        op3(j, k == UAM_V_SAR ? V_SSHL : V_USHL, w, d, a, T1);
        break;
    }
}

static void multiply(uam_jit *j, unsigned w, int d, int a, int b)
{
    if (w < 64) {
        op3(j, V_MUL, w, d, a, b);
        return;
    }
    /* the crossed halves' products, 32 bits up, and the low halves' */
    op2(j, V_REV64, 32, T1, b);
    op3(j, V_MUL, 32, T1, T1, a);
    op2(j, V_UADDLP, 32, T1, T1);
    left(j, V_SHL_I, 64, d, T1, 32);
    op2(j, V_XTN, 32, T1, a);
    op2(j, V_XTN, 32, T2, b);
    op3(j, V_UMLAL, 32, d, T1, T2);
}

/* The whole products of the upper (even lanes) or lower lane of each pair, plus c's lanes
 * (-1: none) */
static void multiply_wide(uam_jit *j, unsigned w, bool upper, bool sgn, int d, int a, int b, int c)
{
    const uint32_t take = upper ? V_UZP2 : V_UZP1;
    op3(j, take, w, T1, a, a);
    op3(j, take, w, T2, b, b);
    if (c >= 0) {
        mov(j, d, c);
        op3(j, sgn ? V_SMLAL : V_UMLAL, w, d, T1, T2);
    } else {
        op3(j, sgn ? V_SMULL : V_UMULL, w, d, T1, T2);
    }
}

/* The products of the lower lanes of a and b in lo and of the upper in hi, in 2w bits: of a
 * signed and an unsigned one too, whose product those hold as a signed number */
static void products(uam_jit *j, unsigned w, bool sa, bool sb, int lo, int hi, int a, int b)
{
    if (sa == sb) {
        op3(j, sa ? V_SMULL : V_UMULL, w, lo, a, b);
        op3(j, (sa ? V_SMULL : V_UMULL) | UPPER, w, hi, a, b);
        return;
    }
    const uint32_t xa = sa ? V_SXTL : V_UXTL, xb = sb ? V_SXTL : V_UXTL;
    extend(j, xa, w, lo, a);
    extend(j, xb, w, T0, b);
    op3(j, V_MUL, 2 * w, lo, lo, T0);
    extend(j, xa | UPPER, w, hi, a);
    extend(j, xb | UPPER, w, T0, b);
    op3(j, V_MUL, 2 * w, hi, hi, T0);
}

static void multiply_sum(uam_jit *j, unsigned w, unsigned imm, bool summary, int rd, int d, int a, int b,
                         int c)
{
    const bool sa = imm & UAM_V_A_SIGNED, sb = imm & UAM_V_B_SIGNED, sat = imm & UAM_V_SATURATE;
    products(j, w, sa, sb, T1, T2, a, b);
    if (w == 16 && sat) {   /* the sums exact in 64 bits, then limited */
        const uint32_t sum = sa || sb ? V_SADALP : V_UADALP, wide = sa ? V_SXTL : V_UXTL;
        const uint32_t narrow = sa ? V_SQXTN : sb ? V_SQXTUN : V_UQXTN;
        extend(j, wide, 32, T3, c);
        extend(j, wide | UPPER, 32, T4, c);
        op2(j, sum, 32, T3, T1);
        op2(j, sum, 32, T4, T2);
        op2(j, narrow, 32, d, T3);
        op2(j, narrow | UPPER, 32, d, T4);
        if (summary) {
            beyond(j, T1, T2, 32, sa, T3, T4);
            any(j, rd, T1);
        }
        return;
    }
    if (w == 8) {
        const uint32_t sum = sa || sb ? V_SADDLP : V_UADDLP;
        op2(j, sum, 16, T1, T1);
        op2(j, sum, 16, T2, T2);
    }
    op3(j, V_ADDP, 32, T1, T1, T2);
    if (!sat) {
        op3(j, V_ADD, 32, d, T1, c);
        if (summary)   /* nothing limits it */
            mov_w(j, rd, 0);
        return;
    }
    if (sa || !sb) {
        op3(j, sa ? V_SQADD : V_UQADD, 32, d, T1, c);
    } else {   /* an unsigned number and a signed one */
        mov(j, d, c);
        op2(j, V_USQADD, 32, d, T1);
    }
    if (summary) {   /* limited where it is not the plain sum: never that by chance */
        op3(j, V_ADD, 32, T1, T1, c);
        logic(j, V_EOR, T1, T1, d);
        any(j, rd, T1);
    }
}

static void permute(uam_jit *j, bool constants, int d, int a, int b, int c)
{
    /* a byte's number from the least significant end of a:b is 31 less z's five bits, their
     * complement; with its top bit kept it numbers none, for which tbl gives 0 */
    if (constants) {
        movi(j, 8, T3, a == b ? 0x8F : 0x9F);
        logic(j, V_AND, T3, T3, c);
        movi(j, 8, T4, a == b ? 15 : 31);
        logic(j, V_EOR, T3, T3, T4);
    } else {
        movi(j, 8, T3, a == b ? 15 : 31);
        logic(j, V_BIC, T3, T3, c);
    }
    if (a == b) {
        tbl(j, false, d, a, T3);
    } else {
        mov(j, T1, b);
        mov(j, T2, a);
        tbl(j, true, d, T1, T3);
    }
    if (constants) {   /* ones from 0xC0 up, less the low seven bits from 0xE0 up */
        movi(j, 8, T1, 0xC0);
        op3(j, V_CMHS, 8, T1, c, T1);
        movi(j, 8, T2, 0xE0);
        op3(j, V_CMHS, 8, T2, c, T2);
        right(j, V_USHR_I, 8, T2, T2, 1);
        logic(j, V_BIC, T1, T1, T2);
        logic(j, V_ORR, d, d, T1);
    }
}

unsigned jit_host_vop_level(const uam_insn *in)
{
    (void)in;
    return UAM_JIT_V_NEON;
}

/* The result of `in` in d, which is none of a, b, c; its summary, if it has one, in rd. */
void jit_host_vop(uam_jit *j, const uam_insn *in, int rd, int d, int a, int b, int c)
{
    const uam_vop_op k = uam_vop_kind(in);
    const unsigned w = in->width, imm = uam_vop_imm(in);
    const bool summary = !uam_ref_is_none(in->dst);
    switch (k) {
    case UAM_V_AND:  logic(j, V_AND, d, a, b); break;
    case UAM_V_ANDC: logic(j, V_BIC, d, a, b); break;
    case UAM_V_OR:   logic(j, V_ORR, d, a, b); break;
    case UAM_V_XOR:
        if (a == b)
            zero(j, d);
        else
            logic(j, V_EOR, d, a, b);
        break;
    case UAM_V_NOR:
        logic(j, V_ORR, d, a, b);
        op2(j, V_NOT, 8, d, d);
        break;
    case UAM_V_SEL:
        mov(j, d, c);
        logic(j, V_BSL, d, b, a);
        break;
    case UAM_V_ADD: op3(j, V_ADD, w, d, a, b); break;
    case UAM_V_SUB: op3(j, V_SUB, w, d, a, b); break;
    case UAM_V_ADDUS: case UAM_V_ADDSS: case UAM_V_SUBUS: case UAM_V_SUBSS:
        op3(j, k == UAM_V_ADDUS ? V_UQADD : k == UAM_V_ADDSS ? V_SQADD
             : k == UAM_V_SUBUS ? V_UQSUB : V_SQSUB, w, d, a, b);
        if (summary) {   /* as in multiply_sum */
            op3(j, k == UAM_V_ADDUS || k == UAM_V_ADDSS ? V_ADD : V_SUB, w, T1, a, b);
            logic(j, V_EOR, T1, T1, d);
            any(j, rd, T1);
        }
        break;
    case UAM_V_ADDC:   /* the sum is less than x */
        op3(j, V_ADD, w, T1, a, b);
        op3(j, V_CMHI, w, d, a, T1);
        right(j, V_USHR_I, w, d, d, w - 1);
        break;
    case UAM_V_SUBC:
        op3(j, V_CMHS, w, d, a, b);
        right(j, V_USHR_I, w, d, d, w - 1);
        break;
    case UAM_V_AVGU: case UAM_V_AVGS:
        if (w < 64) {
            op3(j, k == UAM_V_AVGU ? V_URHADD : V_SRHADD, w, d, a, b);
            break;
        }
        logic(j, V_EOR, T1, a, b);   /* (x | y) - ((x ^ y) >> 1) */
        right(j, k == UAM_V_AVGU ? V_USHR_I : V_SSHR_I, 64, T1, T1, 1);
        logic(j, V_ORR, d, a, b);
        op3(j, V_SUB, 64, d, d, T1);
        break;
    case UAM_V_MINU: case UAM_V_MINS: case UAM_V_MAXU: case UAM_V_MAXS: {
        const bool sgn = k == UAM_V_MINS || k == UAM_V_MAXS, max = k == UAM_V_MAXU || k == UAM_V_MAXS;
        if (w < 64) {
            op3(j, max ? sgn ? V_SMAX : V_UMAX : sgn ? V_SMIN : V_UMIN, w, d, a, b);
            break;
        }
        op3(j, sgn ? V_CMGT : V_CMHI, 64, d, a, b);
        logic(j, V_BSL, d, max ? a : b, max ? b : a);
        break;
    }
    case UAM_V_CMPEQ: case UAM_V_CMPGTU: case UAM_V_CMPGTS:
        op3(j, k == UAM_V_CMPEQ ? V_CMEQ : k == UAM_V_CMPGTU ? V_CMHI : V_CMGT, w, d, a, b);
        if (summary)
            all_none(j, rd, d);
        break;
    case UAM_V_SHL: case UAM_V_SHR: case UAM_V_SAR: case UAM_V_ROTL:
        shift(j, k, w, imm, d, a, b);
        break;
    case UAM_V_SHLI: case UAM_V_SHRI: case UAM_V_SARI: case UAM_V_ROTLI:
        if (!imm) {
            mov(j, d, a);
        } else if (k == UAM_V_SHLI) {
            left(j, V_SHL_I, w, d, a, imm);
        } else if (k == UAM_V_ROTLI) {
            right(j, V_USHR_I, w, d, a, w - imm);
            left(j, V_SLI_I, w, d, a, imm);
        } else {
            right(j, k == UAM_V_SHRI ? V_USHR_I : V_SSHR_I, w, d, a, imm);
        }
        break;
    case UAM_V_BSHL: case UAM_V_BSHR:
        if (!imm) {
            mov(j, d, a);
            break;
        }
        zero(j, T1);
        if (k == UAM_V_BSHL)
            ext(j, d, T1, a, 16 - imm);
        else
            ext(j, d, a, T1, imm);
        break;
    case UAM_V_CONCAT:
        if (imm)
            ext(j, d, b, a, 16 - imm);
        else
            mov(j, d, a);
        break;
    case UAM_V_SPLAT:  dup(j, w, d, a, 128 / w - 1 - imm); break;
    case UAM_V_PERM:   permute(j, imm, d, a, b, c); break;
    case UAM_V_MERGEH: op3(j, V_ZIP2, w, d, b, a); break;
    case UAM_V_MERGEL: op3(j, V_ZIP1, w, d, b, a); break;
    case UAM_V_PACK:
        op3(j, V_UZP1, w / 2, d, b, a);
        if (summary)
            mov_w(j, rd, 0);
        break;
    case UAM_V_PACKUU: case UAM_V_PACKSU: case UAM_V_PACKSS: {
        const uint32_t o = k == UAM_V_PACKUU ? V_UQXTN : k == UAM_V_PACKSU ? V_SQXTUN : V_SQXTN;
        op2(j, o, w / 2, d, b);
        op2(j, o | UPPER, w / 2, d, a);
        if (summary) {
            beyond(j, T1, T2, w / 2, k == UAM_V_PACKSS, b, a);
            any(j, rd, T1);
        }
        break;
    }
    case UAM_V_UNPACKH: extend(j, V_SXTL | UPPER, w, d, a); break;
    case UAM_V_UNPACKL: extend(j, V_SXTL, w, d, a); break;
    case UAM_V_MUL: multiply(j, w, d, a, b); break;
    case UAM_V_MULADD:
        if (w < 64) {
            mov(j, d, c);
            op3(j, V_MLA, w, d, a, b);
        } else {
            multiply(j, w, d, a, b);
            op3(j, V_ADD, w, d, d, c);
        }
        break;
    case UAM_V_MULEU: multiply_wide(j, w, true, false, d, a, b, -1); break;
    case UAM_V_MULES: multiply_wide(j, w, true, true, d, a, b, -1); break;
    case UAM_V_MULOU: multiply_wide(j, w, false, false, d, a, b, -1); break;
    case UAM_V_MULOS: multiply_wide(j, w, false, true, d, a, b, -1); break;
    case UAM_V_MSUM: multiply_sum(j, w, imm, summary, rd, d, a, b, c); break;
    case UAM_V_ABSDU:
        if (w < 64) {
            op3(j, V_UABD, w, d, a, b);
            break;
        }
        op3(j, V_CMHI, 64, T1, b, a);   /* x - y, negated where y is the greater */
        op3(j, V_SUB, 64, d, a, b);
        logic(j, V_EOR, d, d, T1);
        op3(j, V_SUB, 64, d, d, T1);
        break;
    case UAM_V_MULAEU: multiply_wide(j, w, true, false, d, a, b, c); break;
    case UAM_V_MULAES: multiply_wide(j, w, true, true, d, a, b, c); break;
    case UAM_V_MULAOU: multiply_wide(j, w, false, false, d, a, b, c); break;
    case UAM_V_MULAOS: multiply_wide(j, w, false, true, d, a, b, c); break;
    case UAM_V__COUNT:
        break;
    }
}

void jit_host_vop_load(uam_jit *j, int x, uint32_t slot, bool halves)
{
    if (halves) {
        mem(j, LOAD_LOW, x, slot);
        mem(j, LOAD_LOW, T0, slot + 8);
        ins_high(j, x, T0);
    } else {
        mem(j, LOAD_WHOLE, x, slot);
    }
}
void jit_host_vop_store(uam_jit *j, int x, uint32_t slot) { mem(j, STORE_WHOLE, x, slot); }

#ifndef UAM_VOP_ENC_TEST
void jit_host_vop_init(uam_jit *j, bool baseline)
{
    (void)baseline;   /* Advanced SIMD is the baseline */
    j->v.level = UAM_JIT_V_NEON;
    j->v.first = 16;
    j->v.last = 31;
}
#endif

#endif /* __aarch64__ */
