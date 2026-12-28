/*
 * tex.c - Textures of the 3D library (uam/gfx.h, uam_gfx_texture): what the texture operations
 * of a fragment program give. docs/gfx.md, "Textures", defines it to the bit; a change here is
 * a change there and of the golden frames. Arithmetic: gfx_int.h's rules.
 *
 * One pixel's sample goes through four steps:
 *
 *   place    the coordinates on the image, on a cube's face; with their differences across
 *            the block (where a level is asked for)
 *   level    a level of detail in 1/256, which picks the filter, one or two levels and
 *            their weights
 *   texels   along each axis one or two indices, wrapped, and a weight in 1/256
 *   mix      weights are integers that add up to 2^24. Texels of integers are summed as
 *            integers and divided once, so a filter over equal texels gives just that texel;
 *            floats are summed in a fixed order
 *
 * A texel of weight 0 is not read. Texels come through a small cache of the draw's: pieces of
 * a row, decoded, never carried over to the next draw.
 */
#include "gfx_int.h"

/* ---- formats -------------------------------------------------------------------------------- */

/* Where R, G, B, A are. Integers: `bits` bits from `shift` up of the pixel's word; no bits: the
 * component is not there. Floats: component i is word i, for i < nfloat. */
typedef struct codec {
    uint8_t nfloat;                             /* 0: integers */
    struct { uint8_t shift, bits; } c[4];
} codec;

static const codec codecs[] = {
    [UAM_GFX_A8R8G8B8] = { 0, { { 16, 8 }, { 8, 8 }, { 0, 8 }, { 24, 8 } } },
    [UAM_GFX_A8B8G8R8] = { 0, { { 0, 8 }, { 8, 8 }, { 16, 8 }, { 24, 8 } } },
    [UAM_GFX_R8G8B8A8] = { 0, { { 24, 8 }, { 16, 8 }, { 8, 8 }, { 0, 8 } } },
    [UAM_GFX_B8G8R8A8] = { 0, { { 8, 8 }, { 16, 8 }, { 24, 8 }, { 0, 8 } } },
    [UAM_GFX_R5G6B5]   = { 0, { { 11, 5 }, { 5, 6 }, { 0, 5 }, { 0, 0 } } },
    [UAM_GFX_A1R5G5B5] = { 0, { { 10, 5 }, { 5, 5 }, { 0, 5 }, { 15, 1 } } },
    [UAM_GFX_R5G5B5A1] = { 0, { { 11, 5 }, { 6, 5 }, { 1, 5 }, { 0, 1 } } },
    [UAM_GFX_A4R4G4B4] = { 0, { { 8, 4 }, { 4, 4 }, { 0, 4 }, { 12, 4 } } },
    [UAM_GFX_L8]       = { 0, { { 0, 8 }, { 0, 8 }, { 0, 8 }, { 0, 0 } } },
    [UAM_GFX_A8]       = { 0, { { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 8 } } },
    [UAM_GFX_A8L8]     = { 0, { { 0, 8 }, { 0, 8 }, { 0, 8 }, { 8, 8 } } },
    [UAM_GFX_L16]      = { 0, { { 0, 16 }, { 0, 16 }, { 0, 16 }, { 0, 0 } } },
    [UAM_GFX_R8]       = { 0, { { 0, 8 }, { 0, 0 }, { 0, 0 }, { 0, 0 } } },
    [UAM_GFX_G8R8]     = { 0, { { 0, 8 }, { 8, 8 }, { 0, 0 }, { 0, 0 } } },
    [UAM_GFX_G16R16]   = { 0, { { 0, 16 }, { 16, 16 }, { 0, 0 }, { 0, 0 } } },
    [UAM_GFX_R16F]     = { 1, { { 0, 0 } } },
    [UAM_GFX_RG16F]    = { 2, { { 0, 0 } } },
    [UAM_GFX_RGBA16F]  = { 4, { { 0, 0 } } },
    [UAM_GFX_R32F]     = { 1, { { 0, 0 } } },
    [UAM_GFX_RGBA32F]  = { 4, { { 0, 0 } } },
};

/* What a component that is not there counts as, a texel's own way: 0, and 1 for A. */
static uint32_t absent(const codec *k, unsigned i)
{
    return i < 3 ? 0 : k->nfloat ? uam_gfxi_bits(1.0f) : 1;
}

/* A pixel's `size` bytes as R, G, B, A: the integers as they are, or a float's bits. */
static void decode(const codec *k, unsigned size, unsigned endian, const uint8_t *px, uint32_t c[4])
{
    if (k->nfloat) {
        const unsigned n = size / k->nfloat;
        for (unsigned i = 0; i < 4; i++) {
            const uint32_t v = i < k->nfloat ? uam_gfxi_get(px + i * n, n, endian) : 0;
            c[i] = i >= k->nfloat ? absent(k, i) : n == 4 ? v : uam_gfxi_bits(uam_gfxi_from_half(v));
        }
        return;
    }
    const uint32_t v = uam_gfxi_get(px, size, endian);
    for (unsigned i = 0; i < 4; i++)
        c[i] = k->c[i].bits ? v >> k->c[i].shift & ((UINT32_C(1) << k->c[i].bits) - 1) : absent(k, i);
}

/* The border's colour as a texel of the format. */
static void border(const codec *k, const float rgba[4], uint32_t c[4])
{
    for (unsigned i = 0; i < 4; i++)
        c[i] = k->nfloat ? i < k->nfloat ? uam_gfxi_bits(rgba[i]) : absent(k, i)
             : k->c[i].bits ? uam_gfxi_unorm(rgba[i], k->c[i].bits) : absent(k, i);
}

/* ---- the image in memory --------------------------------------------------------------------- */

static unsigned side(unsigned n, unsigned level)
{
    n >>= level;
    return n ? n : 1;
}

/* The last level: that of one texel, or the one `levels` ends at. */
static unsigned last_level(const uam_gfx_texture *t)
{
    const unsigned most = t->w > t->h ? t->w : t->h;
    unsigned n = 0;
    while (most >> (n + 1) && n + 1 < t->levels)
        n++;
    return n;
}

/* Bytes from an image's first texel to the first of its level. */
static uint64_t level_offset(const uam_gfx_texture *t, unsigned level)
{
    uint64_t rows = 0;
    for (unsigned i = 0; i < level; i++)
        rows += side(t->h, i);
    return rows * t->pitch;
}

bool uam_gfxi_texture_ok(const uam_gfx_texture *t)
{
    if (t->format == UAM_GFX_NONE)
        return true;
    const uint64_t size = uam_gfxi_is_depth(t->format) ? 0 : uam_gfx_format_size(t->format);
    const uint64_t row = t->w * size;
    if (!row || !t->h || t->w > UAM_GFX_MAX_DIM || t->h > UAM_GFX_MAX_DIM || t->pitch < row)
        return false;
    if (t->layout != UAM_GFX_LINEAR || (t->endian != UAM_ACC_LE && t->endian != UAM_ACC_BE))
        return false;
    if (t->shape == UAM_GFX_TEX_1D ? t->h != 1 : t->shape == UAM_GFX_TEX_CUBE ? t->w != t->h
                                                                  : t->shape != UAM_GFX_TEX_2D)
        return false;
    if (t->wrap_s > UAM_GFX_WRAP_BORDER || t->wrap_t > UAM_GFX_WRAP_BORDER ||
        t->mag > UAM_GFX_FILTER_LINEAR || t->min > UAM_GFX_FILTER_LINEAR ||
        t->mip > UAM_GFX_MIP_LINEAR || t->lod_clamp > 1)
        return false;
    for (unsigned i = 0; i < 4; i++)
        if (t->remap[i] > UAM_GFX_REMAP_ONE)
            return false;
    /* no sum here comes near 2^64: a pitch is below 2^32 and all levels have below 2^16 rows */
    const unsigned last = last_level(t);
    const uint64_t extent = (t->shape == UAM_GFX_TEX_CUBE ? 5 * (uint64_t)t->face_pitch : 0) +
                            level_offset(t, last) + (side(t->h, last) - 1) * (uint64_t)t->pitch +
                            side(t->w, last) * size;
    return t->addr <= UINT64_MAX - (extent - 1);
}

void uam_gfxi_tex_begin(uam_gfx *g)
{
    bool any = false;
    for (unsigned i = 0; i < UAM_GFX_MAX_UNITS; i++)
        any |= g->s->tex[i].format != UAM_GFX_NONE;
    if (any)
        for (unsigned i = 0; i < UAM_GFXI_LINES; i++)
            g->lines[i].valid = false;
}

/* One sample's texture. */
typedef struct source {
    uam_gfx *g;
    const uam_gfx_texture *t;
    const codec *k;
    unsigned size;          /* bytes a texel */
    unsigned unit, face;
} source;

static uint64_t address(const source *u, unsigned level, unsigned x, unsigned y)
{
    return u->t->addr + (uint64_t)u->face * u->t->face_pitch + level_offset(u->t, level) +
           (uint64_t)y * u->t->pitch + (uint64_t)x * u->size;
}

/* Read the texels of a line from memory. One that cannot be read is zeros, and only that one. */
static void load(const source *u, uam_gfxi_line *l, unsigned level)
{
    const uam_gfx_texture *t = u->t;
    const uam_gfx_mem *m = &u->g->mem;
    const unsigned x = l->x * UAM_GFXI_LINE, size = u->size, w = side(t->w, level);
    const unsigned n = w - x < UAM_GFXI_LINE ? w - x : UAM_GFXI_LINE;
    const uint64_t addr = address(u, level, x, l->y);
    uint8_t px[UAM_GFXI_LINE * UAM_GFXI_MAX_PX];
    l->bad = 0;
    if (!m->read(m->ctx, addr, px, (size_t)n * size))
        for (unsigned i = 0; i < n; i++)
            if (!m->read(m->ctx, addr + (uint64_t)i * size, px + i * size, size)) {
                memset(px + i * size, 0, size);
                l->bad |= UINT32_C(1) << i;
            }
    for (unsigned i = 0; i < n; i++)
        decode(u->k, size, t->endian, px + i * size, l->c[i]);
}

/* Texel (x, y) of a level; x and y are on it. A failed access counts when its texel is asked
 * for, not when it was only near one. */
static const uint32_t *texel(const source *u, unsigned level, unsigned x, unsigned y)
{
    const unsigned part = x / UAM_GFXI_LINE, i = x % UAM_GFXI_LINE;
    uam_gfxi_line *l = &u->g->lines[(part + y * 37 + level * 101 + u->face * 59 + u->unit * 211) %
                                    UAM_GFXI_LINES];
    if (!l->valid || l->x != part || l->y != y || l->level != level || l->face != u->face ||
        l->unit != u->unit) {
        l->valid = true;
        l->x = (uint16_t)part;
        l->y = (uint16_t)y;
        l->level = (uint8_t)level;
        l->face = (uint8_t)u->face;
        l->unit = (uint8_t)u->unit;
        load(u, l, level);
    }
    if (l->bad >> i & 1) {
        l->bad &= ~(UINT32_C(1) << i);
        if (!u->g->counts.faults++)
            u->g->counts.fault_addr = address(u, level, x, y);
    }
    return l->c[i];
}

/* ---- mixing texels ------------------------------------------------------------------------------ */

typedef struct mix {
    bool    any;            /* floats: a texel is in it */
    int64_t n[4];           /* integers: the sum of texel * weight, below 2^40 */
    float   f[4];
} mix;

/* Add a texel; the weights of a sample add up to 2^24. */
static void add(mix *m, const codec *k, const uint32_t c[4], unsigned weight)
{
    if (k->nfloat) {
        const float w = (float)(int32_t)weight * 0x1p-24f;
        for (unsigned i = 0; i < 4; i++) {
            const float v = uam_gfxi_float(c[i]) * w;
            m->f[i] = m->any ? m->f[i] + v : v;
        }
        m->any = true;
        return;
    }
    for (unsigned i = 0; i < 4; i++)
        m->n[i] += (int64_t)c[i] * weight;
}

/* The texels an axis takes: index 0 with 256 - f, index 1 with f; below 0: the border. */
typedef struct axis { int32_t i[2]; unsigned f; } axis;

static int32_t wrapped(int32_t i, int32_t n, unsigned wrap)
{
    switch (wrap) {
    case UAM_GFX_WRAP_REPEAT:
        i %= n;
        return i < 0 ? i + n : i;
    case UAM_GFX_WRAP_MIRROR:
        i %= 2 * n;
        i = i < 0 ? i + 2 * n : i;
        return i < n ? i : 2 * n - 1 - i;
    case UAM_GFX_WRAP_CLAMP:
        return i < 0 ? 0 : i < n ? i : n - 1;
    default:
        return i < n ? i : -1;
    }
}

/* Coordinate s on an axis of n texels. */
static axis on_axis(float s, unsigned n, unsigned wrap, bool linear)
{
    /* whole turns off first, while the coordinate still has all its bits */
    if (wrap == UAM_GFX_WRAP_REPEAT) {
        s = s - uam_gfxi_floor(s);
        s = s == 1.0f ? 0x1.fffffep-1f : s;     /* a tiny negative value, rounded up */
    } else if (wrap == UAM_GFX_WRAP_MIRROR) {
        s = s - 2.0f * uam_gfxi_floor(s * 0.5f);
    }
    float u = s * (float)(int32_t)n;
    u = u != u ? 0.0f : u > -0x1p16f ? u : -0x1p16f;
    u = u < 0x1p16f ? u : 0x1p16f;
    axis a = { .f = 0 };
    if (linear) {
        const int32_t v = (int32_t)uam_gfxi_floor(u * 256.0f + 0.5f) - 128;
        a.f = (unsigned)v & 255;
        a.i[0] = (v - (int32_t)a.f) / 256;
    } else {
        a.i[0] = (int32_t)uam_gfxi_floor(u);
    }
    a.i[1] = wrapped(a.i[0] + 1, (int32_t)n, wrap);
    a.i[0] = wrapped(a.i[0], (int32_t)n, wrap);
    return a;
}

/* What a level gives at (s, t), with `share` of 256 of the sample. */
static void add_level(const source *u, mix *m, float s, float t, unsigned level, bool linear,
                      unsigned share)
{
    const uam_gfx_texture *x = u->t;
    const bool cube = x->shape == UAM_GFX_TEX_CUBE;
    const axis h = on_axis(s, side(x->w, level), cube ? UAM_GFX_WRAP_CLAMP : x->wrap_s, linear);
    axis v = { .f = 0 };
    if (x->shape != UAM_GFX_TEX_1D)
        v = on_axis(t, side(x->h, level), cube ? UAM_GFX_WRAP_CLAMP : x->wrap_t, linear);
    for (unsigned j = 0; j < 2; j++)
        for (unsigned i = 0; i < 2; i++) {
            const unsigned w = (i ? h.f : 256 - h.f) * (j ? v.f : 256 - v.f) * share;
            uint32_t edge[4];
            if (!w)
                continue;
            if (h.i[i] < 0 || v.i[j] < 0) {
                border(u->k, x->border, edge);
                add(m, u->k, edge, w);
            } else {
                add(m, u->k, texel(u, level, (unsigned)h.i[i], (unsigned)v.i[j]), w);
            }
        }
}

/* ---- the level ------------------------------------------------------------------------------------ */

/* A level of detail in 1/256, to nearest, a tie up, within -64 .. 64; a NaN is 0. */
static int32_t lod_of(float v)
{
    if (v != v)
        return 0;
    v = v > -64.0f ? v : -64.0f;
    v = v < 64.0f ? v : 64.0f;
    return (int32_t)uam_gfxi_floor(v * 256.0f + 0.5f);
}

/* Coordinates, and their differences to the pixel beside and the one below, in units of the
 * whole image. */
typedef struct spot { float s, t, dx[2], dy[2]; } spot;

/* log2 of how many texels of level 0 a pixel steps over, the larger of its two steps. */
static float footprint(const uam_gfx_texture *t, const spot *at)
{
    const float w = (float)t->w, h = (float)t->h;
    const float ux = at->dx[0] * w, vx = at->dx[1] * h, uy = at->dy[0] * w, vy = at->dy[1] * h;
    const float x = ux * ux + vx * vx, y = uy * uy + vy * vy;
    return uam_gfxi_lg2(x > y || y != y ? x : y) * 0.5f;
}

/* ---- a cube's faces ---------------------------------------------------------------------------------- */

/* The face the direction v goes through, 0 to 5 for +x -x +y -y +z -z, and the place on it. */
static unsigned on_face(const float v[3], const float dx[3], const float dy[3], spot *at)
{
    /* the axis that s and t go along, and whether against it; a side face's t goes against y */
    static const struct { uint8_t s, t; bool minus_s, minus_t; } dir[6] = {
        { 2, 1, true, true }, { 2, 1, false, true }, { 0, 2, false, false },
        { 0, 2, false, true }, { 0, 1, false, true }, { 0, 1, true, true },
    };
    const float ax = v[0] < 0.0f ? -v[0] : v[0], ay = v[1] < 0.0f ? -v[1] : v[1];
    const float az = v[2] < 0.0f ? -v[2] : v[2];
    const unsigned major = ax >= ay && ax >= az ? 0 : ay >= az ? 1 : 2;
    const bool minus = v[major] < 0.0f;
    const unsigned face = 2 * major + minus;
    const float len = minus ? -v[major] : v[major];
    const float lx = minus ? -dx[major] : dx[major], ly = minus ? -dy[major] : dy[major];
    float *const out[2] = { &at->s, &at->t };
    for (unsigned i = 0; i < 2; i++) {
        const unsigned k = i ? dir[face].t : dir[face].s;
        const bool turn = i ? dir[face].minus_t : dir[face].minus_s;
        const float c = turn ? -v[k] : v[k];
        const float cx = turn ? -dx[k] : dx[k], cy = turn ? -dy[k] : dy[k];
        const float q = c / len;
        *out[i] = (q + 1.0f) * 0.5f;
        /* of the quotient, by the rule for one: the pixel beside may be on another face */
        at->dx[i] = (cx - q * lx) / len * 0.5f;
        at->dy[i] = (cy - q * ly) / len * 0.5f;
    }
    return face;
}

/* ---- a sample ------------------------------------------------------------------------------------------- */

/* The sample at `at` with level of detail lod, before the remap. */
static void sample(const source *u, const spot *at, int32_t lod, float rgba[4])
{
    const uam_gfx_texture *t = u->t;
    const codec *k = u->k;
    const int32_t last = (int32_t)last_level(t);
    mix m = { .any = false };
    if (t->lod_clamp) {
        const int32_t lo = lod_of(t->lod_min), hi = lod_of(t->lod_max);
        lod = lod > lo ? lod : lo;
        lod = lod < hi ? lod : hi;
    }
    const bool linear = (lod > 0 ? t->min : t->mag) == UAM_GFX_FILTER_LINEAR;
    int32_t level = 0;
    unsigned next = 0;          /* the next level's part of 256 */
    if (lod > 0 && t->mip == UAM_GFX_MIP_NEAREST) {
        level = (lod + 128) / 256;
    } else if (lod > 0 && t->mip == UAM_GFX_MIP_LINEAR) {
        level = lod / 256;
        next = (unsigned)lod % 256;
    }
    if (level >= last) {
        level = last;
        next = 0;
    }
    add_level(u, &m, at->s, at->t, (unsigned)level, linear, 256 - next);
    if (next)
        add_level(u, &m, at->s, at->t, (unsigned)level + 1, linear, next);
    for (unsigned i = 0; i < 4; i++) {
        const uint32_t max = k->c[i].bits ? (UINT32_C(1) << k->c[i].bits) - 1 : 1;
        rgba[i] = k->nfloat ? uam_gfxi_canon(m.f[i]) : (float)m.n[i] / ((float)(int32_t)max * 0x1p24f);
    }
}

void uam_gfxi_texture(uam_gfx *g, const uam_gfx_ins *in, float a[4][4], float dx[4][4],
                      float dy[4][4], unsigned run, float r[4][4])
{
    const uam_gfx_texture *t = &g->s->tex[in->unit];
    if (t->format == UAM_GFX_NONE || t->shape != in->target)
        return;
    source u = { .g = g, .t = t, .k = &codecs[t->format], .unit = in->unit,
                 .size = (unsigned)uam_gfx_format_size(t->format) };
    if (in->op == UAM_GFX_OP_TXP)
        for (unsigned c = 0; c < 3; c++)
            for (unsigned p = 0; p < 4; p++)
                a[c][p] = uam_gfxi_canon(a[c][p] / a[3][p]);
    for (unsigned p = 0; p < 4; p++) {
        if (!(run >> p & 1))
            continue;
        float v[3], vx[3], vy[3];
        for (unsigned c = 0; c < 3; c++) {
            v[c] = a[c][p];
            vx[c] = dx ? dx[c][p] : a[c][p | 1] - a[c][p & 2];
            vy[c] = dy ? dy[c][p] : a[c][p | 2] - a[c][p & 1];
        }
        spot at = { v[0], v[1], { vx[0], vx[1] }, { vy[0], vy[1] } };
        if (t->shape == UAM_GFX_TEX_CUBE)
            u.face = on_face(v, vx, vy, &at);
        else if (t->shape == UAM_GFX_TEX_1D)
            at.t = at.dx[1] = at.dy[1] = 0.0f;      /* not looked at, whatever they are */
        int32_t lod = lod_of(in->op == UAM_GFX_OP_TXL ? a[3][p] : footprint(t, &at));
        if (in->op == UAM_GFX_OP_TXB)
            lod += lod_of(a[3][p]);
        lod += lod_of(t->lod_bias);
        float rgba[6] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f };
        sample(&u, &at, lod, rgba);
        for (unsigned c = 0; c < 4; c++)
            r[c][p] = rgba[t->remap[c] == UAM_GFX_REMAP_SAME ? c : t->remap[c] - 1u];
    }
}
