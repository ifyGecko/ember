/*
 * test_mips_fpu_pin.c - The MIPS FPU helpers (isa/mips32/mips_fpu.c) pinned per
 * instruction, rounding mode and FCSR environment: the same result bits, FCSR, status and
 * fault on every host and in every build. Every instruction of the helper (ADD SUB MUL
 * DIV SQRT ABS MOV NEG RECIP RSQRT, ROUND TRUNC CEIL FLOOR to .W and .L, CVT.W, CVT.L,
 * CVT.S.D, CVT.D.S, CVT.S/D from W and L, MOVF MOVT MOVZ MOVN, the sixteen C.cond, MADD MSUB
 * NMADD NMSUB, in .S and .D where they exist), a set of reserved encodings, CFC1 and CTC1
 * run over the edge values of both formats (zeros, subnormals, infinities, quiet and
 * signalling NaNs of the legacy convention and the words the other convention would read
 * the other way), a fixed-seed random set and cases built where results are hardest to get
 * right (cancellation down to an exact zero, ties, overflow and underflow boundaries, the
 * conversion limits, perfect squares, the multiply-adds' near-cancellation), in the four
 * rounding modes and four FCSR environments:
 *
 *   clear    FCSR = RM, nothing enabled
 *   sticky   random Flags, Cause and condition codes already set, nothing enabled
 *   enables  a nonzero subset of the Enables, random sticky bits half the time
 *   fs       FS set, a random subset of the Enables (none one time in four), random
 *            sticky bits half the time
 *
 * Status.FR (the register model) is a bit of each case. The cases of one (instruction,
 * mode, environment) hash to one line of tests/unit/mips_fpu_pin_golden.txt. The operands,
 * registers and environment bits of a case do not depend on the mode, so two modes' dumps
 * line up case by case. Every case also checks that the helper changes nothing but the
 * destination's 64-bit slot and the FCSR (both hashed). CFC1 and CTC1 run once a mode.
 *
 *   test_mips_fpu_pin GOLDEN              check against the golden file
 *   test_mips_fpu_pin --write FILE        write the hashes (a new golden file; by hand only)
 *   test_mips_fpu_pin --dump FILE [INSN]  write every case, one per line (or only INSN's)
 *   test_mips_fpu_pin --time [INSN]       ns per helper call over each group's cases
 *   test_mips_fpu_pin --lifted interp|jit GOLDEN | --dump FILE [INSN]
 *                                         the same cases through lifted code
 *                                         (lifted_pin.h): each case's instruction in guest
 *                                         memory (kseg0), run on the interpreter or the JIT,
 *                                         checked against the same golden file
 *
 * Through lifted code, a case whose instruction raises an exception stops there (the
 * exception is not delivered) and is recorded as the helper's run records it: status
 * UAM_ERR_ILLEGAL (the only one the FPU helpers fail with) and the hart's helper fault;
 * a Reserved Instruction the lifter raises itself (COP1 formats it does not hand to the
 * helper) is the helper's MIPS_HF_RI. CFC1 reads into a general register, CTC1 writes
 * from one (the helper's return value, always 0 for CTC1, is recorded as 0). The code key
 * is kept after a case's FCSR is written as CTC1 keeps it (its enabled cases' float on the
 * helper), and the F ops' flags are folded after each run, before FCSR is read.
 *
 * Integer arithmetic only: the test uses no floating point of the host, so nothing in it
 * depends on the host's rounding or flags. Every random draw is a statement of its own.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "lifted_pin.h"
#include "test_machine.h"
#include "uam/isa/mips32.h"
#include "mips.h"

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
    K_AB,       /* fd = fs op ft */
    K_A,        /* fd = f(fs) */
    K_CMP,      /* FCC[cc] = fs cond ft */
    K_MOVCF,    /* MOVF / MOVT fd, fs, cc */
    K_MOVZN,    /* MOVZ / MOVN fd, fs, rt */
    K_FROMI,    /* CVT.S / CVT.D from W or L */
    K_MADD,     /* fd = +-(fs * ft +- fr) */
    K_RI,       /* reserved encodings */
    K_CFC1,
    K_CTC1,
};

/* What the operands are built for. */
enum special { S_NONE, S_ADD, S_MUL, S_DIV, S_SQRT, S_CVTS, S_TOI, S_EST };

/* The operand formats: the source's, and whether a result is 32 bits wide. */
enum { O_S, O_D, O_W, O_L };

typedef struct insn_def {
    const char *name;
    unsigned    kind;
    uint32_t    op;         /* the instruction word with every register field zero */
    unsigned    src;        /* O_*: the operands' format */
    unsigned    special;
} insn_def;

#define C1(fmt, fn)   (0x11u << 26 | (uint32_t)(fmt) << 21 | (uint32_t)(fn))
#define C1X(kind, f3) (0x13u << 26 | (uint32_t)(kind) << 3 | (uint32_t)(f3))
#define CC(cond, fmt, name) { name, K_CMP, C1(fmt, 48 + (cond)), (fmt) == 16 ? O_S : O_D, S_NONE }

/* In this order in the golden file. */
static const insn_def insns[] = {
    { "add.s",     K_AB,  C1(16, 0),  O_S, S_ADD },
    { "add.d",     K_AB,  C1(17, 0),  O_D, S_ADD },
    { "sub.s",     K_AB,  C1(16, 1),  O_S, S_ADD },
    { "sub.d",     K_AB,  C1(17, 1),  O_D, S_ADD },
    { "mul.s",     K_AB,  C1(16, 2),  O_S, S_MUL },
    { "mul.d",     K_AB,  C1(17, 2),  O_D, S_MUL },
    { "div.s",     K_AB,  C1(16, 3),  O_S, S_DIV },
    { "div.d",     K_AB,  C1(17, 3),  O_D, S_DIV },
    { "sqrt.s",    K_A,   C1(16, 4),  O_S, S_SQRT },
    { "sqrt.d",    K_A,   C1(17, 4),  O_D, S_SQRT },
    { "abs.s",     K_A,   C1(16, 5),  O_S, S_NONE },
    { "abs.d",     K_A,   C1(17, 5),  O_D, S_NONE },
    { "mov.s",     K_A,   C1(16, 6),  O_S, S_NONE },
    { "mov.d",     K_A,   C1(17, 6),  O_D, S_NONE },
    { "neg.s",     K_A,   C1(16, 7),  O_S, S_NONE },
    { "neg.d",     K_A,   C1(17, 7),  O_D, S_NONE },
    { "round.l.s", K_A,   C1(16, 8),  O_S, S_TOI },
    { "round.l.d", K_A,   C1(17, 8),  O_D, S_TOI },
    { "trunc.l.s", K_A,   C1(16, 9),  O_S, S_TOI },
    { "trunc.l.d", K_A,   C1(17, 9),  O_D, S_TOI },
    { "ceil.l.s",  K_A,   C1(16, 10), O_S, S_TOI },
    { "ceil.l.d",  K_A,   C1(17, 10), O_D, S_TOI },
    { "floor.l.s", K_A,   C1(16, 11), O_S, S_TOI },
    { "floor.l.d", K_A,   C1(17, 11), O_D, S_TOI },
    { "round.w.s", K_A,   C1(16, 12), O_S, S_TOI },
    { "round.w.d", K_A,   C1(17, 12), O_D, S_TOI },
    { "trunc.w.s", K_A,   C1(16, 13), O_S, S_TOI },
    { "trunc.w.d", K_A,   C1(17, 13), O_D, S_TOI },
    { "ceil.w.s",  K_A,   C1(16, 14), O_S, S_TOI },
    { "ceil.w.d",  K_A,   C1(17, 14), O_D, S_TOI },
    { "floor.w.s", K_A,   C1(16, 15), O_S, S_TOI },
    { "floor.w.d", K_A,   C1(17, 15), O_D, S_TOI },
    { "movf.s",    K_MOVCF, C1(16, 17),          O_S, S_NONE },
    { "movt.s",    K_MOVCF, C1(16, 17) | 1u << 16, O_S, S_NONE },
    { "movf.d",    K_MOVCF, C1(17, 17),          O_D, S_NONE },
    { "movt.d",    K_MOVCF, C1(17, 17) | 1u << 16, O_D, S_NONE },
    { "movz.s",    K_MOVZN, C1(16, 18), O_S, S_NONE },
    { "movz.d",    K_MOVZN, C1(17, 18), O_D, S_NONE },
    { "movn.s",    K_MOVZN, C1(16, 19), O_S, S_NONE },
    { "movn.d",    K_MOVZN, C1(17, 19), O_D, S_NONE },
    { "recip.s",   K_A,   C1(16, 21), O_S, S_EST },
    { "recip.d",   K_A,   C1(17, 21), O_D, S_EST },
    { "rsqrt.s",   K_A,   C1(16, 22), O_S, S_EST },
    { "rsqrt.d",   K_A,   C1(17, 22), O_D, S_EST },
    { "cvt.s.d",   K_A,   C1(17, 32), O_D, S_CVTS },
    { "cvt.d.s",   K_A,   C1(16, 33), O_S, S_NONE },
    { "cvt.w.s",   K_A,   C1(16, 36), O_S, S_TOI },
    { "cvt.w.d",   K_A,   C1(17, 36), O_D, S_TOI },
    { "cvt.l.s",   K_A,   C1(16, 37), O_S, S_TOI },
    { "cvt.l.d",   K_A,   C1(17, 37), O_D, S_TOI },
    { "cvt.s.w",   K_FROMI, C1(20, 32), O_W, S_NONE },
    { "cvt.d.w",   K_FROMI, C1(20, 33), O_W, S_NONE },
    { "cvt.s.l",   K_FROMI, C1(21, 32), O_L, S_NONE },
    { "cvt.d.l",   K_FROMI, C1(21, 33), O_L, S_NONE },
    CC(0, 16, "c.f.s"),    CC(0, 17, "c.f.d"),    CC(1, 16, "c.un.s"),   CC(1, 17, "c.un.d"),
    CC(2, 16, "c.eq.s"),   CC(2, 17, "c.eq.d"),   CC(3, 16, "c.ueq.s"),  CC(3, 17, "c.ueq.d"),
    CC(4, 16, "c.olt.s"),  CC(4, 17, "c.olt.d"),  CC(5, 16, "c.ult.s"),  CC(5, 17, "c.ult.d"),
    CC(6, 16, "c.ole.s"),  CC(6, 17, "c.ole.d"),  CC(7, 16, "c.ule.s"),  CC(7, 17, "c.ule.d"),
    CC(8, 16, "c.sf.s"),   CC(8, 17, "c.sf.d"),   CC(9, 16, "c.ngle.s"), CC(9, 17, "c.ngle.d"),
    CC(10, 16, "c.seq.s"), CC(10, 17, "c.seq.d"), CC(11, 16, "c.ngl.s"), CC(11, 17, "c.ngl.d"),
    CC(12, 16, "c.lt.s"),  CC(12, 17, "c.lt.d"),  CC(13, 16, "c.nge.s"), CC(13, 17, "c.nge.d"),
    CC(14, 16, "c.le.s"),  CC(14, 17, "c.le.d"),  CC(15, 16, "c.ngt.s"), CC(15, 17, "c.ngt.d"),
    { "madd.s",    K_MADD, C1X(4, 0), O_S, S_NONE },
    { "madd.d",    K_MADD, C1X(4, 1), O_D, S_NONE },
    { "msub.s",    K_MADD, C1X(5, 0), O_S, S_NONE },
    { "msub.d",    K_MADD, C1X(5, 1), O_D, S_NONE },
    { "nmadd.s",   K_MADD, C1X(6, 0), O_S, S_NONE },
    { "nmadd.d",   K_MADD, C1X(6, 1), O_D, S_NONE },
    { "nmsub.s",   K_MADD, C1X(7, 0), O_S, S_NONE },
    { "nmsub.d",   K_MADD, C1X(7, 1), O_D, S_NONE },
    { "reserved",  K_RI,   0,         O_D, S_NONE },
    { "cfc1",      K_CFC1, 0,         O_W, S_NONE },
    { "ctc1",      K_CTC1, 0,         O_W, S_NONE },
};
#define N_INSNS (sizeof insns / sizeof insns[0])

enum { E_CLEAR, E_STICKY, E_ENABLES, E_FS, N_ENVS };
static const char *const envname[N_ENVS] = { "clear", "sticky", "enables", "fs" };
static const char *const rmname[4] = { "rn", "rz", "rp", "rm" };   /* FCSR.RM 0..3 */

static bool is_single(const insn_def *d) { return d->src == O_S; }

/* ---- the values ------------------------------------------------------------------- */

/* binary64 edges. Legacy NaNs: the top fraction bit set means signalling. */
static const uint64_t E[] = {
    0x0000000000000000, 0x8000000000000000,     /* +0, -0 */
    0x7FF0000000000000, 0xFFF0000000000000,     /* +inf, -inf */
    0x7FF7FFFFFFFFFFFF, 0x7FF0000000000001,     /* quiet NaNs: the default, a low payload */
    0xFFF00000DEAD0000, 0x7FF4000000000000,     /* a negative quiet NaN, one of high payload */
    0x7FF8000000000000, 0x7FFC000012340000,     /* signalling NaNs (IEEE's quiet words) */
    0xFFF8000000000001, 0x7FFFFFFFFFFFFFFF,     /* a negative one; the largest */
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
    0x7FBFFFFF, 0x7F800001, 0xFF812345, 0x7FA00000,     /* quiet NaNs (legacy) */
    0x7FC00000, 0x7FC00123, 0xFFE00000, 0x7FFFFFFF,     /* signalling NaNs (legacy) */
    0x3F800000, 0xBF800000, 0x3FC00000, 0xBFC00000,     /* 1, -1, 1.5, -1.5 */
    0x40000000, 0x40400000, 0x3DCCCCCD, 0xBDCCCCCD,     /* 2, 3, 0.1, -0.1 */
    0x3F800001, 0x3F7FFFFF, 0x3F000000, 0xBF000000,     /* 1 + ulp, 1 - ulp/2, +-0.5 */
    0x40200000, 0x40800000, 0x3FC00001, 0x3E800000,     /* 2.5, 4, 1.5 + ulp, 0.25 */
    0x00800000, 0x807FFFFF, 0x00000001, 0x80000001,     /* FLT_MIN, -(largest sub), smallest */
    0x00C00000, 0x00400000, 0x00800001, 0x007FFFFF,     /* 1.5 FLT_MIN, a sub, MIN + ulp, largest */
    0x7F7FFFFF, 0xFF7FFFFF, 0x7F000000, 0x5F000000,     /* +-FLT_MAX, 2^127, 2^63 */
    0x1F800000, 0x1F000000, 0x4EFFFFFF, 0x4F000000,     /* 2^-64, 2^-65, below 2^31, 2^31 */
    0xCF000000, 0xCF000001, 0x5EFFFFFF, 0xDF000000,     /* -2^31, below, below 2^63, -2^63 */
    0x4B000001, 0x4AFFFFFF, 0x3F400000, 0xBFA00000,     /* 2^23 + 1, below, 0.75, -1.25 */
};
#define N_SE (sizeof SE / sizeof SE[0])

/* Subsets for three operands, taken in all triples. */
static const uint64_t E3[] = {
    0x0000000000000000, 0x8000000000000000, 0x7FF0000000000000, 0xFFF0000000000000,
    0x7FF0000000000001, 0x7FF8000000000000, 0x3FF0000000000000, 0xBFF0000000000000,
    0x3FF8000000000000, 0x3FB999999999999A, 0x0010000000000000, 0x800FFFFFFFFFFFFF,
    0x7FEFFFFFFFFFFFFF, 0x0000000000000001, 0x3FF0000000000001,
};
#define N_E3 (sizeof E3 / sizeof E3[0])
static const uint32_t SE3[] = {
    0x00000000, 0x80000000, 0x7F800000, 0xFF800000, 0x7F800001, 0x7FC00000, 0x3F800000,
    0xBF800000, 0x3FC00000, 0x3DCCCCCD, 0x00800000, 0x807FFFFF, 0x7F7FFFFF, 0x00000001,
    0x3F800001,
};
#define N_SE3 (sizeof SE3 / sizeof SE3[0])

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

/* The 128-bit product of two 64-bit values, in 32-bit halves. */
static void mul64(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo)
{
    uint64_t a0 = a & 0xFFFFFFFFu, a1 = a >> 32, b0 = b & 0xFFFFFFFFu, b1 = b >> 32;
    uint64_t p00 = a0 * b0, p01 = a0 * b1, p10 = a1 * b0, p11 = a1 * b1;
    uint64_t mid = (p00 >> 32) + (p01 & 0xFFFFFFFFu) + (p10 & 0xFFFFFFFFu);
    *lo = (mid << 32) | (p00 & 0xFFFFFFFFu);
    *hi = p11 + (p01 >> 32) + (p10 >> 32) + (mid >> 32);
}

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

/* -(A * B) truncated to the format (or +(A * B) when `plus`), nudged by n units in its
 * last place; 0 when A, B or the result is not normal. */
static uint64_t neg_product(uint64_t A, uint64_t B, bool single, bool plus, int n)
{
    uint64_t ma, mb;
    int ea, eb;
    if (single) {
        unsigned fa = efield_s((uint32_t)A), fb = efield_s((uint32_t)B);
        if (fa == 0 || fa == 0xFF || fb == 0 || fb == 0xFF)
            return 0;
        ma = (A & 0x7FFFFF) | 0x800000;
        mb = (B & 0x7FFFFF) | 0x800000;
        ea = (int)fa - 127 - 23;
        eb = (int)fb - 127 - 23;
        uint64_t p = ma * mb;                       /* < 2^48 */
        int e = ea + eb;
        while (p >= UINT64_C(1) << 24) {
            p >>= 1;
            e++;
        }
        int64_t m = (int64_t)p + n;
        if (m < (INT64_C(1) << 23) || m >= (INT64_C(1) << 24))
            m = (int64_t)p;
        bool neg = (((A ^ B) >> 31) & 1) ^ !plus;
        return pack24(neg, (uint64_t)m, e);
    }
    unsigned fa = efield(A), fb = efield(B);
    if (fa == 0 || fa == 0x7FF || fb == 0 || fb == 0x7FF)
        return 0;
    ma = (A & FRAC) | (UINT64_C(1) << 52);
    mb = (B & FRAC) | (UINT64_C(1) << 52);
    uint64_t hi, lo;
    mul64(ma, mb, &hi, &lo);            /* < 2^106: hi < 2^42 */
    unsigned s = (hi >> 41) ? 53 : 52;
    uint64_t t = hi << (64 - s) | lo >> s;
    int64_t m = (int64_t)t + n;
    if (m < (INT64_C(1) << 52) || m >= (INT64_C(1) << 53))
        m = (int64_t)t;
    bool neg = ((A ^ B) >> 63) ^ !plus;
    return pack53(neg, (uint64_t)m, (int)fa + (int)fb - 2150 + (int)s);
}

/* ---- the cases ---------------------------------------------------------------------- */

typedef struct pcase {
    uint64_t a, b, c;   /* fs, ft, fr (FROMI: the integer in a; CFC1/CTC1: the value in a) */
    uint32_t imm;       /* the compare's cc, MOVF/MOVT's cc, the reserved word, CFC1's fs */
    uint64_t r1, r2;    /* environment bits, registers, FR, the GPR of MOVZ/MOVN */
} pcase;

static pcase *cases;
static unsigned n_cases, cap_cases;

static void push(uint64_t a, uint64_t b, uint64_t c, uint32_t imm)
{
    if (n_cases == cap_cases) {
        cap_cases = cap_cases ? 2 * cap_cases : 4096;
        cases = realloc(cases, cap_cases * sizeof *cases);
        if (!cases) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
    }
    pcase *p = &cases[n_cases++];
    p->a = a;
    p->b = b;
    p->c = c;
    p->imm = imm;
    p->r1 = rng();
    p->r2 = rng();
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
            push(A, B, 0, 0);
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
            push(A, B, 0, 0);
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
            push(A, B, 0, 0);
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
            push(x, 0, 0, 0);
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
            push(x, 0, 0, 0);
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
                const bool neg = below(2);
                const int off = (int)below(3) - 1;
                x = single ? (neg ? 0xDF000000u : 0x5F000000u) + (uint32_t)off
                           : (neg ? UINT64_C(0xC3E0000000000000) : UINT64_C(0x43E0000000000000))
                             + (uint64_t)(int64_t)off;
            }
            if (single)
                x &= 0xFFFFFFFFu;
            push(x, 0, 0, 0);
        }
        break;
    case S_EST:
        for (unsigned k = 0; k < 1000; k++) {
            uint64_t r = rng();
            uint64_t x = single ? with_exp_s((uint32_t)r, below(256)) : with_exp(r, below(2048));
            push(x, 0, 0, 0);
        }
        break;
    default:
        break;
    }
}

/* An integer for CVT from W or L. */
static uint64_t rnd_int(bool l)
{
    static const uint64_t edge[] = { 0, 1, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 16777217, 16777216,
                                     UINT64_C(1) << 63, ~UINT64_C(0), (UINT64_C(1) << 53) + 1,
                                     UINT64_C(0x7FFFFFFFFFFFFFFF), UINT64_C(0xFFFFFFFFFF000001) };
    uint64_t r = rng();
    unsigned k = below(8);
    uint64_t v;
    if (k == 0)
        v = edge[below(sizeof edge / sizeof edge[0])];
    else if (k == 1)
        v = r >> below(64);                         /* any magnitude */
    else if (k == 2)
        v = 0 - (r >> below(64));
    else
        v = r;
    return l ? v : v & 0xFFFFFFFFu;
}

static void gen_group(unsigned g)
{
    const insn_def *d = &insns[g];
    const bool single = is_single(d);
    n_cases = 0;
    rng_state = UINT64_C(0xF4F4) + g * UINT64_C(1000003);
    switch (d->kind) {
    case K_AB:
    case K_CMP:
        if (single)
            for (unsigned a = 0; a < N_SE; a++)
                for (unsigned b = 0; b < N_SE; b++)
                    push(SE[a], SE[b], 0, below(8));
        else
            for (unsigned a = 0; a < N_E; a++)
                for (unsigned b = 0; b < N_E; b++)
                    push(E[a], E[b], 0, below(8));
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t A = rnd_op(single);
            uint64_t B = rnd_op(single);
            unsigned cc = below(8);
            if (d->kind == K_CMP && k % 4 == 0) {
                uint64_t flip = below(2) ? (single ? 0x80000000u : SIGN) : 0;
                int n = (int)below(5) - 2;
                B = (A ^ flip) + (uint64_t)(int64_t)n;
                if (single)
                    B &= 0xFFFFFFFFu;
            }
            push(A, B, 0, cc);
        }
        gen_special(d);
        break;
    case K_A:
        if (single)
            for (unsigned a = 0; a < N_SE; a++)
                push(SE[a], 0, 0, 0);
        else
            for (unsigned a = 0; a < N_E; a++)
                push(E[a], 0, 0, 0);
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t A = rnd_op(single);
            push(A, 0, 0, 0);
        }
        gen_special(d);
        break;
    case K_MOVCF:
    case K_MOVZN:
        for (unsigned k = 0; k < 1000; k++) {
            uint64_t A = rnd_op(single);
            unsigned cc = below(8);
            push(A, 0, 0, cc);
        }
        break;
    case K_FROMI:
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t v = rnd_int(d->src == O_L);
            push(v, 0, 0, 0);
        }
        break;
    case K_MADD:
        if (single)
            for (unsigned a = 0; a < N_SE3; a++)
                for (unsigned b = 0; b < N_SE3; b++)
                    for (unsigned c = 0; c < N_SE3; c++)
                        push(SE3[a], SE3[b], SE3[c], 0);
        else
            for (unsigned a = 0; a < N_E3; a++)
                for (unsigned b = 0; b < N_E3; b++)
                    for (unsigned c = 0; c < N_E3; c++)
                        push(E3[a], E3[b], E3[c], 0);
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t A = rnd_op(single);
            uint64_t B = rnd_op(single);
            uint64_t C = rnd_op(single);
            push(A, B, C, 0);
        }
        /* fr near -(fs * ft) or +(fs * ft): cancellation after the rounded product */
        for (unsigned k = 0; k < 2500; k++) {
            uint64_t A = rnd_op(single);
            uint64_t B = rnd_op(single);
            if (k % 3 == 0) {
                if (single) {
                    A = with_exp_s((uint32_t)A, 127 - 20 + below(40));
                    B = with_exp_s((uint32_t)B, 127 - 20 + below(40));
                } else {
                    A = with_exp(A, 1023 - 20 + below(40));
                    B = with_exp(B, 1023 - 20 + below(40));
                }
            }
            int n = (int)below(5) - 2;
            if (k % 5 == 0)
                n = 0;
            bool plus = below(2);
            uint64_t C = neg_product(A, B, single, plus, n);
            if (!C)
                C = rnd_op(single);
            push(A, B, C, 0);
        }
        break;
    case K_RI:
        /* COP1 formats other than S D W L, functions with no instruction, CVT.S.S, CVT.D.D,
         * CVT.S/D from W/L with other functions, MOVF/MOVT with bit 17 set, compares with
         * bits 7:6 set, COP1X functions with no instruction (and formats other than S D) */
        for (unsigned k = 0; k < 2000; k++) {
            uint32_t r = (uint32_t)rng();
            static const uint8_t fmts[] = { 0x12, 0x13, 0x16, 0x17, 0x1F };
            static const uint8_t bad_sd[] = { 16, 20, 23, 24, 25, 26, 27, 28, 29, 30, 31, 34, 35,
                                              38, 39, 40, 41, 42, 43, 44, 45, 46, 47 };
            uint32_t w;
            switch (below(6)) {
            case 0:
                w = C1(fmts[below(sizeof fmts)], r & 0x3F);
                break;
            case 1: {
                const unsigned fmt = below(2) ? 16 : 17;
                w = C1(fmt, bad_sd[below(sizeof bad_sd)]);
                break;
            }
            case 2:
                w = below(2) ? C1(16, 32) : C1(17, 33);
                break;
            case 3: {
                unsigned fn = r & 0x3F;
                if (fn == 32 || fn == 33)
                    fn = 0;
                w = C1(below(2) ? 20 : 21, fn);
                break;
            }
            case 4: {
                const bool movcf = below(2);
                const unsigned fmt = 16 + below(2);
                w = movcf ? C1(fmt, 17) | 1u << 17 : C1(fmt, 48 + (r & 15)) | (1u + below(3)) << 6;
                break;
            }
            default: {
                unsigned fn = r & 0x3F;
                if (fn >> 3 >= 4 && (fn & 7) <= 1)
                    fn = (fn & 7) | 3u << 3;                /* PREFX's and reserved kinds */
                if (fn == 0 || fn == 1 || fn == 5 || fn == 8 || fn == 9 || fn == 13 || fn == 15)
                    fn = 0x22;                              /* the lifter's own forms */
                w = 0x13u << 26 | fn;
                break;
            }
            }
            uint64_t A = rnd_d();
            uint64_t B = rnd_d();
            uint64_t C = rnd_d();
            push(A, B, C, w);
        }
        break;
    case K_CFC1:
        for (unsigned k = 0; k < 512; k++) {
            static const uint8_t regs[] = { 0, 25, 26, 28, 31, 1, 24, 27, 29, 30 };
            unsigned fs = regs[k % 10];
            push(0, 0, 0, fs);
        }
        break;
    case K_CTC1:
        for (unsigned k = 0; k < 1024; k++) {
            static const uint8_t regs[] = { 25, 26, 28, 31, 0, 1, 24, 27, 29, 30 };
            unsigned fs = regs[k % 10];
            uint64_t v = rng() & 0xFFFFFFFFu;
            if (k % 3 == 0)
                v &= ~UINT64_C(0x3F000);                    /* no Cause: no trap */
            push(v, 0, 0, fs);
        }
        break;
    }
}

/* ---- running and recording --------------------------------------------------------- */

static uam_machine *m;
static uam_cpu *cpu;
static int cur_fr = -1;

#define STICKY_BITS 0xFE83F07Cu     /* FCC7..1, FCC0, Cause, Flags */
#define FCSR_FS_BIT (1u << 24)
#define SENTINEL UINT64_C(0x5A5A5A5A5A5A5A5A)

/* The FCSR a case starts from in environment env and mode rm. */
static uint32_t env_fcsr(unsigned env, unsigned rm, const pcase *p)
{
    uint32_t r1 = (uint32_t)p->r1, sticky = (uint32_t)p->r2 & STICKY_BITS;
    switch (env) {
    case E_CLEAR:
        return rm;
    case E_STICKY:
        return rm | sticky;
    case E_ENABLES: {
        uint32_t en = r1 & 0x1F;
        if (!en)
            en = 1u << ((r1 >> 5) % 5);
        return rm | en << 7 | ((r1 >> 8) & 1 ? sticky : 0);
    }
    default: {
        uint32_t en = (r1 >> 10) & 3 ? r1 & 0x1F : 0;
        return rm | FCSR_FS_BIT | en << 7 | ((r1 >> 8) & 1 ? sticky : 0);
    }
    }
}

/* The registers of case k: fd, fs, ft, fr distinct, but fd = fs (ft) once in 64. */
static void regs_of(unsigned k, unsigned *d, unsigned *s, unsigned *t, unsigned *r)
{
    *d = k % 32;
    *s = (k + 9) % 32;
    *t = (k + 17) % 32;
    *r = (k + 25) % 32;
    if (k % 64 == 63)
        *d = *s;
    else if (k % 64 == 31)
        *d = *t;
}

static bool fr_of(const pcase *p) { return (p->r1 >> 16) & 1; }

/* With FR = 0 a double's registers are even (the odd ones, which the code reads as the
 * pair, once in eight). */
static unsigned reg_for(unsigned n, bool fr, bool dbl, const pcase *p)
{
    if (!fr && dbl && ((p->r1 >> 17) & 7))
        return n & ~1u;
    return n;
}

static bool dbl_operand(const insn_def *d) { return d->src == O_D || d->src == O_L; }

/* The instruction word of case k with its registers. */
static uint32_t encode(const insn_def *d, unsigned k, const pcase *p, unsigned *rd, unsigned *rs,
                       unsigned *rt, unsigned *rr)
{
    unsigned fd, fs, ft, fr;
    regs_of(k, &fd, &fs, &ft, &fr);
    const bool frm = fr_of(p), dbl = dbl_operand(d);
    fs = reg_for(fs, frm, dbl, p);
    ft = reg_for(ft, frm, dbl, p);
    fr = reg_for(fr, frm, dbl, p);
    fd = reg_for(fd, frm, true, p);
    *rd = fd;
    *rs = fs;
    *rt = ft;
    *rr = fr;
    switch (d->kind) {
    case K_AB:   return d->op | ft << 16 | fs << 11 | fd << 6;
    case K_A:
    case K_FROMI: return d->op | fs << 11 | fd << 6;
    case K_CMP:  return d->op | ft << 16 | fs << 11 | p->imm << 8;
    case K_MOVCF: return d->op | p->imm << 18 | fs << 11 | fd << 6;
    case K_MOVZN: {
        unsigned gpr = (unsigned)(p->r1 >> 24) % 32;
        *rt = gpr;
        return d->op | gpr << 16 | fs << 11 | fd << 6;
    }
    case K_MADD: return d->op | fr << 21 | ft << 16 | fs << 11 | fd << 6;
    case K_RI:   return p->imm | ft << 16 | fs << 11 | fd << 6;
    default:     return 0;
    }
}

/* Fill the register file with a pattern of the case's. */
static void scramble(uint32_t seed)
{
    uint32_t x = seed * 2654435761u + 1;
    for (unsigned i = 0; i < MIPS_REGFILE_SIZE; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        cpu->regfile[i] = (uint8_t)x;
    }
}

static void set_fr(bool fr)
{
    if ((int)fr != cur_fr) {
        cpu->isa->sysreg_write(cpu, CP0_STATUS, ST_CU1 | (fr ? ST_FR : 0));
        cur_fr = fr;
    }
}

static uint64_t rd(uint32_t off, unsigned w) { return uam_cpu_reg_read(cpu, off, w); }

/* ---- through lifted code -------------------------------------------------------------- */

static int lifted = -1;     /* the backend of --lifted: 0 the interpreter, 1 the JIT */
static lp_ctx lp;

#define L_RAM       0x00100000u
#define L_CODE      0x00010000u
#define L_KSEG0     UINT64_C(0x80000000)
#define L_CTL_GPR   2u          /* CFC1's and CTC1's general register */

/* Run the instruction word through lifted code, followed by BREAK: the status and the
 * helper fault of the helper's run. */
static uam_status lifted_exec(uint32_t insn, uint8_t *hf, const char *name, unsigned k)
{
    uint8_t code[4], stop[4];
    for (unsigned i = 0; i < 4; i++) {
        code[i] = (uint8_t)(insn >> (8 * i));               /* little-endian (MZ) */
        stop[i] = (uint8_t)(UINT32_C(0x0000000D) >> (8 * i));   /* BREAK */
    }
    uint64_t at = lp_place(&lp, code, 4, stop, 4);
    *hf = mips_st(cpu)->hfault;
    const int r = lp_run(&lp, at, at + 4);
    uam_cpu_fp_fold(cpu);   /* FCSR as the guest would read it */
    switch (r) {
    case LP_DONE:
        *hf = mips_st(cpu)->hfault;
        return UAM_OK;
    case LP_FAULT:
        if (lp.exc.kind == UAM_EXC_HELPER) {
            *hf = mips_st(cpu)->hfault;
            return UAM_ERR_ILLEGAL;
        }
        if (lp.exc.kind == UAM_EXC_TRAP && lp.exc.cause == EXC_RI) {
            *hf = MIPS_HF_RI;
            return UAM_ERR_ILLEGAL;
        }
        /* fall through */
    default:
        CHECK(0, "%s case %u (0x%08x): lifted run stopped with exception kind %d cause %llu at 0x%llx",
              name, k, (unsigned)insn, lp.n_exc ? (int)lp.exc.kind : -1,
              (unsigned long long)lp.exc.cause, (unsigned long long)cpu->pc);
        *hf = 0xEE;
        return (uam_status)0x7EEE;
    }
}
static void wr(uint32_t off, unsigned w, uint64_t v) { uam_cpu_reg_write(cpu, off, w, v); }

/* The 64-bit slot that holds register n. */
static uint32_t slot_of(unsigned n, bool fr) { return MIPS_FPR_OFF(fr ? n : n & ~1u); }

/* Write an operand of format src into register n (a single into its word of the slot). */
static void put(unsigned n, bool fr, unsigned src, uint64_t v)
{
    if (src == O_S || src == O_W)
        wr(fr ? MIPS_FPR_OFF(n) : MIPS_FPR_OFF(n & ~1u) + 4u * (n & 1u), 32, v);
    else
        wr(slot_of(n, fr), 64, v);
}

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
#define N_OUT 3

static void record(unsigned g, unsigned rm, unsigned env, const uint64_t in[N_IN],
                   const uint64_t out[N_OUT])
{
    group *gr = &groups[g][rm][env];
    for (unsigned k = 0; k < N_IN; k++)
        mix(&gr->hash, in[k]);
    for (unsigned k = 0; k < N_OUT; k++)
        mix(&gr->hash, out[k]);
    gr->count++;
    if (dump && (!dump_only || !strcmp(dump_only, insns[g].name)))
        fprintf(dump, "%s %s %s %08llx %08llx %llx %016llx %016llx %016llx %016llx"
                " -> %016llx %08llx %llx\n",
                insns[g].name, rmname[rm], envname[env], (unsigned long long)in[0],
                (unsigned long long)in[1], (unsigned long long)in[2],
                (unsigned long long)in[3], (unsigned long long)in[4],
                (unsigned long long)in[5], (unsigned long long)in[6],
                (unsigned long long)out[0], (unsigned long long)out[1],
                (unsigned long long)out[2]);
}

/* CFC1 / CTC1: the value read (written), FCSR after, status and fault. */
static void run_ctl(unsigned g, unsigned rm, unsigned env)
{
    const insn_def *d = &insns[g];
    for (unsigned k = 0; k < n_cases; k++) {
        const pcase *p = &cases[k];
        const uint32_t fcsr = env_fcsr(env, rm, p);
        scramble(g * 1000003u + k);
        wr(MIPS_FCSR_OFF, 32, fcsr);
        if (lifted >= 0)
            mips_update_code_key(cpu);
        if (lifted >= 0 && d->kind == K_CTC1)
            wr(MIPS_REG_OFF(L_CTL_GPR), 32, p->a);
        mips_st(cpu)->hfault = 0;
        uint8_t before[MIPS_REGFILE_SIZE];
        memcpy(before, cpu->regfile, sizeof before);
        uam_status st = UAM_OK;
        uint8_t hf = 0;
        uint64_t v = 0;
        if (lifted >= 0) {
            const uint32_t w = (d->kind == K_CFC1 ? 0x44400000u : 0x44C00000u)
                             | L_CTL_GPR << 16 | (uint32_t)p->imm << 11;
            st = lifted_exec(w, &hf, d->name, k);
            if (d->kind == K_CFC1)
                v = rd(MIPS_REG_OFF(L_CTL_GPR), 32);
        } else {
            v = d->kind == K_CFC1 ? mips_cfc1(cpu, p->imm, 0, 0, &st)
                                  : mips_ctc1(cpu, p->imm, p->a, 0, &st);
            hf = mips_st(cpu)->hfault;
        }
        bool others = true;
        for (unsigned b = 0; b < MIPS_REGFILE_SIZE; b++)
            if (!(b >= MIPS_FCSR_OFF && b < MIPS_FCSR_OFF + 4) && cpu->regfile[b] != before[b]
                && !(lifted >= 0 && d->kind == K_CFC1 && b >= MIPS_REG_OFF(L_CTL_GPR)
                     && b < MIPS_REG_OFF(L_CTL_GPR) + 4))
                others = false;
        CHECK(others, "%s %s %s case %u: another register written", d->name, rmname[rm],
              envname[env], k);
        const uint64_t in[N_IN] = { p->imm, fcsr, 0, p->a, 0, 0, 0 };
        const uint64_t out[N_OUT] = { v, rd(MIPS_FCSR_OFF, 32), (uint64_t)st << 8 | hf };
        record(g, rm, env, in, out);
    }
}

static void run_insn(unsigned g, unsigned rm, unsigned env)
{
    const insn_def *d = &insns[g];
    for (unsigned k = 0; k < n_cases; k++) {
        const pcase *p = &cases[k];
        unsigned rD, rS, rT, rR;
        const uint32_t insn = encode(d, k, p, &rD, &rS, &rT, &rR);
        const uint32_t fcsr = env_fcsr(env, rm, p);
        const bool fr = fr_of(p);
        set_fr(fr);
        scramble(g * 1000003u + k);
        wr(slot_of(rD, fr), 64, SENTINEL);
        if (d->kind == K_MOVZN) {
            put(rS, fr, d->src, p->a);
            if (rT)
                wr(MIPS_REG_OFF(rT), 32, (p->r2 >> 40) & 1 ? 0 : (uint32_t)p->r2);
        } else if (d->kind == K_RI) {
            wr(slot_of(rS, fr), 64, p->a);
            wr(slot_of(rT, fr), 64, p->b);
        } else {
            put(rR, fr, d->src, p->c);
            put(rT, fr, d->src, p->b);
            put(rS, fr, d->src, p->a);
        }
        wr(MIPS_FCSR_OFF, 32, fcsr);
        if (lifted >= 0)   /* as CTC1 keeps it: the enabled cases' float on the helper */
            mips_update_code_key(cpu);
        mips_st(cpu)->hfault = 0;
        uint8_t before[MIPS_REGFILE_SIZE];
        memcpy(before, cpu->regfile, sizeof before);
        const uint64_t dprev = rd(slot_of(rD, fr), 64);

        uam_status st = UAM_OK;
        uint8_t hf;
        if (lifted >= 0) {
            st = lifted_exec(insn, &hf, d->name, k);
        } else {
            mips_fpu_op(cpu, insn, 0, 0, &st);
            hf = mips_st(cpu)->hfault;
        }

        bool others = true;
        const uint32_t ds = slot_of(rD, fr);
        for (unsigned b = 0; b < MIPS_REGFILE_SIZE; b++) {
            bool allowed = (b >= ds && b < ds + 8)
                        || (b >= MIPS_FCSR_OFF && b < MIPS_FCSR_OFF + 4);
            if (!allowed && cpu->regfile[b] != before[b])
                others = false;
        }
        CHECK(others && (cpu->priv & MIPS_PRIV_FR) == (fr ? MIPS_PRIV_FR : 0u),
              "%s %s %s case %u (0x%08x): %s", d->name, rmname[rm], envname[env], k,
              (unsigned)insn, others ? "FR changed" : "another register written");
        const uint64_t in[N_IN] = { insn, fcsr, fr, p->a, p->b, p->c, dprev };
        const uint64_t out[N_OUT] = { rd(ds, 64), rd(MIPS_FCSR_OFF, 32), (uint64_t)st << 8 | hf };
        record(g, rm, env, in, out);
    }
}

static unsigned long total_cases;

static void run_all(void)
{
    for (unsigned g = 0; g < N_INSNS; g++) {
        gen_group(g);
        for (unsigned rm = 0; rm < 4; rm++)
            for (unsigned env = 0; env < N_ENVS; env++) {
                if (insns[g].kind == K_CFC1 || insns[g].kind == K_CTC1)
                    run_ctl(g, rm, env);
                else
                    run_insn(g, rm, env);
                total_cases += n_cases;
            }
    }
}

/* ---- the golden file ------------------------------------------------------------- */

static bool used(unsigned g, unsigned rm, unsigned env)
{
    return groups[g][rm][env].count != 0;
}

static int write_golden(const char *path)
{
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        return 1;
    }
    fprintf(fp, "# test_mips_fpu_pin: instruction, rounding mode, FCSR environment, cases, hash\n");
    for (unsigned g = 0; g < N_INSNS; g++)
        for (unsigned rm = 0; rm < 4; rm++)
            for (unsigned env = 0; env < N_ENVS; env++)
                if (used(g, rm, env))
                    fprintf(fp, "%s %s %s %u %016llx\n", insns[g].name, rmname[rm], envname[env],
                            groups[g][rm][env].count,
                            (unsigned long long)groups[g][rm][env].hash);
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
        int rm = find(rmname, 4, rms), env = find(envname, N_ENVS, envs);
        if (g < 0 || rm < 0 || env < 0 || !used((unsigned)g, (unsigned)rm, (unsigned)env)) {
            CHECK(0, "golden line names no group: %s", line);
            continue;
        }
        const group *gr = &groups[g][rm][env];
        seen[g][rm][env] = true;
        CHECK(gr->count == count && gr->hash == hash,
              "%s %s %s: got %u cases hash %016llx, golden %u %016llx", name, rms, envs,
              gr->count, (unsigned long long)gr->hash, count, hash);
    }
    fclose(fp);
    for (unsigned g = 0; g < N_INSNS; g++)
        for (unsigned rm = 0; rm < 4; rm++)
            for (unsigned env = 0; env < N_ENVS; env++)
                if (used(g, rm, env)) {
                    n_groups++;
                    CHECK(seen[g][rm][env], "%s %s %s missing from the golden file",
                          insns[g].name, rmname[rm], envname[env]);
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
    mips_fpu_op;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

typedef struct tcase {
    uint32_t insn, fcsr;
    uint32_t off[3];
    uint64_t val[3];
} tcase;

#define T_PASSES 16u
#define T_RUNS   5u

/* Best of five: 16 passes over the cases, each writing three FPR slots and the FCSR, then
 * the call through exec_fn. */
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
                wr(MIPS_FCSR_OFF, 32, tc[k].fcsr);
                exec_fn(cpu, tc[k].insn, 0, 0, &st);
            }
        uint64_t dt = now_ns() - t0;
        if (dt < best)
            best = dt;
    }
    return best;
}

static void print_row(const char *name, unsigned rm, unsigned n, uint64_t with,
                      uint64_t without, uint64_t calls)
{
    uint64_t net = with > without ? with - without : 0;
    uint64_t c100 = net * 100 / calls;
    printf("%s\t%s\t%u\t%llu.%02llu\n", name, rmname[rm], n,
           (unsigned long long)(c100 / 100), (unsigned long long)(c100 % 100));
    fflush(stdout);
}

/* FR = 1, the clear environment; the instructions that round also toward minus infinity. */
static void time_all(const char *only)
{
    printf("# insn\tmode\tcases\tns per helper call (best of %u, %u passes)\n", T_RUNS,
           T_PASSES);
    set_fr(true);
    for (unsigned g = 0; g < N_INSNS; g++) {
        const insn_def *d = &insns[g];
        if ((only && strcmp(only, d->name)) || d->kind == K_RI || d->kind == K_CFC1
            || d->kind == K_CTC1)
            continue;
        gen_group(g);
        tcase *tc = malloc(n_cases * sizeof *tc);
        if (!tc) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
        bool rounds = d->kind == K_AB || d->kind == K_A || d->kind == K_FROMI || d->kind == K_MADD;
        for (unsigned rm = 0; rm < 4; rm += 3) {
            if (rm == 3 && !rounds)
                continue;
            for (unsigned k = 0; k < n_cases; k++) {
                pcase p = cases[k];
                p.r1 |= UINT64_C(1) << 16;             /* FR = 1 */
                unsigned rD, rS, rT, rR;
                tc[k].insn = encode(d, k, &p, &rD, &rS, &rT, &rR);
                tc[k].fcsr = rm;
                tc[k].off[0] = MIPS_FPR_OFF(rS);
                tc[k].off[1] = MIPS_FPR_OFF(rT);
                tc[k].off[2] = MIPS_FPR_OFF(rR);
                tc[k].val[0] = p.a;
                tc[k].val[1] = d->kind == K_MOVZN ? 0 : p.b;
                tc[k].val[2] = p.c;
                if (d->kind == K_MOVZN)
                    tc[k].off[1] = MIPS_FPR_OFF(rD);
            }
            exec_fn = mips_fpu_op;
            uint64_t with = time_insn(tc, n_cases);
            exec_fn = no_exec;
            uint64_t without = time_insn(tc, n_cases);
            exec_fn = mips_fpu_op;
            print_row(d->name, rm, n_cases, with, without, (uint64_t)n_cases * T_PASSES);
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

    m = tm_new(&uam_isa_mips32);
    if (!m || uam_mips_configure(uam_machine_hart(m, 0), &uam_mips_mz_ref) != UAM_OK
        || (lifted >= 0 && uam_bus_map_ram(uam_machine_bus(m), "ram", 0, L_RAM) != UAM_OK)
        || (lifted == 1 && !uam_machine_set_jit(m, true))) {
        fprintf(stderr, "machine init failed\n");
        return 1;
    }
    cpu = uam_machine_cpu(m, 0);
    tm_seal_at(m, 0);
    if (lifted >= 0)
        lp_init(&lp, m, L_CODE, L_RAM - L_CODE, L_KSEG0);

    if (timing) {
        time_all(argc >= 3 ? argv[2] : NULL);
        free(cases);
        tm_free(m);
        return 0;
    }
    run_all();
    free(cases);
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
    printf("test_mips_fpu_pin%s%s: %u groups, %lu cases, %d checks, %d failed\n",
           lifted >= 0 ? " --lifted " : "", lifted == 0 ? "interp" : lifted == 1 ? "jit" : "",
           n_groups, total_cases, n_checks, n_failed);
    return n_failed ? 1 : 0;
}
