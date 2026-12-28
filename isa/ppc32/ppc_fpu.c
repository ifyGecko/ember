/*
 * ppc_fpu.c - The PowerPC floating-point unit: arithmetic, multiply-add,
 * rounding to single, conversions to and from integer, compares, estimates, fsel, and the
 * FPSCR instructions, with the FPSCR's exception, status and result-class bits.
 *
 * Arithmetic, conversions and compares compute on the software floating-point core
 * (uam/fp.h) with the PowerPC rules (uam_fp_ppc): NaN propagation (frA, then frB, then
 * frC, quieted; the default NaN is 0x7FF8000000000000), inf * 0 in a multiply-add invalid
 * whatever the addend, tininess detected before rounding. A single-precision result is
 * the binary64 operands' exact result rounded once to binary32, multiply-add included,
 * and kept in its register as the binary64 of the same value. FPSCR[RN] picks the core's
 * rounding mode; the core's flags become the specific exception bits, FR (fraction
 * rounded up), FI (inexact) and UX (tiny, and inexact or UE set). The estimates are the
 * correctly rounded binary32 reciprocal (fres), and the rounded reciprocal of the rounded
 * square root (frsqrte). Integer arithmetic only: the results and FPSCR bits are the same
 * on every host.
 *
 * An enabled exception (FPSCR[FEX]) with MSR[FE0,FE1] != 0 takes the program
 * exception precisely (the imprecise modes are allowed to be precise); with VE or
 * ZE set the target register is left unchanged. With OE (UE) set, an overflowing
 * (tiny) result is delivered with its exponent adjusted: multiplied by 2^-1536
 * (2^1536) for a binary64 result, 2^-192 (2^192) for a binary32 one, then rounded
 * (the core's `wrap`). Not modelled: the non-IEEE mode (NI).
 */
#include "uam/fp.h"

#include "ppc.h"

/* FPSCR bits. */
#define FX     0x80000000u
#define FEX    0x40000000u
#define VX     0x20000000u
#define OX     0x10000000u
#define UX     0x08000000u
#define ZX     0x04000000u
#define XX     0x02000000u
#define VXSNAN 0x01000000u
#define VXISI  0x00800000u
#define VXIDI  0x00400000u
#define VXZDZ  0x00200000u
#define VXIMZ  0x00100000u
#define VXVC   0x00080000u
#define FR     0x00040000u
#define FI     0x00020000u
#define FPRF_SHIFT 12
#define FPRF   (0x1Fu << FPRF_SHIFT)
#define FPCC   (0xFu << FPRF_SHIFT)
#define VXSOFT 0x00000400u
#define VXSQRT 0x00000200u
#define VXCVI  0x00000100u
#define VE     0x00000080u
#define OE     0x00000040u
#define UE     0x00000020u
#define ZE     0x00000010u
#define XE     0x00000008u

#define VX_ALL (VXSNAN | VXISI | VXIDI | VXZDZ | VXIMZ | VXVC | VXSOFT | VXSQRT | VXCVI)
#define EXC_ALL (OX | UX | ZX | XX | VX_ALL)   /* bits whose 0 -> 1 change sets FX */

#define D_SIGN  (UINT64_C(1) << 63)
#define D_QUIET (UINT64_C(1) << 51)
#define D_EXP   UINT64_C(0x7FF0000000000000)
#define D_FRAC  UINT64_C(0x000FFFFFFFFFFFFF)
#define D_ONE   UINT64_C(0x3FF0000000000000)

static bool is_nan(uint64_t u)  { return (u & D_EXP) == D_EXP && (u & D_FRAC); }
static bool is_inf(uint64_t u)  { return (u & ~D_SIGN) == D_EXP; }
static bool is_zero(uint64_t u) { return !(u & ~D_SIGN); }

/* ---- binary32 <-> binary64, as lfs and stfs move them ------------------- */

uint64_t ppc_sp_to_dp(uint32_t s)
{
    uint64_t sign = (uint64_t)(s >> 31) << 63;
    uint32_t e = (s >> 23) & 0xFF, f = s & 0x7FFFFF;
    if (e == 0xFF)                       /* infinity or NaN, payload kept (SNaN stays SNaN) */
        return sign | D_EXP | ((uint64_t)f << 29);
    if (e)
        return sign | ((uint64_t)(e - 127 + 1023) << 52) | ((uint64_t)f << 29);
    if (!f)
        return sign;
    int ex = -126;                       /* denormal: normalise */
    while (!(f & 0x800000)) {
        f <<= 1;
        ex--;
    }
    return sign | ((uint64_t)(ex + 1023) << 52) | ((uint64_t)(f & 0x7FFFFF) << 29);
}

uint32_t ppc_dp_to_sp(uint64_t d)
{
    unsigned e = (unsigned)((d >> 52) & 0x7FF);
    if (e > 896 || e == 0)               /* in single range, infinity, NaN or zero: bits moved */
        return (uint32_t)((d >> 32) & 0xC0000000u) | (uint32_t)((d >> 29) & 0x3FFFFFFFu);
    /* Below single's normal range: denormalise (truncating). */
    uint64_t frac = (d & D_FRAC) | (UINT64_C(1) << 52);
    int ex = (int)e - 1023;
    while (ex < -126 && frac) {
        frac >>= 1;
        ex++;
    }
    return (uint32_t)((d >> 32) & 0x80000000u) | (uint32_t)((frac >> 29) & 0x7FFFFF);
}

uint64_t ppc_helper_sp2dp(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)env; (void)b; (void)c; (void)st;
    return ppc_sp_to_dp((uint32_t)a);
}

uint64_t ppc_helper_dp2sp(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)env; (void)b; (void)c; (void)st;
    return ppc_dp_to_sp(a);
}

/* ---- the FPSCR ---------------------------------------------------------- */

/* Recompute the summary bits VX and FEX. */
static uint32_t summarise(uint32_t f)
{
    f = (f & VX_ALL) ? (f | VX) : (f & ~VX);
    bool fex = ((f & VX) && (f & VE)) || ((f & OX) && (f & OE)) || ((f & UX) && (f & UE))
            || ((f & ZX) && (f & ZE)) || ((f & XX) && (f & XE));
    return fex ? (f | FEX) : (f & ~FEX);
}

/* Set exception bits, FX for any that was clear. */
static uint32_t raise(uint32_t f, uint32_t exc)
{
    if (exc & ~f & EXC_ALL)
        f |= FX;
    return f | exc;
}

/* Result class (FPRF) of a binary64 register value, of a binary32 one when `single`
 * (below 2^-126, exponent field 897, it is a binary32 denormal). */
static uint32_t fprf_of(uint64_t u, bool single)
{
    bool neg = u >> 63;
    if (is_nan(u))  return 0x11;
    if (is_inf(u))  return neg ? 0x09 : 0x05;
    if (is_zero(u)) return neg ? 0x12 : 0x02;
    bool denorm = single ? ((u >> 52) & 0x7FF) < 897 : !(u & D_EXP);
    if (denorm)     return neg ? 0x18 : 0x14;
    return neg ? 0x08 : 0x04;
}

/* FPSCR[RN] -> the core's rounding mode. */
static const uint8_t fp_rm[4] = { UAM_FP_RNE, UAM_FP_RTZ, UAM_FP_RUP, UAM_FP_RDN };

/* The context of an arithmetic instruction: FPSCR[RN]'s mode, OE and UE's adjusted
 * results. */
static uam_fp_ctx ctx_of(uint32_t fpscr)
{
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_ppc, fp_rm[fpscr & 3]);
    c.wrap = (fpscr & OE ? UAM_FP_WRAP_OVERFLOW : 0) | (fpscr & UE ? UAM_FP_WRAP_UNDERFLOW : 0);
    return c;
}

/* The FPSCR exception bits of what the core raised, but UX (which depends on UE). */
static uint32_t exc_of(uint32_t fl)
{
    return (fl & UAM_FP_INV_SNAN ? VXSNAN : 0) | (fl & UAM_FP_INV_ISI ? VXISI : 0)
         | (fl & UAM_FP_INV_IDI ? VXIDI : 0) | (fl & UAM_FP_INV_ZDZ ? VXZDZ : 0)
         | (fl & UAM_FP_INV_IMZ ? VXIMZ : 0) | (fl & UAM_FP_INV_SQRT ? VXSQRT : 0)
         | (fl & UAM_FP_INV_CVI ? VXCVI : 0) | (fl & UAM_FP_DIVZERO ? ZX : 0)
         | (fl & UAM_FP_OVERFLOW ? OX : 0) | (fl & UAM_FP_INEXACT ? XX : 0);
}

/* FPRF of a result class (UAM_FP_C_*, cpu->fp.res), as fprf_of gives it: a NaN 0x11,
 * an infinity 0x09 / 0x05, a zero 0x12 / 0x02, a denormal 0x18 / 0x14, a normal number
 * 0x08 / 0x04 (negative / positive). */
static const uint8_t class_fprf[2][8] = {
    { 0, 0x02, 0x14, 0x04, 0x05, 0x11, 0x11, 0x11 },
    { 0, 0x12, 0x18, 0x08, 0x09, 0x11, 0x11, 0x11 },
};

/* fcmpu / fcmpo's CR field (and FPCC) for the core's outcome. */
static const uint8_t cmp_cr[4] = { [UAM_FP_LT] = 8, [UAM_FP_GT] = 4, [UAM_FP_EQ] = 2,
                                   [UAM_FP_UN] = 1 };

/*
 * The F profile's fold (uam_isa.fp_fold). The exceptions of the flags the hart's F ops
 * accumulated (cpu->fp.acc) are raised as the helper raises an operation's (FX for each
 * one that was clear; UX for a tiny result that is inexact, or with UE set; VXVC for a
 * signalling compare's NaN); FR and FI are replaced by those of the last reporting F op
 * (cpu->fp.last, when one ran: an arithmetic form, frsp, fctiw, fctiwz); FPRF by the class
 * of the last arithmetic or frsp result (cpu->fp.res's class), then FPCC by the outcome of
 * a compare after it (cpu->fp.res's outcome, which leaves FPRF's C, FR and FI as they
 * are); and the summaries VX and FEX are recomputed, as the helper does after every
 * instruction that is not a move. The words cleared. F ops run only while nothing is
 * enabled (the code key's PPC_KEY_FPTRAP), so nothing they raise traps or suppresses a
 * result.
 */
void ppc_fp_fold(uam_cpu *cpu)
{
    const uint32_t acc = cpu->fp.acc, last = cpu->fp.last, res = cpu->fp.res;
    if (!acc && !last && !res)
        return;
    cpu->fp.acc = cpu->fp.last = cpu->fp.res = 0;
    const uint32_t fpscr_off = ppc_st(cpu)->lay->fpscr;
    const uint32_t f0 = (uint32_t)uam_cpu_reg_read(cpu, fpscr_off, 32);
    uint32_t exc = exc_of(acc) | (acc & UAM_FP_INV_CMP ? VXVC : 0);
    if ((acc & UAM_FP_UNDERFLOW) || ((acc & UAM_FP_TINY) && (f0 & UE)))
        exc |= UX;
    uint32_t f = raise(f0, exc);
    if (last & UAM_FP_LAST_SET)
        f = (f & ~(FR | FI)) | (last & UAM_FP_ROUNDED_UP ? FR : 0)
          | (last & UAM_FP_INEXACT ? FI : 0);
    if (res & UAM_FP_RES_CLASS_SET)
        f = (f & ~FPRF) | (uint32_t)class_fprf[(res & UAM_FP_C_NEG) != 0][res & 7]
                          << FPRF_SHIFT;
    if (res & UAM_FP_RES_CMP_SET)
        f = (f & ~FPCC) | (uint32_t)cmp_cr[(res & UAM_FP_RES_CMP) >> UAM_FP_RES_CMP_SHIFT]
                          << FPRF_SHIFT;
    f = summarise(f);
    if (f != f0)
        uam_cpu_reg_write(cpu, fpscr_off, 32, f);
}

/* ---- arithmetic ---------------------------------------------------------- */

enum fop { F_ADD, F_SUB, F_MUL, F_DIV, F_SQRT, F_MADD, F_MSUB, F_RES, F_RSQRTE };

typedef struct fres {
    uint64_t r;        /* result bits (a binary64) */
    uint32_t exc;      /* exception bits raised */
    bool     fr, fi;
    bool     suppress; /* enabled invalid / zero-divide: frD is not written */
} fres;

/* Fill o from the core's flags and the result v of format rf. */
static void settle(fres *o, uint32_t fl, uam_fp_fmt rf, uam_fpv v, uint32_t fpscr)
{
    o->r = rf == UAM_FP_B32 ? ppc_sp_to_dp((uint32_t)v.m) : v.m;
    o->exc = exc_of(fl);
    o->fi = fl & UAM_FP_INEXACT;
    o->fr = fl & UAM_FP_ROUNDED_UP;
    if ((fl & UAM_FP_TINY) && (o->fi || (fpscr & UE)))
        o->exc |= UX;
    o->suppress = ((o->exc & VX_ALL) && (fpscr & VE)) || ((o->exc & ZX) && (fpscr & ZE));
}

/* frsp: round a binary64 (or a NaN) to binary32. */
static fres round_single(uint64_t x, uint32_t fpscr)
{
    fres o;
    uam_fp_ctx c = ctx_of(fpscr);
    uam_fpv v = uam_fp_convert(&c, UAM_FP_B32, UAM_FP_B64, uam_fp_b64(x));
    settle(&o, c.flags, UAM_FP_B32, v, fpscr);
    return o;
}

/* The operation itself, in c's mode, with c's flags. */
static uam_fpv compute(uam_fp_ctx *c, enum fop op, uam_fp_fmt rf, uint64_t A, uint64_t B,
                       uint64_t C, unsigned neg)
{
    const uam_fp_fmt f = UAM_FP_B64;
    const uam_fpv a = uam_fp_b64(A), b = uam_fp_b64(B), cc = uam_fp_b64(C);
    switch (op) {
    case F_ADD:  return uam_fp_add(c, rf, f, a, b);
    case F_SUB:  return uam_fp_sub(c, rf, f, a, b);
    case F_MUL:  return uam_fp_mul(c, rf, f, a, cc);
    case F_DIV:  return uam_fp_div(c, rf, f, a, b);
    case F_SQRT: return uam_fp_sqrt(c, rf, f, b);
    case F_RES:  return uam_fp_div(c, rf, f, uam_fp_b64(D_ONE), b);
    case F_RSQRTE:
        return uam_fp_div(c, rf, f, uam_fp_b64(D_ONE), uam_fp_sqrt(c, rf, f, b));
    case F_MADD:
    case F_MSUB:
        /* frA * frC + frB: a = frA, b = frC, d = frB, NaNs in the order frA, frB, frC */
        return uam_fp_fma(c, rf, f, a, cc, b,
                          UAM_FP_ORDER_ADB | (op == F_MSUB ? UAM_FP_NEG_ADDEND : 0) | neg);
    }
    return a;
}

/*
 * One arithmetic operation on the bits of frA, frB, frC (the operation names the ones
 * that take part), rounded to binary32 when `single`; `negate` negates a result that is
 * not a NaN (fnmadd, fnmsub).
 */
static fres arith(enum fop op, uint64_t A, uint64_t B, uint64_t C, bool single, bool negate,
                  uint32_t fpscr)
{
    fres o;
    const uam_fp_fmt rf = single ? UAM_FP_B32 : UAM_FP_B64;
    const unsigned rm = fp_rm[fpscr & 3], neg = negate ? UAM_FP_NEG_RESULT : 0;
    uam_fp_ctx c = ctx_of(fpscr);
    uam_fpv v = compute(&c, op, rf, A, B, C, neg);
    settle(&o, c.flags, rf, v, fpscr);
    if (op == F_RSQRTE && o.fi && rm != UAM_FP_RTZ) {
        /* FR: the result differs from the one computed toward zero (both roundings) */
        uam_fp_ctx z = uam_fp_ctx_make(&uam_fp_ppc, UAM_FP_RTZ);
        o.fr = (compute(&z, op, rf, A, B, C, 0).m ^ v.m) & ~D_SIGN;
    }
    return o;
}

/* fctiw / fctiwz, fctid / fctidz: to a signed word or doubleword (`bits`), saturating. */
static fres to_int(uint64_t B, unsigned bits, bool toward_zero, uint32_t fpscr)
{
    fres o;
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_ppc, UAM_FP_RNE);
    uint64_t v = uam_fp_to_int(&c, UAM_FP_B64, uam_fp_b64(B), bits, true,
                               toward_zero ? UAM_FP_RTZ : fp_rm[fpscr & 3], 0);
    o.exc = exc_of(c.flags);
    o.fi = c.flags & UAM_FP_INEXACT;
    o.fr = c.flags & UAM_FP_ROUNDED_UP;
    o.suppress = (o.exc & VXCVI) && (fpscr & VE);
    if (bits == 64)
        o.r = is_nan(B) ? D_SIGN : v;
    else
        o.r = is_nan(B) ? 0x80000000u : UINT64_C(0xFFF8000000000000) | (uint32_t)v;
    return o;
}

/* fcfid: from a signed doubleword. */
static fres from_int(uint64_t B, uint32_t fpscr)
{
    fres o;
    uam_fp_ctx c = ctx_of(fpscr);
    uam_fpv v = uam_fp_from_int(&c, UAM_FP_B64, B, 64, true, 0);
    settle(&o, c.flags, UAM_FP_B64, v, fpscr);
    return o;
}

/* ---- the helper --------------------------------------------------------- */

static uint64_t fpr(uam_cpu *cpu, const ppc_layout *l, unsigned r)
{
    return uam_cpu_reg_read(cpu, ppc_fpr_off(l, r), 64);
}

/*
 * One instruction of opcode 59 or 63 (the lifter checked the encoding and that the
 * FPU is usable). Writes frD, the FPSCR and, for record forms, CR1.
 */
uint64_t ppc_helper_fp(void *env, uint64_t insn, uint64_t unused_b, uint64_t unused_c, uam_status *st)
{
    (void)unused_b; (void)unused_c;
    uam_cpu *cpu = env;
    ppc_state *s = ppc_st(cpu);
    const ppc_layout *l = s->lay;
    const uint32_t i = (uint32_t)insn;
    const unsigned op = i >> 26, d = (i >> 21) & 31, ra = (i >> 16) & 31, rb = (i >> 11) & 31;
    const unsigned rc = (i >> 6) & 31, xo = (i >> 1) & 0x3FF;
    const bool a_form = (xo & 0x1F) >= 16, single = op == 59;
    if (cpu->fp.acc | cpu->fp.last | cpu->fp.res)   /* the FPSCR as the guest reads it, FR
                                                     * and FI this one replaces */
        ppc_fp_fold(cpu);
    const uint32_t old = (uint32_t)uam_cpu_reg_read(cpu, l->fpscr, 32);
    uint32_t f = old;
    bool arithmetic = false, explicit_fpscr = false;
    fres o = { 0 };
    bool write = false, move = false;

    if (a_form) {
        uint64_t A = fpr(cpu, l, ra), B = fpr(cpu, l, rb), C = fpr(cpu, l, rc);
        arithmetic = true;
        switch (xo & 0x1F) {
        case 18: o = arith(F_DIV, A, B, C, single, false, f); break;
        case 20: o = arith(F_SUB, A, B, C, single, false, f); break;
        case 21: o = arith(F_ADD, A, B, C, single, false, f); break;
        case 22: o = arith(F_SQRT, A, B, C, single, false, f); break;
        /* The estimates leave XX alone (their FR and FI are undefined). */
        case 24: o = arith(F_RES, A, B, C, true, false, f); o.exc &= ~XX; break;   /* fres */
        case 25: o = arith(F_MUL, A, B, C, single, false, f); break;
        case 26: o = arith(F_RSQRTE, A, B, C, false, false, f); o.exc &= ~XX; break;
        case 28: o = arith(F_MSUB, A, B, C, single, false, f); break;
        case 29: o = arith(F_MADD, A, B, C, single, false, f); break;
        case 30: o = arith(F_MSUB, A, B, C, single, true, f); break;
        case 31: o = arith(F_MADD, A, B, C, single, true, f); break;
        default: /* 23: fsel (frA >= 0, -0 included), no exceptions and no FPSCR change */
            arithmetic = false;
            o.r = (!is_nan(A) && (!(A & D_SIGN) || is_zero(A))) ? C : B;
            break;
        }
        write = !o.suppress;
    } else {
        uint64_t B = fpr(cpu, l, rb);
        switch (xo) {
        case 12: /* frsp */
            arithmetic = true;
            o = round_single(B, f);
            write = !o.suppress;
            break;
        case 846: /* fcfid */
            arithmetic = true;
            o = from_int(B, f);
            write = true;
            break;
        case 14: case 15: /* fctiw, fctiwz */
        case 814: case 815: /* fctid, fctidz */
            o = to_int(B, xo >= 814 ? 64 : 32, xo & 1, f);
            f = raise(f, o.exc);
            f = (f & ~(FR | FI)) | (o.fr ? FR : 0) | (o.fi ? FI : 0);
            write = !o.suppress;
            break;
        case 0: case 32: { /* fcmpu, fcmpo */
            uint64_t A = fpr(cpu, l, ra);
            uam_fp_ctx cx = uam_fp_ctx_make(&uam_fp_ppc, UAM_FP_RNE);
            unsigned c = cmp_cr[uam_fp_compare(&cx, UAM_FP_B64, uam_fp_b64(A), uam_fp_b64(B),
                                               false)];
            uint32_t exc = 0;
            bool snan = cx.flags & UAM_FP_INV_SNAN;
            if (snan)
                exc |= VXSNAN;
            if (xo == 32 && ((snan && !(f & VE)) || (!snan && c == 1)))
                exc |= VXVC;
            f = raise(f, exc);
            f = (f & ~FPCC) | (c << FPRF_SHIFT);
            uam_cpu_reg_write(cpu, ppc_cr_off(l, (i >> 23) & 7), 8, c);
            o.exc = exc;
            break;
        }
        /* the moves do not alter the FPSCR (not even its summaries) */
        case 40: o.r = B ^ D_SIGN; write = move = true; break;     /* fneg */
        case 72: o.r = B; write = move = true; break;              /* fmr */
        case 136: o.r = B | D_SIGN; write = move = true; break;    /* fnabs */
        case 264: o.r = B & ~D_SIGN; write = move = true; break;   /* fabs */
        case 583: o.r = UINT64_C(0xFFF8000000000000) | f; write = true; break;  /* mffs */
        case 64: { /* mcrfs: copy a field to the CR, clear its exception bits */
            unsigned sf = (i >> 18) & 7;
            uam_cpu_reg_write(cpu, ppc_cr_off(l, (i >> 23) & 7), 8, (f >> (28 - 4 * sf)) & 0xF);
            uint32_t field = 0xFu << (28 - 4 * sf);
            f &= ~(field & (FX | EXC_ALL));
            break;
        }
        case 38: case 70: { /* mtfsb1, mtfsb0 (FEX and VX are summaries only) */
            uint32_t bit = 0x80000000u >> d;
            if (bit != FEX && bit != VX) {
                if (xo == 70)
                    f &= ~bit;
                else
                    f = (bit & EXC_ALL) ? raise(f, bit) : (f | bit);
            }
            explicit_fpscr = true;
            break;
        }
        case 134: { /* mtfsfi */
            unsigned fld = (i >> 23) & 7, v = (i >> 12) & 0xF;
            uint32_t mask = 0xFu << (28 - 4 * fld);
            f = (f & ~mask) | ((uint32_t)v << (28 - 4 * fld));
            explicit_fpscr = true;
            break;
        }
        case 711: { /* mtfsf */
            unsigned fm = (i >> 17) & 0xFF;
            uint32_t mask = 0;
            for (unsigned k = 0; k < 8; k++)
                if (fm & (0x80u >> k))
                    mask |= 0xFu << (28 - 4 * k);
            f = (f & ~mask) | ((uint32_t)B & mask);
            explicit_fpscr = true;
            break;
        }
        default:
            break;
        }
    }

    if (arithmetic) {
        f = raise(f, o.exc);
        if (o.suppress) {
            f &= ~(FR | FI);
        } else {
            f = (f & ~(FR | FI | FPRF)) | (o.fr ? FR : 0) | (o.fi ? FI : 0)
              | (fprf_of(o.r, single || xo == 12 || (xo & 0x1F) == 24) << FPRF_SHIFT);
        }
    }
    if (!move)
        f = summarise(f);

    if (write)
        uam_cpu_reg_write(cpu, ppc_fpr_off(l, d), 64, o.r);
    uam_cpu_reg_write(cpu, l->fpscr, 32, f);
    if (explicit_fpscr)
        ppc_update_code_key(cpu);   /* the enables may have changed (PPC_KEY_FPTRAP) */
    if (i & 1)   /* Rc: CR1 = FX FEX VX OX */
        uam_cpu_reg_write(cpu, ppc_cr_off(l, 1), 8, f >> 28);

    /* An enabled exception this instruction raised (or, for the FPSCR instructions,
     * FEX turned on), in a precise or imprecise mode. */
    uint32_t live = ((f & VE) ? VX_ALL : 0) | ((f & OE) ? OX : 0) | ((f & UE) ? UX : 0)
                  | ((f & ZE) ? ZX : 0) | ((f & XE) ? XX : 0);
    bool enabled = (f & FEX) && (explicit_fpscr ? !(old & FEX) : (o.exc & live) != 0);
    if (enabled && (s->s.msr & (MSR_FE0 | MSR_FE1))) {
        s->hfault = PPC_HF_FP_ENABLED;
        *st = UAM_ERR_ILLEGAL;
    }
    return 0;
}
