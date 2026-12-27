/*
 * test_fp.c - The software float core (uam/fp.h, src/fp) against exact vectors.
 *
 *   test_fp VECTORS     (VECTORS: build/tests/fp_vectors.txt, from tests/fp/gen_fp_vectors.py)
 *
 * Four parts:
 *   1. the integer helpers of src/fp/fp_int.h, on whichever path this build has (the
 *      compiler's wide multiply, divide and count, or with UAM_FP_PORTABLE the portable
 *      ones): the multiply against products of 32-bit halves computed here, the divide by
 *      q * d + r == n with r < d, the counts against a bit loop, the sticky shift at every
 *      distance;
 *   2. cases from the architecture manuals and IEEE 754, worked out by hand (each says the
 *      rule it shows);
 *   3. every vector of the file: the result's bits, the whole flag word, and a remainder's
 *      quotient bits and partial flag;
 *   4. a digest (FNV-1a) over every vector's outcome, printed, the same from both builds of
 *      this test on every host.
 *
 * The test is built twice (tests/meson.build): `fp` with the library as built, and
 * `fp-portable` with a copy of the core compiled with UAM_FP_PORTABLE. Both print the same
 * line.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/fp.h"
#include "../../src/fp/fp_int.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            if (n_failed <= 40) {                                          \
                fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);       \
                fprintf(stderr, __VA_ARGS__);                              \
                fputc('\n', stderr);                                       \
            }                                                              \
        }                                                                  \
    } while (0)

static uint64_t rng_state;

static uint64_t rng(void)   /* splitmix64 */
{
    uint64_t z = (rng_state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}

/* ---- 1. the integer helpers ------------------------------------------------------- */

/* a * b from 32-bit halves, accumulated in 32-bit digits (independent of fp_int.h). */
static void mul_ref(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo)
{
    uint32_t A[2] = { (uint32_t)a, (uint32_t)(a >> 32) }, B[2] = { (uint32_t)b, (uint32_t)(b >> 32) };
    uint32_t r[4] = { 0, 0, 0, 0 };
    for (unsigned i = 0; i < 2; i++) {
        uint64_t carry = 0;
        for (unsigned j = 0; j < 2; j++) {
            uint64_t t = (uint64_t)A[i] * B[j] + r[i + j] + carry;
            r[i + j] = (uint32_t)t;
            carry = t >> 32;
        }
        for (unsigned k = i + 2; k < 4 && carry; k++) {
            uint64_t t = (uint64_t)r[k] + carry;
            r[k] = (uint32_t)t;
            carry = t >> 32;
        }
    }
    *lo = (uint64_t)r[1] << 32 | r[0];
    *hi = (uint64_t)r[3] << 32 | r[2];
}

static uint64_t draw_bits(void)
{
    uint64_t x = rng();
    switch (rng() % 6) {
    case 0:  return x >> (rng() % 64);
    case 1:  return x | UINT64_C(1) << 63;
    case 2:  return ~UINT64_C(0) - (rng() % 4);
    case 3:  return UINT64_C(1) << (rng() % 64);
    default: return x;
    }
}

static void check_helpers(void)
{
    rng_state = 0xF1;
    unsigned bad_mul = 0, bad_div = 0, bad_clz = 0;
    for (unsigned k = 0; k < 100000; k++) {
        uint64_t a = draw_bits(), b = draw_bits(), hi, lo;
        uam_fpi_u128 p = uam_fpi_mul64(a, b);
        mul_ref(a, b, &hi, &lo);
        if (p.hi != hi || p.lo != lo)
            bad_mul++;

        uint64_t d = draw_bits();
        if (!d)
            d = 1;
        uint64_t nh = draw_bits() % d, nl = draw_bits(), r;
        uint64_t q = uam_fpi_div128(nh, nl, d, &r);
        uint64_t qh, ql;
        mul_ref(q, d, &qh, &ql);
        uint64_t sl = ql + r, sh = qh + (sl < ql);
        if (r >= d || sl != nl || sh != nh)
            bad_div++;

        uint64_t x = draw_bits();
        if (x) {
            unsigned n = 0;
            while (!(x & (UINT64_C(1) << (63 - n))))
                n++;
            if (uam_fpi_clz64(x) != n || uam_fpi_clz128(uam_fpi_u128_make(0, x)) != 64 + n
                || uam_fpi_clz128(uam_fpi_u128_make(x, rng())) != n)
                bad_clz++;
        }
    }
    CHECK(uam_fpi_clz128(uam_fpi_u128_make(0, 0)) == 128, "clz128(0)");
    CHECK(bad_mul == 0, "mul64: %u of 100000 wrong", bad_mul);
    CHECK(bad_div == 0, "div128: %u of 100000 wrong", bad_div);
    CHECK(bad_clz == 0, "clz64/clz128: %u wrong", bad_clz);

    /* the sticky shift, bit by bit */
    unsigned bad_shr = 0;
    for (unsigned k = 0; k < 64; k++) {
        const uint64_t xl = draw_bits(), xh = draw_bits();
        uam_fpi_u128 x = uam_fpi_u128_make(xh, xl);
        for (unsigned n = 0; n <= 130; n++) {
            uint64_t eh = 0, el = 0;
            bool lost = false;
            for (unsigned bit = 0; bit < 128; bit++) {
                bool set = bit < 64 ? (x.lo >> bit) & 1 : (x.hi >> (bit - 64)) & 1;
                if (!set)
                    continue;
                if (bit < n) {
                    lost = true;
                    continue;
                }
                unsigned to = bit - n;
                if (to < 64)
                    el |= UINT64_C(1) << to;
                else
                    eh |= UINT64_C(1) << (to - 64);
            }
            el |= lost;
            uam_fpi_u128 got = uam_fpi_shr128_sticky(x, n);
            if (got.hi != eh || got.lo != el)
                bad_shr++;
        }
    }
    CHECK(bad_shr == 0, "shr128_sticky: %u wrong", bad_shr);
}

/* ---- 2. cases by hand -------------------------------------------------------------- */

#define B32V(x) uam_fp_b32(x)
#define B64V(x) uam_fp_b64(UINT64_C(x))
#define X80V(se, m) uam_fp_x80(se, UINT64_C(m))

static bool same(uam_fpv a, uam_fpv b) { return a.m == b.m && a.se == b.se; }

/* One spot check of a value result: the bits and the whole flag word. */
#define SPOT(what, got, want, ctx, wflags) do {                                          \
        uam_fpv g_ = (got);                                                              \
        CHECK(same(g_, (want)) && (ctx).flags == (uint32_t)(wflags),                     \
              "%s: got %04x:%016" PRIx64 " flags %08x, want %04x:%016" PRIx64 " %08x",   \
              what, g_.se, g_.m, (ctx).flags, (want).se, (want).m, (unsigned)(wflags));  \
    } while (0)

static uam_fp_ctx ctx(const uam_fp_arch *a, unsigned rm)
{
    return uam_fp_ctx_make(a, rm);
}

#define INV(cause) (UAM_FP_INVALID | (cause))

static void check_spots(void)
{
    uam_fp_ctx c;
    const uam_fpv one32 = B32V(0x3F800000), one64 = B64V(0x3FF0000000000000);
    const uam_fpv two64 = B64V(0x4000000000000000), one80 = X80V(0x3FFF, 0x8000000000000000);

    /* MIPS legacy NaNs: the top fraction bit set means signalling; every NaN result is
     * the default NaN 0x7FBFFFFF. */
    c = ctx(&uam_fp_mips, UAM_FP_RNE);
    SPOT("mips: 0x7FC00000 signals", uam_fp_add(&c, UAM_FP_B32, UAM_FP_B32, B32V(0x7FC00000), one32),
         B32V(0x7FBFFFFF), c, INV(UAM_FP_INV_SNAN));
    c = ctx(&uam_fp_mips, UAM_FP_RNE);
    SPOT("mips: a quiet NaN gives the default NaN, no flag",
         uam_fp_add(&c, UAM_FP_B32, UAM_FP_B32, B32V(0x7F800001), one32), B32V(0x7FBFFFFF), c, 0);
    c = ctx(&uam_fp_mips, UAM_FP_RNE);
    SPOT("mips: binary64 signalling NaN", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64,
         B64V(0x7FF8000000000000), two64), B64V(0x7FF7FFFFFFFFFFFF), c, INV(UAM_FP_INV_SNAN));
    CHECK(uam_fp_class(&uam_fp_mips, UAM_FP_B32, B32V(0x7FC00000)) == UAM_FP_C_SNAN, "mips class snan");
    CHECK(uam_fp_class(&uam_fp_mips, UAM_FP_B32, B32V(0x7FBFFFFF)) == UAM_FP_C_QNAN, "mips class qnan");
    CHECK(same(uam_fp_quiet(&uam_fp_mips, UAM_FP_B32, B32V(0x7FC00000)), B32V(0x7FBFFFFF)),
          "mips: quieting gives the default NaN");

    /* PowerPC: the first NaN of frA, frB, frC, quieted; a single result keeps the top of
     * the payload; inf * 0 + NaN still raises VXIMZ. */
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("ppc: frA's NaN first", uam_fp_add(&c, UAM_FP_B64, UAM_FP_B64, B64V(0x7FF8000000000123),
         B64V(0x7FF4000012340000)), B64V(0x7FF8000000000123), c, INV(UAM_FP_INV_SNAN));
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("ppc: frB quieted", uam_fp_add(&c, UAM_FP_B64, UAM_FP_B64, one64, B64V(0x7FF4000012340000)),
         B64V(0x7FFC000012340000), c, INV(UAM_FP_INV_SNAN));
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    uam_fpv r = uam_fp_add(&c, UAM_FP_B32, UAM_FP_B64, B64V(0x7FF4000312340000), one64);
    SPOT("ppc: single NaN result keeps the payload's top", r, B32V(0x7FE00018), c, INV(UAM_FP_INV_SNAN));
    CHECK(same(uam_fp_widen(UAM_FP_B64, UAM_FP_B32, r), B64V(0x7FFC000300000000)),
          "ppc: the single NaN widened (lfs)");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("ppc: fmadd NaN order frA, frB, frC", uam_fp_fma(&c, UAM_FP_B64, UAM_FP_B64, one64,
         B64V(0x7FF8000000000003), B64V(0xFFF8000000000002), UAM_FP_ORDER_ADB),
         B64V(0xFFF8000000000002), c, 0);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("ppc: inf * 0 + qNaN raises VXIMZ", uam_fp_fma(&c, UAM_FP_B64, UAM_FP_B64,
         B64V(0x7FF0000000000000), B64V(0), B64V(0x7FF8000000000123), UAM_FP_ORDER_ADB),
         B64V(0x7FF8000000000123), c, INV(UAM_FP_INV_IMZ));
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("ppc: inf * 0 + sNaN raises VXSNAN and VXIMZ", uam_fp_fma(&c, UAM_FP_B64, UAM_FP_B64,
         B64V(0x7FF0000000000000), B64V(0), B64V(0x7FF4000000000000), UAM_FP_ORDER_ADB),
         B64V(0x7FFC000000000000), c, INV(UAM_FP_INV_IMZ | UAM_FP_INV_SNAN));
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("ppc: fnmsubs 0 * -inf - qNaN: VXIMZ, the NaN not negated",
         uam_fp_fma(&c, UAM_FP_B32, UAM_FP_B64, B64V(0), B64V(0xFFF0000000000000),
                    B64V(0xFFF8000000000123),
                    UAM_FP_ORDER_ADB | UAM_FP_NEG_ADDEND | UAM_FP_NEG_RESULT),
         B32V(0xFFC00000), c, INV(UAM_FP_INV_IMZ));
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("ppc: sub never changes a NaN operand's sign", uam_fp_sub(&c, UAM_FP_B64, UAM_FP_B64,
         one64, B64V(0xFFF8000000000001)), B64V(0xFFF8000000000001), c, 0);

    /* Xtensa: no NaN signals; every NaN result is 0x7FC00000. */
    c = ctx(&uam_fp_xtensa, UAM_FP_RNE);
    SPOT("xtensa: a NaN raises nothing", uam_fp_add(&c, UAM_FP_B32, UAM_FP_B32, B32V(0x7F800001), one32),
         B32V(0x7FC00000), c, 0);
    c = ctx(&uam_fp_xtensa, UAM_FP_RNE);
    SPOT("xtensa: inf * 0 + NaN, no V", uam_fp_fma(&c, UAM_FP_B32, UAM_FP_B32, B32V(0x7F800000),
         B32V(0), B32V(0x7FC00001), 0), B32V(0x7FC00000), c, 0);

    /* SSE: the first source's NaN, even over a signalling second; the default NaN is the
     * negative "real indefinite". */
    c = ctx(&uam_fp_sse, UAM_FP_RNE);
    SPOT("sse: the first source wins", uam_fp_add(&c, UAM_FP_B32, UAM_FP_B32, B32V(0x7FC00001),
         B32V(0x7F800002)), B32V(0x7FC00001), c, INV(UAM_FP_INV_SNAN));
    c = ctx(&uam_fp_sse, UAM_FP_RNE);
    SPOT("sse: a signalling first source quieted", uam_fp_add(&c, UAM_FP_B32, UAM_FP_B32,
         B32V(0x7F800002), one32), B32V(0x7FC00002), c, INV(UAM_FP_INV_SNAN));
    c = ctx(&uam_fp_sse, UAM_FP_RNE);
    SPOT("sse: inf - inf gives the negative default NaN", uam_fp_sub(&c, UAM_FP_B32, UAM_FP_B32,
         B32V(0x7F800000), B32V(0x7F800000)), B32V(0xFFC00000), c, INV(UAM_FP_INV_ISI));

    /* x87: a quiet NaN over a signalling one, then the larger significand, then the
     * positive one; unsupported encodings give the indefinite. */
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("x87: quiet over signalling", uam_fp_add(&c, UAM_FP_X80, UAM_FP_X80,
         X80V(0x7FFF, 0x8000000000000005), X80V(0x7FFF, 0xC000000000000001)),
         X80V(0x7FFF, 0xC000000000000001), c, INV(UAM_FP_INV_SNAN));
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("x87: the larger significand", uam_fp_mul(&c, UAM_FP_X80, UAM_FP_X80,
         X80V(0x7FFF, 0xC000000000000001), X80V(0xFFFF, 0xC000000000000002)),
         X80V(0xFFFF, 0xC000000000000002), c, 0);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("x87: equal significands, the positive one", uam_fp_div(&c, UAM_FP_X80, UAM_FP_X80,
         X80V(0xFFFF, 0xC000000000000003), X80V(0x7FFF, 0xC000000000000003)),
         X80V(0x7FFF, 0xC000000000000003), c, 0);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("x87: two signalling NaNs, the larger quieted", uam_fp_add(&c, UAM_FP_X80, UAM_FP_X80,
         X80V(0x7FFF, 0x8000000000000001), X80V(0x7FFF, 0x8000000000000002)),
         X80V(0x7FFF, 0xC000000000000002), c, INV(UAM_FP_INV_SNAN));
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("x87: an unnormal gives the indefinite", uam_fp_add(&c, UAM_FP_X80, UAM_FP_X80,
         X80V(0x3FFF, 0x4000000000000000), one80), X80V(0xFFFF, 0xC000000000000000), c,
         INV(UAM_FP_INV_UNSUP));
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("x87: unsupported before the NaN rule", uam_fp_add(&c, UAM_FP_X80, UAM_FP_X80,
         X80V(0x7FFF, 0x8000000000000001), X80V(0x7FFF, 0x0000000000000000)),
         X80V(0xFFFF, 0xC000000000000000), c, INV(UAM_FP_INV_UNSUP));
    CHECK(uam_fp_class(&uam_fp_x87, UAM_FP_X80, X80V(0x0000, 0x8000000000000001)) == UAM_FP_C_SUBNORMAL,
          "x87: a pseudo-denormal is subnormal");
    CHECK(uam_fp_class(&uam_fp_x87, UAM_FP_X80, X80V(0xFFFF, 0x0000000000000000))
          == (UAM_FP_C_UNSUPPORTED | UAM_FP_C_NEG), "x87: a pseudo-infinity is unsupported");

    /* Tininess before and after rounding: (1 + 2^-52) * (2^-1022 - 2^-1074) is
     * 2^-1022 - 2^-1126, below the normal range but rounding to its smallest number. */
    const uam_fpv onep = B64V(0x3FF0000000000001), maxsub = B64V(0x000FFFFFFFFFFFFF);
    const uam_fpv minnorm = B64V(0x0010000000000000);
    const uint32_t IUR = UAM_FP_INEXACT | UAM_FP_ROUNDED_UP;
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("tiny before rounding: underflow", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64, onep, maxsub),
         minnorm, c, IUR | UAM_FP_TINY | UAM_FP_UNDERFLOW | UAM_FP_DENORMAL);
    c = ctx(&uam_fp_sse, UAM_FP_RNE);
    SPOT("tiny after rounding: no underflow", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64, onep, maxsub),
         minnorm, c, IUR | UAM_FP_DENORMAL);
    c = ctx(&uam_fp_sse, UAM_FP_RNE);
    c.ftz = UAM_FP_FTZ_TINY;
    SPOT("FTZ_TINY after rounding: kept", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64, onep, maxsub),
         minnorm, c, IUR | UAM_FP_DENORMAL);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    c.ftz = UAM_FP_FTZ_TINY;
    SPOT("FTZ_TINY before rounding: flushed", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64, onep, maxsub),
         B64V(0), c, UAM_FP_TINY | UAM_FP_UNDERFLOW | UAM_FP_INEXACT | UAM_FP_DENORMAL);
    c = ctx(&uam_fp_mips, UAM_FP_RNE);
    c.ftz = UAM_FP_FTZ_SUBNORMAL;
    SPOT("FTZ_SUBNORMAL: a result rounding to normal is kept", uam_fp_mul(&c, UAM_FP_B64,
         UAM_FP_B64, onep, maxsub), minnorm, c, IUR | UAM_FP_TINY | UAM_FP_UNDERFLOW | UAM_FP_DENORMAL);
    c = ctx(&uam_fp_mips, UAM_FP_RNE);
    c.ftz = UAM_FP_FTZ_SUBNORMAL;
    SPOT("FTZ_SUBNORMAL: an exact subnormal flushed", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64,
         minnorm, B64V(0x3FE0000000000000)), B64V(0), c,
         UAM_FP_TINY | UAM_FP_UNDERFLOW | UAM_FP_INEXACT);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("an exact subnormal: TINY without UNDERFLOW", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64,
         minnorm, B64V(0x3FE0000000000000)), B64V(0x0008000000000000), c, UAM_FP_TINY);

    /* PowerPC OE/UE: the exponent-wrapped results (bias 1536 binary64, 192 binary32). */
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    c.wrap = UAM_FP_WRAP_OVERFLOW;
    SPOT("wrap: 2^1023 * 2 -> 2^-512", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64,
         B64V(0x7FE0000000000000), two64), B64V(0x1FF0000000000000), c, UAM_FP_OVERFLOW);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    c.wrap = UAM_FP_WRAP_OVERFLOW;
    SPOT("wrap: single 2^127 * 2 -> 2^-64", uam_fp_mul(&c, UAM_FP_B32, UAM_FP_B64,
         B64V(0x47E0000000000000), two64), B32V(0x1F800000), c, UAM_FP_OVERFLOW);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    c.wrap = UAM_FP_WRAP_UNDERFLOW;
    SPOT("wrap: 2^-1022 * 2^-10 -> 2^504", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64, minnorm,
         B64V(0x3F50000000000000)), B64V(0x5F70000000000000), c, UAM_FP_TINY);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("overflow masked: infinity", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64,
         B64V(0x7FE0000000000000), two64), B64V(0x7FF0000000000000), c,
         UAM_FP_OVERFLOW | IUR);
    c = ctx(&uam_fp_ppc, UAM_FP_RTZ);
    SPOT("overflow toward zero: the largest finite", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64,
         B64V(0x7FE0000000000000), two64), B64V(0x7FEFFFFFFFFFFFFF), c,
         UAM_FP_OVERFLOW | UAM_FP_INEXACT);

    /* x87 precision control: 1 + 1.5 * 2^-24 at 24 and 53 bits. */
    const uam_fpv b80 = X80V(0x3FE7, 0xC000000000000000);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    c.prec = 24;
    SPOT("x87 precision 24", uam_fp_add(&c, UAM_FP_X80, UAM_FP_X80, one80, b80),
         X80V(0x3FFF, 0x8000010000000000), c, IUR);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    c.prec = 53;
    SPOT("x87 precision 53: exact", uam_fp_add(&c, UAM_FP_X80, UAM_FP_X80, one80, b80),
         X80V(0x3FFF, 0x800000C000000000), c, 0);
    c = ctx(&uam_fp_x87, UAM_FP_RTZ);
    c.prec = 24;
    SPOT("x87 precision 24 overflow: the largest 24-bit value", uam_fp_mul(&c, UAM_FP_X80,
         UAM_FP_X80, X80V(0x7FFE, 0xFFFFFFFFFFFFFFFF), X80V(0x4000, 0x8000000000000000)),
         X80V(0x7FFE, 0xFFFFFF0000000000), c, UAM_FP_OVERFLOW | UAM_FP_INEXACT);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    c.prec = 24;
    SPOT("x87 precision applies to arithmetic, not to convert", uam_fp_convert(&c, UAM_FP_X80,
         UAM_FP_X80, X80V(0x3FFF, 0x8000000000000001)), X80V(0x3FFF, 0x8000000000000001), c, 0);

    /* Remainders: a partial step, the quotient bits; nearest and truncated. */
    unsigned q;
    bool partial;
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    r = uam_fp_rem(&c, UAM_FP_X80, X80V(0x4063, 0x8000000000000000), X80V(0x4000, 0xC000000000000000),
                   UAM_FP_REM_TRUNC, 63, &q, &partial);
    SPOT("x87 partial remainder 2^100 by 3", r, X80V(0x4023, 0x8000000000000000), c, 0);
    CHECK(partial && q == 5, "partial remainder: partial %d quotient bits %u", partial, q);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    r = uam_fp_rem(&c, UAM_FP_B64, B64V(0x401C000000000000), two64, UAM_FP_REM_NEAREST, 0, &q, &partial);
    SPOT("remainder(7, 2) = -1", r, B64V(0xBFF0000000000000), c, 0);
    CHECK(!partial && q == 4, "remainder(7, 2): quotient bits %u", q);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    r = uam_fp_rem(&c, UAM_FP_B64, B64V(0x4014000000000000), two64, UAM_FP_REM_NEAREST, 0, &q, &partial);
    SPOT("remainder(5, 2) = 1, the tie to the even quotient", r, one64, c, 0);
    CHECK(q == 2, "remainder(5, 2): quotient bits %u", q);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    r = uam_fp_rem(&c, UAM_FP_B64, B64V(0x401C000000000000), two64, UAM_FP_REM_TRUNC, 0, &q, &partial);
    SPOT("truncated remainder(7, 2) = 1", r, one64, c, 0);
    CHECK(q == 3, "fmod(7, 2): quotient bits %u", q);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("remainder by zero", uam_fp_rem(&c, UAM_FP_B64, one64, B64V(0), 0, 0, &q, &partial),
         B64V(0x7FF8000000000000), c, INV(UAM_FP_INV_REM));

    /* widen keeps a signalling NaN signalling, its payload at the top. */
    CHECK(same(uam_fp_widen(UAM_FP_B64, UAM_FP_B32, B32V(0x7F800001)), B64V(0x7FF0000020000000)),
          "widen: binary32 sNaN to binary64");
    CHECK(same(uam_fp_widen(UAM_FP_X80, UAM_FP_B32, B32V(0x7F800001)), X80V(0x7FFF, 0x8000010000000000)),
          "widen: binary32 sNaN to x80");
    CHECK(same(uam_fp_widen(UAM_FP_B64, UAM_FP_B32, B32V(0x00000001)), B64V(0x36A0000000000000)),
          "widen: a binary32 subnormal becomes normal");

    /* Flags accumulate; unused input bits are ignored. */
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    c.flags = UAM_FP_INEXACT;
    SPOT("flags accumulate", uam_fp_add(&c, UAM_FP_B64, UAM_FP_B64, one64, one64), two64, c,
         UAM_FP_INEXACT);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("unused bits ignored", uam_fp_add(&c, UAM_FP_B32, UAM_FP_B32,
         uam_fp_x80(0x1234, UINT64_C(0xDEADBEEF3F800000)), one32), B32V(0x40000000), c, 0);

    /* Zeros and the exact operations of IEEE 754 6.3 and 7. */
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("sqrt(-0) = -0", uam_fp_sqrt(&c, UAM_FP_B64, UAM_FP_B64, B64V(0x8000000000000000)),
         B64V(0x8000000000000000), c, 0);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("sqrt(-1) invalid", uam_fp_sqrt(&c, UAM_FP_B64, UAM_FP_B64, B64V(0xBFF0000000000000)),
         B64V(0x7FF8000000000000), c, INV(UAM_FP_INV_SQRT));
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("sqrt(2)", uam_fp_sqrt(&c, UAM_FP_B64, UAM_FP_B64, two64), B64V(0x3FF6A09E667F3BCD), c, IUR);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("1 / 0 = inf, divide by zero", uam_fp_div(&c, UAM_FP_B64, UAM_FP_B64, one64, B64V(0)),
         B64V(0x7FF0000000000000), c, UAM_FP_DIVZERO);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("inf / 0 raises nothing", uam_fp_div(&c, UAM_FP_B64, UAM_FP_B64, B64V(0x7FF0000000000000),
         B64V(0x8000000000000000)), B64V(0xFFF0000000000000), c, 0);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("0 / 0", uam_fp_div(&c, UAM_FP_B64, UAM_FP_B64, B64V(0), B64V(0)),
         B64V(0x7FF8000000000000), c, INV(UAM_FP_INV_ZDZ));
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("inf / inf", uam_fp_div(&c, UAM_FP_B64, UAM_FP_B64, B64V(0x7FF0000000000000),
         B64V(0x7FF0000000000000)), B64V(0x7FF8000000000000), c, INV(UAM_FP_INV_IDI));
    c = ctx(&uam_fp_ppc, UAM_FP_RUP);
    SPOT("1 / 3 rounded up", uam_fp_div(&c, UAM_FP_B64, UAM_FP_B64, one64, B64V(0x4008000000000000)),
         B64V(0x3FD5555555555556), c, IUR);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("x + (-x) = +0", uam_fp_add(&c, UAM_FP_B64, UAM_FP_B64, one64, B64V(0xBFF0000000000000)),
         B64V(0), c, 0);
    c = ctx(&uam_fp_ppc, UAM_FP_RDN);
    SPOT("x + (-x) = -0 rounding down", uam_fp_add(&c, UAM_FP_B32, UAM_FP_B64, one64,
         B64V(0xBFF0000000000000)), B32V(0x80000000), c, 0);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("-0 + -0 = -0", uam_fp_add(&c, UAM_FP_B64, UAM_FP_B64, B64V(0x8000000000000000),
         B64V(0x8000000000000000)), B64V(0x8000000000000000), c, 0);
    c = ctx(&uam_fp_ppc, UAM_FP_RDN);
    SPOT("fused 1 * 1 - 1 = -0 rounding down", uam_fp_fma(&c, UAM_FP_B32, UAM_FP_B32, one32, one32,
         B32V(0xBF800000), 0), B32V(0x80000000), c, 0);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("NEG_RESULT negates a zero", uam_fp_fma(&c, UAM_FP_B32, UAM_FP_B32, one32, one32, one32,
         UAM_FP_NEG_ADDEND | UAM_FP_NEG_RESULT), B32V(0x80000000), c, 0);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("no fused multiply-add on x80", uam_fp_fma(&c, UAM_FP_X80, UAM_FP_X80, one80, one80, one80, 0),
         X80V(0xFFFF, 0xC000000000000000), c, INV(UAM_FP_INV_UNSUP));
    c = ctx(&uam_fp_xtensa, UAM_FP_RNE);
    SPOT("fma_scaled: (1 * 1 + 0) * 2^-200 underflows", uam_fp_fma_scaled(&c, UAM_FP_B32, UAM_FP_B32,
         one32, one32, B32V(0), 0, -200), B32V(0), c,
         UAM_FP_TINY | UAM_FP_UNDERFLOW | UAM_FP_INEXACT);
    c = ctx(&uam_fp_xtensa, UAM_FP_RNE);
    SPOT("fma_scaled: an exponent outside binary32 brought back", uam_fp_fma_scaled(&c, UAM_FP_B32,
         UAM_FP_B32, B32V(0x7F000000), B32V(0x7F000000), B32V(0), 0, -254), one32, c, 0);

    /* Conversions to and from integers. */
    uint64_t v;
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    v = uam_fp_to_int(&c, UAM_FP_B64, B64V(0x41DFFFFFFFE00000), 32, true, UAM_FP_RNE, 0);
    CHECK(v == 0x7FFFFFFF && c.flags == INV(UAM_FP_INV_CVI), "to_int 2^31 - 0.5: out of range");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    v = uam_fp_to_int(&c, UAM_FP_B64, B64V(0x41DFFFFFFFE00000), 32, true, UAM_FP_RTZ, 0);
    CHECK(v == 0x7FFFFFFF && c.flags == UAM_FP_INEXACT, "to_int 2^31 - 0.5 toward zero");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    v = uam_fp_to_int(&c, UAM_FP_B64, B64V(0xC1E0000000100000), 32, true, UAM_FP_RNE, 0);
    CHECK(v == UINT64_C(0xFFFFFFFF80000000) && c.flags == UAM_FP_INEXACT,
          "to_int -2^31 - 0.5: ties to even, in range");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    v = uam_fp_to_int(&c, UAM_FP_B64, B64V(0xFFF0000000000000), 32, true, UAM_FP_RNE, 0);
    CHECK(v == UINT64_C(0xFFFFFFFF80000000) && c.flags == INV(UAM_FP_INV_CVI), "to_int -inf");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    v = uam_fp_to_int(&c, UAM_FP_B64, B64V(0x7FF0000000000001), 32, true, UAM_FP_RNE, 0);
    CHECK(v == 0x7FFFFFFF && c.flags == INV(UAM_FP_INV_CVI | UAM_FP_INV_SNAN), "to_int sNaN");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    v = uam_fp_to_int(&c, UAM_FP_B64, B64V(0xBFD3333333333333), 32, false, UAM_FP_RTZ, 0);
    CHECK(v == 0 && c.flags == UAM_FP_INEXACT, "to_int unsigned -0.3 toward zero: 0, in range");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    v = uam_fp_to_int(&c, UAM_FP_B64, B64V(0xBFD3333333333333), 32, false, UAM_FP_RDN, 0);
    CHECK(v == 0 && c.flags == INV(UAM_FP_INV_CVI), "to_int unsigned -0.3 down: out of range");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    v = uam_fp_to_int(&c, UAM_FP_B64, B64V(0x4004000000000000), 32, true, UAM_FP_RUP, 0);
    CHECK(v == 3 && c.flags == IUR, "to_int 2.5 upward");
    c = ctx(&uam_fp_xtensa, UAM_FP_RNE);
    v = uam_fp_to_int(&c, UAM_FP_B32, B32V(0x3FC00000), 32, false, UAM_FP_RTZ, 4);
    CHECK(v == 24 && c.flags == 0, "to_int 1.5 * 2^4 (Xtensa UTRUNC.S with t = 4)");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("from_int signed 0x80000000", uam_fp_from_int(&c, UAM_FP_B32, 0x80000000u, 32, true, 0),
         B32V(0xCF000000), c, 0);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("from_int 2^64 - 1 to binary32", uam_fp_from_int(&c, UAM_FP_B32, ~UINT64_C(0), 64, false, 0),
         B32V(0x5F800000), c, IUR);
    c = ctx(&uam_fp_xtensa, UAM_FP_RNE);
    SPOT("from_int 1 * 2^-3 (Xtensa FLOAT.S with t = 3)", uam_fp_from_int(&c, UAM_FP_B32, 1, 32, true, -3),
         B32V(0x3E000000), c, 0);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("make: the smallest negative subnormal", uam_fp_make(&c, UAM_FP_B32, true, 1, -149),
         B32V(0x80000001), c, UAM_FP_TINY);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("make: 1.5 * 2^-149 ties to even", uam_fp_make(&c, UAM_FP_B32, false, 3, -150),
         B32V(0x00000002), c, IUR | UAM_FP_TINY | UAM_FP_UNDERFLOW);
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    SPOT("convert 1e300 to binary32 overflows", uam_fp_convert(&c, UAM_FP_B32, UAM_FP_B64,
         B64V(0x7E37E43C8800759C)), B32V(0x7F800000), c, UAM_FP_OVERFLOW | IUR);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("convert an x80 sNaN to binary64: quieted", uam_fp_convert(&c, UAM_FP_B64, UAM_FP_X80,
         X80V(0x7FFF, 0x8000000000000001)), B64V(0x7FF8000000000000), c, INV(UAM_FP_INV_SNAN));

    /* Compare and min/max. */
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    CHECK(uam_fp_compare(&c, UAM_FP_B64, B64V(0x8000000000000000), B64V(0), true) == UAM_FP_EQ
          && c.flags == 0, "compare -0 == +0");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    CHECK(uam_fp_compare(&c, UAM_FP_B64, B64V(0x7FF8000000000000), one64, false) == UAM_FP_UN
          && c.flags == 0, "quiet compare with a qNaN raises nothing");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    CHECK(uam_fp_compare(&c, UAM_FP_B64, B64V(0x7FF8000000000000), one64, true) == UAM_FP_UN
          && c.flags == INV(UAM_FP_INV_CMP), "signalling compare with a qNaN: VXVC");
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    CHECK(uam_fp_compare(&c, UAM_FP_B64, B64V(0x7FF0000000000001), one64, false) == UAM_FP_UN
          && c.flags == INV(UAM_FP_INV_SNAN), "quiet compare with an sNaN: VXSNAN only");
    c = ctx(&uam_fp_sse, UAM_FP_RNE);
    SPOT("MINSS: a NaN gives the second operand", uam_fp_minmax(&c, UAM_FP_B32, B32V(0x7FC00000),
         one32, UAM_FP_MIN_X86), one32, c, INV(UAM_FP_INV_CMP));
    c = ctx(&uam_fp_sse, UAM_FP_RNE);
    SPOT("MINSS: a signalling second operand unchanged", uam_fp_minmax(&c, UAM_FP_B32, one32,
         B32V(0x7F800001), UAM_FP_MIN_X86), B32V(0x7F800001), c, INV(UAM_FP_INV_CMP | UAM_FP_INV_SNAN));
    c = ctx(&uam_fp_sse, UAM_FP_RNE);
    SPOT("MAXSS: two zeros give the second", uam_fp_minmax(&c, UAM_FP_B32, B32V(0),
         B32V(0x80000000), UAM_FP_MAX_X86), B32V(0x80000000), c, 0);
    c = ctx(&uam_fp_sse, UAM_FP_RNE);
    c.daz = 1;
    SPOT("MINSS under DAZ: the subnormal read as zero, no DENORMAL", uam_fp_minmax(&c, UAM_FP_B32,
         B32V(0x00000001), one32, UAM_FP_MIN_X86), B32V(0), c, 0);

    /* Denormal operands, and the rule sets' denormal rules (uam_fp_arch.den). */
    c = ctx(&uam_fp_ppc, UAM_FP_RNE);
    c.daz = 1;
    SPOT("DAZ: a subnormal operand is a zero, DENORMAL raised (DEN_ANY)", uam_fp_add(&c, UAM_FP_B64,
         UAM_FP_B64, B64V(0x0000000000000001), B64V(0)), B64V(0), c, UAM_FP_DENORMAL);
    c = ctx(&uam_fp_sse, UAM_FP_RNE);
    c.daz = 1;
    SPOT("DAZ: a subnormal operand is a zero, no DENORMAL (DEN_YIELD)", uam_fp_add(&c, UAM_FP_B64,
         UAM_FP_B64, B64V(0x0000000000000001), B64V(0)), B64V(0), c, 0);
    c = ctx(&uam_fp_sse, UAM_FP_RNE);
    SPOT("a subnormal operand raises DENORMAL", uam_fp_add(&c, UAM_FP_B64, UAM_FP_B64,
         B64V(0x0000000000000001), one64), one64, c, UAM_FP_DENORMAL | UAM_FP_INEXACT);
    {
        const uam_fpv sub32 = B32V(0x00000001), qnan32 = B32V(0x7FC00000);
        const uam_fpv sub64 = B64V(0x0000000000000001), zero64 = B64V(0);
        const uam_fp_arch *const any[4] = { &uam_fp_mips, &uam_fp_ppc, &uam_fp_xtensa, &uam_fp_x87 };
        for (unsigned k = 0; k < 4; k++)
            CHECK(any[k]->den == UAM_FP_DEN_ANY, "%s: DEN_ANY", any[k]->name);
        CHECK(uam_fp_sse.den == UAM_FP_DEN_YIELD, "sse: DEN_YIELD");
        /* a NaN operand takes it away; under DEN_ANY it stays */
        c = ctx(&uam_fp_sse, UAM_FP_RNE);
        SPOT("DEN_YIELD: a NaN operand first", uam_fp_add(&c, UAM_FP_B32, UAM_FP_B32, sub32, qnan32),
             B32V(0x7FC00000), c, 0);
        c = ctx(&uam_fp_ppc, UAM_FP_RNE);
        SPOT("DEN_ANY: with a NaN operand", uam_fp_add(&c, UAM_FP_B32, UAM_FP_B32, sub32, qnan32),
             B32V(0x7FC00000), c, UAM_FP_DENORMAL);
        /* so do an invalid operation and a division by zero */
        c = ctx(&uam_fp_sse, UAM_FP_RNE);
        SPOT("DEN_YIELD: the square root of a negative subnormal is invalid", uam_fp_sqrt(&c,
             UAM_FP_B64, UAM_FP_B64, B64V(0x8000000000000001)), B64V(0xFFF8000000000000), c,
             INV(UAM_FP_INV_SQRT));
        c = ctx(&uam_fp_sse, UAM_FP_RNE);
        SPOT("DEN_YIELD: a subnormal over zero divides by zero", uam_fp_div(&c, UAM_FP_B64,
             UAM_FP_B64, sub64, zero64), B64V(0x7FF0000000000000), c, UAM_FP_DIVZERO);
        c = ctx(&uam_fp_x87, UAM_FP_RNE);
        SPOT("DEN_ANY: a subnormal over zero", uam_fp_div(&c, UAM_FP_B64, UAM_FP_B64, sub64,
             zero64), B64V(0x7FF0000000000000), c, UAM_FP_DIVZERO | UAM_FP_DENORMAL);
        /* a conversion to an integer never reports it */
        c = ctx(&uam_fp_sse, UAM_FP_RNE);
        CHECK(uam_fp_to_int(&c, UAM_FP_B32, sub32, 32, true, UAM_FP_RNE, 0) == 0
              && c.flags == UAM_FP_INEXACT, "DEN_YIELD: to an integer, no DENORMAL");
        c = ctx(&uam_fp_ppc, UAM_FP_RNE);
        CHECK(uam_fp_to_int(&c, UAM_FP_B32, sub32, 32, true, UAM_FP_RNE, 0) == 0
              && c.flags == (UAM_FP_INEXACT | UAM_FP_DENORMAL), "DEN_ANY: to an integer");
        /* compares: an unordered one takes it away, an ordered one keeps it */
        c = ctx(&uam_fp_sse, UAM_FP_RNE);
        CHECK(uam_fp_compare(&c, UAM_FP_B32, sub32, qnan32, false) == UAM_FP_UN && c.flags == 0,
              "DEN_YIELD: an unordered compare");
        c = ctx(&uam_fp_sse, UAM_FP_RNE);
        CHECK(uam_fp_compare(&c, UAM_FP_B32, sub32, one32, false) == UAM_FP_LT
              && c.flags == UAM_FP_DENORMAL, "DEN_YIELD: an ordered compare");
        c = ctx(&uam_fp_xtensa, UAM_FP_RNE);
        CHECK(uam_fp_compare(&c, UAM_FP_B32, sub32, qnan32, false) == UAM_FP_UN
              && c.flags == UAM_FP_DENORMAL, "DEN_ANY: an unordered compare");
        /* the rule is per operation: what the word held stays, a later operation's own
         * DENORMAL is still dropped */
        c = ctx(&uam_fp_sse, UAM_FP_RNE);
        c.flags = UAM_FP_DENORMAL | UAM_FP_INEXACT;
        SPOT("DEN_YIELD: the word's DENORMAL stays", uam_fp_add(&c, UAM_FP_B32, UAM_FP_B32, sub32,
             qnan32), B32V(0x7FC00000), c, UAM_FP_DENORMAL | UAM_FP_INEXACT);
        c = ctx(&uam_fp_sse, UAM_FP_RNE);
        (void)uam_fp_add(&c, UAM_FP_B32, UAM_FP_B32, sub32, qnan32);
        (void)uam_fp_mul(&c, UAM_FP_B32, UAM_FP_B32, one32, one32);
        CHECK(c.flags == 0, "DEN_YIELD: two operations, no DENORMAL");
        /* the word's INVALID and DIVZERO are not this operation's: its DENORMAL stays */
        c = ctx(&uam_fp_sse, UAM_FP_RNE);
        c.flags = UAM_FP_INVALID | UAM_FP_DIVZERO;
        SPOT("DEN_YIELD: the word's INVALID and DIVZERO", uam_fp_mul(&c, UAM_FP_B64, UAM_FP_B64,
             sub64, sub64), B64V(0), c,
             UAM_FP_INVALID | UAM_FP_DIVZERO | UAM_FP_DENORMAL | UAM_FP_UNDERFLOW
             | UAM_FP_INEXACT | UAM_FP_TINY);
        c = ctx(&uam_fp_sse, UAM_FP_RNE);
        c.flags = UAM_FP_INVALID | UAM_FP_DENORMAL;
        SPOT("DEN_YIELD: the word's flags after an invalid operation", uam_fp_sqrt(&c,
             UAM_FP_B64, UAM_FP_B64, B64V(0x8000000000000001)), B64V(0xFFF8000000000000), c,
             UAM_FP_DENORMAL | INV(UAM_FP_INV_SQRT));
    }

    /* Integral values, scaling, exponent, significand. */
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("round_int 2.5 to even", uam_fp_round_int(&c, UAM_FP_B64, B64V(0x4004000000000000), true),
         two64, c, UAM_FP_INEXACT);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("round_int without inexact", uam_fp_round_int(&c, UAM_FP_B64, B64V(0x4004000000000000), false),
         two64, c, 0);
    c = ctx(&uam_fp_x87, UAM_FP_RMM);
    SPOT("round_int 2.5 ties away", uam_fp_round_int(&c, UAM_FP_B64, B64V(0x4004000000000000), true),
         B64V(0x4008000000000000), c, IUR);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("round_int -0.5 keeps the sign", uam_fp_round_int(&c, UAM_FP_B64, B64V(0xBFE0000000000000), true),
         B64V(0x8000000000000000), c, UAM_FP_INEXACT);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("scaleb 1 by 2000 overflows", uam_fp_scaleb(&c, UAM_FP_B64, one64, 2000),
         B64V(0x7FF0000000000000), c, UAM_FP_OVERFLOW | IUR);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("logb(0) = -inf, divide by zero", uam_fp_logb(&c, UAM_FP_B64, B64V(0)),
         B64V(0xFFF0000000000000), c, UAM_FP_DIVZERO);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("logb of the smallest subnormal: -1074", uam_fp_logb(&c, UAM_FP_B64, B64V(1)),
         B64V(0xC090C80000000000), c, UAM_FP_DENORMAL);
    c = ctx(&uam_fp_x87, UAM_FP_RNE);
    SPOT("significand(-6) = -1.5", uam_fp_significand(&c, UAM_FP_B64, B64V(0xC018000000000000)),
         B64V(0xBFF8000000000000), c, 0);
}

/* ---- 3. the vectors ------------------------------------------------------------------ */

enum { OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_SQRT, OP_FMA, OP_FMAS, OP_REM, OP_RINT, OP_SCALEB,
       OP_LOGB, OP_SIG, OP_CVT, OP_WIDEN, OP_TOI, OP_FROMI, OP_MAKE, OP_CMP, OP_MINMAX,
       OP_CLASS, OP_QUIET, OP_E2M1, OP_YL2X, OP_YL2XP1, OP_ATAN2, OP_TAN, OP_SIN, OP_COS,
       N_OPS };
static const char *const op_names[N_OPS] = {
    "add", "sub", "mul", "div", "sqrt", "fma", "fmas", "rem", "rint", "scaleb", "logb", "sig",
    "cvt", "widen", "toi", "fromi", "make", "cmp", "minmax", "class", "quiet",
    "e2m1", "yl2x", "yl2xp1", "atan2", "tan", "sin", "cos",
};
#define OP_FIRST_ELEM OP_E2M1
static const char *const fmt_names[3] = { "b32", "b64", "x80" };
static const char *const rm_names[5] = { "rne", "rtz", "rup", "rdn", "rmm" };
static const uam_fp_arch *const archs[5] = {
    &uam_fp_mips, &uam_fp_ppc, &uam_fp_xtensa, &uam_fp_sse, &uam_fp_x87,
};
static const char *const flag_names[19] = {
    "INVALID", "DIVZERO", "OVERFLOW", "UNDERFLOW", "INEXACT", "TINY", "ROUNDED_UP", "DENORMAL",
    "INV_SNAN", "INV_ISI", "INV_IMZ", "INV_ZDZ", "INV_IDI", "INV_SQRT", "INV_CVI", "INV_CMP",
    "INV_UNSUP", "INV_REM", "INV_DOMAIN",
};

static int lookup(const char *const *names, unsigned n, const char *s)
{
    for (unsigned k = 0; k < n; k++)
        if (!strcmp(names[k], s))
            return (int)k;
    return -1;
}

static bool parse_value(const char *s, uam_fpv *v)
{
    if (strlen(s) != 20)
        return false;
    char se[5], m[17];
    memcpy(se, s, 4);
    se[4] = 0;
    memcpy(m, s + 4, 16);
    m[16] = 0;
    char *end;
    v->se = (uint16_t)strtoul(se, &end, 16);
    if (*end)
        return false;
    v->m = strtoull(m, &end, 16);
    return !*end;
}

static void mix(uint64_t *h, uint64_t v)   /* FNV-1a over the eight bytes */
{
    for (unsigned k = 0; k < 8; k++) {
        *h ^= (v >> (8 * k)) & 0xFF;
        *h *= UINT64_C(0x100000001B3);
    }
}

static void print_flags(FILE *f, uint32_t x)
{
    for (unsigned k = 0; k < 19; k++)
        if (x & (1u << k))
            fprintf(f, " %s", flag_names[k]);
}

static unsigned long n_vectors;
static uint64_t digest = UINT64_C(0xCBF29CE484222325);

/* The elementary functions' results are not correctly rounded, so the check above accepts
 * either neighbour of the exact value; their exact bits and flags are pinned here instead,
 * so a change of any one result is seen (and two hosts are seen to agree). Rewritten by
 * hand, with the reason, when the functions or their vectors change. */
#define ELEM_DIGEST UINT64_C(0xB31712006B0E8DFD)
static unsigned long n_elem, n_inexact[7], n_alt[7];
static uint64_t elem_digest = UINT64_C(0xCBF29CE484222325);

static void check_vectors(const char *path)
{
    FILE *fp = fopen(path, "r");
    CHECK(fp != NULL, "open %s", path);
    if (!fp)
        return;
    static char line[512];
    unsigned long declared = 0, lineno = 0, mismatches = 0;
    unsigned long per_op[N_OPS] = { 0 };
    if (!fgets(line, sizeof line, fp) || sscanf(line, "# fp vectors 1 %lu", &declared) != 1) {
        CHECK(0, "%s: no count line", path);
        fclose(fp);
        return;
    }
    lineno = 1;
    while (fgets(line, sizeof line, fp)) {
        lineno++;
        if (line[0] == '#' || line[0] == '\n')
            continue;
        char op[16], rfs[8], fs[8], as[16], rms[8], A[32], B[32], D[32], R[32];
        unsigned prec, ftz, daz, wrap, flags, x0, x1, altflags = 0;
        unsigned long long arg0, arg1;
        int end = 0;
        char ALT[32];
        if (sscanf(line, "%15s %7s %7s %15s %7s %u %u %u %u %llx %llx %31s %31s %31s -> %31s %x %x %x%n",
                   op, rfs, fs, as, rms, &prec, &ftz, &daz, &wrap, &arg0, &arg1, A, B, D, R,
                   &flags, &x0, &x1, &end) != 18) {
            CHECK(0, "line %lu: malformed", lineno);
            continue;
        }
        int o = lookup(op_names, N_OPS, op), rf = lookup(fmt_names, 3, rfs);
        int f = lookup(fmt_names, 3, fs), rm = lookup(rm_names, 5, rms), ai = -1;
        for (unsigned k = 0; k < 5; k++)
            if (!strcmp(archs[k]->name, as))
                ai = (int)k;
        uam_fpv a, b, d, want;
        if (o < 0 || rf < 0 || f < 0 || rm < 0 || ai < 0 || !parse_value(A, &a)
            || !parse_value(B, &b) || !parse_value(D, &d) || !parse_value(R, &want)) {
            CHECK(0, "line %lu: unknown field", lineno);
            continue;
        }
        /* an elementary function: X0 1 when the other neighbour of the exact value follows,
         * with its flags (ALT ALTFLAGS); X1 the out-of-range flag */
        const bool elem = o >= OP_FIRST_ELEM;
        uam_fpv alt = { 0, 0 };
        if (elem && x0 && (sscanf(line + end, " %31s %x", ALT, &altflags) != 2
                           || !parse_value(ALT, &alt))) {
            CHECK(0, "line %lu: no ALT", lineno);
            continue;
        }
        uam_fp_ctx c = uam_fp_ctx_make(archs[ai], (unsigned)rm);
        c.prec = (uint8_t)prec;
        c.ftz = (uint8_t)ftz;
        c.daz = (uint8_t)daz;
        c.wrap = (uint8_t)wrap;
        const uam_fp_fmt RF = (uam_fp_fmt)rf, F = (uam_fp_fmt)f;
        uam_fpv got = { 0, 0 };
        unsigned gq = 0;
        bool gp = false;
        switch (o) {
        case OP_ADD:    got = uam_fp_add(&c, RF, F, a, b); break;
        case OP_SUB:    got = uam_fp_sub(&c, RF, F, a, b); break;
        case OP_MUL:    got = uam_fp_mul(&c, RF, F, a, b); break;
        case OP_DIV:    got = uam_fp_div(&c, RF, F, a, b); break;
        case OP_SQRT:   got = uam_fp_sqrt(&c, RF, F, a); break;
        case OP_FMA:    got = uam_fp_fma(&c, RF, F, a, b, d, (unsigned)arg0); break;
        case OP_FMAS:   got = uam_fp_fma_scaled(&c, RF, F, a, b, d, (unsigned)arg0, (int32_t)arg1); break;
        case OP_REM:    got = uam_fp_rem(&c, F, a, b, (unsigned)arg0, (unsigned)arg1, &gq, &gp); break;
        case OP_RINT:   got = uam_fp_round_int(&c, F, a, arg0 != 0); break;
        case OP_SCALEB: got = uam_fp_scaleb(&c, F, a, (int64_t)arg0); break;
        case OP_LOGB:   got = uam_fp_logb(&c, F, a); break;
        case OP_SIG:    got = uam_fp_significand(&c, F, a); break;
        case OP_CVT:    got = uam_fp_convert(&c, RF, F, a); break;
        case OP_WIDEN:  got = uam_fp_widen(RF, F, a); break;
        case OP_TOI:
            got.m = uam_fp_to_int(&c, F, a, (unsigned)(arg0 & 0xFF), (arg0 >> 8) & 1,
                                  (uint8_t)rm, (int)(int64_t)arg1);
            break;
        case OP_FROMI:
            got = uam_fp_from_int(&c, RF, a.m, (unsigned)(arg0 & 0xFF), (arg0 >> 8) & 1,
                                  (int)(int64_t)arg1);
            break;
        case OP_MAKE:   got = uam_fp_make(&c, RF, arg0 != 0, a.m, (int32_t)(int64_t)arg1); break;
        case OP_CMP:    got.m = (uint64_t)uam_fp_compare(&c, F, a, b, arg0 != 0); break;
        case OP_MINMAX: got = uam_fp_minmax(&c, F, a, b, (unsigned)arg0); break;
        case OP_CLASS:  got.m = uam_fp_class(archs[ai], F, a); break;
        case OP_QUIET:  got = uam_fp_quiet(archs[ai], F, a); break;
        case OP_E2M1:   got = uam_fp_x80_exp2m1(&c, a); break;
        case OP_YL2X:   got = uam_fp_x80_ylog2x(&c, a, b); break;
        case OP_YL2XP1: got = uam_fp_x80_ylog2xp1(&c, a, b); break;
        case OP_ATAN2:  got = uam_fp_x80_atan2(&c, a, b); break;
        case OP_TAN:    got = uam_fp_x80_tan(&c, a, &gp); break;
        case OP_SIN:    uam_fp_x80_sincos(&c, a, &got, NULL, &gp); break;
        case OP_COS:    uam_fp_x80_sincos(&c, a, NULL, &got, &gp); break;
        default: break;
        }
        n_vectors++;
        if (elem) {
            n_elem++;
            mix(&elem_digest, got.se);
            mix(&elem_digest, got.m);
            mix(&elem_digest, c.flags);
            mix(&elem_digest, gp);
        }
        mix(&digest, got.se);
        mix(&digest, got.m);
        mix(&digest, c.flags);
        mix(&digest, gq);
        mix(&digest, gp);
        bool ok;
        if (elem) {
            /* R with its flags, or ALT with its: an error below one unit in the last place */
            const bool is_r = same(got, want) && c.flags == flags;
            const bool is_alt = x0 && same(got, alt) && c.flags == altflags;
            ok = (is_r || is_alt) && gp == (x1 != 0);
            if (x0 && ok) {
                n_inexact[o - OP_FIRST_ELEM]++;
                n_alt[o - OP_FIRST_ELEM] += is_alt && !is_r;
            }
        } else {
            ok = same(got, want) && c.flags == flags && gq == x0 && gp == (x1 != 0);
        }
        n_checks++;
        if (!ok) {
            n_failed++;
            mismatches++;
            per_op[o]++;
            if (mismatches <= 20) {
                fprintf(stderr, "MISMATCH line %lu: %s rf %s f %s arch %s rm %s prec %u ftz %u "
                        "daz %u wrap %u args %llx %llx\n  a %s b %s d %s\n"
                        "  want %s flags %08x x %x %x\n  got  %04x%016" PRIx64 " flags %08x x %x %d\n",
                        lineno, op, rfs, fs, as, rms, prec, ftz, daz, wrap, arg0, arg1, A, B, D,
                        R, flags, x0, x1, got.se, got.m, c.flags, gq, gp);
                if (c.flags != flags) {
                    fprintf(stderr, "  flags missing:");
                    print_flags(stderr, flags & ~c.flags);
                    fprintf(stderr, "; extra:");
                    print_flags(stderr, c.flags & ~flags);
                    fputc('\n', stderr);
                }
            }
        }
    }
    fclose(fp);
    CHECK(n_vectors == declared, "%lu vectors read, the file declares %lu", n_vectors, declared);
    if (mismatches) {
        fprintf(stderr, "mismatches per operation:");
        for (unsigned k = 0; k < N_OPS; k++)
            if (per_op[k])
                fprintf(stderr, " %s %lu", op_names[k], per_op[k]);
        fputc('\n', stderr);
    }
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s VECTORS\n", argv[0]);
        return 2;
    }
    check_helpers();
    check_spots();
    check_vectors(argv[1]);
    if (n_elem) {
        CHECK(elem_digest == ELEM_DIGEST, "elementary functions: digest 0x%016llx, pinned "
              "0x%016llx", (unsigned long long)elem_digest, (unsigned long long)ELEM_DIGEST);
        printf("test_fp: elementary functions: %lu vectors, digest 0x%016llx; inexact results "
               "one unit from the correctly rounded one:", n_elem,
               (unsigned long long)elem_digest);
        for (unsigned k = 0; k < 7; k++)
            printf(" %s %lu/%lu", op_names[OP_FIRST_ELEM + k], n_alt[k], n_inexact[k]);
        printf("\n");
    }
    printf("test_fp: %lu vectors, %d checks, %d failed, digest 0x%016llx\n", n_vectors,
           n_checks, n_failed, (unsigned long long)digest);
    return n_failed ? 1 : 0;
}
