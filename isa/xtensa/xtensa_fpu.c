/*
 * xtensa_fpu.c - The Floating-Point Coprocessor option's computational instructions:
 * single-precision arithmetic (the fused multiply-adds included), compares into the
 * Boolean registers, conversions to and from integers, and the divide and square-root
 * step instructions libgcc builds __divsf3, __ieee754_sqrtf, __recipsf2 and __rsqrtsf2
 * from (DIV0.S ... DIVN.S).
 *
 * The arithmetic, the fused multiply-adds, the compares and the conversions compute on the
 * software floating-point core (uam/fp.h) with the uam_fp_xtensa rules, so results and
 * flags are the same on every host whatever its floating-point environment, and fused
 * operations round once. The module keeps the decoding, the register file, FCR's
 * rounding mode, the FSR flags, the compares' predicates, the integer result of an
 * invalid conversion and the step instructions. Conventions:
 *  - FCR[1:0] is the rounding mode of the arithmetic, FLOAT.S/UFLOAT.S and DIVN.S;
 *    MADDN.S always rounds to nearest even; the conversions to integers have their own
 *    fixed mode.
 *  - FSR flags (V Z O U I) are sticky ORs of what each instruction may raise (its
 *    iclass); FP exceptions never trap (the enables in FCR are ignored).
 *  - Every arithmetic NaN result is the default NaN 0x7FC00000. The ISA has no
 *    signalling NaNs, so a NaN operand raises nothing: V is raised only by an invalid
 *    operation on non-NaN operands (inf - inf, 0 * inf, an fma whose product is
 *    0 * inf, an out-of-range or NaN conversion), and by OLT.S, OLE.S, ULT.S and ULE.S
 *    with a NaN operand.
 *  - Subnormals are inputs and results like any other value (no flushing).
 *  - Underflow tininess is detected before rounding (the exact result's magnitude is
 *    below 2^-126); U is raised when the result is tiny and inexact.
 *
 * The step instructions are undocumented. Their roles in the libgcc sequences are known,
 * their intermediate bit patterns are not; this module uses a self-consistent 32-bit
 * encoding with no state outside the FP registers (so it survives a context switch):
 *  - x = (-1)^s * X * 2^E with X in [1,4) and E even, for finite non-zero x.
 *  - NEXP01.S = -(-1)^s * X. DIV0.S = (-1)^s * 1/X and SQRT0.S = 1/sqrt(X), both
 *    truncated to 8 significant bits. CONST.S 0, 1, 2, 3 = 0.0, 1.0, 2.0, 0.5.
 *  - MKDADJ.S (D = E_dividend - E_divisor) and MKSADJ.S (D = E / 2) make an adjust word:
 *    D clamped to [-186, 186], h = D < 0, A = ((D + 128h + 127) & 0xFF) << 23 |
 *    (D & 0xFF) << 14; when the IEEE result is special (zero, infinity or NaN) the word
 *    is 0x8 | code << 1 | sign instead (code 0 zero, 1 infinity, 2 NaN). MKDADJ.S sets
 *    bit 0 of a normal word when the divisor's significand is all ones.
 *  - ADDEXP.S adds the adjust's exponent field (biased) to fr's and XORs the signs;
 *    ADDEXPM.S adds A[21:14] and XORs A[22]. On a special adjust ADDEXP.S writes the
 *    marker exponent 63 and ADDEXPM.S writes the special result itself. When bit 0 is
 *    set ADDEXP.S also makes fr's significand 1 + 2^-23: the correctly rounded reciprocal
 *    of an all-ones significand is a power of two plus one ulp, the one case where the
 *    Newton step rounds to the power of two instead, which would round a power-of-two
 *    dividend's quotient the wrong way in round-to-nearest.
 *  - DIVN.S recovers q's true exponent from the difference of fr's and ft's (wrapped)
 *    exponent fields, computes q + fs * y exactly and rounds once with FCR.RM; a marker
 *    difference returns fr, the special result.
 *  - RECIP0.S and RSQRT0.S are 8-bit approximations of the whole value (sign and exponent
 *    included).
 */
#include <stdbool.h>

#include "uam/fp.h"
#include "xtensa.h"
#include "xtensa_opc.h"

uam_status xt_fpu_exec(uam_cpu *cpu, unsigned id, uint32_t insn);

#define SIGN  0x80000000u
#define DNAN  0x7FC00000u
#define PINF  0x7F800000u
#define ONE   0x3F800000u
#define B32   UAM_FP_B32

/* FCR[1:0]: to nearest even, toward zero, toward +infinity, toward -infinity. */
static const uint8_t xt_rm[4] = { UAM_FP_RNE, UAM_FP_RTZ, UAM_FP_RUP, UAM_FP_RDN };

/* FSR flag bits. */
enum { FL_I = 1u << 7, FL_U = 1u << 8, FL_O = 1u << 9, FL_Z = 1u << 10, FL_V = 1u << 11 };

/* The FSR flags of what the core raised: V Z O U I. TINY without UNDERFLOW (an exact
 * tiny result), ROUNDED_UP, DENORMAL and the INV_* causes have no FSR bit. The core's
 * five IEEE flags are its bits 0..4 (INVALID, DIVZERO, OVERFLOW, UNDERFLOW, INEXACT),
 * FSR's are 11..7 in that order: a table by those five bits. */
#define FSR5(f) (((f) & 1 ? FL_V : 0) | ((f) & 2 ? FL_Z : 0) | ((f) & 4 ? FL_O : 0) \
                 | ((f) & 8 ? FL_U : 0) | ((f) & 16 ? FL_I : 0))
#define FSR4(f) FSR5(f), FSR5((f) + 1), FSR5((f) + 2), FSR5((f) + 3)
static const uint16_t fsr_of[32] = {
    FSR4(0), FSR4(4), FSR4(8), FSR4(12), FSR4(16), FSR4(20), FSR4(24), FSR4(28),
};
#undef FSR4
#undef FSR5

static uint32_t fsr_flags(uint32_t f)
{
    return fsr_of[f & 0x1Fu];
}

/* The F profile's fold (uam_isa.fp_fold): the FSR flags of what the hart's F ops raised
 * (cpu->fp.acc) ORed into FSR, as the helper ORs an instruction's; FSR has no field of the
 * last operation's, so nothing reports. The core clears the words. */
void xt_fp_fold(uam_cpu *cpu)
{
    const uint32_t fl = fsr_flags(cpu->fp.acc);
    cpu->fp.acc = cpu->fp.last = 0;
    if (fl)
        xt_set_reg(cpu, XT_FSR, xt_reg(cpu, XT_FSR) | fl);
}

static bool is_nan(uint32_t b)  { return (b & 0x7FFFFFFFu) > PINF; }
static bool is_inf(uint32_t b)  { return (b & 0x7FFFFFFFu) == PINF; }
static bool is_zero(uint32_t b) { return (b & 0x7FFFFFFFu) == 0; }

static uam_fpv v32(uint32_t b) { return uam_fp_b32(b); }

/* Which compare outcomes make a predicate true: bit 1 << UAM_FP_LT, _EQ, _GT, _UN. */
#define PRED(lt, eq, gt, un) \
    ((lt) << UAM_FP_LT | (eq) << UAM_FP_EQ | (gt) << UAM_FP_GT | (un) << UAM_FP_UN)

/* ---- divide and square-root steps ---------------------------------------------- */

/* Finite non-zero b = (-1)^s * M * 2^(e-23), M in [2^23, 2^24). */
static void fnorm(uint32_t b, uint32_t *m, int *e)
{
    uint32_t f = b & 0x7FFFFFu, x = (b >> 23) & 0xFF;
    if (x) {
        *m = f | 0x800000u;
        *e = (int)x - 127;
        return;
    }
    int k = -126;
    while (!(f & 0x800000u)) {
        f <<= 1;
        k--;
    }
    *m = f;
    *e = k;
}

/* b = (-1)^s * X * 2^E, X = M * 2^(k-23) in [1,4), E even. */
static void fsplit(uint32_t b, uint32_t *m, unsigned *k, int *E)
{
    int e;
    fnorm(b, m, &e);
    *k = (unsigned)e & 1;
    *E = e - (int)*k;
}

/* floor(sqrt(v)) */
static uint64_t isqrt64(uint64_t v)
{
    uint64_t r = 0;
    for (int b = 31; b >= 0; b--) {
        uint64_t c = r | UINT64_C(1) << b;
        if (c * c <= v)
            r = c;
    }
    return r;
}

/* (-1)^neg * q * 2^exp rounded in rm, its flags dropped: a seed is the module's value,
 * not an IEEE operation. DIV0.S, SQRT0.S and RSQRT0.S are exact (q has at most 9
 * significant bits and the value is in the normal range); RECIP0.S truncates. */
static uint32_t pack_seed(unsigned rm, uint32_t neg, uint64_t q, int exp)
{
    uam_fp_ctx cs = uam_fp_ctx_make(&uam_fp_xtensa, rm);
    return (uint32_t)uam_fp_make(&cs, B32, neg != 0, q, exp).m;
}

/* 1/m truncated to 8 bits for m = M * 2^-23 in [1,2): q * 2^-n, q in [128, 256]. */
static uint64_t recip8(uint32_t m, int *n)
{
    uint64_t q = (UINT64_C(1) << 30) / m;
    *n = 7;
    if (q < 128) {
        q = (UINT64_C(1) << 31) / m;
        *n = 8;
    }
    return q;
}

/* 1/sqrt(X) truncated to 8 bits for X = M * 2^(k-23): q * 2^-8, q in (128, 256]. */
static uint64_t rsqrt8(uint32_t m, unsigned k)
{
    return isqrt64((UINT64_C(1) << (39 - k)) / m);
}

static uint32_t f_nexp01(uint32_t x)
{
    uint32_t m;
    unsigned k;
    int E;
    if (is_nan(x))
        return DNAN;
    if (is_inf(x) || is_zero(x))
        return x ^ SIGN;
    fsplit(x, &m, &k, &E);
    return (~x & SIGN) | (127u + k) << 23 | (m & 0x7FFFFFu);
}

static uint32_t f_div0(uint32_t x)
{
    uint32_t m;
    unsigned k;
    int E, n;
    if (is_nan(x) || is_inf(x) || is_zero(x))
        return ONE;
    fsplit(x, &m, &k, &E);
    /* 1/X = (1/m) * 2^-k with m = X * 2^-k in [1,2) */
    uint64_t q = recip8(m, &n);
    return pack_seed(UAM_FP_RNE, x >> 31, q, -n - (int)k);
}

static uint32_t f_sqrt0(uint32_t x)
{
    uint32_t m;
    unsigned k;
    int E;
    if (is_nan(x) || is_inf(x) || is_zero(x) || (x & SIGN))
        return ONE;
    fsplit(x, &m, &k, &E);
    return pack_seed(UAM_FP_RNE, 0, rsqrt8(m, k), -8);
}

static uint32_t f_recip0(uint32_t x, uint32_t *fl)
{
    uint32_t m;
    int e, n;
    if (is_nan(x))
        return DNAN;
    if (is_zero(x)) {
        *fl |= FL_Z;
        return (x & SIGN) | PINF;
    }
    if (is_inf(x))
        return x & SIGN;
    fnorm(x, &m, &e);
    uint64_t q = recip8(m, &n);        /* 1/x ~ q * 2^(-n-e) */
    if (7 - n - e > 127)               /* 1/x of a small subnormal: too large */
        return (x & SIGN) | PINF;
    return pack_seed(UAM_FP_RTZ, x >> 31, q, -n - e);   /* truncated, like the seed itself */
}

static uint32_t f_rsqrt0(uint32_t x, uint32_t *fl)
{
    uint32_t m;
    unsigned k;
    int E;
    if (is_nan(x))
        return DNAN;
    if (is_zero(x)) {
        *fl |= FL_Z;
        return (x & SIGN) | PINF;
    }
    if (x & SIGN) {
        *fl |= FL_V;
        return DNAN;
    }
    if (is_inf(x))
        return 0;
    fsplit(x, &m, &k, &E);
    return pack_seed(UAM_FP_RNE, 0, rsqrt8(m, k), -8 - E / 2);
}

static uint32_t f_const(unsigned imm)
{
    /* 0, 1 and 3 are what libgcc's sequences need; 2 is a guess; the rest are unknown. */
    switch (imm) {
    case 1:  return ONE;
    case 2:  return 0x40000000u;
    case 3:  return 0x3F000000u;
    default: return 0;
    }
}

#define ADJ_CLAMP 186

static uint32_t adj_word(int d)
{
    d = d < -ADJ_CLAMP ? -ADJ_CLAMP : d > ADJ_CLAMP ? ADJ_CLAMP : d;
    int h = d < 0;
    return ((uint32_t)(d + 128 * h + 127) & 0xFF) << 23 | ((uint32_t)d & 0xFF) << 14;
}

/* Adjust word for a special result: code 0 zero, 1 infinity, 2 NaN. */
static uint32_t adj_special(unsigned code, uint32_t neg) { return 0x8u | code << 1 | neg; }
static bool adj_is_special(uint32_t a) { return (a & 0xFFFFFFF8u) == 0x8u; }

static uint32_t adj_value(uint32_t a)
{
    switch ((a >> 1) & 3) {
    case 0:  return (a & 1) << 31;
    case 1:  return (a & 1) << 31 | PINF;
    default: return DNAN;
    }
}

/* MKDADJ.S fr = divisor b, fs = dividend a. */
static uint32_t f_mkdadj(uint32_t b, uint32_t a, uint32_t *fl)
{
    uint32_t sg = (a ^ b) >> 31, m;
    unsigned k;
    int ea, eb;
    if (is_nan(a) || is_nan(b))
        return adj_special(2, 0);
    if ((is_inf(a) && is_inf(b)) || (is_zero(a) && is_zero(b))) {
        *fl |= FL_V;
        return adj_special(2, 0);
    }
    if (is_inf(a))
        return adj_special(1, sg);
    if (is_zero(b)) {
        *fl |= FL_Z;
        return adj_special(1, sg);
    }
    if (is_zero(a) || is_inf(b))
        return adj_special(0, sg);
    fsplit(a, &m, &k, &ea);
    fsplit(b, &m, &k, &eb);
    return adj_word(ea - eb) | (m == 0xFFFFFFu);
}

/* MKSADJ.S fs = x. */
static uint32_t f_mksadj(uint32_t x, uint32_t *fl)
{
    uint32_t m;
    unsigned k;
    int E;
    if (is_nan(x))
        return adj_special(2, 0);
    if (is_zero(x))                     /* sqrt(-0) = -0 */
        return adj_special(0, x >> 31);
    if (x & SIGN) {
        *fl |= FL_V;
        return adj_special(2, 0);
    }
    if (is_inf(x))
        return adj_special(1, 0);
    fsplit(x, &m, &k, &E);
    return adj_word(E / 2);
}

static uint32_t f_addexp(uint32_t r, uint32_t s)
{
    if (adj_is_special(s))
        return 63u << 23;               /* marker for DIVN.S */
    uint32_t e = ((r >> 23) + ((s >> 23) & 0xFF) - 127) & 0xFF;
    return ((r ^ s) & SIGN) | e << 23 | ((s & 1) ? 1 : r & 0x7FFFFFu);
}

static uint32_t f_addexpm(uint32_t r, uint32_t s)
{
    if (adj_is_special(s))
        return adj_value(s);
    uint32_t e = ((r >> 23) + (s >> 14)) & 0xFF;
    return ((r ^ (s << 9)) & SIGN) | e << 23 | (r & 0x7FFFFFu);
}

/* DIVN.S: fr = q (exponent wrapped by ADDEXPM.S), fs = remainder, ft = y (exponent
 * wrapped by ADDEXP.S); q + fs * y rounded once. The two wrapped exponent fields differ by
 * rel (h = 0) or 128 + rel (h = 1), |rel| <= 4, which tells the octant q's exponent is
 * in: [-65, 190] or [-190, 65]. */
static uint32_t f_divn(uam_fp_ctx *c, uint32_t r, uint32_t s, uint32_t t)
{
    unsigned fq = (r >> 23) & 0xFF, fy = (t >> 23) & 0xFF, diff = (fy - fq) & 0xFF;
    int rel, lo, hi;
    if (diff <= 4 || diff >= 252) {
        rel = diff <= 4 ? (int)diff : (int)diff - 256;
        lo = -65;
        hi = 190;
    } else if (diff >= 124 && diff <= 132) {
        rel = (int)diff - 128;
        lo = -190;
        hi = 65;
    } else {
        return r;                       /* special case: fr is the result */
    }
    int eq = (int)fq - 127;
    while (eq < lo)
        eq += 256;
    while (eq > hi)
        eq -= 256;
    /* q + fs * y rounded once, q = +-Q * 2^eq and y = +-Y * 2^(eq + rel): with d = +-Q
     * (q's significand at exponent 0) and b = +-Y * 2^rel (y's at exponent rel, |rel| <= 4,
     * so both are normal values), (fs * b + d) * 2^eq is exact before its one rounding. A
     * NaN fs gives the default NaN, an infinite one the infinity of sign fs ^ ft, neither
     * raising anything. */
    uint32_t d = (r & 0x807FFFFFu) | 127u << 23;
    uint32_t b = (t & 0x807FFFFFu) | (uint32_t)(127 + rel) << 23;
    return (uint32_t)uam_fp_fma_scaled(c, B32, B32, v32(s), v32(b), v32(d), 0, eq).m;
}

/* ---- dispatch ------------------------------------------------------------------- */

uam_status xt_fpu_exec(uam_cpu *cpu, unsigned id, uint32_t insn)
{
    unsigned r = (insn >> 12) & 15, s = (insn >> 8) & 15, t = (insn >> 4) & 15;
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_xtensa, xt_rm[xt_reg(cpu, XT_FCR) & 3]);
    uint32_t fr = xt_reg(cpu, XT_F(r)), fs = xt_reg(cpu, XT_F(s)), ft = xt_reg(cpu, XT_F(t));
    uint32_t fl = 0, res = 0;
    int cmp = -1;
    unsigned pred;
    bool signalling = false;

    switch (id) {
    case XTO_ADD_S:    res = (uint32_t)uam_fp_add(&c, B32, B32, v32(fs), v32(ft)).m; break;
    case XTO_SUB_S:    res = (uint32_t)uam_fp_sub(&c, B32, B32, v32(fs), v32(ft)).m; break;
    case XTO_MUL_S:    res = (uint32_t)uam_fp_mul(&c, B32, B32, v32(fs), v32(ft)).m; break;
    case XTO_MADD_S:   /* fr + fs * ft */
        res = (uint32_t)uam_fp_fma(&c, B32, B32, v32(fs), v32(ft), v32(fr), 0).m;
        break;
    case XTO_MSUB_S:   /* fr - fs * ft */
        res = (uint32_t)uam_fp_fma(&c, B32, B32, v32(fs), v32(ft), v32(fr),
                                   UAM_FP_NEG_PRODUCT).m;
        break;
    case XTO_MADDN_S: {  /* to nearest even, no flags */
        uam_fp_ctx cn = uam_fp_ctx_make(&uam_fp_xtensa, UAM_FP_RNE);
        res = (uint32_t)uam_fp_fma(&cn, B32, B32, v32(fs), v32(ft), v32(fr), 0).m;
        break;
    }

    /* The compares: OLT.S, OLE.S, ULT.S and ULE.S signal (V on a NaN operand). */
    case XTO_UN_S:  pred = PRED(0, 0, 0, 1); goto compare;
    case XTO_OEQ_S: pred = PRED(0, 1, 0, 0); goto compare;
    case XTO_UEQ_S: pred = PRED(0, 1, 0, 1); goto compare;
    case XTO_OLT_S: pred = PRED(1, 0, 0, 0); signalling = true; goto compare;
    case XTO_ULT_S: pred = PRED(1, 0, 0, 1); signalling = true; goto compare;
    case XTO_OLE_S: pred = PRED(1, 1, 0, 0); signalling = true; goto compare;
    case XTO_ULE_S: pred = PRED(1, 1, 0, 1); signalling = true;
    compare:
        cmp = (int)((pred >> uam_fp_compare(&c, B32, v32(fs), v32(ft), signalling)) & 1);
        break;

    case XTO_FLOAT_S:
    case XTO_UFLOAT_S:      /* AR[s] * 2^-t */
        res = (uint32_t)uam_fp_from_int(&c, B32, xt_reg(cpu, XT_A(s)), 32, id == XTO_FLOAT_S,
                                        -(int)t).m;
        break;
    case XTO_TRUNC_S:
    case XTO_ROUND_S:
    case XTO_FLOOR_S:
    case XTO_CEIL_S:
    case XTO_UTRUNC_S: {    /* FR[s] * 2^t in the instruction's own mode */
        uint8_t mode = id == XTO_ROUND_S ? UAM_FP_RNE : id == XTO_FLOOR_S ? UAM_FP_RDN
                     : id == XTO_CEIL_S ? UAM_FP_RUP : UAM_FP_RTZ;
        bool uns = id == XTO_UTRUNC_S;
        uint32_t n = (uint32_t)uam_fp_to_int(&c, B32, v32(fs), 32, !uns, mode, (int)t);
        /* An invalid UTRUNC.S of a negative value (not a NaN) is 0x80000000. */
        if (uns && (c.flags & UAM_FP_INV_CVI) && !is_nan(fs) && (fs & SIGN))
            n = SIGN;
        xt_set_reg(cpu, XT_A(r), n);
        fl |= fsr_flags(c.flags);
        goto flags;
    }

    case XTO_CONST_S:   res = f_const(s); break;
    case XTO_NEXP01_S:  res = f_nexp01(fs); break;
    case XTO_DIV0_S:    res = f_div0(fs); break;
    case XTO_SQRT0_S:   res = f_sqrt0(fs); break;
    case XTO_RECIP0_S:  res = f_recip0(fs, &fl); break;
    case XTO_RSQRT0_S:  res = f_rsqrt0(fs, &fl); break;
    case XTO_MKDADJ_S:  res = f_mkdadj(fr, fs, &fl); break;
    case XTO_MKSADJ_S:  res = f_mksadj(fs, &fl); break;
    case XTO_ADDEXP_S:  res = f_addexp(fr, fs); break;
    case XTO_ADDEXPM_S: res = f_addexpm(fr, fs); break;
    case XTO_DIVN_S:    res = f_divn(&c, fr, fs, ft); break;
    default:
        return UAM_ERR_INVALID;
    }

    fl |= fsr_flags(c.flags);
    if (cmp >= 0) {
        uint32_t br = xt_reg(cpu, XT_BR) & ~(1u << r);
        xt_set_reg(cpu, XT_BR, br | (uint32_t)cmp << r);
    } else {
        xt_set_reg(cpu, XT_F(r), res);
    }
#undef PRED
flags:
    if (fl)
        xt_set_reg(cpu, XT_FSR, xt_reg(cpu, XT_FSR) | fl);
    return UAM_OK;
}
