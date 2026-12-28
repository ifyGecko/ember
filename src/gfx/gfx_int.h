/*
 * gfx_int.h - Shared by the files of src/gfx: the arithmetic rules, the context, conversions
 * between values and pixels, and the steps of a draw.
 *
 * THE ARITHMETIC RULES. Every byte this library writes is the same on every host. It computes
 * in the host's binary32, which IEEE 754 makes the same everywhere for the operations used
 * here, as long as every file of src/gfx keeps to these rules (docs/gfx.md, "Determinism"):
 *
 *   1. float only, and only + - * / and comparisons. No double, no libm function, no
 *      <math.h>, no builtin: elem.c makes the square root and the other functions of these.
 *   2. No contraction: a * b + c is two roundings on every host. meson.build compiles these
 *      files with -fno-fast-math -ffp-contract=off, after every other flag, so that a
 *      builder's own flags do not undo it; the checks below refuse what the compiler lets us
 *      see. An AArch64 compiler fuses by default: this is the rule that breaks silently.
 *   3. FLT_EVAL_METHOD is 0: no excess precision (an x87 build is refused below).
 *   4. A NaN's sign and payload differ between hosts. None leaves the library: a NaN stored
 *      as a float is UAM_GFXI_NAN, a NaN converted to an integer is 0. A shader program can
 *      look at a register's bits, so there a NaN that arithmetic made becomes UAM_GFXI_NAN at
 *      once (uam_gfxi_canon); one that is only moved keeps its bits.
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
#include "uam/gfx_ir.h"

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

static inline float uam_gfxi_float(uint32_t b)
{
    float v;
    memcpy(&v, &b, sizeof v);
    return v;
}

/* A computed value, a NaN as the one pattern (rule 4). */
static inline float uam_gfxi_canon(float v)
{
    return v != v ? uam_gfxi_float(UAM_GFXI_NAN) : v;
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

/* The functions of shader programs (elem.c), for every value. A NaN they return is
 * UAM_GFXI_NAN. */
float    uam_gfxi_floor(float v);
float    uam_gfxi_sqrt(float v);            /* correctly rounded */
float    uam_gfxi_rsq(float v);
float    uam_gfxi_ex2(float v);
float    uam_gfxi_lg2(float v);
float    uam_gfxi_pow(float a, float b);
float    uam_gfxi_sin(float v);
float    uam_gfxi_cos(float v);
uint32_t uam_gfxi_to_half(float v);         /* to nearest, a tie to even */
float    uam_gfxi_from_half(uint32_t h);

/* ---- shader programs (ir.c, exec.c) ------------------------------------------------------- */

typedef struct uam_gfxi_ins {
    uam_gfx_ins i;
    uint16_t    to;         /* IF: its ELSE or ENDIF; ELSE: its ENDIF; LOOP: its ENDLOOP;
                             * ENDLOOP: its LOOP; BRA, CALL: the target */
    uint16_t    out;        /* the ELSE, ENDIF or ENDLOOP that ends the block it stands in; the
                             * number of instructions outside every block */
} uam_gfxi_ins;

struct uam_gfx_program {
    uint8_t      stage;
    bool         kills;             /* has a KIL */
    uint32_t     nins, nlits;
    uint32_t     ntemps;            /* temporaries it can touch */
    uint32_t     inputs, outputs;   /* registers it can read and write, a bit each */
    uint32_t     units;             /* texture units it names, a bit each */
    float       *lits;              /* after ins, in the same allocation */
    uam_gfxi_ins ins[];
};

/* The registers of a run of up to four invocations at once: a vertex in place 0, or the 2 x 2
 * block of pixels 0 1 / 2 3. [register][component][pixel]; everything is computed for all four
 * and written for those that run. */
#define UAM_GFXI_NIN (UAM_GFX_IN_FACE + 1)
typedef struct uam_gfxi_vm {
    float    in[UAM_GFXI_NIN][4][4];            /* set by the caller */
    float    out[UAM_GFX_MAX_OUTPUTS][4][4];
    float    temp[UAM_GFX_MAX_TEMPS][4][4];
    int32_t  addr[UAM_GFX_MAX_ADDRS][4][4];
    uint8_t  cond[UAM_GFX_MAX_CONDS][4][4];     /* one of exec.c's four classes */
    unsigned killed;                            /* pixels KIL took, a set */
    bool     stopped;                           /* after UAM_GFX_MAX_STEPS */
} uam_gfxi_vm;

/* Run p for the set `run` of places, of which those in `real` are wanted (the others are
 * there for differences). k may be NULL. Texture operations read the units of tex's draw; NULL:
 * there are none. */
void uam_gfxi_exec(uam_gfxi_vm *vm, const uam_gfx_program *p, const uam_gfx_consts *k,
                   uam_gfx *tex, unsigned run, unsigned real);

/* ---- formats (codec.c) ---------------------------------------------------------------------- */

/* Where R, G, B, A are. Integers: `bits` bits from `shift` up of the pixel's word; no bits: the
 * component is not there. Floats: component i is word i, for i < nfloat. A compressed format's
 * bits and shifts are its endpoints' (A: its alpha's bits), and a texel is in 1/`unit` of them. */
typedef struct uam_gfxi_codec {
    uint8_t size;                               /* bytes a pixel, or a block; 0: no colour format */
    uint8_t nfloat;                             /* 0: integers */
    uint8_t block;                              /* 1 to 3: blocks of 4 x 4 texels, BC1 to BC3 */
    struct { uint8_t shift, bits, unit; } c[4];
} uam_gfxi_codec;

const uam_gfxi_codec *uam_gfxi_codec_of(unsigned format);   /* NULL: not a colour format */
/* The value of a component that stands for 1. */
static inline uint32_t uam_gfxi_one(const uam_gfxi_codec *k, unsigned i)
{
    return k->c[i].bits ? ((UINT32_C(1) << k->c[i].bits) - 1) * k->c[i].unit : 1;
}
/* v of 0 .. one as an integer of 0 .. 255, to nearest (`one` is 255 or no tie comes of it). */
static inline uint32_t uam_gfxi_to_8(uint32_t v, uint32_t one)
{
    return (v * 510 + one) / (2 * one);
}
/* What a call can draw to. */
bool uam_gfxi_is_color(unsigned format);
bool uam_gfxi_is_depth(unsigned format);

/* For a target: a colour as a pixel's bytes; the components `keep` as the bits they are there. */
void uam_gfxi_encode(const uam_gfx_surface *s, const float rgba[4], uint8_t *px);
void uam_gfxi_keep_bytes(const uam_gfx_surface *s, unsigned keep, uint8_t *px);
/* For a texture, R, G, B, A as integers up to uam_gfxi_one or as a float's bits: a pixel's bytes;
 * texel (x, y) of a block's; the border's colour. */
void uam_gfxi_decode(const uam_gfxi_codec *k, unsigned endian, const uint8_t *px, uint32_t c[4]);
void uam_gfxi_decode_block(const uam_gfxi_codec *k, const uint8_t *b, unsigned x, unsigned y,
                           uint32_t c[4]);
void uam_gfxi_decode_border(const uam_gfxi_codec *k, const float rgba[4], uint32_t c[4]);

static inline bool uam_gfxi_power_of_2(unsigned v) { return v && !(v & (v - 1)); }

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

/* A well-formed surface of a known format. */
bool uam_gfxi_surface_ok(const uam_gfx_surface *s);
/* The pixels a call may touch: the used surfaces' common part inside the scissor, [x0, x1) x
 * [y0, y1), empty with x0 >= x1 or y0 >= y1. */
typedef struct uam_gfxi_area { int32_t x0, y0, x1, y1; } uam_gfxi_area;
uam_gfxi_area uam_gfxi_scissored(const uam_gfx_state *s, unsigned w, unsigned h);

/* The depth bits of a surface's word. */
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

/* ---- textures (tex.c) ------------------------------------------------------------------------ */

/* Up to LINE texels of a row of a level, decoded: a draw keeps the last ones it read. */
#define UAM_GFXI_LINE   16u
#define UAM_GFXI_LINES  512u
typedef struct uam_gfxi_line {
    bool     valid;
    uint8_t  unit, face, level;
    uint16_t x, y;                      /* the row, and which part of it, in LINEs */
    uint32_t bad;                       /* texels that could not be read and that no sample has
                                         * taken yet, a set */
    uint32_t c[UAM_GFXI_LINE][4];       /* R G B A: integers of the format, or a float's bits */
} uam_gfxi_line;

bool uam_gfxi_texture_ok(const uam_gfx_texture *t);     /* none, or a well-formed one */
void uam_gfxi_tex_begin(uam_gfx *g);                    /* a draw begins: forget the lines */
/* Call fn for the bytes of a well-formed texture's texels, piece by piece; none: not at all. */
void uam_gfxi_texture_spans(const uam_gfx_texture *t,
                            void (*fn)(void *ctx, uint64_t addr, uint64_t n), void *ctx);
/* What texture operation `in` gives the places `run` at the coordinates a, with TXD's
 * differences (NULL: those of a). Where nothing is written, r stays as it is. Changes a. */
void uam_gfxi_texture(uam_gfx *g, const uam_gfx_ins *in, float a[4][4], float dx[4][4],
                      float dy[4][4], unsigned run, float r[4][4]);

/* ---- the way out (output.c) ------------------------------------------------------------------- */

bool uam_gfxi_output_ok(const uam_gfx_state *s);        /* the state these read is well-formed */
/* The alpha test, for colour 0's alpha. */
bool uam_gfxi_alpha(const uam_gfx_state *s, float a);
/* The stencil and depth tests at the tile's pixel, with what they store. */
bool uam_gfxi_tests(uam_gfx *g, bool front, float z, unsigned tx, unsigned ty);
/* Write a pixel that passed: colour i to target i, blended and masked. */
void uam_gfxi_output(uam_gfx *g, const float rgba[UAM_GFX_MAX_COLOR][4], unsigned tx, unsigned ty);

/* ---- a draw (draw.c, vertex.c, raster.c) ----------------------------------------------------- */

#define UAM_GFXI_MAX_ATTR  UAM_GFX_MAX_ATTRS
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
    bool          front;    /* it faces front */
    float         offset;   /* added to its depth */
    uam_gfxi_area box;      /* pixels it may cover, inside the draw's area */
} uam_gfxi_poly;

/* Polygons are gathered in batches and drawn tile by tile, in their order inside each tile;
 * a batch's size changes no result. */
#define UAM_GFXI_POLYS   1024u
#define UAM_GFXI_VERTS   4096u
#define UAM_GFXI_PIECES  4096u

/* A vertex after the vertex stage: position and attributes. */
typedef struct uam_gfxi_corner {
    float p[4];
    float a[UAM_GFXI_MAX_ATTR][4];
} uam_gfxi_corner;

/* The last vertices of the draw, by their number: a strip's or a fan's is not run again. */
#define UAM_GFXI_CACHE     32u
/* Indices read at once. */
#define UAM_GFXI_INDICES   64u

/* What a capture (capture.c) hears of the calls: pointers, so that a program without one does not
 * link it. */
typedef struct uam_gfxi_tap {
    /* The draw in progress is about to begin: g's s, d, vp, fp, k and nattr. Of its vertices
     * `count` belong to whole triangles. */
    void (*draw)(uam_gfx *g, uint32_t count);
    void (*clear)(uam_gfx *g, const uam_gfx_state *s, unsigned what, const float *rgba, uint32_t zs);
    void (*wrote)(uam_gfx *g, uint64_t addr, const void *buf, size_t n, bool ok);
    void (*end)(uam_gfx *g);            /* end the capture; g->tap is NULL after it */
} uam_gfxi_tap;

struct uam_gfx {
    uam_gfx_mem    mem;
    uam_gfxi_tap  *tap;             /* NULL: no capture */
    bool           only;            /* uam_gfx_set_capture_only */
    uam_gfx_counts counts;          /* of the call in progress */
    /* the draw in progress */
    const uam_gfx_state *s;
    const uam_gfx_draw_info *d;
    const uam_gfx_program *vp, *fp; /* NULL: the fixed stage */
    const uam_gfx_consts *k;
    uam_gfxi_area  area;
    unsigned       nattr;           /* attributes the fragment stage reads: 0 to the last */
    uint32_t       ntaken;          /* of the draw's vertices, taken in their order */
    uint32_t       index[UAM_GFXI_INDICES];     /* the index buffer from a multiple of that on */
    struct { bool valid; uint32_t n; uam_gfxi_corner v; } cache[UAM_GFXI_CACHE];
    uam_gfxi_vm    vm;
    uint32_t       npolys, nverts, npieces;
    uam_gfxi_poly  polys[UAM_GFXI_POLYS];
    uam_gfxi_piece pieces[UAM_GFXI_PIECES];
    uam_gfxi_vert  verts[UAM_GFXI_VERTS];
    uam_gfxi_tile  color[UAM_GFX_MAX_COLOR], depth;
    uam_gfxi_line  lines[UAM_GFXI_LINES];
};

/* The number of the draw's next vertex: its place, or what the index buffer says (vertex.c). Asked
 * for only as often as triangles need: no index past the last whole one is read. `left` is how many
 * more will be, this one counted. */
uint32_t uam_gfxi_next_index(uam_gfx *g, uint32_t left);
bool uam_gfxi_indices_ok(const uam_gfx_indices *x);
/* Vertex number n, run through the vertex stage (vertex.c). */
void uam_gfxi_vertex(uam_gfx *g, uint32_t n, uam_gfxi_corner *v);
/* Whether the draw gives the vertex stage input i. */
bool uam_gfxi_has_input(const uam_gfx_state *s, const uam_gfx_draw_info *d, unsigned i);
bool uam_gfxi_stream_ok(const uam_gfx_stream *t);
size_t uam_gfxi_element_size(const uam_gfx_stream *t);     /* bytes read of a well-formed one */

/* Whether uam_gfx_draw and uam_gfx_clear take the call. */
bool uam_gfxi_draw_ok(const uam_gfx_state *s, const uam_gfx_program *vp, const uam_gfx_program *fp,
                      const uam_gfx_draw_info *d);
bool uam_gfxi_clear_ok(const uam_gfx_state *s, unsigned what, const float *rgba);

/* Draw the batch and empty it. */
void uam_gfxi_flush(uam_gfx *g);
/* The gathered corners [first, first + n) as a polygon: faces, culls, adds it to the batch or
 * drops its corners. */
void uam_gfxi_add_poly(uam_gfx *g, uint32_t first, unsigned n);

#endif /* UAM_GFX_INT_H */
