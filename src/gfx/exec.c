/*
 * exec.c - The interpreter of the 3D library's shader programs (uam/gfx_ir.h). It runs
 * programs ir.c accepted and relies on what ir.c checked: register numbers, blocks, jumps.
 * docs/gfx.md, "Operations", has each operation's result. Arithmetic: gfx_int.h's rules.
 *
 * Four places run at once, a set `run` of them: a fragment program's 2 x 2 block, so that a
 * difference between pixels is there when asked for; a vertex program uses place 0. Flow
 * takes places out of `run` and puts them back:
 *
 *   IF, LOOP, CALL  remember `run`, and give back at their end what of it did not leave since
 *   BRK, RET        a place leaves the loop, or the call: `broke`, `returned`, until its end
 *   END             a place is finished: `ended`
 *
 * When no place runs, the walk goes to the end of the block at once (`out`), where places may
 * come back, and outside every block out of the call. KIL takes a pixel off the drawing only: it
 * runs on, because its neighbours' differences need it.
 *
 * It ends: every instruction executed counts, and at UAM_GFX_MAX_STEPS all is over.
 */
#include "gfx_int.h"

enum { ALL = 15 };                                  /* the four places */
enum { BELOW = 1, ZERO = 2, ABOVE = 4, UNORDERED = 8 };     /* what a condition remembers */

static const uint8_t cc_passes[UAM_GFX_CC_FALSE + 1] = {
    [UAM_GFX_CC_TRUE] = BELOW | ZERO | ABOVE | UNORDERED,
    [UAM_GFX_CC_LT] = BELOW,
    [UAM_GFX_CC_EQ] = ZERO,
    [UAM_GFX_CC_LE] = BELOW | ZERO,
    [UAM_GFX_CC_GT] = ABOVE,
    [UAM_GFX_CC_NE] = BELOW | ABOVE | UNORDERED,
    [UAM_GFX_CC_GE] = ZERO | ABOVE,
    [UAM_GFX_CC_FALSE] = 0,
};

/* A LOOP's or an IF's place on the stack. */
typedef struct block {
    unsigned saved, broke;      /* `run` before it; the loop's `broke` around it */
    unsigned other;             /* IF: the places for ELSE */
    unsigned left;              /* LOOP: rounds to go, this one included */
    int32_t  counter, step;
} block;
typedef struct call {
    unsigned saved, broke, returned;
    uint32_t back;              /* the instruction after the CALL */
} call;

typedef struct walk {
    uam_gfxi_vm *vm;
    const uam_gfx_program *p;
    uam_gfx     *tex;           /* the draw whose texture units are read; NULL: none */
    const float *consts;
    uint32_t     nconsts;
    unsigned     run, broke, returned, ended;
    unsigned     nblocks, ncalls;
    block        blocks[UAM_GFX_MAX_NEST * (UAM_GFX_MAX_CALLS + 1)];
    call         calls[UAM_GFX_MAX_CALLS];
} walk;

/* ---- operands ---------------------------------------------------------------------------- */

static int32_t to_addr(float v)
{
    if (!(v > -32768.0f))       /* a NaN too */
        return v != v ? 0 : -32768;
    return v >= 32767.0f ? 32767 : (int32_t)uam_gfxi_floor(v);
}

/* One vector of a file for all four places, its components swizzled. */
static void same_for_all(const uam_gfx_src *s, const float *vec, float v[4][4])
{
    for (unsigned c = 0; c < 4; c++)
        for (unsigned p = 0; p < 4; p++)
            memcpy(&v[c][p], &vec[s->swz >> 2 * c & 3], sizeof(float));
}

static const float zero[4];

/* The source for all four places: v[component][place]. */
static void fetch(const walk *w, const uam_gfx_src *s, float v[4][4])
{
    const uam_gfxi_vm *vm = w->vm;
    const bool input = s->file == UAM_GFX_FILE_INPUT;
    if (s->rel) {
        /* an input or a constant; each place has its own index */
        const int32_t n = !input ? (int32_t)w->nconsts
                        : w->p->stage == UAM_GFX_STAGE_VERTEX ? (int32_t)UAM_GFX_MAX_INPUTS
                                                              : (int32_t)UAM_GFXI_NIN;
        const int32_t *add = vm->addr[(s->rel - 1) / 4][(s->rel - 1) % 4];
        for (unsigned p = 0; p < 4; p++) {
            const int32_t i = s->index + add[p];
            for (unsigned c = 0; c < 4; c++) {
                const unsigned from = s->swz >> 2 * c & 3;
                memcpy(&v[c][p], i < 0 || i >= n ? zero
                               : input ? &vm->in[i][from][p]
                                       : &w->consts[(size_t)i * 4 + from], sizeof(float));
            }
        }
    } else if (s->file == UAM_GFX_FILE_TEMP || input) {
        for (unsigned c = 0; c < 4; c++) {
            const unsigned from = s->swz >> 2 * c & 3;
            memcpy(v[c], input ? vm->in[s->index][from] : vm->temp[s->index][from], sizeof v[c]);
        }
    } else if (s->file == UAM_GFX_FILE_ADDR) {
        for (unsigned c = 0; c < 4; c++)
            for (unsigned p = 0; p < 4; p++)
                v[c][p] = (float)vm->addr[s->index][s->swz >> 2 * c & 3][p];
    } else if (s->file == UAM_GFX_FILE_CONST) {
        same_for_all(s, s->index < w->nconsts ? w->consts + (size_t)s->index * 4 : zero, v);
    } else {
        same_for_all(s, w->p->lits + (size_t)s->index * 4, v);
    }
    if (s->abs || s->neg)
        for (unsigned c = 0; c < 4; c++)
            for (unsigned p = 0; p < 4; p++) {
                uint32_t b = uam_gfxi_bits(v[c][p]);
                if (s->abs)
                    b &= 0x7FFFFFFF;
                if (s->neg)
                    b ^= 0x80000000;
                v[c][p] = uam_gfxi_float(b);
            }
}

/* The places where the instruction's condition holds for component c, and for any of them. */
static unsigned holds(const walk *w, const uam_gfx_ins *in, unsigned c)
{
    const uint8_t *cond = w->vm->cond[in->cc_reg][in->cc_swz >> 2 * c & 3];
    const unsigned pass = cc_passes[in->cc_test];
    unsigned set = 0;
    for (unsigned p = 0; p < 4; p++)
        if (cond[p] & pass)
            set |= 1u << p;
    return set;
}
static unsigned holds_any(const walk *w, const uam_gfx_ins *in)
{
    if (in->cc_test == UAM_GFX_CC_TRUE)
        return ALL;
    return holds(w, in, 0) | holds(w, in, 1) | holds(w, in, 2) | holds(w, in, 3);
}

/* ---- results --------------------------------------------------------------------------------- */

static float round_to(float v, unsigned prec)
{
    if (prec == UAM_GFX_PREC_F16)
        return uam_gfxi_from_half(uam_gfxi_to_half(v));
    if (v != v)
        return 0.0f;
    v = uam_gfxi_floor(v * 1024.0f + 0.5f);
    v = v > -2048.0f ? v : -2048.0f;
    return (v < 2047.0f ? v : 2047.0f) * 0x1p-10f;
}

/* Scale, clamp and round the result, then write it where its mask and condition say. */
static void store(walk *w, const uam_gfx_ins *in, float r[4][4])
{
    static const float power[7] = { 0.125f, 0.25f, 0.5f, 1.0f, 2.0f, 4.0f, 8.0f };
    uam_gfxi_vm *vm = w->vm;
    for (unsigned c = 0; c < 4; c++) {
        if (!(in->mask >> c & 1))
            continue;
        if (in->scale)
            for (unsigned p = 0; p < 4; p++)
                r[c][p] = uam_gfxi_canon(r[c][p] * power[in->scale + 3]);
        if (in->sat)
            for (unsigned p = 0; p < 4; p++)
                r[c][p] = r[c][p] > 0.0f ? r[c][p] < 1.0f ? r[c][p] : 1.0f : 0.0f;
        if (in->prec)
            for (unsigned p = 0; p < 4; p++)
                r[c][p] = round_to(r[c][p], in->prec);
    }
    /* the condition as it is before this instruction writes one */
    unsigned set[4];
    for (unsigned c = 0; c < 4; c++)
        set[c] = !(in->mask >> c & 1) ? 0
               : in->cc_test == UAM_GFX_CC_TRUE ? w->run : w->run & holds(w, in, c);
    for (unsigned c = 0; c < 4; c++) {
        if (!set[c])
            continue;
        if (in->cc_write)
            for (unsigned p = 0; p < 4; p++)
                if (set[c] >> p & 1)
                    vm->cond[in->cc_write - 1][c][p] = r[c][p] < 0.0f ? BELOW
                        : r[c][p] > 0.0f ? ABOVE : r[c][p] == 0.0f ? ZERO : UNORDERED;
        if (in->file == UAM_GFX_FILE_ADDR) {
            for (unsigned p = 0; p < 4; p++)
                if (set[c] >> p & 1)
                    vm->addr[in->dst][c][p] = to_addr(r[c][p]);
        } else if (in->file) {
            float *d = in->file == UAM_GFX_FILE_TEMP ? vm->temp[in->dst][c] : vm->out[in->dst][c];
            if (set[c] == ALL)
                memcpy(d, r[c], sizeof r[c]);
            else
                for (unsigned p = 0; p < 4; p++)
                    if (set[c] >> p & 1)
                        memcpy(&d[p], &r[c][p], sizeof(float));
        }
    }
}

/* ---- operations ------------------------------------------------------------------------------ */

static float dot(float a[4][4], float b[4][4], unsigned n, unsigned p)
{
    float s = a[0][p] * b[0][p] + a[1][p] * b[1][p];
    for (unsigned c = 2; c < n; c++)
        s = s + a[c][p] * b[c][p];
    return s;
}

static float scalar(unsigned op, float a, float b)
{
    switch (op) {
    case UAM_GFX_OP_RCP: return uam_gfxi_canon(1.0f / a);
    case UAM_GFX_OP_RSQ: return uam_gfxi_canon(uam_gfxi_rsq(a));
    case UAM_GFX_OP_EX2: return uam_gfxi_ex2(a);
    case UAM_GFX_OP_LG2: return uam_gfxi_lg2(a);
    case UAM_GFX_OP_POW: return uam_gfxi_pow(a, b);
    case UAM_GFX_OP_SIN: return uam_gfxi_sin(a);
    default:             return uam_gfxi_cos(a);
    }
}

static void lit(float a[4][4], float r[4][4], unsigned p)
{
    const float x = a[0][p], y = a[1][p];
    float e = a[3][p];
    e = e > -0x1.fffcp+6f ? e : -0x1.fffcp+6f;        /* +-(128 - 1/256); a NaN is the lower */
    e = e < 0x1.fffcp+6f ? e : 0x1.fffcp+6f;
    r[0][p] = r[3][p] = 1.0f;
    r[1][p] = x > 0.0f ? x : 0.0f;
    r[2][p] = x > 0.0f ? uam_gfxi_pow(y > 0.0f ? y : 0.0f, e) : 0.0f;
}

/* The word x, y (z, w) pack into, and what a word unpacks into. */
static uint32_t pack(unsigned op, float a[4][4], unsigned p)
{
    uint32_t v = 0;
    switch (op) {
    case UAM_GFX_OP_PK2H:
        return uam_gfxi_to_half(a[0][p]) | uam_gfxi_to_half(a[1][p]) << 16;
    case UAM_GFX_OP_PK2US:
        return uam_gfxi_unorm(a[0][p], 16) | uam_gfxi_unorm(a[1][p], 16) << 16;
    case UAM_GFX_OP_PK4UB:
        for (unsigned c = 0; c < 4; c++)
            v |= uam_gfxi_unorm(a[c][p], 8) << 8 * c;
        return v;
    default:
        for (unsigned c = 0; c < 4; c++) {
            /* v * 127 + 128 to nearest, a tie up, within 0 .. 255; a NaN is 128 */
            float x = a[c][p] != a[c][p] ? 0.0f : a[c][p];
            x = x > -2.0f ? x : -2.0f;
            x = x < 2.0f ? x : 2.0f;
            x = uam_gfxi_floor(x * 127.0f + 128.5f);
            v |= (uint32_t)(x > 0.0f ? x < 255.0f ? x : 255.0f : 0.0f) << 8 * c;
        }
        return v;
    }
}
static void unpack(unsigned op, uint32_t v, float r[4][4], unsigned p)
{
    for (unsigned c = 0; c < 4; c++)
        switch (op) {
        case UAM_GFX_OP_UP2H:
            r[c][p] = uam_gfxi_from_half(v >> 16 * (c & 1) & 0xFFFF);
            break;
        case UAM_GFX_OP_UP2US:
            r[c][p] = (float)(int32_t)(v >> 16 * (c & 1) & 0xFFFF) / 65535.0f;
            break;
        case UAM_GFX_OP_UP4B:
            r[c][p] = (float)((int32_t)(v >> 8 * c & 0xFF) - 128) / 127.0f;
            break;
        default:
            r[c][p] = (float)(int32_t)(v >> 8 * c & 0xFF) / 255.0f;
            break;
        }
}

/* What a texture unit gives; one without a texture: 0, 0, 0, 1 whatever is asked. */
static void texture(const walk *w, const uam_gfx_ins *in, float a[4][4], float dx[4][4],
                    float dy[4][4], float r[4][4])
{
    for (unsigned c = 0; c < 4; c++)
        for (unsigned p = 0; p < 4; p++)
            r[c][p] = c == 3 ? 1.0f : 0.0f;
    if (w->tex)
        uam_gfxi_texture(w->tex, in, a, dx, dy, w->run, r);
}

#define EACH(expr) do {                                         \
        for (unsigned c = 0; c < 4; c++)                        \
            for (unsigned p = 0; p < 4; p++) {                  \
                const float x = a[c][p], y = b[c][p];           \
                (void)y;                                        \
                r[c][p] = (expr);                               \
            }                                                   \
    } while (0)
#define TO_ALL(expr) do {                                       \
        for (unsigned p = 0; p < 4; p++)                        \
            r[0][p] = r[1][p] = r[2][p] = r[3][p] = (expr);     \
    } while (0)

/* An operation with a result. */
static void compute(walk *w, const uam_gfx_ins *in)
{
    float a[4][4], b[4][4], q[4][4], r[4][4];
    const unsigned op = in->op;
    fetch(w, &in->src[0], a);
    if (in->src[1].file)
        fetch(w, &in->src[1], b);
    else
        memset(b, 0, sizeof b);
    if (in->src[2].file)
        fetch(w, &in->src[2], q);
    switch (op) {
    case UAM_GFX_OP_MOV: memcpy(r, a, sizeof r); break;
    case UAM_GFX_OP_ADD: EACH(uam_gfxi_canon(x + y)); break;
    case UAM_GFX_OP_MUL: EACH(uam_gfxi_canon(x * y)); break;
    case UAM_GFX_OP_MAD: EACH(uam_gfxi_canon(x * y + q[c][p])); break;
    /* a NaN beside a number gives the number */
    case UAM_GFX_OP_MIN: EACH(uam_gfxi_canon(x < y || y != y ? x : y)); break;
    case UAM_GFX_OP_MAX: EACH(uam_gfxi_canon(x > y || y != y ? x : y)); break;
    case UAM_GFX_OP_FLR: EACH(uam_gfxi_floor(x)); break;
    case UAM_GFX_OP_FRC:
        EACH(uam_gfxi_canon(x - uam_gfxi_floor(x)));
        for (unsigned c = 0; c < 4; c++)
            for (unsigned p = 0; p < 4; p++)
                if (r[c][p] == 1.0f)            /* a tiny negative value, rounded up */
                    r[c][p] = 0x1.fffffep-1f;
        break;
    case UAM_GFX_OP_DIV: EACH(uam_gfxi_canon(x / y)); break;
    case UAM_GFX_OP_LRP: EACH(uam_gfxi_canon(x * y + (1.0f - x) * q[c][p])); break;
    case UAM_GFX_OP_DP2: TO_ALL(uam_gfxi_canon(dot(a, b, 2, p))); break;
    case UAM_GFX_OP_DP3: TO_ALL(uam_gfxi_canon(dot(a, b, 3, p))); break;
    case UAM_GFX_OP_DP4: TO_ALL(uam_gfxi_canon(dot(a, b, 4, p))); break;
    case UAM_GFX_OP_DPH: TO_ALL(uam_gfxi_canon(dot(a, b, 3, p) + b[3][p])); break;
    case UAM_GFX_OP_NRM:
        for (unsigned p = 0; p < 4; p++) {
            const float len2 = dot(a, a, 3, p);
            const float f = len2 == 0.0f ? 0.0f : uam_gfxi_rsq(len2);
            for (unsigned c = 0; c < 4; c++)
                r[c][p] = uam_gfxi_canon(a[c][p] * f);
        }
        break;
    case UAM_GFX_OP_LIT:
        for (unsigned p = 0; p < 4; p++)
            lit(a, r, p);
        break;
    case UAM_GFX_OP_RCP: case UAM_GFX_OP_RSQ: case UAM_GFX_OP_EX2: case UAM_GFX_OP_LG2:
    case UAM_GFX_OP_POW: case UAM_GFX_OP_SIN: case UAM_GFX_OP_COS:
        TO_ALL(w->run >> p & 1 ? scalar(op, a[0][p], b[0][p]) : 0.0f);
        break;
    case UAM_GFX_OP_SLT: EACH(x < y ? 1.0f : 0.0f); break;
    case UAM_GFX_OP_SGE: EACH(x >= y ? 1.0f : 0.0f); break;
    case UAM_GFX_OP_SEQ: EACH(x == y ? 1.0f : 0.0f); break;
    case UAM_GFX_OP_SNE: EACH(x != y ? 1.0f : 0.0f); break;
    case UAM_GFX_OP_SGT: EACH(x > y ? 1.0f : 0.0f); break;
    case UAM_GFX_OP_SLE: EACH(x <= y ? 1.0f : 0.0f); break;
    case UAM_GFX_OP_SEL:
        for (unsigned c = 0; c < 4; c++)
            for (unsigned p = 0; p < 4; p++)
                memcpy(&r[c][p], a[c][p] != 0.0f ? &b[c][p] : &q[c][p], sizeof(float));
        break;
    case UAM_GFX_OP_DDX:
        for (unsigned c = 0; c < 4; c++)
            for (unsigned p = 0; p < 4; p++)
                r[c][p] = uam_gfxi_canon(a[c][p | 1] - a[c][p & 2]);
        break;
    case UAM_GFX_OP_DDY:
        for (unsigned c = 0; c < 4; c++)
            for (unsigned p = 0; p < 4; p++)
                r[c][p] = uam_gfxi_canon(a[c][p | 2] - a[c][p & 1]);
        break;
    case UAM_GFX_OP_TEX: case UAM_GFX_OP_TXB: case UAM_GFX_OP_TXL: case UAM_GFX_OP_TXP:
        texture(w, in, a, NULL, NULL, r);
        break;
    case UAM_GFX_OP_TXD: texture(w, in, a, b, q, r); break;
    case UAM_GFX_OP_PK2H: case UAM_GFX_OP_PK2US: case UAM_GFX_OP_PK4B: case UAM_GFX_OP_PK4UB:
        TO_ALL(uam_gfxi_float(pack(op, a, p)));
        break;
    default:
        for (unsigned p = 0; p < 4; p++)
            unpack(op, uam_gfxi_bits(a[0][p]), r, p);
        break;
    }
    store(w, in, r);
}

/* ---- flow ------------------------------------------------------------------------------------ */

/* The places of a set remembered before that did not leave since. */
static unsigned still(const walk *w, unsigned saved)
{
    return saved & ~(w->ended | w->returned | w->broke);
}

/* The loop's counter into its address register, for the places that run. */
static void set_counter(walk *w, const uam_gfx_ins *in, int32_t v)
{
    v = v > -32768 ? v < 32767 ? v : 32767 : -32768;
    for (unsigned c = 0; c < 4; c++)
        for (unsigned p = 0; p < 4; p++)
            if (in->mask >> c & 1 && w->run >> p & 1)
                w->vm->addr[in->dst][c][p] = v;
}

/* Instruction pc, a flow operation; returns the next one: `out` when no place runs on. */
static uint32_t flow(walk *w, uint32_t pc)
{
    const uam_gfxi_ins *x = &w->p->ins[pc];
    const uam_gfx_ins *in = &x->i;
    const unsigned set = w->run & holds_any(w, in);
    switch (in->op) {
    case UAM_GFX_OP_IF:
        w->blocks[w->nblocks++] = (block){ .saved = w->run, .other = w->run & ~set };
        w->run = set;
        return set ? pc + 1 : x->to;
    case UAM_GFX_OP_ELSE:
        w->run = w->blocks[w->nblocks - 1].other;
        return w->run ? pc + 1 : x->to;
    case UAM_GFX_OP_ENDIF:
        w->run = still(w, w->blocks[--w->nblocks].saved);
        break;
    case UAM_GFX_OP_LOOP: {
        float a[4][4];
        fetch(w, &in->src[0], a);
        const int32_t n = to_addr(a[0][0]);
        if (n <= 0)
            return x->to + 1u;
        block *b = &w->blocks[w->nblocks++];
        *b = (block){ .saved = w->run, .broke = w->broke, .left = n < 255 ? (unsigned)n : 255,
                      .counter = to_addr(a[1][0]), .step = to_addr(a[2][0]) };
        w->broke = 0;
        set_counter(w, in, b->counter);
        break;
    }
    case UAM_GFX_OP_ENDLOOP: {
        block *b = &w->blocks[w->nblocks - 1];
        w->run = still(w, b->saved);
        if (w->run && --b->left) {
            b->counter += b->step;
            set_counter(w, &w->p->ins[x->to].i, b->counter);
            return x->to + 1u;
        }
        w->broke = b->broke;
        w->run = still(w, b->saved);
        w->nblocks--;
        break;
    }
    case UAM_GFX_OP_BRK:
        w->broke |= set;
        w->run &= ~set;
        break;
    case UAM_GFX_OP_BRA:
        if (set)
            return x->to;
        break;
    case UAM_GFX_OP_CALL:
        if (!set)
            break;
        if (w->ncalls == UAM_GFX_MAX_CALLS) {
            w->ended |= set;
            w->run &= ~set;
            break;
        }
        w->calls[w->ncalls++] = (call){ w->run, w->broke, w->returned, pc + 1 };
        w->run = set;
        w->broke = w->returned = 0;
        return x->to;
    case UAM_GFX_OP_RET:
        w->returned |= set;
        w->run &= ~set;
        break;
    case UAM_GFX_OP_KIL:
        w->vm->killed |= set;
        break;
    default:    /* END */
        w->ended |= w->run;
        w->run = 0;
        break;
    }
    return w->run ? pc + 1 : x->out;
}

void uam_gfxi_exec(uam_gfxi_vm *vm, const uam_gfx_program *p, const uam_gfx_consts *k,
                   uam_gfx *tex, unsigned run, unsigned real)
{
    const bool vertex = p->stage == UAM_GFX_STAGE_VERTEX;
    walk w;
    w.vm = vm;
    w.p = p;
    w.tex = tex;
    w.consts = k ? vertex ? k->vertex : k->fragment : NULL;
    w.nconsts = !w.consts ? 0 : vertex ? k->nvertex : k->nfragment;
    if (w.nconsts > UAM_GFX_MAX_CONSTS)
        w.nconsts = UAM_GFX_MAX_CONSTS;
    w.run = run;
    w.broke = w.returned = w.ended = 0;
    w.nblocks = w.ncalls = 0;

    memset(vm->temp, 0, p->ntemps * sizeof vm->temp[0]);
    memset(vm->addr, 0, sizeof vm->addr);
    memset(vm->cond, ZERO, sizeof vm->cond);
    memset(vm->out, 0, sizeof vm->out);
    for (unsigned i = 0; i < UAM_GFX_MAX_OUTPUTS; i++)
        for (unsigned q = 0; q < 4; q++)
            vm->out[i][3][q] = 1.0f;
    if (!vertex)
        memcpy(vm->out[UAM_GFX_OUT_DEPTH][0], vm->in[UAM_GFX_IN_WINDOW][2], sizeof vm->out[0][0]);
    vm->killed = 0;
    vm->stopped = false;

    uint32_t pc = 0;
    for (unsigned steps = 0;; ) {
        if (pc == p->nins) {        /* past the last instruction, or nobody left: out of the call */
            w.ended |= w.run;
            if (!w.ncalls)
                return;
            const call *c = &w.calls[--w.ncalls];
            w.broke = c->broke;
            w.returned = c->returned;
            w.run = still(&w, c->saved);
            /* nobody left there either: to the end of what the CALL stands in */
            pc = w.run ? c->back : p->ins[c->back - 1].out;
            continue;
        }
        if (steps++ == UAM_GFX_MAX_STEPS) {
            vm->stopped = true;
            return;
        }
        const uam_gfx_ins *in = &p->ins[pc].i;
        if (in->src[0].file && in->op != UAM_GFX_OP_LOOP) {
            compute(&w, in);
            pc++;
        } else {
            pc = flow(&w, pc);
            if (!(real & ~vm->killed))
                return;
        }
    }
}

unsigned uam_gfx_program_run(const uam_gfx_program *p, const uam_gfx_consts *k,
                             const float *inputs, unsigned ninputs, float (*outputs)[4])
{
    uam_gfxi_vm vm;
    for (unsigned i = 0; i < UAM_GFXI_NIN; i++)
        for (unsigned c = 0; c < 4; c++)
            for (unsigned q = 0; q < 4; q++) {
                vm.in[i][c][q] = c == 3 ? 1.0f : 0.0f;
                if (i < ninputs)
                    memcpy(&vm.in[i][c][q], &inputs[i * 4 + c], sizeof(float));
            }
    if (p->stage == UAM_GFX_STAGE_VERTEX)
        uam_gfxi_exec(&vm, p, k, NULL, 1, 1);
    else
        uam_gfxi_exec(&vm, p, k, NULL, ALL, 1);
    for (unsigned i = 0; i < UAM_GFX_MAX_OUTPUTS; i++)
        for (unsigned c = 0; c < 4; c++)
            memcpy(&outputs[i][c], &vm.out[i][c][0], sizeof(float));
    return (vm.killed & 1 ? UAM_GFX_RUN_KILLED : 0) | (vm.stopped ? UAM_GFX_RUN_STOPPED : 0);
}
