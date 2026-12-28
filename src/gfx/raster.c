/*
 * raster.c - The rasteriser of the 3D library (uam/gfx.h): facing and culling, coverage,
 * depth, interpolation and the colour of each pixel. Arithmetic: gfx_int.h's rules.
 *
 * Coverage. A pixel is covered when its centre is inside, and a centre on an edge is inside
 * for a top or a left edge only: as if every centre lay a hair to the right and, less still,
 * below where it is, so that none is ever on an edge. A clipped triangle is a polygon whose
 * corners were moved to the 1/256 grid, which can leave it slightly dented, so its fan may
 * hold pieces that turn against it. The pieces round a centre, counted 1 and -1, add up to
 * how often the polygon's outline winds round it; the pixel is covered when that is
 * positive. So a mesh covers each pixel once whatever was clipped, and none twice.
 */
#include "gfx_int.h"

/* ---- setup -------------------------------------------------------------------------------- */

static int64_t area_of(const uam_gfxi_vert *a, const uam_gfxi_vert *b, const uam_gfxi_vert *c)
{
    return (int64_t)(b->x - a->x) * (c->y - a->y) - (int64_t)(b->y - a->y) * (c->x - a->x);
}

static void set_piece(uam_gfxi_piece *p, const uam_gfxi_vert *verts, uint32_t v0, uint32_t v1,
                      uint32_t v2, int64_t area, int sign)
{
    p->v[0] = v0;
    p->v[1] = v1;
    p->v[2] = v2;
    p->area = area;
    p->sign = sign;
    for (unsigned i = 0; i < 3; i++) {
        const uam_gfxi_vert *a = &verts[p->v[(i + 1) % 3]], *b = &verts[p->v[(i + 2) % 3]];
        const int64_t dx = b->x - a->x, dy = b->y - a->y;
        p->e[i].a = -dy;
        p->e[i].b = dx;
        p->e[i].c = dy * a->x - dx * a->y;
        /* clockwise on the surface: a left edge runs up, a top edge to the right */
        p->e[i].on = dy < 0 || (dy == 0 && dx > 0);
    }
}

static int32_t max32(int32_t a, int32_t b) { return a > b ? a : b; }
static int32_t min32(int32_t a, int32_t b) { return a < b ? a : b; }

void uam_gfxi_add_poly(uam_gfx *g, uint32_t first, unsigned n)
{
    const uam_gfx_state *s = g->s;
    const uam_gfxi_vert *v = &g->verts[first];
    int64_t total = 0;
    for (unsigned i = 1; i + 1 < n; i++)
        total += area_of(&v[0], &v[i], &v[i + 1]);
    /* rows count downwards: a positive area runs clockwise as the surface is seen */
    const bool front = s->front == UAM_GFX_FRONT_CW ? total > 0 : total < 0;
    uam_gfxi_poly p = { .piece = g->npieces };
    int32_t x0 = INT32_MAX, y0 = INT32_MAX, x1 = INT32_MIN, y1 = INT32_MIN;
    for (unsigned i = 0; i < n; i++) {
        x0 = min32(x0, v[i].x);
        y0 = min32(y0, v[i].y);
        x1 = max32(x1, v[i].x);
        y1 = max32(y1, v[i].y);
    }
    /* the pixels whose centres are in the box */
    const int32_t half = UAM_GFXI_SUB / 2;
    p.box.x0 = max32(g->area.x0, (x0 - half + UAM_GFXI_SUB - 1) >> 8);
    p.box.y0 = max32(g->area.y0, (y0 - half + UAM_GFXI_SUB - 1) >> 8);
    p.box.x1 = min32(g->area.x1, ((x1 - half) >> 8) + 1);
    p.box.y1 = min32(g->area.y1, ((y1 - half) >> 8) + 1);
    if (total == 0 || (s->cull & (front ? UAM_GFX_CULL_FRONT : UAM_GFX_CULL_BACK)) ||
        p.box.x0 >= p.box.x1 || p.box.y0 >= p.box.y1) {
        g->nverts = first;
        return;
    }
    for (uint32_t i = 1; i + 1 < n; i++) {
        const int64_t area = area_of(&v[0], &v[i], &v[i + 1]);
        if (!area)
            continue;
        const int sign = (area > 0) == (total > 0) ? 1 : -1;
        uam_gfxi_piece *q = &g->pieces[g->npieces++];
        if (area > 0)
            set_piece(q, g->verts, first, first + i, first + i + 1, area, sign);
        else
            set_piece(q, g->verts, first, first + i + 1, first + i, -area, sign);
        p.npieces++;
    }
    g->polys[g->npolys++] = p;
}

/* ---- pixels -------------------------------------------------------------------------------- */

/* The piece of the polygon that pixel (x, y) is drawn from, with e its three edge functions
 * there; NULL: not covered. */
static const uam_gfxi_piece *cover(const uam_gfx *g, const uam_gfxi_poly *p, int32_t x,
                                   int32_t y, int64_t e[3])
{
    const int64_t px = (int64_t)x * UAM_GFXI_SUB + UAM_GFXI_SUB / 2;
    const int64_t py = (int64_t)y * UAM_GFXI_SUB + UAM_GFXI_SUB / 2;
    const uam_gfxi_piece *hit = NULL;
    int winds = 0;
    for (uint32_t k = 0; k < p->npieces; k++) {
        const uam_gfxi_piece *q = &g->pieces[p->piece + k];
        int64_t t[3];
        bool in = true;
        for (unsigned i = 0; i < 3 && in; i++) {
            t[i] = q->e[i].a * px + q->e[i].b * py + q->e[i].c;
            in = t[i] > 0 || (t[i] == 0 && q->e[i].on);
        }
        if (!in)
            continue;
        winds += q->sign;
        if (!hit && q->sign > 0) {
            hit = q;
            memcpy(e, t, sizeof t);
        }
    }
    return winds > 0 ? hit : NULL;
}

static bool passes(unsigned func, uint32_t z, uint32_t stored)
{
    switch (func) {
    case UAM_GFX_NEVER:    return false;
    case UAM_GFX_LESS:     return z < stored;
    case UAM_GFX_EQUAL:    return z == stored;
    case UAM_GFX_LEQUAL:   return z <= stored;
    case UAM_GFX_GREATER:  return z > stored;
    case UAM_GFX_NOTEQUAL: return z != stored;
    case UAM_GFX_GEQUAL:   return z >= stored;
    default:               return true;
    }
}

/* The depth test at the tile's pixel; stores the depth where it passes and is to be. */
static bool depth_test(uam_gfx *g, float z, unsigned tx, unsigned ty)
{
    const uam_gfx_depth *t = &g->s->depth_test;
    const uam_gfx_surface *s = g->depth.s;
    if (!t->test || !s)
        return true;
    uint8_t *px = uam_gfxi_tile_px(g, &g->depth, tx, ty);
    const uint32_t value = uam_gfxi_depth_from(z, s->format);
    const uint32_t word = uam_gfxi_get(px, g->depth.bpp, s->endian);
    const unsigned shift = s->format == UAM_GFX_D24S8 ? 8 : 0;
    if (!passes(t->func, value, word >> shift))
        return false;
    if (t->write) {
        uam_gfxi_put(px, g->depth.bpp, s->endian,
                     value << shift | (word & ((UINT32_C(1) << shift) - 1)));
        uam_gfxi_tile_dirty(&g->depth, tx, ty);
    }
    return true;
}

static void shade(uam_gfx *g, const uam_gfxi_piece *q, const int64_t e[3], unsigned tx,
                  unsigned ty)
{
    const uam_gfxi_vert *v0 = &g->verts[q->v[0]], *v1 = &g->verts[q->v[1]],
                        *v2 = &g->verts[q->v[2]];
    /* The pixel's weights on the surface. Differences from corner 0 keep a value that is
     * equal at the three corners as it is. */
    const float area = (float)q->area;
    const float l0 = (float)e[0] / area, l1 = (float)e[1] / area, l2 = (float)e[2] / area;
    const float z = v0->z + l1 * (v1->z - v0->z) + l2 * (v2->z - v0->z);
    if (!depth_test(g, z, tx, ty))
        return;
    g->counts.samples++;
    if (!g->color.s)
        return;

    /* 1 / w is linear on the surface; the weights before the division by w follow */
    const float iw = l0 * v0->iw + l1 * v1->iw + l2 * v2->iw;
    const float p1 = l1 * v1->iw / iw, p2 = l2 * v2->iw / iw;
    float attr[UAM_GFXI_MAX_ATTR][4];
    for (unsigned k = 0; k < g->nattr; k++) {
        const float *a0 = v0->attr[k], *a1 = v1->attr[k], *a2 = v2->attr[k];
        if (g->s->flat >> k & 1)
            memcpy(attr[k], a0, sizeof attr[k]);
        else
            for (unsigned i = 0; i < 4; i++)
                attr[k][i] = a0[i] + p1 * (a1[i] - a0[i]) + p2 * (a2[i] - a0[i]);
    }
    /* the fixed fragment stage */
    static const float white[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
    uam_gfxi_encode(g->color.s, g->nattr ? attr[0] : white,
                    uam_gfxi_tile_px(g, &g->color, tx, ty));
    uam_gfxi_tile_dirty(&g->color, tx, ty);
}

/* ---- tiles ------------------------------------------------------------------------------------ */

void uam_gfxi_flush(uam_gfx *g)
{
    const uam_gfx_state *s = g->s;
    const int32_t side = (int32_t)UAM_GFXI_TILE;
    uam_gfxi_area all = { INT32_MAX, INT32_MAX, 0, 0 };
    for (uint32_t i = 0; i < g->npolys; i++) {
        const uam_gfxi_area *b = &g->polys[i].box;
        all.x0 = min32(all.x0, b->x0);
        all.y0 = min32(all.y0, b->y0);
        all.x1 = max32(all.x1, b->x1);
        all.y1 = max32(all.y1, b->y1);
    }
    if (g->npolys) {
        all.x0 -= all.x0 % side;
        all.y0 -= all.y0 % side;
    }
    for (int32_t ty = all.y0; ty < all.y1; ty += side)
        for (int32_t tx = all.x0; tx < all.x1; tx += side) {
            uam_gfxi_tile_begin(&g->color, s->ncolor ? &s->color[0] : NULL, (unsigned)tx,
                                (unsigned)ty);
            uam_gfxi_tile_begin(&g->depth, s->depth.format ? &s->depth : NULL, (unsigned)tx,
                                (unsigned)ty);
            for (uint32_t i = 0; i < g->npolys; i++) {
                const uam_gfxi_poly *p = &g->polys[i];
                const int32_t x0 = max32(p->box.x0, tx), x1 = min32(p->box.x1, tx + side);
                const int32_t y0 = max32(p->box.y0, ty), y1 = min32(p->box.y1, ty + side);
                for (int32_t y = y0; y < y1; y++)
                    for (int32_t x = x0; x < x1; x++) {
                        int64_t e[3];
                        const uam_gfxi_piece *q = cover(g, p, x, y, e);
                        if (q)
                            shade(g, q, e, (unsigned)(x - tx), (unsigned)(y - ty));
                    }
            }
            uam_gfxi_tile_end(g, &g->color);
            uam_gfxi_tile_end(g, &g->depth);
        }
    g->npolys = g->nverts = g->npieces = 0;
}
