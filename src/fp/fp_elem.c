/*
 * fp_elem.c - The elementary functions of the x87's 80-bit format: 2^x - 1, y log2 x,
 * y log2(x + 1), atan2, tan, sin and cos (uam/fp.h). Integer arithmetic only, so a result
 * and its flags are the same on every host and every build; not correctly rounded, and not
 * the bits of any processor: the value is computed to about 2^-118 relative and then
 * rounded once, at 64 bits in the context's mode, by the core's rounder, so the error is
 * below one unit in the last place (and the result almost always the correctly rounded
 * one).
 *
 * The working form is the core's unpacked one: a sign, an exponent and a 128-bit
 * significand ("wide", value sig * 2^(exp - 127), bit 127 set), with a multiply (the top
 * 128 bits of the 256-bit product), an add (the smaller operand shifted with a sticky bit)
 * and a divide (two 64-bit quotient digits, Knuth's algorithm D). The series are Horner
 * sums in fixed point: Q0.128 (v / 2^128) and Q1.127 (v / 2^127). Their arguments are made
 * small first, with tables (fp_elem_tab.h, written by tests/fp/gen_fp_elem_tab.py):
 *
 *   log2      x = 2^k m, m in [0.75, 1.5); r = 1/c to 24 bits for c = j/256 the nearest;
 *             t = m r - 1 exactly (|t| < 2^-8.5); log2 x = k - log2 r + ln(1 + t)/ln 2,
 *             ln(1 + t) = t (1 - t/2 + t^2/3 ...).
 *   2^x - 1   x = n + i/64 + f (|f| <= 1/128): 2^n 2^(i/64) (1 + (e^(f ln 2) - 1)) - 1;
 *             |x| < 1/128 directly, e^w - 1 = w (1 + w/2! + w^2/3! ...).
 *   atan      t = min/max of |y| and |x|; c = j/64 the nearest, d = (t - c)/(1 + t c),
 *             atan t = atan c + d (1 - d^2/3 + ...); then pi/2 - a, pi - a, the sign of y.
 *   sin, cos  x * 2/pi with 2/pi to 256 bits (a 64 x 256-bit product, exact): the quadrant,
 *             the fraction to the nearest quarter turn, j/64 of it from a table of
 *             sin and cos of j pi/128 and the rest d (|d| <= pi/256) by the series;
 *             |x| < 2^-7 directly. tan = sin / cos.
 *
 * The reduction is accurate over the whole domain |x| < 2^63: no 80-bit value there lies
 * closer than 2^-68.8 to a multiple of pi/2 in units of pi/2 (tests/fp/pi_distance.py works
 * it out from the continued fraction of 2/pi), so 256 bits of 2/pi leave at least 124
 * correct bits of the reduced argument. A real x87 reduces with a 66-bit pi and gives other
 * values for large arguments; this follows the mathematical value.
 */
#include "fp_int.h"
#include "fp_elem_tab.h"

#define X80 UAM_FP_X80

typedef uam_fpi_u128 u128;

/* A wide value: (-1)^neg * sig * 2^(exp - 127), sig normalised (bit 127 set); sig 0 is a
 * zero. */
typedef struct wide { bool neg; int32_t exp; u128 sig; } wide;

static u128 U(uint64_t hi, uint64_t lo) { return uam_fpi_u128_make(hi, lo); }

#define TOP UINT64_C(0x8000000000000000)

/* ---- 128-bit fixed point ------------------------------------------------------------ */

/* floor(a * b / 2^128). */
static u128 mulhi(u128 a, u128 b)
{
    const u128 hh = uam_fpi_mul64(a.hi, b.hi), hl = uam_fpi_mul64(a.hi, b.lo);
    const u128 lh = uam_fpi_mul64(a.lo, b.hi), ll = uam_fpi_mul64(a.lo, b.lo);
    uint64_t w1 = hl.lo + lh.lo;
    unsigned c = w1 < hl.lo;
    w1 += ll.hi;
    c += w1 < ll.hi;
    uint64_t w2 = hh.lo + hl.hi;
    unsigned c2 = w2 < hh.lo;
    w2 += lh.hi;
    c2 += w2 < lh.hi;
    w2 += c;
    c2 += w2 < c;
    return U(hh.hi + c2, w2);
}

/* x >> n, n >= 128 gives 0. */
static u128 shr128(u128 x, unsigned n)
{
    if (n == 0)
        return x;
    if (n >= 128)
        return U(0, 0);
    if (n >= 64)
        return U(0, x.hi >> (n - 64));
    return U(x.hi >> n, x.hi << (64 - n) | x.lo >> n);
}

/* c[0] + s z (c[1] + s z (c[2] + ...)), s = -1 (alt) or +1, n terms, in Q0.128: the
 * series here keep every partial sum in [0, 1). */
static u128 horner(const u128 *c, unsigned n, u128 z, bool alt)
{
    u128 acc = c[n - 1];
    for (unsigned k = n - 1; k-- > 0;) {
        const u128 p = mulhi(acc, z);
        acc = alt ? uam_fpi_sub128(c[k], p) : uam_fpi_add128(c[k], p);
    }
    return acc;
}

/* 1 - zq (zq in Q0.128) in Q1.127, one unit lower still: the series it ends are
 * alternating with a positive tail, so the value lies below 1 - zq even when zq rounds to
 * nothing (sin x < x and cos x < 1 for the smallest x). */
static u128 one_minus(u128 zq)
{
    return uam_fpi_sub128(U(TOP, 0), uam_fpi_add128(shr128(zq, 1), U(0, 1)));
}

/* 1 + zq in Q1.127 (zq < 1). */
static u128 one_plus(u128 zq)
{
    return uam_fpi_add128(U(TOP, 0), shr128(zq, 1));
}

/* ---- wide values -------------------------------------------------------------------- */

static const wide W_ZERO = { false, 0, { 0, 0 } };

/* The value of n words (w[n-1] the most significant) times 2^-point, its bits below the
 * top 128 ORed into bit 0. */
static wide w_words(bool neg, const uint64_t *w, unsigned n, int32_t point)
{
    int top = (int)n - 1;
    while (top >= 0 && !w[top])
        top--;
    if (top < 0)
        return W_ZERO;
    const unsigned lz = uam_fpi_clz64(w[top]);
    const int32_t B = 64 * top + 63 - (int32_t)lz;      /* the leading bit's index */
    /* bits B .. B - 127 */
    uint64_t hi = w[top] << lz, mid = top >= 1 ? w[top - 1] : 0, lo = top >= 2 ? w[top - 2] : 0;
    u128 sig;
    if (lz)
        sig = U(hi | mid >> (64 - lz), mid << lz | lo >> (64 - lz));
    else
        sig = U(hi, mid);
    bool sticky = lz ? (lo << lz) != 0 : lo != 0;
    for (int k = top - 3; k >= 0 && !sticky; k--)
        sticky = w[k] != 0;
    sig.lo |= sticky;
    wide r = { neg, B - point, sig };
    return r;
}

/* v / 2^point. */
static wide w_fix(bool neg, u128 v, int32_t point)
{
    const uint64_t w[2] = { v.lo, v.hi };
    return w_words(neg, w, 2, point);
}

/* |w| < 1 in Q0.128 (exp <= -1). */
static u128 w_q0(wide w)
{
    return shr128(w.sig, (unsigned)(-w.exp - 1 > 200 ? 200 : -w.exp - 1));
}

/* |w| <= 1 in Q1.127 (exp <= 0). */
static u128 w_q1(wide w)
{
    return shr128(w.sig, (unsigned)(-w.exp > 200 ? 200 : -w.exp));
}

static wide w_int(bool neg, uint32_t k)
{
    const uint64_t w[1] = { k };
    return w_words(neg, w, 1, 0);
}

static wide w_mul(wide a, wide b)
{
    if (uam_fpi_is0(a.sig) || uam_fpi_is0(b.sig))
        return W_ZERO;
    u128 p = mulhi(a.sig, b.sig);
    int32_t e = a.exp + b.exp;
    if (p.hi >> 63)
        e++;
    else
        p = uam_fpi_shl128(p, 1);
    wide r = { a.neg != b.neg, e, p };
    return r;
}

static wide w_add(wide a, wide b)
{
    if (uam_fpi_is0(a.sig))
        return b;
    if (uam_fpi_is0(b.sig))
        return a;
    if (a.exp < b.exp || (a.exp == b.exp && uam_fpi_cmp128(a.sig, b.sig) < 0)) {
        const wide t = a;
        a = b;
        b = t;
    }
    const int64_t d = (int64_t)a.exp - b.exp;
    const u128 bs = uam_fpi_shr128_sticky(b.sig, d > 200 ? 200u : (unsigned)d);
    wide r = { a.neg, a.exp, { 0, 0 } };
    if (a.neg == b.neg) {
        u128 s = uam_fpi_add128(a.sig, bs);
        if (uam_fpi_cmp128(s, a.sig) < 0) {            /* carried out */
            const uint64_t lost = s.lo & 1;
            s = shr128(s, 1);
            s.hi |= TOP;
            s.lo |= lost;
            r.exp++;
        }
        r.sig = s;
        return r;
    }
    const u128 s = uam_fpi_sub128(a.sig, bs);
    if (uam_fpi_is0(s))
        return W_ZERO;
    const unsigned lz = uam_fpi_clz128(s);
    r.sig = uam_fpi_shl128(s, lz);
    r.exp -= (int32_t)lz;
    return r;
}

/* floor(a 2^128 / b), a < b, b's bit 127 set: two 64-bit quotient digits, each estimated
 * from the top two words of the remainder and the divisor's top word and corrected (at
 * most twice: Knuth, TAOCP vol. 2, 4.3.1, theorem B). */
static u128 div_frac(u128 a, u128 b)
{
    uint64_t q[2];
    u128 r = a;
    for (unsigned i = 0; i < 2; i++) {
        uint64_t qh, rem;
        if (r.hi >= b.hi)
            qh = ~UINT64_C(0);
        else
            qh = uam_fpi_div128(r.hi, r.lo, b.hi, &rem);
        /* p = qh * b, three words */
        const u128 pl = uam_fpi_mul64(qh, b.lo), ph = uam_fpi_mul64(qh, b.hi);
        uint64_t p0 = pl.lo, p1 = pl.hi + ph.lo, p2 = ph.hi + (p1 < pl.hi);
        /* n = r * 2^64, three words: r.hi r.lo 0 */
        uint64_t n0 = 0, n1 = r.lo, n2 = r.hi;
        while (p2 > n2 || (p2 == n2 && (p1 > n1 || (p1 == n1 && p0 > n0)))) {
            qh--;                                        /* p -= b */
            const uint64_t b0 = p0 < b.lo;
            p0 -= b.lo;
            const uint64_t t1 = p1 - b.hi, b1 = (p1 < b.hi) | (t1 < b0);
            p1 = t1 - b0;
            p2 -= b1;
        }
        /* r = n - p (< b: two words) */
        const uint64_t c0 = n0 < p0;
        n0 -= p0;
        const uint64_t t1 = n1 - p1, c1 = (n1 < p1) | (t1 < c0);
        n1 = t1 - c0;
        (void)c1;
        r = U(n1, n0);
        q[i] = qh;
    }
    return U(q[0], q[1]);
}

static wide w_div(wide a, wide b)
{
    if (uam_fpi_is0(a.sig))
        return W_ZERO;
    wide r = { a.neg != b.neg, a.exp - b.exp, { 0, 0 } };
    if (uam_fpi_cmp128(a.sig, b.sig) < 0) {
        r.sig = div_frac(a.sig, b.sig);
        r.exp--;
    } else {
        r.sig = div_frac(shr128(a.sig, 1), b.sig);
    }
    return r;
}

static wide w_abs(wide a)
{
    a.neg = false;
    return a;
}

/* An operand, unpacked, as a wide value. */
static wide w_of(const uam_fpi_unp *u)
{
    wide r = { u->neg != 0, u->exp, u->sig };
    return r;
}

/* The result: a computed value, rounded once (with a sticky bit: it is not exact). */
static uam_fpv w_round(uam_fp_ctx *c, wide w)
{
    u128 s = w.sig;
    s.lo |= 1;
    return uam_fpi_round(c, X80, 64, w.neg, w.exp, s);
}

/* pi/2 * 2^k. */
static wide w_pio2(int32_t k)
{
    wide r = { false, k, ELEM_PIO2 };
    return r;
}

/* ---- the series ---------------------------------------------------------------------- */

/* ln(1 + t), |t| < 2^-8.5: t (1 - t/2 + t^2/3 - ...). */
static wide ln1p_small(wide t)
{
    const u128 T = w_q0(t);
    u128 P;
    if (!t.neg)
        P = one_minus(mulhi(T, horner(ELEM_LOG_Q, 14, T, true)));
    else
        P = one_plus(mulhi(T, horner(ELEM_LOG_Q, 14, T, false)));
    return w_mul(t, w_fix(false, P, 127));
}

/* e^w - 1, |w| < 2^-7.5: w (1 + w/2! + w^2/3! + ...). */
static wide expm1_small(wide w)
{
    const u128 W = w_q0(w);
    u128 P;
    if (!w.neg)
        P = one_plus(mulhi(W, horner(ELEM_EXP_Q, 12, W, false)));
    else
        P = one_minus(mulhi(W, horner(ELEM_EXP_Q, 12, W, true)));
    return w_mul(w, w_fix(false, P, 127));
}

/* atan d, |d| <= 2^-7: d (1 - d^2/3 + d^4/5 - ...). */
static wide atan_small(wide d)
{
    if (uam_fpi_is0(d.sig))
        return d;
    const u128 D = w_q0(d), z = mulhi(D, D);
    const u128 P = one_minus(mulhi(z, horner(ELEM_ATAN_Q, 9, z, true)));
    return w_mul(d, w_fix(false, P, 127));
}

/* ---- log2 ---------------------------------------------------------------------------- */

/* log2(2^k m), m = M / 2^127 in [0.75, 1.5), m != 1, exact: M has no bit below 2^-100. */
static wide log2_km(int32_t k, u128 M)
{
    const unsigned j = (unsigned)((M.hi + (UINT64_C(1) << 54)) >> 55);   /* round(256 m) */
    const uint64_t R = ELEM_LOG_R[j - 192];
    /* M R = m r 2^151, three words; t 2^151 = M R - 2^151 */
    const u128 a = uam_fpi_mul64(M.lo, R), b = uam_fpi_mul64(M.hi, R);
    uint64_t p0 = a.lo, p1 = b.lo + a.hi, p2 = b.hi + (p1 < a.hi);
    const uint64_t one2 = UINT64_C(1) << 23;          /* 2^151 in the top word */
    bool tneg = false;
    if (p2 >= one2) {
        p2 -= one2;
    } else {                                          /* 2^151 - P */
        tneg = true;
        p0 = 0 - p0;
        const uint64_t c0 = p0 != 0;
        const uint64_t q1 = 0 - p1 - c0, c1 = p1 != 0 || c0;
        p1 = q1;
        p2 = one2 - p2 - c1;
    }
    const uint64_t w[3] = { p0, p1, p2 };
    const wide t = w_words(tneg, w, 3, 151);
    wide u = w_mul(ln1p_small(t), w_fix(false, ELEM_INV_LN2, 127));
    if (j != 256)
        u = w_add(w_fix(j < 256, ELEM_LOG_T[j - 192], 128), u);
    if (k)
        u = w_add(w_int(k < 0, (uint32_t)(k < 0 ? -k : k)), u);
    return u;
}

/* log2 of a positive finite wide value that is not a power of two, computed exactly (no
 * bit below 2^-100 of its significand's leading bit is set). */
static wide log2_wide(wide z)
{
    if (z.sig.hi >= UINT64_C(0xC000000000000000))
        return log2_km(z.exp + 1, shr128(z.sig, 1));
    return log2_km(z.exp, z.sig);
}

/* y * k exactly (k a nonzero integer), rounded once: y log2 2^k. */
static uam_fpv times_int(uam_fp_ctx *c, const uam_fpi_unp *y, int32_t k)
{
    const u128 p = uam_fpi_mul64(y->sig.hi, (uint64_t)(k < 0 ? -(int64_t)k : k));
    const uint64_t w[2] = { p.lo, p.hi };
    const wide r = w_words((y->neg != 0) != (k < 0), w, 2, 63 - y->exp);
    return uam_fpi_round(c, X80, 64, r.neg, r.exp, r.sig);
}

static uam_fpv zero(bool neg) { return uam_fpi_zero(X80, neg); }
static uam_fpv inf(bool neg)  { return uam_fpi_inf(X80, neg); }

/* y log2 x of operands already read, x positive finite, y finite nonzero or not. */
static uam_fpv x80_ylog2x_op(uam_fp_ctx *c, uam_fpv y, uam_fpv x)
{
    uam_fpi_unp u[2];
    uam_fpi_unpack(c, X80, y, &u[0]);
    uam_fpi_unpack(c, X80, x, &u[1]);
    const uam_fpi_unp *uy = &u[0], *ux = &u[1];
    if (uy->cls == UAM_FPI_UNSUP || ux->cls == UAM_FPI_UNSUP)
        return uam_fpi_invalid(c, X80, UAM_FP_INV_UNSUP);
    if (uy->cls == UAM_FPI_NAN || ux->cls == UAM_FPI_NAN) {
        const uam_fpv ops[2] = { y, x };
        return uam_fpi_nan(c, X80, X80, ops, u, 2);
    }
    const bool yn = uy->neg;
    if (ux->neg && ux->cls != UAM_FPI_ZERO)
        return uam_fpi_invalid(c, X80, UAM_FP_INV_DOMAIN);       /* log of a negative value */
    if (ux->cls == UAM_FPI_ZERO) {                                /* log2 0 = -inf */
        if (uy->cls == UAM_FPI_ZERO)
            return uam_fpi_invalid(c, X80, UAM_FP_INV_IMZ);
        if (uy->cls != UAM_FPI_INF)
            c->flags |= UAM_FP_DIVZERO;
        return inf(!yn);
    }
    if (ux->cls == UAM_FPI_INF) {
        if (uy->cls == UAM_FPI_ZERO)
            return uam_fpi_invalid(c, X80, UAM_FP_INV_IMZ);
        return inf(yn);
    }
    /* x positive finite: log2 x has the sign of k = exponent < 0, and is 0 for x = 1 */
    const int32_t k = ux->exp;
    const bool pow2 = ux->sig.hi == TOP;
    const bool lneg = k < 0;
    if (pow2 && k == 0) {                                         /* log2 1 = +0 */
        if (uy->cls == UAM_FPI_INF)
            return uam_fpi_invalid(c, X80, UAM_FP_INV_IMZ);
        return zero(yn);
    }
    if (uy->cls == UAM_FPI_INF)
        return inf(yn != lneg);
    if (uy->cls == UAM_FPI_ZERO)
        return zero(yn != lneg);
    if (pow2)
        return times_int(c, uy, k);
    const wide l = log2_wide(w_of(ux));
    return w_round(c, w_mul(l, w_of(uy)));
}

uam_fpv uam_fp_x80_ylog2x(uam_fp_ctx *c, uam_fpv y, uam_fpv x)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = x80_ylog2x_op(c, y, x);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(X80, y) || uam_fpi_isnan(X80, x));
    return r;
}

static uam_fpv x80_ylog2xp1_op(uam_fp_ctx *c, uam_fpv y, uam_fpv x)
{
    uam_fpi_unp u[2];
    uam_fpi_unpack(c, X80, y, &u[0]);
    uam_fpi_unpack(c, X80, x, &u[1]);
    const uam_fpi_unp *uy = &u[0], *ux = &u[1];
    if (uy->cls == UAM_FPI_UNSUP || ux->cls == UAM_FPI_UNSUP)
        return uam_fpi_invalid(c, X80, UAM_FP_INV_UNSUP);
    if (uy->cls == UAM_FPI_NAN || ux->cls == UAM_FPI_NAN) {
        const uam_fpv ops[2] = { y, x };
        return uam_fpi_nan(c, X80, X80, ops, u, 2);
    }
    const bool yn = uy->neg, xn = ux->neg;
    if (ux->cls == UAM_FPI_ZERO) {                                /* log2(1 + -0) = -0 */
        if (uy->cls == UAM_FPI_INF)
            return uam_fpi_invalid(c, X80, UAM_FP_INV_IMZ);
        return zero(yn != xn);
    }
    if (ux->cls == UAM_FPI_INF) {
        if (xn)
            return uam_fpi_invalid(c, X80, UAM_FP_INV_DOMAIN);
        if (uy->cls == UAM_FPI_ZERO)
            return uam_fpi_invalid(c, X80, UAM_FP_INV_IMZ);
        return inf(yn);
    }
    const bool minus_one = xn && ux->exp == 0 && ux->sig.hi == TOP;
    if (xn && ux->exp >= 0 && !minus_one)
        return uam_fpi_invalid(c, X80, UAM_FP_INV_DOMAIN);       /* x < -1 */
    if (minus_one) {                                              /* log2 0 = -inf */
        if (uy->cls == UAM_FPI_ZERO)
            return uam_fpi_invalid(c, X80, UAM_FP_INV_IMZ);
        if (uy->cls != UAM_FPI_INF)
            c->flags |= UAM_FP_DIVZERO;
        return inf(!yn);
    }
    /* 1 + x > 0, log2(1 + x) of x's sign */
    if (uy->cls == UAM_FPI_INF)
        return inf(yn != xn);
    if (uy->cls == UAM_FPI_ZERO)
        return zero(yn != xn);
    const wide xw = w_of(ux);
    if (ux->exp < -8) {                                           /* |x| < 2^-8 */
        const wide l = w_mul(ln1p_small(xw), w_fix(false, ELEM_INV_LN2, 127));
        return w_round(c, w_mul(l, w_of(uy)));
    }
    /* 1 + x, exact while x < 2^64 (x has no bit below 2^-72 here) */
    static const wide one = { false, 0, { TOP, 0 } };
    const wide z = w_add(xw, one);
    if (ux->exp <= 64 && z.sig.hi == TOP && z.sig.lo == 0)
        return times_int(c, uy, z.exp);                           /* 1 + x = 2^k, k != 0 */
    return w_round(c, w_mul(log2_wide(z), w_of(uy)));
}

uam_fpv uam_fp_x80_ylog2xp1(uam_fp_ctx *c, uam_fpv y, uam_fpv x)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = x80_ylog2xp1_op(c, y, x);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(X80, y) || uam_fpi_isnan(X80, x));
    return r;
}

/* ---- 2^x - 1 ------------------------------------------------------------------------- */

static uam_fpv x80_exp2m1_op(uam_fp_ctx *c, uam_fpv x)
{
    uam_fpi_unp u;
    uam_fpi_unpack(c, X80, x, &u);
    if (u.cls == UAM_FPI_UNSUP)
        return uam_fpi_invalid(c, X80, UAM_FP_INV_UNSUP);
    if (u.cls == UAM_FPI_NAN)
        return uam_fpi_nan(c, X80, X80, &x, &u, 1);
    if (u.cls == UAM_FPI_ZERO)
        return zero(u.neg);
    if (u.cls == UAM_FPI_INF) {                                   /* +inf, or -1 */
        if (!u.neg)
            return inf(false);
        return uam_fp_x80(0xBFFF, TOP);
    }
    const int32_t e = u.exp;
    const uint64_t M = u.sig.hi;
    if (e >= 15) {                     /* |x| >= 2^15: an overflow, or -1 + 2^x (x <= -2^15) */
        wide r = { u.neg, u.neg ? -1 : 40000, { ~UINT64_C(0), ~UINT64_C(0) } };
        return w_round(c, r);
    }
    if (e >= 0 && !(M << (e + 1))) {   /* an integer n: 2^n - 1, ones */
        const unsigned n = (unsigned)(M >> (63 - e));
        const u128 ones = n >= 128 ? U(~UINT64_C(0), ~UINT64_C(0))
                                   : uam_fpi_shl128(U(~UINT64_C(0), ~UINT64_C(0)), 128 - n);
        /* n > 0: 2^n - 1 (n ones from 2^(n-1)); n < 0: -(1 - 2^n) (|n| ones from 2^-1) */
        return uam_fpi_round(c, X80, 64, u.neg, u.neg ? -1 : (int32_t)n - 1, ones);
    }
    const wide xw = w_of(&u);
    static const wide ln2 = { false, -1, ELEM_LN2 };
    if (e < -7)                                                   /* |x| < 2^-7 */
        return w_round(c, expm1_small(w_mul(xw, ln2)));
    /* V = |x| 64 2^64; j = round(64 |x|) */
    const u128 V = uam_fpi_shl128(U(0, M), (unsigned)(e + 7));
    const bool up = V.lo >> 63;
    const int64_t jm = (int64_t)(V.hi + up);
    const uint64_t fm = up ? 0 - V.lo : V.lo;                    /* |f| 2^70 */
    const bool fneg = u.neg != up;
    const int64_t js = u.neg ? -jm : jm;
    if (js == 0)
        return w_round(c, expm1_small(w_mul(xw, ln2)));
    const unsigned i = (unsigned)(js & 63);
    const int64_t n = (js - (int64_t)i) / 64;
    const wide E = fm ? expm1_small(w_mul(w_fix(fneg, U(0, fm), 70), ln2)) : W_ZERO;
    const wide T = w_fix(false, ELEM_EXP2_T[i], 127);
    wide A = w_add(T, w_mul(T, E));                               /* 2^(i/64 + f) */
    A.exp += (int32_t)n;
    return w_round(c, w_add(A, w_int(true, 1)));
}

uam_fpv uam_fp_x80_exp2m1(uam_fp_ctx *c, uam_fpv x)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = x80_exp2m1_op(c, x);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(X80, x));
    return r;
}

/* ---- atan2 ----------------------------------------------------------------------------- */

/* atan t, 0 < t <= 1. */
static wide atan_w(wide t)
{
    if (t.exp < -7)
        return atan_small(t);
    const u128 T = w_q1(t);
    const unsigned j = (unsigned)((T.hi + (UINT64_C(1) << 56)) >> 57);   /* round(64 t), 1..64 */
    const u128 C = U((uint64_t)j << 57, 0);
    const bool dneg = uam_fpi_cmp128(T, C) < 0;
    const u128 num = dneg ? uam_fpi_sub128(C, T) : uam_fpi_sub128(T, C);
    /* 1 + t c = 1 + T j / 2^133 */
    const u128 a = uam_fpi_mul64(T.lo, j), b = uam_fpi_mul64(T.hi, j);
    const uint64_t w[3] = { a.lo, b.lo + a.hi, b.hi + (b.lo + a.hi < a.hi) };
    static const wide one = { false, 0, { TOP, 0 } };
    const wide den = w_add(one, w_words(false, w, 3, 133));
    const wide d = w_div(w_fix(dneg, num, 127), den);
    return w_add(w_fix(false, ELEM_ATAN_T[j], 128), atan_small(d));
}

static uam_fpv x80_atan2_op(uam_fp_ctx *c, uam_fpv y, uam_fpv x)
{
    uam_fpi_unp u[2];
    uam_fpi_unpack(c, X80, y, &u[0]);
    uam_fpi_unpack(c, X80, x, &u[1]);
    const uam_fpi_unp *uy = &u[0], *ux = &u[1];
    if (uy->cls == UAM_FPI_UNSUP || ux->cls == UAM_FPI_UNSUP)
        return uam_fpi_invalid(c, X80, UAM_FP_INV_UNSUP);
    if (uy->cls == UAM_FPI_NAN || ux->cls == UAM_FPI_NAN) {
        const uam_fpv ops[2] = { y, x };
        return uam_fpi_nan(c, X80, X80, ops, u, 2);
    }
    const bool yn = uy->neg, xn = ux->neg;
    wide a;
    if (uy->cls == UAM_FPI_ZERO) {
        if (!xn)
            return zero(yn);                                      /* +-0 */
        a = w_pio2(1);                                            /* +-pi */
    } else if (uy->cls == UAM_FPI_INF) {
        if (ux->cls != UAM_FPI_INF) {
            a = w_pio2(0);                                        /* +-pi/2 */
        } else if (!xn) {
            a = w_pio2(-1);                                       /* +-pi/4 */
        } else {
            wide q = w_pio2(-1);                                  /* +-3pi/4 */
            q.neg = true;
            a = w_add(w_pio2(1), q);
        }
    } else if (ux->cls == UAM_FPI_INF) {
        if (!xn)
            return zero(yn);
        a = w_pio2(1);
    } else if (ux->cls == UAM_FPI_ZERO) {
        a = w_pio2(0);
    } else {
        const wide ay = w_abs(w_of(uy)), ax = w_abs(w_of(ux));
        const bool swap = ay.exp > ax.exp
                       || (ay.exp == ax.exp && uam_fpi_cmp128(ay.sig, ax.sig) > 0);
        a = atan_w(swap ? w_div(ax, ay) : w_div(ay, ax));
        if (swap) {
            a.neg = true;
            a = w_add(w_pio2(0), a);
        }
        if (xn) {
            a.neg = true;
            a = w_add(w_pio2(1), a);
        }
    }
    a.neg = yn;
    return w_round(c, a);
}

uam_fpv uam_fp_x80_atan2(uam_fp_ctx *c, uam_fpv y, uam_fpv x)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = x80_atan2_op(c, y, x);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(X80, y) || uam_fpi_isnan(X80, x));
    return r;
}

/* ---- sin, cos, tan ----------------------------------------------------------------- */

typedef struct trig {
    unsigned q;          /* the quadrant, 0..3 */
    bool xneg;           /* x's sign */
    wide sr;             /* sin r (its sign in sr.neg) and cos r (>= 0) of the reduced r */
    wide cr;
    wide d;              /* |x| when it was not reduced (|x| < 2^-7), else a zero */
} trig;

/* 64 bits of the 320-bit p from bit pos up (bits above 319 are 0). */
static uint64_t bits64(const uint64_t p[5], unsigned pos)
{
    const unsigned w = pos / 64, b = pos % 64;
    const uint64_t lo = w < 5 ? p[w] : 0, hi = w + 1 < 5 ? p[w + 1] : 0;
    return b ? lo >> b | hi << (64 - b) : lo;
}

/* Reduce a finite nonzero x, |x| < 2^63: x = (q + r / (pi/2)) pi/2, |r| <= pi/4. */
static void reduce(const uam_fpi_unp *u, trig *t)
{
    const int32_t e = u->exp;
    const uint64_t M = u->sig.hi;
    unsigned j = 0;
    bool rneg = false, dneg = false;
    wide d;
    t->q = 0;
    t->xneg = u->neg;
    t->d = W_ZERO;
    if (e < -7) {                                                 /* |x| < 2^-7: r = x */
        d = w_abs(w_of(u));
        t->d = d;
    } else {
        /* P = M * 2/pi 2^256: x 2/pi = P 2^(e - 319) */
        uint64_t p[5] = { 0, 0, 0, 0, 0 };
        for (unsigned k = 0; k < 4; k++) {
            const u128 m = uam_fpi_mul64(M, ELEM_TWO_OVER_PI[3 - k]);
            uint64_t s = p[k] + m.lo;
            const uint64_t c1 = s < m.lo;
            p[k] = s;
            p[k + 1] = m.hi + c1;                    /* m.hi < 2^64 - 1: no carry out */
        }
        const unsigned s0 = (unsigned)(319 - e);     /* the bit of weight 1 */
        unsigned q = (unsigned)(bits64(p, s0) & 3);
        uint64_t w[4] = { bits64(p, s0 - 256), bits64(p, s0 - 192), bits64(p, s0 - 128),
                          bits64(p, s0 - 64) };       /* the fraction, w[3] on top */
        if (w[3] >> 63) {                            /* nearer the next quarter turn */
            q++;
            rneg = true;
            unsigned cy = 1;
            for (unsigned k = 0; k < 4; k++) {
                w[k] = ~w[k] + cy;
                cy = cy && w[k] == 0;
            }
        }
        j = (unsigned)((w[3] + (UINT64_C(1) << 57)) >> 58);   /* round(64 f), 0..32 */
        const uint64_t cj = (uint64_t)j << 58;
        if (w[3] >= cj) {
            w[3] -= cj;
        } else {                                     /* j/64 - f */
            dneg = true;
            unsigned cy = 1;
            for (unsigned k = 0; k < 4; k++) {
                w[k] = ~w[k] + cy;
                cy = cy && w[k] == 0;
            }
            w[3] += cj;
        }
        t->q = q & 3;
        d = w_mul(w_words(false, w, 4, 256), w_pio2(0));
    }
    /* sin |d| and cos d */
    const u128 D = w_q0(d), z = mulhi(D, D);
    const u128 Ps = one_minus(mulhi(z, horner(ELEM_SIN_Q, 7, z, true)));
    const u128 Cd = one_minus(mulhi(z, horner(ELEM_COS_Q, 7, z, true)));
    const wide sd = w_mul(d, w_fix(false, Ps, 127));
    if (j == 0) {
        t->sr = sd;
        t->sr.neg = rneg != dneg && !uam_fpi_is0(sd.sig);
        t->cr = w_fix(false, Cd, 127);
        return;
    }
    /* sin(a + d) = sin a cos d + cos a sin d, cos(a + d) = cos a cos d - sin a sin d,
     * a = j pi/128; in Q0.128 */
    const u128 S = w_q0(sd), C0 = uam_fpi_shl128(Cd, 1);
    const u128 A = mulhi(ELEM_SIN_T[j], C0), B = mulhi(ELEM_COS_T[j], S);
    const u128 Cc = mulhi(ELEM_COS_T[j], C0), Ds = mulhi(ELEM_SIN_T[j], S);
    t->sr = w_fix(rneg, dneg ? uam_fpi_sub128(A, B) : uam_fpi_add128(A, B), 128);
    t->cr = w_fix(false, dneg ? uam_fpi_add128(Cc, Ds) : uam_fpi_sub128(Cc, Ds), 128);
}

/* Read a trigonometric operand: false with *out set when the result is decided (a special
 * operand, or out of range). */
static bool trig_operand(uam_fp_ctx *c, uam_fpv x, uam_fpi_unp *u, bool *range, uam_fpv *out)
{
    *range = false;
    uam_fpi_unpack(c, X80, x, u);
    if (u->cls == UAM_FPI_UNSUP) {
        *out = uam_fpi_invalid(c, X80, UAM_FP_INV_UNSUP);
        return false;
    }
    if (u->cls == UAM_FPI_NAN) {
        *out = uam_fpi_nan(c, X80, X80, &x, u, 1);
        return false;
    }
    if (u->cls == UAM_FPI_INF) {
        *out = uam_fpi_invalid(c, X80, UAM_FP_INV_DOMAIN);
        return false;
    }
    if (u->cls == UAM_FPI_FIN && u->exp >= 63) {                  /* |x| >= 2^63 */
        *range = true;
        *out = x;
        return false;
    }
    return u->cls == UAM_FPI_FIN;                                 /* a zero: the caller's */
}

static uam_fpv x80_tan_op(uam_fp_ctx *c, uam_fpv x, bool *range)
{
    uam_fpi_unp u;
    uam_fpv r;
    if (!trig_operand(c, x, &u, range, &r))
        return u.cls == UAM_FPI_ZERO ? zero(u.neg) : r;
    trig t;
    reduce(&u, &t);
    wide v;
    if (t.q & 1) {
        v = w_div(t.cr, t.sr);
        v.neg = !t.sr.neg;
    } else {
        v = w_div(t.sr, t.cr);
        /* tan x > x for 0 < x: kept so where the quotient's truncations reach x's last
         * place (x small enough that x^3/3 lies below the working precision) */
        if (!uam_fpi_is0(t.d.sig) && (v.exp < t.d.exp
                                      || (v.exp == t.d.exp && uam_fpi_cmp128(v.sig, t.d.sig) <= 0))) {
            v.exp = t.d.exp;
            v.sig = uam_fpi_add128(t.d.sig, U(0, 1));
        }
    }
    v.neg = v.neg != t.xneg;
    return w_round(c, v);
}

uam_fpv uam_fp_x80_tan(uam_fp_ctx *c, uam_fpv x, bool *range)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = x80_tan_op(c, x, range);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(X80, x));
    return r;
}

static void x80_sincos_op(uam_fp_ctx *c, uam_fpv x, uam_fpv *s, uam_fpv *co, bool *range)
{
    uam_fpi_unp u;
    uam_fpv r;
    if (!trig_operand(c, x, &u, range, &r)) {
        if (u.cls == UAM_FPI_ZERO) {
            if (s)
                *s = zero(u.neg);
            if (co)
                *co = uam_fp_x80(0x3FFF, TOP);
            return;
        }
        if (s)
            *s = r;
        if (co)
            *co = r;
        return;
    }
    trig t;
    reduce(&u, &t);
    if (s) {
        wide v;
        if (t.q & 1)
            v = t.cr;
        else
            v = t.sr;
        if (t.q & 2)
            v.neg = !v.neg;
        v.neg = v.neg != t.xneg;
        *s = w_round(c, v);
    }
    if (co) {
        wide v;
        if (t.q & 1) {
            v = t.sr;
            if (!(t.q & 2))
                v.neg = !v.neg;
        } else {
            v = t.cr;
            if (t.q & 2)
                v.neg = true;
        }
        *co = w_round(c, v);
    }
}

void uam_fp_x80_sincos(uam_fp_ctx *c, uam_fpv x, uam_fpv *s, uam_fpv *co, bool *range)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    x80_sincos_op(c, x, s, co, range);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(X80, x));
}
