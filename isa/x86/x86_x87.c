/*
 * x86_x87.c - The x87 floating-point unit, behind the X86_H_X87 helper.
 *
 * Registers are kept in the 80-bit format and computed on by the software floating-point
 * core (uam/fp.h, under the x87's rules, uam_fp_x87), so the results are the same on every
 * host, the transcendentals included (the core's elementary functions). Implemented:
 * loads and stores of every memory format, the arithmetic, compare (FCOM/FUCOM/FCOMI/FICOM)
 * and conditional-move instructions, the constants, FXCH/FFREE/FINCSTP/FDECSTP,
 * FCHS/FABS/FTST/FXAM, FSQRT/FRNDINT/FSCALE/FXTRACT/FPREM/FPREM1 and the transcendentals,
 * FNSTSW/FNSTCW/FLDCW/FNCLEX/FNINIT, and FNSTENV/FLDENV/FNSAVE/FRSTOR (32-bit layouts).
 * Exceptions are always treated as masked (their status flags are set; #MF is never
 * raised). Results round in FCW.RC; add, subtract, multiply, divide and square root
 * round to FCW.PC's precision (the reserved value as 64 bits). Flags: IE for invalid
 * operations, signalling NaN (an m32fp/m64fp one included) and unsupported operands and
 * ordered compares with a NaN; DE
 * for a denormal operand of an arithmetic or compare instruction or an m32fp/m64fp load (not
 * of a store, nor when IE, a NaN operand or ZE takes precedence); ZE for a division of a
 * finite nonzero number by zero and FXTRACT of a zero; OE, UE and PE as the masked responses give them, C1 set when PE
 * comes with a result rounded up; and the stack faults. The transcendentals (F2XM1, FYL2X,
 * FYL2XP1, FPATAN, FPTAN, FSIN, FCOS, FSINCOS) are the core's elementary functions, rounded
 * in FCW.RC at 64 bits (FCW.PC names only the five operations above), with the flags
 * the SDM gives them: IE for a signalling NaN, an unsupported operand or a domain error, ZE
 * for FYL2X of a zero and FYL2XP1 of -1, DE, OE, UE, PE and C1 as above; FPTAN, FSIN, FCOS
 * and FSINCOS clear C2, or set it and leave the operand when it is out of range
 * (|x| >= 2^63).
 */
#include <string.h>

#include "uam/fp.h"

#include "x86.h"

enum { FSW_IE = 1u << 0, FSW_DE = 1u << 1, FSW_ZE = 1u << 2, FSW_OE = 1u << 3, FSW_UE = 1u << 4,
       FSW_PE = 1u << 5, FSW_SF = 1u << 6, FSW_ES = 1u << 7,
       FSW_C0 = 1u << 8, FSW_C1 = 1u << 9, FSW_C2 = 1u << 10, FSW_C3 = 1u << 14 };
#define FSW_CC (FSW_C0 | FSW_C1 | FSW_C2 | FSW_C3)

#define X80 UAM_FP_X80
#define J64 UINT64_C(0x8000000000000000)

/* ---- constants ----------------------------------------------------------- */

#define K(se, m) { UINT64_C(m), (se) }
static const uam_fpv K_ZERO = K(0, 0), K_ONE = K(0x3FFF, 0x8000000000000000);
/* FLDL2T, FLDL2E, FLDPI, FLDLG2, FLDLN2, rounded to nearest (konst: in FCW.RC) */
static const uam_fpv K_L2T = K(0x4000, 0xD49A784BCD1B8AFE), K_L2E = K(0x3FFF, 0xB8AA3B295C17F0BC),
                     K_PI  = K(0x4000, 0xC90FDAA22168C235), K_LG2 = K(0x3FFD, 0x9A209A84FBCFF799),
                     K_LN2 = K(0x3FFE, 0xB17217F7D1CF79AC);
/* The real indefinite: the x87's default NaN. */
#define INDEFINITE (uam_fp_x87.dnan[X80])

/* ---- the memory format ------------------------------------------------------ */

uam_fpv x86_x87_load80(const uint8_t in[10])
{
    uam_fpv v = { 0, (uint16_t)(in[8] | in[9] << 8) };
    for (unsigned i = 0; i < 8; i++)
        v.m |= (uint64_t)in[i] << (8 * i);
    return v;
}

void x86_x87_store80(uint8_t out[10], uam_fpv v)
{
    for (unsigned i = 0; i < 8; i++)
        out[i] = (uint8_t)(v.m >> (8 * i));
    out[8] = (uint8_t)v.se;
    out[9] = (uint8_t)(v.se >> 8);
}

/* ---- state --------------------------------------------------------------- */

typedef struct fpu {
    uam_cpu   *cpu;
    x86_state *s;
    uint16_t   fcw, fsw;
    uint8_t    ftw;                 /* abridged: bit n = physical register n valid */
    uam_fp_ctx c;                   /* the instruction's: FCW.RC and FCW.PC */
    bool       nan_op;              /* a NaN operand: no DE (the NaN takes precedence) */
    bool       stack_fault;         /* a stack overflow or underflow: only IE and SF */
} fpu;

static unsigned top(const fpu *f) { return (f->fsw >> 11) & 7; }
static void set_top(fpu *f, unsigned t) { f->fsw = (uint16_t)((f->fsw & ~0x3800u) | (t & 7) << 11); }
static unsigned phys(const fpu *f, unsigned i) { return (top(f) + i) & 7; }
static bool valid(const fpu *f, unsigned i) { return (f->ftw >> phys(f, i)) & 1; }

static void fault(fpu *f, uint16_t bits) { f->fsw |= bits; }

/* The class of an 80-bit value as uam_fp_class gives it under uam_fp_x87, on the fields. */
static unsigned kind(uam_fpv v)
{
    const unsigned e = v.se & 0x7FFF;
    const bool j = v.m >> 63;
    if (!e)
        return v.m ? UAM_FP_C_SUBNORMAL : UAM_FP_C_ZERO;   /* pseudo-denormals included */
    if (!j)
        return UAM_FP_C_UNSUPPORTED;                       /* unnormal, pseudo-NaN/infinity */
    if (e != 0x7FFF)
        return UAM_FP_C_NORMAL;
    if (!(v.m << 1))
        return UAM_FP_C_INF;
    return (v.m >> 62) & 1 ? UAM_FP_C_QNAN : UAM_FP_C_SNAN;
}
static bool is_nan(unsigned k) { return k == UAM_FP_C_QNAN || k == UAM_FP_C_SNAN; }

/* Note the operands of an operation: a NaN among them suppresses DE. */
static void operands(fpu *f, uam_fpv a, uam_fpv b)
{
    if (is_nan(kind(a)) || is_nan(kind(b)))
        f->nan_op = true;
}

static uam_fpv st(fpu *f, unsigned i)
{
    if (!valid(f, i)) {                 /* stack underflow: the indefinite */
        fault(f, FSW_IE | FSW_SF);
        f->fsw &= (uint16_t)~FSW_C1;
        f->stack_fault = true;
        return INDEFINITE;
    }
    return f->s->fpr[phys(f, i)];
}

static void set_st(fpu *f, unsigned i, uam_fpv v)
{
    unsigned p = phys(f, i);
    f->s->fpr[p] = v;
    f->ftw |= (uint8_t)(1u << p);
}

static void push(fpu *f, uam_fpv v)
{
    unsigned t = (top(f) - 1) & 7;
    if ((f->ftw >> t) & 1) {        /* stack overflow */
        fault(f, FSW_IE | FSW_SF | FSW_C1);
        f->stack_fault = true;
        v = INDEFINITE;
    }
    set_top(f, t);
    set_st(f, 0, v);
}

static void pop(fpu *f)
{
    f->ftw &= (uint8_t)~(1u << top(f));
    set_top(f, top(f) + 1);
}

/* Set C3/C2/C0 from a comparison (C1 cleared); an ordered one (FCOM, FICOM, FTST) raises IE
 * for any NaN, an unordered one (FUCOM) for a signalling one. */
static void set_cc(fpu *f, uam_fpv a, uam_fpv b, bool ordered)
{
    operands(f, a, b);
    const int c = uam_fp_compare(&f->c, X80, a, b, ordered);
    f->fsw &= (uint16_t)~FSW_CC;
    if (c == UAM_FP_UN)
        f->fsw |= FSW_C3 | FSW_C2 | FSW_C0;
    else if (c == UAM_FP_LT)
        f->fsw |= FSW_C0;
    else if (c == UAM_FP_EQ)
        f->fsw |= FSW_C3;
}

/* FCOMI/FUCOMI: ZF, PF, CF from the comparison; OF, SF, AF cleared. FCOMI is ordered. */
static void set_eflags(fpu *f, uam_fpv a, uam_fpv b, bool ordered)
{
    operands(f, a, b);
    const int c = uam_fp_compare(&f->c, X80, a, b, ordered);
    bool un = c == UAM_FP_UN;
    bool zf = un || c == UAM_FP_EQ, cf = un || c == UAM_FP_LT;
    uam_cpu *cpu = f->cpu;
    uam_cpu_reg_write(cpu, X86_OFF_FLAG(X86_F_ZF), 8, zf);
    uam_cpu_reg_write(cpu, X86_OFF_FLAG(X86_F_CF), 8, cf);
    uam_cpu_reg_write(cpu, X86_OFF_FLAG(X86_F_PF), 8, un ? 0 : 1);   /* byte 0: even parity */
    uam_cpu_reg_write(cpu, X86_OFF_FLAG(X86_F_OF), 8, 0);
    uam_cpu_reg_write(cpu, X86_OFF_FLAG(X86_F_SF), 8, 0);
    uam_cpu_reg_write(cpu, X86_OFF_FLAG(X86_F_AF), 8, 0);
}

/* What the core raised that FSW reports (nothing after a stack fault): IE; ZE (a finite nonzero number divided by zero,
 * FXTRACT of a zero); DE when neither of those nor a NaN operand takes precedence; OE, UE (tiny and inexact: the masked response) and PE, with C1
 * set when the result was rounded up. */
static void report(fpu *f)
{
    const uint32_t fl = f->c.flags;
    if (f->stack_fault)
        return;
    if (fl & UAM_FP_INVALID)
        f->fsw |= FSW_IE;
    else if (fl & UAM_FP_DIVZERO)
        f->fsw |= FSW_ZE;
    else if ((fl & UAM_FP_DENORMAL) && !f->nan_op)
        f->fsw |= FSW_DE;
    if (fl & UAM_FP_OVERFLOW)
        f->fsw |= FSW_OE;
    if (fl & UAM_FP_UNDERFLOW)
        f->fsw |= FSW_UE;
    if (fl & UAM_FP_INEXACT) {
        f->fsw |= FSW_PE;
        if (fl & UAM_FP_ROUNDED_UP)
            f->fsw |= FSW_C1;
    }
}

/* FCW.RC as the core's rounding mode; FCW.PC as the precision of the five operations it
 * names (01 is reserved: 64 bits). */
static const uint8_t rc_mode[4] = { UAM_FP_RNE, UAM_FP_RDN, UAM_FP_RUP, UAM_FP_RTZ };
static const uint8_t pc_bits[4] = { 24, 64, 53, 64 };

/* Integer conversion under FCW.RC; out-of-range and NaN give the indefinite value. */
static int64_t to_int(fpu *f, uam_fpv v, unsigned bits, bool trunc)
{
    const unsigned rm = trunc ? UAM_FP_RTZ : rc_mode[(f->fcw >> 10) & 3];
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_x87, rm);
    uint64_t r = uam_fp_to_int(&c, X80, v, bits, true, (uint8_t)rm, 0);
    if (c.flags & UAM_FP_INVALID) {
        fault(f, FSW_IE);
        return (int64_t)(UINT64_C(1) << (bits - 1));   /* the integer indefinite */
    }
    if (c.flags & UAM_FP_INEXACT)
        f->fsw |= FSW_PE | (c.flags & UAM_FP_ROUNDED_UP ? FSW_C1 : 0);
    return (int64_t)r;
}

static uam_fpv rnd_int(fpu *f, uam_fpv v)
{
    operands(f, v, v);
    return uam_fp_round_int(&f->c, X80, v, true);
}

/* ---- memory operands ----------------------------------------------------- */

static uam_status rd(fpu *f, uint64_t lin, unsigned size, uint64_t *v)
{
    return x86_lin_read(f->cpu, lin, size, v, false);
}

static uam_status wr(fpu *f, uint64_t lin, unsigned size, uint64_t v)
{
    return x86_lin_write(f->cpu, lin, size, v, false);
}

/* m32fp and m64fp: exact. A signalling NaN raises IE and is quieted when loaded (FLD); an
 * operand of an arithmetic or compare instruction stays signalling for its NaN rule. */
static uam_status ld_fp(fpu *f, uint64_t lin, uam_fp_fmt fmt, bool load, uam_fpv *out)
{
    uint64_t v = 0;
    uam_status st = rd(f, lin, fmt == UAM_FP_B32 ? 4 : 8, &v);
    const unsigned fb = fmt == UAM_FP_B32 ? 23 : 52, eb = fmt == UAM_FP_B32 ? 8 : 11;
    const uint64_t frac = v & ((UINT64_C(1) << fb) - 1), e = (v >> fb) & ((1u << eb) - 1);
    if (!e && frac)
        f->c.flags |= UAM_FP_DENORMAL;   /* exact in the 80-bit format, but a denormal operand */
    *out = uam_fp_widen(X80, fmt, uam_fp_b64(v));
    if (load && e == (1u << eb) - 1 && frac && !(frac >> (fb - 1))) {   /* signalling NaN */
        f->c.flags |= UAM_FP_INVALID;
        *out = uam_fp_quiet(&uam_fp_x87, X80, *out);
    }
    return st;
}

static uam_status ld_f80(fpu *f, uint64_t lin, uam_fpv *out)
{
    uint64_t lo = 0, hi = 0;
    uam_status st = rd(f, lin, 8, &lo);
    if (st == UAM_OK)
        st = rd(f, lin + 8, 2, &hi);
    *out = uam_fp_x80((uint16_t)hi, lo);
    return st;
}

static uam_status ld_int(fpu *f, uint64_t lin, unsigned bytes, uam_fpv *out)
{
    uint64_t v = 0;
    uam_status st = rd(f, lin, bytes, &v);
    *out = uam_fp_from_int(&f->c, X80, v, 8 * bytes, true, 0);
    return st;
}

/* m80bcd: 18 packed decimal digits (bytes 0..8, the low nibble the less significant),
 * the sign in bit 7 of byte 9. FBLD converts exactly (a zero keeps its sign); a nibble
 * above 9 is undefined in the architecture and counts as its value here. */
static uam_status ld_bcd(fpu *f, uint64_t lin, uam_fpv *out)
{
    uint64_t lo = 0, hi = 0, mag = 0;
    uam_status st = rd(f, lin, 8, &lo);
    if (st == UAM_OK)
        st = rd(f, lin + 8, 2, &hi);
    for (int i = 8; i >= 0; i--) {
        const unsigned byte = (unsigned)((i == 8 ? hi : lo >> (8 * i)) & 0xFF);
        mag = mag * 100 + (byte >> 4) * 10 + (byte & 0xF);
    }
    const bool neg = (hi >> 15) & 1;
    *out = uam_fp_from_int(&f->c, X80, neg ? (uint64_t)-(int64_t)mag : mag, 64, true, 0);
    if (neg && !mag)
        out->se |= 0x8000;
    return st;
}

/* FBSTP: ST(0) rounded in FCW.RC to an integer of at most 18 digits, with its sign; PE
 * (C1 when rounded up) if inexact. A NaN, an infinity, an unsupported value or one of
 * more than 18 digits is invalid: IE and the packed BCD indefinite (FFFF C000 0000 0000
 * 0000h). */
static uam_status st_bcd(fpu *f, uint64_t lin, uam_fpv v)
{
    const unsigned rm = rc_mode[(f->fcw >> 10) & 3];
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_x87, rm);
    uint64_t r = uam_fp_to_int(&c, X80, v, 64, true, (uint8_t)rm, 0);
    uint64_t mag = (r >> 63) ? -r : r, lo = UINT64_C(0xC000000000000000), hi = 0xFFFF;
    if ((c.flags & UAM_FP_INVALID) || mag > UINT64_C(999999999999999999)) {
        fault(f, FSW_IE);
    } else {
        if (c.flags & UAM_FP_INEXACT)
            f->fsw |= FSW_PE | (c.flags & UAM_FP_ROUNDED_UP ? FSW_C1 : 0);
        lo = 0;
        for (unsigned i = 0; i < 8; i++, mag /= 100)
            lo |= (uint64_t)((mag % 10) | (mag / 10 % 10) << 4) << (8 * i);
        hi = (mag % 10) | (mag / 10 % 10) << 4 | (v.se & 0x8000);
    }
    uam_status st = wr(f, lin, 8, lo);
    if (st == UAM_OK)
        st = wr(f, lin + 8, 2, hi);
    return st;
}

/* Stores to the narrower formats round in FCW.RC. */
static uam_status st_fp(fpu *f, uint64_t lin, uam_fp_fmt fmt, uam_fpv v)
{
    const uint32_t before = f->c.flags;
    operands(f, v, v);
    const uam_fpv r = uam_fp_convert(&f->c, fmt, X80, v);
    f->c.flags &= before | ~UAM_FP_DENORMAL;          /* a store raises no DE */
    return wr(f, lin, fmt == UAM_FP_B32 ? 4 : 8, r.m);
}

static uam_status st_f80(fpu *f, uint64_t lin, uam_fpv v)
{
    uam_status st = wr(f, lin, 8, v.m);
    if (st == UAM_OK)
        st = wr(f, lin + 8, 2, v.se);
    return st;
}

/* Full 16-bit tag word from the abridged one. */
static uint16_t full_tags(fpu *f)
{
    uint16_t t = 0;
    for (unsigned p = 0; p < 8; p++) {
        unsigned tag;
        if (!((f->ftw >> p) & 1)) {
            tag = 3;
        } else {
            const unsigned k = kind(f->s->fpr[p]);
            tag = k == UAM_FP_C_ZERO ? 1 : k == UAM_FP_C_NORMAL ? 0 : 2;
        }
        t |= (uint16_t)(tag << (2 * p));
    }
    return t;
}

/* FNSTENV / FLDENV, 32-bit layout (28 bytes). */
static uam_status store_env(fpu *f, uint64_t lin)
{
    const uint32_t w[7] = { f->fcw | 0xFFFF0000u, f->fsw | 0xFFFF0000u, full_tags(f) | 0xFFFF0000u,
                            (uint32_t)f->s->fpu_ip, (uint32_t)f->s->fpu_op << 16,
                            (uint32_t)f->s->fpu_dp, 0xFFFF0000u };
    for (unsigned i = 0; i < 7; i++) {
        uam_status st = wr(f, lin + 4 * i, 4, w[i]);
        if (st != UAM_OK)
            return st;
    }
    return UAM_OK;
}

static uam_status load_env(fpu *f, uint64_t lin)
{
    uint64_t cw = 0, sw = 0, tw = 0;
    uam_status st;
    if ((st = rd(f, lin, 2, &cw)) != UAM_OK || (st = rd(f, lin + 4, 2, &sw)) != UAM_OK ||
        (st = rd(f, lin + 8, 2, &tw)) != UAM_OK)
        return st;
    f->fcw = (uint16_t)cw;
    f->fsw = (uint16_t)sw;
    f->ftw = 0;
    for (unsigned p = 0; p < 8; p++)
        if (((tw >> (2 * p)) & 3) != 3)
            f->ftw |= (uint8_t)(1u << p);
    return UAM_OK;
}

static void finit(fpu *f)
{
    f->fcw = 0x37F;
    f->fsw = 0;
    f->ftw = 0;
    f->s->fpu_ip = f->s->fpu_dp = 0;
    f->s->fpu_op = 0;
}

/* ---- arithmetic ---------------------------------------------------------- */

/* op: 0 add, 1 mul, 4 sub (a-b), 5 subr (b-a), 6 div (a/b), 7 divr (b/a) */
static uam_fpv arith(fpu *f, unsigned op, uam_fpv a, uam_fpv b)
{
    operands(f, a, b);
    switch (op) {
    case 0: return uam_fp_add(&f->c, X80, X80, a, b);
    case 1: return uam_fp_mul(&f->c, X80, X80, a, b);
    case 4: return uam_fp_sub(&f->c, X80, X80, a, b);
    case 5: return uam_fp_sub(&f->c, X80, X80, b, a);
    case 6: return uam_fp_div(&f->c, X80, X80, a, b);
    default: return uam_fp_div(&f->c, X80, X80, b, a);
    }
}

static bool fcmov_cond(uam_cpu *cpu, unsigned cc)
{
    bool cf = uam_cpu_reg_read(cpu, X86_OFF_FLAG(X86_F_CF), 8) != 0;
    bool zf = uam_cpu_reg_read(cpu, X86_OFF_FLAG(X86_F_ZF), 8) != 0;
    bool pf = !(__builtin_popcount((unsigned)uam_cpu_reg_read(cpu, X86_OFF_FLAG(X86_F_PF), 8)) & 1);
    switch (cc & 3) {
    case 0: return cf;
    case 1: return zf;
    case 2: return cf || zf;
    default: return pf;
    }
}

static void fxam(fpu *f)
{
    f->fsw &= (uint16_t)~FSW_CC;
    if (!valid(f, 0)) {
        f->fsw |= FSW_C3 | FSW_C0;
        return;
    }
    const uam_fpv v = f->s->fpr[phys(f, 0)];
    if (v.se >> 15) f->fsw |= FSW_C1;
    switch (kind(v)) {
    case UAM_FP_C_QNAN: case UAM_FP_C_SNAN: f->fsw |= FSW_C0; break;
    case UAM_FP_C_INF:       f->fsw |= FSW_C2 | FSW_C0; break;
    case UAM_FP_C_ZERO:      f->fsw |= FSW_C3; break;
    case UAM_FP_C_SUBNORMAL: f->fsw |= FSW_C3 | FSW_C2; break;
    case UAM_FP_C_NORMAL:    f->fsw |= FSW_C2; break;
    default:                 break;                  /* unsupported: 000 */
    }
}

/* FPREM / FPREM1: when the exponents differ by more than 63, a partial step reducing the
 * exponent by 63 (the architecture lets it be 32 to 63), C2 set and C0 C3 C1 clear: run it
 * again; otherwise complete, C2 clear and the quotient's low bits in C0 C3 C1. */
static void fprem(fpu *f, bool ieee)
{
    unsigned qi;
    bool partial;
    const uam_fpv a = st(f, 0), b = st(f, 1);
    operands(f, a, b);
    uam_fpv r = uam_fp_rem(&f->c, X80, a, b, ieee ? UAM_FP_REM_NEAREST : UAM_FP_REM_TRUNC, 63,
                           &qi, &partial);
    f->fsw &= (uint16_t)~FSW_CC;
    if (partial) {
        f->fsw |= FSW_C2;
    } else {
        if (qi & 1) f->fsw |= FSW_C1;
        if (qi & 2) f->fsw |= FSW_C3;
        if (qi & 4) f->fsw |= FSW_C0;
    }
    set_st(f, 0, r);
}

/* FSCALE: ST(0) * 2^trunc(ST(1)). */
static uam_fpv fscale(fpu *f, uam_fpv a, uam_fpv b)
{
    const unsigned ka = kind(a), kb = kind(b);
    operands(f, a, b);
    if (ka == UAM_FP_C_UNSUPPORTED || kb == UAM_FP_C_UNSUPPORTED || is_nan(ka) || is_nan(kb))
        return uam_fp_add(&f->c, X80, X80, a, b);         /* the NaN, or the indefinite */
    if (ka == UAM_FP_C_SUBNORMAL || kb == UAM_FP_C_SUBNORMAL)
        f->c.flags |= UAM_FP_DENORMAL;
    if (kb == UAM_FP_C_INF) {                  /* 0 * 2^inf and inf * 2^-inf are invalid */
        const bool neg = a.se >> 15;
        if (ka == (b.se >> 15 ? UAM_FP_C_INF : UAM_FP_C_ZERO)) {
            f->c.flags |= UAM_FP_INVALID;
            return INDEFINITE;
        }
        if (!(b.se >> 15))
            return ka == UAM_FP_C_INF ? a : uam_fp_x80((uint16_t)(neg << 15 | 0x7FFF), J64);
        return uam_fp_x80((uint16_t)(neg << 15), 0);
    }
    if (ka == UAM_FP_C_ZERO || ka == UAM_FP_C_INF)
        return a;
    uam_fp_ctx c = uam_fp_ctx_make(&uam_fp_x87, UAM_FP_RTZ);
    const int64_t n = (int64_t)uam_fp_to_int(&c, X80, b, 64, true, UAM_FP_RTZ, 0);
    return uam_fp_scaleb(&f->c, X80, a, n);
}

/* FXTRACT: ST(0) becomes its exponent, then its significand is pushed. */
static void fxtract(fpu *f)
{
    const uam_fpv v = st(f, 0);
    operands(f, v, v);
    const uam_fpv e = uam_fp_logb(&f->c, X80, v), s = uam_fp_significand(&f->c, X80, v);
    set_st(f, 0, e);
    push(f, s);
}

/* A constant in FCW.RC: k is it rounded to nearest, up_near whether that rounded it up (the
 * other direction's value is one unit in the last place away). PE is not raised. */
static uam_fpv konst(fpu *f, uam_fpv k, bool up_near)
{
    const unsigned rm = f->c.rm;
    if (up_near && (rm == UAM_FP_RDN || rm == UAM_FP_RTZ))
        k.m--;
    else if (!up_near && rm == UAM_FP_RUP)
        k.m++;
    return k;
}

/* ---- the transcendentals, on the core's elementary functions ---------------- */

/* F2XM1, FYL2X, FYL2XP1, FPATAN: ST(0), or ST(1) op ST(0) into ST(1) and a pop. */
enum { TR_F2XM1, TR_FYL2X, TR_FYL2XP1, TR_FPATAN };
static void ftrans(fpu *f, unsigned which)
{
    const uam_fpv x = st(f, 0);
    if (which == TR_F2XM1) {
        operands(f, x, x);
        set_st(f, 0, uam_fp_x80_exp2m1(&f->c, x));
        return;
    }
    const uam_fpv y = st(f, 1);
    uam_fpv r;
    operands(f, x, y);
    if (which == TR_FYL2X)
        r = uam_fp_x80_ylog2x(&f->c, y, x);
    else if (which == TR_FYL2XP1)
        r = uam_fp_x80_ylog2xp1(&f->c, y, x);
    else
        r = uam_fp_x80_atan2(&f->c, y, x);
    pop(f);
    set_st(f, 0, r);
}

/* FPTAN, FSIN, FCOS, FSINCOS: C2 cleared, the result stored; FPTAN then pushes 1.0, FSINCOS
 * the cosine. An operand out of range (|x| >= 2^63) sets C2 instead and is left in ST(0):
 * nothing is stored or pushed. */
enum { TR_TAN, TR_SIN, TR_COS, TR_SINCOS };
static void ftrig(fpu *f, unsigned which)
{
    const uam_fpv a = st(f, 0);
    uam_fpv r = a, co = a;
    bool range;
    operands(f, a, a);
    switch (which) {
    case TR_TAN:    r = uam_fp_x80_tan(&f->c, a, &range); break;
    case TR_SIN:    uam_fp_x80_sincos(&f->c, a, &r, NULL, &range); break;
    case TR_COS:    uam_fp_x80_sincos(&f->c, a, NULL, &r, &range); break;
    default:        uam_fp_x80_sincos(&f->c, a, &r, &co, &range); break;
    }
    if (range) {
        f->fsw |= FSW_C2;
        return;
    }
    f->fsw &= (uint16_t)~FSW_C2;
    set_st(f, 0, r);
    if (which == TR_TAN)
        push(f, K_ONE);
    else if (which == TR_SINCOS)
        push(f, co);
}

/* D9 E0-FF */
static bool d9_reg(fpu *f, unsigned modrm)
{
    uam_fpv a, b;
    switch (modrm) {
    case 0xD0: return true;                                  /* FNOP */
    case 0xE0: set_st(f, 0, uam_fp_neg(X80, st(f, 0))); return true;   /* FCHS */
    case 0xE1: set_st(f, 0, uam_fp_abs(X80, st(f, 0))); return true;   /* FABS */
    case 0xE4: set_cc(f, st(f, 0), K_ZERO, true); return true;   /* FTST */
    case 0xE5: fxam(f); return true;
    case 0xE8: push(f, K_ONE); return true;
    case 0xE9: push(f, konst(f, K_L2T, false)); return true;
    case 0xEA: push(f, konst(f, K_L2E, true)); return true;
    case 0xEB: push(f, konst(f, K_PI, true)); return true;
    case 0xEC: push(f, konst(f, K_LG2, true)); return true;
    case 0xED: push(f, konst(f, K_LN2, true)); return true;
    case 0xEE: push(f, K_ZERO); return true;
    case 0xF0: ftrans(f, TR_F2XM1); return true;
    case 0xF1: ftrans(f, TR_FYL2X); return true;
    case 0xF2: ftrig(f, TR_TAN); return true;
    case 0xF3: ftrans(f, TR_FPATAN); return true;
    case 0xF4: fxtract(f); return true;
    case 0xF5: fprem(f, true); return true;
    case 0xF6: set_top(f, top(f) - 1); return true;          /* FDECSTP */
    case 0xF7: set_top(f, top(f) + 1); return true;          /* FINCSTP */
    case 0xF8: fprem(f, false); return true;
    case 0xF9: ftrans(f, TR_FYL2XP1); return true;
    case 0xFA: a = st(f, 0); operands(f, a, a); set_st(f, 0, uam_fp_sqrt(&f->c, X80, X80, a)); return true;
    case 0xFB: ftrig(f, TR_SINCOS); return true;
    case 0xFC: set_st(f, 0, rnd_int(f, st(f, 0))); return true;
    case 0xFD: a = st(f, 0); b = st(f, 1); set_st(f, 0, fscale(f, a, b)); return true;
    case 0xFE: ftrig(f, TR_SIN); return true;
    case 0xFF: ftrig(f, TR_COS); return true;
    }
    return false;
}

/* Register forms (mod = 3). Returns false for an invalid encoding. */
static bool reg_form(fpu *f, unsigned op, unsigned modrm)
{
    unsigned r = (modrm >> 3) & 7, i = modrm & 7;
    uam_fpv a, b;
    switch (op) {
    case 0xD8:
        if (r == 2 || r == 3) {
            set_cc(f, st(f, 0), st(f, i), true);
            if (r == 3) pop(f);
        } else {
            a = st(f, 0);
            b = st(f, i);
            set_st(f, 0, arith(f, r, a, b));
        }
        return true;
    case 0xD9:
        if (r == 0) { a = st(f, i); push(f, a); return true; }                 /* FLD ST(i) */
        if (r == 1) { a = st(f, 0); b = st(f, i); set_st(f, 0, b); set_st(f, i, a); return true; }
        if (r == 3) { set_st(f, i, st(f, 0)); pop(f); return true; }          /* FSTP1 alias */
        return d9_reg(f, modrm);
    case 0xDA:
        if (modrm == 0xE9) {                                                  /* FUCOMPP */
            set_cc(f, st(f, 0), st(f, 1), false);
            pop(f);
            pop(f);
            return true;
        }
        if (r < 4) {
            if (fcmov_cond(f->cpu, r))
                set_st(f, 0, st(f, i));
            return true;
        }
        return false;
    case 0xDB:
        if (modrm == 0xE2) { f->fsw &= 0x7F00; return true; }                 /* FNCLEX */
        if (modrm == 0xE3) { finit(f); return true; }
        if (modrm == 0xE0 || modrm == 0xE1 || modrm == 0xE4) return true;     /* FENI FDISI FSETPM */
        if (r < 4) {
            if (!fcmov_cond(f->cpu, r))
                set_st(f, 0, st(f, i));
            return true;
        }
        if (r == 5 || r == 6) { set_eflags(f, st(f, 0), st(f, i), r == 6); return true; }
        return false;
    case 0xDC: case 0xDE:
        if (r == 2 || r == 3) {     /* DC: FCOM2, FCOMP3; DE: FCOMP5, FCOMPP (DE D9 only) */
            if (op == 0xDE && r == 3 && i != 1) return false;
            set_cc(f, st(f, 0), st(f, i), true);
            if (r == 3) pop(f);
            if (op == 0xDE) pop(f);
            return true;
        }
        /* ST(i) = ST(i) op ST(0), with the subtract/divide directions swapped */
        {
            unsigned o = r == 4 ? 5 : r == 5 ? 4 : r == 6 ? 7 : r == 7 ? 6 : r;
            a = st(f, i);
            b = st(f, 0);
            set_st(f, i, arith(f, o, a, b));
        }
        if (op == 0xDE) pop(f);
        return true;
    case 0xDD:
        switch (r) {
        case 0: f->ftw &= (uint8_t)~(1u << phys(f, i)); return true;           /* FFREE */
        case 2: set_st(f, i, st(f, 0)); return true;
        case 3: set_st(f, i, st(f, 0)); pop(f); return true;
        case 4: set_cc(f, st(f, 0), st(f, i), false); return true;            /* FUCOM */
        case 5: set_cc(f, st(f, 0), st(f, i), false); pop(f); return true;
        default: return false;
        }
    default: /* DF */
        if (modrm == 0xE0) {                                                  /* FNSTSW AX */
            uam_cpu_reg_write(f->cpu, X86_OFF_GPR(X86_RAX), 16, f->fsw);
            return true;
        }
        if (r == 0) { f->ftw &= (uint8_t)~(1u << phys(f, i)); pop(f); return true; }   /* FFREEP */
        if (r == 5 || r == 6) { set_eflags(f, st(f, 0), st(f, i), r == 6); pop(f); return true; }
        return false;
    }
}

/* Memory forms. Returns false for an invalid encoding; *st is the access status. */
static bool mem_form(fpu *f, unsigned op, unsigned r, uint64_t lin, uam_status *ast)
{
    uam_fpv v = K_ZERO;
    uam_status rs = UAM_OK;
    switch (op) {
    case 0xD8: case 0xDA: case 0xDC: case 0xDE:
        rs = op == 0xD8 ? ld_fp(f, lin, UAM_FP_B32, false, &v)
           : op == 0xDC ? ld_fp(f, lin, UAM_FP_B64, false, &v)
           : ld_int(f, lin, op == 0xDA ? 4 : 2, &v);
        if (rs != UAM_OK)
            break;
        if (r == 2 || r == 3) {
            set_cc(f, st(f, 0), v, true);
            if (r == 3) pop(f);
        } else {
            set_st(f, 0, arith(f, r, st(f, 0), v));
        }
        break;
    case 0xD9:
        switch (r) {
        case 0: if ((rs = ld_fp(f, lin, UAM_FP_B32, true, &v)) == UAM_OK) push(f, v); break;
        case 2: rs = st_fp(f, lin, UAM_FP_B32, st(f, 0)); break;
        case 3: if ((rs = st_fp(f, lin, UAM_FP_B32, st(f, 0))) == UAM_OK) pop(f); break;
        case 4: rs = load_env(f, lin); break;
        case 5: { uint64_t cw = 0; if ((rs = rd(f, lin, 2, &cw)) == UAM_OK) f->fcw = (uint16_t)cw; break; }
        case 6: rs = store_env(f, lin); f->fcw |= 0x3F; break;
        case 7: rs = wr(f, lin, 2, f->fcw); break;
        default: return false;
        }
        break;
    case 0xDB:
        switch (r) {
        case 0: if ((rs = ld_int(f, lin, 4, &v)) == UAM_OK) push(f, v); break;
        case 1: case 2: case 3: {
            int64_t iv = to_int(f, st(f, 0), 32, r == 1);
            if ((rs = wr(f, lin, 4, (uint32_t)iv)) == UAM_OK && r != 2) pop(f);
            break;
        }
        case 5: if ((rs = ld_f80(f, lin, &v)) == UAM_OK) push(f, v); break;
        case 7: if ((rs = st_f80(f, lin, st(f, 0))) == UAM_OK) pop(f); break;
        default: return false;
        }
        break;
    case 0xDD:
        switch (r) {
        case 0: if ((rs = ld_fp(f, lin, UAM_FP_B64, true, &v)) == UAM_OK) push(f, v); break;
        case 1: {
            int64_t iv = to_int(f, st(f, 0), 64, true);
            if ((rs = wr(f, lin, 8, (uint64_t)iv)) == UAM_OK) pop(f);
            break;
        }
        case 2: rs = st_fp(f, lin, UAM_FP_B64, st(f, 0)); break;
        case 3: if ((rs = st_fp(f, lin, UAM_FP_B64, st(f, 0))) == UAM_OK) pop(f); break;
        case 4:                                                                /* FRSTOR */
            if ((rs = load_env(f, lin)) != UAM_OK)
                break;
            for (unsigned i = 0; i < 8 && rs == UAM_OK; i++)
                if ((rs = ld_f80(f, lin + 28 + 10 * i, &v)) == UAM_OK)
                    f->s->fpr[phys(f, i)] = v;
            break;
        case 6:                                                                /* FNSAVE */
            if ((rs = store_env(f, lin)) != UAM_OK)
                break;
            for (unsigned i = 0; i < 8 && rs == UAM_OK; i++)
                rs = st_f80(f, lin + 28 + 10 * i, f->s->fpr[phys(f, i)]);
            if (rs == UAM_OK)
                finit(f);
            break;
        case 7: rs = wr(f, lin, 2, f->fsw); break;
        default: return false;
        }
        break;
    default: /* DF */
        switch (r) {
        case 0: if ((rs = ld_int(f, lin, 2, &v)) == UAM_OK) push(f, v); break;
        case 1: case 2: case 3: {
            int64_t iv = to_int(f, st(f, 0), 16, r == 1);
            if ((rs = wr(f, lin, 2, (uint16_t)iv)) == UAM_OK && r != 2) pop(f);
            break;
        }
        case 5: if ((rs = ld_int(f, lin, 8, &v)) == UAM_OK) push(f, v); break;
        case 7: {
            int64_t iv = to_int(f, st(f, 0), 64, false);
            if ((rs = wr(f, lin, 8, (uint64_t)iv)) == UAM_OK) pop(f);
            break;
        }
        case 4: if ((rs = ld_bcd(f, lin, &v)) == UAM_OK) push(f, v); break;    /* FBLD */
        case 6: if ((rs = st_bcd(f, lin, st(f, 0))) == UAM_OK) pop(f); break; /* FBSTP */
        }
        break;
    }
    *ast = rs;
    return true;
}

uint64_t x86_h_x87(void *env, uint64_t desc, uint64_t lin, uint64_t c, uam_status *ast)
{
    uam_cpu *cpu = env;
    x86_state *s = x86_st(cpu);
    (void)c;
    if (s->cr0 & (CR0_EM | CR0_TS)) {
        *ast = x86_raise(cpu, X86_EXC_NM, false, 0);
        return 0;
    }
    unsigned op = desc & 0xFF, modrm = (desc >> 8) & 0xFF;
    bool mem = (desc >> 16) & 1;
    fpu f = { cpu, s, (uint16_t)uam_cpu_reg_read(cpu, X86_OFF_FCW, 16),
              (uint16_t)uam_cpu_reg_read(cpu, X86_OFF_FSW, 16),
              (uint8_t)uam_cpu_reg_read(cpu, X86_OFF_FTW, 8),
              uam_fp_ctx_make(&uam_fp_x87, UAM_FP_RNE), false, false };
    f.c.rm = rc_mode[(f.fcw >> 10) & 3];
    f.c.prec = pc_bits[(f.fcw >> 8) & 3];
    uam_status st = UAM_OK;
    bool ok = mem ? mem_form(&f, op, (modrm >> 3) & 7, lin, &st) : reg_form(&f, op, modrm);
    if (!ok) {
        *ast = x86_raise(cpu, X86_EXC_UD, false, 0);
        return 0;
    }
    if (st != UAM_OK) {   /* a faulting access leaves the FPU as it was */
        *ast = st;
        return 0;
    }
    report(&f);
    if (f.fsw & ~f.fcw & 0x3F)
        f.fsw |= FSW_ES;
    s->fpu_op = (uint16_t)(((op & 7) << 8) | modrm);
    if (mem)
        s->fpu_dp = lin;
    uam_cpu_reg_write(cpu, X86_OFF_FCW, 16, f.fcw);
    uam_cpu_reg_write(cpu, X86_OFF_FSW, 16, f.fsw);
    uam_cpu_reg_write(cpu, X86_OFF_FTW, 8, f.ftw);
    return 0;
}
