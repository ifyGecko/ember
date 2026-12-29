/*
 * uam/fp.h - Software floating point: IEEE 754 binary32 and binary64 and the x87's 80-bit
 * extended format, in integer arithmetic only, so a result and its flags are the same bits
 * on every host, every compiler and every build.
 *
 * An ISA module computes its guest's floating point here: it names its architecture's
 * fixed rules once (uam_fp_arch: the NaN rule, the signalling convention, tininess, the
 * default NaNs; five ready-made sets below) and passes, per operation, a context with the
 * rounding mode, the x87 precision, flush-to-zero, denormals-are-zero and the trap-enabled
 * result rule; each operation returns its result and ORs what it raised into the context's
 * flag word, with the cause of an invalid operation, tininess, the direction of rounding
 * and a subnormal operand reported apart, so the module can build its status register
 * from it. Traps, status registers, integer results of an invalid conversion and the
 * estimate instructions stay in the module. Apart from all this, at the end, is the SPU's
 * binary32 with an extended range, which is not IEEE 754's (uam_fpxr_*).
 *
 * The core is its own library (libuam-fp.a, inside libuam.a). The executor runs the F
 * profile's ops (docs/uam-isa.md section 7.8) through its entry points (src/fp/fp_call.c),
 * so a program that runs guest code links the arithmetic; one that does neither links none
 * of it.
 */
#ifndef UAM_FP_H
#define UAM_FP_H

#include <stdbool.h>
#include <stdint.h>

/* ---- values and formats ------------------------------------------------------------ */

/* A value of one format. binary32: the bits in the low 32 bits of m. binary64: the bits
 * in m. x80: the 64-bit significand with its explicit integer bit (bit 63) in m, the sign
 * (bit 15) and the 15-bit biased exponent in se. Every bit a format does not use is 0 in
 * a result; in an operand it is ignored. */
typedef struct uam_fpv { uint64_t m; uint16_t se; } uam_fpv;

typedef enum uam_fp_fmt { UAM_FP_B32, UAM_FP_B64, UAM_FP_X80 } uam_fp_fmt;

/* Constructors. */
static inline uam_fpv uam_fp_b32(uint32_t bits)            { uam_fpv v = { bits, 0 }; return v; }
static inline uam_fpv uam_fp_b64(uint64_t bits)            { uam_fpv v = { bits, 0 }; return v; }
static inline uam_fpv uam_fp_x80(uint16_t se, uint64_t m)  { uam_fpv v = { m, se }; return v; }

/* Rounding direction. The four directed modes of IEEE 754 and ties-away (RMM); an ISA
 * module maps its own encoding (the x86's RC orders them nearest, down, up, zero). */
enum uam_fp_rm { UAM_FP_RNE, UAM_FP_RTZ, UAM_FP_RUP, UAM_FP_RDN, UAM_FP_RMM };

/* ---- the flag word ------------------------------------------------------------------ */

/* What an operation raised, ORed into uam_fp_ctx.flags (the core never clears a bit). */
#define UAM_FP_INVALID    (1u << 0)
#define UAM_FP_DIVZERO    (1u << 1)
#define UAM_FP_OVERFLOW   (1u << 2)
#define UAM_FP_UNDERFLOW  (1u << 3)   /* tiny and inexact (IEEE 754 7.5, default handling) */
#define UAM_FP_INEXACT    (1u << 4)
#define UAM_FP_TINY       (1u << 5)   /* a nonzero result tiny by the arch's rule, exact or not */
#define UAM_FP_ROUNDED_UP (1u << 6)   /* |delivered result| > |exact result| (PowerPC FR, x87 C1) */
#define UAM_FP_DENORMAL   (1u << 7)   /* an operand was subnormal (or an x80 pseudo-denormal),
                                       * before denormals-are-zero; when, by the arch's
                                       * denormal rule (uam_fp_arch.den) */
/* The causes of INVALID, each set together with it. */
#define UAM_FP_INV_SNAN   (1u << 8)   /* a signalling NaN operand */
#define UAM_FP_INV_ISI    (1u << 9)   /* inf - inf (an add, a subtract, a fused sum) */
#define UAM_FP_INV_IMZ    (1u << 10)  /* inf * 0 (a multiply, a fused product) */
#define UAM_FP_INV_ZDZ    (1u << 11)  /* 0 / 0 */
#define UAM_FP_INV_IDI    (1u << 12)  /* inf / inf */
#define UAM_FP_INV_SQRT   (1u << 13)  /* the square root of a negative nonzero value */
#define UAM_FP_INV_CVI    (1u << 14)  /* to an integer: NaN, infinity or out of range */
#define UAM_FP_INV_CMP    (1u << 15)  /* a signalling compare (or x86 min/max) with a NaN */
#define UAM_FP_INV_UNSUP  (1u << 16)  /* an x80 encoding the format does not define */
#define UAM_FP_INV_REM    (1u << 17)  /* a remainder of an infinity, or by zero */
#define UAM_FP_INV_DOMAIN (1u << 18)  /* an elementary function outside its domain: the
                                       * logarithm of a negative value, the sine, cosine
                                       * or tangent of an infinity */

/* ---- what an architecture fixes ----------------------------------------------------- */

enum uam_fp_nan_rule {
    UAM_FP_NAN_DEFAULT, /* every NaN result is the default NaN of the result's format */
    UAM_FP_NAN_FIRST,   /* the first NaN operand in the operation's order, quieted; the
                         * default NaN for an invalid operation on non-NaN operands */
    UAM_FP_NAN_X87,     /* of two NaN operands, a quiet one over a signalling one, then the
                         * larger significand, then the positive one; quieted; the default
                         * NaN (the x87's indefinite) for an invalid operation */
};
enum uam_fp_snan_rule {
    UAM_FP_SNAN_IEEE,   /* the top fraction bit set means quiet */
    UAM_FP_SNAN_LEGACY, /* the top fraction bit set means signalling (MIPS legacy NaNs) */
    UAM_FP_SNAN_NONE,   /* no NaN signals: every NaN is quiet */
};
enum uam_fp_den_rule {
    UAM_FP_DEN_ANY,     /* DENORMAL for every operation with a subnormal operand, under
                         * denormals-are-zero too, whatever else it raises */
    UAM_FP_DEN_YIELD,   /* DENORMAL only where nothing that takes precedence over a denormal
                         * operand is there: not under denormals-are-zero, not when an
                         * operand is a NaN, not when the operation raises INVALID or
                         * DIVZERO, never for a conversion to an integer (x86 SSE MXCSR.DE) */
};
enum uam_fp_tiny_rule {
    UAM_FP_TINY_BEFORE, /* tiny: the exact result is nonzero and below the smallest normal */
    UAM_FP_TINY_AFTER,  /* tiny: rounded to the result's precision with an unbounded
                         * exponent range, it is nonzero and below the smallest normal */
};

/* An architecture's fixed rules. A const per architecture; the five below are the
 * architectures ember has, defined in the core (src/fp/fp_arch.c) so that the core's own
 * tests check each set. */
typedef struct uam_fp_arch {
    const char *name;
    uint8_t  nan;       /* enum uam_fp_nan_rule */
    uint8_t  snan;      /* enum uam_fp_snan_rule */
    uint8_t  tiny;      /* enum uam_fp_tiny_rule */
    uint8_t  imz_qnan;  /* 1: a fused multiply-add whose product is inf * 0 raises
                         * INVALID|INV_IMZ even when the addend is a NaN (quiet or
                         * signalling); the result is still the NaN the rule picks */
    uam_fpv  dnan[3];   /* the default NaN of each format, by uam_fp_fmt */
    uint8_t  den;       /* enum uam_fp_den_rule: when an operation reports DENORMAL; the rule
                         * holds per operation, so a DENORMAL already in the flag word stays */
} uam_fp_arch;

extern const uam_fp_arch uam_fp_mips;    /* MIPS32 release 2 CP1, legacy NaNs */
extern const uam_fp_arch uam_fp_ppc;     /* PowerPC (classic and Book E FPU) */
extern const uam_fp_arch uam_fp_xtensa;  /* Xtensa floating-point coprocessor */
extern const uam_fp_arch uam_fp_sse;     /* x86 SSE/SSE2 */
extern const uam_fp_arch uam_fp_x87;     /* x86 x87 */

/* ---- what an operation is done under ------------------------------------------------ */

enum uam_fp_ftz_rule {                  /* the two flush rules architectures have */
    UAM_FP_FTZ_OFF,
    UAM_FP_FTZ_TINY,       /* a result tiny by the arch's rule becomes a zero of its sign
                            * (x86 SSE MXCSR.FTZ with underflow masked) */
    UAM_FP_FTZ_SUBNORMAL,  /* a result whose rounded value is a nonzero subnormal becomes a
                            * zero of its sign (MIPS FCSR.FS) */
};
/* Either way the flushed result raises TINY, UNDERFLOW and INEXACT and not ROUNDED_UP. */

/* The exponent-wrapped results, apart: PowerPC enables them by FPSCR[OE] and [UE], the
 * x87 by its overflow and underflow masks. */
#define UAM_FP_WRAP_OVERFLOW  1u
#define UAM_FP_WRAP_UNDERFLOW 2u

typedef struct uam_fp_ctx {
    const uam_fp_arch *arch;
    uint8_t  rm;        /* enum uam_fp_rm */
    uint8_t  prec;      /* x80 results of add, sub, mul, div and sqrt only: 24, 53 or 64
                         * significand bits, the exponent range staying the format's (x87
                         * precision control, which names these five operations); 0: the
                         * format's */
    uint8_t  ftz;       /* enum uam_fp_ftz_rule */
    uint8_t  daz;       /* a subnormal operand (an x80 pseudo-denormal too) is read as a zero
                         * of its sign; DENORMAL is still raised under UAM_FP_DEN_ANY */
    uint8_t  wrap;      /* UAM_FP_WRAP_*: on an overflow (underflow) so enabled, deliver the
                         * result scaled by 2^-k (2^k) and rounded to the full range: k = 192,
                         * 1536, 24576 for binary32, binary64, x80 (IEEE 754-1985 7.3/7.4) */
    uint32_t flags;     /* out: ORed by every operation; bits 28-31 are the core's own
                         * (clear on entry, never set on return) */
} uam_fp_ctx;

static inline uam_fp_ctx uam_fp_ctx_make(const uam_fp_arch *arch, unsigned rm)
{
    uam_fp_ctx c = { arch, (uint8_t)rm, 0, 0, 0, 0, 0 };
    return c;
}

/* ---- arithmetic ---------------------------------------------------------------------- */

/* `f` is the operands' format, `rf` the result's: a result is rounded once, to rf's
 * precision and exponent range (PowerPC's single-precision results of binary64 operands).
 * rf is no wider than f. A NaN result in a narrower rf keeps the top of the payload. */
uam_fpv uam_fp_add(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b);
uam_fpv uam_fp_sub(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b);
uam_fpv uam_fp_mul(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b);
uam_fpv uam_fp_div(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b);
uam_fpv uam_fp_sqrt(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a);

/* a*b + d with one rounding; B32 and B64 (an X80 f gives the default NaN and
 * INVALID|INV_UNSUP). NaN order for UAM_FP_NAN_FIRST: a, b, d; a, d, b with ORDER_ADB. */
#define UAM_FP_NEG_PRODUCT 1u   /* -(a*b) + d */
#define UAM_FP_NEG_ADDEND  2u   /* a*b - d */
#define UAM_FP_NEG_RESULT  4u   /* the rounded result negated, a zero too; a NaN is not */
#define UAM_FP_ORDER_ADB   8u   /* NaN order a, d, b: PowerPC's frA, frB, frC with
                                 * a = frA, b = frC, d = frB */
uam_fpv uam_fp_fma(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a, uam_fpv b,
                   uam_fpv d, unsigned neg);
/* (a*b + d) * 2^scale with one rounding: an exact quotient step whose exponent lies
 * outside the format (Xtensa DIVN.S). */
uam_fpv uam_fp_fma_scaled(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a,
                          uam_fpv b, uam_fpv d, unsigned neg, int32_t scale);

/* Remainder, exact: a - b*q with q the quotient rounded to nearest-even
 * (UAM_FP_REM_NEAREST, IEEE remainder, x87 FPREM1) or truncated (UAM_FP_REM_TRUNC, x87
 * FPREM); *quot gets q's low three bits. max_step 0: always the complete remainder. With
 * max_step nonzero and the operands' exponents differing by more than max_step, one
 * partial step: q = trunc(a / (b * 2^(D - max_step))) for the difference D, a reduced by
 * b * q * 2^(D - max_step), *partial set (x87: max_step 63). */
#define UAM_FP_REM_NEAREST 0u
#define UAM_FP_REM_TRUNC   1u
uam_fpv uam_fp_rem(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, unsigned how,
                   unsigned max_step, unsigned *quot, bool *partial);

/* To an integral value in c->rm; a zero result keeps a's sign. raise_inexact: INEXACT
 * (and ROUNDED_UP) when the value changed; otherwise neither. */
uam_fpv uam_fp_round_int(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, bool raise_inexact);
/* a * 2^n rounded in c->rm (n saturates far outside the range). */
uam_fpv uam_fp_scaleb(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, int64_t n);
/* The exponent of a as a value of f, exact: logb(+-inf) = +inf, logb(+-0) = -inf with
 * DIVZERO; a subnormal's is its normalised exponent. */
uam_fpv uam_fp_logb(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a);
/* a's significand as a value of f in [1, 2) with a's sign; zeros and infinities are
 * returned as they are (with logb, the x87's FXTRACT). */
uam_fpv uam_fp_significand(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a);

/* ---- conversions --------------------------------------------------------------------- */

/* Between formats, rounded in c->rm (prec does not apply). */
uam_fpv  uam_fp_convert(uam_fp_ctx *c, uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a);
/* To a format at least as wide, exact, no flags and no context: a signalling NaN stays
 * signalling with its payload at the top (PowerPC lfs; an x87 memory operand before the
 * x87's NaN rule sees it). rf == f: a with its unused bits cleared. A narrower rf is not
 * defined (uam_fp_convert rounds). */
uam_fpv  uam_fp_widen(uam_fp_fmt rf, uam_fp_fmt f, uam_fpv a);
/* To an integer of `bits` (1 to 64), signed or not, in mode rm, after scaling by 2^scale
 * (exact). In range: the integer, sign-extended (signed) or zero-extended to 64 bits;
 * INEXACT and ROUNDED_UP as for any rounding. Out of range, NaN or infinity: the value
 * saturated by sign (a NaN as positive), INVALID|INV_CVI (and INV_SNAN for a signalling
 * NaN, INV_UNSUP for an unsupported x80 operand, saturated as positive), no INEXACT; the
 * module substitutes its architecture's value. */
uint64_t uam_fp_to_int(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, unsigned bits,
                       bool is_signed, uint8_t rm, int scale);
/* The low `bits` of v as a signed or unsigned integer, times 2^scale, rounded in c->rm. */
uam_fpv  uam_fp_from_int(uam_fp_ctx *c, uam_fp_fmt rf, uint64_t v, unsigned bits,
                         bool is_signed, int scale);
/* (-1)^neg * sig * 2^exp rounded in c->rm; sig 0 gives a zero of sign neg (constants,
 * and the seeds of Xtensa's step instructions). */
uam_fpv  uam_fp_make(uam_fp_ctx *c, uam_fp_fmt rf, bool neg, uint64_t sig, int32_t exp);

/* ---- compare, min/max, class ------------------------------------------------------- */

enum { UAM_FP_LT, UAM_FP_EQ, UAM_FP_GT, UAM_FP_UN };
/* signalling: any NaN raises INVALID|INV_CMP (and INV_SNAN for a signalling one);
 * otherwise only a signalling NaN does (INVALID|INV_SNAN). An unsupported x80 operand:
 * UN with INVALID|INV_UNSUP. +0 and -0 are equal. */
int      uam_fp_compare(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, bool signalling);

/* x86 MIN/MAX (offered for the module's convenience; a module may keep its own):
 * b when either is a NaN (b unchanged, even a signalling one; INVALID|INV_CMP, INV_SNAN
 * for a signalling one) or both are zeros; else the smaller (larger). Operands are read
 * after daz, and the one returned is the one read. */
#define UAM_FP_MIN_X86 0u
#define UAM_FP_MAX_X86 1u
uam_fpv  uam_fp_minmax(uam_fp_ctx *c, uam_fp_fmt f, uam_fpv a, uam_fpv b, unsigned how);

/* Class, ORed with UAM_FP_C_NEG for a negative sign. UNSUPPORTED: an x80 encoding the
 * format does not define (an unnormal, a pseudo-infinity, a pseudo-NaN); pseudo-denormals
 * are SUBNORMAL. The arch gives the signalling convention. */
#define UAM_FP_C_ZERO        1u
#define UAM_FP_C_SUBNORMAL   2u
#define UAM_FP_C_NORMAL      3u
#define UAM_FP_C_INF         4u
#define UAM_FP_C_QNAN        5u
#define UAM_FP_C_SNAN        6u
#define UAM_FP_C_UNSUPPORTED 7u
#define UAM_FP_C_KIND        0x0Fu
#define UAM_FP_C_NEG         0x10u
unsigned uam_fp_class(const uam_fp_arch *arch, uam_fp_fmt f, uam_fpv a);
/* A signalling NaN made quiet (IEEE: the quiet bit set; LEGACY: the default NaN); any
 * other value unchanged. */
uam_fpv  uam_fp_quiet(const uam_fp_arch *arch, uam_fp_fmt f, uam_fpv a);

/* Bit operations, no flags, NaNs included (offered for convenience; a module may keep
 * its own). */
static inline uam_fpv uam_fp_abs(uam_fp_fmt f, uam_fpv a)
{
    if (f == UAM_FP_X80) {
        a.se &= 0x7FFFu;
        return a;
    }
    a.se = 0;
    a.m &= f == UAM_FP_B32 ? UINT64_C(0x7FFFFFFF) : UINT64_C(0x7FFFFFFFFFFFFFFF);
    return a;
}
static inline uam_fpv uam_fp_neg(uam_fp_fmt f, uam_fpv a)
{
    if (f == UAM_FP_X80) {
        a.se ^= 0x8000u;
        return a;
    }
    a.se = 0;
    a.m = f == UAM_FP_B32 ? (a.m ^ UINT64_C(0x80000000)) & UINT64_C(0xFFFFFFFF)
                          : a.m ^ UINT64_C(0x8000000000000000);
    return a;
}
static inline uam_fpv uam_fp_copysign(uam_fp_fmt f, uam_fpv a, uam_fpv sign_of)
{
    bool neg = f == UAM_FP_X80 ? (sign_of.se >> 15) & 1u
             : f == UAM_FP_B32 ? (sign_of.m >> 31) & 1u : (sign_of.m >> 63) & 1u;
    a = uam_fp_abs(f, a);
    return neg ? uam_fp_neg(f, a) : a;
}

/* ---- elementary functions of the x80 format ------------------------------------------ */

/*
 * Deterministic on every host; NOT correctly rounded and NOT the bits any processor
 * produces: the error is below one unit in the last place of the 64-bit significand over
 * the domains the x87 defines (and beyond them, where the mathematical value exists), and
 * the result is the same on every host and every build. A result is rounded once, in c->rm
 * at 64 bits (c->prec does not apply), with the flags of that rounding (INEXACT,
 * ROUNDED_UP, TINY, UNDERFLOW, OVERFLOW) and DENORMAL for a subnormal operand. NaN
 * operands follow the arch's rule; an unsupported x80 encoding gives the default NaN with
 * INVALID|INV_UNSUP. Exact cases are exact: 2^n - 1 for an integer n, y log2 2^k,
 * y log2(1 + x) where 1 + x is a power of two, results of zeros and infinities.
 */
/* 2^x - 1. +-0 gives +-0, +inf +inf, -inf -1; outside [-1, 1] the mathematical value. */
uam_fpv uam_fp_x80_exp2m1(uam_fp_ctx *c, uam_fpv x);
/* y * log2(x). x < 0 (-inf, -0 excepted): INVALID|INV_DOMAIN; x = +-0: -inf with y's sign
 * inverted, DIVZERO for a finite y; 0 * log2(0 or inf) and inf * log2(1): INVALID|INV_IMZ;
 * log2(1) is +0 (a zero of y's sign results). */
uam_fpv uam_fp_x80_ylog2x(uam_fp_ctx *c, uam_fpv y, uam_fpv x);
/* y * log2(x + 1), computed without forming x + 1 for small x; the x87 defines
 * |x| < 1 - sqrt(2)/2, this the whole range: x < -1 or -inf INVALID|INV_DOMAIN, x = -1 as
 * log2(0) above; +-0 gives a zero of the sign of y times x. */
uam_fpv uam_fp_x80_ylog2xp1(uam_fp_ctx *c, uam_fpv y, uam_fpv x);
/* atan2(y, x) in [-pi, pi], the sign of y; the zeros and infinities as IEEE 754 9.2.1
 * (atan2(+-0, -0) = +-pi, atan2(+-inf, -inf) = +-3pi/4, ...), no flag for them but the
 * rounding's. */
uam_fpv uam_fp_x80_atan2(uam_fp_ctx *c, uam_fpv y, uam_fpv x);
/* tan x, and sin x and cos x: *range is set when |x| >= 2^63 (outside the x87's domain);
 * the operand is then returned unchanged (in both outputs) and nothing is raised; otherwise
 * *range is cleared. The argument is reduced with the mathematical pi (to 256 bits, enough
 * for every x80 below 2^63), so for large arguments the result is the mathematical one and
 * differs from a real x87, which reduces with a 66-bit pi. +-0: tan and sin +-0, cos 1;
 * +-inf: INVALID|INV_DOMAIN. sincos: either output may be NULL (that result is then
 * neither computed nor rounded, and raises nothing). */
uam_fpv uam_fp_x80_tan(uam_fp_ctx *c, uam_fpv x, bool *range);
void    uam_fp_x80_sincos(uam_fp_ctx *c, uam_fpv x, uam_fpv *s, uam_fpv *co, bool *range);

/* ---- binary32 with an extended range --------------------------------------------------- */

/*
 * The single-precision arithmetic of the SPU (its ISA document, Version 1.2, section 9.1),
 * which is not IEEE 754's: binary32's fields, but exponent 255 is an exponent like the
 * others, so that magnitudes go up to Smax = 2^129 - 2^105 (0x7FFFFFFF) and there is no
 * infinity and no NaN; an operand with a zero exponent is a zero, whatever its fraction; a
 * zero result is +0; the only rounding is truncation. Values are their bits; no context.
 *
 * What an operation raises is ORed into *flags:
 *   OVERFLOW   the magnitude before rounding is above Smax; the result is Smax with its sign
 *   UNDERFLOW  it is not 0 and below 2^-126; the result is +0
 *   DIFF       IEEE arithmetic could differ: an operand or the result has exponent 255, an
 *              operand has a zero exponent and a fraction that is not 0, or an underflow
 */
#define UAM_FPXR_DIFF      (1u << 0)
#define UAM_FPXR_UNDERFLOW (1u << 1)
#define UAM_FPXR_OVERFLOW  (1u << 2)

uint32_t uam_fpxr_add(uint32_t a, uint32_t b, uint32_t *flags);
uint32_t uam_fpxr_sub(uint32_t a, uint32_t b, uint32_t *flags);
uint32_t uam_fpxr_mul(uint32_t a, uint32_t b, uint32_t *flags);
/* a*b + d with one rounding; neg: UAM_FP_NEG_PRODUCT, UAM_FP_NEG_ADDEND. */
uint32_t uam_fpxr_fma(uint32_t a, uint32_t b, uint32_t d, unsigned neg, uint32_t *flags);
/* (-1)^neg * sig * 2^exp, rounded; no operand to raise DIFF. */
uint32_t uam_fpxr_make(bool neg, uint64_t sig, int32_t exp, uint32_t *flags);
/* v * 2^scale, rounded. */
uint32_t uam_fpxr_from_int(uint32_t v, bool is_signed, int scale, uint32_t *flags);
/* a * 2^scale truncated to an integer and saturated: to the signed range, or to 0 and
 * 2^32 - 1. Raises nothing. scale: within +-1000. */
uint32_t uam_fpxr_to_int(uint32_t a, bool is_signed, int scale);
/* UAM_FP_LT, _EQ or _GT, of the values or of their magnitudes. Raises nothing. */
int      uam_fpxr_compare(uint32_t a, uint32_t b, bool magnitude);

#endif /* UAM_FP_H */
