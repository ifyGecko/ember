/*
 * x86_sse.c - x86 lifter: SSE/SSE2 and the x87 subset firmware uses.
 *
 * The data moves and bitwise operations that compiled firmware runs in its
 * memory and structure copies are inlined as pairs of 64-bit GET/PUT/LD/ST.
 * The binary32 and binary64 arithmetic, compares and conversions are F ops
 * (the F profile, docs/uam-isa.md section 7.8), one per element, computing as
 * the X86_H_SSE helper does (x86_sse_fp.c; see "SSE float on F ops" below).
 * Every other SSE instruction (unpacks, shuffles, packed integer compares and
 * arithmetic, the reciprocal estimates, 0F38/0F3A) goes to the X86_H_SSE
 * helper with a descriptor of the decoded instruction. MMX forms (no mandatory
 * 66 prefix on an integer op) go to it too.
 */
#include "x86_lift.h"

static uam_ref xmm(xl *x, unsigned i, unsigned half)
{
    return uam_get(x->b, 64, X86_OFF_XMM(i) + 8u * half);
}

static void set_xmm(xl *x, unsigned i, unsigned half, uam_ref v)
{
    uam_put(x->b, 64, X86_OFF_XMM(i) + 8u * half, v, NONE);
}

static unsigned pfx(xl *x)
{
    if (x->in.last_rep == 0xF3) return X86_PFX_F3;
    if (x->in.last_rep == 0xF2) return X86_PFX_F2;
    return x->in.p66 ? X86_PFX_66 : X86_PFX_NONE;
}

/* SSE needs CR0.EM = 0 and CR4.OSFXSR; the helper checks those it can see. */
static lr sse_helper(xl *x)
{
    const x86_insn *in = &x->in;
    bool mem = in->mod != 3;
    uam_ref lin = mem ? x_rm(x).lin : x_imm(x, 0);
    uint64_t d = X86_SSE_DESC(in->op, in->map, pfx(x), in->reg & 15, in->rm & 15, mem,
                              in->rex_w, in->imm & 0xFF);
    x_helper(x, X86_H_SSE, x_imm(x, d), lin, NONE);
    return LR_CONT;
}

/* 128-bit load or copy into xmm[reg] */
static lr mov128_in(xl *x)
{
    uam_ref lo, hi;
    if (x->in.mod == 3) {
        lo = xmm(x, x->in.rm, 0);
        hi = xmm(x, x->in.rm, 1);
    } else {
        uam_ref lin = x_rm(x).lin;
        lo = x_ld(x, 64, lin);
        hi = x_ld(x, 64, x_bin(x, UAM_OP_ADD, 64, lin, x_imm(x, 8)));
    }
    set_xmm(x, x->in.reg, 0, lo);
    set_xmm(x, x->in.reg, 1, hi);
    return LR_CONT;
}

/* 128-bit store or copy from xmm[reg] */
static lr mov128_out(xl *x)
{
    uam_ref lo = xmm(x, x->in.reg, 0), hi = xmm(x, x->in.reg, 1);
    if (x->in.mod == 3) {
        set_xmm(x, x->in.rm, 0, lo);
        set_xmm(x, x->in.rm, 1, hi);
    } else {
        uam_ref lin = x_rm(x).lin;
        x_st(x, 64, lin, lo);
        x_st(x, 64, x_bin(x, UAM_OP_ADD, 64, lin, x_imm(x, 8)), hi);
    }
    return LR_CONT;
}

/* MOVSS/MOVSD (F3/F2 0F 10/11): scalar of w bits */
static lr movs_scalar(xl *x, unsigned w, bool store)
{
    if (store) {
        uam_ref v = x_trunc(x, w, 64, xmm(x, x->in.reg, 0));
        if (x->in.mod != 3) {
            x_st(x, w, x_rm(x).lin, v);
            return LR_CONT;
        }
        uam_put(x->b, w, X86_OFF_XMM(x->in.rm), v, NONE);
        return LR_CONT;
    }
    if (x->in.mod == 3) {   /* register form merges the low element only */
        uam_put(x->b, w, X86_OFF_XMM(x->in.reg), x_trunc(x, w, 64, xmm(x, x->in.rm, 0)), NONE);
        return LR_CONT;
    }
    uam_ref v = x_ld(x, w, x_rm(x).lin);   /* memory form zeroes the rest */
    set_xmm(x, x->in.reg, 0, x_zext(x, 64, w, v));
    set_xmm(x, x->in.reg, 1, x_imm(x, 0));
    return LR_CONT;
}

/* 64-bit half moves: MOVLPS/MOVHPS/MOVLPD/MOVHPD, MOVHLPS/MOVLHPS (0F 12/13/16/17) */
static lr mov_half(xl *x)
{
    unsigned op = x->in.op, half = (op >= 0x16) ? 1 : 0;
    if (op & 1) {   /* store */
        if (x->in.mod == 3)
            return x_ud(x);
        x_st(x, 64, x_rm(x).lin, xmm(x, x->in.reg, half));
        return LR_CONT;
    }
    uam_ref v = (x->in.mod == 3) ? xmm(x, x->in.rm, half ^ 1) : x_ld(x, 64, x_rm(x).lin);
    set_xmm(x, x->in.reg, half, v);
    return LR_CONT;
}

/* bitwise ops on 128 bits: kind 0 AND, 1 ANDN, 2 OR, 3 XOR */
static lr logic128(xl *x, unsigned kind)
{
    uam_ref s[2];
    if (x->in.mod == 3) {
        s[0] = xmm(x, x->in.rm, 0);
        s[1] = xmm(x, x->in.rm, 1);
    } else {
        uam_ref lin = x_rm(x).lin;
        s[0] = x_ld(x, 64, lin);
        s[1] = x_ld(x, 64, x_bin(x, UAM_OP_ADD, 64, lin, x_imm(x, 8)));
    }
    for (unsigned h = 0; h < 2; h++) {
        uam_ref d = xmm(x, x->in.reg, h), r;
        if (kind == 3 && x->in.mod == 3 && x->in.rm == x->in.reg) {
            r = x_imm(x, 0);   /* the xor-zero idiom */
        } else switch (kind) {
        case 0: r = x_bin(x, UAM_OP_AND, 64, d, s[h]); break;
        case 1: r = x_bin(x, UAM_OP_AND, 64, x_bin(x, UAM_OP_XOR, 64, d, x_imm(x, ~0ull)), s[h]); break;
        case 2: r = x_bin(x, UAM_OP_OR, 64, d, s[h]); break;
        default: r = x_bin(x, UAM_OP_XOR, 64, d, s[h]); break;
        }
        set_xmm(x, x->in.reg, h, r);
    }
    return LR_CONT;
}

/* MOVD/MOVQ between xmm and GPR/memory */
static lr movd_q(xl *x, unsigned p)
{
    unsigned op = x->in.op;
    unsigned w = x->in.rex_w ? 64 : 32;
    if (op == 0x6E && p == X86_PFX_66) {          /* xmm <- r/m32/64 */
        xop s = x_rm(x);
        set_xmm(x, x->in.reg, 0, x_zext(x, 64, w, x_rd(x, &s, w)));
        set_xmm(x, x->in.reg, 1, x_imm(x, 0));
        return LR_CONT;
    }
    if (op == 0x7E && p == X86_PFX_66) {          /* r/m32/64 <- xmm */
        xop d = x_rm(x);
        x_wr(x, &d, w, x_trunc(x, w, 64, xmm(x, x->in.reg, 0)));
        return LR_CONT;
    }
    if (op == 0x7E && p == X86_PFX_F3) {          /* MOVQ xmm, xmm/m64 */
        uam_ref v = (x->in.mod == 3) ? xmm(x, x->in.rm, 0) : x_ld(x, 64, x_rm(x).lin);
        set_xmm(x, x->in.reg, 0, v);
        set_xmm(x, x->in.reg, 1, x_imm(x, 0));
        return LR_CONT;
    }
    if (op == 0xD6 && p == X86_PFX_66) {          /* MOVQ xmm/m64, xmm */
        uam_ref v = xmm(x, x->in.reg, 0);
        if (x->in.mod != 3) {
            x_st(x, 64, x_rm(x).lin, v);
        } else {
            set_xmm(x, x->in.rm, 0, v);
            set_xmm(x, x->in.rm, 1, x_imm(x, 0));
        }
        return LR_CONT;
    }
    return sse_helper(x);
}

/* ---- SSE float on F ops ----------------------------------------------------------- */

/*
 * The float forms of the X86_H_SSE helper (x86_sse_fp.c) as F ops: one op per element on
 * the hart's SSE rule set (uam_fp_sse), with the environment of MXCSR (RC, FTZ while UM is
 * set, DAZ), so every result and flag is the helper's. The flags IE ZE OE UE PE go to the
 * hart's accumulator and reach MXCSR at the fold (x86_fp_fold). DE does not: the helper's
 * DE has precedence rules per element that the accumulated flags cannot carry (a NaN
 * result or an unordered compare, an invalid operation, a division by zero in the same
 * element take it away; DAZ and the integer conversions never raise it), so it is
 * computed here from the operands and the result and ORed into MXCSR at once.
 *
 * The first float instruction of a block checks that SSE may run (X86_H_SSE_CHECK: #UD
 * under CR0.EM or without CR4.OSFXSR, #NM under CR0.TS, as the helper) and computes what
 * the block's float instructions share: the environment, DAZ, MXCSR with DE. An
 * instruction that emits another helper or a SYSWR makes the next one do it again.
 *
 * While MXCSR unmasks an exception (the code key's X86_KEY_SSE_TRAP), every float form
 * stays on the helper.
 */

enum { FK_ADD, FK_SUB, FK_MUL, FK_DIV, FK_SQRT, FK_MIN, FK_MAX };

static const uint64_t f_abs[2]  = { 0x7FFFFFFFu, UINT64_C(0x7FFFFFFFFFFFFFFF) };
static const uint64_t f_sign[2] = { 0x80000000u, UINT64_C(0x8000000000000000) };
static const uint64_t f_inf[2]  = { 0x7F800000u, UINT64_C(0x7FF0000000000000) };
static const uint64_t f_minn[2] = { 0x00800000u, UINT64_C(0x0010000000000000) };   /* smallest normal */

static uam_ref b1(xl *x, uam_opcode op, uam_ref a, uam_ref b) { return x_bin(x, op, 1, a, b); }

/* The block's shared values (see above): emitted by its first float instruction. */
static void f_begin(xl *x)
{
    if (x->fp_ready)
        return;
    x_helper(x, X86_H_SSE_CHECK, NONE, NONE, NONE);
    uam_ref mx = uam_get(x->b, 32, X86_OFF_MXCSR);
    /* rm: RC nearest, down, up, zero -> UAM_FP_RNE 0, RDN 3, RUP 2, RTZ 1, that is -RC & 3;
     * ftz (bit 3, UAM_FP_FTZ_TINY): FTZ (bit 15) and UM (bit 11); daz (bit 5): DAZ (bit 6) */
    _Static_assert(UAM_F_ENV(0, UAM_FP_FTZ_TINY, 1, 0) == 0x28u, "env layout");
    _Static_assert(UAM_FP_RDN == 3 && UAM_FP_RUP == 2 && UAM_FP_RTZ == 1, "rounding modes");
    uam_ref rm = x_bin(x, UAM_OP_AND, 32,
                       x_bin(x, UAM_OP_SUB, 32, x_imm(x, 0), x_bin(x, UAM_OP_LSHR, 32, mx, x_imm(x, 13))),
                       x_imm(x, 3));
    uam_ref ftz = x_bin(x, UAM_OP_AND, 32,
                        x_bin(x, UAM_OP_AND, 32, x_bin(x, UAM_OP_LSHR, 32, mx, x_imm(x, 12)),
                              x_bin(x, UAM_OP_LSHR, 32, mx, x_imm(x, 8))),
                        x_imm(x, 8));
    uam_ref daz = x_bin(x, UAM_OP_AND, 32, x_bin(x, UAM_OP_LSHR, 32, mx, x_imm(x, 1)), x_imm(x, 0x20));
    x->fp_env = x_bin(x, UAM_OP_OR, 32, x_bin(x, UAM_OP_OR, 32, rm, ftz), daz);
    x->fp_daz = x_bin(x, UAM_OP_NE, 32, daz, x_imm(x, 0));
    for (unsigned i = 0; i < 2; i++)
        x->fp_dm[i] = uam_select(x->b, i ? 64 : 32, x->fp_daz, x_imm(x, 0), x_imm(x, f_abs[i]));
    x->fp_mxde = x_bin(x, UAM_OP_OR, 32, mx, x_imm(x, 2));   /* MXCSR.DE */
    x->fp_ready = true;
}

/* Is the w-bit value v subnormal (and DAZ clear)? */
static uam_ref f_sub(xl *x, unsigned w, uam_ref v)
{
    const unsigned i = w == 64;
    uam_ref m = x_bin(x, UAM_OP_AND, w, v, x->fp_dm[i]);
    return x_bin(x, UAM_OP_ULT, w, x_bin(x, UAM_OP_SUB, w, m, x_imm(x, 1)), x_imm(x, f_minn[i] - 1));
}

/* Is the w-bit value v subnormal, whatever DAZ? */
static uam_ref f_rawsub(xl *x, unsigned w, uam_ref v)
{
    const unsigned i = w == 64;
    uam_ref m = x_bin(x, UAM_OP_AND, w, v, x_imm(x, f_abs[i]));
    return x_bin(x, UAM_OP_ULT, w, x_bin(x, UAM_OP_SUB, w, m, x_imm(x, 1)), x_imm(x, f_minn[i] - 1));
}

/* Is the w-bit value v not a NaN? */
static uam_ref f_notnan(xl *x, unsigned w, uam_ref v)
{
    const unsigned i = w == 64;
    return x_bin(x, UAM_OP_ULE, w, x_bin(x, UAM_OP_AND, w, v, x_imm(x, f_abs[i])), x_imm(x, f_inf[i]));
}

/* *de |= d */
static void f_de(xl *x, uam_ref *de, uam_ref d)
{
    *de = (*de == NONE) ? d : b1(x, UAM_OP_OR, *de, d);
}

/* After an instruction's results: MXCSR.DE if an element raised it. */
static void f_end(xl *x, uam_ref de)
{
    if (de != NONE)
        uam_put(x->b, 32, X86_OFF_MXCSR, x->fp_mxde, de);
}

/* One element of the arithmetic k on the w-bit values a (first source) and b (second). */
static uam_ref f_arith(xl *x, unsigned k, unsigned w, uam_ref a, uam_ref b, uam_ref *de)
{
    static const uam_opcode fop[] = { [FK_ADD] = UAM_OP_FADD, [FK_SUB] = UAM_OP_FSUB,
                                      [FK_MUL] = UAM_OP_FMUL, [FK_DIV] = UAM_OP_FDIV };
    const unsigned i = w == 64;
    if (k == FK_SQRT) {
        uam_ref r = uam_fop(x->b, UAM_OP_FSQRT, w, 0, b, NONE, x->fp_env);
        f_de(x, de, b1(x, UAM_OP_AND, f_sub(x, w, b), f_notnan(x, w, r)));
        return r;
    }
    uam_ref sub = b1(x, UAM_OP_OR, f_sub(x, w, a), f_sub(x, w, b));
    if (k == FK_MIN || k == FK_MAX) {
        /* The first source if it is below (above) the second; the second on a NaN (IE,
         * any NaN: a signalling compare) or two zeros; read as DAZ reads it but on a NaN. */
        uam_ref o = uam_fop(x->b, UAM_OP_FCMP, w, UAM_F_SIGNALLING, a, b, x->fp_env);
        uam_ref take = x_bin(x, UAM_OP_EQ, 8, o, x_imm(x, k == FK_MIN ? UAM_FP_LT : UAM_FP_GT));
        uam_ref ord = x_bin(x, UAM_OP_NE, 8, o, x_imm(x, UAM_FP_UN));
        uam_ref r = uam_select(x->b, w, take, a, b);
        uam_ref flush = b1(x, UAM_OP_AND, b1(x, UAM_OP_AND, x->fp_daz, ord), f_rawsub(x, w, r));
        f_de(x, de, b1(x, UAM_OP_AND, sub, ord));
        return uam_select(x->b, w, flush, x_bin(x, UAM_OP_AND, w, r, x_imm(x, f_sign[i])), r);
    }
    uam_ref r = uam_fop(x->b, fop[k], w, 0, a, b, x->fp_env);
    uam_ref d = b1(x, UAM_OP_AND, sub, f_notnan(x, w, r));
    if (k == FK_DIV)   /* a subnormal over a zero divides by zero: no DE */
        d = b1(x, UAM_OP_AND, d, x_bin(x, UAM_OP_NE, w, x_bin(x, UAM_OP_AND, w, b, x_imm(x, f_abs[i])),
                                       x_imm(x, 0)));
    f_de(x, de, d);
    return r;
}

/* The source operand of a float form: `bytes` (4, 8 or 16) from memory, or the register's
 * low 32 or 64 bits, or both halves. q[1] is NONE below 16 bytes. */
typedef struct fsrc { uam_ref q[2]; } fsrc;

static fsrc f_src(xl *x, unsigned bytes)
{
    fsrc s = { { NONE, NONE } };
    const unsigned w = bytes == 4 ? 32 : 64;
    if (x->in.mod == 3) {
        s.q[0] = uam_get(x->b, w, X86_OFF_XMM(x->in.rm));
        if (bytes == 16)
            s.q[1] = uam_get(x->b, 64, X86_OFF_XMM(x->in.rm) + 8);
        return s;
    }
    uam_ref lin = x_rm(x).lin;
    s.q[0] = x_ld(x, w, lin);
    if (bytes == 16)
        s.q[1] = x_ld(x, 64, x_bin(x, UAM_OP_ADD, 64, lin, x_imm(x, 8)));
    return s;
}

/* binary32 lane i (0 or 1) of the 64-bit value q, and two lanes back into one */
static uam_ref lane(xl *x, uam_ref q, unsigned i)
{
    return x_trunc(x, 32, 64, i ? x_bin(x, UAM_OP_LSHR, 64, q, x_imm(x, 32)) : q);
}

static uam_ref lanes(xl *x, uam_ref l0, uam_ref l1)
{
    return x_bin(x, UAM_OP_OR, 64, x_zext(x, 64, 32, l0),
                 x_bin(x, UAM_OP_SHL, 64, x_zext(x, 64, 32, l1), x_imm(x, 32)));
}

/* ADD SUB MUL DIV SQRT MIN MAX in PS SS PD SD (0F 51 58 59 5C 5D 5E 5F) */
static lr f_arith_form(xl *x, unsigned k, unsigned p)
{
    const bool scalar = p == X86_PFX_F3 || p == X86_PFX_F2;
    const unsigned w = (p == X86_PFX_NONE || p == X86_PFX_F3) ? 32 : 64;
    const unsigned reg = x->in.reg;
    f_begin(x);
    fsrc s = f_src(x, scalar ? w / 8 : 16);
    uam_ref de = NONE;
    if (scalar) {
        uam_ref d = uam_get(x->b, w, X86_OFF_XMM(reg));
        uam_ref r = f_arith(x, k, w, d, s.q[0], &de);
        uam_put(x->b, w, X86_OFF_XMM(reg), r, NONE);
        f_end(x, de);
        return LR_CONT;
    }
    uam_ref r[2];
    for (unsigned h = 0; h < 2; h++) {
        uam_ref d = xmm(x, reg, h);
        if (w == 64) {
            r[h] = f_arith(x, k, 64, d, s.q[h], &de);
        } else {
            uam_ref l0 = f_arith(x, k, 32, lane(x, d, 0), lane(x, s.q[h], 0), &de);
            uam_ref l1 = f_arith(x, k, 32, lane(x, d, 1), lane(x, s.q[h], 1), &de);
            r[h] = lanes(x, l0, l1);
        }
    }
    set_xmm(x, reg, 0, r[0]);
    set_xmm(x, reg, 1, r[1]);
    f_end(x, de);
    return LR_CONT;
}

/* CMPccPS/PD/SS/SD (0F C2): imm8 bits 2:0 pick EQ LT LE UNORD NEQ NLT NLE ORD (bits 7:3 are
 * ignored); LT, LE, NLT and NLE signal on a quiet NaN. An element is all ones or zero. */
static uam_ref f_cmp_elem(xl *x, unsigned w, uam_ref a, uam_ref b, unsigned imm, uam_ref *de)
{
    const unsigned pr = imm & 7;
    const bool sig = pr == 1 || pr == 2 || pr == 5 || pr == 6;
    uam_ref o = uam_fop(x->b, UAM_OP_FCMP, w, sig ? UAM_F_SIGNALLING : 0, a, b, x->fp_env);
    uam_ref ord = x_bin(x, UAM_OP_NE, 8, o, x_imm(x, UAM_FP_UN));
    f_de(x, de, b1(x, UAM_OP_AND, b1(x, UAM_OP_OR, f_sub(x, w, a), f_sub(x, w, b)), ord));
    uam_ref t;
    switch (pr) {
    case 0:  t = x_bin(x, UAM_OP_EQ, 8, o, x_imm(x, UAM_FP_EQ)); break;
    case 1:  t = x_bin(x, UAM_OP_EQ, 8, o, x_imm(x, UAM_FP_LT)); break;
    case 2:  t = x_bin(x, UAM_OP_ULE, 8, o, x_imm(x, UAM_FP_EQ)); break;     /* LT or EQ */
    case 3:  t = x_bin(x, UAM_OP_EQ, 8, o, x_imm(x, UAM_FP_UN)); break;
    case 4:  t = x_bin(x, UAM_OP_NE, 8, o, x_imm(x, UAM_FP_EQ)); break;
    case 5:  t = x_bin(x, UAM_OP_NE, 8, o, x_imm(x, UAM_FP_LT)); break;
    case 6:  t = x_bin(x, UAM_OP_ULT, 8, x_imm(x, UAM_FP_EQ), o); break;     /* GT or UN */
    default: t = ord; break;
    }
    return x_sext(x, w, 1, t);
}

static lr f_cmp_form(xl *x, unsigned p)
{
    _Static_assert(UAM_FP_LT == 0 && UAM_FP_EQ == 1 && UAM_FP_GT == 2 && UAM_FP_UN == 3,
                   "FCMP outcomes");
    const bool scalar = p == X86_PFX_F3 || p == X86_PFX_F2;
    const unsigned w = (p == X86_PFX_NONE || p == X86_PFX_F3) ? 32 : 64;
    const unsigned reg = x->in.reg, imm = (unsigned)x->in.imm & 0xFF;
    f_begin(x);
    fsrc s = f_src(x, scalar ? w / 8 : 16);
    uam_ref de = NONE;
    if (scalar) {
        uam_ref d = uam_get(x->b, w, X86_OFF_XMM(reg));
        uam_put(x->b, w, X86_OFF_XMM(reg), f_cmp_elem(x, w, d, s.q[0], imm, &de), NONE);
        f_end(x, de);
        return LR_CONT;
    }
    uam_ref r[2];
    for (unsigned h = 0; h < 2; h++) {
        uam_ref d = xmm(x, reg, h);
        if (w == 64) {
            r[h] = f_cmp_elem(x, 64, d, s.q[h], imm, &de);
        } else {
            uam_ref l0 = f_cmp_elem(x, 32, lane(x, d, 0), lane(x, s.q[h], 0), imm, &de);
            uam_ref l1 = f_cmp_elem(x, 32, lane(x, d, 1), lane(x, s.q[h], 1), imm, &de);
            r[h] = lanes(x, l0, l1);
        }
    }
    set_xmm(x, reg, 0, r[0]);
    set_xmm(x, reg, 1, r[1]);
    f_end(x, de);
    return LR_CONT;
}

/* (U)COMISS / (U)COMISD (0F 2E 2F, no prefix or 66): unordered ZF PF CF, less CF, equal ZF,
 * greater none; OF SF AF cleared. COMIS signals on a quiet NaN. */
static lr f_comis_form(xl *x, unsigned p)
{
    const unsigned w = p == X86_PFX_NONE ? 32 : 64;
    f_begin(x);
    fsrc s = f_src(x, w / 8);
    uam_ref a = uam_get(x->b, w, X86_OFF_XMM(x->in.reg));
    uam_ref o = uam_fop(x->b, UAM_OP_FCMP, w, x->in.op == 0x2F ? UAM_F_SIGNALLING : 0, a, s.q[0],
                        x->fp_env);
    uam_ref un = x_bin(x, UAM_OP_EQ, 8, o, x_imm(x, UAM_FP_UN));
    uam_ref de = b1(x, UAM_OP_AND, b1(x, UAM_OP_OR, f_sub(x, w, a), f_sub(x, w, s.q[0])),
                    x_bin(x, UAM_OP_NE, 8, o, x_imm(x, UAM_FP_UN)));
    x_setflag(x, X86_F_ZF, x_trunc(x, 1, 8, o));   /* EQ 1, UN 3 */
    x_setflag(x, X86_F_PF, un);
    x_setflag(x, X86_F_CF, b1(x, UAM_OP_OR, un, x_bin(x, UAM_OP_EQ, 8, o, x_imm(x, UAM_FP_LT))));
    x_setflag(x, X86_F_OF, x_imm(x, 0));
    x_setflag(x, X86_F_SF, x_imm(x, 0));
    x_setflag(x, X86_F_AF, x_imm(x, 0));
    f_end(x, de);
    return LR_CONT;
}

/* CVTPS2PD CVTPD2PS CVTSS2SD CVTSD2SS (0F 5A: no prefix, 66, F3, F2). DE for a subnormal
 * source (its result is no NaN). CVTPD2PS clears the upper half. */
static lr f_cvt_fmt_form(xl *x, unsigned p)
{
    const unsigned reg = x->in.reg;
    const bool from32 = p == X86_PFX_NONE || p == X86_PFX_F3;
    const unsigned n = (p == X86_PFX_F3 || p == X86_PFX_F2) ? 1 : 2;   /* elements */
    f_begin(x);
    fsrc s = f_src(x, p == X86_PFX_F3 ? 4 : p == X86_PFX_66 ? 16 : 8);
    uam_ref de = NONE, r[2];
    for (unsigned i = 0; i < n; i++) {
        uam_ref a = from32 ? (n == 1 ? s.q[0] : lane(x, s.q[0], i)) : s.q[i];
        r[i] = uam_fop(x->b, UAM_OP_FCVT, from32 ? 32 : 64, 0, a, NONE, x->fp_env);
        f_de(x, &de, f_sub(x, from32 ? 32 : 64, a));
    }
    if (from32) {                       /* binary64 results: q0 (and q1) */
        set_xmm(x, reg, 0, r[0]);
        if (n == 2)
            set_xmm(x, reg, 1, r[1]);
    } else if (n == 1) {                /* CVTSD2SS: lane 0, the rest kept */
        uam_put(x->b, 32, X86_OFF_XMM(reg), r[0], NONE);
    } else {                            /* CVTPD2PS: lanes 0 and 1, the upper half zero */
        set_xmm(x, reg, 0, lanes(x, r[0], r[1]));
        set_xmm(x, reg, 1, x_imm(x, 0));
    }
    f_end(x, de);
    return LR_CONT;
}

/* To a 32-bit integer from the element a of width w: in the mode or truncated; NaN,
 * infinity and out of range give the integer indefinite 0x80000000 (IE). */
static uam_ref f_toi32(xl *x, unsigned w, uam_ref a, bool chop)
{
    return uam_fop(x->b, UAM_OP_FTOI, w, UAM_F_SIGNED | UAM_F_INVCONST | (chop ? UAM_F_TRUNC : 0),
                   a, x_imm(x, 0x80000000u), x->fp_env);
}

/* From the signed 32-bit integer a to the format of width w. */
static uam_ref f_fromi32(xl *x, unsigned w, uam_ref a)
{
    return uam_fop(x->b, UAM_OP_FFROMI, w, UAM_F_SIGNED, a, NONE, x->fp_env);
}

/* CVTDQ2PS CVTPS2DQ CVTTPS2DQ (0F 5B: no prefix, 66, F3): four lanes. No DE. */
static lr f_cvt_dq_ps_form(xl *x, unsigned p)
{
    const unsigned reg = x->in.reg;
    f_begin(x);
    fsrc s = f_src(x, 16);
    uam_ref r[2];
    for (unsigned h = 0; h < 2; h++) {
        uam_ref l[2];
        for (unsigned i = 0; i < 2; i++) {
            uam_ref a = lane(x, s.q[h], i);
            l[i] = p == X86_PFX_NONE ? f_fromi32(x, 32, a) : f_toi32(x, 32, a, p == X86_PFX_F3);
        }
        r[h] = lanes(x, l[0], l[1]);
    }
    set_xmm(x, reg, 0, r[0]);
    set_xmm(x, reg, 1, r[1]);
    return LR_CONT;
}

/* CVTTPD2DQ CVTPD2DQ CVTDQ2PD (0F E6: 66, F2, F3): two elements; the integer results in
 * lanes 0 and 1 with the upper half zero. No DE. */
static lr f_cvt_dq_pd_form(xl *x, unsigned p)
{
    const unsigned reg = x->in.reg;
    f_begin(x);
    fsrc s = f_src(x, p == X86_PFX_F3 ? 8 : 16);
    if (p == X86_PFX_F3) {              /* CVTDQ2PD */
        uam_ref r0 = f_fromi32(x, 64, lane(x, s.q[0], 0));
        uam_ref r1 = f_fromi32(x, 64, lane(x, s.q[0], 1));
        set_xmm(x, reg, 0, r0);
        set_xmm(x, reg, 1, r1);
        return LR_CONT;
    }
    uam_ref l0 = f_toi32(x, 64, s.q[0], p == X86_PFX_66);
    uam_ref l1 = f_toi32(x, 64, s.q[1], p == X86_PFX_66);
    set_xmm(x, reg, 0, lanes(x, l0, l1));
    set_xmm(x, reg, 1, x_imm(x, 0));
    return LR_CONT;
}

/* CVTSI2SS / CVTSI2SD (F3/F2 0F 2A): from a 32-bit (64 with REX.W) integer register or
 * memory operand into the low element. No DE. */
static lr f_cvt_si_form(xl *x, unsigned p)
{
    const unsigned w = p == X86_PFX_F3 ? 32 : 64, iw = x->in.rex_w ? 64 : 32;
    f_begin(x);
    xop o = x_rm(x);
    uam_ref v = x_rd(x, &o, iw);
    uam_ref r = uam_fop(x->b, UAM_OP_FFROMI, w, UAM_F_SIGNED | (iw == 64 ? UAM_F_I64 : 0), v, NONE,
                        x->fp_env);
    uam_put(x->b, w, X86_OFF_XMM(x->in.reg), r, NONE);
    return LR_CONT;
}

/* CVT(T)SS2SI / CVT(T)SD2SI (F3/F2 0F 2C 2D): to a 32-bit (64 with REX.W) register, the
 * integer indefinite on an invalid conversion. No DE. */
static lr f_cvt_tosi_form(xl *x, unsigned p)
{
    const unsigned w = p == X86_PFX_F3 ? 32 : 64, iw = x->in.rex_w ? 64 : 32;
    f_begin(x);
    fsrc s = f_src(x, w / 8);
    uint32_t aux = UAM_F_SIGNED | UAM_F_INVCONST | (x->in.op == 0x2C ? UAM_F_TRUNC : 0)
                 | (iw == 64 ? UAM_F_I64 : 0);
    uam_ref r = uam_fop(x->b, UAM_OP_FTOI, w, aux, s.q[0], x_imm(x, UINT64_C(1) << (iw - 1)),
                        x->fp_env);
    x_setreg(x, x->in.reg, iw, r);
    return LR_CONT;
}

/* A float form lifted to F ops, or false: the helper's. */
static bool sse_float(xl *x, unsigned p, lr *res)
{
    if (x->lc->cpu->code_key & X86_KEY_SSE_TRAP)
        return false;
    switch (x->in.op) {
    case 0x51: *res = f_arith_form(x, FK_SQRT, p); return true;
    case 0x58: *res = f_arith_form(x, FK_ADD, p); return true;
    case 0x59: *res = f_arith_form(x, FK_MUL, p); return true;
    case 0x5C: *res = f_arith_form(x, FK_SUB, p); return true;
    case 0x5D: *res = f_arith_form(x, FK_MIN, p); return true;
    case 0x5E: *res = f_arith_form(x, FK_DIV, p); return true;
    case 0x5F: *res = f_arith_form(x, FK_MAX, p); return true;
    case 0xC2: *res = f_cmp_form(x, p); return true;
    case 0x2E: case 0x2F:
        if (p != X86_PFX_NONE && p != X86_PFX_66)
            return false;
        *res = f_comis_form(x, p);
        return true;
    case 0x5A: *res = f_cvt_fmt_form(x, p); return true;
    case 0x5B:
        if (p == X86_PFX_F2)
            return false;
        *res = f_cvt_dq_ps_form(x, p);
        return true;
    case 0xE6:
        if (p == X86_PFX_NONE)
            return false;
        *res = f_cvt_dq_pd_form(x, p);
        return true;
    case 0x2A:
        if (p != X86_PFX_F3 && p != X86_PFX_F2)
            return false;   /* the MMX forms */
        *res = f_cvt_si_form(x, p);
        return true;
    case 0x2C: case 0x2D:
        if (p != X86_PFX_F3 && p != X86_PFX_F2)
            return false;
        *res = f_cvt_tosi_form(x, p);
        return true;
    }
    return false;
}

lr x_lift_sse(xl *x)
{
    unsigned p = pfx(x);
    if (x->in.map != X86_MAP_0F)
        return sse_helper(x);
    lr fr;
    if (sse_float(x, p, &fr))
        return fr;
    switch (x->in.op) {
    case 0x10: case 0x11:
        if (p == X86_PFX_F3) return movs_scalar(x, 32, x->in.op & 1);
        if (p == X86_PFX_F2) return movs_scalar(x, 64, x->in.op & 1);
        return (x->in.op & 1) ? mov128_out(x) : mov128_in(x);
    case 0x12: case 0x13: case 0x16: case 0x17:
        if (p == X86_PFX_NONE || p == X86_PFX_66) return mov_half(x);
        break;
    case 0x28: case 0x29:
        if (p == X86_PFX_NONE || p == X86_PFX_66) return (x->in.op & 1) ? mov128_out(x) : mov128_in(x);
        break;
    case 0x2B:
        if ((p == X86_PFX_NONE || p == X86_PFX_66) && x->in.mod != 3) return mov128_out(x);
        break;
    case 0x54: case 0x55: case 0x56: case 0x57:
        if (p == X86_PFX_NONE || p == X86_PFX_66) return logic128(x, x->in.op - 0x54);
        break;
    case 0x6F:
        if (p == X86_PFX_66 || p == X86_PFX_F3) return mov128_in(x);
        break;
    case 0x7F:
        if (p == X86_PFX_66 || p == X86_PFX_F3) return mov128_out(x);
        break;
    case 0xE7:
        if (p == X86_PFX_66 && x->in.mod != 3) return mov128_out(x);
        break;
    case 0x6E: case 0x7E: case 0xD6:
        return movd_q(x, p);
    case 0xDB: if (p == X86_PFX_66) return logic128(x, 0); break;
    case 0xDF: if (p == X86_PFX_66) return logic128(x, 1); break;
    case 0xEB: if (p == X86_PFX_66) return logic128(x, 2); break;
    case 0xEF: if (p == X86_PFX_66) return logic128(x, 3); break;
    }
    return sse_helper(x);
}

/* x87: FWAIT is a no-op; the rest is the helper's (FNINIT, FNSTSW, FNSTCW, FLDCW, ...). */
lr x_lift_x87(xl *x)
{
    if (x->in.op == 0x9B)
        return LR_CONT;
    bool mem = x->in.mod != 3;
    uam_ref lin = mem ? x_rm(x).lin : x_imm(x, 0);
    x_helper(x, X86_H_X87, x_imm(x, X86_X87_DESC(x->in.op, x->in.modrm, mem)), lin, NONE);
    return LR_CONT;
}
