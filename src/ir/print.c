/*
 * print.c - Canonical text form of UAM-IR (docs/uam-isa.md section 12).
 */
#include "uam/ir.h"

static const char *const amo_names[] = {
    "xchg", "add", "and", "or", "xor", "smin", "smax", "umin", "umax",
};
static const char *const fence_names[] = { "acq", "rel", "full", "insn" };
static const char *const exit_names[]  = { "jump", "call", "ret", "exc_return", "retry" };
static const char *const trap_names[]  = { "exception", "debug", "halt" };

static void print_ref(FILE *out, const uam_block *blk, uam_ref r)
{
    if (uam_ref_is_none(r))
        fputs("_", out);
    else if (uam_ref_is_imm(r)) {
        uint32_t i = uam_ref_index(r);
        uint64_t v = i < blk->n_imm ? blk->imm[i] : 0;
        if (v < 10)
            fprintf(out, "%llu", (unsigned long long)v);
        else
            fprintf(out, "0x%llx", (unsigned long long)v);
    } else
        fprintf(out, "t%u", r);
}

static const char *reg_name(const uam_print_ctx *ctx, uint32_t off, unsigned w)
{
    if (!ctx || !ctx->regs)
        return NULL;
    for (size_t i = 0; i < ctx->n_regs; i++)
        if (ctx->regs[i].offset == off && ctx->regs[i].width == w)
            return ctx->regs[i].name;
    return NULL;
}

static void print_mem_flags(FILE *out, unsigned f)
{
    fputs((f & UAM_ACC_BE) ? ".be" : ".le", out);
    if (f & UAM_ACC_X)       fputs(".x", out);
    if (f & UAM_ACC_ALIGNED) fputs(".al", out);
    if ((f & UAM_ACC_ACQ) && (f & UAM_ACC_REL)) fputs(".sc", out);
    else if (f & UAM_ACC_ACQ) fputs(".acq", out);
    else if (f & UAM_ACC_REL) fputs(".rel", out);
    if (f & UAM_ACC_UNPRIV)  fputs(".unpriv", out);
    if (f & UAM_ACC_PHYS)    fputs(".phys", out);
}

/* An F op's aux bits, as {rf32,report,...}; nothing when there are none. */
static void print_fop_aux(FILE *out, const uam_insn *in)
{
    static const struct { uint32_t bit; const char *name; } bits[] = {
        { UAM_F_RF32, "rf32" }, { UAM_F_REPORT, "report" }, { UAM_F_EXACT, "exact" },
        { UAM_F_SIGNALLING, "signalling" }, { UAM_F_SIGNED, "signed" }, { UAM_F_TRUNC, "trunc" },
        { UAM_F_I64, "i64" }, { UAM_F_INVCONST, "invconst" }, { UAM_F_REPORT_OR, "report-or" },
        { UAM_F_RCLASS, "rclass" }, { UAM_F_RCMP, "rcmp" }, { UAM_F_WIDEN, "widen" },
    };
    const bool fma = in->op == UAM_OP_FMA;
    const bool conv = in->op == UAM_OP_FTOI || in->op == UAM_OP_FFROMI;
    const char *sep = " {";
    for (unsigned k = 0; k < UAM_ARRAY_LEN(bits); k++) {
        if (fma && bits[k].bit > UAM_F_REPORT && bits[k].bit <= UAM_F_INVCONST)
            continue;   /* the negations' bits */
        if (in->aux & bits[k].bit) {
            fprintf(out, "%s%s", sep, bits[k].name);
            sep = ",";
        }
    }
    if (fma && (in->aux >> UAM_F_FMA_SHIFT & 0xF)) {
        fprintf(out, "%sneg=%u", sep, (unsigned)(in->aux >> UAM_F_FMA_SHIFT & 0xF));
        sep = ",";
    }
    if (conv && uam_f_scale(in->aux)) {
        fprintf(out, "%sscale=%d", sep, uam_f_scale(in->aux));
        sep = ",";
    }
    if (*sep == ',')
        fputs("}", out);
}

void uam_print_insn(FILE *out, const uam_block *blk, const uam_insn *in, const uam_print_ctx *ctx)
{
    const uam_opinfo *oi = &uam_opinfo_table[in->op];
    char lhs[32] = "";

    if (in->op == UAM_OP_IMARK) {
        fputs("imark   ", out);
        print_ref(out, blk, in->a);
        fprintf(out, " {len=%u%s%s", in->aux, (in->flags & UAM_IMARK_CONT) ? ",cont" : "",
                (in->flags & UAM_IMARK_BREAK) ? ",break" : "");
        if (in->flags & UAM_IMARK_COST_MASK)
            fprintf(out, ",cost=%u", (unsigned)uam_imark_cost(in));
        fputs("}\n", out);
        return;
    }

    if (!uam_ref_is_none(in->guard))
        snprintf(lhs, sizeof(lhs), "[t%u] ", in->guard);
    fprintf(out, "  %-7s", lhs);
    if (!uam_ref_is_none(in->dst)) {
        char d[24];
        snprintf(d, sizeof(d), "t%u:%u", in->dst, blk->temp_width[in->dst]);
        fprintf(out, "%-6s = ", d);
    } else {
        fputs("         ", out);
    }

    fputs(oi->mnemonic, out);
    if (in->op == UAM_OP_LD || in->op == UAM_OP_ST || in->op == UAM_OP_AMO || in->op == UAM_OP_CAS)
        print_mem_flags(out, in->flags);
    if (in->op == UAM_OP_AMO && in->aux < UAM_ARRAY_LEN(amo_names))
        fprintf(out, ".%s", amo_names[in->aux]);
    fprintf(out, ".%u ", in->width);

    if (in->op == UAM_OP_VOP) {   /* OP v[d] = v[a], ...: the slots by their offsets */
        const unsigned op = uam_vop_kind(in);
        const uam_vopinfo *vi = op < UAM_V__COUNT ? &uam_vopinfo_table[op] : NULL;
        fprintf(out, "%s v[%u] =", vi ? vi->name : "?", uam_vop_slot(in, 0));
        for (unsigned k = 1; vi && k <= vi->n_src; k++)
            fprintf(out, "%s v[%u]", k > 1 ? "," : "", uam_vop_slot(in, k));
        if (uam_vop_imm(in))
            fprintf(out, " {imm=%u}", uam_vop_imm(in));
        fputc('\n', out);
        return;
    }

    const uam_ref srcs[3] = { in->a, in->b, in->c };
    unsigned n = oi->n_src;
    if (in->op == UAM_OP_HELPER || (oi->props & UAM_P_PROF_F)) {
        n = 0;
        for (unsigned i = 0; i < 3; i++)
            if (!uam_ref_is_none(srcs[i]))
                n = i + 1;
    }
    for (unsigned i = 0; i < n; i++) {
        if (i)
            fputs(", ", out);
        print_ref(out, blk, srcs[i]);
    }

    switch ((uam_opcode)in->op) {
    case UAM_OP_GET:
    case UAM_OP_PUT: {
        const char *nm = reg_name(ctx, in->aux, in->width);
        if (nm)
            fprintf(out, " {%s}", nm);
        else
            fprintf(out, " {reg+%u}", in->aux);
        break;
    }
    case UAM_OP_LD:
    case UAM_OP_ST:
        if (in->aux)   /* an access offset (bus timing) */
            fprintf(out, " {at=%u}", in->aux - 1);
        break;
    case UAM_OP_FENCE:
        fprintf(out, " {%s}", in->aux < 4 ? fence_names[in->aux] : "?");
        break;
    case UAM_OP_EXIT:
        fprintf(out, " {%s}", in->aux < 5 ? exit_names[in->aux] : "?");
        break;
    case UAM_OP_FRAME:
        fprintf(out, " {%s}", in->flags == UAM_FRAME_CALL ? "call" : in->flags == UAM_FRAME_RET ? "ret"
                              : in->flags == UAM_FRAME_ERET ? "eret" : "?");
        break;
    case UAM_OP_TRAP:
        fprintf(out, " {%s}", in->aux < 3 ? trap_names[in->aux] : "?");
        break;
    case UAM_OP_SYSRD:
    case UAM_OP_SYSWR:
        fprintf(out, " {sys 0x%x}", in->aux);
        break;
    case UAM_OP_HELPER:
        if (ctx && ctx->helpers && in->aux < ctx->helpers->count)
            fprintf(out, " {%s}", ctx->helpers->desc[in->aux].name);
        else
            fprintf(out, " {helper %u}", in->aux);
        break;
    default:
        if (oi->props & UAM_P_PROF_F)
            print_fop_aux(out, in);
        break;
    }
    fputc('\n', out);
}

void uam_print_block(FILE *out, const uam_block *blk, const uam_print_ctx *ctx)
{
    fprintf(out, "block 0x%llx: %u guest insns, %u ops, %u temps\n",
            (unsigned long long)blk->guest_pc, blk->n_guest, blk->n_insn, blk->n_temp);
    for (uint32_t i = 0; i < blk->n_insn; i++)
        uam_print_insn(out, blk, &blk->insn[i], ctx);
}
