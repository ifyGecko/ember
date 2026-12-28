# 3D drawing: surfaces, triangles and a repeatable rasteriser

`uam/gfx.h` is a library for the author of a **3D accelerator's device model**. The device
decodes its guest's commands; the library draws. It clears surfaces, reads vertices, runs
shader programs, clips and rasterises triangles, tests depth and writes pixels into the memory the device reaches, in software,
and gives **the same bytes on every host**.

It is not a device and not a kind of brick: it is called, as `uam/fp.h` is. It knows no
machine, no real part and no host graphics interface. A program that does not call it links
none of it, and no board, option or snapshot changes because it is there.

Contents: [status](#status) · [quick start](#quick-start) · [memory](#memory-and-surfaces) ·
[a draw](#what-a-draw-does) · [vertices](#vertices) ·
[shader programs](#shader-programs) · [operations](#operations) · [functions](#functions) ·
[textures](#textures) · [coverage](#coverage) · [values](#interpolation-and-depth) ·
[clears and reading back](#clears-and-reading-back) · [errors](#errors) ·
[determinism](#determinism) · [snapshots](#snapshots-and-replay) · [limits](#limits) ·
[later stages](#later-stages) · [tests](#tests)

## Status

There now: linear colour and depth surfaces, clears, triangle lists, strips and fans, vertex
streams in memory, vertex and fragment programs in a neutral instruction set, clipping,
viewport, scissor, culling, flat and perspective-correct attributes, the depth test, one
colour target, textures for fragment programs (1D, 2D and cubes, with mip levels), reading a
surface back. No stencil or blending yet, no 3D textures and no index buffers: see
[later stages](#later-stages).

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

The other formats of `uam_gfx_format` are for [textures](#textures) only.

A value becomes an integer by clamping to 0..1 and rounding `v * (2^n - 1)` exactly, to
nearest, a tie up; a NaN becomes 0.

Which accesses a call makes, in what order and of what size, is the same on every host but
is no promise of this document: a later version may make others. Only the span between the first
and the last pixel changed in a row of a tile is written. Surfaces used together must not
overlap; if they do, the result is repeatable but not described here.

## What a draw does

All state comes with the call. In order:

1. **Vertices.** The [vertex program](#shader-programs) makes a position in clip space and
   attributes from each vertex's inputs. With none, input 0 is the position and input `i + 1`
   attribute `i`.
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
8. **Colour.** The fragment program's colour. With none, attribute 0; white where the vertex
   stage gives none. A program with a `KIL`, or that writes a depth, runs before step 7:
   a killed pixel changes nothing, and the program's depth is the one tested. Any other
   program runs only for blocks of which a pixel passed.

`uam_gfx_counts.samples` counts the pixels drawn: they passed step 7 and were not killed.

## Vertices

A vertex has up to 16 inputs of four components. Input `i` comes from the first of these there
is:

1. `stream[i]` of the state: an array in the memory the device reaches;
2. vector `i` of the vertex in `inputs`, the caller's own array;
3. vector `i` of `fixed`: one value for every vertex, as a disabled array has;
4. `0, 0, 0, 1`.

A stream's element `n` lies at `addr + n * stride`, modulo 2^64: `n` is `first` plus the
vertex's number, modulo 2^32, or `instance / divisor` where the stream has a divisor. Its
components are words of one size, each in the stream's byte order; those it does not have are
`0, 0, 0, 1`:

| Type | Word | Value of `v` |
|---|---|---|
| `F32`, `F16` | binary32, binary16 | itself |
| `SNORM16` | 16 bits, signed | `v / 32767`, not below -1 |
| `SINT16` | 16 bits, signed | `v` |
| `UNORM8` | a byte | `v / 255` |
| `UINT8` | a byte | `v` |
| `SNORM_10_11_11` | one word of 32 bits: z in 31:22, y in 21:11, x in 10:0, signed | `v / 511`, `/ 1023`, `/ 1023`, not below -1 |

The divisions are binary32's. A part whose rule for signed values is another needs its own type
here. How often a vertex is read and its program run is no promise: a strip's vertices are
kept for the triangles that follow.

## Shader programs

`uam/gfx_ir.h` is ember's own small instruction set. It is no real part's: a device model
translates its guest's microcode into it, one `uam_gfx_ins` after another, and makes a
program:

```c
const uam_gfx_ins ins[] = {                             /* colour = attribute 0 * constant 0 */
    { .op = UAM_GFX_OP_MUL, .file = UAM_GFX_FILE_OUTPUT, .dst = UAM_GFX_OUT_COLOR(0), .mask = 15,
      .src = { { .file = UAM_GFX_FILE_INPUT, .index = 0, .swz = UAM_GFX_XYZW },
               { .file = UAM_GFX_FILE_CONST, .index = 0, .swz = UAM_GFX_XYZW } } },
};
char why[128];
uam_gfx_program *fp = uam_gfx_program_create(&(uam_gfx_code){
    .stage = UAM_GFX_STAGE_FRAGMENT, .ins = ins, .nins = 1 }, why, sizeof why);
const float tint[4] = { 1, 0.5f, 0.5f, 1 };
uam_gfx_draw(g, &s, NULL, fp, &(uam_gfx_consts){ .fragment = tint, .nfragment = 1 }, &d, NULL);
```

**Checked, then trusted.** `uam_gfx_program_create` (and `uam_gfx_program_check`, which only
looks) refuses code that names a register, a block or a jump that is not there, and says
where: `instruction 7 (MAD): source 2: no such register`. A field an operation does not use
must be zero. The program holds a copy, so code that changes later changes nothing. A program
that was made stays inside its registers and ends, whoever wrote it.

**Registers** are vectors of four binary32 components:

| File | Registers | At the start |
|---|---|---|
| `TEMP` | 64 | 0 |
| `INPUT` | vertex: 16 inputs. Fragment: 16 attributes; 16: the pixel's centre x and y, its depth, 1 / clip w; 17: 1 for a front face, -1 for a back one | |
| `CONST` | 1024 a stage, from the draw's `uam_gfx_consts`; not there: 0 | |
| `LITERAL` | the program's own | |
| `OUTPUT` | vertex: 0 is the position, `i + 1` attribute `i` of 16. Fragment: 0 to 3 colours (0 is used), 4 the depth in x | `0, 0, 0, 1`; the depth: the triangle's |
| `ADDR` | 2, of integers: what is written becomes its floor within -32768 .. 32767, a NaN 0 | 0 |

There are also two condition registers. Each component remembers whether the value last
written was below, equal to or above 0, or a NaN; at the start, equal.

**One instruction**: every source is read, swizzled, made absolute, then negated (both on the
sign bit alone, a NaN's too). The operation computes. The result is multiplied by 2^`scale`,
clamped to 0..1 if `sat` (a NaN becomes 0), rounded to `prec`: binary16, to nearest, a tie to
even, too large an infinity; or `FX12`, a multiple of 1/1024 within -2 .. 2 - 1/1024, a tie up,
a NaN 0. Then each component of the mask whose condition holds goes to the register
and, with `cc_write`, to a condition register. The condition is read before it is written.

**An address register** adds one component to a constant's or an input's index
(`UAM_GFX_REL`). Past the file's end the source is 0.

**Flow.** `IF`, `BRK`, `BRA`, `CALL`, `RET` and `KIL` act where their condition holds for any
of the four components `cc_swz` names; with a condition of zero, always.

- `LOOP` runs its body floor(x) times, at most 255, for x of its source, a constant or a literal.
  With an address register as its result, the masked components hold a counter in the body:
  floor(y) the first time, floor(z) more each time.
- `CALL` goes to an instruction outside every block and comes back at `RET`. Eight calls can be
  inside each other; one more ends the program. `RET` outside a call ends it too.
- `BRA` is the vertex stage's, for microcode with free jumps. It stays in its block, where
  jumping to an `ELSE`, an `ENDIF` or an `ENDLOOP` counts as leaving it.
- Running past the last instruction is `END`, in a call too.
- A run is stopped after 65536 instructions, an `ELSE` and an end of a block counted. What it
  wrote counts; `uam_gfx_counts.stopped` says how many runs that were.

**Fragment programs run on blocks of 2 x 2 pixels** whose first x and y are even. A pixel of the
block that the triangle does not cover, or that failed the depth test, runs along so that
`DDX` and `DDY` have a neighbour; its inputs are the triangle's plane continued, and it is
never drawn. A pixel goes its own way through the flow and does not see the others, but for
differences: they take the neighbour's register as it is then, whether or not the
neighbour is at that instruction. A killed pixel runs on for its neighbours. The limit of
instructions is the block's.

`uam_gfx_program_run` runs a program once without a draw, for tests of a translator.

## Operations

Every `+ - * /` is binary32, rounded to nearest, and one at a time: `a * b + c` rounds twice.
Infinities and subnormals are IEEE 754's: `0 * inf` is a NaN. **A NaN that an operation computes is
`0x7FC00000`**, whatever went in; `MOV` and `SEL` move bits as they are.

| Operation | Result |
|---|---|
| `MOV` | a |
| `ADD` `MUL` `DIV` | `a + b`, `a * b`, `a / b` |
| `MAD` | `(a * b) + c` |
| `MIN` | a if `a < b` or b is a NaN, else b |
| `MAX` | a if `a > b` or b is a NaN, else b. Both: of two zeros b, of a NaN and a number the number |
| `FLR` | the largest integer not above a; -0 for -0 |
| `FRC` | `a - FLR(a)`; where that rounds to 1, `0x3F7FFFFF` |
| `LRP` | `(a * b) + ((1 - a) * c)` |
| `DP2` `DP3` `DP4` | `ax * bx + ay * by`, `+ az * bz`, `+ aw * bw`, summed from the left, to every component |
| `DPH` | `DP3(a, b) + bw` |
| `NRM` | every component of a times `RSQ(DP3(a, a))`; times 0 where that `DP3` is 0 |
| `LIT` | `1`; ax if above 0, else 0; if ax is above 0 `POW(ay, aw)` with ay at least 0 and aw within 128 - 1/256 of 0, else 0; `1` |
| `RCP` | `1 / ax`, to every component, as the next six |
| `RSQ` `EX2` `LG2` `POW` `SIN` `COS` | the [functions](#functions) of ax, and bx for `POW` |
| `SLT` `SGE` `SEQ` `SNE` `SGT` `SLE` | 1 where `a < b`, `>=`, `==`, `!=`, `>`, `<=`, else 0. A NaN is only `!=` |
| `SEL` | b where a is not 0 (a NaN is not), else c |
| `DDX` | the right pixel's a minus the left one's, of the pixel's row of the block |
| `DDY` | the lower pixel's a minus the upper one's (y grows downwards), of its column |
| `TEX` `TXB` `TXL` `TXP` `TXD` | a sample of a [texture](#textures); `0, 0, 0, 1` where the unit has none |
| `PK2H` `UP2H` | x in bits 15:0 and y in 31:16 as binary16, to nearest, a tie to even, a NaN `0x7E00`; back as x, y, x, y |
| `PK2US` `UP2US` | the same with 0 to 65535 for 0 to 1 |
| `PK4UB` `UP4UB` | x in bits 7:0 up to w in 31:24, 0 to 255 for 0 to 1 |
| `PK4B` `UP4B` | the same places, `FLR(v * 127 + 128.5)` within 0 to 255, a NaN 128; back `(n - 128) / 127` |

`PK` gives its 32 bits to every component as they are, so `scale`, `sat` and `prec` are
refused. `UP` takes the bits of ax. Values for 0 to 1 are converted as a surface's are.

## Functions

ember's own, from `+ - * /` and integers, so that they are the same on every host. They are
not correctly rounded, and are no real part's bits. `src/gfx/elem.c` is the definition; in words:

| Function | How | Special | Error seen, in units of the last place |
|---|---|---|---|
| `RSQ(a)` | `1 / r`, r the correctly rounded root | 0 and -0: inf; below 0: NaN | below 1.5 |
| `EX2(a)` | n is `FLR(a + 0.5)`; the series of 2^x to the 7th power at `a - n`; times 2^n | from 128 on inf, below -150 0; exact at integers | below 1.5 |
| `LG2(a)` | `a = m * 2^e`, m in the root of 1/2 to the root of 2; `s = (m - 1) / (m + 1)`; `e` + the series of log2 m in s to the 9th power | 0 and -0: -inf; below 0: NaN; exact at powers of 2 | below 3 |
| `POW(a, b)` | `EX2(b * LG2(a))` | b of 0 or -0: 1, whatever a is; a below 0: NaN | relative 1e-5 for a in 0..1 and b up to 128 |
| `SIN(a)` `COS(a)` | the multiple of pi/2 nearest a is taken off with 94 bits after the point, for every size of a; the series to the 9th and the 10th power | inf: NaN; SIN(-a) is -SIN(a), bit for bit | below 3 |

The coefficients are the power series' own, rounded to binary32. The errors are the worst of
300,000 arguments and more for each, which `test_gfx_ir` measures and holds.

## Textures

`tex[i]` of the state is texture unit i of the fragment stage: an image in the memory the device
reaches and the way it is sampled, in one structure.

```c
s.tex[0] = (uam_gfx_texture){ .addr = image, .pitch = 256 * 2, .w = 256, .h = 256,
    .format = UAM_GFX_R5G6B5, .endian = UAM_ACC_BE, .shape = UAM_GFX_TEX_2D, .levels = 9,
    .mag = UAM_GFX_FILTER_LINEAR, .min = UAM_GFX_FILTER_LINEAR, .mip = UAM_GFX_MIP_LINEAR };
const uam_gfx_ins ins[] = {                             /* colour = the texture at attribute 0 */
    { .op = UAM_GFX_OP_TEX, .unit = 0, .target = UAM_GFX_TEX_2D, .file = UAM_GFX_FILE_OUTPUT,
      .dst = UAM_GFX_OUT_COLOR(0), .mask = 15,
      .src = { { .file = UAM_GFX_FILE_INPUT, .index = 0, .swz = UAM_GFX_XYZW } } },
};
```

A sample is `0, 0, 0, 1` where the unit has no texture (format 0), where the texture is not of
the shape the instruction names, in the vertex stage, which has no units yet, and in
`uam_gfx_program_run`, which has no memory.

**In memory.** Level n has `max(w >> n, 1)` by `max(h >> n, 1)` texels; the last is the one of a
single texel, or number `levels - 1` if that comes first. Level 0 begins at `addr`. Every row of
every level is `pitch` bytes after the one before, and a level's first row follows the last
row of the level above it. A cube is six such images, +x, -x, +y, -y, +z, -z, `face_pitch` bytes
apart. Nothing is kept from one draw to the next, so a guest that changes a texture between two
draws sees that. Drawing into a texture while sampling it is repeatable but not described here.

**Formats.** A word of 8, 16 or 32 bits, or words of binary16 or binary32, each in the texture's
byte order, named from the top bits down. A target's colour formats can be sampled too; the
depth formats cannot.

| Format | Texel |
|---|---|
| `A8R8G8B8` `A8B8G8R8` `R8G8B8A8` `B8G8R8A8` | 32 bits |
| `R5G6B5` `A1R5G5B5` `R5G5B5A1` `A4R4G4B4` | 16 bits |
| `L8` `A8` `R8` | 8 bits |
| `A8L8` `G8R8` `L16` | 16 bits |
| `G16R16` | 32 bits |
| `R16F` `RG16F` `RGBA16F` | 1, 2, 4 words of binary16, R first |
| `R32F` `RGBA32F` | 1, 4 words of binary32, R first |

An integer v of n bits is `v / (2^n - 1)`, in one binary32 division. L is R, G and B at once. A
component a format does not have is 0, or 1 for A. Last of all, after the filter, `remap` picks for
each of x, y, z, w one of R, G, B, A, 0 or 1; its zero is the component as it is. sRGB is not
decoded: there is no format for it.

**One sample**, in order. Every step is binary32's or an integer's, as everywhere here; FLR is
the operation above.

1. **Place.** (s, t) is a.xy; `TXP` divides a.xyz by a.w first. A 1D texture looks at s only. For
   a cube a is a direction (rx, ry, rz): the component of the largest size, x before y before z
   where sizes are equal, gives the face and the length m, and

   | Face | sc | tc |
   |---|---|---|
   | +x, -x | -rz, rz | -ry, -ry |
   | +y, -y | rx, rx | rz, -rz |
   | +z, -z | rx, -rx | -ry, -ry |

   with `q = sc / m`, `s = (q + 1) * 0.5`, and t from tc the same way.
2. **Differences**, of s and t to the pixel beside and to the one below. `TXD` has them in b and c;
   the others take them from their own (divided) coordinates as `DDX` and `DDY` do. For a cube
   these are differences of the direction, and that of s follows by the rule for a quotient,
   `(dsc - q * dm) / m * 0.5`, on the pixel's own face: the step stays small where
   the pixel beside falls on another face.
3. **Level of detail**, an integer in 1/256 of a level. With w and h of level 0,

   ```
   X = (ds/dx * w)^2 + (dt/dx * h)^2       Y = the same for the pixel below
   F = LG2(MAX(X, Y)) * 0.5
   LOD(v) = FLR(v * 256 + 0.5) with v held within -64 .. 64; a NaN is 0
   ```

   and the level is `LOD(F)`, for `TXB` `+ LOD(a.w)`, or for `TXL` `LOD(a.w)` alone; `+
   LOD(lod_bias)` for all; then with `lod_clamp` first not below `LOD(lod_min)`, then not above
   `LOD(lod_max)`. LG2 is this library's [function](#functions), exact at powers of 2: a step of
   exactly 1, 2 or 4 texels is level 0, 1 or 2. This is ember's own rule. Parts use
   approximations of their own that are not public.
4. **Filter.** Up to and including 0, `mag` and level 0. Above 0, `min` and by `mip`: level 0
   (`NONE`); the nearest level, a tie to the smaller image (`NEAREST`); or (`LINEAR`) the level's
   whole part with weight 256 - f and the next with f, f its low 8 bits. From the last level on
   it is the last one alone.
5. **Texels**, on each axis of n texels at that level:
   - `REPEAT` first takes `s - FLR(s)`, and `0x3F7FFFFF` where that rounds to 1; `MIRROR`
     `s - 2 * FLR(s * 0.5)`. So a coordinate far from 0 is as exact as its bits allow.
   - `u = s * n`, held within -65536 .. 65536; a NaN is 0.
   - `NEAREST` takes texel FLR(u).
   - `LINEAR` takes `U = FLR(u * 256 + 0.5) - 128`: texel `U >> 8` with weight 256 - f and the next
     with f, the low 8 bits of U.
   - A texel off the image is found by `wrap_s`, `wrap_t`: the image again, the image turned round
     (0 1 2 2 1 0 0 1 ...), the texel at the edge, or the border's colour. A cube's face
     ends at its edges as with `CLAMP`, whatever they say: a filter does not reach over to the
     next face.
6. **Mix.** A texel's weight is the product of the level's, the row's and the column's; all of a
   sample's add up to 2^24. For integer formats `sum(v * weight)` is an exact integer, rounded once
   to binary32 and divided by `(2^n - 1) * 2^24`: so equal texels give exactly their own value. For
   floats it is `v * (weight / 2^24)`, summed from the left: the larger level first, the upper row
   first, the left texel first. A texel of weight 0 is not in the sum, so an infinity next to a
   place does not reach it.

The border's colour takes the place of a texel: it is first rounded to the format as a drawn colour
is, and has the format's components only.

**Any description is safe.** One that breaks a rule of `gfx.h` (a size of 0 or above the limit, a
pitch below a row, a value no enum has, an image that runs past 2^64) is refused with
`UAM_ERR_INVALID` and nothing is drawn, whether a program samples the unit or not. `levels` is
the exception: a number beyond the last possible level means that one. A well-formed image
may still lie where there is no memory. Then each texel that cannot be read is zeros of its
format, those beside it are right, and the draw goes on and returns `UAM_ERR_FAULT`. Only a texel
that a sample takes counts as a fault, and its address is the one reported. The library
reads no byte outside the rows of the image.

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
| `UAM_ERR_INVALID` | The state, a texture in it or the draw is not one `gfx.h` describes, or a program is the other stage's. Memory was not touched. |
| `UAM_ERR_FAULT` | An access failed. What could not be read counted as zeros and was not written; the rest was done. `uam_gfx_counts` has the number and the first address. |

Values never make an error: any bits as vertices draw something, or nothing, inside the
viewport.

## Determinism

One sequence of calls over one memory gives the same bytes and counts on every host. The
library computes in the host's binary32, which is several times faster than `uam/fp.h` and
gives equal results on x86-64 and AArch64 under these rules (`src/gfx/gfx_int.h` has them in full;
code added to `src/gfx` keeps to them):

- only `+ - * /` and comparisons; no libm, no binary64, no instruction for a root or an
  estimate: the [functions](#functions) are made of these;
- no multiply fused with an add, no fast-math. `meson.build` sets `-fno-fast-math
  -ffp-contract=off` after any other flag. This matters most on AArch64, where a compiler
  fuses by default;
- no excess precision: a build with `FLT_EVAL_METHOD` other than 0 is refused;
- a NaN is stored as `0x7FC00000`, and becomes 0 as an integer; one that a shader program
  computes is that at once;
- coverage and depth comparisons are integer; conversions to integers are exact;
- triangles are drawn in order; how the work is cut into tiles and batches changes nothing.

**The caller's part:** the thread that calls has the default floating-point environment
(round to nearest, subnormals kept). A program that links `crtfastmath.o`, as
`gcc -ffast-math` does, breaks that.

The promise was checked on x86-64, and for AArch64 under user-mode emulation. It has not been
run on AArch64 hardware yet.

## Snapshots and replay

A context holds working memory and nothing to save, and a shader program is made again from the
guest's microcode. Surfaces are in guest memory, which a
snapshot has already; the device saves the registers from which it builds `uam_gfx_state`. A
restored or replayed run draws the same pixels.

## Limits

| | |
|---|---|
| Surface side | 16384 pixels |
| Colour targets in use | 1 (the state has room for 4) |
| Texture side, units | 16384 texels; 16 units, of the fragment stage |
| Inputs a vertex, attributes a triangle | 16 and 16, of four components |
| A program | 4096 instructions, 4096 literals, 64 temporaries, 1024 constants, blocks 16 deep, calls 8 deep, 65536 instructions a run |
| Viewport | no edge further than 32768 pixels from 0; depth range within 0 to 1 |
| Primitives | triangles only |
| Speed | a reference, one thread: written to be right, not to play games |

## Later stages

Each adds to the interface without changing what is there: new members of
`uam_gfx_state` and `uam_gfx_draw_info` whose zero is today's behaviour, and new values of an
enum. A new member changes a public structure, so such a
stage raises `UAM_ABI_VERSION`.

| Stage | Adds | Where it goes |
|---|---|---|
| Output | stencil, blending, colour masks, several targets, polygon offset | the state; `ncolor` up to 4; more bits for `uam_gfx_clear`. A mask is stored so that zero means "written" |
| Layouts | swizzled surfaces, compressed formats | `uam_gfx_layout`, `uam_gfx_format`; `address()` and `load()` in `src/gfx/tex.c` for textures |
| Index buffers | vertices named by numbers in memory | `uam_gfx_draw_info` |
| More textures | 3D, the vertex stage's own units, depth textures with a comparison, anisotropy | `uam_gfx_texture`, the state; `src/gfx/tex.c` |
| Presenting | a presenter of a scan-out surface to `uam/video.h` | outside the library |
| Host graphics | a stream of the calls for a separate program that draws with a GPU | output only, outside libuam: nothing of it returns to a guest |

## Tests

- `gfx` (`tests/unit/test_gfx.c`): coverage against a rule written another way, meshes drawn
  once, every clip plane, facing, scissor, the depth functions, conversions, perspective
  against binary64, faults, refusals, and golden hashes of a few frames
  (`tests/unit/gfx_golden.txt`), one file for every host. The top of the test says how to read
  a mismatch.
- `gfx-ir` (`tests/unit/test_gfx_ir.c`): the checker's refusals, every operation against bits
  worked out by hand, the functions against binary64, flow, streams, random programs in a
  block against each pixel alone, hostile code, and golden hashes
  (`tests/unit/gfx_ir_golden.txt`).
- `gfx-tex` (`tests/unit/test_gfx_tex.c`): every format, wrap, filter and cube face against
  values worked out by hand, the level of detail read off a texture whose level n is n, a second
  sampler written another way, texels that cannot be read, hostile descriptions, and golden
  hashes (`tests/unit/gfx_tex_golden.txt`).
- `gfx-arith` (`tests/gfx/arith-check.sh`): the library needs no libm name and has no fused
  instruction.

`build/tests/test_gfx --ppm DIR` writes the frames as pictures, and `test_gfx_ir --ppm DIR` and
`test_gfx_tex --ppm DIR` their own.
