/*
 * fpbench.c - What an operation of the software floating-point core (uam/fp.h) costs.
 *
 * For each operation and format: a fixed table of 4096 operands (pairs, triples) drawn
 * once from a seeded generator (mostly normal values, some subnormals, infinities, zeros
 * and NaNs), the operation run over the table 256 times, and the time per call in
 * nanoseconds (an integer: no floating point here either), the best of five runs. One
 * line per operation and format, tab-separated, in a fixed order:
 *
 *   OPERATION  FORMAT  NS
 *
 * The rows: add, sub, mul, div, sqrt and fma in binary32 and binary64 (add to sqrt in x80
 * too), convert binary64 -> binary32 and x80 -> binary64, to_int (32-bit signed), from_int
 * (64-bit signed), compare, and the x80 remainder with exponent differences below 8 and of
 * 60. Nothing else is printed and no file is written.
 *
 *   taskset -c 4 build/tests/fpbench [--runs N]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "uam/fp.h"

#define N_OPERANDS 4096
#define N_PASSES   256

static unsigned runs = 5;
static uint64_t rng_state = 0xF9B;

static uint64_t rng(void)   /* splitmix64 */
{
    uint64_t z = (rng_state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}

/* A value of f: normal mostly (exponent near 1, so results stay in range), then
 * subnormals, zeros, infinities and NaNs. */
static uam_fpv draw(uam_fp_fmt f, int spread)
{
    uint64_t r = rng(), k = rng() % 64;
    bool neg = r & 1;
    if (f == UAM_FP_X80) {
        uint64_t m = rng() | UINT64_C(1) << 63;
        uint16_t e = (uint16_t)(16383 - spread + (int)(rng() % (2 * (unsigned)spread + 1)));
        if (k == 0) return uam_fp_x80(neg ? 0x8000 : 0, 0);
        if (k == 1) return uam_fp_x80(neg ? 0x8000 : 0, m >> 1);
        if (k == 2) return uam_fp_x80(0x7FFF, UINT64_C(1) << 63);
        return uam_fp_x80((uint16_t)((neg ? 0x8000u : 0) | e), m);
    }
    const unsigned fb = f == UAM_FP_B32 ? 23 : 52, bias = f == UAM_FP_B32 ? 127 : 1023;
    const uint64_t frac = r >> (64 - fb), sign = (uint64_t)neg << (f == UAM_FP_B32 ? 31 : 63);
    uint64_t e = bias - (unsigned)spread + rng() % (2 * (unsigned)spread + 1);
    if (k == 0) return uam_fp_b64(sign);
    if (k == 1) return uam_fp_b64(sign | frac);                              /* subnormal */
    if (k == 2) return uam_fp_b64(sign | (uint64_t)(2 * bias + 1) << fb);    /* infinity */
    if (k == 3) return uam_fp_b64(sign | (uint64_t)(2 * bias + 1) << fb | frac | 1);   /* NaN */
    return uam_fp_b64(sign | e << fb | frac);
}

static uam_fpv A[N_OPERANDS], B[N_OPERANDS], D[N_OPERANDS];
static volatile uint64_t sink;

enum op { ADD, SUB, MUL, DIV, SQRT, FMA, CVT, TOI, FROMI, CMP, REM };

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t pass(enum op op, uam_fp_fmt rf, uam_fp_fmt f)
{
    uam_fp_ctx c = uam_fp_ctx_make(f == UAM_FP_X80 ? &uam_fp_x87 : &uam_fp_ppc, UAM_FP_RNE);
    uint64_t acc = 0;
    unsigned q;
    bool partial;
    for (unsigned i = 0; i < N_OPERANDS; i++) {
        uam_fpv r = { 0, 0 };
        switch (op) {
        case ADD:   r = uam_fp_add(&c, rf, f, A[i], B[i]); break;
        case SUB:   r = uam_fp_sub(&c, rf, f, A[i], B[i]); break;
        case MUL:   r = uam_fp_mul(&c, rf, f, A[i], B[i]); break;
        case DIV:   r = uam_fp_div(&c, rf, f, A[i], B[i]); break;
        case SQRT:  r = uam_fp_sqrt(&c, rf, f, A[i]); break;
        case FMA:   r = uam_fp_fma(&c, rf, f, A[i], B[i], D[i], 0); break;
        case CVT:   r = uam_fp_convert(&c, rf, f, A[i]); break;
        case TOI:   r.m = uam_fp_to_int(&c, f, A[i], 32, true, UAM_FP_RTZ, 0); break;
        case FROMI: r = uam_fp_from_int(&c, rf, A[i].m, 64, true, 0); break;
        case CMP:   r.m = (uint64_t)uam_fp_compare(&c, f, A[i], B[i], false); break;
        case REM:   r = uam_fp_rem(&c, f, A[i], B[i], UAM_FP_REM_NEAREST, 0, &q, &partial); break;
        }
        acc += r.m ^ r.se;
    }
    return acc ^ c.flags;
}

static void bench(const char *name, enum op op, uam_fp_fmt rf, uam_fp_fmt f, int spread,
                  int rem_diff)
{
    static const char *const fname[3] = { "b32", "b64", "x80" };
    rng_state = 0xF9B + (uint64_t)op * 131 + (uint64_t)rf * 17 + (uint64_t)f;
    for (unsigned i = 0; i < N_OPERANDS; i++) {
        A[i] = draw(f, spread);
        B[i] = draw(f, spread);
        D[i] = draw(f, spread);
        if (op == FROMI) {
            const uint64_t m = rng();
            A[i].m = m >> (rng() % 64);
        }
        if (rem_diff >= 0) {        /* x80 normals, exponents rem_diff apart (or below 8) */
            uint16_t eb = (uint16_t)(16383 + rng() % 64);
            unsigned d = rem_diff ? (unsigned)rem_diff : (unsigned)(rng() % 8);
            A[i] = uam_fp_x80((uint16_t)(eb + d), rng() | UINT64_C(1) << 63);
            B[i] = uam_fp_x80(eb, rng() | UINT64_C(1) << 63);
        }
    }
    uint64_t best = ~UINT64_C(0);
    for (unsigned r = 0; r < runs; r++) {
        uint64_t t0 = now_ns(), acc = 0;
        for (unsigned p = 0; p < N_PASSES; p++)
            acc += pass(op, rf, f);
        uint64_t t = now_ns() - t0;
        sink = acc;
        if (t < best)
            best = t;
    }
    const uint64_t calls = (uint64_t)N_OPERANDS * N_PASSES;
    printf("%s\t%s%s%s\t%llu\n", name, rf != f ? fname[f] : "", rf != f ? "->" : "", fname[rf],
           (unsigned long long)((best + calls / 2) / calls));
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--runs") && i + 1 < argc) {
            runs = (unsigned)strtoul(argv[++i], NULL, 0);
            if (!runs)
                runs = 1;
        } else {
            fprintf(stderr, "usage: %s [--runs N]\n", argv[0]);
            return 2;
        }
    }
    static const struct { const char *name; enum op op; } arith[] = {
        { "add", ADD }, { "sub", SUB }, { "mul", MUL }, { "div", DIV }, { "sqrt", SQRT },
    };
    for (unsigned f = UAM_FP_B32; f <= UAM_FP_X80; f++) {
        for (unsigned k = 0; k < sizeof arith / sizeof arith[0]; k++)
            bench(arith[k].name, arith[k].op, (uam_fp_fmt)f, (uam_fp_fmt)f, 20, -1);
        if (f != UAM_FP_X80)
            bench("fma", FMA, (uam_fp_fmt)f, (uam_fp_fmt)f, 20, -1);
    }
    bench("convert", CVT, UAM_FP_B32, UAM_FP_B64, 20, -1);
    bench("convert", CVT, UAM_FP_B64, UAM_FP_X80, 20, -1);
    for (unsigned f = UAM_FP_B32; f <= UAM_FP_X80; f++) {
        bench("to_int", TOI, (uam_fp_fmt)f, (uam_fp_fmt)f, 20, -1);
        bench("from_int", FROMI, (uam_fp_fmt)f, (uam_fp_fmt)f, 20, -1);
        bench("compare", CMP, (uam_fp_fmt)f, (uam_fp_fmt)f, 20, -1);
    }
    bench("rem-small", REM, UAM_FP_X80, UAM_FP_X80, 20, 0);
    bench("rem-60", REM, UAM_FP_X80, UAM_FP_X80, 20, 60);
    return 0;
}
