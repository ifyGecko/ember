/*
 * mips_fpu.c - The MIPS32 release 2 floating-point unit (CP1): binary32 and binary64,
 * 32- and 64-bit integer conversions, the 16 compare conditions into eight condition
 * codes, unfused multiply-add (COP1X), indexed loads and stores, and the FCSR's rounding
 * mode, flags, enables and cause bits.
 *
 * Status.FR selects the register model (lift-time, from cpu->priv): with FR = 1 a
 * 64-bit FPR per register; with FR = 0 32-bit registers, a binary64 in an even/odd
 * pair (mips.h has the layout). Loads, stores and moves are lifted inline. While no FCSR
 * Enable is set, the arithmetic, conversion and compare instructions are lifted to F ops
 * (the IR's F profile, below: the same core under the same rules), whose flags reach FCSR
 * through the hart's accumulator and the fold (mips_fp_fold); the rest, and every form
 * while an Enable is set, is one helper that reads its operands from the register file and
 * writes its result and FCSR.
 *
 * Arithmetic, conversions and compares compute on the software floating-point core
 * (uam/fp.h) with the MIPS rules (uam_fp_mips): NaNs use the legacy encoding (quiet =
 * fraction MSB clear), every NaN result is the default NaN (0x7FBFFFFF,
 * 0x7FF7FFFFFFFFFFFF) and a signalling NaN operand is an invalid operation; tininess is
 * detected before rounding. FCSR.RM picks the core's rounding mode; the core's flags
 * become the V Z O U I bits, U when tiny and inexact or tiny with U enabled. An invalid
 * conversion to an integer gives 2^31-1 (2^63-1). FCSR.FS flushes subnormal results to
 * zero, with U and I (inputs are used as they are). An enabled exception raises the
 * floating-point exception with FCSR.Cause set and the destination unchanged; no
 * operation raises Unimplemented Operation (subnormals are handled in "hardware").
 * MADD/MSUB/NMADD/NMSUB round the product, then the sum. RECIP is the correctly rounded
 * 1 / fs, RSQRT the rounded reciprocal of the rounded square root. Integer arithmetic
 * only: the results and FCSR bits are the same on every host.
 */
#include "uam/fp.h"

#include "mips.h"

/* FCSR fields. Flags 6:2, Enables 11:7, Cause 17:12 (bit 17 = E). */
enum { X_I = 1, X_U = 2, X_O = 4, X_Z = 8, X_V = 16 };
#define FCSR_RM(f)      ((f) & 3u)
#define FCSR_FLAGS(f)   (((f) >> 2) & 0x1Fu)
#define FCSR_ENABLES(f) (((f) >> 7) & 0x1Fu)
#define FCSR_CAUSE_MASK (0x3Fu << 12)
#define FCSR_FS         (1u << 24)
#define FCSR_WMASK      0xFF83FFFFu    /* FCC7..1, FS, FCC0, Cause, Enables, Flags, RM */

#define S_DEFAULT_NAN 0x7FBFFFFFu
#define D_DEFAULT_NAN UINT64_C(0x7FF7FFFFFFFFFFFF)
#define S_ONE         0x3F800000u
#define D_ONE         UINT64_C(0x3FF0000000000000)

static bool d_nan(uint64_t u)  { return (u & UINT64_C(0x7FF0000000000000)) == UINT64_C(0x7FF0000000000000) && (u << 12); }
static bool d_snan(uint64_t u) { return d_nan(u) && (u & (UINT64_C(1) << 51)); }   /* legacy: MSB set */
static bool s_nan(uint32_t u)  { return (u & 0x7F800000u) == 0x7F800000u && (u << 9); }
static bool s_snan(uint32_t u) { return s_nan(u) && (u & (1u << 22)); }

/* ---- the register file ------------------------------------------------- */

static bool fr64(const uam_cpu *cpu) { return cpu->priv & MIPS_PRIV_FR; }

static uint32_t fpr_off32(bool fr, unsigned n)
{
    return fr ? MIPS_FPR_OFF(n) : MIPS_FPR_OFF(n & ~1u) + 4u * (n & 1u);
}
static uint32_t fpr_off64(bool fr, unsigned n) { return MIPS_FPR_OFF(fr ? n : n & ~1u); }

static uint32_t get_s(uam_cpu *cpu, unsigned n) { return (uint32_t)uam_cpu_reg_read(cpu, fpr_off32(fr64(cpu), n), 32); }
static uint64_t get_d(uam_cpu *cpu, unsigned n) { return uam_cpu_reg_read(cpu, fpr_off64(fr64(cpu), n), 64); }
static void set_s(uam_cpu *cpu, unsigned n, uint32_t v) { uam_cpu_reg_write(cpu, fpr_off32(fr64(cpu), n), 32, v); }
static void set_d(uam_cpu *cpu, unsigned n, uint64_t v) { uam_cpu_reg_write(cpu, fpr_off64(fr64(cpu), n), 64, v); }

/* FCSR as it stands in the register file: the helpers below fold the F ops' flags into it
 * first (mips_fp_fold), where they enter. */
static uint32_t fcsr(uam_cpu *cpu) { return (uint32_t)uam_cpu_reg_read(cpu, MIPS_FCSR_OFF, 32); }
static void set_fcsr(uam_cpu *cpu, uint32_t v) { uam_cpu_reg_write(cpu, MIPS_FCSR_OFF, 32, v); }

/* ---- arithmetic -------------------------------------------------------- */

/* A result and the exceptions (X_*) the operation raised. */
typedef struct { uint64_t r; unsigned x; } fres;

/* FCSR.RM -> the core's rounding mode. */
static const uint8_t fp_rm[4] = { UAM_FP_RNE, UAM_FP_RTZ, UAM_FP_RUP, UAM_FP_RDN };

/* The context of an instruction: FCSR.RM's mode, FS's flush of subnormal results. */
static uam_fp_ctx ctx_of(uint32_t f)
{
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_mips, fp_rm[FCSR_RM(f)]);
    if (f & FCSR_FS)
        c.ftz = UAM_FP_FTZ_SUBNORMAL;
    return c;
}

/* The X_* bits of what the core raised: U when tiny and inexact, or tiny with U
 * enabled (each operation's own tininess: UNDERFLOW is ORed per operation). */
static unsigned x_of(uint32_t fl, uint32_t f)
{
    return (fl & UAM_FP_INVALID ? X_V : 0) | (fl & UAM_FP_DIVZERO ? X_Z : 0)
         | (fl & UAM_FP_OVERFLOW ? X_O : 0) | (fl & UAM_FP_INEXACT ? X_I : 0)
         | ((fl & UAM_FP_UNDERFLOW) || ((fl & UAM_FP_TINY) && (FCSR_ENABLES(f) & X_U)) ? X_U : 0);
}

/* The F profile's fold (uam_isa.fp_fold): the exceptions of the flags the hart's F ops
 * accumulated (cpu->fp.acc) ORed into FCSR.Flags, and Cause replaced by those of the last
 * reporting F op (cpu->fp.last, when one ran), each mapped as the helper maps an
 * operation's (x_of); both words cleared. F ops run only while no Enable is set (the code
 * key's MIPS_KEY_FPTRAP), so nothing they raise traps. */
void mips_fp_fold(uam_cpu *cpu)
{
    const uint32_t acc = cpu->fp.acc, last = cpu->fp.last;
    cpu->fp.acc = cpu->fp.last = 0;
    const uint32_t f0 = fcsr(cpu);
    uint32_t f = f0 | (uint32_t)x_of(acc, f0) << 2;
    if (last & UAM_FP_LAST_SET)
        f = (f & ~FCSR_CAUSE_MASK) | (uint32_t)x_of(last, f0) << 12;
    if (f != f0)
        set_fcsr(cpu, f);
}

enum dop { OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_SQRT };

static uam_fpv val(bool single, uint64_t u) { return single ? uam_fp_b32((uint32_t)u) : uam_fp_b64(u); }

/* One basic operation on the bits of a and b, in c's mode, with c's flags. */
static uint64_t arith(uam_fp_ctx *c, enum dop op, bool single, uint64_t a, uint64_t b)
{
    const uam_fp_fmt f = single ? UAM_FP_B32 : UAM_FP_B64;
    const uam_fpv A = val(single, a), B = val(single, b);
    switch (op) {
    case OP_ADD:  return uam_fp_add(c, f, f, A, B).m;
    case OP_SUB:  return uam_fp_sub(c, f, f, A, B).m;
    case OP_MUL:  return uam_fp_mul(c, f, f, A, B).m;
    case OP_DIV:  return uam_fp_div(c, f, f, A, B).m;
    default:      return uam_fp_sqrt(c, f, f, A).m;
    }
}

/* One operation of the helper: its result and X_* bits. */
static fres arith1(enum dop op, bool single, uint64_t a, uint64_t b, uint32_t f)
{
    uam_fp_ctx c = ctx_of(f);
    fres o;
    o.r = arith(&c, op, single, a, b);
    o.x = x_of(c.flags, f);
    return o;
}

/* ---- conversions ------------------------------------------------------- */

/* To a 32- or 64-bit integer in rounding mode rm (uam_fp_rm). */
static fres to_int(bool single, uint64_t a, uint8_t rm, bool l)
{
    fres o;
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_mips, rm);
    uint64_t v = uam_fp_to_int(&c, single ? UAM_FP_B32 : UAM_FP_B64, val(single, a), l ? 64 : 32,
                               true, rm, 0);
    if (c.flags & UAM_FP_INVALID) {
        o.x = X_V;
        o.r = l ? UINT64_C(0x7FFFFFFFFFFFFFFF) : 0x7FFFFFFFu;
        return o;
    }
    o.r = l ? v : (uint32_t)v;
    o.x = c.flags & UAM_FP_INEXACT ? X_I : 0;
    return o;
}

static fres int_to(int64_t v, bool single, uint32_t f)
{
    fres o;
    uam_fp_ctx c = ctx_of(f);
    o.r = uam_fp_from_int(&c, single ? UAM_FP_B32 : UAM_FP_B64, (uint64_t)v, 64, true, 0).m;
    o.x = c.flags & UAM_FP_INEXACT ? X_I : 0;
    return o;
}

/* Between the formats (CVT.S.D rounds, CVT.D.S is exact). */
static fres convert(bool to_single, uint64_t a, uint32_t f)
{
    fres o;
    uam_fp_ctx c = ctx_of(f);
    o.r = to_single ? uam_fp_convert(&c, UAM_FP_B32, UAM_FP_B64, uam_fp_b64(a)).m
                    : uam_fp_convert(&c, UAM_FP_B64, UAM_FP_B32, uam_fp_b32((uint32_t)a)).m;
    o.x = x_of(c.flags, f);
    return o;
}

/* ---- the helper -------------------------------------------------------- */

/* Commit an operation: Cause from its exceptions; an enabled one (or E) traps
 * with the destination untouched; otherwise the flags accumulate. True if the
 * result is to be written. */
static bool commit(uam_cpu *cpu, unsigned x, uam_status *st)
{
    uint32_t f = fcsr(cpu);
    f = (f & ~FCSR_CAUSE_MASK) | ((uint32_t)x << 12);
    if (x & FCSR_ENABLES(f)) {
        set_fcsr(cpu, f);
        mips_st(cpu)->hfault = MIPS_HF_FPE;
        *st = UAM_ERR_ILLEGAL;
        return false;
    }
    set_fcsr(cpu, f | ((uint32_t)x << 2));
    return true;
}

static void set_fcc(uam_cpu *cpu, unsigned cc, bool v)
{
    uint32_t f = fcsr(cpu), bit = cc ? 1u << (24 + cc) : 1u << 23;
    set_fcsr(cpu, v ? f | bit : f & ~bit);
}

static bool get_fcc(uam_cpu *cpu, unsigned cc)
{
    return fcsr(cpu) & (cc ? 1u << (24 + cc) : 1u << 23);
}

static uint64_t ri(uam_cpu *cpu, uam_status *st)
{
    mips_st(cpu)->hfault = MIPS_HF_RI;
    *st = UAM_ERR_ILLEGAL;
    return 0;
}

/* C.cond.fmt: bit 0 unordered, 1 equal, 2 less, 3 signalling (also on quiet NaNs). */
static void compare(uam_cpu *cpu, unsigned cond, unsigned cc, bool single, uint64_t a, uint64_t b,
                    uam_status *st)
{
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_mips, UAM_FP_RNE);
    int k = uam_fp_compare(&c, single ? UAM_FP_B32 : UAM_FP_B64, val(single, a), val(single, b),
                           cond & 8);
    bool r = (k == UAM_FP_UN && (cond & 1)) || (k == UAM_FP_EQ && (cond & 2))
          || (k == UAM_FP_LT && (cond & 4));
    if (commit(cpu, c.flags & UAM_FP_INVALID ? X_V : 0, st))
        set_fcc(cpu, cc, r);
}

static uint64_t cop1x(uam_cpu *cpu, uint32_t i, uam_status *st)
{
    unsigned fr = (i >> 21) & 31, ft = (i >> 16) & 31, fs = (i >> 11) & 31, fd = (i >> 6) & 31;
    unsigned fn = i & 0x3F, kind = fn >> 3;            /* 4 MADD 5 MSUB 6 NMADD 7 NMSUB */
    bool single = (fn & 7) == 0;
    if (kind < 4 || (fn & 7) > 1)
        return ri(cpu, st);
    uint32_t f = fcsr(cpu);
    uint64_t A = single ? get_s(cpu, fs) : get_d(cpu, fs), B = single ? get_s(cpu, ft) : get_d(cpu, ft);
    uint64_t C = single ? get_s(cpu, fr) : get_d(cpu, fr);
    uam_fp_ctx c = ctx_of(f);
    uint64_t p = arith(&c, OP_MUL, single, A, B);
    uint64_t r = arith(&c, kind & 1 ? OP_SUB : OP_ADD, single, p, C);
    if (kind >= 6) {                                   /* negate a non-NaN result */
        bool nan = single ? s_nan((uint32_t)r) : d_nan(r);
        if (!nan)
            r ^= single ? 0x80000000u : UINT64_C(0x8000000000000000);
    }
    if (commit(cpu, x_of(c.flags, f), st)) {
        if (single) set_s(cpu, fd, (uint32_t)r);
        else        set_d(cpu, fd, r);
    }
    return 0;
}

uint64_t mips_fpu_op(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st)
{
    (void)b; (void)c;
    uam_cpu *cpu = env;
    uint32_t i = (uint32_t)insn;
    uam_cpu_fp_fold(cpu);   /* FCSR as the guest reads it, the Cause this one replaces */
    if ((i >> 26) == 0x13)
        return cop1x(cpu, i, st);

    unsigned fmt = (i >> 21) & 31, ft = (i >> 16) & 31, fs = (i >> 11) & 31, fd = (i >> 6) & 31;
    unsigned fn = i & 0x3F;
    uint32_t f = fcsr(cpu);
    bool S = fmt == 16, D = fmt == 17, W = fmt == 20, L = fmt == 21;

    if (W || L) {   /* CVT.S/D from W/L */
        int64_t v = W ? (int32_t)get_s(cpu, fs) : (int64_t)get_d(cpu, fs);
        if (fn != 32 && fn != 33)
            return ri(cpu, st);
        fres o = int_to(v, fn == 32, f);
        if (commit(cpu, o.x, st)) {
            if (fn == 32) set_s(cpu, fd, (uint32_t)o.r);
            else          set_d(cpu, fd, o.r);
        }
        return 0;
    }
    if (!S && !D)
        return ri(cpu, st);

    uint64_t A = S ? get_s(cpu, fs) : get_d(cpu, fs);
    uint64_t B = S ? get_s(cpu, ft) : get_d(cpu, ft);
    bool nanA = S ? s_nan((uint32_t)A) : d_nan(A);
    bool snA = S ? s_snan((uint32_t)A) : d_snan(A);
    fres o = { 0, 0 };
    bool wd = D;                 /* destination format: binary64? */

    if (fn >= 48) {              /* C.cond.fmt cc, fs, ft */
        if ((i >> 6) & 3)
            return ri(cpu, st);
        compare(cpu, fn & 15, (i >> 8) & 7, S, A, B, st);
        return 0;
    }
    switch (fn) {
    case 0: o = arith1(OP_ADD, S, A, B, f); break;
    case 1: o = arith1(OP_SUB, S, A, B, f); break;
    case 2: o = arith1(OP_MUL, S, A, B, f); break;
    case 3: o = arith1(OP_DIV, S, A, B, f); break;
    case 4: o = arith1(OP_SQRT, S, A, 0, f); break;
    case 21: /* RECIP = 1 / fs */
        o = arith1(OP_DIV, S, S ? S_ONE : D_ONE, A, f);
        break;
    case 22: { /* RSQRT = 1 / sqrt(fs) */
        uam_fp_ctx cx = ctx_of(f);
        uint64_t q = arith(&cx, OP_SQRT, S, A, 0);
        o.r = arith(&cx, OP_DIV, S, S ? S_ONE : D_ONE, q);
        o.x = x_of(cx.flags, f);
        break;
    }
    case 5: case 7: /* ABS / NEG: arithmetic (legacy) on NaNs */
        if (nanA) {
            o.r = S ? S_DEFAULT_NAN : D_DEFAULT_NAN;
            o.x = snA ? X_V : 0;
        } else {
            uint64_t sign = S ? 0x80000000u : UINT64_C(0x8000000000000000);
            o.r = fn == 5 ? A & ~sign : A ^ sign;
        }
        break;
    case 6:  o.r = A; break;                                    /* MOV */
    case 17: /* MOVF / MOVT fd, fs, cc */
        if ((i >> 17) & 1)
            return ri(cpu, st);
        if (get_fcc(cpu, (i >> 18) & 7) != ((i >> 16) & 1))
            return 0;
        o.r = A;
        break;
    case 18: case 19: { /* MOVZ / MOVN fd, fs, rt */
        uint32_t g = ft ? (uint32_t)uam_cpu_reg_read(cpu, MIPS_REG_OFF(ft), 32) : 0;
        if ((g == 0) != (fn == 18))
            return 0;
        o.r = A;
        break;
    }
    case 8: case 9: case 10: case 11:     /* ROUND TRUNC CEIL FLOOR .L */
    case 12: case 13: case 14: case 15:   /* ... .W */
    case 36: case 37: {                   /* CVT.W CVT.L (FCSR.RM) */
        /* nearest, zero, +inf, -inf: the order of FCSR.RM */
        uint8_t rm = fp_rm[fn >= 36 ? FCSR_RM(f) : (fn & 3)];
        bool l = fn >= 36 ? fn == 37 : fn < 12;
        o = to_int(S, A, rm, l);
        if (!l) {
            if (commit(cpu, o.x, st))
                set_s(cpu, fd, (uint32_t)o.r);
            return 0;
        }
        wd = true;
        break;
    }
    case 32: /* CVT.S.D */
        if (!D)
            return ri(cpu, st);
        o = convert(true, A, f);
        wd = false;
        break;
    case 33: /* CVT.D.S: exact */
        if (!S)
            return ri(cpu, st);
        o = convert(false, A, f);
        wd = true;
        break;
    default:
        return ri(cpu, st);
    }
    if (commit(cpu, o.x, st)) {
        if (wd) set_d(cpu, fd, o.r);
        else    set_s(cpu, fd, (uint32_t)o.r);
    }
    return 0;
}

/* ---- control registers ------------------------------------------------- */

uint64_t mips_cfc1(void *env, uint64_t fs, uint64_t b, uint64_t c, uam_status *st)
{
    (void)b; (void)c; (void)st;
    uam_cpu *cpu = env;
    uam_cpu_fp_fold(cpu);   /* FCSR as the guest reads it */
    uint32_t f = fcsr(cpu);
    switch ((unsigned)fs) {
    case 0:  return mips_st(cpu)->cfg.fir;
    case 25: return ((f >> 24) & 0xFEu) | ((f >> 23) & 1u);        /* FCCR: FCC7..0 */
    case 26: return f & (FCSR_CAUSE_MASK | (0x1Fu << 2));         /* FEXR */
    case 28: return (f & ((0x1Fu << 7) | 3u)) | ((f & FCSR_FS) ? 4u : 0); /* FENR */
    case 31: return f;
    default: return 0;
    }
}

uint64_t mips_ctc1(void *env, uint64_t fs, uint64_t v64, uint64_t c, uam_status *st)
{
    (void)c;
    uam_cpu *cpu = env;
    uam_cpu_fp_fold(cpu);   /* first, so that a flag or Cause bit the write clears stays clear */
    uint32_t f = fcsr(cpu), v = (uint32_t)v64;
    switch ((unsigned)fs) {
    case 25: f = (f & ~0xFE800000u) | ((v & 0xFEu) << 24) | ((v & 1u) << 23); break;
    case 26: f = (f & ~(FCSR_CAUSE_MASK | (0x1Fu << 2))) | (v & (FCSR_CAUSE_MASK | (0x1Fu << 2))); break;
    case 28: f = (f & ~((0x1Fu << 7) | 3u | FCSR_FS)) | (v & ((0x1Fu << 7) | 3u)) | ((v & 4u) ? FCSR_FS : 0); break;
    case 31: f = v & FCSR_WMASK; break;
    default: return 0;
    }
    set_fcsr(cpu, f);
    mips_update_code_key(cpu);   /* the Enables may have changed (MIPS_KEY_FPTRAP) */
    /* Cause bits whose Enable is set (or E) raise the exception at once. */
    if ((((f >> 12) & 0x1F) & FCSR_ENABLES(f)) || (f & (1u << 17))) {
        mips_st(cpu)->hfault = MIPS_HF_FPE;
        *st = UAM_ERR_ILLEGAL;
    }
    return 0;
}

/* ---- lifting ----------------------------------------------------------- */

static uam_ref ea(ml *L, unsigned base, uint32_t off)
{
    return mips_bin(L, UAM_OP_ADD, mips_reg_r(L, base), mips_imm(L, off));
}

/*
 * CP1 on F ops (REDESIGN 20.10). While no FCSR Enable is set (the code key's
 * MIPS_KEY_FPTRAP clear) an arithmetic form is lifted to F ops on the MIPS rule set
 * (uam_fp_mips), each reporting (UAM_F_REPORT) what the helper puts in Cause, so that the
 * fold (mips_fp_fold) gives FCSR's Flags and Cause as the helper leaves them. RSQRT and the
 * COP1X multiply-adds are two rounding steps whose Cause is what both raised: the first
 * step reports (UAM_F_REPORT), the second ORs its flags into that report
 * (UAM_F_REPORT_OR). The forms an F op cannot report as the helper does stay on it: MOVF,
 * MOVT, MOVZ and MOVN (Cause is cleared only when they move), the reserved encodings; so
 * does every form while an Enable is set (decision 5).
 */

/* The environment of FCSR (UAM_F_ENV): RM is the core's mode as it stands (nearest, zero,
 * +inf, -inf), FS the flush of subnormal results. The optimiser keeps one per block. */
_Static_assert(UAM_FP_RNE == 0 && UAM_FP_RTZ == 1 && UAM_FP_RUP == 2 && UAM_FP_RDN == 3,
               "FCSR.RM is the core's rounding mode");
_Static_assert(UAM_F_ENV(0, UAM_FP_FTZ_SUBNORMAL, 0, 0) == FCSR_FS >> 20, "FS in env");
static uam_ref f_env(ml *L)
{
    uam_ref f = uam_get(L->b, 32, MIPS_FCSR_OFF);
    uam_ref fs = mips_bin(L, UAM_OP_AND, mips_bin(L, UAM_OP_LSHR, f, mips_imm(L, 20)),
                          mips_imm(L, FCSR_FS >> 20));
    return mips_bin(L, UAM_OP_OR, mips_bin(L, UAM_OP_AND, f, mips_imm(L, 3)), fs);
}

/* Register n as a binary32 (dbl false) or binary64 (or a 32- or 64-bit integer). */
static uam_ref f_get(ml *L, bool fr, bool dbl, unsigned n)
{
    return dbl ? uam_get(L->b, 64, fpr_off64(fr, n)) : uam_get(L->b, 32, fpr_off32(fr, n));
}

static void f_put(ml *L, bool fr, bool dbl, unsigned n, uam_ref v)
{
    if (dbl)
        uam_put(L->b, 64, fpr_off64(fr, n), v, NONE);
    else
        uam_put(L->b, 32, fpr_off32(fr, n), v, NONE);
}

/* C.cond.fmt cc, fs, ft: condition code cc (FCSR bit 23, then 25..31) set if the compare's
 * outcome is one the condition names (bit 0 unordered, 1 equal, 2 less); bit 3 signalling.
 * The compare reports INVALID, the only exception it raises, as the helper's Cause. */
static void lift_compare(ml *L, uint32_t i, bool fr, bool D)
{
    const unsigned cond = i & 15, cc = (i >> 8) & 7, ft = (i >> 16) & 31, fs = (i >> 11) & 31;
    const unsigned pos = cc ? 24 + cc : 23;
    const uint32_t names = (cond & 1 ? 1u << UAM_FP_UN : 0) | (cond & 2 ? 1u << UAM_FP_EQ : 0)
                         | (cond & 4 ? 1u << UAM_FP_LT : 0);
    uam_ref k = uam_fop(L->b, UAM_OP_FCMP, D ? 64 : 32,
                        UAM_F_REPORT | (cond & 8 ? UAM_F_SIGNALLING : 0),
                        f_get(L, fr, D, fs), f_get(L, fr, D, ft), NONE);
    uam_ref f = mips_bin(L, UAM_OP_AND, uam_get(L->b, 32, MIPS_FCSR_OFF), mips_imm(L, ~(1u << pos)));
    if (names) {
        uam_ref r = mips_bin(L, UAM_OP_LSHR, mips_imm(L, names), uam_unop(L->b, UAM_OP_ZEXT, 32, k));
        r = mips_bin(L, UAM_OP_AND, r, mips_imm(L, 1));
        f = mips_bin(L, UAM_OP_OR, f, mips_bin(L, UAM_OP_SHL, r, mips_imm(L, pos)));
    }
    uam_put(L->b, 32, MIPS_FCSR_OFF, f, NONE);
}

/* A COP1 S or D, W or L form on F ops; false: it stays on the helper. */
static bool lift_fop(ml *L, uint32_t i, bool fr)
{
    const unsigned fmt = (i >> 21) & 31, ft = (i >> 16) & 31, fs = (i >> 11) & 31;
    const unsigned fd = (i >> 6) & 31, fn = i & 0x3F;
    const uint32_t R = UAM_F_REPORT;
    if (fmt == 20 || fmt == 21) {   /* CVT.S.W CVT.D.W CVT.S.L CVT.D.L */
        if (fn != 32 && fn != 33)
            return false;
        const bool L64 = fmt == 21;
        f_put(L, fr, fn == 33, fd,
              uam_fop(L->b, UAM_OP_FFROMI, fn == 33 ? 64 : 32,
                      R | UAM_F_SIGNED | (L64 ? UAM_F_I64 : 0), f_get(L, fr, L64, fs), NONE,
                      f_env(L)));
        return true;
    }
    if (fmt != 16 && fmt != 17)
        return false;
    const bool D = fmt == 17;
    const unsigned w = D ? 64 : 32;
    switch (fn) {
    case 0: case 1: case 2: case 3: { /* ADD SUB MUL DIV */
        static const uam_opcode op[4] = { UAM_OP_FADD, UAM_OP_FSUB, UAM_OP_FMUL, UAM_OP_FDIV };
        uam_ref a = f_get(L, fr, D, fs), b = f_get(L, fr, D, ft);
        f_put(L, fr, D, fd, uam_fop(L->b, op[fn], w, R, a, b, f_env(L)));
        return true;
    }
    case 4: /* SQRT */
        f_put(L, fr, D, fd, uam_fop(L->b, UAM_OP_FSQRT, w, R, f_get(L, fr, D, fs), NONE, f_env(L)));
        return true;
    case 21: /* RECIP: 1 / fs, correctly rounded */
        f_put(L, fr, D, fd, uam_fop(L->b, UAM_OP_FDIV, w, R, uam_imm(L->b, D ? D_ONE : S_ONE),
                                     f_get(L, fr, D, fs), f_env(L)));
        return true;
    case 22: { /* RSQRT: 1 / sqrt(fs), each step rounded; Cause is what both raised */
        uam_ref env = f_env(L);
        uam_ref q = uam_fop(L->b, UAM_OP_FSQRT, w, R, f_get(L, fr, D, fs), NONE, env);
        f_put(L, fr, D, fd, uam_fop(L->b, UAM_OP_FDIV, w, UAM_F_REPORT_OR,
                                     uam_imm(L->b, D ? D_ONE : S_ONE), q, env));
        return true;
    }
    case 5: case 7: { /* ABS NEG: on a NaN the default NaN, INVALID for a signalling one */
        /* A quiet compare of fs with itself: unordered on a NaN, INVALID (its report) on a
         * signalling one, nothing else. */
        uam_ref a = f_get(L, fr, D, fs);
        uam_ref k = uam_fop(L->b, UAM_OP_FCMP, w, R, a, a, NONE);
        uam_ref nan = uam_binop(L->b, UAM_OP_EQ, 8, k, uam_imm(L->b, UAM_FP_UN));
        const uint64_t sign = D ? UINT64_C(0x8000000000000000) : 0x80000000u;
        uam_ref v = fn == 5 ? uam_binop(L->b, UAM_OP_AND, w, a, uam_imm(L->b, ~sign & uam_mask(w)))
                            : uam_binop(L->b, UAM_OP_XOR, w, a, uam_imm(L->b, sign));
        f_put(L, fr, D, fd, uam_select(L->b, w, nan, uam_imm(L->b, D ? D_DEFAULT_NAN : S_DEFAULT_NAN), v));
        return true;
    }
    case 8: case 9: case 10: case 11:     /* ROUND TRUNC CEIL FLOOR .L */
    case 12: case 13: case 14: case 15:   /* ... .W */
    case 36: case 37: {                   /* CVT.L CVT.W in FCSR.RM */
        /* Signed; an invalid conversion gives 2^31-1 (2^63-1). The four fixed modes are
         * FCSR.RM's order, the core's (f_env). */
        const bool l = fn >= 36 ? fn == 37 : fn < 12;
        uam_ref env = fn >= 36 ? f_env(L) : uam_imm(L->b, fn & 3);
        uam_ref inv = uam_imm(L->b, l ? UINT64_C(0x7FFFFFFFFFFFFFFF) : 0x7FFFFFFFu);
        f_put(L, fr, l, fd, uam_fop(L->b, UAM_OP_FTOI, w,
                                     R | UAM_F_SIGNED | UAM_F_INVCONST | (l ? UAM_F_I64 : 0),
                                     f_get(L, fr, D, fs), inv, env));
        return true;
    }
    case 32: /* CVT.S.D */
        if (!D)
            return false;
        f_put(L, fr, false, fd, uam_fop(L->b, UAM_OP_FCVT, 64, R, f_get(L, fr, true, fs), NONE,
                                         f_env(L)));
        return true;
    case 33: /* CVT.D.S: exact, but a signalling NaN is invalid (the default NaN) */
        if (D)
            return false;
        f_put(L, fr, true, fd, uam_fop(L->b, UAM_OP_FCVT, 32, R, f_get(L, fr, false, fs), NONE,
                                        f_env(L)));
        return true;
    case 6: /* MOV: Cause cleared, as by an operation that raised nothing (a compare of
             * two zeros, reporting) */
        f_put(L, fr, D, fd, f_get(L, fr, D, fs));
        uam_fop(L->b, UAM_OP_FCMP, 32, R, uam_imm(L->b, 0), uam_imm(L->b, 0), NONE);
        return true;
    default:
        if (fn < 48 || ((i >> 6) & 3))   /* C.cond with nonzero bits 7:6 is reserved */
            return false;
        lift_compare(L, i, fr, D);
        return true;
    }
}

/* COP1X MADD MSUB NMADD NMSUB .S .D fd, fr, fs, ft: fs * ft rounded, then +- fr rounded (two
 * F ops, unfused); Cause is what both steps raised (the sum's report ORed into the
 * product's). NMADD and NMSUB negate a result that is not a NaN. False: it stays on the
 * helper (the reserved formats and functions). */
static bool lift_madd(ml *L, uint32_t i, bool fr)
{
    const unsigned rr = (i >> 21) & 31, ft = (i >> 16) & 31, fs = (i >> 11) & 31;
    const unsigned fd = (i >> 6) & 31, fn = i & 0x3F, kind = fn >> 3;
    if (kind < 4 || (fn & 7) > 1)
        return false;
    const bool D = (fn & 7) == 1;
    const unsigned w = D ? 64 : 32;
    uam_ref env = f_env(L);
    uam_ref p = uam_fop(L->b, UAM_OP_FMUL, w, UAM_F_REPORT, f_get(L, fr, D, fs),
                        f_get(L, fr, D, ft), env);
    uam_ref r = uam_fop(L->b, kind & 1 ? UAM_OP_FSUB : UAM_OP_FADD, w, UAM_F_REPORT_OR, p,
                        f_get(L, fr, D, rr), env);
    if (kind >= 6) {
        const uint64_t sign = D ? UINT64_C(0x8000000000000000) : 0x80000000u;
        const uint64_t inf = D ? UINT64_C(0x7FF0000000000000) : 0x7F800000u;
        uam_ref mag = uam_binop(L->b, UAM_OP_AND, w, r, uam_imm(L->b, ~sign & uam_mask(w)));
        uam_ref nan = uam_binop(L->b, UAM_OP_ULT, w, uam_imm(L->b, inf), mag);
        r = uam_select(L->b, w, nan, r, uam_binop(L->b, UAM_OP_XOR, w, r, uam_imm(L->b, sign)));
    }
    f_put(L, fr, D, fd, r);
    return true;
}

lift_result mips_lift_fpu(ml *L, uint32_t i)
{
    if (!(L->priv & MIPS_PRIV_CU1)) {
        mips_trap(L, NONE, EXC_CPU, mips_imm(L, 1));
        return LIFT_DONE;
    }
    bool fr = L->priv & MIPS_PRIV_FR;
    unsigned op = i >> 26, rs = (i >> 21) & 31, rt = (i >> 16) & 31, fs = (i >> 11) & 31;
    unsigned fd = (i >> 6) & 31, fl = L->endian | UAM_ACC_ALIGNED;
    uint32_t off = (uint32_t)(int32_t)(int16_t)i;

    switch (op) {
    case 0x31: /* LWC1 ft, off(base) */
        uam_put(L->b, 32, fpr_off32(fr, rt), uam_ld(L->b, 32, fl, ea(L, rs, off), NONE), NONE);
        return LIFT_SEQ;
    case 0x35: /* LDC1 */
        uam_put(L->b, 64, fpr_off64(fr, rt), uam_ld(L->b, 64, fl, ea(L, rs, off), NONE), NONE);
        return LIFT_SEQ;
    case 0x39: /* SWC1 */
        uam_st(L->b, 32, fl, ea(L, rs, off), uam_get(L->b, 32, fpr_off32(fr, rt)), NONE);
        return LIFT_SEQ;
    case 0x3D: /* SDC1 */
        uam_st(L->b, 64, fl, ea(L, rs, off), uam_get(L->b, 64, fpr_off64(fr, rt)), NONE);
        return LIFT_SEQ;
    case 0x13: { /* COP1X: indexed loads/stores, PREFX, multiply-add */
        unsigned fn = i & 0x3F;
        uam_ref a = mips_bin(L, UAM_OP_ADD, mips_reg_r(L, rs), mips_reg_r(L, rt));
        switch (fn) {
        case 0x00: uam_put(L->b, 32, fpr_off32(fr, fd), uam_ld(L->b, 32, fl, a, NONE), NONE); return LIFT_SEQ;
        case 0x01: uam_put(L->b, 64, fpr_off64(fr, fd), uam_ld(L->b, 64, fl, a, NONE), NONE); return LIFT_SEQ;
        case 0x05: /* LUXC1: the doubleword at (base+index) & ~7 */
            a = mips_bin(L, UAM_OP_AND, a, mips_imm(L, ~7u));
            uam_put(L->b, 64, fpr_off64(fr, fd), uam_ld(L->b, 64, fl, a, NONE), NONE);
            return LIFT_SEQ;
        case 0x08: uam_st(L->b, 32, fl, a, uam_get(L->b, 32, fpr_off32(fr, fs)), NONE); return LIFT_SEQ;
        case 0x09: uam_st(L->b, 64, fl, a, uam_get(L->b, 64, fpr_off64(fr, fs)), NONE); return LIFT_SEQ;
        case 0x0D:
            a = mips_bin(L, UAM_OP_AND, a, mips_imm(L, ~7u));
            uam_st(L->b, 64, fl, a, uam_get(L->b, 64, fpr_off64(fr, fs)), NONE);
            return LIFT_SEQ;
        case 0x0F: return LIFT_SEQ;                                  /* PREFX */
        default:
            if (!(L->lc->cpu->code_key & MIPS_KEY_FPTRAP) && lift_madd(L, i, fr))
                return LIFT_SEQ;
            mips_helper(L, MIPS_HELPER_FPU, mips_imm(L, i), NONE, NONE);
            return LIFT_SEQ;
        }
    }
    default: /* 0x11 COP1 */
        break;
    }
    switch (rs) {
    case 0x00: /* MFC1 rt, fs */
        mips_reg_w(L, rt, uam_get(L->b, 32, fpr_off32(fr, fs)));
        return LIFT_SEQ;
    case 0x03: /* MFHC1 rt, fs: the high word of the 64-bit register */
        mips_reg_w(L, rt, uam_get(L->b, 32, fpr_off64(fr, fs) + 4));
        return LIFT_SEQ;
    case 0x04: /* MTC1 */
        uam_put(L->b, 32, fpr_off32(fr, fs), mips_reg_r(L, rt), NONE);
        return LIFT_SEQ;
    case 0x07: /* MTHC1 */
        uam_put(L->b, 32, fpr_off64(fr, fs) + 4, mips_reg_r(L, rt), NONE);
        return LIFT_SEQ;
    case 0x02: /* CFC1 rt, fs */
        mips_reg_w(L, rt, mips_helper(L, MIPS_HELPER_CFC1, mips_imm(L, fs), NONE, NONE));
        return LIFT_SEQ;
    case 0x06: /* CTC1 rt, fs: may raise the exception; may change the rounding mode */
        mips_helper(L, MIPS_HELPER_CTC1, mips_imm(L, fs), mips_reg_r(L, rt), NONE);
        return LIFT_SEQ;
    case 0x10: case 0x11: case 0x14: case 0x15: /* S D W L */
        if (!(L->lc->cpu->code_key & MIPS_KEY_FPTRAP) && lift_fop(L, i, fr))
            return LIFT_SEQ;
        mips_helper(L, MIPS_HELPER_FPU, mips_imm(L, i), NONE, NONE);
        return LIFT_SEQ;
    default:
        mips_ri(L);
        return LIFT_DONE;
    }
}
