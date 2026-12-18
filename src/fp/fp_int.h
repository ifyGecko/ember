/*
 * fp_int.h - The software floating-point core's inside: 128-bit integer helpers, the unpacked
 * form of a value, the format table and the calls the core's files share (prefix
 * uam_fpi_). Not installed; nothing outside src/fp and the core's own unit test includes it.
 *
 * The one switch: unless UAM_FP_PORTABLE is defined, the 64x64 multiply and the 128-by-64
 * divide use the compiler's unsigned 128-bit integer where it has one, and the leading-zero
 * count its builtin. With UAM_FP_PORTABLE, or on a compiler without them, all three are
 * plain 64-bit C. Both give the same bits (tests/unit/test_fp.c is built both ways).
 */
#ifndef UAM_FP_INT_H
#define UAM_FP_INT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "uam/fp.h"

#if !defined(UAM_FP_PORTABLE) && defined(__SIZEOF_INT128__)
#define UAM_FPI_WIDE_MUL 1
#endif
#if !defined(UAM_FP_PORTABLE) && (defined(__GNUC__) || defined(__clang__))
#define UAM_FPI_BUILTIN_CLZ 1
#endif

/* ---- 128-bit unsigned integers -------------------------------------------------- */

typedef struct uam_fpi_u128 { uint64_t hi, lo; } uam_fpi_u128;

static inline uam_fpi_u128 uam_fpi_u128_make(uint64_t hi, uint64_t lo)
{
    uam_fpi_u128 r = { hi, lo };
    return r;
}

/* Leading zeros of a nonzero 64-bit value. */
static inline unsigned uam_fpi_clz64(uint64_t x)
{
#ifdef UAM_FPI_BUILTIN_CLZ
    return (unsigned)__builtin_clzll(x);
#else
    unsigned n = 0;
    if (!(x >> 32)) { n += 32; x <<= 32; }
    if (!(x >> 48)) { n += 16; x <<= 16; }
    if (!(x >> 56)) { n += 8;  x <<= 8; }
    if (!(x >> 60)) { n += 4;  x <<= 4; }
    if (!(x >> 62)) { n += 2;  x <<= 2; }
    if (!(x >> 63)) { n += 1; }
    return n;
#endif
}

/* Leading zeros of a 128-bit value (128 for zero). */
static inline unsigned uam_fpi_clz128(uam_fpi_u128 x)
{
    if (x.hi)
        return uam_fpi_clz64(x.hi);
    if (x.lo)
        return 64 + uam_fpi_clz64(x.lo);
    return 128;
}

static inline bool uam_fpi_is0(uam_fpi_u128 x) { return !(x.hi | x.lo); }

static inline uam_fpi_u128 uam_fpi_add128(uam_fpi_u128 a, uam_fpi_u128 b)
{
    uam_fpi_u128 r;
    r.lo = a.lo + b.lo;
    r.hi = a.hi + b.hi + (r.lo < a.lo);
    return r;
}

static inline uam_fpi_u128 uam_fpi_sub128(uam_fpi_u128 a, uam_fpi_u128 b)
{
    uam_fpi_u128 r;
    r.lo = a.lo - b.lo;
    r.hi = a.hi - b.hi - (a.lo < b.lo);
    return r;
}

/* -1, 0, 1 as a <, ==, > b. */
static inline int uam_fpi_cmp128(uam_fpi_u128 a, uam_fpi_u128 b)
{
    if (a.hi != b.hi)
        return a.hi < b.hi ? -1 : 1;
    if (a.lo != b.lo)
        return a.lo < b.lo ? -1 : 1;
    return 0;
}

/* x << n, n 0..127. */
static inline uam_fpi_u128 uam_fpi_shl128(uam_fpi_u128 x, unsigned n)
{
    if (n == 0)
        return x;
    if (n >= 64)
        return uam_fpi_u128_make(x.lo << (n - 64), 0);
    return uam_fpi_u128_make(x.hi << n | x.lo >> (64 - n), x.lo << n);
}

/* x >> n with every bit shifted out ORed into bit 0; n >= 128 gives x != 0. */
static inline uam_fpi_u128 uam_fpi_shr128_sticky(uam_fpi_u128 x, unsigned n)
{
    if (n == 0)
        return x;
    if (n >= 128)
        return uam_fpi_u128_make(0, !uam_fpi_is0(x));
    uam_fpi_u128 r;
    uint64_t lost;
    if (n >= 64) {
        unsigned s = n - 64;
        r.hi = 0;
        r.lo = s ? x.hi >> s : x.hi;
        lost = x.lo | (s ? x.hi << (64 - s) : 0);
    } else {
        r.hi = x.hi >> n;
        r.lo = x.hi << (64 - n) | x.lo >> n;
        lost = x.lo << (64 - n);
    }
    r.lo |= lost != 0;
    return r;
}

/* The 128-bit product of two 64-bit values. */
static inline uam_fpi_u128 uam_fpi_mul64(uint64_t a, uint64_t b)
{
#ifdef UAM_FPI_WIDE_MUL
    unsigned __int128 p = (unsigned __int128)a * b;
    return uam_fpi_u128_make((uint64_t)(p >> 64), (uint64_t)p);
#else
    uint64_t a0 = a & 0xFFFFFFFFu, a1 = a >> 32, b0 = b & 0xFFFFFFFFu, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFu) + (p10 & 0xFFFFFFFFu);
    uint64_t lo = (mid << 32) | (p00 & 0xFFFFFFFFu);
    uint64_t hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
    return uam_fpi_u128_make(hi, lo);
#endif
}

/* (hi:lo) / d with hi < d: the 64-bit quotient, the remainder in *rem. */
static inline uint64_t uam_fpi_div128(uint64_t hi, uint64_t lo, uint64_t d, uint64_t *rem)
{
#ifdef UAM_FPI_WIDE_MUL
    unsigned __int128 n = (unsigned __int128)hi << 64 | lo;
    uint64_t q = (uint64_t)(n / d);
    *rem = (uint64_t)(n - (unsigned __int128)q * d);
    return q;
#else
    /* Long division in 32-bit digits (Knuth, TAOCP vol. 2, 4.3.1, algorithm D): the
     * divisor is normalised so its top bit is set, then two quotient digits are each
     * estimated from the top two digits of the running remainder and the top digit of
     * the divisor, and corrected (at most twice) by the next divisor digit. */
    unsigned s = uam_fpi_clz64(d);
    d <<= s;
    if (s) {
        hi = hi << s | lo >> (64 - s);
        lo <<= s;
    }
    const uint64_t b = UINT64_C(1) << 32;
    uint64_t d1 = d >> 32, d0 = d & 0xFFFFFFFFu;
    uint64_t l1 = lo >> 32, l0 = lo & 0xFFFFFFFFu;

    /* first digit: (hi:l1) / d */
    uint64_t q1 = hi / d1, r = hi - q1 * d1;
    while (q1 >= b || q1 * d0 > (r << 32 | l1)) {
        q1--;
        r += d1;
        if (r >= b)
            break;
    }
    uint64_t u = (hi << 32 | l1) - q1 * d;     /* modulo 2^64: the true value is < d */

    /* second digit: (u:l0) / d */
    uint64_t q0 = u / d1;
    r = u - q0 * d1;
    while (q0 >= b || q0 * d0 > (r << 32 | l0)) {
        q0--;
        r += d1;
        if (r >= b)
            break;
    }
    uint64_t v = (u << 32 | l0) - q0 * d;
    *rem = v >> s;
    return q1 << 32 | q0;
#endif
}

/* ---- formats and the unpacked form ------------------------------------------------ */

typedef struct uam_fpi_fmt {
    uint8_t P;        /* significand bits: 24, 53, 64 */
    uint8_t ebits;    /* 8, 11, 15 */
    int32_t emin;     /* -126, -1022, -16382: the smallest normal's exponent */
    int32_t emax;     /* 127, 1023, 16383 */
    int32_t bias;     /* 127, 1023, 16383 */
    int32_t wrap;     /* 192, 1536, 24576 */
} uam_fpi_fmt;
extern const uam_fpi_fmt uam_fpi_fmts[3];

enum { UAM_FPI_ZERO, UAM_FPI_FIN, UAM_FPI_INF, UAM_FPI_NAN, UAM_FPI_UNSUP };

typedef struct uam_fpi_unp {
    uint8_t cls, neg, snan;   /* snan: a signalling NaN by the arch's convention */
    int32_t exp;              /* FIN: the value is sig * 2^(exp - 127), sig bit 127 set, so
                               * exp is the exponent of the leading bit */
    uam_fpi_u128 sig;         /* FIN: normalised; a sticky bit, when one is kept, is bit 0
                               * of sig.lo. NAN: not kept (the NaN rule works on the
                               * packed operands) */
} uam_fpi_unp;

/* Read a value of f: unused bits ignored, the class, a finite value normalised; a
 * subnormal (an x80 pseudo-denormal too) raises DENORMAL and, under c->daz, is read as a
 * zero of its sign. */
void uam_fpi_unpack(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpi_unp *u);
/* The same without a context: no flag, no daz; snan by `arch`. */
void uam_fpi_unpack_raw(const uam_fp_arch *arch, uam_fp_fmt f, uam_fpv a, uam_fpi_unp *u);

/* Whether a value of f is subnormal (or an x80 pseudo-denormal). */
bool uam_fpi_is_subnormal(uam_fp_fmt f, uam_fpv a);

/* The NaN result of an operation whose operands (packed, in the operation's order, n of
 * them, unpacked in u) include a NaN: INVALID|INV_SNAN for a signalling one, then the
 * arch's rule, the result in rf. */
uam_fpv uam_fpi_nan(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, const uam_fpv *ops,
                    const uam_fpi_unp *u, unsigned n);
/* The default NaN of rf, raising `flags` (an invalid operation). */
uam_fpv uam_fpi_invalid(uam_fp_ctx *c, uam_fp_fmt rf, uint32_t flags);

/* Packed constants of rf. */
uam_fpv uam_fpi_zero(uam_fp_fmt rf, bool neg);
uam_fpv uam_fpi_inf(uam_fp_fmt rf, bool neg);
/* A NaN of format f quieted (IEEE: the quiet bit set) and moved to rf: the top of the
 * payload kept (narrower) or placed at the top (wider), the quiet bit set. */
uam_fpv uam_fpi_nan_move(uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a);

/* A NaN of f moved to rf as it is (widen): the fraction at the top, the quiet bit
 * unchanged, an x80's integer bit set. */
uam_fpv uam_fpi_nan_widen(uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a);

/* The one rounder: (-1)^neg * sig * 2^(exp - 127), sig normalised (bit 127 set) with its
 * sticky in bit 0, rounded in c->rm to p significand bits (p <= rf's) within rf's
 * exponent range, under the arch's tininess rule, c->ftz and c->wrap; flags ORed. */
uam_fpv uam_fpi_round(uam_fp_ctx *c, uam_fp_fmt rf, unsigned p, bool neg, int32_t exp,
                      uam_fpi_u128 sig);
/* An exact finite value (or a zero when sig is 0) packed through the rounder. */
uam_fpv uam_fpi_pack_exact(uam_fp_ctx *c, uam_fp_fmt rf, bool neg, int32_t exp,
                           uam_fpi_u128 sig);

/* Round the value sig * 2^(exp - 127) (sig normalised) to an integer in mode rm: the
 * integer's magnitude (exp < 64 required), *inexact and *up (magnitude increased);
 * *carry when the increment carried out of 64 bits (the magnitude is then 2^64). */
uint64_t uam_fpi_round_to_int(unsigned rm, bool neg, int32_t exp, uam_fpi_u128 sig,
                              bool *inexact, bool *up, bool *carry);

/* The precision an x80 result of add, sub, mul, div or sqrt rounds to. */
static inline unsigned uam_fpi_prec(const uam_fp_ctx *c, uam_fp_fmt rf)
{
    if (rf == UAM_FP_X80 && (c->prec == 24 || c->prec == 53))
        return c->prec;
    return uam_fpi_fmts[rf].P;
}

/* Clamp an exponent adjustment to where every format already over- or underflows. */
static inline int32_t uam_fpi_clamp(int64_t n)
{
    const int64_t lim = INT64_C(1) << 20;
    return (int32_t)(n > lim ? lim : n < -lim ? -lim : n);
}

/* ---- binary32 and binary64 in one word: the short paths ---------------------------- */

/*
 * The common case of a binary32 or binary64 operation whose result has the operands'
 * format (normal operands, for most operations) is computed on the packed bits in 64-bit
 * words, without the unpacked form, and rounded by uam_fpi_round_short below; anything
 * else (a zero, a subnormal, an infinity or a NaN operand; a context that wraps or
 * flushes a result out of range) returns false having raised nothing, and the operation
 * goes the general way, which gives the same bits for the common case too. Every helper
 * here takes the format as a constant (UAM_FP_B32 or UAM_FP_B64) and is forced inline,
 * so each folds to the one format. The larger short paths live in a function of their
 * own per format (UAM_FPI_NOINLINE), which the public function calls last: inlined into
 * it, their registers would be saved and restored on every call, an x80 one too.
 */
#if defined(__GNUC__) || defined(__clang__)
#define UAM_FPI_INLINE static inline __attribute__((always_inline))
#define UAM_FPI_NOINLINE __attribute__((noinline))
#else
#define UAM_FPI_INLINE static inline
#define UAM_FPI_NOINLINE
#endif

/*
 * The arch's denormal rule (uam_fp_arch.den) over one operation, at no cost to an operation
 * with no subnormal operand. Under UAM_FP_DEN_ANY a subnormal operand raises DENORMAL where
 * it is read. Under UAM_FP_DEN_YIELD it raises nothing under daz; otherwise the first one
 * an operation reads makes the decision pending (uam_fpi_den_pend): what the word held of
 * INVALID, DIVZERO and DENORMAL moves to private bits, so that what the operation raises
 * is seen apart, and DENORMAL is raised with UAM_FPI_DEN_PEND. The operation's slow path
 * resolves it on its way out (uam_fpi_den_resolve): DENORMAL is dropped when an operand is
 * a NaN (`quiet`, which also says "an integer result") or the operation raised INVALID or
 * DIVZERO, and the word gets back what it held. No private bit leaves an operation.
 */
#define UAM_FPI_DEN_PEND    (1u << 31)
#define UAM_FPI_DEN_HELD_IV (1u << 30)    /* INVALID was in the word before */
#define UAM_FPI_DEN_HELD_DZ (1u << 29)    /* DIVZERO was */
#define UAM_FPI_DEN_HELD_DN (1u << 28)    /* DENORMAL was */

static inline void uam_fpi_den_pend(uam_fp_ctx *c)
{
    uint32_t f = c->flags;
    if (!(f & UAM_FPI_DEN_PEND))
        f = (f & ~(uint32_t)(UAM_FP_INVALID | UAM_FP_DIVZERO | UAM_FP_DENORMAL))
          | UAM_FPI_DEN_PEND
          | (f & UAM_FP_INVALID ? UAM_FPI_DEN_HELD_IV : 0)
          | (f & UAM_FP_DIVZERO ? UAM_FPI_DEN_HELD_DZ : 0)
          | (f & UAM_FP_DENORMAL ? UAM_FPI_DEN_HELD_DN : 0);
    c->flags = f | UAM_FP_DENORMAL;
}

static inline void uam_fpi_den_resolve(uam_fp_ctx *c, bool quiet)
{
    uint32_t f = c->flags;
    if (quiet || (f & (UAM_FP_INVALID | UAM_FP_DIVZERO)))
        f &= ~UAM_FP_DENORMAL;
    f |= (f & UAM_FPI_DEN_HELD_IV ? UAM_FP_INVALID : 0)
       | (f & UAM_FPI_DEN_HELD_DZ ? UAM_FP_DIVZERO : 0)
       | (f & UAM_FPI_DEN_HELD_DN ? UAM_FP_DENORMAL : 0);
    c->flags = f & ~(uint32_t)(UAM_FPI_DEN_PEND | UAM_FPI_DEN_HELD_IV | UAM_FPI_DEN_HELD_DZ
                               | UAM_FPI_DEN_HELD_DN);
}

/* Whether a value of f is a NaN (an x80 pseudo-NaN too). */
UAM_FPI_INLINE bool uam_fpi_isnan(uam_fp_fmt f, uam_fpv a)
{
    if (f == UAM_FP_B32)
        return (a.m & 0x7FFFFFFFu) > 0x7F800000u;
    if (f == UAM_FP_B64)
        return (a.m & ~(UINT64_C(1) << 63)) > UINT64_C(0x7FF0000000000000);
    return (a.se & 0x7FFFu) == 0x7FFFu && (a.m << 1) != 0;
}

UAM_FPI_INLINE unsigned uam_fpi_fb(uam_fp_fmt f)    { return f == UAM_FP_B32 ? 23 : 52; }
UAM_FPI_INLINE unsigned uam_fpi_sb(uam_fp_fmt f)    { return f == UAM_FP_B32 ? 31 : 63; }
UAM_FPI_INLINE uint64_t uam_fpi_emask(uam_fp_fmt f) { return f == UAM_FP_B32 ? 0xFF : 0x7FF; }
UAM_FPI_INLINE int32_t  uam_fpi_bias(uam_fp_fmt f)  { return f == UAM_FP_B32 ? 127 : 1023; }

/* The biased exponent field. */
UAM_FPI_INLINE uint64_t uam_fpi_efield(uam_fp_fmt f, uint64_t x)
{
    return (x >> uam_fpi_fb(f)) & uam_fpi_emask(f);
}

/* Whether a biased exponent field is a normal number's (neither 0 nor all ones). */
UAM_FPI_INLINE bool uam_fpi_normal_field(uam_fp_fmt f, uint64_t e)
{
    return e - 1 < uam_fpi_emask(f) - 1;
}

/* The significand of a normal value with its integer bit (fb + 1 bits). */
UAM_FPI_INLINE uint64_t uam_fpi_msig(uam_fp_fmt f, uint64_t x)
{
    const uint64_t one = UINT64_C(1) << uam_fpi_fb(f);
    return (x & (one - 1)) | one;
}

/* A magnitude truncated to trunc, rounded by the mode: the sh bits below its last place
 * are low. A carry out of trunc's top is the caller's. */
UAM_FPI_INLINE uint64_t uam_fpi_round_bits(unsigned rm, bool neg, uint64_t trunc,
                                           uint64_t low, unsigned sh)
{
    const uint64_t mask = (UINT64_C(1) << sh) - 1, half = UINT64_C(1) << (sh - 1);
    uint64_t inc;
    switch (rm) {
    case UAM_FP_RNE:
    case UAM_FP_RMM: inc = half; break;
    case UAM_FP_RUP: inc = neg ? 0 : mask; break;
    case UAM_FP_RDN: inc = neg ? mask : 0; break;
    default:         inc = 0; break;
    }
    uint64_t kept = trunc + ((low + inc) >> sh);
    if (rm == UAM_FP_RNE && low == half)
        kept &= ~UINT64_C(1);                       /* a tie to the even neighbour */
    return kept;
}

/*
 * Round a result to the format and pack it: neg its sign, be the biased exponent of its
 * leading bit (the value is sig * 2^(be - bias - 63)), sig with its leading bit at bit 63
 * and everything below the kept bits in its low bits (a sticky bit, when one is kept, in
 * bit 0). Flags into c->flags, as the general rounder raises them. An overflow gives the
 * infinity or the largest finite value by the mode; a result below the normal range is
 * rounded at the subnormal last place, tiny by the arch's rule. Returns false with
 * nothing raised when the context wraps (an overflow, or a result below the normal
 * range) or flushes (a result below the normal range): the general rounder answers those.
 */
UAM_FPI_INLINE bool uam_fpi_round_short(uam_fp_ctx *c, uam_fp_fmt f, bool neg, int32_t be,
                                        uint64_t sig, uint64_t *out)
{
    const unsigned fb = uam_fpi_fb(f), sh = 63 - fb;
    const uint64_t top = uam_fpi_emask(f) - 1;     /* the largest normal exponent field */
    const uint64_t sign = (uint64_t)neg << uam_fpi_sb(f), mask = (UINT64_C(1) << sh) - 1;
    uint64_t r;
    if ((uint64_t)(int64_t)be - 1 >= top) {
        if (be >= 1)
            goto overflow;
        goto tiny;
    }
    {
        const uint64_t low = sig & mask, trunc = sig >> sh;
        const uint64_t kept = uam_fpi_round_bits(c->rm, neg, trunc, low, sh);
        /* kept is in [2^fb, 2^(fb + 1)]: its integer bit adds one to the field, a carry
         * out of the significand another */
        r = ((uint64_t)(be - 1) << fb) + kept;
        if ((r >> fb) > top)
            goto overflow;
        if (low)
            c->flags |= UAM_FP_INEXACT | (kept != trunc ? UAM_FP_ROUNDED_UP : 0);
        *out = r | sign;
        return true;
    }
overflow:
    if (c->wrap & UAM_FP_WRAP_OVERFLOW)
        return false;
    {
        const unsigned rm = c->rm;
        const bool to_inf = rm == UAM_FP_RNE || rm == UAM_FP_RMM
                         || (rm == UAM_FP_RUP && !neg) || (rm == UAM_FP_RDN && neg);
        const uint64_t inf = uam_fpi_emask(f) << fb;
        c->flags |= UAM_FP_OVERFLOW | UAM_FP_INEXACT | (to_inf ? UAM_FP_ROUNDED_UP : 0);
        *out = (to_inf ? inf : inf - 1) | sign;
    }
    return true;
tiny:
    if ((c->wrap & UAM_FP_WRAP_UNDERFLOW) || c->ftz != UAM_FP_FTZ_OFF)
        return false;
    {
        /* tiny before rounding; after rounding unless the value is just below the
         * smallest normal (be 0) and rounds up to it at the format's precision */
        bool tiny = true;
        if (be == 0 && c->arch->tiny == UAM_FP_TINY_AFTER)
            tiny = uam_fpi_round_bits(c->rm, neg, sig >> sh, sig & mask, sh)
                   != UINT64_C(1) << (fb + 1);
        /* the last place is the smallest subnormal's: d more bits below it */
        const uint64_t d = (uint64_t)(1 - (int64_t)be);
        const uint64_t s = d >= 64 ? sig != 0 : sig >> d | ((sig << (64 - d)) != 0);
        const uint64_t low = s & mask, trunc = s >> sh;
        const uint64_t kept = uam_fpi_round_bits(c->rm, neg, trunc, low, sh);
        /* kept <= 2^fb: a carry to 2^fb is the smallest normal, packed as it is */
        c->flags |= (low ? UAM_FP_INEXACT | (kept != trunc ? UAM_FP_ROUNDED_UP : 0) : 0)
                  | (tiny ? UAM_FP_TINY | (low ? UAM_FP_UNDERFLOW : 0) : 0);
        *out = kept | sign;
    }
    return true;
}

#endif /* UAM_FP_INT_H */
