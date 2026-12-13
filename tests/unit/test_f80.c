/*
 * test_f80.c - The x87 80-bit format on the software float core (uam/fp.h, the x87's rules
 * uam_fp_x87, nearest at 64 bits): the operations the x87 model (isa/x86/x86_x87.c) computes
 * with.
 *
 * On an x86-64 host every operation is checked bit for bit against the host's x87
 * (long double arithmetic, and the instructions themselves where C has no equivalent),
 * over special values and a random stream of operands of every class. On every host,
 * a digest of the results over a fixed stream must equal the one recorded from an
 * x86-64 host: the software gives the same answers everywhere.
 *
 *   test_f80 [N]   N random operand pairs (default 200000)
 */
#include <float.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/fp.h"

#include "../../isa/x86/x86.h"   /* the long double bridge of the transcendentals */

static unsigned checks, failures;

/* ---- the operations, on the core: nearest, 64 bits, the x87's rules ---------------- */

#define X80 UAM_FP_X80
#define INDEFINITE (uam_fp_x87.dnan[X80])

static uam_fp_ctx ctx(unsigned rm) { return uam_fp_ctx_make(&uam_fp_x87, rm); }
/* FCW.RC as the core's rounding mode */
static const uint8_t rc_mode[4] = { UAM_FP_RNE, UAM_FP_RDN, UAM_FP_RUP, UAM_FP_RTZ };

static unsigned f80_kind(uam_fpv a) { return uam_fp_class(&uam_fp_x87, X80, a) & UAM_FP_C_KIND; }
static uam_fpv f80_neg(uam_fpv a) { return uam_fp_neg(X80, a); }
static uam_fpv f80_add(uam_fpv a, uam_fpv b) { uam_fp_ctx c = ctx(UAM_FP_RNE); return uam_fp_add(&c, X80, X80, a, b); }
static uam_fpv f80_sub(uam_fpv a, uam_fpv b) { uam_fp_ctx c = ctx(UAM_FP_RNE); return uam_fp_sub(&c, X80, X80, a, b); }
static uam_fpv f80_mul(uam_fpv a, uam_fpv b) { uam_fp_ctx c = ctx(UAM_FP_RNE); return uam_fp_mul(&c, X80, X80, a, b); }
static uam_fpv f80_div(uam_fpv a, uam_fpv b) { uam_fp_ctx c = ctx(UAM_FP_RNE); return uam_fp_div(&c, X80, X80, a, b); }
static uam_fpv f80_sqrt(uam_fpv a) { uam_fp_ctx c = ctx(UAM_FP_RNE); return uam_fp_sqrt(&c, X80, X80, a); }

/* -1, 0, 1; 2: unordered */
static int f80_cmp(uam_fpv a, uam_fpv b)
{
    uam_fp_ctx c = ctx(UAM_FP_RNE);
    const int r = uam_fp_compare(&c, X80, a, b, false);
    return r == UAM_FP_UN ? 2 : r == UAM_FP_LT ? -1 : r == UAM_FP_EQ ? 0 : 1;
}

/* m32fp and m64fp loads: exact, a signalling NaN quieted */
static uam_fpv f80_from_f32(uint32_t bits)
{
    return uam_fp_quiet(&uam_fp_x87, X80, uam_fp_widen(X80, UAM_FP_B32, uam_fp_b32(bits)));
}
static uam_fpv f80_from_f64(uint64_t bits)
{
    return uam_fp_quiet(&uam_fp_x87, X80, uam_fp_widen(X80, UAM_FP_B64, uam_fp_b64(bits)));
}
static uint32_t f80_to_f32(uam_fpv a) { uam_fp_ctx c = ctx(UAM_FP_RNE); return (uint32_t)uam_fp_convert(&c, UAM_FP_B32, X80, a).m; }
static uint64_t f80_to_f64(uam_fpv a) { uam_fp_ctx c = ctx(UAM_FP_RNE); return uam_fp_convert(&c, UAM_FP_B64, X80, a).m; }

/* FRNDINT under FCW.RC */
static uam_fpv f80_round(uam_fpv a, unsigned rc, bool *inexact)
{
    uam_fp_ctx c = ctx(rc_mode[rc & 3]);
    const uam_fpv r = uam_fp_round_int(&c, X80, a, true);
    *inexact = c.flags & UAM_FP_INEXACT;
    return r;
}

/* FISTP under FCW.RC: false if out of range (or not a number) */
static bool f80_to_int(uam_fpv a, unsigned rc, unsigned bits, int64_t *out, bool *inexact)
{
    uam_fp_ctx c = ctx(rc_mode[rc & 3]);
    *out = (int64_t)uam_fp_to_int(&c, X80, a, bits, true, rc_mode[rc & 3], 0);
    *inexact = c.flags & UAM_FP_INEXACT;
    return !(c.flags & UAM_FP_INVALID);
}

/* FPREM (truncated quotient) and FPREM1 (nearest), complete */
static uam_fpv f80_rem(uam_fpv a, uam_fpv b, bool ieee, unsigned *q)
{
    uam_fp_ctx c = ctx(UAM_FP_RNE);
    return uam_fp_rem(&c, X80, a, b, ieee ? UAM_FP_REM_NEAREST : UAM_FP_REM_TRUNC, 0, q, NULL);
}

/* FSCALE as the x87 model builds it on the core: a * 2^trunc(b) */
static uam_fpv f80_scale(uam_fpv a, uam_fpv b)
{
    uam_fp_ctx c = ctx(UAM_FP_RNE);
    const unsigned ka = f80_kind(a), kb = f80_kind(b);
    if (ka == UAM_FP_C_UNSUPPORTED || kb == UAM_FP_C_UNSUPPORTED || ka == UAM_FP_C_QNAN
        || ka == UAM_FP_C_SNAN || kb == UAM_FP_C_QNAN || kb == UAM_FP_C_SNAN)
        return uam_fp_add(&c, X80, X80, a, b);
    if (kb == UAM_FP_C_INF) {
        const bool neg = a.se >> 15;
        if (!(b.se >> 15))
            return ka == UAM_FP_C_ZERO ? INDEFINITE : ka == UAM_FP_C_INF ? a
                 : uam_fp_x80((uint16_t)(neg << 15 | 0x7FFF), UINT64_C(1) << 63);
        return ka == UAM_FP_C_INF ? INDEFINITE : uam_fp_x80((uint16_t)(neg << 15), 0);
    }
    if (ka == UAM_FP_C_ZERO || ka == UAM_FP_C_INF)
        return a;
    uam_fp_ctx t = ctx(UAM_FP_RTZ);
    return uam_fp_scaleb(&c, X80, a, (int64_t)uam_fp_to_int(&t, X80, b, 64, true, UAM_FP_RTZ, 0));
}


#define CHECK(c, ...) do { checks++; if (!(c)) { failures++; if (failures <= 40) { \
    printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while (0)

static uint64_t rng = 0x9E3779B97F4A7C15ull;
static uint64_t next(void)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return rng;
}

static uam_fpv mk(unsigned se, uint64_t m) { return uam_fp_x80((uint16_t)se, m); }
static bool same(uam_fpv a, uam_fpv b) { return a.m == b.m && a.se == b.se; }

/* An operand of a random class, biased toward the edges. */
static uam_fpv rand_f80(void)
{
    const uint64_t r = next(), m = next();
    const unsigned s = (r >> 60 & 1) << 15;
    switch (r & 15) {
    case 0:  return mk(s, 0);                                        /* zero */
    case 1:  return mk(s | 0x7FFF, 1ull << 63);                      /* infinity */
    case 2:  return mk(s | 0x7FFF, 1ull << 63 | 1ull << 62 | (m >> 2)); /* QNaN */
    case 3:  return mk(s | 0x7FFF, 1ull << 63 | ((m >> 2) | 1));     /* SNaN */
    case 4:  return mk(s, m >> (r >> 8 & 63));                       /* denormal */
    case 5:  return mk(s | (unsigned)(1 + (r >> 8 & 127)), m | 1ull << 63);        /* tiny */
    case 6:  return mk(s | (unsigned)(0x7FFE - (r >> 8 & 127)), m | 1ull << 63);   /* huge */
    case 7:  return mk(s | (unsigned)(r >> 8 & 0x7FFF), m & ~(1ull << 63));        /* unsupported */
    case 8:  return mk(s | 0x3FFF, (m | 1ull << 63) & ~0xFFFFull);   /* short significands */
    case 9:  return mk(s | (unsigned)(0x3FFF + (r >> 8 & 63)), 1ull << 63 | (m & 0xFF00000000000000ull));
    default: return mk(s | (unsigned)(0x3FFF - 40 + (r >> 8 & 127)), m | 1ull << 63);
    }
}

/* The digest of the software's results over the fixed stream. */
static uint64_t digest = 0xCBF29CE484222325ull;
static void mix(uint64_t v)
{
    for (unsigned i = 0; i < 8; i++) {
        digest ^= (uint8_t)(v >> (8 * i));
        digest *= 0x100000001B3ull;
    }
}
static void mixf(uam_fpv v) { mix(v.m); mix(v.se); }

#if defined(__x86_64__) && defined(__GNUC__) && LDBL_MANT_DIG == 64
#define HOST_X87 1
static long double ld(uam_fpv v) { long double r = 0; memcpy(&r, &v.m, 8); memcpy((char *)&r + 8, &v.se, 2); return r; }
static uam_fpv fx(long double v) { uam_fpv r; memcpy(&r.m, &v, 8); memcpy(&r.se, (char *)&v + 8, 2); return r; }

static void set_cw(unsigned short cw) { __asm__ volatile ("fldcw %0" : : "m"(cw)); }
#define CW(rc) ((unsigned short)(0x37F | (rc) << 10))

static long double hw_frndint(long double a, unsigned rc)
{
    long double r;
    set_cw(CW(rc));
    __asm__ ("frndint" : "=t"(r) : "0"(a));
    set_cw(CW(0));
    return r;
}
static long long hw_fistp(long double a, unsigned rc)
{
    long long r;
    set_cw(CW(rc));
    __asm__ ("fistpll %0" : "=m"(r) : "t"(a) : "st");
    set_cw(CW(0));
    return r;
}
static long double hw_fscale(long double a, long double b)
{
    long double r;
    __asm__ ("fscale" : "=t"(r) : "0"(a), "u"(b));
    return r;
}
/* one FPREM/FPREM1 step; *sw = the status word after it */
static long double hw_fprem(long double a, long double b, bool ieee, unsigned short *sw)
{
    long double r;
    if (ieee)
        __asm__ ("fprem1; fnstsw %%ax" : "=t"(r), "=a"(*sw) : "0"(a), "u"(b));
    else
        __asm__ ("fprem; fnstsw %%ax" : "=t"(r), "=a"(*sw) : "0"(a), "u"(b));
    return r;
}
#define HW_CONST(insn) ({ long double r_; __asm__ (insn : "=t"(r_)); r_; })

static const char *hex(uam_fpv v)
{
    static char buf[4][32];
    static unsigned k;
    char *b = buf[k++ & 3];
    snprintf(b, 32, "%04x:%016llx", v.se, (unsigned long long)v.m);
    return b;
}

static void vs_host(uam_fpv a, uam_fpv b)
{
    const volatile long double x = ld(a), y = ld(b);
    uam_fpv h, s;
    h = fx(x + y); s = f80_add(a, b);
    CHECK(same(h, s), "add %s %s: host %s soft %s", hex(a), hex(b), hex(h), hex(s));
    h = fx(x - y); s = f80_sub(a, b);
    CHECK(same(h, s), "sub %s %s: host %s soft %s", hex(a), hex(b), hex(h), hex(s));
    h = fx(x * y); s = f80_mul(a, b);
    CHECK(same(h, s), "mul %s %s: host %s soft %s", hex(a), hex(b), hex(h), hex(s));
    h = fx(x / y); s = f80_div(a, b);
    CHECK(same(h, s), "div %s %s: host %s soft %s", hex(a), hex(b), hex(h), hex(s));
    long double sq;
    __asm__ ("fsqrt" : "=t"(sq) : "0"(x));
    h = fx(sq); s = f80_sqrt(a);
    CHECK(same(h, s), "sqrt %s: host %s soft %s", hex(a), hex(h), hex(s));
    const int c = isunordered(x, y) ? 2 : x < y ? -1 : x == y ? 0 : 1;
    CHECK(f80_cmp(a, b) == c, "cmp %s %s: host %d soft %d", hex(a), hex(b), c, f80_cmp(a, b));
    if (f80_kind(a) != UAM_FP_C_UNSUPPORTED) {   /* the stores need a supported value */
        const volatile float f = (float)x;
        const volatile double d = (double)x;
        uint32_t fb; uint64_t db;
        memcpy(&fb, (const void *)&f, 4);
        memcpy(&db, (const void *)&d, 8);
        CHECK(fb == f80_to_f32(a), "to f32 %s: host %08x soft %08x", hex(a), fb, f80_to_f32(a));
        CHECK(db == f80_to_f64(a), "to f64 %s: host %016llx soft %016llx", hex(a),
              (unsigned long long)db, (unsigned long long)f80_to_f64(a));
        h = fx((long double)f); s = f80_from_f32(fb);
        CHECK(same(h, s), "from f32 %08x: host %s soft %s", fb, hex(h), hex(s));
        h = fx((long double)d); s = f80_from_f64(db);
        CHECK(same(h, s), "from f64 %016llx: host %s soft %s", (unsigned long long)db, hex(h), hex(s));
    }
    for (unsigned rc = 0; rc < 4; rc++) {
        bool inexact;
        h = fx(hw_frndint(x, rc)); s = f80_round(a, rc, &inexact);
        CHECK(same(h, s), "frndint rc%u %s: host %s soft %s", rc, hex(a), hex(h), hex(s));
        int64_t iv;
        const long long hv = hw_fistp(x, rc);
        const int64_t sv = f80_to_int(a, rc, 64, &iv, &inexact) ? iv : INT64_MIN;
        CHECK(hv == sv, "fistp rc%u %s: host %lld soft %lld", rc, hex(a), hv, (long long)sv);
    }
    h = fx(hw_fscale(x, y)); s = f80_scale(a, b);
    CHECK(same(h, s), "fscale %s %s: host %s soft %s", hex(a), hex(b), hex(h), hex(s));
    for (int ieee = 0; ieee < 2; ieee++) {
        unsigned short sw;
        const long double r = hw_fprem(x, y, ieee, &sw);
        if (sw & 0x400)
            continue;                    /* a partial step (exponents 64 or more apart) */
        unsigned q;
        s = f80_rem(a, b, ieee, &q);
        const unsigned hq = (sw >> 9 & 1) | (sw >> 13 & 2) | (sw >> 6 & 4);   /* C1 C3 C0 */
        const bool nan = f80_kind(s) == UAM_FP_C_QNAN;
        CHECK(same(fx(r), s) && (nan || q == hq), "fprem%s %s %s: host %s q%u soft %s q%u",
              ieee ? "1" : "", hex(a), hex(b), hex(fx(r)), hq, hex(s), q);
    }
}
#endif

int main(int argc, char **argv)
{
    unsigned n = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 200000;

    /* fixed vectors, any host */
    const uam_fpv one = mk(0x3FFF, 1ull << 63), two = mk(0x4000, 1ull << 63), three = mk(0x4000, 3ull << 62);
    CHECK(same(f80_add(one, one), two), "1 + 1");
    CHECK(same(f80_div(one, three), mk(0x3FFD, 0xAAAAAAAAAAAAAAABull)), "1 / 3");
    CHECK(same(f80_sqrt(two), mk(0x3FFF, 0xB504F333F9DE6484ull)), "sqrt 2");
    CHECK(same(f80_sub(one, one), mk(0, 0)), "1 - 1 = +0");
    CHECK(same(f80_div(mk(0, 0), mk(0, 0)), INDEFINITE), "0 / 0");
    CHECK(same(f80_mul(mk(0, 1), mk(0x3FFE, 1ull << 63)), mk(0, 0)), "min denormal / 2 (to even)");
    CHECK(same(f80_from_f64(0x3FF0000000000000ull), one), "from f64 1.0");
    CHECK(same(f80_from_f32(0x3F800000u), one), "from f32 1.0");
    CHECK(f80_to_f32(three) == 0x40400000u, "to f32 3.0");
    {
        int64_t v; bool inexact;
        CHECK(f80_to_int(mk(0x3FFF, 3ull << 62), 0, 64, &v, &inexact) && v == 2 && inexact, "1.5 to even");
        CHECK(!f80_to_int(mk(0x403E, 1ull << 63), 0, 64, &v, &inexact), "2^63 is out of range");
        CHECK(f80_to_int(mk(0xC03E, 1ull << 63), 0, 64, &v, &inexact) && v == INT64_MIN, "-2^63");
        unsigned q;
        CHECK(same(f80_rem(mk(0x4001, 7ull << 61), two, true, &q), f80_neg(one)) && q == 4,
              "fprem1 7 2");
    }
    {   /* the host's long double round trip, exact for values of 53 bits */
        const uam_fpv v = mk(0x3FFF, 0xC90FDAA22168C000ull);
        CHECK(same(x86_x87_from_ld(x86_x87_to_ld(v)), v), "long double round trip");
    }
#ifdef HOST_X87
    {
        const uam_fpv consts[5] = { fx(HW_CONST("fldl2t")), fx(HW_CONST("fldl2e")), fx(HW_CONST("fldpi")),
                                    fx(HW_CONST("fldlg2")), fx(HW_CONST("fldln2")) };
        const uint64_t want[5] = { 0xD49A784BCD1B8AFEull, 0xB8AA3B295C17F0BCull, 0xC90FDAA22168C235ull,
                                   0x9A209A84FBCFF799ull, 0xB17217F7D1CF79ACull };
        for (unsigned i = 0; i < 5; i++)
            CHECK(consts[i].m == want[i], "constant %u: host %016llx", i, (unsigned long long)consts[i].m);
    }
#endif

    /* the random stream: against the host's x87 if there is one, and into the digest */
    for (unsigned i = 0; i < n; i++) {
        const uam_fpv a = rand_f80(), b = rand_f80();
#ifdef HOST_X87
        vs_host(a, b);
#endif
        if (i < 100000) {
            bool inexact;
            unsigned q;
            int64_t iv = 0;
            mixf(f80_add(a, b)); mixf(f80_sub(a, b)); mixf(f80_mul(a, b));
            mixf(f80_div(a, b)); mixf(f80_sqrt(a)); mix((uint64_t)f80_cmp(a, b));
            mix(f80_to_f32(a)); mix(f80_to_f64(a));
            mixf(f80_round(a, (unsigned)i & 3, &inexact));
            mix(f80_to_int(a, (unsigned)i & 3, 64, &iv, &inexact) ? (uint64_t)iv : 1);
            mixf(f80_scale(a, b)); mixf(f80_rem(a, b, i & 1, &q)); mix(q);
        }
    }
    if (n >= 100000) {
        const uint64_t want = 0x7ACC62C1699CACBFull;
        CHECK(digest == want, "digest %016llx (recorded %016llx)", (unsigned long long)digest,
              (unsigned long long)want);
    }
    printf("test_f80: %u/%u checks passed\n", checks - failures, checks);
    return failures != 0;
}
