/*
 * raster.c - The rasteriser of the 3D library (uam/gfx.h): facing and culling, coverage,
 * interpolation and the colour of each pixel; output.c tests and writes it. Arithmetic:
 * gfx_int.h's rules.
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

static float size(float v) { return v < 0.0f ? -v : v; }

/* What the state adds to the polygon's depth. Its slope is that of its largest piece: the
 * triangle's own where nothing was clipped. Never a NaN: the slope is finite, and at most one of
 * the products can overflow. */
static float depth_offset(const uam_gfx *g, const uam_gfxi_poly *p)
{
    const uam_gfx_offset *o = &g->s->depth_offset;
    const uam_gfxi_piece *q = &g->pieces[p->piece];
    for (uint32_t i = 1; i < p->npieces; i++)
        if (g->pieces[p->piece + i].area > q->area)
            q = &g->pieces[p->piece + i];
    const float z0 = g->verts[q->v[0]].z, z1 = g->verts[q->v[1]].z - z0, z2 = g->verts[q->v[2]].z - z0;
    const float to_px = (float)UAM_GFXI_SUB / (float)q->area;
    const float dx = size(((float)q->e[1].a * z1 + (float)q->e[2].a * z2) * to_px);
    const float dy = size(((float)q->e[1].b * z1 + (float)q->e[2].b * z2) * to_px);
    const float step = 1.0f / (g->s->depth.format == UAM_GFX_D16 ? 65535.0f : 16777215.0f);
    return (dx > dy ? dx : dy) * o->slope + o->steps * step;
}

void uam_gfxi_add_poly(uam_gfx *g, uint32_t first, unsigned n)
{
    const uam_gfx_state *s = g->s;
    const uam_gfxi_vert *v = &g->verts[first];
    int64_t total = 0;
    for (unsigned i = 1; i + 1 < n; i++)
        total += area_of(&v[0], &v[i], &v[i + 1]);
    /* rows count downwards: a positive area runs clockwise as the surface is seen */
    const bool front = s->front == UAM_GFX_FRONT_CW ? total > 0 : total < 0;
    uam_gfxi_poly p = { .piece = g->npieces, .front = front };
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
    if (s->depth_offset.slope != 0.0f || s->depth_offset.steps != 0.0f)
        p.offset = depth_offset(g, &p);
    g->polys[g->npolys++] = p;
}

/* ---- pixels -------------------------------------------------------------------------------- */

/* The three edge functions of a piece at the centre of pixel (x, y). */
static void edges(const uam_gfxi_piece *q, int32_t x, int32_t y, int64_t e[3])
{
    const int64_t px = (int64_t)x * UAM_GFXI_SUB + UAM_GFXI_SUB / 2;
    const int64_t py = (int64_t)y * UAM_GFXI_SUB + UAM_GFXI_SUB / 2;
    for (unsigned i = 0; i < 3; i++)
        e[i] = q->e[i].a * px + q->e[i].b * py + q->e[i].c;
}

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

/* A pixel's place in its piece: the depth, 1 / w, and the weights of corners 1 and 2. */
typedef struct place {
    const uam_gfxi_vert *v0, *v1, *v2;
    float l0, l1, l2;       /* on the surface */
    float z, iw, p1, p2;    /* iw, p1 and p2: after perspective() */
} place;

static place locate(const uam_gfx *g, const uam_gfxi_poly *p, const uam_gfxi_piece *q,
                    const int64_t e[3])
{
    place a = { .v0 = &g->verts[q->v[0]], .v1 = &g->verts[q->v[1]], .v2 = &g->verts[q->v[2]] };
    /* The pixel's weights on the surface. Differences from corner 0 keep a value that is
     * equal at the three corners as it is. */
    const float area = (float)q->area;
    a.l0 = (float)e[0] / area;
    a.l1 = (float)e[1] / area;
    a.l2 = (float)e[2] / area;
    a.z = a.v0->z + a.l1 * (a.v1->z - a.v0->z) + a.l2 * (a.v2->z - a.v0->z);
    if (p->offset != 0.0f) {
        const float z = a.z + p->offset;
        a.z = z > 0.0f ? z < 1.0f ? z : 1.0f : 0.0f;
    }
    return a;
}

static void perspective(place *a)
{
    /* 1 / w is linear on the surface; the weights before the division by w follow */
    a->iw = a->l0 * a->v0->iw + a->l1 * a->v1->iw + a->l2 * a->v2->iw;
    a->p1 = a->l1 * a->v1->iw / a->iw;
    a->p2 = a->l2 * a->v2->iw / a->iw;
}

static void attribute(const uam_gfx *g, const place *a, unsigned k, float out[4])
{
    const float *a0 = a->v0->attr[k], *a1 = a->v1->attr[k], *a2 = a->v2->attr[k];
    if (g->s->flat >> k & 1)
        memcpy(out, a0, 4 * sizeof out[0]);
    else
        for (unsigned i = 0; i < 4; i++)
            out[i] = uam_gfxi_canon(a0[i] + a->p1 * (a1[i] - a0[i]) + a->p2 * (a2[i] - a0[i]));
}

/* A covered pixel with the fixed fragment stage. */
static void shade(uam_gfx *g, const uam_gfxi_poly *p, const uam_gfxi_piece *q, const int64_t e[3],
                  unsigned tx, unsigned ty)
{
    place a = locate(g, p, q, e);
    const bool late = g->s->alpha_test.test;    /* the colour first */
    if (!late && !uam_gfxi_tests(g, p->front, a.z, tx, ty))
        return;
    float color[UAM_GFX_MAX_COLOR][4] = { { 1.0f, 1.0f, 1.0f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f },
                                          { 0.0f, 0.0f, 0.0f, 1.0f }, { 0.0f, 0.0f, 0.0f, 1.0f } };
    if (g->nattr) {
        perspective(&a);
        attribute(g, &a, 0, color[0]);
    }
    if (late && (!uam_gfxi_alpha(g->s, color[0][3]) || !uam_gfxi_tests(g, p->front, a.z, tx, ty)))
        return;
    g->counts.samples++;
    uam_gfxi_output(g, (const float (*)[4])color, tx, ty);
}

/* The 2 x 2 block of pixels from (x, y), both even, with the fragment program. Those outside
 * `box` or not covered help only: they give the program its differences, with the values the
 * triangle's plane has there, and are not drawn. (tx, ty): the block's place in the tile. */
static void shade_block(uam_gfx *g, const uam_gfxi_poly *p, const uam_gfxi_area *box, int32_t x,
                        int32_t y, unsigned tx, unsigned ty)
{
    const uam_gfx_program *fp = g->fp;
    const uam_gfxi_piece *q[4] = { NULL }, *any = NULL;
    int64_t e[4][3];
    unsigned in = 0;
    for (unsigned i = 0; i < 4; i++) {
        const int32_t px = x + (int32_t)(i & 1), py = y + (int32_t)(i >> 1);
        if (px < box->x0 || px >= box->x1 || py < box->y0 || py >= box->y1)
            continue;
        q[i] = cover(g, p, px, py, e[i]);
        if (q[i]) {
            in |= 1u << i;
            any = any ? any : q[i];
        }
    }
    if (!in)
        return;
    place a[4];
    for (unsigned i = 0; i < 4; i++) {
        if (!q[i])
            edges(any, x + (int32_t)(i & 1), y + (int32_t)(i >> 1), e[i]);
        a[i] = locate(g, p, q[i] ? q[i] : any, e[i]);
    }
    /* a program that takes no pixel, by its alpha neither, and gives no depth is run only for
     * pixels that are seen */
    const bool late = fp->kills || (fp->outputs >> UAM_GFX_OUT_DEPTH & 1) || g->s->alpha_test.test;
    if (!late) {
        for (unsigned i = 0; i < 4; i++)
            if ((in >> i & 1) &&
                !uam_gfxi_tests(g, p->front, a[i].z, tx + (i & 1), ty + (i >> 1)))
                in &= ~(1u << i);
        if (!in)
            return;
    }
    if (late || g->s->ncolor) {
        uam_gfxi_vm *vm = &g->vm;
        for (unsigned i = 0; i < 4; i++) {
            perspective(&a[i]);
            for (unsigned k = 0; k < g->nattr; k++) {
                float v[4];
                if (!(fp->inputs >> k & 1))
                    continue;
                attribute(g, &a[i], k, v);
                for (unsigned c = 0; c < 4; c++)
                    memcpy(&vm->in[k][c][i], &v[c], sizeof v[c]);
            }
            float (*w)[4] = vm->in[UAM_GFX_IN_WINDOW];
            w[0][i] = (float)(x + (int32_t)(i & 1)) + 0.5f;
            w[1][i] = (float)(y + (int32_t)(i >> 1)) + 0.5f;
            w[2][i] = uam_gfxi_canon(a[i].z);
            w[3][i] = uam_gfxi_canon(a[i].iw);
            for (unsigned c = 0; c < 4; c++)
                vm->in[UAM_GFX_IN_FACE][c][i] = p->front ? 1.0f : -1.0f;
        }
        uam_gfxi_exec(vm, fp, g->k, g, 15, in);
        g->counts.stopped += vm->stopped;
        in &= ~vm->killed;
    }
    for (unsigned i = 0; i < 4; i++) {
        const unsigned px = tx + (i & 1), py = ty + (i >> 1);
        const float (*o)[4][4] = (const float (*)[4][4])&g->vm.out[UAM_GFX_OUT_COLOR(0)];
        if (!(in >> i & 1) ||
            (late && (!uam_gfxi_alpha(g->s, o[0][3][i]) ||
                      !uam_gfxi_tests(g, p->front, g->vm.out[UAM_GFX_OUT_DEPTH][0][i], px, py))))
            continue;
        g->counts.samples++;
        float color[UAM_GFX_MAX_COLOR][4];
        for (unsigned n = 0; n < g->s->ncolor; n++)
            for (unsigned c = 0; c < 4; c++)
                memcpy(&color[n][c], &o[n][c][i], sizeof(float));
        uam_gfxi_output(g, (const float (*)[4])color, px, py);
    }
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
            for (unsigned i = 0; i < s->ncolor; i++)
                uam_gfxi_tile_begin(&g->color[i], &s->color[i], (unsigned)tx, (unsigned)ty);
            uam_gfxi_tile_begin(&g->depth, s->depth.format ? &s->depth : NULL, (unsigned)tx,
                                (unsigned)ty);
            for (uint32_t i = 0; i < g->npolys; i++) {
                const uam_gfxi_poly *p = &g->polys[i];
                const int32_t x0 = max32(p->box.x0, tx), x1 = min32(p->box.x1, tx + side);
                const int32_t y0 = max32(p->box.y0, ty), y1 = min32(p->box.y1, ty + side);
                if (g->fp) {
                    const uam_gfxi_area box = { x0, y0, x1, y1 };
                    for (int32_t y = y0 & ~1; y < y1; y += 2)
                        for (int32_t x = x0 & ~1; x < x1; x += 2)
                            shade_block(g, p, &box, x, y, (unsigned)(x - tx), (unsigned)(y - ty));
                    continue;
                }
                for (int32_t y = y0; y < y1; y++)
                    for (int32_t x = x0; x < x1; x++) {
                        int64_t e[3];
                        const uam_gfxi_piece *q = cover(g, p, x, y, e);
                        if (q)
                            shade(g, p, q, e, (unsigned)(x - tx), (unsigned)(y - ty));
                    }
            }
            for (unsigned i = 0; i < s->ncolor; i++)
                uam_gfxi_tile_end(g, &g->color[i]);
            uam_gfxi_tile_end(g, &g->depth);
        }
    g->npolys = g->nverts = g->npieces = 0;
}
