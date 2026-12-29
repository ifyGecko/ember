# 3D drawing: surfaces, triangles and a repeatable rasteriser

`uam/gfx.h` is a library for the author of a **3D accelerator's device model**. The device
decodes its guest's commands; the library draws. It clears surfaces, reads vertices, runs shader
programs, clips and rasterises triangles, tests and blends pixels and writes them into
the memory the device reaches, in software, and gives **the same bytes on every host**.

It is not a device and not a kind of brick: it is called, as `uam/fp.h` is. It knows no
machine, no real part and no host graphics interface. A program that does not call it links
none of it, and no board, option or snapshot changes because it is there.

Contents: [status](#status) · [quick start](#quick-start) · [memory](#memory-and-surfaces) ·
[a draw](#what-a-draw-does) · [vertices](#vertices) ·
[shader programs](#shader-programs) · [operations](#operations) · [functions](#functions) ·
[textures](#textures) · [compressed blocks](#compressed-blocks) · [coverage](#coverage) · [values](#interpolation-and-depth) ·
[tests and blending](#the-pixels-way-to-memory) ·
[clears and reading back](#clears-and-reading-back) · [showing a surface](#showing-a-surface) ·
[a device](#writing-a-device) · [the capture stream](#the-capture-stream) · [errors](#errors) ·
[determinism](#determinism) · [snapshots](#snapshots-and-replay) · [limits](#limits) ·
[later stages](#later-stages) · [tests](#tests)

## Status

There now: colour and depth surfaces, linear or swizzled, of 16 bits a pixel and more, clears, triangle lists, strips and fans, vertex
streams and index buffers in memory, vertex and fragment programs in a neutral instruction set, clipping,
viewport, scissor, culling, flat and perspective-correct attributes, a depth offset, the alpha,
stencil and depth tests, blending, up to four colour targets with masks, textures for fragment
programs (1D, 2D and cubes, with mip levels, compressed too), reading a surface back, and a stream of all calls for a program that draws them elsewhere.
No 3D textures yet: see [later stages](#later-stages).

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

A surface is an address, a pitch, a size, a format, a [layout](#layouts) and the byte order of
its words:

| Format | Pixel | Values |
|---|---|---|
| `UAM_GFX_A8R8G8B8` `A8B8G8R8` `R8G8B8A8` `B8G8R8A8` | one 32-bit word, named from the top byte down | 0 to 255 for 0 to 1 |
| `UAM_GFX_R5G6B5` `A1R5G5B5` `R5G5B5A1` `A4R4G4B4` | one 16-bit word, named from the top bits down | 0 to 2^n - 1 for 0 to 1 |
| `UAM_GFX_RGBA32F` | four 32-bit words, R first | binary32, not clamped |
| `UAM_GFX_D16` | one 16-bit word | 0 to 65535 for 0 to 1 |
| `UAM_GFX_D24S8` | one 32-bit word, depth in bits 31:8 | 0 to 2^24 - 1 for 0 to 1; the stencil value, 0 to 255, in bits 7:0 |

The other formats of `uam_gfx_format` are for [textures](#textures) only.

A value becomes an integer by clamping to 0..1 and rounding `v * (2^n - 1)` exactly, to
nearest, a tie up; a NaN becomes 0. There is no dithering. A part whose 16-bit pixel has a bit that
is no alpha takes the format with that bit as A and sets what it wants there with `color_keep` or
the colour's alpha.

Which accesses a call makes, in what order and of what size, is the same on every host but
is no promise of this document: a later version may make others. Only the span between the first
and the last pixel changed in a row of a tile is written. Surfaces used together must not
overlap; if they do, the result is repeatable but not described here.

### Layouts

| Layout | Pixel (x, y) of w x h begins at | For |
|---|---|---|
| `UAM_GFX_LINEAR` | `addr + y * pitch + x * size` | surfaces, textures |
| `UAM_GFX_SWIZZLED` | `addr + S(x, y) * size` | surfaces, textures; w and h are powers of 2 |
| `UAM_GFX_PACKED` | `addr + (y * w + x) * size` | textures: rows without a gap, w each level's own |

`size` is the format's bytes a pixel. The last two have no pitch, and what `pitch` says is not looked
at. **S is ember's own rule** for an order that parts call swizzled, twiddled or Morton: the bits of
the coordinates in turn, from the lowest up, x before y, as long as both have some, and then the rest
of the longer one. With `n = min(log2 w, log2 h)`:

```
S = x0 y0 x1 y1 ... x(n-1) y(n-1), bit 0 first; then the bits of x from n on, or those of y

 4 x 4   0  1  4  5       8 x 2   0  1  4  5  8  9 12 13       2 x 4   0  1
         2  3  6  7               2  3  6  7 10 11 14 15               2  3
         8  9 12 13                                                    4  5
        10 11 14 15                                                    6  7
```

So an image that is not square is a row, or a column, of swizzled squares of its shorter side, one
after the other, and one of a single row or column is linear. Every pixel of the image has a place
within `w * h` and none is left over. `uam_gfx_swizzled(x, y, w, h)` is S, for a device that moves
pixels itself. A part that takes y before x, or that swizzles an image whose sides are no powers of
2, needs a layout of its own here.

The layout changes no result: what a draw stores in a pixel is the same, and only its place differs. The
accesses are smaller, so a swizzled target is slower.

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
6. **Coverage** inside the scissor and the part common to the depth surface and every colour
   target in use.
7. **Colours.** Those of the fragment program, one for each target; one it does not write is
   `0, 0, 0, 1`. With no program, colour 0 is attribute 0, or white where the vertex stage gives
   none, and the others are `0, 0, 0, 1`. A pixel that `KIL` takes changes nothing.
8. **Tests, blending, masks:** [the pixel's way to memory](#the-pixels-way-to-memory).

A program runs after the stencil and depth tests, and only for blocks of which a pixel passed,
where that makes no difference: it has no `KIL`, writes no depth, and the alpha test is off.

`uam_gfx_counts.samples` counts the pixels drawn: they were not killed and passed every test. One
whose colours are all masked counts.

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

### Index buffers

With `index` in the draw, the numbers of the vertices are words in memory, 16 or 32 bits each in the
buffer's byte order: vertex i of the draw is the one whose number is index i, for every primitive.

```c
uam_gfx_draw(g, &s, vp, fp, &k, &(uam_gfx_draw_info){ .prim = UAM_GFX_TRIANGLES, .count = 36,
    .index = { .addr = indices, .type = UAM_GFX_INDEX_U16, .endian = UAM_ACC_BE } }, NULL);
```

- Index i lies at `addr` + i words, modulo 2^64. An offset into the buffer is a sum the device makes.
- A stream's element is `first` + the index, modulo 2^32: `first` is what parts call a base vertex.
  A stream with a divisor does not look at the index.
- **Any index is taken.** No largest one is given or checked, because nothing is indexed by it but
  the guest's memory: an element where there is none is zeros and a fault, as in any draw. An index
  that cannot be read is 0, and a fault. The work is bounded by `count` alone, which is the
  device's to bound ([a device](#writing-a-device)).
- Each index of a whole triangle is read once, in order, and none after the last whole triangle.
- `inputs` has no indexed vertices: with a buffer, `ninputs` is 0, or the draw is refused. `fixed`
  works as ever.

There is no index that ends a strip and begins another ("primitive restart"), and there are no 8-bit
indices: a device that has them makes several draws, or a buffer of its own.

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

**Layouts.** What is above holds for a `LINEAR` image. Without a pitch, `SWIZZLED` or `PACKED`, each
level begins at the byte after the one before, in every format, and each is laid out by
[its own](#layouts) width and height. A cube's faces are `face_pitch` apart in every layout.

### Compressed blocks

`BC1`, `BC2` and `BC3` keep 4 x 4 texels in a block of 8, 16 and 16 bytes: the usual three block
formats of 4 and 8 bits a texel. They are for textures only. A level of w x h texels has `(w + 3) / 4` by
`(h + 3) / 4` blocks, rounded down, whatever w and h are: texels of a block that lie beyond the
level's edge are not there, and a wrap goes by the level's true size. Levels of 2 and 1 texels have
one block. Where a layout says pixel, read block: `pitch` is from a row of blocks to the next, and
`SWIZZLED` orders blocks by S of the block's place and the level's size in blocks (w and h in texels
are powers of 2). `PACKED` is a chain of compressed levels as image files have it.

A block is bytes, and is the same whatever `endian` says:

| Bytes | BC1 | BC2 | BC3 |
|---|---|---|---|
| 0, 1 | endpoint c0, the low byte first | alpha of row 0: the left texel in bits 3:0 | a0, a1 |
| 2, 3 | endpoint c1 | alpha of row 1 | codes of alpha, 48 bits, the low byte first: |
| 4 to 7 | codes, a byte a row, the upper row first; the left texel in bits 1:0 | alpha of rows 2 and 3 | 3 bits a texel, row by row, from bit 0 |
| 8 to 15 | | colours, as BC1's eight bytes | colours, as BC1's eight bytes |

An endpoint is a word of `R5G6B5`. With c the endpoint's component and `m` 31 or 63, a texel's R, G and B:

| Code | c0 > c1, and always in BC2 and BC3 | BC1, c0 <= c1 |
|---|---|---|
| 0 | `c0 / m` | `c0 / m` |
| 1 | `c1 / m` | `c1 / m` |
| 2 | `(2 * c0 + c1) / (3 * m)` | `(c0 + c1) / (2 * m)` |
| 3 | `(c0 + 2 * c1) / (3 * m)` | 0, with A 0 |

`c0 > c1` compares the words. BC1's A is 1 but for that last case; for a format without alpha, whose
code 3 is black, `remap` A to `ONE`. BC2's A is its 4 bits `/ 15`. BC3's, by code k:

| k | a0 > a1 | a0 <= a1 |
|---|---|---|
| 0, 1 | `a0 / 255`, `a1 / 255` | the same |
| 2 to 5 | `((8 - k) * a0 + (k - 1) * a1) / (7 * 255)` | `((6 - k) * a0 + (k - 1) * a1) / (5 * 255)` |
| 6, 7 | the same | 0, 1 |

**Nothing is rounded there.** The library keeps a colour as an integer of `6 * m` steps and BC3's alpha
as one of `35 * 255`, in which all of these are exact (code 2 is `4 * c0 + 2 * c1`, or `3 * c0 + 3 * c1`).
A filter sums these integers with its weights, and the sample is rounded once, in the division by
the steps times 2^24, as for every integer format. This is ember's own rule: parts bring the
endpoints to 8 bits and round the mixtures in ways of their own, so a texel can differ from a
part's in the last bits of 8. The border's colour is rounded as an endpoint is, its alpha to 1, 4 or
8 bits.

A block that cannot be read counts as zero bytes: black, with A 1 in BC1 and 0 in the others. Each of its
texels that a sample takes counts as a fault, with the block's address.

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

### The depth offset

`depth_offset` moves a triangle's depth before anything looks at it, a fragment program's window
input too. A depth that a program writes is taken as it is. The offset is

```
max(|dz/dx|, |dz/dy|) * slope + steps * r        r = 1 / (2^n - 1), one step of the depth surface
```

in binary32, with dz the change of the depth from a pixel to the next and n 16 for D16, else 24. The
sum with the depth is held within 0 to 1. The slope is the triangle's own; of a clipped one that of
the largest piece it was cut into. With slope and steps 0 nothing is computed. From 0.5 on a
binary32 is no finer than a 24-bit depth, so there an offset of n steps can come out as n - 1.

## The pixel's way to memory

A pixel that is covered and not killed goes through these steps, always in this order. The first
that fails ends its way.

1. **Alpha test** (`alpha_test`): colour 0's alpha `func` `ref`, two binary32 values, neither
   clamped nor rounded first. A NaN passes `NOTEQUAL` and `ALWAYS` only. It works without
   a colour target too. A pixel that fails changes nothing, the stencil neither.
2. **Stencil test** (`stencil_test`), with a D24S8 surface only: `(ref & mask) func (stored & mask)`,
   integers of 8 bits. `stencil[0]` is for every triangle, or with `TWO_SIDED` for those that face
   front and `stencil[1]` for the others. A pixel that fails stores what `fail` makes of the value.
3. **Depth test** (`depth_test`): the pixel's depth becomes an integer of the surface's format, and
   the integers are compared: value `func` stored. A pixel that fails stores the stencil
   value `zfail` makes. One that passes stores that of `zpass`, and with `write` its depth. A test
   that is off is passed and stores no depth.
4. **Blending**, for each target whose bit is in `blend.on`.
5. **Masks** and the write: the components in `color_keep[i]` stay as they are in target i.

Depth and stencil are in one word, which is read once and written once. Pixels of one draw
take their turn in the order of the triangles, so each sees what the one before it stored.

**Stencil operations** work on the whole stored value v, whatever `mask` is: `KEEP` v, `ZERO` 0,
`REPLACE` `ref`, `INCR` and `DECR` v + 1 and v - 1, where 255 and 0 stay, `INCR_WRAP` and `DECR_WRAP`
the same modulo 256, `INVERT` 255 - v. Then the bits in `keep` are put back as they were.

**Masks are kept as what stays**, so that zero is "all written": `stencil[i].keep` and `color_keep`
are the complements of a part's write masks. `stencil[i].mask` is no such mask: it says
which bits are compared, and is 255 for all.

### Blending

S is the drawn colour, D the stored one, C `blend.constant`. The colour (`op_rgb`, `src_rgb`,
`dst_rgb`) and alpha (`op_a`, `src_a`, `dst_a`) have an equation each, the same for all targets:

| Equation | Result |
|---|---|
| `ADD` | `S * src + D * dst` |
| `SUB`, `RSUB` | `S * src - D * dst`, `D * dst - S * src` |
| `MIN`, `MAX` | the smaller, the larger of S and D; the factors are not looked at |

| Factor | Value for a component | and 1 minus it |
|---|---|---|
| `ZERO` | 0 | `ONE` |
| `SRC_COLOR`, `DST_COLOR`, `CONST_COLOR` | the same component of S, D, C | `ONE_MINUS_...` |
| `SRC_ALPHA`, `DST_ALPHA`, `CONST_ALPHA` | alpha of S, D, C | `ONE_MINUS_...` |
| `SRC_ALPHA_SAT` | the smaller of S's alpha and 1 - D's alpha; for alpha 1 | |

The arithmetic is that of the target's format. This is ember's own rule; how parts round is not
public.

- **Integer formats: exact integers, rounded once.** S and D are integers of the component's own bits, 0
  to m, S rounded first as a drawn colour is. A factor is an integer of 0 to 255, and "1" is 255: made
  of S or C, it is their value rounded to 8 bits; made of D, the stored integer brought to 8 bits,
  `d * 255 / m` to nearest; the alpha of a format that has none is 255. With f and g the factors,

  ```
  n = S * f + D * g        (SUB: S * f - D * g; RSUB: D * g - S * f)
  result = 0 if n <= 0, m if n >= m * 255, else (n + 127) / 255 rounded down
  ```

  which is n / 255 to the nearest integer; 255 is odd, so there is no tie. So factors of 1
  and 0 write what would be written without blending, and a colour blended over its equal with
  `SRC_ALPHA` and `ONE_MINUS_SRC_ALPHA` is that colour.
- **`RGBA32F`: binary32, each step rounded**, nothing clamped, the constant neither: `1 - x` first, then
  the two products, then the sum or difference. `MIN` and `MAX` are the [operations](#operations) of
  that name with S as a and D as b; so is the smaller one in `SRC_ALPHA_SAT`. A term whose factor
  is `ZERO` is 0 and D or S is not looked at, so an infinity or a NaN that was there is gone. A factor
  that merely comes to 0 makes a NaN of an infinity. A NaN is stored as everywhere here.

## Clears and reading back

`uam_gfx_clear` fills the named surfaces inside the scissor, each colour target in its own size.
Depth and stencil are given as a word of the surface's format, and each has its own flag: what is
not named stays. `UAM_GFX_CLEAR_STENCIL` is refused for a surface that has none. The masks hold
here too: `color_keep[i]`, and `stencil[0].keep` whether the test is on or not. A device whose
clears take no notice of its masks sets them to 0 in the state it passes. The tests and
blending have no part in it.

`uam_gfx_read` gives a rectangle as 32-bit words: a colour surface as `0xAARRGGBB`, each
component brought to 8 bits as `v * 255 / m` to nearest, A 255 where there is none, which is a frame for `uam_video_frame`, a depth surface as its words. It is for tests, dumps and
presenters. A guest reads its memory.

## Showing a surface

`uam_scanout_presenter_create` (`uam/dev/scanout.h`) shows a surface as frames of a video stream
(`uam/video.h`), so that `uam-run --video` and a recording's `--replay-media` work as they do for
the VGA. The board gives it a function that says which surface is shown now:

```c
static bool shown(void *ctx, uam_gfx_surface *s);   /* false: nothing */

uam_scanout_presenter_create(m, NULL, NULL, shown, dev, video, root_hz / 60);
```

It runs on a passive timer and reads as a debugger does, with a context of its own: the guest's
run, its counters and its state digest are the same with it, at any rate, as without. It reads RAM
and ROM only; pixels elsewhere are black. Every colour format that can be drawn to can be shown.

## Writing a device

`tests/boards/gfxtoy.c` is a whole device over the library, with an interface made up for ember's
tests: registers in a table, two programs, a texture, five commands and an interrupt. A guest for
it is `tests/firmware/gfxtest.c`. What it does, and a front end of a real part has to do too:

- **State.** Save the registers, the programs' code as the guest gave it, and the timer. A
  `uam_gfx_program` is made again from the code after a restore, when it is next needed; keep it when
  the code restored is the same, or each fuzz iteration pays for it.
- **Memory.** The callbacks are `uam_space_dma_read` and `uam_space_dma_write` with the device as
  the master, so that watches, coverage of written code and `--trace` see its accesses.
- **Time.** The library draws at once. The device decides how long the guest sees it busy, from the
  work alone (vertices, `uam_gfx_counts.samples`), never from the host's clock, and ends it with
  a saved timer. The pixels are in memory from the start of that time.
- **Limits.** The library bounds one draw's sides, not its count: a guest can ask for four thousand
  million vertices. Bound what one command can ask for, or a fuzz input is a hang of the host.
- **A stream.** A few lines let its calls leave the machine: [the capture stream](#in-a-device).
- **What is shown** is state of the device, latched when the guest presents, not the target of
  the moment.

## The capture stream

The calls of a device can leave ember as a stream of bytes with everything a renderer needs to draw
the same frames: memory, state, programs, clears, draws and the surfaces shown
(`uam/gfx_stream.h`). A program of its own can then draw them with a GPU, which nothing in libuam does.

```sh
uam-run -b BOARD --gfx file:run.gfx guest.elf
uam-gfx-replay --ppm frame- run.gfx         # the reference rasteriser: the run's frames, to the bit
mkfifo calls; uam-gfx-view calls & uam-run -b BOARD --gfx pipe:calls guest.elf      # live, on the host's GPU
```

[`gfx-view.md`](gfx-view.md) is about `uam-gfx-view`, the program that draws a stream with OpenGL.

**Output only.** Nothing returns from the stream. By default the reference rasteriser draws as ever
and the guest's memory, counts, faults and time are those of a run without a stream, whatever
reads it or fails to.

| Sink (`uam/gfx_sink.h`) | |
|---|---|
| `digest` | counts the bytes and prints one line at exit, to compare runs. The closing record is not in it |
| `file:PATH` | a file |
| `pipe:PATH[,timeout=SECONDS]` | a FIFO that a reader opens |

A video frame can be dropped; a call cannot, since every later frame builds on it. So **a slow
reader is waited for**: the emulation stands still on the host, and no virtual time passes. A
reader that closes, or takes nothing for `SECONDS` (10), ends the stream with a warning, and the run
goes on without it. Opening waits as long for a reader to come, and a run whose reader does not come
does not start. `--gfx` is refused with fuzzing and on a board where no device takes `/gfx`.

### In a device

```c
uam_gfx_sink *k = uam_brick_gfx_sink(uam_world_find(w, "/gfx"));   /* the board; NULL: no --gfx */
if (k)
    uam_gfx_capture_to(gfx, dev, space, k);                         /* uam/dev/gfx_capture.h */
...
uam_gfx_capture_present(gfx, &surface, uam_device_now(dev));        /* the guest shows a surface */
uam_gfx_capture_resync(gfx);                                        /* in the restore op */
```

`uam_gfx_capture_begin` does the same for a callback of one's own, with no machine. Without a capture
a call costs one test of a pointer, and so does each write of pixels.

**Restores.** The stream is no state: a snapshot has nothing of it, and one taken with a stream
restores without. After a restore the next call writes a RESET, and all that it needs again: a reader
goes on, or begins there.

### Drawing nothing

`uam_gfx_set_capture_only` makes a context check its calls, write them, and touch no memory: the
frames are the reader's alone. **It is wrong for a guest that reads its pixels back** (a
screenshot, a picking pass, a copy by the processor), or that counts them: a draw gives 1 sample if it
has a whole triangle, else 0, and never a fault. Also, in this mode only:

- vertices and indices are taken from the guest's memory, so they cannot be ones that were drawn;
- a guest that writes into a surface the very byte that was there before anything was drawn is not
  seen to write;
- memory that can be read and not written is drawn to by the reader;
- after a restore, what was drawn before it is gone until the guest draws it again.

So it is never a default. A device that offers it takes it from its board's options (gfxtoy's is
`-o gfx=capture`), and is a brick of another type then, so that no snapshot or recording passes
from one kind of run to the other.

### What is sent

Before a call the capture compares every byte the call can read with what the reader has, and sends
those that differ: whole textures that the fragment program samples, all levels and faces; the
elements of the streams that the vertex stage reads, from the smallest index to the largest (one by
one when they lie far apart); the indices; the targets, because blending and partial writes need
them. What the library then writes the reader's own drawing writes too, so a target is not sent
again unless something else wrote there. A surface that a clear covers is not sent first. There is no
hash and no dirty bit to be wrong: a texture that changes is seen whoever changed it.

The price is a copy of all memory the calls name, and a comparison of what each call reads. The
capture reads through `uam_space_peek_bytes`, so no DMA observer, watch or trace sees it.

One case is not exact: a target that the device can read but not write (ROM). The reader writes it in
its own memory, and gets the true bytes back before the next call that names it.

### The format

Version 1. Numbers are little-endian, values are their binary32 bits. A header of 16 bytes: `UAMG`, the
version, flags (bit 0: the run drew nothing itself), 0. Then records: a 32-bit type, the 32-bit length
of the payload (at most 2^18), the payload. A reader refuses a version, a flag or a type it does not
know. A change of any of this raises the version.

| Type | Record | Payload |
|---|---|---|
| 1 | RESET | none. Forget memory, state, programs and constants |
| 2 | MEMORY | address (64 bits), 1 to 65536 bytes |
| 3 | FILL | address, count (32), the byte |
| 4 | HOLE | address, count (32): no memory there. A read that touches it fails as a whole and gives zeros, a write is lost as a whole |
| 5 | RASTER | ncolor, scissor_on, cull, front, clip_z, provoking (8 each), flat (32), scissor x y w h (16 each), viewport x y w h zmin zmax |
| 6 | OUTPUT | depth_test test, write, func; depth_offset slope, steps; alpha_test test, func, ref; stencil_test; for front and back func, ref, mask, keep, fail, zfail, zpass; blend on, op_rgb, op_a, src_rgb, dst_rgb, src_a, dst_a, the constant; color_keep of four targets (8 each but the values) |
| 7 | SURFACE | which (8; 4 is the depth surface); address (64), pitch (32), w, h (16 each), format, layout, endian (8 each) |
| 8 | STREAM | which (8); address (64), stride, divisor (32 each), type, ncomp, endian (8 each) |
| 9 | TEXTURE | which (8); address (64), pitch, face_pitch (32 each), w, h (16 each), format, layout, endian, shape, levels, wrap_s, wrap_t, mag, min, mip, lod_clamp, remap of x y z w (8 each), lod_bias, lod_min, lod_max, the border |
| 10 | PROGRAM | slot (16, below 256), stage (8), 0 (8), instructions, literals (32 each); 40 bytes an instruction; 16 a literal |
| 11 | CONSTS | stage (8), 0 (8), first, total (16 each), 0 (16), vectors from `first` on. `total` is how many the stage has now; those not in the record stay, also through a time when there were fewer |
| 12 | INPUTS | vectors of the next draw's `inputs`, which add up over several records |
| 13 | CLEAR | what (32), R G B A, zs (32) |
| 14 | DRAW | vertex and fragment program (16 each: 0, or a slot + 1), prim, ninputs, 1 if `fixed` follows, index type and endian (8 each), three 0, count, first, instance (32 each), the index buffer's address (64); 16 vectors `fixed` |
| 15 | PRESENT | time (64) on the machine's clock, the surface as in SURFACE without `which` |
| 16 | END | how many records came before it (64) |

An instruction is, in this order: op, scale (signed), sat, prec, file, mask (8 each), dst (16), cc_write,
cc_test, cc_reg, cc_swz, unit, target (8 each), jump (16), and for each of three sources index (16), file,
swz, abs, neg, rel, 0 (8 each). All members and their values are those of `uam/gfx.h` and `uam/gfx_ir.h`.

State and programs hold until they are said again, and are all zero, or absent, at the start and
after a RESET. Memory comes before the call that needs it. A DRAW's count is that of whole
triangles. The state is sent as the device gave it, with parts the call does not look at.

The bytes are a function of the calls and of memory at each: **the same on every run and host**, on
the interpreter and the JIT.

### A reader

`uam_gfx_reader` takes the bytes in pieces of any size and calls a player: `memory`, `program`,
`clear`, `draw`, `present`, `reset`. `tools/uam-gfx-replay.c` is one over the library itself,
`tools/gfx-view` ([`gfx-view.md`](gfx-view.md)) one over OpenGL. For one that draws with something else:

- `uam_gfx_program_code` and `uam_gfx_program_ins` give a program to translate. The pointer names it from
  `made` until it is dropped; a slot used again is another program.
- `memory` says which bytes the run changed: a texture or a buffer made from them is stale. A
  surface that such a player drew is stale in the reader's memory instead, unless the player writes it
  back through `uam_gfx_reader_mem`. A `memory` inside a drawn surface is the guest writing into it.
- A texture may be a surface that was drawn, in another format or layout too.
- What the reference gives where hosts differ is in this file: [coverage](#coverage),
  [the pixel's way](#the-pixels-way-to-memory), [textures](#textures). Compare pictures within a
  tolerance, and against `uam-gfx-replay` of the same file.

A stream is untrusted input. The reader checks every length and number, refuses with a reason what is
not a stream, and gives a player only calls the library would take. `max_memory` and
`max_vertices` bound what it keeps; how long a player draws at a well-formed but absurd draw is the
player's to bound.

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
- coverage, depth and stencil comparisons are integer, and so is the blending of integer targets;
  conversions to integers are exact;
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
restored or replayed run draws the same pixels. A [capture stream](#the-capture-stream) is in no
snapshot and no recording.

## Limits

| | |
|---|---|
| Surface side | 16384 pixels |
| Colour targets | 4, each of its own format, size and byte order; one set of blend equations |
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
| More targets | binary16 and one- and two-component formats to draw to, logic operations, equations for each target | `src/gfx/codec.c`, `src/gfx/output.c`; the state. A mask is stored so that zero means "written" |
| More textures | 3D, the vertex stage's own units, depth textures with a comparison, anisotropy | `uam_gfx_texture`, the state; `src/gfx/tex.c` |
| Host graphics | a program that reads the [capture stream](#the-capture-stream) and draws with a GPU | outside libuam: nothing of it returns to a guest |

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
- `gfx-out` (`tests/unit/test_gfx_out.c`): every stencil function and operation, every blend factor
  and equation against tables worked out by hand for both kinds of target, the order of the steps,
  masks, clears, several targets, the depth offset, 20,000 random states against a second model
  of the pixel's way, and golden hashes (`tests/unit/gfx_out_golden.txt`).
- `gfx-layout` (`tests/unit/test_gfx_layout.c`): the swizzled order against lists written by hand and a
  second rule, images and targets in every layout against linear ones, packed targets' bits and
  blending against a second model, every code of a compressed block by hand, random blocks
  against a second decoder, sizes that are no multiple of 4, hostile descriptions, and golden hashes
  (`tests/unit/gfx_layout_golden.txt`).
- `gfx-index` (`tests/unit/test_gfx_index.c`): indexed draws against the same corners written out,
  which bytes of the buffer are read, wild indices, faults, refusals, and golden hashes
  (`tests/unit/gfx_index_golden.txt`).
- `gfx-stream` (`tests/unit/test_gfx_stream.c`): random sessions with a capture, without one, and drawn
  again from the stream, held against each other after every call; what is sent and what is not;
  restores, a writer that closes, a context that draws nothing; the hash of the bytes
  (`tests/unit/gfx_stream_golden.txt`), one for every host; bytes that are no stream.
- `gfx-sink` (`tests/unit/test_gfx_sink.c`): the sinks, slow, stuck and lost readers, a device's stream
  across restores.
- `gfx-stream-run` (`tests/runner/gfx-stream.sh`): `--gfx` and `uam-gfx-replay` with `gfxtest`.
- `scanout` (`tests/unit/test_scanout.c`): the presenter and the tests' device, driven from
  outside; a snapshot while a draw is under way; random registers and programs.
- `gfx-run` (`tests/runner/gfx-run.sh`) and the other tests of the suite `gfx` with `rv32-gfx-test`
  (`tests/boards/gfx_test.c`): a guest that draws, its frames against
  `tests/runner/gfx_golden.txt`, cuts, a recording, fuzz iterations.
- `gfx-arith` (`tests/gfx/arith-check.sh`): the library needs no libm name and has no fused
  instruction.

`build/tests/test_gfx --ppm DIR` writes the frames as pictures, and `test_gfx_ir`, `test_gfx_tex`,
`test_gfx_out`, `test_gfx_layout` and `test_gfx_index` with `--ppm DIR` their own.
