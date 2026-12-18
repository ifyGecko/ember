/*
 * x86_sse_fp.c - SSE/SSE2 floating point for the X86_H_SSE helper: packed and
 * scalar binary32/binary64 arithmetic, square root, reciprocal estimates,
 * min/max, compares (CMPccPS/PD/SS/SD, COMISS/UCOMISS/COMISD/UCOMISD) and the
 * conversions between the two formats and integers.
 *
 * Every operation computes on the software floating-point core (uam/fp.h) with
 * the SSE rules (uam_fp_sse): a NaN result is the first source's NaN, quieted
 * (the second's when only it is a NaN), an invalid operation gives the
 * negative default NaN (the "real indefinite"), tininess is detected after
 * rounding; MXCSR.RC picks the rounding mode and the core's flags become IE ZE
 * OE UE PE, ORed into MXCSR. MIN/MAX return the second source when either is a
 * NaN or both are zeros (IE on any NaN); an invalid conversion to an integer
 * gives the integer indefinite (the most negative integer) with IE alone.
 * CMPcc takes its predicate from imm8 bits 2:0 (bits 7:3 are ignored); LT,
 * LE, NLT and NLE signal on a quiet NaN. Unmasking an exception in MXCSR does not raise #XM: the result is
 * written as if it were masked. DE is set for a subnormal operand of the
 * arithmetic, compares and conversions between the formats unless a NaN
 * operand, an invalid operation or a division by zero in the same element
 * takes precedence. DAZ reads every subnormal source operand of a binary32
 * or binary64 instruction as a zero of its sign (and DE is then not set);
 * FTZ with the underflow exception masked (UM) returns a zero of the result's
 * sign, with UE and PE, for every result tiny after rounding; with UM clear it
 * does nothing. RCPPS/RCPSS are the correctly rounded 1 / x, RSQRTPS/RSQRTSS
 * the rounded reciprocal of the rounded square root, inside the
 * architecture's error bound; as it states, a subnormal operand is read as a
 * zero (an infinity results) and a tiny reciprocal is a zero of its sign,
 * whatever DAZ and FTZ, and they raise no flag. Integer arithmetic only: the
 * results and MXCSR bits are the same on every host.
 */
#include <string.h>

#include "uam/fp.h"

#include "x86.h"

bool x86_sse_fp(uam_cpu *cpu, uint64_t desc, uint64_t lin, uam_status *st);

/* An XMM value: two 64-bit halves; binary32 lane i is bits 32i+31..32i. */
typedef struct xv { uint64_t q[2]; } xv;

enum { MX_IE = 1u << 0, MX_DE = 1u << 1, MX_ZE = 1u << 2, MX_OE = 1u << 3, MX_UE = 1u << 4, MX_PE = 1u << 5, MX_DAZ = 1u << 6,
       MX_UM = 1u << 11, MX_FTZ = 1u << 15 };

static uint32_t lane32(const xv *v, unsigned i) { return (uint32_t)(v->q[i / 2] >> (32 * (i & 1))); }

static void set_lane32(xv *v, unsigned i, uint32_t x)
{
    const unsigned sh = 32 * (i & 1);
    v->q[i / 2] = (v->q[i / 2] & ~(UINT64_C(0xFFFFFFFF) << sh)) | (uint64_t)x << sh;
}

static xv get_x(uam_cpu *cpu, unsigned i)
{
    xv v;
    v.q[0] = uam_cpu_reg_read(cpu, X86_OFF_XMM(i), 64);
    v.q[1] = uam_cpu_reg_read(cpu, X86_OFF_XMM(i) + 8, 64);
    return v;
}

static void set_x(uam_cpu *cpu, unsigned i, const xv *v)
{
    uam_cpu_reg_write(cpu, X86_OFF_XMM(i), 64, v->q[0]);
    uam_cpu_reg_write(cpu, X86_OFF_XMM(i) + 8, 64, v->q[1]);
}

/* MXCSR as the guest reads it: the flags of the F ops (lifted SSE forms) folded in first,
 * so that what the helper ORs in, and what it reads, are on top of them. */
static uint32_t mxcsr(uam_cpu *cpu)
{
    uam_cpu_fp_fold(cpu);
    return (uint32_t)uam_cpu_reg_read(cpu, X86_OFF_MXCSR, 32);
}

/* MXCSR.RC (nearest, down, up, zero) -> the core's rounding mode. */
static const uint8_t rc_rm[4] = { UAM_FP_RNE, UAM_FP_RDN, UAM_FP_RUP, UAM_FP_RTZ };

/* The context of an instruction: MXCSR.RC's mode; DAZ reads every subnormal source
 * operand as a zero of its sign; FTZ, with underflow masked, makes a tiny result a zero
 * of its sign (with UE and PE). */
static uam_fp_ctx ctx_of(uint32_t mx)
{
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_sse, rc_rm[(mx >> 13) & 3]);
    c.daz = (mx & MX_DAZ) != 0;
    if ((mx & (MX_FTZ | MX_UM)) == (MX_FTZ | MX_UM))
        c.ftz = UAM_FP_FTZ_TINY;
    return c;
}

/* The MXCSR flags IE ZE OE UE PE of what the core raised. */
static uint32_t mx_of(uint32_t fl)
{
    return (fl & UAM_FP_INVALID ? MX_IE : 0) | (fl & UAM_FP_DIVZERO ? MX_ZE : 0)
         | (fl & UAM_FP_OVERFLOW ? MX_OE : 0) | (fl & UAM_FP_UNDERFLOW ? MX_UE : 0)
         | (fl & UAM_FP_INEXACT ? MX_PE : 0);
}

/* The MXCSR flags of one element's operation, from c's flags (then cleared): those of
 * mx_of, and DE when an operand was subnormal, DAZ is clear and nothing that takes
 * precedence over a denormal operand came first (Intel SDM vol. 1, 4.9.2): a NaN operand
 * (nan: the element's result is a NaN, or its compare unordered), another invalid
 * operation, a division by zero. */
static uint32_t elem(uam_fp_ctx *c, uint32_t mx, bool nan)
{
    uint32_t f = mx_of(c->flags);
    if ((c->flags & UAM_FP_DENORMAL) && !(mx & MX_DAZ) && !nan
        && !(c->flags & (UAM_FP_INVALID | UAM_FP_DIVZERO)))
        f |= MX_DE;
    c->flags = 0;
    return f;
}

/* ORs the flags f into MXCSR, if any. */
static void fp_end(uam_cpu *cpu, uint32_t mx, uint32_t f)
{
    if (f)
        uam_cpu_reg_write(cpu, X86_OFF_MXCSR, 32, mx | f);
}

/* ---- the F profile's fold, STMXCSR, LDMXCSR ------------------------------- */

void x86_fp_fold(uam_cpu *cpu)
{
    const uint32_t f = mx_of(cpu->fp.acc);
    cpu->fp.acc = cpu->fp.last = 0;
    if (f)
        uam_cpu_reg_write(cpu, X86_OFF_MXCSR, 32, uam_cpu_reg_read(cpu, X86_OFF_MXCSR, 32) | f);
}

uint64_t x86_h_stmxcsr(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)a; (void)b; (void)c; (void)st;
    return mxcsr(env);
}

/* The fold first, so that a flag the new value clears stays clear. */
uint64_t x86_h_ldmxcsr(void *env, uint64_t v, uint64_t b, uint64_t c, uam_status *st)
{
    uam_cpu *cpu = env;
    (void)b; (void)c; (void)st;
    uam_cpu_fp_fold(cpu);
    uam_cpu_reg_write(cpu, X86_OFF_MXCSR, 32, (uint32_t)v);
    x86_update_code_key(cpu);   /* the masks may have changed (X86_KEY_SSE_TRAP) */
    return 0;
}

/* The checks the helper makes before an SSE instruction (x86_sse_ops.c), for a block's
 * forms lifted to F ops: #UD under CR0.EM or without CR4.OSFXSR, #NM under CR0.TS. */
uint64_t x86_h_sse_check(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    uam_cpu *cpu = env;
    const x86_state *xs = x86_st(cpu);
    (void)a; (void)b; (void)c;
    if ((xs->cr0 & CR0_EM) || !(xs->cr4 & CR4_OSFXSR))
        *st = x86_raise(cpu, X86_EXC_UD, false, 0);
    else if (xs->cr0 & CR0_TS)
        *st = x86_raise(cpu, X86_EXC_NM, false, 0);
    return 0;
}

static bool is_nan(uam_fp_fmt f, uint64_t x)
{
    return f == UAM_FP_B32 ? (x & 0x7FFFFFFFu) > 0x7F800000u
                           : (x & ~(UINT64_C(1) << 63)) > UINT64_C(0x7FF0000000000000);
}

static uam_status load(uam_cpu *cpu, uint64_t desc, uint64_t lin, unsigned bytes, xv *s)
{
    memset(s, 0, sizeof(*s));
    if (!X86_SSE_MEM(desc)) {
        *s = get_x(cpu, X86_SSE_RM(desc));
        return UAM_OK;
    }
    for (unsigned i = 0; i < bytes; i += 8) {
        uint64_t v = 0;
        uam_status r = x86_lin_read(cpu, lin + i, bytes - i >= 8 ? 8 : bytes - i, &v, false);
        if (r != UAM_OK)
            return r;
        s->q[i / 8] = v;
    }
    return UAM_OK;
}

/* ---- element operations ------------------------------------------------- */

static const uam_fpv one = { 0x3F800000u, 0 };

/* RCPSS/RSQRTSS on a binary32 x: the correctly rounded 1 / x, the rounded reciprocal of
 * the rounded square root, in c's mode. The estimates raise no flag (the architecture
 * lists no exception for them); a subnormal operand is read as a zero and a tiny result
 * flushed to a zero of its sign whatever DAZ and FTZ (Intel SDM, RCPPS, RSQRTPS). */
static uint64_t estimate(const uam_fp_ctx *c, unsigned op, uam_fpv x)
{
    uam_fp_ctx e = *c;
    e.daz = 1;
    e.ftz = UAM_FP_FTZ_TINY;
    if (op == 0x52)
        x = uam_fp_sqrt(&e, UAM_FP_B32, UAM_FP_B32, x);
    return uam_fp_div(&e, UAM_FP_B32, UAM_FP_B32, one, x).m;
}

/* op (the 0F opcode) on the lane values a (first source) and b (second). */
static uint64_t arith(uam_fp_ctx *c, unsigned op, uam_fp_fmt f, uint64_t a, uint64_t b)
{
    const uam_fpv A = { a, 0 }, B = { b, 0 };
    switch (op) {
    case 0x51: return uam_fp_sqrt(c, f, f, B).m;
    case 0x52: case 0x53: return estimate(c, op, B);
    case 0x58: return uam_fp_add(c, f, f, A, B).m;
    case 0x59: return uam_fp_mul(c, f, f, A, B).m;
    case 0x5C: return uam_fp_sub(c, f, f, A, B).m;
    case 0x5D: return uam_fp_minmax(c, f, A, B, UAM_FP_MIN_X86).m;
    case 0x5E: return uam_fp_div(c, f, f, A, B).m;
    default:   return uam_fp_minmax(c, f, A, B, UAM_FP_MAX_X86).m;
    }
}

/* CMPcc predicate (EQ LT LE UNORD NEQ NLT NLE ORD by imm8 bits 2:0) from a compare's
 * outcome. */
static bool cmp_pred(unsigned p, int r)
{
    switch (p & 7) {
    case 0: return r == UAM_FP_EQ;
    case 1: return r == UAM_FP_LT;
    case 2: return r == UAM_FP_LT || r == UAM_FP_EQ;
    case 3: return r == UAM_FP_UN;
    case 4: return r != UAM_FP_EQ;
    case 5: return r != UAM_FP_LT;
    case 6: return r != UAM_FP_LT && r != UAM_FP_EQ;
    default: return r != UAM_FP_UN;
    }
}

/* Whether CMPcc's predicate (imm8 bits 2:0; bits 7:3 are ignored) signals on a quiet NaN:
 * LT, LE, NLT, NLE. */
static bool cmp_signals(unsigned imm)
{
    imm &= 7;
    return imm == 1 || imm == 2 || imm == 5 || imm == 6;
}

/* To an integer of `bits` bits, truncated (chop) or in c's mode; NaN, infinity and out of
 * range give the integer indefinite (the most negative integer) and IE. */
static uint64_t to_int(uam_fp_ctx *c, uam_fp_fmt f, uint64_t a, unsigned bits, bool chop)
{
    uam_fp_ctx t = *c;
    t.flags = 0;
    uint64_t v = uam_fp_to_int(&t, f, uam_fp_b64(a), bits, true, chop ? UAM_FP_RTZ : c->rm, 0);
    c->flags |= t.flags;
    if (t.flags & UAM_FP_INVALID)
        return UINT64_C(1) << (bits - 1);
    return v;
}

/* ---- the instructions ---------------------------------------------------- */

#define FAIL(r) do { *st = (r); return true; } while (0)

static void set_cmp_flags(uam_cpu *cpu, int r)
{
    uint32_t f = x86_get_rflags(cpu) & ~(uint32_t)(RFLAGS_CF | RFLAGS_PF | RFLAGS_ZF | RFLAGS_SF |
                                                   RFLAGS_OF | RFLAGS_AF);
    if (r == UAM_FP_UN)      f |= RFLAGS_ZF | RFLAGS_PF | RFLAGS_CF;
    else if (r == UAM_FP_LT) f |= RFLAGS_CF;
    else if (r == UAM_FP_EQ) f |= RFLAGS_ZF;
    x86_set_rflags(cpu, f);
}

bool x86_sse_fp(uam_cpu *cpu, uint64_t desc, uint64_t lin, uam_status *st)
{
    unsigned op = X86_SSE_OP(desc), pfx = X86_SSE_PFX(desc), reg = X86_SSE_REG(desc);
    unsigned imm = X86_SSE_IMM(desc);
    bool ps = pfx == X86_PFX_NONE, pd = pfx == X86_PFX_66;
    bool ss = pfx == X86_PFX_F3, sd = pfx == X86_PFX_F2;
    xv d = get_x(cpu, reg), s;
    uam_status r;

    switch (op) {
    case 0x51: case 0x58: case 0x59: case 0x5C: case 0x5D: case 0x5E: case 0x5F:
    case 0x52: case 0x53: {                  /* arithmetic */
        if ((op == 0x52 || op == 0x53) && (pd || sd))
            return false;
        unsigned bytes = ss ? 4 : sd ? 8 : 16;
        if ((r = load(cpu, desc, lin, bytes, &s)) != UAM_OK)
            FAIL(r);
        const uint32_t mx = mxcsr(cpu);
        uam_fp_ctx c = ctx_of(mx);
        uint32_t f = 0;
        if (ps || ss) {
            for (unsigned i = 0; i < (ss ? 1u : 4u); i++) {
                uint64_t v = arith(&c, op, UAM_FP_B32, lane32(&d, i), lane32(&s, i));
                f |= elem(&c, mx, is_nan(UAM_FP_B32, v));
                set_lane32(&d, i, (uint32_t)v);
            }
        } else {
            for (unsigned i = 0; i < (sd ? 1u : 2u); i++) {
                d.q[i] = arith(&c, op, UAM_FP_B64, d.q[i], s.q[i]);
                f |= elem(&c, mx, is_nan(UAM_FP_B64, d.q[i]));
            }
        }
        fp_end(cpu, mx, f);
        set_x(cpu, reg, &d);
        return true;
    }
    case 0xC2: {                             /* CMPccPS/PD/SS/SD */
        unsigned bytes = ss ? 4 : sd ? 8 : 16;
        if ((r = load(cpu, desc, lin, bytes, &s)) != UAM_OK)
            FAIL(r);
        const uint32_t mx = mxcsr(cpu);
        uam_fp_ctx c = ctx_of(mx);
        const bool sig = cmp_signals(imm);
        uint32_t f = 0;
        if (ps || ss) {
            for (unsigned i = 0; i < (ss ? 1u : 4u); i++) {
                int o = uam_fp_compare(&c, UAM_FP_B32, uam_fp_b32(lane32(&d, i)),
                                       uam_fp_b32(lane32(&s, i)), sig);
                f |= elem(&c, mx, o == UAM_FP_UN);
                set_lane32(&d, i, cmp_pred(imm, o) ? ~0u : 0);
            }
        } else {
            for (unsigned i = 0; i < (sd ? 1u : 2u); i++) {
                int o = uam_fp_compare(&c, UAM_FP_B64, uam_fp_b64(d.q[i]), uam_fp_b64(s.q[i]), sig);
                f |= elem(&c, mx, o == UAM_FP_UN);
                d.q[i] = cmp_pred(imm, o) ? ~UINT64_C(0) : 0;
            }
        }
        fp_end(cpu, mx, f);
        set_x(cpu, reg, &d);
        return true;
    }
    case 0x2E: case 0x2F: {                  /* (U)COMISS / (U)COMISD */
        if (!ps && !pd)
            return false;
        if ((r = load(cpu, desc, lin, ps ? 4 : 8, &s)) != UAM_OK)
            FAIL(r);
        const uint32_t mx = mxcsr(cpu);
        uam_fp_ctx c = ctx_of(mx);
        int o = ps ? uam_fp_compare(&c, UAM_FP_B32, uam_fp_b32(lane32(&d, 0)),
                                    uam_fp_b32(lane32(&s, 0)), op == 0x2F)
                   : uam_fp_compare(&c, UAM_FP_B64, uam_fp_b64(d.q[0]), uam_fp_b64(s.q[0]),
                                    op == 0x2F);
        fp_end(cpu, mx, elem(&c, mx, o == UAM_FP_UN));
        set_cmp_flags(cpu, o);
        return true;
    }
    case 0x5A: {                             /* CVTPS2PD CVTPD2PS CVTSS2SD CVTSD2SS */
        if ((r = load(cpu, desc, lin, ps ? 8 : ss ? 4 : sd ? 8 : 16, &s)) != UAM_OK)
            FAIL(r);
        const uint32_t mx = mxcsr(cpu);
        uam_fp_ctx c = ctx_of(mx);
        uint32_t f = 0;
        if (ps || ss) {                      /* to binary64: lanes 0 (and 1) */
            xv o = d;
            for (unsigned i = 0; i < (ss ? 1u : 2u); i++) {
                o.q[i] = uam_fp_convert(&c, UAM_FP_B64, UAM_FP_B32, uam_fp_b32(lane32(&s, i))).m;
                f |= elem(&c, mx, is_nan(UAM_FP_B64, o.q[i]));
            }
            d = o;
        } else {                             /* to binary32: CVTPD2PS clears the upper half */
            if (pd)
                d.q[0] = d.q[1] = 0;
            for (unsigned i = 0; i < (sd ? 1u : 2u); i++) {
                uint64_t v = uam_fp_convert(&c, UAM_FP_B32, UAM_FP_B64, uam_fp_b64(s.q[i])).m;
                f |= elem(&c, mx, is_nan(UAM_FP_B32, v));
                set_lane32(&d, i, (uint32_t)v);
            }
        }
        fp_end(cpu, mx, f);
        set_x(cpu, reg, &d);
        return true;
    }
    case 0x5B: {                             /* CVTDQ2PS CVTPS2DQ CVTTPS2DQ */
        if (sd)
            return false;
        if ((r = load(cpu, desc, lin, 16, &s)) != UAM_OK)
            FAIL(r);
        const uint32_t mx = mxcsr(cpu);
        uam_fp_ctx c = ctx_of(mx);
        for (unsigned i = 0; i < 4; i++) {
            if (ps)
                set_lane32(&d, i, (uint32_t)uam_fp_from_int(&c, UAM_FP_B32, lane32(&s, i), 32, true, 0).m);
            else
                set_lane32(&d, i, (uint32_t)to_int(&c, UAM_FP_B32, lane32(&s, i), 32, ss));
        }
        fp_end(cpu, mx, mx_of(c.flags));
        set_x(cpu, reg, &d);
        return true;
    }
    case 0xE6: {                             /* CVTTPD2DQ CVTPD2DQ CVTDQ2PD */
        if (ps)
            return false;
        if ((r = load(cpu, desc, lin, ss ? 8 : 16, &s)) != UAM_OK)
            FAIL(r);
        const uint32_t mx = mxcsr(cpu);
        uam_fp_ctx c = ctx_of(mx);
        xv o = { { 0, 0 } };
        if (ss) {
            o.q[0] = uam_fp_from_int(&c, UAM_FP_B64, lane32(&s, 0), 32, true, 0).m;
            o.q[1] = uam_fp_from_int(&c, UAM_FP_B64, lane32(&s, 1), 32, true, 0).m;
        } else {
            set_lane32(&o, 0, (uint32_t)to_int(&c, UAM_FP_B64, s.q[0], 32, pd));
            set_lane32(&o, 1, (uint32_t)to_int(&c, UAM_FP_B64, s.q[1], 32, pd));
        }
        fp_end(cpu, mx, mx_of(c.flags));
        set_x(cpu, reg, &o);
        return true;
    }
    case 0x2A: {                             /* CVTSI2SS / CVTSI2SD */
        if (!ss && !sd)
            return false;                    /* the MMX forms */
        unsigned w = X86_SSE_REXW(desc) ? 8 : 4;
        uint64_t v = 0;
        if (X86_SSE_MEM(desc)) {
            if ((r = x86_lin_read(cpu, lin, w, &v, false)) != UAM_OK)
                FAIL(r);
        } else {
            v = x86_gpr(cpu, X86_SSE_RM(desc));
        }
        const uint32_t mx = mxcsr(cpu);
        uam_fp_ctx c = ctx_of(mx);
        if (ss)
            set_lane32(&d, 0, (uint32_t)uam_fp_from_int(&c, UAM_FP_B32, v, w * 8, true, 0).m);
        else
            d.q[0] = uam_fp_from_int(&c, UAM_FP_B64, v, w * 8, true, 0).m;
        fp_end(cpu, mx, mx_of(c.flags));
        set_x(cpu, reg, &d);
        return true;
    }
    case 0x2C: case 0x2D: {                  /* CVT(T)SS2SI / CVT(T)SD2SI */
        if (!ss && !sd)
            return false;
        if ((r = load(cpu, desc, lin, ss ? 4 : 8, &s)) != UAM_OK)
            FAIL(r);
        unsigned bits = X86_SSE_REXW(desc) ? 64 : 32;
        const uint32_t mx = mxcsr(cpu);
        uam_fp_ctx c = ctx_of(mx);
        uint64_t v = ss ? to_int(&c, UAM_FP_B32, lane32(&s, 0), bits, op == 0x2C)
                        : to_int(&c, UAM_FP_B64, s.q[0], bits, op == 0x2C);
        fp_end(cpu, mx, mx_of(c.flags));
        x86_set_gpr(cpu, reg, bits == 64 ? v : (uint32_t)v);
        return true;
    }
    default:
        return false;
    }
}
