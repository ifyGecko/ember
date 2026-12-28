/*
 * ppc_vec_fp.c - The PowerPC vector facility's floating point: four binary32 elements, on
 * the software floating-point core (uam/fp.h) and in plain integers, so a result is the
 * same bits on every host.
 *
 * References are to the vector facility's Programming Environments Manual (PEM), Rev. 3.
 *
 *   - Every result is rounded to nearest, ties to even; only vrfiz, vrfip, vrfim and the
 *     conversions to integers round their own way (3.2). Nothing traps and no status is
 *     kept but VSCR[SAT] of those conversions: the FPSCR is neither read nor written.
 *   - vmaddfp and vnmsubfp are fused: the whole product takes part in the sum and only the
 *     result is rounded (4.2.2.3; 6, vnmsubfp: "only one rounding").
 *   - A NaN operand is the result, quieted: vA's, else vB's, else vC's (3.2.4.1), where vC
 *     is a factor and vB the addend. An invalid operation gives 0x7FC00000 (3.2.4.2).
 *   - VSCR[NJ] = 1: a denormal operand is a zero of its sign, and so is a nonzero result
 *     that is less than 2^-126 before it is rounded (3.2.1.2, 3.2.4.6). NJ = 0: IEEE 754's
 *     gradual underflow. Rev. 3 says of vrfip that it flushes its operand, of vrfim nothing,
 *     and another edition that neither does; here the general rule holds for both. (For
 *     vrfin and vrfiz it makes no difference.)
 *
 * The estimates: the architecture bounds their error and leaves the bits to the processor.
 * Here they are one value on every host, no processor's table:
 *
 *   vrefp      1 / x, correctly rounded
 *   vrsqrtefp  1 / s, correctly rounded, s the correctly rounded square root of x
 *   vexptefp   2^x, vlogefp  log2(x): the core's 80-bit result, its error below two units of
 *              the 64-bit significand, rounded; that is the correctly rounded value for
 *              every operand (none lies so near a tie that the error could decide it)
 */
#include "uam/fp.h"

#include "ppc_vec.h"

#define B32 UAM_FP_B32
#define X80 UAM_FP_X80

#define SIGN  0x80000000u
#define INF   0x7F800000u
#define QUIET 0x00400000u
#define DNAN  0x7FC00000u

typedef struct env {
    uam_fp_ctx ctx;     /* to nearest, NJ's flushing; its flags count for the conversions alone */
    bool       nj;
    unsigned   uimm;    /* the conversions' scale */
    bool      *sat;
} env;

static uam_fpv v32(uint32_t x) { return uam_fp_b32(x); }
static uint32_t bits(uam_fpv v) { return (uint32_t)v.m; }
static bool is_nan(uint32_t x) { return (x & ~SIGN) > INF; }

/* ---- arithmetic ---- */

static uint32_t add(env *e, uint32_t a, uint32_t b) { return bits(uam_fp_add(&e->ctx, B32, B32, v32(a), v32(b))); }
static uint32_t sub(env *e, uint32_t a, uint32_t b) { return bits(uam_fp_sub(&e->ctx, B32, B32, v32(a), v32(b))); }

/* a * c + b, NaNs in the order a, b, c */
static uint32_t mul_add(env *e, uint32_t a, uint32_t b, uint32_t c)
{
    return bits(uam_fp_fma(&e->ctx, B32, B32, v32(a), v32(c), v32(b), UAM_FP_ORDER_ADB));
}
/* -(a * c - b), a NaN not negated */
static uint32_t neg_mul_sub(env *e, uint32_t a, uint32_t b, uint32_t c)
{
    return bits(uam_fp_fma(&e->ctx, B32, B32, v32(a), v32(c), v32(b),
                           UAM_FP_ORDER_ADB | UAM_FP_NEG_ADDEND | UAM_FP_NEG_RESULT));
}

/* ---- compares, minimum, maximum ---- */

/* An operand as it is read. */
static uint32_t operand(const env *e, uint32_t x) { return e->nj && (x & ~SIGN) < 0x00800000u ? x & SIGN : x; }

/* A number that orders the values that are not NaNs; the two zeros' are equal. */
static int32_t order(uint32_t x) { return x & SIGN ? -(int32_t)(x & ~SIGN) : (int32_t)x; }

static bool ge(const env *e, uint32_t a, uint32_t b)
{
    return !is_nan(a) && !is_nan(b) && order(operand(e, a)) >= order(operand(e, b));
}
static uint32_t cmp_ge(const env *e, uint32_t a, uint32_t b) { return ge(e, a, b) ? ~0u : 0; }
static uint32_t cmp_eq(const env *e, uint32_t a, uint32_t b) { return ge(e, a, b) && ge(e, b, a) ? ~0u : 0; }
static uint32_t cmp_gt(const env *e, uint32_t a, uint32_t b) { return ge(e, a, b) && !ge(e, b, a) ? ~0u : 0; }

/* Bit 0: not a <= b; bit 1: not a >= -b. Both of a NaN. */
static uint32_t bounds(const env *e, uint32_t a, uint32_t b)
{
    return (ge(e, b, a) ? 0 : 0x80000000u) | (ge(e, a, b ^ SIGN) ? 0 : 0x40000000u);
}

/* The greater or the less, -0 less than +0; of a NaN the NaN, as in arithmetic. */
static uint32_t choose(const env *e, uint32_t a, uint32_t b, bool greater)
{
    if (is_nan(a) || is_nan(b))
        return (is_nan(a) ? a : b) | QUIET;
    a = operand(e, a);
    b = operand(e, b);
    if (order(a) == order(b))   /* the same, or two zeros */
        return greater ? a & b : a | b;
    return (order(a) > order(b)) == greater ? a : b;
}
static uint32_t max(const env *e, uint32_t a, uint32_t b) { return choose(e, a, b, true); }
static uint32_t min(const env *e, uint32_t a, uint32_t b) { return choose(e, a, b, false); }

/* ---- integers ---- */

static uint32_t round_to(env *e, uint32_t b, uint8_t rm)
{
    e->ctx.rm = rm;
    return bits(uam_fp_round_int(&e->ctx, B32, v32(b), false));
}

/* b / 2^uimm, rounded once: the division is exact */
static uint32_t from_int(env *e, uint32_t b, bool sgn)
{
    return bits(uam_fp_from_int(&e->ctx, B32, b, 32, sgn, -(int)e->uimm));
}

/* b * 2^uimm toward zero. SAT when that is outside the type's range: not for a NaN, which
 * gives 0, nor for a fraction above -1 made unsigned. */
static uint32_t to_int(env *e, uint32_t b, bool sgn)
{
    if (is_nan(b))
        return 0;
    e->ctx.flags = 0;
    const uint64_t v = uam_fp_to_int(&e->ctx, B32, v32(b), 32, sgn, UAM_FP_RTZ, (int)e->uimm);
    if (e->ctx.flags & UAM_FP_INVALID)
        *e->sat = true;
    return (uint32_t)v;
}

/* ---- estimates ---- */

#define ONE 0x3F800000u

static uint32_t recip(env *e, uint32_t b) { return bits(uam_fp_div(&e->ctx, B32, B32, v32(ONE), v32(b))); }
static uint32_t recip_sqrt(env *e, uint32_t b) { return recip(e, bits(uam_fp_sqrt(&e->ctx, B32, B32, v32(b)))); }

/* 2^b = 2^n * (1 + (2^f - 1)), n the integer nearest to b and f = b - n, exact. */
static uint32_t exp2_of(env *e, uint32_t b)
{
    if (is_nan(b))
        return b | QUIET;
    if ((b & ~SIGN) == INF)
        return b & SIGN ? 0 : INF;
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_ppc, UAM_FP_RNE);
    const uam_fpv x = v32(operand(e, b)), i = uam_fp_round_int(&c, B32, x, false);
    const int32_t n = (int32_t)uam_fp_to_int(&c, B32, i, 32, true, UAM_FP_RNE, 0);   /* saturated: far enough out */
    const uam_fpv f = uam_fp_widen(X80, B32, uam_fp_sub(&c, B32, B32, x, i));
    const uam_fpv m = uam_fp_add(&c, X80, X80, uam_fp_x80_exp2m1(&c, f), uam_fp_widen(X80, B32, v32(ONE)));
    return bits(uam_fp_convert(&e->ctx, B32, X80, uam_fp_scaleb(&c, X80, m, n)));
}

static uint32_t log2_of(env *e, uint32_t b)
{
    if (is_nan(b))
        return b | QUIET;
    b = operand(e, b);
    if (!(b & ~SIGN))
        return SIGN | INF;
    if (b & SIGN)
        return DNAN;
    if (b == INF)
        return INF;
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_ppc, UAM_FP_RNE);
    return bits(uam_fp_convert(&c, B32, X80, uam_fp_x80_ylog2x(&c, uam_fp_widen(X80, B32, v32(ONE)),
                                                               uam_fp_widen(X80, B32, v32(b)))));
}

/* ---- the instruction ---- */

ppc_quad ppc_vec_fp(uint32_t insn, ppc_quad qa, ppc_quad qb, ppc_quad qc, bool nj, bool *sat)
{
    env E = { uam_fp_ctx_make(&uam_fp_ppc, UAM_FP_RNE), nj, PPC_VA(insn), sat }, *e = &E;
    if (nj) {
        E.ctx.daz = 1;
        E.ctx.ftz = UAM_FP_FTZ_TINY;   /* uam_fp_ppc: tiny before rounding */
    }
    ppc_quad r = { { 0, 0 } };
#define CASE(xo, call)                                                              \
    case xo:                                                                        \
        for (unsigned k = 0; k < 4; k++) {                                          \
            const unsigned h = k / 2, at = 32 * (k % 2);                            \
            const uint32_t a = (uint32_t)(qa.d[h] >> at), b = (uint32_t)(qb.d[h] >> at); \
            const uint32_t c = (uint32_t)(qc.d[h] >> at);                           \
            (void)a; (void)c;                                                       \
            r.d[h] |= (uint64_t)(call) << at;                                       \
        }                                                                           \
        break;
    if (PPC_IS_VA(insn)) {
        switch (PPC_XO_VA(insn)) {
        PPC_VEC_FLOAT_VA_OPS(CASE)
        default: break;
        }
    } else {
        switch (PPC_XO_VX(insn)) {
        PPC_VEC_FLOAT_OPS(CASE)
        default:
            switch (PPC_XO_VX(insn) & ~PPC_VXR_RC) {
            PPC_VEC_FLOAT_COMPARE_OPS(CASE)
            default: break;
            }
        }
    }
#undef CASE
    return r;
}
