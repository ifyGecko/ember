/*
 * glsl.h - A shader program of the 3D library (uam/gfx_ir.h) as the text of a GLSL 4.50 shader.
 * Text only: nothing here calls the host's graphics interface.
 */
#ifndef GFX_VIEW_GLSL_H
#define GFX_VIEW_GLSL_H

#include "uam/gfx_ir.h"

/* What of a draw's state is in the text, next to the programs: two draws that agree in it use one
 * shader. Compared as bytes. */
typedef struct gv_variant {
    uint32_t attrs;             /* attributes that go from the vertex to the fragment stage */
    uint32_t flat;              /* of these, those that are flat */
    uint8_t  shape[UAM_GFX_MAX_UNITS];      /* the unit's texture: 1 + enum uam_gfx_target; 0: none */
    uint8_t  remap[UAM_GFX_MAX_UNITS][4];   /* enum uam_gfx_remap */
    uint8_t  alpha;             /* the alpha test: 1 + enum uam_gfx_func; 0: off */
    uint8_t  ncolor;            /* colour targets */
    uint8_t  floats;            /* bit i: colour target i holds binary32 */
    uint8_t  blended;           /* bit i: target i is blended */
    uint8_t  edges;             /* 1: the sides of the viewport are clipped by the shader */
    uint8_t  white;             /* 1: no attribute 0: the fixed fragment stage draws 1, 1, 1, 1 */
} gv_variant;

/* What a program touches. */
typedef struct gv_uses {
    uint32_t inputs;            /* registers of INPUT it reads; all with an address register */
    uint32_t outputs;           /* of OUTPUT it writes */
    uint32_t units;             /* texture units it samples */
} gv_uses;
gv_uses gv_program_uses(const uam_gfx_program *p);

/* The shader's text (free it), or NULL: out of memory, or longer than GV_GLSL_MAX. p NULL: the
 * fixed stage. */
#define GV_GLSL_MAX (4u << 20)
char *gv_glsl_vertex(const uam_gfx_program *p, const gv_variant *v);
char *gv_glsl_fragment(const uam_gfx_program *p, const gv_variant *v);

/* The uniform blocks, std140. Vertex and fragment constants: GV_BIND_CONSTS + stage, a vector each. */
#define GV_BIND_CONSTS 0u
#define GV_BIND_DRAW   2u
typedef struct gv_draw_block {
    float   place[4];           /* clip x, y: times place.xy, plus w times place.zw */
    float   alpha_ref[4];       /* x */
    int32_t nconsts[4];         /* x: the vertex stage's, y: the fragment stage's */
    int32_t lod[UAM_GFX_MAX_UNITS][4];  /* in 1/256: bias, least, most; w: 1: the nearest level */
    float   size[UAM_GFX_MAX_UNITS][4]; /* width, height of level 0 */
    float   top[UAM_GFX_MAX_COLOR][4];  /* a target's largest integer of each component; 1: none */
} gv_draw_block;

extern const char gv_glsl_library[];    /* glsl_lib.c: the functions both stages use */

#endif /* GFX_VIEW_GLSL_H */
