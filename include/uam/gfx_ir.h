/*
 * uam/gfx_ir.h - The shader programs of the 3D library (uam/gfx.h): a small instruction set
 * of ember's own for a vertex and a fragment stage, its checker, and programs made from it
 * (docs/gfx.md, "Shader programs", defines every operation to the bit).
 *
 * A device model decodes its guest's microcode into uam_gfx_ins and makes a program of them:
 *
 *     char why[128];
 *     uam_gfx_program *vp = uam_gfx_program_create(&(uam_gfx_code){
 *         .stage = UAM_GFX_STAGE_VERTEX, .ins = ins, .nins = n }, why, sizeof why);
 *     if (!vp)
 *         ...the reason is in `why`: "instruction 7 (MAD): source 2: ..."
 *     uam_gfx_draw(g, &state, vp, fp, &consts, &draw, &counts);
 *     uam_gfx_program_destroy(vp);
 *
 * Code may come from a hostile guest. The checker refuses what is not described here, and a
 * program that was made touches its own registers and constants only, and always ends. A
 * program holds a copy of its code, does not change, and may be used by several contexts and
 * threads at once. It is not guest state: a device makes it again from the microcode after a
 * restore.
 *
 * Registers are vectors of four binary32 components, x y z w. An instruction reads up to three
 * sources, each with a swizzle, then |v|, then -v; computes; scales, saturates and rounds the
 * result; and writes the components of its mask whose condition holds.
 *
 * Dependencies: gfx.h.
 */
#ifndef UAM_GFX_IR_H
#define UAM_GFX_IR_H

#include "uam/gfx.h"

/* ---- limits (ember's own) ------------------------------------------------------------------ */

#define UAM_GFX_MAX_INS       4096u  /* instructions, and literals, of a program */
#define UAM_GFX_MAX_TEMPS     64u    /* temporary registers */
#define UAM_GFX_MAX_CONSTS    1024u  /* constants a stage can name */
#define UAM_GFX_MAX_ADDRS     2u     /* address registers */
#define UAM_GFX_MAX_CONDS     2u     /* condition registers */
#define UAM_GFX_MAX_NEST      16u    /* blocks (IF, LOOP) inside each other */
#define UAM_GFX_MAX_CALLS     8u     /* calls inside each other; one more ends the program */
#define UAM_GFX_MAX_STEPS     65536u /* instructions a run executes before it is stopped */

/* ---- registers ------------------------------------------------------------------------------- */

enum uam_gfx_stage { UAM_GFX_STAGE_VERTEX, UAM_GFX_STAGE_FRAGMENT };

enum uam_gfx_file {
    UAM_GFX_FILE_NONE = 0,  /* source: not used. Destination: only the condition is written */
    UAM_GFX_FILE_TEMP,      /* read and written; 0, 0, 0, 0 at the start */
    UAM_GFX_FILE_INPUT,     /* read: a vertex's inputs, a pixel's attributes (below) */
    UAM_GFX_FILE_CONST,     /* read: uam_gfx_consts */
    UAM_GFX_FILE_LITERAL,   /* read: the program's own vectors, uam_gfx_code.lits */
    UAM_GFX_FILE_OUTPUT,    /* written (below) */
    UAM_GFX_FILE_ADDR,      /* integers: a value written becomes floor(v) within -32768 ..
                             * 32767, a NaN 0; read as that number; 0 at the start */
};

/* A vertex program's inputs are the vertex's, 0 .. UAM_GFX_MAX_INPUTS - 1. A fragment
 * program's are the attributes, 0 .. UAM_GFX_MAX_ATTRS - 1, and: */
#define UAM_GFX_IN_WINDOW   16u     /* the pixel's centre x and y, its depth 0..1, 1 / clip w */
#define UAM_GFX_IN_FACE     17u     /* 1 in all components for a front face, else -1 */

/* A vertex program's outputs: 0, 0, 0, 1 where it writes none. */
#define UAM_GFX_OUT_POSITION 0u         /* in clip space */
#define UAM_GFX_OUT_ATTR(i)  (1u + (i)) /* attribute i */
/* A fragment program's. */
#define UAM_GFX_OUT_COLOR(i) (i)        /* colour target i; 0, 0, 0, 1 where it writes none */
#define UAM_GFX_OUT_DEPTH    4u         /* x is the pixel's depth, 0..1; the triangle's where it
                                         * writes none */
#define UAM_GFX_MAX_OUTPUTS  17u        /* of either stage */

/* A swizzle: which component each of x, y, z, w is taken from, 2 bits each from bit 0 up.
 * Zero is x in all four: write UAM_GFX_XYZW for a register as it is. */
#define UAM_GFX_SWZ(x, y, z, w) ((x) | (y) << 2 | (z) << 4 | (w) << 6)
#define UAM_GFX_XYZW            UAM_GFX_SWZ(0, 1, 2, 3)

/* A register index from an address register: component c of address register a is added to
 * `index`. For constants and inputs; past the file's end the source is 0, 0, 0, 0. */
#define UAM_GFX_REL(a, c)       (1u + 4u * (a) + (c))

typedef struct uam_gfx_src {
    uint16_t index;
    uint8_t  file;          /* enum uam_gfx_file */
    uint8_t  swz;           /* UAM_GFX_SWZ */
    uint8_t  abs, neg;      /* 1: the sign bit cleared; then 1: turned */
    uint8_t  rel;           /* 0, or UAM_GFX_REL */
} uam_gfx_src;

/* ---- instructions ---------------------------------------------------------------------------- */

/* a, b, c: the sources. "Each": component by component. "x of a": one value, from the swizzled
 * a's x (and b's), written to every component of the mask. */
enum uam_gfx_op {
    UAM_GFX_OP_END = 0,     /* the program ends, for the pixels that run here */
    /* each */
    UAM_GFX_OP_MOV,         /* a, bits as they are */
    UAM_GFX_OP_ADD, UAM_GFX_OP_MUL,
    UAM_GFX_OP_MAD,         /* a * b, rounded, + c */
    UAM_GFX_OP_MIN, UAM_GFX_OP_MAX,
    UAM_GFX_OP_FRC,         /* a - floor(a), below 1 */
    UAM_GFX_OP_FLR,         /* floor(a) */
    UAM_GFX_OP_DIV,         /* a / b */
    UAM_GFX_OP_LRP,         /* a * b + (1 - a) * c */
    /* one value from vectors, to every component */
    UAM_GFX_OP_DP2, UAM_GFX_OP_DP3, UAM_GFX_OP_DP4,
    UAM_GFX_OP_DPH,         /* DP3 + w of b */
    /* vectors */
    UAM_GFX_OP_NRM,         /* a over the length of its xyz */
    UAM_GFX_OP_LIT,         /* lighting factors from a: 1, diffuse, specular, 1 */
    /* one value from x of a (and x of b) */
    UAM_GFX_OP_RCP,         /* 1 / a */
    UAM_GFX_OP_RSQ,         /* 1 / square root of a */
    UAM_GFX_OP_EX2, UAM_GFX_OP_LG2,
    UAM_GFX_OP_POW,         /* a to the b */
    UAM_GFX_OP_SIN, UAM_GFX_OP_COS,         /* of radians */
    /* each: 1 where a OP b, else 0 */
    UAM_GFX_OP_SLT, UAM_GFX_OP_SGE, UAM_GFX_OP_SEQ, UAM_GFX_OP_SNE, UAM_GFX_OP_SGT,
    UAM_GFX_OP_SLE,
    UAM_GFX_OP_SEL,         /* b where a is not 0, else c; bits as they are */
    /* fragment stage: the difference to the pixel beside (right - left) or below
     * (lower - upper) in the 2 x 2 block */
    UAM_GFX_OP_DDX, UAM_GFX_OP_DDY,
    /* texture `unit` at a.xyz; it is of shape `target`, or 0, 0, 0, 1 (gfx.h) */
    UAM_GFX_OP_TEX,         /* the level from the block's differences (vertex stage: 0) */
    UAM_GFX_OP_TXB,         /* fragment stage: that level + a.w */
    UAM_GFX_OP_TXL,         /* level a.w */
    UAM_GFX_OP_TXP,         /* at a.xyz / a.w */
    UAM_GFX_OP_TXD,         /* the level from the differences b and c */
    /* 32 bits as one register component: PK to every component, UP from the bits of x of a */
    UAM_GFX_OP_PK2H, UAM_GFX_OP_UP2H,       /* x, y as binary16 */
    UAM_GFX_OP_PK2US, UAM_GFX_OP_UP2US,     /* x, y: 0..65535 for 0..1 */
    UAM_GFX_OP_PK4B, UAM_GFX_OP_UP4B,       /* x y z w: 0..255 for -128/127 .. 1 */
    UAM_GFX_OP_PK4UB, UAM_GFX_OP_UP4UB,     /* x y z w: 0..255 for 0..1 */
    /* flow: where the condition holds (cc_test) for any of the four components it names */
    UAM_GFX_OP_IF, UAM_GFX_OP_ELSE, UAM_GFX_OP_ENDIF,
    UAM_GFX_OP_LOOP,        /* a: x times, a counter from y in steps of z (docs/gfx.md) */
    UAM_GFX_OP_ENDLOOP,
    UAM_GFX_OP_BRK,         /* leave the innermost loop */
    UAM_GFX_OP_BRA,         /* vertex stage: go to instruction `jump`, in the same block */
    UAM_GFX_OP_CALL,        /* run from instruction `jump`, outside every block, to RET */
    UAM_GFX_OP_RET,         /* outside a call: as END */
    UAM_GFX_OP_KIL,         /* fragment stage: the pixel is not drawn */
    UAM_GFX_OP_COUNT
};

/* How a result is rounded after its operation. */
enum uam_gfx_prec {
    UAM_GFX_PREC_F32 = 0,
    UAM_GFX_PREC_F16,       /* to binary16, to nearest, a tie to even */
    UAM_GFX_PREC_FX12,      /* to a multiple of 1/1024, a tie up, within -2 .. 2 - 1/1024 */
};

/* A test of a component of a condition register, which remembers whether the value last
 * written was below, equal to or above 0, or a NaN: that one passes TRUE and NE only.
 * Condition registers start as if 0 was written. */
enum uam_gfx_cc {
    UAM_GFX_CC_TRUE = 0, UAM_GFX_CC_LT, UAM_GFX_CC_EQ, UAM_GFX_CC_LE, UAM_GFX_CC_GT,
    UAM_GFX_CC_NE, UAM_GFX_CC_GE, UAM_GFX_CC_FALSE,
};

/* One instruction. What its operation does not use is zero, or the program is refused. */
typedef struct uam_gfx_ins {
    uint8_t     op;         /* enum uam_gfx_op */
    /* the result: value * 2^scale, then clamped to 0..1 (a NaN is 0), then rounded */
    int8_t      scale;      /* -3 .. 3 */
    uint8_t     sat;        /* 1: clamp */
    uint8_t     prec;       /* enum uam_gfx_prec */
    /* where it goes */
    uint8_t     file;       /* enum uam_gfx_file */
    uint8_t     mask;       /* bit 0 for x .. bit 3 for w */
    uint16_t    dst;
    /* the condition: component i is written where condition register cc_reg's component
     * cc_swz[i] passes cc_test */
    uint8_t     cc_write;   /* 0, or 1 + the condition register that takes the written components */
    uint8_t     cc_test;    /* enum uam_gfx_cc */
    uint8_t     cc_reg;
    uint8_t     cc_swz;     /* UAM_GFX_SWZ */
    uint8_t     unit;       /* texture unit */
    uint8_t     target;     /* enum uam_gfx_target */
    uint16_t    jump;       /* BRA, CALL: an instruction's index */
    uam_gfx_src src[3];
} uam_gfx_ins;

/* ---- programs -------------------------------------------------------------------------------- */

typedef struct uam_gfx_code {
    uint8_t            stage;   /* enum uam_gfx_stage */
    uint32_t           nins;    /* 1 .. UAM_GFX_MAX_INS; running past the last one is END */
    uint32_t           nlits;   /* 0 .. UAM_GFX_MAX_INS */
    const uam_gfx_ins *ins;
    const float       *lits;    /* nlits * 4 values */
} uam_gfx_code;

/* The constants of a draw, four values each. One that a program names and that is not there
 * is 0, 0, 0, 0. */
struct uam_gfx_consts {
    const float *vertex, *fragment;
    uint32_t     nvertex, nfragment;
};

/* Is this a program? UAM_ERR_INVALID: no, and `why` (n bytes, may be NULL) says where and
 * what, cut to fit. */
uam_status uam_gfx_program_check(const uam_gfx_code *code, char *why, size_t n);

/* A program from a copy of the code. NULL: refused, as above, or out of memory. */
uam_gfx_program *uam_gfx_program_create(const uam_gfx_code *code, char *why, size_t n);
void             uam_gfx_program_destroy(uam_gfx_program *p);   /* NULL: nothing */

/* What p was made of, for a renderer that translates it: the code but its instructions (ins is
 * NULL; lits hold as long as p does), and instruction i of code.nins. */
uam_gfx_code     uam_gfx_program_code(const uam_gfx_program *p);
uam_gfx_ins      uam_gfx_program_ins(const uam_gfx_program *p, uint32_t i);

/* Run a program once without a draw: for tests, and for a device that needs a value and no
 * picture. `inputs` holds ninputs vectors; the others are 0, 0, 0, 1. outputs[0 ..
 * UAM_GFX_MAX_OUTPUTS - 1] are all written. A fragment program runs on a block of four equal
 * pixels, so its differences are 0; its depth starts as z of input UAM_GFX_IN_WINDOW. There is
 * no memory here, so no unit has a texture. k may be NULL. Returns a set of the flags. */
#define UAM_GFX_RUN_KILLED  1u      /* KIL took the pixel */
#define UAM_GFX_RUN_STOPPED 2u      /* stopped after UAM_GFX_MAX_STEPS instructions */
unsigned uam_gfx_program_run(const uam_gfx_program *p, const uam_gfx_consts *k,
                             const float *inputs, unsigned ninputs, float (*outputs)[4]);

#endif /* UAM_GFX_IR_H */
