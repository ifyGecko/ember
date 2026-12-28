# Watching a guest's 3D on the host's GPU

`uam-gfx-view` reads a [stream of 3D calls](gfx.md#the-capture-stream) and draws it with OpenGL: in
a window while the guest runs, or without a display into pictures.

```sh
mkfifo calls
uam-gfx-view calls & uam-run -b BOARD --gfx pipe:calls guest.elf    # live
uam-gfx-view run.gfx                                # a stream that was kept (--gfx file:run.gfx)
uam-gfx-view --headless --ppm frame- run.gfx        # frame-000000.ppm, ...
uam-gfx-view --compare run.gfx                      # how far each frame is from the reference's
```

**It is a presenter.** Nothing it does comes back to the run: a guest's memory, counts and time are
those of the [reference rasteriser](gfx.md), which draws as ever, and a viewer that is slow, fails or
is closed changes none of them. **Its pictures are near the reference's and not equal to them**, and
differ from driver to driver. Never take a golden hash from them; `uam-gfx-replay` gives the
run's frames to the bit.

With a device that [draws nothing itself](gfx.md#drawing-nothing) the viewer's pictures are the only
ones, and the run does not pay for the reference.

## Building it

It is a program of its own, and the only one that links a graphics interface: `libuam` and
`uam-run` do not. The meson option `gfx_view` is a feature:

| `-Dgfx_view=` | |
|---|---|
| `auto` (default) | built where EGL and the OpenGL headers (`GL/glcorearb.h`) are found |
| `enabled` | an error where they are not |
| `disabled` | left out, with its tests |

SDL2 gives it a window; without SDL2 it has `--headless` alone. It needs an OpenGL 4.5 core context when
it runs, and says so and exits with 4 where there is none.

## Options

| Option | |
|---|---|
| `--headless` | no window and no display server (EGL without a surface) |
| `--ppm PREFIX` | each frame as a picture; implies `--headless` |
| `--compare` | draw the stream with the reference rasteriser too, and print for each frame how many pixels differ and by how much; implies `--headless` |
| `--tolerance D,N` | with `--compare`: a frame fails when more than N pixels in a million have a component that is more than D of 255 off, and more than one step of the surface's own format (2,20000) |
| `--size WxH`, `--fps N`, `--hold` | the window; no more than N frames a second; keep the last frame up at the end |
| `--max-memory N`, `--max-vertices N` | what the reader refuses: a stream that describes more than N MiB (1024), a draw of more than N vertices (1048576) |
| `--max-gpu N` | keep up to N MiB on the GPU, and leave out a larger surface or texture (1024) |
| `--draw-seconds N` | leave off a draw that covers very many pixels after N seconds (10) |
| `--info` | print the driver, and end |

Escape, `q` or closing the window ends it. `--fps` holds the run back too, once the pipe is full.

Exit: 0 the stream was drawn whole, or the window was closed; 1 it is no stream, ends early (what
came before is drawn) or the driver failed; 2 usage; 3 a frame is out of tolerance; 4 no OpenGL 4.5.

## What is exact

Measured with Mesa's software driver (llvmpipe, Mesa 25.0) against the reference. "Exact" is a
result there, by tests that run on every build; another driver may do less where this section says that
a thing is the driver's.

**Shader programs** are translated to GLSL from the same definition the reference implements
([operations](gfx.md#operations), [functions](gfx.md#functions)): square roots, powers, logarithms and
sines are computed step by step as there, in `precise` arithmetic, not with GLSL's own. Every
operation gives the reference's bits in both stages on that driver. What GLSL does not promise, so that
another driver may differ:

| | Why |
|---|---|
| `DIV`, `RCP`, `LRP` and all that divides (`RSQ`, `NRM`, `POW`, `LIT`, perspective) | a quotient may be 2.5 units of the last place off |
| Results and operands below 2^-126 | may be taken as 0 |
| A NaN's bits; on some drivers that a NaN or an infinity is one | GLSL need not keep them. Tests for them are made on the bits, as integers |
| Products and sums | rounded to nearest or not is the driver's |
| A program stopped by `UAM_GFX_MAX_STEPS` | counted for each pixel, not for its block of four, and looked at in loops: it stops at another instruction |

**Drawing**, where the driver decides:

| | |
|---|---|
| Coverage | the same rule for a pixel centre on an edge (measured: exact on shared edges at halves and sixteenths of pixels). A vertex is rounded to the driver's own grid, 1/256 pixel or finer, by its own rule, so a centre very near an edge can fall on the other side: single pixels along edges, with whatever difference there is between a triangle and what lies behind |
| Interpolation, depth | the driver's precision: the last bits of an attribute and of a depth, so a depth test of two nearly equal depths, or an alpha test at its limit, can go the other way |
| Blending | the driver's rounding, up to 3 of 255 on 8-bit targets after a few blended draws; on targets of 4 to 6 bits a step for each |
| Filters | the weights are the driver's, with 8 bits as a rule. The level of detail is computed by the shader as the reference does, not by the driver |
| Positions that are not finite | the reference defines them; a driver does not |

Clears, the formats and layouts of targets, every texture format, layout, byte order and
compressed block (decoded by the viewer, not the driver), remaps and masks are exact.

### The tolerances

`tests/gfx-view` holds the frames of ten scenes, which between them use every part of the state, and
those of the test guest against the reference's. In pixels in a million, by the measure of `--tolerance`:

| Scene | D | Measured, worst frame | Allowed |
|---|---|---|---|
| the guest's own frames | 0 | 0 (at most one step of RGB565) | 0 |
| edges through pixel centres | 0 | 0 | 0 |
| texture formats and layouts | 0 | 0 | 0 |
| filters, levels, wraps, cubes | 2 | 0 (at most 1 of 255) | 1000 |
| target formats | 2 | 488 | 1500 |
| lists, strips, fans, facing, viewports, clipping | 2 | 977 | 3000 |
| vertices and indices from memory | 2 | 651 | 2000 |
| programs of both stages | 2 | 651 | 10000 |
| depth and stencil | 2 | 3906 | 10000 |
| drawn surfaces as textures | 2 | 3906 | 10000 |
| blending, masks, alpha test, four targets | 3 | 47852 | 100000 |
| the same | 34 | 1953 | 3000 |

The frames are small (64 x 48), so that one pixel is 326 in a million. The tests ask Mesa for its software
driver (`LIBGL_ALWAYS_SOFTWARE`), and are skipped where there is no OpenGL without a display.

## Where the pixels are

A guest's surfaces are memory; the viewer's are textures of the GPU. It keeps every surface that was
drawn to, and moves pixels only when something looks at them from outside:

| | What is done |
|---|---|
| A texture that is a drawn surface: same address, size, pitch, format, layout, byte order, and one level | the surface is sampled where it is, at no cost. If the draw writes to it too, a copy on the GPU is |
| A texture that shares bytes with a drawn surface in any other way | the surface is **read back, encoded, written into the stream's memory**, and the texture decoded from there. Once for each time the surface changed: a pass that draws and samples like this each frame costs milliseconds |
| A surface over bytes of another drawn one | the same: the older is written back, the newer loaded |
| Vertices or indices out of a drawn surface | the same |
| The guest writes inside a drawn surface | it is written back, the guest's bytes are laid over it, and it is loaded again at the next use |
| `--ppm`, `--compare`, a depth surface shown in a window | the surface is written back and read as `uam_gfx_read` does |
| Room is short (`--max-gpu`) | what was not used longest is dropped, a drawn surface after it is written back |

Nothing else writes to the stream's memory. A write-back covers the whole surface, also what lies in a
[hole](gfx.md#the-format): the GPU keeps such pixels where the guest's memory loses them, until the
surface is loaded again.

## Limits

- A stream is untrusted input. The reader refuses what is none; sizes, numbers of vertices and memory
  on the GPU are bounded, a shader the driver refuses costs its draws, and a driver that loses its
  context ends the program with 1. **A program with long loops over many pixels can still keep a GPU
  busy** until the driver steps in: one draw is cut between its triangles only. Look at streams you do not
  trust with a software driver.
- The first draw with a new pair of programs waits for the driver's compiler: a stutter, not a wrong
  picture.
- No display interface but SDL2's, and no Vulkan.
