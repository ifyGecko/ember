/*
 * spu_fp.c - The SPU's floating-point instructions, run by two helpers, and the exception
 * flags they leave in the FPSCR.
 *
 * References are to the SPU ISA, Version 1.2, section 9. The arithmetic is the core's
 * (uam/fp.h), in integers: of single precision its extended-range binary32 (uam_fpxr_*), of
 * the other its IEEE 754 binary64, with the rounding mode of each slice; here are the
 * estimates, the rules that the SPU adds to IEEE 754, and what goes where.
 *
 * What the ISA leaves open, as it is here. Of single precision:
 *   - The estimates frest and frsqest. The ISA fixes the form of their result, a base of 13
 *     fraction bits and a step of 10, what fi makes of it, and how far off the number is after
 *     fi and one step of Newton-Raphson, in the sequences on their pages: not the base and the
 *     step. The tables below are ember's own; no processor's estimates are claimed to be
 *     these. They meet every bound and every value that the pages state (test_spu_fp.c takes
 *     every fraction through the sequences).
 *   - The estimate of a zero (an operand with a zero exponent). frest gives 0x7FFFFFFF,
 *     from which the sequence arrives at the 0x7FFFFFFF of the page, for a negative zero too,
 *     since the page has one result for both. frsqest gives the entry of the table for its
 *     fraction, with exponent 255: the page's sequence tells fractions up to 0x0FF53C, which
 *     end at 0x7FFFFFFF, from those above.
 *   - The estimate of a magnitude from 2^126 up, whose reciprocal is below the format: +0.
 *   - fi of an RB with a zero exponent: the page's equation as it stands, whose value is then
 *     too small for the format, an underflow.
 *   - The scales outside 0 to 127 that a conversion's immediate can hold: the same 155 or 173
 *     less the immediate, negative or not.
 * Of binary64 (ISA 9.2 lets an implementation choose, and has flags that tell of the choice):
 *   - A denormal operand of the arithmetic and of a conversion is read as a zero with its
 *     sign, with DENORM set, for the other flags too. A denormal result is delivered.
 *   - A NaN result is the default quiet NaN, never an operand's, with NaN set wherever an
 *     operand is one, the default NaN itself too.
 *   - A product of an infinity and a zero is invalid, whatever is added to it.
 *   - The compares take a denormal operand for the number it is, and set nothing but INV, for
 *     any NaN: their pages speak of no other flag. dftsv sets none.
 */
#include "spu.h"
#include "uam/fp.h"

/*
 * The estimates' fractions, as the result has them: 13 bits of base, 10 of step. An entry is
 * for 1/32 of the range of the operand's fraction f, whose first five bits select it, and
 * stands for the line base - step * Y, with Y in [0, 1) the operand's bits 13 to 31 (fi),
 * that is, the place in a sixteenth of the range: two entries share a sixteenth, each with a
 * line for its own half.
 *
 * Of all pairs of base and step, each entry has the one whose largest distance from the
 * function in its range is smallest: at most 2.02 * 2^-13, for the first reciprocals, whose
 * base ends at 2 - 2^-13. One entry is another: root_even[3]. The frsqest page's sequence
 * ends at 0x7FFFFFFF for a zero with a fraction up to 0x0FF53C and below it from the next on,
 * which says where that line crosses 4/3, and only base 11238 and step 317 do.
 */
static const uint32_t reciprocal[32] = {   /* 2 / (1 + f) */
    0x7FFBE1, 0x7F83A5, 0x70EF72, 0x708F41, 0x638B12, 0x6336E9, 0x5792C4, 0x574EA1,
    0x4CCA7E, 0x4C8E61, 0x430A44, 0x42D62A, 0x3A2E12, 0x39FDFA, 0x3215E5, 0x31EDD1,
    0x2AA9BD, 0x2A85AC, 0x23D59A, 0x23B58B, 0x1D897C, 0x1D696D, 0x17B562, 0x179954,
    0x124949, 0x12353E, 0x0D3D32, 0x0D2928, 0x08891F, 0x087515, 0x04210C, 0x041104,
};
static const uint32_t root_even[32] = {    /* sqrt(2) / sqrt(1 + f): of an even exponent field */
    0x350562, 0x34E552, 0x2F9D44, 0x2F993D, 0x2AA928, 0x2A951E, 0x261D12, 0x260908,
    0x21E8FF, 0x21D8F6, 0x1E00EC, 0x1DF0E4, 0x1A60DD, 0x1A4CD4, 0x16FCD0, 0x16F0C9,
    0x13CCC2, 0x13C0BC, 0x10D0B6, 0x10C8B2, 0x0E00AC, 0x0DF8A8, 0x0B58A2, 0x0B4C9D,
    0x08D89C, 0x08D097, 0x067492, 0x066C8E, 0x04348C, 0x042C88, 0x020C85, 0x020481,
};
static const uint32_t root_odd[32] = {     /* 2 / sqrt(1 + f): of an odd one */
    0x7FFDF3, 0x7FD5DF, 0x7859C8, 0x7831B5, 0x715DA6, 0x713592, 0x6AED85, 0x6ACD75,
    0x64F968, 0x64DD5A, 0x5F754F, 0x5F5D43, 0x5A5138, 0x5A3D2E, 0x558524, 0x55751C,
    0x510511, 0x50F50A, 0x4CCD02, 0x4CB8F9, 0x48D4F5, 0x48C4ED, 0x4510E5, 0x4504E0,
    0x4184DA, 0x4178D4, 0x3E28D0, 0x3E1CCA, 0x3AF4C5, 0x3AE8BF, 0x37ECBD, 0x37E4B8,
};

#define EXPONENT(v) ((v) >> 23 & 0xFF)
#define INDEX(v)    ((v) >> 18 & 31)
#define SMAX        0x7FFFFFFFu

/* 1 / ((1 + f) * 2^(E - 127)) = 2 / (1 + f) * 2^((253 - E) - 127) */
static uint32_t reciprocal_estimate(uint32_t x)
{
    const uint32_t e = EXPONENT(x);
    if (e == 0)
        return SMAX;
    return e >= 253 ? 0 : (x & 0x80000000u) | (253 - e) << 23 | reciprocal[INDEX(x)];
}

/* Of the magnitude. For an even E, 1 / sqrt((1 + f) * 2^(E - 127)) is
 * sqrt(2) / sqrt(1 + f) * 2^((190 - E / 2) - 127); for an odd one 2 / sqrt(1 + f) times
 * 2^((189 - (E - 1) / 2) - 127). */
static uint32_t root_estimate(uint32_t x)
{
    const uint32_t e = EXPONENT(x);
    if (e & 1)
        return (189 - e / 2) << 23 | root_odd[INDEX(x)];
    return (e ? 190 - e / 2 : 255) << 23 | root_even[INDEX(x)];
}

/* (-1)^S * (1.base - 0.000step * Y) * 2^(exponent - 127): exact, then truncated. A unit of
 * the difference is 2^-32: 13 bits, and the 19 of Y. */
static uint32_t interpolate(uint32_t a, uint32_t b, uint32_t *flags)
{
    const uint64_t base = 0x2000 | (b >> 10 & 0x1FFF), step = b & 0x3FF, y = a & 0x7FFFF;
    if (EXPONENT(a) == 255 || (EXPONENT(a) == 0 && a & 0x7FFFFF) || EXPONENT(b) == 255)
        *flags |= UAM_FPXR_DIFF;
    return uam_fpxr_make(b >> 31, (base << 19) - step * y, (int32_t)EXPONENT(b) - 127 - 32, flags);
}

/* One element. */
static uint32_t slice(spu_insn i, uint32_t a, uint32_t b, uint32_t c, uint32_t *flags)
{
    switch (i.op) {
    case SPU_OP_fa:    return uam_fpxr_add(a, b, flags);
    case SPU_OP_fs:    return uam_fpxr_sub(a, b, flags);
    case SPU_OP_fm:    return uam_fpxr_mul(a, b, flags);
    case SPU_OP_fma:   return uam_fpxr_fma(a, b, c, 0, flags);
    case SPU_OP_fnms:  return uam_fpxr_fma(a, b, c, UAM_FP_NEG_PRODUCT, flags);
    case SPU_OP_fms:   return uam_fpxr_fma(a, b, c, UAM_FP_NEG_ADDEND, flags);
    case SPU_OP_fi:    return interpolate(a, b, flags);
    case SPU_OP_csflt: return uam_fpxr_from_int(a, true, i.imm - 155, flags);
    case SPU_OP_cuflt: return uam_fpxr_from_int(a, false, i.imm - 155, flags);
    case SPU_OP_cflts: return uam_fpxr_to_int(a, true, 173 - i.imm);
    case SPU_OP_cfltu: return uam_fpxr_to_int(a, false, 173 - i.imm);
    case SPU_OP_fceq:  return uam_fpxr_compare(a, b, false) == UAM_FP_EQ ? UINT32_MAX : 0;
    case SPU_OP_fcmeq: return uam_fpxr_compare(a, b, true) == UAM_FP_EQ ? UINT32_MAX : 0;
    case SPU_OP_fcgt:  return uam_fpxr_compare(a, b, false) == UAM_FP_GT ? UINT32_MAX : 0;
    case SPU_OP_fcmgt: return uam_fpxr_compare(a, b, true) == UAM_FP_GT ? UINT32_MAX : 0;
    case SPU_OP_frest: return reciprocal_estimate(a);
    default:           return root_estimate(a);   /* frsqest: spu_lift.c sends no other */
    }
}

/* The FPSCR's flags of slice k (ISA 9.3), of which none is ever cleared here: overflow,
 * underflow and DIFF in bits 29 to 31 of its own word, as uam_fpxr_ numbers them, and a
 * divide by zero, the estimates' alone, in bit 116 + k. */
#define DIVIDE_BY_ZERO(k) (UINT64_C(0x800) >> (k))
_Static_assert(UAM_FPXR_OVERFLOW == 4 && UAM_FPXR_UNDERFLOW == 2 && UAM_FPXR_DIFF == 1, "FPSCR bits 29 to 31");

uint64_t spu_helper_fp(void *env, uint64_t insn, uint64_t b_, uint64_t c_, uam_status *st)
{
    (void)b_; (void)c_; (void)st;
    uam_cpu *cpu = env;
    const spu_insn i = spu_unpack(insn);
    const spu_quad a = spu_quad_get(cpu, i.ra), b = spu_quad_get(cpu, i.rb), c = spu_quad_get(cpu, i.rc);
    const bool estimate = i.op == SPU_OP_frest || i.op == SPU_OP_frsqest;
    spu_quad r = { { 0, 0 } }, raised = { { 0, 0 } };
    for (unsigned k = 0; k < 4; k++) {
        const unsigned h = k / 2, up = k % 2 ? 0 : 32;
        const uint32_t x = (uint32_t)(a.d[h] >> up);
        uint32_t flags = 0;
        r.d[h] |= (uint64_t)slice(i, x, (uint32_t)(b.d[h] >> up), (uint32_t)(c.d[h] >> up), &flags) << up;
        raised.d[h] |= (uint64_t)flags << up;
        if (estimate && EXPONENT(x) == 0)
            raised.d[1] |= DIVIDE_BY_ZERO(k);
    }
    spu_quad_put(cpu, i.rt, r);
    if (raised.d[0] | raised.d[1]) {
        const spu_quad f = spu_quad_get(cpu, SPU_FPSCR);
        spu_quad_put(cpu, SPU_FPSCR, (spu_quad){ { f.d[0] | raised.d[0], f.d[1] | raised.d[1] } });
    }
    return 0;
}

/* ---- binary64, slices of a doubleword ---- */

/* ISA 9.2: tininess is detected before rounding. */
static const uam_fp_arch arch = {
    "spu", UAM_FP_NAN_DEFAULT, UAM_FP_SNAN_IEEE, UAM_FP_TINY_BEFORE, 1,
    { { UINT64_C(0x7FC00000), 0 }, { UINT64_C(0x7FF8000000000000), 0 },
      { UINT64_C(0xC000000000000000), 0x7FFF } },
    UAM_FP_DEN_ANY,
};

/* A slice's flags: bits 50 to 55 of the FPSCR for slice 0, 82 to 87 for slice 1, each time
 * bits 13 to 8 or 45 to 40 of a doubleword as an integer. */
enum { DENORM = 1, NOT_PROPAGATED = 2, INV = 4, INX = 8, UNF = 16, OVF = 32 };
#define FLAGS_AT(k) ((k) ? 40 : 8)
/* A slice's rounding mode, bits 20 and 21, or 22 and 23, numbered as the core's are. */
#define MODE_AT(k)  ((k) ? 40 : 42)
_Static_assert(UAM_FP_RNE == 0 && UAM_FP_RTZ == 1 && UAM_FP_RUP == 2 && UAM_FP_RDN == 3, "RN0 and RN1");

#define INFINITE UINT64_C(0x7FF0000000000000)
#define MAGNITUDE(v) ((v) & INT64_MAX)
static bool nan64(uint64_t v) { return MAGNITUDE(v) > INFINITE; }

/* dftsv's I7: a bit for each kind of value. */
static bool special(uint32_t kinds, uint64_t v)
{
    const uint64_t m = MAGNITUDE(v);
    const bool neg = v >> 63;
    return m > INFINITE ? kinds & 0x40 : m == INFINITE ? kinds & (neg ? 0x10 : 0x20)
         : m == 0 ? kinds & (neg ? 0x04 : 0x08) : m >> 52 == 0 && kinds & (neg ? 0x01 : 0x02);
}

/* One slice; t is RT's value before. */
static uint64_t slice64(spu_insn i, unsigned mode, uint64_t a, uint64_t b, uint64_t t, uint32_t *flags)
{
    uam_fp_ctx c = uam_fp_ctx_make(&arch, mode);
    c.daz = 1;
    const uam_fpv x = uam_fp_b64(a), y = uam_fp_b64(b), z = uam_fp_b64(t);
    bool nan = nan64(a);
    unsigned neg = 0;
    uam_fpv r;
    switch (i.op) {
    case SPU_OP_dftsv:
        return special((uint32_t)i.imm, a) ? UINT64_MAX : 0;
    case SPU_OP_dfcmeq: case SPU_OP_dfcmgt:
        a = MAGNITUDE(a);
        b = MAGNITUDE(b);
        /* fall through */
    case SPU_OP_dfceq: case SPU_OP_dfcgt: {
        c.daz = 0;
        const int is = uam_fp_compare(&c, UAM_FP_B64, uam_fp_b64(a), uam_fp_b64(b), true);
        *flags = c.flags & UAM_FP_INVALID ? INV : 0;
        return is == (i.op == SPU_OP_dfceq || i.op == SPU_OP_dfcmeq ? UAM_FP_EQ : UAM_FP_GT) ? UINT64_MAX : 0;
    }
    case SPU_OP_dfa: r = uam_fp_add(&c, UAM_FP_B64, UAM_FP_B64, x, y); nan |= nan64(b); break;
    case SPU_OP_dfs: r = uam_fp_sub(&c, UAM_FP_B64, UAM_FP_B64, x, y); nan |= nan64(b); break;
    case SPU_OP_dfm: r = uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64, x, y); nan |= nan64(b); break;
    case SPU_OP_frds:   /* into the left word */
        r = uam_fp_convert(&c, UAM_FP_B32, UAM_FP_B64, x);
        r.m <<= 32;
        break;
    case SPU_OP_fesd:   /* of the left word */
        r = uam_fp_convert(&c, UAM_FP_B64, UAM_FP_B32, uam_fp_b32((uint32_t)(a >> 32)));
        nan = (a >> 32 & SMAX) > 0x7F800000;
        break;
    default:            /* the fused ones, which negate what they have rounded */
        neg = i.op == SPU_OP_dfma ? 0 : i.op == SPU_OP_dfms ? UAM_FP_NEG_ADDEND
            : i.op == SPU_OP_dfnma ? UAM_FP_NEG_RESULT : UAM_FP_NEG_ADDEND | UAM_FP_NEG_RESULT;
        r = uam_fp_fma(&c, UAM_FP_B64, UAM_FP_B64, x, y, z, neg);
        nan |= nan64(b) || nan64(t);
        break;
    }
    *flags = (c.flags & UAM_FP_OVERFLOW ? OVF : 0) | (c.flags & UAM_FP_UNDERFLOW ? UNF : 0)
           | (c.flags & UAM_FP_INEXACT ? INX : 0) | (c.flags & UAM_FP_INVALID ? INV : 0)
           | (nan ? NOT_PROPAGATED : 0) | (c.flags & UAM_FP_DENORMAL ? DENORM : 0);
    return r.m;
}

uint64_t spu_helper_fp64(void *env, uint64_t insn, uint64_t b_, uint64_t c_, uam_status *st)
{
    (void)b_; (void)c_; (void)st;
    uam_cpu *cpu = env;
    const spu_insn i = spu_unpack(insn);
    const spu_quad a = spu_quad_get(cpu, i.ra), b = spu_quad_get(cpu, i.rb), t = spu_quad_get(cpu, i.rt);
    const spu_quad f = spu_quad_get(cpu, SPU_FPSCR);
    spu_quad r, now = f;
    for (unsigned k = 0; k < 2; k++) {
        uint32_t flags = 0;
        r.d[k] = slice64(i, (unsigned)(f.d[0] >> MODE_AT(k)) & 3, a.d[k], b.d[k], t.d[k], &flags);
        now.d[k] |= (uint64_t)flags << FLAGS_AT(k);
    }
    spu_quad_put(cpu, i.rt, r);
    if ((now.d[0] ^ f.d[0]) | (now.d[1] ^ f.d[1]))
        spu_quad_put(cpu, SPU_FPSCR, now);
    return 0;
}
