/*
 * ir.c - The shader programs of the 3D library (uam/gfx_ir.h): the checker, and making a
 * program from code it accepts. A program is what exec.c runs without looking again, so
 * every index, block and jump that exec.c relies on is checked here.
 */
#include <stdlib.h>

#include "gfx_int.h"

/* ---- what each operation takes ------------------------------------------------------------ */

enum {
    RESULT = 1,         /* writes a register or a condition */
    BITS = 2,           /* the result is bits: not scaled, clamped or rounded */
    TEXTURE = 4,        /* names a unit and a target */
    TEST = 8,           /* flow under a condition */
    JUMP = 16,          /* names an instruction */
    ONLY_VS = 32, ONLY_FS = 64,
};
typedef struct op_info {
    char    name[8];
    uint8_t nsrc, flags;
} op_info;

static const op_info ops[UAM_GFX_OP_COUNT] = {
    [UAM_GFX_OP_END] = { "END", 0, 0 },
    [UAM_GFX_OP_MOV] = { "MOV", 1, RESULT },
    [UAM_GFX_OP_ADD] = { "ADD", 2, RESULT },
    [UAM_GFX_OP_MUL] = { "MUL", 2, RESULT },
    [UAM_GFX_OP_MAD] = { "MAD", 3, RESULT },
    [UAM_GFX_OP_MIN] = { "MIN", 2, RESULT },
    [UAM_GFX_OP_MAX] = { "MAX", 2, RESULT },
    [UAM_GFX_OP_FRC] = { "FRC", 1, RESULT },
    [UAM_GFX_OP_FLR] = { "FLR", 1, RESULT },
    [UAM_GFX_OP_DIV] = { "DIV", 2, RESULT },
    [UAM_GFX_OP_LRP] = { "LRP", 3, RESULT },
    [UAM_GFX_OP_DP2] = { "DP2", 2, RESULT },
    [UAM_GFX_OP_DP3] = { "DP3", 2, RESULT },
    [UAM_GFX_OP_DP4] = { "DP4", 2, RESULT },
    [UAM_GFX_OP_DPH] = { "DPH", 2, RESULT },
    [UAM_GFX_OP_NRM] = { "NRM", 1, RESULT },
    [UAM_GFX_OP_LIT] = { "LIT", 1, RESULT },
    [UAM_GFX_OP_RCP] = { "RCP", 1, RESULT },
    [UAM_GFX_OP_RSQ] = { "RSQ", 1, RESULT },
    [UAM_GFX_OP_EX2] = { "EX2", 1, RESULT },
    [UAM_GFX_OP_LG2] = { "LG2", 1, RESULT },
    [UAM_GFX_OP_POW] = { "POW", 2, RESULT },
    [UAM_GFX_OP_SIN] = { "SIN", 1, RESULT },
    [UAM_GFX_OP_COS] = { "COS", 1, RESULT },
    [UAM_GFX_OP_SLT] = { "SLT", 2, RESULT },
    [UAM_GFX_OP_SGE] = { "SGE", 2, RESULT },
    [UAM_GFX_OP_SEQ] = { "SEQ", 2, RESULT },
    [UAM_GFX_OP_SNE] = { "SNE", 2, RESULT },
    [UAM_GFX_OP_SGT] = { "SGT", 2, RESULT },
    [UAM_GFX_OP_SLE] = { "SLE", 2, RESULT },
    [UAM_GFX_OP_SEL] = { "SEL", 3, RESULT },
    [UAM_GFX_OP_DDX] = { "DDX", 1, RESULT | ONLY_FS },
    [UAM_GFX_OP_DDY] = { "DDY", 1, RESULT | ONLY_FS },
    [UAM_GFX_OP_TEX] = { "TEX", 1, RESULT | TEXTURE },
    [UAM_GFX_OP_TXB] = { "TXB", 1, RESULT | TEXTURE | ONLY_FS },
    [UAM_GFX_OP_TXL] = { "TXL", 1, RESULT | TEXTURE },
    [UAM_GFX_OP_TXP] = { "TXP", 1, RESULT | TEXTURE },
    [UAM_GFX_OP_TXD] = { "TXD", 3, RESULT | TEXTURE },
    [UAM_GFX_OP_PK2H] = { "PK2H", 1, RESULT | BITS },
    [UAM_GFX_OP_UP2H] = { "UP2H", 1, RESULT },
    [UAM_GFX_OP_PK2US] = { "PK2US", 1, RESULT | BITS },
    [UAM_GFX_OP_UP2US] = { "UP2US", 1, RESULT },
    [UAM_GFX_OP_PK4B] = { "PK4B", 1, RESULT | BITS },
    [UAM_GFX_OP_UP4B] = { "UP4B", 1, RESULT },
    [UAM_GFX_OP_PK4UB] = { "PK4UB", 1, RESULT | BITS },
    [UAM_GFX_OP_UP4UB] = { "UP4UB", 1, RESULT },
    [UAM_GFX_OP_IF] = { "IF", 0, TEST },
    [UAM_GFX_OP_ELSE] = { "ELSE", 0, 0 },
    [UAM_GFX_OP_ENDIF] = { "ENDIF", 0, 0 },
    [UAM_GFX_OP_LOOP] = { "LOOP", 1, 0 },
    [UAM_GFX_OP_ENDLOOP] = { "ENDLOOP", 0, 0 },
    [UAM_GFX_OP_BRK] = { "BRK", 0, TEST },
    [UAM_GFX_OP_BRA] = { "BRA", 0, TEST | JUMP | ONLY_VS },
    [UAM_GFX_OP_CALL] = { "CALL", 0, TEST | JUMP },
    [UAM_GFX_OP_RET] = { "RET", 0, TEST },
    [UAM_GFX_OP_KIL] = { "KIL", 0, TEST | ONLY_FS },
};

/* ---- the message ----------------------------------------------------------------------------- */

/* Written by hand: the library needs nothing of stdio (tests/gfx/arith-check.sh). */
typedef struct text {
    char  *p;
    size_t left;        /* with the final 0 */
} text;

static void put(text *t, const char *s)
{
    for (; *s && t->left > 1; s++, t->left--)
        *t->p++ = *s;
    if (t->left)
        *t->p = 0;
}
static void put_number(text *t, uint32_t v)
{
    char b[11];
    unsigned i = sizeof b - 1;
    b[i] = 0;
    do
        b[--i] = (char)('0' + v % 10);
    while (v /= 10);
    put(t, b + i);
}

/* "instruction 3 (MAD): " what; src: the source it is about, 1 to 3, or 0. */
static uam_status refuse(text *t, const uam_gfx_code *c, uint32_t i, unsigned src,
                         const char *what)
{
    put(t, "instruction ");
    put_number(t, i);
    if (c->ins[i].op < UAM_GFX_OP_COUNT) {
        put(t, " (");
        put(t, ops[c->ins[i].op].name);
        put(t, ")");
    }
    put(t, ": ");
    if (src) {
        put(t, "source ");
        put_number(t, src);
        put(t, ": ");
    }
    put(t, what);
    return UAM_ERR_INVALID;
}
static uam_status refuse_code(text *t, const char *what)
{
    put(t, what);
    return UAM_ERR_INVALID;
}

/* ---- one instruction ------------------------------------------------------------------------- */

static const char *check_source(const uam_gfx_code *c, const uam_gfx_src *s)
{
    uint32_t n;
    switch (s->file) {
    case UAM_GFX_FILE_TEMP:    n = UAM_GFX_MAX_TEMPS; break;
    case UAM_GFX_FILE_INPUT:   n = c->stage == UAM_GFX_STAGE_VERTEX ? UAM_GFX_MAX_INPUTS
                                                                    : UAM_GFX_IN_FACE + 1; break;
    case UAM_GFX_FILE_CONST:   n = UAM_GFX_MAX_CONSTS; break;
    case UAM_GFX_FILE_LITERAL: n = c->nlits; break;
    case UAM_GFX_FILE_ADDR:    n = UAM_GFX_MAX_ADDRS; break;
    case UAM_GFX_FILE_NONE:    return "missing";
    default:                   return "not a file that can be read";
    }
    if (s->index >= n)
        return "no such register";
    if (s->neg > 1 || s->abs > 1)
        return "neg and abs are 0 or 1";
    if (s->rel && s->file != UAM_GFX_FILE_CONST && s->file != UAM_GFX_FILE_INPUT)
        return "only constants and inputs are indexed by an address register";
    if (s->rel > UAM_GFX_REL(UAM_GFX_MAX_ADDRS - 1, 3))
        return "no such address register";
    return NULL;
}

static bool source_empty(const uam_gfx_src *s)
{
    return !s->index && !s->file && !s->swz && !s->abs && !s->neg && !s->rel;
}

static const char *check_result(const uam_gfx_code *c, const uam_gfx_ins *in)
{
    uint32_t n;
    switch (in->file) {
    case UAM_GFX_FILE_NONE:   n = 1; break;
    case UAM_GFX_FILE_TEMP:   n = UAM_GFX_MAX_TEMPS; break;
    case UAM_GFX_FILE_ADDR:   n = UAM_GFX_MAX_ADDRS; break;
    case UAM_GFX_FILE_OUTPUT: n = c->stage == UAM_GFX_STAGE_VERTEX ? UAM_GFX_MAX_OUTPUTS
                                                                   : UAM_GFX_OUT_DEPTH + 1; break;
    default:                  return "the result goes to a file that cannot be written";
    }
    if (in->dst >= n)
        return "the result goes to a register that does not exist";
    if (in->mask > 15)
        return "the mask has more than four components";
    if (in->cc_write > UAM_GFX_MAX_CONDS)
        return "no such condition register";
    return NULL;
}

static uam_status check_ins(const uam_gfx_code *c, uint32_t i, text *t)
{
    const uam_gfx_ins *in = &c->ins[i];
    if (in->op >= UAM_GFX_OP_COUNT)
        return refuse(t, c, i, 0, "not an operation");
    const op_info *op = &ops[in->op];
    if (c->stage == UAM_GFX_STAGE_VERTEX ? op->flags & ONLY_FS : op->flags & ONLY_VS)
        return refuse(t, c, i, 0, "not an operation of this stage");

    for (unsigned k = 0; k < 3; k++) {
        const uam_gfx_src *s = &in->src[k];
        const char *bad = k < op->nsrc ? check_source(c, s)
                        : source_empty(s) ? NULL : "not used by the operation and not zero";
        if (bad)
            return refuse(t, c, i, k + 1, bad);
    }

    if (op->flags & RESULT) {
        const char *bad = check_result(c, in);
        if (bad)
            return refuse(t, c, i, 0, bad);
        if (in->scale < -3 || in->scale > 3 || in->sat > 1 || in->prec > UAM_GFX_PREC_FX12)
            return refuse(t, c, i, 0, "scale, sat or prec is out of range");
        if ((op->flags & BITS) && (in->scale || in->sat || in->prec))
            return refuse(t, c, i, 0, "the result is bits: scale, sat and prec do not apply");
    } else if (in->op == UAM_GFX_OP_LOOP) {
        const uam_gfx_src *s = &in->src[0];
        if ((s->file != UAM_GFX_FILE_CONST && s->file != UAM_GFX_FILE_LITERAL) || s->rel)
            return refuse(t, c, i, 1, "a loop's count is a constant or a literal");
        const bool none = !in->file && !in->dst && !in->mask;
        const bool addr = in->file == UAM_GFX_FILE_ADDR && in->dst < UAM_GFX_MAX_ADDRS &&
                          in->mask <= 15;
        if (!none && !addr)
            return refuse(t, c, i, 0, "the counter goes to an address register or nowhere");
    } else if (in->file || in->dst || in->mask) {
        return refuse(t, c, i, 0, "it has no result, and file, dst or mask is not zero");
    }
    if (!(op->flags & RESULT) && (in->scale || in->sat || in->prec || in->cc_write))
        return refuse(t, c, i, 0, "it has no result, and scale, sat, prec or cc_write is not zero");

    if (op->flags & (RESULT | TEST)) {
        if (in->cc_test > UAM_GFX_CC_FALSE || in->cc_reg >= UAM_GFX_MAX_CONDS)
            return refuse(t, c, i, 0, "no such condition");
    } else if (in->cc_test || in->cc_reg || in->cc_swz) {
        return refuse(t, c, i, 0,
                      "it takes no condition, and cc_test, cc_reg or cc_swz is not zero");
    }

    if (op->flags & TEXTURE) {
        if (in->unit >= UAM_GFX_MAX_UNITS || in->target > UAM_GFX_TEX_CUBE)
            return refuse(t, c, i, 0, "no such texture unit or target");
    } else if (in->unit || in->target) {
        return refuse(t, c, i, 0, "it reads no texture, and unit or target is not zero");
    }

    if (op->flags & JUMP) {
        if (in->jump >= c->nins)
            return refuse(t, c, i, 0, "it goes to an instruction that does not exist");
    } else if (in->jump) {
        return refuse(t, c, i, 0, "it goes nowhere, and jump is not zero");
    }
    return UAM_OK;
}

/* ---- blocks ---------------------------------------------------------------------------------- */

/* What the walk over the blocks finds. An instruction's `block` is the arm or loop it stands in,
 * named by the instruction that opens it plus one (IF, ELSE, LOOP), 0 outside. IF, ELSE,
 * ENDIF, LOOP and ENDLOOP stand in the block around theirs. */
typedef struct flow {
    uint16_t block, to, out;    /* to, out: uam_gfxi_ins */
} flow;

static uam_status check_flow(const uam_gfx_code *c, flow *f, text *t)
{
    uint16_t open[UAM_GFX_MAX_NEST];    /* the instruction that opened each block or its arm */
    unsigned depth = 0;
    for (uint32_t i = 0; i < c->nins; i++) {
        const unsigned op = c->ins[i].op;
        const uint32_t top = depth ? open[depth - 1] : 0;
        const unsigned top_op = depth ? c->ins[top].op : (unsigned)UAM_GFX_OP_END;
        if (op == UAM_GFX_OP_ELSE && top_op != UAM_GFX_OP_IF)
            return refuse(t, c, i, 0, "no IF is open here");
        if (op == UAM_GFX_OP_ENDIF && top_op != UAM_GFX_OP_IF && top_op != UAM_GFX_OP_ELSE)
            return refuse(t, c, i, 0, "no IF is open here");
        if (op == UAM_GFX_OP_ENDLOOP && top_op != UAM_GFX_OP_LOOP)
            return refuse(t, c, i, 0, "no LOOP is open here");
        if (op == UAM_GFX_OP_ELSE || op == UAM_GFX_OP_ENDIF || op == UAM_GFX_OP_ENDLOOP) {
            f[top].to = (uint16_t)i;
            f[i].to = (uint16_t)top;
            depth--;
        }
        f[i].block = depth ? (uint16_t)(open[depth - 1] + 1) : 0;
        if (op == UAM_GFX_OP_BRK) {
            unsigned d = depth;
            while (d && c->ins[open[d - 1]].op != UAM_GFX_OP_LOOP)
                d--;
            if (!d)
                return refuse(t, c, i, 0, "no LOOP is open here");
        }
        if (op == UAM_GFX_OP_IF || op == UAM_GFX_OP_ELSE || op == UAM_GFX_OP_LOOP) {
            if (depth == UAM_GFX_MAX_NEST)
                return refuse(t, c, i, 0, "too many blocks inside each other");
            open[depth++] = (uint16_t)i;
        }
    }
    if (depth)
        return refuse(t, c, open[depth - 1], 0, "the block is not closed");
    for (uint32_t i = 0; i < c->nins; i++) {
        const uam_gfx_ins *in = &c->ins[i];
        /* f[].to of a block's head is its end by now */
        f[i].out = (uint16_t)(f[i].block ? f[f[i].block - 1].to : c->nins);
        if (in->op != UAM_GFX_OP_BRA && in->op != UAM_GFX_OP_CALL)
            continue;
        /* an ELSE or an end closes a block that a jump to it would not have opened */
        const unsigned at = c->ins[in->jump].op;
        const bool closes = at == UAM_GFX_OP_ELSE || at == UAM_GFX_OP_ENDIF ||
                            at == UAM_GFX_OP_ENDLOOP;
        if (in->op == UAM_GFX_OP_BRA && (closes || f[in->jump].block != f[i].block))
            return refuse(t, c, i, 0, "it goes into or out of a block");
        if (in->op == UAM_GFX_OP_CALL && (closes || f[in->jump].block))
            return refuse(t, c, i, 0, "it calls into a block");
        f[i].to = in->jump;
    }
    return UAM_OK;
}

/* The whole code; f: nins entries, zero. */
static uam_status check(const uam_gfx_code *c, flow *f, text *t)
{
    for (uint32_t i = 0; i < c->nins; i++) {
        const uam_status st = check_ins(c, i, t);
        if (st != UAM_OK)
            return st;
    }
    return check_flow(c, f, t);
}
static uam_status check_code(const uam_gfx_code *c, text *t)
{
    if (!c)
        return refuse_code(t, "no code");
    if (c->stage > UAM_GFX_STAGE_FRAGMENT)
        return refuse_code(t, "no such stage");
    if (!c->nins || !c->ins)
        return refuse_code(t, "no instructions");
    if (c->nins > UAM_GFX_MAX_INS)
        return refuse_code(t, "too many instructions");
    if (c->nlits > UAM_GFX_MAX_INS)
        return refuse_code(t, "too many literals");
    if (c->nlits && !c->lits)
        return refuse_code(t, "literals are counted and not there");
    return UAM_OK;
}

/* ---- programs -------------------------------------------------------------------------------- */

/* What of the registers the program can touch. */
static void survey(uam_gfx_program *p)
{
    for (uint32_t i = 0; i < p->nins; i++) {
        const uam_gfx_ins *in = &p->ins[i].i;
        if (in->file == UAM_GFX_FILE_TEMP && in->dst >= p->ntemps)
            p->ntemps = in->dst + 1u;
        if (in->file == UAM_GFX_FILE_OUTPUT)
            p->outputs |= UINT32_C(1) << in->dst;
        if (in->op == UAM_GFX_OP_KIL)
            p->kills = true;
        if (ops[in->op].flags & TEXTURE)
            p->units |= UINT32_C(1) << in->unit;
        for (unsigned k = 0; k < 3; k++) {
            const uam_gfx_src *s = &in->src[k];
            if (s->file == UAM_GFX_FILE_TEMP && s->index >= p->ntemps)
                p->ntemps = s->index + 1u;
            if (s->file == UAM_GFX_FILE_INPUT)
                p->inputs |= s->rel ? UINT32_MAX : UINT32_C(1) << s->index;
        }
    }
}

uam_gfx_program *uam_gfx_program_create(const uam_gfx_code *code, char *why, size_t n)
{
    text t = { why, why ? n : 0 };
    put(&t, "");
    if (check_code(code, &t) != UAM_OK)
        return NULL;
    /* the literals follow the instructions, aligned */
    const size_t head = (sizeof(uam_gfx_program) + code->nins * sizeof(uam_gfxi_ins) + 7) &
                        ~(size_t)7;
    uam_gfx_program *p = calloc(1, head + code->nlits * 4 * sizeof(float));
    flow *f = calloc(code->nins, sizeof *f);
    uam_gfx_ins *copy = calloc(code->nins, sizeof *copy);
    if (!p || !f || !copy) {
        put(&t, "out of memory");
        goto fail;
    }
    /* the copy is what is checked: nothing can change it in between */
    memcpy(copy, code->ins, code->nins * sizeof *copy);
    const uam_gfx_code own = { .stage = code->stage, .nins = code->nins, .nlits = code->nlits,
                               .ins = copy };
    if (check(&own, f, &t) != UAM_OK)
        goto fail;
    p->stage = own.stage;
    p->nins = own.nins;
    p->nlits = own.nlits;
    p->lits = (float *)(void *)((char *)p + head);
    if (own.nlits)
        memcpy(p->lits, code->lits, own.nlits * 4 * sizeof(float));
    for (uint32_t i = 0; i < own.nins; i++)
        p->ins[i] = (uam_gfxi_ins){ .i = copy[i], .to = f[i].to, .out = f[i].out };
    survey(p);
    free(copy);
    free(f);
    return p;
fail:
    free(copy);
    free(f);
    free(p);
    return NULL;
}

void uam_gfx_program_destroy(uam_gfx_program *p)
{
    free(p);
}

uam_gfx_code uam_gfx_program_code(const uam_gfx_program *p)
{
    return (uam_gfx_code){ .stage = p->stage, .nins = p->nins, .nlits = p->nlits, .lits = p->lits };
}

uam_gfx_ins uam_gfx_program_ins(const uam_gfx_program *p, uint32_t i)
{
    return p->ins[i].i;
}

uam_status uam_gfx_program_check(const uam_gfx_code *code, char *why, size_t n)
{
    text t = { why, why ? n : 0 };
    put(&t, "");
    uam_status st = check_code(code, &t);
    if (st != UAM_OK)
        return st;
    flow *f = calloc(code->nins, sizeof *f);
    if (!f) {
        put(&t, "out of memory");
        return UAM_ERR_NOMEM;
    }
    st = check(code, f, &t);
    free(f);
    return st;
}
