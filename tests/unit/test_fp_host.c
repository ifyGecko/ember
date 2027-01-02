/*
 * test_fp_host.c - The x86-64 JIT's native F ops (REDESIGN 20.4, 20.8, 20.12) against the
 * software float core.
 *
 *   test_fp_host [--cases N] [--seed S]    the differential (default 2000000 cases)
 *   test_fp_host --time [ENV]              ns per F op through the JIT, by op, under ENV
 *                                          (default 0; run it again with UAM_JIT_FNATIVE=0
 *                                          for the reference path)
 *
 * Every op the native path may take (FADD, FSUB, FMUL, FDIV, FSQRT, FMA with each sign
 * variant, FCVT binary64 to binary32 plain and widened, FFROMI from each integer kind and
 * at several scales), at both widths, and a few ops it must leave on the reference path
 * (a reporting one, RF32, FFROMI from an unsigned 64-bit integer), each as a block of two
 * such ops: R1 = op(A, B, C), R2 = op(D, E, F), with env from the register file or an
 * immediate (0; round to nearest with every other field set and junk in its ignored bits;
 * each other rounding mode), and in some blocks a helper between
 * the two whose C computes in the host's floating point. Each case draws its operands
 * aimed at results whose exponent field is 0, 1, 2, 3, max-2, max-1, max or in between
 * (sums cancelling, products and quotients at each edge, fused sums cancelling, binary64
 * values at binary32's rounding edges, integers at each power of two), with zeros,
 * infinities, NaNs quiet and signalling, subnormals and the smallest normal among them;
 * env 0 (with junk in its ignored bits by turns) or any other environment (every rounding
 * mode, flush rule, denormals-are-zero and wrap setting); the hart's
 * accumulator holding INEXACT and ROUNDED_UP or not; one of the four rule sets the F ops
 * have (SSE, MIPS, PowerPC, Xtensa). Some cases also run as a block with immediate
 * operands. Each case runs on the JIT and on the interpreter, and both must give the core's
 * result bits and flag words (acc, last, res) as its entry points (uam/fp_call.h) give
 * them, called directly.
 *
 * The fallback: for every op the test also says whether the native path keeps it or
 * sends it to the core (the rules of jit_x86.c: env's rounding field nearest, toward zero,
 * up or down, a directed mode only for a form that has a routine; the accumulator holding
 * INEXACT, and ROUNDED_UP where the op raises it (in round to nearest, always); no
 * subnormal float operand nor the smallest normal of zero fraction; in round to nearest the
 * exponent field of the host's result, which is the core's under env 0, neither 0, 1 nor
 * all ones, in a directed mode that result's field from 3 (p + 3 where an error term
 * needs it) to max - 2, an FFROMI's own result not 0, 1, all ones nor overflowed), and the
 * JIT's count of
 * cold paths taken (uam_jit_fp_cold) must move by exactly the ops it says go cold: the
 * fallback fires where it must and nowhere else, and the ops counted as kept ran natively.
 * On a host without the native path (uam_jit_fnative 0: AArch64, UAM_JIT_FNATIVE=0) the
 * same comparisons run with every op on the reference path; without a JIT the test skips.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "uam/bus.h"
#include "uam/exec.h"
#include "uam/fp.h"
#include "uam/ir.h"
#include "uam/isa.h"

#include "../../src/exec/jit.h"
#include "../../src/include/uam/fp_call.h"

static unsigned long n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            if (n_failed <= 30) {                                          \
                fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);       \
                fprintf(stderr, __VA_ARGS__);                              \
                fputc('\n', stderr);                                       \
            }                                                              \
        }                                                                  \
    } while (0)

#define NONE UAM_REF_NONE

/* ---- the hart -------------------------------------------------------------------------- */

#define REGFILE 128u
#define OFF_OP(k) (8u * (k))   /* operands A, B, C (k 0..2) and D, E, F (3..5) */
#define OFF_ENV   48u
#define OFF_R1    56u
#define OFF_R2    64u
#define OFF_H     72u
#define OFF_X     80u   /* SHAPE_FIRST's other live values, combined */
#define PC0       0x1000u

/* The host thread's MXCSR. Native code never writes it, in a directed mode neither: C code
 * (a helper, a bridge, the code after the block) must always find the default control bits
 * (0x1F80; the flag bits are whatever host instructions raised). Other hosts have no MXCSR
 * and no native path: the check reads the default there. */
static uint32_t get_mxcsr(void)
{
#if defined(__x86_64__)
    uint32_t m;
    __asm__ volatile("stmxcsr %0" : "=m"(m));
    return m;
#else
    return 0x1F80u;
#endif
}
static void set_mxcsr(uint32_t m)
{
#if defined(__x86_64__)
    __asm__ volatile("ldmxcsr %0" : : "m"(m));
#else
    (void)m;
#endif
}
static unsigned long n_helper_calls, n_helper_bad;
static void helper_mxcsr(void)
{
    n_helper_calls++;
    n_helper_bad += (get_mxcsr() & ~0x3Fu) != 0x1F80u;
}

/* A helper whose C computes in the host's floating point (and leaves the host's flags as it
 * likes): the native ops must not depend on what C code does there. */
static uint64_t h_host_float(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)env; (void)c; (void)st;
    helper_mxcsr();
    volatile double x = (double)(int64_t)a * 1.1, y = (double)b / 3.0;
    volatile float z = (float)(x * y);
    const double sum = x + y;
    const float half = z;
    uint64_t r = 0;   /* their bits: most are beyond what an integer holds */
    memcpy(&r, &half, sizeof(half));
    uint64_t t;
    memcpy(&t, &sum, sizeof(t));
    return r ^ t;
}
/* A helper that faults: the block exits through it. */
static uint64_t h_fault(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)env; (void)a; (void)b; (void)c;
    helper_mxcsr();
    *st = UAM_ERR_FAULT;
    return 0;
}
static const uam_helper_desc helper_desc[] = {
    { "host_float", 2, { 64, 64, 0 }, 64, UAM_HELPER_PURE, h_host_float, 0 },
    { "fault", 2, { 64, 64, 0 }, 64, UAM_HELPER_MAY_FAULT, h_fault, 0 },
};

static const uam_isa f_isa = {
    .name = "fp_host", .addr_width = 64, .byte_order = UAM_ORDER_LITTLE,
    .regfile_size = REGFILE, .profiles = UAM_PROFILE_F, .fp_arch = &uam_fp_sse,
    .helpers = { helper_desc, 2 },
};

static uam_cpu  cpu;
static uint8_t  regfile[REGFILE];
static uint64_t temps[256];
static uam_exec ex;
static unsigned fnative;   /* uam_jit_fnative */

static void put_le(unsigned off, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++)
        regfile[off + i] = (uint8_t)(v >> (8 * i));
}
static uint64_t get_le(unsigned off)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; i++)
        v |= (uint64_t)regfile[off + i] << (8 * i);
    return v;
}

/* ---- random numbers (xorshift64*) --------------------------------------------------------- */

static uint64_t rs = 1;
static uint64_t rnd(void)
{
    rs ^= rs >> 12;
    rs ^= rs << 25;
    rs ^= rs >> 27;
    return rs * UINT64_C(0x2545F4914F6CDD1D);
}
static unsigned rn(unsigned n) { return (unsigned)(rnd() % n); }
static bool chance(unsigned pct) { return rn(100) < pct; }

/* ---- the variants ------------------------------------------------------------------------ */

typedef struct variant {
    uam_opcode op;
    unsigned   w;
    uint32_t   aux;
    bool       eligible;   /* the native path may take it (rules 1 and 3 of 20.4) */
} variant;

static variant vars[160];
static unsigned n_vars;

static void add_var(uam_opcode op, unsigned w, uint32_t aux, bool eligible)
{
    vars[n_vars++] = (variant){ op, w, aux, eligible };
}

static void make_variants(void)
{
    static const uam_opcode arith[] = { UAM_OP_FADD, UAM_OP_FSUB, UAM_OP_FMUL, UAM_OP_FDIV,
                                        UAM_OP_FSQRT };
    for (unsigned w = 32; w <= 64; w += 32) {
        for (unsigned k = 0; k < UAM_ARRAY_LEN(arith); k++)
            add_var(arith[k], w, 0, true);
        for (unsigned neg = 0; neg < 16; neg++)
            add_var(UAM_OP_FMA, w, UAM_F_FMA(neg), (fnative & UAM_JIT_FN_FMA) != 0);
        static const int scales[] = { 0, -1, -23, 7, -126, 100 };
        for (unsigned s = 0; s < UAM_ARRAY_LEN(scales); s++) {
            const uint32_t sc = UAM_F_SCALE(scales[s]);
            const bool ok = !(w == 32 && scales[s] < -126);
            add_var(UAM_OP_FFROMI, w, UAM_F_SIGNED | sc, ok);
            add_var(UAM_OP_FFROMI, w, sc, ok);
            add_var(UAM_OP_FFROMI, w, UAM_F_SIGNED | UAM_F_I64 | sc, ok);
        }
        add_var(UAM_OP_FFROMI, w, UAM_F_I64, false);   /* unsigned 64-bit: no SSE2 form */
        add_var(UAM_OP_FADD, w, UAM_F_REPORT, false);   /* reports */
        add_var(UAM_OP_FMUL, w, UAM_F_REPORT_OR, false);
        add_var(UAM_OP_FDIV, w, UAM_F_RCLASS, false);
    }
    add_var(UAM_OP_FCVT, 64, 0, true);
    add_var(UAM_OP_FCVT, 64, UAM_F_WIDEN, true);
    add_var(UAM_OP_FCVT, 64, UAM_F_REPORT, false);
    add_var(UAM_OP_FADD, 64, UAM_F_RF32, false);
    add_var(UAM_OP_FMA, 64, UAM_F_RF32 | UAM_F_RCLASS | UAM_F_WIDEN, false);
    add_var(UAM_OP_FCVT, 32, 0, false);   /* widening: not one of rule 1's */
    for (unsigned v = 0; v < n_vars; v++)
        vars[v].eligible &= (fnative & UAM_JIT_FN_ON) != 0;
}

/* A directed mode has a native form (jit_x86.c, fn_dir_ok): FMA at binary32 only, the
 * binary64 multiply, divide and square root with a host fused multiply-add. */
static bool dir_form(const variant *v)
{
    if (v->op == UAM_OP_FMA)
        return v->w == 32;
    if (v->w == 64 && (v->op == UAM_OP_FMUL || v->op == UAM_OP_FDIV || v->op == UAM_OP_FSQRT))
        return (fnative & UAM_JIT_FN_FMA) != 0;
    return true;
}

static bool floats_in(const variant *v)   /* rule 4 looks at its operands */
{
    return v->op != UAM_OP_FFROMI && v->op != UAM_OP_FCVT;
}
static unsigned n_operands(const variant *v)
{
    return v->op == UAM_OP_FMA ? 3 : v->op == UAM_OP_FSQRT || v->op == UAM_OP_FCVT
                                     || v->op == UAM_OP_FFROMI ? 1 : 2;
}
static unsigned a_width(const variant *v)
{
    return v->op == UAM_OP_FFROMI ? ((v->aux & UAM_F_I64) ? 64 : 32) : v->w;
}

/* ---- the blocks ---------------------------------------------------------------------------- */

/* env from the register file (ENV_REG) or one of these immediates: 0; round to nearest with
 * flush 3, daz, both wraps and junk in the ignored bits; each other rounding mode with junk */
enum { ENV_REG, N_ENVFORMS = 7 };
static const uint32_t env_imm[N_ENVFORMS] = {
    0, 0, 0x5A5A12F8u, 0x5A5A1201u, 0x5A5A12CAu, 0x5A5A1213u, 0x5A5A1224u,
};

/* R1 = op(A, B, C), [helper], R2 = op(D, E, F); operands from the register file or (imm)
 * the immediates ops[6]. Shape 0: each op's operands read just before it; 1: a helper call
 * between the ops; 2: all six read first and six other values live across both ops, more
 * than the register pool holds: some operands are in slots, and the pool's registers must
 * survive every path an op takes (OFF_X). */
enum { SHAPE_PLAIN, SHAPE_BRIDGE, SHAPE_FIRST, N_SHAPES };
static uam_block *make_block(uam_builder *b, const variant *v, unsigned envform, unsigned shape,
                             const uint64_t *imm)
{
    const unsigned n = n_operands(v), aw = a_width(v);
    const bool bridge = shape == SHAPE_BRIDGE;
    uam_builder_begin(b, PC0);
    uam_imark(b, PC0, 4);
    uam_ref env = envform == ENV_REG ? uam_get(b, 32, OFF_ENV)
                : uam_imm(b, env_imm[envform]);
    uam_ref first[6] = { NONE, NONE, NONE, NONE, NONE, NONE }, other[6];
    if (shape == SHAPE_FIRST && !imm) {
        for (unsigned k = 0; k < 6; k++)
            other[k] = uam_get(b, 32, OFF_OP(k) + 4);
        for (unsigned k = 0; k < 6; k++)
            if (k % 3 < n)
                first[k] = uam_get(b, k % 3 == 0 ? aw : v->w, OFF_OP(k));
    }
    for (unsigned half = 0; half < 2; half++) {
        uam_ref o[3] = { NONE, NONE, NONE };
        for (unsigned k = 0; k < n; k++) {
            const unsigned w = k == 0 ? aw : v->w;
            o[k] = imm ? uam_imm(b, imm[3 * half + k] & uam_mask(w))
                 : shape == SHAPE_FIRST ? first[3 * half + k]
                 : uam_get(b, w, OFF_OP(3 * half + k));
        }
        uam_ref r = v->op == UAM_OP_FMA ? uam_fma(b, v->w, v->aux, o[0], o[1], o[2], env)
                                        : uam_fop(b, v->op, v->w, v->aux, o[0], o[1], env);
        uam_put(b, uam_fop_dst_width(v->op, v->w, v->aux), half ? OFF_R2 : OFF_R1, r, NONE);
        if (bridge && !half) {
            uam_ref h = uam_helper(b, &f_isa.helpers, 0, uam_get(b, 64, OFF_OP(0)),
                                   uam_get(b, 64, OFF_OP(1)), NONE, NONE);
            uam_put(b, 64, OFF_H, h, NONE);
        }
    }
    if (shape == SHAPE_FIRST && !imm) {   /* live across both ops */
        uam_ref x = other[0];
        for (unsigned k = 1; k < 6; k++)
            x = uam_binop(b, UAM_OP_XOR, 32, x, other[k]);
        uam_put(b, 32, OFF_X, x, NONE);
    }
    uam_exit(b, NONE, uam_imm(b, PC0 + 4), UAM_EXIT_JUMP);
    uam_block *blk = uam_builder_finish(b);
    char err[256];
    uam_verify_ctx vc = { .regfile_size = REGFILE, .helpers = &f_isa.helpers,
                          .profiles = UAM_PROFILE_F };
    if (!blk || !uam_verify(blk, &vc, err, sizeof(err))) {
        fprintf(stderr, "test_fp_host: a block does not verify: %s\n", blk ? err : "no memory");
        if (blk)
            uam_print_block(stderr, blk, NULL);
        exit(1);
    }
    uam_jit_compile(ex.jit, blk);
    if (blk->backend == UAM_JIT_INTERP) {
        fprintf(stderr, "test_fp_host: the JIT declined a block\n");
        exit(1);
    }
    return blk;
}

/* ---- the operands ------------------------------------------------------------------------- */

typedef struct fmt { unsigned fb, emax, bias; uint64_t fmask; } fmt;
static fmt fmt_of(unsigned w)
{
    return w == 64 ? (fmt){ 52, 0x7FF, 1023, (UINT64_C(1) << 52) - 1 }
                   : (fmt){ 23, 0xFF, 127, (UINT64_C(1) << 23) - 1 };
}
static uint64_t mk(unsigned w, unsigned s, int e, uint64_t f)
{
    const fmt F = fmt_of(w);
    if (e < 0)
        e = 0;
    if (e > (int)F.emax)
        e = (int)F.emax;
    return (uint64_t)s << (w - 1) | (uint64_t)e << F.fb | (f & F.fmask);
}
static unsigned efield(unsigned w, uint64_t v)
{
    const fmt F = fmt_of(w);
    return (unsigned)(v >> F.fb) & F.emax;
}

/* A fraction: zero, one, all ones, the top bit, random, random with its low half zero (a
 * short significand, for exact results), or a rounding edge's pattern. */
static uint64_t frac(unsigned w)
{
    const fmt F = fmt_of(w);
    switch (rn(9)) {
    case 0:  return 0;
    case 1:  return 1;
    case 2:  return F.fmask;
    case 3:  return UINT64_C(1) << (F.fb - 1);
    case 4:  return (rnd() & F.fmask) & ~((UINT64_C(1) << (F.fb / 2)) - 1);
    case 5:  return (rnd() & F.fmask) & ~((UINT64_C(1) << (F.fb - 3)) - 1);
    default: return rnd() & F.fmask;
    }
}

/* A special value: zeros, infinities, NaNs (quiet, signalling, payloads), subnormals, the
 * smallest normal and one above it, the exponent field 1 with any fraction, the largest
 * finite, one. */
static uint64_t special(unsigned w)
{
    const fmt F = fmt_of(w);
    const unsigned s = rn(2);
    switch (rn(12)) {
    case 0:  return mk(w, s, 0, 0);
    case 1:  return mk(w, s, (int)F.emax, 0);
    case 2:  return mk(w, s, (int)F.emax, UINT64_C(1) << (F.fb - 1));
    case 3:  return mk(w, s, (int)F.emax, 1 + (rnd() & (F.fmask >> 1)));
    case 4:  return mk(w, s, (int)F.emax, (rnd() & F.fmask) | 1);
    case 5:  return mk(w, s, 0, 1);
    case 6:  return mk(w, s, 0, F.fmask);
    case 7:  return mk(w, s, 0, rnd() | 1);
    case 8:  return mk(w, s, 1, rn(2));
    case 9:  return mk(w, s, 1, rnd());
    case 10: return mk(w, s, (int)F.emax - 1, F.fmask);
    default: return mk(w, s, (int)F.bias, 0);
    }
}

/* The exponent field a result is aimed at: an edge, mostly. */
static int target(unsigned w)
{
    const int emax = (int)fmt_of(w).emax;
    static const int lo[] = { 0, 1, 2, 3 };
    switch (rn(10)) {
    case 0: case 1: case 2: return lo[rn(4)];
    case 3: case 4: case 5: {   /* max-3 .. max */
        const int below = (int)rn(3), up = rn(4) == 0;
        return emax - 1 - below + up;
    }
    case 6:                 return -(int)rn(30);   /* below the subnormals */
    default:                return 1 + (int)rn((unsigned)emax - 1);
    }
}

static uint64_t normal_at(unsigned w, int e)
{
    const uint64_t f = frac(w);
    return mk(w, rn(2), e, f);
}

/* The core's product of a and b (env 0), for aiming a fused sum. */
static uint64_t core_mul(unsigned w, uint64_t a, uint64_t b)
{
    uam_cpu_fp h = { &uam_fp_sse, 0, 0, 0 };
    return uam_fpj_entry(UAM_OP_FMUL, w, 0)(&h, 0, a, b, 0, 0);
}

/* An integer for FFROMI: zero, one, minus one, the extremes, a power of two and its
 * neighbours (at binary32's and binary64's precision too), random. */
static uint64_t integer(unsigned bits)
{
    const uint64_t m = bits == 64 ? ~UINT64_C(0) : 0xFFFFFFFFu;
    switch (rn(8)) {
    case 0: return (uint64_t)rn(3) - 1;
    case 1: {
        const uint64_t edge = rn(2) ? UINT64_C(1) << (bits - 1) : (UINT64_C(1) << (bits - 1)) - 1;
        return edge - rn(3);
    }
    case 2: case 3: case 4: {
        const unsigned k = rn(bits);
        const uint64_t p = (UINT64_C(1) << k) + (uint64_t)((int)rn(5) - 2);
        return rn(2) ? p : 0 - p;
    }
    case 5: {   /* a short significand at a random place */
        const unsigned k = rn(bits - 8);
        return (rnd() & 0xFFFFFF) << k;
    }
    default: return rnd() & m;
    }
}

static void operands(const variant *v, uint64_t *o)
{
    const unsigned w = v->w;
    const fmt F = fmt_of(w);
    const int P = (int)F.fb + 1;
    for (unsigned k = 0; k < 3; k++)
        o[k] = rnd();
    if (v->op == UAM_OP_FFROMI) {
        o[0] = integer((v->aux & UAM_F_I64) ? 64 : 32);
        return;
    }
    if (v->op == UAM_OP_FCVT) {   /* binary64 at binary32's edges */
        const int t = target(32);
        const int e = t + 1023 - 127 + (int)rn(3) - 1;
        static const uint64_t low[] = { 0, UINT64_C(1) << 28, (UINT64_C(1) << 28) + 1,
                                        (UINT64_C(1) << 28) - 1, (UINT64_C(1) << 29) - 1 };
        uint64_t f = (rn(3) ? rnd() : rn(2) ? 0 : ~UINT64_C(0)) & ~((UINT64_C(1) << 29) - 1);
        f |= rn(2) ? low[rn(5)] : rnd() & ((UINT64_C(1) << 29) - 1);
        if (chance(10)) {
            o[0] = special(64);
        } else {
            const int ef = e < 0 ? (int)rn(2) : e;
            o[0] = mk(64, rn(2), ef, f);
        }
        return;
    }
    const int t = target(w);
    const int bias = (int)F.bias, emax = (int)F.emax;
    switch (v->op) {
    case UAM_OP_FADD: case UAM_OP_FSUB:
        switch (rn(3)) {
        case 0:   /* near t, the other operand smaller */
            o[0] = normal_at(w, t + (int)rn(3) - 1);
            o[1] = normal_at(w, (int)efield(w, o[0]) - (int)rn((unsigned)P + 4));
            if (rn(2)) { uint64_t x = o[0]; o[0] = o[1]; o[1] = x; }
            break;
        case 1: {   /* cancelling, the difference near t */
            const int e = t + (int)rn((unsigned)P + 2);
            o[0] = normal_at(w, e);
            uint64_t y = o[0] + (uint64_t)((int)rn(9) - 4);
            if (rn(4) == 0) {
                const uint64_t f = frac(w);
                y = mk(w, 0, e + (int)rn(3) - 1, f) | (o[0] & (UINT64_C(1) << (w - 1)));
            }
            const uint64_t sign = UINT64_C(1) << (w - 1);
            o[1] = v->op == UAM_OP_FADD ? y ^ sign : y;   /* a + (-a') or a - a' */
            break;
        }
        default:
            o[0] = normal_at(w, (int)rn((unsigned)emax + 1));
            o[1] = normal_at(w, (int)rn((unsigned)emax + 1));
            break;
        }
        break;
    case UAM_OP_FMUL: case UAM_OP_FDIV: case UAM_OP_FMA: {
        const int ea = 1 + (int)rn((unsigned)emax - 1);
        const int d = (int)rn(3) - 1;
        const int eb = v->op == UAM_OP_FDIV ? ea - t + bias + d : t + bias - ea + d;
        o[0] = normal_at(w, ea);
        if (eb < 1 && rn(2)) {
            const uint64_t f = rnd();
            o[1] = mk(w, rn(2), 0, f);
        } else {
            o[1] = normal_at(w, eb);
        }
        if (v->op == UAM_OP_FMA) {
            const uint64_t p = core_mul(w, o[0], o[1]);
            switch (rn(4)) {
            case 0:   /* the product cancelled: -p, perturbed */
                o[2] = (p ^ (UINT64_C(1) << (w - 1))) + (uint64_t)((int)rn(5) - 2);
                break;
            case 1:   /* zero, or exact addition */
                o[2] = rn(2) ? mk(w, rn(2), 0, 0) : normal_at(w, (int)efield(w, p) - P - 3 - (int)rn(10));
                break;
            case 2:
                o[2] = normal_at(w, (int)efield(w, p) + (int)rn(7) - 3);
                break;
            default:
                o[2] = normal_at(w, t + (int)rn(3) - 1);
                break;
            }
            if (rn(16) == 0) {   /* a zero factor: the result is exactly c */
                const uint64_t sign = rn(2);
                o[rn(2)] = mk(w, sign, 0, 0);
            }
        }
        if (rn(2)) { uint64_t x = o[0]; o[0] = o[1]; o[1] = x; }
        break;
    }
    case UAM_OP_FSQRT: {
        const int e = 2 * (t - bias) + bias + (int)rn(3) - 1;
        const uint64_t f = frac(w);
        o[0] = mk(w, rn(8) == 0, e < 0 ? 0 : e, f);
        if (e < 0) {
            const uint64_t g = rnd();
            o[0] = mk(w, rn(8) == 0, 0, g);
        }
        break;
    }
    default:
        break;
    }
    for (unsigned k = 0; k < 3; k++)
        if (chance(7))
            o[k] = special(w);
    for (unsigned k = 0; k < 3; k++)
        o[k] &= uam_mask(w);
}

/* ---- the reference and the prediction ------------------------------------------------------- */

/* Rule 4's test (jit_x86.c, fn_low): subnormal, or the smallest normal of zero fraction. */
static bool low(unsigned w, uint64_t v)
{
    return w == 64 ? ((v << 1) - 1) >> 53 == 0 : ((uint32_t)(v << 1) - 1u) >> 24 == 0;
}

/* The exponent field of an op's result in the format it is rounded to (a widened FCVT's
 * binary32 value read back from its binary64). */
static unsigned result_field(const variant *v, uint64_t r)
{
    if (v->op == UAM_OP_FCVT && (v->aux & UAM_F_WIDEN)) {
        const unsigned e = efield(64, r);
        if (e == 0x7FF)
            return 0xFF;
        return e <= 896 ? 0 : e - 896;
    }
    const unsigned rw = v->op == UAM_OP_FCVT ? 32 : v->w;
    return efield(rw, r);
}

/* x: OFF_X, the values SHAPE_FIRST keeps live across the ops (run's alone: the interpreter's
 * and the JIT's must agree, so native code kept them whatever path an op took) */
typedef struct outcome { uint64_t r1, r2; uint32_t acc, last, res; uint64_t x; } outcome;
static bool same(const outcome *x, const outcome *y)
{
    return x->r1 == y->r1 && x->r2 == y->r2 && x->acc == y->acc && x->last == y->last
        && x->res == y->res;
}

/* The core's outcome, op by op, from the hart's words h; *cold: the ops the native path
 * sends to the core (each through the cold path, counted). */
static outcome reference(const variant *v, const uint64_t *o, uint32_t env, uam_cpu_fp h,
                         const bool *static_ok, unsigned *cold, unsigned *kept)
{
    const uam_fpj_fn fn = uam_fpj_entry(v->op, v->w, v->aux);
    const unsigned dw = uam_fop_dst_width(v->op, v->w, v->aux), aw = a_width(v);
    outcome out;
    *cold = *kept = 0;
    for (unsigned half = 0; half < 2; half++) {
        const uint64_t *x = o + 3 * half;
        const uint32_t acc0 = h.acc;
        const uint64_t a = x[0] & uam_mask(aw), b = x[1] & uam_mask(v->w), c = x[2] & uam_mask(v->w);
        const uint64_t r = fn(&h, env, a, b, c, v->aux) & uam_mask(dw);
        if (half)
            out.r2 = r;
        else
            out.r1 = r;
        if (!static_ok[half])
            continue;
        const unsigned rm = env & 7;
        bool go_cold = rm > UAM_FP_RDN || !(acc0 & UAM_FP_INEXACT);
        if (floats_in(v))
            for (unsigned k = 0; k < n_operands(v); k++)
                go_cold |= low(v->w, x[k] & uam_mask(v->w));
        /* rules 4 and 5 look at the host's result in round to nearest (no flush, wrap or
         * denormals-are-zero: the core's under env 0), s, and in a directed mode at the
         * core's result and flags under env's rounding field alone */
        uam_cpu_fp h0 = h, hh = h;
        h0.acc = hh.acc = 0;
        const uint64_t s0 = fn(&h0, 0, a, b, c, v->aux) & uam_mask(dw);
        const uint64_t rd = fn(&hh, rm, a, b, c, v->aux) & uam_mask(dw);
        const unsigned rmax = v->op == UAM_OP_FCVT || v->w == 32 ? 0xFF : 0x7FF;
        if (rm == UAM_FP_RNE) {
            const unsigned f = result_field(v, s0);
            go_cold |= f < 2 || f == rmax || !(acc0 & UAM_FP_ROUNDED_UP);
        } else if (rm <= UAM_FP_RDN && !dir_form(v)) {
            go_cold = true;
        } else if (rm <= UAM_FP_RDN) {
            if (v->op == UAM_OP_FFROMI) {   /* the result, scaled: an overflow is infinite */
                const unsigned f = result_field(v, rd);
                go_cold |= f < 2 || f == rmax || (hh.acc & UAM_FP_OVERFLOW);
            } else {   /* s: [lo, max - 2] */
                /* the error terms of a fused multiply-add: lo p + 3 for FMUL (64), a's field
                 * at least p + 3 for FDIV and FSQRT */
                const unsigned f = result_field(v, s0), p3 = v->w == 64 ? 56 : 27;
                const bool residual = (v->op == UAM_OP_FDIV || v->op == UAM_OP_FSQRT)
                                      && (v->w == 64 || (fnative & UAM_JIT_FN_FMA));
                const bool fma_mul = v->op == UAM_OP_FMUL && v->w == 64;
                go_cold |= f < (fma_mul ? p3 : 3u) || f > rmax - 2;
                if (residual)
                    go_cold |= efield(v->w, a) < p3;
            }
            go_cold |= (hh.acc & UAM_FP_ROUNDED_UP) && !(acc0 & UAM_FP_ROUNDED_UP);
        }
        *cold += go_cold;
        *kept += !go_cold;
    }
    out.acc = h.acc;
    out.last = h.last;
    out.res = h.res;
    out.x = 0;
    return out;
}

static outcome run(const uam_block *blk, const uint64_t *o, uint32_t env, uam_cpu_fp h, bool jit)
{
    memset(regfile, 0xA5, sizeof(regfile));
    for (unsigned k = 0; k < 6; k++)
        put_le(OFF_OP(k), o[k]);
    put_le(OFF_ENV, env);
    put_le(OFF_R1, 0);
    put_le(OFF_R2, 0);
    cpu.fp = h;
    uam_block_result r;
    if (jit) {
        uam_jit_chain ch = { .budget = 0, .link = false };
        set_mxcsr(0x1F80u);
        uam_jit_run(ex.jit, blk, temps, &ch, &r);
        const uint32_t m = get_mxcsr();
        CHECK((m & ~0x3Fu) == 0x1F80u, "MXCSR 0x%x after the block", m);
    } else {
        r = uam_interp_block(&cpu, blk, &f_isa.helpers, temps);
    }
    CHECK(r.kind == UAM_BR_NEXT && r.pc == PC0 + 4, "the block ended with kind %d", (int)r.kind);
    return (outcome){ get_le(OFF_R1), get_le(OFF_R2), cpu.fp.acc, cpu.fp.last, cpu.fp.res,
                      get_le(OFF_X) };
}

/* ---- the differential ------------------------------------------------------------------------ */

static const uam_fp_arch *const archs[4] = { &uam_fp_sse, &uam_fp_mips, &uam_fp_ppc, &uam_fp_xtensa };

static unsigned long n_cases, n_ops, n_cold, n_kept, n_mismatch;
static unsigned long per_var_kept[160], per_var_cold[160];
/* by env's rounding field: nearest, toward zero, up, down, the others */
static unsigned long n_kept_rm[5], n_cold_rm[5], per_var_kept_rm[160][4];

static uint32_t draw_env(void)
{
    if (rn(10) < 7)
        return rn(3) ? 0 : (uint32_t)rnd() & 0xFFFFFF00u;
    const unsigned rm = chance(5) ? rn(8) : rn(5), ftz = rn(4), daz = rn(2), wrap = rn(4);
    const uint32_t junk = chance(30) ? (uint32_t)rnd() & 0xFFFFFF00u : 0;
    return UAM_F_ENV(rm, ftz, daz, wrap) | junk;
}
static uint32_t draw_acc(void)
{
    static const uint32_t base[] = { 0, UAM_FP_INEXACT, UAM_FP_ROUNDED_UP,
                                     UAM_FP_INEXACT | UAM_FP_ROUNDED_UP };
    uint32_t a = rn(10) < 6 ? UAM_FP_INEXACT | UAM_FP_ROUNDED_UP : base[rn(4)];
    if (chance(30))
        a |= (uint32_t)rnd() & 0x3FFFFu;
    return a;
}

static void one_case(const variant *v, unsigned vi, const uam_block *blk, unsigned envform,
                     const uint64_t *o, bool imm)
{
    uint32_t env = envform == ENV_REG ? draw_env() : env_imm[envform];
    const unsigned ai = rn(4);
    const uint32_t acc = draw_acc();
    const uint32_t last = chance(50) ? UAM_FP_LAST_SET | UAM_FP_INV_REM : 0;
    const uam_cpu_fp h = { archs[ai], acc, last, chance(50) ? UAM_FP_RES_CLASS_SET | UAM_FP_C_INF : 0 };
    /* an immediate env rule 2 sends cold: the call, compiled so */
    const bool env_ok = envform == ENV_REG || (env & 7) == UAM_FP_RNE
                        || ((env & 7) <= UAM_FP_RDN && dir_form(v));
    bool static_ok[2] = { v->eligible && env_ok, v->eligible && env_ok };
    if (imm && floats_in(v))   /* an immediate rule 4 sends cold: the call, compiled so */
        for (unsigned k = 0; k < 6; k++)
            if (k % 3 < n_operands(v))
                static_ok[k / 3] &= !low(v->w, o[k] & uam_mask(v->w));
    unsigned cold, kept;
    const outcome want = reference(v, o, env, h, static_ok, &cold, &kept);
    const outcome in = run(blk, o, env, h, false);
    const uint64_t c0 = uam_jit_fp_cold(ex.jit);
    const outcome jt = run(blk, o, env, h, true);
    const uint64_t dc = uam_jit_fp_cold(ex.jit) - c0;
    n_cases++;
    n_ops += 2;
    n_cold += cold;
    n_kept += kept;
    per_var_cold[vi] += cold;
    per_var_kept[vi] += kept;
    const unsigned rmi = (env & 7) > UAM_FP_RDN ? 4 : env & 7;
    n_kept_rm[rmi] += kept;
    n_cold_rm[rmi] += cold;
    if (rmi < 4)
        per_var_kept_rm[vi][rmi] += kept;
    const bool ok_i = same(&in, &want), ok_j = same(&jt, &want) && jt.x == in.x;
    n_checks += 3;
    if (!ok_i || !ok_j || dc != cold) {
        n_failed++;
        if (++n_mismatch <= 20) {
            fprintf(stderr, "MISMATCH %s.%u aux 0x%x arch %s env 0x%x%s%s acc 0x%x: a %" PRIx64
                    " b %" PRIx64 " c %" PRIx64 " | d %" PRIx64 " e %" PRIx64 " f %" PRIx64 "\n"
                    "  core   r1 %" PRIx64 " r2 %" PRIx64 " acc %08x last %08x res %08x, cold %u\n"
                    "  interp r1 %" PRIx64 " r2 %" PRIx64 " acc %08x last %08x res %08x\n"
                    "  jit    r1 %" PRIx64 " r2 %" PRIx64 " acc %08x last %08x res %08x, cold %"
                    PRIu64 "\n",
                    uam_opinfo_table[v->op].mnemonic, v->w, v->aux, h.arch->name, env,
                    envform == ENV_REG ? "" : " (imm)", imm ? " operands imm" : "", h.acc,
                    o[0], o[1], o[2], o[3], o[4], o[5], want.r1, want.r2, want.acc, want.last,
                    want.res, cold, in.r1, in.r2, in.acc, in.last, in.res, jt.r1, jt.r2, jt.acc,
                    jt.last, jt.res, dc);
        }
    }
}

static void differential(unsigned long cases)
{
    uam_builder b;
    uam_builder_init(&b, 64);
    uam_block *blk[160][N_ENVFORMS][N_SHAPES];
    const uint64_t flushes = ex.stats.jit_arena_flushes;
    for (unsigned v = 0; v < n_vars; v++)
        for (unsigned e = 0; e < N_ENVFORMS; e++)
            for (unsigned sh = 0; sh < N_SHAPES; sh++)
                blk[v][e][sh] = make_block(&b, &vars[v], e, sh, NULL);
    for (unsigned long n = 0; n < cases; n++) {
        const unsigned vi = rn(n_vars);
        const variant *v = &vars[vi];
        uint64_t o[6];
        operands(v, o);
        if (rn(4) == 0)   /* the second op on the first's operands, or on its result */
            memcpy(o + 3, o, 3 * sizeof *o);
        else
            operands(v, o + 3);
        const unsigned envform = rn(4) == 0 ? 1 + rn(N_ENVFORMS - 1) : ENV_REG;
        /* the operands as immediates, a block compiled per case: at most 8000 of them, so
         * that the code arena never fills (its recycling would free the blocks above) */
        if (n % 64 == 0 && n / 64 < 8000) {
            uam_block *ib = make_block(&b, v, envform, SHAPE_PLAIN, o);
            if (ex.stats.jit_arena_flushes != flushes) {
                fprintf(stderr, "test_fp_host: the code arena filled: it must hold every block "
                        "(UAM_JIT_ARENA)\n");
                exit(1);
            }
            one_case(v, vi, ib, envform, o, true);
            uam_block_free(ib);
        } else {
            const unsigned sh = rn(8);
            one_case(v, vi, blk[vi][envform][sh == 0 ? SHAPE_BRIDGE : sh == 1 ? SHAPE_FIRST
                                                                       : SHAPE_PLAIN],
                     envform, o, false);
        }
    }
    for (unsigned v = 0; v < n_vars; v++)
        for (unsigned e = 0; e < N_ENVFORMS; e++)
            for (unsigned sh = 0; sh < N_SHAPES; sh++)
                uam_block_free(blk[v][e][sh]);
    uam_builder_free(&b);
}

/* ---- MXCSR at the ways out ----------------------------------------------------------------- */

/* Blocks whose native ops run in a directed mode (env from the register file or an
 * immediate), ending at their EXIT, through a helper that faults right after one, or at a
 * load from an unmapped address that faults after two: after each the host's MXCSR holds
 * its default control, 0x1F80 (the native path never writes MXCSR: a directed mode is
 * computed in round to nearest; the flag bits are what host instructions raise), the
 * helper found it so, and the native path kept every op (the count of cold paths does not
 * move), with the interpreter's results. */
static void mxcsr_exits(void)
{
    if (!(fnative & UAM_JIT_FN_ON))
        return;
    static const struct { uam_opcode op; unsigned w; uint32_t aux; } t[] = {
        { UAM_OP_FADD, 64, 0 }, { UAM_OP_FDIV, 32, 0 }, { UAM_OP_FSQRT, 64, 0 },
        { UAM_OP_FMA, 32, UAM_F_FMA(UAM_FP_NEG_RESULT | UAM_FP_NEG_PRODUCT) },
        { UAM_OP_FMUL, 64, 0 }, { UAM_OP_FSUB, 32, 0 }, { UAM_OP_FCVT, 64, UAM_F_WIDEN },
        { UAM_OP_FFROMI, 32, UAM_F_SIGNED | UAM_F_SCALE(-3) },
    };
    static const uint64_t ops64[6] = { 0x3FF3C0CA428C59FBu, 0x4009E3779B97F4A8u,
                                       0x3FE5555555555555u, 0x3FF6A09E667F3BCDu,
                                       0xBFD3333333333333u, 0x3FC999999999999Au };
    static const uint64_t ops32[6] = { 0x3F9E0652u, 0x404F1BBDu, 0x3F2AAAABu, 0x3FB504F3u,
                                       0xBE99999Au, 0x3E4CCCCDu };
    uam_builder b;
    uam_builder_init(&b, 64);
    unsigned blocks = 0;
    cpu.icount_deadline = UINT64_MAX;   /* the second IMARK does not stop the block */
    for (unsigned k = 0; k < UAM_ARRAY_LEN(t); k++) {
        const variant v = { t[k].op, t[k].w, t[k].aux, true };
        if ((t[k].op == UAM_OP_FMA && !(fnative & UAM_JIT_FN_FMA)) || !dir_form(&v))
            continue;
        const unsigned n = n_operands(&v), aw = a_width(&v);
        for (unsigned rm = UAM_FP_RTZ; rm <= UAM_FP_RDN; rm++)
            for (unsigned immenv = 0; immenv < 2; immenv++)
                for (unsigned way = 0; way < 3; way++) {
                    uam_builder_begin(&b, PC0);
                    uam_imark(&b, PC0, 4);
                    uam_ref env = immenv ? uam_imm(&b, 0x5A5A12F8u | rm) : uam_get(&b, 32, OFF_ENV);
                    for (unsigned half = 0; half < 2; half++) {
                        uam_ref o[3] = { NONE, NONE, NONE };
                        for (unsigned q = 0; q < n; q++)
                            o[q] = uam_get(&b, q ? v.w : aw, OFF_OP(3 * half + q));
                        uam_ref r = v.op == UAM_OP_FMA ? uam_fma(&b, v.w, v.aux, o[0], o[1], o[2], env)
                                                       : uam_fop(&b, v.op, v.w, v.aux, o[0], o[1], env);
                        uam_put(&b, uam_fop_dst_width(v.op, v.w, v.aux), half ? OFF_R2 : OFF_R1, r,
                                NONE);
                        if (way == 1) {   /* a helper that faults, right after the first op */
                            uam_imark(&b, PC0 + 4, 4);
                            uam_ref h = uam_helper(&b, &f_isa.helpers, 1, uam_get(&b, 64, OFF_OP(0)),
                                                   uam_get(&b, 64, OFF_OP(1)), NONE, NONE);
                            uam_put(&b, 64, OFF_H, h, NONE);
                            break;
                        }
                    }
                    if (way == 2) {   /* a load that faults, after both */
                        uam_imark(&b, PC0 + 4, 4);
                        uam_put(&b, 64, OFF_H, uam_ld(&b, 64, UAM_ACC_LE, uam_imm(&b, 0x40000000u), NONE), NONE);
                    }
                    uam_exit(&b, NONE, uam_imm(&b, PC0 + 8), UAM_EXIT_JUMP);
                    uam_block *blk = uam_builder_finish(&b);
                    char err[256];
                    uam_verify_ctx vc = { .regfile_size = REGFILE, .helpers = &f_isa.helpers,
                                          .profiles = UAM_PROFILE_F };
                    if (!blk || !uam_verify(blk, &vc, err, sizeof(err))) {
                        fprintf(stderr, "test_fp_host: a block does not verify: %s\n",
                                blk ? err : "no memory");
                        exit(1);
                    }
                    uam_jit_compile(ex.jit, blk);
                    CHECK(blk->backend != UAM_JIT_INTERP, "the JIT declined a block");
                    uam_block_result res[2];
                    uint64_t r1[2], r2[2];
                    for (unsigned jit = 0; jit < 2; jit++) {
                        memset(regfile, 0, sizeof(regfile));
                        for (unsigned q = 0; q < 6; q++)
                            put_le(OFF_OP(q), v.op == UAM_OP_FFROMI ? 1234567891u + 77 * q
                                              : v.w == 64 ? ops64[q] : ops32[q]);
                        put_le(OFF_ENV, rm);
                        cpu.fp = (uam_cpu_fp){ &uam_fp_sse, UAM_FP_INEXACT | UAM_FP_ROUNDED_UP, 0, 0 };
                        const unsigned long hc = n_helper_calls, hb = n_helper_bad;
                        if (jit) {
                            const uint64_t c0 = uam_jit_fp_cold(ex.jit);
                            uam_jit_chain ch = { .budget = 0, .link = false };
                            set_mxcsr(0x1F80u);
                            uam_jit_run(ex.jit, blk, temps, &ch, &res[1]);
                            const uint32_t m = get_mxcsr();
                            CHECK((m & ~0x3Fu) == 0x1F80u, "%s.%u mode %u%s, way %u: MXCSR 0x%x after the block",
                                  uam_opinfo_table[v.op].mnemonic, v.w, rm, immenv ? " (imm)" : "",
                                  way, m);
                            CHECK(uam_jit_fp_cold(ex.jit) == c0, "%s.%u mode %u, way %u: %" PRIu64
                                  " ops went cold", uam_opinfo_table[v.op].mnemonic, v.w, rm, way,
                                  uam_jit_fp_cold(ex.jit) - c0);
                        } else {
                            res[0] = uam_interp_block(&cpu, blk, &f_isa.helpers, temps);
                        }
                        CHECK(n_helper_calls - hc == (way == 1) && n_helper_bad == hb,
                              "way %u: the helper ran %lu times, saw MXCSR changed %lu times", way,
                              n_helper_calls - hc, n_helper_bad - hb);
                        r1[jit] = get_le(OFF_R1);
                        r2[jit] = get_le(OFF_R2);
                    }
                    CHECK(res[1].kind == (way ? UAM_BR_FAULT : UAM_BR_NEXT) && res[0].kind == res[1].kind
                          && r1[0] == r1[1] && r2[0] == r2[1],
                          "%s.%u mode %u way %u: kind %d (interp %d), r1 %" PRIx64 " (%" PRIx64
                          "), r2 %" PRIx64 " (%" PRIx64 ")", uam_opinfo_table[v.op].mnemonic, v.w,
                          rm, way, (int)res[1].kind, (int)res[0].kind, r1[1], r1[0], r2[1], r2[0]);
                    uam_block_free(blk);
                    blocks++;
                }
    }
    uam_builder_free(&b);
    printf("test_fp_host: MXCSR control 0x1F80 after %u blocks in directed modes (exit, helper "
           "fault, load fault)\n", blocks);
}

/* ---- --time ------------------------------------------------------------------------------- */

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* ns per op: a block of 32 such ops on normal operands with inexact results, env 0 from the
 * register file, the accumulator full. */
static void time_ops(uint32_t env0)
{
    static const struct { uam_opcode op; unsigned w; uint32_t aux; const char *name; } t[] = {
        { UAM_OP_FADD, 32, 0, "fadd.32" }, { UAM_OP_FADD, 64, 0, "fadd.64" },
        { UAM_OP_FMUL, 32, 0, "fmul.32" }, { UAM_OP_FMUL, 64, 0, "fmul.64" },
        { UAM_OP_FDIV, 32, 0, "fdiv.32" }, { UAM_OP_FDIV, 64, 0, "fdiv.64" },
        { UAM_OP_FSQRT, 32, 0, "fsqrt.32" }, { UAM_OP_FSQRT, 64, 0, "fsqrt.64" },
        { UAM_OP_FMA, 32, 0, "fma.32" }, { UAM_OP_FMA, 64, 0, "fma.64" },
        { UAM_OP_FCVT, 64, 0, "fcvt.64" },
        { UAM_OP_FFROMI, 64, UAM_F_SIGNED, "ffromi.64" },
    };
    uam_builder b;
    uam_builder_init(&b, 64);
    printf("# op\tns per op through the JIT (%s, env 0x%x; best of 5)\n",
           (fnative & UAM_JIT_FN_ON) ? "native path" : "reference path", env0);
    for (unsigned k = 0; k < UAM_ARRAY_LEN(t); k++) {
        const variant v = { t[k].op, t[k].w, t[k].aux, true };
        uam_builder_begin(&b, PC0);
        uam_imark(&b, PC0, 4);
        uam_ref env = uam_get(&b, 32, OFF_ENV);
        for (unsigned i = 0; i < 32; i++) {
            uam_ref a = uam_get(&b, a_width(&v), OFF_OP(i % 3));
            uam_ref bb = uam_get(&b, v.w, OFF_OP(3 + i % 2));
            uam_ref c = uam_get(&b, v.w, OFF_OP(5));
            uam_ref r = v.op == UAM_OP_FMA ? uam_fma(&b, v.w, 0, a, bb, c, env)
                      : uam_fop(&b, v.op, v.w, v.aux, a,
                                v.op == UAM_OP_FSQRT || v.op == UAM_OP_FCVT || v.op == UAM_OP_FFROMI
                                ? NONE : bb, env);
            uam_put(&b, uam_fop_dst_width(v.op, v.w, v.aux), OFF_R1 + 8 * (i % 2), r, NONE);
        }
        uam_exit(&b, NONE, uam_imm(&b, PC0 + 4), UAM_EXIT_JUMP);
        uam_block *blk = uam_builder_finish(&b);
        uam_jit_compile(ex.jit, blk);
        static const uint64_t ops64[6] = { 0x3FF3C0CA428C59FBu, 0x4009E3779B97F4A8u,
                                           0x3FE5555555555555u, 0x3FF6A09E667F3BCDu,
                                           0x3FD3333333333333u, 0x3FC999999999999Au };
        static const uint64_t ops32[6] = { 0x3F9E0652u, 0x404F1BBDu, 0x3F2AAAABu, 0x3FB504F3u,
                                           0x3E99999Au, 0x3E4CCCCDu };
        double best = 1e30;
        for (unsigned rep = 0; rep < 5; rep++) {
            memset(regfile, 0, sizeof(regfile));
            put_le(OFF_ENV, env0);
            for (unsigned i = 0; i < 6; i++)
                put_le(OFF_OP(i), v.op == UAM_OP_FFROMI && i < 3 ? 1234567 + 7 * i
                                  : v.w == 64 ? ops64[i] : ops32[i]);
            cpu.fp = (uam_cpu_fp){ &uam_fp_sse, UAM_FP_INEXACT | UAM_FP_ROUNDED_UP, 0, 0 };
            const unsigned runs = 20000;
            const double t0 = now_s();
            for (unsigned r = 0; r < runs; r++) {
                uam_jit_chain ch = { .budget = 0, .link = false };
                uam_block_result res;
                uam_jit_run(ex.jit, blk, temps, &ch, &res);
            }
            const double dt = (now_s() - t0) / runs / 32 * 1e9;
            if (dt < best)
                best = dt;
        }
        printf("%s\t%.2f\n", t[k].name, best);
        uam_block_free(blk);
    }
    uam_builder_free(&b);
}

int main(int argc, char **argv)
{
    unsigned long cases = 2000000;
    bool timing = false;
    uint32_t time_env = 0;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--cases") && i + 1 < argc)
            cases = strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)
            rs = strtoull(argv[++i], NULL, 0) | 1;
        else if (!strcmp(argv[i], "--time")) {
            timing = true;
            if (i + 1 < argc && argv[i + 1][0] != '-')
                time_env = (uint32_t)strtoul(argv[++i], NULL, 0);
        }
        else {
            fprintf(stderr, "usage: %s [--cases N] [--seed S] | --time [ENV]\n", argv[0]);
            return 2;
        }
    }
    static uam_bus bus;
    uam_bus_init(&bus);
    cpu.regfile = regfile;
    cpu.regfile_size = REGFILE;
    cpu.isa = &f_isa;
    cpu.bus = &bus;
    static uam_sched sched;
    uam_sched_init(&sched, &cpu.icount);
    if (uam_exec_init(&ex, &cpu, &sched) != UAM_OK || !uam_exec_set_jit(&ex, true)) {
        printf("test_fp_host: no JIT on this host: skipped\n");
        return 77;
    }
    fnative = uam_jit_fnative(ex.jit);
    if (timing) {
        time_ops(time_env);
        return 0;
    }
    uam_jit_fp_count(ex.jit);
    mxcsr_exits();
    make_variants();
    differential(cases);
    CHECK(!(fnative & UAM_JIT_FN_ON) || (n_kept > 0 && n_cold > 0),
          "the native path kept %lu ops and sent %lu to the core", n_kept, n_cold);
    for (unsigned v = 0; v < n_vars; v++)
        CHECK(!vars[v].eligible || (per_var_kept[v] > 0 && per_var_cold[v] > 0),
              "%s.%u aux 0x%x: %lu kept, %lu cold", uam_opinfo_table[vars[v].op].mnemonic,
              vars[v].w, vars[v].aux, per_var_kept[v], per_var_cold[v]);
    for (unsigned v = 0; v < n_vars; v++)
        for (unsigned m = 0; m < 4; m++)
            CHECK(!vars[v].eligible || (m && !dir_form(&vars[v])) || per_var_kept_rm[v][m] > 0,
                  "%s.%u aux 0x%x: none kept in rounding mode %u",
                  uam_opinfo_table[vars[v].op].mnemonic, vars[v].w, vars[v].aux, m);
    printf("test_fp_host: kept/cold by env's rounding mode: nearest %lu/%lu, toward zero "
           "%lu/%lu, up %lu/%lu, down %lu/%lu, others (the core's) %lu/%lu\n", n_kept_rm[0],
           n_cold_rm[0], n_kept_rm[1], n_cold_rm[1], n_kept_rm[2], n_cold_rm[2], n_kept_rm[3],
           n_cold_rm[3], n_kept_rm[4], n_cold_rm[4]);
    printf("test_fp_host: native path %s%s; %u variants, %lu cases, %lu ops: %lu kept by the "
           "native path, %lu sent to the core by it, %lu on the reference path; %lu checks, "
           "%lu failed\n",
           (fnative & UAM_JIT_FN_ON) ? "on" : "off",
           (fnative & UAM_JIT_FN_FMA) ? " (with FMA)" : "", n_vars, n_cases, n_ops, n_kept,
           n_cold, n_ops - n_kept - n_cold, n_checks, n_failed);
    return n_failed ? 1 : 0;
}
