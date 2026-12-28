# 3D drawing: surfaces, triangles and a repeatable rasteriser

`uam/gfx.h` is a library for the author of a **3D accelerator's device model**. The device
decodes its guest's commands; the library draws. It clears surfaces, clips and rasterises
triangles, tests depth and writes pixels into the memory the device reaches, in software,
and gives **the same bytes on every host**.

It is not a device and not a kind of brick: it is called, as `uam/fp.h` is. It knows no
machine, no real part and no host graphics interface. A program that does not call it links
none of it, and no board, option or snapshot changes because it is there.

Contents: [status](#status) · [quick start](#quick-start) · [memory](#memory-and-surfaces) ·
[a draw](#what-a-draw-does) · [coverage](#coverage) · [values](#interpolation-and-depth) ·
[clears and reading back](#clears-and-reading-back) · [errors](#errors) ·
[determinism](#determinism) · [snapshots](#snapshots-and-replay) · [limits](#limits) ·
[later stages](#later-stages) · [tests](#tests)

## Status

There now: linear colour and depth surfaces, clears, triangle lists, strips and fans of
vertices already in clip space, clipping, viewport, scissor, culling, flat and
perspective-correct attributes, the depth test, one colour target, reading a surface back.
No shader programs, textures, stencil or blending yet: see [later stages](#later-stages).

## Quick start

```c
static bool dma_read(void *ctx, uint64_t addr, void *buf, size_t n);         /* false: failed */
static bool dma_write(void *ctx, uint64_t addr, const void *buf, size_t n);

uam_gfx *g = uam_gfx_create(&(uam_gfx_mem){ dma_read, dma_write, dev });

uam_gfx_state s = { 0 };                        /* zero: off, or the default */
s.ncolor = 1;
s.color[0] = (uam_gfx_surface){ .addr = fb, .pitch = 640 * 4, .w = 640, .h = 480,
                                .format = UAM_GFX_A8R8G8B8, .endian = UAM_ACC_BE };
s.viewport = (uam_gfx_viewport){ .x = 0, .y = 480, .w = 640, .h = -480, .zmin = 0, .zmax = 1 };

const float black[4] = { 0, 0, 0, 1 };
uam_gfx_clear(g, &s, UAM_GFX_CLEAR_COLOR(0), black, 0);

const float v[3][2][4] = {                      /* clip-space position, colour */
    { {  0.0f,  0.8f, 0, 1 }, { 1, 0, 0, 1 } },
    { { -0.8f, -0.7f, 0, 1 }, { 0, 1, 0, 1 } },
    { {  0.8f, -0.7f, 0, 1 }, { 0, 0, 1, 1 } },
};
uam_gfx_draw(g, &s, NULL, NULL, NULL, &(uam_gfx_draw_info){
    .prim = UAM_GFX_TRIANGLES, .count = 3, .ninputs = 2, .inputs = &v[0][0][0] }, NULL);
```

## Memory and surfaces

The device gives two callbacks, usually around `uam_space_dma_read` and
`uam_space_dma_write`. **Memory is the only copy of a surface.** A draw reads what it
touches and has written everything back when it returns, so a guest that writes a surface
between two draws, or reads one after a draw, sees what it should.

A surface is an address, a pitch, a size, a format, a layout (linear) and the byte order of
its words:

| Format | Pixel | Values |
|---|---|---|
| `UAM_GFX_A8R8G8B8` | one 32-bit word, A in the top byte | 0 to 255 for 0 to 1 |
| `UAM_GFX_RGBA32F` | four 32-bit words, R first | binary32, not clamped |
| `UAM_GFX_D16` | one 16-bit word | 0 to 65535 for 0 to 1 |
| `UAM_GFX_D24S8` | one 32-bit word, depth in bits 31:8 | 0 to 2^24 - 1 for 0 to 1; bits 7:0 are kept |

A value becomes an integer by clamping to 0..1 and rounding `v * (2^n - 1)` exactly, to
nearest, a tie up; a NaN becomes 0.

Which accesses a call makes, in what order and of what size, is the same on every host but
is no promise of this document: a later version may make others. Only the span between the first
and the last pixel changed in a row of a tile is written. Surfaces used together must not
overlap; if they do, the result is repeatable but not described here.

## What a draw does

All state comes with the call. In order:

1. **Vertices.** With no vertex program, a vertex's input 0 is its position in clip space
   and input `i + 1` its attribute `i`.
2. **Assembly** into triangles, in order. A strip's odd triangles are turned so that all face
   as the first. A triangle with a position that is not finite, or as large as 2^100, is
   dropped.
3. **Clipping** against `w >= 2^-60`, then `-w <= x <= w`, `-w <= y <= w` and the z range of
   `clip_z`. An edge is always cut from its inner end to its outer end, so two triangles that
   share it cut it at one point.
4. **Viewport.** `x/w` from -1 to 1 runs from `x` to `x + w`, `y/w` from `y` to `y + h`. Row 0
   is a surface's top, so a volume whose y points up takes `y = height, h = -height`. The
   position is rounded to 1/256 pixel, a tie up.
5. **Facing and culling**, from the area on the surface: `front` says how a front face runs
   as seen with row 0 at the top (so a turned viewport turns the faces). No area: nothing is
   drawn.
6. **Coverage** inside the scissor and the surfaces' common part.
7. **Depth test.** The pixel's depth becomes an integer of the surface's format, and the
   integers are compared: value `func` stored. `write` stores a depth that passes.
8. **Colour.** With no fragment program, attribute 0; white where a vertex has none.

`uam_gfx_counts.samples` counts the pixels that passed step 7.

## Coverage

A pixel is covered when its centre is inside the triangle. A centre exactly on an edge is
inside if that is a left edge or a horizontal top edge. The decision is made in 64-bit
integers and is exact.

Triangles that share edges therefore cover each pixel of their mesh **once**: no gaps, none
drawn twice, whatever was clipped. A clipped triangle is a polygon whose corners were moved
to the 1/256 grid, which can dent it; it is drawn as one shape, by how often its outline
winds round the centre, so a dent does not break the rule. One case is left: a sliver
thinner than the grid can be turned over by the rounding. It then lies over its neighbours,
and those pixels are drawn more than once; there is still no gap.

## Interpolation and depth

- Attributes are **perspective-correct**: linear over the triangle in clip space. One in
  the mask `flat` is taken whole from the triangle's provoking vertex, the last by default.
- Depth is linear on the surface, from `zmin` at the near limit to `zmax` at the far one, and
  is off by a few units of a 24-bit depth at most.
- An attribute or depth that is equal at the three corners is exactly that at every pixel.
- A pixel's values are computed from its own coordinates, never from the pixel before.

These are ember's own rules. They are not the rounding of any real part, none of which is
public to the last bit.

## Clears and reading back

`uam_gfx_clear` fills the named surfaces inside the scissor. Depth is given as a word of the
surface's format; the bits of a D24S8 word that are not depth stay.

`uam_gfx_read` gives a rectangle as 32-bit words: a colour surface as `0xAARRGGBB`, which
is a frame for `uam_video_frame`, a depth surface as its words. It is for tests, dumps and
presenters. A guest reads its memory.

## Errors

| Status | Meaning |
|---|---|
| `UAM_ERR_INVALID` | The state or the draw is not one `gfx.h` describes. Memory was not touched. |
| `UAM_ERR_FAULT` | An access failed. What could not be read counted as zeros and was not written; the rest was done. `uam_gfx_counts` has the number and the first address. |

Values never make an error: any bits as vertices draw something, or nothing, inside the
viewport.

## Determinism

One sequence of calls over one memory gives the same bytes and counts on every host. The
library computes in the host's binary32, which is several times faster than `uam/fp.h` and
gives equal results on x86-64 and AArch64 under these rules (`src/gfx/gfx_int.h` has them in full;
code added to `src/gfx` keeps to them):

- only `+ - * /`, comparisons and, later, the square root; no libm, no binary64;
- no multiply fused with an add, no fast-math. `meson.build` sets `-fno-fast-math
  -ffp-contract=off` after any other flag. This matters most on AArch64, where a compiler
  fuses by default;
- no excess precision: a build with `FLT_EVAL_METHOD` other than 0 is refused;
- a NaN is stored as `0x7FC00000`, and becomes 0 as an integer;
- coverage and depth comparisons are integer; conversions to integers are exact;
- triangles are drawn in order; how the work is cut into tiles and batches changes nothing.

**The caller's part:** the thread that calls has the default floating-point environment
(round to nearest, subnormals kept). A program that links `crtfastmath.o`, as
`gcc -ffast-math` does, breaks that.

The promise was checked on x86-64, and for AArch64 under user-mode emulation. It has not been
run on AArch64 hardware yet.

## Snapshots and replay

A context holds working memory and nothing to save. Surfaces are in guest memory, which a
snapshot has already; the device saves the registers from which it builds `uam_gfx_state`. A
restored or replayed run draws the same pixels.

## Limits

| | |
|---|---|
| Surface side | 16384 pixels |
| Colour targets in use | 1 (the state has room for 4) |
| Inputs a vertex | 16 of four components |
| Viewport | no edge further than 32768 pixels from 0; depth range within 0 to 1 |
| Primitives | triangles only |
| Speed | a reference, one thread: written to be right, not to play games |

## Later stages

Each adds to the interface without changing what is there: new members of
`uam_gfx_state` and `uam_gfx_draw_info` whose zero is today's behaviour, new values of an enum,
and arguments that must be NULL today. A new member changes a public structure, so such a
stage raises `UAM_ABI_VERSION`.

| Stage | Adds | Where it goes |
|---|---|---|
| Shader programs | a neutral instruction set (`uam/gfx_ir.h`), its checker and interpreter, vertex streams in memory | `vp`, `fp`, `k` of `uam_gfx_draw`; NULL stays the fixed stage. Fragments run in 2 x 2 blocks, which never span tiles |
| Textures | formats, wrapping, filters, mip levels | an array of textures in the state |
| Output | stencil, blending, colour masks, several targets, polygon offset | the state; `ncolor` up to 4; more bits for `uam_gfx_clear`. A mask is stored so that zero means "written" |
| Layouts | swizzled surfaces, compressed and packed formats | `uam_gfx_layout`, `uam_gfx_format` |
| Presenting | a presenter of a scan-out surface to `uam/video.h` | outside the library |
| Host graphics | a stream of the calls for a separate program that draws with a GPU | output only, outside libuam: nothing of it returns to a guest |

## Tests

- `gfx` (`tests/unit/test_gfx.c`): coverage against a rule written another way, meshes drawn
  once, every clip plane, facing, scissor, the depth functions, conversions, perspective
  against binary64, faults, refusals, and golden hashes of a few frames
  (`tests/unit/gfx_golden.txt`), one file for every host. The top of the test says how to read
  a mismatch.
- `gfx-arith` (`tests/gfx/arith-check.sh`): the library needs no libm name and has no fused
  instruction.

`build/tests/test_gfx --ppm DIR` writes the frames as pictures.
