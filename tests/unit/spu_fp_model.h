/*
 * spu_fp_model.h - The SPU's single-precision instructions as the tests expect them: exact
 * arithmetic on wide integers, then the range rules of the SPU ISA (Version 1.2, section
 * 9.1). Nothing is shared with the arithmetic under test (src/fp/fp_xr.c, isa/spu/spu_fp.c):
 * a value is a whole number of units of 2^-448 in 1024 bits, a sum or a product is computed
 * whole, and only the end result is cut to 24 bits.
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
