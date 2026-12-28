/*
 * glsl.c - Translating a shader program of the 3D library into GLSL.
 *
 * Every register is a global variable, and every instruction one block that reads its sources into
 * a, b and c, computes r, scales, clamps and rounds it, and writes the components whose
 * condition holds. Flow takes one of two forms:
 *
 *   structured   IF, LOOP and CALL become if, for and a function for each called instruction. For
 *                programs with no BRA whose calls do not nest too deep and stay small when a driver
 *                puts each in its place.
 *   flat         every other program: a loop around a switch, a case for each stretch without
 *                flow, a variable that says which is next, and stacks for loops and calls. It takes
 *                any code the checker takes, and is slower on a GPU.
 *
 * A run stops after UAM_GFX_MAX_STEPS instructions, counted a stretch or a loop's round at a time,
 * where the program could come to that at all.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "glsl.h"

/* ---- text ---------------------------------------------------------------------------------------- */

typedef struct text {
    char  *p;
    size_t n, room;
    bool   bad;                 /* no memory, or too long */
} text;

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static void put(text *t, const char *fmt, ...)
{
    for (;;) {
        va_list ap;
        if (t->bad)
            return;
        va_start(ap, fmt);
        const int n = vsnprintf(t->p ? t->p + t->n : NULL, t->room - t->n, fmt, ap);
        va_end(ap);
        if (n < 0 || t->n + (size_t)n >= GV_GLSL_MAX) {
            t->bad = true;
            return;
        }
        if (t->n + (size_t)n < t->room) {
            t->n += (size_t)n;
            return;
        }
        const size_t room = 2 * (t->room + (size_t)n) + 4096;
        char *p = realloc(t->p, room);
        if (!p) {
            t->bad = true;
            return;
        }
        t->p = p;
        t->room = room;
    }
}

static char *finish(text *t)
{
    if (t->bad) {
        free(t->p);
        return NULL;
    }
    return t->p;
}

/* ---- the program ----------------------------------------------------------------------------------- */

typedef struct code {
    text                  *t;
    const uam_gfx_program *p;
    const gv_variant      *v;
    uam_gfx_code           c;
    uam_gfx_ins           *ins;
    uint16_t              *to;      /* IF: its ELSE or ENDIF; ELSE: its ENDIF; LOOP and ENDLOOP: each
                                     * other; BRK: the ENDLOOP of its loop; BRA, CALL: the target */
    uint32_t              *size;    /* structured: the instructions of the call to i, its own calls
                                     * put in their place; 0: not known, ~0: being looked at */
    uint8_t               *chain;   /* and how many calls are inside each other there */
    uint32_t              *most;    /* and the most instructions a run of it executes, up to 2^20 */
    uint8_t               *made;    /* the function is written */
    gv_uses                uses;
    uint32_t               temps[2];
    unsigned               nloops;  /* loops inside each other */
    bool                   flat, budget, fragment, calls;
} code;

#define BIG 20000u              /* instructions, calls put in their place, of a structured program */

gv_uses gv_program_uses(const uam_gfx_program *p)
{
    gv_uses u = { 0 };
    const uam_gfx_code c = uam_gfx_program_code(p);
    for (uint32_t i = 0; i < c.nins; i++) {
        const uam_gfx_ins in = uam_gfx_program_ins(p, i);
        if (in.file == UAM_GFX_FILE_OUTPUT)
            u.outputs |= UINT32_C(1) << in.dst;
        if (in.op >= UAM_GFX_OP_TEX && in.op <= UAM_GFX_OP_TXD)
            u.units |= UINT32_C(1) << in.unit;
        for (unsigned k = 0; k < 3; k++)
            if (in.src[k].file == UAM_GFX_FILE_INPUT)
                u.inputs |= in.src[k].rel ? c.stage == UAM_GFX_STAGE_VERTEX ? 0xFFFFu : 0x3FFFFu
                                          : UINT32_C(1) << in.src[k].index;
    }
    return u;
}

/* Where blocks end, and what is used. */
static void survey(code *k)
{
    uint32_t open[UAM_GFX_MAX_NEST + 1];
    unsigned depth = 0, loops = 0;
    for (uint32_t i = 0; i < k->c.nins; i++) {
        const uam_gfx_ins *in = &k->ins[i];
        if (in->op == UAM_GFX_OP_ELSE || in->op == UAM_GFX_OP_ENDIF || in->op == UAM_GFX_OP_ENDLOOP) {
            const uint32_t top = open[--depth];
            k->to[top] = (uint16_t)i;
            k->to[i] = (uint16_t)top;
            loops -= in->op == UAM_GFX_OP_ENDLOOP;
        }
        if (in->op == UAM_GFX_OP_IF || in->op == UAM_GFX_OP_ELSE || in->op == UAM_GFX_OP_LOOP) {
            open[depth++] = i;
            loops += in->op == UAM_GFX_OP_LOOP;
            k->nloops = loops > k->nloops ? loops : k->nloops;
        }
        if (in->op == UAM_GFX_OP_BRK) {     /* the loop, for now */
            unsigned d = depth;
            while (k->ins[open[d - 1]].op != UAM_GFX_OP_LOOP)
                d--;
            k->to[i] = (uint16_t)open[d - 1];
        }
        if (in->op == UAM_GFX_OP_BRA || in->op == UAM_GFX_OP_CALL)
            k->to[i] = in->jump;
        k->flat |= in->op == UAM_GFX_OP_BRA;
        k->calls |= in->op == UAM_GFX_OP_CALL;
        if (in->file == UAM_GFX_FILE_TEMP)
            k->temps[in->dst / 32] |= UINT32_C(1) << in->dst % 32;
        for (unsigned s = 0; s < 3; s++)
            if (in->src[s].file == UAM_GFX_FILE_TEMP)
                k->temps[in->src[s].index / 32] |= UINT32_C(1) << in->src[s].index % 32;
    }
    for (uint32_t i = 0; i < k->c.nins; i++)
        if (k->ins[i].op == UAM_GFX_OP_BRK)
            k->to[i] = k->to[k->to[i]];
}

/* Whether instruction i, outside every block, ends the stretch that runs into it. */
static bool ends(const code *k, uint32_t i)
{
    const uam_gfx_ins *in = &k->ins[i];
    return in->op == UAM_GFX_OP_END || (in->op == UAM_GFX_OP_RET && in->cc_test == UAM_GFX_CC_TRUE);
}

/* Fill size, chain and most of the code from `from` to its end: false if it calls itself, or is no
 * case for the structured form. */
static bool measure(code *k, uint32_t from, unsigned depth)
{
    if (k->size[from] == UINT32_MAX || depth > UAM_GFX_MAX_CALLS)
        return false;
    k->size[from] = UINT32_MAX;
    uint64_t size = 0, times = 1, all = 0, outer[UAM_GFX_MAX_NEST];
    unsigned chain = 0, block = 0, loops = 0;
    for (uint32_t i = from; i < k->c.nins; i++) {
        const uam_gfx_ins *in = &k->ins[i];
        size++;
        all += times;
        if (in->op == UAM_GFX_OP_CALL) {
            const uint32_t at = k->to[i];
            if ((!k->size[at] || k->size[at] == UINT32_MAX) && !measure(k, at, depth + 1))
                return false;
            if (depth + 1 + k->chain[at] > UAM_GFX_MAX_CALLS)
                return false;
            size += k->size[at];
            all += times * k->most[at];
            chain = chain > k->chain[at] + 1u ? chain : k->chain[at] + 1u;
        }
        if (in->op == UAM_GFX_OP_LOOP) {
            outer[loops++] = times;
            times *= 255;
        }
        if (in->op == UAM_GFX_OP_ENDLOOP)
            times = outer[--loops];
        block += in->op == UAM_GFX_OP_IF || in->op == UAM_GFX_OP_LOOP;
        block -= in->op == UAM_GFX_OP_ENDIF || in->op == UAM_GFX_OP_ENDLOOP;
        times = times < 1u << 20 ? times : 1u << 20;    /* enough to be too many */
        all = all < 1u << 20 ? all : 1u << 20;
        if (size > BIG)
            return false;
        if (!block && ends(k, i))
            break;
    }
    k->size[from] = (uint32_t)size;
    k->chain[from] = (uint8_t)chain;
    k->most[from] = (uint32_t)all;
    return true;
}

/* ---- one instruction ---------------------------------------------------------------------------------- */

static const char comp[] = "xyzw";

static void put_swizzle(text *t, unsigned swz)
{
    if (swz != UAM_GFX_XYZW)
        put(t, ".%c%c%c%c", comp[swz & 3], comp[swz >> 2 & 3], comp[swz >> 4 & 3], comp[swz >> 6 & 3]);
}

/* A source, as an expression of four components. */
static void put_source(code *k, const uam_gfx_src *s)
{
    text *t = k->t;
    if (s->neg)
        put(t, "-");
    if (s->abs)
        put(t, "abs");
    put(t, "(");
    if (s->rel) {
        put(t, "%s(%u + a%u.%c)", s->file == UAM_GFX_FILE_INPUT ? "input_at" : "const_at", s->index,
            (s->rel - 1u) / 4, comp[(s->rel - 1u) % 4]);
    } else {
        switch (s->file) {
        case UAM_GFX_FILE_TEMP:  put(t, "t%u", s->index); break;
        case UAM_GFX_FILE_CONST: put(t, "k_%s[%u]", k->fragment ? "fs" : "vs", s->index); break;
        case UAM_GFX_FILE_ADDR:  put(t, "vec4(a%u)", s->index); break;
        case UAM_GFX_FILE_INPUT:
            if (k->fragment && s->index == UAM_GFX_IN_WINDOW)
                put(t, "gl_FragCoord");
            else if (k->fragment && s->index == UAM_GFX_IN_FACE)
                put(t, "vec4(gl_FrontFacing ? 1.0 : -1.0)");
            else
                put(t, "i%u", s->index);
            break;
        default: {
            uint32_t b[4];
            memcpy(b, k->c.lits + s->index * 4u, sizeof b);
            put(t, "uintBitsToFloat(uvec4(0x%Xu, 0x%Xu, 0x%Xu, 0x%Xu))", b[0], b[1], b[2], b[3]);
            break;
        }
        }
    }
    put_swizzle(t, s->swz);
    put(t, ")");
}

static const uint8_t cc_passes[UAM_GFX_CC_FALSE + 1] = {    /* class4's bits */
    [UAM_GFX_CC_TRUE] = 15, [UAM_GFX_CC_LT] = 1, [UAM_GFX_CC_EQ] = 2, [UAM_GFX_CC_LE] = 3,
    [UAM_GFX_CC_GT] = 4, [UAM_GFX_CC_NE] = 13, [UAM_GFX_CC_GE] = 6, [UAM_GFX_CC_FALSE] = 0,
};

/* The instruction's condition, component by component. */
static void put_holds(text *t, const uam_gfx_ins *in)
{
    put(t, "holds(c%u", in->cc_reg);
    put_swizzle(t, in->cc_swz);
    put(t, ", %uu)", cc_passes[in->cc_test]);
}

/* if (the condition holds for any component): nothing where it always does. */
static void put_if(text *t, const uam_gfx_ins *in)
{
    if (in->cc_test == UAM_GFX_CC_TRUE)
        return;
    put(t, "if (any(");
    put_holds(t, in);
    put(t, ")) ");
}

static const char *const simple[UAM_GFX_OP_COUNT] = {
    [UAM_GFX_OP_MOV] = "a", [UAM_GFX_OP_ADD] = "a + b", [UAM_GFX_OP_MUL] = "a * b",
    [UAM_GFX_OP_MAD] = "a * b + c", [UAM_GFX_OP_MIN] = "op_min(a, b)",
    [UAM_GFX_OP_MAX] = "op_max(a, b)", [UAM_GFX_OP_FRC] = "op_frc(a)", [UAM_GFX_OP_FLR] = "floor(a)",
    [UAM_GFX_OP_DIV] = "a / b", [UAM_GFX_OP_LRP] = "op_lrp(a, b, c)",
    [UAM_GFX_OP_DP2] = "vec4(dp2(a, b))", [UAM_GFX_OP_DP3] = "vec4(dp3(a, b))",
    [UAM_GFX_OP_DP4] = "vec4(dp4(a, b))", [UAM_GFX_OP_DPH] = "vec4(dph(a, b))",
    [UAM_GFX_OP_NRM] = "op_nrm(a)", [UAM_GFX_OP_LIT] = "op_lit(a)",
    [UAM_GFX_OP_RCP] = "vec4(1.0 / a.x)", [UAM_GFX_OP_RSQ] = "vec4(rsq(a.x))",
    [UAM_GFX_OP_EX2] = "vec4(ex2(a.x))", [UAM_GFX_OP_LG2] = "vec4(lg2(a.x))",
    [UAM_GFX_OP_POW] = "vec4(power(a.x, b.x))", [UAM_GFX_OP_SIN] = "vec4(sine(a.x))",
    [UAM_GFX_OP_COS] = "vec4(cosine(a.x))",
    [UAM_GFX_OP_SLT] = "vec4(lessThan(a, b))", [UAM_GFX_OP_SGE] = "vec4(greaterThanEqual(a, b))",
    [UAM_GFX_OP_SEQ] = "vec4(equal(a, b))", [UAM_GFX_OP_SNE] = "vec4(notEqual(a, b))",
    [UAM_GFX_OP_SGT] = "vec4(greaterThan(a, b))", [UAM_GFX_OP_SLE] = "vec4(lessThanEqual(a, b))",
    [UAM_GFX_OP_SEL] = "pick(notEqual(a, vec4(0.0)), b, c)",
    [UAM_GFX_OP_DDX] = "dFdxFine(a)", [UAM_GFX_OP_DDY] = "dFdyFine(a)",
    [UAM_GFX_OP_PK2H] = "vec4(op_pk2h(a))", [UAM_GFX_OP_UP2H] = "op_up2h(a.x)",
    [UAM_GFX_OP_PK2US] = "vec4(op_pk2us(a))", [UAM_GFX_OP_UP2US] = "op_up2us(a.x)",
    [UAM_GFX_OP_PK4B] = "vec4(op_pk4b(a))", [UAM_GFX_OP_UP4B] = "op_up4b(a.x)",
    [UAM_GFX_OP_PK4UB] = "vec4(op_pk4ub(a))", [UAM_GFX_OP_UP4UB] = "op_up4ub(a.x)",
};

/* A sample: the function of the unit (put_units), or the value of one without a texture. */
static void put_texture(code *k, const uam_gfx_ins *in)
{
    text *t = k->t;
    if (!k->fragment || k->v->shape[in->unit] != 1 + in->target) {
        put(t, "vec4(0.0, 0.0, 0.0, 1.0)");
        return;
    }
    switch (in->op) {
    case UAM_GFX_OP_TXL: put(t, "tex%u(a.xyz, vec3(0.0), vec3(0.0), a.w, 2)", in->unit); break;
    case UAM_GFX_OP_TXD: put(t, "tex%u(a.xyz, b.xyz, c.xyz, 0.0, 0)", in->unit); break;
    default:
        put(t, "tex%u(a.xyz, dFdxFine(a.xyz), dFdyFine(a.xyz), a.w, %d)", in->unit,
            in->op == UAM_GFX_OP_TXB);
        break;
    }
}

/* Write component by component: d.x = h.x ? r.x : d.x, or all at once where nothing is tested. */
static void put_store(text *t, const char *name, unsigned n, const char *from, unsigned mask, bool test)
{
    if (!test) {
        char m[5];
        unsigned at = 0;
        for (unsigned c = 0; c < 4; c++)
            if (mask >> c & 1)
                m[at++] = comp[c];
        m[at] = 0;
        put(t, " %s%u.%s = %s.%s;", name, n, m, from, m);
        return;
    }
    for (unsigned c = 0; c < 4; c++)
        if (mask >> c & 1)
            put(t, " if (h.%c) %s%u.%c = %s.%c;", comp[c], name, n, comp[c], from, comp[c]);
}

static void put_compute(code *k, const uam_gfx_ins *in)
{
    text *t = k->t;
    const bool test = in->cc_test != UAM_GFX_CC_TRUE;
    if (!in->mask)
        return;
    put(t, "{ precise vec4 a = ");
    put_source(k, &in->src[0]);
    for (unsigned s = 1; s < 3; s++)
        if (in->src[s].file) {
            put(t, ", %c = ", "abc"[s]);
            put_source(k, &in->src[s]);
        }
    if (in->op == UAM_GFX_OP_TXP)
        put(t, "; a.xyz = a.xyz / a.w");
    put(t, "; precise vec4 r = ");
    if (simple[in->op])
        put(t, "%s", simple[in->op]);
    else
        put_texture(k, in);
    put(t, ";");
    if (in->scale)
        put(t, " r = r * %s;", in->scale == -3 ? "0.125" : in->scale == -2 ? "0.25" : in->scale == -1
            ? "0.5" : in->scale == 1 ? "2.0" : in->scale == 2 ? "4.0" : "8.0");
    if (in->sat)
        put(t, " r = sat(r);");
    if (in->prec)
        put(t, " r = %s(r);", in->prec == UAM_GFX_PREC_F16 ? "to_f16" : "to_fx12");
    /* the condition as it is before this instruction writes one */
    if (test) {
        put(t, " bvec4 h = ");
        put_holds(t, in);
        put(t, ";");
    }
    if (in->cc_write) {
        put(t, " uvec4 n = class4(r);");
        put_store(t, "c", in->cc_write - 1u, "n", in->mask, test);
    }
    switch (in->file) {
    case UAM_GFX_FILE_TEMP:   put_store(t, "t", in->dst, "r", in->mask, test); break;
    case UAM_GFX_FILE_OUTPUT: put_store(t, "o", in->dst, "r", in->mask, test); break;
    case UAM_GFX_FILE_ADDR:
        put(t, " ivec4 m = to_addr(r);");
        put_store(t, "a", in->dst, "m", in->mask, test);
        break;
    default: break;
    }
    put(t, " }\n");
}

/* The counter of a loop into its address register. */
static void put_counter(text *t, const uam_gfx_ins *in, const char *value)
{
    if (!in->file || !in->mask)
        return;
    put(t, " { ivec4 m = counter(%s);", value);
    put_store(t, "a", in->dst, "m", in->mask, false);
    put(t, " }");
}

/* ---- structured --------------------------------------------------------------------------------------------- */

/* The code from `from` to where it ends for good. sub: inside a function that CALL names. */
static void put_stretch(code *k, uint32_t from, bool sub)
{
    text *t = k->t;
    const char *over = sub ? "{ over = true; return; }" : "return;";
    unsigned block = 0;
    for (uint32_t i = from; i < k->c.nins && !t->bad; i++) {
        const uam_gfx_ins *in = &k->ins[i];
        switch (in->op) {
        case UAM_GFX_OP_IF:
            if (in->cc_test == UAM_GFX_CC_TRUE)
                put(t, "if (true) ");
            put_if(t, in);
            put(t, "{\n");
            block++;
            break;
        case UAM_GFX_OP_ELSE:  put(t, "} else {\n"); break;
        case UAM_GFX_OP_ENDIF: put(t, "}\n"); block--; break;
        case UAM_GFX_OP_LOOP: {
            char name[24];
            snprintf(name, sizeof name, "q%u", i);
            put(t, "{ vec4 a = ");
            put_source(k, &in->src[0]);
            put(t, "; int n%u = min(loop_part(a.x), 255), %s = loop_part(a.y), s%u = loop_part(a.z);\n",
                i, name, i);
            put(t, "for (int j%u = 0; j%u < n%u; j%u++, %s += s%u) {", i, i, i, i, name, i);
            if (k->budget)
                put(t, " steps += %u; if (steps > %u) %s", k->to[i] - i, UAM_GFX_MAX_STEPS, over);
            put_counter(t, in, name);
            put(t, "\n");
            block++;
            break;
        }
        case UAM_GFX_OP_ENDLOOP: put(t, "} }\n"); block--; break;
        case UAM_GFX_OP_BRK: put_if(t, in); put(t, "break;\n"); break;
        case UAM_GFX_OP_KIL: put_if(t, in); put(t, "killed = true;\n"); break;
        case UAM_GFX_OP_RET: put_if(t, in); put(t, "return;\n"); break;
        case UAM_GFX_OP_END: put(t, "%s\n", over); break;
        case UAM_GFX_OP_CALL:
            put_if(t, in);
            put(t, "{ sub%u(); if (over) return; }\n", k->to[i]);
            break;
        default: put_compute(k, in); break;
        }
        if (!block && ends(k, i))
            return;
    }
    if (sub)
        put(t, "over = true;\n");       /* past the last instruction */
}

/* The functions called from `from` on, the innermost first. */
static void put_functions(code *k, uint32_t from)
{
    unsigned block = 0;
    for (uint32_t i = from; i < k->c.nins && !k->t->bad; i++) {
        const uam_gfx_ins *in = &k->ins[i];
        block += in->op == UAM_GFX_OP_IF || in->op == UAM_GFX_OP_LOOP;
        block -= in->op == UAM_GFX_OP_ENDIF || in->op == UAM_GFX_OP_ENDLOOP;
        if (in->op == UAM_GFX_OP_CALL && !k->made[k->to[i]]) {
            const uint32_t at = k->to[i];
            k->made[at] = 1;
            put_functions(k, at);
            put(k->t, "void sub%u() {\n", at);
            put_stretch(k, at, true);
            put(k->t, "}\n");
        }
        if (!block && ends(k, i))
            return;
    }
}

/* ---- flat ------------------------------------------------------------------------------------------------------ */

/* Go to instruction `at` if the condition holds. The end of the code is no case: the walk ends. */
static void put_go(text *t, const uam_gfx_ins *in, uint32_t at)
{
    put_if(t, in);
    put(t, "{ pc = %u; break; }\n", at);
}

static void put_flat(code *k)
{
    text *t = k->t;
    const uint32_t n = k->c.nins;
    uint8_t *lead = calloc(n + 1u, 1);
    if (!lead) {
        t->bad = true;
        return;
    }
    lead[0] = 1;
    for (uint32_t i = 0; i < n; i++)
        switch (k->ins[i].op) {
        case UAM_GFX_OP_BRA: case UAM_GFX_OP_CALL: lead[k->to[i]] = lead[i + 1] = 1; break;
        case UAM_GFX_OP_IF: case UAM_GFX_OP_ELSE: case UAM_GFX_OP_LOOP: case UAM_GFX_OP_ENDLOOP:
        case UAM_GFX_OP_BRK: case UAM_GFX_OP_RET: case UAM_GFX_OP_END:
            lead[i + 1] = 1;
            break;
        case UAM_GFX_OP_ENDIF: lead[i] = lead[i + 1] = 1; break;
        default: break;
        }
    const unsigned loops = k->nloops * (k->calls ? UAM_GFX_MAX_CALLS + 1 : 1);
    put(t, "void run() {\nint pc = 0;\n");
    if (loops)
        put(t, "ivec3 loop[%u]; int nl = 0;\n", loops);
    put(t, "ivec2 back[%u]; int nb = 0;\n", UAM_GFX_MAX_CALLS);
    put(t, "for (;;) {\nif (steps > %u) return;\nswitch (pc) {\n", UAM_GFX_MAX_STEPS);
    for (uint32_t i = 0; i < n && !t->bad; ) {
        uint32_t e = i + 1;
        while (!lead[e] && e < n)
            e++;
        put(t, "case %u: steps += %u;\n", i, e - i);
        for (; i < e; i++) {
            const uam_gfx_ins *in = &k->ins[i];
            const uint32_t to = k->to[i];
            switch (in->op) {
            case UAM_GFX_OP_IF:
                put_if(t, in);
                put(t, "{ pc = %u; break; }\n", i + 1);
                put(t, "pc = %u; break;\n", k->ins[to].op == UAM_GFX_OP_ELSE ? to + 1 : to);
                break;
            case UAM_GFX_OP_ELSE: put(t, "pc = %u; break;\n", to); break;
            case UAM_GFX_OP_ENDIF: break;
            case UAM_GFX_OP_LOOP:
                put(t, "{ vec4 a = ");
                put_source(k, &in->src[0]);
                put(t, "; ivec3 l = ivec3(min(loop_part(a.x), 255), loop_part(a.y), loop_part(a.z));\n"
                       "if (l.x <= 0) { pc = %u; break; }\nloop[nl++] = l;", to + 1);
                put_counter(t, in, "l.y");
                put(t, " }\n");
                break;
            case UAM_GFX_OP_ENDLOOP:
                put(t, "loop[nl - 1].x--;\nif (loop[nl - 1].x > 0) { loop[nl - 1].y += loop[nl - 1].z;");
                put_counter(t, &k->ins[to], "loop[nl - 1].y");
                put(t, " pc = %u; break; }\nnl--;\n", to + 1);
                break;
            case UAM_GFX_OP_BRK:
                put_if(t, in);
                put(t, "{ nl--; pc = %u; break; }\n", to + 1);
                break;
            case UAM_GFX_OP_BRA: put_go(t, in, to); break;
            case UAM_GFX_OP_CALL:
                put_if(t, in);
                put(t, "{ if (nb == %u) return; back[nb++] = ivec2(%u, %s); pc = %u; break; }\n",
                    UAM_GFX_MAX_CALLS, i + 1, loops ? "nl" : "0", to);
                break;
            case UAM_GFX_OP_RET:
                put_if(t, in);
                put(t, "{ if (nb == 0) return; nb--; pc = back[nb].x;%s break; }\n",
                    loops ? " nl = back[nb].y;" : "");
                break;
            case UAM_GFX_OP_KIL: put_if(t, in); put(t, "killed = true;\n"); break;
            case UAM_GFX_OP_END: put(t, "return;\n"); break;
            default: put_compute(k, in); break;
            }
        }
        put(t, "pc = %u; break;\n", e);
    }
    put(t, "default: return;\n}\n}\n}\n");      /* past the last instruction */
    free(lead);
}

/* ---- a shader --------------------------------------------------------------------------------------------------- */

static void put_head(text *t, bool fragment)
{
    const char *stage = fragment ? "fs" : "vs";     /* the names of one stage are not the other's */
    put(t, "#version 450 core\n");
    for (const char *p = gv_glsl_library; *p; ) {       /* a line at a time: put measures it */
        const char *e = strchr(p, '\n');
        const int n = e ? (int)(e - p) + 1 : (int)strlen(p);
        put(t, "%.*s", n, p);
        p += n;
    }
    put(t, "layout(std140, binding = %u) uniform draw_block {\n"
           "vec4 place; vec4 alpha_ref; ivec4 nconsts; ivec4 tex_lod[%u]; vec4 tex_size[%u]; vec4 top[%u];\n};\n"
           "layout(std140, binding = %u) uniform const_%s { vec4 k_%s[%u]; };\n"
           "vec4 const_at(int i) { return i < 0 || i >= nconsts.%c ? vec4(0.0) : k_%s[i]; }\n",
        GV_BIND_DRAW, UAM_GFX_MAX_UNITS, UAM_GFX_MAX_UNITS, UAM_GFX_MAX_COLOR, GV_BIND_CONSTS + fragment, stage, stage,
        UAM_GFX_MAX_CONSTS, fragment ? 'y' : 'x', stage);
}

/* The units' samplers, and a function that gives a sample of each. */
static void put_units(code *k)
{
    text *t = k->t;
    for (unsigned u = 0; u < UAM_GFX_MAX_UNITS; u++) {
        const unsigned shape = k->v->shape[u];
        if (!shape || !(k->uses.units >> u & 1))
            continue;
        const bool cube = shape == 1 + UAM_GFX_TEX_CUBE;
        put(t, "layout(binding = %u) uniform %s unit%u;\n", u, cube ? "samplerCube" : "sampler2D", u);
        put(t, "vec4 tex%u(vec3 at, vec3 dx, vec3 dy, float w, int how) {\n"
               "at = number(vec4(at, 0.0)).xyz;\n", u);
        if (cube)
            put(t, "vec2 sx, sy; on_face(at, dx, dy, sx, sy);\n");
        else if (shape == 1 + UAM_GFX_TEX_1D)
            put(t, "at.y = 0.5; vec2 sx = vec2(dx.x, 0.0), sy = vec2(dy.x, 0.0);\n");
        else
            put(t, "vec2 sx = dx.xy, sy = dy.xy;\n");
        put(t, "int lod = lod_of(how == 2 ? w : footprint(sx, sy, tex_size[%u].xy));\n"
               "if (how == 1) lod += lod_of(w);\n"
               "vec4 v = textureLod(unit%u, at%s, float(limited(lod, tex_lod[%u])) / 256.0);\n"
               "return vec4(", u, u, cube ? "" : ".xy", u);
        for (unsigned c = 0; c < 4; c++) {
            const unsigned m = k->v->remap[u][c];
            if (m >= UAM_GFX_REMAP_ZERO)
                put(t, "%s", m == UAM_GFX_REMAP_ONE ? "1.0" : "0.0");
            else
                put(t, "v.%c", comp[m == UAM_GFX_REMAP_SAME ? c : m - 1]);
            put(t, "%s", c < 3 ? ", " : ");\n}\n");
        }
    }
}

/* The registers, and the program as run(). */
static void put_program(code *k)
{
    text *t = k->t;
    const unsigned stage = k->c.stage;
    for (unsigned i = 0; i < UAM_GFX_MAX_TEMPS; i++)
        if (k->temps[i / 32] >> i % 32 & 1)
            put(t, "vec4 t%u = vec4(0.0);\n", i);
    put(t, "ivec4 a0 = ivec4(0), a1 = ivec4(0);\nuvec4 c0 = uvec4(2u), c1 = uvec4(2u);\n"
           "bool killed = false, over = false;\nint steps = 0;\n");
    bool rel = false;
    for (uint32_t i = 0; i < k->c.nins; i++)
        for (unsigned s = 0; s < 3; s++)
            rel |= k->ins[i].src[s].file == UAM_GFX_FILE_INPUT && k->ins[i].src[s].rel;
    if (rel) {
        const unsigned n = stage == UAM_GFX_STAGE_VERTEX ? UAM_GFX_MAX_INPUTS : UAM_GFX_IN_FACE + 1;
        put(t, "vec4 input_at(int i) {\nswitch (i) {\n");
        for (unsigned i = 0; i < n; i++)
            if (k->fragment && i >= UAM_GFX_IN_WINDOW)
                put(t, "case %u: return %s;\n", i, i == UAM_GFX_IN_WINDOW ? "gl_FragCoord"
                    : "vec4(gl_FrontFacing ? 1.0 : -1.0)");
            else
                put(t, "case %u: return i%u;\n", i, i);
        put(t, "}\nreturn vec4(0.0);\n}\n");
    }
    if (k->fragment)
        put_units(k);
    k->flat = k->flat || !measure(k, 0, 0);
    k->budget = k->most[0] > UAM_GFX_MAX_STEPS;
    if (k->flat) {
        put_flat(k);
        return;
    }
    put_functions(k, 0);
    put(t, "void run() {\n");
    put_stretch(k, 0, false);
    put(t, "}\n");
}

static bool open_code(code *k, text *t, const uam_gfx_program *p, const gv_variant *v)
{
    memset(k, 0, sizeof *k);
    k->t = t;
    k->p = p;
    k->v = v;
    if (!p)
        return true;
    k->c = uam_gfx_program_code(p);
    k->fragment = k->c.stage == UAM_GFX_STAGE_FRAGMENT;
    k->uses = gv_program_uses(p);
    k->ins = calloc(k->c.nins, sizeof *k->ins);
    k->to = calloc(k->c.nins, sizeof *k->to);
    k->size = calloc(k->c.nins, sizeof *k->size);
    k->chain = calloc(k->c.nins, 1);
    k->most = calloc(k->c.nins, sizeof *k->most);
    k->made = calloc(k->c.nins, 1);
    if (!k->ins || !k->to || !k->size || !k->chain || !k->most || !k->made)
        return false;
    for (uint32_t i = 0; i < k->c.nins; i++)
        k->ins[i] = uam_gfx_program_ins(p, i);
    survey(k);
    return true;
}

static void close_code(code *k)
{
    free(k->ins);
    free(k->to);
    free(k->size);
    free(k->chain);
    free(k->most);
    free(k->made);
}

/* The attributes between the stages; `dir` is "out" or "in". */
static void put_attributes(text *t, const gv_variant *v, const char *dir, const char *name)
{
    for (unsigned i = 0; i < UAM_GFX_MAX_ATTRS; i++)
        if (v->attrs >> i & 1)
            put(t, "layout(location = %u) %s%s vec4 %s%u;\n", i, v->flat >> i & 1 ? "flat " : "", dir,
                name, i);
}

char *gv_glsl_vertex(const uam_gfx_program *p, const gv_variant *v)
{
    text t = { 0 };
    code k;
    const uint32_t inputs = p ? gv_program_uses(p).inputs : 1 | v->attrs << 1;
    put_head(&t, false);
    if (!open_code(&k, &t, p, v))
        t.bad = true;
    for (unsigned i = 0; i < UAM_GFX_MAX_INPUTS; i++)
        if (inputs >> i & 1)
            put(&t, "layout(location = %u) in vec4 i%u;\n", i, i);
    put_attributes(&t, v, "out", "attr");
    if (v->edges)
        put(&t, "out float gl_ClipDistance[4];\n");
    for (unsigned i = 0; i <= UAM_GFX_MAX_ATTRS; i++)
        if (i == 0 || (k.uses.outputs >> i & 1) || v->attrs >> (i - 1) & 1)
            put(&t, "vec4 o%u = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
    if (p && !t.bad)
        put_program(&k);
    put(&t, "void main() {\n");
    if (p) {
        put(&t, "run();\n");
    } else {
        put(&t, "o0 = i0;\n");
        for (unsigned i = 0; i + 1 < UAM_GFX_MAX_INPUTS; i++)
            if (v->attrs >> i & 1)
                put(&t, "o%u = i%u;\n", i + 1, i + 1);
    }
    for (unsigned i = 0; i < UAM_GFX_MAX_ATTRS; i++)
        if (v->attrs >> i & 1)
            put(&t, "attr%u = o%u;\n", i, i + 1);
    if (v->edges)
        put(&t, "gl_ClipDistance[0] = o0.w + o0.x; gl_ClipDistance[1] = o0.w - o0.x;\n"
                "gl_ClipDistance[2] = o0.w + o0.y; gl_ClipDistance[3] = o0.w - o0.y;\n");
    put(&t, "precise vec2 at = o0.xy * place.xy;\n");
    if (v->edges)
        put(&t, "at = at + o0.w * place.zw;\n");
    put(&t, "gl_Position = vec4(at, o0.zw);\n}\n");
    close_code(&k);
    return finish(&t);
}

char *gv_glsl_fragment(const uam_gfx_program *p, const gv_variant *v)
{
    static const char *const fails[8] = { "true", "!(o0.w < r)", "!(o0.w == r)", "!(o0.w <= r)",
                                          "!(o0.w > r)", "o0.w == r", "!(o0.w >= r)", "false" };
    text t = { 0 };
    code k;
    put_head(&t, true);
    if (!open_code(&k, &t, p, v))
        t.bad = true;
    put_attributes(&t, v, "in", "i");
    for (unsigned i = 0; i < v->ncolor; i++)
        put(&t, "layout(location = %u) out vec4 color%u;\n", i, i);
    for (unsigned i = 0; i <= UAM_GFX_OUT_DEPTH; i++)
        put(&t, "vec4 o%u = vec4(0.0, 0.0, 0.0, 1.0);\n", i);
    if (p && !t.bad)
        put_program(&k);
    const bool depth = k.uses.outputs >> UAM_GFX_OUT_DEPTH & 1;
    put(&t, "void main() {\n");
    if (depth)
        put(&t, "o%u.x = gl_FragCoord.z;\n", UAM_GFX_OUT_DEPTH);
    if (p)
        put(&t, "run();\nif (killed) discard;\n");
    else
        put(&t, "o0 = %s;\n", v->white ? "vec4(1.0)" : "i0");
    if (v->alpha)
        put(&t, "{ float r = alpha_ref.x; if (%s) discard; }\n", fails[v->alpha - 1]);
    for (unsigned i = 0; i < v->ncolor; i++)
        if (v->floats >> i & 1)
            put(&t, "color%u = canon(o%u);\n", i, i);
        else if (v->blended >> i & 1)       /* the blend equation sees it as it is */
            put(&t, "color%u = sat(o%u);\n", i, i);
        else        /* rounded here: some drivers take a way through 8 bits */
            put(&t, "color%u = to_steps(o%u, top[%u]);\n", i, i, i);
    if (depth)
        put(&t, "gl_FragDepth = sat(o%u).x;\n", UAM_GFX_OUT_DEPTH);
    put(&t, "}\n");
    close_code(&k);
    return finish(&t);
}
