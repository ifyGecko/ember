/*
 * ppc_vec_ops.c - The PowerPC vector facility: the helper that runs the instructions
 * ppc_vec.c does not lift to IR (ppc_vec.h lists them), in plain integer C, the same on
 * every host. The floating-point ones compute in ppc_vec_fp.c.
 *
 * References are to chapter 6 of the vector facility's Programming Environments Manual
 * (PEM), instruction by instruction.
 */
#include "ppc_vec.h"

#define INLINE static inline __attribute__((always_inline))

/* ---- one element ------------------------------------------------------------- */

/* Each takes elements a and b of w bits, zero-extended, and returns the element of vD, of
 * which the low w bits count. *sat is set, never cleared, when the result was saturated. */
typedef uint64_t lane_fn(unsigned w, uint64_t a, uint64_t b, bool *sat);

#define S(v) ((int64_t)uam_sext(v, w))

INLINE uint64_t clamp(int64_t v, int64_t lo, int64_t hi, bool *sat)
{
    if (v < lo || v > hi)
        *sat = true;
    return (uint64_t)(v < lo ? lo : v > hi ? hi : v);
}
INLINE uint64_t clamp_u(unsigned w, int64_t v, bool *sat) { return clamp(v, 0, (int64_t)uam_mask(w), sat); }
INLINE uint64_t clamp_s(unsigned w, int64_t v, bool *sat)
{
    const int64_t max = (int64_t)uam_mask(w - 1);
    return clamp(v, -max - 1, max, sat);
}

INLINE uint64_t addus(unsigned w, uint64_t a, uint64_t b, bool *sat) { return clamp_u(w, (int64_t)(a + b), sat); }
INLINE uint64_t subus(unsigned w, uint64_t a, uint64_t b, bool *sat) { return clamp_u(w, (int64_t)(a - b), sat); }
INLINE uint64_t addss(unsigned w, uint64_t a, uint64_t b, bool *sat) { return clamp_s(w, S(a) + S(b), sat); }
INLINE uint64_t subss(unsigned w, uint64_t a, uint64_t b, bool *sat) { return clamp_s(w, S(a) - S(b), sat); }

/* The carry out of a + b, and of a + ~b + 1: 1 when the difference does not borrow. */
INLINE uint64_t addcu(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)sat; return (a + b) >> w; }
INLINE uint64_t subcu(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)w; (void)sat; return a >= b; }

INLINE uint64_t maxu(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)w; (void)sat; return a > b ? a : b; }
INLINE uint64_t minu(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)w; (void)sat; return a < b ? a : b; }
INLINE uint64_t maxs(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)sat; return S(a) > S(b) ? a : b; }
INLINE uint64_t mins(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)sat; return S(a) < S(b) ? a : b; }

INLINE uint64_t gtu(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)w; (void)sat; return a > b ? ~UINT64_C(0) : 0; }
INLINE uint64_t gts(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)sat; return S(a) > S(b) ? ~UINT64_C(0) : 0; }

/* The count is b's low log2(w) bits (PEM 6: for vsrab the text says so too, though its
 * pseudocode takes six bits of the byte). */
INLINE uint64_t shl(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)sat; return a << (b & (w - 1)); }
INLINE uint64_t shr(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)sat; return a >> (b & (w - 1)); }
INLINE uint64_t sar(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)sat; return (uint64_t)(S(a) >> (b & (w - 1))); }
INLINE uint64_t rotl(unsigned w, uint64_t a, uint64_t b, bool *sat)
{
    (void)sat;
    const unsigned n = (unsigned)b & (w - 1);
    return a << n | a >> (w - n);
}

/* ---- whole registers ---------------------------------------------------------- */

/* Which end an element is counted from does not matter to an op that stays within it
 * (lanes); the others go through el and put, which count as the architecture does, from the
 * left. */
typedef ppc_quad quad;

/* Element k of w bits, zero-extended or, if sgn, sign-extended; and OR v into one that is 0. */
INLINE int64_t el(quad q, unsigned w, unsigned k, bool sgn)
{
    const unsigned at = k * w;
    const uint64_t v = q.d[1 - at / 64] >> (64 - w - at % 64);
    return sgn ? uam_sext(v, w) : (int64_t)(v & uam_mask(w));
}
INLINE void put(quad *q, unsigned w, unsigned k, uint64_t v)
{
    const unsigned at = k * w;
    q->d[1 - at / 64] |= (v & uam_mask(w)) << (64 - w - at % 64);
}

INLINE quad lanes(lane_fn *f, unsigned w, quad a, quad b, bool *sat)
{
    quad r = { { 0, 0 } };
    for (unsigned h = 0; h < 2; h++)
        for (unsigned k = 0; k < 64; k += w)
            r.d[h] |= (f(w, a.d[h] >> k & uam_mask(w), b.d[h] >> k & uam_mask(w), sat) & uam_mask(w)) << k;
    return r;
}

/* The elements of vA, then vB's, each cut to half its width w by saturation. */
INLINE quad pack(quad a, quad b, unsigned w, bool from_signed, bool to_signed, bool *sat)
{
    quad r = { { 0, 0 } };
    for (unsigned k = 0, n = 128 / w; k < 2 * n; k++) {
        const int64_t v = el(k < n ? a : b, w, k % n, from_signed);
        put(&r, w / 2, k, to_signed ? clamp_s(w / 2, v, sat) : clamp_u(w / 2, v, sat));
    }
    return r;
}

/* A word's bit 7 and the five high bits of its bytes 1, 2 and 3 (of 8:8:8:8, 1:5:5:5) ... */
INLINE quad pack_pixel(quad a, quad b)
{
    quad r = { { 0, 0 } };
    for (unsigned k = 0; k < 8; k++) {
        const uint64_t v = (uint64_t)el(k < 4 ? a : b, 32, k % 4, false);
        put(&r, 16, k, (v >> 9 & 0x8000u) | (v >> 9 & 0x7C00u) | (v >> 6 & 0x03E0u) | (v >> 3 & 0x001Fu));
    }
    return r;
}
/* ... and back, from four halfwords on: the bit fills its byte, the others are right-justified. */
INLINE quad unpack_pixel(quad b, unsigned from)
{
    quad r = { { 0, 0 } };
    for (unsigned k = 0; k < 4; k++) {
        const uint64_t v = (uint64_t)el(b, 16, from + k, false);
        put(&r, 32, k, (v & 0x8000u ? 0xFF000000u : 0) | (v & 0x7C00u) << 6 | (v & 0x03E0u) << 3 | (v & 0x001Fu));
    }
    return r;
}

/* The products, twice as wide, of the even (odd = 0) or odd elements. */
INLINE quad mul(quad a, quad b, unsigned w, bool sgn, unsigned odd)
{
    quad r = { { 0, 0 } };
    for (unsigned k = 0; k < 64 / w; k++)
        put(&r, 2 * w, k, (uint64_t)(el(a, w, 2 * k + odd, sgn) * el(b, w, 2 * k + odd, sgn)));
    return r;
}

/* In each `span` bits: vA's elements and the last word of vB, saturated as they are signed,
 * in the last word; the other words 0. The sum is exact until then. */
INLINE quad sum(quad a, quad b, unsigned w, bool sgn, unsigned span, bool *sat)
{
    quad r = { { 0, 0 } };
    for (unsigned g = 0; g < 128 / span; g++) {
        const unsigned last = (g + 1) * span / 32 - 1;
        int64_t v = el(b, 32, last, sgn);
        for (unsigned k = 0; k < span / w; k++)
            v += el(a, w, g * span / w + k, sgn);
        put(&r, 32, last, sgn ? clamp_s(32, v, sat) : clamp_u(32, v, sat));
    }
    return r;
}

/* In each word: vC's and the products of vA's and vB's elements there; modulo if sat is
 * NULL, else saturated as they are signed. Only the whole sum saturates, not one on the way
 * to it. */
INLINE quad mul_sum(quad a, quad b, quad c, unsigned w, bool sgn_a, bool sgn_b, bool *sat)
{
    quad r = { { 0, 0 } };
    for (unsigned g = 0; g < 4; g++) {
        int64_t v = el(c, 32, g, sgn_a);
        for (unsigned k = g * 32 / w; k < (g + 1) * 32 / w; k++)
            v += el(a, w, k, sgn_a) * el(b, w, k, sgn_b);
        put(&r, 32, g, !sat ? (uint64_t)v : sgn_a ? clamp_s(32, v, sat) : clamp_u(32, v, sat));
    }
    return r;
}

/* Halfwords: the product's high 17 bits, `round` added to it first, plus vC's, saturated. */
INLINE quad mul_high_add(quad a, quad b, quad c, int64_t round, bool *sat)
{
    quad r = { { 0, 0 } };
    for (unsigned k = 0; k < 8; k++) {
        const int64_t p = el(a, 16, k, true) * el(b, 16, k, true) + round;
        put(&r, 16, k, clamp_s(16, (p >> 15) + el(c, 16, k, true), sat));
    }
    return r;
}
INLINE quad mul_low_add(quad a, quad b, quad c)
{
    quad r = { { 0, 0 } };
    for (unsigned k = 0; k < 8; k++)
        put(&r, 16, k, (uint64_t)(el(a, 16, k, false) * el(b, 16, k, false) + el(c, 16, k, false)));
    return r;
}

/* Byte k is the one of vA and vB together that the low five bits of vC's byte k number. */
INLINE quad perm(quad a, quad b, quad c)
{
    const uint64_t from[4] = { a.d[1], a.d[0], b.d[1], b.d[0] };
    quad r = { { 0, 0 } };
    for (unsigned h = 0; h < 2; h++)
        for (unsigned k = 0; k < 64; k += 8) {
            const unsigned n = (unsigned)(c.d[h] >> k) & 31u;
            r.d[h] |= (from[n / 8] >> (56 - 8 * (n % 8)) & 0xFFu) << k;
        }
    return r;
}

/* ---- the helper --------------------------------------------------------------- */

static quad get(const uam_cpu *cpu, uint32_t off)
{
    return (quad){ { uam_cpu_reg_read(cpu, off, 64), uam_cpu_reg_read(cpu, off + 8, 64) } };
}

uint64_t ppc_helper_vec(void *env, uint64_t insn, uint64_t b_, uint64_t c_, uam_status *st)
{
    (void)b_; (void)c_; (void)st;
    uam_cpu *cpu = env;
    const ppc_layout *lay = ppc_st(cpu)->lay;
    const uint32_t i = (uint32_t)insn;
    const quad a = get(cpu, ppc_vr_off(lay, PPC_VA(i))), b = get(cpu, ppc_vr_off(lay, PPC_VB(i)));
    quad r = { { 0, 0 } };
    const bool nj = uam_cpu_reg_read(cpu, lay->vscr, 32) & PPC_VSCR_NJ;
    bool sat = false, record = false;

    if (PPC_IS_VA(i)) {
        const quad c = get(cpu, ppc_vr_off(lay, PPC_VC(i)));
        switch (PPC_XO_VA(i)) {
#define CASE(xo, call) case xo: r = call; break;
        PPC_VEC_VA_OPS(CASE)
#undef CASE
#define CASE(xo, call) case xo:
        PPC_VEC_FLOAT_VA_OPS(CASE)
#undef CASE
            r = ppc_vec_fp(i, a, b, c, nj, &sat);
            break;
        default:
            return 0;   /* ppc_vec_decode lets no other through */
        }
    } else switch (PPC_XO_VX(i)) {
#define CASE(xo, w, f) case xo: r = lanes(f, w, a, b, &sat); break;
    PPC_VEC_LANE_OPS(CASE)
#undef CASE
#define CASE(xo, w, f) \
    case xo: case (xo) | PPC_VXR_RC: r = lanes(f, w, a, b, &sat); record = PPC_XO_VX(i) & PPC_VXR_RC; break;
    PPC_VEC_COMPARE_OPS(CASE)
#undef CASE
#define CASE(xo, call) case xo: r = call; break;
    PPC_VEC_WIDE_OPS(CASE)
#undef CASE
#define CASE(xo, call) case xo:
    PPC_VEC_FLOAT_OPS(CASE)
#undef CASE
        r = ppc_vec_fp(i, a, b, b, nj, &sat);
        break;
#define CASE(xo, call) case xo: case (xo) | PPC_VXR_RC:
    PPC_VEC_FLOAT_COMPARE_OPS(CASE)
#undef CASE
        r = ppc_vec_fp(i, a, b, b, nj, &sat);
        record = PPC_XO_VX(i) & PPC_VXR_RC;
        break;
    default:
        return 0;
    }

    const uint32_t d = ppc_vr_off(lay, PPC_VD(i));
    uam_cpu_reg_write(cpu, d, 64, r.d[0]);
    uam_cpu_reg_write(cpu, d + 8, 64, r.d[1]);
    if (sat)
        uam_cpu_reg_write(cpu, lay->vscr, 32, uam_cpu_reg_read(cpu, lay->vscr, 32) | PPC_VSCR_SAT);
    /* All elements true, 0, none true, 0. A word of vcmpbfp has two bits at most, so its field
     * is 0, 0, all within bounds, 0. */
    if (record)
        uam_cpu_reg_write(cpu, ppc_cr_off(lay, 6), 8,
                          ((r.d[0] & r.d[1]) == ~UINT64_C(0) ? CR_LT : 0) | ((r.d[0] | r.d[1]) == 0 ? CR_EQ : 0));
    return 0;
}
