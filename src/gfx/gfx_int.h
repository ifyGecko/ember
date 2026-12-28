/*
 * gfx_int.h - Shared by the files of src/gfx: the arithmetic rules, the context, conversions
 * between values and pixels, and the steps of a draw.
 *
 * THE ARITHMETIC RULES. Every byte this library writes is the same on every host. It computes
 * in the host's binary32, which IEEE 754 makes the same everywhere for the operations used
 * here, as long as every file of src/gfx keeps to these rules (docs/gfx.md, "Determinism"):
 *
 *   1. float only, and only + - * / and comparisons (later the square root, which IEEE 754
 *      rounds correctly too). No double, no libm function, no <math.h>, no builtin.
 *   2. No contraction: a * b + c is two roundings on every host. meson.build compiles these
 *      files with -fno-fast-math -ffp-contract=off, after every other flag, so that a
 *      builder's own flags do not undo it; the checks below refuse what the compiler lets us
 *      see. An AArch64 compiler fuses by default: this is the rule that breaks silently.
 *   3. FLT_EVAL_METHOD is 0: no excess precision (an x87 build is refused below).
 *   4. A NaN's sign and payload differ between hosts. None leaves the library: a NaN stored
 *      as a float is UAM_GFXI_NAN, a NaN converted to an integer is 0.
 *   5. A float becomes an integer through uam_gfxi_unorm (exact, integer arithmetic) or a cast
 *      of a value already known to be in range; never a cast that could overflow, which
 *      C leaves undefined and hosts do differently.
 *   6. Whether a pixel is covered, and every comparison of depths, is decided on integers.
 *   7. Pixels are shaded from their own coordinates, never by adding a step to the pixel
 *      before, so that no result depends on where a tile or a loop begins.
 *   8. Triangles in the order given; a tile's result depends on nothing outside it.
 *
 * tests/gfx/arith-check.sh looks at the library's symbols and instructions for rules 1 and 2;
 * tests/unit/test_gfx.c compares hashes of frames.
 */
#ifndef UAM_GFX_INT_H
#define UAM_GFX_INT_H

#include <float.h>
#include <string.h>

#include "uam/gfx.h"

#if defined(__FAST_MATH__)
#error "src/gfx is not to be compiled with fast-math (rule 2)"
#endif
#if !defined(FLT_EVAL_METHOD) || FLT_EVAL_METHOD != 0
#error "src/gfx needs FLT_EVAL_METHOD == 0 (rule 3)"
#endif
#if FLT_RADIX != 2 || FLT_MANT_DIG != 24 || FLT_MAX_EXP != 128
#error "src/gfx needs binary32 as its float"
#endif

/* ---- values ------------------------------------------------------------------------------ */

#define UAM_GFXI_NAN UINT32_C(0x7FC00000)

static inline uint32_t uam_gfxi_bits(float v)
{
    uint32_t b;
    memcpy(&b, &v, sizeof b);
    return b;
}

/* The bits stored for a value (rule 4). */
static inline uint32_t uam_gfxi_store_bits(float v)
{
    return v != v ? UAM_GFXI_NAN : uam_gfxi_bits(v);
}

/* v * (2^bits - 1) for v clamped to 0..1, rounded to nearest, a tie up; NaN: 0. Exact. */
static inline uint32_t uam_gfxi_unorm(float v, unsigned bits)
{
    const uint32_t max = (UINT32_C(1) << bits) - 1;
    if (!(v > 0.0f))
        return 0;
    if (v >= 1.0f)
        return max;
    const uint32_t b = uam_gfxi_bits(v), e = b >> 23;   /* v = m * 2^-shift, shift >= 24 */
    const uint64_t m = (b & 0x7FFFFFu) | (e ? 0x800000u : 0);
    const unsigned shift = 150 - (e ? e : 1);
    return shift > 62 ? 0 : (uint32_t)((m * max + (UINT64_C(1) << (shift - 1))) >> shift);
}

/* A word of n bytes in the surface's byte order. */
static inline uint32_t uam_gfxi_get(const uint8_t *p, unsigned n, unsigned endian)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v |= (uint32_t)p[i] << 8 * (endian == UAM_ACC_BE ? n - 1 - i : i);
    return v;
}
static inline void uam_gfxi_put(uint8_t *p, unsigned n, unsigned endian, uint32_t v)
{
    for (unsigned i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> 8 * (endian == UAM_ACC_BE ? n - 1 - i : i));
}

/* ---- surfaces (surface.c) ------------------------------------------------------------------ */

/* A tile's side in pixels: even, so that a 2 x 2 block of pixels never spans two tiles. */
#define UAM_GFXI_TILE   64u
#define UAM_GFXI_MAX_PX 16u     /* the largest format's bytes a pixel */

/* One surface's part of the tile being drawn: its bytes as in memory, read a row at a time
 * when first touched, and written back from the first changed pixel to the last. */
typedef struct uam_gfxi_tile {
    const uam_gfx_surface *s;           /* NULL: no surface */
    unsigned bpp, x, y, w;              /* the tile's place and width on the surface */
    uint8_t  row[UAM_GFXI_TILE];        /* 0: not read, 1: read, 2: the read failed */
    uint8_t  lo[UAM_GFXI_TILE], hi[UAM_GFXI_TILE];   /* changed pixels [lo, hi) */
    uint8_t  px[UAM_GFXI_TILE * UAM_GFXI_TILE * UAM_GFXI_MAX_PX];
} uam_gfxi_tile;

bool uam_gfxi_is_color(unsigned format);
bool uam_gfxi_is_depth(unsigned format);
/* A well-formed surface of a known format. */
bool uam_gfxi_surface_ok(const uam_gfx_surface *s);
/* The pixels a call may touch: the used surfaces' common part inside the scissor, [x0, x1) x
 * [y0, y1), empty with x0 >= x1 or y0 >= y1. */
typedef struct uam_gfxi_area { int32_t x0, y0, x1, y1; } uam_gfxi_area;
uam_gfxi_area uam_gfxi_scissored(const uam_gfx_state *s, unsigned w, unsigned h);

/* A colour as the surface's bytes; depth bits of a surface's word, and back. */
void     uam_gfxi_encode(const uam_gfx_surface *s, const float rgba[4], uint8_t *px);
uint32_t uam_gfxi_depth_from(float z, unsigned format);

/* Bytes through the device's callbacks, a failure counted. */
bool uam_gfxi_read_mem(uam_gfx *g, uint64_t addr, void *buf, size_t n);
bool uam_gfxi_write_mem(uam_gfx *g, uint64_t addr, const void *buf, size_t n);

void uam_gfxi_tile_begin(uam_gfxi_tile *t, const uam_gfx_surface *s, unsigned x, unsigned y);
void uam_gfxi_tile_load(uam_gfx *g, uam_gfxi_tile *t, unsigned row);
void uam_gfxi_tile_end(uam_gfx *g, uam_gfxi_tile *t);
/* Pixel (x, y) of the tile, its row read. */
static inline uint8_t *uam_gfxi_tile_px(uam_gfx *g, uam_gfxi_tile *t, unsigned x, unsigned y)
{
    if (!t->row[y])
        uam_gfxi_tile_load(g, t, y);
    return t->px + (y * UAM_GFXI_TILE + x) * t->bpp;
}
static inline void uam_gfxi_tile_dirty(uam_gfxi_tile *t, unsigned x, unsigned y)
{
    if (x < t->lo[y])
        t->lo[y] = (uint8_t)x;
    if (x >= t->hi[y])
        t->hi[y] = (uint8_t)(x + 1);
}

/* ---- a draw (draw.c, raster.c) --------------------------------------------------------------- */

#define UAM_GFXI_MAX_ATTR  UAM_GFX_MAX_INPUTS
#define UAM_GFXI_MAX_POLY  10u  /* corners of a triangle cut by seven planes */
#define UAM_GFXI_SUB       256  /* window positions are in 1/256 of a pixel */

/* A corner ready to rasterise. */
typedef struct uam_gfxi_vert {
    int32_t x, y;           /* window position, 1/256 pixel */
    float   z, iw;          /* window depth, 1 / clip w */
    float   attr[UAM_GFXI_MAX_ATTR][4];
} uam_gfxi_vert;

/* One triangle of a polygon's fan, its corners turned so that `area` is positive. e[i] is the
 * edge opposite corner i: a * x + b * y + c is twice the area it spans with a point, positive
 * inside; `on`: a point on the edge is inside (the top-left rule). */
typedef struct uam_gfxi_piece {
    uint32_t v[3];          /* corners, in the batch's verts */
    int      sign;          /* 1, or -1: it turns against its polygon */
    int64_t  area;
    struct { int64_t a, b, c; bool on; } e[3];
} uam_gfxi_piece;

/* A triangle after clipping: a convex polygon as a fan of pieces. */
typedef struct uam_gfxi_poly {
    uint32_t      piece;    /* the first, in the batch's pieces */
    uint32_t      npieces;
    uam_gfxi_area box;      /* pixels it may cover, inside the draw's area */
} uam_gfxi_poly;

/* Polygons are gathered in batches and drawn tile by tile, in their order inside each tile;
 * a batch's size changes no result. */
#define UAM_GFXI_POLYS   1024u
#define UAM_GFXI_VERTS   4096u
#define UAM_GFXI_PIECES  4096u

struct uam_gfx {
    uam_gfx_mem    mem;
    uam_gfx_counts counts;          /* of the call in progress */
    /* the draw in progress */
    const uam_gfx_state *s;
    uam_gfxi_area  area;
    unsigned       nattr;           /* attributes the fragment stage reads */
    uint32_t       npolys, nverts, npieces;
    uam_gfxi_poly  polys[UAM_GFXI_POLYS];
    uam_gfxi_piece pieces[UAM_GFXI_PIECES];
    uam_gfxi_vert  verts[UAM_GFXI_VERTS];
    uam_gfxi_tile  color, depth;
};

/* Draw the batch and empty it. */
void uam_gfxi_flush(uam_gfx *g);
/* The gathered corners [first, first + n) as a polygon: faces, culls, adds it to the batch or
 * drops its corners. */
void uam_gfxi_add_poly(uam_gfx *g, uint32_t first, unsigned n);

#endif /* UAM_GFX_INT_H */
