/*
 * draw.c - A draw of the 3D library (uam/gfx.h) up to the rasteriser: checking the state,
 * assembling triangles, clipping them in clip space, the viewport. Arithmetic: gfx_int.h's
 * rules.
 *
 * Clipping. A triangle is cut by seven planes in a fixed order: w >= W_MIN, then the six of
 * the clip volume. A cut is computed from the corner inside to the one outside, whichever
 * way the triangle runs, so two triangles that share an edge cut it at the same point and
 * their pixels still meet.
 */
#include "gfx_int.h"

/* The smallest clip w drawn; below it 1 / w leaves the range the rest computes in. */
#define W_MIN 0x1p-60f
/* A position with a coordinate this large, an infinity or a NaN drops its triangle. */
#define POS_MAX 0x1p100f

typedef uam_gfxi_corner corner;

/* How far inside the plane the position is; its sign is exact. */
static float distance(const float *p, unsigned plane, unsigned clip_z)
{
    switch (plane) {
    case 0:  return p[3] - W_MIN;
    case 1:  return p[3] + p[0];
    case 2:  return p[3] - p[0];
    case 3:  return p[3] + p[1];
    case 4:  return p[3] - p[1];
    case 5:  return clip_z == UAM_GFX_CLIP_Z_ZERO ? p[2] : p[3] + p[2];
    default: return p[3] - p[2];
    }
}
#define PLANES 7u

/* The point where the line from `in` (din >= 0 inside) to `out` (dout < 0) meets the plane. */
static void cut(corner *r, const corner *in, float din, const corner *out, float dout,
                unsigned plane, unsigned clip_z, unsigned nattr)
{
    const float len = din - dout;
    const float t = din / len, u = -dout / len;
    /* two products of one sign for w: no cancellation, so it stays positive */
    for (unsigned i = 0; i < 4; i++)
        r->p[i] = in->p[i] * u + out->p[i] * t;
    /* on the plane, exactly */
    switch (plane) {
    case 0:  r->p[3] = W_MIN; break;
    case 1:  r->p[0] = -r->p[3]; break;
    case 2:  r->p[0] = r->p[3]; break;
    case 3:  r->p[1] = -r->p[3]; break;
    case 4:  r->p[1] = r->p[3]; break;
    case 5:  r->p[2] = clip_z == UAM_GFX_CLIP_Z_ZERO ? 0.0f : -r->p[3]; break;
    default: r->p[2] = r->p[3]; break;
    }
    /* this form keeps an attribute equal at both ends as it is */
    for (unsigned k = 0; k < nattr; k++)
        for (unsigned i = 0; i < 4; i++)
            r->a[k][i] = in->a[k][i] + t * (out->a[k][i] - in->a[k][i]);
}

/* Clip the n corners in place (room for UAM_GFXI_MAX_POLY); the number left, 0 to MAX_POLY. */
static unsigned clip(corner *v, unsigned n, unsigned clip_z, unsigned nattr)
{
    for (unsigned plane = 0; plane < PLANES; plane++) {
        float d[UAM_GFXI_MAX_POLY];
        bool any = false;
        for (unsigned i = 0; i < n; i++) {
            d[i] = distance(v[i].p, plane, clip_z);
            any |= d[i] < 0.0f;
        }
        if (!any)
            continue;
        corner out[UAM_GFXI_MAX_POLY];
        unsigned m = 0;
        for (unsigned i = 0; i < n; i++) {
            const unsigned j = i + 1 < n ? i + 1 : 0;
            const bool in = d[i] >= 0.0f, next = d[j] >= 0.0f;
            /* rounding may leave a polygon whose outline crosses a plane more than twice; the
             * corners past the room are dropped */
            if (in && m < UAM_GFXI_MAX_POLY)
                out[m++] = v[i];
            if (in != next && m < UAM_GFXI_MAX_POLY) {
                if (in)
                    cut(&out[m++], &v[i], d[i], &v[j], d[j], plane, clip_z, nattr);
                else
                    cut(&out[m++], &v[j], d[j], &v[i], d[i], plane, clip_z, nattr);
            }
        }
        if (m < 3)
            return 0;
        memcpy(v, out, m * sizeof *v);
        n = m;
    }
    return n;
}

static float clamp(float v, float lo, float hi)
{
    v = v > lo ? v : lo;    /* a NaN becomes lo */
    return v < hi ? v : hi;
}

/* A window coordinate (at most 2^15 and a rounding from 0) in 1/256 pixel, to nearest, a tie
 * up. The product is exact; the cast drops bits only of values below 2^-4. */
static int32_t snap(float v)
{
    return (int32_t)(((int64_t)(v * 0x1p28f) + (INT64_C(1) << 19)) >> 20);
}

static void to_window(const uam_gfx_state *s, const corner *c, unsigned nattr,
                      uam_gfxi_vert *v)
{
    const uam_gfx_viewport *vp = &s->viewport;
    const float w = c->p[3] > W_MIN ? c->p[3] : W_MIN;
    const float x = clamp(c->p[0] / w, -1.0f, 1.0f);
    const float y = clamp(c->p[1] / w, -1.0f, 1.0f);
    float z = c->p[2] / w;
    z = s->clip_z == UAM_GFX_CLIP_Z_ZERO ? clamp(z, 0.0f, 1.0f)
                                         : (clamp(z, -1.0f, 1.0f) + 1.0f) * 0.5f;
    v->x = snap(vp->x + (x + 1.0f) * 0.5f * vp->w);
    v->y = snap(vp->y + (y + 1.0f) * 0.5f * vp->h);
    v->z = vp->zmin + z * (vp->zmax - vp->zmin);
    v->iw = 1.0f / w;
    memcpy(v->attr, c->a, nattr * sizeof c->a[0]);
}

/* Vertex n after the vertex stage. */
static const corner *vertex(uam_gfx *g, uint32_t n)
{
    const unsigned i = n % UAM_GFXI_CACHE;
    if (!g->cache[i].valid || g->cache[i].n != n) {
        g->cache[i].valid = true;
        g->cache[i].n = n;
        uam_gfxi_vertex(g, n, &g->cache[i].v);
    }
    return &g->cache[i].v;
}

/* A triangle of the draw: its corners in order, and which gives the flat attributes. */
static void triangle(uam_gfx *g, const uint32_t idx[3], unsigned provoking)
{
    const uam_gfx_state *s = g->s;
    const size_t size = offsetof(corner, a) + g->nattr * sizeof(float[4]);
    corner v[UAM_GFXI_MAX_POLY], flat;
    for (unsigned i = 0; i < 3; i++) {
        memcpy(&v[i], vertex(g, idx[i]), size);
        for (unsigned k = 0; k < 4; k++)
            if (!(v[i].p[k] > -POS_MAX && v[i].p[k] < POS_MAX))
                return;
    }
    memcpy(&flat, &v[provoking], size);
    const unsigned n = clip(v, 3, s->clip_z, g->nattr);
    if (!n)
        return;
    if (g->npolys == UAM_GFXI_POLYS || g->nverts + n > UAM_GFXI_VERTS ||
        g->npieces + n > UAM_GFXI_PIECES)
        uam_gfxi_flush(g);
    const uint32_t first = g->nverts;
    for (unsigned i = 0; i < n; i++) {
        uam_gfxi_vert *o = &g->verts[g->nverts++];
        to_window(s, &v[i], g->nattr, o);
        for (unsigned k = 0; k < g->nattr; k++)
            if (s->flat >> k & 1)
                memcpy(o->attr[k], flat.a[k], sizeof o->attr[k]);
    }
    uam_gfxi_add_poly(g, first, n);
}

/* ---- checks -------------------------------------------------------------------------------------- */

static bool viewport_ok(const uam_gfx_viewport *v)
{
    /* written so that a NaN fails */
    const float edge[4] = { v->x, v->y, v->x + v->w, v->y + v->h };
    for (unsigned i = 0; i < 4; i++)
        if (!(edge[i] >= -UAM_GFX_VIEWPORT_MAX && edge[i] <= UAM_GFX_VIEWPORT_MAX))
            return false;
    return v->zmin >= 0.0f && v->zmin <= 1.0f && v->zmax >= 0.0f && v->zmax <= 1.0f;
}

static bool state_ok(const uam_gfx_state *s)
{
    if (s->ncolor > UAM_GFX_MAX_COLOR || (!s->ncolor && !s->depth.format))
        return false;
    for (unsigned i = 0; i < s->ncolor; i++)
        if (!uam_gfxi_is_color(s->color[i].format) || !uam_gfxi_surface_ok(&s->color[i]))
            return false;
    if (s->depth.format && (!uam_gfxi_is_depth(s->depth.format) || !uam_gfxi_surface_ok(&s->depth)))
        return false;
    for (unsigned i = 0; i < UAM_GFX_MAX_INPUTS; i++)
        if (!uam_gfxi_stream_ok(&s->stream[i]))
            return false;
    for (unsigned i = 0; i < UAM_GFX_MAX_UNITS; i++)
        if (!uam_gfxi_texture_ok(&s->tex[i]))
            return false;
    return s->scissor_on <= 1 && s->cull <= (UAM_GFX_CULL_FRONT | UAM_GFX_CULL_BACK) &&
           s->front <= UAM_GFX_FRONT_CW && s->clip_z <= UAM_GFX_CLIP_Z_ZERO &&
           s->provoking <= UAM_GFX_PROVOKING_FIRST && s->depth_test.test <= 1 &&
           s->depth_test.write <= 1 && s->depth_test.func <= UAM_GFX_ALWAYS &&
           uam_gfxi_output_ok(s) && viewport_ok(&s->viewport);
}

bool uam_gfxi_draw_ok(const uam_gfx_state *s, const uam_gfx_program *vp, const uam_gfx_program *fp,
                      const uam_gfx_draw_info *d)
{
    return (!vp || vp->stage == UAM_GFX_STAGE_VERTEX) &&
           (!fp || fp->stage == UAM_GFX_STAGE_FRAGMENT) && state_ok(s) &&
           d->prim <= UAM_GFX_TRIANGLE_FAN && d->ninputs <= UAM_GFX_MAX_INPUTS &&
           !(d->count && d->ninputs && !d->inputs) && uam_gfxi_indices_ok(&d->index) &&
           !(d->index.type && d->ninputs) && (vp || uam_gfxi_has_input(s, d, 0));
}

/* The attributes the fragment stage reads: 0 up to the last it names. */
static unsigned attributes(const uam_gfx *g)
{
    if (g->fp) {
        unsigned n = UAM_GFX_MAX_ATTRS;
        while (n && !(g->fp->inputs >> (n - 1) & 1))
            n--;
        return n;
    }
    /* the fixed stage: attribute 0, where the vertex stage gives one and something looks at it */
    return (g->s->ncolor || g->s->alpha_test.test) &&
           (g->vp ? g->vp->outputs >> UAM_GFX_OUT_ATTR(0) & 1
                  : uam_gfxi_has_input(g->s, g->d, 1)) ? 1 : 0;
}

/* ---- the draw ------------------------------------------------------------------------------------- */

uam_status uam_gfx_draw(uam_gfx *g, const uam_gfx_state *s, const uam_gfx_program *vp,
                        const uam_gfx_program *fp, const uam_gfx_consts *k,
                        const uam_gfx_draw_info *d, uam_gfx_counts *out)
{
    if (out)
        memset(out, 0, sizeof *out);
    if (!g || !s || !d || !uam_gfxi_draw_ok(s, vp, fp, d))
        return UAM_ERR_INVALID;

    memset(&g->counts, 0, sizeof g->counts);
    g->s = s;
    g->d = d;
    g->vp = vp;
    g->fp = fp;
    g->k = k;
    for (unsigned i = 0; i < UAM_GFXI_CACHE; i++)
        g->cache[i].valid = false;
    uam_gfxi_tex_begin(g);
    g->npolys = g->nverts = g->npieces = 0;
    g->nattr = attributes(g);
    unsigned w = UAM_GFX_MAX_DIM, h = UAM_GFX_MAX_DIM;
    for (unsigned i = 0; i < s->ncolor; i++) {
        w = s->color[i].w < w ? s->color[i].w : w;
        h = s->color[i].h < h ? s->color[i].h : h;
    }
    if (s->depth.format) {
        w = s->depth.w < w ? s->depth.w : w;
        h = s->depth.h < h ? s->depth.h : h;
    }
    g->area = uam_gfxi_scissored(s, w, h);

    /* Each corner is taken once, in order; a strip and a fan keep two. */
    uint32_t ntri = d->count < 3 ? 0
                        : d->prim == UAM_GFX_TRIANGLES ? d->count / 3 : d->count - 2;
    const bool first = s->provoking == UAM_GFX_PROVOKING_FIRST;
    const uint32_t each = d->prim == UAM_GFX_TRIANGLES ? 3 : 1;
    uint32_t left = each == 3 ? 3 * ntri : ntri ? ntri + 2 : 0, v[3] = { 0, 0, 0 };
    g->ntaken = 0;
    if (g->tap)
        g->tap->draw(g, left);
    if (g->only) {
        g->counts.samples = ntri != 0;
        ntri = 0;
    }
    for (unsigned c = 0; ntri && each == 1 && c < 2; c++)
        v[c] = uam_gfxi_next_index(g, left--);
    for (uint32_t i = 0; i < ntri; i++) {
        for (unsigned c = 3 - each; c < 3; c++)
            v[c] = uam_gfxi_next_index(g, left--);
        switch (d->prim) {
        case UAM_GFX_TRIANGLES:
            triangle(g, v, first ? 0 : 2);
            break;
        case UAM_GFX_TRIANGLE_STRIP:
            if (i & 1)
                triangle(g, (const uint32_t[]){ v[1], v[0], v[2] }, first ? 1 : 2);
            else
                triangle(g, v, first ? 0 : 2);
            v[0] = v[1];
            v[1] = v[2];
            break;
        default:
            triangle(g, v, first ? 1 : 2);
            v[1] = v[2];
            break;
        }
    }
    uam_gfxi_flush(g);
    g->s = NULL;
    g->d = NULL;
    g->vp = g->fp = NULL;
    g->k = NULL;
    if (out)
        *out = g->counts;
    return g->counts.faults ? UAM_ERR_FAULT : UAM_OK;
}
