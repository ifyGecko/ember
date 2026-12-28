/*
 * uam/gfx.h - 3D drawing for device models: surfaces in the memory a device reaches, clears,
 * and textured, blended triangles rasterised by a deterministic software rasteriser, the
 * reference (docs/gfx.md).
 *
 * A device model of a 3D accelerator decodes its guest's commands and calls this library to
 * draw. The library knows no device, no machine and no host graphics interface: it reads and
 * writes surfaces through two callbacks the device gives it (its DMA; in a test, an array),
 * and when a call returns, memory holds everything it did.
 *
 *     uam_gfx *g = uam_gfx_create(&(uam_gfx_mem){ my_read, my_write, dev });
 *     uam_gfx_clear(g, &state, UAM_GFX_CLEAR_COLOR(0) | UAM_GFX_CLEAR_DEPTH, rgba, ~0u);
 *     uam_gfx_draw(g, &state, NULL, NULL, NULL, &(uam_gfx_draw_info){
 *         .prim = UAM_GFX_TRIANGLES, .count = 3, .ninputs = 2, .inputs = verts }, &counts);
 *
 * State. All of it is given with every call (uam_gfx_state) and none is kept: a context
 * holds working memory only, so a device saves its own registers and nothing of the
 * library's. In every structure here zero means off or the default, so that a caller that
 * clears a structure and sets what it knows gets the same drawing from a later version with
 * more members.
 *
 * Determinism. One call sequence over one memory gives the same bytes and the same counts on
 * every host (docs/gfx.md, "Determinism"). That holds while the calling thread's
 * floating-point environment is the default one: round to nearest, subnormals kept.
 *
 * Threads. A context is used by one thread at a time; contexts are independent.
 *
 * The library is its own (libuam-gfx.a, inside libuam.a): a program that does not call it
 * links none of it.
 *
 * Dependencies: common.h, access.h.
 */
#ifndef UAM_GFX_H
#define UAM_GFX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "uam/access.h"
#include "uam/common.h"

typedef struct uam_gfx uam_gfx;

/* ---- limits ------------------------------------------------------------------------- */

#define UAM_GFX_MAX_DIM     16384u   /* a surface's largest width and height */
#define UAM_GFX_MAX_COLOR   4u       /* colour targets */
#define UAM_GFX_MAX_INPUTS  16u      /* four-component inputs of a vertex */
#define UAM_GFX_MAX_ATTRS   16u      /* four-component attributes of a triangle */
#define UAM_GFX_MAX_UNITS   16u      /* texture units */
#define UAM_GFX_VIEWPORT_MAX 32768.0f  /* no edge of a viewport lies further from 0 */

/* ---- memory and surfaces ------------------------------------------------------------- */

/* How the library reaches memory: n bytes in memory order; false: the access failed. */
typedef struct uam_gfx_mem {
    bool (*read)(void *ctx, uint64_t addr, void *buf, size_t n);
    bool (*write)(void *ctx, uint64_t addr, const void *buf, size_t n);
    void *ctx;
} uam_gfx_mem;

/* Pixel formats, named from the most significant bits of the pixel's word down. An integer of n
 * bits is 0 .. 2^n - 1 for 0..1. Those marked + can be drawn to; all but the depth formats are a
 * texture's. */
typedef enum uam_gfx_format {
    UAM_GFX_NONE = 0,       /* no surface */
    UAM_GFX_A8R8G8B8,       /* + colour: a 32-bit word */
    UAM_GFX_RGBA32F,        /* + colour: four binary32 words, R at the lowest address */
    UAM_GFX_D16,            /* + depth: a 16-bit word, 0..65535 for 0..1 */
    UAM_GFX_D24S8,          /* + depth in bits 31:8 of a 32-bit word, the stencil value in 7:0 */
    /* L is R, G and B at once; a component that is not there is 0, and A is 1 */
    UAM_GFX_A8B8G8R8,       /* + 32-bit words */
    UAM_GFX_R8G8B8A8,
    UAM_GFX_B8G8R8A8,
    UAM_GFX_R5G6B5,         /* + 16-bit words */
    UAM_GFX_A1R5G5B5,
    UAM_GFX_R5G5B5A1,
    UAM_GFX_A4R4G4B4,
    UAM_GFX_L8,             /* a byte. From here on textures only */
    UAM_GFX_A8,             /* a byte */
    UAM_GFX_A8L8,           /* a 16-bit word */
    UAM_GFX_L16,            /* a 16-bit word */
    UAM_GFX_R8,             /* a byte */
    UAM_GFX_G8R8,           /* a 16-bit word */
    UAM_GFX_G16R16,         /* a 32-bit word */
    UAM_GFX_R16F,           /* binary16 words, R at the lowest address */
    UAM_GFX_RG16F,
    UAM_GFX_RGBA16F,
    UAM_GFX_R32F,           /* a binary32 word */
    /* blocks of 4 x 4 texels (docs/gfx.md, "Compressed blocks"): two colours of 5, 6 and 5 bits and
     * two bits a texel that mix them */
    UAM_GFX_BC1,            /* 8 bytes: that, and texels that are not there (A is 0) */
    UAM_GFX_BC2,            /* 16 bytes: four bits of alpha a texel first */
    UAM_GFX_BC3,            /* 16 bytes: two alphas and three bits a texel that mix them first */
} uam_gfx_format;

typedef enum uam_gfx_layout {
    UAM_GFX_LINEAR = 0,     /* pixel (x, y) at addr + y * pitch + x * the pixel's size */
    UAM_GFX_SWIZZLED,       /* at addr + uam_gfx_swizzled(x, y, w, h) * its size; w and h are powers
                             * of 2, and there is no pitch */
    UAM_GFX_PACKED,         /* textures only: at addr + (y * w + x) * its size, w each level's own;
                             * there is no pitch */
} uam_gfx_layout;

typedef struct uam_gfx_surface {
    uint64_t addr;          /* of pixel (0, 0): the top left one */
    uint32_t pitch;         /* bytes from a row to the next, at least a row's bytes; LINEAR only */
    uint16_t w, h;          /* pixels, 1 .. UAM_GFX_MAX_DIM */
    uint8_t  format;        /* enum uam_gfx_format */
    uint8_t  layout;        /* enum uam_gfx_layout */
    uint8_t  endian;        /* byte order of each word: UAM_ACC_LE or UAM_ACC_BE */
} uam_gfx_surface;

typedef struct uam_gfx_rect { uint16_t x, y, w, h; } uam_gfx_rect;

/* Bytes a pixel of the format, or a block; 0: not a format. */
size_t   uam_gfx_format_size(unsigned format);
/* Texels a side of a block of the format: 4, or 1 for a pixel; 0: not a format. */
unsigned uam_gfx_format_block(unsigned format);

/* The number of pixel (x, y) in a swizzled image of w x h, powers of 2: the bits of x and y in
 * turn, x's lowest at the bottom, as long as both have some; above them what is left of the longer
 * one. For a device that moves pixels itself. */
uint32_t uam_gfx_swizzled(unsigned x, unsigned y, unsigned w, unsigned h);

/* ---- state ----------------------------------------------------------------------------- */

/* When a value passes: value OP the stored one. */
enum uam_gfx_func {
    UAM_GFX_NEVER, UAM_GFX_LESS, UAM_GFX_EQUAL, UAM_GFX_LEQUAL,
    UAM_GFX_GREATER, UAM_GFX_NOTEQUAL, UAM_GFX_GEQUAL, UAM_GFX_ALWAYS,
};

/* Which triangles are dropped: a set. */
enum uam_gfx_cull { UAM_GFX_CULL_NONE = 0, UAM_GFX_CULL_FRONT = 1, UAM_GFX_CULL_BACK = 2 };

/* Which triangles face front: those whose vertices run counter-clockwise, or clockwise, on
 * the surface seen with row 0 at the top. */
enum uam_gfx_front { UAM_GFX_FRONT_CCW, UAM_GFX_FRONT_CW };

/* The clip volume's z: -w <= z <= w, or 0 <= z <= w. */
enum uam_gfx_clip_z { UAM_GFX_CLIP_Z_SYMMETRIC, UAM_GFX_CLIP_Z_ZERO };

/* The vertex of a triangle that gives its flat attributes. */
enum uam_gfx_provoking { UAM_GFX_PROVOKING_LAST, UAM_GFX_PROVOKING_FIRST };

/* Where the clip volume lands on the surface, in pixels: clip x/w from -1 to 1 goes from x
 * to x + w, y/w from y to y + h, and z from its near to its far limit from zmin to zmax.
 * w and h may be negative: a volume whose y points up is drawn upright on a surface whose
 * row 0 is its top with y = the height and h = minus the height. */
typedef struct uam_gfx_viewport { float x, y, w, h, zmin, zmax; } uam_gfx_viewport;

/* The depth test. Off (or with no depth surface): every pixel passes, none is written. */
typedef struct uam_gfx_depth {
    uint8_t test;           /* 1: compare each pixel's depth with the surface's */
    uint8_t write;          /* 1: a pixel that passes stores its depth */
    uint8_t func;           /* enum uam_gfx_func */
} uam_gfx_depth;

/* Added to a triangle's depth before anything looks at it: slope * m + steps * r, where m is how
 * much the depth changes from a pixel to the next along x or along y, the larger of the two, and
 * r one step of the depth surface's integers. The sum is held within 0..1. Both finite. */
typedef struct uam_gfx_offset { float slope, steps; } uam_gfx_offset;

/* The alpha test: colour 0's alpha OP ref, as the fragment stage gives it, not clamped or rounded.
 * A pixel that fails is not drawn and changes nothing. */
typedef struct uam_gfx_alpha {
    uint8_t test;           /* 1: on */
    uint8_t func;           /* enum uam_gfx_func */
    float   ref;
} uam_gfx_alpha;

/* What becomes of a stored stencil value v. */
enum uam_gfx_stencil_op {
    UAM_GFX_STENCIL_KEEP = 0, UAM_GFX_STENCIL_ZERO,
    UAM_GFX_STENCIL_REPLACE,                                /* ref */
    UAM_GFX_STENCIL_INCR, UAM_GFX_STENCIL_DECR,             /* v + 1, v - 1; 255 and 0 stay */
    UAM_GFX_STENCIL_INVERT,                                 /* every bit turned */
    UAM_GFX_STENCIL_INCR_WRAP, UAM_GFX_STENCIL_DECR_WRAP,   /* 255 becomes 0, 0 becomes 255 */
};

/* The stencil test for one facing: (ref & mask) OP (stored & mask). */
typedef struct uam_gfx_stencil {
    uint8_t func;           /* enum uam_gfx_func */
    uint8_t ref;
    uint8_t mask;           /* bits compared: 255 for all */
    uint8_t keep;           /* bits of the stored value that nothing changes, a clear neither: the
                             * complement of a write mask, 0 for all written */
    uint8_t fail;           /* enum uam_gfx_stencil_op, for a pixel that fails this test, */
    uint8_t zfail;          /* that passes it and fails the depth test, */
    uint8_t zpass;          /* and that passes both (a depth test that is off is passed) */
} uam_gfx_stencil;

/* Off, or with a depth surface that has no stencil: every pixel passes, none is changed. */
enum uam_gfx_stencil_test {
    UAM_GFX_STENCIL_OFF = 0,
    UAM_GFX_STENCIL_ON,         /* stencil[0] for every triangle */
    UAM_GFX_STENCIL_TWO_SIDED,  /* stencil[0] for those that face front, [1] for the others */
};

/* A factor of a blend equation. S is the drawn colour, D the stored one, C the constant; a COLOR
 * factor is another one for each component, and for alpha the alpha one. */
enum uam_gfx_blend_factor {
    UAM_GFX_BLEND_ZERO = 0,         UAM_GFX_BLEND_ONE,
    UAM_GFX_BLEND_SRC_COLOR,        UAM_GFX_BLEND_ONE_MINUS_SRC_COLOR,
    UAM_GFX_BLEND_SRC_ALPHA,        UAM_GFX_BLEND_ONE_MINUS_SRC_ALPHA,
    UAM_GFX_BLEND_DST_COLOR,        UAM_GFX_BLEND_ONE_MINUS_DST_COLOR,
    UAM_GFX_BLEND_DST_ALPHA,        UAM_GFX_BLEND_ONE_MINUS_DST_ALPHA,
    UAM_GFX_BLEND_CONST_COLOR,      UAM_GFX_BLEND_ONE_MINUS_CONST_COLOR,
    UAM_GFX_BLEND_CONST_ALPHA,      UAM_GFX_BLEND_ONE_MINUS_CONST_ALPHA,
    UAM_GFX_BLEND_SRC_ALPHA_SAT,    /* the smaller of S.a and 1 - D.a; for alpha 1 */
};

enum uam_gfx_blend_op {
    UAM_GFX_BLEND_ADD = 0,          /* S * src + D * dst */
    UAM_GFX_BLEND_SUB,              /* S * src - D * dst */
    UAM_GFX_BLEND_RSUB,             /* D * dst - S * src */
    UAM_GFX_BLEND_MIN,              /* the smaller of S and D: no factors */
    UAM_GFX_BLEND_MAX,
};

/* Blending: what is written is made of the drawn colour and the stored one (docs/gfx.md, to the
 * bit). One equation for the colour and one for alpha, the same for every target. */
typedef struct uam_gfx_blend {
    uint8_t on;             /* bit i: colour target i is blended; else the drawn colour is written */
    uint8_t op_rgb, op_a;   /* enum uam_gfx_blend_op */
    uint8_t src_rgb, dst_rgb, src_a, dst_a;     /* enum uam_gfx_blend_factor */
    float   constant[4];    /* R G B A */
} uam_gfx_blend;

/* What one element of a vertex stream is: words of one size, a word a component. */
enum uam_gfx_vtype {
    UAM_GFX_V_NONE = 0,     /* no stream */
    UAM_GFX_V_F32,          /* binary32 */
    UAM_GFX_V_F16,          /* binary16 */
    UAM_GFX_V_SNORM16,      /* signed 16 bits: v / 32767, not below -1 */
    UAM_GFX_V_SINT16,       /* signed 16 bits: v */
    UAM_GFX_V_UNORM8,       /* a byte: v / 255 */
    UAM_GFX_V_UINT8,        /* a byte: v */
    UAM_GFX_V_SNORM_10_11_11, /* one 32-bit word, z in bits 31:22, y in 21:11, x in 10:0,
                             * signed: v / 511, 1023, 1023, not below -1; ncomp is 3 */
};

/* Vertex input i in the memory the device reaches: element n lies at addr + n * stride (modulo
 * 2^64). Components an element does not have are 0, 0, 0, 1. */
typedef struct uam_gfx_stream {
    uint64_t addr;
    uint32_t stride;        /* bytes from an element to the next; 0: one for all */
    uint32_t divisor;       /* 0: element n is vertex n's; d: every vertex of a draw takes
                             * element `instance` / d */
    uint8_t  type;          /* enum uam_gfx_vtype */
    uint8_t  ncomp;         /* components, 1 .. 4 */
    uint8_t  endian;        /* byte order of each word: UAM_ACC_LE or UAM_ACC_BE */
} uam_gfx_stream;

/* The shape of a texture. (3D: a program can name it; no texture has it yet.) */
enum uam_gfx_target { UAM_GFX_TEX_1D, UAM_GFX_TEX_2D, UAM_GFX_TEX_3D, UAM_GFX_TEX_CUBE };

/* What lies past an edge of a texture. */
enum uam_gfx_wrap {
    UAM_GFX_WRAP_REPEAT = 0,    /* the image again */
    UAM_GFX_WRAP_MIRROR,        /* the image turned round, then again */
    UAM_GFX_WRAP_CLAMP,         /* the texel at the edge */
    UAM_GFX_WRAP_BORDER,        /* the border's colour */
};

/* Texels a sample takes from a level: the one it lies in, or the 2 x 2 around it, weighted. */
enum uam_gfx_filter { UAM_GFX_FILTER_NEAREST = 0, UAM_GFX_FILTER_LINEAR };

/* Levels a sample takes: the first; the nearest one; the two around it, weighted. */
enum uam_gfx_mip { UAM_GFX_MIP_NONE = 0, UAM_GFX_MIP_NEAREST, UAM_GFX_MIP_LINEAR };

/* What a component of a sample is: the one of its place, a named one of the texel, 0 or 1. */
enum uam_gfx_remap {
    UAM_GFX_REMAP_SAME = 0, UAM_GFX_REMAP_R, UAM_GFX_REMAP_G, UAM_GFX_REMAP_B, UAM_GFX_REMAP_A,
    UAM_GFX_REMAP_ZERO, UAM_GFX_REMAP_ONE,
};

/* A texture unit of the fragment stage: an image in the memory the device reaches, and how it is
 * sampled (docs/gfx.md, "Textures", to the bit).
 *
 * Level n is max(w >> n, 1) x max(h >> n, 1) texels. Level 0 begins at addr; each other one a
 * row after the last row of the one before; `pitch` is from a row to the next in all of
 * them. Without a pitch (SWIZZLED, PACKED) a level begins where the one before ends. Of a
 * compressed format all this counts blocks: a quarter of the level's texels a side, rounded up.
 * A cube is six such images, +x -x +y -y +z -z, face_pitch bytes from one to the next. */
typedef struct uam_gfx_texture {
    uint64_t addr;
    uint32_t pitch;         /* bytes, at least those of level 0's row; LINEAR only */
    uint32_t face_pitch;    /* cube: bytes */
    uint16_t w, h;          /* texels of level 0, 1 .. UAM_GFX_MAX_DIM; 1D: h is 1; cube: w is h */
    uint8_t  format;        /* enum uam_gfx_format; UAM_GFX_NONE: the unit has no texture, and all
                             * of its samples are 0, 0, 0, 1 */
    uint8_t  layout;        /* enum uam_gfx_layout */
    uint8_t  endian;        /* byte order of each word: UAM_ACC_LE or UAM_ACC_BE. A compressed block
                             * is the same bytes with either */
    uint8_t  shape;         /* enum uam_gfx_target, but 3D */
    uint8_t  levels;        /* how many there are; 0: one. None comes after that of one texel,
                             * whatever this says */
    uint8_t  wrap_s, wrap_t;    /* enum uam_gfx_wrap, for x and y; a cube's faces end at their
                             * edges and do not look at these */
    uint8_t  mag, min;      /* enum uam_gfx_filter, for a level of detail up to 0, and above */
    uint8_t  mip;           /* enum uam_gfx_mip */
    uint8_t  lod_clamp;     /* 1: the level of detail stays within lod_min .. lod_max */
    uint8_t  remap[4];      /* enum uam_gfx_remap, for x, y, z, w of a sample */
    float    lod_bias;      /* added to the level of detail, before the limits */
    float    lod_min, lod_max;
    float    border[4];     /* R G B A */
} uam_gfx_texture;

/* Plain data. */
typedef struct uam_gfx_state {
    uam_gfx_surface  color[UAM_GFX_MAX_COLOR];
    uam_gfx_surface  depth;         /* format UAM_GFX_NONE: no depth surface */
    uint8_t          ncolor;        /* colour targets used, from color[0] on: 0 to all; no
                                     * gaps */
    uint8_t          scissor_on;    /* 1: only pixels inside `scissor` are touched */
    uint8_t          cull;          /* enum uam_gfx_cull, a set */
    uint8_t          front;         /* enum uam_gfx_front */
    uint8_t          clip_z;        /* enum uam_gfx_clip_z */
    uint8_t          provoking;     /* enum uam_gfx_provoking */
    uint32_t         flat;          /* bit i: attribute i is flat, not interpolated */
    uam_gfx_rect     scissor;
    uam_gfx_viewport viewport;
    uam_gfx_depth    depth_test;
    uam_gfx_stream   stream[UAM_GFX_MAX_INPUTS];    /* vertex input i from memory */
    uam_gfx_texture  tex[UAM_GFX_MAX_UNITS];        /* what fragment programs sample */
    uam_gfx_offset   depth_offset;
    uam_gfx_alpha    alpha_test;
    uint8_t          stencil_test;  /* enum uam_gfx_stencil_test */
    uam_gfx_stencil  stencil[2];    /* front, back */
    uam_gfx_blend    blend;
    uint8_t          color_keep[UAM_GFX_MAX_COLOR];     /* components of target i that nothing
                                     * changes, a clear neither: bit 0 for R .. bit 3 for A */
} uam_gfx_state;

/* ---- drawing ----------------------------------------------------------------------------- */

/* Shader programs and their constants: uam/gfx_ir.h. A NULL program is a fixed stage:
 *   vertex    input 0 is the position in clip space, input i + 1 is attribute i
 *   fragment  colour 0 is attribute 0, or 1, 1, 1, 1 where the vertex stage gives none; the
 *             other colours are 0, 0, 0, 1, as those a program does not write
 * Colour i goes to colour target i. */
typedef struct uam_gfx_program uam_gfx_program;
typedef struct uam_gfx_consts  uam_gfx_consts;

enum uam_gfx_prim {
    UAM_GFX_TRIANGLES,          /* (0 1 2) (3 4 5) ... */
    UAM_GFX_TRIANGLE_STRIP,     /* (0 1 2) (2 1 3) (2 3 4) ...: every one turns as the first */
    UAM_GFX_TRIANGLE_FAN,       /* (0 1 2) (0 2 3) ... */
};

/* What an index is. */
enum uam_gfx_index_type { UAM_GFX_INDEX_NONE = 0, UAM_GFX_INDEX_U16, UAM_GFX_INDEX_U32 };

/* An index buffer in the memory the device reaches: `count` numbers without a gap, each the number
 * of a vertex. */
typedef struct uam_gfx_indices {
    uint64_t addr;          /* of the draw's first index; index i is i words on, modulo 2^64 */
    uint8_t  type;          /* enum uam_gfx_index_type; NONE: vertex i of the draw is number i */
    uint8_t  endian;        /* byte order of each word: UAM_ACC_LE or UAM_ACC_BE */
} uam_gfx_indices;

/* The vertices of a draw. Triangle i's first vertex, for flat attributes, is vertex 3i, i or
 * i + 1 of a list, a strip or a fan, and its last 3i + 2, i + 2 or i + 2. Vertices that
 * complete no triangle are ignored.
 *
 * Input i of a vertex comes from the first of these that there is: stream i of the state; the
 * vertex's vector i of `inputs`, for i < ninputs; vector i of `fixed`; 0, 0, 0, 1. Without a
 * vertex program, one of the first three must give input 0.
 *
 * With an index buffer, the draw's vertex i (above) is the vertex whose number is index i, for the
 * streams: element first + that number, modulo 2^32, so `first` moves every index. Any number is
 * taken: an element where there is no memory is a failed read like any other. `inputs` has
 * no indexed vertices, so ninputs is 0 then. */
typedef struct uam_gfx_draw_info {
    uint8_t      prim;          /* enum uam_gfx_prim */
    uint8_t      ninputs;       /* vectors a vertex in `inputs`, 0 .. UAM_GFX_MAX_INPUTS */
    uint32_t     count;         /* vertices; with an index buffer, indices */
    const float *inputs;        /* count * ninputs * 4 values: vertex after vertex, input
                                 * after input, x y z w */
    uint32_t     first;         /* the first vertex's number in the streams (modulo 2^32) */
    uint32_t     instance;      /* for streams with a divisor */
    const float *fixed;         /* NULL, or UAM_GFX_MAX_INPUTS * 4 values: one of each input for
                                 * every vertex */
    uam_gfx_indices index;      /* zero: none */
} uam_gfx_draw_info;

/* What a call did. */
typedef struct uam_gfx_counts {
    uint64_t samples;           /* pixels drawn: they passed every test, none was killed */
    uint64_t faults;            /* memory accesses that failed */
    uint64_t fault_addr;        /* the first one's address */
    uint64_t stopped;           /* runs of a program ended by UAM_GFX_MAX_STEPS (gfx_ir.h) */
} uam_gfx_counts;

/* A context over `mem` (copied). NULL: out of memory, or a callback is missing. */
uam_gfx   *uam_gfx_create(const uam_gfx_mem *mem);
void       uam_gfx_destroy(uam_gfx *g);     /* NULL: nothing */

/* What uam_gfx_clear clears: a set. */
#define UAM_GFX_CLEAR_COLOR(i)  (1u << (i))     /* colour target i */
#define UAM_GFX_CLEAR_DEPTH     (1u << 8)
#define UAM_GFX_CLEAR_STENCIL   (1u << 9)

/* Fill the named surfaces of `s`, inside its scissor. Colour targets take rgba (converted as
 * a drawn colour is); a depth surface takes the depth bits of zs, a word of its format (the
 * low 16 bits for D16, bits 31:8 for D24S8), and the stencil, which D24S8 alone has, bits 7:0;
 * bits that are not named stay. Of the state only the surfaces, the scissor, color_keep and
 * stencil[0].keep are read: what these two keep stays as well. `rgba` may be NULL when no
 * colour is named. */
uam_status uam_gfx_clear(uam_gfx *g, const uam_gfx_state *s, unsigned what,
                         const float rgba[4], uint32_t zs);

/* Draw. vp and fp are NULL (above) or programs of their stage; k is their constants, or NULL:
 * all 0. `out`, if not NULL, is what the draw did.
 *
 * Both calls return UAM_ERR_INVALID, with nothing done, for a state, a set or a draw outside
 * what this header describes, and UAM_ERR_FAULT when a memory access failed: a failed read
 * gave zeros and what would have been written there was dropped, and the rest was done. */
uam_status uam_gfx_draw(uam_gfx *g, const uam_gfx_state *s, const uam_gfx_program *vp,
                        const uam_gfx_program *fp, const uam_gfx_consts *k,
                        const uam_gfx_draw_info *d, uam_gfx_counts *out);

/* ---- reading a surface back ---------------------------------------------------------------- */

/* The pixels of `r` (NULL: the whole surface) into out, `stride` bytes from a row to the
 * next (at least 4 * the width, a multiple of 4), rows top to bottom. A colour surface gives
 * 0xAARRGGBB, each component brought to 0..255, to nearest, which is a frame for uam_video_frame
 * (video.h, UAM_PIXEL_XRGB8888); a depth
 * surface gives its words. UAM_ERR_INVALID, nothing written: the surface or the rectangle is
 * not one, the format is a texture's only, or the stride is too small. UAM_ERR_FAULT: pixels
 * that could not be read are 0. */
uam_status uam_gfx_read(uam_gfx *g, const uam_gfx_surface *s, const uam_gfx_rect *r,
                        uint32_t *out, size_t stride);

#endif /* UAM_GFX_H */
