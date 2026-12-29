/*
 * fp_xr.c - Binary32 with an extended range (uam/fp.h, uam_fpxr_*): exponent 255 is an
 * exponent like the others, a zero exponent means zero whatever the fraction, results are
 * truncated, and nothing is infinite, subnormal or a NaN.
 *
 * An arithmetic of its own beside the core's: it shares no path with fp_core.c, whose rules
 * have no place for it, and only the count of leading zeros with fp_int.h.
 *
 * Every operation comes to a sum of two exact terms, of at most 48 bits each, or to one, and
 * then to one rounding.
 */
#include "fp_int.h"

#define SMAX 0x7FFFFFFFu            /* the largest magnitude: 2^129 - 2^105 */

/* (-1)^neg * m * 2^e */
typedef struct term { bool neg; uint64_t m; int32_t e; } term;

/* An operand, and DIFF where IEEE 754 reads it as something else. */
static term read(uint32_t v, uint32_t *flags)
{
    const uint32_t exp = v >> 23 & 0xFF, frac = v & 0x7FFFFF;
    if (exp == 255 || (exp == 0 && frac))
        *flags |= UAM_FPXR_DIFF;
    return (term){ v >> 31, exp ? frac | 0x800000 : 0, (int32_t)exp - 150 };
}

/* The one rounding: t truncated to 24 bits. `more`: the exact magnitude is t's and a part of
 * its last bit. */
static uint32_t truncate(term t, bool more, uint32_t *flags)
{
    if (!t.m)
        return 0;                   /* exact: the caller has no `more` without a bit of m */
    const unsigned up = uam_fpi_clz64(t.m);
    const uint64_t m = t.m << up;   /* bit 63 is the leading one */
    const int32_t exp = t.e + 63 - (int32_t)up + 127;
    const uint32_t frac = (uint32_t)(m >> 40) & 0x7FFFFF, sign = (uint32_t)t.neg << 31;
    more = more || m << 24;
    if (exp < 1) {
        *flags |= UAM_FPXR_UNDERFLOW | UAM_FPXR_DIFF;
        return 0;
    }
    if (exp > 255 || (exp == 255 && frac == 0x7FFFFF && more)) {   /* above Smax before rounding */
        *flags |= UAM_FPXR_OVERFLOW | UAM_FPXR_DIFF;
        return sign | SMAX;
    }
    if (exp == 255)
        *flags |= UAM_FPXR_DIFF;
    return sign | (uint32_t)exp << 23 | frac;
}

/* a + b, rounded. The larger term is moved up to bit 62, which leaves 14 bits and more below
 * its 48; the smaller one is moved down to its place, and what falls out there is less than
 * one unit of the difference's last bit. A difference that loses its leading bits has terms at
 * most one place apart, and lost nothing. */
static uint32_t sum(term a, term b, uint32_t *flags)
{
    if (!a.m)
        return truncate(b, false, flags);
    if (!b.m)
        return truncate(a, false, flags);
    unsigned up = uam_fpi_clz64(a.m) - 1;
    a.m <<= up;
    a.e -= (int32_t)up;
    up = uam_fpi_clz64(b.m) - 1;
    b.m <<= up;
    b.e -= (int32_t)up;
    if (a.e < b.e || (a.e == b.e && a.m < b.m)) {
        const term t = a;
        a = b;
        b = t;
    }
    const uint32_t down = (uint32_t)(a.e - b.e);
    const uint64_t kept = down < 64 ? b.m >> down : 0;
    const bool lost = down < 64 ? (kept << down) != b.m : true;
    if (a.neg == b.neg)
        a.m += kept;                /* below 2^64 */
    else
        a.m -= kept + lost;         /* the exact difference is this and a part of a unit */
    return truncate(a, lost, flags);
}

static term product(term a, term b) { return (term){ a.neg != b.neg, a.m * b.m, a.e + b.e }; }

uint32_t uam_fpxr_add(uint32_t a, uint32_t b, uint32_t *flags)
{
    const term x = read(a, flags), y = read(b, flags);
    return sum(x, y, flags);
}

uint32_t uam_fpxr_sub(uint32_t a, uint32_t b, uint32_t *flags) { return uam_fpxr_add(a, b ^ 0x80000000u, flags); }

uint32_t uam_fpxr_mul(uint32_t a, uint32_t b, uint32_t *flags)
{
    const term x = read(a, flags), y = read(b, flags);
    return truncate(product(x, y), false, flags);
}

uint32_t uam_fpxr_fma(uint32_t a, uint32_t b, uint32_t d, unsigned neg, uint32_t *flags)
{
    const term x = read(a, flags), y = read(b, flags);
    term p = product(x, y), z = read(d, flags);
    p.neg ^= (neg & UAM_FP_NEG_PRODUCT) != 0;
    z.neg ^= (neg & UAM_FP_NEG_ADDEND) != 0;
    return sum(p, z, flags);
}

uint32_t uam_fpxr_make(bool neg, uint64_t sig, int32_t exp, uint32_t *flags)
{
    return truncate((term){ neg, sig, exp }, false, flags);
}

uint32_t uam_fpxr_from_int(uint32_t v, bool is_signed, int scale, uint32_t *flags)
{
    const bool neg = is_signed && v >> 31;
    return uam_fpxr_make(neg, neg ? 0u - v : v, scale, flags);
}

uint32_t uam_fpxr_to_int(uint32_t a, bool is_signed, int scale)
{
    uint32_t ignored = 0;
    const term t = read(a, &ignored);
    const int32_t e = t.e + scale;
    uint64_t m;                     /* truncated; from 2^32 on only that it is so large counts */
    if (e >= 0)
        m = !t.m ? 0 : e > 9 ? UINT64_C(1) << 33 : t.m << e;
    else
        m = e > -24 ? t.m >> -e : 0;
    const uint64_t most = is_signed ? UINT64_C(0x7FFFFFFF) + t.neg : t.neg ? 0 : UINT32_MAX;
    if (m > most)
        m = most;
    return t.neg ? 0u - (uint32_t)m : (uint32_t)m;
}

int uam_fpxr_compare(uint32_t a, uint32_t b, bool magnitude)
{
    /* a zero's sign and fraction do not count; the others are ordered as integers */
    const int64_t x = a & 0x7F800000u ? (int64_t)(a & SMAX) : 0, y = b & 0x7F800000u ? (int64_t)(b & SMAX) : 0;
    const int64_t p = !magnitude && a >> 31 ? -x : x, q = !magnitude && b >> 31 ? -y : y;
    return p < q ? UAM_FP_LT : p > q ? UAM_FP_GT : UAM_FP_EQ;
}
