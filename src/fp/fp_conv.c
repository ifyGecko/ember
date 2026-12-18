/*
 * fp_conv.c - The software floating-point core's conversions and the rest: between formats, to
 * and from integers, make-integral, scale, exponent and significand, remainder, compare,
 * min/max, class and quiet. Every rounded result goes through the one rounder
 * (fp_core.c), or for binary32 and binary64 through its short form (fp_int.h).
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

static uam_fpv convert_op(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a)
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

/* The slow path, under the arch's denormal rule (uam_fpi_den_begin). */
static UAM_FPI_NOINLINE uam_fpv convert_any(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f,
                                           uam_fpv a)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = convert_op(c, rf, f, a);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(f, a));
    return r;
}

uam_fpv uam_fp_convert(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a)
{
    if (f == UAM_FP_B64 && rf == UAM_FP_B32) {
        /* a normal binary64 whose rounded value is a normal binary32 */
        const uint64_t e = uam_fpi_efield(UAM_FP_B64, a.m);
        uint64_t r;
        if (uam_fpi_normal_field(UAM_FP_B64, e)
            && uam_fpi_round_short(c, UAM_FP_B32, a.m >> 63, (int32_t)e - 1023 + 127,
                                   uam_fpi_msig(UAM_FP_B64, a.m) << 11, &r))
            return uam_fp_b64(r);
    } else if (f == UAM_FP_B32 && rf == UAM_FP_B64) {
        /* a normal binary32 is exact and normal in binary64 */
        const uint64_t x = a.m & 0xFFFFFFFFu, e = uam_fpi_efield(UAM_FP_B32, x);
        if (uam_fpi_normal_field(UAM_FP_B32, e))
            return uam_fp_b64((x >> 31) << 63 | (e + 1023 - 127) << 52
                              | (x & 0x7FFFFFu) << 29);
    }
    return convert_any(c, rf, f, a);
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

/* Whether to round a magnitude n up, its fraction left-aligned in fr (bit 63 the half). */
static inline bool int_up(unsigned rm, bool neg, uint64_t n, uint64_t fr)
{
    const uint64_t half = UINT64_C(1) << 63;
    switch (rm) {
    case UAM_FP_RNE: return fr > half || (fr == half && (n & 1));
    case UAM_FP_RMM: return fr >= half;
    case UAM_FP_RUP: return fr && !neg;
    case UAM_FP_RDN: return fr && neg;
    default:         return false;
    }
}

/*
 * The short path of to_int (fp_int.h): a normal operand whose scaled leading exponent is
 * below 63, so the magnitude rounds to at most 2^63 (an out-of-range one saturates as
 * the general path does). The significand at bit 63: the integer part above the binary
 * point, the fraction below it left-aligned (a value below 1/2 keeps only a sticky bit).
 */
UAM_FPI_INLINE bool to_int_short(uam_fp_ctx *c, uam_fp_fmt f, uint64_t x, uint64_t smax,
                                 uint64_t umax, bool is_signed, unsigned rm, int scale,
                                 uint64_t *out)
{
    const uint64_t ef = uam_fpi_efield(f, x);
    if (!uam_fpi_normal_field(f, ef))
        return false;
    const int32_t e = (int32_t)ef - uam_fpi_bias(f) + uam_fpi_clamp(scale);
    if (e > 62)
        return false;
    const bool neg = (x >> uam_fpi_sb(f)) & 1;
    const uint64_t s = uam_fpi_msig(f, x) << (63 - uam_fpi_fb(f));
    uint64_t n, fr;
    if (e >= 0) {
        n = s >> (63 - e);
        fr = s << e << 1;
    } else {
        n = 0;
        fr = e == -1 ? s : 1;
    }
    const bool up = int_up(rm, neg, n, fr);
    n += up;
    if (is_signed ? n > smax + neg : (neg ? n != 0 : n > umax)) {
        /* out of range: saturated by sign, no INEXACT */
        c->flags |= UAM_FP_INVALID | UAM_FP_INV_CVI;
        *out = is_signed ? (neg ? ~smax : smax) : (neg ? 0 : umax);
        return true;
    }
    if (fr)
        c->flags |= UAM_FP_INEXACT | (up ? UAM_FP_ROUNDED_UP : 0);
    *out = neg ? 0 - n : n;
    return true;
}

static uint64_t to_int_op(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, unsigned bits,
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

/* The slow path, under the arch's denormal rule: an integer result (uam_fpi_den_begin). */
static UAM_FPI_NOINLINE uint64_t to_int_any(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a,
                                           unsigned bits, bool is_signed, uint8_t rm,
                                           int scale)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uint64_t r = to_int_op(c, f, a, bits, is_signed, rm, scale);
    UAM_FPI_DEN_END(c, saved, true);
    return r;
}

static UAM_FPI_NOINLINE uint64_t to_int_b32(uam_fp_ctx *c, uam_fpv a, unsigned bits,
                                           bool is_signed, uint8_t rm, int scale)
{
    if (bits - 1 < 64) {
        const uint64_t smax = (UINT64_C(1) << (bits - 1)) - 1;
        const uint64_t umax = bits == 64 ? ~UINT64_C(0) : (UINT64_C(1) << bits) - 1;
        uint64_t r;
        if (to_int_short(c, UAM_FP_B32, a.m & 0xFFFFFFFFu, smax, umax, is_signed, rm, scale,
                         &r))
            return r;
    }
    return to_int_any(c, UAM_FP_B32, a, bits, is_signed, rm, scale);
}

static UAM_FPI_NOINLINE uint64_t to_int_b64(uam_fp_ctx *c, uam_fpv a, unsigned bits,
                                           bool is_signed, uint8_t rm, int scale)
{
    if (bits - 1 < 64) {
        const uint64_t smax = (UINT64_C(1) << (bits - 1)) - 1;
        const uint64_t umax = bits == 64 ? ~UINT64_C(0) : (UINT64_C(1) << bits) - 1;
        uint64_t r;
        if (to_int_short(c, UAM_FP_B64, a.m, smax, umax, is_signed, rm, scale, &r))
            return r;
    }
    return to_int_any(c, UAM_FP_B64, a, bits, is_signed, rm, scale);
}

uint64_t uam_fp_to_int(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, unsigned bits,
                       bool is_signed, uint8_t rm, int scale)
{
    if (f == UAM_FP_B32)
        return to_int_b32(c, a, bits, is_signed, rm, scale);
    if (f == UAM_FP_B64)
        return to_int_b64(c, a, bits, is_signed, rm, scale);
    return to_int_any(c, f, a, bits, is_signed, rm, scale);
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
    uint64_t r;
    if (rf == UAM_FP_B32) {
        if (uam_fpi_round_short(c, UAM_FP_B32, neg, 63 - (int32_t)lz + uam_fpi_clamp(scale) + 127,
                                mag << lz, &r))
            return uam_fp_b64(r);
    } else if (rf == UAM_FP_B64) {
        if (uam_fpi_round_short(c, UAM_FP_B64, neg, 63 - (int32_t)lz + uam_fpi_clamp(scale) + 1023,
                                mag << lz, &r))
            return uam_fp_b64(r);
    }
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

/*
 * The short path of round_int: a normal operand. Integral already (its exponent at least
 * fb): itself. Otherwise the integer part and the left-aligned fraction as in
 * to_int_short; the rounded integer (at most 2^fb) is packed exactly.
 */
UAM_FPI_INLINE bool round_int_short(uam_fp_ctx *c, uam_fp_fmt f, uint64_t x,
                                    bool raise_inexact, uint64_t *out)
{
    const unsigned fb = uam_fpi_fb(f), sb = uam_fpi_sb(f);
    const uint64_t ef = uam_fpi_efield(f, x);
    if (!uam_fpi_normal_field(f, ef))
        return false;
    const int32_t e = (int32_t)ef - uam_fpi_bias(f);
    if (e >= (int32_t)fb) {
        *out = x;
        return true;
    }
    const bool neg = (x >> sb) & 1;
    const uint64_t s = uam_fpi_msig(f, x) << (63 - fb);
    uint64_t n, fr;
    if (e >= 0) {
        n = s >> (63 - e);
        fr = s << e << 1;
    } else {
        n = 0;
        fr = e == -1 ? s : 1;
    }
    const bool up = int_up(c->rm, neg, n, fr);
    n += up;
    if (raise_inexact && fr)
        c->flags |= UAM_FP_INEXACT | (up ? UAM_FP_ROUNDED_UP : 0);
    uint64_t r = (uint64_t)neg << sb;
    if (n) {
        const unsigned L = 63 - uam_fpi_clz64(n);      /* n's leading bit, at most fb */
        r |= (uint64_t)(L + uam_fpi_bias(f)) << fb | ((n << (fb - L)) & ((UINT64_C(1) << fb) - 1));
    }
    *out = r;
    return true;
}

/* x80 operands with a normal exponent field and the integer bit set: the short paths below
 * answer them on the raw fields (the result exact, or rounded once as the general path
 * rounds it); everything else goes the general way. */
static inline bool x80_normal(uam_fpv a)
{
    const unsigned ef = a.se & 0x7FFF;
    return ef - 1 < 0x7FFE && (a.m >> 63);
}

/* round_int of a normal x80 operand (the 64-bit significand holds every integer below
 * 2^64, so the rounded value is packed exactly). */
static inline uam_fpv round_int_x80(uam_fp_ctx *c, uam_fpv a, bool raise_inexact)
{
    const int32_t e = (int32_t)(a.se & 0x7FFF) - 16383;
    if (e >= 63)
        return a;
    const bool neg = a.se >> 15;
    uint64_t n, fr;
    if (e >= 0) {
        n = a.m >> (63 - e);
        fr = a.m << (e + 1);
    } else {
        n = 0;
        fr = e == -1 ? a.m : 1;
    }
    const bool up = int_up(c->rm, neg, n, fr);
    n += up;
    if (raise_inexact && fr)
        c->flags |= UAM_FP_INEXACT | (up ? UAM_FP_ROUNDED_UP : 0);
    if (!n)
        return uam_fp_x80((uint16_t)(neg << 15), 0);
    const unsigned lz = uam_fpi_clz64(n);
    return uam_fp_x80((uint16_t)(neg << 15 | (16383 + 63 - lz)), n << lz);
}

static uam_fpv round_int_op(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, bool raise_inexact)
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

/* The slow path, under the arch's denormal rule (uam_fpi_den_begin). */
static UAM_FPI_NOINLINE uam_fpv round_int_any(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a,
                                             bool raise_inexact)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = round_int_op(c, f, a, raise_inexact);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(f, a));
    return r;
}

uam_fpv uam_fp_round_int(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, bool raise_inexact)
{
    uint64_t r;
    if (f == UAM_FP_B32) {
        if (round_int_short(c, UAM_FP_B32, a.m & 0xFFFFFFFFu, raise_inexact, &r))
            return uam_fp_b64(r);
    } else if (f == UAM_FP_B64) {
        if (round_int_short(c, UAM_FP_B64, a.m, raise_inexact, &r))
            return uam_fp_b64(r);
    } else if (x80_normal(a)) {
        return round_int_x80(c, a, raise_inexact);
    }
    return round_int_any(c, f, a, raise_inexact);
}

static uam_fpv scaleb_op(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, int64_t n)
{
    if (f == UAM_FP_X80 && x80_normal(a) && n > -0x7FFE && n < 0x7FFE) {
        const int32_t ef = (int32_t)(a.se & 0x7FFF) + (int32_t)n;
        if (ef >= 1 && ef <= 0x7FFE)                       /* still normal: exact */
            return uam_fp_x80((uint16_t)((a.se & 0x8000) | ef), a.m);
    }
    uam_fpi_unp u;
    uam_fpv r;
    if (special1(c, f, a, &u, &r))
        return r;
    return uam_fpi_round(c, f, uam_fpi_fmts[f].P, u.neg, u.exp + uam_fpi_clamp(n), u.sig);
}

uam_fpv uam_fp_scaleb(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, int64_t n)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = scaleb_op(c, f, a, n);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(f, a));
    return r;
}

static uam_fpv logb_op(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a)
{
    if (f == UAM_FP_X80 && x80_normal(a)) {                /* the exponent, exactly */
        const int32_t e = (int32_t)(a.se & 0x7FFF) - 16383;
        if (!e)
            return uam_fp_x80(0, 0);
        const uint64_t mag = (uint64_t)(e < 0 ? -e : e);
        const unsigned lz = uam_fpi_clz64(mag);
        return uam_fp_x80((uint16_t)((e < 0) << 15 | (16383 + 63 - lz)), mag << lz);
    }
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

uam_fpv uam_fp_logb(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = logb_op(c, f, a);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(f, a));
    return r;
}

static uam_fpv significand_op(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a)
{
    if (f == UAM_FP_X80 && x80_normal(a))                  /* [1, 2), exactly */
        return uam_fp_x80((uint16_t)((a.se & 0x8000) | 16383), a.m);
    uam_fpi_unp u;
    uam_fpv r;
    if (special1(c, f, a, &u, &r))
        return r;
    return uam_fpi_pack_exact(c, f, u.neg, 0, u.sig);
}

uam_fpv uam_fp_significand(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = significand_op(c, f, a);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(f, a));
    return r;
}

/* ---- remainder ----------------------------------------------------------------- */

static uam_fpv rem_op(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, unsigned how,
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

uam_fpv uam_fp_rem(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, unsigned how,
                   unsigned max_step, unsigned *quot, bool *partial)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = rem_op(c, f, a, b, how, max_step, quot, partial);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(f, a) || uam_fpi_isnan(f, b));
    return r;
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

/*
 * compare for binary32 and binary64 on the packed bits. The common case (each operand a
 * zero, a normal number or an infinity) is ordered as the sign-magnitude bits are, +0
 * equal to -0, without a branch on the values (the operands of a compare are often
 * anything) and with nothing raised. A subnormal or NaN operand goes to compare_odd.
 */
UAM_FPI_INLINE int compare_key(uam_fp_fmt f, uint64_t x, uint64_t ax, uint64_t y,
                               uint64_t ay)
{
    const unsigned sb = uam_fpi_sb(f);
    /* the order key: the magnitude, negated for a negative sign */
    const uint64_t mx = 0 - ((x >> sb) & 1), my = 0 - ((y >> sb) & 1);
    const int64_t kx = (int64_t)((ax ^ mx) - mx), ky = (int64_t)((ay ^ my) - my);
    return UAM_FP_EQ + (kx > ky) - (kx < ky);
}

/* A subnormal operand raises DENORMAL (and is a zero under daz), by the arch's denormal
 * rule (a NaN operand is the only other thing a compare of these formats raises for); a
 * NaN operand gives UN with what the general path raises (INV_SNAN by the arch's
 * convention, INV_CMP when signalling). */
UAM_FPI_INLINE int compare_odd(uam_fp_ctx *c, uam_fp_fmt f, uint64_t x, uint64_t y,
                               bool signalling)
{
    const unsigned fb = uam_fpi_fb(f), sb = uam_fpi_sb(f);
    const uint64_t absm = (UINT64_C(1) << sb) - 1, minn = UINT64_C(1) << fb, qb = minn >> 1;
    const uint64_t inf = uam_fpi_emask(f) << fb;
    uint64_t ax = x & absm, ay = y & absm;
    if (ax - 1 < minn - 1 || ay - 1 < minn - 1) {
        if (c->arch->den == UAM_FP_DEN_ANY || (!c->daz && ax <= inf && ay <= inf))
            c->flags |= UAM_FP_DENORMAL;
        if (c->daz) {
            ax = ax < minn ? 0 : ax;
            ay = ay < minn ? 0 : ay;
        }
    }
    if (ax > inf || ay > inf) {
        uint32_t fl = signalling ? UAM_FP_INVALID | UAM_FP_INV_CMP : 0;
        const unsigned snan = c->arch->snan;
        /* a NaN signals when its top fraction bit is clear (IEEE) or set (legacy) */
        const uint64_t sig_q = snan == UAM_FP_SNAN_IEEE ? 0 : qb;
        if (snan != UAM_FP_SNAN_NONE
            && ((ax > inf && (ax & qb) == sig_q) || (ay > inf && (ay & qb) == sig_q)))
            fl |= UAM_FP_INVALID | UAM_FP_INV_SNAN;
        c->flags |= fl;
        return UAM_FP_UN;
    }
    return compare_key(f, x, ax, y, ay);
}

static int compare_op(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, bool signalling)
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

/* The slow path, under the arch's denormal rule (uam_fpi_den_begin). */
static UAM_FPI_NOINLINE int compare_any(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b,
                                       bool signalling)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const int r = compare_op(c, f, a, b, signalling);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(f, a) || uam_fpi_isnan(f, b));
    return r;
}

static UAM_FPI_NOINLINE int compare_odd32(uam_fp_ctx *c, uint64_t x, uint64_t y,
                                         bool signalling)
{
    return compare_odd(c, UAM_FP_B32, x, y, signalling);
}

static UAM_FPI_NOINLINE int compare_odd64(uam_fp_ctx *c, uint64_t x, uint64_t y,
                                         bool signalling)
{
    return compare_odd(c, UAM_FP_B64, x, y, signalling);
}

/* The common case inline, the others apart. */
#define UAM_FPI_COMPARE(f, odd)                                                         \
    do {                                                                                \
        const uint64_t absm_ = (UINT64_C(1) << uam_fpi_sb(f)) - 1;                      \
        const uint64_t minn_ = UINT64_C(1) << uam_fpi_fb(f);                            \
        const uint64_t inf_ = uam_fpi_emask(f) << uam_fpi_fb(f);                        \
        const uint64_t ax_ = x & absm_, ay_ = y & absm_;                                \
        if ((ax_ - 1 < minn_ - 1) | (ay_ - 1 < minn_ - 1) | (ax_ > inf_) | (ay_ > inf_)) \
            return odd(c, x, y, signalling);                                            \
        return compare_key(f, x, ax_, y, ay_);                                          \
    } while (0)

int uam_fp_compare(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, bool signalling)
{
    if (f == UAM_FP_B32) {
        const uint64_t x = a.m & 0xFFFFFFFFu, y = b.m & 0xFFFFFFFFu;
        UAM_FPI_COMPARE(UAM_FP_B32, compare_odd32);
    }
    if (f == UAM_FP_B64) {
        const uint64_t x = a.m, y = b.m;
        UAM_FPI_COMPARE(UAM_FP_B64, compare_odd64);
    }
    return compare_any(c, f, a, b, signalling);
}

static uam_fpv minmax_op(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, unsigned how)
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

uam_fpv uam_fp_minmax(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, unsigned how)
{
    const uint32_t saved = uam_fpi_den_begin(c);
    const uam_fpv r = minmax_op(c, f, a, b, how);
    UAM_FPI_DEN_END(c, saved, uam_fpi_isnan(f, a) || uam_fpi_isnan(f, b));
    return r;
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
