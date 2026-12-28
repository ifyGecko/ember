/*
 * test_ppc_fpu_pin.c - The PowerPC FPU helper (isa/ppc32/ppc_fpu.c) pinned per instruction,
 * rounding mode and FPSCR environment: the same result bits, FPSCR, CR fields and status on
 * every host and in every build. Every instruction of the helper (the arithmetic and the
 * multiply-adds in double and single precision, fsqrt(s), fres, frsqrte, frsp, fctiw(z),
 * fcmpu, fcmpo, fsel, the moves in their record forms, mffs, mtfsb0, mtfsb1, mtfsfi, mtfsf,
 * mcrfs) and the lfs/stfs format conversions run over the edge values, a fixed-seed random
 * set and cases built where results are hardest to get right (cancellation down to an exact
 * zero, ties of the single-precision rounding, overflow and underflow boundaries, the
 * conversion limits, perfect squares), in the four rounding modes and four FPSCR
 * environments:
 *
 *   clear   FPSCR = RN, nothing enabled
 *   sticky  random exception, status and class bits already set, nothing enabled
 *   vzx     a nonzero subset of VE ZE XE enabled, random sticky bits half the time,
 *           MSR[FE0,FE1] from the case (none, FE0, FE1, both)
 *   oeue    OE and/or UE enabled with a random subset of VE ZE XE, the rest as vzx
 *
 * The cases of one (instruction, mode, environment) hash to one line of
 * tests/unit/ppc_fpu_pin_golden.txt. The operands, registers and environment bits of a case
 * do not depend on the mode, so two modes' dumps line up case by case. Every case also
 * checks that the helper changes nothing but frD, the FPSCR and the CR fields (which are
 * hashed), and that it leaves MSR alone. lfs and stfs do not read the FPSCR and run once
 * (rn, clear).
 *
 *   test_ppc_fpu_pin GOLDEN              check against the golden file
 *   test_ppc_fpu_pin --write FILE        write the hashes (a new golden file; by hand only)
 *   test_ppc_fpu_pin --dump FILE [INSN]  write every case, one per line (or only INSN's)
 *   test_ppc_fpu_pin --time [INSN]       ns per helper call over each group's cases
 *   test_ppc_fpu_pin --lifted interp|jit GOLDEN | --dump FILE [INSN]
 *                                        the same cases through lifted code (lifted_pin.h):
 *                                        each case's instruction in guest memory (real
 *                                        mode), run on the interpreter or the JIT, checked
 *                                        against the same golden file
 *
 * With --ppc64 first, the same on the 64-bit descriptor for the instructions only it has,
 * fctid, fctidz and fcfid (tests/unit/ppc64_fpu_pin_golden.txt).
 *
 * Through lifted code, a case whose instruction raises an exception stops there (the
 * exception is not delivered) and is recorded as the helper's run records it: status
 * UAM_ERR_ILLEGAL (the only one the FPU helper fails with) and the hart's helper fault.
 * lfs and stfs load and store a word in guest memory: the helper column of their record
 * is the lifted instruction's (the register loaded, the word stored), the other column is
 * the conversion function's as before. The code key is kept after a case's FPSCR is
 * written as the FPSCR instructions keep it (its enabled cases' float on the helper), and
 * the F ops' flags are folded after each run, before the FPSCR is read.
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
#include "uam/isa/ppc.h"
#include "ppc.h"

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
#define EXPM   UINT64_C(0x7FF0000000000000)
#define FRAC   UINT64_C(0x000FFFFFFFFFFFFF)
#define LOW29  UINT64_C(0x1FFFFFFF)

/* ---- the instructions ------------------------------------------------------------ */

enum kind {
    K_AB,       /* frD = frA op frB */
    K_AC,       /* frD = frA * frC */
    K_ABC,      /* frD = +-(frA * frC +- frB) */
    K_B,        /* frD = f(frB) */
    K_CMP,      /* crfD = frA ? frB */
    K_SEL,      /* frD = frA >= 0 ? frC : frB */
    K_MOVE,     /* fneg, fmr, fnabs, fabs */
    K_MFFS,
    K_MTFSB,
    K_MTFSFI,
    K_MTFSF,
    K_MCRFS,
    K_LFS,      /* ppc_sp_to_dp and its helper */
    K_STFS,     /* ppc_dp_to_sp and its helper */
};

/* Which operands an arithmetic instruction's special cases are built for. */
enum special { S_NONE, S_ADD, S_MUL, S_DIV, S_SQRT, S_RSP, S_CTI, S_EST, S_CTID, S_CFID };

typedef struct insn_def {
    const char *name;
    unsigned    kind;
    uint32_t    op;         /* the instruction word with every register field and Rc zero */
    bool        single;     /* operands built single-representable more often */
    unsigned    special;
} insn_def;

#define A_OP(op, xo) ((uint32_t)(op) << 26 | (uint32_t)(xo) << 1)
#define X_OP(xo)     (63u << 26 | (uint32_t)(xo) << 1)

/* In this order in the golden file. */
static const insn_def insns32[] = {
    { "fadd",    K_AB,   A_OP(63, 21), false, S_ADD },
    { "fadds",   K_AB,   A_OP(59, 21), true,  S_ADD },
    { "fsub",    K_AB,   A_OP(63, 20), false, S_ADD },
    { "fsubs",   K_AB,   A_OP(59, 20), true,  S_ADD },
    { "fmul",    K_AC,   A_OP(63, 25), false, S_MUL },
    { "fmuls",   K_AC,   A_OP(59, 25), true,  S_MUL },
    { "fdiv",    K_AB,   A_OP(63, 18), false, S_DIV },
    { "fdivs",   K_AB,   A_OP(59, 18), true,  S_DIV },
    { "fsqrt",   K_B,    A_OP(63, 22), false, S_SQRT },
    { "fsqrts",  K_B,    A_OP(59, 22), true,  S_SQRT },
    { "fres",    K_B,    A_OP(59, 24), true,  S_EST },
    { "frsqrte", K_B,    A_OP(63, 26), false, S_EST },
    { "fmadd",   K_ABC,  A_OP(63, 29), false, S_NONE },
    { "fmadds",  K_ABC,  A_OP(59, 29), true,  S_NONE },
    { "fmsub",   K_ABC,  A_OP(63, 28), false, S_NONE },
    { "fmsubs",  K_ABC,  A_OP(59, 28), true,  S_NONE },
    { "fnmadd",  K_ABC,  A_OP(63, 31), false, S_NONE },
    { "fnmadds", K_ABC,  A_OP(59, 31), true,  S_NONE },
    { "fnmsub",  K_ABC,  A_OP(63, 30), false, S_NONE },
    { "fnmsubs", K_ABC,  A_OP(59, 30), true,  S_NONE },
    { "fsel",    K_SEL,  A_OP(63, 23), false, S_NONE },
    { "frsp",    K_B,    X_OP(12),     false, S_RSP },
    { "fctiw",   K_B,    X_OP(14),     false, S_CTI },
    { "fctiwz",  K_B,    X_OP(15),     false, S_CTI },
    { "fcmpu",   K_CMP,  X_OP(0),      false, S_NONE },
    { "fcmpo",   K_CMP,  X_OP(32),     false, S_NONE },
    { "fneg",    K_MOVE, X_OP(40),     false, S_NONE },
    { "fmr",     K_MOVE, X_OP(72),     false, S_NONE },
    { "fnabs",   K_MOVE, X_OP(136),    false, S_NONE },
    { "fabs",    K_MOVE, X_OP(264),    false, S_NONE },
    { "mffs",    K_MFFS,   X_OP(583),  false, S_NONE },
    { "mtfsb0",  K_MTFSB,  X_OP(70),   false, S_NONE },
    { "mtfsb1",  K_MTFSB,  X_OP(38),   false, S_NONE },
    { "mtfsfi",  K_MTFSFI, X_OP(134),  false, S_NONE },
    { "mtfsf",   K_MTFSF,  X_OP(711),  false, S_NONE },
    { "mcrfs",   K_MCRFS,  X_OP(64),   false, S_NONE },
    { "lfs",     K_LFS,    0,          false, S_NONE },
    { "stfs",    K_STFS,   0,          false, S_NONE },
};
#define N_INSNS (sizeof insns32 / sizeof insns32[0])

/* The 64-bit descriptor's own (--ppc64). */
static const insn_def insns64[] = {
    { "fctid",   K_B,    X_OP(814),    false, S_CTID },
    { "fctidz",  K_B,    X_OP(815),    false, S_CTID },
    { "fcfid",   K_B,    X_OP(846),    false, S_CFID },
};

static const insn_def *insns = insns32;
static unsigned n_insns = N_INSNS;

enum { E_CLEAR, E_STICKY, E_VZX, E_OEUE, N_ENVS };
static const char *const envname[N_ENVS] = { "clear", "sticky", "vzx", "oeue" };
static const char *const rmname[4] = { "rn", "rz", "rp", "rm" };   /* FPSCR[RN] 0..3 */

static bool once(const insn_def *d) { return d->kind == K_LFS || d->kind == K_STFS; }

/* ---- the values ------------------------------------------------------------------- */

static const uint64_t E[] = {
    0x0000000000000000, 0x8000000000000000,     /* +0, -0 */
    0x7FF0000000000000, 0xFFF0000000000000,     /* +inf, -inf */
    0x7FF8000000000000, 0x7FF8000000000123,     /* quiet NaNs: default, a low payload */
    0xFFFC0000DEAD0000,                         /* a negative quiet NaN, high payload */
    0x7FF0000000000001, 0x7FF4000012340000,     /* signalling NaNs: low and high payloads */
    0xFFF00000BEEF0000, 0x7FF000000000FFFF,     /* a negative one; one with only low payload */
    0xFFF7FFFFFFFFFFFF,                         /* the largest negative signalling NaN */
    0x3FF0000000000000, 0xBFF0000000000000,     /* 1, -1 */
    0x3FF8000000000000, 0xBFF8000000000000,     /* 1.5, -1.5 */
    0x4000000000000000, 0x4008000000000000,     /* 2, 3 */
    0x3FB999999999999A, 0xBFB999999999999A,     /* 0.1, -0.1 */
    0x3FF0000000000001, 0x3FEFFFFFFFFFFFFF,     /* 1 + ulp, 1 - ulp/2 */
    0x3FE0000000000000, 0xBFE0000000000000,     /* 0.5, -0.5 */
    0x4004000000000000, 0x4010000000000000,     /* 2.5, 4 */
    0x3FF0000010000000, 0x3FF0000010000001,     /* single halfway above 1, one ulp past it */
    0x3FF0000030000000, 0x3FF000000FFFFFFF,     /* single halfway (odd side), one ulp before */
    0x3E70000000000000, 0x3E70000000010000,     /* 2^-24, a little more */
    0x0010000000000000, 0x800FFFFFFFFFFFFF,     /* DBL_MIN, -(largest denormal) */
    0x0000000000000001, 0x8000000000000001,     /* smallest denormals */
    0x0018000000000000, 0x0008000000000000,     /* 1.5 DBL_MIN, a denormal */
    0x0010000000000001, 0x000FFFFFFFFFFFFF,     /* DBL_MIN + ulp, the largest denormal */
    0x7FEFFFFFFFFFFFFF, 0xFFEFFFFFFFFFFFFF,     /* +-DBL_MAX */
    0x7FE0000000000000, 0x5FE0000000000000,     /* 2^1023, 2^511 */
    0x2000000000000000,                         /* 2^-511 */
    0x3810000000000000, 0x380FFFFFFFFFFFFF,     /* FLT_MIN, just below */
    0x380FFFFFF0000000, 0x380FFFFFE0000000,     /* FLT_MIN - ulp_s/4, FLT_MIN - ulp_s/2 */
    0x380FFFFFC0000000, 0x3800000000000000,     /* the largest single denormal, 2^-127 */
    0x36A0000000000000, 0x3690000000000000,     /* smallest single denormal, half of it */
    0x3698000000000000,                         /* three quarters of the smallest single denormal */
    0x47EFFFFFE0000000, 0x47EFFFFFF0000000,     /* FLT_MAX, FLT_MAX + ulp_s/2 */
    0x47EFFFFFEFFFFFFF, 0xC7EFFFFFF0000001,     /* below that, -(just above) */
    0x47F0000000000000,                         /* 2^128 */
    0x41DFFFFFFFC00000, 0x41DFFFFFFFE00000,     /* 2^31 - 1, 2^31 - 0.5 */
    0x41E0000000000000, 0xC1E0000000000000,     /* 2^31, -2^31 */
    0xC1E0000000100000, 0xC1E0000000200000,     /* -2^31 - 0.5, -2^31 - 1 */
    0x7E37E43C8800759C, 0x01A56E1FC2F8F359,     /* 1e300, 1e-300 */
};
#define N_E (sizeof E / sizeof E[0])

/* A subset for three operands, taken in all triples. */
static const uint64_t E3[] = {
    0x0000000000000000, 0x8000000000000000, 0x7FF0000000000000, 0xFFF0000000000000,
    0x7FF8000000000123, 0x7FF4000012340000, 0x3FF0000000000000, 0xBFF0000000000000,
    0x3FF8000000000000, 0x3FB999999999999A, 0x3FF0000010000000, 0x0010000000000000,
    0x800FFFFFFFFFFFFF, 0x7FEFFFFFFFFFFFFF, 0x3810000000000000, 0x47EFFFFFE0000000,
};
#define N_E3 (sizeof E3 / sizeof E3[0])

/* Single-precision words, for lfs. */
static const uint32_t SE[] = {
    0x00000000, 0x80000000, 0x7F800000, 0xFF800000, 0x7FC00000, 0x7FC00123, 0xFFE00000,
    0x7F800001, 0x7FA00000, 0xFF801234, 0x3F800000, 0xBF800000, 0x00800000, 0x80800000,
    0x007FFFFF, 0x00000001, 0x80000001, 0x00400000, 0x7F7FFFFF, 0xFF7FFFFF, 0x3DCCCCCD,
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

static unsigned efield(uint64_t x) { return (unsigned)((x >> 52) & 0x7FF); }

/* A double from one of several classes. */
static uint64_t rnd(void)
{
    uint64_t r = rng();
    uint64_t k = rng();
    unsigned s = (unsigned)(k >> 8);
    switch (k & 15) {
    case 0: case 1: return r;                                         /* any bits */
    case 2:  return with_exp(r, 1023 - 40 + s % 80);                  /* around 1 */
    case 3:  return with_exp(r, 870 + s % 34);                        /* single underflow region */
    case 4:  return with_exp(r, s % 4);                               /* double denormals, DBL_MIN */
    case 5:  return with_exp(r, 2040 + s % 8);                        /* top, infinities, NaNs */
    case 6:  return with_exp(r & ~LOW29, 1023 - 20 + s % 40);         /* single-representable */
    case 7:  return with_exp(r & ~LOW29, 897 + s % 254);              /* single, any normal */
    case 8:  {                                                        /* single subnormal */
        unsigned e = 874 + s % 23;
        return with_exp(r & ~((UINT64_C(1) << (29 + 897 - e)) - 1), e);
    }
    case 9:  return with_exp(r & ~LOW29, 1150 - s % 8);               /* near FLT_MAX */
    case 10: return E[s % N_E];
    case 11: return with_exp(r, 1040 + s % 16);                       /* near the int32 limits */
    case 12: return with_exp(r, 1023 - 600 + s % 1200);               /* most of the range */
    case 13: return with_exp(r, 2030 + s % 16);                       /* near DBL_MAX */
    case 14: return with_exp(r, s % 40);                              /* near DBL_MIN */
    default: return with_exp(r & ~(LOW29 << (s % 24)), 1023 - 30 + s % 60);   /* short fractions */
    }
}

/* A double, single-representable when `single` (three in four), else rnd(). */
static uint64_t rnd_op(bool single)
{
    uint64_t x = rnd();
    unsigned k = below(4);
    if (single && k != 0 && efield(x) != 0x7FF) {
        uint64_t r = rng();
        unsigned e = 897 + (unsigned)(r >> 52) % 254;
        if ((r & 3) == 0)
            e = 897 + (unsigned)(r >> 52) % 40;                       /* near FLT_MIN */
        else if ((r & 3) == 1)
            e = 1150 - (unsigned)(r >> 52) % 40;                      /* near FLT_MAX */
        x = with_exp(x & ~LOW29, e);
    }
    return x;
}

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

/* The double nearest below |v| * 2^e2 (|v| < 2^63, nonzero), truncated to 53 bits. */
static uint64_t from_int(int64_t v, int e2)
{
    bool neg = v < 0;
    uint64_t m = neg ? 0 - (uint64_t)v : (uint64_t)v;
    while (m >= UINT64_C(1) << 53) {
        m >>= 1;
        e2++;
    }
    while (m < UINT64_C(1) << 52) {
        m <<= 1;
        e2--;
    }
    return pack53(neg, m, e2);
}

/* -(A * C) truncated to 53 bits (or +(A * C) when `plus`), nudged by n units in its last
 * place; 0 when A, C or the result is not normal. */
static uint64_t neg_product(uint64_t A, uint64_t C, bool plus, int n)
{
    unsigned ea = efield(A), ec = efield(C);
    if (ea == 0 || ea == 0x7FF || ec == 0 || ec == 0x7FF)
        return 0;
    uint64_t ma = (A & FRAC) | (UINT64_C(1) << 52), mc = (C & FRAC) | (UINT64_C(1) << 52);
    uint64_t hi, lo;
    mul64(ma, mc, &hi, &lo);            /* < 2^106: hi < 2^42 */
    unsigned s = (hi >> 41) ? 53 : 52;
    uint64_t t = hi << (64 - s) | lo >> s;
    int64_t m = (int64_t)t + n;
    if (m < (INT64_C(1) << 52) || m >= (INT64_C(1) << 53))
        m = (int64_t)t;
    bool neg = ((A ^ C) >> 63) ^ !plus;
    return pack53(neg, (uint64_t)m, (int)ea + (int)ec - 2150 + (int)s);
}

/* ---- the cases ---------------------------------------------------------------------- */

typedef struct pcase {
    uint64_t a, b, c;   /* frA, frB, frC (lfs: the word in a; stfs: the double in b) */
    uint32_t imm;       /* the field an FPSCR instruction names; a compare's crfD */
    uint64_t r1, r2;    /* environment bits, registers and Rc */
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
    switch (d->special) {
    case S_ADD:
        /* B near -A (fsub: near A): cancellation down to an exact zero */
        for (unsigned k = 0; k < 1500; k++) {
            uint64_t A = rnd_op(d->single);
            uint64_t flip = (k & 1) ? SIGN : 0;
            int n = (int)below(9) - 4;
            uint64_t step = d->single && (k & 2) ? UINT64_C(1) << 29 : 1;
            uint64_t B = (A ^ flip) + (uint64_t)(int64_t)n * step;
            push(A, B, 0, 0);
        }
        /* single ties: 1 <= A < 2 single, B = +-2^-24 (or 3 * 2^-25): halfway sums */
        for (unsigned k = 0; k < 400; k++) {
            uint64_t m = rng() & UINT64_C(0x000FFFFFE0000000);
            uint64_t A = UINT64_C(0x3FF0000000000000) | m | ((k & 1) ? SIGN : 0);
            uint64_t B = (k & 2) ? UINT64_C(0x3E70000000000000) : UINT64_C(0x3E68000000000000);
            if (k & 4)
                B |= SIGN;
            unsigned sh = below(60);
            A = with_exp(A, efield(A) - 30 + sh);
            B = with_exp(B, efield(B) - 30 + sh);
            push(A, B, 0, 0);
        }
        break;
    case S_MUL:
    case S_DIV:
        /* operands whose exponents add (subtract) to near the limits of the result */
        for (unsigned k = 0; k < 1500; k++) {
            uint64_t A = rnd_op(d->single);
            uint64_t C = rnd_op(d->single);
            unsigned ea = efield(A);
            if (ea == 0 || ea == 0x7FF)
                ea = 1023;
            bool hi = k & 1;
            int bias = d->single ? 127 : 1023, lim = d->single ? 128 : 1024;
            int deep = (int)below(d->single ? 25 : 54);
            int want = (hi ? lim : -(bias - 1) - deep) + (int)below(5) - 2;
            int ec = d->special == S_MUL ? want - ((int)ea - 1023) + 1023
                                         : ((int)ea - 1023) - want + 1023;
            if (ec < 1 || ec > 2046)
                ec = 1023;
            C = with_exp(C & (d->single ? ~LOW29 : ~UINT64_C(0)), (unsigned)ec);
            A = with_exp(A, ea);
            if (d->special == S_MUL)
                push(A, 0, C, 0);
            else
                push(A, C, 0, 0);
        }
        break;
    case S_SQRT:
        /* perfect squares (m^2 * 4^j), one ulp around them */
        for (unsigned k = 0; k < 1000; k++) {
            uint64_t m = d->single ? (rng() & 0xFFF) | 1 : (rng() & 0x3FFFFFF) | 1;
            int j = (int)below(d->single ? 200 : 1800) - (d->single ? 100 : 900);
            uint64_t x = from_int((int64_t)(m * m), 2 * j);
            if (x)
                x += (uint64_t)(int64_t)((int)below(3) - 1) * (d->single && (k & 1) ? UINT64_C(1) << 29 : 1);
            push(0, x, 0, 0);
        }
        break;
    case S_RSP:
        /* single rounding boundaries: half an ulp, just around it, a quarter; in the
         * normal range and in the subnormal one */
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
            push(0, x, 0, 0);
        }
        break;
    case S_CTI:
        /* n + q/4 around 0, +-2^31 and +-2^32, and one ulp around each */
        for (unsigned k = 0; k < 2000; k++) {
            static const int64_t base[] = { 0, 1, -1, 2, 3, INT64_C(2147483647), INT64_C(2147483648),
                                             INT64_C(-2147483648), INT64_C(-2147483649),
                                             INT64_C(4294967296), 100 };
            int64_t n = base[below(11)];
            n += (int64_t)below(5) - 2;
            int64_t v = n * 4;
            v += (int64_t)below(4);
            if (below(2))
                v = -v;
            uint64_t x = v ? from_int(v, -2) : (below(2) ? SIGN : 0);
            unsigned u = below(4);
            if (u == 1 && x)
                x += 1;
            else if (u == 2 && x)
                x -= 1;
            push(0, x, 0, 0);
        }
        break;
    case S_CTID:
        /* n + q/4 around 0 and 2^51 to 2^53, and the doubles next to +-2^62, 2^63, 2^64 */
        for (unsigned k = 0; k < 2000; k++) {
            uint64_t x;
            if (k & 1) {
                int64_t v = below(3) ? (int64_t)((UINT64_C(1) << (51 + below(3))) + below(64)) : (int64_t)below(64);
                x = v ? from_int(v, -(int)below(3)) : 0;
            } else {
                x = with_exp(0, 1023 + 62 + below(3)) + below(9) - 4;
            }
            push(0, below(2) ? x | SIGN : x, 0, 0);
        }
        break;
    case S_CFID:
        /* integers of every length, ending at, next to and between the rounding points */
        for (unsigned k = 0; k < 3000; k++) {
            const unsigned len = 1 + below(63), cut = len > 53 ? len - 53 : 0;
            uint64_t v = (rng() | UINT64_C(1) << 63) >> (64 - len);
            if (cut) {
                const uint64_t half = UINT64_C(1) << (cut - 1);
                v = (v & ~(2 * half - 1)) + half * below(3) + below(3) - 1;
                if (k % 7 == 0)
                    v |= ~(2 * half - 1) & ((UINT64_C(1) << (len - 1)) - 1);     /* the carry */
            }
            push(0, below(2) ? 0 - v : v, 0, 0);
        }
        for (unsigned k = 0; k < 64; k++) {
            push(0, UINT64_C(0x7FFFFFFFFFFFFFFF) - k * 64, 0, 0);
            push(0, SIGN + k * 64, 0, 0);
        }
        break;
    case S_EST:
        for (unsigned k = 0; k < 1000; k++) {
            uint64_t r = rng();
            uint64_t x = with_exp(r, below(2048));
            push(0, x, 0, 0);
        }
        break;
    default:
        break;
    }
}

static void gen_group(unsigned g)
{
    const insn_def *d = &insns[g];
    n_cases = 0;
    rng_state = UINT64_C(0xF3F3) + g * UINT64_C(1000003);
    switch (d->kind) {
    case K_AB:
    case K_AC:
        for (unsigned a = 0; a < N_E; a++)
            for (unsigned b = 0; b < N_E; b++)
                push(E[a], d->kind == K_AB ? E[b] : 0, d->kind == K_AC ? E[b] : 0, 0);
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t A = rnd_op(d->single);
            uint64_t B = rnd_op(d->single);
            push(A, d->kind == K_AB ? B : 0, d->kind == K_AC ? B : 0, 0);
        }
        gen_special(d);
        break;
    case K_ABC:
        for (unsigned a = 0; a < N_E3; a++)
            for (unsigned b = 0; b < N_E3; b++)
                for (unsigned c = 0; c < N_E3; c++)
                    push(E3[a], E3[b], E3[c], 0);
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t A = rnd_op(d->single);
            uint64_t B = rnd_op(d->single);
            uint64_t C = rnd_op(d->single);
            push(A, B, C, 0);
        }
        /* frB near -(frA * frC) or +(frA * frC): cancellation; single operands make the
         * product exact in a double, so n = 0 is an exact zero */
        for (unsigned k = 0; k < 2500; k++) {
            uint64_t A = rnd_op(d->single);
            uint64_t C = rnd_op(d->single);
            if (k % 3 == 0) {
                A = with_exp(A & ~LOW29, 1023 - 20 + below(40));
                C = with_exp(C & ~LOW29, 1023 - 20 + below(40));
            }
            int n = (int)below(5) - 2;
            if (k % 5 == 0)
                n = 0;
            bool plus = below(2);
            uint64_t B = neg_product(A, C, plus, n);
            if (!B)
                B = rnd_op(d->single);
            push(A, B, C, 0);
        }
        break;
    case K_B:
        for (unsigned b = 0; b < N_E; b++)
            push(0, E[b], 0, 0);
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t B = rnd_op(d->single);
            push(0, B, 0, 0);
        }
        gen_special(d);
        break;
    case K_CMP:
        for (unsigned a = 0; a < N_E; a++)
            for (unsigned b = 0; b < N_E; b++)
                push(E[a], E[b], 0, below(8));
        for (unsigned k = 0; k < 2000; k++) {
            uint64_t A = rnd();
            uint64_t B = rnd();
            unsigned crf = below(8);
            if (k % 4 == 0) {
                uint64_t flip = below(2) ? SIGN : 0;
                int n = (int)below(5) - 2;
                B = (A ^ flip) + (uint64_t)(int64_t)n;
            }
            push(A, B, 0, crf);
        }
        break;
    case K_SEL:
        for (unsigned a = 0; a < N_E; a++)
            for (unsigned k = 0; k < 4; k++)
                push(E[a], E[(a + 7 * k + 3) % N_E], E[(a + 11 * k + 5) % N_E], 0);
        for (unsigned k = 0; k < 1000; k++) {
            uint64_t A = rnd();
            uint64_t B = rnd();
            uint64_t C = rnd();
            push(A, B, C, 0);
        }
        break;
    case K_MOVE:
        for (unsigned b = 0; b < N_E; b++)
            push(0, E[b], 0, 0);
        for (unsigned k = 0; k < 1000; k++) {
            uint64_t B = rnd();
            push(0, B, 0, 0);
        }
        break;
    case K_MFFS:
        for (unsigned k = 0; k < 256; k++)
            push(0, 0, 0, 0);
        break;
    case K_MTFSB:
        for (unsigned k = 0; k < 256; k++)
            push(0, 0, 0, k % 32);
        break;
    case K_MTFSFI:
        for (unsigned k = 0; k < 256; k++)
            push(0, 0, 0, k % 128);           /* field k / 16 % 8, value k % 16 */
        break;
    case K_MTFSF:
        for (unsigned k = 0; k < 512; k++) {
            uint64_t B = rng();
            push(0, B, 0, k % 256);
        }
        break;
    case K_MCRFS:
        for (unsigned k = 0; k < 256; k++)
            push(0, 0, 0, k % 64);             /* crfS k % 8, crfD k / 8 % 8 */
        break;
    case K_LFS:
        for (unsigned k = 0; k < N_SE; k++)
            push(SE[k], 0, 0, 0);
        for (unsigned k = 0; k < 2000; k++) {
            uint64_t w = rng() & 0xFFFFFFFFu;
            push(w, 0, 0, 0);
        }
        break;
    case K_STFS:
        for (unsigned k = 0; k < N_E; k++)
            push(0, E[k], 0, 0);
        for (unsigned k = 0; k < 2000; k++) {
            uint64_t B = rnd();
            push(0, B, 0, 0);
        }
        break;
    }
}

/* ---- running and recording --------------------------------------------------------- */

static uam_machine *m;
static uam_cpu *cpu;
static uint64_t cur_msr = UINT64_MAX;

#define STICKY_BITS 0xFFFFFF00u     /* every FPSCR bit but the enables, NI and RN */
#define SENTINEL UINT64_C(0x5A5A5A5A5A5A5A5A)

/* The FPSCR a case starts from in environment env and mode rm; *fe the MSR[FE0,FE1] bits. */
static uint32_t env_fpscr(unsigned env, unsigned rm, const pcase *p, uint32_t *fe)
{
    static const uint32_t fes[4] = { 0, MSR_FE0, MSR_FE1, MSR_FE0 | MSR_FE1 };
    uint32_t r1 = (uint32_t)p->r1, sticky = (uint32_t)p->r2 & STICKY_BITS;
    *fe = 0;
    switch (env) {
    case E_CLEAR:
        return rm;
    case E_STICKY:
        return rm | sticky;
    case E_VZX: {
        static const uint32_t en[8] = { 0x98, 0x80, 0x10, 0x90, 0x08, 0x88, 0x18, 0x98 };
        *fe = fes[(r1 >> 9) & 3];
        return rm | en[r1 & 7] | ((r1 >> 8) & 1 ? sticky : 0);
    }
    default: {
        static const uint32_t ou[4] = { 0x60, 0x40, 0x20, 0x60 };   /* OE UE */
        static const uint32_t en[8] = { 0, 0x80, 0x10, 0x90, 0x08, 0x88, 0x18, 0x98 };
        *fe = fes[(r1 >> 9) & 3];
        return rm | ou[(r1 >> 3) & 3] | en[r1 & 7] | ((r1 >> 8) & 1 ? sticky : 0);
    }
    }
}

/* The registers of case k: frD, frA, frB, frC distinct, but frD = frA (frB) once in 64. */
static void regs_of(unsigned k, unsigned *d, unsigned *a, unsigned *b, unsigned *c)
{
    *d = k % 32;
    *a = (k + 9) % 32;
    *b = (k + 17) % 32;
    *c = (k + 25) % 32;
    if (k % 64 == 63)
        *d = *a;
    else if (k % 64 == 31)
        *d = *b;
}

/* The instruction word of case k. */
static uint32_t encode(const insn_def *d, unsigned k, const pcase *p)
{
    unsigned rd, ra, rb, rc;
    regs_of(k, &rd, &ra, &rb, &rc);
    const uint32_t rcbit = (uint32_t)(p->r1 >> 12) & 1;
    switch (d->kind) {
    case K_AB:   return d->op | rd << 21 | ra << 16 | rb << 11 | rcbit;
    case K_AC:   return d->op | rd << 21 | ra << 16 | rc << 6 | rcbit;
    case K_ABC:
    case K_SEL:  return d->op | rd << 21 | ra << 16 | rb << 11 | rc << 6 | rcbit;
    case K_B:
    case K_MOVE: return d->op | rd << 21 | rb << 11 | rcbit;
    case K_CMP:  return d->op | p->imm << 23 | ra << 16 | rb << 11;
    case K_MFFS: return d->op | rd << 21 | rcbit;
    case K_MTFSB: return d->op | p->imm << 21 | rcbit;
    case K_MTFSFI: return d->op | ((p->imm >> 4) & 7) << 23 | (p->imm & 15) << 12 | rcbit;
    case K_MTFSF: return d->op | p->imm << 17 | rb << 11 | rcbit;
    case K_MCRFS: return d->op | ((p->imm >> 3) & 7) << 23 | (p->imm & 7) << 18;
    default:     return 0;
    }
}

/* Where the hart's descriptor keeps its registers. */
#define CR_AT(f)  ppc_cr_off(ppc_st(cpu)->lay, f)
#define FPR_AT(n) ppc_fpr_off(ppc_st(cpu)->lay, n)
#define GPR_AT(n) ppc_gpr_off(ppc_st(cpu)->lay, n)
#define FPSCR_AT  (ppc_st(cpu)->lay->fpscr)

/* Fill the register file with a pattern of the case's (CR fields 4 bits each). */
static void scramble(uint32_t seed)
{
    uint32_t x = seed * 2654435761u + 1;
    for (unsigned i = 0; i < cpu->regfile_size; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        cpu->regfile[i] = (uint8_t)x;
    }
    for (unsigned f = 0; f < 8; f++)
        cpu->regfile[CR_AT(f)] &= 0xF;
}

static void set_msr(uint32_t fe)
{
    uint64_t v = MSR_FP | fe | (ppc_is64(ppc_st(cpu)) ? MSR_SF : 0);
    if (v != cur_msr) {
        uam_machine_cpu(m, 0)->isa->sysreg_write(cpu, PPC_SR_MSR, v);
        cur_msr = v;
    }
}

static uint64_t rd(uint32_t off, unsigned w) { return uam_cpu_reg_read(cpu, off, w); }

/* ---- through lifted code -------------------------------------------------------------- */

static int lifted = -1;     /* the backend of --lifted: 0 the interpreter, 1 the JIT */
static lp_ctx lp;

#define L_RAM   0x00100000u
#define L_DATA  0x00008000u     /* lfs's and stfs's word */
#define L_CODE  0x00010000u

/* Run the instruction word through lifted code, followed by `tw 31,0,0`: the status of the
 * helper's run (*hf its helper fault). */
static uam_status lifted_exec(uint32_t insn, unsigned *hf, const char *name, unsigned k)
{
    uint8_t code[4], stop[4];
    for (unsigned i = 0; i < 4; i++) {
        code[i] = (uint8_t)(insn >> (24 - 8 * i));          /* big-endian */
        stop[i] = (uint8_t)(UINT32_C(0x7FE00008) >> (24 - 8 * i));
    }
    uint64_t at = lp_place(&lp, code, 4, stop, 4);
    const int r = lp_run(&lp, at, at + 4);
    uam_cpu_fp_fold(cpu);   /* the FPSCR as the guest would read it */
    switch (r) {
    case LP_DONE:
        *hf = ppc_st(cpu)->hfault;
        return UAM_OK;
    case LP_FAULT:
        if (lp.exc.kind == UAM_EXC_HELPER) {
            *hf = ppc_st(cpu)->hfault;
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
#define N_OUT 4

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
        fprintf(dump, "%s %s %s %08llx %08llx %04llx %016llx %016llx %016llx %016llx"
                " -> %016llx %08llx %016llx %llx\n",
                insns[g].name, rmname[rm], envname[env], (unsigned long long)in[0],
                (unsigned long long)in[1], (unsigned long long)in[2],
                (unsigned long long)in[3], (unsigned long long)in[4],
                (unsigned long long)in[5], (unsigned long long)in[6],
                (unsigned long long)out[0], (unsigned long long)out[1],
                (unsigned long long)out[2], (unsigned long long)out[3]);
}

/* The eight CR fields, field 0 in the top byte. */
static uint64_t cr_all(void)
{
    uint64_t v = 0;
    for (unsigned f = 0; f < 8; f++)
        v = v << 8 | cpu->regfile[CR_AT(f)];
    return v;
}

static void run_conv(unsigned g)
{
    const insn_def *d = &insns[g];
    for (unsigned k = 0; k < n_cases; k++) {
        const pcase *p = &cases[k];
        uam_status st = UAM_OK;
        uint64_t in[N_IN] = { 0, 0, 0, 0, 0, 0, 0 }, out[N_OUT] = { 0, 0, 0, 0 };
        if (lifted >= 0) {       /* lfs f1, 0(r3) / stfs f1, 0(r3) */
            unsigned hf = 0;
            set_msr(0);
            wr(GPR_AT(3), 32, L_DATA);
            if (d->kind == K_LFS) {
                uam_bus_write(uam_machine_bus(m), L_DATA, 4, UAM_ACC_BE, (uint32_t)p->a);
                st = lifted_exec(48u << 26 | 1u << 21 | 3u << 16, &hf, d->name, k);
                out[1] = rd(FPR_AT(1), 64);
            } else {
                wr(FPR_AT(1), 64, p->b);
                st = lifted_exec(52u << 26 | 1u << 21 | 3u << 16, &hf, d->name, k);
                uam_bus_read(uam_machine_bus(m), L_DATA, 4, UAM_ACC_BE, &out[1]);
            }
            CHECK(hf == 0, "%s case %u: helper fault %u", d->name, k, hf);
        }
        if (d->kind == K_LFS) {
            in[3] = p->a;
            out[0] = ppc_sp_to_dp((uint32_t)p->a);
            if (lifted < 0)
                out[1] = ppc_helper_sp2dp(cpu, p->a, 0, 0, &st);
        } else {
            in[4] = p->b;
            out[0] = ppc_dp_to_sp(p->b);
            if (lifted < 0)
                out[1] = ppc_helper_dp2sp(cpu, p->b, 0, 0, &st);
        }
        out[3] = (uint64_t)st;
        record(g, 0, E_CLEAR, in, out);
    }
}

static void run_insn(unsigned g, unsigned rm, unsigned env)
{
    const insn_def *d = &insns[g];
    for (unsigned k = 0; k < n_cases; k++) {
        const pcase *p = &cases[k];
        unsigned rD, rA, rB, rC;
        regs_of(k, &rD, &rA, &rB, &rC);
        const uint32_t insn = encode(d, k, p);
        uint32_t fe;
        const uint32_t fpscr = env_fpscr(env, rm, p, &fe);
        scramble(g * 1000003u + k);
        wr(FPR_AT(rD), 64, SENTINEL);
        wr(FPR_AT(rA), 64, p->a);
        wr(FPR_AT(rB), 64, p->b);
        wr(FPR_AT(rC), 64, p->c);
        wr(FPSCR_AT, 32, fpscr);
        if (lifted >= 0)
            ppc_update_code_key(cpu);
        set_msr(fe);
        ppc_st(cpu)->hfault = 0;
        const uint64_t dprev = rd(FPR_AT(rD), 64);
        uint8_t before[PPC64_REGFILE_SIZE];
        memcpy(before, cpu->regfile, cpu->regfile_size);

        uam_status st = UAM_OK;
        unsigned hf;
        if (lifted >= 0) {
            st = lifted_exec(insn, &hf, d->name, k);
        } else {
            ppc_helper_fp(cpu, insn, 0, 0, &st);
            hf = ppc_st(cpu)->hfault;
        }

        bool others = true;
        for (unsigned b = 0; b < cpu->regfile_size; b++) {
            bool allowed = (b >= FPR_AT(rD) && b < FPR_AT(rD) + 8)
                        || (b >= FPSCR_AT && b < FPSCR_AT + 4)
                        || (b >= CR_AT(0) && b < CR_AT(8));
            if (!allowed && cpu->regfile[b] != before[b])
                others = false;
        }
        CHECK(others && (uint32_t)ppc_st(cpu)->s.msr == (MSR_FP | fe),
              "%s %s %s case %u (0x%08x): %s", d->name, rmname[rm], envname[env], k,
              (unsigned)insn, others ? "MSR changed" : "another register written");
        const uint64_t in[N_IN] = { insn, fpscr, fe, p->a, p->b, p->c, dprev };
        const uint64_t out[N_OUT] = { rd(FPR_AT(rD), 64), rd(FPSCR_AT, 32), cr_all(),
                                      (uint64_t)st << 8 | hf };
        record(g, rm, env, in, out);
    }
}

static unsigned long total_cases;

static void run_all(void)
{
    for (unsigned g = 0; g < n_insns; g++) {
        gen_group(g);
        if (once(&insns[g])) {
            run_conv(g);
            total_cases += n_cases;
            continue;
        }
        for (unsigned rm = 0; rm < 4; rm++)
            for (unsigned env = 0; env < N_ENVS; env++) {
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
    fprintf(fp, "# test_ppc_fpu_pin: instruction, rounding mode, FPSCR environment, cases, hash\n");
    for (unsigned g = 0; g < n_insns; g++)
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
        for (unsigned k = 0; k < n_insns; k++)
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
    for (unsigned g = 0; g < n_insns; g++)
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
    ppc_helper_fp;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

typedef struct tcase {
    uint32_t insn, fpscr;
    uint32_t off[3];
    uint64_t val[3];
} tcase;

#define T_PASSES 16u
#define T_RUNS   5u

/* Best of five: 16 passes over the cases, each writing three FPRs and the FPSCR, then the
 * call through exec_fn. */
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
                wr(FPSCR_AT, 32, tc[k].fpscr);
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

/* In the clear environment; the instructions that round also toward minus infinity. */
static void time_all(const char *only)
{
    printf("# insn\tmode\tcases\tns per helper call (best of %u, %u passes)\n", T_RUNS,
           T_PASSES);
    set_msr(0);
    for (unsigned g = 0; g < n_insns; g++) {
        const insn_def *d = &insns[g];
        if ((only && strcmp(only, d->name)) || once(d))
            continue;
        gen_group(g);
        tcase *tc = malloc(n_cases * sizeof *tc);
        if (!tc) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
        bool rounds = d->kind == K_AB || d->kind == K_AC || d->kind == K_ABC || d->kind == K_B;
        for (unsigned rm = 0; rm < 4; rm += 3) {
            if (rm == 3 && !rounds)
                continue;
            for (unsigned k = 0; k < n_cases; k++) {
                unsigned rD, rA, rB, rC;
                regs_of(k, &rD, &rA, &rB, &rC);
                tc[k].insn = encode(d, k, &cases[k]);
                tc[k].fpscr = rm;
                tc[k].off[0] = FPR_AT(rA);
                tc[k].off[1] = FPR_AT(rB);
                tc[k].off[2] = FPR_AT(rC);
                tc[k].val[0] = cases[k].a;
                tc[k].val[1] = cases[k].b;
                tc[k].val[2] = cases[k].c;
            }
            exec_fn = ppc_helper_fp;
            uint64_t with = time_insn(tc, n_cases);
            exec_fn = no_exec;
            uint64_t without = time_insn(tc, n_cases);
            exec_fn = ppc_helper_fp;
            print_row(d->name, rm, n_cases, with, without, (uint64_t)n_cases * T_PASSES);
        }
        free(tc);
    }
}

int main(int argc, char **argv)
{
    const char *golden = NULL, *out = NULL;
    bool timing = false;
    const uam_isa *isa = &uam_isa_ppc32;
    if (argc >= 2 && !strcmp(argv[1], "--ppc64")) {
        isa = &uam_isa_ppc64;
        insns = insns64;
        n_insns = sizeof insns64 / sizeof insns64[0];
        argv[1] = argv[0];
        argv++;
        argc--;
    }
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
        fprintf(stderr, "usage: %s [--ppc64] [--lifted interp|jit] GOLDEN | [--lifted interp|jit] --dump FILE"
                " [INSN] | --write FILE | --time [INSN]\n", argv[0]);
        return 2;
    }

    m = tm_new(isa);
    if (!m || (lifted >= 0 && uam_bus_map_ram(uam_machine_bus(m), "ram", 0, L_RAM) != UAM_OK)
        || (lifted == 1 && !uam_machine_set_jit(m, true))) {
        fprintf(stderr, "machine init failed\n");
        return 1;
    }
    cpu = uam_machine_cpu(m, 0);
    tm_seal_at(m, 0);
    if (lifted >= 0)
        lp_init(&lp, m, L_CODE, L_RAM - L_CODE, 0);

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
    printf("test_ppc_fpu_pin%s%s: %u groups, %lu cases, %d checks, %d failed\n",
           lifted >= 0 ? " --lifted " : "", lifted == 0 ? "interp" : lifted == 1 ? "jit" : "",
           n_groups, total_cases, n_checks, n_failed);
    return n_failed ? 1 : 0;
}
