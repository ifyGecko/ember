/*
 * ppc_vec_ops.c - The PowerPC vector facility: the helper that runs the instructions
 * ppc_vec.c does not lift to IR (ppc_vec.h lists them), in plain integer C, the same on
 * every host.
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

/* The count is b's low log2(w) bits. */
INLINE uint64_t shl(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)sat; return a << (b & (w - 1)); }
INLINE uint64_t shr(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)sat; return a >> (b & (w - 1)); }
INLINE uint64_t sar(unsigned w, uint64_t a, uint64_t b, bool *sat) { (void)sat; return (uint64_t)(S(a) >> (b & (w - 1))); }
INLINE uint64_t rotl(unsigned w, uint64_t a, uint64_t b, bool *sat)
{
    (void)sat;
    const unsigned n = (unsigned)b & (w - 1);
    return a << n | a >> (w - n);
}

/* ---- the helper --------------------------------------------------------------- */

/* A register's doublewords, the architecture's doubleword 0 in d[1]. Which end an element
 * is counted from does not matter to an op that stays within it. */
typedef struct quad { uint64_t d[2]; } quad;

INLINE quad lanes(lane_fn *f, unsigned w, quad a, quad b, bool *sat)
{
    quad r = { { 0, 0 } };
    for (unsigned h = 0; h < 2; h++)
        for (unsigned k = 0; k < 64; k += w)
            r.d[h] |= (f(w, a.d[h] >> k & uam_mask(w), b.d[h] >> k & uam_mask(w), sat) & uam_mask(w)) << k;
    return r;
}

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
    bool sat = false, record = false;

    switch (PPC_XO_VX(i)) {
#define CASE(xo, w, f) case xo: r = lanes(f, w, a, b, &sat); break;
    PPC_VEC_LANE_OPS(CASE)
#undef CASE
#define CASE(xo, w, f) \
    case xo: case (xo) | PPC_VXR_RC: r = lanes(f, w, a, b, &sat); record = PPC_XO_VX(i) & PPC_VXR_RC; break;
    PPC_VEC_COMPARE_OPS(CASE)
#undef CASE
    default:
        return 0;   /* ppc_vec_decode lets no other through */
    }

    const uint32_t d = ppc_vr_off(lay, PPC_VD(i));
    uam_cpu_reg_write(cpu, d, 64, r.d[0]);
    uam_cpu_reg_write(cpu, d + 8, 64, r.d[1]);
    if (sat)
        uam_cpu_reg_write(cpu, lay->vscr, 32, uam_cpu_reg_read(cpu, lay->vscr, 32) | PPC_VSCR_SAT);
    if (record)   /* all elements true, 0, none true, 0 */
        uam_cpu_reg_write(cpu, ppc_cr_off(lay, 6), 8,
                          ((r.d[0] & r.d[1]) == ~UINT64_C(0) ? CR_LT : 0) | ((r.d[0] | r.d[1]) == 0 ? CR_EQ : 0));
    return 0;
}
