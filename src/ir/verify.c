/*
 * verify.c - Block well-formedness (docs/uam-isa.md section 8).
 *
 * This is the executable definition of what a valid block is. Lifters and
 * passes must only produce blocks that pass; backends may assume it.
 */
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "uam/ir.h"

typedef struct vstate {
    const uam_block        *blk;
    const uam_verify_ctx   *ctx;
    uint8_t                *defined;
    char                   *err;
    size_t                  errlen;
    uint32_t                idx;     /* current instruction index */
} vstate;

static bool fail(vstate *v, const char *fmt, ...) __attribute__((format(printf, 2, 3)));

static bool fail(vstate *v, const char *fmt, ...)
{
    if (v->err && v->errlen) {
        int n = snprintf(v->err, v->errlen, "insn %u (%s): ", v->idx,
                         v->idx < v->blk->n_insn && v->blk->insn[v->idx].op < UAM_OP__COUNT
                             ? uam_opinfo_table[v->blk->insn[v->idx].op].mnemonic : "?");
        if (n > 0 && (size_t)n < v->errlen) {
            va_list ap;
            va_start(ap, fmt);
            vsnprintf(v->err + n, v->errlen - (size_t)n, fmt, ap);
            va_end(ap);
        }
    }
    return false;
}

static bool valid_width(unsigned w)
{
    return w == 1 || w == 8 || w == 16 || w == 32 || w == 64;
}

/* Check that `r` is a usable value of width `w`. Immediates must fit. */
static bool use(vstate *v, uam_ref r, unsigned w, const char *what)
{
    if (uam_ref_is_none(r))
        return fail(v, "missing operand %s", what);
    if (uam_ref_is_imm(r)) {
        uint32_t i = uam_ref_index(r);
        if (i >= v->blk->n_imm)
            return fail(v, "operand %s: immediate index %u out of range", what, i);
        if (v->blk->imm[i] & ~uam_mask(w))
            return fail(v, "operand %s: immediate 0x%llx does not fit %u bits", what,
                        (unsigned long long)v->blk->imm[i], w);
        return true;
    }
    if (r >= v->blk->n_temp)
        return fail(v, "operand %s: temp t%u out of range", what, r);
    if (!v->defined[r])
        return fail(v, "operand %s: t%u used before definition", what, r);
    if (v->blk->temp_width[r] != w)
        return fail(v, "operand %s: t%u has width %u, expected %u", what, r,
                    v->blk->temp_width[r], w);
    return true;
}

/* Width of a temp operand (conversions need the source width). */
static unsigned temp_width(vstate *v, uam_ref r)
{
    if (!uam_ref_is_temp(r) || r >= v->blk->n_temp || !v->defined[r])
        return 0;
    return v->blk->temp_width[r];
}

static bool none(vstate *v, uam_ref r, const char *what)
{
    if (!uam_ref_is_none(r))
        return fail(v, "operand %s must be empty", what);
    return true;
}

static bool define(vstate *v, uam_ref dst, unsigned w)
{
    if (w == 0)
        return uam_ref_is_none(dst) ? true : fail(v, "unexpected destination");
    if (!uam_ref_is_temp(dst) || uam_ref_is_none(dst) || dst >= v->blk->n_temp)
        return fail(v, "destination must be a temp");
    if (v->defined[dst])
        return fail(v, "t%u defined twice (SSA)", dst);
    if (v->blk->temp_width[dst] != w)
        return fail(v, "destination t%u has width %u, expected %u", dst,
                    v->blk->temp_width[dst], w);
    v->defined[dst] = 1;
    return true;
}

static bool check_mem_flags(vstate *v, const uam_insn *in)
{
    unsigned endian = in->flags & (UAM_ACC_LE | UAM_ACC_BE);
    if (endian != UAM_ACC_LE && endian != UAM_ACC_BE)
        return fail(v, "memory op needs exactly one of LE/BE");
    if (in->flags & ~UAM_ACC_IR_MASK)
        return fail(v, "core-only access attributes in IR");
    if (in->width < 8)
        return fail(v, "memory width must be 8..64");
    return true;
}

/* An F op (section 7.8): the block's ISA declared the profile, the format, the operands
 * and aux bits each op has, FENV paired with the FMA right after it. */
static bool check_fop(vstate *v, const uam_insn *in)
{
    const unsigned W = in->width;
    const uam_opcode op = (uam_opcode)in->op;
    const uint32_t aux = in->aux;
    if (!v->ctx || !(v->ctx->profiles & UAM_PROFILE_F))
        return fail(v, "an F op in a block of an ISA that declares no F profile");
    if (in->flags)
        return fail(v, "an F op has no flags");
    if (op == UAM_OP_FENV) {
        const uam_insn *next = v->idx + 1 < v->blk->n_insn ? &v->blk->insn[v->idx + 1] : NULL;
        if (W != 32 || aux)
            return fail(v, "fenv has width 32 and no aux");
        if (!next || next->op != UAM_OP_FMA)
            return fail(v, "fenv must directly precede an fma");
        return use(v, in->a, 32, "env") && none(v, in->b, "b") && none(v, in->c, "c")
            && define(v, in->dst, 0);
    }
    if (W != 32 && W != 64)
        return fail(v, "F op width must be 32 or 64");
    uint32_t allowed = 0;
    bool env = true;   /* operand c is the environment */
    const uint32_t report = UAM_F_REPORT | UAM_F_REPORT_OR;
    switch (op) {
    case UAM_OP_FADD: case UAM_OP_FSUB: case UAM_OP_FMUL: case UAM_OP_FDIV:
    case UAM_OP_FSQRT: case UAM_OP_FMA:
        allowed = report | UAM_F_RCLASS | (W == 64 ? UAM_F_RF32 | UAM_F_WIDEN : 0);
        if (op == UAM_OP_FMA)
            allowed |= UAM_F_FMA(0xF);
        break;
    case UAM_OP_FCVT:
        allowed = (aux & UAM_F_EXACT) ? UAM_F_EXACT
                : report | UAM_F_RCLASS | (W == 32 ? UAM_F_EXACT : UAM_F_WIDEN);
        env = !(aux & UAM_F_EXACT);
        break;
    case UAM_OP_FTOI:
        allowed = report | UAM_F_SIGNED | UAM_F_TRUNC | UAM_F_I64 | UAM_F_INVCONST
                | UAM_F_SCALE(0xFF);
        break;
    case UAM_OP_FFROMI:
        allowed = report | UAM_F_RCLASS | UAM_F_SIGNED | UAM_F_I64 | UAM_F_SCALE(0xFF);
        break;
    case UAM_OP_FCMP:
        allowed = report | UAM_F_RCMP | UAM_F_SIGNALLING;
        break;
    default:   /* FCLASS */
        env = false;
        break;
    }
    if (aux & ~allowed)
        return fail(v, "aux 0x%x has bits the op does not take", aux & ~allowed);
    if ((aux & report) == report)
        return fail(v, "report and report-or together");
    if ((aux & UAM_F_WIDEN) && op != UAM_OP_FCVT && !(aux & UAM_F_RF32))
        return fail(v, "widen without rf32");

    /* the value operands */
    bool ok;
    switch (op) {
    case UAM_OP_FADD: case UAM_OP_FSUB: case UAM_OP_FMUL: case UAM_OP_FDIV: case UAM_OP_FCMP:
        ok = use(v, in->a, W, "a") && use(v, in->b, W, "b");
        break;
    case UAM_OP_FMA: {
        const uam_insn *prev = v->idx ? &v->blk->insn[v->idx - 1] : NULL;
        if (!prev || prev->op != UAM_OP_FENV)
            return fail(v, "fma must directly follow an fenv");
        return use(v, in->a, W, "a") && use(v, in->b, W, "b") && use(v, in->c, W, "c")
            && define(v, in->dst, uam_fop_dst_width(op, W, aux));
    }
    case UAM_OP_FTOI:
        ok = use(v, in->a, W, "a")
            && ((aux & UAM_F_INVCONST) ? use(v, in->b, uam_fop_dst_width(op, W, aux), "invalid")
                                       : none(v, in->b, "b"));
        break;
    case UAM_OP_FFROMI:
        ok = use(v, in->a, (aux & UAM_F_I64) ? 64 : 32, "a") && none(v, in->b, "b");
        break;
    default:   /* FSQRT, FCVT, FCLASS */
        ok = use(v, in->a, W, "a") && none(v, in->b, "b");
        break;
    }
    if (!ok)
        return false;
    if (!env || (op == UAM_OP_FCMP && uam_ref_is_none(in->c)))
        ok = none(v, in->c, "c");
    else
        ok = use(v, in->c, 32, "env");
    return ok && define(v, in->dst, uam_fop_dst_width(op, W, aux));
}

/* A V op (section 7.9). */
static bool check_vop(vstate *v, const uam_insn *in)
{
    if (!v->ctx || !(v->ctx->profiles & UAM_PROFILE_V))
        return fail(v, "a V op in a block of an ISA that declares no V profile");
    const uam_vop_op op = uam_vop_kind(in);
    if ((unsigned)op >= UAM_V__COUNT)
        return fail(v, "no such V operation (%u), or a slot that is none", (unsigned)op);
    const uam_vopinfo *vi = &uam_vopinfo_table[op];
    const unsigned W = in->width;
    if (W < 8 || !(vi->widths & W / 8))
        return fail(v, "%s has no %u-bit lanes", vi->name, W);
    if (!uam_vop_imm_ok(op, W, uam_vop_imm(in)))
        return fail(v, "%s: immediate %u out of range", vi->name, uam_vop_imm(in));
    for (unsigned k = 0; k < 4; k++) {
        if (k > vi->n_src && uam_vop_slot(in, k))
            return fail(v, "%s: a slot the operation does not read is not 0", vi->name);
        if (uam_vop_slot(in, k) + UAM_VOP_SLOT_BYTES > v->ctx->regfile_size)
            return fail(v, "%s: slot at %u out of range", vi->name, uam_vop_slot(in, k));
    }
    const bool summary = !uam_ref_is_none(in->dst);
    if (summary && !vi->summary)
        return fail(v, "%s has no summary", vi->name);
    return none(v, in->a, "a") && none(v, in->b, "b") && none(v, in->c, "c")
        && define(v, in->dst, summary ? 32 : 0);
}

static bool check_insn(vstate *v, const uam_insn *in, unsigned aw)
{
    const unsigned W = in->width;
    const uam_opinfo *oi = &uam_opinfo_table[in->op];
    const uam_helper_desc *hd = NULL;

    if (!valid_width(W))
        return fail(v, "invalid width %u", W);

    /* Guard. */
    if (!uam_ref_is_none(in->guard)) {
        bool ok = oi->props & UAM_P_GUARD;
        if (in->op == UAM_OP_HELPER) {
            const uam_helper_table *ht = v->ctx ? v->ctx->helpers : NULL;
            ok = ht && in->aux < ht->count && ht->desc[in->aux].effect != UAM_HELPER_PURE;
        }
        if (!ok)
            return fail(v, "opcode does not accept a guard");
        if (!use(v, in->guard, 1, "guard"))
            return false;
    }

    switch ((uam_opcode)in->op) {
    case UAM_OP_IMARK:
        if (W != aw || !uam_ref_is_imm(in->a))
            return fail(v, "imark needs an immediate pc of address width");
        if (in->aux == 0)
            return fail(v, "imark length must be non-zero");
        if (in->flags & ~(UAM_IMARK_CONT | UAM_IMARK_BREAK | UAM_IMARK_COST_MASK))
            return fail(v, "imark has unknown flags");
        if ((in->flags & UAM_IMARK_CONT) && v->idx == 0)
            return fail(v, "continuation imark cannot start a block");
        return use(v, in->a, aw, "pc") && none(v, in->b, "b") && none(v, in->c, "c")
            && define(v, in->dst, 0);

    case UAM_OP_GET:
    case UAM_OP_PUT:
        if (W < 8)
            return fail(v, "register access width must be 8..64");
        if (v->ctx && (size_t)in->aux + W / 8 > v->ctx->regfile_size)
            return fail(v, "register offset %u out of range", in->aux);
        if (in->op == UAM_OP_GET)
            return none(v, in->a, "a") && none(v, in->b, "b") && none(v, in->c, "c")
                && define(v, in->dst, W);
        return use(v, in->a, W, "value") && none(v, in->b, "b") && none(v, in->c, "c")
            && define(v, in->dst, 0);

    case UAM_OP_LD:
        return check_mem_flags(v, in) && use(v, in->a, aw, "addr") && none(v, in->b, "b")
            && none(v, in->c, "c") && define(v, in->dst, W);
    case UAM_OP_ST:
        return check_mem_flags(v, in) && use(v, in->a, aw, "addr") && use(v, in->b, W, "value")
            && none(v, in->c, "c") && define(v, in->dst, (in->flags & UAM_ACC_X) ? 1 : 0);
    case UAM_OP_AMO:
        if (in->aux >= UAM_AMO__COUNT)
            return fail(v, "bad amo sub-op %u", in->aux);
        return check_mem_flags(v, in) && use(v, in->a, aw, "addr") && use(v, in->b, W, "value")
            && none(v, in->c, "c") && define(v, in->dst, W);
    case UAM_OP_CAS:
        return check_mem_flags(v, in) && use(v, in->a, aw, "addr") && use(v, in->b, W, "expected")
            && use(v, in->c, W, "new") && define(v, in->dst, W);
    case UAM_OP_FENCE:
        if (in->aux > UAM_FENCE_INSN)
            return fail(v, "bad fence kind");
        return none(v, in->a, "a") && none(v, in->b, "b") && none(v, in->c, "c")
            && define(v, in->dst, 0);

    case UAM_OP_AND: case UAM_OP_OR: case UAM_OP_XOR:
    case UAM_OP_EQ: case UAM_OP_NE:
        /* Legal at W = 1 (boolean logic). */
        goto binary;
    case UAM_OP_ADD: case UAM_OP_SUB: case UAM_OP_MUL: case UAM_OP_MULHU: case UAM_OP_MULHS:
    case UAM_OP_UDIV: case UAM_OP_SDIV: case UAM_OP_UREM: case UAM_OP_SREM:
    case UAM_OP_SHL: case UAM_OP_LSHR: case UAM_OP_ASHR: case UAM_OP_ROTR:
    case UAM_OP_ULT: case UAM_OP_ULE: case UAM_OP_SLT: case UAM_OP_SLE:
    case UAM_OP_CARRY: case UAM_OP_SCARRY: case UAM_OP_SBORROW:
        if (W < 8)
            return fail(v, "width must be 8..64");
    binary:
        return use(v, in->a, W, "a") && use(v, in->b, W, "b") && none(v, in->c, "c")
            && define(v, in->dst, oi->result == UAM_RK_BOOL ? 1 : W);

    case UAM_OP_CLZ: case UAM_OP_CTZ: case UAM_OP_POPCNT: case UAM_OP_BSWAP:
        if (W < (in->op == UAM_OP_BSWAP ? 16u : 8u))
            return fail(v, "width too small");
        return use(v, in->a, W, "a") && none(v, in->b, "b") && none(v, in->c, "c")
            && define(v, in->dst, W);

    case UAM_OP_ZEXT: case UAM_OP_SEXT: case UAM_OP_TRUNC: {
        unsigned sw = temp_width(v, in->a);
        if (sw == 0)
            return fail(v, "conversion source must be a defined temp");
        if (in->op == UAM_OP_TRUNC ? !(sw > W) : !(sw < W))
            return fail(v, "bad conversion %u -> %u bits", sw, W);
        return none(v, in->b, "b") && none(v, in->c, "c") && define(v, in->dst, W);
    }

    case UAM_OP_SELECT:
        return use(v, in->a, 1, "cond") && use(v, in->b, W, "a") && use(v, in->c, W, "b")
            && define(v, in->dst, W);

    case UAM_OP_EXIT:
        if (in->aux > UAM_EXIT_RETRY)
            return fail(v, "bad exit kind");
        return use(v, in->a, aw, "target") && none(v, in->b, "b") && none(v, in->c, "c")
            && define(v, in->dst, 0);

    case UAM_OP_SYSRD:
        if (W < 8)
            return fail(v, "sysreg width must be 8..64");
        return none(v, in->a, "a") && none(v, in->b, "b") && none(v, in->c, "c")
            && define(v, in->dst, W);
    case UAM_OP_SYSWR:
        if (W < 8)
            return fail(v, "sysreg width must be 8..64");
        return use(v, in->a, W, "value") && none(v, in->b, "b") && none(v, in->c, "c")
            && define(v, in->dst, 0);

    case UAM_OP_TRAP:
        if (in->aux > UAM_TRAP_HALT)
            return fail(v, "bad trap class");
        return use(v, in->a, aw, "cause") && use(v, in->b, aw, "tval") && none(v, in->c, "c")
            && define(v, in->dst, 0);

    case UAM_OP_WAIT:
        return use(v, in->a, aw, "next_pc") && none(v, in->b, "b") && none(v, in->c, "c")
            && define(v, in->dst, 0);

    case UAM_OP_HELPER: {
        const uam_helper_table *ht = v->ctx ? v->ctx->helpers : NULL;
        if (!ht || in->aux >= ht->count)
            return fail(v, "unknown helper id %u", in->aux);
        hd = &ht->desc[in->aux];
        const uam_ref args[3] = { in->a, in->b, in->c };
        for (unsigned i = 0; i < 3; i++) {
            if (i < hd->n_args) {
                if (!use(v, args[i], hd->arg_width[i], "arg"))
                    return false;
            } else if (!none(v, args[i], "unused arg")) {
                return false;
            }
        }
        return define(v, in->dst, hd->result_width);
    }

    case UAM_OP_COV: {
        const uam_insn *prev = v->idx ? &v->blk->insn[v->idx - 1] : NULL;
        if (W != 32)
            return fail(v, "cov width must be 32");
        if ((in->flags & ~(UAM_COV_SPLIT | UAM_COV_ERET))
            || in->flags == (UAM_COV_SPLIT | UAM_COV_ERET))
            return fail(v, "bad cov flags");
        if (in->flags) {
            uint32_t k = v->idx + 1;   /* only fences and such markers, then an exit */
            while (k < v->blk->n_insn && (v->blk->insn[k].op == UAM_OP_FENCE
                                          || v->blk->insn[k].op == UAM_OP_FRAME
                                          || (v->blk->insn[k].op == UAM_OP_COV && v->blk->insn[k].flags)))
                k++;
            if (k >= v->blk->n_insn || v->blk->insn[k].op != UAM_OP_EXIT)
                return fail(v, "a split or eret cov must precede an exit (fences between)");
            if ((in->flags & UAM_COV_SPLIT) && k + 1 != v->blk->n_insn)
                return fail(v, "a split cov must precede the block's final exit");
            if ((in->flags & UAM_COV_ERET) && v->blk->insn[k].aux != UAM_EXIT_EXC_RETURN)
                return fail(v, "an eret cov must precede an exception-return exit");
        } else if (!prev || prev->op != UAM_OP_IMARK || (prev->flags & UAM_IMARK_CONT)) {
            return fail(v, "cov must directly follow a non-continuation imark");
        }
        if (!uam_ref_is_imm(in->a) || !uam_ref_is_imm(in->b))
            return fail(v, "cov operands must be immediates");
        /* a split cov's a is the next instruction's pc, not a hash */
        return use(v, in->a, in->flags & UAM_COV_SPLIT ? v->blk->addr_width : 32, "a")
            && use(v, in->b, 32, "b") && none(v, in->c, "c") && define(v, in->dst, 0);
    }

    case UAM_OP_CMPLOG:
        if (W < 8)
            return fail(v, "cmplog width must be 8..64");
        if (in->flags & ~UAM_CMP_KIND_MASK)
            return fail(v, "cmplog has unknown kind flags");
        if (v->idx == 0)
            return fail(v, "cmplog cannot start a block");
        return use(v, in->a, W, "a") && use(v, in->b, W, "b") && none(v, in->c, "c")
            && define(v, in->dst, 0);

    case UAM_OP_FRAME: {
        static const uint8_t kind_of[] = { [UAM_FRAME_CALL] = UAM_EXIT_CALL,
                                           [UAM_FRAME_RET] = UAM_EXIT_RET,
                                           [UAM_FRAME_ERET] = UAM_EXIT_EXC_RETURN };
        if (in->flags != UAM_FRAME_CALL && in->flags != UAM_FRAME_RET && in->flags != UAM_FRAME_ERET)
            return fail(v, "bad frame flags");
        if (W != v->blk->addr_width)
            return fail(v, "frame width must be the address width");
        uint32_t k = v->idx + 1;   /* only fences and markers, then the exit it describes */
        while (k < v->blk->n_insn && (v->blk->insn[k].op == UAM_OP_FENCE
                                      || v->blk->insn[k].op == UAM_OP_FRAME
                                      || (v->blk->insn[k].op == UAM_OP_COV && v->blk->insn[k].flags)))
            k++;
        if (k >= v->blk->n_insn || v->blk->insn[k].op != UAM_OP_EXIT
            || v->blk->insn[k].aux != kind_of[in->flags])
            return fail(v, "a frame must precede an exit of its kind (fences between)");
        const uam_ref g = v->blk->insn[k].guard;
        if (uam_ref_is_none(g) ? !uam_ref_is_imm(in->b) : in->b != g)
            return fail(v, "a frame's b must be its exit's guard");
        if ((in->flags & UAM_FRAME_CALL) && !uam_ref_is_imm(in->a))
            return fail(v, "a call frame's return address must be an immediate");
        return use(v, in->a, W, "a") && use(v, in->b, 1, "b") && use(v, in->c, W, "c")
            && define(v, in->dst, 0);
    }

    case UAM_OP_COST:
        return use(v, in->a, W, "cycles") && none(v, in->b, "b") && none(v, in->c, "c")
            && define(v, in->dst, 0);

    case UAM_OP_FADD: case UAM_OP_FSUB: case UAM_OP_FMUL: case UAM_OP_FDIV:
    case UAM_OP_FSQRT: case UAM_OP_FMA: case UAM_OP_FCVT: case UAM_OP_FTOI:
    case UAM_OP_FFROMI: case UAM_OP_FCMP: case UAM_OP_FCLASS: case UAM_OP_FENV:
        return check_fop(v, in);

    case UAM_OP_VOP:
        return check_vop(v, in);

    case UAM_OP__COUNT:
        break;
    }
    return fail(v, "invalid opcode %u", in->op);
}

static bool may_fault(const uam_insn *in, const uam_verify_ctx *ctx)
{
    if (uam_opinfo_table[in->op].props & UAM_P_FAULT)
        return true;
    if (in->op == UAM_OP_HELPER && ctx && ctx->helpers && in->aux < ctx->helpers->count)
        return ctx->helpers->desc[in->aux].effect & UAM_HELPER_MAY_FAULT;
    return false;
}

/* An LD's or ST's offset (ir.h, "An access's offset"): only in a block built with bus
 * timing, never on a store-conditional, and below the static cost `cost` of its
 * instruction plus the dynamic costs that can run after it there (to the next IMARK): the
 * access is made before the instruction ends. A COST of a computed amount bounds nothing;
 * one whose guard is a false constant never runs. */
static bool check_offset(vstate *v, const uam_insn *in, uint32_t cost)
{
    if (!v->ctx || !v->ctx->bus)
        return fail(v, "an access offset (aux %u) in a block built without bus timing", in->aux);
    if (in->op == UAM_OP_ST && (in->flags & UAM_ACC_X))
        return fail(v, "a store-conditional takes no access offset");
    const uam_block *blk = v->blk;
    uint64_t room = cost;
    for (uint32_t k = v->idx + 1; k < blk->n_insn && blk->insn[k].op != UAM_OP_IMARK; k++) {
        const uam_insn *c = &blk->insn[k];
        if (c->op != UAM_OP_COST)
            continue;
        if (uam_ref_is_imm(c->guard) && !(blk->imm[uam_ref_index(c->guard)] & 1))
            continue;
        if (!uam_ref_is_imm(c->a))
            return true;
        room += blk->imm[uam_ref_index(c->a)] & uam_mask(c->width);
        if (room > UINT32_MAX)
            return true;
    }
    if (in->aux - 1 >= room)
        return fail(v, "access offset %u is not before its instruction's end (%llu cycles at "
                    "most from its start and the costs before it)", in->aux - 1,
                    (unsigned long long)room);
    return true;
}

static bool is_terminator(const uam_insn *in)
{
    if (in->op == UAM_OP_TRAP || in->op == UAM_OP_EXIT)
        return uam_ref_is_none(in->guard);
    return in->op == UAM_OP_WAIT;
}

bool uam_verify(const uam_block *blk, const uam_verify_ctx *ctx, char *err, size_t errlen)
{
    vstate v = { .blk = blk, .ctx = ctx, .err = err, .errlen = errlen, .idx = 0 };
    if (err && errlen)
        err[0] = '\0';

    if (blk->addr_width != 32 && blk->addr_width != 64)
        return fail(&v, "address width must be 32 or 64");
    if (blk->n_insn == 0 || blk->insn[0].op != UAM_OP_IMARK)
        return fail(&v, "block must start with imark");
    if (blk->n_pages > 2)
        return fail(&v, "block covers more than two pages");

    v.defined = calloc(blk->n_temp ? blk->n_temp : 1, 1);
    if (!v.defined)
        return fail(&v, "out of memory");

    bool ok = true;
    bool put_seen = false;      /* commit rule: a PUT in the current instruction */
    uint32_t imarks = 0;
    uint32_t cost = 1;          /* the current instruction's static cost */

    for (v.idx = 0; v.idx < blk->n_insn && ok; v.idx++) {
        const uam_insn *in = &blk->insn[v.idx];
        if (in->op >= UAM_OP__COUNT) {
            ok = fail(&v, "invalid opcode %u", in->op);
            break;
        }
        if (in->op == UAM_OP_IMARK) {
            put_seen = false;
            imarks++;
            cost = uam_imark_cost(in);
        }
        if (!check_insn(&v, in, blk->addr_width)) {
            ok = false;
            break;
        }
        if ((in->op == UAM_OP_LD || in->op == UAM_OP_ST) && in->aux
            && !check_offset(&v, in, cost)) {
            ok = false;
            break;
        }
        if (may_fault(in, ctx) && put_seen) {
            ok = fail(&v, "commit rule: may-fault op after a register write in the same instruction");
            break;
        }
        if (in->op == UAM_OP_PUT || in->op == UAM_OP_VOP)
            put_seen = true;
        bool term = is_terminator(in);
        bool last = v.idx + 1 == blk->n_insn;
        if (term != last) {
            ok = fail(&v, last ? "block must end with an unguarded exit, trap or wait"
                               : "terminator before end of block");
            break;
        }
        if (in->op == UAM_OP_FENCE && in->aux == UAM_FENCE_INSN
            && !(v.idx + 1 < blk->n_insn && is_terminator(&blk->insn[v.idx + 1]))) {
            ok = fail(&v, "fence.insn must be followed by the block terminator");
            break;
        }
    }

    if (ok && imarks != blk->n_guest) {
        v.idx = 0;
        ok = fail(&v, "n_guest (%u) does not match imark count (%u)", blk->n_guest, imarks);
    }
    if (ok && ctx && ctx->max_guest_insns && blk->n_guest > ctx->max_guest_insns) {
        v.idx = 0;
        ok = fail(&v, "block has %u guest instructions (max %u)", blk->n_guest,
                  ctx->max_guest_insns);
    }
    free(v.defined);
    return ok;
}
