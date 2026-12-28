/*
 * surface.c - Surfaces of the 3D library (uam/gfx.h): formats, the tiles a draw works on,
 * clears, reading back; the context. Arithmetic: gfx_int.h's rules.
 */
#include <stdlib.h>

#include "gfx_int.h"

/* ---- formats -------------------------------------------------------------------------------- */

size_t uam_gfx_format_size(unsigned format)
{
    switch (format) {
    case UAM_GFX_L8: case UAM_GFX_A8: case UAM_GFX_R8:
        return 1;
    case UAM_GFX_D16: case UAM_GFX_R5G6B5: case UAM_GFX_A1R5G5B5: case UAM_GFX_R5G5B5A1:
    case UAM_GFX_A4R4G4B4: case UAM_GFX_A8L8: case UAM_GFX_L16: case UAM_GFX_G8R8: case UAM_GFX_R16F:
        return 2;
    case UAM_GFX_A8R8G8B8: case UAM_GFX_D24S8: case UAM_GFX_A8B8G8R8: case UAM_GFX_R8G8B8A8:
    case UAM_GFX_B8G8R8A8: case UAM_GFX_G16R16: case UAM_GFX_RG16F: case UAM_GFX_R32F:
        return 4;
    case UAM_GFX_RGBA16F:
        return 8;
    case UAM_GFX_RGBA32F:
        return 16;
    default:
        return 0;
    }
}

bool uam_gfxi_is_color(unsigned format)
{
    return format == UAM_GFX_A8R8G8B8 || format == UAM_GFX_RGBA32F;
}

bool uam_gfxi_is_depth(unsigned format)
{
    return format == UAM_GFX_D16 || format == UAM_GFX_D24S8;
}

bool uam_gfxi_surface_ok(const uam_gfx_surface *s)
{
    const uint64_t row = (uint64_t)s->w * uam_gfx_format_size(s->format);
    if (!row || !s->h || s->w > UAM_GFX_MAX_DIM || s->h > UAM_GFX_MAX_DIM || s->pitch < row)
        return false;
    if (s->layout != UAM_GFX_LINEAR || (s->endian != UAM_ACC_LE && s->endian != UAM_ACC_BE))
        return false;
    return s->addr <= UINT64_MAX - ((uint64_t)(s->h - 1u) * s->pitch + (row - 1));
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

void uam_gfxi_encode(const uam_gfx_surface *s, const float rgba[4], uint8_t *px)
{
    if (s->format == UAM_GFX_RGBA32F) {
        for (unsigned i = 0; i < 4; i++)
            uam_gfxi_put(px + 4 * i, 4, s->endian, uam_gfxi_store_bits(rgba[i]));
    } else {
        uam_gfxi_put(px, 4, s->endian, uam_gfxi_unorm(rgba[3], 8) << 24 |
                     uam_gfxi_unorm(rgba[0], 8) << 16 | uam_gfxi_unorm(rgba[1], 8) << 8 |
                     uam_gfxi_unorm(rgba[2], 8));
    }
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
    return counted(g, addr, g->mem.write(g->mem.ctx, addr, buf, n));
}

static uint64_t px_addr(const uam_gfx_surface *s, unsigned bpp, unsigned x, unsigned y)
{
    return s->addr + (uint64_t)y * s->pitch + (uint64_t)x * bpp;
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
    const bool ok = uam_gfxi_read_mem(g, px_addr(t->s, t->bpp, t->x, t->y + row),
                                      t->px + row * UAM_GFXI_TILE * t->bpp,
                                      (size_t)t->w * t->bpp);
    t->row[row] = ok ? 1 : 2;
}

void uam_gfxi_tile_end(uam_gfx *g, uam_gfxi_tile *t)
{
    if (!t->s)
        return;
    for (unsigned r = 0; r < UAM_GFXI_TILE; r++)
        if (t->row[r] == 1 && t->lo[r] < t->hi[r])
            uam_gfxi_write_mem(g, px_addr(t->s, t->bpp, t->x + t->lo[r], t->y + r),
                               t->px + (r * UAM_GFXI_TILE + t->lo[r]) * t->bpp,
                               (size_t)(t->hi[r] - t->lo[r]) * t->bpp);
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
            const uint64_t addr = px_addr(s, bpp, (unsigned)x, (unsigned)y);
            const unsigned n = a.x1 - x < (int32_t)UAM_GFXI_TILE ? (unsigned)(a.x1 - x)
                                                                 : UAM_GFXI_TILE;
            if (some) {
                if (!uam_gfxi_read_mem(g, addr, buf, (size_t)n * bpp))
                    continue;
                for (unsigned i = 0; i < n * bpp; i++)
                    buf[i] = (uint8_t)((buf[i] & keep[i % bpp]) | (px[i % bpp] & ~keep[i % bpp]));
            }
            uam_gfxi_write_mem(g, addr, buf, (size_t)n * bpp);
        }
}

uam_status uam_gfx_clear(uam_gfx *g, const uam_gfx_state *s, unsigned what,
                         const float rgba[4], uint32_t zs)
{
    if (!g || !s || s->ncolor > UAM_GFX_MAX_COLOR || s->scissor_on > 1)
        return UAM_ERR_INVALID;
    const unsigned colors = (1u << s->ncolor) - 1;
    const unsigned zs_bits = UAM_GFX_CLEAR_DEPTH | UAM_GFX_CLEAR_STENCIL;
    if (what & ~(colors | zs_bits))
        return UAM_ERR_INVALID;
    if ((what & colors) && !rgba)
        return UAM_ERR_INVALID;
    for (unsigned i = 0; i < s->ncolor; i++)
        if ((what >> i & 1) && (!uam_gfxi_is_color(s->color[i].format) ||
                                !uam_gfxi_surface_ok(&s->color[i])))
            return UAM_ERR_INVALID;
    for (unsigned i = 0; i < UAM_GFX_MAX_COLOR; i++)
        if (s->color_keep[i] > 15)
            return UAM_ERR_INVALID;
    if ((what & zs_bits) && (!uam_gfxi_is_depth(s->depth.format) || !uam_gfxi_surface_ok(&s->depth)))
        return UAM_ERR_INVALID;
    if ((what & UAM_GFX_CLEAR_STENCIL) && s->depth.format != UAM_GFX_D24S8)
        return UAM_ERR_INVALID;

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
    if (what & zs_bits) {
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
    uint8_t buf[UAM_GFXI_TILE * UAM_GFXI_MAX_PX];
    memset(&g->counts, 0, sizeof g->counts);
    for (unsigned y = 0; y < r->h; y++) {
        uint32_t *row = out + y * (stride / 4);
        for (unsigned x = 0; x < r->w; x++) {
            const unsigned i = x % UAM_GFXI_TILE;
            if (!i) {
                const unsigned n = r->w - x < UAM_GFXI_TILE ? r->w - x : UAM_GFXI_TILE;
                uam_gfxi_read_mem(g, px_addr(s, bpp, r->x + x, r->y + y), buf, (size_t)n * bpp);
            }
            const uint8_t *p = buf + i * bpp;
            if (s->format == UAM_GFX_RGBA32F) {
                uint32_t c[4];
                for (unsigned k = 0; k < 4; k++)
                    c[k] = uam_gfxi_unorm(uam_gfxi_float(uam_gfxi_get(p + 4 * k, 4, s->endian)), 8);
                row[x] = c[3] << 24 | c[0] << 16 | c[1] << 8 | c[2];
            } else {
                row[x] = uam_gfxi_get(p, bpp, s->endian);
            }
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
    free(g);
}
