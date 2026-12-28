/*
 * spu_lift.c - The SPU lifter.
 *
 * References are to the SPU ISA, Version 1.2 (spu_opc.h). Its numbering: byte 0 and bit 0
 * are the most significant.
 *
 * A register is lifted as its two doublewords (sv), and an instruction on its elements as
 * operations on elements side by side in a doubleword. The sv_ functions are the only ones
 * that know this: an instruction's case names elements and widths, not halves, so that
 * another representation of a register's value replaces those functions alone.
 *
 * Every register access is of a doubleword (the preferred slot is taken out of one), so that
 * the optimiser, which knows a register by offset and width, sees what an earlier
 * instruction of the block left there.
 *
 * Addresses are computed in 32 bits and ANDed with LSLR, the local store's size less 1 (ISA
 * 3), which is fixed when the hart is sealed; so is the program counter, and a block ends
 * at the local store's last word.
 */
#include "spu.h"

#define NONE UAM_REF_NONE

typedef enum { LIFT_SEQ, LIFT_DONE } lift_result;

typedef struct sl {
    uam_builder     *b;
    const spu_state *s;
    uint32_t         pc;
} sl;

/* ---- operands ------------------------------------------------------------------- */

static uam_ref imm(sl *L, uint64_t v) { return uam_imm(L->b, v); }
static uam_ref op32(sl *L, uam_opcode op, uam_ref a, uam_ref b) { return uam_binop(L->b, op, 32, a, b); }
static uam_ref op64(sl *L, uam_opcode op, uam_ref a, uam_ref b) { return uam_binop(L->b, op, 64, a, b); }
static uam_ref not64(sl *L, uam_ref a) { return op64(L, UAM_OP_XOR, a, imm(L, ~UINT64_C(0))); }

/* Register n's preferred slot, bytes 0-3. */
static uam_ref preferred(sl *L, unsigned n)
{
    uam_ref hi = uam_get(L->b, 64, SPU_R_HI(n));
    return uam_unop(L->b, UAM_OP_TRUNC, 32, op64(L, UAM_OP_LSHR, hi, imm(L, 32)));
}

/* ---- a register's value ----------------------------------------------------------- */

typedef struct sv { uam_ref hi, lo; } sv;   /* bytes 0-7, bytes 8-15 */

static sv sv_get(sl *L, unsigned n)
{
    return (sv){ .hi = uam_get(L->b, 64, SPU_R_HI(n)), .lo = uam_get(L->b, 64, SPU_R_LO(n)) };
}

static void sv_put(sl *L, unsigned n, sv v)
{
    uam_put(L->b, 64, SPU_R_HI(n), v.hi, NONE);
    uam_put(L->b, 64, SPU_R_LO(n), v.lo, NONE);
}

/* e's low w bits in every element of w bits. */
static uint64_t each(unsigned w, uint64_t e)
{
    uint64_t v = 0;
    for (unsigned k = 0; k < 64; k += w)
        v |= (e & uam_mask(w)) << k;
    return v;
}

static sv sv_splat(sl *L, unsigned w, uint64_t e)
{
    uam_ref h = imm(L, each(w, e));
    return (sv){ h, h };
}

/* The 32-bit value v in the preferred slot, zeros in the others: a link register. */
static sv sv_preferred(sl *L, uint32_t v)
{
    return (sv){ .hi = imm(L, (uint64_t)v << 32), .lo = imm(L, 0) };
}

static sv sv_bitop(sl *L, uam_opcode op, sv a, sv b)
{
    return (sv){ op64(L, op, a.hi, b.hi), op64(L, op, a.lo, b.lo) };
}

static sv sv_not(sl *L, sv a) { return (sv){ not64(L, a.hi), not64(L, a.lo) }; }

/*
 * Sums and differences of elements side by side. With the top bit of every element taken out
 * of an operand (in a minuend, set), no sum carries and no difference borrows into the next
 * element; the top bit, a sum without carry out, is put back with XORs:
 *     a + b = ((a & ~T) + (b & ~T)) ^ ((a ^ b) & T)
 *     a - b = ((a | T) - (b & ~T)) ^ (~(a ^ b) & T)      T: the top bits
 */
static uam_ref add_half(sl *L, unsigned w, uam_ref a, uam_ref b)
{
    const uint64_t t = each(w, UINT64_C(1) << (w - 1));
    uam_ref s = op64(L, UAM_OP_ADD, op64(L, UAM_OP_AND, a, imm(L, ~t)), op64(L, UAM_OP_AND, b, imm(L, ~t)));
    return op64(L, UAM_OP_XOR, s, op64(L, UAM_OP_AND, op64(L, UAM_OP_XOR, a, b), imm(L, t)));
}

static uam_ref sub_half(sl *L, unsigned w, uam_ref a, uam_ref b)
{
    const uint64_t t = each(w, UINT64_C(1) << (w - 1));
    uam_ref s = op64(L, UAM_OP_SUB, op64(L, UAM_OP_OR, a, imm(L, t)), op64(L, UAM_OP_AND, b, imm(L, ~t)));
    return op64(L, UAM_OP_XOR, s, op64(L, UAM_OP_AND, not64(L, op64(L, UAM_OP_XOR, a, b)), imm(L, t)));
}

static sv sv_add(sl *L, unsigned w, sv a, sv b)
{
    return (sv){ add_half(L, w, a.hi, b.hi), add_half(L, w, a.lo, b.lo) };
}

static sv sv_sub(sl *L, unsigned w, sv a, sv b)
{
    return (sv){ sub_half(L, w, a.hi, b.hi), sub_half(L, w, a.lo, b.lo) };
}

/* ---- memory ----------------------------------------------------------------------- */

/* The quadword at `ea`, whose low 4 bits are ignored, modulo the local store. */
static uam_ref ls_address(sl *L, uam_ref ea)
{
    return op32(L, UAM_OP_AND, ea, imm(L, (L->s->cfg.ls_size - 1) & ~UINT32_C(15)));
}

static uam_ref second_half(sl *L, uam_ref a) { return op32(L, UAM_OP_OR, a, imm(L, 8)); }

static void load(sl *L, unsigned rt, uam_ref ea)
{
    uam_ref a = ls_address(L, ea);
    sv v;
    v.hi = uam_ld(L->b, 64, UAM_ACC_BE, a, NONE);
    v.lo = uam_ld(L->b, 64, UAM_ACC_BE, second_half(L, a), NONE);
    sv_put(L, rt, v);
}

static void store(sl *L, unsigned rt, uam_ref ea)
{
    uam_ref a = ls_address(L, ea);
    sv v = sv_get(L, rt);
    uam_st(L->b, 64, UAM_ACC_BE, a, v.hi, NONE);
    uam_st(L->b, 64, UAM_ACC_BE, second_half(L, a), v.lo, NONE);
}

/* The effective addresses of the d-, x- and a-forms and the instruction-relative one. */
static uam_ref ea_d(sl *L, spu_insn i)
{
    return op32(L, UAM_OP_ADD, preferred(L, i.ra), imm(L, (uint32_t)i.imm * 16u));
}

static uam_ref ea_x(sl *L, spu_insn i)
{
    return op32(L, UAM_OP_ADD, preferred(L, i.ra), preferred(L, i.rb));
}

static uam_ref ea_a(sl *L, spu_insn i) { return imm(L, (uint32_t)i.imm * 4u); }
static uam_ref ea_r(sl *L, spu_insn i) { return imm(L, L->pc + (uint32_t)i.imm * 4u); }

/* ---- branches --------------------------------------------------------------------- */

static uint32_t next_pc(const sl *L) { return spu_pc(L->s, (uint64_t)L->pc + 4); }

/* The D and E bits of an indirect branch, where it is taken (`guard`): interrupts disabled
 * or enabled before the target executes. Both bits are undefined (ISA Table 12-1), and
 * leave things as they are. Before the instruction's PUTs: it is a system register write. */
static void feature_bits(sl *L, spu_insn i, uam_ref guard)
{
    if (i.feature == SPU_F_D || i.feature == SPU_F_E)
        uam_syswr(L->b, 32, SPU_SYS_IE, imm(L, i.feature == SPU_F_E), guard);
}

/* An indirect branch's target: read before the link register, which may be the same, is
 * written. */
static uam_ref target_of(sl *L, unsigned ra)
{
    return op32(L, UAM_OP_AND, preferred(L, ra), imm(L, (L->s->cfg.ls_size - 1) & ~UINT32_C(3)));
}

/* A branch through register 0, the ABI's link register, is marked a return. */
static uam_exit_kind indirect_kind(unsigned ra) { return ra == 0 ? UAM_EXIT_RET : UAM_EXIT_JUMP; }

static lift_result jump(sl *L, uint32_t target)
{
    uam_exit(L->b, NONE, imm(L, spu_pc(L->s, target)), UAM_EXIT_JUMP);
    return LIFT_DONE;
}

/* brsl, brasl. One whose target is the next instruction only reads the program counter, and
 * is no call. */
static lift_result call(sl *L, unsigned rt, uint32_t target)
{
    target = spu_pc(L->s, target);
    sv_put(L, rt, sv_preferred(L, next_pc(L)));
    uam_exit(L->b, NONE, imm(L, target), target == next_pc(L) ? UAM_EXIT_JUMP : UAM_EXIT_CALL);
    return LIFT_DONE;
}

/* Is RT's preferred slot, or its right halfword (bytes 2 and 3), zero (or not)? */
static uam_ref condition(sl *L, unsigned rt, bool halfword, bool zero)
{
    uam_ref v = preferred(L, rt);
    if (halfword)
        v = op32(L, UAM_OP_AND, v, imm(L, 0xFFFF));
    return op32(L, zero ? UAM_OP_EQ : UAM_OP_NE, v, imm(L, 0));
}

static lift_result branch_if(sl *L, spu_insn i, bool halfword, bool zero)
{
    uam_ref c = condition(L, i.rt, halfword, zero);
    uam_exit(L->b, c, imm(L, spu_pc(L->s, L->pc + (uint32_t)i.imm * 4u)), UAM_EXIT_JUMP);
    return jump(L, next_pc(L));
}

static lift_result branch_indirect_if(sl *L, spu_insn i, bool halfword, bool zero)
{
    uam_ref c = condition(L, i.rt, halfword, zero), t = target_of(L, i.ra);
    feature_bits(L, i, c);
    uam_exit(L->b, c, t, indirect_kind(i.ra));
    return jump(L, next_pc(L));
}

/* ---- stops ------------------------------------------------------------------------ */

static lift_result stop(sl *L, uint32_t code)
{
    uam_syswr(L->b, 32, SPU_SYS_STOP, imm(L, code), NONE);
    uam_wait(L->b, imm(L, next_pc(L)));
    return LIFT_DONE;
}

static lift_result halt_if(sl *L, uam_ref c)
{
    uam_trap(L->b, c, UAM_TRAP_EXCEPTION, imm(L, UAM_SPU_EXC_HALT), imm(L, 0));
    return LIFT_SEQ;
}

/* ---- the instructions ------------------------------------------------------------- */

static lift_result lift_insn(sl *L, uint32_t word)
{
    const spu_insn i = spu_decode(word);
    const uint32_t uimm = (uint32_t)i.imm;
#define RA sv_get(L, i.ra)
#define RB sv_get(L, i.rb)
#define RT(v) sv_put(L, i.rt, v); return LIFT_SEQ
    switch (i.op) {
    /* memory: load/store (3) */
    case SPU_OP_lqd:   load(L, i.rt, ea_d(L, i)); return LIFT_SEQ;
    case SPU_OP_lqx:   load(L, i.rt, ea_x(L, i)); return LIFT_SEQ;
    case SPU_OP_lqa:   load(L, i.rt, ea_a(L, i)); return LIFT_SEQ;
    case SPU_OP_lqr:   load(L, i.rt, ea_r(L, i)); return LIFT_SEQ;
    case SPU_OP_stqd:  store(L, i.rt, ea_d(L, i)); return LIFT_SEQ;
    case SPU_OP_stqx:  store(L, i.rt, ea_x(L, i)); return LIFT_SEQ;
    case SPU_OP_stqa:  store(L, i.rt, ea_a(L, i)); return LIFT_SEQ;
    case SPU_OP_stqr:  store(L, i.rt, ea_r(L, i)); return LIFT_SEQ;

    /* constant formation (4) */
    case SPU_OP_ilh:   RT(sv_splat(L, 16, uimm));
    case SPU_OP_ilhu:  RT(sv_splat(L, 32, uimm << 16));
    case SPU_OP_il:    RT(sv_splat(L, 32, uimm));
    case SPU_OP_ila:   RT(sv_splat(L, 32, uimm));
    case SPU_OP_iohl:  RT(sv_bitop(L, UAM_OP_OR, sv_get(L, i.rt), sv_splat(L, 32, uimm & 0xFFFF)));
    case SPU_OP_fsmbi: {   /* bit j of the field, from the left, in every bit of byte j */
        uint64_t h[2] = { 0, 0 };
        for (unsigned j = 0; j < 16; j++)
            if (uimm >> (15 - j) & 1)
                h[j / 8] |= UINT64_C(0xFF) << (56 - 8 * (j % 8));
        RT(((sv){ .hi = imm(L, h[0]), .lo = imm(L, h[1]) }));
    }

    /* integer and logical (5) */
    case SPU_OP_a:     RT(sv_add(L, 32, RA, RB));
    case SPU_OP_ai:    RT(sv_add(L, 32, RA, sv_splat(L, 32, uimm)));
    case SPU_OP_ah:    RT(sv_add(L, 16, RA, RB));
    case SPU_OP_ahi:   RT(sv_add(L, 16, RA, sv_splat(L, 16, uimm)));
    case SPU_OP_sf:    RT(sv_sub(L, 32, RB, RA));   /* RA is subtracted from the other */
    case SPU_OP_sfi:   RT(sv_sub(L, 32, sv_splat(L, 32, uimm), RA));
    case SPU_OP_sfh:   RT(sv_sub(L, 16, RB, RA));
    case SPU_OP_sfhi:  RT(sv_sub(L, 16, sv_splat(L, 16, uimm), RA));
    case SPU_OP_and:   RT(sv_bitop(L, UAM_OP_AND, RA, RB));
    case SPU_OP_andc:  RT(sv_bitop(L, UAM_OP_AND, RA, sv_not(L, RB)));
    case SPU_OP_andbi: RT(sv_bitop(L, UAM_OP_AND, RA, sv_splat(L, 8, uimm)));
    case SPU_OP_andhi: RT(sv_bitop(L, UAM_OP_AND, RA, sv_splat(L, 16, uimm)));
    case SPU_OP_andi:  RT(sv_bitop(L, UAM_OP_AND, RA, sv_splat(L, 32, uimm)));
    case SPU_OP_or:    RT(sv_bitop(L, UAM_OP_OR, RA, RB));
    case SPU_OP_orc:   RT(sv_bitop(L, UAM_OP_OR, RA, sv_not(L, RB)));
    case SPU_OP_orbi:  RT(sv_bitop(L, UAM_OP_OR, RA, sv_splat(L, 8, uimm)));
    case SPU_OP_orhi:  RT(sv_bitop(L, UAM_OP_OR, RA, sv_splat(L, 16, uimm)));
    case SPU_OP_ori:   RT(sv_bitop(L, UAM_OP_OR, RA, sv_splat(L, 32, uimm)));
    case SPU_OP_orx: {   /* the four words ORed, in the preferred slot */
        sv a = RA;
        uam_ref d = op64(L, UAM_OP_OR, a.hi, a.lo);
        d = op64(L, UAM_OP_OR, d, op64(L, UAM_OP_SHL, d, imm(L, 32)));
        RT(((sv){ .hi = op64(L, UAM_OP_AND, d, imm(L, UINT64_C(0xFFFFFFFF00000000))), .lo = imm(L, 0) }));
    }
    case SPU_OP_xor:   RT(sv_bitop(L, UAM_OP_XOR, RA, RB));
    case SPU_OP_xorbi: RT(sv_bitop(L, UAM_OP_XOR, RA, sv_splat(L, 8, uimm)));
    case SPU_OP_xorhi: RT(sv_bitop(L, UAM_OP_XOR, RA, sv_splat(L, 16, uimm)));
    case SPU_OP_xori:  RT(sv_bitop(L, UAM_OP_XOR, RA, sv_splat(L, 32, uimm)));
    case SPU_OP_nand:  RT(sv_not(L, sv_bitop(L, UAM_OP_AND, RA, RB)));
    case SPU_OP_nor:   RT(sv_not(L, sv_bitop(L, UAM_OP_OR, RA, RB)));
    case SPU_OP_eqv:   RT(sv_not(L, sv_bitop(L, UAM_OP_XOR, RA, RB)));
    case SPU_OP_selb: {   /* RB where RC has a 1, RA elsewhere */
        sv a = RA, c = sv_get(L, i.rc);
        RT(sv_bitop(L, UAM_OP_XOR, a, sv_bitop(L, UAM_OP_AND, sv_bitop(L, UAM_OP_XOR, a, RB), c)));
    }

    /* halts (7): RT is a false target, never written */
    case SPU_OP_heq:   return halt_if(L, op32(L, UAM_OP_EQ, preferred(L, i.ra), preferred(L, i.rb)));
    case SPU_OP_heqi:  return halt_if(L, op32(L, UAM_OP_EQ, preferred(L, i.ra), imm(L, uimm)));
    case SPU_OP_hgt:   return halt_if(L, op32(L, UAM_OP_SLT, preferred(L, i.rb), preferred(L, i.ra)));
    case SPU_OP_hgti:  return halt_if(L, op32(L, UAM_OP_SLT, imm(L, uimm), preferred(L, i.ra)));
    case SPU_OP_hlgt:  return halt_if(L, op32(L, UAM_OP_ULT, preferred(L, i.rb), preferred(L, i.ra)));
    case SPU_OP_hlgti: return halt_if(L, op32(L, UAM_OP_ULT, imm(L, uimm), preferred(L, i.ra)));

    /* branches (7, 12) */
    case SPU_OP_br:    return jump(L, L->pc + uimm * 4u);
    case SPU_OP_bra:   return jump(L, uimm * 4u);
    case SPU_OP_brsl:  return call(L, i.rt, L->pc + uimm * 4u);
    case SPU_OP_brasl: return call(L, i.rt, uimm * 4u);
    case SPU_OP_brnz:  return branch_if(L, i, false, false);
    case SPU_OP_brz:   return branch_if(L, i, false, true);
    case SPU_OP_brhnz: return branch_if(L, i, true, false);
    case SPU_OP_brhz:  return branch_if(L, i, true, true);
    case SPU_OP_biz:   return branch_indirect_if(L, i, false, true);
    case SPU_OP_binz:  return branch_indirect_if(L, i, false, false);
    case SPU_OP_bihz:  return branch_indirect_if(L, i, true, true);
    case SPU_OP_bihnz: return branch_indirect_if(L, i, true, false);
    case SPU_OP_bi: {
        uam_ref t = target_of(L, i.ra);
        feature_bits(L, i, NONE);
        uam_exit(L->b, NONE, t, indirect_kind(i.ra));
        return LIFT_DONE;
    }
    case SPU_OP_bisl: {
        uam_ref t = target_of(L, i.ra);
        feature_bits(L, i, NONE);
        sv_put(L, i.rt, sv_preferred(L, next_pc(L)));
        uam_exit(L->b, NONE, t, UAM_EXIT_CALL);
        return LIFT_DONE;
    }
    case SPU_OP_iret: {
        uam_ref t = uam_sysrd(L->b, 32, SPU_SYS_SRR0, NONE);
        feature_bits(L, i, NONE);
        uam_exit(L->b, NONE, t, UAM_EXIT_EXC_RETURN);
        return LIFT_DONE;
    }

    /* hints (8) and no operations (10): nop's RT is a false target */
    case SPU_OP_hbr: case SPU_OP_hbra: case SPU_OP_hbrr: case SPU_OP_nop: case SPU_OP_lnop:
        return LIFT_SEQ;

    /* control (10) */
    case SPU_OP_stop:  return stop(L, uimm);
    case SPU_OP_stopd: return stop(L, UAM_SPU_STOPD_CODE);
    case SPU_OP_sync:  /* and sync.c: a channel's effects are never late here */
        uam_fence(L->b, UAM_FENCE_FULL);
        uam_fence(L->b, UAM_FENCE_INSN);
        return jump(L, next_pc(L));
    case SPU_OP_dsync:
        uam_fence(L->b, UAM_FENCE_FULL);
        return LIFT_SEQ;
    case SPU_OP_mfspr: /* no special-purpose register is defined: zeros */
        RT(sv_splat(L, 32, 0));
    case SPU_OP_mtspr: /* and nothing is done */
        return LIFT_SEQ;

    default:           /* no instruction, or one of those uam/isa/spu.h lists as missing */
        uam_trap(L->b, NONE, UAM_TRAP_EXCEPTION, imm(L, UAM_SPU_EXC_INVALID), imm(L, word));
        return LIFT_DONE;
    }
#undef RA
#undef RB
#undef RT
}

uam_status spu_lift(uam_lift_ctx *lc)
{
    sl L = { .b = lc->b, .s = spu_st(lc->cpu) };
    uint32_t pc = spu_pc(L.s, lc->pc);

    for (uint32_t n = 0; n < lc->max_insns; n++) {
        uint64_t word = 0;
        if (lc->fetch(lc, pc, 4, &word) != UAM_OK) {
            if (n == 0)
                return UAM_ERR_FAULT;
            break;
        }
        uam_imark(lc->b, pc, 4);
        L.pc = pc;
        if (lift_insn(&L, (uint32_t)word) == LIFT_DONE)
            return UAM_OK;
        pc = next_pc(&L);
        if (pc == 0)   /* wrapped: the block's code would not be in one piece */
            break;
    }
    uam_exit(lc->b, NONE, uam_imm(lc->b, pc), UAM_EXIT_JUMP);
    return UAM_OK;
}
