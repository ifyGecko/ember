/*
 * spu_fp_model.h - The SPU's floating-point instructions as the tests expect them: exact
 * arithmetic on wide integers, then the range rules of the SPU ISA (Version 1.2, sections
 * 9.1 and 9.2). Nothing is shared with the arithmetic under test (src/fp, isa/spu/spu_fp.c):
 * a single-precision value is a whole number of units of 2^-448 in 1024 bits, a double's of
 * 2^-2208 in 4608; a sum or a product is computed whole, and only the end result is cut to 24
 * bits or rounded.
 *
 * The estimates' tables are ember's own and not repeated here: `model_table` is filled from
 * the instructions themselves (test_spu_fp.c judges them).
 */
#ifndef TEST_SPU_FP_MODEL_H
#define TEST_SPU_FP_MODEL_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "spu_opc.h"

#define FX_WORDS 32
#define FX_UNIT  448                       /* a unit is 2^-FX_UNIT */

typedef struct fx { bool neg; uint32_t w[FX_WORDS]; } fx;   /* w[0] the least significant */

static inline fx fx_int(bool neg, uint64_t m, int e)        /* m * 2^e */
{
    fx r = { .neg = neg };
    for (unsigned k = 0; k < 64; k++)
        if (m >> k & 1) {
            const int at = (int)k + e + FX_UNIT;
            r.w[at / 32] |= UINT32_C(1) << (at % 32);
        }
    return r;
}

static inline int fx_cmp(const fx *a, const fx *b)          /* magnitudes */
{
    for (int k = FX_WORDS - 1; k >= 0; k--)
        if (a->w[k] != b->w[k])
            return a->w[k] < b->w[k] ? -1 : 1;
    return 0;
}

static inline fx fx_add(fx a, fx b)
{
    if (a.neg != b.neg && fx_cmp(&a, &b) < 0) {
        const fx t = a;
        a = b;
        b = t;
    }
    int64_t carry = 0;
    for (unsigned k = 0; k < FX_WORDS; k++) {
        carry += (int64_t)a.w[k] + (a.neg == b.neg ? (int64_t)b.w[k] : -(int64_t)b.w[k]);
        a.w[k] = (uint32_t)carry;
        carry >>= 32;
    }
    return a;
}

static inline bool fx_bit(const fx *a, int at) { return at >= 0 && a->w[at / 32] >> (at % 32) & 1; }

/* The bits of the FPSCR for a slice (ISA 9.3). */
enum { M_DIFF = 1, M_UNF = 2, M_OVF = 4 };

static inline fx fx_smax(void) { return fx_int(false, 0xFFFFFF, 105); }
static inline fx fx_smin(void) { return fx_int(false, 1, -126); }

/* ISA 9.1: above Smax before rounding, Smax with the sign; below Smin, +0; else cut. */
static inline uint32_t fx_result(fx v, uint32_t *flags)
{
    const fx zero = { 0 }, smax = fx_smax(), smin = fx_smin();
    if (!fx_cmp(&v, &zero))
        return 0;
    if (fx_cmp(&v, &smax) > 0) {
        *flags |= M_OVF | M_DIFF;
        return (v.neg ? 0x80000000u : 0) | 0x7FFFFFFFu;
    }
    if (fx_cmp(&v, &smin) < 0) {
        *flags |= M_UNF | M_DIFF;
        return 0;
    }
    int top = FX_WORDS * 32 - 1;
    while (!fx_bit(&v, top))
        top--;
    uint32_t r = v.neg, exp = (uint32_t)(top - FX_UNIT + 127);
    r = r << 8 | exp;
    for (int k = 1; k <= 23; k++)
        r = r << 1 | fx_bit(&v, top - k);
    if (exp == 255)
        *flags |= M_DIFF;
    return r;
}

static inline uint32_t m_exp(uint32_t v) { return v >> 23 & 255; }
static inline uint64_t m_sig(uint32_t v) { return m_exp(v) ? 0x800000 + (v & 0x7FFFFF) : 0; }

static inline fx m_value(uint32_t v) { return fx_int(v >> 31, m_sig(v), (int)m_exp(v) - 127 - 23); }

static inline void m_input(uint32_t v, uint32_t *flags)
{
    if (m_exp(v) == 255 || (m_exp(v) == 0 && (v & 0x7FFFFF) != 0))
        *flags |= M_DIFF;
}

static inline fx m_product(uint32_t a, uint32_t b)
{
    return fx_int((a ^ b) >> 31, m_sig(a) * m_sig(b), (int)m_exp(a) + (int)m_exp(b) - 300);
}

static inline fx fx_negated(fx a) { a.neg = !a.neg; return a; }

/* The exact v * 2^scale to an integer, cut and saturated. */
static inline uint32_t m_to_int(uint32_t v, bool is_signed, int scale)
{
    const int e = (int)m_exp(v) - 150 + scale;
    fx x = fx_int(v >> 31, m_sig(v), e);
    const fx most = is_signed ? fx_int(false, x.neg ? 0x80000000u : 0x7FFFFFFFu, 0)
                              : fx_int(false, x.neg ? 0 : 0xFFFFFFFFu, 0);
    if (fx_cmp(&x, &most) > 0)
        x = most, x.neg = v >> 31;
    const uint32_t m = x.w[FX_UNIT / 32];
    return v >> 31 ? 0 - m : m;
}

/* The fraction fields of the estimates: a reciprocal's by five bits of the operand's, a
 * root's by the last bit of its exponent before them. */
typedef struct model_table { uint32_t reciprocal[32], root[2][32]; } model_table;

static inline uint32_t m_estimate(const model_table *t, spu_op op, uint32_t a)
{
    const int e = (int)m_exp(a) - 127;
    const uint32_t k = a >> 18 & 31;
    if (op == SPU_OP_frest) {
        if (m_exp(a) == 0)
            return 0x7FFFFFFF;
        /* the reciprocal of 1.f is in (1/2, 1]: the base's exponent is one less */
        return e >= 126 ? 0 : (a & 0x80000000u) | (uint32_t)(-e - 1 + 127) << 23 | t->reciprocal[k];
    }
    if (m_exp(a) == 0)
        return 0x7F800000u | t->root[0][k];
    /* of 2^e * 1.f: of an even e, half the power and 1/sqrt(1.f) in (1/sqrt(2), 1]; of an odd
     * one, of 2^(e + 1) * 1.f / 2, in (1, sqrt(2)] */
    return (e & 1 ? (uint32_t)(-(e + 1) / 2 + 127) : (uint32_t)(-e / 2 - 1 + 127)) << 23 | t->root[!(e & 1)][k];
}

/* One slice. False if `op` is none of them. */
static inline bool m_slice(const model_table *t, spu_insn i, uint32_t a, uint32_t b, uint32_t c, uint32_t *r,
                           uint32_t *flags, bool *divide_by_zero)
{
    fx x, y;
    switch (i.op) {
    case SPU_OP_fa: case SPU_OP_fs:
        m_input(a, flags);
        m_input(b, flags);
        y = m_value(b);
        *r = fx_result(fx_add(m_value(a), i.op == SPU_OP_fs ? fx_negated(y) : y), flags);
        return true;
    case SPU_OP_fm:
        m_input(a, flags);
        m_input(b, flags);
        *r = fx_result(m_product(a, b), flags);
        return true;
    case SPU_OP_fma: case SPU_OP_fnms: case SPU_OP_fms:
        m_input(a, flags);
        m_input(b, flags);
        m_input(c, flags);
        x = m_product(a, b);
        y = m_value(c);
        *r = fx_result(i.op == SPU_OP_fma ? fx_add(x, y) : i.op == SPU_OP_fms ? fx_add(x, fx_negated(y))
                                                                              : fx_add(y, fx_negated(x)), flags);
        return true;
    case SPU_OP_fi: {
        const int e = (int)m_exp(b) - 127;
        m_input(a, flags);
        m_input(b, flags);
        x = fx_add(fx_int(false, 0x2000 + (b >> 10 & 0x1FFF), e - 13),
                   fx_int(true, (uint64_t)(b & 0x3FF) * (a & 0x7FFFF), e - 32));
        x.neg = b >> 31;
        *r = fx_result(x, flags);
        return true;
    }
    case SPU_OP_csflt: case SPU_OP_cuflt: {
        const bool neg = i.op == SPU_OP_csflt && a >> 31;
        x = fx_int(false, a, -(155 - i.imm));
        if (neg)   /* the word's value less 2^32 */
            x = fx_add(x, fx_int(true, (uint64_t)1 << 32, -(155 - i.imm)));
        *r = fx_result(x, flags);
        return true;
    }
    case SPU_OP_cflts: *r = m_to_int(a, true, 173 - i.imm); return true;
    case SPU_OP_cfltu: *r = m_to_int(a, false, 173 - i.imm); return true;
    case SPU_OP_fceq: case SPU_OP_fcgt: case SPU_OP_fcmeq: case SPU_OP_fcmgt: {
        x = m_value(a);
        y = m_value(b);
        if (i.op == SPU_OP_fcmeq || i.op == SPU_OP_fcmgt)
            x.neg = y.neg = false;
        const fx zero = { 0 };
        const fx d = fx_add(x, fx_negated(y));   /* a - b */
        const bool equal = !fx_cmp(&d, &zero);
        *r = (i.op == SPU_OP_fceq || i.op == SPU_OP_fcmeq ? equal : !equal && !d.neg) ? 0xFFFFFFFF : 0;
        return true;
    }
    case SPU_OP_frest: case SPU_OP_frsqest:
        *divide_by_zero = m_exp(a) == 0;
        *r = m_estimate(t, i.op, a);
        return true;
    default:
        return false;
    }
}

/* ---- double precision: IEEE 754 with ISA 9.2's rules ---- */

#define DX_WORDS 144
#define DX_UNIT  2208

typedef struct dx { bool neg; uint32_t w[DX_WORDS]; } dx;    /* w[0] the least significant */

enum { M_DENORM = 1, M_NAN = 2, M_INV = 4, M_INX = 8, M_UNF_D = 16, M_OVF_D = 32 };
enum { M_NEAREST, M_ZERO, M_UP, M_DOWN };                    /* RN0 and RN1 */

/* A format's operand taken apart: a number m * 2^e, an infinity or a NaN. */
typedef struct operand { bool neg, inf, nan, snan; uint64_t m; int e; } operand;

static inline operand m_operand(uint64_t v, bool is_double, uint32_t *flags)
{
    const int bits = is_double ? 52 : 23, top = is_double ? 2047 : 255, bias = is_double ? 1023 : 127;
    const uint64_t frac = v & ((UINT64_C(1) << bits) - 1);
    const int exp = (int)(v >> bits) & top;
    operand o = { .neg = v >> (is_double ? 63 : 31) & 1, .e = exp - bias - bits };
    if (exp == top) {
        o.inf = frac == 0;
        o.nan = frac != 0;
        o.snan = frac != 0 && frac >> (bits - 1) == 0;
    } else if (exp != 0) {
        o.m = frac | UINT64_C(1) << bits;
    } else if (frac != 0) {
        *flags |= M_DENORM;                                  /* and read as a zero */
    }
    if (o.nan)
        *flags |= M_NAN;
    if (o.snan)
        *flags |= M_INV;
    return o;
}

static inline void dx_add_bits(dx *a, uint64_t m, int e)     /* a's magnitude + m * 2^e */
{
    const int at = e + DX_UNIT;
    uint64_t carry = 0;
    for (int k = at / 32; k < DX_WORDS; k++) {
        const int from = (k - at / 32) * 32 - at % 32;       /* m's bit that is this word's lowest */
        const uint32_t part = from >= 64 ? 0 : (uint32_t)(from < 0 ? m << -from : m >> from);
        carry += (uint64_t)a->w[k] + part;
        a->w[k] = (uint32_t)carry;
        carry >>= 32;
        if (from >= 64 && !carry)
            break;
    }
}

static inline dx dx_product(uint64_t a, uint64_t b, int e)   /* a * b * 2^e, by halves */
{
    dx r = { 0 };
    const uint32_t al = (uint32_t)a, ah = (uint32_t)(a >> 32), bl = (uint32_t)b, bh = (uint32_t)(b >> 32);
    dx_add_bits(&r, (uint64_t)al * bl, e);
    dx_add_bits(&r, (uint64_t)ah * bl, e + 32);
    dx_add_bits(&r, (uint64_t)al * bh, e + 32);
    dx_add_bits(&r, (uint64_t)ah * bh, e + 64);
    return r;
}

static inline int dx_top(const dx *a)                        /* the first one bit's place, or -1 */
{
    for (int k = DX_WORDS - 1; k >= 0; k--)
        if (a->w[k])
            for (int b = 31;; b--)
                if (a->w[k] >> b & 1)
                    return 32 * k + b;
    return -1;
}

static inline dx dx_sum(dx a, dx b)                          /* a zero sum is +0 */
{
    int c = 0;
    for (int k = DX_WORDS - 1; k >= 0 && !c; k--)
        c = a.w[k] < b.w[k] ? -1 : a.w[k] > b.w[k];
    if (a.neg != b.neg && c < 0) {
        const dx t = a;
        a = b;
        b = t;
    }
    int64_t carry = 0;
    for (int k = 0; k < DX_WORDS; k++) {
        carry += (int64_t)a.w[k] + (a.neg == b.neg ? (int64_t)b.w[k] : -(int64_t)b.w[k]);
        a.w[k] = (uint32_t)carry;
        carry >>= 32;
    }
    if (a.neg != b.neg && c == 0)
        a.neg = false;
    return a;
}

static inline bool dx_bit(const dx *a, int at) { return a->w[at / 32] >> (at % 32) & 1; }

/* v rounded to a format, by its definition: a unit of the last place, the bits from there up,
 * and one more or not. */
static inline uint64_t dx_round(const dx *v, bool to_double, unsigned mode, uint32_t *flags)
{
    const int bits = to_double ? 52 : 23, bias = to_double ? 1023 : 127;
    const uint64_t sign = v->neg ? to_double ? UINT64_C(1) << 63 : UINT64_C(1) << 31 : 0;
    const uint64_t inf = (uint64_t)(2 * bias + 1) << bits;
    const int top = dx_top(v), least = 1 - bias + DX_UNIT;   /* the least normal number's place */
    if (top < 0)
        return sign;
    const int unit = (top < least ? least : top) - bits;
    uint64_t m = 0;
    for (int k = bits; k >= 0; k--)
        m = m << 1 | dx_bit(v, unit + k);
    const bool half = dx_bit(v, unit - 1);
    bool rest = false;
    for (int k = (unit - 1) / 32; k >= 0; k--) {
        const uint32_t below = k == (unit - 1) / 32 ? (UINT32_C(1) << ((unit - 1) % 32)) - 1 : UINT32_MAX;
        rest |= (v->w[k] & below) != 0;
    }
    if (half || rest)
        *flags |= top < least ? M_INX | M_UNF_D : M_INX;
    if (mode == M_NEAREST ? half && (rest || (m & 1)) : mode == M_UP ? (half || rest) && !v->neg
        : mode == M_DOWN && (half || rest) && v->neg)
        m++;
    /* the exponent field and the fraction as one number: a carry out of m counts in the field */
    const uint64_t r = m + ((uint64_t)(top < least ? 0 : top - least) << bits);
    if (r >= inf) {
        *flags |= M_OVF_D | M_INX;
        const bool away = mode == M_NEAREST || (mode == M_UP && !v->neg) || (mode == M_DOWN && v->neg);
        return sign | (away ? inf : inf - 1);
    }
    return sign | r;
}

/* One slice of an instruction on doubles; t is RT's before. False if `op` is none. */
static inline bool m_slice64(spu_insn i, unsigned mode, uint64_t a, uint64_t b, uint64_t t, uint64_t *r,
                             uint32_t *flags)
{
    const uint64_t default_nan = UINT64_C(0x7FF8000000000000), inf = UINT64_C(0x7FF0000000000000);
    const uint64_t am = a << 1 >> 1, bm = b << 1 >> 1;
    bool negated = false, product = true;
    operand x, y, z;
    switch (i.op) {
    case SPU_OP_dftsv: {
        const bool neg = a >> 63;
        const unsigned kind = am > inf ? 0x40 : am == inf ? neg ? 0x10 : 0x20 : am == 0 ? neg ? 4 : 8
                            : am < UINT64_C(1) << 52 ? neg ? 1 : 2 : 0;
        *r = (unsigned)i.imm & kind ? UINT64_MAX : 0;
        return true;
    }
    case SPU_OP_dfceq: case SPU_OP_dfcmeq: case SPU_OP_dfcgt: case SPU_OP_dfcmgt: {
        if (am > inf || bm > inf) {
            *flags |= M_INV;
            *r = 0;
            return true;
        }
        const bool magnitudes = i.op == SPU_OP_dfcmeq || i.op == SPU_OP_dfcmgt;
        const bool an = a >> 63 && am && !magnitudes, bn = b >> 63 && bm && !magnitudes;
        const bool greater = an != bn ? bn : an ? am < bm : am > bm;
        const bool equal = an == bn && am == bm;
        *r = (i.op == SPU_OP_dfceq || i.op == SPU_OP_dfcmeq ? equal : greater) ? UINT64_MAX : 0;
        return true;
    }
    case SPU_OP_frds: case SPU_OP_fesd: {
        const bool to_double = i.op == SPU_OP_fesd;
        x = m_operand(to_double ? a >> 32 : a, !to_double, flags);
        const uint64_t top = to_double ? inf : UINT64_C(0x7F800000);
        if (x.nan) {
            *r = to_double ? default_nan : UINT64_C(0x7FC00000);
        } else if (x.inf) {
            *r = top | (uint64_t)x.neg << (to_double ? 63 : 31);
        } else {
            dx v = { .neg = x.neg };
            if (x.m)
                dx_add_bits(&v, x.m, x.e);
            *r = dx_round(&v, to_double, mode, flags);
        }
        if (!to_double)
            *r <<= 32;
        return true;
    }
    case SPU_OP_dfa: case SPU_OP_dfs:        /* RA * 1 and RB */
        product = false;
        y = m_operand(UINT64_C(0x3FF0000000000000), true, flags);
        z = m_operand(b, true, flags);
        z.neg ^= i.op == SPU_OP_dfs;
        break;
    case SPU_OP_dfm:                         /* the product and nothing */
        y = m_operand(b, true, flags);
        z = (operand){ .neg = false };
        break;
    case SPU_OP_dfma: case SPU_OP_dfms: case SPU_OP_dfnma: case SPU_OP_dfnms:
        y = m_operand(b, true, flags);
        z = m_operand(t, true, flags);
        z.neg ^= i.op == SPU_OP_dfms || i.op == SPU_OP_dfnms;
        negated = i.op == SPU_OP_dfnma || i.op == SPU_OP_dfnms;
        break;
    default:
        return false;
    }
    x = m_operand(a, true, flags);
    const bool pn = x.neg != y.neg, pinf = x.inf || y.inf;
    const bool zero_times_inf = product && ((x.inf && !y.nan && !y.inf && !y.m) || (y.inf && !x.nan && !x.inf && !x.m));
    const bool any_nan = x.nan || y.nan || z.nan;
    if (zero_times_inf || (!any_nan && pinf && z.inf && pn != z.neg))
        *flags |= M_INV;
    if (any_nan || (*flags & M_INV)) {
        *r = default_nan;
        return true;
    }
    if (pinf || z.inf) {
        *r = inf | (uint64_t)((pinf ? pn : z.neg) != negated) << 63;
        return true;
    }
    dx v = dx_product(x.m, y.m, x.m && y.m ? x.e + y.e : 0);
    v.neg = pn;
    if (i.op != SPU_OP_dfm) {
        const bool none = dx_top(&v) < 0 && !z.m;            /* zeros: of one sign, or by the mode */
        dx d = { .neg = z.neg };
        if (z.m)
            dx_add_bits(&d, z.m, z.e);
        if (none) {
            v.neg = pn == z.neg ? pn : mode == M_DOWN;
        } else {
            v = dx_sum(v, d);
            if (dx_top(&v) < 0)
                v.neg = mode == M_DOWN;
        }
    }
    *r = dx_round(&v, true, mode, flags) ^ (uint64_t)negated << 63;
    return true;
}

/* The whole instruction: RT's words, and the FPSCR's, of which every bit that is set stays
 * set. fscrrd and fscrwr too; the FPSCR has no other bits than those the ISA names. */
static const uint32_t m_fpscr_bits[4] = { 0x00000F07, 0x00003F07, 0x00003F07, 0x00000F07 };

static inline bool m_float(const model_table *t, spu_insn i, const uint32_t a[4], const uint32_t b[4],
                           const uint32_t c[4], uint32_t rt[4], uint32_t fpscr[4])
{
    uint32_t r[4];
    if (i.op == SPU_OP_fscrrd || i.op == SPU_OP_fscrwr) {
        for (unsigned k = 0; k < 4; k++)
            if (i.op == SPU_OP_fscrwr)
                fpscr[k] = a[k] & m_fpscr_bits[k];
            else
                rt[k] = fpscr[k] & m_fpscr_bits[k];
        return true;
    }
    uint32_t raised[2] = { 0, 0 };
    for (unsigned k = 0; k < 2; k++) {
#define TWO(v) ((uint64_t)(v)[2 * k] << 32 | (v)[2 * k + 1])
        uint64_t d;
        /* RN0 in bits 20 and 21, RN1 in 22 and 23 */
        if (!m_slice64(i, fpscr[0] >> (31 - (k ? 23 : 21)) & 3, TWO(a), TWO(b), TWO(rt), &d, &raised[k]))
            break;
#undef TWO
        r[2 * k] = (uint32_t)(d >> 32);
        r[2 * k + 1] = (uint32_t)d;
        if (k == 1) {
            fpscr[1] |= raised[0] << (63 - 55);              /* bits 50 to 55, and 82 to 87 */
            fpscr[2] |= raised[1] << (95 - 87);
            memcpy(rt, r, sizeof(r));
            return true;
        }
    }
    for (unsigned k = 0; k < 4; k++) {
        uint32_t flags = 0;
        bool dbz = false;
        if (!m_slice(t, i, a[k], b[k], c[k], &r[k], &flags, &dbz))
            return false;
        fpscr[k] |= flags;
        if (dbz)
            fpscr[3] |= UINT32_C(1) << (127 - (116 + k));
    }
    memcpy(rt, r, sizeof(r));
    return true;
}

#endif /* TEST_SPU_FP_MODEL_H */
