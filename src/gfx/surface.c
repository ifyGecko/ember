/*
 * surface.c - Surfaces of the 3D library (uam/gfx.h): the tiles a draw works on,
 * clears, reading back; the context. Arithmetic: gfx_int.h's rules.
 */
#include <stdlib.h>

#include "gfx_int.h"

/* ---- surfaces ------------------------------------------------------------------------------ */

bool uam_gfxi_surface_ok(const uam_gfx_surface *s)
{
    const uint64_t row = (uint64_t)s->w * uam_gfx_format_size(s->format);
    if (!row || !s->h || s->w > UAM_GFX_MAX_DIM || s->h > UAM_GFX_MAX_DIM ||
        (s->endian != UAM_ACC_LE && s->endian != UAM_ACC_BE))
        return false;
    uint64_t extent;
    switch (s->layout) {
    case UAM_GFX_LINEAR:
        if (s->pitch < row)
            return false;
        extent = (uint64_t)(s->h - 1u) * s->pitch + row;
        break;
    case UAM_GFX_SWIZZLED:
        if (!uam_gfxi_power_of_2(s->w) || !uam_gfxi_power_of_2(s->h))
            return false;
        extent = row * s->h;
        break;
    default:
        return false;
    }
    return s->addr <= UINT64_MAX - (extent - 1);
}

uam_gfxi_area uam_gfxi_scissored(const uam_gfx_state *s, unsigned w, unsigned h)
{
    uam_gfxi_area a = { 0, 0, (int32_t)w, (int32_t)h };
    if (s->scissor_on) {
        const uam_gfx_rect *r = &s->scissor;
        a.x0 = r->x;
        a.y0 = r->y;
        if (r->x + r->w < a.x1)
            a.x1 = r->x + r->w;
        if (r->y + r->h < a.y1)
            a.y1 = r->y + r->h;
    }
    return a;
}

uint32_t uam_gfxi_depth_from(float z, unsigned format)
{
    return uam_gfxi_unorm(z, format == UAM_GFX_D16 ? 16 : 24);
}

/* ---- memory ----------------------------------------------------------------------------------- */

static bool counted(uam_gfx *g, uint64_t addr, bool ok)
{
    if (!ok && !g->counts.faults++)
        g->counts.fault_addr = addr;
    return ok;
}

bool uam_gfxi_read_mem(uam_gfx *g, uint64_t addr, void *buf, size_t n)
{
    if (counted(g, addr, g->mem.read(g->mem.ctx, addr, buf, n)))
        return true;
    memset(buf, 0, n);
    return false;
}

bool uam_gfxi_write_mem(uam_gfx *g, uint64_t addr, const void *buf, size_t n)
{
    const bool ok = counted(g, addr, g->mem.write(g->mem.ctx, addr, buf, n));
    if (g->tap)
        g->tap->wrote(g, addr, buf, n, ok);
    return ok;
}

/* n pixels of a row from (x, y) on: read into `in`, or written from `out`. In a swizzled surface
 * they lie in pairs, or one by one. false: an access failed; a read gave zeros there. */
static bool span(uam_gfx *g, const uam_gfx_surface *s, unsigned bpp, unsigned x, unsigned y,
                 unsigned n, uint8_t *in, const uint8_t *out)
{
    bool ok = true;
    for (unsigned i = 0, run; i < n; i += run) {
        uint64_t at;
        if (s->layout == UAM_GFX_LINEAR) {
            run = n;
            at = (uint64_t)y * s->pitch + (uint64_t)x * bpp;
        } else {
            run = (x + i) % 2 == 0 && n - i > 1 ? 2 : 1;
            at = (uint64_t)uam_gfx_swizzled(x + i, y, s->w, s->h) * bpp;
        }
        ok &= in ? uam_gfxi_read_mem(g, s->addr + at, in + i * bpp, (size_t)run * bpp)
                 : uam_gfxi_write_mem(g, s->addr + at, out + i * bpp, (size_t)run * bpp);
    }
    return ok;
}

/* ---- tiles -------------------------------------------------------------------------------------- */

void uam_gfxi_tile_begin(uam_gfxi_tile *t, const uam_gfx_surface *s, unsigned x, unsigned y)
{
    t->s = s;
    if (!s)
        return;
    t->bpp = (unsigned)uam_gfx_format_size(s->format);
    t->x = x;
    t->y = y;
    t->w = s->w - x < UAM_GFXI_TILE ? s->w - x : UAM_GFXI_TILE;
    memset(t->row, 0, sizeof t->row);
    memset(t->lo, UAM_GFXI_TILE, sizeof t->lo);
    memset(t->hi, 0, sizeof t->hi);
}

void uam_gfxi_tile_load(uam_gfx *g, uam_gfxi_tile *t, unsigned row)
{
    const bool ok = span(g, t->s, t->bpp, t->x, t->y + row, t->w,
                         t->px + row * UAM_GFXI_TILE * t->bpp, NULL);
    t->row[row] = ok ? 1 : 2;
}

void uam_gfxi_tile_end(uam_gfx *g, uam_gfxi_tile *t)
{
    if (!t->s)
        return;
    for (unsigned r = 0; r < UAM_GFXI_TILE; r++)
        if (t->row[r] == 1 && t->lo[r] < t->hi[r])
            span(g, t->s, t->bpp, t->x + t->lo[r], t->y + r, t->hi[r] - t->lo[r], NULL,
                 t->px + (r * UAM_GFXI_TILE + t->lo[r]) * t->bpp);
}

/* ---- clears --------------------------------------------------------------------------------------- */

/* Fill the area with one pixel. keep: the bits of its bytes that stay as they are. */
static void fill(uam_gfx *g, const uam_gfx_surface *s, uam_gfxi_area a, const uint8_t *px,
                 const uint8_t *keep)
{
    uint8_t buf[UAM_GFXI_TILE * UAM_GFXI_MAX_PX];
    const unsigned bpp = (unsigned)uam_gfx_format_size(s->format);
    for (unsigned i = 0; i < UAM_GFXI_TILE; i++)
        memcpy(buf + i * bpp, px, bpp);
    unsigned some = 0, all = 255;
    for (unsigned i = 0; i < bpp; i++) {
        some |= keep[i];
        all &= keep[i];
    }
    if (all == 255)
        return;
    for (int32_t y = a.y0; y < a.y1; y++)
        for (int32_t x = a.x0; x < a.x1; x += (int32_t)UAM_GFXI_TILE) {
            const unsigned n = a.x1 - x < (int32_t)UAM_GFXI_TILE ? (unsigned)(a.x1 - x)
                                                                 : UAM_GFXI_TILE;
            if (some) {
                if (!span(g, s, bpp, (unsigned)x, (unsigned)y, n, buf, NULL))
                    continue;
                for (unsigned i = 0; i < n * bpp; i++)
                    buf[i] = (uint8_t)((buf[i] & keep[i % bpp]) | (px[i % bpp] & ~keep[i % bpp]));
            }
            span(g, s, bpp, (unsigned)x, (unsigned)y, n, NULL, buf);
        }
}

#define ZS_BITS (UAM_GFX_CLEAR_DEPTH | UAM_GFX_CLEAR_STENCIL)

bool uam_gfxi_clear_ok(const uam_gfx_state *s, unsigned what, const float *rgba)
{
    if (s->ncolor > UAM_GFX_MAX_COLOR || s->scissor_on > 1)
        return false;
    const unsigned colors = (1u << s->ncolor) - 1;
    if (what & ~(colors | ZS_BITS))
        return false;
    if ((what & colors) && !rgba)
        return false;
    for (unsigned i = 0; i < s->ncolor; i++)
        if ((what >> i & 1) && (!uam_gfxi_is_color(s->color[i].format) ||
                                !uam_gfxi_surface_ok(&s->color[i])))
            return false;
    for (unsigned i = 0; i < UAM_GFX_MAX_COLOR; i++)
        if (s->color_keep[i] > 15)
            return false;
    if ((what & ZS_BITS) && (!uam_gfxi_is_depth(s->depth.format) || !uam_gfxi_surface_ok(&s->depth)))
        return false;
    return !(what & UAM_GFX_CLEAR_STENCIL) || s->depth.format == UAM_GFX_D24S8;
}

uam_status uam_gfx_clear(uam_gfx *g, const uam_gfx_state *s, unsigned what,
                         const float rgba[4], uint32_t zs)
{
    if (!g || !s || !uam_gfxi_clear_ok(s, what, rgba))
        return UAM_ERR_INVALID;
    if (g->tap)
        g->tap->clear(g, s, what, rgba, zs);
    if (g->only)
        return UAM_OK;

    uint8_t px[UAM_GFXI_MAX_PX], keep[UAM_GFXI_MAX_PX];
    memset(&g->counts, 0, sizeof g->counts);
    for (unsigned i = 0; i < s->ncolor; i++) {
        const uam_gfx_surface *c = &s->color[i];
        if (!(what >> i & 1))
            continue;
        uam_gfxi_encode(c, rgba, px);
        uam_gfxi_keep_bytes(c, s->color_keep[i], keep);
        fill(g, c, uam_gfxi_scissored(s, c->w, c->h), px, keep);
    }
    if (what & ZS_BITS) {
        const uam_gfx_surface *d = &s->depth;
        const unsigned bpp = (unsigned)uam_gfx_format_size(d->format);
        uint32_t stay = 0;
        if (d->format == UAM_GFX_D24S8)
            stay = (what & UAM_GFX_CLEAR_DEPTH ? 0 : ~UINT32_C(0xFF)) |
                   (what & UAM_GFX_CLEAR_STENCIL ? s->stencil[0].keep : 0xFFu);
        uam_gfxi_put(px, bpp, d->endian, zs);
        uam_gfxi_put(keep, bpp, d->endian, stay);
        fill(g, d, uam_gfxi_scissored(s, d->w, d->h), px, keep);
    }
    return g->counts.faults ? UAM_ERR_FAULT : UAM_OK;
}

/* ---- reading back ------------------------------------------------------------------------------------ */

uam_status uam_gfx_read(uam_gfx *g, const uam_gfx_surface *s, const uam_gfx_rect *r,
                        uint32_t *out, size_t stride)
{
    if (!g || !s || !out || !uam_gfxi_surface_ok(s) ||
        !(uam_gfxi_is_color(s->format) || uam_gfxi_is_depth(s->format)))
        return UAM_ERR_INVALID;
    const uam_gfx_rect all = { 0, 0, s->w, s->h };
    if (!r)
        r = &all;
    if (r->x + r->w > s->w || r->y + r->h > s->h || stride % 4 || stride < (size_t)r->w * 4)
        return UAM_ERR_INVALID;

    const unsigned bpp = (unsigned)uam_gfx_format_size(s->format);
    const uam_gfxi_codec *k = uam_gfxi_codec_of(s->format);     /* NULL: depth */
    uint8_t buf[UAM_GFXI_TILE * UAM_GFXI_MAX_PX];
    memset(&g->counts, 0, sizeof g->counts);
    for (unsigned y = 0; y < r->h; y++) {
        uint32_t *row = out + y * (stride / 4);
        for (unsigned x = 0; x < r->w; x++) {
            const unsigned i = x % UAM_GFXI_TILE;
            if (!i) {
                const unsigned n = r->w - x < UAM_GFXI_TILE ? r->w - x : UAM_GFXI_TILE;
                span(g, s, bpp, r->x + x, r->y + y, n, buf, NULL);
            }
            const uint8_t *p = buf + i * bpp;
            if (!k) {
                row[x] = uam_gfxi_get(p, bpp, s->endian);
                continue;
            }
            uint32_t c[4];
            uam_gfxi_decode(k, s->endian, p, c);
            for (unsigned j = 0; j < 4; j++)
                c[j] = k->nfloat ? uam_gfxi_unorm(uam_gfxi_float(c[j]), 8)
                                 : uam_gfxi_to_8(c[j], uam_gfxi_one(k, j));
            row[x] = c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2];
        }
    }
    return g->counts.faults ? UAM_ERR_FAULT : UAM_OK;
}

/* ---- the context ---------------------------------------------------------------------------------------- */

uam_gfx *uam_gfx_create(const uam_gfx_mem *mem)
{
    if (!mem || !mem->read || !mem->write)
        return NULL;
    uam_gfx *g = calloc(1, sizeof *g);
    if (g)
        g->mem = *mem;
    return g;
}

void uam_gfx_destroy(uam_gfx *g)
{
    if (g && g->tap)
        g->tap->end(g);
    free(g);
}
