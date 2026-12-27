/*
 * test_ppc_fpu.c - The PowerPC FPU (isa/ppc32/ppc_fpu.c) gives the same result bits,
 * FPSCR, CR fields and status on every host. Every instruction of the FPU helper
 * (arithmetic and multiply-add in double and single precision, fsqrt, the estimates,
 * frsp, the conversions to integer, the compares, fsel, the moves, the FPSCR
 * instructions) and the lfs/stfs format conversions run over a fixed vector set: the
 * edge values (signed zeros and infinities, quiet and signalling NaNs with distinct
 * payloads, the normal and denormal limits of both formats, values one ulp around
 * rounding and underflow boundaries, halfway cases, integers at the conversion limits)
 * in all pairs, a subset in all triples, and a few thousand values from the test's own
 * generator; in the four rounding modes, and from four FPSCR states (nothing enabled;
 * every exception enabled; enabled with MSR[FE0,FE1] set so the enabled exception
 * faults; every sticky bit already set).
 *
 * First, cases worked out by hand from the architecture (NaN priority and quieting,
 * tininess before rounding, single precision rounded once, multiply-add, conversions,
 * estimates, compares). Then the cases of one instruction, rounding mode and FPSCR
 * state hash to one line of tests/unit/ppc_fpu_golden.txt, which the test compares
 * against. The vectors then
 * run a second time under another host rounding mode with every host exception flag
 * raised, which must not change any hash, and every call must leave the host rounding
 * mode as it found it.
 *
 *   test_ppc_fpu GOLDEN            check against the golden file
 *   test_ppc_fpu --write FILE      write the hashes (a new golden file)
 *   test_ppc_fpu --dump FILE [OP]  write every case, one per line (or only OP's)
 *
 * The same golden file holds for an x86-64 and an AArch64 host. On an AArch64 host:
 *
 *   meson setup build-a64 --cross-file cross/aarch64-linux-gnu.ini
 *   meson test -C build-a64 ppc_fpu
 *
 * (from another build machine, with the second cross file that cross/aarch64-linux-gnu.ini
 * describes, which tells meson how to run the AArch64 program).
 */
#include <fenv.h>
#include <stdio.h>
#include <string.h>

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

/* ---- the vectors --------------------------------------------------------- */

static const uint64_t edges[] = {
    0x0000000000000000, 0x8000000000000000,     /* +0, -0 */
    0x7FF0000000000000, 0xFFF0000000000000,     /* +inf, -inf */
    0x7FF8000000000000, 0x7FF8000000000123,     /* quiet NaNs: default, a low payload */
    0xFFFC0000DEAD0000,                         /* a negative quiet NaN, high payload */
    0x7FF0000000000001, 0x7FF4000012340000,     /* signalling NaNs: low and high payloads */
    0xFFF00000BEEF0000,                         /* a negative signalling NaN */
    0x3FF0000000000000, 0xBFF0000000000000,     /* 1, -1 */
    0x3FF8000000000000, 0xBFF8000000000000,     /* 1.5, -1.5 */
    0x4000000000000000, 0x4008000000000000,     /* 2, 3 */
    0x3FB999999999999A, 0xBFB999999999999A,     /* 0.1, -0.1 */
    0x3FF0000000000001, 0x3FEFFFFFFFFFFFFF,     /* 1 + ulp, 1 - ulp/2 */
    0x3FE0000000000000, 0xBFE0000000000000,     /* 0.5, -0.5 */
    0x4004000000000000, 0x4010000000000000,     /* 2.5, 4 */
    0x3FF0000010000000, 0x3FF0000010000001,     /* single halfway above 1, one ulp past it */
    0x3FF0000030000000, 0x3FF000000FFFFFFF,     /* single halfway (odd side), one ulp before */
    0x0010000000000000, 0x800FFFFFFFFFFFFF,     /* DBL_MIN, -(largest denormal) */
    0x0000000000000001, 0x8000000000000001,     /* smallest denormals */
    0x0018000000000000, 0x0008000000000000,     /* 1.5 DBL_MIN, a denormal */
    0x7FEFFFFFFFFFFFFF, 0xFFEFFFFFFFFFFFFF,     /* +-DBL_MAX */
    0x7FE0000000000000, 0x5FE0000000000000,     /* 2^1023, 2^511 */
    0x2000000000000000,                         /* 2^-511 */
    0x3810000000000000, 0x380FFFFFFFFFFFFF,     /* FLT_MIN, just below */
    0x380FFFFFF0000000, 0x380FFFFFE0000000,     /* FLT_MIN - ulp_s/4, FLT_MIN - ulp_s/2 */
    0x380FFFFFC0000000,                         /* the largest single denormal */
    0x36A0000000000000, 0x3690000000000000,     /* smallest single denormal, half of it */
    0x3698000000000000,                         /* three quarters of the smallest single denormal */
    0x47EFFFFFE0000000, 0x47EFFFFFF0000000,     /* FLT_MAX, FLT_MAX + ulp_s/2 */
    0x47EFFFFFEFFFFFFF, 0xC7EFFFFFF0000001,     /* below that, -(just above) */
    0x41DFFFFFFFC00000, 0x41DFFFFFFFE00000,     /* 2^31 - 1, 2^31 - 0.5 */
    0x41E0000000000000, 0xC1E0000000000000,     /* 2^31, -2^31 */
    0xC1E0000000100000, 0xC1E0000000200000,     /* -2^31 - 0.5, -2^31 - 1 */
    0x7E37E43C8800759C, 0x01A56E1FC2F8F359,     /* 1e300, 1e-300 */
};
#define N_EDGES (sizeof edges / sizeof edges[0])

/* A subset for the operations of three operands, taken in all triples. */
static const uint64_t edges3[] = {
    0x0000000000000000, 0x8000000000000000, 0x7FF0000000000000, 0xFFF0000000000000,
    0x7FF8000000000123, 0xFFFC0000DEAD0000, 0x7FF4000012340000, 0xFFF00000BEEF0000,
    0x3FF0000000000000, 0xBFF0000000000000, 0x3FF8000000000000, 0x3FB999999999999A,
    0x3FF0000000000001, 0x3FF0000010000000, 0x0010000000000000, 0x0000000000000001,
    0x800FFFFFFFFFFFFF, 0x7FEFFFFFFFFFFFFF, 0x2000000000000000, 0x3810000000000000,
    0x36A0000000000000, 0x47EFFFFFE0000000, 0x41DFFFFFFFE00000, 0x01A56E1FC2F8F359,
};
#define N_EDGES3 (sizeof edges3 / sizeof edges3[0])

/* Single-precision edge values, for the lfs conversion. */
static const uint32_t sedges[] = {
    0x00000000, 0x80000000, 0x7F800000, 0xFF800000, 0x7FC00000, 0x7FC00123, 0xFFE00000,
    0x7F800001, 0x7FA00000, 0xFF801234, 0x3F800000, 0xBF800000, 0x00800000, 0x80800000,
    0x007FFFFF, 0x00000001, 0x80000001, 0x00400000, 0x7F7FFFFF, 0xFF7FFFFF, 0x3DCCCCCD,
};
#define N_SEDGES (sizeof sedges / sizeof sedges[0])

static uint64_t rng_state;

static uint64_t rng(void)   /* splitmix64 */
{
    uint64_t z = (rng_state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}

static uint64_t with_exp(uint64_t r, unsigned e)
{
    return (r & UINT64_C(0x800FFFFFFFFFFFFF)) | (uint64_t)(e & 0x7FF) << 52;
}

/* A random double from one of several classes. */
static uint64_t rnd(void)
{
    uint64_t r = rng(), k = rng();
    switch (k & 7) {
    case 0:  return r;                                              /* any bits */
    case 1:  return with_exp(r, 1023 - 40 + (unsigned)(k >> 8) % 80);   /* around 1 */
    case 2:  return with_exp(r, 870 + (unsigned)(k >> 8) % 34);     /* single underflow region */
    case 3:  return with_exp(r, (unsigned)(k >> 8) % 4);            /* double denormals and DBL_MIN */
    case 4:  return with_exp(r, 2040 + (unsigned)(k >> 8) % 8);     /* top, infinities, NaNs */
    case 5:  return with_exp(r & ~UINT64_C(0x1FFFFFFF),             /* single-representable */
                             1023 - 20 + (unsigned)(k >> 8) % 40);
    case 6:  return edges[(k >> 8) % N_EDGES];
    default: return with_exp(r, 1040 + (unsigned)(k >> 8) % 16);    /* near the int32 limits */
    }
}

static double dbl(uint64_t u) { double d; memcpy(&d, &u, 8); return d; }
static uint64_t bits(double d) { uint64_t u; memcpy(&u, &d, 8); return u; }

/* ---- the instructions -------------------------------------------------- */

enum kind { K_ABC, K_AB, K_AC, K_B, K_CMP, K_SEL, K_MOVE, K_FPSCR, K_SP2DP, K_DP2SP };

typedef struct opdef {
    const char *name;
    enum kind   kind;
    uint32_t    insn;
} opdef;

/* frD = 4, frA = 1, frB = 2, frC = 3; Rc = 1 (fields an instruction does not use are 0). */
#define A_FORM(op, xo, a, b, c) ((uint32_t)(op) << 26 | 4u << 21 | (a) << 16 | (b) << 11 | (c) << 6 | (xo) << 1 | 1u)
#define X_FORM(xo) (63u << 26 | 4u << 21 | 2u << 11 | (uint32_t)(xo) << 1 | 1u)
#define CMP(xo) (63u << 26 | 3u << 23 | 1u << 16 | 2u << 11 | (uint32_t)(xo) << 1)

static const opdef ops[] = {
    { "fadd",    K_AB,  A_FORM(63, 21, 1u, 2u, 0u) },
    { "fadds",   K_AB,  A_FORM(59, 21, 1u, 2u, 0u) },
    { "fsub",    K_AB,  A_FORM(63, 20, 1u, 2u, 0u) },
    { "fsubs",   K_AB,  A_FORM(59, 20, 1u, 2u, 0u) },
    { "fmul",    K_AC,  A_FORM(63, 25, 1u, 0u, 3u) },
    { "fmuls",   K_AC,  A_FORM(59, 25, 1u, 0u, 3u) },
    { "fdiv",    K_AB,  A_FORM(63, 18, 1u, 2u, 0u) },
    { "fdivs",   K_AB,  A_FORM(59, 18, 1u, 2u, 0u) },
    { "fsqrt",   K_B,   A_FORM(63, 22, 0u, 2u, 0u) },
    { "fsqrts",  K_B,   A_FORM(59, 22, 0u, 2u, 0u) },
    { "fres",    K_B,   A_FORM(59, 24, 0u, 2u, 0u) },
    { "frsqrte", K_B,   A_FORM(63, 26, 0u, 2u, 0u) },
    { "fmadd",   K_ABC, A_FORM(63, 29, 1u, 2u, 3u) },
    { "fmadds",  K_ABC, A_FORM(59, 29, 1u, 2u, 3u) },
    { "fmsub",   K_ABC, A_FORM(63, 28, 1u, 2u, 3u) },
    { "fmsubs",  K_ABC, A_FORM(59, 28, 1u, 2u, 3u) },
    { "fnmadd",  K_ABC, A_FORM(63, 31, 1u, 2u, 3u) },
    { "fnmadds", K_ABC, A_FORM(59, 31, 1u, 2u, 3u) },
    { "fnmsub",  K_ABC, A_FORM(63, 30, 1u, 2u, 3u) },
    { "fnmsubs", K_ABC, A_FORM(59, 30, 1u, 2u, 3u) },
    { "fsel",    K_SEL, A_FORM(63, 23, 1u, 2u, 3u) },
    { "frsp",    K_B,   X_FORM(12) },
    { "fctiw",   K_B,   X_FORM(14) },
    { "fctiwz",  K_B,   X_FORM(15) },
    { "fcmpu",   K_CMP, CMP(0) },
    { "fcmpo",   K_CMP, CMP(32) },
    { "fneg",    K_MOVE, X_FORM(40) },
    { "fmr",     K_MOVE, X_FORM(72) },
    { "fnabs",   K_MOVE, X_FORM(136) },
    { "fabs",    K_MOVE, X_FORM(264) },
    { "fpscr",   K_FPSCR, 0 },
    { "lfs",     K_SP2DP, 0 },
    { "stfs",    K_DP2SP, 0 },
};
#define N_OPS (sizeof ops / sizeof ops[0])

/* The FPSCR states every case starts from (the rounding mode is or-ed in). */
enum { V_PLAIN, V_ENABLED, V_TRAP, V_STICKY, N_VARIANTS };
static const char *const vname[N_VARIANTS] = { "plain", "enabled", "trap", "sticky" };
static const uint32_t vfpscr[N_VARIANTS] = { 0, 0xF8, 0xF8, 0x9FFFF700 };
static const char *const rmname[4] = { "rn", "rz", "rp", "rm" };

#define SENTINEL UINT64_C(0x5A5A5A5A5A5A5A5A)

static uam_machine *m;
static uam_cpu *cpu;

/* One group: an instruction, a rounding mode and an FPSCR state. */
typedef struct group {
    uint64_t hash;
    unsigned count;
} group;

static group groups[N_OPS][4][N_VARIANTS];
static FILE *dump;
static const char *dump_only;
static int host_mode_lost;

static void mix(uint64_t *h, uint64_t v)   /* FNV-1a over the eight bytes */
{
    for (unsigned k = 0; k < 8; k++) {
        *h ^= (v >> (8 * k)) & 0xFF;
        *h *= UINT64_C(0x100000001B3);
    }
}

static void record(unsigned op, unsigned rm, unsigned v, const uint64_t in[4], const uint64_t out[4])
{
    group *g = &groups[op][rm][v];
    for (unsigned k = 0; k < 4; k++)
        mix(&g->hash, in[k]);
    for (unsigned k = 0; k < 4; k++)
        mix(&g->hash, out[k]);
    g->count++;
    if (dump && (!dump_only || !strcmp(dump_only, ops[op].name)))
        fprintf(dump, "%s %s %s %016llx %016llx %016llx %08llx -> %016llx %08llx %04llx %d\n",
                ops[op].name, rmname[rm], vname[v], (unsigned long long)in[0],
                (unsigned long long)in[1], (unsigned long long)in[2], (unsigned long long)in[3],
                (unsigned long long)out[0], (unsigned long long)out[1],
                (unsigned long long)out[2], (int)out[3]);
}

/* Run one instruction through the FPU helper from FPSCR `fpscr` (MSR[FE0,FE1] set for
 * the trap state) and record frD, the FPSCR, CR1 and CR3, and the status. */
static void step(uint32_t insn, uint64_t A, uint64_t B, uint64_t C, uint32_t fpscr, bool trap,
                 uint64_t out[4])
{
    uam_cpu_reg_write(cpu, PPC_FPR_OFF(1), 64, A);
    uam_cpu_reg_write(cpu, PPC_FPR_OFF(2), 64, B);
    uam_cpu_reg_write(cpu, PPC_FPR_OFF(3), 64, C);
    uam_cpu_reg_write(cpu, PPC_FPR_OFF(4), 64, SENTINEL);
    uam_cpu_reg_write(cpu, PPC_FPSCR_OFF, 32, fpscr);
    uam_cpu_reg_write(cpu, PPC_CR_OFF(1), 8, 0xA);
    uam_cpu_reg_write(cpu, PPC_CR_OFF(3), 8, 0x5);
    uam_machine_cpu(m, 0)->isa->sysreg_write(cpu, PPC_SR_MSR, MSR_FP | (trap ? (MSR_FE0 | MSR_FE1) : 0));
    ppc_st(cpu)->hfault = 0;

    const int host_mode = fegetround();
    uam_status st = UAM_OK;
    ppc_helper_fp(cpu, insn, 0, 0, &st);
    if (fegetround() != host_mode)
        host_mode_lost++;

    out[0] = uam_cpu_reg_read(cpu, PPC_FPR_OFF(4), 64);
    out[1] = uam_cpu_reg_read(cpu, PPC_FPSCR_OFF, 32);
    out[2] = uam_cpu_reg_read(cpu, PPC_CR_OFF(1), 8) << 4 | uam_cpu_reg_read(cpu, PPC_CR_OFF(3), 8);
    out[3] = (uint64_t)st << 8 | ppc_st(cpu)->hfault;
}

static void exec(unsigned op, unsigned rm, unsigned v, uint32_t insn, uint64_t A, uint64_t B,
                 uint64_t C, uint32_t fpscr)
{
    uint64_t in[4] = { A, B, C, (uint64_t)insn << 32 | fpscr }, out[4];
    step(insn, A, B, C, fpscr, v == V_TRAP, out);
    record(op, rm, v, in, out);
}

#define N_RANDOM 10000

static void run_op(unsigned op, unsigned rm, unsigned v)
{
    const opdef *d = &ops[op];
    const uint32_t f = vfpscr[v] | rm;
    rng_state = UINT64_C(0x5EED) + op * 1000003u + rm * 101u + v;   /* the same draws everywhere */

    switch (d->kind) {
    case K_ABC:
        for (unsigned a = 0; a < N_EDGES3; a++)
            for (unsigned b = 0; b < N_EDGES3; b++)
                for (unsigned c = 0; c < N_EDGES3; c++)
                    exec(op, rm, v, d->insn, edges3[a], edges3[b], edges3[c], f);
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t A = rnd(), B = rnd(), C = rnd();
            if (k % 4 == 0) {   /* B close to -(A * C): cancellation, results near zero */
                const int host_mode = fegetround();     /* the same draws in every host mode */
                fesetround(FE_TONEAREST);
                volatile double p = dbl(A) * dbl(C);
                fesetround(host_mode);
                uint64_t s = rng() & 1 ? UINT64_C(0x8000000000000000) : 0, n = rng() % 5;
                if (p == p)     /* a NaN's bits would be the host's */
                    B = (bits(p) ^ s) + n - 2;
            }
            exec(op, rm, v, d->insn, A, B, C, f);
        }
        break;
    case K_AB:
    case K_AC:
    case K_CMP:
        for (unsigned a = 0; a < N_EDGES; a++)
            for (unsigned b = 0; b < N_EDGES; b++)
                exec(op, rm, v, d->insn, edges[a], d->kind == K_AC ? 0 : edges[b],
                     d->kind == K_AC ? edges[b] : 0, f);
        for (unsigned k = 0; k < N_RANDOM; k++) {
            uint64_t A = rnd(), B = rnd();
            if (k % 4 == 0) {   /* B close to A or -A */
                const uint64_t s = rng() & 1 ? UINT64_C(0x8000000000000000) : 0, n = rng() % 9;
                B = (A ^ s) + n - 4;
            }
            exec(op, rm, v, d->insn, A, d->kind == K_AC ? 0 : B, d->kind == K_AC ? B : 0, f);
        }
        break;
    case K_B:
    case K_MOVE:
        for (unsigned b = 0; b < N_EDGES; b++)
            exec(op, rm, v, d->insn, 0, edges[b], 0, f);
        for (unsigned k = 0; k < N_RANDOM; k++)
            exec(op, rm, v, d->insn, 0, rnd(), 0, f);
        break;
    case K_SEL:
        for (unsigned a = 0; a < N_EDGES; a++)
            exec(op, rm, v, d->insn, edges[a], 0x4000000000000000, 0xC000000000000000, f);
        break;
    case K_FPSCR: {
        /* mffs; mtfsb0/mtfsb1 on each bit; mtfsfi on each field and value; mcrfs on
         * each field; mtfsf with several masks and random sources. */
        uint32_t base = vfpscr[v] | rm | (uint32_t)(rng() & 0x0007F000);
        exec(op, rm, v, X_FORM(583), 0, 0, 0, base);
        for (unsigned bit = 0; bit < 32; bit++) {
            exec(op, rm, v, (X_FORM(38) & ~(31u << 21)) | bit << 21, 0, 0, 0, base);
            exec(op, rm, v, (X_FORM(70) & ~(31u << 21)) | bit << 21, 0, 0, 0, base);
        }
        for (unsigned fld = 0; fld < 8; fld++)
            for (unsigned val = 0; val < 16; val++)
                exec(op, rm, v, 63u << 26 | fld << 23 | val << 12 | 134u << 1 | 1u, 0, 0, 0, base);
        for (unsigned fld = 0; fld < 8; fld++)
            exec(op, rm, v, 63u << 26 | 3u << 23 | fld << 18 | 64u << 1, 0, 0, 0, base);
        for (unsigned k = 0; k < 64; k++) {
            unsigned fm = k < 8 ? 0x80u >> k : (unsigned)(rng() & 0xFF);
            exec(op, rm, v, 63u << 26 | fm << 17 | 2u << 11 | 711u << 1 | 1u, 0, rng(), 0, base);
        }
        break;
    }
    case K_SP2DP:
        for (unsigned k = 0; k < N_SEDGES + N_RANDOM; k++) {
            uint32_t s = k < N_SEDGES ? sedges[k] : (uint32_t)rng();
            uam_status st = UAM_OK;
            uint64_t in[4] = { s, 0, 0, 0 };
            uint64_t out[4] = { ppc_sp_to_dp(s), ppc_helper_sp2dp(cpu, s, 0, 0, &st), 0, st };
            record(op, rm, v, in, out);
        }
        break;
    case K_DP2SP:
        for (unsigned k = 0; k < N_EDGES + N_RANDOM; k++) {
            uint64_t x = k < N_EDGES ? edges[k] : rnd();
            uam_status st = UAM_OK;
            uint64_t in[4] = { x, 0, 0, 0 };
            uint64_t out[4] = { ppc_dp_to_sp(x), ppc_helper_dp2sp(cpu, x, 0, 0, &st), 0, st };
            record(op, rm, v, in, out);
        }
        break;
    }
}

/* Every group; the format conversions do not depend on the FPSCR and run once. */
static void run_all(void)
{
    memset(groups, 0, sizeof groups);
    for (unsigned op = 0; op < N_OPS; op++) {
        bool once = ops[op].kind == K_SP2DP || ops[op].kind == K_DP2SP;
        for (unsigned rm = 0; rm < (once ? 1u : 4u); rm++)
            for (unsigned v = 0; v < (once ? 1u : N_VARIANTS); v++) {
                groups[op][rm][v].hash = UINT64_C(0xCBF29CE484222325);
                run_op(op, rm, v);
            }
    }
}

/* ---- cases worked out by hand ------------------------------------------- */

/* The architecture's answer where IEEE 754 leaves room or hosts differ (FPSCR[RN] from
 * the start FPSCR; frD is SENTINEL when not written). `ignore`: FPSCR bits the
 * architecture leaves undefined for the instruction. */
#define FRFI 0x00060000u

static const struct spot {
    const char *what;
    uint32_t insn;
    uint64_t a, b, c;       /* frA, frB, frC */
    uint32_t fpscr;
    uint64_t want;
    uint32_t want_fpscr, ignore;
} spots[] = {
    /* NaN operands: frA before frB before frC, quieted; a single-precision result
     * keeps the high part of the payload. */
    { "fadd qnan, snan: frA, VXSNAN", A_FORM(63, 21, 1u, 2u, 0u),
      0x7FF8000000000123, 0x7FF4000012340000, 0, 0, 0x7FF8000000000123, 0xA1011000, 0 },
    { "fadd 1, snan: frB quieted", A_FORM(63, 21, 1u, 2u, 0u),
      0x3FF0000000000000, 0x7FF4000012340000, 0, 0, 0x7FFC000012340000, 0xA1011000, 0 },
    { "fadds snan, 1: quieted, single payload", A_FORM(59, 21, 1u, 2u, 0u),
      0x7FF4000312340000, 0x3FF0000000000000, 0, 0, 0x7FFC000300000000, 0xA1011000, 0 },
    { "fmadd 1 * qnan(C) + qnan(B): frB", A_FORM(63, 29, 1u, 2u, 3u),
      0x3FF0000000000000, 0xFFF8000000000002, 0x7FF8000000000003, 0, 0xFFF8000000000002, 0x00011000, 0 },
    /* inf * 0 + QNaN: the addend is the result and the multiply is still an invalid
     * operation (VXIMZ). The architecture's list of invalid operations has inf * 0
     * without an exception for a NaN addend; not checked against hardware. */
    { "fmadd inf * 0 + qnan: VXIMZ", A_FORM(63, 29, 1u, 2u, 3u),
      0x7FF0000000000000, 0x7FF8000000000123, 0, 0, 0x7FF8000000000123, 0xA0111000, 0 },
    { "fnmsubs 0 * -inf - qnan: VXIMZ, NaN not negated", A_FORM(59, 30, 1u, 2u, 3u),
      0, 0xFFF8000000000123, 0xFFF0000000000000, 0, 0xFFF8000000000000, 0xA0111000, 0 },
    { "fmadd inf * 0 + snan: VXSNAN and VXIMZ", A_FORM(63, 29, 1u, 2u, 3u),
      0x7FF0000000000000, 0x7FF4000000000000, 0, 0, 0x7FFC000000000000, 0xA1111000, 0 },
    { "fmadd inf * 0 + qnan, VE: not written", A_FORM(63, 29, 1u, 2u, 3u),
      0x7FF0000000000000, 0x7FF8000000000123, 0, 0x80, SENTINEL, 0xE0100080, 0 },
    { "fmul -inf * 0: default NaN", A_FORM(63, 25, 1u, 0u, 3u),
      0xFFF0000000000000, 0, 0, 0, 0x7FF8000000000000, 0xA0111000, 0 },
    /* Tininess is detected before rounding: the exact product is below the normal
     * range and rounds to its smallest number. */
    { "fmul tiny before rounding", A_FORM(63, 25, 1u, 0u, 3u),
      0x3FF0000000000001, 0, 0x000FFFFFFFFFFFFF, 0, 0x0010000000000000, 0x8A064000, 0 },
    { "fmuls tiny before rounding", A_FORM(59, 25, 1u, 0u, 3u),
      0x3FF0000020000000, 0, 0x380FFFFFC0000000, 0, 0x3810000000000000, 0x8A064000, 0 },
    { "frsp three quarters of the smallest denormal", X_FORM(12),
      0, 0x3698000000000000, 0, 0, 0x36A0000000000000, 0x8A074000, 0 },
    { "fmul exact denormal, UE clear: no UX", A_FORM(63, 25, 1u, 0u, 3u),
      0x3FE0000000000000, 0, 0x0000000000000002, 0, 0x0000000000000001, 0x00014000, 0 },
    /* Single precision rounds once: rounding to double first would give 1.0. */
    { "fadds 1 + (2^-24 + 2^-60)", A_FORM(59, 21, 1u, 2u, 0u),
      0x3FF0000000000000, 0x3E70000000010000, 0, 0, 0x3FF0000020000000, 0x82064000, 0 },
    { "fmadds 1 * 1 + (2^-24 + 2^-60)", A_FORM(59, 29, 1u, 2u, 3u),
      0x3FF0000000000000, 0x3E70000000010000, 0x3FF0000000000000, 0, 0x3FF0000020000000, 0x82064000, 0 },
    /* An exact zero sum of opposite signs is -0 toward minus infinity (IEEE 754 6.3), in
     * single precision too, and negated by fnmadds. */
    { "fadds 1 + -1 toward -inf: -0", A_FORM(59, 21, 1u, 2u, 0u),
      0x3FF0000000000000, 0xBFF0000000000000, 0, 3, 0x8000000000000000, 0x00012003, 0 },
    { "fnmadds 1 * 1 + -1 toward -inf: +0", A_FORM(59, 31, 1u, 2u, 3u),
      0x3FF0000000000000, 0xBFF0000000000000, 0x3FF0000000000000, 3, 0, 0x00002003, 0 },
    /* OE (UE) set: an overflowing (tiny) result comes with its exponent adjusted by 1536,
     * 192 for a single-precision result; the exact adjusted value raises no XX. */
    { "fmul DBL_MAX * 2, OE: times 2^-1536", A_FORM(63, 25, 1u, 0u, 3u),
      0x7FEFFFFFFFFFFFFF, 0, 0x4000000000000000, 0x40, 0x1FFFFFFFFFFFFFFF, 0xD0004040, 0 },
    { "fmuls FLT_MAX * 2, OE: times 2^-192", A_FORM(59, 25, 1u, 0u, 3u),
      0x47EFFFFFE0000000, 0, 0x4000000000000000, 0x40, 0x3BFFFFFFE0000000, 0xD0004040, 0 },
    { "fmul DBL_MIN * 0.5, UE: times 2^1536", A_FORM(63, 25, 1u, 0u, 3u),
      0x0010000000000000, 0, 0x3FE0000000000000, 0x20, 0x6000000000000000, 0xC8004020, 0 },
    /* Fused: inf * 2 - inf is invalid; a product beyond the double range is exact. */
    { "fmsub inf * 2 - inf: VXISI", A_FORM(63, 28, 1u, 2u, 3u),
      0x7FF0000000000000, 0x7FF0000000000000, 0x4000000000000000, 0, 0x7FF8000000000000, 0xA0811000, 0 },
    { "fmsub DBL_MAX * 2 - DBL_MAX: exact", A_FORM(63, 28, 1u, 2u, 3u),
      0x7FEFFFFFFFFFFFFF, 0x7FEFFFFFFFFFFFFF, 0x4000000000000000, 0, 0x7FEFFFFFFFFFFFFF, 0x00004000, 0 },
    /* Conversions to integer. */
    { "fctiw 2^31 - 0.5: rounds out of range", X_FORM(14),
      0, 0x41DFFFFFFFE00000, 0, 0, 0xFFF800007FFFFFFF, 0xA0000100, 0 },
    { "fctiwz 2^31 - 0.5", X_FORM(15),
      0, 0x41DFFFFFFFE00000, 0, 0, 0xFFF800007FFFFFFF, 0x82020000, 0 },
    { "fctiw -2^31 - 0.5: ties to even, in range", X_FORM(14),
      0, 0xC1E0000000100000, 0, 0, 0xFFF8000080000000, 0x82020000, 0 },
    { "fctiw -inf", X_FORM(14),
      0, 0xFFF0000000000000, 0, 0, 0xFFF8000080000000, 0xA0000100, 0 },
    { "fctiw snan (the high word is undefined)", X_FORM(14),
      0, 0x7FF0000000000001, 0, 0, 0x0000000080000000, 0xA1000100, 0 },
    { "fctiw 2.5 toward +inf", X_FORM(14),
      0, 0x4004000000000000, 0, 2, 0xFFF8000000000003, 0x82060002, 0 },
    /* The estimates are the correctly rounded value (frsqrte: of the reciprocal of the
     * rounded square root). XX is not among the bits fres and frsqrte alter; FR and FI
     * are undefined. */
    { "fres 3", A_FORM(59, 24, 0u, 2u, 0u),
      0, 0x4008000000000000, 0, 0, 0x3FD5555560000000, 0x00004000, FRFI },
    { "frsqrte 2", A_FORM(63, 26, 0u, 2u, 0u),
      0, 0x4000000000000000, 0, 0, 0x3FE6A09E667F3BCC, 0x00004000, FRFI },
    { "fres 3, XE: no enabled exception", A_FORM(59, 24, 0u, 2u, 0u),
      0, 0x4008000000000000, 0, 0x08, 0x3FD5555560000000, 0x00004008, FRFI },
    { "fres -0: ZX", A_FORM(59, 24, 0u, 2u, 0u),
      0, 0x8000000000000000, 0, 0, 0xFFF0000000000000, 0x84009000, FRFI },
    { "frsqrte -1: VXSQRT", A_FORM(63, 26, 0u, 2u, 0u),
      0, 0xBFF0000000000000, 0, 0, 0x7FF8000000000000, 0xA0011200, FRFI },
    /* Compares. */
    { "fcmpo qnan: VXVC", CMP(32),
      0x7FF8000000000000, 0x3FF0000000000000, 0, 0, SENTINEL, 0xA0081000, 0 },
    { "fcmpo snan: VXSNAN and VXVC", CMP(32),
      0x7FF0000000000001, 0x3FF0000000000000, 0, 0, SENTINEL, 0xA1081000, 0 },
    { "fcmpu snan, VE: VXSNAN only", CMP(0),
      0x7FF0000000000001, 0x3FF0000000000000, 0, 0x80, SENTINEL, 0xE1001080, 0 },
    { "fcmpu -0, +0: equal", CMP(0),
      0x8000000000000000, 0, 0, 0, SENTINEL, 0x00002000, 0 },
};

static void check_spots(void)
{
    for (unsigned k = 0; k < sizeof spots / sizeof spots[0]; k++) {
        const struct spot *t = &spots[k];
        uint64_t out[4];
        step(t->insn, t->a, t->b, t->c, t->fpscr, false, out);
        CHECK(out[0] == t->want && (out[1] & ~t->ignore) == t->want_fpscr,
              "%s: frD %016llx FPSCR %08x, want %016llx %08x", t->what,
              (unsigned long long)out[0], (unsigned)out[1], (unsigned long long)t->want,
              t->want_fpscr);
    }
    /* stfs of a value below single's normal range truncates; lfs keeps a signalling
     * NaN signalling and normalises a denormal. */
    CHECK(ppc_dp_to_sp(0x380FFFFFE0000000) == 0x007FFFFF, "stfs denormalises truncating");
    CHECK(ppc_sp_to_dp(0x7F800001) == 0x7FF0000020000000, "lfs keeps a signalling NaN");
    CHECK(ppc_sp_to_dp(0x00000001) == 0x36A0000000000000, "lfs normalises a denormal");
}

static bool used(unsigned op, unsigned rm, unsigned v)
{
    return groups[op][rm][v].count != 0;
}

static int write_golden(const char *path)
{
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        return 1;
    }
    fprintf(fp, "# test_ppc_fpu: instruction, rounding mode, FPSCR state, cases, hash\n");
    for (unsigned op = 0; op < N_OPS; op++)
        for (unsigned rm = 0; rm < 4; rm++)
            for (unsigned v = 0; v < N_VARIANTS; v++)
                if (used(op, rm, v))
                    fprintf(fp, "%s %s %s %u %016llx\n", ops[op].name, rmname[rm], vname[v],
                            groups[op][rm][v].count, (unsigned long long)groups[op][rm][v].hash);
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

static void check_golden(const char *path)
{
    FILE *fp = fopen(path, "r");
    CHECK(fp != NULL, "open %s", path);
    if (!fp)
        return;
    static bool seen[N_OPS][4][N_VARIANTS];
    char line[256];
    while (fgets(line, sizeof line, fp)) {
        if (line[0] == '#' || line[0] == '\n')
            continue;
        char name[32], rms[8], vs[16];
        unsigned count;
        unsigned long long hash;
        if (sscanf(line, "%31s %7s %15s %u %llx", name, rms, vs, &count, &hash) != 5) {
            CHECK(0, "golden line: %s", line);
            continue;
        }
        int op = -1;
        for (unsigned k = 0; k < N_OPS; k++)
            if (!strcmp(ops[k].name, name))
                op = (int)k;
        int rm = find(rmname, 4, rms), v = find(vname, N_VARIANTS, vs);
        if (op < 0 || rm < 0 || v < 0 || !used((unsigned)op, (unsigned)rm, (unsigned)v)) {
            CHECK(0, "golden line names no group: %s", line);
            continue;
        }
        const group *g = &groups[op][rm][v];
        seen[op][rm][v] = true;
        CHECK(g->count == count && g->hash == hash, "%s %s %s: %u cases hash %016llx, golden %u %016llx",
              name, rms, vs, g->count, (unsigned long long)g->hash, count, hash);
    }
    fclose(fp);
    for (unsigned op = 0; op < N_OPS; op++)
        for (unsigned rm = 0; rm < 4; rm++)
            for (unsigned v = 0; v < N_VARIANTS; v++)
                if (used(op, rm, v))
                    CHECK(seen[op][rm][v], "%s %s %s missing from the golden file",
                          ops[op].name, rmname[rm], vname[v]);
}

int main(int argc, char **argv)
{
    const char *golden = NULL, *out = NULL;
    if (argc >= 3 && !strcmp(argv[1], "--write")) {
        out = argv[2];
    } else if (argc >= 3 && !strcmp(argv[1], "--dump")) {
        dump = fopen(argv[2], "w");
        if (!dump) {
            perror(argv[2]);
            return 1;
        }
        dump_only = argc >= 4 ? argv[3] : NULL;
    } else if (argc == 2) {
        golden = argv[1];
    } else {
        fprintf(stderr, "usage: %s GOLDEN | --write FILE | --dump FILE [OP]\n", argv[0]);
        return 2;
    }

    m = tm_new(&uam_isa_ppc32);
    if (!m) {
        fprintf(stderr, "machine init failed\n");
        return 1;
    }
    cpu = uam_machine_cpu(m, 0);
    tm_seal_at(m, 0);

    if (!dump && !out)
        check_spots();
    run_all();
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
    CHECK(host_mode_lost == 0, "%d calls changed the host rounding mode", host_mode_lost);

    /* Again under another host rounding mode with every host flag raised. */
    static group first[N_OPS][4][N_VARIANTS];
    memcpy(first, groups, sizeof first);
    fesetround(FE_UPWARD);
    feraiseexcept(FE_ALL_EXCEPT);
    run_all();
    fesetround(FE_TONEAREST);
    feclearexcept(FE_ALL_EXCEPT);
    for (unsigned op = 0; op < N_OPS; op++)
        for (unsigned rm = 0; rm < 4; rm++)
            for (unsigned v = 0; v < N_VARIANTS; v++)
                CHECK(first[op][rm][v].hash == groups[op][rm][v].hash,
                      "%s %s %s changes with the host's rounding mode or flags",
                      ops[op].name, rmname[rm], vname[v]);
    CHECK(host_mode_lost == 0, "%d calls changed the host rounding mode", host_mode_lost);

    tm_free(m);
    printf("test_ppc_fpu: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
