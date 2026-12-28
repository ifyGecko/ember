/*
 * gfxtoy_regs.h - The registers of gfxtoy (gfxtoy.h), for the device and for its guest
 * (tests/firmware/gfxtest.c). 32 bits each, at offsets from the device's base.
 */
#ifndef GFXTOY_REGS_H
#define GFXTOY_REGS_H

#define GFXTOY_SIZE         0x200u

#define GFXTOY_ID           0x000u  /* read only: GFXTOY_ID_VALUE */
#define GFXTOY_STATUS       0x004u  /* GFXTOY_BUSY; a 1 written to DONE or ERROR clears it */
#define GFXTOY_ENABLE       0x008u  /* DONE and ERROR: raise the interrupt line */
#define GFXTOY_COMMAND      0x00Cu  /* write only: starts one */
#define GFXTOY_ERROR_CODE   0x010u  /* read only: of the last ERROR */
#define GFXTOY_FAULT_ADDR   0x014u  /* read only: the first address of the last memory fault */
#define GFXTOY_SAMPLES      0x018u  /* read only: pixels the last DRAW drew */
#define GFXTOY_FRAMES       0x01Cu  /* read only: PRESENTs since reset */
/* The target. A depth surface has the colour surface's size; DEPTH_FORMAT 0: there is none. */
#define GFXTOY_COLOR_ADDR   0x020u
#define GFXTOY_COLOR_PITCH  0x024u
#define GFXTOY_COLOR_SIZE   0x028u  /* GFXTOY_WH */
#define GFXTOY_COLOR_FORMAT 0x02Cu  /* GFXTOY_FMT */
#define GFXTOY_DEPTH_ADDR   0x030u
#define GFXTOY_DEPTH_PITCH  0x034u
#define GFXTOY_DEPTH_FORMAT 0x038u
#define GFXTOY_CLEAR_COLOR  0x040u  /* 0xAARRGGBB */
#define GFXTOY_CLEAR_DEPTH  0x044u  /* a word of the depth format */
#define GFXTOY_CLEAR_WHAT   0x048u  /* bit 0 the colour, bit 1 the depth */
/* How pixels are written. */
#define GFXTOY_DEPTH_TEST   0x050u  /* bit 0 test, bit 1 write, bits 6:4 enum uam_gfx_func */
#define GFXTOY_BLEND        0x054u  /* bit 0 on, bits 7:4 source and 11:8 stored factor */
#define GFXTOY_CULL         0x058u  /* enum uam_gfx_cull; a front face runs counter-clockwise */
/* The vertex stream: INPUT[i] says where in an element vertex input i is. */
#define GFXTOY_VERTEX_ADDR   0x060u
#define GFXTOY_VERTEX_STRIDE 0x064u
#define GFXTOY_VERTEX_COUNT  0x068u /* vertices, or indices: up to GFXTOY_MAX_VERTICES */
#define GFXTOY_PRIMITIVE     0x06Cu /* enum uam_gfx_prim */
/* The texture: unit 0, 2D. TEXTURE_FORMAT 0: there is none. */
#define GFXTOY_TEXTURE_ADDR    0x070u
#define GFXTOY_TEXTURE_PITCH   0x074u
#define GFXTOY_TEXTURE_SIZE    0x078u
#define GFXTOY_TEXTURE_FORMAT  0x07Cu
/* bit 0 mag, 1 min, 3:2 mip, 5:4 wrap_s, 7:6 wrap_t, 11:8 levels */
#define GFXTOY_TEXTURE_SAMPLER 0x080u
/* A program in memory, for LOAD_VERTEX and LOAD_FRAGMENT. */
#define GFXTOY_CODE_ADDR    0x090u
#define GFXTOY_CODE_SIZE    0x094u  /* bits 15:0 instructions, 31:16 literals */
/* The index buffer: the numbers of the vertices to draw. INDEX_FORMAT 0: they are 0, 1, 2, ... */
#define GFXTOY_INDEX_ADDR   0x0C0u
#define GFXTOY_INDEX_FORMAT 0x0C4u  /* GFXTOY_FMT(enum uam_gfx_index_type, 0, be) */
#define GFXTOY_VERTEX_FIRST 0x0C8u  /* added to every number */
#define GFXTOY_INPUT(i)     (0x0A0u + 4u * (i))     /* GFXTOY_INPUTS of them, GFXTOY_IN */
/* GFXTOY_CONSTS vectors of binary32, for both stages */
#define GFXTOY_CONST(i)     (0x100u + 4u * (i))

#define GFXTOY_ID_VALUE     0x00010001u
#define GFXTOY_INPUTS       8u
#define GFXTOY_CONSTS       16u

#define GFXTOY_WH(w, h)     ((w) | (h) << 16)
/* enum uam_gfx_format, enum uam_gfx_layout, 1 for big-endian words */
#define GFXTOY_FMT(format, layout, be) ((format) | (layout) << 8 | (be) << 16)
/* enum uam_gfx_vtype (0: no input), components, bytes from the element's start */
#define GFXTOY_IN(type, ncomp, offset) ((offset) | (type) << 16 | (ncomp) << 24)

/* STATUS and ENABLE. */
#define GFXTOY_BUSY         1u      /* a command is under way */
#define GFXTOY_DONE         2u      /* one ended */
#define GFXTOY_ERROR        4u      /* one was refused or met a fault: ERROR_CODE */

/* COMMAND. */
#define GFXTOY_CLEAR         1u
#define GFXTOY_DRAW          2u
#define GFXTOY_PRESENT       3u     /* the colour surface is what is shown from now on */
#define GFXTOY_LOAD_VERTEX   4u     /* take the vertex program at CODE_ADDR; CODE_SIZE 0: none */
#define GFXTOY_LOAD_FRAGMENT 5u

/* ERROR_CODE. */
#define GFXTOY_E_COMMAND    1u      /* no such command, or one while BUSY: nothing done */
#define GFXTOY_E_STATE      2u      /* the registers describe nothing it can draw: nothing done */
#define GFXTOY_E_PROGRAM    3u      /* no program; the stage has none from now on */
#define GFXTOY_E_MEMORY     4u      /* an access failed: FAULT_ADDR; the rest was done */

/* Its limits. */
#define GFXTOY_MAX_DIM      1024u   /* a target's width and height */
#define GFXTOY_MAX_VERTICES 4096u
#define GFXTOY_MAX_INS      256u
#define GFXTOY_MAX_LITS     64u

/* A program in memory: its instructions, then its literals (four binary32 words each). An
 * instruction is GFXTOY_INS_BYTES: the members of uam_gfx_ins (uam/gfx_ir.h) in their order, one
 * byte or a 16-bit word each, and a byte of 0 after each source. Words are little-endian: a guest
 * that is little-endian keeps an array of uam_gfx_ins. */
#define GFXTOY_INS_BYTES    40u

#endif /* GFXTOY_REGS_H */
