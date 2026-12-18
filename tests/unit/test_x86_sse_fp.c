/*
 * test_x86_sse_fp.c - The x86 SSE/SSE2 floating point (isa/x86/x86_sse_fp.c, through the
 * X86_H_SSE helper) pinned per instruction form, MXCSR rounding mode and MXCSR environment:
 * the same destination, MXCSR, RFLAGS, status and pending exception on every host and in
 * every build. Every form the float helper has (ADD SUB MUL DIV MIN MAX SQRT in PS SS PD SD,
 * RCPPS RCPSS RSQRTPS RSQRTSS, CMPPS/SS/PD/SD, COMISS UCOMISS COMISD UCOMISD, CVTPS2PD
 * CVTPD2PS CVTSS2SD CVTSD2SS, CVTDQ2PS CVTPS2DQ CVTTPS2DQ, CVTTPD2DQ CVTPD2DQ CVTDQ2PD,
 * CVTSI2SS/SD from 32 and 64 bits, CVT(T)SS2SI and CVT(T)SD2SI to 32 and 64 bits) and a set
 * of encodings it declines run over the edge values of both formats (zeros, subnormals,
 * infinities, quiet and signalling NaNs of both signs with payloads, the indefinite) in
 * every ordered pair, so both operand orders, a fixed-seed random set and cases built where
 * results are hardest to get right (cancellation to an exact zero, ties, overflow and
 * underflow boundaries, products just below the smallest normal, perfect squares, the
 * integer limits, the binary64-to-binary32 rounding boundaries), in the four rounding
 * modes and six MXCSR environments:
 *
 *   clear     every exception masked, no flag set
 *   sticky    masked, random flags already set (DE among them)
 *   daz       DAZ set, masked, random flags half the time
 *   ftz       FTZ set, masked, random flags half the time
 *   dazftz    both, masked, random flags half the time
 *   unmasked  a nonzero subset of the six masks clear, DAZ and FTZ at random, random flags
 *             half the time
 *
 * A packed form takes consecutive operand pairs in its lanes; a scalar form's other lanes
 * hold random bits. One case in eight takes its source from memory, one in 32 names the
 * same register twice. CMPcc's imm8 is random (bits 7:3 set one time in four). The cases
 * of one (form, mode, environment) hash to one line of tests/unit/x86_sse_fp_golden.txt.
 * The operands, registers and environment bits of a case do not depend on the mode, so
 * two modes' dumps line up case by case. Every case also checks that the helper changes
 * nothing in the register file but the destination (an XMM register or a general
 * register), MXCSR and, for the COMIS forms, RFLAGS.
 *
 *   test_x86_sse_fp GOLDEN              check against the golden file
 *   test_x86_sse_fp --write FILE        write the hashes (a new golden file; by hand only)
 *   test_x86_sse_fp --dump FILE [INSN]  write every case, one per line (or only INSN's)
 *   test_x86_sse_fp --time [INSN]       ns per helper call over each group's cases
 *   test_x86_sse_fp --lifted interp|jit GOLDEN | --dump FILE [INSN]
 *                                       the same cases through lifted code (lifted_pin.h):
 *                                       each case's instruction in guest memory, in 64-bit
 *                                       mode, run on the interpreter or the JIT, checked
 *                                       against the same golden file
 *
 * Through lifted code, a case whose instruction raises an exception stops there (the
 * exception is not delivered): the helper's status of that exception is UAM_ERR_FAULT
 * (x86_raise's), the pending vector the hart's. A memory operand is addressed absolutely
 * ([disp32] through a SIB byte), so the encoding's ModRM.rm is not the descriptor's: the
 * descriptor hashed is the case's, as in the helper's run.
 *
 * Integer arithmetic only: the test uses no floating point of the host, so nothing in it
 * depends on the host's rounding or flags. Every random draw is a statement of its own.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../isa/x86/x86.h"
#include "lifted_pin.h"
#include "test_machine.h"
#include "uam/isa/x86.h"

uint64_t x86_h_sse(void *env, uint64_t desc, uint64_t lin, uint64_t c, uam_status *st);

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

#define SIGN   UINT64_C(0x8000000000000000)
#define FRAC   UINT64_C(0x000FFFFFFFFFFFFF)
#define LOW29  UINT64_C(0x1FFFFFFF)

/* ---- the instructions ------------------------------------------------------------ */

enum kind {
    K_AB,       /* xmm = xmm op xmm/m (lane by lane) */
    K_A,        /* xmm = f(xmm/m) */
    K_CMP,      /* CMPcc: lanes of all ones or zeros */
    K_COMI,     /* RFLAGS from lane 0 */
    K_CVT,      /* between the formats */
    K_TOI,      /* packed to 32-bit integers */
    K_FROMI,    /* packed from 32-bit integers */
    K_SI2F,     /* CVTSI2SS/SD: from a general register or memory */
    K_F2SI,     /* CVT(T)SS2SI/SD2SI: to a general register */
    K_RES,      /* encodings the float helper declines */
};

/* What the operands are built for. */
enum special { S_NONE, S_ADD, S_MUL, S_DIV, S_SQRT, S_CVTS, S_TOI, S_EST, S_CMP };

/* The lanes' formats: binary32, binary64, 32- and 64-bit integers. */
enum { O_S, O_D, O_I, O_L };

typedef struct insn_def {
    const char *name;
    uint8_t     kind;
    uint8_t     op, pfx;    /* opcode in map 0F, mandatory prefix (X86_PFX_*) */
    uint8_t     src;        /* O_*: the operands' format */
    uint8_t     lanes;      /* operand pairs per case */
    uint8_t     rexw;
    uint8_t     special;
} insn_def;

#define ARITH(nm, opc, sp)                                                      \
    { nm "ps", K_AB, opc, X86_PFX_NONE, O_S, 4, 0, sp },                        \
    { nm "ss", K_AB, opc, X86_PFX_F3,   O_S, 1, 0, sp },                        \
    { nm "pd", K_AB, opc, X86_PFX_66,   O_D, 2, 0, sp },                        \
    { nm "sd", K_AB, opc, X86_PFX_F2,   O_D, 1, 0, sp }

/* In this order in the golden file. */
static const insn_def insns[] = {
    ARITH("add", 0x58, S_ADD),
    ARITH("sub", 0x5C, S_ADD),
    ARITH("mul", 0x59, S_MUL),
    ARITH("div", 0x5E, S_DIV),
    ARITH("min", 0x5D, S_CMP),
    ARITH("max", 0x5F, S_CMP),
    { "sqrtps",     K_A,     0x51, X86_PFX_NONE, O_S, 4, 0, S_SQRT },
    { "sqrtss",     K_A,     0x51, X86_PFX_F3,   O_S, 1, 0, S_SQRT },
    { "sqrtpd",     K_A,     0x51, X86_PFX_66,   O_D, 2, 0, S_SQRT },
    { "sqrtsd",     K_A,     0x51, X86_PFX_F2,   O_D, 1, 0, S_SQRT },
    { "rsqrtps",    K_A,     0x52, X86_PFX_NONE, O_S, 4, 0, S_EST },
    { "rsqrtss",    K_A,     0x52, X86_PFX_F3,   O_S, 1, 0, S_EST },
    { "rcpps",      K_A,     0x53, X86_PFX_NONE, O_S, 4, 0, S_EST },
    { "rcpss",      K_A,     0x53, X86_PFX_F3,   O_S, 1, 0, S_EST },
    { "cmpps",      K_CMP,   0xC2, X86_PFX_NONE, O_S, 4, 0, S_CMP },
    { "cmpss",      K_CMP,   0xC2, X86_PFX_F3,   O_S, 1, 0, S_CMP },
    { "cmppd",      K_CMP,   0xC2, X86_PFX_66,   O_D, 2, 0, S_CMP },
    { "cmpsd",      K_CMP,   0xC2, X86_PFX_F2,   O_D, 1, 0, S_CMP },
    { "ucomiss",    K_COMI,  0x2E, X86_PFX_NONE, O_S, 1, 0, S_CMP },
    { "comiss",     K_COMI,  0x2F, X86_PFX_NONE, O_S, 1, 0, S_CMP },
    { "ucomisd",    K_COMI,  0x2E, X86_PFX_66,   O_D, 1, 0, S_CMP },
    { "comisd",     K_COMI,  0x2F, X86_PFX_66,   O_D, 1, 0, S_CMP },
    { "cvtps2pd",   K_CVT,   0x5A, X86_PFX_NONE, O_S, 2, 0, S_NONE },
    { "cvtpd2ps",   K_CVT,   0x5A, X86_PFX_66,   O_D, 2, 0, S_CVTS },
    { "cvtss2sd",   K_CVT,   0x5A, X86_PFX_F3,   O_S, 1, 0, S_NONE },
    { "cvtsd2ss",   K_CVT,   0x5A, X86_PFX_F2,   O_D, 1, 0, S_CVTS },
    { "cvtdq2ps",   K_FROMI, 0x5B, X86_PFX_NONE, O_I, 4, 0, S_NONE },
    { "cvtps2dq",   K_TOI,   0x5B, X86_PFX_66,   O_S, 4, 0, S_TOI },
    { "cvttps2dq",  K_TOI,   0x5B, X86_PFX_F3,   O_S, 4, 0, S_TOI },
    { "cvttpd2dq",  K_TOI,   0xE6, X86_PFX_66,   O_D, 2, 0, S_TOI },
    { "cvtpd2dq",   K_TOI,   0xE6, X86_PFX_F2,   O_D, 2, 0, S_TOI },
    { "cvtdq2pd",   K_FROMI, 0xE6, X86_PFX_F3,   O_I, 2, 0, S_NONE },
    { "cvtsi2ss",   K_SI2F,  0x2A, X86_PFX_F3,   O_I, 1, 0, S_NONE },
    { "cvtsi2ssq",  K_SI2F,  0x2A, X86_PFX_F3,   O_L, 1, 1, S_NONE },
    { "cvtsi2sd",   K_SI2F,  0x2A, X86_PFX_F2,   O_I, 1, 0, S_NONE },
    { "cvtsi2sdq",  K_SI2F,  0x2A, X86_PFX_F2,   O_L, 1, 1, S_NONE },
    { "cvttss2si",  K_F2SI,  0x2C, X86_PFX_F3,   O_S, 1, 0, S_TOI },
    { "cvttss2siq", K_F2SI,  0x2C, X86_PFX_F3,   O_S, 1, 1, S_TOI },
    { "cvtss2si",   K_F2SI,  0x2D, X86_PFX_F3,   O_S, 1, 0, S_TOI },
    { "cvtss2siq",  K_F2SI,  0x2D, X86_PFX_F3,   O_S, 1, 1, S_TOI },
    { "cvttsd2si",  K_F2SI,  0x2C, X86_PFX_F2,   O_D, 1, 0, S_TOI },
    { "cvttsd2siq", K_F2SI,  0x2C, X86_PFX_F2,   O_D, 1, 1, S_TOI },
    { "cvtsd2si",   K_F2SI,  0x2D, X86_PFX_F2,   O_D, 1, 0, S_TOI },
    { "cvtsd2siq",  K_F2SI,  0x2D, X86_PFX_F2,   O_D, 1, 1, S_TOI },
    { "reserved",   K_RES,   0,    0,            O_D, 1, 0, S_NONE },
};
#define N_INSNS (sizeof insns / sizeof insns[0])

enum { E_CLEAR, E_STICKY, E_DAZ, E_FTZ, E_DAZFTZ, E_UNMASKED, N_ENVS };
static const char *const envname[N_ENVS] = { "clear", "sticky", "daz", "ftz", "dazftz",
                                             "unmasked" };
static const char *const rmname[4] = { "rn", "rd", "ru", "rz" };   /* MXCSR.RC 0..3 */

static bool is_single(const insn_def *d) { return d->src == O_S; }

/* ---- the values ------------------------------------------------------------------- */

/* binary64 edges. IEEE NaNs: the top fraction bit set means quiet. */
static const uint64_t E[] = {
    0x0000000000000000, 0x8000000000000000,     /* +0, -0 */
    0x7FF0000000000000, 0xFFF0000000000000,     /* +inf, -inf */
    0x7FF8000000000000, 0xFFF8000000000000,     /* quiet NaNs: positive, the indefinite */
    0x7FFC000012340000, 0xFFF8000000000001,     /* quiet NaNs with payloads */
    0x7FFFFFFFFFFFFFFF, 0xFFFFFFFFFFFFFFFF,     /* the largest quiet NaNs */
    0x7FF0000000000001, 0xFFF00000DEAD0000,     /* signalling NaNs: low payload, negative */
    0x7FF4000000000000, 0x7FF7FFFFFFFFFFFF,     /* signalling NaNs: high payloads */
    0x3FF0000000000000, 0xBFF0000000000000,     /* 1, -1 */
    0x3FF8000000000000, 0xBFF8000000000000,     /* 1.5, -1.5 */
    0x4000000000000000, 0x4008000000000000,     /* 2, 3 */
    0x3FB999999999999A, 0xBFB999999999999A,     /* 0.1, -0.1 */
    0x3FF0000000000001, 0x3FEFFFFFFFFFFFFF,     /* 1 + ulp, 1 - ulp/2 */
    0x3FE0000000000000, 0xBFE0000000000000,     /* 0.5, -0.5 */
    0x4004000000000000, 0x4010000000000000,     /* 2.5, 4 */
    0x3FF8000000000001, 0x3FD0000000000000,     /* 1.5 + ulp, 0.25 */
    0x0010000000000000, 0x800FFFFFFFFFFFFF,     /* DBL_MIN, -(largest subnormal) */
    0x0000000000000001, 0x8000000000000001,     /* smallest subnormals */
    0x0018000000000000, 0x0008000000000000,     /* 1.5 DBL_MIN, a subnormal */
    0x0010000000000001, 0x000FFFFFFFFFFFFF,     /* DBL_MIN + ulp, the largest subnormal */
    0x801FFFFFFFFFFFFF, 0x3CA0000000000000,     /* -(2 DBL_MIN - ulp), 2^-53 */
    0x7FEFFFFFFFFFFFFF, 0xFFEFFFFFFFFFFFFF,     /* +-DBL_MAX */
    0x7FE0000000000000, 0x5FE0000000000000,     /* 2^1023, 2^511 */
    0x2000000000000000, 0x1FF0000000000000,     /* 2^-511, 2^-512 */
    0x3810000000000000, 0x380FFFFFF0000000,     /* FLT_MIN, FLT_MIN - ulp_s/2 */
    0x36A0000000000000, 0x3690000000000000,     /* smallest single subnormal, half of it */
    0x47EFFFFFE0000000, 0x47EFFFFFF0000000,     /* FLT_MAX, FLT_MAX + ulp_s/2 */
    0x41DFFFFFFFC00000, 0x41DFFFFFFFE00000,     /* 2^31 - 1, 2^31 - 0.5 */
    0x41E0000000000000, 0xC1E0000000000000,     /* 2^31, -2^31 */
    0xC1E0000000100000, 0xC1E0000000200000,     /* -2^31 - 0.5, -2^31 - 1 */
    0x43E0000000000000, 0xC3E0000000000000,     /* 2^63, -2^63 */
    0x43DFFFFFFFFFFFFF, 0xC3E0000000000001,     /* below 2^63, below -2^63 */
    0x7E37E43C8800759C, 0x01A56E1FC2F8F359,     /* 1e300, 1e-300 */
};
#define N_E (sizeof E / sizeof E[0])

/* binary32 edges. */
static const uint32_t SE[] = {
    0x00000000, 0x80000000, 0x7F800000, 0xFF800000,     /* zeros, infinities */
    0x7FC00000, 0xFFC00000, 0x7FC00123, 0xFFE00000,     /* quiet NaNs: +, the indefinite, payloads */
    0x7FFFFFFF, 0x7F800001, 0xFF812345, 0x7FA00000,     /* the largest quiet; signalling NaNs */
    0x7FBFFFFF, 0x3F800000, 0xBF800000, 0x3FC00000,     /* a signalling NaN; 1, -1, 1.5 */
    0xBFC00000, 0x40000000, 0x40400000, 0x3DCCCCCD,     /* -1.5, 2, 3, 0.1 */
    0xBDCCCCCD, 0x3F800001, 0x3F7FFFFF, 0x3F000000,     /* -0.1, 1 + ulp, 1 - ulp/2, 0.5 */
    0xBF000000, 0x40200000, 0x40800000, 0x3FC00001,     /* -0.5, 2.5, 4, 1.5 + ulp */
    0x3E800000, 0x00800000, 0x807FFFFF, 0x00000001,     /* 0.25, FLT_MIN, -(largest sub), smallest */
    0x80000001, 0x00C00000, 0x00400000, 0x00800001,     /* -smallest, 1.5 FLT_MIN, a sub, MIN + ulp */
    0x007FFFFF, 0x80FFFFFF, 0x33800000, 0x7F7FFFFF,     /* largest sub, -(2 MIN - ulp), 2^-24, FLT_MAX */
    0xFF7FFFFF, 0x7F000000, 0x5F000000, 0x1F800000,     /* -FLT_MAX, 2^127, 2^63, 2^-64 */
    0x1F000000, 0x4EFFFFFF, 0x4F000000, 0xCF000000,     /* 2^-65, below 2^31, 2^31, -2^31 */
    0xCF000001, 0x5EFFFFFF, 0xDF000000, 0x4B000001,     /* below -2^31, below 2^63, -2^63, 2^23 + 1 */
    0x4AFFFFFF, 0x3F400000, 0xBFA00000, 0x7E800000,     /* below, 0.75, -1.25, 2^126 */
    0x7E7FFFFF, 0x7E800001, 0xFE800000, 0x00FFFFFF,     /* around 2^126, -2^126, 2 MIN - ulp */
};
#define N_SE (sizeof SE / sizeof SE[0])

static uint64_t rng_state;

static uint64_t rng(void)   /* splitmix64 */
{
    uint64_t z = (rng_state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}

static unsigned below(unsigned n) { return (unsigned)(rng() % n); }

static uint64_t with_exp(uint64_t r, unsigned e)
{
    return (r & (SIGN | FRAC)) | (uint64_t)(e & 0x7FF) << 52;
}

static uint32_t with_exp_s(uint32_t r, unsigned e)
{
    return (r & 0x807FFFFFu) | (uint32_t)(e & 0xFF) << 23;
}

static unsigned efield(uint64_t x) { return (unsigned)((x >> 52) & 0x7FF); }
static unsigned efield_s(uint32_t x) { return (x >> 23) & 0xFF; }

/* A binary64 from one of several classes. */
static uint64_t rnd_d(void)
{
    uint64_t r = rng();
    uint64_t k = rng();
    unsigned s = (unsigned)(k >> 8);
    switch (k & 15) {
    case 0: case 1: return r;                                         /* any bits */
    case 2:  return with_exp(r, 1023 - 40 + s % 80);                  /* around 1 */
    case 3:  return with_exp(r, 870 + s % 34);                        /* single underflow region */
    case 4:  return with_exp(r, s % 4);                               /* subnormals, DBL_MIN */
    case 5:  return with_exp(r, 2040 + s % 8);                        /* top, infinities, NaNs */
    case 6:  return with_exp(r & ~LOW29, 1023 - 20 + s % 40);         /* single-representable */
    case 7:  return with_exp(r & ~LOW29, 897 + s % 254);              /* single, any normal */
    case 8:  return with_exp(r & ~LOW29, 1150 - s % 8);               /* near FLT_MAX */
    case 9:  return E[s % N_E];
    case 10: return with_exp(r, 1040 + s % 16);                       /* near the int32 limits */
    case 11: return with_exp(r, 1070 + s % 20);                       /* near the int64 limits */
    case 12: return with_exp(r, 1023 - 600 + s % 1200);               /* most of the range */
    case 13: return with_exp(r, 2030 + s % 16);                       /* near DBL_MAX */
    case 14: return with_exp(r, s % 40);                              /* near DBL_MIN */
    default: return with_exp(r & ~(LOW29 << (s % 24)), 1023 - 30 + s % 60);   /* short fractions */
    }
}

/* A binary32 from one of several classes. */
static uint32_t rnd_s(void)
{
    uint32_t r = (uint32_t)rng();
    uint64_t k = rng();
    unsigned s = (unsigned)(k >> 8);
    switch (k & 15) {
    case 0: case 1: return r;                                         /* any bits */
    case 2: case 3: return with_exp_s(r, 127 - 20 + s % 40);          /* around 1 */
    case 4:  return with_exp_s(r, s % 4);                             /* subnormals, FLT_MIN */
    case 5:  return with_exp_s(r, 248 + s % 8);                       /* top, infinities, NaNs */
    case 6:  return with_exp_s(r, s % 30);                            /* near FLT_MIN */
    case 7:  return with_exp_s(r, 254 - s % 30);                      /* near FLT_MAX */
    case 8:  return SE[s % N_SE];
    case 9:  return with_exp_s(r, 150 + s % 16);                      /* near the int32 limits */
    case 10: return with_exp_s(r, 180 + s % 12);                      /* near the int64 limits */
    case 11: return with_exp_s(r & ~((1u << (s % 23)) - 1), 127 - 10 + s % 30); /* short fractions */
    default: return with_exp_s(r, 1 + s % 253);                       /* any normal */
    }
}

static uint64_t rnd_op(bool single) { return single ? rnd_s() : rnd_d(); }

/* The normal double (-1)^neg * m * 2^e2 for 2^52 <= m < 2^53, or 0 when out of range. */
static uint64_t pack53(bool neg, uint64_t m, int e2)
{
    int be = e2 + 52 + 1023;
    if (be < 1 || be > 2046)
        return 0;
    return (neg ? SIGN : 0) | (uint64_t)be << 52 | (m & FRAC);
}

/* The normal single (-1)^neg * m * 2^e2 for 2^23 <= m < 2^24, or 0 when out of range. */
static uint32_t pack24(bool neg, uint64_t m, int e2)
{
    int be = e2 + 23 + 127;
    if (be < 1 || be > 254)
        return 0;
    return (neg ? 0x80000000u : 0) | (uint32_t)be << 23 | ((uint32_t)m & 0x7FFFFFu);
}

/* |v| * 2^e2 truncated to 53 bits (24 when single), with v's sign; 0 out of range. */
static uint64_t from_int(int64_t v, int e2, bool single)
{
    bool neg = v < 0;
    uint64_t m = neg ? 0 - (uint64_t)v : (uint64_t)v;
    unsigned p = single ? 24 : 53;
    if (!m)
        return 0;
    while (m >= UINT64_C(1) << p) {
        m >>= 1;
        e2++;
    }
    while (m < UINT64_C(1) << (p - 1)) {
        m <<= 1;
        e2--;
    }
    return single ? pack24(neg, m, e2) : pack53(neg, m, e2);
}

/* floor(2^n / m) for 2^(n/2) < m: restoring division, one quotient bit a step. */
static uint64_t pow2_div(unsigned n, uint64_t m)
{
    uint64_t rem = 1, q = 0;
    for (unsigned i = 0; i < n; i++) {
        rem <<= 1;
        q <<= 1;
        if (rem >= m) {
            rem -= m;
            q |= 1;
        }
    }
    return q;
}

/* ---- the operand pairs ------------------------------------------------------------- */

typedef struct pair { uint64_t a, b; } pair;

static pair *pairs;
static unsigned n_pairs, cap_pairs;

static void add_pair(uint64_t a, uint64_t b)
{
    if (n_pairs == cap_pairs) {
        cap_pairs = cap_pairs ? 2 * cap_pairs : 4096;
        pairs = realloc(pairs, cap_pairs * sizeof *pairs);
        if (!pairs) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
    }
    pairs[n_pairs].a = a;
    pairs[n_pairs].b = b;
    n_pairs++;
}

#define N_RANDOM 4000

static void gen_special(const insn_def *d)
{
    const bool single = is_single(d);
    switch (d->special) {
    case S_ADD:
        /* B near -A (sub: near A): cancellation down to an exact zero */
        for (unsigned k = 0; k < 1500; k++) {
            uint64_t A = rnd_op(single);
            uint64_t flip = (k & 1) ? (single ? 0x80000000u : SIGN) : 0;
            int n = (int)below(9) - 4;
            uint64_t B = (A ^ flip) + (uint64_t)(int64_t)n;
            if (single)
                B &= 0xFFFFFFFFu;
            add_pair(A, B);
        }
        /* ties: 1 <= A < 2, B = +-ulp/2 (or 3 ulp/4, 3 ulp/2): halfway sums */
        for (unsigned k = 0; k < 400; k++) {
            uint64_t A, B;
            if (single) {
                uint32_t m = (uint32_t)rng() & 0x7FFFFFu;
                A = 0x3F800000u | m | ((k & 1) ? 0x80000000u : 0);
                B = (k & 2) ? 0x33800000u : 0x33400000u;    /* 2^-24, 3 * 2^-26 */
                if (k & 8)
                    B = 0x34400000u;                        /* 3 * 2^-24 */
                if (k & 4)
                    B |= 0x80000000u;
                unsigned sh = below(60);
                A = with_exp_s((uint32_t)A, efield_s((uint32_t)A) - 30 + sh);
                B = with_exp_s((uint32_t)B, efield_s((uint32_t)B) - 30 + sh);
            } else {
                uint64_t m = rng() & FRAC;
                A = UINT64_C(0x3FF0000000000000) | m | ((k & 1) ? SIGN : 0);
                B = (k & 2) ? UINT64_C(0x3CA0000000000000) : UINT64_C(0x3C98000000000000);
                if (k & 8)
                    B = UINT64_C(0x3CB8000000000000);
                if (k & 4)
                    B |= SIGN;
                unsigned sh = below(1000);
                A = with_exp(A, efield(A) - 500 + sh);
                B = with_exp(B, efield(B) - 500 + sh);
            }
            add_pair(A, B);
        }
        /* sums around the smallest normal: A = MIN + j ulp, B = -(k ulp) */
        for (unsigned k = 0; k < 300; k++) {
            uint64_t j = below(4);
            uint64_t n = below(4) + 1;
            uint64_t A = single ? 0x00800000u + j : UINT64_C(0x0010000000000000) + j;
            uint64_t B = (single ? 0x80000000u : SIGN) | n;
            add_pair(A, B);
        }
        break;
    case S_MUL:
    case S_DIV:
        /* operands whose exponents add (subtract) to near the limits of the result */
        for (unsigned k = 0; k < 1500; k++) {
            uint64_t A = rnd_op(single);
            uint64_t B = rnd_op(single);
            int bias = single ? 127 : 1023, lim = single ? 128 : 1024;
            unsigned top = single ? 0xFF : 0x7FF;
            unsigned ea = single ? efield_s((uint32_t)A) : efield(A);
            if (ea == 0 || ea == top)
                ea = (unsigned)bias;
            bool hi = k & 1;
            int deep = (int)below(single ? 25 : 54);
            int want = (hi ? lim : -(bias - 1) - deep) + (int)below(5) - 2;
            int eb = d->special == S_MUL ? want - ((int)ea - bias) + bias
                                         : ((int)ea - bias) - want + bias;
            if (eb < 1 || eb > (int)top - 1)
                eb = bias;
            if (single) {
                A = with_exp_s((uint32_t)A, ea);
                B = with_exp_s((uint32_t)B, (unsigned)eb);
            } else {
                A = with_exp(A, ea);
                B = with_exp(B, (unsigned)eb);
            }
            add_pair(A, B);
        }
        /* products just below the smallest normal: significands whose product is just
         * under a power of two, exponents that put it at 2^-126 (2^-1022); some round up
         * to the smallest normal (tiny before rounding, not after) */
        if (d->special == S_MUL)
            for (unsigned k = 0; k < 600; k++) {
                uint64_t ma = rng();
                int n = (int)below(3) - 1;
                unsigned s = below(40);
                bool neg = below(2);
                uint64_t A, B;
                if (single) {
                    ma = (ma & 0x7FFFFFu) | 0x800000u;
                    uint64_t mb = pow2_div(47, ma) + (uint64_t)(int64_t)n;
                    if (mb < 0x800000u || mb > 0xFFFFFFu)
                        mb = pow2_div(47, ma);
                    A = (uint64_t)(64 + s) << 23 | (ma & 0x7FFFFF);
                    B = (uint64_t)(63 - s) << 23 | (mb & 0x7FFFFF) | (neg ? 0x80000000u : 0);
                } else {
                    ma = (ma & FRAC) | (UINT64_C(1) << 52);
                    uint64_t mb = pow2_div(105, ma) + (uint64_t)(int64_t)n;
                    if (mb < (UINT64_C(1) << 52) || mb >= (UINT64_C(1) << 53))
                        mb = pow2_div(105, ma);
                    A = (uint64_t)(512 + s) << 52 | (ma & FRAC);
                    B = (uint64_t)(511 - s) << 52 | (mb & FRAC) | (neg ? SIGN : 0);
                }
                add_pair(A, B);
            }
        break;
    case S_SQRT:
        /* perfect squares (m^2 * 4^j), one ulp around them */
        for (unsigned k = 0; k < 1000; k++) {
            uint64_t m = single ? (rng() & 0xFFF) | 1 : (rng() & 0x3FFFFFF) | 1;
            int j = (int)below(single ? 120 : 1000) - (single ? 60 : 500);
            uint64_t x = from_int((int64_t)(m * m), 2 * j, single);
            if (x) {
                x += (uint64_t)(int64_t)((int)below(3) - 1);
                if (single)
                    x &= 0xFFFFFFFFu;
            }
            uint64_t g = rng();
            add_pair(x, g);
        }
        break;
    case S_EST:
        /* any exponent; the reciprocal's underflow boundary (2^126) and subnormals */
        for (unsigned k = 0; k < 1500; k++) {
            uint32_t r = (uint32_t)rng();
            unsigned e = below(256);
            if (k % 3 == 1)
                e = 251 + below(4);
            else if (k % 3 == 2)
                e = below(2);
            uint64_t g = rng();
            add_pair(with_exp_s(r, e), g);
        }
        break;
    case S_CVTS:
        /* single rounding boundaries: half an ulp, just around it, a quarter; in the
         * normal range, the subnormal one and around the limits */
        for (unsigned k = 0; k < 2000; k++) {
            uint64_t r = rng();
            unsigned e = (k & 1) ? 874 + below(23) : 897 + below(254);
            if ((k & 6) == 2)
                e = 1150 - below(3);
            if ((k & 6) == 4)
                e = 895 + below(4);
            unsigned L = e < 897 ? 29 + 897 - e : 29;
            uint64_t half = UINT64_C(1) << (L - 1), low;
            switch (below(5)) {
            case 0:  low = half; break;
            case 1:  low = half + 1; break;
            case 2:  low = half - 1; break;
            case 3:  low = half >> 1; break;
            default: low = 0; break;
            }
            uint64_t x = with_exp((r & ~((UINT64_C(1) << L) - 1)) | low, e);
            uint64_t g = rng();
            add_pair(x, g);
        }
        /* just below FLT_MIN: rounds up to it (tiny before rounding, not after) or not */
        for (unsigned k = 0; k < 200; k++) {
            uint64_t x = UINT64_C(0x380FFFFFF0000000) + (uint64_t)(int64_t)((int)below(9) - 4);
            uint64_t s = below(2);
            uint64_t g = rng();
            add_pair(x | (s ? SIGN : 0), g);
        }
        break;
    case S_TOI:
        /* n + q/4 around 0, +-2^31, +-2^32 and +-2^63, and one ulp around each */
        for (unsigned k = 0; k < 2000; k++) {
            static const int64_t base[] = { 0, 1, -1, 2, 3, INT64_C(2147483647), INT64_C(2147483648),
                                            INT64_C(-2147483648), INT64_C(-2147483649),
                                            INT64_C(4294967296), 100, INT64_C(0x1FFFFFFFFFFFFFF) };
            int64_t n = base[below(12)];
            n += (int64_t)below(5) - 2;
            int64_t v = n * 4;
            v += (int64_t)below(4);
            if (below(2))
                v = -v;
            uint64_t x = v ? from_int(v, -2, single) : (below(2) ? (single ? 0x80000000u : SIGN) : 0);
            unsigned u = below(5);
            if (u == 1 && x)
                x += 1;
            else if (u == 2 && x)
                x -= 1;
            else if (u == 3) {                  /* around +-2^63 */
                bool lo = below(2);
                int adj = (int)below(3) - 1;
                x = single ? (lo ? 0xDF000000u : 0x5F000000u) + (uint32_t)adj
                           : (lo ? UINT64_C(0xC3E0000000000000) : UINT64_C(0x43E0000000000000))
                             + (uint64_t)(int64_t)adj;
            }
            if (single)
                x &= 0xFFFFFFFFu;
            uint64_t g = rng();
            add_pair(x, g);
        }
        break;
    case S_CMP:
        /* B within a few units of +-A */
        for (unsigned k = 0; k < 1000; k++) {
            uint64_t A = rnd_op(single);
            uint64_t flip = below(2) ? (single ? 0x80000000u : SIGN) : 0;
            int n = (int)below(5) - 2;
            uint64_t B = (A ^ flip) + (uint64_t)(int64_t)n;
            if (single)
                B &= 0xFFFFFFFFu;
            add_pair(A, B);
        }
        break;
    default:
        break;
    }
}

/* An integer for the conversions from W or L. */
static uint64_t rnd_int(bool l)
{
    static const uint64_t edge[] = { 0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 16777217, 16777216,
                                     UINT64_C(1) << 63, ~UINT64_C(0), (UINT64_C(1) << 53) + 1,
                                     UINT64_C(0x7FFFFFFFFFFFFFFF), UINT64_C(0xFFFFFFFFFF000001),
                                     0xFF000001, 0x7FFFFFC0, 0x7FFFFFBF, 0x80000040 };
    uint64_t r = rng();
    unsigned k = below(8);
    uint64_t v;
    if (k == 0) {
        unsigned i = below(sizeof edge / sizeof edge[0]);
        v = edge[i];
    } else if (k == 1) {
        unsigned sh = below(64);
        v = r >> sh;                                /* any magnitude */
    } else if (k == 2) {
        unsigned sh = below(64);
        v = 0 - (r >> sh);
    } else {
        v = r;
    }
    return l ? v : v & 0xFFFFFFFFu;
}

/* The operand pairs of an instruction: (first source, second source) for the two-operand
 * forms, (source, random bits for the destination) for the others. */
static void gen_pairs(const insn_def *d)
{
    const bool single = is_single(d);
    n_pairs = 0;
    switch (d->kind) {
    case K_AB:
    case K_CMP:
    case K_COMI:
        if (single)
            for (unsigned a = 0; a < N_SE; a++)
                for (unsigned b = 0; b < N_SE; b++)
                    add_pair(SE[a], SE[b]);
        else
            for (unsigned a = 0; a < N_E; a++)
                for (unsigned b = 0; b < N_E; b++)
                    add_pair(E[a], E[b]);
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t A = rnd_op(single);
            uint64_t B = rnd_op(single);
            add_pair(A, B);
        }
        gen_special(d);
        break;
    case K_A:
    case K_CVT:
    case K_TOI:
    case K_F2SI:
        if (single)
            for (unsigned a = 0; a < N_SE; a++) {
                uint64_t g = rng();
                add_pair(SE[a], g);
            }
        else
            for (unsigned a = 0; a < N_E; a++) {
                uint64_t g = rng();
                add_pair(E[a], g);
            }
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t A = rnd_op(single);
            uint64_t g = rng();
            add_pair(A, g);
        }
        gen_special(d);
        break;
    case K_FROMI:
    case K_SI2F:
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t v = rnd_int(d->src == O_L);
            uint64_t g = rng();
            add_pair(v, g);
        }
        break;
    case K_RES:
        for (unsigned k = 0; k < 1000; k++) {
            uint64_t A = rng();
            uint64_t B = rng();
            add_pair(A, B);
        }
        break;
    }
}

/* ---- the cases ---------------------------------------------------------------------- */

typedef struct pcase {
    uint64_t d[2], s[2];    /* the destination's and the source's 128 bits (SI2F: s[0] the integer) */
    uint64_t desc;          /* the helper's descriptor */
    uint64_t r1, r2;        /* environment bits, RFLAGS, the memory operand's place */
} pcase;

static pcase *cases;
static unsigned n_cases, cap_cases;

/* The encodings the float helper declines (its reserved prefixes, the MMX forms). */
static const struct { uint8_t op, pfx; } res_forms[] = {
    { 0x52, X86_PFX_66 }, { 0x52, X86_PFX_F2 }, { 0x53, X86_PFX_66 }, { 0x53, X86_PFX_F2 },
    { 0x5B, X86_PFX_F2 }, { 0xE6, X86_PFX_NONE }, { 0x2A, X86_PFX_NONE }, { 0x2A, X86_PFX_66 },
    { 0x2C, X86_PFX_NONE }, { 0x2C, X86_PFX_66 }, { 0x2D, X86_PFX_NONE }, { 0x2D, X86_PFX_66 },
    { 0x2E, X86_PFX_F3 }, { 0x2E, X86_PFX_F2 }, { 0x2F, X86_PFX_F3 }, { 0x2F, X86_PFX_F2 },
};
#define N_RES (sizeof res_forms / sizeof res_forms[0])

/* Put a lane value of format src in lane i of v. */
static void set_lane(uint64_t v[2], unsigned src, unsigned i, uint64_t x)
{
    if (src == O_D || src == O_L) {
        v[i] = x;
        return;
    }
    unsigned q = i / 2, sh = (i & 1) * 32;
    v[q] = (v[q] & ~(UINT64_C(0xFFFFFFFF) << sh)) | (x & 0xFFFFFFFFu) << sh;
}

static void gen_cases(unsigned g)
{
    const insn_def *d = &insns[g];
    rng_state = UINT64_C(0x55E5) + g * UINT64_C(1000003);
    gen_pairs(d);
    n_cases = 0;
    const unsigned lanes = d->lanes;
    for (unsigned p0 = 0; p0 < n_pairs; p0 += lanes) {
        if (n_cases == cap_cases) {
            cap_cases = cap_cases ? 2 * cap_cases : 4096;
            cases = realloc(cases, cap_cases * sizeof *cases);
            if (!cases) {
                fprintf(stderr, "out of memory\n");
                exit(1);
            }
        }
        pcase *c = &cases[n_cases];
        const unsigned k = n_cases++;
        c->d[0] = rng();
        c->d[1] = rng();
        c->s[0] = rng();
        c->s[1] = rng();
        c->r1 = rng();
        c->r2 = rng();
        unsigned reg = k % 16, rm = (k * 7 + 3) % 16;
        if (k % 32 == 31)
            rm = reg;
        bool mem = (c->r2 & 7) == 0;
        unsigned imm = 0;
        if (d->kind == K_CMP) {
            imm = below(8);
            if (below(4) == 0)
                imm = (unsigned)rng() & 0xFF;
        }
        uint8_t op = d->op, pfx = d->pfx, rexw = d->rexw;
        if (d->kind == K_RES) {
            unsigned f = below(N_RES);
            op = res_forms[f].op;
            pfx = res_forms[f].pfx;
            rexw = (uint8_t)below(2);
            imm = (unsigned)rng() & 0xFF;
        }
        c->desc = X86_SSE_DESC(op, 1, pfx, reg, rm, mem, rexw, imm);
        for (unsigned i = 0; i < lanes; i++) {
            const pair *pp = &pairs[p0 + i < n_pairs ? p0 + i : p0];
            switch (d->kind) {
            case K_AB:
            case K_CMP:
            case K_COMI:
                set_lane(c->d, d->src, i, pp->a);
                set_lane(c->s, d->src, i, pp->b);
                break;
            case K_SI2F:
                c->s[0] = pp->a;
                c->s[1] = 0;
                set_lane(c->d, O_D, 1, pp->b);
                break;
            default:
                set_lane(c->s, d->src, i, pp->a);
                break;
            }
        }
    }
}

/* ---- running and recording --------------------------------------------------------- */

static uam_machine *m;
static uam_cpu *cpu;

#define MX_DAZ   (1u << 6)
#define MX_MASKS 0x1F80u
#define MX_FTZ   (1u << 15)
#define MEM_BASE 0x2000u
#define RAM_SIZE 0x00100000u
#define ARITH_FLAGS (RFLAGS_CF | RFLAGS_PF | RFLAGS_AF | RFLAGS_ZF | RFLAGS_SF | RFLAGS_OF)

/* The MXCSR a case starts from in environment env and mode rc. */
static uint32_t env_mxcsr(unsigned env, unsigned rc, const pcase *p)
{
    uint32_t r1 = (uint32_t)p->r1, base = MX_MASKS | rc << 13;
    uint32_t sticky = (uint32_t)(p->r1 >> 32) & 0x3F;
    uint32_t half = (r1 >> 8) & 1 ? sticky : 0;
    switch (env) {
    case E_CLEAR:  return base;
    case E_STICKY: return base | sticky;
    case E_DAZ:    return base | MX_DAZ | half;
    case E_FTZ:    return base | MX_FTZ | half;
    case E_DAZFTZ: return base | MX_DAZ | MX_FTZ | half;
    default: {
        uint32_t un = (r1 >> 16) & 0x3F;
        if (!un)
            un = 1u << ((r1 >> 24) % 6);
        return (base & ~(un << 7)) | ((r1 >> 30) & 1 ? MX_DAZ : 0) | ((r1 >> 31) & 1 ? MX_FTZ : 0)
             | half;
    }
    }
}

/* The RFLAGS a case starts from: random arithmetic flags, DF and IF. */
static uint32_t case_rflags(const pcase *p)
{
    uint32_t r = (uint32_t)(p->r2 >> 32);
    return RFLAGS_ALWAYS_1 | (r & (ARITH_FLAGS | RFLAGS_DF | RFLAGS_IF));
}

/* The memory operand's linear address: in RAM, aligned or not. */
static uint64_t case_lin(const pcase *p) { return MEM_BASE + ((p->r2 >> 8) & 0xFF0) + ((p->r2 >> 4) & 15); }

/* Fill the GPRs and XMM registers with a pattern of the case's. */
static void scramble(uint32_t seed)
{
    uint32_t x = seed * 2654435761u + 1;
    for (unsigned i = 0; i < X86_REGFILE_SIZE; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        if (i < X86_OFF_GPR(X86_NGPR) || (i >= X86_OFF_XMM(0) && i < X86_OFF_XMM(16)))
            cpu->regfile[i] = (uint8_t)x;
    }
}

static uint64_t rd(uint32_t off, unsigned w) { return uam_cpu_reg_read(cpu, off, w); }

/* ---- through lifted code -------------------------------------------------------------- */

static int lifted = -1;     /* the backend of --lifted: 0 the interpreter, 1 the JIT */
static lp_ctx lp;

#define L_GDT   0x4000u
#define L_PT    0x5000u     /* three tables: PML4, PDPT, PD */
#define L_CODE  0x10000u
#define L_CODE_SIZE (RAM_SIZE - L_CODE)

static void bus_wr64(uint64_t a, uint64_t v)
{
    CHECK(uam_bus_write(uam_machine_bus(m), a, 8, UAM_ACC_LE, v) == UAM_OK, "write at 0x%llx",
          (unsigned long long)a);
}

static void sysw(uint32_t id, uint64_t v)
{
    CHECK(cpu->isa->sysreg_write(cpu, id, v) == UAM_OK, "write sysreg %u", (unsigned)id);
}

/* 64-bit mode, flat, the first 2 MiB identity-mapped, SSE enabled (CR4.OSFXSR). */
static void lifted_mode(void)
{
    bus_wr64(L_GDT, 0);
    bus_wr64(L_GDT + 8, UINT64_C(0x00AF9A000000FFFF));      /* 0x08: 64-bit code */
    bus_wr64(L_GDT + 16, UINT64_C(0x00CF92000000FFFF));     /* 0x10: data */
    sysw(X86_SR_GDTR_BASE, L_GDT);
    sysw(X86_SR_GDTR_LIMIT, 23);
    bus_wr64(L_PT, (L_PT + 0x1000) | 3);
    bus_wr64(L_PT + 0x1000, (L_PT + 0x2000) | 3);
    bus_wr64(L_PT + 0x2000, 0x83);                          /* 0-2 MiB, large */
    sysw(X86_SR_CR4, CR4_PAE | CR4_OSFXSR);
    sysw(X86_SR_CR3, L_PT);
    CHECK(x86_wrmsr(cpu, MSR_EFER, EFER_LME) == UAM_OK, "EFER.LME");
    sysw(X86_SR_CR0, (x86_st(cpu)->cr0 & ~(uint64_t)(CR0_EM | CR0_TS)) | CR0_PE | CR0_PG);
    CHECK(x86_load_seg_nocheck(cpu, X86_SEG_CS, 0x08) == UAM_OK
          && x86_load_seg_nocheck(cpu, X86_SEG_SS, 0x10) == UAM_OK
          && x86_load_seg_nocheck(cpu, X86_SEG_DS, 0x10) == UAM_OK
          && x86_load_seg_nocheck(cpu, X86_SEG_ES, 0x10) == UAM_OK, "segments");
    CHECK(x86_priv_code(cpu->priv) == X86_CODE64, "64-bit code");
}

/* The instruction of descriptor desc (a memory operand at lin), followed by UD2; returns
 * its address and sets *end to UD2's. */
static uint64_t lifted_place(uint64_t desc, uint64_t lin, bool has_imm, uint64_t *end)
{
    static const uint8_t ud2[2] = { 0x0F, 0x0B };
    static const uint8_t pfx_byte[4] = { 0, 0x66, 0xF3, 0xF2 };     /* X86_PFX_* */
    uint8_t b[16];
    unsigned n = 0;
    const unsigned reg = X86_SSE_REG(desc), rm = X86_SSE_RM(desc), mem = X86_SSE_MEM(desc);
    if (pfx_byte[X86_SSE_PFX(desc)])
        b[n++] = pfx_byte[X86_SSE_PFX(desc)];
    const unsigned rex = (X86_SSE_REXW(desc) ? 8u : 0) | (reg >> 3) << 2 | (mem ? 0 : rm >> 3);
    if (rex)
        b[n++] = (uint8_t)(0x40 | rex);
    b[n++] = 0x0F;
    b[n++] = (uint8_t)X86_SSE_OP(desc);
    if (mem) {
        b[n++] = (uint8_t)(0x04 | (reg & 7) << 3);          /* [disp32], through a SIB byte */
        b[n++] = 0x25;
        for (unsigned i = 0; i < 4; i++)
            b[n++] = (uint8_t)(lin >> (8 * i));
    } else {
        b[n++] = (uint8_t)(0xC0 | (reg & 7) << 3 | (rm & 7));
    }
    if (has_imm)
        b[n++] = (uint8_t)X86_SSE_IMM(desc);
    uint64_t at = lp_place(&lp, b, n, ud2, sizeof ud2);
    *end = at + n;
    return at;
}

/* Run the case's instruction through lifted code: its status and the pending exception as
 * the helper's run gives them. */
static uam_status lifted_exec(uint64_t desc, uint64_t lin, bool has_imm, const char *name,
                              unsigned k)
{
    uint64_t end, at = lifted_place(desc, lin, has_imm, &end);
    const int r = lp_run(&lp, at, end);
    uam_cpu_fp_fold(cpu);   /* MXCSR as the guest would read it */
    switch (r) {
    case LP_DONE:
        return UAM_OK;
    case LP_FAULT:
        if (lp.exc.kind == UAM_EXC_HELPER)
            return UAM_ERR_FAULT;
        /* fall through */
    default:
        CHECK(0, "%s case %u: lifted run at 0x%llx stopped with exception kind %d at 0x%llx",
              name, k, (unsigned long long)at, lp.n_exc ? (int)lp.exc.kind : -1,
              (unsigned long long)cpu->pc);
        return (uam_status)0x7EEE;
    }
}
static void wr(uint32_t off, unsigned w, uint64_t v) { uam_cpu_reg_write(cpu, off, w, v); }

typedef struct group {
    uint64_t hash;
    unsigned count;
} group;

static group groups[N_INSNS][4][N_ENVS];
static FILE *dump;
static const char *dump_only;

static void mix(uint64_t *h, uint64_t v)   /* FNV-1a over the eight bytes */
{
    for (unsigned k = 0; k < 8; k++) {
        *h ^= (v >> (8 * k)) & 0xFF;
        *h *= UINT64_C(0x100000001B3);
    }
}

#define N_IN  7
#define N_OUT 5

static void record(unsigned g, unsigned rc, unsigned env, const uint64_t in[N_IN],
                   const uint64_t out[N_OUT])
{
    group *gr = &groups[g][rc][env];
    if (!gr->count)
        gr->hash = UINT64_C(0xCBF29CE484222325);
    for (unsigned k = 0; k < N_IN; k++)
        mix(&gr->hash, in[k]);
    for (unsigned k = 0; k < N_OUT; k++)
        mix(&gr->hash, out[k]);
    gr->count++;
    if (dump && (!dump_only || !strcmp(dump_only, insns[g].name)))
        fprintf(dump, "%s %s %s %08llx %08llx %llx %016llx:%016llx %016llx:%016llx"
                " -> %016llx:%016llx %08llx %llx %llx\n",
                insns[g].name, rmname[rc], envname[env], (unsigned long long)in[0],
                (unsigned long long)in[1], (unsigned long long)in[2],
                (unsigned long long)in[4], (unsigned long long)in[3],
                (unsigned long long)in[6], (unsigned long long)in[5],
                (unsigned long long)out[1], (unsigned long long)out[0],
                (unsigned long long)out[2], (unsigned long long)out[3],
                (unsigned long long)out[4]);
}

static void put_mem(uint64_t lin, const uint64_t v[2])
{
    uint8_t b[16];
    for (unsigned i = 0; i < 16; i++)
        b[i] = (uint8_t)(v[i / 8] >> (8 * (i % 8)));
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), lin, b, 16) == UAM_OK, "memory at 0x%llx",
          (unsigned long long)lin);
}

static void run_insn(unsigned g, unsigned rc, unsigned env)
{
    const insn_def *d = &insns[g];
    for (unsigned k = 0; k < n_cases; k++) {
        const pcase *p = &cases[k];
        const uint64_t desc = p->desc;
        const unsigned reg = X86_SSE_REG(desc), rm = X86_SSE_RM(desc);
        const bool mem = X86_SSE_MEM(desc);
        const uint64_t lin = mem ? case_lin(p) : 0;
        const uint32_t mx = env_mxcsr(env, rc, p);
        const uint32_t fl = case_rflags(p);
        scramble(g * 1000003u + k);
        if (d->kind == K_SI2F) {
            if (mem)
                put_mem(lin, p->s);
            else
                wr(X86_OFF_GPR(rm), 64, p->s[0]);
        } else if (mem) {
            put_mem(lin, p->s);
        } else {
            wr(X86_OFF_XMM(rm), 64, p->s[0]);
            wr(X86_OFF_XMM(rm) + 8, 64, p->s[1]);
        }
        if (d->kind != K_F2SI) {
            wr(X86_OFF_XMM(reg), 64, p->d[0]);
            wr(X86_OFF_XMM(reg) + 8, 64, p->d[1]);
        }
        wr(X86_OFF_MXCSR, 32, mx);
        if (lifted >= 0)   /* as LDMXCSR keeps it: the unmasked cases' float on the helper */
            x86_update_code_key(cpu);
        x86_set_rflags(cpu, fl);
        x86_st(cpu)->pend_valid = false;
        x86_st(cpu)->pend_vec = 0;
        uint8_t before[X86_REGFILE_SIZE];
        memcpy(before, cpu->regfile, sizeof before);
        uint64_t s0 = 0, s1 = 0;
        if (d->kind == K_SI2F && !mem) {
            s0 = rd(X86_OFF_GPR(rm), 64);
        } else if (mem) {
            s0 = p->s[0];
            s1 = p->s[1];
        } else {
            s0 = rd(X86_OFF_XMM(rm), 64);
            s1 = rd(X86_OFF_XMM(rm) + 8, 64);
        }
        const uint32_t doff = d->kind == K_F2SI ? X86_OFF_GPR(reg) : X86_OFF_XMM(reg);
        const unsigned dlen = d->kind == K_F2SI ? 8 : 16;
        const uint64_t d0 = rd(doff, 64), d1 = dlen == 16 ? rd(doff + 8, 64) : 0;

        uam_status st = UAM_OK;
        if (lifted >= 0)
            st = lifted_exec(desc, lin, d->kind == K_CMP, d->name, k);
        else
            x86_h_sse(cpu, desc, lin, 0, &st);

        bool others = true;
        for (unsigned b = 0; b < X86_REGFILE_SIZE; b++) {
            bool allowed = (b >= doff && b < doff + dlen)
                        || (b >= X86_OFF_MXCSR && b < X86_OFF_MXCSR + 4)
                        || (d->kind == K_COMI && b >= X86_OFF_FLAG(0) && b < X86_OFF_RFLAGS_HI + 4);
            if (!allowed && cpu->regfile[b] != before[b])
                others = false;
        }
        CHECK(others, "%s %s %s case %u: another register written", d->name, rmname[rc],
              envname[env], k);
        const x86_state *xs = x86_st(cpu);
        const uint64_t in[N_IN] = { desc, mx, fl, d0, d1, s0, s1 };
        const uint64_t out[N_OUT] = { rd(doff, 64), dlen == 16 ? rd(doff + 8, 64) : 0,
                                      rd(X86_OFF_MXCSR, 32), x86_get_rflags(cpu),
                                      (uint64_t)st << 16 | (uint64_t)xs->pend_valid << 8
                                          | (xs->pend_valid ? xs->pend_vec : 0) };
        record(g, rc, env, in, out);
    }
}

static unsigned long total_cases;

static void run_all(void)
{
    for (unsigned g = 0; g < N_INSNS; g++) {
        gen_cases(g);
        for (unsigned rc = 0; rc < 4; rc++)
            for (unsigned env = 0; env < N_ENVS; env++) {
                run_insn(g, rc, env);
                total_cases += n_cases;
            }
    }
}

/* ---- the golden file ------------------------------------------------------------- */

static bool used(unsigned g, unsigned rc, unsigned env)
{
    return groups[g][rc][env].count != 0;
}

static int write_golden(const char *path)
{
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        return 1;
    }
    fprintf(fp, "# test_x86_sse_fp: instruction, rounding mode, MXCSR environment, cases, hash\n");
    for (unsigned g = 0; g < N_INSNS; g++)
        for (unsigned rc = 0; rc < 4; rc++)
            for (unsigned env = 0; env < N_ENVS; env++)
                if (used(g, rc, env))
                    fprintf(fp, "%s %s %s %u %016llx\n", insns[g].name, rmname[rc], envname[env],
                            groups[g][rc][env].count,
                            (unsigned long long)groups[g][rc][env].hash);
    fclose(fp);
    return 0;
}

static int find(const char *const *names, unsigned n, const char *s)
{
    for (unsigned k = 0; k < n; k++)
        if (!strcmp(names[k], s))
            return (int)k;
    return -1;
}

static unsigned n_groups;

static void check_golden(const char *path)
{
    FILE *fp = fopen(path, "r");
    CHECK(fp != NULL, "open %s", path);
    if (!fp)
        return;
    static bool seen[N_INSNS][4][N_ENVS];
    char line[256];
    while (fgets(line, sizeof line, fp)) {
        if (line[0] == '#' || line[0] == '\n')
            continue;
        char name[32], rms[8], envs[16];
        unsigned count;
        unsigned long long hash;
        if (sscanf(line, "%31s %7s %15s %u %llx", name, rms, envs, &count, &hash) != 5) {
            CHECK(0, "golden line: %s", line);
            continue;
        }
        int g = -1;
        for (unsigned k = 0; k < N_INSNS; k++)
            if (!strcmp(insns[k].name, name))
                g = (int)k;
        int rc = find(rmname, 4, rms), env = find(envname, N_ENVS, envs);
        if (g < 0 || rc < 0 || env < 0 || !used((unsigned)g, (unsigned)rc, (unsigned)env)) {
            CHECK(0, "golden line names no group: %s", line);
            continue;
        }
        const group *gr = &groups[g][rc][env];
        seen[g][rc][env] = true;
        CHECK(gr->count == count && gr->hash == hash,
              "%s %s %s: got %u cases hash %016llx, golden %u %016llx", name, rms, envs,
              gr->count, (unsigned long long)gr->hash, count, hash);
    }
    fclose(fp);
    for (unsigned g = 0; g < N_INSNS; g++)
        for (unsigned rc = 0; rc < 4; rc++)
            for (unsigned env = 0; env < N_ENVS; env++)
                if (used(g, rc, env)) {
                    n_groups++;
                    CHECK(seen[g][rc][env], "%s %s %s missing from the golden file",
                          insns[g].name, rmname[rc], envname[env]);
                }
}

/* ---- timing ------------------------------------------------------------------------- */

static uint64_t no_exec(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)env;
    (void)a;
    (void)b;
    (void)c;
    (void)st;
    return 0;
}

static uint64_t (*volatile exec_fn)(void *, uint64_t, uint64_t, uint64_t, uam_status *) =
    x86_h_sse;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

typedef struct tcase {
    uint64_t desc;
    uint32_t mxcsr;
    uint32_t off[4];
    uint64_t val[4];
} tcase;

#define T_PASSES 16u
#define T_RUNS   5u

/* Best of five: 16 passes over the cases, each writing four register words and MXCSR,
 * then the call through exec_fn. */
static uint64_t time_insn(const tcase *tc, unsigned n)
{
    uint64_t best = UINT64_MAX;
    for (unsigned run = 0; run < T_RUNS; run++) {
        uint64_t t0 = now_ns();
        for (unsigned pass = 0; pass < T_PASSES; pass++)
            for (unsigned k = 0; k < n; k++) {
                uam_status st = UAM_OK;
                wr(tc[k].off[0], 64, tc[k].val[0]);
                wr(tc[k].off[1], 64, tc[k].val[1]);
                wr(tc[k].off[2], 64, tc[k].val[2]);
                wr(tc[k].off[3], 64, tc[k].val[3]);
                wr(X86_OFF_MXCSR, 32, tc[k].mxcsr);
                exec_fn(cpu, tc[k].desc, 0, 0, &st);
            }
        uint64_t dt = now_ns() - t0;
        if (dt < best)
            best = dt;
    }
    return best;
}

static void print_row(const char *name, unsigned rc, unsigned n, uint64_t with,
                      uint64_t without, uint64_t calls)
{
    uint64_t net = with > without ? with - without : 0;
    uint64_t c100 = net * 100 / calls;
    printf("%s\t%s\t%u\t%llu.%02llu\n", name, rmname[rc], n,
           (unsigned long long)(c100 / 100), (unsigned long long)(c100 % 100));
    fflush(stdout);
}

/* Register operands, the clear environment; nearest and toward minus infinity. */
static void time_all(const char *only)
{
    printf("# insn\tmode\tcases\tns per helper call (best of %u, %u passes)\n", T_RUNS,
           T_PASSES);
    for (unsigned g = 0; g < N_INSNS; g++) {
        const insn_def *d = &insns[g];
        if ((only && strcmp(only, d->name)) || d->kind == K_RES)
            continue;
        gen_cases(g);
        tcase *tc = malloc(n_cases * sizeof *tc);
        if (!tc) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
        for (unsigned rc = 0; rc < 2; rc++) {
            for (unsigned k = 0; k < n_cases; k++) {
                const pcase *p = &cases[k];
                uint64_t desc = p->desc & ~(UINT64_C(1) << 20);   /* register forms */
                unsigned reg = X86_SSE_REG(desc), rm = X86_SSE_RM(desc);
                tc[k].desc = desc;
                tc[k].mxcsr = MX_MASKS | rc << 13;
                tc[k].off[0] = X86_OFF_XMM(rm);
                tc[k].off[1] = X86_OFF_XMM(rm) + 8;
                tc[k].off[2] = X86_OFF_XMM(reg);
                tc[k].off[3] = X86_OFF_XMM(reg) + 8;
                tc[k].val[0] = p->s[0];
                tc[k].val[1] = p->s[1];
                tc[k].val[2] = p->d[0];
                tc[k].val[3] = p->d[1];
                if (d->kind == K_SI2F) {
                    tc[k].off[0] = X86_OFF_GPR(rm);
                    tc[k].off[1] = X86_OFF_GPR(rm);
                    tc[k].val[1] = p->s[0];
                }
                if (rm == reg) {    /* the destination's words last would hide the source */
                    tc[k].val[2] = p->s[0];
                    tc[k].val[3] = p->s[1];
                }
            }
            exec_fn = x86_h_sse;
            uint64_t with = time_insn(tc, n_cases);
            exec_fn = no_exec;
            uint64_t without = time_insn(tc, n_cases);
            exec_fn = x86_h_sse;
            print_row(d->name, rc, n_cases, with, without, (uint64_t)n_cases * T_PASSES);
        }
        free(tc);
    }
}

int main(int argc, char **argv)
{
    const char *golden = NULL, *out = NULL;
    bool timing = false;
    if (argc >= 3 && !strcmp(argv[1], "--lifted")) {     /* then GOLDEN or --dump */
        lifted = lp_backend(argv[2]);
        argv[2] = argv[0];
        argv += 2;
        argc -= 2;
        if (lifted < 0 || argc < 2 || !strcmp(argv[1], "--write") || !strcmp(argv[1], "--time"))
            argc = 0;
    }
    if (argc >= 3 && !strcmp(argv[1], "--write")) {
        out = argv[2];
    } else if (argc >= 3 && !strcmp(argv[1], "--dump")) {
        dump = fopen(argv[2], "w");
        if (!dump) {
            perror(argv[2]);
            return 1;
        }
        dump_only = argc >= 4 ? argv[3] : NULL;
    } else if (argc >= 2 && !strcmp(argv[1], "--time")) {
        timing = true;
    } else if (argc == 2) {
        golden = argv[1];
    } else {
        fprintf(stderr, "usage: %s [--lifted interp|jit] GOLDEN | [--lifted interp|jit] --dump FILE"
                " [INSN] | --write FILE | --time [INSN]\n", argv[0]);
        return 2;
    }

    m = tm_new(&uam_isa_x86_64);
    if (!m || uam_bus_map_ram(uam_machine_bus(m), "ram", 0, RAM_SIZE) != UAM_OK
        || (lifted == 1 && !uam_machine_set_jit(m, true))) {
        fprintf(stderr, "machine init failed\n");
        return 1;
    }
    tm_seal_at(m, 0x1000);
    cpu = uam_machine_cpu(m, 0);
    x86_st(cpu)->cr4 |= CR4_OSFXSR;
    if (lifted >= 0) {
        lifted_mode();
        lp_init(&lp, m, L_CODE, L_CODE_SIZE, 0);
    }

    if (timing) {
        time_all(argc >= 3 ? argv[2] : NULL);
        free(cases);
        free(pairs);
        tm_free(m);
        return 0;
    }
    run_all();
    free(cases);
    free(pairs);
    if (dump) {
        fclose(dump);
        tm_free(m);
        return 0;
    }
    if (out) {
        int rc = write_golden(out);
        tm_free(m);
        return rc;
    }

    check_golden(golden);
    if (lifted >= 0) {
        CHECK(lp_backend_held(&lp, lifted), "the blocks did not run on the %s",
              lifted ? "JIT" : "interpreter");
        lp_fini(&lp);
    }
    tm_free(m);
    printf("test_x86_sse_fp%s%s: %u groups, %lu cases, %d checks, %d failed\n",
           lifted >= 0 ? " --lifted " : "", lifted == 0 ? "interp" : lifted == 1 ? "jit" : "",
           n_groups, total_cases, n_checks, n_failed);
    return n_failed ? 1 : 0;
}
