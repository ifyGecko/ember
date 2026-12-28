/*
 * output.c - What becomes of a shaded pixel in the 3D library (uam/gfx.h): the alpha test, the
 * stencil and depth tests, blending, and the write to each colour target. docs/gfx.md, "The
 * pixel's way to memory", defines it to the bit; a change here is a change there and of the
 * golden frames. Arithmetic: gfx_int.h's rules.
 *
 * raster.c calls these in the order of the steps: uam_gfxi_alpha, uam_gfxi_tests,
 * uam_gfxi_output, each only for a pixel the one before let through.
 */
#include "gfx_int.h"

/* ---- tests ---------------------------------------------------------------------------------- */

static bool passes(unsigned func, uint32_t v, uint32_t stored)
{
    switch (func) {
    case UAM_GFX_NEVER:    return false;
    case UAM_GFX_LESS:     return v < stored;
    case UAM_GFX_EQUAL:    return v == stored;
    case UAM_GFX_LEQUAL:   return v <= stored;
    case UAM_GFX_GREATER:  return v > stored;
    case UAM_GFX_NOTEQUAL: return v != stored;
    case UAM_GFX_GEQUAL:   return v >= stored;
    default:               return true;
    }
}

bool uam_gfxi_alpha(const uam_gfx_state *s, float a)
{
    const float ref = s->alpha_test.ref;
    if (!s->alpha_test.test)
        return true;
    switch (s->alpha_test.func) {       /* a NaN: NOTEQUAL and ALWAYS only */
    case UAM_GFX_NEVER:    return false;
    case UAM_GFX_LESS:     return a < ref;
    case UAM_GFX_EQUAL:    return a == ref;
    case UAM_GFX_LEQUAL:   return a <= ref;
    case UAM_GFX_GREATER:  return a > ref;
    case UAM_GFX_NOTEQUAL: return a != ref;
    case UAM_GFX_GEQUAL:   return a >= ref;
    default:               return true;
    }
}

/* What an operation makes of the stored stencil value. */
static uint32_t stencil_op(unsigned op, uint32_t v, uint32_t ref)
{
    switch (op) {
    case UAM_GFX_STENCIL_ZERO:      return 0;
    case UAM_GFX_STENCIL_REPLACE:   return ref;
    case UAM_GFX_STENCIL_INCR:      return v < 255 ? v + 1 : 255;
    case UAM_GFX_STENCIL_DECR:      return v ? v - 1 : 0;
    case UAM_GFX_STENCIL_INVERT:    return v ^ 255;
    case UAM_GFX_STENCIL_INCR_WRAP: return (v + 1) & 255;
    case UAM_GFX_STENCIL_DECR_WRAP: return (v - 1) & 255;
    default:                        return v;       /* KEEP */
    }
}

bool uam_gfxi_tests(uam_gfx *g, bool front, float z, unsigned tx, unsigned ty)
{
    const uam_gfx_depth *t = &g->s->depth_test;
    const uam_gfx_surface *s = g->depth.s;
    const uam_gfx_stencil *k = NULL;
    if (s && s->format == UAM_GFX_D24S8 && g->s->stencil_test)
        k = &g->s->stencil[g->s->stencil_test == UAM_GFX_STENCIL_TWO_SIDED && !front];
    if (!s || !(t->test || k))
        return true;

    uint8_t *px = uam_gfxi_tile_px(g, &g->depth, tx, ty);
    const uint32_t word = uam_gfxi_get(px, g->depth.bpp, s->endian);
    const unsigned shift = s->format == UAM_GFX_D24S8 ? 8 : 0;
    uint32_t next = word;
    bool stored = false;
    bool pass = !k || passes(k->func, k->ref & k->mask, word & k->mask);
    unsigned op = k && !pass ? k->fail : 0;
    if (pass) {
        if (t->test) {
            const uint32_t value = uam_gfxi_depth_from(z, s->format);
            pass = passes(t->func, value, word >> shift);
            if (pass && t->write) {
                next = value << shift | (word & ((UINT32_C(1) << shift) - 1));
                stored = true;
            }
        }
        if (k)
            op = pass ? k->zpass : k->zfail;
    }
    if (k) {
        const uint32_t change = ~(uint32_t)k->keep & 255;
        next = (next & ~change) | (stencil_op(op, word & 255, k->ref) & change);
    }
    if (stored || next != word) {
        uam_gfxi_put(px, g->depth.bpp, s->endian, next);
        uam_gfxi_tile_dirty(&g->depth, tx, ty);
    }
    return pass;
}

/* ---- blending ---------------------------------------------------------------------------------- */

/* The factors come in pairs, x and 1 - x; x is the even one. A colour factor is the component's
 * own, so for alpha it is the alpha one. */
#define PAIR(f) ((f) & ~1u)

static uint32_t factor8(unsigned f, unsigned i, const uint32_t s[4], const uint32_t d[4],
                        const uint32_t c[4])
{
    uint32_t v;
    switch (PAIR(f)) {
    case UAM_GFX_BLEND_SRC_COLOR:   v = s[i]; break;
    case UAM_GFX_BLEND_SRC_ALPHA:   v = s[3]; break;
    case UAM_GFX_BLEND_DST_COLOR:   v = d[i]; break;
    case UAM_GFX_BLEND_DST_ALPHA:   v = d[3]; break;
    case UAM_GFX_BLEND_CONST_COLOR: v = c[i]; break;
    case UAM_GFX_BLEND_CONST_ALPHA: v = c[3]; break;
    case UAM_GFX_BLEND_SRC_ALPHA_SAT:
        return i == 3 ? 255 : s[3] < 255 - d[3] ? s[3] : 255 - d[3];
    default:                        v = 0; break;       /* ZERO */
    }
    return f & 1 ? 255 - v : v;
}

/* Integers of 0..255: exact up to the one rounding at the end. */
static uint32_t blend8(const uam_gfx_blend *b, unsigned i, const uint32_t s[4], const uint32_t d[4],
                       const uint32_t c[4])
{
    const unsigned op = i < 3 ? b->op_rgb : b->op_a;
    if (op == UAM_GFX_BLEND_MIN)
        return s[i] < d[i] ? s[i] : d[i];
    if (op == UAM_GFX_BLEND_MAX)
        return s[i] > d[i] ? s[i] : d[i];
    const int32_t x = (int32_t)(s[i] * factor8(i < 3 ? b->src_rgb : b->src_a, i, s, d, c));
    const int32_t y = (int32_t)(d[i] * factor8(i < 3 ? b->dst_rgb : b->dst_a, i, s, d, c));
    const int32_t v = op == UAM_GFX_BLEND_SUB ? x - y : op == UAM_GFX_BLEND_RSUB ? y - x : x + y;
    if (v <= 0)
        return 0;
    return v >= 255 * 255 ? 255 : (uint32_t)(v + 127) / 255;    /* 255 is odd: there is no tie */
}

/* A factor times its value; ZERO leaves the term out, whatever the value is. */
static float termf(unsigned f, unsigned i, float value, const float s[4], const float d[4],
                   const float c[4])
{
    float v;
    switch (PAIR(f)) {
    case UAM_GFX_BLEND_SRC_COLOR:   v = s[i]; break;
    case UAM_GFX_BLEND_SRC_ALPHA:   v = s[3]; break;
    case UAM_GFX_BLEND_DST_COLOR:   v = d[i]; break;
    case UAM_GFX_BLEND_DST_ALPHA:   v = d[3]; break;
    case UAM_GFX_BLEND_CONST_COLOR: v = c[i]; break;
    case UAM_GFX_BLEND_CONST_ALPHA: v = c[3]; break;
    case UAM_GFX_BLEND_SRC_ALPHA_SAT: {
        const float rest = 1.0f - d[3];
        return value * (i == 3 ? 1.0f : s[3] < rest || rest != rest ? s[3] : rest);
    }
    default:                        return f & 1 ? value : 0.0f;    /* ONE, ZERO */
    }
    return value * (f & 1 ? 1.0f - v : v);
}

static float blendf(const uam_gfx_blend *b, unsigned i, const float s[4], const float d[4])
{
    const unsigned op = i < 3 ? b->op_rgb : b->op_a;
    if (op == UAM_GFX_BLEND_MIN)
        return s[i] < d[i] || d[i] != d[i] ? s[i] : d[i];
    if (op == UAM_GFX_BLEND_MAX)
        return s[i] > d[i] || d[i] != d[i] ? s[i] : d[i];
    const float x = termf(i < 3 ? b->src_rgb : b->src_a, i, s[i], s, d, b->constant);
    const float y = termf(i < 3 ? b->dst_rgb : b->dst_a, i, d[i], s, d, b->constant);
    return op == UAM_GFX_BLEND_SUB ? x - y : op == UAM_GFX_BLEND_RSUB ? y - x : x + y;
}

/* ---- the colour targets -------------------------------------------------------------------------- */

/* Where R, G, B, A are in a word of A8R8G8B8. */
static const uint8_t shifts[4] = { 16, 8, 0, 24 };

void uam_gfxi_keep_bytes(const uam_gfx_surface *s, unsigned keep, uint8_t *px)
{
    uint32_t word = 0;
    for (unsigned i = 0; i < 4; i++) {
        const bool k = keep >> i & 1;
        if (s->format == UAM_GFX_RGBA32F)
            uam_gfxi_put(px + 4 * i, 4, s->endian, k ? UINT32_MAX : 0);
        else
            word |= k ? UINT32_C(255) << shifts[i] : 0;
    }
    if (s->format != UAM_GFX_RGBA32F)
        uam_gfxi_put(px, 4, s->endian, word);
}

void uam_gfxi_output(uam_gfx *g, const float rgba[UAM_GFX_MAX_COLOR][4], unsigned tx, unsigned ty)
{
    const uam_gfx_blend *b = &g->s->blend;
    for (unsigned n = 0; n < g->s->ncolor; n++) {
        const unsigned keep = g->s->color_keep[n];
        const bool blend = b->on >> n & 1;
        const float *src = rgba[n];
        uam_gfxi_tile *t = &g->color[n];
        const unsigned endian = t->s->endian;
        if (keep == 15)
            continue;
        uint8_t *px = uam_gfxi_tile_px(g, t, tx, ty);
        uam_gfxi_tile_dirty(t, tx, ty);
        if (!blend && !keep) {
            uam_gfxi_encode(t->s, src, px);
        } else if (t->s->format == UAM_GFX_RGBA32F) {
            float d[4];
            for (unsigned i = 0; i < 4; i++)
                d[i] = uam_gfxi_float(uam_gfxi_get(px + 4 * i, 4, endian));
            for (unsigned i = 0; i < 4; i++)
                if (!(keep >> i & 1))
                    uam_gfxi_put(px + 4 * i, 4, endian,
                                 uam_gfxi_store_bits(blend ? blendf(b, i, src, d) : src[i]));
        } else {
            uint32_t word = uam_gfxi_get(px, 4, endian), s[4], d[4], c[4];
            for (unsigned i = 0; i < 4; i++) {
                s[i] = uam_gfxi_unorm(src[i], 8);
                d[i] = word >> shifts[i] & 255;
                c[i] = uam_gfxi_unorm(b->constant[i], 8);
            }
            for (unsigned i = 0; i < 4; i++)
                if (!(keep >> i & 1))
                    word = (word & ~(UINT32_C(255) << shifts[i])) |
                           (blend ? blend8(b, i, s, d, c) : s[i]) << shifts[i];
            uam_gfxi_put(px, 4, endian, word);
        }
    }
}

/* ---- checks ---------------------------------------------------------------------------------------- */

static bool is_finite(float v) { return v - v == 0.0f; }

bool uam_gfxi_output_ok(const uam_gfx_state *s)
{
    const uam_gfx_blend *b = &s->blend;
    for (unsigned i = 0; i < 2; i++) {
        const uam_gfx_stencil *k = &s->stencil[i];
        if (k->func > UAM_GFX_ALWAYS || k->fail > UAM_GFX_STENCIL_DECR_WRAP ||
            k->zfail > UAM_GFX_STENCIL_DECR_WRAP || k->zpass > UAM_GFX_STENCIL_DECR_WRAP)
            return false;
    }
    for (unsigned i = 0; i < UAM_GFX_MAX_COLOR; i++)
        if (s->color_keep[i] > 15)
            return false;
    return s->stencil_test <= UAM_GFX_STENCIL_TWO_SIDED && s->alpha_test.test <= 1 &&
           s->alpha_test.func <= UAM_GFX_ALWAYS && b->on < 1u << UAM_GFX_MAX_COLOR &&
           b->op_rgb <= UAM_GFX_BLEND_MAX && b->op_a <= UAM_GFX_BLEND_MAX &&
           b->src_rgb <= UAM_GFX_BLEND_SRC_ALPHA_SAT && b->dst_rgb <= UAM_GFX_BLEND_SRC_ALPHA_SAT &&
           b->src_a <= UAM_GFX_BLEND_SRC_ALPHA_SAT && b->dst_a <= UAM_GFX_BLEND_SRC_ALPHA_SAT &&
           is_finite(s->depth_offset.slope) && is_finite(s->depth_offset.steps);
}
