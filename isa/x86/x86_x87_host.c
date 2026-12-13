/*
 * x86_x87_host.c - The x87 transcendentals (F2XM1, FYL2X, FYL2XP1, FPATAN, FPTAN, FSIN,
 * FCOS, FSINCOS), in the host's long double, until they move to the software float core
 * (REDESIGN.md 17, stage F7). Everything else of the x87 is in x86_x87.c, on the core.
 *
 * A register goes to the host's long double and the result comes back through the bridge
 * below: the bytes themselves where long double is the x87 format (x86-64 hosts), so the
 * result is the host library's; elsewhere (IEEE quadruple on AArch64 Linux, a plain double
 * on macOS on Apple silicon) an exact conversion in, and the result rounded to nearest into
 * the 80-bit format out, as precise as the host is. Unnormals, pseudo-NaNs and
 * pseudo-infinities go in as a negative NaN.
 */
#include <float.h>
#include <math.h>
#include <string.h>

#include "x86.h"

#if LDBL_MANT_DIG == 64 && LDBL_MAX_EXP == 16384
/* The x87 format itself (x86-64 hosts): the first 10 bytes, little-endian. */
long double x86_x87_to_ld(uam_fpv a)
{
    long double v = 0;
    uint8_t b[10];
    x86_x87_store80(b, a);
    memcpy(&v, b, sizeof(b));
    return v;
}

uam_fpv x86_x87_from_ld(long double v)
{
    uint8_t b[10];
    memcpy(b, &v, sizeof(b));
    return x86_x87_load80(b);
}
#else
long double x86_x87_to_ld(uam_fpv a)
{
    const bool neg = a.se >> 15;
    switch (uam_fp_class(&uam_fp_x87, UAM_FP_X80, a) & UAM_FP_C_KIND) {
    case UAM_FP_C_UNSUPPORTED: return -NAN;
    case UAM_FP_C_QNAN: case UAM_FP_C_SNAN: return neg ? -NAN : NAN;
    case UAM_FP_C_INF:  return neg ? -INFINITY : INFINITY;
    case UAM_FP_C_ZERO: return neg ? -0.0L : 0.0L;
    default: {
        /* m * 2^(e - 63), a denormal's e that of the smallest normal: the significand in
         * two halves, each exact in any binary long double */
        const int e = (a.se & 0x7FFF ? (int)(a.se & 0x7FFF) : 1) - 16383;
        const long double v = ldexpl((long double)(a.m >> 32), e - 31)
                            + ldexpl((long double)(a.m & 0xFFFFFFFFu), e - 63);
        return neg ? -v : v;
    }
    }
}

/* The value hi:lo * 2^(e - 128) rounded to nearest into the 80-bit format, once. */
uam_fpv x86_x87_from_ld(long double v)
{
    const bool neg = signbit(v);
    if (isnan(v))
        return uam_fp_x80((uint16_t)(neg << 15 | 0x7FFF), UINT64_C(0xC000000000000000));
    if (isinf(v))
        return uam_fp_x80((uint16_t)(neg << 15 | 0x7FFF), UINT64_C(0x8000000000000000));
    if (v == 0)
        return uam_fp_x80((uint16_t)(neg << 15), 0);
    int e;
    const long double m = frexpl(fabsl(v), &e);  /* [0.5, 1) * 2^e */
    const long double t = ldexpl(m, 64);         /* [2^63, 2^64) */
    uint64_t hi = (uint64_t)t;
    const uint64_t lo = (uint64_t)ldexpl(t - (long double)hi, 64);  /* the bits below */
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_x87, UAM_FP_RNE);
    if (e - 1 < -16383)                          /* the last place 2 or more bits above */
        return uam_fp_make(&c, UAM_FP_X80, neg, hi | (lo != 0), e - 64);   /* lo: sticky */
    if (e - 1 == -16383) {                       /* the last place is hi's bit 1 */
        const uint64_t kept = (hi >> 1) + ((hi & 1) && (lo || (hi & 2)));
        return uam_fp_make(&c, UAM_FP_X80, neg, kept, e - 63);
    }
    /* the last place is hi's bit 0: round on lo, to nearest even */
    if (lo > UINT64_C(0x8000000000000000) || (lo == UINT64_C(0x8000000000000000) && (hi & 1))) {
        if (++hi == 0)
            return uam_fp_make(&c, UAM_FP_X80, neg, UINT64_C(1), e);
    }
    return uam_fp_make(&c, UAM_FP_X80, neg, hi, e - 64);
}
#endif

#define LD(v)  x86_x87_to_ld(v)
#define F80(v) x86_x87_from_ld(v)

uam_fpv x86_x87_f2xm1(uam_fpv x)              { return F80(exp2l(LD(x)) - 1.0L); }
uam_fpv x86_x87_fyl2x(uam_fpv y, uam_fpv x)   { return F80(LD(y) * log2l(LD(x))); }
uam_fpv x86_x87_fyl2xp1(uam_fpv y, uam_fpv x) { return F80(LD(y) * log2l(LD(x) + 1.0L)); }
uam_fpv x86_x87_fpatan(uam_fpv y, uam_fpv x)  { return F80(atan2l(LD(y), LD(x))); }
uam_fpv x86_x87_ftan(uam_fpv x)               { return F80(tanl(LD(x))); }
uam_fpv x86_x87_fsin(uam_fpv x)               { return F80(sinl(LD(x))); }
uam_fpv x86_x87_fcos(uam_fpv x)               { return F80(cosl(LD(x))); }
