/*
 * stream.c - The encoding of the 3D library's stream (uam/gfx_stream.h; docs/gfx.md, "The capture
 * stream", is its description: a change here is a change there, and of the version), and the image of
 * memory that the capture and the reader keep.
 */
#include <stdlib.h>

#include "stream_int.h"

/* A member or an operation more is to be encoded here, or left out on purpose; then these change. */
_Static_assert(sizeof(uam_gfx_state) == 1640, "uam_gfx_state changed: does the stream hold it?");
_Static_assert(sizeof(uam_gfx_ins) == 40, "uam_gfx_ins changed: does the stream hold it?");
_Static_assert(UAM_GFX_OP_COUNT == 56 && UAM_GFX_BC3 == 25 && UAM_GFX_PACKED == 2,
               "a number the stream holds changed: raise its version");
_Static_assert(12 + UAM_GFX_MAX_INS * (UAM_GFXI_INS_BYTES + 16) <= UAM_GFX_STREAM_MAX_RECORD,
               "the largest program does not fit a record");

/* ---- numbers ------------------------------------------------------------------------------- */

static uint64_t number(uam_gfxi_io *x, uint64_t v, unsigned n)
{
    if (x->left < n) {
        x->bad = true;
        x->left = 0;
        return 0;
    }
    x->left -= n;
    if (x->out) {
        for (unsigned i = 0; i < n; i++)
            *x->out++ = (uint8_t)(v >> 8 * i);
        return v;
    }
    v = 0;
    for (unsigned i = 0; i < n; i++)
        v |= (uint64_t)*x->in++ << 8 * i;
    return v;
}
/* What is read need not have a value before. */
void uam_gfxi_x8(uam_gfxi_io *x, uint8_t *v)   { *v = (uint8_t)number(x, x->out ? *v : 0, 1); }
void uam_gfxi_x16(uam_gfxi_io *x, uint16_t *v) { *v = (uint16_t)number(x, x->out ? *v : 0, 2); }
void uam_gfxi_x32(uam_gfxi_io *x, uint32_t *v) { *v = (uint32_t)number(x, x->out ? *v : 0, 4); }
void uam_gfxi_x64(uam_gfxi_io *x, uint64_t *v) { *v = number(x, x->out ? *v : 0, 8); }
void uam_gfxi_xf(uam_gfxi_io *x, float *v, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        uint32_t b = 0;
        if (x->out)
            memcpy(&b, &v[i], 4);
        uam_gfxi_x32(x, &b);
        memcpy(&v[i], &b, 4);
    }
}

/* ---- structures ----------------------------------------------------------------------------- */

void uam_gfxi_x_surface(uam_gfxi_io *x, uam_gfx_surface *s)
{
    uam_gfxi_x64(x, &s->addr);
    uam_gfxi_x32(x, &s->pitch);
    uam_gfxi_x16(x, &s->w);
    uam_gfxi_x16(x, &s->h);
    uam_gfxi_x8(x, &s->format);
    uam_gfxi_x8(x, &s->layout);
    uam_gfxi_x8(x, &s->endian);
}

static void raster(uam_gfxi_io *x, uam_gfx_state *s)
{
    uam_gfxi_x8(x, &s->ncolor);
    uam_gfxi_x8(x, &s->scissor_on);
    uam_gfxi_x8(x, &s->cull);
    uam_gfxi_x8(x, &s->front);
    uam_gfxi_x8(x, &s->clip_z);
    uam_gfxi_x8(x, &s->provoking);
    uam_gfxi_x32(x, &s->flat);
    uam_gfxi_x16(x, &s->scissor.x);
    uam_gfxi_x16(x, &s->scissor.y);
    uam_gfxi_x16(x, &s->scissor.w);
    uam_gfxi_x16(x, &s->scissor.h);
    uam_gfxi_xf(x, &s->viewport.x, 1);
    uam_gfxi_xf(x, &s->viewport.y, 1);
    uam_gfxi_xf(x, &s->viewport.w, 1);
    uam_gfxi_xf(x, &s->viewport.h, 1);
    uam_gfxi_xf(x, &s->viewport.zmin, 1);
    uam_gfxi_xf(x, &s->viewport.zmax, 1);
}

static void output(uam_gfxi_io *x, uam_gfx_state *s)
{
    uam_gfxi_x8(x, &s->depth_test.test);
    uam_gfxi_x8(x, &s->depth_test.write);
    uam_gfxi_x8(x, &s->depth_test.func);
    uam_gfxi_xf(x, &s->depth_offset.slope, 1);
    uam_gfxi_xf(x, &s->depth_offset.steps, 1);
    uam_gfxi_x8(x, &s->alpha_test.test);
    uam_gfxi_x8(x, &s->alpha_test.func);
    uam_gfxi_xf(x, &s->alpha_test.ref, 1);
    uam_gfxi_x8(x, &s->stencil_test);
    for (unsigned i = 0; i < 2; i++) {
        uam_gfx_stencil *t = &s->stencil[i];
        uam_gfxi_x8(x, &t->func);
        uam_gfxi_x8(x, &t->ref);
        uam_gfxi_x8(x, &t->mask);
        uam_gfxi_x8(x, &t->keep);
        uam_gfxi_x8(x, &t->fail);
        uam_gfxi_x8(x, &t->zfail);
        uam_gfxi_x8(x, &t->zpass);
    }
    uam_gfx_blend *b = &s->blend;
    uam_gfxi_x8(x, &b->on);
    uam_gfxi_x8(x, &b->op_rgb);
    uam_gfxi_x8(x, &b->op_a);
    uam_gfxi_x8(x, &b->src_rgb);
    uam_gfxi_x8(x, &b->dst_rgb);
    uam_gfxi_x8(x, &b->src_a);
    uam_gfxi_x8(x, &b->dst_a);
    uam_gfxi_xf(x, b->constant, 4);
    for (unsigned i = 0; i < UAM_GFX_MAX_COLOR; i++)
        uam_gfxi_x8(x, &s->color_keep[i]);
}

static void stream(uam_gfxi_io *x, uam_gfx_stream *t)
{
    uam_gfxi_x64(x, &t->addr);
    uam_gfxi_x32(x, &t->stride);
    uam_gfxi_x32(x, &t->divisor);
    uam_gfxi_x8(x, &t->type);
    uam_gfxi_x8(x, &t->ncomp);
    uam_gfxi_x8(x, &t->endian);
}

static void texture(uam_gfxi_io *x, uam_gfx_texture *t)
{
    uam_gfxi_x64(x, &t->addr);
    uam_gfxi_x32(x, &t->pitch);
    uam_gfxi_x32(x, &t->face_pitch);
    uam_gfxi_x16(x, &t->w);
    uam_gfxi_x16(x, &t->h);
    uam_gfxi_x8(x, &t->format);
    uam_gfxi_x8(x, &t->layout);
    uam_gfxi_x8(x, &t->endian);
    uam_gfxi_x8(x, &t->shape);
    uam_gfxi_x8(x, &t->levels);
    uam_gfxi_x8(x, &t->wrap_s);
    uam_gfxi_x8(x, &t->wrap_t);
    uam_gfxi_x8(x, &t->mag);
    uam_gfxi_x8(x, &t->min);
    uam_gfxi_x8(x, &t->mip);
    uam_gfxi_x8(x, &t->lod_clamp);
    for (unsigned i = 0; i < 4; i++)
        uam_gfxi_x8(x, &t->remap[i]);
    uam_gfxi_xf(x, &t->lod_bias, 1);
    uam_gfxi_xf(x, &t->lod_min, 1);
    uam_gfxi_xf(x, &t->lod_max, 1);
    uam_gfxi_xf(x, t->border, 4);
}

/* The parts in their order: RASTER, OUTPUT, the surfaces (the depth surface last), the vertex
 * streams, the textures. */
#define SURFACES (UAM_GFX_MAX_COLOR + 1u)

unsigned uam_gfxi_part(unsigned n, uint8_t *index)
{
    *index = 0;
    if (n < 2)
        return n ? UAM_GFX_REC_OUTPUT : UAM_GFX_REC_RASTER;
    n -= 2;
    const unsigned type = n < SURFACES ? UAM_GFX_REC_SURFACE
                        : n < SURFACES + UAM_GFX_MAX_INPUTS ? UAM_GFX_REC_STREAM
                                                            : UAM_GFX_REC_TEXTURE;
    *index = (uint8_t)(type == UAM_GFX_REC_SURFACE ? n : type == UAM_GFX_REC_STREAM ? n - SURFACES
                                                       : n - SURFACES - UAM_GFX_MAX_INPUTS);
    return type;
}

unsigned uam_gfxi_part_of(unsigned type, unsigned index)
{
    for (unsigned n = 0; n < UAM_GFXI_PARTS; n++) {
        uint8_t i;
        if (uam_gfxi_part(n, &i) == type && i == index)
            return n;
    }
    return UAM_GFXI_PARTS;
}

void uam_gfxi_x_part(uam_gfxi_io *x, uam_gfx_state *s, unsigned n)
{
    uint8_t i;
    switch (uam_gfxi_part(n, &i)) {
    case UAM_GFX_REC_RASTER:  raster(x, s); break;
    case UAM_GFX_REC_OUTPUT:  output(x, s); break;
    case UAM_GFX_REC_SURFACE:
        uam_gfxi_x_surface(x, i < UAM_GFX_MAX_COLOR ? &s->color[i] : &s->depth);
        break;
    case UAM_GFX_REC_STREAM:  stream(x, &s->stream[i]); break;
    default:                  texture(x, &s->tex[i]); break;
    }
}

void uam_gfxi_x_ins(uam_gfxi_io *x, uam_gfx_ins *in)
{
    uint8_t scale = x->out ? (uint8_t)in->scale : 0, none = 0;
    uam_gfxi_x8(x, &in->op);
    uam_gfxi_x8(x, &scale);
    in->scale = (int8_t)(scale < 128 ? scale : scale - 256);
    uam_gfxi_x8(x, &in->sat);
    uam_gfxi_x8(x, &in->prec);
    uam_gfxi_x8(x, &in->file);
    uam_gfxi_x8(x, &in->mask);
    uam_gfxi_x16(x, &in->dst);
    uam_gfxi_x8(x, &in->cc_write);
    uam_gfxi_x8(x, &in->cc_test);
    uam_gfxi_x8(x, &in->cc_reg);
    uam_gfxi_x8(x, &in->cc_swz);
    uam_gfxi_x8(x, &in->unit);
    uam_gfxi_x8(x, &in->target);
    uam_gfxi_x16(x, &in->jump);
    for (unsigned i = 0; i < 3; i++) {
        uam_gfx_src *s = &in->src[i];
        uam_gfxi_x16(x, &s->index);
        uam_gfxi_x8(x, &s->file);
        uam_gfxi_x8(x, &s->swz);
        uam_gfxi_x8(x, &s->abs);
        uam_gfxi_x8(x, &s->neg);
        uam_gfxi_x8(x, &s->rel);
        uam_gfxi_x8(x, &none);
    }
}

void uam_gfxi_x_draw(uam_gfxi_io *x, uam_gfxi_draw_rec *d)
{
    uint8_t none = 0;
    uam_gfxi_x16(x, &d->vp);
    uam_gfxi_x16(x, &d->fp);
    uam_gfxi_x8(x, &d->prim);
    uam_gfxi_x8(x, &d->ninputs);
    uam_gfxi_x8(x, &d->has_fixed);
    uam_gfxi_x8(x, &d->index.type);
    uam_gfxi_x8(x, &d->index.endian);
    for (unsigned i = 0; i < 3; i++)
        uam_gfxi_x8(x, &none);
    uam_gfxi_x32(x, &d->count);
    uam_gfxi_x32(x, &d->first);
    uam_gfxi_x32(x, &d->instance);
    uam_gfxi_x64(x, &d->index.addr);
}

/* ---- bits --------------------------------------------------------------------------------------- */

/* The bits of [lo, hi) that lie in word k. */
static uint64_t part_mask(unsigned k, unsigned lo, unsigned hi)
{
    uint64_t m = UINT64_MAX;
    if (lo > k * 64)
        m &= UINT64_MAX << (lo - k * 64);
    if (hi < k * 64 + 64)
        m &= UINT64_MAX >> (k * 64 + 64 - hi);
    return m;
}
bool uam_gfxi_bits_all(const uint64_t *w, unsigned lo, unsigned hi)
{
    for (unsigned k = lo / 64; k * 64 < hi; k++)
        if (~w[k] & part_mask(k, lo, hi))
            return false;
    return true;
}
bool uam_gfxi_bits_any(const uint64_t *w, unsigned lo, unsigned hi)
{
    for (unsigned k = lo / 64; k * 64 < hi; k++)
        if (w[k] & part_mask(k, lo, hi))
            return true;
    return false;
}
static void bits_put(uint64_t *w, unsigned lo, unsigned hi, bool on)
{
    for (unsigned k = lo / 64; k * 64 < hi; k++) {
        const uint64_t m = part_mask(k, lo, hi);
        w[k] = on ? w[k] | m : w[k] & ~m;
    }
}

/* ---- the image ------------------------------------------------------------------------------------ */

void uam_gfxi_image_clear(uam_gfxi_image *m)
{
    for (size_t i = 0; i < m->nbuckets; i++)
        for (uam_gfxi_page *p = m->bucket[i], *next; p; p = next) {
            next = p->next;
            free(p->b);
            free(p);
        }
    free(m->bucket);
    *m = (uam_gfxi_image){ .limit = m->limit };
}

static size_t slot(uint64_t base, size_t nbuckets)
{
    return (size_t)((base / UAM_GFXI_PAGE * UINT64_C(0x9E3779B97F4A7C15)) >> 32) & (nbuckets - 1);
}

static void *take(uam_gfxi_image *m, size_t n)
{
    void *p = m->full || (m->limit && m->used + n > m->limit) ? NULL : calloc(1, n);
    if (p)
        m->used += n;
    else
        m->full = true;
    return p;
}

static bool grow(uam_gfxi_image *m)
{
    const size_t n = m->nbuckets ? 2 * m->nbuckets : 256;
    uam_gfxi_page **b = calloc(n, sizeof *b);
    if (!b) {
        m->full = true;
        return false;
    }
    for (size_t i = 0; i < m->nbuckets; i++)
        for (uam_gfxi_page *p = m->bucket[i], *next; p; p = next) {
            next = p->next;
            const size_t k = slot(p->base, n);
            p->next = b[k];
            b[k] = p;
        }
    free(m->bucket);
    m->bucket = b;
    m->nbuckets = n;
    return true;
}

uam_gfxi_page *uam_gfxi_image_page(uam_gfxi_image *m, uint64_t addr, bool make)
{
    const uint64_t base = addr & ~(uint64_t)(UAM_GFXI_PAGE - 1);
    if (m->last && m->last->base == base)
        return m->last;
    uam_gfxi_page *p = m->nbuckets ? m->bucket[slot(base, m->nbuckets)] : NULL;
    while (p && p->base != base)
        p = p->next;
    if (p || !make)
        return p ? (m->last = p) : NULL;
    if ((m->npages >= m->nbuckets && !grow(m)) || !(p = take(m, sizeof *p)))
        return NULL;
    p->base = base;
    p->next = m->bucket[slot(base, m->nbuckets)];
    m->bucket[slot(base, m->nbuckets)] = p;
    m->npages++;
    return m->last = p;
}

/* The page with room for what differs from byte to byte; NULL: `full`. */
static uam_gfxi_page *open_page(uam_gfxi_image *m, uint64_t addr)
{
    uam_gfxi_page *p = uam_gfxi_image_page(m, addr, true);
    if (!p || p->b)
        return p;
    if (!(p->b = take(m, sizeof *p->b)))
        return NULL;
    if (p->hole)
        memset(p->b->hole, 0xFF, sizeof p->b->hole);
    p->hole = false;
    return p;
}

/* The part of [addr, addr + n) in addr's page. */
static unsigned in_page(uint64_t addr, size_t n)
{
    const unsigned room = UAM_GFXI_PAGE - (unsigned)(addr % UAM_GFXI_PAGE);
    return n < room ? (unsigned)n : room;
}

void uam_gfxi_image_set(uam_gfxi_image *m, uint64_t addr, const uint8_t *bytes, uint8_t value,
                        size_t n)
{
    for (unsigned k; n; addr += k, n -= k, bytes = bytes ? bytes + k : NULL) {
        k = in_page(addr, n);
        uam_gfxi_page *p = open_page(m, addr);
        if (!p)
            return;
        const unsigned lo = (unsigned)(addr % UAM_GFXI_PAGE);
        if (bytes)
            memcpy(p->b->data + lo, bytes, k);
        else
            memset(p->b->data + lo, value, k);
        bits_put(p->b->known, lo, lo + k, true);
        bits_put(p->b->hole, lo, lo + k, false);
    }
}

/* [addr, addr + n) is a hole, or nothing is known of it. */
static void blank(uam_gfxi_image *m, uint64_t addr, size_t n, bool hole)
{
    for (unsigned k; n; addr += k, n -= k) {
        k = in_page(addr, n);
        uam_gfxi_page *p = uam_gfxi_image_page(m, addr, hole);
        if (!p) {
            if (hole)
                return;
            continue;
        }
        if (k == UAM_GFXI_PAGE && p->b) {
            free(p->b);
            p->b = NULL;
            m->used -= sizeof *p->b;
        }
        if (k == UAM_GFXI_PAGE) {
            p->hole = hole;
            continue;
        }
        if (!p->b && p->hole == hole)
            continue;
        if (!(p = open_page(m, addr)))
            return;
        const unsigned lo = (unsigned)(addr % UAM_GFXI_PAGE);
        bits_put(p->b->known, lo, lo + k, false);
        bits_put(p->b->hole, lo, lo + k, hole);
    }
}
void uam_gfxi_image_hole(uam_gfxi_image *m, uint64_t addr, size_t n) { blank(m, addr, n, true); }
void uam_gfxi_image_forget(uam_gfxi_image *m, uint64_t addr, size_t n) { blank(m, addr, n, false); }

bool uam_gfxi_image_read(uam_gfxi_image *m, uint64_t addr, void *buf, size_t n, uint64_t *unknown)
{
    uint8_t *out = buf;
    if (n && addr > UINT64_MAX - (n - 1))
        return false;
    for (unsigned k; n; addr += k, n -= k, out += k) {
        k = in_page(addr, n);
        const uam_gfxi_page *p = uam_gfxi_image_page(m, addr, false);
        const unsigned lo = (unsigned)(addr % UAM_GFXI_PAGE);
        if (p && (p->b ? uam_gfxi_bits_any(p->b->hole, lo, lo + k) : p->hole))
            return false;
        if (p && p->b && uam_gfxi_bits_all(p->b->known, lo, lo + k)) {
            memcpy(out, p->b->data + lo, k);
            continue;
        }
        for (unsigned i = 0; i < k; i++) {
            const bool known = p && p->b && (p->b->known[(lo + i) / 64] >> (lo + i) % 64 & 1);
            out[i] = known ? p->b->data[lo + i] : 0;
            *unknown += !known;
        }
    }
    return true;
}
