/*
 * fp_core.c - The software floating-point core: the format table, reading a value, the NaN rules,
 * the one rounder, and the arithmetic (add, subtract, multiply, divide, square root, the
 * fused multiply-add, make).
 *
 * Every operation builds its exact result as a sign, an exponent and a 128-bit
 * significand whose bit 0 is a sticky bit (set when anything nonzero lies below it), and
 * hands it to one rounder, which applies IEEE 754's rounding to the target's precision and
 * exponent range and reports what happened. Integer arithmetic only.
 */
#include "fp_int.h"

const uam_fpi_fmt uam_fpi_fmts[3] = {
    [UAM_FP_B32] = { 24, 8,  -126,   127,   127,   192 },
    [UAM_FP_B64] = { 53, 11, -1022,  1023,  1023,  1536 },
    [UAM_FP_X80] = { 64, 15, -16382, 16383, 16383, 24576 },
};

/* ---- reading a value ------------------------------------------------------------- */

/* The fraction field of a B32/B64 value (the bits below the exponent). */
static uint64_t frac_mask(uam_fp_fmt f)
{
    return (UINT64_C(1) << (uam_fpi_fmts[f].P - 1)) - 1;
}

/* Returns whether the operand is subnormal (or an x80 pseudo-denormal). */
static bool unpack_bits(const uam_fp_arch *arch, uam_fp_fmt f, uam_fpv a, uam_fpi_unp *u)
{
    const uam_fpi_fmt *F = &uam_fpi_fmts[f];
    bool quiet_bit, sub = false;
    u->snan = 0;
    u->sig = uam_fpi_u128_make(0, 0);
    u->exp = 0;
    if (f == UAM_FP_X80) {
        unsigned e = a.se & 0x7FFFu;
        bool ibit = a.m >> 63;
        u->neg = a.se >> 15;
        if (e == 0x7FFF) {
            if (!ibit) {
                u->cls = UAM_FPI_UNSUP;             /* pseudo-infinity, pseudo-NaN */
                return false;
            }
            if (!(a.m << 1)) {
                u->cls = UAM_FPI_INF;
                return false;
            }
            u->cls = UAM_FPI_NAN;
            quiet_bit = (a.m >> 62) & 1;
        } else if (e == 0) {
            if (!a.m) {
                u->cls = UAM_FPI_ZERO;
                return false;
            }
            /* subnormal (integer bit 0) or pseudo-denormal (1): m * 2^(1 - bias - 63) */
            unsigned lz = uam_fpi_clz64(a.m);
            u->cls = UAM_FPI_FIN;
            u->sig.hi = a.m << lz;
            u->exp = F->emin - (int32_t)lz;
            return true;
        } else {
            if (!ibit) {
                u->cls = UAM_FPI_UNSUP;             /* unnormal */
                return false;
            }
            u->cls = UAM_FPI_FIN;
            u->sig.hi = a.m;
            u->exp = (int32_t)e - F->bias;
            return false;
        }
    } else {
        const unsigned fb = F->P - 1;
        uint64_t bits = f == UAM_FP_B32 ? a.m & 0xFFFFFFFFu : a.m;
        uint64_t frac = bits & frac_mask(f);
        unsigned emask = (1u << F->ebits) - 1;
        unsigned e = (unsigned)(bits >> fb) & emask;
        u->neg = (bits >> (fb + F->ebits)) & 1;
        if (e == emask) {
            if (!frac) {
                u->cls = UAM_FPI_INF;
                return false;
            }
            u->cls = UAM_FPI_NAN;
            quiet_bit = (frac >> (fb - 1)) & 1;
        } else if (e == 0) {
            if (!frac) {
                u->cls = UAM_FPI_ZERO;
                return false;
            }
            unsigned lz = uam_fpi_clz64(frac);
            u->cls = UAM_FPI_FIN;
            u->sig.hi = frac << lz;
            u->exp = F->emin - (int32_t)fb + (63 - (int32_t)lz);
            return true;
        } else {
            u->cls = UAM_FPI_FIN;
            u->sig.hi = (frac | UINT64_C(1) << fb) << (64 - F->P);
            u->exp = (int32_t)e - F->bias;
            return sub;
        }
    }
    /* a NaN */
    if (arch) {
        if (arch->snan == UAM_FP_SNAN_IEEE)
            u->snan = !quiet_bit;
        else if (arch->snan == UAM_FP_SNAN_LEGACY)
            u->snan = quiet_bit;
    }
    return false;
}

void uam_fpi_unpack_raw(const uam_fp_arch *arch, uam_fp_fmt f, uam_fpv a, uam_fpi_unp *u)
{
    (void)unpack_bits(arch, f, a, u);
}

void uam_fpi_unpack(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpi_unp *u)
{
    if (unpack_bits(c->arch, f, a, u)) {
        c->flags |= UAM_FP_DENORMAL;
        if (c->daz) {
            u->cls = UAM_FPI_ZERO;
            u->exp = 0;
            u->sig = uam_fpi_u128_make(0, 0);
        }
    }
}

/* Whether a value of f is subnormal (or an x80 pseudo-denormal): for the class. */
bool uam_fpi_is_subnormal(uam_fp_fmt f, uam_fpv a)
{
    uam_fpi_unp u;
    return unpack_bits(NULL, f, a, &u);
}

/* ---- constants and NaNs ------------------------------------------------------------ */

uam_fpv uam_fpi_zero(uam_fp_fmt rf, bool neg)
{
    if (rf == UAM_FP_X80)
        return uam_fp_x80(neg ? 0x8000u : 0, 0);
    return uam_fp_b64(neg ? UINT64_C(1) << (rf == UAM_FP_B32 ? 31 : 63) : 0);
}

uam_fpv uam_fpi_inf(uam_fp_fmt rf, bool neg)
{
    if (rf == UAM_FP_X80)
        return uam_fp_x80((neg ? 0x8000u : 0) | 0x7FFFu, UINT64_C(1) << 63);
    if (rf == UAM_FP_B32)
        return uam_fp_b32((neg ? 0x80000000u : 0) | 0x7F800000u);
    return uam_fp_b64((neg ? UINT64_C(1) << 63 : 0) | UINT64_C(0x7FF0000000000000));
}

/* A NaN's sign and its fraction left-aligned in 64 bits (quiet bit at bit 63). */
static uint64_t nan_frac(uam_fp_fmt f, uam_fpv a, bool *neg)
{
    if (f == UAM_FP_X80) {
        *neg = a.se >> 15;
        return a.m << 1;
    }
    if (f == UAM_FP_B32) {
        *neg = (a.m >> 31) & 1;
        return (a.m & 0x7FFFFFu) << 41;
    }
    *neg = a.m >> 63;
    return (a.m & frac_mask(UAM_FP_B64)) << 12;
}

/* A NaN of rf from a sign and a left-aligned fraction (nonzero). */
static uam_fpv nan_pack(uam_fp_fmt rf, bool neg, uint64_t frac)
{
    if (rf == UAM_FP_X80)
        return uam_fp_x80((neg ? 0x8000u : 0) | 0x7FFFu, UINT64_C(1) << 63 | frac >> 1);
    if (rf == UAM_FP_B32)
        return uam_fp_b32((neg ? 0x80000000u : 0) | 0x7F800000u | (uint32_t)(frac >> 41));
    return uam_fp_b64((neg ? UINT64_C(1) << 63 : 0) | UINT64_C(0x7FF0000000000000) | frac >> 12);
}

uam_fpv uam_fpi_nan_move(uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a)
{
    bool neg;
    uint64_t frac = nan_frac(f, a, &neg) | UINT64_C(1) << 63;
    return nan_pack(rf, neg, frac);
}

/* widen's NaN: the fraction moved as it is (a signalling NaN stays signalling). */
uam_fpv uam_fpi_nan_widen(uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a)
{
    bool neg;
    uint64_t frac = nan_frac(f, a, &neg);
    return nan_pack(rf, neg, frac);
}

uam_fpv uam_fpi_invalid(uam_fp_ctx *c, uam_fp_fmt rf, uint32_t flags)
{
    c->flags |= UAM_FP_INVALID | flags;
    return c->arch->dnan[rf];
}

/* A NaN result chosen by the rule, quieted: the quiet bit set and moved to rf; under
 * legacy NaNs (where the set bit means signalling) the default NaN. */
static uam_fpv quieted(const uam_fp_arch *arch, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a)
{
    if (arch->snan == UAM_FP_SNAN_LEGACY)
        return arch->dnan[rf];
    return uam_fpi_nan_move(rf, f, a);
}

uam_fpv uam_fpi_nan(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, const uam_fpv *ops,
                    const uam_fpi_unp *u, unsigned n)
{
    const uam_fp_arch *arch = c->arch;
    for (unsigned k = 0; k < n; k++)
        if (u[k].cls == UAM_FPI_NAN && u[k].snan)
            c->flags |= UAM_FP_INVALID | UAM_FP_INV_SNAN;
    if (arch->nan == UAM_FP_NAN_DEFAULT)
        return arch->dnan[rf];
    int pick = -1;
    for (unsigned k = 0; k < n; k++) {
        if (u[k].cls != UAM_FPI_NAN)
            continue;
        if (pick < 0) {
            pick = (int)k;
            if (arch->nan == UAM_FP_NAN_FIRST)
                break;
            continue;
        }
        /* the x87 rule: a quiet NaN over a signalling one, then the larger significand
         * (as an x80 pattern, the quiet bit included), then the positive one */
        const uam_fpi_unp *p = &u[pick], *q = &u[k];
        if (p->snan != q->snan) {
            if (p->snan)
                pick = (int)k;
            continue;
        }
        bool pn, qn;
        uint64_t pf = nan_frac(f, ops[pick], &pn), qf = nan_frac(f, ops[k], &qn);
        if (qf > pf || (qf == pf && pn && !qn))
            pick = (int)k;
    }
    return quieted(arch, rf, f, ops[pick]);
}

/* ---- the rounder ------------------------------------------------------------------ */

/* sig's bits from bit k up (64 <= k <= 127, so at most 64 bits), the bit below them (the
 * round bit) and whether any bit under that is set; k >= 128: kept 0. */
static uint64_t split(uam_fpi_u128 sig, unsigned k, bool *rnd, bool *sticky)
{
    if (k >= 129) {
        *rnd = false;
        *sticky = !uam_fpi_is0(sig);
        return 0;
    }
    if (k == 128) {
        *rnd = sig.hi >> 63;
        *sticky = (sig.hi << 1) | sig.lo;
        return 0;
    }
    unsigned s = k - 64;            /* 0..63 */
    uint64_t kept = sig.hi >> s;
    if (s == 0) {
        *rnd = sig.lo >> 63;
        *sticky = sig.lo << 1;
    } else {
        *rnd = (sig.hi >> (s - 1)) & 1;
        *sticky = (sig.hi & ((UINT64_C(1) << (s - 1)) - 1)) | sig.lo;
    }
    return kept;
}

/* Whether to increment the kept magnitude, by the mode. */
static bool round_up(unsigned rm, bool neg, uint64_t kept, bool rnd, bool sticky)
{
    switch (rm) {
    case UAM_FP_RNE: return rnd && (sticky || (kept & 1));
    case UAM_FP_RMM: return rnd;
    case UAM_FP_RUP: return (rnd || sticky) && !neg;
    case UAM_FP_RDN: return (rnd || sticky) && neg;
    default:         return false;          /* RTZ */
    }
}

static unsigned bitlen64(uint64_t x)
{
    return x ? 64 - uam_fpi_clz64(x) : 0;
}

/* A finite nonzero value kept * 2^L whose leading exponent is e, packed into rf. */
static uam_fpv pack(uam_fp_fmt rf, bool neg, int32_t e, int32_t L, uint64_t kept)
{
    const uam_fpi_fmt *F = &uam_fpi_fmts[rf];
    bool sub = e < F->emin;
    int32_t base = (sub ? F->emin : e) - (F->P - 1);
    uint64_t m = kept << (L - base);
    uint64_t field = sub ? 0 : (uint64_t)(e + F->bias);
    if (rf == UAM_FP_X80)
        return uam_fp_x80((uint16_t)((neg ? 0x8000u : 0) | field), m);
    const unsigned fb = F->P - 1;
    return uam_fp_b64((uint64_t)neg << (fb + F->ebits) | field << fb | (m & frac_mask(rf)));
}

/* The largest finite value of rf at precision p. */
static uam_fpv max_finite(uam_fp_fmt rf, unsigned p, bool neg)
{
    const uam_fpi_fmt *F = &uam_fpi_fmts[rf];
    uint64_t kept = p == 64 ? ~UINT64_C(0) : (UINT64_C(1) << p) - 1;
    return pack(rf, neg, F->emax, F->emax - (int32_t)(p - 1), kept);
}

uam_fpv uam_fpi_round(uam_fp_ctx *c, uam_fp_fmt rf, unsigned p, bool neg, int32_t exp,
                      uam_fpi_u128 sig)
{
    const uam_fpi_fmt *F = &uam_fpi_fmts[rf];
    const unsigned P = F->P;
    bool rnd, sticky;

    /* 1. Tininess. After rounding: rounded to p bits with an unbounded exponent, the
     * value is below 2^emin; only a value just below 2^emin can round up to it. */
    bool tiny;
    if (exp >= F->emin)
        tiny = false;
    else if (c->arch->tiny == UAM_FP_TINY_BEFORE || exp < F->emin - 1)
        tiny = true;
    else {
        uint64_t kept = split(sig, 128 - p, &rnd, &sticky);
        bool inc = round_up(c->rm, neg, kept, rnd, sticky);
        uint64_t top = p == 64 ? ~UINT64_C(0) : (UINT64_C(1) << p) - 1;
        tiny = !(inc && kept == top);
    }

    /* 2. The underflow wrap: the exact value times 2^k, rounded as any value is. */
    if (tiny && (c->wrap & UAM_FP_WRAP_UNDERFLOW)) {
        uam_fp_ctx sub = *c;
        sub.wrap = 0;
        sub.ftz = UAM_FP_FTZ_OFF;
        sub.flags = 0;
        uam_fpv r = uam_fpi_round(&sub, rf, p, neg, exp + F->wrap, sig);
        c->flags |= sub.flags | UAM_FP_TINY
                  | ((sub.flags & UAM_FP_INEXACT) ? UAM_FP_UNDERFLOW : 0);
        return r;
    }

    /* 3. Flush, tiny rule. */
    if (tiny && c->ftz == UAM_FP_FTZ_TINY) {
        c->flags |= UAM_FP_TINY | UAM_FP_UNDERFLOW | UAM_FP_INEXACT;
        return uam_fpi_zero(rf, neg);
    }

    /* 4. Round at the weight of the result's last place: the precision's, or the
     * subnormal limit's when that is coarser. */
    int32_t L = exp - (int32_t)(p - 1), Lsub = F->emin - (int32_t)(P - 1);
    if (L < Lsub)
        L = Lsub;
    int32_t kk = L - exp + 127;             /* >= 128 - p >= 64 */
    uint64_t kept = split(sig, kk > 200 ? 200u : (unsigned)kk, &rnd, &sticky);
    bool inexact = rnd || sticky;
    bool inc = round_up(c->rm, neg, kept, rnd, sticky);
    if (inc) {
        kept++;
        if (kept == 0) {                    /* carried out of 64 bits (p == 64) */
            kept = UINT64_C(1) << 63;
            L++;
        } else if (p < 64 && kept == UINT64_C(1) << p) {
            kept >>= 1;
            L++;
        }
    }
    int32_t e = L + (int32_t)bitlen64(kept) - 1;

    /* 5. Flush, subnormal rule. */
    if (c->ftz == UAM_FP_FTZ_SUBNORMAL && kept && e < F->emin) {
        c->flags |= UAM_FP_TINY | UAM_FP_UNDERFLOW | UAM_FP_INEXACT;
        return uam_fpi_zero(rf, neg);
    }

    /* 6. Overflow. */
    if (kept && e > F->emax) {
        if (c->wrap & UAM_FP_WRAP_OVERFLOW) {
            uam_fp_ctx sub = *c;
            sub.wrap = 0;
            sub.ftz = UAM_FP_FTZ_OFF;
            sub.flags = 0;
            uam_fpv r = uam_fpi_round(&sub, rf, p, neg, exp - F->wrap, sig);
            c->flags |= sub.flags | UAM_FP_OVERFLOW;
            return r;
        }
        bool to_inf = c->rm == UAM_FP_RNE || c->rm == UAM_FP_RMM
                   || (c->rm == UAM_FP_RUP && !neg) || (c->rm == UAM_FP_RDN && neg);
        c->flags |= UAM_FP_OVERFLOW | UAM_FP_INEXACT | (to_inf ? UAM_FP_ROUNDED_UP : 0);
        return to_inf ? uam_fpi_inf(rf, neg) : max_finite(rf, p, neg);
    }

    /* 7, 8. Pack, and the flags. */
    uint32_t fl = 0;
    if (inexact)
        fl |= UAM_FP_INEXACT;
    if (inc)
        fl |= UAM_FP_ROUNDED_UP;
    if (tiny)
        fl |= UAM_FP_TINY | (inexact ? UAM_FP_UNDERFLOW : 0);
    c->flags |= fl;
    return kept ? pack(rf, neg, e, L, kept) : uam_fpi_zero(rf, neg);
}

uam_fpv uam_fpi_pack_exact(uam_fp_ctx *c, uam_fp_fmt rf, bool neg, int32_t exp,
                           uam_fpi_u128 sig)
{
    if (uam_fpi_is0(sig))
        return uam_fpi_zero(rf, neg);
    return uam_fpi_round(c, rf, uam_fpi_fmts[rf].P, neg, exp, sig);
}

uint64_t uam_fpi_round_to_int(unsigned rm, bool neg, int32_t exp, uam_fpi_u128 sig,
                              bool *inexact, bool *up, bool *carry)
{
    bool rnd, sticky;
    int32_t k = 127 - exp;                  /* exp < 64: k >= 64 */
    uint64_t kept = split(sig, k > 200 ? 200u : (unsigned)k, &rnd, &sticky);
    *inexact = rnd || sticky;
    *up = round_up(rm, neg, kept, rnd, sticky);
    *carry = false;
    if (*up) {
        kept++;
        *carry = kept == 0;
    }
    return kept;
}

/* ---- add and subtract ---------------------------------------------------------- */

static uam_fpv exact_zero_sum(const uam_fp_ctx *c, uam_fp_fmt rf)
{
    return uam_fpi_zero(rf, c->rm == UAM_FP_RDN);
}

/* Magnitude order of two finite unpacked values. */
static int cmp_fin(const uam_fpi_unp *a, const uam_fpi_unp *b)
{
    if (a->exp != b->exp)
        return a->exp < b->exp ? -1 : 1;
    return uam_fpi_cmp128(a->sig, b->sig);
}

/*
 * The sum of two finite nonzero values with effective signs. The larger is placed with
 * its leading bit at 126 (one bit of carry room) and the smaller shifted right by one more
 * than the exponent difference, every bit shifted out kept as a sticky bit 0. The larger's
 * low bits are zero, so after a subtraction bit 0 still says whether the exact difference
 * has anything below it. A left shift by more than one bit after a cancellation happens
 * only when the difference was 0 or 1, where nothing was shifted out.
 */
static uam_fpv sum_fin(uam_fp_ctx *c, uam_fp_fmt rf, unsigned p, uam_fpi_unp x, bool xneg,
                       uam_fpi_unp y, bool yneg, int32_t scale)
{
    if (cmp_fin(&x, &y) < 0) {
        uam_fpi_unp t = x; x = y; y = t;
        bool tn = xneg; xneg = yneg; yneg = tn;
    }
    uint32_t d = (uint32_t)(x.exp - y.exp);
    uam_fpi_u128 X = uam_fpi_shr128_sticky(x.sig, 1);
    uam_fpi_u128 Y = uam_fpi_shr128_sticky(y.sig, d >= 127 ? 128 : d + 1);
    uam_fpi_u128 S = xneg == yneg ? uam_fpi_add128(X, Y) : uam_fpi_sub128(X, Y);
    if (uam_fpi_is0(S))
        return exact_zero_sum(c, rf);
    unsigned lz = uam_fpi_clz128(S);
    S = uam_fpi_shl128(S, lz);
    return uam_fpi_round(c, rf, p, xneg, x.exp + 1 - (int32_t)lz + scale, S);
}

static uam_fpv addsub(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b,
                      bool subtract)
{
    uam_fpi_unp u[2];
    uam_fpi_unpack(c, f, a, &u[0]);
    uam_fpi_unpack(c, f, b, &u[1]);
    if (u[0].cls == UAM_FPI_UNSUP || u[1].cls == UAM_FPI_UNSUP)
        return uam_fpi_invalid(c, rf, UAM_FP_INV_UNSUP);
    if (u[0].cls == UAM_FPI_NAN || u[1].cls == UAM_FPI_NAN) {
        const uam_fpv ops[2] = { a, b };
        return uam_fpi_nan(c, rf, f, ops, u, 2);
    }
    const unsigned p = uam_fpi_prec(c, rf);
    bool an = u[0].neg, bn = u[1].neg ^ subtract;
    if (u[0].cls == UAM_FPI_INF || u[1].cls == UAM_FPI_INF) {
        if (u[0].cls == UAM_FPI_INF && u[1].cls == UAM_FPI_INF && an != bn)
            return uam_fpi_invalid(c, rf, UAM_FP_INV_ISI);
        return uam_fpi_inf(rf, u[0].cls == UAM_FPI_INF ? an : bn);
    }
    if (u[0].cls == UAM_FPI_ZERO && u[1].cls == UAM_FPI_ZERO)
        return an == bn ? uam_fpi_zero(rf, an) : exact_zero_sum(c, rf);
    if (u[0].cls == UAM_FPI_ZERO)
        return uam_fpi_round(c, rf, p, bn, u[1].exp, u[1].sig);
    if (u[1].cls == UAM_FPI_ZERO)
        return uam_fpi_round(c, rf, p, an, u[0].exp, u[0].sig);
    return sum_fin(c, rf, p, u[0], an, u[1], bn, 0);
}

uam_fpv uam_fp_add(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b)
{
    return addsub(c, rf, f, a, b, false);
}

uam_fpv uam_fp_sub(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b)
{
    return addsub(c, rf, f, a, b, true);
}

/* ---- multiply ------------------------------------------------------------------- */

static bool is_imz(const uam_fpi_unp *a, const uam_fpi_unp *b)
{
    return (a->cls == UAM_FPI_INF && b->cls == UAM_FPI_ZERO)
        || (a->cls == UAM_FPI_ZERO && b->cls == UAM_FPI_INF);
}

/* The exact product of two finite values' significands: 128 bits, leading bit at 127,
 * and its leading exponent in *exp. */
static uam_fpi_u128 product(const uam_fpi_unp *a, const uam_fpi_unp *b, int32_t *exp)
{
    uam_fpi_u128 P = uam_fpi_mul64(a->sig.hi, b->sig.hi);
    /* a = hiA * 2^(ea - 63), b = hiB * 2^(eb - 63): the product's bit 127 weighs
     * 2^(ea + eb + 1), its bit 126 2^(ea + eb) */
    *exp = a->exp + b->exp;
    if (P.hi >> 63)
        (*exp)++;
    else
        P = uam_fpi_shl128(P, 1);
    return P;
}

uam_fpv uam_fp_mul(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b)
{
    uam_fpi_unp u[2];
    uam_fpi_unpack(c, f, a, &u[0]);
    uam_fpi_unpack(c, f, b, &u[1]);
    if (u[0].cls == UAM_FPI_UNSUP || u[1].cls == UAM_FPI_UNSUP)
        return uam_fpi_invalid(c, rf, UAM_FP_INV_UNSUP);
    if (u[0].cls == UAM_FPI_NAN || u[1].cls == UAM_FPI_NAN) {
        const uam_fpv ops[2] = { a, b };
        return uam_fpi_nan(c, rf, f, ops, u, 2);
    }
    bool neg = u[0].neg ^ u[1].neg;
    if (is_imz(&u[0], &u[1]))
        return uam_fpi_invalid(c, rf, UAM_FP_INV_IMZ);
    if (u[0].cls == UAM_FPI_INF || u[1].cls == UAM_FPI_INF)
        return uam_fpi_inf(rf, neg);
    if (u[0].cls == UAM_FPI_ZERO || u[1].cls == UAM_FPI_ZERO)
        return uam_fpi_zero(rf, neg);
    int32_t exp;
    uam_fpi_u128 P = product(&u[0], &u[1], &exp);
    return uam_fpi_round(c, rf, uam_fpi_prec(c, rf), neg, exp, P);
}

/* ---- divide --------------------------------------------------------------------- */

uam_fpv uam_fp_div(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b)
{
    uam_fpi_unp u[2];
    uam_fpi_unpack(c, f, a, &u[0]);
    uam_fpi_unpack(c, f, b, &u[1]);
    if (u[0].cls == UAM_FPI_UNSUP || u[1].cls == UAM_FPI_UNSUP)
        return uam_fpi_invalid(c, rf, UAM_FP_INV_UNSUP);
    if (u[0].cls == UAM_FPI_NAN || u[1].cls == UAM_FPI_NAN) {
        const uam_fpv ops[2] = { a, b };
        return uam_fpi_nan(c, rf, f, ops, u, 2);
    }
    bool neg = u[0].neg ^ u[1].neg;
    if (u[0].cls == UAM_FPI_INF && u[1].cls == UAM_FPI_INF)
        return uam_fpi_invalid(c, rf, UAM_FP_INV_IDI);
    if (u[0].cls == UAM_FPI_ZERO && u[1].cls == UAM_FPI_ZERO)
        return uam_fpi_invalid(c, rf, UAM_FP_INV_ZDZ);
    if (u[0].cls == UAM_FPI_INF)
        return uam_fpi_inf(rf, neg);
    if (u[1].cls == UAM_FPI_INF || u[0].cls == UAM_FPI_ZERO)
        return uam_fpi_zero(rf, neg);
    if (u[1].cls == UAM_FPI_ZERO) {
        c->flags |= UAM_FP_DIVZERO;
        return uam_fpi_inf(rf, neg);
    }
    /*
     * A = hiA * 2^(ea - 63), B = hiB * 2^(eb - 63), both significands in [2^63, 2^64).
     * hiA >= hiB: the quotient Q = floor(hiA * 2^127 / hiB) lies in [2^127, 2^128) and
     * A / B = Q' * 2^(ea - eb - 127), so the leading exponent is ea - eb; the numerator
     * hiA * 2^127 is (hiA >> 1) * 2^128 + (hiA & 1) * 2^127.
     * hiA < hiB: Q = floor(hiA * 2^128 / hiB), leading exponent ea - eb - 1.
     * Q's 128 bits are two 64-bit steps; a nonzero final remainder is the sticky bit.
     */
    uint64_t A = u[0].sig.hi, B = u[1].sig.hi, r1, r2;
    int32_t exp = u[0].exp - u[1].exp;
    uint64_t q1;
    if (A >= B)
        q1 = uam_fpi_div128(A >> 1, (A & 1) << 63, B, &r1);
    else {
        q1 = uam_fpi_div128(A, 0, B, &r1);
        exp--;
    }
    uint64_t q2 = uam_fpi_div128(r1, 0, B, &r2);
    uam_fpi_u128 Q = uam_fpi_u128_make(q1, q2 | (r2 != 0));
    return uam_fpi_round(c, rf, uam_fpi_prec(c, rf), neg, exp, Q);
}

/* ---- square root ---------------------------------------------------------------- */

uam_fpv uam_fp_sqrt(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a)
{
    uam_fpi_unp u;
    uam_fpi_unpack(c, f, a, &u);
    if (u.cls == UAM_FPI_UNSUP)
        return uam_fpi_invalid(c, rf, UAM_FP_INV_UNSUP);
    if (u.cls == UAM_FPI_NAN)
        return uam_fpi_nan(c, rf, f, &a, &u, 1);
    if (u.cls == UAM_FPI_ZERO)
        return uam_fpi_zero(rf, u.neg);
    if (u.neg)
        return uam_fpi_invalid(c, rf, UAM_FP_INV_SQRT);
    if (u.cls == UAM_FPI_INF)
        return uam_fpi_inf(rf, false);
    /*
     * A = hiA * 2^(ea - 63). The radicand N = hiA * 2^sh with sh 67 or 68, chosen so
     * that ea - 63 - sh is even: N lies in [2^130, 2^132), its root r = floor(sqrt(N))
     * in [2^65, 2^66) (66 bits: one more than the widest precision and a round bit), and
     * sqrt(A) = sqrt(N) * 2^((ea - 63 - sh) / 2), whose leading exponent is floor(ea / 2).
     * The root is found two radicand bits at a time by the restoring recurrence; a
     * nonzero final remainder is the sticky bit (a root is never exactly a midpoint).
     * N's low 4 bits are zero, so its top 128 bits (T = N >> 4) feed 64 steps and two
     * more steps bring in zeros.
     */
    const bool odd = u.exp & 1;
    uam_fpi_u128 T = odd ? uam_fpi_u128_make(u.sig.hi, 0)                    /* sh 68 */
                         : uam_fpi_u128_make(u.sig.hi >> 1, u.sig.hi << 63); /* sh 67 */
    uam_fpi_u128 rem = { 0, 0 }, root = { 0, 0 };
    for (unsigned i = 0; i < 66; i++) {
        uint64_t pair = 0;
        if (i < 64) {
            pair = T.hi >> 62;
            T = uam_fpi_shl128(T, 2);
        }
        rem = uam_fpi_shl128(rem, 2);
        rem.lo |= pair;
        uam_fpi_u128 trial = uam_fpi_shl128(root, 2);
        trial.lo |= 1;
        root = uam_fpi_shl128(root, 1);
        if (uam_fpi_cmp128(rem, trial) >= 0) {
            rem = uam_fpi_sub128(rem, trial);
            root.lo |= 1;
        }
    }
    uam_fpi_u128 sig = uam_fpi_shl128(root, 62);
    sig.lo |= !uam_fpi_is0(rem);
    int32_t exp = (u.exp - (odd ? 1 : 0)) / 2;
    return uam_fpi_round(c, rf, uam_fpi_prec(c, rf), false, exp, sig);
}

/* ---- fused multiply-add ----------------------------------------------------------- */

static uam_fpv fma_any(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b,
                       uam_fpv d, unsigned neg, int32_t scale)
{
    if (f == UAM_FP_X80)
        return uam_fpi_invalid(c, rf, UAM_FP_INV_UNSUP);
    uam_fpi_unp u[3];
    uam_fpi_unpack(c, f, a, &u[0]);
    uam_fpi_unpack(c, f, b, &u[1]);
    uam_fpi_unpack(c, f, d, &u[2]);
    if (u[0].cls == UAM_FPI_NAN || u[1].cls == UAM_FPI_NAN || u[2].cls == UAM_FPI_NAN) {
        if (c->arch->imz_qnan && u[0].cls != UAM_FPI_NAN && u[1].cls != UAM_FPI_NAN
            && u[2].cls == UAM_FPI_NAN && is_imz(&u[0], &u[1]))
            c->flags |= UAM_FP_INVALID | UAM_FP_INV_IMZ;
        if (neg & UAM_FP_ORDER_ADB) {
            const uam_fpv ops[3] = { a, d, b };
            const uam_fpi_unp uo[3] = { u[0], u[2], u[1] };
            return uam_fpi_nan(c, rf, f, ops, uo, 3);
        }
        const uam_fpv ops[3] = { a, b, d };
        return uam_fpi_nan(c, rf, f, ops, u, 3);
    }
    if (is_imz(&u[0], &u[1]))
        return uam_fpi_invalid(c, rf, UAM_FP_INV_IMZ);

    const bool pn = u[0].neg ^ u[1].neg ^ ((neg & UAM_FP_NEG_PRODUCT) != 0);
    const bool dn = u[2].neg ^ ((neg & UAM_FP_NEG_ADDEND) != 0);
    const bool pinf = u[0].cls == UAM_FPI_INF || u[1].cls == UAM_FPI_INF;
    const bool pzero = u[0].cls == UAM_FPI_ZERO || u[1].cls == UAM_FPI_ZERO;
    const unsigned p = uam_fpi_fmts[rf].P;
    scale = uam_fpi_clamp(scale);
    uam_fpv r;
    if (pinf && u[2].cls == UAM_FPI_INF && pn != dn)
        return uam_fpi_invalid(c, rf, UAM_FP_INV_ISI);
    if (pinf)
        r = uam_fpi_inf(rf, pn);
    else if (u[2].cls == UAM_FPI_INF)
        r = uam_fpi_inf(rf, dn);
    else if (pzero && u[2].cls == UAM_FPI_ZERO)
        r = pn == dn ? uam_fpi_zero(rf, pn) : exact_zero_sum(c, rf);
    else if (pzero)
        r = uam_fpi_round(c, rf, p, dn, u[2].exp + scale, u[2].sig);
    else {
        int32_t pe;
        uam_fpi_u128 P = product(&u[0], &u[1], &pe);
        if (u[2].cls == UAM_FPI_ZERO)
            r = uam_fpi_round(c, rf, p, pn, pe + scale, P);
        else {
            /* The product (at most 106 bits, its low bits zero) and the addend (53) at
             * leading bit 126, the smaller-exponent one shifted right with sticky. A
             * shifted operand that loses bits is at least two binades below the other, so
             * a cancellation then moves the leading bit by two at most and the sticky bit
             * stays far below every rounding point. */
            uam_fpi_unp x = { UAM_FPI_FIN, 0, 0, pe, P };
            r = sum_fin(c, rf, p, x, pn, u[2], dn, scale);
        }
    }
    if (neg & UAM_FP_NEG_RESULT)        /* every NaN result returned above */
        r = uam_fp_neg(rf, r);
    return r;
}

uam_fpv uam_fp_fma(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b,
                   uam_fpv d, unsigned neg)
{
    return fma_any(c, rf, f, a, b, d, neg, 0);
}

uam_fpv uam_fp_fma_scaled(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a,
                          uam_fpv b, uam_fpv d, unsigned neg, int32_t scale)
{
    return fma_any(c, rf, f, a, b, d, neg, scale);
}

/* ---- make ------------------------------------------------------------------------ */

uam_fpv uam_fp_make(uam_fp_ctx *c, uam_fp_fmt rf, bool neg, uint64_t sig, int32_t exp)
{
    if (!sig)
        return uam_fpi_zero(rf, neg);
    unsigned lz = uam_fpi_clz64(sig);
    uam_fpi_u128 s = uam_fpi_u128_make(sig << lz, 0);
    return uam_fpi_round(c, rf, uam_fpi_fmts[rf].P, neg,
                         63 - (int32_t)lz + uam_fpi_clamp(exp), s);
}
