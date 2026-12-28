/*
 * test_glsl.c - uam-gfx-view's translation of shader programs (tools/gfx-view/glsl.c) against the
 * reference rasteriser, over the same constants, into binary32 targets.
 *
 * Every operation in each stage that has it, on 4 x 256 operands: ordinary numbers of many sizes, small
 * integers and halves, and zeros, infinities and NaNs. The results are held against the reference's in
 * units of the last place, each operation with its own limit (docs/gfx-view.md, "What is exact"); a
 * NaN is any NaN, and a result below 2^-126 any other. Then what surrounds an operation: result modifiers,
 * swizzles, signs, both condition registers under every test, indexed constants; and flow: IF and ELSE,
 * loops with their counter, BRK, CALL and recursion, BRA, KIL, the step budget.
 *
 *   test_glsl [-v]           -v: what was measured, an operation a line
 * Exit: 0, 1 failed, 77 this machine gives no OpenGL 4.5.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/gfx_ir.h"

#include "gl.h"
#include "render.h"

static int n_checks, n_failed;

/* ---- two machines -------------------------------------------------------------------------------- */

#define SIDE 16u                /* a target's pixels a side: one a sample */
#define N    (SIDE * SIDE)
#define SIZE 0x10000u
typedef struct { uint8_t ram[SIZE]; } mem;
static mem ref_mem, gpu_mem;

static bool mem_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    if (addr >= SIZE || n > SIZE - addr)
        return false;
    memcpy(buf, ((mem *)ctx)->ram + addr, n);
    return true;
}
static bool mem_write(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    if (addr >= SIZE || n > SIZE - addr)
        return false;
    memcpy(((mem *)ctx)->ram + addr, buf, n);
    return true;
}
static uam_gfx   *ref;
static gv_render *gpu;
static void say(const char *line) { printf("viewer: %s\n", line); }

/* ---- programs ---------------------------------------------------------------------------------------- */

/* A source: a file, an index, a swizzle, and what else it has. */
#define SRCS(f, i, s, ...) (uam_gfx_src){ .file = UAM_GFX_FILE_##f, .index = (uint16_t)(i), .swz = (s), \
                                          __VA_ARGS__ }
#define SRC(f, i) SRCS(f, i, UAM_GFX_XYZW)
#define X4 UAM_GFX_SWZ(0, 0, 0, 0)
#define TO(f, i) .file = UAM_GFX_FILE_##f, .dst = (uint16_t)(i), .mask = 15
#define VERTEX   UAM_GFX_STAGE_VERTEX
#define FRAGMENT UAM_GFX_STAGE_FRAGMENT

typedef struct { uam_gfx_ins ins[256]; unsigned n; unsigned stage; } code;
static void put(code *c, uam_gfx_ins i) { c->ins[c->n++] = i; }

/* The number of the sample, times 3, in x of address register 0; OUT: what the target takes. */
static code begin(unsigned stage)
{
    static code c;
    c.n = 0;
    c.stage = stage;
    if (stage == FRAGMENT) {
        /* literal 0: -1/2 - 16/2, 16, 3; the pixel's centre is x + 1/2, y + 1/2 */
        put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MAD, TO(TEMP, 63), .src = { SRCS(INPUT, UAM_GFX_IN_WINDOW,
            UAM_GFX_SWZ(1, 1, 1, 1)), SRCS(LITERAL, 0, UAM_GFX_SWZ(1, 1, 1, 1)),
            SRCS(LITERAL, 0, X4) } });
        put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_ADD, TO(TEMP, 63), .src = { SRC(TEMP, 63),
            SRCS(INPUT, UAM_GFX_IN_WINDOW, X4) } });
    } else {
        put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, TO(OUTPUT, UAM_GFX_OUT_POSITION),
                               .src = { SRC(INPUT, 0) } });
        put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, TO(TEMP, 63), .src = { SRC(INPUT, 1) } });
    }
    put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MAD, TO(ADDR, 0), .src = { SRC(TEMP, 63),
        SRCS(LITERAL, 0, UAM_GFX_SWZ(2, 2, 2, 2)), SRCS(LITERAL, 0, UAM_GFX_SWZ(3, 3, 3, 3)) } });
    return c;
}
#define OUT(c) ((c)->stage == FRAGMENT ? UAM_GFX_OUT_COLOR(0) : UAM_GFX_OUT_ATTR(0))
#define KS(i, s, ...) SRCS(CONST, i, s, .rel = UAM_GFX_REL(0, 0), __VA_ARGS__)
#define K(i) KS(i, UAM_GFX_XYZW)            /* operand i of the sample */

static const float lits[] = { -8.5f, 16, 3, 0.25f, 0, 1, 2, 3, 0.5f, -1, 4, 255, 0, 0, 0, 0 };

static uint32_t consts[N * 3][4];

/* Run it on both, the results in out[0] (reference) and out[1]. */
static bool run(const char *name, const code *c, float (*out)[N][4])
{
    char why[200] = "";
    uam_gfx_program *p = uam_gfx_program_create(&(uam_gfx_code){ .stage = (uint8_t)c->stage,
        .ins = c->ins, .nins = c->n, .lits = lits, .nlits = 4 }, why, sizeof why);
    n_checks++;
    if (!p) {
        printf("FAIL %s: refused: %s\n", name, why);
        n_failed++;
        return false;
    }
    uam_gfx_state s;
    memset(&s, 0, sizeof s);
    s.ncolor = 1;
    s.color[0] = (uam_gfx_surface){ .addr = 0, .pitch = SIDE * 16, .w = SIDE, .h = SIDE,
                                    .format = UAM_GFX_RGBA32F, .endian = UAM_ACC_LE };
    s.viewport = (uam_gfx_viewport){ 0, 0, SIDE, SIDE, 0, 1 };
    s.flat = 1;
    /* a triangle a pixel, larger than it and cut by its neighbours: the last over a pixel is its own */
    static float v[N * 3][2][4];
    const float whole[3][2][4] = { { { -1, -1, 0, 1 } }, { { 3, -1, 0, 1 } }, { { -1, 3, 0, 1 } } };
    for (unsigned i = 0; i < N; i++)
        for (unsigned k = 0; k < 3; k++) {
            const float x = ((float)(i % SIDE) + (k == 1 ? 1.2f : 0.2f)) / 8 - 1;
            const float y = ((float)(i / SIDE) + (k == 2 ? 1.2f : 0.2f)) / 8 - 1;
            memcpy(v[3 * i + k], (float[2][4]){ { x, y, 0, 1 }, { (float)i, (float)i, (float)i, 1 } },
                   sizeof v[0]);
        }
    const uam_gfx_consts k = { .vertex = (const float *)consts, .fragment = (const float *)consts,
                               .nvertex = N * 3, .nfragment = N * 3 };
    const uam_gfx_draw_info d = { .prim = UAM_GFX_TRIANGLES, .ninputs = 2,
        .count = c->stage == FRAGMENT ? 3 : N * 3,
        .inputs = c->stage == FRAGMENT ? whole[0][0] : v[0][0] };
    const uam_gfx_program *vp = c->stage == VERTEX ? p : NULL, *fp = c->stage == FRAGMENT ? p : NULL;
    const float grey[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
    const uint64_t left = gv_render_stats(gpu)->skipped;
    uam_gfx_clear(ref, &s, 1, grey, 0);
    gv_render_clear(gpu, &s, 1, grey, 0);
    const uam_status st = uam_gfx_draw(ref, &s, vp, fp, &k, &d, NULL);
    gv_render_draw(gpu, &s, vp, fp, &k, &d);
    gv_render_store(gpu, &s.color[0]);
    gv_render_drop(gpu, p);
    uam_gfx_program_destroy(p);
    const bool ok = st == UAM_OK && gv_render_stats(gpu)->skipped == left;
    if (!ok) {
        printf("FAIL %s: not drawn (reference %d)\n", name, (int)st);
        n_failed++;
    }
    memcpy(out[0], ref_mem.ram, sizeof out[0]);
    memcpy(out[1], gpu_mem.ram, sizeof out[1]);
    return ok;
}

/* ---- operands and results ------------------------------------------------------------------------------ */

static uint64_t rng = 0x9E3779B97F4A7C15u;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}
static uint32_t bits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }
static float value(uint32_t u) { float f; memcpy(&f, &u, 4); return f; }

enum operands { USUAL, UNIT, ANGLE, POWER, WORDS, KINDS };
static uint32_t operand(enum operands k)
{
    static const float special[] = { 0, -0.0f, 1, -1, 0.5f, -0.5f, 2, 1e30f, -1e30f, 1e-30f, INFINITY,
                                     -INFINITY, NAN, 65504, 0.333333f, 1.5f };
    const unsigned how = rnd() % 8;
    const float u = (float)(rnd() & 0xFFFFFF) / 16777216.0f, sign = rnd() & 1 ? -1.0f : 1.0f;
    if (k == WORDS)
        return rnd();
    if (k == UNIT)
        return bits(how ? u * sign * 1.25f : special[rnd() % 6]);
    if (how == 0)
        return bits(special[rnd() % (sizeof special / sizeof special[0])]);
    if (k == ANGLE)
        return bits(sign * u * (how < 4 ? 7.0f : how < 7 ? 1000.0f : 1e6f));
    if (k == POWER)
        return bits(sign * u * (how < 4 ? 4.0f : 40.0f));
    if (how == 1)
        return bits((float)(int)(rnd() % 41) / 2 - 10);
    return bits(sign * (1 + u) * powf(2, (float)(int)(rnd() % (how < 6 ? 12 : 40)) - (how < 6 ? 6 : 20)));
}

/* How far two results are apart in units of the last place. */
static uint64_t apart(float a, float b)
{
    if ((isnan(a) && isnan(b)) || bits(a) == bits(b) || (fabsf(a) < 0x1p-126f && fabsf(b) < 0x1.00001p-126f))
        return 0;
    if (isnan(a) || isnan(b))
        return UINT64_MAX;
    const int64_t x = bits(a) >> 31 ? -(int64_t)(bits(a) & 0x7FFFFFFF) : (int64_t)bits(a);
    const int64_t y = bits(b) >> 31 ? -(int64_t)(bits(b) & 0x7FFFFFFF) : (int64_t)bits(b);
    return (uint64_t)(x > y ? x - y : y - x);
}

/* Whether the reference drew: the samples differ from each other. */
static void varies(const char *name, unsigned stage, float (*out)[N][4])
{
    unsigned n = 0;
    for (unsigned i = 1; i < N; i++)
        n += memcmp(out[0][i], out[0][0], 16) != 0;
    n_checks++;
    if (n < N / 16 && ++n_failed)
        printf("FAIL %s, %s stage: only %u samples of %u are not like the first: nothing is tested\n", name,
               stage ? "fragment" : "vertex", n, N);
}

/* Hold the target against the reference's: at most `limit` apart, or, where a result is a sum that
 * can cancel, `near` absolute. */
static uint64_t hold(const char *name, unsigned stage, float (*out)[N][4], uint64_t limit, float near)
{
    uint64_t worst = 0;
    int shown = 0;
    for (unsigned i = 0; i < N; i++)
        for (unsigned c = 0; c < 4; c++) {
            const float a = out[0][i][c], b = out[1][i][c];
            uint64_t d = apart(a, b);
            n_checks++;
            if (d > limit && fabsf(a - b) <= near)
                d = 0;
            worst = d > worst ? d : worst;
            if (d > limit && ++n_failed && shown++ < 4)
                printf("FAIL %s, %s stage, sample %u.%c: %.9g (%08x), reference %.9g (%08x): a %.9g b %.9g "
                       "c %.9g\n", name, stage ? "fragment" : "vertex", i, "xyzw"[c], (double)b, bits(b),
                       (double)a, bits(a), (double)value(consts[3 * i][c]),
                       (double)value(consts[3 * i + 1][c]), (double)value(consts[3 * i + 2][c]));
        }
    return worst;
}

/* `ties`: every other time the second operand is the first. */
static void fill(const enum operands k[3], bool ties)
{
    for (unsigned i = 0; i < N * 3; i++)
        for (unsigned c = 0; c < 4; c++)
            consts[i][c] = ties && i % 3 == 1 && (rnd() & 1) ? consts[i - 1][c] : operand(k[i % 3]);
}

/* ---- the operations --------------------------------------------------------------------------------------- */

static const struct op {
    uint8_t       op;
    const char   *name;
    uint8_t       nsrc;
    enum operands from[3];
    uint64_t      limit;            /* units of the last place */
    float         near;
} ops[] = {
#define OP(n, k, l, ...) { UAM_GFX_OP_##n, #n, k, { __VA_ARGS__ }, l, 0 }
    OP(MOV, 1, 0, WORDS), OP(ADD, 2, 0, USUAL, USUAL), OP(MUL, 2, 0, USUAL, USUAL),
    OP(MAD, 3, 0, USUAL, USUAL, USUAL), OP(MIN, 2, 0, USUAL, USUAL), OP(MAX, 2, 0, USUAL, USUAL),
    OP(FRC, 1, 0, USUAL), OP(FLR, 1, 0, USUAL), OP(DIV, 2, 0, USUAL, USUAL),
    OP(LRP, 3, 0, UNIT, USUAL, USUAL), OP(DP2, 2, 0, USUAL, USUAL), OP(DP3, 2, 0, USUAL, USUAL),
    OP(DP4, 2, 0, USUAL, USUAL), OP(DPH, 2, 0, USUAL, USUAL), OP(NRM, 1, 0, USUAL),
    OP(LIT, 1, 0, POWER), OP(RCP, 1, 0, USUAL), OP(RSQ, 1, 0, USUAL), OP(EX2, 1, 0, POWER),
    OP(LG2, 1, 0, USUAL), OP(POW, 2, 0, USUAL, POWER), OP(SIN, 1, 0, ANGLE), OP(COS, 1, 0, ANGLE),
    OP(SLT, 2, 0, USUAL, USUAL), OP(SGE, 2, 0, USUAL, USUAL), OP(SEQ, 2, 0, USUAL, USUAL),
    OP(SNE, 2, 0, USUAL, USUAL), OP(SGT, 2, 0, USUAL, USUAL), OP(SLE, 2, 0, USUAL, USUAL),
    OP(SEL, 3, 0, USUAL, WORDS, WORDS), OP(PK2H, 1, 0, USUAL), OP(UP2H, 1, 0, WORDS),
    OP(PK2US, 1, 0, UNIT), OP(UP2US, 1, 0, WORDS), OP(PK4B, 1, 0, UNIT), OP(UP4B, 1, 0, WORDS),
    OP(PK4UB, 1, 0, UNIT), OP(UP4UB, 1, 0, WORDS), OP(DDX, 1, 0, USUAL), OP(DDY, 1, 0, USUAL),
#undef OP
};

static void test_ops(bool verbose)
{
    static float out[2][N][4];
    for (unsigned i = 0; i < sizeof ops / sizeof ops[0]; i++)
        for (unsigned stage = 0; stage < 2; stage++) {
            const struct op *o = &ops[i];
            uint64_t worst = 0;
            if ((o->op == UAM_GFX_OP_DDX || o->op == UAM_GFX_OP_DDY) && stage == VERTEX)
                continue;
            for (unsigned round = 0; round < 4; round++) {
                code c = begin(stage);
                uam_gfx_ins in = { .op = o->op, TO(OUTPUT, OUT(&c)) };
                for (unsigned k = 0; k < o->nsrc; k++)
                    in.src[k] = K(k);
                put(&c, in);
                fill(o->from, o->op >= UAM_GFX_OP_SLT && o->op <= UAM_GFX_OP_SLE);
                if (run(o->name, &c, out)) {
                    if (o->op != UAM_GFX_OP_DDX)
                        varies(o->name, stage, out);
                    const uint64_t w = hold(o->name, stage, out, o->limit, o->near);
                    worst = w > worst ? w : worst;
                }
            }
            if (verbose)
                printf("%-6s %-8s within %llu units of the last place (limit %llu)\n", o->name,
                       stage ? "fragment" : "vertex", (unsigned long long)worst, (unsigned long long)o->limit);
        }
}

/* ---- around an operation --------------------------------------------------------------------------------------- */

static void test_modifiers(void)
{
    static float out[2][N][4];
    char name[80];
    for (unsigned round = 0; round < 60; round++) {
        const unsigned stage = round & 1;
        code c = begin(stage);
        uam_gfx_ins in = { .op = UAM_GFX_OP_ADD, TO(OUTPUT, OUT(&c)), .sat = rnd() & 1,
                           .scale = (int8_t)(rnd() % 7) - 3, .prec = rnd() % 3 };
        for (unsigned k = 0; k < 2; k++)
            in.src[k] = KS(k, (uint8_t)rnd(), .abs = rnd() & 1, .neg = rnd() & 1);
        in.mask = (uint8_t)(1 + rnd() % 15);
        put(&c, in);
        fill((enum operands[3]){ USUAL, USUAL, USUAL }, false);
        snprintf(name, sizeof name, "modifiers: scale %d, sat %u, prec %u, mask %u", in.scale, in.sat, in.prec,
                 in.mask);
        if (run(name, &c, out))
            hold(name, stage, out, 0, 0);
    }
    /* each test, on each register, of a value just written */
    for (unsigned round = 0; round < 32; round++) {
        const unsigned stage = round & 1, test = round >> 1 & 7, reg = round >> 4 & 1;
        code c = begin(stage);
        put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, .mask = 15, .cc_write = (uint8_t)(1 + reg),
                               .src = { K(0) } });
        put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, .mask = 5, .cc_write = (uint8_t)(1 + reg),
                               .cc_test = UAM_GFX_CC_GT, .cc_reg = (uint8_t)reg, .cc_swz = UAM_GFX_XYZW,
                               .src = { K(1) } });
        put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, TO(OUTPUT, OUT(&c)), .src = { SRC(LITERAL, 1) } });
        put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, TO(OUTPUT, OUT(&c)), .cc_test = (uint8_t)test,
                               .cc_reg = (uint8_t)reg, .cc_swz = (uint8_t)rnd(), .src = { K(2) } });
        fill((enum operands[3]){ USUAL, USUAL, WORDS }, false);
        snprintf(name, sizeof name, "condition register %u, test %u", reg, test);
        if (run(name, &c, out))
            hold(name, stage, out, 0, 0);
    }
}

/* ---- flow --------------------------------------------------------------------------------------------------------- */

#define ADD1(t) (uam_gfx_ins){ .op = UAM_GFX_OP_ADD, TO(TEMP, t), .src = { SRC(TEMP, t), SRCS(LITERAL, 1, \
                               UAM_GFX_SWZ(1, 2, 3, 1)) } }
#define TEST(t) (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, .mask = 15, .cc_write = 1, .src = { t } }
#define COND(o, cc) (uam_gfx_ins){ .op = UAM_GFX_OP_##o, .cc_test = UAM_GFX_CC_##cc, .cc_swz = UAM_GFX_XYZW }

static void finish(code *c)
{
    put(c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, TO(OUTPUT, OUT(c)), .src = { SRC(TEMP, 0) } });
}

static void test_flow(void)
{
    static float out[2][N][4];
    static const char *const names[] = { "IF and ELSE", "LOOP and its counter", "BRK in a nested loop",
                                         "CALL", "recursion", "BRA", "KIL", "RET in a block", "the step budget" };
    for (unsigned which = 0; which < 9; which++)
        for (unsigned stage = 0; stage < 2; stage++) {
            code c = begin(stage);
            if ((which == 5 && stage == FRAGMENT) || (which == 6 && stage == VERTEX))
                continue;
            fill((enum operands[3]){ USUAL, UNIT, USUAL }, false);
            for (unsigned i = 0; i < N; i++)            /* operand 1: a count, a start, a step */
                for (unsigned k = 0; k < 4; k++)
                    consts[3 * i + 1][k] = bits((float)(int)(rnd() % (k ? 9 : 7)) - (k ? 4 : 0));
            consts[1][0] = bits(5);         /* and of every sample's loop */
            consts[1][1] = bits(3);
            consts[1][2] = bits(-2);
            put(&c, TEST(K(0)));
            switch (which) {
            case 0:
                put(&c, COND(IF, GT));
                put(&c, ADD1(0));
                put(&c, TEST(K(2)));
                put(&c, COND(IF, LT));
                put(&c, ADD1(0));
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_ELSE });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, TO(TEMP, 0), .src = { K(2) } });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_ENDIF });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_ELSE });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, TO(TEMP, 0), .src = { K(0) } });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_ENDIF });
                break;
            case 1:
            case 2:
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, TO(TEMP, 0), .src = { K(0) } });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_LOOP, TO(ADDR, 1), .src = { SRC(CONST, 1) } });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_ADD, TO(TEMP, 0), .src = { SRC(TEMP, 0),
                    SRCS(CONST, 10, UAM_GFX_XYZW, .rel = UAM_GFX_REL(1, 2)) } });
                if (which == 2) {
                    put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_LOOP, .src = { SRCS(LITERAL, 0,
                        UAM_GFX_SWZ(1, 3, 3, 3)) } });
                    put(&c, ADD1(0));
                    put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_SGT, .mask = 15, .cc_write = 1,
                                           .src = { SRC(TEMP, 0), KS(1, UAM_GFX_SWZ(1, 2, 3, 3)) } });
                    put(&c, COND(BRK, NE));
                    put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_ENDLOOP });
                }
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_ENDLOOP });
                break;
            case 3:
            case 4: {
                const unsigned call = c.n;
                put(&c, COND(CALL, NE));
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_CALL });
                finish(&c);
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_END });
                c.ins[call].jump = c.ins[call + 1].jump = (uint16_t)c.n;
                put(&c, ADD1(0));
                if (which == 4) {               /* until x is above a small number */
                    put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_SLT, .mask = 15, .cc_write = 1,
                        .src = { SRCS(TEMP, 0, X4), KS(1, X4) } });
                    put(&c, COND(CALL, NE));
                    c.ins[c.n - 1].jump = c.ins[call].jump;
                } else {
                    put(&c, COND(RET, LT));
                }
                put(&c, ADD1(0));
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_RET });
                break;
            }
            case 5: {
                const unsigned back = c.n;
                put(&c, ADD1(0));
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_SLT, .mask = 1, .cc_write = 1,
                                       .src = { SRC(TEMP, 0), K(1) } });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_BRA, .cc_test = UAM_GFX_CC_NE, .jump = (uint16_t)back });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_BRA, .jump = (uint16_t)(c.n + 2) });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, TO(TEMP, 0), .src = { K(0) } });
                break;
            }
            case 6:
                put(&c, ADD1(0));
                finish(&c);
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_KIL, .cc_test = UAM_GFX_CC_LT, .cc_swz = X4 });
                put(&c, ADD1(0));
                break;
            case 7:
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, TO(OUTPUT, OUT(&c)), .src = { K(2) } });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_LOOP, .src = { SRC(CONST, 1) } });
                put(&c, COND(IF, LT));
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_RET });
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_ENDIF });
                put(&c, ADD1(0));
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_ENDLOOP });
                break;
            default:                            /* 255 * 255 * 3 instructions: every one is stopped */
                put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_MOV, TO(OUTPUT, OUT(&c)), .src = { K(2) } });
                for (unsigned i = 0; i < 2; i++)
                    put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_LOOP, .src = { SRCS(LITERAL, 2,
                                           UAM_GFX_SWZ(3, 3, 3, 3)) } });
                put(&c, ADD1(0));
                for (unsigned i = 0; i < 2; i++)
                    put(&c, (uam_gfx_ins){ .op = UAM_GFX_OP_ENDLOOP });
                break;
            }
            if (which != 3 && which != 4 && which != 6)
                finish(&c);
            if (run(names[which], &c, out)) {
                varies(names[which], stage, out);
                hold(names[which], stage, out, 0, 0);
            }
        }
}

int main(int argc, char **argv)
{
    char why[300];
    if (!gv_headless_open(why, sizeof why)) {
        printf("skipped: %s\n", why);
        return 77;
    }
    const uam_gfx_mem rm = { mem_read, mem_write, &ref_mem }, gm = { mem_read, mem_write, &gpu_mem };
    ref = uam_gfx_create(&rm);
    gpu = gv_render_create(&gm, NULL, say);
    if (!ref || !gpu)
        return 1;
    printf("%s\n", (const char *)gl.GetString(GL_RENDERER));
    test_ops(argc > 1 && !strcmp(argv[1], "-v"));
    test_modifiers();
    test_flow();
    n_failed += !gv_render_alive(gpu);
    gv_render_destroy(gpu);
    uam_gfx_destroy(ref);
    gv_headless_close();
    printf("test_glsl: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
