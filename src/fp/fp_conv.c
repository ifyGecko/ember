/*
 * fp_conv.c - The software floating-point core's conversions and the rest: between formats, to
 * and from integers, make-integral, scale, exponent and significand, remainder, compare,
 * min/max, class and quiet. Every rounded result goes through the one rounder
 * (fp_core.c).
 */
#include "fp_int.h"

/* An operand with its unused bits cleared. */
static uam_fpv clean(uam_fp_fmt f, uam_fpv a)
{
    if (f == UAM_FP_X80)
        return a;
    a.se = 0;
    if (f == UAM_FP_B32)
        a.m &= 0xFFFFFFFFu;
    return a;
}

/* The value an operand was read as: itself, or a zero of its sign under daz. */
static uam_fpv as_read(uam_fp_fmt f, uam_fpv a, const uam_fpi_unp *u)
{
    if (u->cls == UAM_FPI_ZERO)
        return uam_fpi_zero(f, u->neg);
    return clean(f, a);
}

/* ---- between formats ------------------------------------------------------------- */

uam_fpv uam_fp_convert(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a)
{
    uam_fpi_unp u;
    uam_fpi_unpack(c, f, a, &u);
    switch (u.cls) {
    case UAM_FPI_UNSUP: return uam_fpi_invalid(c, rf, UAM_FP_INV_UNSUP);
    case UAM_FPI_NAN:   return uam_fpi_nan(c, rf, f, &a, &u, 1);
    case UAM_FPI_INF:   return uam_fpi_inf(rf, u.neg);
    case UAM_FPI_ZERO:  return uam_fpi_zero(rf, u.neg);
    default:            return uam_fpi_round(c, rf, uam_fpi_fmts[rf].P, u.neg, u.exp, u.sig);
    }
}

uam_fpv uam_fp_widen(uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a)
{
    if (rf == f)
        return clean(f, a);
    uam_fpi_unp u;
    uam_fpi_unpack_raw(NULL, f, a, &u);
    switch (u.cls) {
    case UAM_FPI_NAN:  return uam_fpi_nan_widen(rf, f, a);
    case UAM_FPI_INF:  return uam_fpi_inf(rf, u.neg);
    case UAM_FPI_FIN: {
        /* exact in a wider format, and normal there: the rounder only packs */
        uam_fp_ctx scratch = uam_fp_ctx_make(&uam_fp_ppc, UAM_FP_RNE);
        return uam_fpi_pack_exact(&scratch, rf, u.neg, u.exp, u.sig);
    }
    default:           return uam_fpi_zero(rf, u.neg);
    }
}

/* ---- to and from integers -------------------------------------------------------- */

uint64_t uam_fp_to_int(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, unsigned bits,
                       bool is_signed, uint8_t rm, int scale)
{
    if (bits < 1)
        bits = 1;
    if (bits > 64)
        bits = 64;
    const uint64_t smax = (UINT64_C(1) << (bits - 1)) - 1;      /* signed maximum */
    const uint64_t umax = bits == 64 ? ~UINT64_C(0) : (UINT64_C(1) << bits) - 1;
    const uint64_t sat_pos = is_signed ? smax : umax;
    const uint64_t sat_neg = is_signed ? ~smax : 0;              /* -2^(bits-1), extended */
    uam_fpi_unp u;
    uam_fpi_unpack(c, f, a, &u);
    switch (u.cls) {
    case UAM_FPI_UNSUP:
        c->flags |= UAM_FP_INVALID | UAM_FP_INV_CVI | UAM_FP_INV_UNSUP;
        return sat_pos;
    case UAM_FPI_NAN:
        c->flags |= UAM_FP_INVALID | UAM_FP_INV_CVI | (u.snan ? UAM_FP_INV_SNAN : 0);
        return sat_pos;
    case UAM_FPI_INF:
        c->flags |= UAM_FP_INVALID | UAM_FP_INV_CVI;
        return u.neg ? sat_neg : sat_pos;
    case UAM_FPI_ZERO:
        return 0;
    default:
        break;
    }
    int32_t e = u.exp + uam_fpi_clamp(scale);
    bool inexact = false, up = false, carry = true;
    uint64_t n = 0;
    if (e < 64)
        n = uam_fpi_round_to_int(rm, u.neg, e, u.sig, &inexact, &up, &carry);
    bool in_range = !carry && (is_signed ? (u.neg ? n <= smax + 1 : n <= smax)
                                         : (u.neg ? n == 0 : n <= umax));
    if (!in_range) {
        c->flags |= UAM_FP_INVALID | UAM_FP_INV_CVI;
        return u.neg ? sat_neg : sat_pos;
    }
    if (inexact)
        c->flags |= UAM_FP_INEXACT | (up ? UAM_FP_ROUNDED_UP : 0);
    return u.neg ? 0 - n : n;
}

uam_fpv uam_fp_from_int(uam_fp_ctx *c, uam_fp_fmt rf, uint64_t v, unsigned bits,
                        bool is_signed, int scale)
{
    if (bits < 1)
        bits = 1;
    if (bits > 64)
        bits = 64;
    const uint64_t mask = bits == 64 ? ~UINT64_C(0) : (UINT64_C(1) << bits) - 1;
    uint64_t x = v & mask;
    bool neg = is_signed && ((x >> (bits - 1)) & 1);
    uint64_t mag = neg ? (~x + 1) & mask : x;
    if (!mag)
        return uam_fpi_zero(rf, false);
    unsigned lz = uam_fpi_clz64(mag);
    return uam_fpi_round(c, rf, uam_fpi_fmts[rf].P, neg,
                         63 - (int32_t)lz + uam_fpi_clamp(scale),
                         uam_fpi_u128_make(mag << lz, 0));
}

/* ---- integral value, scale, exponent, significand ------------------------------ */

/* The common start of the one-operand operations: a NaN, an unsupported operand, an
 * infinity or a zero answered here (returns true), else u holds a finite value. */
static bool special1(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpi_unp *u, uam_fpv *r)
{
    uam_fpi_unpack(c, f, a, u);
    switch (u->cls) {
    case UAM_FPI_UNSUP: *r = uam_fpi_invalid(c, f, UAM_FP_INV_UNSUP); return true;
    case UAM_FPI_NAN:   *r = uam_fpi_nan(c, f, f, &a, u, 1); return true;
    case UAM_FPI_INF:   *r = uam_fpi_inf(f, u->neg); return true;
    case UAM_FPI_ZERO:  *r = uam_fpi_zero(f, u->neg); return true;
    default:            return false;
    }
}

uam_fpv uam_fp_round_int(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, bool raise_inexact)
{
    uam_fpi_unp u;
    uam_fpv r;
    if (special1(c, f, a, &u, &r))
        return r;
    if (u.exp >= (int32_t)uam_fpi_fmts[f].P - 1)          /* already integral */
        return uam_fpi_pack_exact(c, f, u.neg, u.exp, u.sig);
    bool inexact, up, carry;
    uint64_t n = uam_fpi_round_to_int(c->rm, u.neg, u.exp, u.sig, &inexact, &up, &carry);
    if (raise_inexact && inexact)
        c->flags |= UAM_FP_INEXACT | (up ? UAM_FP_ROUNDED_UP : 0);
    if (!n)
        return uam_fpi_zero(f, u.neg);
    unsigned lz = uam_fpi_clz64(n);
    return uam_fpi_pack_exact(c, f, u.neg, 63 - (int32_t)lz, uam_fpi_u128_make(n << lz, 0));
}

uam_fpv uam_fp_scaleb(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, int64_t n)
{
    uam_fpi_unp u;
    uam_fpv r;
    if (special1(c, f, a, &u, &r))
        return r;
    return uam_fpi_round(c, f, uam_fpi_fmts[f].P, u.neg, u.exp + uam_fpi_clamp(n), u.sig);
}

uam_fpv uam_fp_logb(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a)
{
    uam_fpi_unp u;
    uam_fpi_unpack(c, f, a, &u);
    switch (u.cls) {
    case UAM_FPI_UNSUP: return uam_fpi_invalid(c, f, UAM_FP_INV_UNSUP);
    case UAM_FPI_NAN:   return uam_fpi_nan(c, f, f, &a, &u, 1);
    case UAM_FPI_INF:   return uam_fpi_inf(f, false);
    case UAM_FPI_ZERO:
        c->flags |= UAM_FP_DIVZERO;
        return uam_fpi_inf(f, true);
    default: {
        int32_t e = u.exp;
        uint64_t mag = (uint64_t)(e < 0 ? -(int64_t)e : e);
        return uam_fp_make(c, f, e < 0, mag, 0);
    }
    }
}

uam_fpv uam_fp_significand(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a)
{
    uam_fpi_unp u;
    uam_fpv r;
    if (special1(c, f, a, &u, &r))
        return r;
    return uam_fpi_pack_exact(c, f, u.neg, 0, u.sig);
}

/* ---- remainder ----------------------------------------------------------------- */

uam_fpv uam_fp_rem(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, unsigned how,
                   unsigned max_step, unsigned *quot, bool *partial)
{
    unsigned qdummy;
    bool pdummy;
    if (!quot)
        quot = &qdummy;
    if (!partial)
        partial = &pdummy;
    *quot = 0;
    *partial = false;
    uam_fpi_unp u[2];
    uam_fpi_unpack(c, f, a, &u[0]);
    uam_fpi_unpack(c, f, b, &u[1]);
    if (u[0].cls == UAM_FPI_UNSUP || u[1].cls == UAM_FPI_UNSUP)
        return uam_fpi_invalid(c, f, UAM_FP_INV_UNSUP);
    if (u[0].cls == UAM_FPI_NAN || u[1].cls == UAM_FPI_NAN) {
        const uam_fpv ops[2] = { a, b };
        return uam_fpi_nan(c, f, f, ops, u, 2);
    }
    if (u[0].cls == UAM_FPI_INF || u[1].cls == UAM_FPI_ZERO)
        return uam_fpi_invalid(c, f, UAM_FP_INV_REM);
    if (u[0].cls == UAM_FPI_ZERO)
        return uam_fpi_zero(f, u[0].neg);
    if (u[1].cls == UAM_FPI_INF)
        return uam_fpi_pack_exact(c, f, u[0].neg, u[0].exp, u[0].sig);

    /* a = Ma * 2^(ea - 63), b = Mb * 2^(eb - 63), D = ea - eb. */
    const uint64_t Ma = u[0].sig.hi, Mb = u[1].sig.hi;
    const int32_t D = u[0].exp - u[1].exp;
    bool rneg = u[0].neg;
    if (D < 0) {
        /* |a| < |b|: the quotient is 0, or 1 when rounding to nearest and |a| > |b| / 2
         * (only possible with D = -1, where that is Ma > Mb). */
        if (how == UAM_FP_REM_NEAREST && D == -1 && Ma > Mb) {
            /* |b| - |a| = (2 Mb - Ma) * 2^(ea - 63), with a's sign flipped */
            uam_fpi_u128 R = uam_fpi_sub128(uam_fpi_u128_make(Mb >> 63, Mb << 1),
                                            uam_fpi_u128_make(0, Ma));
            unsigned lz = uam_fpi_clz128(R);
            *quot = 1;
            return uam_fpi_pack_exact(c, f, !rneg, u[0].exp + 64 - (int32_t)lz,
                                      uam_fpi_shl128(R, lz));
        }
        return uam_fpi_pack_exact(c, f, rneg, u[0].exp, u[0].sig);
    }
    /* The quotient of Ma * 2^step by Mb, step bits at a time (at most 63 per division);
     * its low three bits kept. */
    uint32_t step = (uint32_t)D;
    if (max_step && step > max_step) {
        step = max_step;
        *partial = true;
    }
    uint64_t r = Ma, q3 = 0;
    if (r >= Mb) {
        r -= Mb;
        q3 = 1;
    }
    for (uint32_t left = step; left; ) {
        unsigned k = left > 63 ? 63 : left;
        uint64_t qk = uam_fpi_div128(r >> (64 - k), r << k, Mb, &r);
        q3 = ((q3 << k) | qk) & 7;
        left -= k;
    }
    if (!*partial && how == UAM_FP_REM_NEAREST) {
        uint64_t other = Mb - r;
        if (r > other || (r == other && (q3 & 1))) {
            r = other;
            rneg = !rneg;
            q3 = (q3 + 1) & 7;
        }
    }
    *quot = (unsigned)q3;
    if (!r)
        return uam_fpi_zero(f, u[0].neg);
    /* r * 2^(eb - 63 + D - step) */
    unsigned lz = uam_fpi_clz64(r);
    return uam_fpi_pack_exact(c, f, rneg, u[1].exp - (int32_t)lz + (D - (int32_t)step),
                              uam_fpi_u128_make(r << lz, 0));
}

/* ---- compare and min/max ------------------------------------------------------- */

/* The order of two non-NaN unpacked values: -1, 0, 1. */
static int order(const uam_fpi_unp *a, const uam_fpi_unp *b)
{
    static const int rank[] = { [UAM_FPI_ZERO] = 0, [UAM_FPI_FIN] = 1, [UAM_FPI_INF] = 2 };
    if (a->cls == UAM_FPI_ZERO && b->cls == UAM_FPI_ZERO)
        return 0;
    if (a->neg != b->neg)
        return a->neg ? -1 : 1;
    int m;
    if (rank[a->cls] != rank[b->cls])
        m = rank[a->cls] < rank[b->cls] ? -1 : 1;
    else if (a->cls != UAM_FPI_FIN)
        m = 0;
    else if (a->exp != b->exp)
        m = a->exp < b->exp ? -1 : 1;
    else
        m = uam_fpi_cmp128(a->sig, b->sig);
    return a->neg ? -m : m;
}

int uam_fp_compare(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, bool signalling)
{
    uam_fpi_unp u[2];
    uam_fpi_unpack(c, f, a, &u[0]);
    uam_fpi_unpack(c, f, b, &u[1]);
    if (u[0].cls == UAM_FPI_UNSUP || u[1].cls == UAM_FPI_UNSUP) {
        c->flags |= UAM_FP_INVALID | UAM_FP_INV_UNSUP;
        return UAM_FP_UN;
    }
    if (u[0].cls == UAM_FPI_NAN || u[1].cls == UAM_FPI_NAN) {
        if ((u[0].cls == UAM_FPI_NAN && u[0].snan) || (u[1].cls == UAM_FPI_NAN && u[1].snan))
            c->flags |= UAM_FP_INVALID | UAM_FP_INV_SNAN;
        if (signalling)
            c->flags |= UAM_FP_INVALID | UAM_FP_INV_CMP;
        return UAM_FP_UN;
    }
    int o = order(&u[0], &u[1]);
    return o < 0 ? UAM_FP_LT : o > 0 ? UAM_FP_GT : UAM_FP_EQ;
}

uam_fpv uam_fp_minmax(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, unsigned how)
{
    uam_fpi_unp u[2];
    uam_fpi_unpack(c, f, a, &u[0]);
    uam_fpi_unpack(c, f, b, &u[1]);
    if (u[0].cls == UAM_FPI_UNSUP || u[1].cls == UAM_FPI_UNSUP)
        return uam_fpi_invalid(c, f, UAM_FP_INV_UNSUP);
    if (u[0].cls == UAM_FPI_NAN || u[1].cls == UAM_FPI_NAN) {
        if ((u[0].cls == UAM_FPI_NAN && u[0].snan) || (u[1].cls == UAM_FPI_NAN && u[1].snan))
            c->flags |= UAM_FP_INV_SNAN;
        c->flags |= UAM_FP_INVALID | UAM_FP_INV_CMP;
        return clean(f, b);
    }
    int o = order(&u[0], &u[1]);
    bool take_a = u[0].cls == UAM_FPI_ZERO && u[1].cls == UAM_FPI_ZERO ? false
                : how == UAM_FP_MAX_X86 ? o > 0 : o < 0;
    return take_a ? as_read(f, a, &u[0]) : as_read(f, b, &u[1]);
}

/* ---- class and quiet ----------------------------------------------------------- */

unsigned uam_fp_class(const uam_fp_arch *arch, uam_fp_fmt f, uam_fpv a)
{
    uam_fpi_unp u;
    uam_fpi_unpack_raw(arch, f, a, &u);
    unsigned k;
    switch (u.cls) {
    case UAM_FPI_ZERO:  k = UAM_FP_C_ZERO; break;
    case UAM_FPI_FIN:   k = uam_fpi_is_subnormal(f, a) ? UAM_FP_C_SUBNORMAL : UAM_FP_C_NORMAL; break;
    case UAM_FPI_INF:   k = UAM_FP_C_INF; break;
    case UAM_FPI_NAN:   k = u.snan ? UAM_FP_C_SNAN : UAM_FP_C_QNAN; break;
    default:            k = UAM_FP_C_UNSUPPORTED; break;
    }
    return k | (u.neg ? UAM_FP_C_NEG : 0);
}

uam_fpv uam_fp_quiet(const uam_fp_arch *arch, uam_fp_fmt f, uam_fpv a)
{
    uam_fpi_unp u;
    uam_fpi_unpack_raw(arch, f, a, &u);
    if (u.cls != UAM_FPI_NAN || !u.snan)
        return clean(f, a);
    if (arch->snan == UAM_FP_SNAN_LEGACY)
        return arch->dnan[f];
    return uam_fpi_nan_move(f, f, a);
}
