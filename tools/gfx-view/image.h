/*
 * image.h - Pixels and texels of the 3D library's formats (uam/gfx.h) as arrays the host's
 * graphics interface takes: rows from the top, without gaps, R G B A.
 */
#ifndef GFX_VIEW_IMAGE_H
#define GFX_VIEW_IMAGE_H

#include "uam/gfx.h"

/* What the texels of an array are. */
typedef enum gv_kind {
    GV_UNORM8,      /* four bytes */
    GV_UNORM16,     /* four 16-bit words */
    GV_HALF,        /* four binary16 */
    GV_FLOAT,       /* four binary32 */
    GV_565, GV_5551, GV_4444,   /* a 16-bit word, R at the top and A at the bottom */
    GV_DEPTH16,     /* a 16-bit word */
    GV_DEPTH24S8,   /* a 32-bit word: the depth above the stencil value */
    GV_KINDS
} gv_kind;
size_t gv_kind_size(gv_kind k);

/* Bytes of memory from the first to after the last. A surface or texture is well-formed here. */
uint64_t gv_surface_bytes(const uam_gfx_surface *s);
gv_kind  gv_surface_kind(const uam_gfx_surface *s);
/* Read the surface into px, w * h pixels of its kind: what cannot be read is zeros; and write it
 * from there, but for what is not there. False: out of memory. */
bool     gv_surface_load(const uam_gfx_mem *m, const uam_gfx_surface *s, void *px);
bool     gv_surface_store(const uam_gfx_mem *m, const uam_gfx_surface *s, const void *px);

/* The largest integer of each component, R G B A; 1 where there is none, or they are floats. */
void     gv_surface_top(const uam_gfx_surface *s, float top[4]);
/* A colour as the surface's pixels hold it: rounded to their bits, a NaN 0, as values. */
void     gv_surface_round(const uam_gfx_surface *s, const float rgba[4], float out[4]);

unsigned gv_texture_levels(const uam_gfx_texture *t);       /* how many there are, by t->levels */
static inline unsigned gv_level_side(unsigned n, unsigned level) { return n >> level ? n >> level : 1; }
uint64_t gv_texture_bytes(const uam_gfx_texture *t, unsigned levels);
gv_kind  gv_texture_kind(unsigned format);
/* Level `level` of face `face`, decoded into px, texels of gv_texture_kind; `raw` is
 * gv_texture_room bytes to work in. */
size_t   gv_texture_room(const uam_gfx_texture *t);
void     gv_texture_load(const uam_gfx_mem *m, const uam_gfx_texture *t, unsigned face,
                         unsigned level, void *px, uint8_t *raw);
/* The border's colour as a texel's. */
void     gv_texture_border(const uam_gfx_texture *t, float out[4]);

/* Element at of a stream (uam_gfx_stream), without its divisor, as x y z w. */
void     gv_element(const uam_gfx_stream *t, const uint8_t *bytes, float v[4]);
size_t   gv_element_bytes(const uam_gfx_stream *t);

uint32_t gv_word(const uint8_t *p, unsigned n, unsigned endian);

#endif /* GFX_VIEW_IMAGE_H */
