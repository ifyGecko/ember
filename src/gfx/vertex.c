/*
 * vertex.c - The vertex stage of the 3D library (uam/gfx.h): a vertex's inputs, from streams
 * in the device's memory or from the caller, and the vertex program, or the fixed stage; the index
 * buffer that says which vertex is next.
 * Arithmetic: gfx_int.h's rules.
 */
#include "gfx_int.h"

/* ---- streams ----------------------------------------------------------------------------- */

/* Bytes of an element's word; 0: not a type. */
static unsigned word_size(unsigned type)
{
    switch (type) {
    case UAM_GFX_V_F32: case UAM_GFX_V_SNORM_10_11_11:                 return 4;
    case UAM_GFX_V_F16: case UAM_GFX_V_SNORM16: case UAM_GFX_V_SINT16: return 2;
    case UAM_GFX_V_UNORM8: case UAM_GFX_V_UINT8:                       return 1;
    default:                                                           return 0;
    }
}

bool uam_gfxi_stream_ok(const uam_gfx_stream *t)
{
    if (t->type == UAM_GFX_V_NONE)
        return true;
    if (!word_size(t->type) || (t->endian != UAM_ACC_LE && t->endian != UAM_ACC_BE))
        return false;
    return t->type == UAM_GFX_V_SNORM_10_11_11 ? t->ncomp == 3 : t->ncomp >= 1 && t->ncomp <= 4;
}

size_t uam_gfxi_element_size(const uam_gfx_stream *t)
{
    return word_size(t->type) * (t->type == UAM_GFX_V_SNORM_10_11_11 ? (size_t)1 : t->ncomp);
}

/* The low `bits` bits of a word as a signed number. */
static int32_t signed_of(uint32_t v, unsigned bits)
{
    const uint32_t sign = UINT32_C(1) << (bits - 1);
    v &= (sign << 1) - 1;
    return (int32_t)(v ^ sign) - (int32_t)sign;
}

static float snorm(uint32_t v, unsigned bits)
{
    const float f = (float)signed_of(v, bits) / (float)((INT32_C(1) << (bits - 1)) - 1);
    return f > -1.0f ? f : -1.0f;
}

static float component(uint32_t v, unsigned type)
{
    switch (type) {
    case UAM_GFX_V_F32:     return uam_gfxi_float(v);
    case UAM_GFX_V_F16:     return uam_gfxi_from_half(v);
    case UAM_GFX_V_SNORM16: return snorm(v, 16);
    case UAM_GFX_V_SINT16:  return (float)signed_of(v, 16);
    case UAM_GFX_V_UNORM8:  return (float)(int32_t)v / 255.0f;
    default:                return (float)(int32_t)v;
    }
}

/* Element of vertex n; `in` holds 0, 0, 0, 1. A read that fails gives zeros. */
static void fetch(uam_gfx *g, const uam_gfx_stream *t, uint32_t n, float in[4])
{
    const uint32_t element = t->divisor ? g->d->instance / t->divisor : g->d->first + n;
    const bool packed = t->type == UAM_GFX_V_SNORM_10_11_11;
    const unsigned size = word_size(t->type);
    uint8_t buf[16];
    uam_gfxi_read_mem(g, t->addr + (uint64_t)element * t->stride, buf, uam_gfxi_element_size(t));
    if (packed) {
        const uint32_t v = uam_gfxi_get(buf, 4, t->endian);
        in[0] = snorm(v, 11);
        in[1] = snorm(v >> 11, 11);
        in[2] = snorm(v >> 22, 10);
        return;
    }
    for (unsigned c = 0; c < t->ncomp; c++) {
        const float v = component(uam_gfxi_get(buf + c * size, size, t->endian), t->type);
        memcpy(&in[c], &v, sizeof v);
    }
}

/* ---- indices --------------------------------------------------------------------------------- */

bool uam_gfxi_indices_ok(const uam_gfx_indices *x)
{
    return x->type == UAM_GFX_INDEX_NONE ||
           (x->type <= UAM_GFX_INDEX_U32 && (x->endian == UAM_ACC_LE || x->endian == UAM_ACC_BE));
}

/* Read n indices from the draw's index `from` on. If the read fails, one by one: one that
 * cannot be read is 0, and only that one. */
static void load_indices(uam_gfx *g, uint32_t from, uint32_t n)
{
    const uam_gfx_indices *x = &g->d->index;
    const unsigned size = x->type == UAM_GFX_INDEX_U16 ? 2 : 4;
    uint8_t buf[UAM_GFXI_INDICES * 4];
    const uint64_t at = x->addr + (uint64_t)from * size;
    if (at > UINT64_MAX - n * size || !g->mem.read(g->mem.ctx, at, buf, (size_t)n * size))
        for (uint32_t i = 0; i < n; i++)
            uam_gfxi_read_mem(g, at + i * size, buf + i * size, size);
    for (uint32_t i = 0; i < n; i++)
        g->index[i] = uam_gfxi_get(buf + i * size, size, x->endian);
}

uint32_t uam_gfxi_next_index(uam_gfx *g, uint32_t left)
{
    const uint32_t i = g->ntaken++, k = i % UAM_GFXI_INDICES;
    if (g->d->index.type == UAM_GFX_INDEX_NONE)
        return i;
    if (!k)
        load_indices(g, i, left < UAM_GFXI_INDICES ? left : UAM_GFXI_INDICES);
    return g->index[k];
}

/* ---- the stage ------------------------------------------------------------------------------- */

bool uam_gfxi_has_input(const uam_gfx_state *s, const uam_gfx_draw_info *d, unsigned i)
{
    return i < UAM_GFX_MAX_INPUTS && (s->stream[i].type || i < d->ninputs || d->fixed);
}

static void input(uam_gfx *g, uint32_t n, unsigned i, float in[4])
{
    const uam_gfx_draw_info *d = g->d;
    static const float none[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    memcpy(in, none, sizeof none);
    if (i >= UAM_GFX_MAX_INPUTS)
        return;
    if (g->s->stream[i].type)
        fetch(g, &g->s->stream[i], n, in);
    else if (i < d->ninputs)
        memcpy(in, d->inputs + ((size_t)n * d->ninputs + i) * 4, sizeof none);
    else if (d->fixed)
        memcpy(in, d->fixed + (size_t)i * 4, sizeof none);
}

void uam_gfxi_vertex(uam_gfx *g, uint32_t n, uam_gfxi_corner *v)
{
    if (!g->vp) {
        input(g, n, 0, v->p);
        for (unsigned i = 0; i < g->nattr; i++)
            input(g, n, i + 1, v->a[i]);
        return;
    }
    uam_gfxi_vm *vm = &g->vm;
    for (unsigned i = 0; i < UAM_GFX_MAX_INPUTS; i++) {
        float in[4];
        if (!(g->vp->inputs >> i & 1))
            continue;
        input(g, n, i, in);
        for (unsigned c = 0; c < 4; c++)
            for (unsigned p = 0; p < 4; p++)
                memcpy(&vm->in[i][c][p], &in[c], sizeof(float));
    }
    uam_gfxi_exec(vm, g->vp, g->k, NULL, 1, 1);       /* no textures in this stage yet */
    g->counts.stopped += vm->stopped;
    for (unsigned c = 0; c < 4; c++) {
        memcpy(&v->p[c], &vm->out[UAM_GFX_OUT_POSITION][c][0], sizeof(float));
        for (unsigned i = 0; i < g->nattr; i++)
            memcpy(&v->a[i][c], &vm->out[UAM_GFX_OUT_ATTR(i)][c][0], sizeof(float));
    }
}
