/*
 * test_xtensa_fpu_pin.c - The Xtensa FP coprocessor's helper (isa/xtensa/xtensa_fpu.c)
 * gives the same result bits, FSR and status on every host and in every build. Every
 * instruction of the helper (ADD.S ... DIVN.S: the arithmetic, the fused multiply-adds, the
 * compares, the conversions to and from integers, the divide and square-root steps) runs
 * in the four rounding modes over the edge values, a fixed-seed random set and cases built
 * where results are hardest to get right (cancellation, overflow, underflow, conversion
 * limits, the DIVN.S exponent windows); and libgcc's four sequences (__divsf3,
 * __ieee754_sqrtf, __recipsf2, __rsqrtsf2) run as instruction streams. The cases of one
 * instruction and rounding mode hash to one line of tests/unit/xtensa_fpu_golden.txt.
 * The operands of a group do not depend on the mode, so two modes' dumps line up case by
 * case. Every case also checks that the helper returns UAM_OK and changes nothing but the
 * destination word and FSR.
 *
 *   test_xtensa_fpu_pin GOLDEN              check against the golden file
 *   test_xtensa_fpu_pin --write FILE        write the hashes (a new golden file; by hand only)
 *   test_xtensa_fpu_pin --dump FILE [INSN]  write every case, one per line (or only INSN's)
 *   test_xtensa_fpu_pin --time [INSN]       ns per helper call over each group's cases
 *   test_xtensa_fpu_pin --lifted interp|jit GOLDEN | --dump FILE [INSN]
 *                                           the same cases through lifted code
 *                                           (lifted_pin.h): each case's instruction (each
 *                                           sequence whole) in guest memory on an LX6 hart,
 *                                           run on the interpreter or the JIT, checked
 *                                           against the same golden file
 *
 *   test_xtensa_fpu_pin --lifted interp|jit --time [INSN]
 *                                           ns per instruction through lifted code: each
 *                                           case's instruction LT_COPIES times in one block
 *                                           against the stop instruction alone (the forms
 *                                           --time times in a directed mode in each of the
 *                                           three)
 *
 * Through lifted code the hart's register file is the test's, copied in before the run and
 * back after it (the F ops' flags folded into FSR first), with the words that steer the
 * hart rather than the case set first:
 * CPENABLE's coprocessor 0 on, the zero-overhead loop off (LBEG, LEND, LCOUNT, LOOPEN 0),
 * LITBASE, WCHECK and CALLINC 0. A sequence runs whole, MOV.S and NEG.S as the lifter
 * lifts them.
 *
 * Integer arithmetic only: the test uses no floating point of the host, so nothing in it
 * depends on the host's rounding or flags. The bare register file is the hart (as in
 * test_xtensa_fpu.c); xtensa_fpu_vectors.h is included for libgcc's programs only.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../isa/xtensa/xtensa.h"
#include "../../isa/xtensa/xtensa_opc.h"
#include "lifted_pin.h"
#include "test_machine.h"
#include "uam/isa/xtensa.h"
#include "xtensa_fpu_vectors.h"   /* generated: tests/isa-xtensa/gen-fpu-vectors.py */

uam_status xt_fpu_exec(uam_cpu *cpu, unsigned id, uint32_t insn);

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

#define SIGN 0x80000000u

/* ---- the instructions ------------------------------------------------------------ */

enum kind {
    K_ARITH,    /* FR[r] = FR[s] op FR[t] */
    K_FMA,      /* FR[r] = FR[r] +- FR[s] * FR[t] */
    K_DIVN,     /* FR[r] = FR[r] + FR[s] * FR[t] (the exponent windows) */
    K_CMP,      /* BR bit r = FR[s] pred FR[t] */
    K_FROMINT,  /* FR[r] = AR[s] * 2^-t */
    K_TOINT,    /* AR[r] = FR[s] * 2^t, rounded */
    K_UNARY,    /* FR[r] = f(FR[s]), t part of the opcode */
    K_MKDADJ,   /* FR[r] = f(FR[r], FR[s]), t part of the opcode */
    K_ADDEXP,   /* FR[r] = f(FR[r], FR[s]), t part of the opcode */
    K_CONST,    /* FR[r] = constant s, t part of the opcode */
};

typedef struct insn_def {
    unsigned id;
    uint32_t match;     /* the opcode word with r, s (and t where free) zero */
    unsigned kind;
} insn_def;

/* In this order in the golden file. The words are xtensa_opc.h's match values. */
static const insn_def insns[] = {
    { XTO_ADD_S,     0x0a0000, K_ARITH },
    { XTO_SUB_S,     0x1a0000, K_ARITH },
    { XTO_MUL_S,     0x2a0000, K_ARITH },
    { XTO_MADD_S,    0x4a0000, K_FMA },
    { XTO_MSUB_S,    0x5a0000, K_FMA },
    { XTO_MADDN_S,   0x6a0000, K_FMA },
    { XTO_UN_S,      0x1b0000, K_CMP },
    { XTO_OEQ_S,     0x2b0000, K_CMP },
    { XTO_UEQ_S,     0x3b0000, K_CMP },
    { XTO_OLT_S,     0x4b0000, K_CMP },
    { XTO_ULT_S,     0x5b0000, K_CMP },
    { XTO_OLE_S,     0x6b0000, K_CMP },
    { XTO_ULE_S,     0x7b0000, K_CMP },
    { XTO_FLOAT_S,   0xca0000, K_FROMINT },
    { XTO_UFLOAT_S,  0xda0000, K_FROMINT },
    { XTO_TRUNC_S,   0x9a0000, K_TOINT },
    { XTO_ROUND_S,   0x8a0000, K_TOINT },
    { XTO_FLOOR_S,   0xaa0000, K_TOINT },
    { XTO_CEIL_S,    0xba0000, K_TOINT },
    { XTO_UTRUNC_S,  0xea0000, K_TOINT },
    { XTO_CONST_S,   0xfa0030, K_CONST },
    { XTO_NEXP01_S,  0xfa00b0, K_UNARY },
    { XTO_DIV0_S,    0xfa0070, K_UNARY },
    { XTO_SQRT0_S,   0xfa0090, K_UNARY },
    { XTO_RECIP0_S,  0xfa0080, K_UNARY },
    { XTO_RSQRT0_S,  0xfa00a0, K_UNARY },
    { XTO_MKDADJ_S,  0xfa00d0, K_MKDADJ },
    { XTO_MKSADJ_S,  0xfa00c0, K_UNARY },
    { XTO_ADDEXP_S,  0xfa00e0, K_ADDEXP },
    { XTO_ADDEXPM_S, 0xfa00f0, K_ADDEXP },
    { XTO_DIVN_S,    0x7a0000, K_DIVN },
};
#define N_INSNS (sizeof insns / sizeof insns[0])
#define N_SEQS  4u
#define N_GROUPS (N_INSNS + N_SEQS)     /* the sequences after the instructions */

static const char *const seqname[N_SEQS] = { "div", "sqrt", "recip", "rsqrt" };
static const char *const rmname[4] = { "rn", "rz", "rp", "rm" };   /* FCR[1:0] 0..3 */

static bool fixed_t(unsigned kind)
{
    return kind == K_UNARY || kind == K_MKDADJ || kind == K_ADDEXP || kind == K_CONST;
}

static const char *gname(unsigned g)
{
    return g < N_INSNS ? xt_opnames[insns[g].id] : seqname[g - N_INSNS];
}

/* ---- the values ------------------------------------------------------------------- */

static const uint32_t E[] = {
    0x00000000, /* +0 */
    0x80000000, /* -0 */
    0x00000001, /* the smallest subnormal */
    0x80000001, /* its negation */
    0x00000003, /* a subnormal of two bits */
    0x00400000, /* a subnormal, half the smallest normal */
    0x007FFFFF, /* the largest subnormal */
    0x807FFFFF, /* its negation */
    0x00800000, /* the smallest normal */
    0x80800000, /* its negation */
    0x00800001, /* one ulp above it */
    0x00FFFFFF, /* the top of the smallest normal binade */
    0x01000000, /* 2^-125 */
    0x3F800000, /* 1 */
    0xBF800000, /* -1 */
    0x3F800001, /* 1 + 2^-23 */
    0x3F7FFFFF, /* 1 - 2^-24 */
    0x3F000000, /* 1/2 */
    0x3F000001, /* 1/2 + ulp */
    0x3FC00000, /* 1.5 */
    0xBFC00000, /* -1.5 */
    0x40000000, /* 2 */
    0x40400000, /* 3 */
    0x40490FDB, /* pi */
    0xC0490FDB, /* -pi */
    0x3EAAAAAB, /* 1/3 */
    0x33800000, /* 2^-24, half an ulp of 1 */
    0x34000000, /* 2^-23, an ulp of 1 */
    0x4B000000, /* 2^23 */
    0x4B800000, /* 2^24 */
    0x4B7FFFFF, /* 2^24 - 1 */
    0x4EFFFFFF, /* 2^31 - 128, the largest below 2^31 */
    0x4F000000, /* 2^31 */
    0xCF000000, /* -2^31 */
    0x4F800000, /* 2^32 */
    0x1F800000, /* 2^-64 */
    0x5F800000, /* 2^64 */
    0x0C000000, /* 2^-103 */
    0x7E800000, /* 2^126 */
    0x7F000000, /* 2^127 */
    0x7F7FFFFF, /* the largest finite */
    0xFF7FFFFF, /* its negation */
    0x7F800000, /* +infinity */
    0xFF800000, /* -infinity */
    0x7FC00000, /* the default NaN */
    0xFFC00000, /* the default NaN, negative */
    0x7F800001, /* a NaN without the top fraction bit */
    0x7FBFFFFF, /* another */
    0xFFFFFFFF, /* a negative NaN, every bit set */
    0x7FFFFFFF, /* a positive NaN, every fraction bit set */
};
#define N_E (sizeof E / sizeof E[0])

static const uint32_t E16[16] = {
    0x00000000, 0x80000000, 0x00000001, 0x00800000, 0x3F800000, 0xBF800000, 0x3FC00000,
    0x00FFFFFF, 0x7F7FFFFF, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000, 0x7F800001,
    0x3F800001, 0x40490FDB,
};

static uint64_t rng_state;

static uint64_t rng(void)   /* splitmix64 */
{
    uint64_t z = (rng_state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}

/* Every draw is its own full expression (an initialiser, a statement, an operand of ?:),
 * never two in one call's arguments or one operator's operands, whose order C leaves to
 * the compiler: the cases must be the same in every build. */
static uint32_t rng32(void) { return (uint32_t)rng(); }
static unsigned below(unsigned n) { return (unsigned)(rng() % n); }

/* A random binary32 from one of several classes (as gen-fpu-vectors.py's rand_f32). */
static uint32_t rand_f32(void)
{
    static const unsigned edge_exp[8] = { 0, 0, 1, 2, 3, 252, 253, 254 };
    unsigned k = below(100);
    uint32_t r = rng32();
    if (k < 15)                         /* subnormal or tiny, or huge */
        return (r & 0x807FFFFFu) | edge_exp[below(8)] << 23;
    if (k < 25)
        return E[below(N_E)];
    if (k < 60)                         /* moderate exponents, so operands interact */
        return (r & 0x807FFFFFu) | (100u + below(55)) << 23;
    return r;
}

/* A normal value with its biased exponent field ex and a random sign and fraction. */
static uint32_t with_exp(unsigned ex) { return (rng32() & 0x807FFFFFu) | ex << 23; }

/* The product of two normal values' significands, truncated to 24 bits, packed with
 * biased exponent field (computed by integer multiply; the operands' exponents keep it
 * normal). */
static uint32_t trunc_product(uint32_t s, uint32_t t)
{
    uint64_t p = (uint64_t)((s & 0x7FFFFFu) | 0x800000u) * ((t & 0x7FFFFFu) | 0x800000u);
    unsigned top = (unsigned)(p >> 47);
    uint32_t m = (uint32_t)(p >> (23 + top));
    unsigned be = ((s >> 23) & 0xFF) + ((t >> 23) & 0xFF) - 127 + top;
    return ((s ^ t) & SIGN) | be << 23 | (m & 0x7FFFFFu);
}

/* num * 2^e2 rounded to nearest even as binary32 (normal range only). */
static uint32_t pack_rne(bool neg, uint64_t num, int e2)
{
    unsigned bl = 0;
    for (uint64_t x = num; x; x >>= 1)
        bl++;
    uint64_t m;
    int sh = (int)bl - 24;
    if (sh > 0) {
        uint64_t rem = num & ((UINT64_C(1) << sh) - 1), half = UINT64_C(1) << (sh - 1);
        m = num >> sh;
        if (rem > half || (rem == half && (m & 1)))
            m++;
        if (m >> 24) {
            m >>= 1;
            sh++;
        }
    } else {
        m = num << -sh;
    }
    int be = e2 + sh + 23 + 127;
    return (neg ? SIGN : 0) | (uint32_t)be << 23 | ((uint32_t)m & 0x7FFFFFu);
}

/* MKDADJ.S's and MKSADJ.S's adjust word for D (the module's documented formula). */
static uint32_t adj_word(int d)
{
    d = d < -186 ? -186 : d > 186 ? 186 : d;
    int h = d < 0;
    return ((uint32_t)(d + 128 * h + 127) & 0xFF) << 23 | ((uint32_t)d & 0xFF) << 14;
}

/* ---- the cases --------------------------------------------------------------------- */

/* a: the destination before (FR[r], which is also an operand of the fused, DIVN.S,
 * MKDADJ.S, ADDEXP.S and ADDEXPM.S; BR for a compare; AR[r] for a conversion to an
 * integer); b: FR[s] (AR[s] for FLOAT.S and UFLOAT.S); c: FR[t]; t: the scale of a
 * conversion or CONST.S's immediate. One case in eight has random FCR bits above the
 * mode, one in eight a random FSR to OR into. */
typedef struct pcase {
    uint32_t a, b, c, fcr_hi, fsr_in;
    uint8_t  t;
} pcase;

static pcase *cases;
static unsigned n_cases, cap_cases;

static void push(uint32_t a, uint32_t b, uint32_t c, unsigned t)
{
    if (n_cases == cap_cases) {
        cap_cases = cap_cases ? 2 * cap_cases : 65536;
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
    p->t = (uint8_t)t;
    p->fcr_hi = below(8) == 0 ? rng32() & ~3u : 0;
    p->fsr_in = below(8) == 0 ? rng32() : 0;
}

static void gen_arith(unsigned id)
{
    for (unsigned x = 0; x < N_E; x++)
        for (unsigned y = 0; y < N_E; y++)
            push(rng32(), E[x], E[y], 0);
    for (unsigned k = 0; k < 20000; k++) {
        uint32_t prev = rng32(), a = rand_f32(), b = rand_f32();
        push(prev, a, b, 0);
    }
    for (unsigned k = 0; k < 2000; k++) {
        uint32_t a, b;
        if (id == XTO_MUL_S) {          /* exponents summing near overflow and underflow */
            int T = k < 1000 ? 381 + (int)below(7) - 3 : 100 + (int)below(30);
            int lo = T - 254 > 1 ? T - 254 : 1, hi = T - 1 < 254 ? T - 1 : 254;
            int ea = lo + (int)below((unsigned)(hi - lo + 1));
            a = with_exp((unsigned)ea);
            b = with_exp((unsigned)(T - ea));
        } else {                        /* near cancellation: b = -a (ADD.S), a (SUB.S) +- 3 ulp */
            a = rand_f32();
            uint32_t d = (uint32_t)((int)below(7) - 3);
            b = (id == XTO_ADD_S ? a ^ SIGN : a) + d;
        }
        push(rng32(), a, b, 0);
    }
}

static void gen_fma(unsigned id)
{
    for (unsigned x = 0; x < 16; x++)
        for (unsigned y = 0; y < 16; y++)
            for (unsigned z = 0; z < 16; z++)
                push(E16[x], E16[y], E16[z], 0);
    for (unsigned k = 0; k < 20000; k++) {
        uint32_t r = rand_f32(), s = rand_f32();
        push(r, s, rand_f32(), 0);
    }
    for (unsigned k = 0; k < 4000; k++) {   /* fr near -(fs * ft) (MSUB.S: near fs * ft) */
        uint32_t s = with_exp(100 + below(55)), t = with_exp(100 + below(55));
        uint32_t p = trunc_product(s, t);
        if (id != XTO_MSUB_S)
            p ^= SIGN;
        push(p + (uint32_t)((int)below(5) - 2), s, t, 0);
    }
}

/* fr and ft whose wrapped exponent fields differ by rel or 128 + rel. */
static void divn_window(bool high, uint32_t *r, uint32_t *t)
{
    int rel = (int)below(9) - 4;
    unsigned fq = below(256), fy = (fq + (unsigned)(high ? 128 + rel : rel)) & 0xFF;
    *r = with_exp(fq);
    *t = with_exp(fy);
}

static void gen_divn(void)
{
    for (unsigned k = 0; k < 16000; k++) {
        uint32_t r, t;
        divn_window(k >= 8000, &r, &t);
        uint32_t s = below(10) == 0 ? E[below(N_E)] : rand_f32();
        push(r, s, t, 0);
    }
    for (unsigned k = 0; k < 4000; k++) {
        uint32_t r = rng32(), s = rng32();
        push(r, s, rng32(), 0);
    }
    for (unsigned k = 0; k < 2000; k++) {
        uint32_t r, t;
        divn_window(k & 1, &r, &t);
        push(r, E[k % N_E], t, 0);
    }
}

static void gen_cmp(void)
{
    for (unsigned x = 0; x < N_E; x++)
        for (unsigned y = 0; y < N_E; y++)
            push(rng32(), E[x], E[y], 0);
    for (unsigned k = 0; k < 10000; k++) {
        uint32_t br = rng32(), a = rand_f32(), b = rand_f32();
        push(br, a, b, 0);
    }
    for (unsigned k = 0; k < 1000; k++) {
        if (k < 900) {
            uint32_t a = rand_f32();
            push(rng32(), a, a, 0);
        } else {
            push(rng32(), k & 1 ? SIGN : 0, k & 2 ? SIGN : 0, 0);
        }
    }
}

static const uint32_t int_edges[] = {
    0, 1, 0xFFFFFFFF, 2, 3, 0x00FFFFFD, 0x00FFFFFE, 0x00FFFFFF, 0x01000000, 0x01000001,
    0x01000002, 0x01000003, 0x01000005, 0xFEFFFFFF, 0xFF000001, 0xFF000000, 0xFEFFFFFD,
    0x7FFFFFFF, 0x80000000, 0x80000001, 0x7FFFFFC0, 0x7FFFFFBF, 0x7FFFFF80, 0x7FFFFF7F,
    0x7FFFFF40, 0xFFFFFF80, 0xFFFFFF7F, 0x80000040, 0x80000041, 0x800000C0, 0x0000FFFF,
    0x00010001, 0xFFFFFFFE, 0x40000001, 0x40000040, 0x40000080, 0xC0000040, 0x00800001,
    0x00000005, 0x12345678,
};

static void gen_fromint(void)
{
    for (unsigned x = 0; x < sizeof int_edges / sizeof int_edges[0]; x++)
        for (unsigned t = 0; t < 16; t++)
            push(rng32(), int_edges[x], 0, t);
    for (unsigned k = 0; k < 20000; k++) {
        uint32_t v = rng32(), prev = rng32();
        switch (k & 3) {
        case 0: v &= 0xFFFF; break;                     /* small */
        case 1: v >>= below(32); break;                 /* any width */
        default: break;
        }
        push(prev, v, 0, below(16));
    }
}

/* The conversion limits and halfway cases, as (sign, num, e2): num * 2^e2. */
static const struct { bool neg; uint64_t num; int e2; } bounds[] = {
    { 0, 0x7FFFFFFF, 0 },  { 0, 0xFFFFFFFF, -1 },  { 0, UINT64_C(1) << 31, 0 },
    { 0, 0x80000080, 0 },  { 0, 0xFFFFFF80, 0 },  { 0, UINT64_C(0x1FFFFFFFF), -1 },
    { 0, UINT64_C(1) << 32, 0 }, { 0, UINT64_C(1) << 33, 0 }, { 0, 0xFFFFFF00, 0 },
    { 0, 0x7FFFFF80, 0 },  { 1, UINT64_C(1) << 31, 0 }, { 1, UINT64_C(0x100000001), -1 },
    { 1, 0x80000001, 0 },  { 1, 0x80000100, 0 },  { 1, 0xFFFFFFFF, -1 },
    { 1, 0x7FFFFF80, 0 },  { 0, 1, -1 }, { 0, 3, -1 }, { 0, 5, -1 }, { 0, 7, -1 },
    { 1, 1, -1 }, { 1, 3, -1 }, { 1, 5, -1 }, { 1, 7, -1 }, { 0, 1, -2 }, { 0, 3, -2 },
    { 1, 3, -2 }, { 0, 1, 0 }, { 1, 1, 0 }, { 0, 247, -1 }, { 1, 247, -1 },
    { 0, 1, -30 }, { 1, 1, -30 }, { 0, 0x1000001, 0 }, { 0, 0x20001, -1 },
};

static void gen_toint(void)
{
    for (unsigned x = 0; x < N_E; x++)
        for (unsigned t = 0; t < 16; t++)
            push(rng32(), E[x], 0, t);
    for (unsigned t = 0; t < 16; t++)
        for (unsigned x = 0; x < sizeof bounds / sizeof bounds[0]; x++) {
            uint32_t b = pack_rne(bounds[x].neg, bounds[x].num, bounds[x].e2 - (int)t);
            for (int d = -1; d <= 1; d++)
                push(rng32(), b + (uint32_t)d, 0, t);
        }
    for (unsigned k = 0; k < 20000; k++) {
        uint32_t prev = rng32(), x = k & 1 ? with_exp(115 + below(45)) : rand_f32();
        push(prev, x, 0, below(16));
    }
}

static void gen_unary(void)
{
    for (unsigned x = 0; x < N_E; x++)
        push(rng32(), E[x], 0, 0);
    for (unsigned ex = 0; ex < 256; ex++)
        for (unsigned j = 0; j < 64; j++) {
            uint32_t v = (rng32() & 0x8001FFFFu) | ex << 23 | j << 17;
            push(rng32(), v, 0, 0);
        }
    for (unsigned k = 0; k < 5000; k++) {
        uint32_t v = rand_f32();
        push(rng32(), v, 0, 0);
    }
}

static void gen_mkdadj(void)
{
    for (unsigned x = 0; x < N_E; x++)
        for (unsigned y = 0; y < N_E; y++)
            push(E[x], E[y], 0, 0);
    for (unsigned k = 0; k < 20000; k++) {
        uint32_t r = rand_f32();
        push(r, rand_f32(), 0, 0);
    }
    for (unsigned k = 0; k < 2000; k++) {      /* a divisor significand of all ones */
        uint32_t sg = rng32() & SIGN, r = sg | below(256) << 23 | 0x7FFFFFu;
        push(r, rand_f32(), 0, 0);
    }
}

static void gen_addexp(void)
{
    uint32_t words[2 * 373 + 6];
    unsigned n = 0;
    for (int d = -186; d <= 186; d++) {
        words[n++] = adj_word(d);
        words[n++] = adj_word(d) | 1;
    }
    for (uint32_t code = 0; code < 3; code++)
        for (uint32_t s = 0; s < 2; s++)
            words[n++] = 0x8u | code << 1 | s;
    for (unsigned w = 0; w < n; w++)
        for (unsigned k = 0; k < 32; k++)
            push(rand_f32(), words[w], 0, 0);
    for (unsigned k = 0; k < 10000; k++) {
        uint32_t r = rand_f32();
        push(r, k & 1 ? rng32() : rand_f32(), 0, 0);
    }
}

static void gen_const(void)
{
    for (unsigned imm = 0; imm < 16; imm++)
        for (unsigned k = 0; k < 64; k++)
            push(rng32(), 0, 0, imm);
}

static void gen_seq(unsigned q)
{
    if (q == XT_FPU_DIV) {
        for (unsigned x = 0; x < N_E; x++)
            for (unsigned y = 0; y < N_E; y++)
                push(E[x], E[y], 0, 0);
        for (unsigned k = 0; k < 5000; k++) {
            uint32_t a = rand_f32();
            push(a, rand_f32(), 0, 0);
        }
        for (unsigned k = 0; k < 1000; k++) {  /* a = b * q +- 1 ulp */
            uint32_t b = with_exp(100 + below(55)), qq = with_exp(100 + below(55));
            push(trunc_product(b, qq) + (uint32_t)((int)below(3) - 1), b, 0, 0);
        }
        return;
    }
    for (unsigned x = 0; x < N_E; x++)
        push(E[x], 0, 0, 0);
    for (unsigned k = 0; k < 5000; k++) {
        uint32_t a = rand_f32();
        if (q == XT_FPU_SQRT && below(10) != 0)
            a &= ~SIGN;
        push(a, 0, 0, 0);
    }
}

/* The cases of group g (an instruction, or a sequence after N_INSNS), the same draws on
 * every host and in every mode. */
static void gen_group(unsigned g)
{
    n_cases = 0;
    rng_state = UINT64_C(0x5EED) + (uint64_t)g * 1000003u;
    if (g >= N_INSNS) {
        gen_seq(g - N_INSNS);
        return;
    }
    switch (insns[g].kind) {
    case K_ARITH:   gen_arith(insns[g].id); break;
    case K_FMA:     gen_fma(insns[g].id); break;
    case K_DIVN:    gen_divn(); break;
    case K_CMP:     gen_cmp(); break;
    case K_FROMINT: gen_fromint(); break;
    case K_TOINT:   gen_toint(); break;
    case K_UNARY:   gen_unary(); break;
    case K_MKDADJ:  gen_mkdadj(); break;
    case K_ADDEXP:  gen_addexp(); break;
    default:        gen_const(); break;
    }
}

/* ---- running and recording --------------------------------------------------------- */

static uint8_t regs[XT_REGFILE_SIZE];
static uam_cpu cpu;

static uint32_t rd(uint32_t off) { return xt_reg(&cpu, off); }
static void wr(uint32_t off, uint32_t v) { xt_set_reg(&cpu, off, v); }

/* ---- through lifted code -------------------------------------------------------------- */

static int lifted = -1;     /* the backend of --lifted: 0 the interpreter, 1 the JIT */
static lp_ctx lp;
static uam_machine *lm;     /* the lifted runs' machine */
static uam_cpu *lcpu;

#define L_RAM   0x00100000u
#define L_CODE  0x00010000u

/* The words that steer the hart, set before a lifted run (and before the test's copy of
 * the register file is taken to compare). */
static void lifted_steady(void)
{
    if (lifted < 0)
        return;
    wr(XT_CPENABLE, 1);
    wr(XT_LBEG, 0);
    wr(XT_LEND, 0);
    wr(XT_LCOUNT, 0);
    wr(XT_LOOPEN, 0);
    wr(XT_LITBASE, 0);
    wr(XT_WCHECK, 0);
    wr(XT_CALLINC, 0);
}

/* Run the n instruction words (24 bits each) through lifted code, followed by ILL, with
 * the test's register file. */
static uam_status lifted_exec(const uint32_t *insn, unsigned n, const char *name, unsigned k)
{
    uint8_t code[240];
    static const uint8_t ill[3] = { 0, 0, 0 };
    for (unsigned j = 0; j < n; j++)
        for (unsigned i = 0; i < 3; i++)
            code[3 * j + i] = (uint8_t)(insn[j] >> (8 * i));    /* little-endian */
    uint64_t at = lp_place(&lp, code, 3 * n, ill, sizeof ill);
    memcpy(lcpu->regfile, regs, sizeof regs);
    int r = lp_run(&lp, at, at + 3 * n);
    uam_cpu_fp_fold(lcpu);   /* FSR as the guest would read it */
    memcpy(regs, lcpu->regfile, sizeof regs);
    CHECK(r == LP_DONE, "%s case %u (0x%06x): lifted run stopped with exception kind %d cause %llu"
          " at 0x%llx", name, k, (unsigned)insn[0], lp.n_exc ? (int)lp.exc.kind : -1,
          (unsigned long long)lp.exc.cause, (unsigned long long)lcpu->pc);
    return r == LP_DONE ? UAM_OK : (uam_status)0x7EEE;
}

/* Fill the register file with a different pattern for each case (copied from
 * test_xtensa_fpu.c). */
static void scramble(uint32_t seed)
{
    uint32_t x = seed * 2654435761u + 1;
    for (unsigned i = 0; i < XT_REGFILE_SIZE; i++) {
        x ^= x << 13;
        x ^= x >> 17;
        x ^= x << 5;
        regs[i] = (uint8_t)x;
    }
}

typedef struct group {
    uint64_t hash;
    unsigned count;
} group;

static group groups[N_GROUPS][4];
static FILE *dump;
static const char *dump_only;

static void mix(uint64_t *h, uint64_t v)   /* FNV-1a over the eight bytes */
{
    for (unsigned k = 0; k < 8; k++) {
        *h ^= (v >> (8 * k)) & 0xFF;
        *h *= UINT64_C(0x100000001B3);
    }
}

static void record(unsigned g, unsigned m, const uint32_t in[7], const uint32_t out[3])
{
    group *gr = &groups[g][m];
    for (unsigned k = 0; k < 7; k++)
        mix(&gr->hash, in[k]);
    for (unsigned k = 0; k < 3; k++)
        mix(&gr->hash, out[k]);
    gr->count++;
    if (dump && (!dump_only || !strcmp(dump_only, gname(g))))
        fprintf(dump, "%s %s %06x %08x %08x %08x %08x %08x %08x -> %08x %08x %u\n",
                gname(g), rmname[m], (unsigned)in[0], (unsigned)in[1], (unsigned)in[2],
                (unsigned)in[3], (unsigned)in[4], (unsigned)in[5], (unsigned)in[6],
                (unsigned)out[0], (unsigned)out[1], (unsigned)out[2]);
}

/* The registers case k of an instruction uses: r, s, t always distinct; CONST.S's s is
 * its immediate, a conversion's t its scale. */
static uint32_t encode(const insn_def *d, unsigned k, const pcase *p, unsigned *r,
                       unsigned *s, unsigned *t)
{
    *r = k % 16;
    *s = (k + 5) % 16;
    *t = (k + 11) % 16;
    if (d->kind == K_CONST)
        *s = p->t;
    if (d->kind == K_FROMINT || d->kind == K_TOINT)
        *t = p->t;
    return d->match | *r << 12 | *s << 8 | (fixed_t(d->kind) ? 0 : *t << 4);
}

/* Write the case's operands; returns the destination's offset. */
static uint32_t load(const insn_def *d, const pcase *p, unsigned r, unsigned s, unsigned t)
{
    switch (d->kind) {
    case K_CMP:
        wr(XT_BR, p->a);
        wr(XT_F(s), p->b);
        wr(XT_F(t), p->c);
        return XT_BR;
    case K_TOINT:
        wr(XT_A(r), p->a);
        wr(XT_F(s), p->b);
        return XT_A(r);
    case K_FROMINT:
        wr(XT_F(r), p->a);
        wr(XT_A(s), p->b);
        return XT_F(r);
    default:
        wr(XT_F(r), p->a);
        if (d->kind != K_CONST)
            wr(XT_F(s), p->b);
        if (!fixed_t(d->kind))
            wr(XT_F(t), p->c);
        return XT_F(r);
    }
}

static void run_insn(unsigned g, unsigned m)
{
    const insn_def *d = &insns[g];
    for (unsigned k = 0; k < n_cases; k++) {
        const pcase *p = &cases[k];
        unsigned r, s, t;
        uint32_t insn = encode(d, k, p, &r, &s, &t);
        scramble(g * 1000003u + k);
        uint32_t dest = load(d, p, r, s, t);
        uint32_t fcr = m | p->fcr_hi;
        wr(XT_FCR, fcr);
        wr(XT_FSR, p->fsr_in);
        lifted_steady();
        uint8_t before[XT_REGFILE_SIZE];
        memcpy(before, regs, sizeof before);
        uam_status st = lifted >= 0 ? lifted_exec(&insn, 1, gname(g), k)
                                    : xt_fpu_exec(&cpu, d->id, insn);
        bool others = true;
        for (unsigned b = 0; b < XT_REGFILE_SIZE; b++)
            if (regs[b] != before[b] && !(b >= dest && b < dest + 4)
                && !(b >= XT_FSR && b < XT_FSR + 4))
                others = false;
        CHECK(st == UAM_OK && others, "%s %s case %u (0x%06x): status %d, %s", gname(g),
              rmname[m], k, (unsigned)insn, (int)st,
              others ? "nothing else written" : "another register written");
        const uint32_t in[7] = { insn, fcr, p->fsr_in, p->a, p->b, p->c, dest };
        const uint32_t out[3] = { rd(dest), rd(XT_FSR), (uint32_t)st };
        record(g, m, in, out);
    }
}

/* One run of libgcc's sequence q: f1 = a, f2 = b, the result in f0. MOV.S and NEG.S are
 * lifted inline, not the helper's: the test does them. */
static uam_status (*volatile exec_fn)(uam_cpu *, unsigned, uint32_t) = xt_fpu_exec;

static uint32_t run_prog(unsigned q, uint32_t a, uint32_t b, unsigned fcr)
{
    const xt_fpu_step *st = xt_fpu_progs[q].steps;
    uint32_t bad = 0;
    for (unsigned f = 0; f < 16; f++)
        wr(XT_F(f), 0);
    wr(XT_F(1), a);
    wr(XT_F(2), b);
    wr(XT_FCR, fcr);
    wr(XT_FSR, 0);
    if (lifted >= 0) {
        uint32_t w[80];
        unsigned n = xt_fpu_progs[q].n;
        if (n > 79)
            return 1;
        for (unsigned k = 0; k < n; k++)
            w[k] = st[k].insn;
        lifted_steady();
        return lifted_exec(w, n, seqname[q], 0) != UAM_OK;
    }
    for (unsigned k = 0; k < xt_fpu_progs[q].n; k++) {
        unsigned r = (st[k].insn >> 12) & 15, s = (st[k].insn >> 8) & 15;
        if (st[k].id == XTO_MOV_S)
            wr(XT_F(r), rd(XT_F(s)));
        else if (st[k].id == XTO_NEG_S)
            wr(XT_F(r), rd(XT_F(s)) ^ SIGN);
        else
            bad |= exec_fn(&cpu, st[k].id, st[k].insn) != UAM_OK;
    }
    return bad;
}

static void run_seq(unsigned g, unsigned m)
{
    unsigned q = g - N_INSNS;
    for (unsigned k = 0; k < n_cases; k++) {
        const pcase *p = &cases[k];
        scramble(~(g * 1000003u + k));
        uint32_t bad = run_prog(q, p->a, p->b, m);
        CHECK(!bad, "%s %s case %u: a step's status was not UAM_OK", gname(g), rmname[m], k);
        const uint32_t in[7] = { 0, m, 0, p->a, p->b, 0, 0 };
        const uint32_t out[3] = { rd(XT_F(0)), rd(XT_FSR), bad };
        record(g, m, in, out);
    }
}

static unsigned long total_cases;

static void run_all(void)
{
    for (unsigned g = 0; g < N_GROUPS; g++) {
        gen_group(g);
        for (unsigned m = 0; m < 4; m++) {
            if (g < N_INSNS)
                run_insn(g, m);
            else
                run_seq(g, m);
            total_cases += n_cases;
        }
    }
}

/* ---- the golden file ------------------------------------------------------------- */

static int write_golden(const char *path)
{
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        return 1;
    }
    fprintf(fp, "# test_xtensa_fpu_pin: instruction, rounding mode, cases, hash\n");
    for (unsigned g = 0; g < N_GROUPS; g++)
        for (unsigned m = 0; m < 4; m++)
            fprintf(fp, "%s %s %u %016llx\n", gname(g), rmname[m], groups[g][m].count,
                    (unsigned long long)groups[g][m].hash);
    fclose(fp);
    return 0;
}

static void check_golden(const char *path)
{
    FILE *fp = fopen(path, "r");
    CHECK(fp != NULL, "open %s", path);
    if (!fp)
        return;
    static bool seen[N_GROUPS][4];
    char line[256];
    while (fgets(line, sizeof line, fp)) {
        if (line[0] == '#' || line[0] == '\n')
            continue;
        char name[32], rms[8];
        unsigned count;
        unsigned long long hash;
        if (sscanf(line, "%31s %7s %u %llx", name, rms, &count, &hash) != 4) {
            CHECK(0, "golden line: %s", line);
            continue;
        }
        int g = -1, m = -1;
        for (unsigned k = 0; k < N_GROUPS; k++)
            if (!strcmp(gname(k), name))
                g = (int)k;
        for (unsigned k = 0; k < 4; k++)
            if (!strcmp(rmname[k], rms))
                m = (int)k;
        if (g < 0 || m < 0) {
            CHECK(0, "golden line names no group: %s", line);
            continue;
        }
        const group *gr = &groups[g][m];
        seen[g][m] = true;
        CHECK(gr->count == count && gr->hash == hash,
              "%s %s: got %u cases hash %016llx, golden %u %016llx", name, rms, gr->count,
              (unsigned long long)gr->hash, count, hash);
    }
    fclose(fp);
    for (unsigned g = 0; g < N_GROUPS; g++)
        for (unsigned m = 0; m < 4; m++)
            CHECK(seen[g][m], "%s %s missing from the golden file", gname(g), rmname[m]);
}

/* ---- timing ------------------------------------------------------------------------- */

static uam_status no_exec(uam_cpu *c, unsigned id, uint32_t insn)
{
    (void)c;
    (void)id;
    (void)insn;
    return UAM_OK;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

typedef struct tcase {
    uint32_t insn, off[3], val[3], fcr;
} tcase;

#define T_PASSES 16u
#define T_RUNS   5u

/* Best of five: 16 passes over the cases, each writing three registers and FCR, then the
 * call through exec_fn. */
static uint64_t time_insn(const insn_def *d, const tcase *tc, unsigned n)
{
    uint64_t best = UINT64_MAX;
    for (unsigned run = 0; run < T_RUNS; run++) {
        uint64_t t0 = now_ns();
        for (unsigned pass = 0; pass < T_PASSES; pass++)
            for (unsigned k = 0; k < n; k++) {
                wr(tc[k].off[0], tc[k].val[0]);
                wr(tc[k].off[1], tc[k].val[1]);
                wr(tc[k].off[2], tc[k].val[2]);
                wr(XT_FCR, tc[k].fcr);
                exec_fn(&cpu, d->id, tc[k].insn);
            }
        uint64_t dt = now_ns() - t0;
        if (dt < best)
            best = dt;
    }
    return best;
}

static uint64_t time_seq(unsigned q, unsigned m)
{
    uint64_t best = UINT64_MAX;
    for (unsigned run = 0; run < T_RUNS; run++) {
        uint64_t t0 = now_ns();
        for (unsigned pass = 0; pass < T_PASSES; pass++)
            for (unsigned k = 0; k < n_cases; k++)
                run_prog(q, cases[k].a, cases[k].b, m);
        uint64_t dt = now_ns() - t0;
        if (dt < best)
            best = dt;
    }
    return best;
}

static void print_row(const char *name, unsigned m, unsigned n, uint64_t with,
                      uint64_t without, uint64_t calls)
{
    uint64_t net = with > without ? with - without : 0;
    uint64_t c100 = net * 100 / calls;
    printf("%s\t%s\t%u\t%llu.%02llu\n", name, rmname[m], n,
           (unsigned long long)(c100 / 100), (unsigned long long)(c100 % 100));
    fflush(stdout);
}

/* The arithmetic, FLOAT.S and DIVN.S are also timed in a directed mode. */
static bool time_rm(unsigned id)
{
    return id == XTO_ADD_S || id == XTO_SUB_S || id == XTO_MUL_S || id == XTO_MADD_S
        || id == XTO_MSUB_S || id == XTO_MADDN_S || id == XTO_FLOAT_S || id == XTO_DIVN_S;
}

static void time_all(const char *only)
{
    printf("# insn\tmode\tcases\tns per helper call (best of %u, %u passes)\n", T_RUNS,
           T_PASSES);
    for (unsigned g = 0; g < N_GROUPS; g++) {
        if (only && strcmp(only, gname(g)))
            continue;
        gen_group(g);
        if (g >= N_INSNS) {
            unsigned q = g - N_INSNS, steps = 0;
            for (unsigned k = 0; k < xt_fpu_progs[q].n; k++)
                steps += xt_fpu_progs[q].steps[k].id != XTO_MOV_S
                      && xt_fpu_progs[q].steps[k].id != XTO_NEG_S;
            exec_fn = xt_fpu_exec;
            uint64_t with = time_seq(q, 0);
            exec_fn = no_exec;
            uint64_t without = time_seq(q, 0);
            exec_fn = xt_fpu_exec;
            print_row(gname(g), 0, n_cases, with, without,
                      (uint64_t)n_cases * steps * T_PASSES);
            continue;
        }
        const insn_def *d = &insns[g];
        tcase *tc = malloc(n_cases * sizeof *tc);
        if (!tc) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
        for (unsigned m = 0; m < 4; m += 3) {
            if (m == 3 && !time_rm(d->id))
                continue;
            for (unsigned k = 0; k < n_cases; k++) {
                unsigned r, s, t;
                tc[k].insn = encode(d, k, &cases[k], &r, &s, &t);
                for (unsigned j = 0; j < 3; j++) {   /* unused slots rewrite the first */
                    tc[k].off[j] = XT_F(r);
                    tc[k].val[j] = cases[k].a;
                }
                switch (d->kind) {
                case K_CMP:
                    tc[k].off[0] = XT_BR;
                    tc[k].off[1] = XT_F(s);
                    tc[k].off[2] = XT_F(t);
                    break;
                case K_TOINT:
                    tc[k].off[0] = tc[k].off[2] = XT_A(r);
                    tc[k].off[1] = XT_F(s);
                    break;
                case K_FROMINT:
                    tc[k].off[1] = XT_A(s);
                    break;
                case K_CONST:
                    break;
                default:
                    tc[k].off[1] = XT_F(s);
                    if (!fixed_t(d->kind))
                        tc[k].off[2] = XT_F(t);
                    break;
                }
                tc[k].val[1] = cases[k].b;
                if (tc[k].off[2] != tc[k].off[0])
                    tc[k].val[2] = cases[k].c;
                else
                    tc[k].val[2] = cases[k].a;
                if (d->kind == K_CONST)
                    tc[k].val[1] = cases[k].a;
                tc[k].fcr = m;
            }
            wr(XT_FSR, 0);
            exec_fn = xt_fpu_exec;
            uint64_t with = time_insn(d, tc, n_cases);
            exec_fn = no_exec;
            uint64_t without = time_insn(d, tc, n_cases);
            exec_fn = xt_fpu_exec;
            print_row(gname(g), m, n_cases, with, without, (uint64_t)n_cases * T_PASSES);
        }
        free(tc);
    }
}

/* Through lifted code: each case's instruction LT_COPIES times in a row before the stop
 * instruction, run from the case's register file, against the stop instruction alone run
 * from the same register files; best of T_RUNS runs of T_PASSES passes each. A sequence
 * runs whole, against the stop instruction alone, per step it holds. */
#define LT_COPIES 16u

static uint64_t time_lifted_runs(const uint8_t *img, const uint64_t *at, unsigned n)
{
    uint64_t best = UINT64_MAX;
    for (unsigned run = 0; run < T_RUNS; run++) {
        uint64_t t0 = now_ns();
        for (unsigned pass = 0; pass < T_PASSES; pass++)
            for (unsigned k = 0; k < n; k++) {
                memcpy(lcpu->regfile, img + (size_t)k * XT_REGFILE_SIZE, XT_REGFILE_SIZE);
                lp_run(&lp, at[2 * k], at[2 * k + 1]);
            }
        uint64_t dt = now_ns() - t0;
        if (dt < best)
            best = dt;
    }
    return best;
}

static void time_lifted(const char *only)
{
    static const uint8_t ill[3] = { 0, 0, 0 };
    printf("# insn\tmode\tcases\tns per instruction through lifted code on the %s"
           " (best of %u, %u passes, %u copies)\n", lifted ? "JIT" : "interpreter", T_RUNS,
           T_PASSES, LT_COPIES);
    uint8_t *img = NULL;
    uint64_t *at = NULL, *at0 = NULL;
    for (unsigned g = 0; g < N_GROUPS; g++) {
        if (only && strcmp(only, gname(g)))
            continue;
        gen_group(g);
        img = realloc(img, (size_t)n_cases * XT_REGFILE_SIZE);
        at = realloc(at, (size_t)n_cases * 2 * sizeof *at);
        at0 = realloc(at0, (size_t)n_cases * 2 * sizeof *at0);
        if (!img || !at || !at0) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
        for (unsigned m = 0; m < 4; m++) {
            if (g < N_INSNS && m && !time_rm(insns[g].id))
                continue;
            if (g >= N_INSNS && m)
                continue;
            uint64_t steps = LT_COPIES;
            lp_clear(&lp);   /* every place of the group in the code area at once */
            uam_hart_flush(uam_machine_hart(lm, 0));
            for (unsigned k = 0; k < n_cases; k++) {
                uint8_t code[240];
                unsigned len;
                if (g < N_INSNS) {
                    const insn_def *d = &insns[g];
                    unsigned r, s, t;
                    uint32_t insn = encode(d, k, &cases[k], &r, &s, &t);
                    scramble(g * 1000003u + k);
                    load(d, &cases[k], r, s, t);
                    wr(XT_FCR, m | cases[k].fcr_hi);
                    wr(XT_FSR, 0);
                    for (unsigned j = 0; j < LT_COPIES; j++)
                        for (unsigned i = 0; i < 3; i++)
                            code[3 * j + i] = (uint8_t)(insn >> (8 * i));
                    len = 3 * LT_COPIES;
                } else {
                    const xt_fpu_step *st = xt_fpu_progs[g - N_INSNS].steps;
                    unsigned n = xt_fpu_progs[g - N_INSNS].n;
                    scramble(~(g * 1000003u + k));
                    for (unsigned f = 0; f < 16; f++)
                        wr(XT_F(f), 0);
                    wr(XT_F(1), cases[k].a);
                    wr(XT_F(2), cases[k].b);
                    wr(XT_FCR, m);
                    wr(XT_FSR, 0);
                    for (unsigned j = 0; j < n; j++)
                        for (unsigned i = 0; i < 3; i++)
                            code[3 * j + i] = (uint8_t)(st[j].insn >> (8 * i));
                    len = 3 * n;
                    steps = n;
                }
                lifted_steady();
                memcpy(img + (size_t)k * XT_REGFILE_SIZE, regs, XT_REGFILE_SIZE);
                at[2 * k] = lp_place(&lp, code, len, ill, sizeof ill);
                at[2 * k + 1] = at[2 * k] + len;
                at0[2 * k] = at0[2 * k + 1] = lp_place(&lp, code, 0, ill, sizeof ill);
            }
            for (unsigned k = 0; k < n_cases; k++) {
                memcpy(lcpu->regfile, img + (size_t)k * XT_REGFILE_SIZE, XT_REGFILE_SIZE);
                if (lp_run(&lp, at[2 * k], at[2 * k + 1]) != LP_DONE) {
                    fprintf(stderr, "%s case %u: the lifted run did not complete\n", gname(g), k);
                    exit(1);
                }
            }
            uint64_t with = time_lifted_runs(img, at, n_cases);
            uint64_t without = time_lifted_runs(img, at0, n_cases);
            uam_cpu_fp_fold(lcpu);
            print_row(gname(g), m, n_cases, with, without, (uint64_t)n_cases * T_PASSES * steps);
        }
    }
    free(img);
    free(at);
    free(at0);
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
        if (lifted < 0 || argc < 2 || !strcmp(argv[1], "--write"))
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
                " [INSN] | --write FILE | [--lifted interp|jit] --time [INSN]\n", argv[0]);
        return 2;
    }
    (void)xt_fpu_vecs;          /* the generated header's vectors are test_xtensa_fpu's */
    (void)xt_fpu_seqvecs;

    cpu.regfile = regs;
    cpu.regfile_size = sizeof regs;
    if (lifted >= 0) {
        lm = tm_new(&uam_isa_xtensa);
        if (!lm || uam_bus_map_ram(uam_machine_bus(lm), "ram", 0, L_RAM) != UAM_OK
            || (lifted == 1 && !uam_machine_set_jit(lm, true))) {
            fprintf(stderr, "machine init failed\n");
            return 1;
        }
        tm_seal_at(lm, L_CODE);
        lcpu = uam_machine_cpu(lm, 0);
        if (lcpu->regfile_size != sizeof regs) {
            fprintf(stderr, "the hart's register file is not the test's\n");
            return 1;
        }
        lp_init(&lp, lm, L_CODE, L_RAM - L_CODE, 0);
    }

    if (timing) {
        if (lifted >= 0)
            time_lifted(argc >= 3 ? argv[2] : NULL);
        else
            time_all(argc >= 3 ? argv[2] : NULL);
        free(cases);
        return 0;
    }
    run_all();
    free(cases);
    if (dump) {
        fclose(dump);
        return 0;
    }
    if (out)
        return write_golden(out);

    check_golden(golden);
    if (lifted >= 0) {
        CHECK(lp_backend_held(&lp, lifted), "the blocks did not run on the %s",
              lifted ? "JIT" : "interpreter");
        lp_fini(&lp);
        tm_free(lm);
    }
    printf("test_xtensa_fpu_pin%s%s: %u groups, %lu cases, %d checks, %d failed\n",
           lifted >= 0 ? " --lifted " : "", lifted == 0 ? "interp" : lifted == 1 ? "jit" : "",
           (unsigned)(N_GROUPS * 4), total_cases, n_checks, n_failed);
    return n_failed ? 1 : 0;
}
