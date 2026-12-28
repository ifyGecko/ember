/*
 * scenes.c - Streams of 3D calls for the tests of uam-gfx-view: scenes that between them use every
 * part of the state (uam/gfx.h), each written down by the capture of the library itself, which
 * draws them too. What a stream holds is a function of its name: the viewer's pictures of it are
 * held against the reference's (tests/gfx-view/scenes.sh).
 *
 *   gfx_view_scenes DIR          DIR/NAME.gfx for every scene; their names on stdout
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/gfx_stream.h"

#define SIZE   0x800000u
#define HOLE   0x7F0000u        /* not there, to the end */
#define FRONT  0x000000u        /* surfaces */
#define DEPTH  0x100000u
#define TEX    0x200000u
#define VERTS  0x600000u
#define W 64u
#define H 48u

static uint8_t ram[SIZE];
static uam_gfx *g;
static uint64_t frames;

static bool there(uint64_t addr, size_t n) { return addr < HOLE && n <= HOLE - addr; }
static bool mem_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    (void)ctx;
    if (!there(addr, n))
        return false;
    memcpy(buf, ram + addr, n);
    return true;
}
static bool mem_write(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    (void)ctx;
    if (!there(addr, n))
        return false;
    memcpy(ram + addr, buf, n);
    return true;
}
static bool to_file(void *ctx, const void *bytes, size_t n) { return fwrite(bytes, 1, n, ctx) == n; }

static uint32_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng >> 3;
}
static unsigned below(unsigned n) { return rnd() % n; }
static float unit(void) { return (float)below(1001) / 1000; }

static void ok(uam_status st, const char *what)
{
    if (st == UAM_OK || st == UAM_ERR_FAULT)
        return;
    fprintf(stderr, "scenes: %s is refused (%d)\n", what, (int)st);
    exit(1);
}

/* ---- the usual parts ------------------------------------------------------------------------------- */

static uam_gfx_surface surface(uint32_t addr, unsigned format, unsigned w, unsigned h)
{
    return (uam_gfx_surface){ .addr = addr, .pitch = (uint32_t)(w * uam_gfx_format_size(format) + 63) & ~63u,
                              .w = (uint16_t)w, .h = (uint16_t)h, .format = (uint8_t)format,
                              .endian = UAM_ACC_LE };
}
static uam_gfx_state state(void)
{
    uam_gfx_state s;
    memset(&s, 0, sizeof s);
    s.ncolor = 1;
    s.color[0] = surface(FRONT, UAM_GFX_A8R8G8B8, W, H);
    s.viewport = (uam_gfx_viewport){ 0, 0, W, H, 0, 1 };
    s.stencil[0].mask = s.stencil[1].mask = 255;
    return s;
}
static void clear(const uam_gfx_state *s, unsigned what, float r, float gr, float b, float a, uint32_t zs)
{
    ok(uam_gfx_clear(g, s, what, (float[4]){ r, gr, b, a }, zs), "a clear");
}
static void show(const uam_gfx_surface *s) { uam_gfx_capture_present(g, s, ++frames * 1000); }

typedef struct { float v[2][4]; } vertex;       /* position, attribute 0 */
#define V(x, y, z, w, r, g_, b, a) (vertex){ { { x, y, z, w }, { r, g_, b, a } } }
static void draw_as(const uam_gfx_state *s, const uam_gfx_program *vp, const uam_gfx_program *fp,
                    const uam_gfx_consts *k, unsigned prim, const vertex *v, unsigned n)
{
    ok(uam_gfx_draw(g, s, vp, fp, k, &(uam_gfx_draw_info){ .prim = (uint8_t)prim, .ninputs = 2, .count = n,
        .inputs = v[0].v[0] }, NULL), "a draw");
}
static void draw(const uam_gfx_state *s, const uam_gfx_program *fp, const vertex *v, unsigned n)
{
    draw_as(s, NULL, fp, NULL, UAM_GFX_TRIANGLES, v, n);
}
/* The whole viewport, attribute 0 from a to b in both directions. */
static void quad(const uam_gfx_state *s, const uam_gfx_program *fp, float z, float a, float b)
{
    const vertex v[4] = { V(-1, -1, z, 1, a, a, 0.3f, 0.6f), V(1, -1, z, 1, b, a, 0.8f, 0.2f),
                          V(-1, 1, z, 1, a, b, 0.1f, 0.9f), V(1, 1, z, 1, b, b, 0.6f, 0.4f) };
    draw_as(s, NULL, fp, NULL, UAM_GFX_TRIANGLE_STRIP, v, 4);
}
static vertex anywhere(float reach)
{
    vertex v = V((unit() * 2 - 1) * reach, (unit() * 2 - 1) * reach, unit() * 2 - 1, 0.5f + unit(), unit(), unit(),
                 unit(), unit());
    for (unsigned i = 0; i < 3; i++)
        v.v[0][i] *= v.v[0][3];
    return v;
}
static void some(const uam_gfx_state *s, const uam_gfx_program *fp, unsigned triangles, float reach)
{
    vertex v[60];
    for (unsigned i = 0; i < 3 * triangles; i++)
        v[i] = anywhere(reach);
    draw(s, fp, v, 3 * triangles);
}

#define SRC(f, i) { .file = UAM_GFX_FILE_##f, .index = (i), .swz = UAM_GFX_XYZW }
#define SRCX(f, i, s) { .file = UAM_GFX_FILE_##f, .index = (i), .swz = (s) }
static uam_gfx_program *program(unsigned stage, const uam_gfx_ins *ins, unsigned n, const float *lits,
                                unsigned nlits)
{
    char why[160];
    uam_gfx_program *p = uam_gfx_program_create(&(uam_gfx_code){ .stage = (uint8_t)stage, .ins = ins,
        .nins = n, .lits = lits, .nlits = nlits }, why, sizeof why);
    if (!p) {
        fprintf(stderr, "scenes: %s\n", why);
        exit(1);
    }
    return p;
}
/* Colour 0 is a sample at attribute 0 * scale + offset. */
static uam_gfx_program *sampler(unsigned op, unsigned shape, float su, float sv, float ou, float ov, float level)
{
    const float lits[16] = { su, sv, 1, 0, ou, ov, 0, level, 0.02f, 0, 0, 0, 0, 0.05f, 0, 0 };
    const uam_gfx_ins ins[2] = {
        { .op = UAM_GFX_OP_MAD, .file = UAM_GFX_FILE_TEMP, .mask = 15,
          .src = { SRC(INPUT, 0), SRC(LITERAL, 0), SRC(LITERAL, 1) } },
        { .op = (uint8_t)op, .file = UAM_GFX_FILE_OUTPUT, .mask = 15, .target = (uint8_t)shape,
          .src = { SRC(TEMP, 0), { .file = op == UAM_GFX_OP_TXD ? UAM_GFX_FILE_LITERAL : 0,
                                   .index = op == UAM_GFX_OP_TXD ? 2 : 0,
                                   .swz = op == UAM_GFX_OP_TXD ? UAM_GFX_XYZW : 0 },
                   { .file = op == UAM_GFX_OP_TXD ? UAM_GFX_FILE_LITERAL : 0,
                     .index = op == UAM_GFX_OP_TXD ? 3 : 0, .swz = op == UAM_GFX_OP_TXD ? UAM_GFX_XYZW : 0 } } },
    };
    return program(UAM_GFX_STAGE_FRAGMENT, ins, 2, lits, 4);
}

/* ---- the scenes ------------------------------------------------------------------------------------------ */

static const uint8_t colors[] = { UAM_GFX_A8R8G8B8, UAM_GFX_RGBA32F, UAM_GFX_A8B8G8R8, UAM_GFX_R8G8B8A8,
    UAM_GFX_B8G8R8A8, UAM_GFX_R5G6B5, UAM_GFX_A1R5G5B5, UAM_GFX_R5G5B5A1, UAM_GFX_A4R4G4B4 };

/* Every colour format, layout and byte order: a clear, triangles, a clear of some components. */
static void targets(void)
{
    for (unsigned i = 0; i < sizeof colors * 4; i++) {
        uam_gfx_state s = state();
        s.color[0] = surface(FRONT, colors[i / 4], 64, 32);
        s.color[0].layout = i & 1 ? UAM_GFX_SWIZZLED : UAM_GFX_LINEAR;
        s.color[0].endian = i & 2 ? UAM_ACC_BE : UAM_ACC_LE;
        s.viewport.h = 32;
        clear(&s, 1, 0.2f, 0.4f, 0.6f, 0.8f, 0);
        some(&s, NULL, 4, 1.2f);
        s.scissor_on = 1;
        s.scissor = (uam_gfx_rect){ 5, 7, 20, 9 };
        s.color_keep[0] = 1u << (i & 3);
        clear(&s, 1, 0.9f, 0.1f, 0.7f, 0.3f, 0);
        show(&s.color[0]);
    }
}

/* Triangles whose edges go through pixel centres, and share them: every pixel once, each triangle a
 * colour of its own. */
static void edges(void)
{
    for (unsigned round = 0; round < 16; round++) {
        uam_gfx_state s = state();
        if (round & 1)
            s.viewport = (uam_gfx_viewport){ 0, H, W, -(float)H, 0, 1 };
        if (round & 2)
            s.viewport = (uam_gfx_viewport){ W, s.viewport.y, -(float)W, s.viewport.h, 0, 1 };
        s.blend = (uam_gfx_blend){ .on = 1, .src_rgb = UAM_GFX_BLEND_ONE, .dst_rgb = UAM_GFX_BLEND_ONE,
                                   .src_a = UAM_GFX_BLEND_ONE, .dst_a = UAM_GFX_BLEND_ONE };
        clear(&s, 1, 0, 0, 0, 0, 0);
        vertex grid[7][9];
        for (unsigned y = 0; y < 7; y++)
            for (unsigned x = 0; x < 9; x++) {
                /* halves of pixels, and every fourth round sixteenths */
                const float part = round >= 12 ? 16 : 2;
                const float px = (float)x * 7 + 1 + (float)below(8) / part;
                const float py = (float)y * 7 + 1 + (float)below(8) / part;
                grid[y][x] = V(px / (W / 2) - 1, py / (H / 2) - 1, 0, 1, 0, 0, 0, 0);
            }
        for (unsigned y = 0; y < 6; y++)
            for (unsigned x = 0; x < 8; x++) {
                const bool turn = below(2);
                vertex v[6] = { grid[y][x], grid[y][x + 1], grid[y + 1][x + turn],
                                grid[y + 1][x], grid[y + 1][x + 1], grid[y][x + !turn] };
                for (unsigned i = 0; i < 6; i++)
                    for (unsigned c = 0; c < 4; c++)
                        v[i].v[1][c] = (float)(1 + (x + y * 3 + c + (i / 3) * 2) % 7) / 16;
                draw(&s, NULL, v, 6);
            }
        show(&s.color[0]);
    }
}

/* Strips, fans, lists; which way they face; flat attributes from either end; viewports of every kind. */
static void triangles(void)
{
    for (unsigned round = 0; round < 48; round++) {
        uam_gfx_state s = state();
        vertex v[12];
        s.cull = (uint8_t)(round % 4);
        s.front = (uint8_t)(round >> 2 & 1);
        s.provoking = (uint8_t)(round >> 3 & 1);
        s.flat = round >> 4 & 1;
        s.clip_z = (uint8_t)below(2);
        if (round % 5 == 1)
            s.viewport = (uam_gfx_viewport){ 60.25f, 40.5f, -50, -31.75f, 0, 1 };
        if (round % 5 == 2)
            s.viewport = (uam_gfx_viewport){ -20000, -10000, 45000, 24000, 0, 1 };
        if (round % 5 == 3)
            s.viewport = (uam_gfx_viewport){ -10, -7, 30, 80, 0, 1 };
        clear(&s, 1, 0.1f, 0.1f, 0.1f, 1, 0);
        for (unsigned i = 0; i < 12; i++) {
            v[i] = anywhere(round % 7 == 3 ? 3.0f : 1.0f);
            if (round % 5 == 2) {       /* the target is a small part of it */
                v[i].v[0][0] = (v[i].v[0][0] / v[i].v[0][3] * 40 + 20032) / 22500 - 1;
                v[i].v[0][1] = (v[i].v[0][1] / v[i].v[0][3] * 30 + 10024) / 12000 - 1;
                v[i].v[0][2] = 0;
                v[i].v[0][3] = 1;
            }
            if (round % 7 == 3)
                v[i].v[0][3] = 2 * unit() - 0.5f;       /* some behind the eye */
        }
        draw_as(&s, NULL, NULL, NULL, round % 3, v, 12);
        show(&s.color[0]);
    }
}

/* What a depth surface holds, as a picture: how many of 16 depths a pixel's is above, in red; the bits
 * of its stencil value in green and blue. */
static void contents(uam_gfx_state s)
{
    s.viewport.zmin = 0;
    s.viewport.zmax = 1;
    s.clip_z = UAM_GFX_CLIP_Z_ZERO;
    s.cull = 0;
    s.depth_offset = (uam_gfx_offset){ 0, 0 };
    s.stencil_test = 0;
    s.depth_test = (uam_gfx_depth){ .test = 1, .func = UAM_GFX_LESS };
    s.blend = (uam_gfx_blend){ .on = 1, .src_rgb = UAM_GFX_BLEND_ONE, .dst_rgb = UAM_GFX_BLEND_ONE };
    clear(&s, 1, 0, 0, 0, 0, 0);
    for (unsigned i = 0; i < 24; i++) {
        const float z = ((float)i + 0.37f) / 16;
        const float r = i < 16 ? 1.0f / 16 : 0, gr = i >= 16 && i < 20 ? (float)(1 << (i - 16)) / 16 : 0;
        const float b = i >= 20 ? (float)(1 << (i - 20)) / 16 : 0;
        if (i >= 16) {
            if (s.depth.format != UAM_GFX_D24S8)
                break;
            s.depth_test.test = 0;
            s.stencil_test = UAM_GFX_STENCIL_ON;
            s.stencil[0] = (uam_gfx_stencil){ .func = UAM_GFX_NOTEQUAL, .mask = (uint8_t)(1u << (i - 16)) };
        }
        const vertex v[3] = { V(-1, -1, i < 16 ? z : 0, 1, r, gr, b, 1), V(3, -1, i < 16 ? z : 0, 1, r, gr, b, 1),
                              V(-1, 3, i < 16 ? z : 0, 1, r, gr, b, 1) };
        draw(&s, NULL, v, 3);
    }
    show(&s.color[0]);
}

/* Every depth function, both formats; offsets; ranges; a stencil of each operation, one- and two-sided. */
static void depth(void)
{
    for (unsigned round = 0; round < 64; round++) {
        uam_gfx_state s = state();
        s.depth = surface(DEPTH, round & 1 ? UAM_GFX_D16 : UAM_GFX_D24S8, W, H);
        s.depth.endian = round & 2 ? UAM_ACC_BE : UAM_ACC_LE;
        if (round % 8 == 7) {
            s.color[0].h = s.depth.h = 32;
            s.viewport.h = 32;
            s.depth.layout = UAM_GFX_SWIZZLED;
        }
        s.depth_test = (uam_gfx_depth){ .test = 1, .write = round % 11 != 5, .func = UAM_GFX_LESS };
        s.clip_z = (uint8_t)(round >> 2 & 1);
        const unsigned both = UAM_GFX_CLEAR_DEPTH | (round & 1 ? 0 : UAM_GFX_CLEAR_STENCIL);
        clear(&s, 1 | both, 0, 0, 0.2f, 1, 0xFFFFFF40u | below(16));
        some(&s, NULL, 5, 1);
        s.depth_test.func = (uint8_t)(round >> 1 & 7);
        s.viewport.zmin = 0.1f;
        s.viewport.zmax = round & 16 ? 0.05f : 0.9f;
        if (round & 4)
            s.depth_offset = (uam_gfx_offset){ unit() - 0.5f, (float)below(100) - 50 };
        s.stencil_test = (uint8_t)(round % 3);
        for (unsigned i = 0; i < 2; i++) {
            s.stencil[i].func = i ? UAM_GFX_ALWAYS : (uint8_t)(1 + below(7));
            s.stencil[i].ref = (uint8_t)(0x40 + below(16));
            s.stencil[i].mask = below(2) ? 255 : 0x4F;
            s.stencil[i].keep = below(2) ? 0 : 0x81;
            s.stencil[i].fail = (uint8_t)below(8);
            s.stencil[i].zfail = (uint8_t)below(8);
            s.stencil[i].zpass = (uint8_t)below(8);
        }
        some(&s, NULL, 6, 1.1f);
        /* where the stencil has a bit, a colour; a clear of depth or stencil alone */
        if (!(round & 1)) {
            s.depth_test.test = 0;
            s.stencil_test = UAM_GFX_STENCIL_ON;
            s.stencil[0] = (uam_gfx_stencil){ .func = UAM_GFX_NOTEQUAL, .mask = 7 };
            quad(&s, NULL, 0, 0.2f, 0.9f);
        }
        show(&s.color[0]);
        contents(s);
        clear(&s, round & 9 ? UAM_GFX_CLEAR_DEPTH : UAM_GFX_CLEAR_STENCIL, 0, 0, 0, 0, 0x12345678);
        contents(s);
    }
}

/* Factors and operations, masks, the alpha test, up to four targets. */
static void output(void)
{
    static const float lits[8] = { 0.5f, 0.25f, 1, 0.75f, 1.5f, 0.1f, 0.3f, 0.5f };
    static const uam_gfx_ins four[] = {
        { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .mask = 15, .src = { SRC(INPUT, 0) } },
        { .op = UAM_GFX_OP_MUL, .file = UAM_GFX_FILE_OUTPUT, .mask = 15, .dst = 1,
          .src = { SRC(INPUT, 0), SRC(LITERAL, 0) } },
        { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .mask = 5, .dst = 2,
          .src = { SRC(INPUT, 0) } },
        { .op = UAM_GFX_OP_MAD, .file = UAM_GFX_FILE_OUTPUT, .mask = 15, .dst = 3,
          .src = { SRC(INPUT, 0), SRC(LITERAL, 1), SRC(LITERAL, 0) } },
    };
    uam_gfx_program *fp = program(UAM_GFX_STAGE_FRAGMENT, four, 4, lits, 2);
    for (unsigned round = 0; round < 60; round++) {
        uam_gfx_state s = state();
        s.ncolor = (uint8_t)(1 + round % 4);
        for (unsigned i = 0; i < s.ncolor; i++) {
            s.color[i] = surface(FRONT + i * 0x10000u, i ? colors[below(sizeof colors)] : UAM_GFX_A8R8G8B8, W, H);
            s.color_keep[i] = below(3) ? 0 : (uint8_t)below(16);
        }
        s.blend = (uam_gfx_blend){ .on = (uint8_t)(round == 7 ? 0 : 1 + below(15)),
            .op_rgb = (uint8_t)(round % 5), .op_a = (uint8_t)below(5), .src_rgb = (uint8_t)(round % 15),
            .dst_rgb = (uint8_t)below(14), .src_a = (uint8_t)below(15), .dst_a = (uint8_t)below(14),
            .constant = { 0.3f, 0.6f, 0.9f, 0.5f } };
        clear(&s, 15u >> (4 - s.ncolor), 0.3f, 0.5f, 0.7f, 0.4f, 0);
        some(&s, fp, 4, 1.1f);
        if (round & 1)
            s.alpha_test = (uam_gfx_alpha){ .test = 1, .func = (uint8_t)(round >> 1 & 7), .ref = 0.5f };
        some(&s, fp, 4, 1.1f);
        for (unsigned i = 0; i < s.ncolor; i++)
            show(&s.color[i]);
    }
    uam_gfx_program_destroy(fp);
}

static float half_or_float(unsigned format) { (void)format; return (float)below(256) / 255; }
static uint16_t half(float v)           /* 0 or 2^-14 .. 2 */
{
    int e;
    const float m = frexpf(v, &e);
    return v <= 0 ? 0 : (uint16_t)((e + 14) << 10 | (int)((m * 2 - 1) * 1024));
}
/* n texels' bytes of a format: smooth where neighbours are read together, so that a weight a little
 * off is a little difference; float ones are ordinary numbers. */
static void texels(uint32_t addr, unsigned format, uint32_t n)
{
    const size_t size = uam_gfx_format_size(format);
    for (uint32_t i = 0; i < n; i++) {
        uint8_t *p = ram + addr + i * size;
        for (size_t k = 0; k < size; k++)
            p[k] = (uint8_t)rnd();
        if (format == UAM_GFX_RGBA32F || format == UAM_GFX_R32F)
            for (size_t k = 0; k < size; k += 4) {
                const float v = half_or_float(format);
                memcpy(p + k, &v, 4);
            }
        if (format == UAM_GFX_R16F || format == UAM_GFX_RG16F || format == UAM_GFX_RGBA16F)
            for (size_t k = 0; k < size; k += 2) {
                const uint16_t v = half(half_or_float(format));
                memcpy(p + k, &v, 2);
            }
    }
}

static const uint8_t sampled[] = { UAM_GFX_A8R8G8B8, UAM_GFX_RGBA32F, UAM_GFX_A8B8G8R8, UAM_GFX_R8G8B8A8,
    UAM_GFX_B8G8R8A8, UAM_GFX_R5G6B5, UAM_GFX_A1R5G5B5, UAM_GFX_R5G5B5A1, UAM_GFX_A4R4G4B4, UAM_GFX_L8,
    UAM_GFX_A8, UAM_GFX_A8L8, UAM_GFX_L16, UAM_GFX_R8, UAM_GFX_G8R8, UAM_GFX_G16R16, UAM_GFX_R16F,
    UAM_GFX_RG16F, UAM_GFX_RGBA16F, UAM_GFX_R32F, UAM_GFX_BC1, UAM_GFX_BC2, UAM_GFX_BC3 };

static uam_gfx_texture texture(unsigned format, unsigned w, unsigned h)
{
    const unsigned side = uam_gfx_format_block(format);
    return (uam_gfx_texture){ .addr = TEX, .w = (uint16_t)w, .h = (uint16_t)h, .format = (uint8_t)format,
        .shape = UAM_GFX_TEX_2D, .endian = UAM_ACC_LE,
        .pitch = (uint32_t)((w + side - 1) / side * uam_gfx_format_size(format)) };
}

/* Every texture format, layout and byte order, each texel seen: no filter, a target of binary32. */
static void formats(void)
{
    uam_gfx_program *fp = sampler(UAM_GFX_OP_TEX, UAM_GFX_TEX_2D, 1, 1, 0, 0, 0);
    for (unsigned i = 0; i < sizeof sampled * 6; i++) {
        const unsigned layout = i % 3;
        uam_gfx_state s = state();
        s.color[0] = surface(FRONT, UAM_GFX_RGBA32F, 32, 16);
        s.viewport = (uam_gfx_viewport){ 0, 0, 32, 16, 0, 1 };
        s.tex[0] = texture(sampled[i / 6], layout == UAM_GFX_SWIZZLED ? 32 : 28, 16);
        s.tex[0].layout = (uint8_t)layout;
        s.tex[0].endian = i / 3 & 1 ? UAM_ACC_BE : UAM_ACC_LE;
        for (unsigned c = 0; c < 4; c++)
            s.tex[0].remap[c] = i % 5 == 4 ? (uint8_t)below(7) : 0;
        texels(TEX, sampled[i / 6], 32 * 16);
        clear(&s, 1, 0, 0, 0, 0, 0);
        quad(&s, fp, 0, 0, 1);
        show(&s.color[0]);
    }
    uam_gfx_program_destroy(fp);
}

/* Filters, levels, wraps, shapes and the operations that sample. */
static void samples(void)
{
    static const uint8_t ops[] = { UAM_GFX_OP_TEX, UAM_GFX_OP_TXB, UAM_GFX_OP_TXL, UAM_GFX_OP_TXD,
                                   UAM_GFX_OP_TEX, UAM_GFX_OP_TXP };
    static const uint8_t shapes[] = { UAM_GFX_TEX_2D, UAM_GFX_TEX_2D, UAM_GFX_TEX_CUBE, UAM_GFX_TEX_1D };
    for (unsigned i = 0; i < 144; i++) {
        const unsigned shape = shapes[i % 4], f = i % 3 ? UAM_GFX_A8R8G8B8 : sampled[below(sizeof sampled)];
        uam_gfx_state s = state();
        uam_gfx_texture *t = &s.tex[0];
        *t = texture(f, 32, shape == UAM_GFX_TEX_CUBE ? 32 : shape == UAM_GFX_TEX_1D ? 1 : 16);
        t->shape = (uint8_t)shape;
        t->levels = (uint8_t)(1 + below(7));
        t->layout = (uint8_t)below(3);
        t->face_pitch = 0x4000;
        t->wrap_s = (uint8_t)(i >> 2 & 3);
        t->wrap_t = (uint8_t)below(4);
        t->mag = (uint8_t)(i & 1);
        t->min = (uint8_t)(i >> 1 & 1);
        t->mip = (uint8_t)(i / 5 % 3);
        t->lod_clamp = (uint8_t)below(2);
        t->lod_bias = unit() - 0.5f;
        t->lod_min = unit();
        t->lod_max = 1 + 3 * unit();
        for (unsigned c = 0; c < 4; c++)
            t->border[c] = unit();
        texels(TEX, f, 0x6000 * 6 / (unsigned)uam_gfx_format_size(f));
        const float size = i % 3 == 0 ? 0.31f : i % 3 == 1 ? 1.27f : 5.1f;
        uam_gfx_program *fp = sampler(ops[i % 6], shape, size, shape == UAM_GFX_TEX_1D ? 0 : size, -0.133f,
                                      -0.217f, ops[i % 6] == UAM_GFX_OP_TXP ? 1.7f : unit() * 4 - 1);
        clear(&s, 1, 0, 0, 0, 0, 0);
        quad(&s, fp, 0, 0, 1);
        show(&s.color[0]);
        uam_gfx_program_destroy(fp);
    }
}

/* What is drawn is sampled, as itself and as something else; surfaces that share bytes; a guest that
 * writes into what was drawn. */
static void aliases(void)
{
    uam_gfx_program *fp = sampler(UAM_GFX_OP_TEX, UAM_GFX_TEX_2D, 1, 1, 0, 0, 0);
    for (unsigned round = 0; round < 48; round++) {
        uam_gfx_state a = state(), b = state();
        a.color[0] = surface(TEX, round & 1 ? UAM_GFX_R5G6B5 : UAM_GFX_A8R8G8B8, 64, 32);
        a.color[0].layout = round & 2 ? UAM_GFX_SWIZZLED : UAM_GFX_LINEAR;
        a.color[0].endian = round & 4 ? UAM_ACC_BE : UAM_ACC_LE;
        a.viewport.h = 32;
        b.color[0].h = 32;              /* a texel a pixel: no sample between two */
        b.viewport.h = 32;
        clear(&a, 1, 0.1f, 0.5f, 0.3f, 1, 0);
        some(&a, NULL, 5, 1);
        b.tex[0] = (uam_gfx_texture){ .addr = TEX, .pitch = a.color[0].pitch, .w = 64, .h = 32,
            .format = a.color[0].format, .layout = a.color[0].layout, .endian = a.color[0].endian,
            .shape = UAM_GFX_TEX_2D };
        switch (round / 8) {
        case 1:                                         /* another format of its size */
            b.tex[0].format = round & 1 ? UAM_GFX_A8L8 : UAM_GFX_R8G8B8A8;
            break;
        case 2:                                         /* a part of it, or a smaller image */
            b.tex[0].w = 32;
            b.tex[0].h = 16;
            if (!(round & 2))
                b.tex[0].addr += 8 * (uint64_t)uam_gfx_format_size(b.tex[0].format) + 5 * b.tex[0].pitch;
            break;
        case 3: {                                       /* the guest writes a few rows */
            const unsigned at = 0x300 + 64 * below(20);
            for (unsigned i = 0; i < 700; i++)
                ram[TEX + at + i] = (uint8_t)rnd();
            break;
        }
        case 4:                                         /* a second surface over its middle */
            b.color[0] = surface(TEX + 4 * a.color[0].pitch, UAM_GFX_A8B8G8R8, 16, 10);
            b.color[0].pitch = a.color[0].pitch;
            b.viewport = (uam_gfx_viewport){ 0, 0, 16, 10, 0, 1 };
            quad(&b, NULL, 0, 0, 1);
            b.color[0] = surface(FRONT, UAM_GFX_A8R8G8B8, W, 32);
            b.viewport = (uam_gfx_viewport){ 0, 0, W, 32, 0, 1 };
            break;
        case 5: {                                       /* a target that is its own texture */
            vertex v[3] = { V(-1, -1, 0, 1, 0, 0, 0, 0), V(0, -1, 0, 1, 1, 0, 0, 0), V(-1, 1, 0, 1, 0, 1, 0, 0) };
            a.tex[0] = b.tex[0];
            a.tex[0].addr = TEX;
            /* each pixel is drawn once, and samples one of a part the draw does not touch */
            for (unsigned i = 0; i < 3; i++) {
                v[i].v[1][0] = v[i].v[1][0] * 0.4f + 0.55f;
                v[i].v[0][0] = v[i].v[0][0] * 0.45f - 0.5f;
            }
            draw(&a, fp, v, 3);
            break;
        }
        default:
            break;
        }
        clear(&b, 1, 0, 0, 0, 1, 0);
        quad(&b, fp, 0, 0, 1);
        show(&b.color[0]);
        some(&a, NULL, 1, 1);                           /* drawn on from there */
        show(&a.color[0]);
    }
    /* depth as a colour: its upper 16 bits */
    uam_gfx_state s = state();
    s.depth = surface(DEPTH, UAM_GFX_D24S8, W, H);
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_LESS };
    clear(&s, 1 | UAM_GFX_CLEAR_DEPTH | UAM_GFX_CLEAR_STENCIL, 0, 0, 0, 0, 0xFFFFFF00);
    some(&s, NULL, 6, 1);
    s.tex[0] = texture(UAM_GFX_G16R16, W, H);
    s.tex[0].addr = DEPTH;
    s.tex[0].pitch = s.depth.pitch;
    memset(s.tex[0].remap, UAM_GFX_REMAP_G, 4);
    s.depth.format = 0;
    quad(&s, fp, 0, 0, 1);
    show(&s.color[0]);
    uam_gfx_program_destroy(fp);
}

/* Programs of both stages: constants, what a pixel knows of itself, a depth of its own, differences,
 * pixels left out. */
static void programs(void)
{
    static const float lits[8] = { 1.0f / W, 1.0f / H, 0.5f, 0.25f, 0.5f, 0.5f, 0.1f, 0 };
    static const uam_gfx_ins vins[] = {
        { .op = UAM_GFX_OP_MAD, .file = UAM_GFX_FILE_OUTPUT, .mask = 15, .src = { SRC(INPUT, 0), SRC(CONST, 0),
          SRC(CONST, 1) } },
        { .op = UAM_GFX_OP_MUL, .file = UAM_GFX_FILE_OUTPUT, .mask = 15, .dst = UAM_GFX_OUT_ATTR(3),
          .src = { SRC(INPUT, 1), SRC(CONST, 2) } },
    };
    static const uam_gfx_ins fins[] = {
        /* the window's x, y, z and 1 / w */
        { .op = UAM_GFX_OP_MUL, .file = UAM_GFX_FILE_TEMP, .mask = 15, .src = { SRC(INPUT, UAM_GFX_IN_WINDOW),
          SRC(LITERAL, 0) } },
        { .op = UAM_GFX_OP_SGT, .file = UAM_GFX_FILE_TEMP, .mask = 1, .cc_write = 1, .dst = 1,
          .src = { SRCX(INPUT, UAM_GFX_IN_FACE, 0), SRCX(LITERAL, 1, 0xFF) } },
        { .op = UAM_GFX_OP_IF, .cc_test = UAM_GFX_CC_NE },
        { .op = UAM_GFX_OP_ADD, .file = UAM_GFX_FILE_TEMP, .mask = 15, .src = { SRC(INPUT, 3), SRC(TEMP, 0) },
          .scale = -1 },
        { .op = UAM_GFX_OP_ELSE },
        { .op = UAM_GFX_OP_DDX, .file = UAM_GFX_FILE_TEMP, .mask = 5, .src = { SRC(INPUT, 3) }, .scale = 3 },
        { .op = UAM_GFX_OP_ENDIF },
        { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .mask = 15, .src = { SRC(TEMP, 0) }, .sat = 1 },
        { .op = UAM_GFX_OP_SLT, .mask = 15, .cc_write = 2, .src = { SRC(INPUT, 3), SRCX(LITERAL, 1, 0xAA) } },
        { .op = UAM_GFX_OP_KIL, .cc_test = UAM_GFX_CC_NE, .cc_reg = 1, .cc_swz = UAM_GFX_SWZ(1, 1, 1, 1) },
        /* depth from the attribute's x: planes that cut each other */
        { .op = UAM_GFX_OP_MAD, .file = UAM_GFX_FILE_OUTPUT, .mask = 1, .dst = UAM_GFX_OUT_DEPTH,
          .src = { SRC(INPUT, 3), SRC(LITERAL, 1), SRCX(LITERAL, 0, 0xFF) } },
    };
    uam_gfx_program *vp = program(UAM_GFX_STAGE_VERTEX, vins, 2, NULL, 0);
    uam_gfx_program *fp = program(UAM_GFX_STAGE_FRAGMENT, fins, sizeof fins / sizeof fins[0], lits, 2);
    uam_gfx_program *flat = program(UAM_GFX_STAGE_FRAGMENT, fins, sizeof fins / sizeof fins[0] - 1, lits, 2);
    for (unsigned round = 0; round < 24; round++) {
        uam_gfx_state s = state();
        s.depth = surface(DEPTH, UAM_GFX_D24S8, W, H);
        s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_LESS };
        const float k[12] = { 0.7f + unit() / 2, 0.7f, 0.5f, 1, unit() / 4, 0, 0, 0, 1, 0.9f, 0.8f, 0.7f };
        const uam_gfx_consts c = { .vertex = k, .nvertex = 3 };
        clear(&s, 1 | UAM_GFX_CLEAR_DEPTH | UAM_GFX_CLEAR_STENCIL, 0, 0, 0.2f, 0, 0xFFFFFF00);
        for (unsigned i = 0; i < 5; i++) {
            const vertex v[3] = { anywhere(1.2f), anywhere(1.2f), anywhere(1.2f) };
            draw_as(&s, vp, round & 1 ? fp : flat, &c, UAM_GFX_TRIANGLES, v, 3);
        }
        show(&s.color[0]);
        contents(s);
    }
    uam_gfx_program_destroy(vp);
    uam_gfx_program_destroy(fp);
    uam_gfx_program_destroy(flat);
}

/* Vertices from memory: types, byte orders, indices near and far apart, one element for many. */
static void vertices(void)
{
    static const uint8_t types[] = { UAM_GFX_V_F32, UAM_GFX_V_F16, UAM_GFX_V_SNORM16, UAM_GFX_V_UNORM8 };
    static const uint8_t sizes[] = { 4, 2, 2, 1 };
    for (unsigned round = 0; round < 64; round++) {
        uam_gfx_state s = state();
        const unsigned type = round % 4, comps = 3 + (round >> 2 & 1), n = 300;
        const uint8_t endian = round & 8 ? UAM_ACC_BE : UAM_ACC_LE;
        const uint32_t far = round % 3 == 2 ? 1700 : 1;             /* from a vertex to the next used */
        s.stream[0] = (uam_gfx_stream){ .addr = VERTS, .stride = 16, .type = UAM_GFX_V_F32, .ncomp = 3,
                                        .endian = endian };
        s.stream[1] = (uam_gfx_stream){ .addr = VERTS + 0x100000, .stride = sizes[type] * comps,
            .type = types[type], .ncomp = (uint8_t)comps, .endian = endian, .divisor = round % 9 == 4 ? 3 : 0 };
        if (round % 9 == 7)
            s.stream[1].stride = 0;
        for (unsigned i = 0; i < 30; i++) {
            const vertex v = anywhere(1);
            uint8_t *p = ram + VERTS + (size_t)i * far * 16;
            for (unsigned c = 0; c < 3; c++) {
                uint32_t u;
                memcpy(&u, &v.v[0][c], 4);
                for (unsigned b = 0; b < 4; b++)
                    p[4 * c + b] = (uint8_t)(u >> (endian == UAM_ACC_BE ? 24 - 8 * b : 8 * b));
            }
        }
        for (unsigned i = 0; i < n; i++)
            for (unsigned c = 0; c < comps; c++) {
                const float v = unit();
                uint32_t u = type == 1 ? half(v) : type == 2 ? (uint32_t)(v * 32767) : (uint32_t)(v * 255);
                if (type == 0)
                    memcpy(&u, &v, 4);
                for (uint32_t k = i; k < 30 * far; k += n)
                    for (unsigned b = 0; b < sizes[type]; b++)
                        ram[VERTS + 0x100000 + (size_t)(k * comps + c) * sizes[type] + b] =
                            (uint8_t)(u >> (endian == UAM_ACC_BE ? 8 * (sizes[type] - 1 - b) : 8 * b));
            }
        uam_gfx_draw_info d = { .prim = (uint8_t)(round % 3), .count = 18, .instance = 7,
                                .first = far == 1 ? below(8) : 0 };
        if (round & 16 || far > 1) {
            const bool wide = round & 1;
            d.index = (uam_gfx_indices){ .addr = VERTS + 0x180000 + 2 * below(9),
                .type = wide ? UAM_GFX_INDEX_U32 : UAM_GFX_INDEX_U16, .endian = endian };
            for (unsigned i = 0; i < d.count; i++) {
                const uint32_t v = below(22) * far;
                for (unsigned b = 0; b < (wide ? 4u : 2u); b++)
                    ram[d.index.addr + i * (wide ? 4 : 2) + b] =
                        (uint8_t)(v >> (endian == UAM_ACC_BE ? (wide ? 24 : 8) - 8 * b : 8 * b));
            }
        }
        if (round == 60)
            s.stream[1].addr = HOLE - 100;              /* zeros where there is no memory */
        clear(&s, 1, 0, 0, 0.1f, 1, 0);
        ok(uam_gfx_draw(g, &s, NULL, NULL, NULL, &d, NULL), "a draw from memory");
        show(&s.color[0]);
    }
}

static const struct { const char *name; void (*make)(void); } scenes[] = {
    { "targets", targets }, { "edges", edges }, { "triangles", triangles }, { "depth", depth },
    { "output", output }, { "formats", formats }, { "samples", samples }, { "aliases", aliases },
    { "programs", programs }, { "vertices", vertices },
};

int main(int argc, char **argv)
{
    const uam_gfx_mem m = { mem_read, mem_write, NULL };
    if (argc != 2)
        return 2;
    for (size_t i = 0; i < sizeof scenes / sizeof scenes[0]; i++) {
        char path[4096];
        snprintf(path, sizeof path, "%s/%s.gfx", argv[1], scenes[i].name);
        FILE *f = fopen(path, "wb");
        g = uam_gfx_create(&m);
        if (!f || !g)
            return 1;
        memset(ram, 0, sizeof ram);
        rng = 0x1234567u + (uint32_t)i;
        frames = 0;
        ok(uam_gfx_capture_begin(g, &(uam_gfx_capture){ .write = to_file, .peek = mem_read, .ctx = f }),
           "a capture");
        scenes[i].make();
        uam_gfx_capture_end(g);
        uam_gfx_destroy(g);
        if (fclose(f))
            return 1;
        printf("%s\n", scenes[i].name);
    }
    return 0;
}
