/*
 * builder.c - Opcode table and block builder (uam/ir.h).
 *
 * The builder is deliberately dumb: it appends instructions and allocates
 * temporaries. All validation lives in verify.c so that one place defines
 * what a well-formed block is.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/ir.h"

const uam_opinfo uam_opinfo_table[UAM_OP__COUNT] = {
#define UAM_X_INFO(name, mn, nsrc, rk, props) \
    [UAM_OP_##name] = { mn, nsrc, rk, props },
    UAM_OPCODES(UAM_X_INFO)
#undef UAM_X_INFO
};

const uam_vopinfo uam_vopinfo_table[UAM_V__COUNT] = {
#define UAM_X_INFO(name, mn, nsrc, widths, imm, sum) \
    [UAM_V_##name] = { mn, nsrc, widths, UAM_VI_##imm, sum },
    UAM_VOPS(UAM_X_INFO)
#undef UAM_X_INFO
};

/* ---- growth helpers ---------------------------------------------------- */

static bool grow(void **ptr, uint32_t *cap, uint32_t need, size_t elem)
{
    if (need <= *cap)
        return true;
    uint32_t ncap = *cap ? *cap : 16;
    while (ncap < need)
        ncap *= 2;
    void *p = realloc(*ptr, (size_t)ncap * elem);
    if (!p)
        return false;
    *ptr = p;
    *cap = ncap;
    return true;
}

/* ---- lifecycle --------------------------------------------------------- */

void uam_builder_init(uam_builder *b, unsigned addr_width)
{
    memset(b, 0, sizeof(*b));
    b->addr_width = (uint8_t)addr_width;
}

void uam_builder_free(uam_builder *b)
{
    free(b->insn);
    free(b->tw);
    free(b->imm);
    memset(b, 0, sizeof(*b));
}

void uam_builder_begin(uam_builder *b, uint64_t guest_pc)
{
    b->guest_pc = guest_pc;
    b->n_guest = 0;
    b->n_insn = 0;
    b->n_temp = 0;
    b->n_imm = 0;
    b->n_pages = 0;
    b->oom = false;
    b->bus_off = 0;
}

bool uam_builder_add_page(uam_builder *b, uint64_t page_base)
{
    for (uint32_t i = 0; i < b->n_pages; i++)
        if (b->page[i] == page_base)
            return true;
    if (b->n_pages == 2)
        return false;
    b->page[b->n_pages++] = page_base;
    return true;
}

uam_block *uam_builder_finish(uam_builder *b)
{
    if (b->oom)
        return NULL;
    uam_block *blk = calloc(1, sizeof(*blk));
    if (!blk)
        return NULL;
    blk->guest_pc = b->guest_pc;
    blk->addr_width = b->addr_width;
    blk->n_insn = b->n_insn;
    blk->n_temp = b->n_temp;
    blk->n_imm = b->n_imm;
    blk->n_guest = b->n_guest;
    blk->n_pages = b->n_pages;
    memcpy(blk->page, b->page, sizeof(blk->page));
    blk->insn = malloc(sizeof(uam_insn) * (b->n_insn ? b->n_insn : 1));
    blk->temp_width = malloc(b->n_temp ? b->n_temp : 1);
    blk->imm = malloc(sizeof(uint64_t) * (b->n_imm ? b->n_imm : 1));
    if (!blk->insn || !blk->temp_width || !blk->imm) {
        uam_block_free(blk);
        return NULL;
    }
    /* Pools may be empty (and their pointers NULL); memcpy needs valid pointers. */
    if (b->n_insn)
        memcpy(blk->insn, b->insn, sizeof(uam_insn) * b->n_insn);
    if (b->n_temp)
        memcpy(blk->temp_width, b->tw, b->n_temp);
    if (b->n_imm)
        memcpy(blk->imm, b->imm, sizeof(uint64_t) * b->n_imm);
    return blk;
}

void uam_block_free(uam_block *blk)
{
    if (!blk)
        return;
    if (blk->backend_free)
        blk->backend_free(blk->backend);
    free(blk->insn);
    free(blk->temp_width);
    free(blk->imm);
    free(blk);
}

/* ---- operands ---------------------------------------------------------- */

uam_ref uam_builder_new_temp(uam_builder *b, unsigned width)
{
    if (!grow((void **)&b->tw, &b->cap_temp, b->n_temp + 1, 1)) {
        b->oom = true;
        return UAM_REF_NONE;
    }
    b->tw[b->n_temp] = (uint8_t)width;
    return b->n_temp++;
}

unsigned uam_builder_ref_width(const uam_builder *b, uam_ref r)
{
    if (uam_ref_is_none(r) || uam_ref_is_imm(r) || r >= b->n_temp)
        return 0;
    return b->tw[r];
}

uam_ref uam_imm(uam_builder *b, uint64_t value)
{
    /* Reuse an identical constant if it is already in the pool. */
    for (uint32_t i = 0; i < b->n_imm; i++)
        if (b->imm[i] == value)
            return UAM_IMM_BIT | i;
    if (!grow((void **)&b->imm, &b->cap_imm, b->n_imm + 1, sizeof(uint64_t))) {
        b->oom = true;
        return UAM_REF_NONE;
    }
    b->imm[b->n_imm] = value;
    return UAM_IMM_BIT | b->n_imm++;
}

/* ---- emitters ---------------------------------------------------------- */

uam_ref uam_emit(uam_builder *b, uam_opcode op, unsigned width, unsigned flags,
                 uint32_t aux, uam_ref guard, uam_ref a, uam_ref bb, uam_ref c,
                 unsigned dst_width)
{
    if (!grow((void **)&b->insn, &b->cap_insn, b->n_insn + 1, sizeof(uam_insn))) {
        b->oom = true;
        return UAM_REF_NONE;
    }
    uam_ref dst = dst_width ? uam_builder_new_temp(b, dst_width) : UAM_REF_NONE;
    uam_insn *in = &b->insn[b->n_insn++];
    in->op = (uint8_t)op;
    in->width = (uint8_t)width;
    in->flags = (uint16_t)flags;
    in->aux = aux;
    in->guard = guard;
    in->dst = dst;
    in->a = a;
    in->b = bb;
    in->c = c;
    return dst;
}

#define NONE UAM_REF_NONE

void uam_imark(uam_builder *b, uint64_t pc, unsigned len)
{
    b->bus_off = 0;
    b->n_guest++;
    uam_emit(b, UAM_OP_IMARK, b->addr_width, 0, len, NONE, uam_imm(b, pc), NONE, NONE, 0);
}

void uam_imark_cont(uam_builder *b, uint64_t pc, unsigned len)
{
    b->bus_off = 0;
    b->n_guest++;
    uam_emit(b, UAM_OP_IMARK, b->addr_width, UAM_IMARK_CONT, len, NONE, uam_imm(b, pc), NONE, NONE, 0);
}

uam_ref uam_get(uam_builder *b, unsigned w, uint32_t reg_off)
{
    return uam_emit(b, UAM_OP_GET, w, 0, reg_off, NONE, NONE, NONE, NONE, w);
}

void uam_put(uam_builder *b, unsigned w, uint32_t reg_off, uam_ref v, uam_ref guard)
{
    uam_emit(b, UAM_OP_PUT, w, 0, reg_off, guard, v, NONE, NONE, 0);
}

/* The offset uam_bus_at gave the next access, taken by it (0: none; always 0 on a block
 * without bus timing). */
static inline uint32_t bus_take(uam_builder *b)
{
    const uint32_t o = b->bus_off;
    b->bus_off = 0;
    return o;
}

uam_ref uam_ld(uam_builder *b, unsigned w, unsigned flags, uam_ref addr, uam_ref guard)
{
    return uam_emit(b, UAM_OP_LD, w, flags, bus_take(b), guard, addr, NONE, NONE, w);
}

void uam_st(uam_builder *b, unsigned w, unsigned flags, uam_ref addr, uam_ref v, uam_ref guard)
{
    uam_emit(b, UAM_OP_ST, w, flags & ~UAM_ACC_X, bus_take(b), guard, addr, v, NONE, 0);
}

uam_ref uam_stx(uam_builder *b, unsigned w, unsigned flags, uam_ref addr, uam_ref v, uam_ref guard)
{
    return uam_emit(b, UAM_OP_ST, w, flags | UAM_ACC_X, 0, guard, addr, v, NONE, 1);
}

uam_ref uam_amo(uam_builder *b, unsigned w, unsigned flags, uam_amo_op sub, uam_ref addr,
                uam_ref v, uam_ref guard)
{
    return uam_emit(b, UAM_OP_AMO, w, flags, (uint32_t)sub, guard, addr, v, NONE, w);
}

uam_ref uam_cas(uam_builder *b, unsigned w, unsigned flags, uam_ref addr, uam_ref expect,
                uam_ref nv, uam_ref guard)
{
    return uam_emit(b, UAM_OP_CAS, w, flags, 0, guard, addr, expect, nv, w);
}

void uam_fence(uam_builder *b, uam_fence_kind kind)
{
    uam_emit(b, UAM_OP_FENCE, b->addr_width, 0, (uint32_t)kind, NONE, NONE, NONE, NONE, 0);
}

uam_ref uam_binop(uam_builder *b, uam_opcode op, unsigned w, uam_ref x, uam_ref y)
{
    unsigned dw = uam_opinfo_table[op].result == UAM_RK_BOOL ? 1 : w;
    return uam_emit(b, op, w, 0, 0, NONE, x, y, NONE, dw);
}

uam_ref uam_unop(uam_builder *b, uam_opcode op, unsigned w, uam_ref x)
{
    return uam_emit(b, op, w, 0, 0, NONE, x, NONE, NONE, w);
}

uam_ref uam_select(uam_builder *b, unsigned w, uam_ref cond, uam_ref x, uam_ref y)
{
    return uam_emit(b, UAM_OP_SELECT, w, 0, 0, NONE, cond, x, y, w);
}

void uam_exit(uam_builder *b, uam_ref guard, uam_ref target, uam_exit_kind kind)
{
    uam_emit(b, UAM_OP_EXIT, b->addr_width, 0, (uint32_t)kind, guard, target, NONE, NONE, 0);
}

uam_ref uam_sysrd(uam_builder *b, unsigned w, uint32_t id, uam_ref guard)
{
    return uam_emit(b, UAM_OP_SYSRD, w, 0, id, guard, NONE, NONE, NONE, w);
}

void uam_syswr(uam_builder *b, unsigned w, uint32_t id, uam_ref v, uam_ref guard)
{
    uam_emit(b, UAM_OP_SYSWR, w, 0, id, guard, v, NONE, NONE, 0);
}

void uam_trap(uam_builder *b, uam_ref guard, uam_trap_class cls, uam_ref cause, uam_ref tval)
{
    uam_emit(b, UAM_OP_TRAP, b->addr_width, 0, (uint32_t)cls, guard, cause, tval, NONE, 0);
}

void uam_wait(uam_builder *b, uam_ref next_pc)
{
    uam_emit(b, UAM_OP_WAIT, b->addr_width, 0, 0, NONE, next_pc, NONE, NONE, 0);
}

uam_ref uam_helper(uam_builder *b, const uam_helper_table *ht, uint32_t id,
                   uam_ref a, uam_ref bb, uam_ref c, uam_ref guard)
{
    unsigned rw = (ht && id < ht->count) ? ht->desc[id].result_width : 0;
    return uam_emit(b, UAM_OP_HELPER, rw ? rw : b->addr_width, 0, id, guard, a, bb, c, rw);
}

/* ---- the F profile ---------------------------------------------------------- */

unsigned uam_fop_dst_width(uam_opcode op, unsigned w, uint32_t aux)
{
    switch (op) {
    case UAM_OP_FADD: case UAM_OP_FSUB: case UAM_OP_FMUL: case UAM_OP_FDIV:
    case UAM_OP_FSQRT: case UAM_OP_FMA:
        return (aux & UAM_F_RF32) && !(aux & UAM_F_WIDEN) ? 32 : w;
    case UAM_OP_FCVT:
        return w == 32 || (aux & UAM_F_WIDEN) ? 64 : 32;
    case UAM_OP_FTOI:
        return (aux & UAM_F_I64) ? 64 : 32;
    case UAM_OP_FFROMI:
        return w;
    case UAM_OP_FCMP: case UAM_OP_FCLASS:
        return 8;
    default:
        return 0;
    }
}

uam_ref uam_fop(uam_builder *b, uam_opcode op, unsigned w, uint32_t aux, uam_ref a,
                uam_ref bb, uam_ref env)
{
    return uam_emit(b, op, w, 0, aux, NONE, a, bb, env, uam_fop_dst_width(op, w, aux));
}

uam_ref uam_fma(uam_builder *b, unsigned w, uint32_t aux, uam_ref a, uam_ref bb, uam_ref c,
                uam_ref env)
{
    uam_emit(b, UAM_OP_FENV, 32, 0, 0, NONE, env, NONE, NONE, 0);
    return uam_emit(b, UAM_OP_FMA, w, 0, aux, NONE, a, bb, c,
                    uam_fop_dst_width(UAM_OP_FMA, w, aux));
}

/* ---- the V profile ---------------------------------------------------------- */

bool uam_vop_imm_ok(uam_vop_op op, unsigned w, unsigned imm)
{
    switch ((enum uam_vop_imm)uam_vopinfo_table[op].imm) {
    case UAM_VI_NONE:   return imm == 0;
    case UAM_VI_MODULO: return imm <= UAM_V_NEGATED_2W;
    case UAM_VI_SHIFT:  return imm < w;
    case UAM_VI_BYTES:  return imm < 16;
    case UAM_VI_LANE:   return imm < 128 / w;
    case UAM_VI_MSUM:   return imm <= (UAM_V_A_SIGNED | UAM_V_B_SIGNED | UAM_V_SATURATE);
    case UAM_VI_PERM:   return imm <= UAM_V_CONSTANTS;
    }
    return false;
}

uam_ref uam_vop(uam_builder *b, uam_vop_op op, unsigned w, unsigned imm, uint32_t d, uint32_t a,
                uint32_t bb, uint32_t c, bool summary)
{
    /* What the fields cannot hold makes an operation that does not exist. */
    const uint32_t any = d | a | bb | c;
    const bool fits = any < 256 * UAM_VOP_SLOT_BYTES && any % UAM_VOP_SLOT_BYTES == 0 && imm < 256;
    const uint32_t s = UAM_VOP_SLOT_BYTES;
    return uam_emit(b, UAM_OP_VOP, w, fits ? (unsigned)op | imm << 8 : 0xFFu,
                    fits ? d / s | a / s << 8 | bb / s << 16 | c / s << 24 : 0, NONE, NONE, NONE, NONE,
                    summary ? 32 : 0);
}

/* The address of the second half. */
static uam_ref v_second(uam_builder *b, uam_ref addr)
{
    return uam_binop(b, UAM_OP_ADD, b->addr_width, addr, uam_imm(b, 8));
}

void uam_vld(uam_builder *b, unsigned flags, uint32_t off, uam_ref addr)
{
    const uint32_t first = flags & UAM_ACC_BE ? 8 : 0;   /* the first bytes' half */
    uam_ref x = uam_ld(b, 64, flags, addr, NONE);
    uam_ref y = uam_ld(b, 64, flags, v_second(b, addr), NONE);
    uam_put(b, 64, off + first, x, NONE);
    uam_put(b, 64, off + 8 - first, y, NONE);
}

void uam_vst(uam_builder *b, unsigned flags, uam_ref addr, uint32_t off)
{
    const uint32_t first = flags & UAM_ACC_BE ? 8 : 0;
    uam_ref x = uam_get(b, 64, off + first), y = uam_get(b, 64, off + 8 - first);
    uam_st(b, 64, flags, addr, x, NONE);
    uam_st(b, 64, flags, v_second(b, addr), y, NONE);
}

/* ---- costs (a hart on a cycle clock) ------------------------------------- */

bool uam_lift_bus(const uam_builder *b)
{
    return b->bus;
}

void uam_bus_at(uam_builder *b, unsigned offset)
{
    if (b->bus)
        b->bus_off = (uint16_t)(offset < 0xFFFFu ? offset + 1 : 0xFFFFu);
}

bool uam_lift_cycles(const uam_builder *b)
{
    return b->costs;
}

void uam_cost_dyn(uam_builder *b, uam_ref a, uam_ref guard)
{
    if (!b->costs)
        return;
    const unsigned w = uam_builder_ref_width(b, a);
    uam_emit(b, UAM_OP_COST, w ? w : 64, 0, 0, guard, a, NONE, NONE, 0);
}

void uam_cost(uam_builder *b, uint32_t cycles)
{
    if (!b->costs)
        return;
    uint32_t i = b->n_insn;
    while (i && b->insn[i - 1].op != UAM_OP_IMARK)
        i--;
    if (!i)
        return;   /* no IMARK yet: nothing to charge */
    uam_insn *in = &b->insn[i - 1];
    const uint32_t s = cycles > UAM_IMARK_COST_MAX ? UAM_IMARK_COST_MAX : cycles ? cycles : 1;
    in->flags = (uint16_t)((in->flags & ~UAM_IMARK_COST_MASK) | (s << UAM_IMARK_COST_SHIFT));
    if (cycles > UAM_IMARK_COST_MAX)
        uam_cost_dyn(b, uam_imm(b, cycles - UAM_IMARK_COST_MAX), NONE);
}
