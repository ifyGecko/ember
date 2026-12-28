/*
 * render.h - Drawing the calls of a stream (uam/gfx_stream.h) with the host's OpenGL. A renderer
 * takes what a player is given; the stream's memory is where it finds vertices and texels, and where
 * it puts pixels back when something else than itself is about to read them (docs/gfx-view.md).
 */
#ifndef GFX_VIEW_RENDER_H
#define GFX_VIEW_RENDER_H

#include "uam/gfx_stream.h"

typedef struct gv_render gv_render;

typedef struct gv_limits {          /* zero: the default */
    uint64_t gpu_bytes;             /* textures, surfaces and buffers kept, and the largest of one
                                     * (1 GiB) */
    double   draw_seconds;          /* a draw that takes longer is left off, where it can be cut (10) */
} gv_limits;

typedef struct gv_stats {
    uint64_t clears, draws, triangles;
    uint64_t skipped;       /* calls left out: too large, or the driver refused */
    uint64_t cut;           /* draws left off after draw_seconds */
    uint64_t shaders;       /* linked */
    uint64_t uploads;       /* textures and surfaces made from the stream's memory */
    uint64_t readbacks;     /* surfaces written back into it */
} gv_stats;

/* The current context's (gl.h). NULL: out of memory. `say` takes warnings, a line each, each kind
 * once. */
gv_render *gv_render_create(const uam_gfx_mem *mem, const gv_limits *limits,
                            void (*say)(const char *line));
/* After the reader, which tells it of the end of its programs. */
void       gv_render_destroy(gv_render *r);

/* A player's calls. */
void gv_render_reset(gv_render *r);
void gv_render_memory(gv_render *r, uint64_t addr, uint64_t n);
void gv_render_drop(gv_render *r, const uam_gfx_program *p);
void gv_render_clear(gv_render *r, const uam_gfx_state *s, unsigned what, const float rgba[4],
                     uint32_t zs);
void gv_render_draw(gv_render *r, const uam_gfx_state *s, const uam_gfx_program *vp,
                    const uam_gfx_program *fp, const uam_gfx_consts *k, const uam_gfx_draw_info *d);

/* Bring the surface's pixels into the stream's memory, if the renderer's are newer. */
void gv_render_store(gv_render *r, const uam_gfx_surface *s);
/* Draw the surface over the current window of w x h pixels, as large as fits. */
void gv_render_show(gv_render *r, const uam_gfx_surface *s, int w, int h);

/* The driver still works: false after it lost the context, with the reason said. */
bool gv_render_alive(gv_render *r);
const gv_stats *gv_render_stats(const gv_render *r);

#endif /* GFX_VIEW_RENDER_H */
