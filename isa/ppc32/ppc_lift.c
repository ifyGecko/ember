/*
 * ppc_lift.c - PowerPC decoder and lifter.
 *
 * Shared by every PowerPC descriptor: the width of a GPR and where each register lies are
 * the descriptor's (ppc_layout, ppc.h). Registers, effective addresses, LR, CTR, carry,
 * overflow and CR0 are computed at that width (in a 64-bit processor's 32-bit mode with
 * the difference narrow() names); the word forms (word compares and traps, rotates and shifts,
 * word multiplies and divides, the XER and CR images) at 32 bits,
 * widened when they reach a GPR. The instructions only a 64-bit processor has (is64
 * below) are the doubleword loads, stores, rotates, shifts, multiplies, divides, compares
 * and traps, ldarx/stdcx., lwa, extsw and cntlzd; a 64-bit processor's word forms that do
 * more than widen (mullw's whole product, a rotate's doubled word under a mask that wraps,
 * rlwimi) have their cases beside the 32-bit ones.
 *
 * Covers the user instruction set of 32-bit implementations: integer arithmetic
 * with carry and overflow (XER[CA], XER[OV], XER[SO]) and record forms (CR0),
 * compares, logical, rotate and shift instructions, the condition register
 * instructions, branches with the count register, traps, every integer load and
 * store form (update, indexed, byte-reversed, multiple, string), lwarx/stwcx.,
 * the cache and synchronisation instructions, the time base, and the
 * floating-point loads and stores (arithmetic is F ops while the FPSCR enables no
 * exception, else ppc_fpu.c's helper, as are the forms left on it). Supervisor instructions (mfmsr/mtmsr, rfi, supervisor SPRs, segment
 * registers, the segment lookaside buffer, tlbie/tlbiel/tlbia/tlbsync, dcbi) take the privileged-instruction program
 * exception in problem state; cpu->priv carries MSR[PR] and MSR[FP] so that this
 * is decided when the block is lifted. The vector facility's instructions, on a hart that
 * has it, are ppc_vec.c's. Anything else (64-bit instructions on a 32-bit processor,
 * Book E) is an illegal instruction; so are, on a 64-bit processor, rfi and the segment
 * register instructions.
 *
 * The CPU model decides the rest: the classic MMU instructions (mfsr, mtsr,
 * mfsrin, mtsrin, tlbie, tlbia) exist only in the classic model, and the Book E
 * ones (rfci, rfmci, rfdi, wrtee, wrteei, tlbwe, tlbre, tlbsx, tlbivax, mfdcr,
 * mtdcr, mfdcrx, mtdcrx, icbt) only in Book E; isel where the model has it.
 *
 * Instruction fields are extracted with C shifts; comments use the PowerPC
 * books' bit numbering (bit 0 is the most significant).
 */
#include "uam/fp.h"

#include "ppc.h"

#define NONE UAM_REF_NONE

#define OPCD(i)  ((i) >> 26)
#define RD(i)    (((i) >> 21) & 31u)   /* also rS, frD, BO, TO, crbD */
#define RA(i)    (((i) >> 16) & 31u)   /* also BI, crbA */
#define RB(i)    (((i) >> 11) & 31u)   /* also SH, NB, crbB */
#define XO10(i)  (((i) >> 1) & 0x3FFu)
#define XO9(i)   (((i) >> 1) & 0x1FFu)
#define OE(i)    (((i) >> 10) & 1u)
#define RCB(i)   ((i) & 1u)
#define SIMM(i)  ((uint32_t)(int32_t)(int16_t)(i))   /* as a word; simm() as a register */
#define UIMM(i)  ((i) & 0xFFFFu)
#define CRFD(i)  (((i) >> 23) & 7u)
#define CRFS(i)  (((i) >> 18) & 7u)
#define FRC(i)   (((i) >> 6) & 31u)    /* frC of the A forms */
#define MB(i)    (((i) >> 6) & 31u)
#define ME(i)    (((i) >> 1) & 31u)
#define MDB(i)   ((((i) >> 6) & 31u) | (((i) >> 5) & 1u) << 5)    /* mb or me of the MD forms */
#define SH6(i)   ((((i) >> 11) & 31u) | (((i) >> 1) & 1u) << 5)   /* sh of the MD and XS forms */
#define SPRN(i)  ((((i) >> 16) & 31u) | (((i) >> 6) & 0x3E0u))

typedef enum { LIFT_SEQ, LIFT_DONE } lift_result;

typedef struct pl {
    uam_lift_ctx    *lc;
    uam_builder     *b;
    const ppc_state *s;
    const ppc_layout *lay;
    unsigned         rw;       /* lay->reg_bits: the width of a GPR */
    unsigned         aw;       /* the width of an address and of what CR0, CA, OV and the CTR
                                * test look at: rw, or 32 in 32-bit mode (narrow) */
    uint64_t         pc;
    uint32_t         raw;
    unsigned         priv;
    uam_ref          fp_env;   /* the block's float environment (f_env); NONE: not yet */
} pl;

/* ---- operand helpers --------------------------------------------------- */

static uam_ref imm(pl *L, uint64_t v) { return uam_imm(L->b, v); }
static uint64_t immval(pl *L, uam_ref r) { return L->b->imm[uam_ref_index(r)]; }

/* A 64-bit processor. */
static bool is64(const pl *L) { return L->rw == 64; }

/*
 * A 64-bit processor in 32-bit mode (MSR[SF] = 0; cpu->priv has it, so that a block is of
 * one mode). Every instruction exists and gives a GPR the value it gives in 64-bit mode,
 * the effective address an update form leaves in rA included. What differs: the address
 * memory is accessed at, a branch's target, the next instruction's address and so LR are
 * the low 32 bits with a zero high half; CR0 compares the result's low word with zero; CA
 * and OV of the additions and subtractions are those of the low words; and the CTR test
 * looks at the low word (all of CTR is decremented).
 */
static bool narrow(const pl *L) { return L->aw < L->rw; }

/* v at a register's width, as an immediate; an instruction's SIMM field so; an address. */
static uam_ref rimm(pl *L, uint64_t v) { return imm(L, v & uam_mask(L->rw)); }
static uam_ref simm(pl *L, uint32_t i) { return rimm(L, (uint64_t)(int64_t)(int16_t)i); }
static uint64_t addr(const pl *L, uint64_t a) { return a & uam_mask(L->aw); }
static uam_ref next_pc(pl *L) { return imm(L, addr(L, L->pc + 4)); }

/* An operation at a register's width, and at a word's. */
static uam_ref bin(pl *L, uam_opcode op, uam_ref a, uam_ref b) { return uam_binop(L->b, op, L->rw, a, b); }
static uam_ref bin32(pl *L, uam_opcode op, uam_ref a, uam_ref b) { return uam_binop(L->b, op, 32, a, b); }
static uam_ref bin64(pl *L, uam_opcode op, uam_ref a, uam_ref b) { return uam_binop(L->b, op, 64, a, b); }
static uam_ref bin8(pl *L, uam_opcode op, uam_ref a, uam_ref b) { return uam_binop(L->b, op, 8, a, b); }
static uam_ref bool_or(pl *L, uam_ref a, uam_ref b) { return uam_binop(L->b, UAM_OP_OR, 1, a, b); }
static uam_ref bool_and(pl *L, uam_ref a, uam_ref b) { return uam_binop(L->b, UAM_OP_AND, 1, a, b); }
static uam_ref notv(pl *L, uam_ref a) { return bin(L, UAM_OP_XOR, a, rimm(L, ~UINT64_C(0))); }

/* Width conversions; conversions need a temporary source, so immediates fold here. */
static uam_ref zx(pl *L, unsigned w, uam_ref v)
{
    if (uam_ref_is_imm(v))
        return imm(L, immval(L, v));
    return uam_unop(L->b, UAM_OP_ZEXT, w, v);
}

static uam_ref tr(pl *L, unsigned w, uam_ref v)
{
    if (uam_ref_is_imm(v))
        return imm(L, immval(L, v) & uam_mask(w));
    return uam_unop(L->b, UAM_OP_TRUNC, w, v);
}

/* Sign-extend the low `from` bits of a register value. */
static uam_ref sx_from(pl *L, uam_ref v, unsigned from)
{
    if (uam_ref_is_imm(v))
        return rimm(L, uam_sext(immval(L, v), from));
    return uam_unop(L->b, UAM_OP_SEXT, L->rw, uam_unop(L->b, UAM_OP_TRUNC, from, v));
}

/* A 32-bit result as a register value, zero- or sign-extended: itself where a GPR is 32
 * bits. */
static uam_ref wz(pl *L, uam_ref v) { return L->rw == 32 ? v : zx(L, L->rw, v); }
static uam_ref ws(pl *L, uam_ref v) { return L->rw == 32 ? v : uam_unop(L->b, UAM_OP_SEXT, L->rw, v); }

/* The address an access to effective address ea is made at. */
static uam_ref mem_ea(pl *L, uam_ref ea)
{
    if (!narrow(L))
        return ea;
    return uam_ref_is_imm(ea) ? imm(L, addr(L, immval(L, ea))) : bin(L, UAM_OP_AND, ea, imm(L, uam_mask(L->aw)));
}

static uam_ref gpr(pl *L, unsigned r) { return uam_get(L->b, L->rw, ppc_gpr_off(L->lay, r)); }
/* Its low word (the register file holds every register little-endian). */
static uam_ref gpr32(pl *L, unsigned r) { return uam_get(L->b, 32, ppc_gpr_off(L->lay, r)); }
/* Its low w bits, w 32 or a register's width. */
static uam_ref gpr_n(pl *L, unsigned w, unsigned r) { return w == 32 ? gpr32(L, r) : gpr(L, r); }
static uam_ref gpr0(pl *L, unsigned r) { return r ? gpr(L, r) : imm(L, 0); }   /* (rA|0) */
static void gpr_w(pl *L, unsigned r, uam_ref v) { uam_put(L->b, L->rw, ppc_gpr_off(L->lay, r), v, NONE); }

static uam_ref get8(pl *L, uint32_t off) { return uam_get(L->b, 8, off); }
static void put8(pl *L, uint32_t off, uam_ref v) { uam_put(L->b, 8, off, v, NONE); }

static void trap(pl *L, uam_ref guard, uint32_t cause, uam_ref tval)
{
    uam_trap(L->b, guard, UAM_TRAP_EXCEPTION, imm(L, cause), tval);
}

static lift_result illegal(pl *L)
{
    trap(L, NONE, PPC_TRAP_ILLEGAL, imm(L, L->raw));
    return LIFT_DONE;
}

static bool booke(const pl *L) { return ppc_booke(L->s); }

/* True (after emitting the exception) when the instruction is privileged here. */
static bool privileged(pl *L)
{
    if (!(L->priv & PPC_PRIV_PR))
        return false;
    trap(L, NONE, PPC_TRAP_PRIV, imm(L, L->raw));
    return true;
}

static uam_ref helper(pl *L, unsigned id, uam_ref a, uam_ref b)
{
    return uam_helper(L->b, &L->lc->cpu->isa->helpers, id, a, b, NONE, NONE);
}

/* ---- XER and CR -------------------------------------------------------- */

/* A CR field value: LT, GT or EQ of a against b, w bits wide, plus `so` (an 8-bit 0/1). */
static uam_ref cmp_field(pl *L, unsigned w, uam_ref a, uam_ref b, bool sign, uam_ref so)
{
    uam_opcode lt = sign ? UAM_OP_SLT : UAM_OP_ULT;
    uam_ref l = uam_binop(L->b, lt, w, a, b), g = uam_binop(L->b, lt, w, b, a);
    uam_ref v = uam_select(L->b, 8, l, imm(L, CR_LT), uam_select(L->b, 8, g, imm(L, CR_GT), imm(L, CR_EQ)));
    return bin8(L, UAM_OP_OR, v, so);
}

/* Rc = 1: CR0 from a result and XER[SO] (read after any OE update). */
static void record(pl *L, uam_ref r)
{
    put8(L, ppc_cr_off(L->lay, 0), cmp_field(L, L->aw, narrow(L) ? tr(L, 32, r) : r, imm(L, 0), true,
                                              get8(L, L->lay->so)));
}

/* OE = 1: XER[OV] = ov, XER[SO] |= ov. */
static void set_ov(pl *L, uam_ref ov)
{
    uam_ref o8 = zx(L, 8, ov);
    put8(L, L->lay->ov, o8);
    put8(L, L->lay->so, bin8(L, UAM_OP_OR, get8(L, L->lay->so), o8));
}

static void set_ca(pl *L, uam_ref ca) { put8(L, L->lay->ca, zx(L, 8, ca)); }

/* XER[CA] as a carry in, a register value. */
static uam_ref ca_in(pl *L) { return zx(L, L->rw, get8(L, L->lay->ca)); }

/* The XER and CR images: 32-bit values. */
static uam_ref xer_read(pl *L)
{
    uam_ref so = bin32(L, UAM_OP_SHL, zx(L, 32, get8(L, L->lay->so)), imm(L, 31));
    uam_ref ov = bin32(L, UAM_OP_SHL, zx(L, 32, get8(L, L->lay->ov)), imm(L, 30));
    uam_ref ca = bin32(L, UAM_OP_SHL, zx(L, 32, get8(L, L->lay->ca)), imm(L, 29));
    uam_ref bc = zx(L, 32, get8(L, L->lay->bc));
    return bin32(L, UAM_OP_OR, bin32(L, UAM_OP_OR, so, ov), bin32(L, UAM_OP_OR, ca, bc));
}

static void xer_write(pl *L, uam_ref v)
{
    put8(L, L->lay->so, tr(L, 8, bin32(L, UAM_OP_AND, bin32(L, UAM_OP_LSHR, v, imm(L, 31)), imm(L, 1))));
    put8(L, L->lay->ov, tr(L, 8, bin32(L, UAM_OP_AND, bin32(L, UAM_OP_LSHR, v, imm(L, 30)), imm(L, 1))));
    put8(L, L->lay->ca, tr(L, 8, bin32(L, UAM_OP_AND, bin32(L, UAM_OP_LSHR, v, imm(L, 29)), imm(L, 1))));
    put8(L, L->lay->bc, tr(L, 8, bin32(L, UAM_OP_AND, v, imm(L, 0x7F))));
}

/* CR bit `bi` (0 = CR0[LT]) as a 1-bit value. */
static uam_ref cr_bit(pl *L, unsigned bi)
{
    uam_ref f = get8(L, ppc_cr_off(L->lay, bi >> 2));
    return bin8(L, UAM_OP_NE, bin8(L, UAM_OP_AND, f, imm(L, 8u >> (bi & 3))), imm(L, 0));
}

static uam_ref cr_read(pl *L)
{
    uam_ref cr = imm(L, 0);
    for (unsigned f = 0; f < 8; f++) {
        uam_ref v = zx(L, 32, get8(L, ppc_cr_off(L->lay, f)));
        cr = bin32(L, UAM_OP_OR, cr, f == 7 ? v : bin32(L, UAM_OP_SHL, v, imm(L, 28 - 4 * f)));
    }
    return cr;
}

/* ---- arithmetic -------------------------------------------------------- */

/* r = a + b + cin (cin a 0/1 of a register's width); carry out and signed overflow as 1-bit values. */
static uam_ref add3(pl *L, uam_ref a, uam_ref b, uam_ref cin, uam_ref *carry, uam_ref *ov)
{
    if (narrow(L) && (carry || ov)) {   /* those of the low words' sum */
        uam_ref r = add3(L, a, b, cin, NULL, NULL);
        pl W = *L;
        W.rw = 32;
        add3(&W, tr(L, 32, a), tr(L, 32, b), tr(L, 32, cin), carry, ov);
        return r;
    }
    uam_ref s = bin(L, UAM_OP_ADD, a, b);
    if (uam_ref_is_imm(cin) && immval(L, cin) == 0) {
        if (carry) *carry = bin(L, UAM_OP_CARRY, a, b);
        if (ov)    *ov = bin(L, UAM_OP_SCARRY, a, b);
        return s;
    }
    uam_ref r = bin(L, UAM_OP_ADD, s, cin);
    if (carry)
        *carry = bool_or(L, bin(L, UAM_OP_CARRY, a, b), bin(L, UAM_OP_CARRY, s, cin));
    if (ov) /* the sign of the result differs from both operands' signs */
        *ov = bin(L, UAM_OP_SLT, bin(L, UAM_OP_AND, bin(L, UAM_OP_XOR, a, r), bin(L, UAM_OP_XOR, b, r)),
                  imm(L, 0));
    return r;
}

/* The XO-form add/subtract family. */
static lift_result lift_addsub(pl *L, uint32_t i, unsigned xo)
{
    uam_ref a = gpr(L, RA(i)), b = gpr(L, RB(i)), cin, ca = NONE, ov = NONE;
    bool sets_ca = true;
    switch (xo) {
    case 266: cin = imm(L, 0); sets_ca = false; break;                      /* add */
    case 10:  cin = imm(L, 0); break;                                       /* addc */
    case 138: cin = ca_in(L); break;                                         /* adde */
    case 234: b = rimm(L, ~UINT64_C(0)); cin = ca_in(L); break;                /* addme */
    case 202: b = imm(L, 0); cin = ca_in(L); break;                          /* addze */
    case 40:  a = notv(L, a); cin = imm(L, 1); sets_ca = false; break;      /* subf */
    case 8:   a = notv(L, a); cin = imm(L, 1); break;                       /* subfc */
    case 136: a = notv(L, a); cin = ca_in(L); break;                         /* subfe */
    case 232: a = notv(L, a); b = rimm(L, ~UINT64_C(0)); cin = ca_in(L); break; /* subfme */
    case 200: a = notv(L, a); b = imm(L, 0); cin = ca_in(L); break;          /* subfze */
    default:  a = notv(L, a); b = imm(L, 0); cin = imm(L, 1); sets_ca = false; break; /* neg */
    }
    uam_ref r = add3(L, a, b, cin, sets_ca ? &ca : NULL, OE(i) ? &ov : NULL);
    gpr_w(L, RD(i), r);
    if (sets_ca)
        set_ca(L, ca);
    if (OE(i))
        set_ov(L, ov);
    if (RCB(i))
        record(L, r);
    return LIFT_SEQ;
}

/* mullw on a 64-bit processor: the whole signed product of the low words; overflow when it
 * does not fit in 32 bits. */
static lift_result lift_mullw64(pl *L, uint32_t i)
{
    uam_ref r = bin64(L, UAM_OP_MUL, sx_from(L, gpr(L, RA(i)), 32), sx_from(L, gpr(L, RB(i)), 32));
    gpr_w(L, RD(i), r);
    if (OE(i))
        set_ov(L, bin64(L, UAM_OP_NE, r, sx_from(L, r, 32)));
    if (RCB(i))
        record(L, r);
    return LIFT_SEQ;
}

/* The multiplies and divides, on w-bit operands, by their word forms' XO (a doubleword
 * form's is two less). */
static lift_result lift_muldiv(pl *L, uint32_t i, unsigned w, unsigned xo)
{
    uam_builder *bl = L->b;
    uam_ref a = gpr_n(L, w, RA(i)), b = gpr_n(L, w, RB(i)), r, ov = NONE;
    switch (xo) {
    case 235: /* mullw, mulld: overflow when the high half is not the low half's sign */
        r = uam_binop(bl, UAM_OP_MUL, w, a, b);
        if (OE(i))
            ov = uam_binop(bl, UAM_OP_NE, w, uam_binop(bl, UAM_OP_MULHS, w, a, b),
                           uam_binop(bl, UAM_OP_ASHR, w, r, imm(L, w - 1)));
        break;
    case 75:  r = uam_binop(bl, UAM_OP_MULHS, w, a, b); break;   /* mulhw, mulhd */
    case 11:  r = uam_binop(bl, UAM_OP_MULHU, w, a, b); break;   /* mulhwu, mulhdu */
    case 491: /* divw, divd; the quotient of an overflowing division follows the IR (undefined here) */
        r = uam_binop(bl, UAM_OP_SDIV, w, a, b);
        if (OE(i))
            ov = bool_or(L, uam_binop(bl, UAM_OP_EQ, w, b, imm(L, 0)),
                         bool_and(L, uam_binop(bl, UAM_OP_EQ, w, a, imm(L, UINT64_C(1) << (w - 1))),
                                  uam_binop(bl, UAM_OP_EQ, w, b, imm(L, uam_mask(w)))));
        break;
    default:  /* divwu, divdu */
        r = uam_binop(bl, UAM_OP_UDIV, w, a, b);
        if (OE(i))
            ov = uam_binop(bl, UAM_OP_EQ, w, b, imm(L, 0));
        break;
    }
    if (w == 32)
        r = wz(L, r);   /* the high half: 0 (undefined here) */
    gpr_w(L, RD(i), r);
    if (OE(i) && xo != 75 && xo != 11)
        set_ov(L, ov);
    if (RCB(i))
        record(L, r);
    return LIFT_SEQ;
}

/* ---- rotate and shift -------------------------------------------------- */

static uint32_t rot_mask(unsigned mb, unsigned me)
{
    uint32_t a = 0xFFFFFFFFu >> mb, b = 0xFFFFFFFFu << (31 - me);
    return mb <= me ? (a & b) : (a | b);
}

static uam_ref rotl(pl *L, uam_ref v, uam_ref n)
{
    return bin32(L, UAM_OP_ROTR, v, bin32(L, UAM_OP_SUB, imm(L, 32), n));
}

/* Doubleword bits mb to me, wrapping past bit 63 when mb > me. */
static uint64_t rot_mask64(unsigned mb, unsigned me)
{
    uint64_t a = ~UINT64_C(0) >> mb, b = ~UINT64_C(0) << (63 - me);
    return mb <= me ? (a & b) : (a | b);
}

static uam_ref rotl64(pl *L, uam_ref v, uam_ref n)
{
    return bin64(L, UAM_OP_ROTR, v, bin64(L, UAM_OP_SUB, imm(L, 64), n));
}

/* The end of a rotate: r under the mask m, into rA (`insert`: rA's bits elsewhere stay). */
static lift_result rotate_end64(pl *L, uint32_t i, uam_ref r, uint64_t m, bool insert)
{
    r = bin64(L, UAM_OP_AND, r, imm(L, m));
    if (insert)
        r = bin64(L, UAM_OP_OR, r, bin64(L, UAM_OP_AND, gpr(L, RA(i)), imm(L, ~m)));
    gpr_w(L, RA(i), r);
    if (RCB(i))
        record(L, r);
    return LIFT_SEQ;
}

/* The word rotates of a 64-bit processor: the rotated low word stands in both halves of
 * the doubleword the mask, bits MB + 32 to ME + 32, applies to. One that does not wrap
 * leaves only the low half's. */
static lift_result lift_rotate_word64(pl *L, uint32_t i)
{
    uam_ref n = OPCD(i) == 23 ? bin32(L, UAM_OP_AND, gpr32(L, RB(i)), imm(L, 31)) : imm(L, RB(i));
    uam_ref r = zx(L, 64, bin32(L, UAM_OP_ROTR, gpr32(L, RD(i)), bin32(L, UAM_OP_SUB, imm(L, 32), n)));
    if (MB(i) > ME(i))
        r = bin64(L, UAM_OP_OR, r, bin64(L, UAM_OP_SHL, r, imm(L, 32)));
    return rotate_end64(L, i, r, rot_mask64(MB(i) + 32, ME(i) + 32), OPCD(i) == 20);
}

/* Opcode 30, the doubleword rotates. */
static lift_result lift_op30(pl *L, uint32_t i)
{
    const unsigned mbe = MDB(i), sh = SH6(i);
    uam_ref rs = gpr(L, RD(i));
    switch ((i >> 2) & 7) {
    case 0: return rotate_end64(L, i, rotl64(L, rs, imm(L, sh)), rot_mask64(mbe, 63), false);       /* rldicl */
    case 1: return rotate_end64(L, i, rotl64(L, rs, imm(L, sh)), rot_mask64(0, mbe), false);        /* rldicr */
    case 2: return rotate_end64(L, i, rotl64(L, rs, imm(L, sh)), rot_mask64(mbe, 63 - sh), false);  /* rldic */
    case 3: return rotate_end64(L, i, rotl64(L, rs, imm(L, sh)), rot_mask64(mbe, 63 - sh), true);   /* rldimi */
    case 4: { /* rldcl, rldcr */
        uam_ref n = bin64(L, UAM_OP_AND, gpr(L, RB(i)), imm(L, 63));
        return rotate_end64(L, i, rotl64(L, rs, n), (i & 2) ? rot_mask64(0, mbe) : rot_mask64(mbe, 63),
                            false);
    }
    default: return illegal(L);
    }
}

static lift_result lift_rotate(pl *L, uint32_t i)
{
    if (is64(L))
        return lift_rotate_word64(L, i);
    uint32_t m = rot_mask(MB(i), ME(i));
    uam_ref rs = gpr32(L, RD(i)), r;
    switch (OPCD(i)) {
    case 20: { /* rlwimi */
        uam_ref rot = rotl(L, rs, imm(L, RB(i)));
        r = bin32(L, UAM_OP_OR, bin32(L, UAM_OP_AND, rot, imm(L, m)),
                bin32(L, UAM_OP_AND, gpr32(L, RA(i)), imm(L, ~m)));
        break;
    }
    case 21: /* rlwinm */
        r = bin32(L, UAM_OP_AND, rotl(L, rs, imm(L, RB(i))), imm(L, m));
        break;
    default: /* rlwnm */
        r = bin32(L, UAM_OP_AND, rotl(L, rs, bin32(L, UAM_OP_AND, gpr32(L, RB(i)), imm(L, 31))), imm(L, m));
        break;
    }
    gpr_w(L, RA(i), r);
    if (RCB(i))
        record(L, r);
    return LIFT_SEQ;
}

/* sraw / srawi, srad / sradi (w the operand's width): CA is set when the source is negative and 1 bits were shifted out. */
static void lift_sra(pl *L, uint32_t i, unsigned w, uam_ref n)
{
    uam_builder *b = L->b;
    uam_ref rs = gpr_n(L, w, RD(i));
    uam_ref r = uam_binop(b, UAM_OP_ASHR, w, rs, n);
    uam_ref lost = uam_binop(b, UAM_OP_XOR, w, uam_binop(b, UAM_OP_SHL, w, imm(L, uam_mask(w)), n),
                             imm(L, uam_mask(w)));
    uam_ref ca = bool_and(L, uam_binop(b, UAM_OP_SLT, w, rs, imm(L, 0)),
                          uam_binop(b, UAM_OP_NE, w, uam_binop(b, UAM_OP_AND, w, rs, lost), imm(L, 0)));
    if (w == 32)
        r = ws(L, r);
    gpr_w(L, RA(i), r);
    set_ca(L, ca);
    if (RCB(i))
        record(L, r);
}

/* ---- loads and stores -------------------------------------------------- */

static uam_ref ea_d(pl *L, uint32_t i)
{
    return RA(i) ? bin(L, UAM_OP_ADD, gpr(L, RA(i)), simm(L, i)) : simm(L, i);
}

/* The DS forms' displacement: a multiple of 4, the two low bits being opcode. */
static uam_ref ea_ds(pl *L, uint32_t i) { return ea_d(L, i & ~UINT32_C(3)); }

static uam_ref ea_x(pl *L, uint32_t i)
{
    return RA(i) ? bin(L, UAM_OP_ADD, gpr(L, RA(i)), gpr(L, RB(i))) : gpr(L, RB(i));
}

/* Load w bits into rD (sign-extended if `sign`), then rA = EA for update forms. */
static lift_result load(pl *L, uint32_t i, uam_ref ea, unsigned w, bool sign, bool update, unsigned order)
{
    if (update && RA(i) == 0)
        return illegal(L);
    uam_ref v = uam_ld(L->b, w, order, mem_ea(L, ea), NONE);
    if (w < L->rw)
        v = uam_unop(L->b, sign ? UAM_OP_SEXT : UAM_OP_ZEXT, L->rw, v);
    gpr_w(L, RD(i), v);
    if (update)
        gpr_w(L, RA(i), ea);
    return LIFT_SEQ;
}

static lift_result store(pl *L, uint32_t i, uam_ref ea, unsigned w, bool update, unsigned order)
{
    if (update && RA(i) == 0)
        return illegal(L);
    uam_ref v = gpr(L, RD(i));
    uam_st(L->b, w, order, mem_ea(L, ea), w < L->rw ? tr(L, w, v) : v, NONE);
    if (update)
        gpr_w(L, RA(i), ea);
    return LIFT_SEQ;
}

/* lwarx, ldarx: load w bits with a reservation. */
static lift_result load_reserved(pl *L, uint32_t i, unsigned w)
{
    uam_ref v = uam_ld(L->b, w, UAM_ACC_BE | UAM_ACC_ALIGNED | UAM_ACC_X, mem_ea(L, ea_x(L, i)), NONE);
    gpr_w(L, RD(i), w == 32 ? wz(L, v) : v);
    return LIFT_SEQ;
}

/* stwcx., stdcx.: CR0 = 0 0 stored SO. */
static lift_result store_conditional(pl *L, uint32_t i, unsigned w)
{
    uam_ref ok = uam_stx(L->b, w, UAM_ACC_BE | UAM_ACC_ALIGNED, mem_ea(L, ea_x(L, i)),
                        gpr_n(L, w, RD(i)), NONE);
    put8(L, ppc_cr_off(L->lay, 0), bin8(L, UAM_OP_OR, uam_select(L->b, 8, ok, imm(L, CR_EQ), imm(L, 0)),
                                get8(L, L->lay->so)));
    return LIFT_SEQ;
}

/* lmw / stmw: registers rD..r31 from or to consecutive words (word aligned). */
static lift_result lift_multiple(pl *L, uint32_t i, bool st)
{
    uam_ref ea = ea_d(L, i);
    unsigned r0 = RD(i);
    uam_ref v[32];
    for (unsigned r = r0; r < 32; r++) {
        uam_ref a = mem_ea(L, r == r0 ? ea : bin(L, UAM_OP_ADD, ea, imm(L, 4 * (r - r0))));
        if (st)
            uam_st(L->b, 32, UAM_ACC_BE | UAM_ACC_ALIGNED, a, gpr32(L, r), NONE);
        else
            v[r] = uam_ld(L->b, 32, UAM_ACC_BE | UAM_ACC_ALIGNED, a, NONE);
    }
    if (!st)
        for (unsigned r = r0; r < 32; r++)
            gpr_w(L, r, wz(L, v[r]));
    return LIFT_SEQ;
}

/* lswi / stswi: nb bytes from or to registers rD, rD+1, ... (wrapping to r0), four
 * bytes per register from its most significant end; a load zeroes the bytes of the
 * last register it does not reach. */
static lift_result lift_string_imm(pl *L, uint32_t i, bool st)
{
    unsigned nb = RB(i) ? RB(i) : 32;
    uam_ref ea = gpr0(L, RA(i));
    uam_ref acc[8];
    unsigned nregs = (nb + 3) / 4;
    for (unsigned k = 0; k < nb; k++) {
        unsigned r = (RD(i) + k / 4) & 31, sh = 24 - 8 * (k & 3);
        uam_ref a = mem_ea(L, k ? bin(L, UAM_OP_ADD, ea, imm(L, k)) : ea);
        if (st) {
            uam_ref byte = bin32(L, UAM_OP_AND, bin32(L, UAM_OP_LSHR, gpr32(L, r), imm(L, sh)), imm(L, 0xFF));
            uam_st(L->b, 8, UAM_ACC_BE, a, tr(L, 8, byte), NONE);
        } else {
            uam_ref byte = bin32(L, UAM_OP_SHL, zx(L, 32, uam_ld(L->b, 8, UAM_ACC_BE, a, NONE)), imm(L, sh));
            acc[k / 4] = (k & 3) ? bin32(L, UAM_OP_OR, acc[k / 4], byte) : byte;
        }
    }
    if (!st)
        for (unsigned n = 0; n < nregs; n++)
            gpr_w(L, (RD(i) + n) & 31, wz(L, acc[n]));
    return LIFT_SEQ;
}

/* dcbz: clear the cache block that contains EA. */
static lift_result lift_dcbz(pl *L, uint32_t i)
{
    unsigned line = L->s->cfg.cache_block;
    uam_ref base = bin(L, UAM_OP_AND, ea_x(L, i), imm(L, addr(L, ~(uint64_t)(line - 1))));
    for (unsigned k = 0; k < line; k += 8)
        uam_st(L->b, 64, UAM_ACC_BE, k ? bin(L, UAM_OP_ADD, base, imm(L, k)) : base, imm(L, 0), NONE);
    return LIFT_SEQ;
}

/* ---- floating point ---------------------------------------------------- */

/* False (after emitting the exception) when FP instructions cannot run here. */
static bool fp_usable(pl *L)
{
    if (!L->s->cfg.fpu) {
        illegal(L);
        return false;
    }
    if (!(L->priv & PPC_PRIV_FP)) {
        trap(L, NONE, PPC_TRAP_FPU, imm(L, 0));
        return false;
    }
    return true;
}

static uam_ref fpr(pl *L, unsigned r) { return uam_get(L->b, 64, ppc_fpr_off(L->lay, r)); }
static void fpr_w(pl *L, unsigned r, uam_ref v) { uam_put(L->b, 64, ppc_fpr_off(L->lay, r), v, NONE); }

/* lfs/lfd and their update and indexed forms. */
static lift_result fp_load(pl *L, uint32_t i, uam_ref ea, bool dbl, bool update)
{
    if (!fp_usable(L))
        return LIFT_DONE;
    if (update && RA(i) == 0)
        return illegal(L);
    uam_ref v = uam_ld(L->b, dbl ? 64 : 32, UAM_ACC_BE, mem_ea(L, ea), NONE);
    if (!dbl)
        v = helper(L, PPC_HELPER_SP2DP, v, NONE);
    fpr_w(L, RD(i), v);
    if (update)
        gpr_w(L, RA(i), ea);
    return LIFT_SEQ;
}

/* stfs/stfd/stfiwx and their update and indexed forms. */
static lift_result fp_store(pl *L, uint32_t i, uam_ref ea, unsigned kind, bool update)
{
    if (!fp_usable(L))
        return LIFT_DONE;
    if (update && RA(i) == 0)
        return illegal(L);
    uam_ref v = fpr(L, RD(i)), a = mem_ea(L, ea);
    if (kind == 0)          /* single */
        uam_st(L->b, 32, UAM_ACC_BE, a, helper(L, PPC_HELPER_DP2SP, v, NONE), NONE);
    else if (kind == 1)     /* double */
        uam_st(L->b, 64, UAM_ACC_BE, a, v, NONE);
    else                    /* stfiwx: the low word */
        uam_st(L->b, 32, UAM_ACC_BE, a, uam_unop(L->b, UAM_OP_TRUNC, 32, v), NONE);
    if (update)
        gpr_w(L, RA(i), ea);
    return LIFT_SEQ;
}

/*
 * Floating point on F ops (REDESIGN 20.10). While the FPSCR enables no exception (the
 * code key's PPC_KEY_FPTRAP clear) a form whose FPSCR effect the fold (ppc_fp_fold) can
 * give is lifted to F ops on the PowerPC rule set (uam_fp_ppc), each reporting what the
 * form replaces (ir.h, cpu.h): the arithmetic forms, the multiply-adds, frsp and fcfid a
 * result report (UAM_F_REPORT and UAM_F_RCLASS: FR, FI and FPRF), fctiw, fctiwz, fctid and
 * fctidz a flags report (UAM_F_REPORT: FR and FI), fcmpu and fcmpo a compare report
 * (UAM_F_RCMP: FPCC alone).
 * The fold raises the exception bits and FX from the accumulated flags, replaces those
 * fields from the reports and summarises VX and FEX, as the helper does. A single-precision
 * result is rounded once to binary32 and delivered as its binary64 in the same call
 * (UAM_F_RF32 and UAM_F_WIDEN). Every other form stays on the helper, and so does every
 * form while an exception is enabled (decision 5): the record forms (Rc = 1: CR1 copies the
 * FPSCR, which the helper folds first), the FPSCR instructions, fres and frsqrte (their FR
 * and FI are the helper's own), fsel.
 */

/* The environment of the FPSCR (UAM_F_ENV): RN is the core's rounding mode as it stands
 * (nearest, zero, +inf, -inf); OE and UE, the wrapped results, are clear wherever F ops
 * run. One per block: only the helper's FPSCR instructions change RN. */
_Static_assert(UAM_FP_RNE == 0 && UAM_FP_RTZ == 1 && UAM_FP_RUP == 2 && UAM_FP_RDN == 3,
               "FPSCR[RN] is the core's rounding mode");
static uam_ref f_env(pl *L)
{
    if (uam_ref_is_none(L->fp_env))
        L->fp_env = bin32(L, UAM_OP_AND, uam_get(L->b, 32, L->lay->fpscr), imm(L, 3));
    return L->fp_env;
}

/* A form of opcode 59 or 63 on F ops; false: it stays on the helper. */
static bool lift_fop(pl *L, uint32_t i)
{
    if (RCB(i))
        return false;
    uam_builder *b = L->b;
    const unsigned xo = XO10(i);
    if ((xo & 0x1F) >= 16) {   /* the A forms: frD = frA op frB, frA * frC [+-] frB */
        /* single (opcode 59): rounded once to binary32, delivered as its binary64 */
        const uint32_t aux = UAM_F_REPORT | UAM_F_RCLASS
                           | (OPCD(i) == 59 ? UAM_F_RF32 | UAM_F_WIDEN : 0);
        uam_opcode op;
        unsigned neg = 0;
        switch (xo & 0x1F) {
        case 18: op = UAM_OP_FDIV; break;
        case 20: op = UAM_OP_FSUB; break;
        case 21: op = UAM_OP_FADD; break;
        case 22: op = UAM_OP_FSQRT; break;
        case 25: op = UAM_OP_FMUL; break;
        case 28: op = UAM_OP_FMA; neg = UAM_FP_NEG_ADDEND; break;                       /* fmsub */
        case 29: op = UAM_OP_FMA; break;                                                /* fmadd */
        case 30: op = UAM_OP_FMA; neg = UAM_FP_NEG_ADDEND | UAM_FP_NEG_RESULT; break;   /* fnmsub */
        case 31: op = UAM_OP_FMA; neg = UAM_FP_NEG_RESULT; break;                       /* fnmadd */
        default: return false;   /* fsel, fres, frsqrte */
        }
        uam_ref e = f_env(L), v;
        if (op == UAM_OP_FMA)   /* frA * frC + frB, NaNs in the order frA, frB, frC */
            v = uam_fma(b, 64, aux | UAM_F_FMA(UAM_FP_ORDER_ADB | neg), fpr(L, RA(i)),
                        fpr(L, FRC(i)), fpr(L, RB(i)), e);
        else if (op == UAM_OP_FSQRT)
            v = uam_fop(b, op, 64, aux, fpr(L, RB(i)), NONE, e);
        else
            v = uam_fop(b, op, 64, aux, fpr(L, RA(i)), fpr(L, op == UAM_OP_FMUL ? FRC(i) : RB(i)), e);
        fpr_w(L, RD(i), v);
        return true;
    }
    if (OPCD(i) != 63)
        return false;
    switch (xo) {
    case 12: /* frsp: rounded to binary32, delivered as its binary64 */
        fpr_w(L, RD(i), uam_fop(b, UAM_OP_FCVT, 64, UAM_F_REPORT | UAM_F_RCLASS | UAM_F_WIDEN,
                                fpr(L, RB(i)), NONE, f_env(L)));
        return true;
    case 0: case 32: { /* fcmpu, fcmpo: CR field crfD and FPCC; fcmpo signals on any NaN */
        uam_ref r = uam_fop(b, UAM_OP_FCMP, 64, UAM_F_RCMP | (xo == 32 ? UAM_F_SIGNALLING : 0),
                            fpr(L, RA(i)), fpr(L, RB(i)), NONE);
        /* the outcome (less, equal, greater, unordered) to 8, 2, 4, 1 */
        uam_ref sh = bin32(L, UAM_OP_SHL, zx(L, 32, r), imm(L, 2));
        put8(L, ppc_cr_off(L->lay, CRFD(i)),
             tr(L, 8, bin32(L, UAM_OP_AND, bin32(L, UAM_OP_LSHR, imm(L, 0x1428), sh), imm(L, 0xF))));
        return true;
    }
    case 814: case 815: { /* fctid, fctidz: to a signed doubleword, saturating; a NaN gives the
                           * most negative one; FPRF kept */
        const uint64_t sign = UINT64_C(1) << 63;
        uam_ref e = f_env(L), x = fpr(L, RB(i));
        uam_ref v = uam_fop(b, UAM_OP_FTOI, 64,
                            UAM_F_REPORT | UAM_F_SIGNED | UAM_F_I64 | (xo == 815 ? UAM_F_TRUNC : 0),
                            x, NONE, e);
        uam_ref nan = uam_binop(b, UAM_OP_ULT, 64, imm(L, UINT64_C(0x7FF0000000000000)),
                                uam_binop(b, UAM_OP_AND, 64, x, imm(L, ~sign)));
        fpr_w(L, RD(i), uam_select(b, 64, nan, imm(L, sign), v));
        return true;
    }
    case 846: /* fcfid: from a signed doubleword */
        fpr_w(L, RD(i), uam_fop(b, UAM_OP_FFROMI, 64, UAM_F_REPORT | UAM_F_RCLASS | UAM_F_SIGNED | UAM_F_I64,
                                fpr(L, RB(i)), NONE, f_env(L)));
        return true;
    case 14: case 15: { /* fctiw, fctiwz: to a signed word, saturating; FPRF kept */
        /* frD's low word is the integer, its high word 0xFFF80000; a NaN gives
         * 0x0000000080000000 */
        const uint64_t sign = UINT64_C(1) << 63, exp = UINT64_C(0x7FF0000000000000);
        uam_ref e = f_env(L), x = fpr(L, RB(i));
        uam_ref v = uam_fop(b, UAM_OP_FTOI, 64,
                            UAM_F_REPORT | UAM_F_SIGNED | (XO10(i) == 15 ? UAM_F_TRUNC : 0),
                            x, NONE, e);
        uam_ref nan = uam_binop(b, UAM_OP_ULT, 64, imm(L, exp),
                                uam_binop(b, UAM_OP_AND, 64, x, imm(L, ~sign)));
        uam_ref r = uam_binop(b, UAM_OP_OR, 64, uam_unop(b, UAM_OP_ZEXT, 64, v),
                              imm(L, UINT64_C(0xFFF8000000000000)));
        fpr_w(L, RD(i), uam_select(b, 64, nan, imm(L, 0x80000000u), r));
        return true;
    }
    default:
        return false;
    }
}

/* Opcodes 59 and 63. Moves without Rc are plain bit operations; everything else
 * (arithmetic, rounding, conversions, compares, FPSCR) runs in the FP helper. */
static lift_result lift_fp_arith(pl *L, uint32_t i)
{
    unsigned xo = XO10(i);
    bool a_form = (xo & 0x1F) >= 16;
    if (OPCD(i) == 59) {
        switch (xo & 0x1F) {
        case 18: case 20: case 21: case 22: case 24: case 25: case 28: case 29: case 30: case 31:
            if (a_form)
                break;
            /* fall through */
        default:
            return illegal(L);
        }
    } else if (a_form) {
        switch (xo & 0x1F) {
        case 18: case 20: case 21: case 22: case 23: case 25: case 26: case 28: case 29: case 30: case 31:
            break;
        default:
            return illegal(L);
        }
    } else {
        switch (xo) {
        case 0: case 12: case 14: case 15: case 32: case 38: case 64: case 70: case 134: case 583:
        case 711: case 40: case 72: case 136: case 264:
            break;
        case 814: case 815: case 846: /* fctid, fctidz, fcfid */
            if (!is64(L))
                return illegal(L);
            break;
        default:
            return illegal(L);
        }
    }
    if (!fp_usable(L))
        return LIFT_DONE;
    if (OPCD(i) == 63 && !a_form && !RCB(i) && (xo == 40 || xo == 72 || xo == 136 || xo == 264)) {
        uam_ref v = fpr(L, RB(i));
        const uint64_t sign = UINT64_C(1) << 63;
        switch (xo) {
        case 40:  v = uam_binop(L->b, UAM_OP_XOR, 64, v, imm(L, sign)); break;   /* fneg */
        case 136: v = uam_binop(L->b, UAM_OP_OR, 64, v, imm(L, sign)); break;    /* fnabs */
        case 264: v = uam_binop(L->b, UAM_OP_AND, 64, v, imm(L, ~sign)); break;  /* fabs */
        default:  break;                                                           /* fmr */
        }
        fpr_w(L, RD(i), v);
        return LIFT_SEQ;
    }
    if (!(L->lc->cpu->code_key & PPC_KEY_FPTRAP) && lift_fop(L, i))
        return LIFT_SEQ;
    helper(L, PPC_HELPER_FP, imm(L, i), NONE);
    L->fp_env = NONE;   /* an FPSCR instruction may change RN */
    return LIFT_SEQ;
}

/* ---- the vector facility ------------------------------------------------ */

/* An instruction of opcode 4 or 31 that nothing else is. With MSR[VEC] = 0 the vector
 * instructions but the data-stream touches are unavailable. */
static lift_result lift_vec(pl *L, uint32_t i)
{
    const ppc_vec_form f = L->s->cfg.altivec ? ppc_vec_decode(i, L->s->cfg.extras) : PPC_VEC_NONE;
    if (f == PPC_VEC_NONE)
        return illegal(L);
    if (f != PPC_VEC_STREAM && !(L->priv & PPC_PRIV_VEC)) {
        trap(L, NONE, PPC_TRAP_VEC, imm(L, 0));
        return LIFT_DONE;
    }
    ppc_vec_lift(L->b, L->lay, &L->lc->cpu->isa->helpers, i, f == PPC_VEC_EA ? mem_ea(L, ea_x(L, i)) : NONE);
    return LIFT_SEQ;
}

/* ---- branches ---------------------------------------------------------- */

/* The condition of a bc/bclr/bcctr, decrementing CTR when BO says so. NONE means
 * always taken. */
static uam_ref branch_cond(pl *L, unsigned bo, unsigned bi, bool may_decrement)
{
    uam_ref c = NONE;
    if (!(bo & 4) && may_decrement) {
        uam_ref ctr = bin(L, UAM_OP_SUB, uam_get(L->b, L->rw, L->lay->ctr), imm(L, 1));
        uam_put(L->b, L->rw, L->lay->ctr, ctr, NONE);
        c = uam_binop(L->b, (bo & 2) ? UAM_OP_EQ : UAM_OP_NE, L->aw, narrow(L) ? tr(L, 32, ctr) : ctr, imm(L, 0));
    }
    if (!(bo & 16)) {
        uam_ref bit = cr_bit(L, bi);
        if (!(bo & 8))
            bit = uam_binop(L->b, UAM_OP_XOR, 1, bit, imm(L, 1));
        c = uam_ref_is_none(c) ? bit : bool_and(L, c, bit);
    }
    return c;
}

static lift_result finish_branch(pl *L, uam_ref cond, uam_ref target, uam_exit_kind kind)
{
    if (uam_ref_is_none(cond)) {
        uam_exit(L->b, NONE, target, kind);
    } else {
        uam_exit(L->b, cond, target, kind);
        uam_exit(L->b, NONE, next_pc(L), UAM_EXIT_JUMP);
    }
    return LIFT_DONE;
}

static lift_result lift_b(pl *L, uint32_t i)
{
    uint64_t li = (uint64_t)(int64_t)((int32_t)(i << 6) >> 6) & ~UINT64_C(3);
    uint64_t tgt = addr(L, ((i & 2) ? 0 : L->pc) + li);
    if (i & 1)
        uam_put(L->b, L->rw, L->lay->lr, next_pc(L), NONE);
    uam_exit(L->b, NONE, imm(L, tgt), (i & 1) ? UAM_EXIT_CALL : UAM_EXIT_JUMP);
    return LIFT_DONE;
}

static lift_result lift_bc(pl *L, uint32_t i)
{
    uint64_t bd = (uint64_t)(int64_t)(int16_t)(i & 0xFFFCu);
    uint64_t tgt = addr(L, ((i & 2) ? 0 : L->pc) + bd);
    uam_ref c = branch_cond(L, RD(i), RA(i), true);
    if (i & 1)
        uam_put(L->b, L->rw, L->lay->lr, next_pc(L), NONE);
    return finish_branch(L, c, imm(L, tgt), (i & 1) ? UAM_EXIT_CALL : UAM_EXIT_JUMP);
}

/* bclr (to LR, read before LK replaces it) and bcctr (no CTR decrement). */
static lift_result lift_bcreg(pl *L, uint32_t i, bool to_lr)
{
    uam_ref tgt = bin(L, UAM_OP_AND, uam_get(L->b, L->rw, to_lr ? L->lay->lr : L->lay->ctr),
                      imm(L, addr(L, ~UINT64_C(3))));
    uam_ref c = branch_cond(L, RD(i), RA(i), to_lr);
    if (i & 1)
        uam_put(L->b, L->rw, L->lay->lr, next_pc(L), NONE);
    /* Hints for analysis: a branch to LR that does not link is a return, taken or not. */
    uam_exit_kind kind = (i & 1) ? UAM_EXIT_CALL : to_lr ? UAM_EXIT_RET : UAM_EXIT_JUMP;
    return finish_branch(L, c, tgt, kind);
}

/* ---- opcode 19: CR logic, branches to registers, rfi, isync ----------- */

static lift_result lift_cr_logic(pl *L, uint32_t i, unsigned xo)
{
    uam_ref a = cr_bit(L, RA(i)), b = cr_bit(L, RB(i)), r;
    switch (xo) {
    case 257: r = bool_and(L, a, b); break;                                              /* crand */
    case 449: r = bool_or(L, a, b); break;                                               /* cror */
    case 193: r = uam_binop(L->b, UAM_OP_XOR, 1, a, b); break;                           /* crxor */
    case 225: r = uam_binop(L->b, UAM_OP_XOR, 1, bool_and(L, a, b), imm(L, 1)); break;   /* crnand */
    case 33:  r = uam_binop(L->b, UAM_OP_XOR, 1, bool_or(L, a, b), imm(L, 1)); break;    /* crnor */
    case 289: r = uam_binop(L->b, UAM_OP_EQ, 1, a, b); break;                            /* creqv */
    case 129: r = bool_and(L, a, uam_binop(L->b, UAM_OP_XOR, 1, b, imm(L, 1))); break;   /* crandc */
    default:  r = bool_or(L, a, uam_binop(L->b, UAM_OP_XOR, 1, b, imm(L, 1))); break;    /* crorc */
    }
    unsigned d = RD(i), bit = 8u >> (d & 3);
    uam_ref f = get8(L, ppc_cr_off(L->lay, d >> 2));
    uam_ref nv = bin8(L, UAM_OP_OR, bin8(L, UAM_OP_AND, f, imm(L, ~bit & 0xFFu)),
                      uam_select(L->b, 8, r, imm(L, bit), imm(L, 0)));
    put8(L, ppc_cr_off(L->lay, d >> 2), nv);
    return LIFT_SEQ;
}

static lift_result lift_op19(pl *L, uint32_t i)
{
    unsigned xo = XO10(i);
    switch (xo) {
    case 0: /* mcrf */
        put8(L, ppc_cr_off(L->lay, CRFD(i)), get8(L, ppc_cr_off(L->lay, CRFS(i))));
        return LIFT_SEQ;
    case 16:  return lift_bcreg(L, i, true);     /* bclr */
    case 528: return lift_bcreg(L, i, false);    /* bcctr */
    case 33: case 129: case 193: case 225: case 257: case 289: case 417: case 449:
        return lift_cr_logic(L, i, xo);
    case 18: case 50: /* rfid of a 64-bit processor, rfi of a 32-bit one */
        if (is64(L) != (xo == 18))
            return illegal(L);
        if (privileged(L))
            return LIFT_DONE;
        uam_exit(L->b, NONE, helper(L, PPC_HELPER_RFI, NONE, NONE), UAM_EXIT_EXC_RETURN);
        return LIFT_DONE;
    case 51: case 38: case 39: { /* rfci, rfmci, rfdi (Book E) */
        const uam_ppc_booke_config *c = &L->s->cfg.booke;
        if (!booke(L) || (xo == 38 && !c->mcheck_mcsrr) || (xo == 39 && !c->debug_dsrr))
            return illegal(L);
        if (privileged(L))
            return LIFT_DONE;
        unsigned h = xo == 51 ? PPC_HELPER_RFCI : xo == 38 ? PPC_HELPER_RFMCI : PPC_HELPER_RFDI;
        uam_exit(L->b, NONE, helper(L, h, NONE, NONE), UAM_EXIT_EXC_RETURN);
        return LIFT_DONE;
    }
    case 150: /* isync: context synchronising */
        uam_fence(L->b, UAM_FENCE_INSN);
        uam_exit(L->b, NONE, next_pc(L), UAM_EXIT_JUMP);
        return LIFT_DONE;
    default:
        return illegal(L);
    }
}

/* ---- opcode 31 --------------------------------------------------------- */

/* Trap when a compares with b, w bits wide, as TO says. */
static lift_result lift_tw(pl *L, unsigned w, unsigned to, uam_ref a, uam_ref b)
{
    if (to == 0)
        return LIFT_SEQ;
    if ((to & 0x1C) == 0x1C || (to & 0x07) == 0x07 || to == 0x1F) {   /* always */
        trap(L, NONE, PPC_TRAP_TRAP, imm(L, L->raw));
        return LIFT_DONE;
    }
    uam_ref c = NONE;
    const struct { unsigned bit; uam_opcode op; bool swap; } t[] = {
        { 16, UAM_OP_SLT, false }, { 8, UAM_OP_SLT, true }, { 4, UAM_OP_EQ, false },
        { 2, UAM_OP_ULT, false }, { 1, UAM_OP_ULT, true },
    };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(t); k++) {
        if (!(to & t[k].bit))
            continue;
        uam_ref x = t[k].swap ? uam_binop(L->b, t[k].op, w, b, a) : uam_binop(L->b, t[k].op, w, a, b);
        c = uam_ref_is_none(c) ? x : bool_or(L, c, x);
    }
    trap(L, c, PPC_TRAP_TRAP, imm(L, L->raw));
    return LIFT_SEQ;
}

static lift_result lift_mfspr(pl *L, uint32_t i, unsigned n)
{
    uam_ref v;
    switch (n) {
    case SPR_XER: v = wz(L, xer_read(L)); break;
    case SPR_LR:  v = uam_get(L->b, L->rw, L->lay->lr); break;
    case SPR_CTR: v = uam_get(L->b, L->rw, L->lay->ctr); break;
    case SPR_VRSAVE:   /* in any state, whatever MSR[VEC] */
        if (L->s->cfg.altivec) {
            v = wz(L, uam_get(L->b, 32, L->lay->vrsave));
            break;
        }
        /* fall through */
    default:
        if (SPR_PRIVILEGED(n) && privileged(L))
            return LIFT_DONE;
        v = uam_sysrd(L->b, L->rw, n, NONE);
        break;
    }
    gpr_w(L, RD(i), v);
    return LIFT_SEQ;
}

static lift_result lift_mtspr(pl *L, uint32_t i, unsigned n)
{
    uam_ref v = n == SPR_XER ? gpr32(L, RD(i)) : gpr(L, RD(i));
    switch (n) {
    case SPR_XER: xer_write(L, v); return LIFT_SEQ;
    case SPR_LR:  uam_put(L->b, L->rw, L->lay->lr, v, NONE); return LIFT_SEQ;
    case SPR_CTR: uam_put(L->b, L->rw, L->lay->ctr, v, NONE); return LIFT_SEQ;
    case SPR_VRSAVE:
        if (L->s->cfg.altivec) {
            uam_put(L->b, 32, L->lay->vrsave, gpr32(L, RD(i)), NONE);
            return LIFT_SEQ;
        }
        /* fall through */
    default:
        if (SPR_PRIVILEGED(n) && privileged(L))
            return LIFT_DONE;
        /* May change translation, the decrementer or anything a board models. */
        uam_syswr(L->b, L->rw, n, v, NONE);
        uam_exit(L->b, NONE, next_pc(L), UAM_EXIT_JUMP);
        return LIFT_DONE;
    }
}

/* mtmsr, and mtmsrd (`dword`) of a 64-bit processor. */
static lift_result lift_mtmsr(pl *L, uint32_t i, bool dword)
{
    if (privileged(L))
        return LIFT_DONE;
    uam_ref v = gpr(L, RD(i)), next = NONE;
    if (i & 0x00010000u) /* L = 1: only EE and RI */
        v = bin(L, UAM_OP_OR, bin(L, UAM_OP_AND, uam_sysrd(L->b, L->rw, PPC_SR_MSR, NONE),
                                  rimm(L, ~(MSR_EE | MSR_RI))),
                bin(L, UAM_OP_AND, v, imm(L, MSR_EE | MSR_RI)));
    else if (is64(L)) { /* ME, which only a return from interrupt sets, stays; of the high half
                         * mtmsr keeps all and mtmsrd HV (SF: rS's bit 0 or bit 1) */
        const uint64_t keep = (dword ? MSR_HV : ~uam_mask(32)) | MSR_ME;
        if (dword)
            v = bin(L, UAM_OP_OR, v, bin(L, UAM_OP_AND, bin(L, UAM_OP_SHL, v, imm(L, 1)), imm(L, MSR_SF)));
        if (dword && (L->pc + 4) >> 32)   /* above 4 GiB: 32-bit mode clears the pc's high half */
            next = uam_select(L->b, 64, bin(L, UAM_OP_SLT, v, imm(L, 0)), next_pc(L),
                              imm(L, (L->pc + 4) & uam_mask(32)));
        v = bin(L, UAM_OP_OR, bin(L, UAM_OP_AND, uam_sysrd(L->b, L->rw, PPC_SR_MSR, NONE), imm(L, keep)),
                bin(L, UAM_OP_AND, v, imm(L, ~keep)));
    }
    uam_syswr(L->b, L->rw, PPC_SR_MSR, v, NONE);
    /* MSR[POW]: the processor sleeps until an exception (the power-saving mode
     * itself is the implementation's; any interrupt wakes it). */
    uam_ref pow = bin(L, UAM_OP_NE, bin(L, UAM_OP_AND, v, imm(L, MSR_POW)), imm(L, 0));
    if (uam_ref_is_none(next))
        next = next_pc(L);
    uam_exit(L->b, uam_binop(L->b, UAM_OP_XOR, 1, pow, imm(L, 1)), next, UAM_EXIT_JUMP);
    uam_wait(L->b, next);
    return LIFT_DONE;
}

/* wrtee / wrteei: MSR[EE] from a register or the instruction. */
static lift_result lift_wrtee(pl *L, uam_ref ee)
{
    if (privileged(L))
        return LIFT_DONE;
    uam_ref msr = uam_sysrd(L->b, L->rw, PPC_SR_MSR, NONE);
    uam_syswr(L->b, L->rw, PPC_SR_MSR, bin(L, UAM_OP_OR, bin(L, UAM_OP_AND, msr, rimm(L, ~MSR_EE)),
                                        bin(L, UAM_OP_AND, ee, imm(L, MSR_EE))), NONE);
    uam_exit(L->b, NONE, next_pc(L), UAM_EXIT_JUMP);
    return LIFT_DONE;
}

/* The Book E instructions of opcode 31 (LIFT_SEQ/DONE), or -1 if xo is none of them. */
static int lift_op31_booke(pl *L, uint32_t i, unsigned xo)
{
    switch (xo) {
    case 131: return lift_wrtee(L, gpr(L, RD(i)));                       /* wrtee */
    case 163: return lift_wrtee(L, imm(L, i & MSR_EE));                  /* wrteei */
    case 22:  return LIFT_SEQ;                                           /* icbt */
    case 978: case 946: case 914: case 786: {  /* tlbwe tlbre tlbsx tlbivax */
        if (privileged(L))
            return LIFT_DONE;
        if (xo == 978) {
            helper(L, PPC_HELPER_TLBWE, imm(L, i), NONE);
        } else if (xo == 946) {
            helper(L, PPC_HELPER_TLBRE, imm(L, i), NONE);
            return LIFT_SEQ;
        } else if (xo == 914) {
            uam_helper(L->b, &L->lc->cpu->isa->helpers, PPC_HELPER_TLBSX, imm(L, i), ea_x(L, i), NONE,
                       NONE);
            return LIFT_SEQ;
        } else {
            helper(L, PPC_HELPER_TLBIVAX, ea_x(L, i), NONE);
        }
        uam_exit(L->b, NONE, next_pc(L), UAM_EXIT_JUMP);   /* mappings changed */
        return LIFT_DONE;
    }
    case 323: case 259: /* mfdcr, mfdcrx */
        if (privileged(L))
            return LIFT_DONE;
        gpr_w(L, RD(i), helper(L, PPC_HELPER_MFDCR, xo == 323 ? imm(L, SPRN(i)) : gpr(L, RA(i)), NONE));
        return LIFT_SEQ;
    case 451: case 387: /* mtdcr, mtdcrx: the device may change interrupt state */
        if (privileged(L))
            return LIFT_DONE;
        helper(L, PPC_HELPER_MTDCR, xo == 451 ? imm(L, SPRN(i)) : gpr(L, RA(i)), gpr(L, RD(i)));
        uam_exit(L->b, NONE, next_pc(L), UAM_EXIT_JUMP);
        return LIFT_DONE;
    default:
        return -1;
    }
}

/* The instructions of opcode 31 only a 64-bit processor has, and those it lacks (LIFT_SEQ or
 * LIFT_DONE), or -1 if xo is none of them. */
static int lift_op31_64(pl *L, uint32_t i, unsigned xo)
{
    switch (XO9(i)) {
    case 235: return lift_mullw64(L, i);
    case 233: case 73: case 9: case 489: case 457:   /* mulld mulhd mulhdu divd divdu */
        return lift_muldiv(L, i, 64, XO9(i) + 2);
    default: break;
    }
    switch (xo) {
    case 0: case 32: { /* cmp, cmpl: doublewords where L = 1 */
        const unsigned w = (i & 0x00200000u) ? 64 : 32;
        uam_ref f = cmp_field(L, w, gpr_n(L, w, RA(i)), gpr_n(L, w, RB(i)), xo == 0, get8(L, L->lay->so));
        put8(L, ppc_cr_off(L->lay, CRFD(i)), f);
        return LIFT_SEQ;
    }
    case 68: return lift_tw(L, 64, RD(i), gpr(L, RA(i)), gpr(L, RB(i)));   /* td */
    case 58: case 986: { /* cntlzd, extsw */
        uam_ref s = gpr(L, RD(i));
        uam_ref r = xo == 58 ? uam_unop(L->b, UAM_OP_CLZ, 64, s) : sx_from(L, s, 32);
        gpr_w(L, RA(i), r);
        if (RCB(i))
            record(L, r);
        return LIFT_SEQ;
    }
    case 27: case 539: { /* sld, srd */
        uam_ref n = bin64(L, UAM_OP_AND, gpr(L, RB(i)), imm(L, 0x7F));
        uam_ref r = bin64(L, xo == 27 ? UAM_OP_SHL : UAM_OP_LSHR, gpr(L, RD(i)), n);
        gpr_w(L, RA(i), r);
        if (RCB(i))
            record(L, r);
        return LIFT_SEQ;
    }
    case 794: lift_sra(L, i, 64, bin64(L, UAM_OP_AND, gpr(L, RB(i)), imm(L, 0x7F))); return LIFT_SEQ; /* srad */
    case 826: case 827: lift_sra(L, i, 64, imm(L, SH6(i))); return LIFT_SEQ;                          /* sradi */

    case 21:  return load(L, i, ea_x(L, i), 64, false, false, UAM_ACC_BE);   /* ldx */
    case 53:  return load(L, i, ea_x(L, i), 64, false, true, UAM_ACC_BE);    /* ldux */
    case 341: return load(L, i, ea_x(L, i), 32, true, false, UAM_ACC_BE);    /* lwax */
    case 373: return load(L, i, ea_x(L, i), 32, true, true, UAM_ACC_BE);     /* lwaux */
    case 149: return store(L, i, ea_x(L, i), 64, false, UAM_ACC_BE);         /* stdx */
    case 181: return store(L, i, ea_x(L, i), 64, true, UAM_ACC_BE);          /* stdux */
    case 84:  return load_reserved(L, i, 64);                                /* ldarx */
    case 214: return store_conditional(L, i, 64);                            /* stdcx. */
    case 532: case 660: /* ldbrx, stdbrx */
        if (!(L->s->cfg.extras & UAM_PPC_EXTRA_DBRX))
            return illegal(L);
        return xo == 532 ? load(L, i, ea_x(L, i), 64, false, false, UAM_ACC_LE)
                         : store(L, i, ea_x(L, i), 64, false, UAM_ACC_LE);

    case 178: return lift_mtmsr(L, i, true);                                 /* mtmsrd */
    case 595: case 210: case 659: case 242: /* mfsr mtsr mfsrin mtsrin */
        return illegal(L);
    default:
        return -1;
    }
}

static lift_result lift_op31(pl *L, uint32_t i)
{
    unsigned xo = XO10(i);
    if (((i >> 1) & 0x1F) == 15 && L->s->cfg.isel) {   /* isel rD,(rA|0),rB,crb */
        uam_ref c = cr_bit(L, (i >> 6) & 31);
        gpr_w(L, RD(i), uam_select(L->b, L->rw, c, gpr0(L, RA(i)), gpr(L, RB(i))));
        return LIFT_SEQ;
    }
    if (booke(L)) {
        int r = lift_op31_booke(L, i, xo);
        if (r >= 0)
            return (lift_result)r;
        switch (xo) {   /* the classic MMU's instructions */
        case 595: case 210: case 659: case 242: case 306: case 370:
            return illegal(L);
        default:
            break;
        }
    }
    if (is64(L)) {
        int r = lift_op31_64(L, i, xo);
        if (r >= 0)
            return (lift_result)r;
    }
    switch (XO9(i)) {   /* XO-form arithmetic (OE in bit 21) */
    case 266: case 10: case 138: case 234: case 202: case 40: case 8: case 136: case 232: case 200:
    case 104:
        return lift_addsub(L, i, XO9(i));
    case 235: case 75: case 11: case 491: case 459:
        return lift_muldiv(L, i, 32, XO9(i));
    default:
        break;
    }

    switch (xo) {
    /* compares and traps */
    case 0: case 32: { /* cmp, cmpl (words: the L bit is ignored) */
        uam_ref f = cmp_field(L, 32, gpr32(L, RA(i)), gpr32(L, RB(i)), xo == 0, get8(L, L->lay->so));
        put8(L, ppc_cr_off(L->lay, CRFD(i)), f);
        return LIFT_SEQ;
    }
    case 4: return lift_tw(L, 32, RD(i), gpr32(L, RA(i)), gpr32(L, RB(i)));

    /* logical */
    case 28: case 60: case 444: case 412: case 316: case 476: case 124: case 284: {
        uam_ref s = gpr(L, RD(i)), b = gpr(L, RB(i)), r;
        switch (xo) {
        case 28:  r = bin(L, UAM_OP_AND, s, b); break;                   /* and */
        case 60:  r = bin(L, UAM_OP_AND, s, notv(L, b)); break;          /* andc */
        case 444: r = bin(L, UAM_OP_OR, s, b); break;                    /* or */
        case 412: r = bin(L, UAM_OP_OR, s, notv(L, b)); break;           /* orc */
        case 316: r = bin(L, UAM_OP_XOR, s, b); break;                   /* xor */
        case 476: r = notv(L, bin(L, UAM_OP_AND, s, b)); break;          /* nand */
        case 124: r = notv(L, bin(L, UAM_OP_OR, s, b)); break;           /* nor */
        default:  r = notv(L, bin(L, UAM_OP_XOR, s, b)); break;          /* eqv */
        }
        gpr_w(L, RA(i), r);
        if (RCB(i))
            record(L, r);
        return LIFT_SEQ;
    }
    case 954: case 922: case 26: { /* extsb, extsh, cntlzw */
        uam_ref s = xo == 26 ? gpr32(L, RD(i)) : gpr(L, RD(i));
        uam_ref r = xo == 26 ? wz(L, uam_unop(L->b, UAM_OP_CLZ, 32, s)) : sx_from(L, s, xo == 954 ? 8 : 16);
        gpr_w(L, RA(i), r);
        if (RCB(i))
            record(L, r);
        return LIFT_SEQ;
    }

    /* shifts */
    case 24: case 536: { /* slw, srw */
        uam_ref n = bin32(L, UAM_OP_AND, gpr32(L, RB(i)), imm(L, 0x3F));
        uam_ref r = wz(L, bin32(L, xo == 24 ? UAM_OP_SHL : UAM_OP_LSHR, gpr32(L, RD(i)), n));
        gpr_w(L, RA(i), r);
        if (RCB(i))
            record(L, r);
        return LIFT_SEQ;
    }
    case 792: lift_sra(L, i, 32, bin32(L, UAM_OP_AND, gpr32(L, RB(i)), imm(L, 0x3F))); return LIFT_SEQ; /* sraw */
    case 824: lift_sra(L, i, 32, imm(L, RB(i))); return LIFT_SEQ;                              /* srawi */

    /* condition register, XER, MSR, SPRs */
    case 19: gpr_w(L, RD(i), wz(L, cr_read(L))); return LIFT_SEQ;      /* mfcr (also mfocrf) */
    case 144: { /* mtcrf (also mtocrf) */
        unsigned fxm = (i >> 12) & 0xFF;
        uam_ref s = gpr32(L, RD(i));
        for (unsigned f = 0; f < 8; f++)
            if (fxm & (0x80u >> f))
                put8(L, ppc_cr_off(L->lay, f), tr(L, 8, bin32(L, UAM_OP_AND, f == 7 ? s
                                                    : bin32(L, UAM_OP_LSHR, s, imm(L, 28 - 4 * f)),
                                                    imm(L, 0xF))));
        return LIFT_SEQ;
    }
    case 512: { /* mcrxr: CR[crfD] = SO OV CA 0; clear them */
        uam_ref f = bin8(L, UAM_OP_OR,
                         bin8(L, UAM_OP_OR, bin8(L, UAM_OP_SHL, get8(L, L->lay->so), imm(L, 3)),
                              bin8(L, UAM_OP_SHL, get8(L, L->lay->ov), imm(L, 2))),
                         bin8(L, UAM_OP_SHL, get8(L, L->lay->ca), imm(L, 1)));
        put8(L, ppc_cr_off(L->lay, CRFD(i)), f);
        put8(L, L->lay->so, imm(L, 0));
        put8(L, L->lay->ov, imm(L, 0));
        put8(L, L->lay->ca, imm(L, 0));
        return LIFT_SEQ;
    }
    case 83: /* mfmsr */
        if (privileged(L))
            return LIFT_DONE;
        gpr_w(L, RD(i), uam_sysrd(L->b, L->rw, PPC_SR_MSR, NONE));
        return LIFT_SEQ;
    case 146: return lift_mtmsr(L, i, false);
    case 339: return lift_mfspr(L, i, SPRN(i));
    case 467: return lift_mtspr(L, i, SPRN(i));
    case 371: { /* mftb */
        unsigned n = SPRN(i);
        if (n != SPR_TBL_R && n != SPR_TBU_R)
            return illegal(L);
        gpr_w(L, RD(i), uam_sysrd(L->b, L->rw, n, NONE));
        return LIFT_SEQ;
    }

    /* segment registers and the TLB */
    case 595: /* mfsr */
        if (privileged(L))
            return LIFT_DONE;
        gpr_w(L, RD(i), wz(L, uam_sysrd(L->b, 32, PPC_SR_SR0 + (RA(i) & 15), NONE)));
        return LIFT_SEQ;
    case 210: /* mtsr */
        if (privileged(L))
            return LIFT_DONE;
        uam_syswr(L->b, 32, PPC_SR_SR0 + (RA(i) & 15), gpr32(L, RD(i)), NONE);
        uam_exit(L->b, NONE, next_pc(L), UAM_EXIT_JUMP);
        return LIFT_DONE;
    case 659: /* mfsrin */
        if (privileged(L))
            return LIFT_DONE;
        gpr_w(L, RD(i), wz(L, helper(L, PPC_HELPER_MFSRIN, gpr(L, RB(i)), NONE)));
        return LIFT_SEQ;
    case 242: /* mtsrin */
        if (privileged(L))
            return LIFT_DONE;
        helper(L, PPC_HELPER_MTSRIN, gpr(L, RD(i)), gpr(L, RB(i)));
        uam_exit(L->b, NONE, next_pc(L), UAM_EXIT_JUMP);
        return LIFT_DONE;
    case 851: case 915: /* slbmfev, slbmfee */
        if (!is64(L))
            return illegal(L);
        if (privileged(L))
            return LIFT_DONE;
        gpr_w(L, RD(i), helper(L, PPC_HELPER_SLBMF, gpr(L, RB(i)), imm(L, xo == 915)));
        return LIFT_SEQ;
    case 402: case 434: case 498: case 274: /* slbmte, slbie, slbia, tlbiel */
        if (!is64(L))
            return illegal(L);
        if (privileged(L))
            return LIFT_DONE;
        if (xo == 402)
            helper(L, PPC_HELPER_SLBMTE, gpr(L, RD(i)), gpr(L, RB(i)));
        else
            helper(L, PPC_HELPER_SLBIE, gpr(L, RB(i)),
                   imm(L, xo == 434 ? PPC64_SLBIE : xo == 498 ? PPC64_SLBIA : PPC64_TLBIEL));
        uam_exit(L->b, NONE, next_pc(L), UAM_EXIT_JUMP);
        return LIFT_DONE;
    case 306: case 370: /* tlbie, tlbia */
        if (privileged(L))
            return LIFT_DONE;
        if (xo == 306)
            helper(L, PPC_HELPER_TLBIE, gpr(L, RB(i)), NONE);
        else if (is64(L))
            helper(L, PPC_HELPER_SLBIE, gpr(L, RB(i)), imm(L, PPC64_TLBIEL));
        else
            helper(L, PPC_HELPER_TLBIA, NONE, NONE);
        uam_exit(L->b, NONE, next_pc(L), UAM_EXIT_JUMP);
        return LIFT_DONE;
    case 566: /* tlbsync: the tlbie broadcast is complete at once */
        if (privileged(L))
            return LIFT_DONE;
        return LIFT_SEQ;

    /* synchronisation and caches */
    case 598: case 854: /* sync, eieio */
        uam_fence(L->b, UAM_FENCE_FULL);
        return LIFT_SEQ;
    case 1014: return lift_dcbz(L, i);
    case 470: /* dcbi: memory is always coherent, nothing to discard */
        if (privileged(L))
            return LIFT_DONE;
        return LIFT_SEQ;
    case 54: case 86: case 246: case 278: case 982: case 758: /* dcbst dcbf dcbtst dcbt icbi dcba */
        return LIFT_SEQ;

    /* reservations */
    case 20:  return load_reserved(L, i, 32);                                /* lwarx */
    case 150: return store_conditional(L, i, 32);                            /* stwcx. */

    /* integer loads and stores, indexed */
    case 23:  return load(L, i, ea_x(L, i), 32, false, false, UAM_ACC_BE);   /* lwzx */
    case 55:  return load(L, i, ea_x(L, i), 32, false, true, UAM_ACC_BE);    /* lwzux */
    case 87:  return load(L, i, ea_x(L, i), 8, false, false, UAM_ACC_BE);    /* lbzx */
    case 119: return load(L, i, ea_x(L, i), 8, false, true, UAM_ACC_BE);     /* lbzux */
    case 279: return load(L, i, ea_x(L, i), 16, false, false, UAM_ACC_BE);   /* lhzx */
    case 311: return load(L, i, ea_x(L, i), 16, false, true, UAM_ACC_BE);    /* lhzux */
    case 343: return load(L, i, ea_x(L, i), 16, true, false, UAM_ACC_BE);    /* lhax */
    case 375: return load(L, i, ea_x(L, i), 16, true, true, UAM_ACC_BE);     /* lhaux */
    case 534: return load(L, i, ea_x(L, i), 32, false, false, UAM_ACC_LE);   /* lwbrx */
    case 790: return load(L, i, ea_x(L, i), 16, false, false, UAM_ACC_LE);   /* lhbrx */
    case 151: return store(L, i, ea_x(L, i), 32, false, UAM_ACC_BE);         /* stwx */
    case 183: return store(L, i, ea_x(L, i), 32, true, UAM_ACC_BE);          /* stwux */
    case 215: return store(L, i, ea_x(L, i), 8, false, UAM_ACC_BE);          /* stbx */
    case 247: return store(L, i, ea_x(L, i), 8, true, UAM_ACC_BE);           /* stbux */
    case 407: return store(L, i, ea_x(L, i), 16, false, UAM_ACC_BE);         /* sthx */
    case 439: return store(L, i, ea_x(L, i), 16, true, UAM_ACC_BE);          /* sthux */
    case 662: return store(L, i, ea_x(L, i), 32, false, UAM_ACC_LE);         /* stwbrx */
    case 918: return store(L, i, ea_x(L, i), 16, false, UAM_ACC_LE);         /* sthbrx */

    /* strings */
    case 597: return lift_string_imm(L, i, false);                           /* lswi */
    case 725: return lift_string_imm(L, i, true);                            /* stswi */
    case 533: case 661: { /* lswx, stswx: XER[BC] bytes, in the helper */
        uint32_t regs = (RD(i) << 10) | (RA(i) << 5) | RB(i);
        helper(L, xo == 533 ? PPC_HELPER_LSWX : PPC_HELPER_STSWX, ea_x(L, i), imm(L, regs));
        return LIFT_SEQ;
    }

    /* floating-point loads and stores, indexed */
    case 535: return fp_load(L, i, ea_x(L, i), false, false);                /* lfsx */
    case 567: return fp_load(L, i, ea_x(L, i), false, true);                 /* lfsux */
    case 599: return fp_load(L, i, ea_x(L, i), true, false);                 /* lfdx */
    case 631: return fp_load(L, i, ea_x(L, i), true, true);                  /* lfdux */
    case 663: return fp_store(L, i, ea_x(L, i), 0, false);                   /* stfsx */
    case 695: return fp_store(L, i, ea_x(L, i), 0, true);                    /* stfsux */
    case 727: return fp_store(L, i, ea_x(L, i), 1, false);                   /* stfdx */
    case 759: return fp_store(L, i, ea_x(L, i), 1, true);                    /* stfdux */
    case 983: return fp_store(L, i, ea_x(L, i), 2, false);                   /* stfiwx */

    default:
        return lift_vec(L, i);
    }
}

/* ---- dispatch ---------------------------------------------------------- */

static lift_result lift_insn(pl *L, uint32_t i)
{
    switch (OPCD(i)) {
    case 2: /* tdi */
        return is64(L) ? lift_tw(L, 64, RD(i), gpr(L, RA(i)), simm(L, i)) : illegal(L);
    case 3: return lift_tw(L, 32, RD(i), gpr32(L, RA(i)), imm(L, SIMM(i)));      /* twi */
    case 4: return lift_vec(L, i);
    case 7: { /* mulli */
        gpr_w(L, RD(i), bin(L, UAM_OP_MUL, gpr(L, RA(i)), simm(L, i)));
        return LIFT_SEQ;
    }
    case 8: { /* subfic: ~rA + SIMM + 1 */
        uam_ref ca;
        uam_ref r = add3(L, notv(L, gpr(L, RA(i))), simm(L, i), imm(L, 1), &ca, NULL);
        gpr_w(L, RD(i), r);
        set_ca(L, ca);
        return LIFT_SEQ;
    }
    case 10: case 11: { /* cmpli, cmpi */
        bool sign = OPCD(i) == 11;
        if (is64(L) && (i & 0x00200000u)) {   /* L = 1: doublewords */
            uam_ref f64 = cmp_field(L, 64, gpr(L, RA(i)), sign ? simm(L, i) : imm(L, UIMM(i)), sign,
                                    get8(L, L->lay->so));
            put8(L, ppc_cr_off(L->lay, CRFD(i)), f64);
            return LIFT_SEQ;
        }
        uam_ref f = cmp_field(L, 32, gpr32(L, RA(i)), imm(L, sign ? SIMM(i) : UIMM(i)), sign,
                              get8(L, L->lay->so));
        put8(L, ppc_cr_off(L->lay, CRFD(i)), f);
        return LIFT_SEQ;
    }
    case 12: case 13: { /* addic, addic. */
        uam_ref ca;
        uam_ref r = add3(L, gpr(L, RA(i)), simm(L, i), imm(L, 0), &ca, NULL);
        gpr_w(L, RD(i), r);
        set_ca(L, ca);
        if (OPCD(i) == 13)
            record(L, r);
        return LIFT_SEQ;
    }
    case 14: /* addi */
        gpr_w(L, RD(i), RA(i) ? bin(L, UAM_OP_ADD, gpr(L, RA(i)), simm(L, i)) : simm(L, i));
        return LIFT_SEQ;
    case 15: { /* addis */
        const uint64_t v = (uint64_t)(int64_t)(int32_t)(UIMM(i) << 16);
        gpr_w(L, RD(i), RA(i) ? bin(L, UAM_OP_ADD, gpr(L, RA(i)), rimm(L, v)) : rimm(L, v));
        return LIFT_SEQ;
    }
    case 16: return lift_bc(L, i);
    case 17: /* sc */
        if (!(i & 2))
            return illegal(L);
        trap(L, NONE, PPC_TRAP_SC, imm(L, is64(L) ? (i >> 5) & 0x7F : 0));   /* LEV */
        return LIFT_DONE;
    case 18: return lift_b(L, i);
    case 19: return lift_op19(L, i);
    case 20: case 21: case 23: return lift_rotate(L, i);
    case 24: case 25: case 26: case 27: case 28: case 29: { /* ori oris xori xoris andi. andis. */
        static const uam_opcode ops[] = { UAM_OP_OR, UAM_OP_XOR, UAM_OP_AND };
        unsigned k = (OPCD(i) - 24) / 2;
        uint32_t v = (OPCD(i) & 1) ? UIMM(i) << 16 : UIMM(i);
        uam_ref r = bin(L, ops[k], gpr(L, RD(i)), imm(L, v));
        gpr_w(L, RA(i), r);
        if (k == 2)
            record(L, r);
        return LIFT_SEQ;
    }
    case 30: return is64(L) ? lift_op30(L, i) : illegal(L);
    case 31: return lift_op31(L, i);
    case 32: return load(L, i, ea_d(L, i), 32, false, false, UAM_ACC_BE);   /* lwz */
    case 33: return load(L, i, ea_d(L, i), 32, false, true, UAM_ACC_BE);    /* lwzu */
    case 34: return load(L, i, ea_d(L, i), 8, false, false, UAM_ACC_BE);    /* lbz */
    case 35: return load(L, i, ea_d(L, i), 8, false, true, UAM_ACC_BE);     /* lbzu */
    case 36: return store(L, i, ea_d(L, i), 32, false, UAM_ACC_BE);         /* stw */
    case 37: return store(L, i, ea_d(L, i), 32, true, UAM_ACC_BE);          /* stwu */
    case 38: return store(L, i, ea_d(L, i), 8, false, UAM_ACC_BE);          /* stb */
    case 39: return store(L, i, ea_d(L, i), 8, true, UAM_ACC_BE);           /* stbu */
    case 40: return load(L, i, ea_d(L, i), 16, false, false, UAM_ACC_BE);   /* lhz */
    case 41: return load(L, i, ea_d(L, i), 16, false, true, UAM_ACC_BE);    /* lhzu */
    case 42: return load(L, i, ea_d(L, i), 16, true, false, UAM_ACC_BE);    /* lha */
    case 43: return load(L, i, ea_d(L, i), 16, true, true, UAM_ACC_BE);     /* lhau */
    case 44: return store(L, i, ea_d(L, i), 16, false, UAM_ACC_BE);         /* sth */
    case 45: return store(L, i, ea_d(L, i), 16, true, UAM_ACC_BE);          /* sthu */
    case 46: return lift_multiple(L, i, false);                             /* lmw */
    case 47: return lift_multiple(L, i, true);                              /* stmw */
    case 48: return fp_load(L, i, ea_d(L, i), false, false);                /* lfs */
    case 49: return fp_load(L, i, ea_d(L, i), false, true);                 /* lfsu */
    case 50: return fp_load(L, i, ea_d(L, i), true, false);                 /* lfd */
    case 51: return fp_load(L, i, ea_d(L, i), true, true);                  /* lfdu */
    case 52: return fp_store(L, i, ea_d(L, i), 0, false);                   /* stfs */
    case 53: return fp_store(L, i, ea_d(L, i), 0, true);                    /* stfsu */
    case 54: return fp_store(L, i, ea_d(L, i), 1, false);                   /* stfd */
    case 55: return fp_store(L, i, ea_d(L, i), 1, true);                    /* stfdu */
    case 58: /* ld, ldu, lwa */
        if (!is64(L) || (i & 3) == 3)
            return illegal(L);
        return load(L, i, ea_ds(L, i), (i & 3) == 2 ? 32 : 64, (i & 3) == 2, (i & 3) == 1, UAM_ACC_BE);
    case 62: /* std, stdu */
        if (!is64(L) || (i & 2))
            return illegal(L);
        return store(L, i, ea_ds(L, i), 64, i & 1, UAM_ACC_BE);
    case 59: case 63: return lift_fp_arith(L, i);
    default:
        return illegal(L);
    }
}

/* Branches end a trace-enabled block with a branch trace (MSR[BE]). */
static bool is_branch(uint32_t i)
{
    return OPCD(i) == 16 || OPCD(i) == 18 || (OPCD(i) == 19 && (XO10(i) == 16 || XO10(i) == 528));
}

uam_status ppc_lift(uam_lift_ctx *lc)
{
    const ppc_state *s = ppc_st(lc->cpu);
    pl L = { .lc = lc, .b = lc->b, .s = s, .lay = s->lay, .rw = s->lay->reg_bits,
             .aw = s->lay->reg_bits == 64 && !(lc->cpu->priv & PPC_PRIV_SF) ? 32 : s->lay->reg_bits,
             .priv = lc->cpu->priv, .fp_env = NONE };
    uint64_t pc = addr(&L, lc->pc);
    bool trace = L.priv & (PPC_PRIV_SE | PPC_PRIV_BE);
    uint32_t limit = trace ? 1 : lc->max_insns;

    for (uint32_t n = 0;; n++) {
        if (n >= limit) {
            uam_exit(lc->b, NONE, uam_imm(lc->b, pc), UAM_EXIT_JUMP);
            return UAM_OK;
        }
        uint64_t raw = 0;
        uam_status st = lc->fetch(lc, pc, 4, &raw);
        if (st != UAM_OK) {
            if (n == 0)
                return UAM_ERR_FAULT;
            uam_exit(lc->b, NONE, uam_imm(lc->b, pc), UAM_EXIT_JUMP);
            return UAM_OK;
        }
        uint32_t i = (uint32_t)raw;
        uam_imark(lc->b, pc, 4);
        L.pc = pc;
        L.raw = i;
        /* Trace (Book E: the instruction-complete and branch-taken debug events):
         * armed before the instruction; an exception it raises disarms it. sc and
         * the returns from interrupts are not traced. */
        if (trace && ((L.priv & PPC_PRIV_SE) || is_branch(i)) && OPCD(i) != 17
            && !(OPCD(i) == 19 && (XO10(i) == 50 || XO10(i) == 51 || XO10(i) == 38 || XO10(i) == 39
                                   || (is64(&L) && XO10(i) == 18))))
            helper(&L, PPC_HELPER_TRACE, NONE, NONE);
        if (lift_insn(&L, i) == LIFT_DONE)
            return UAM_OK;
        pc = addr(&L, pc + 4);
        if (narrow(&L) && pc == 0) {   /* wrapped at 4 GiB: the block's pages would not adjoin */
            uam_exit(lc->b, NONE, uam_imm(lc->b, 0), UAM_EXIT_JUMP);
            return UAM_OK;
        }
    }
}
