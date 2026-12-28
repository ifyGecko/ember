/*
 * test_gfx.c - The 3D library (uam/gfx.h, docs/gfx.md): surfaces, clears, clipping, facing,
 * coverage, depth, interpolation, against an array as memory.
 *
 * Exact checks: coverage against a rule written another way (a centre is inside when an odd
 * number of edges cross its row at or left of it); random meshes, turned and clipped, that
 * cover each pixel once; each clip plane against the pixels it must leave; the depth
 * functions' truth table; conversions against exact values; the words and byte orders of the
 * formats; what a clear, a scissor and a pixel that fails leave alone; a failed access;
 * refusals. Perspective: against the same picture computed in the host's binary64, within a
 * bound. One draw against the same triangles in many draws: the same bytes.
 *
 * Golden frames: a few scenes, each surface's bytes hashed and compared with
 * tests/unit/gfx_golden.txt.
 *
 *   test_gfx GOLDEN          check
 *   test_gfx --write FILE    write the hashes (a new golden file; by hand only)
 *   test_gfx --ppm DIR       write each scene's colours to DIR/<scene>.ppm, to be looked at
 *
 * Reading a mismatch. The library promises the same bytes on every host, so one file serves
 * all of them. If a hash differs on one host or compiler only, that build broke a rule of
 * arithmetic (src/gfx/gfx_int.h): suspect a multiply fused with an add first (the
 * gfx-arith test looks for one), then flags such as -ffast-math, then a floating-point
 * environment that is not the default. Do not write a new file for it. If it differs everywhere,
 * the drawing changed: compare --ppm of both versions, and write a new file only for a change
 * that was meant and that docs/gfx.md describes. The exact checks above do not depend on
 * the hashes, so a wrong picture that was written as golden still fails them.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/gfx.h"
#include "uam/gfx_ir.h"
#include "uam/video.h"

static int n_checks, n_failed;
static const char *where = "";

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond) && ++n_failed <= 50) {                                 \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__, where); \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

static uint64_t rng = 0x9E3779B97F4A7C15u;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}
static int rnd_in(int lo, int hi) { return lo + (int)(rnd() % (unsigned)(hi - lo + 1)); }

/* ---- memory ------------------------------------------------------------------------------ */

#define BASE  UINT64_C(0x1234500000)
#define DEPTH (BASE + 0x100000)
static uint8_t  ram[0x200000];
static uint64_t bad_lo, bad_hi;        /* addresses that fail */
static unsigned long reads, writes;

static bool reach(uint64_t addr, size_t n)
{
    if (addr < BASE || addr - BASE > sizeof ram || n > sizeof ram - (addr - BASE)) {
        CHECK(0, "access outside memory: %llx + %zu", (unsigned long long)addr, n);
        return false;
    }
    return addr + n <= bad_lo || addr >= bad_hi;
}
static bool mem_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    (void)ctx;
    reads++;
    if (!reach(addr, n))
        return false;
    memcpy(buf, ram + (addr - BASE), n);
    return true;
}
static bool mem_write(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    (void)ctx;
    writes++;
    if (!reach(addr, n))
        return false;
    memcpy(ram + (addr - BASE), buf, n);
    return true;
}

static uam_gfx *G;

static uint32_t word_at(const uam_gfx_surface *s, unsigned x, unsigned y, unsigned k)
{
    const unsigned size = s->format == UAM_GFX_D16 ? 2 : 4;
    const uint8_t *p = ram + (s->addr - BASE) + (size_t)y * s->pitch +
                       x * uam_gfx_format_size(s->format) + 4 * k;
    uint32_t v = 0;
    for (unsigned i = 0; i < size; i++)
        v |= (uint32_t)p[i] << 8 * (s->endian == UAM_ACC_LE ? i : size - 1 - i);
    return v;
}
static uint32_t color_at(const uam_gfx_state *s, unsigned x, unsigned y)
{
    return word_at(&s->color[0], x, y, 0);
}
static float float_at(const uam_gfx_state *s, unsigned x, unsigned y, unsigned k)
{
    const uint32_t b = word_at(&s->color[0], x, y, k);
    float f;
    memcpy(&f, &b, sizeof f);
    return f;
}

/* A w x h colour surface and a depth surface, memory zeroed; the viewport is the surface with
 * y down, so that clip (x, y) with w = 1 is a window position: see win(). */
static uam_gfx_state target(unsigned w, unsigned h, unsigned color, unsigned depth)
{
    uam_gfx_state s;
    memset(&s, 0, sizeof s);
    memset(ram, 0, sizeof ram);
    if (color) {
        s.ncolor = 1;
        s.color[0] = (uam_gfx_surface){ .addr = BASE + 64, .w = (uint16_t)w, .h = (uint16_t)h,
            .pitch = (uint32_t)(w * uam_gfx_format_size(color)) + 32,
            .format = (uint8_t)color, .endian = UAM_ACC_LE };
    }
    if (depth)
        s.depth = (uam_gfx_surface){ .addr = DEPTH, .w = (uint16_t)w, .h = (uint16_t)h,
            .pitch = (uint32_t)(w * uam_gfx_format_size(depth)) + 16,
            .format = (uint8_t)depth, .endian = UAM_ACC_BE };
    s.viewport = (uam_gfx_viewport){ 0, 0, (float)w, (float)h, 0, 1 };
    return s;
}

/* Vertices of position and colour. */
typedef struct vtx { float p[4], c[4]; } vtx;

/* A vertex at window (x, y) of a w x h viewport (powers of two: exact), clip w = 1. */
static vtx win(const uam_gfx_state *s, float x, float y, float z, uint32_t rgb)
{
    return (vtx){ { x * 2 / s->viewport.w - 1, y * 2 / s->viewport.h - 1, z, 1 },
                  { (float)(rgb >> 16 & 255) / 255, (float)(rgb >> 8 & 255) / 255,
                    (float)(rgb & 255) / 255, 1 } };
}

static uint64_t draw_prim(const uam_gfx_state *s, unsigned prim, const vtx *v, unsigned n)
{
    uam_gfx_counts c;
    const uam_gfx_draw_info d = { .prim = (uint8_t)prim, .ninputs = 2, .count = n,
                                  .inputs = v->p };
    const uam_status st = uam_gfx_draw(G, s, NULL, NULL, NULL, &d, &c);
    CHECK(st == UAM_OK, "draw: %s", uam_status_str(st));
    return c.samples;
}
static uint64_t draw(const uam_gfx_state *s, const vtx *v, unsigned n)
{
    return draw_prim(s, UAM_GFX_TRIANGLES, v, n);
}

static uint64_t hash(uint64_t h, const void *p, size_t n)       /* FNV-1a */
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * UINT64_C(0x100000001B3);
    return h;
}
#define HASH0 UINT64_C(0xCBF29CE484222325)

/* ---- coverage ------------------------------------------------------------------------------ */

/* The rule another way. Corners in 1/256 pixel. Along the row of the centre, an edge counts
 * when it spans the row, its upper end included and its lower one not, and crosses it at the
 * centre or left of it; an odd count is inside. An edge along the row spans nothing. */
static bool inside(const int (*c)[2], unsigned n, int px, int py)
{
    const long long x = px * 256 + 128, y = py * 256 + 128;
    bool in = false;
    for (unsigned i = 0; i < n; i++) {
        const int *a = c[i], *b = c[(i + 1) % n];
        if (a[1] > b[1]) {
            const int *t = a;
            a = b;
            b = t;
        }
        if (y >= a[1] && y < b[1] &&
            (long long)(b[0] - a[0]) * (y - a[1]) <= (x - a[0]) * (long long)(b[1] - a[1]))
            in = !in;
    }
    return in;
}

static void check_triangle(const uam_gfx_state *base, const int (*c)[2])
{
    uam_gfx_state s = *base;
    memset(ram, 0, 0x8000);
    vtx v[3];
    for (unsigned i = 0; i < 3; i++)
        v[i] = win(&s, (float)c[i][0] / 256, (float)c[i][1] / 256, 0, 0xFFFFFF);
    const uint64_t n = draw(&s, v, 3);
    uint64_t want = 0;
    for (unsigned y = 0; y < s.color[0].h; y++)
        for (unsigned x = 0; x < s.color[0].w; x++) {
            const bool in = inside(c, 3, (int)x, (int)y);
            want += in;
            CHECK((color_at(&s, x, y) != 0) == in, "(%d %d) (%d %d) (%d %d): pixel %u %u, want %d",
                  c[0][0], c[0][1], c[1][0], c[1][1], c[2][0], c[2][1], x, y, in);
        }
    CHECK(n == want, "samples %llu, want %llu", (unsigned long long)n, (unsigned long long)want);
}

static void test_fill_rule(void)
{
    where = "fill rule";
    const uam_gfx_state s = target(32, 32, UAM_GFX_A8R8G8B8, 0);
    /* on centres: a square's top and left sides are in, its bottom and right ones out */
    const uint32_t on[2][3][2] = { { { 4, 4 }, { 12, 4 }, { 4, 12 } },
                                   { { 12, 4 }, { 12, 12 }, { 4, 12 } } };
    uam_gfx_state d = s;
    vtx v[6];
    for (unsigned t = 0; t < 6; t++)
        v[t] = win(&s, (float)on[t / 3][t % 3][0] + 0.5f, (float)on[t / 3][t % 3][1] + 0.5f, 0,
                   0xFFFFFF);
    CHECK(draw(&d, v, 6) == 64, "a square on centres");
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++)
            CHECK((color_at(&d, x, y) != 0) == (x >= 4 && x < 12 && y >= 4 && y < 12),
                  "square at %u %u", x, y);
    /* thin and tiny ones, both ways round, on the centres' grid and off it */
    for (unsigned i = 0; i < 3000; i++) {
        int c[3][2];
        const int step = i % 3 == 0 ? 128 : i % 3 == 1 ? 32 : 1;
        const int size = i % 2 ? 32 * 256 : 4 * 256;
        const int ox = rnd_in(0, 32 * 256 - size), oy = rnd_in(0, 32 * 256 - size);
        for (unsigned k = 0; k < 3; k++) {
            c[k][0] = (ox + rnd_in(0, size)) / step * step;
            c[k][1] = (oy + rnd_in(0, size)) / step * step;
        }
        check_triangle(&s, (const int (*)[2])c);
    }
}

/* A mesh of (N x N) cells over the whole target and past it, its inner corners moved by less
 * than a quarter of a cell (every cell stays convex): each pixel is drawn once, which the
 * samples count, and every pixel is reached, which a depth test that lets a pixel pass once
 * counts. */
#define N 9
static void test_mesh(void)
{
    where = "mesh";
    for (unsigned round = 0; round < 60; round++) {
        uam_gfx_state s = target(128, 128, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
        vtx g[N + 1][N + 1];
        /* perspective, and corners outside the volume and behind the eye */
        const float over = round % 3 ? 1.7f : 1.0f;
        for (unsigned y = 0; y <= N; y++)
            for (unsigned x = 0; x <= N; x++) {
                const bool edge = !x || !y || x == N || y == N;
                float fx = ((float)x * 2 / N - 1) * over, fy = ((float)y * 2 / N - 1) * over;
                if (!edge) {
                    fx += (float)rnd_in(-45, 45) / 100 / N;
                    fy += (float)rnd_in(-45, 45) / 100 / N;
                }
                const float w = round % 2 ? 1 + (float)rnd_in(0, 300) / 100 : 1;
                g[y][x] = (vtx){ { fx * w, fy * w, 0, w }, { 1, 1, 1, 1 } };
            }
        static vtx v[N * N * 6];
        unsigned n = 0;
        for (unsigned y = 0; y < N; y++)
            for (unsigned x = 0; x < N; x++) {
                const vtx q[4] = { g[y][x], g[y][x + 1], g[y + 1][x + 1], g[y + 1][x] };
                static const uint8_t cut[2][2][3] = { { { 0, 1, 2 }, { 0, 2, 3 } },
                                                      { { 0, 1, 3 }, { 1, 2, 3 } } };
                const unsigned k = rnd() & 1;
                for (unsigned t = 0; t < 2; t++) {
                    const unsigned r = rnd() % 3, back = rnd() & 1;
                    for (unsigned i = 0; i < 3; i++)
                        v[n++] = q[cut[k][t][(r + (back ? 3 - i : i)) % 3]];
                }
            }
        /* a pixel's first draw stores depth 0.5 over the 0 there; NOTEQUAL drops a second */
        const uint64_t all = draw(&s, v, n);
        s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_NOTEQUAL };
        const uint64_t once = draw(&s, v, n);
        CHECK(all == 128 * 128, "round %u: %llu pixels drawn, want %u", round,
              (unsigned long long)all, 128 * 128);
        CHECK(once == 128 * 128, "round %u: %llu pixels reached", round, (unsigned long long)once);
    }
}

/* A fan about a corner behind the eye or far outside: its triangles are cut by several planes
 * and still cover the volume's part once. */
static void test_mesh_clipped(void)
{
    where = "clipped fans";
    for (unsigned round = 0; round < 400; round++) {
        uam_gfx_state s = target(64, 64, UAM_GFX_A8R8G8B8, UAM_GFX_D16);
        /* a big quad about the volume, split at a random inner point into four */
        const float r = 1.5f + (float)rnd_in(0, 1000) / 10;
        vtx c[4];
        for (unsigned i = 0; i < 4; i++) {
            const float w = (float)rnd_in(1, 400) / 100;
            c[i] = (vtx){ { (i == 1 || i == 2 ? r : -r) * w, (i >= 2 ? r : -r) * w, 0, w },
                          { 1, 1, 1, 1 } };
        }
        const float mw = (float)rnd_in(1, 300) / 100;
        const vtx m = { { (float)rnd_in(-1400, 1400) / 1000 * mw,
                          (float)rnd_in(-1400, 1400) / 1000 * mw, 0, mw }, { 1, 1, 1, 1 } };
        vtx v[12];
        for (unsigned i = 0; i < 4; i++) {
            v[3 * i] = m;
            v[3 * i + 1] = c[i];
            v[3 * i + 2] = c[(i + 1) % 4];
        }
        const uint64_t all = draw(&s, v, 12);
        s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_NOTEQUAL };
        const uint64_t once = draw(&s, v, 12);
        CHECK(all == 64 * 64 && once == 64 * 64, "round %u: %llu drawn, %llu reached", round,
              (unsigned long long)all, (unsigned long long)once);
    }
}

/* Slivers. A quadrilateral cut along a diagonal through pixel centres covers what it covers
 * when one half is cut again at a point a hair off the diagonal, each pixel once. The sliver
 * between, clipped, has corners that the 1/256 grid moves across each other: its polygon can
 * be dented, and parts of its fan turn the wrong way. The point is 1/128 to 1/32 pixel off: a
 * sliver thinner than the grid may be turned over as a whole and overlap its neighbours, as
 * docs/gfx.md says. */
/* Corners 0 1 2 3 round the quadrilateral as 0 2 1 3, 4 the point off the diagonal 0 1. */
static void check_sliver(const vtx c[5], unsigned turn, unsigned round)
{
    static const uint8_t two[2][3] = { { 0, 1, 2 }, { 1, 0, 3 } };
    static const uint8_t four[4][3] = { { 0, 1, 4 }, { 1, 2, 4 }, { 2, 0, 4 }, { 1, 0, 3 } };
    vtx v[12];
    uam_gfx_state s = target(64, 64, UAM_GFX_A8R8G8B8, 0);
    for (unsigned i = 0; i < 6; i++)
        v[i] = c[two[i / 3][(i + turn) % 3]];
    const uint64_t want = draw(&s, v, 6);
    const uint64_t shape = hash(HASH0, ram, 0x8000);
    memset(ram, 0, 0x8000);
    for (unsigned i = 0; i < 12; i++)
        v[i] = c[four[i / 3][(i + turn) % 3]];
    const uint64_t all = draw(&s, v, 12);
    CHECK(all == want && hash(HASH0, ram, 0x8000) == shape, "round %u: %llu drawn, %llu whole",
          round, (unsigned long long)all, (unsigned long long)want);
}

static void test_slivers(void)
{
    where = "slivers";
    /* one whose fan has a pixel in a piece of each sign: drawn twice if a piece alone decided */
    static const float dent[5][4] = {
        { 0x1.58p+0f, 0x1.0cp+1f, 0, 2 }, { -0x1.7cp+3f, -0x1.02aaacp+2f, 0, 0x1.555556p+1f },
        { 0x1.ecp+0f, -0x1.fap+1f, 0, 1 }, { -0x1.b8p+1f, 0x1.aeaaacp+2f, 0, 0x1.555556p+0f },
        { -0x1.6aap-4f, 0x1.8aap-3f, 0, 0x1.555556p-2f },
    };
    vtx f[5];
    for (unsigned i = 0; i < 5; i++) {
        f[i] = (vtx){ { 0 }, { 1, 1, 1, 1 } };
        memcpy(f[i].p, dent[i], sizeof f[i].p);
    }
    check_sliver(f, 0, 0);
    for (unsigned round = 0; round < 5000; round++) {
        uam_gfx_state s = target(64, 64, UAM_GFX_A8R8G8B8, 0);
        int dx = rnd_in(-3, 3), dy = rnd_in(-3, 3);
        if (!dx && !dy)
            dx = 1;
        const float ox = (float)rnd_in(0, 63) + 0.5f, oy = (float)rnd_in(0, 63) + 0.5f;
        const float t0 = (float)-rnd_in(1, 80), t1 = (float)rnd_in(1, 80);
        const float t = (float)rnd_in((int)t0 / 2, (int)t1 / 2), e = (float)rnd_in(2, 8) / 256;
        const float r = (float)rnd_in(2, 80);
        const float at[5][2] = {
            { ox + (float)dx * t0, oy + (float)dy * t0 }, { ox + (float)dx * t1, oy + (float)dy * t1 },
            { ox - (float)dy * r, oy + (float)dx * r }, { ox + (float)dy * r, oy - (float)dx * r },
            { ox + (float)dx * t - (float)dy * e, oy + (float)dy * t + (float)dx * e },
        };
        vtx c[5];
        for (unsigned i = 0; i < 5; i++) {
            c[i] = win(&s, at[i][0], at[i][1], 0, 0xFFFFFF);
            const float w = (float)rnd_in(1, 8) / 3;
            for (unsigned k = 0; k < 4; k++)
                c[i].p[k] *= w;
        }
        check_sliver(c, rnd() % 3, round + 1);
    }
}

/* ---- clipping --------------------------------------------------------------------------------- */

static void test_clip(void)
{
    where = "clip";
    /* A viewport inside the surface: nothing is drawn outside it, all of it is drawn. */
    uam_gfx_state s = target(64, 64, UAM_GFX_A8R8G8B8, 0);
    s.viewport = (uam_gfx_viewport){ 16, 8, 32, 40, 0, 1 };
    const vtx big[3] = { { { -9, -9, 0, 1 }, { 1, 1, 1, 1 } }, { { 30, -9, 0, 1 }, { 1, 1, 1, 1 } },
                         { { -9, 30, 0, 1 }, { 1, 1, 1, 1 } } };
    CHECK(draw(&s, big, 3) == 32 * 40, "the viewport is filled");
    for (unsigned y = 0; y < 64; y++)
        for (unsigned x = 0; x < 64; x++)
            CHECK((color_at(&s, x, y) != 0) == (x >= 16 && x < 48 && y >= 8 && y < 48),
                  "viewport at %u %u", x, y);

    /* Each plane alone: a quad across half the volume's width, one of whose sides lies past one
     * plane, must fill the pixels up to it: along the axis from 0 (inside) to 3 (outside),
     * slanted, so that a corner moved onto the plane instead of cut there would show. */
    for (unsigned plane = 0; plane < 4; plane++) {
        s = target(64, 64, UAM_GFX_A8R8G8B8, 0);
        const unsigned axis = plane / 2, other = 1 - axis;
        const float sign = plane % 2 ? 1 : -1;
        vtx q[4];
        for (unsigned i = 0; i < 4; i++) {
            q[i] = (vtx){ { 0, 0, 0, 1 }, { 1, 1, 1, 1 } };
            q[i].p[axis] = i == 1 || i == 2 ? 3 * sign : 0;
            q[i].p[other] = (i >= 2 ? 0.5f : -0.5f) + (i == 1 || i == 2 ? 0.75f : 0);
        }
        const vtx t[6] = { q[0], q[1], q[2], q[0], q[2], q[3] };
        CHECK(draw(&s, t, 6) == 32 * 32, "plane %u", plane);
        for (unsigned i = 0; i < 64; i++) {
            const bool in = plane % 2 ? i >= 32 : i < 32;
            CHECK((color_at(&s, axis ? 32 : i, axis ? i : 32) != 0) == in, "plane %u at %u",
                  plane, i);
        }
    }
    /* near and far: z runs across x, from -3 at the left edge to 3 at the right */
    for (unsigned zero = 0; zero < 2; zero++) {
        s = target(64, 64, UAM_GFX_A8R8G8B8, UAM_GFX_D16);
        s.clip_z = (uint8_t)zero;
        s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_ALWAYS };
        const vtx q[4] = { { { -1, -1, -2, 1 }, { 1, 1, 1, 1 } }, { { 1, -1, 2, 1 }, { 1, 1, 1, 1 } },
                           { { -1, 1, -2, 1 }, { 1, 1, 1, 1 } }, { { 1, 1, 2, 1 }, { 1, 1, 1, 1 } } };
        const unsigned from = zero ? 32 : 16, to = 48;
        CHECK(draw_prim(&s, UAM_GFX_TRIANGLE_STRIP, q, 4) == (to - from) * 64, "z, volume %u", zero);
        for (unsigned x = 0; x < 64; x++) {
            const uint32_t z = word_at(&s.depth, x, 20, 0);
            CHECK((color_at(&s, x, 20) != 0) == (x >= from && x < to), "z %u at %u", zero, x);
            const double want = ((double)x + 0.5 - from) / (to - from) * 65535;
            CHECK(x < from || x >= to ? z == 0 : fabs(z - want) < 1.01, "depth %u at %u, want %f",
                  z, x, want);
        }
    }
    /* behind the eye: a floor running from under the eye to behind it stops at the edge */
    s = target(64, 64, UAM_GFX_RGBA32F, 0);
    const vtx floor3[3] = { { { -40, 1, 0, 4 }, { 1, 1, 1, 1 } }, { { 40, 1, 0, 4 }, { 1, 1, 1, 1 } },
                            { { 0, 1, 0, -4 }, { 1, 1, 1, 1 } } };
    const uint64_t n = draw(&s, floor3, 3);
    CHECK(n == 64 * 24, "behind the eye: %llu", (unsigned long long)n);  /* y/w from 1/4 to 1 */
    /* entirely outside each plane, w = 0, and positions that are no numbers */
    s = target(64, 64, UAM_GFX_A8R8G8B8, 0);
    const float bad[][4] = { { -2, 0, 0, 1 }, { 2, 0, 0, 1 }, { 0, -2, 0, 1 }, { 0, 2, 0, 1 },
                             { 0, 0, -2, 1 }, { 0, 0, 2, 1 }, { 0, 0, 0, -1 }, { 0, 0, 0, 0 },
                             { NAN, 0, 0, 1 }, { 0, INFINITY, 0, 1 }, { 0, 0, 0, INFINITY },
                             { 1e35f, 0, 0, 1 } };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(bad); i++) {
        vtx v[3];
        for (unsigned k = 0; k < 3; k++) {
            v[k] = (vtx){ { 0, 0, 0, 0 }, { 1, 1, 1, 1 } };
            memcpy(v[k].p, bad[i], sizeof bad[i]);
            v[k].p[0] += k == 1 ? 0.1f : 0;
            v[k].p[1] += k == 2 ? 0.1f : 0;
        }
        CHECK(draw(&s, v, 3) == 0, "outside, case %u", i);
    }
    /* values of every size: nothing leaves the viewport or the memory */
    s.viewport = (uam_gfx_viewport){ 16, 8, 32, 40, 0, 1 };
    for (unsigned i = 0; i < 20000; i++) {
        vtx v[3];
        for (unsigned k = 0; k < 12; k++) {
            uint32_t b = rnd() ^ rnd() << 16;
            if (i % 2)
                b = (b & 0x80FFFFFFu) | (uint32_t)rnd_in(0x3C, 0x42) << 24;
            memcpy(&v[k / 4].p[k % 4], &b, 4);
            memcpy(&v[k / 4].c[k % 4], &b, 4);
        }
        draw(&s, v, 3);
    }
    for (unsigned y = 0; y < 64; y++)
        for (unsigned x = 0; x < 64; x++)
            CHECK((x >= 16 && x < 48 && y >= 8 && y < 48) || !color_at(&s, x, y),
                  "random: outside the viewport at %u %u", x, y);
}

/* ---- facing, primitives, scissor, viewport ------------------------------------------------------ */

static void test_cull(void)
{
    where = "cull";
    for (unsigned c = 0; c < 32; c++) {
        uam_gfx_state s = target(32, 32, UAM_GFX_A8R8G8B8, 0);
        const bool cw = c & 1, flip = c >> 4;
        s.front = c >> 1 & 1;
        s.cull = (uint8_t)(c >> 2 & 3);
        if (flip) {                             /* y up: the picture turns over */
            s.viewport.y = 32;
            s.viewport.h = -32;
        }
        /* clockwise seen with row 0 at the top, before the flip */
        vtx v[3] = { { { -1, -1, 0, 1 }, { 1, 1, 1, 1 } }, { { 1, -1, 0, 1 }, { 1, 1, 1, 1 } },
                     { { -1, 1, 0, 1 }, { 1, 1, 1, 1 } } };
        if (!cw) {
            const vtx t = v[1];
            v[1] = v[2];
            v[2] = t;
        }
        const bool front = (cw != flip) == (s.front == UAM_GFX_FRONT_CW);
        const bool gone = s.cull & (front ? UAM_GFX_CULL_FRONT : UAM_GFX_CULL_BACK);
        CHECK((draw(&s, v, 3) == 0) == gone, "case %u", c);
        CHECK(gone || color_at(&s, 0, flip ? 31 : 0), "case %u: the corner", c);
        /* clipped, the same */
        for (unsigned i = 0; i < 3; i++)
            for (unsigned k = 0; k < 2; k++)
                v[i].p[k] = v[i].p[k] * 5 + 1;
        CHECK((draw(&s, v, 3) == 0) == gone, "case %u, clipped", c);
    }
}

static void test_prims(void)
{
    where = "primitives";
    /* a strip and a fan of a hexagon and the same triangles as a list; none culled as back */
    uam_gfx_state s = target(64, 64, UAM_GFX_A8R8G8B8, 0);
    s.cull = UAM_GFX_CULL_BACK;
    s.front = UAM_GFX_FRONT_CW;
    s.flat = 1;
    static const float hex[6][2] = { { 20, 4 }, { 44, 4 }, { 60, 32 }, { 44, 60 }, { 20, 60 }, { 4, 32 } };
    static const uint32_t rgb[6] = { 0x110000, 0x220000, 0x330000, 0x440000, 0x550000, 0x660000 };
    vtx fan[7], strip[8];
    for (unsigned i = 0; i < 6; i++)
        fan[i] = win(&s, hex[i][0], hex[i][1], 0, rgb[i]);
    static const uint8_t zig[6] = { 0, 1, 5, 2, 4, 3 };
    for (unsigned i = 0; i < 6; i++)
        strip[i] = fan[zig[i]];
    const uint64_t area = draw_prim(&s, UAM_GFX_TRIANGLE_FAN, fan, 6);
    CHECK(color_at(&s, 40, 6) == 0xFF330000, "fan, last vertex: %08x", color_at(&s, 40, 6));
    s.provoking = UAM_GFX_PROVOKING_FIRST;
    draw_prim(&s, UAM_GFX_TRIANGLE_FAN, fan, 6);
    CHECK(color_at(&s, 40, 6) == 0xFF220000, "fan, first vertex: %08x", color_at(&s, 40, 6));
    CHECK(draw_prim(&s, UAM_GFX_TRIANGLE_STRIP, strip, 6) == area, "a strip covers what a fan does");
    CHECK(color_at(&s, 32, 5) == 0xFF110000, "strip, triangle 0, first: %08x", color_at(&s, 32, 5));
    CHECK(color_at(&s, 50, 20) == 0xFF220000, "strip, triangle 1, first: %08x", color_at(&s, 50, 20));
    s.provoking = UAM_GFX_PROVOKING_LAST;
    draw_prim(&s, UAM_GFX_TRIANGLE_STRIP, strip, 6);
    CHECK(color_at(&s, 50, 20) == 0xFF330000, "strip, triangle 1, last: %08x", color_at(&s, 50, 20));
    /* vertices left over */
    CHECK(draw(&s, fan, 5) == draw(&s, fan, 3), "a list of five is one triangle");
    CHECK(draw(&s, fan, 2) == 0 && draw_prim(&s, UAM_GFX_TRIANGLE_STRIP, fan, 2) == 0 &&
          draw_prim(&s, UAM_GFX_TRIANGLE_FAN, fan, 0) == 0, "too few vertices");
    /* a flat attribute keeps its bits when the triangle is clipped, an infinity too */
    s = target(32, 32, UAM_GFX_RGBA32F, 0);
    s.flat = 1;
    const vtx v[3] = { { { -9, -9, 0, 1 }, { 1, 2, 3, 4 } }, { { 30, -9, 0, 2 }, { 5, 6, 7, 8 } },
                       { { -9, 30, 0, 3 }, { 0.1f, INFINITY, -0.0f, 1e-40f } } };
    CHECK(draw(&s, v, 3) == 1024, "flat, clipped");
    for (unsigned i = 0; i < 4; i++) {
        const float got = float_at(&s, 17, 9, i);
        CHECK(!memcmp(&got, &v[2].c[i], 4), "flat component %u: %g", i, (double)got);
    }
}

static void test_scissor(void)
{
    where = "scissor";
    static const uam_gfx_rect r[] = { { 5, 7, 11, 3 }, { 0, 0, 1, 1 }, { 60, 60, 100, 100 },
                                      { 64, 0, 5, 5 }, { 3, 3, 0, 9 }, { 0, 0, 65535, 65535 },
                                      { 65535, 65535, 65535, 65535 } };
    for (unsigned i = 0; i < 2 * UAM_ARRAY_LEN(r); i++) {
        const uam_gfx_rect *q = &r[i / 2];
        uam_gfx_state s = target(64, 64, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
        s.scissor_on = 1;
        s.scissor = *q;
        s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_ALWAYS };
        const float white[4] = { 1, 1, 1, 1 };
        if (i & 1) {
            CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0) | UAM_GFX_CLEAR_DEPTH, white,
                                0xFFFFFFFF) == UAM_OK, "clear");
        } else {
            const vtx v[3] = { { { -1, -1, 0, 1 }, { 1, 1, 1, 1 } }, { { 3, -1, 0, 1 }, { 1, 1, 1, 1 } },
                               { { -1, 3, 0, 1 }, { 1, 1, 1, 1 } } };
            draw(&s, v, 3);
        }
        for (unsigned y = 0; y < 64; y++)
            for (unsigned x = 0; x < 64; x++) {
                const bool in = x >= q->x && x < (unsigned)q->x + q->w && y >= q->y &&
                                y < (unsigned)q->y + q->h;
                CHECK((color_at(&s, x, y) != 0) == in && (word_at(&s.depth, x, y, 0) != 0) == in,
                      "rectangle %u at %u %u", i, x, y);
            }
    }
}

/* ---- depth ------------------------------------------------------------------------------------------ */

static void test_depth(void)
{
    where = "depth";
    static const bool want[8][3] = {    /* less, equal, greater */
        [UAM_GFX_NEVER] = { 0, 0, 0 },    [UAM_GFX_LESS] = { 1, 0, 0 },
        [UAM_GFX_EQUAL] = { 0, 1, 0 },    [UAM_GFX_LEQUAL] = { 1, 1, 0 },
        [UAM_GFX_GREATER] = { 0, 0, 1 },  [UAM_GFX_NOTEQUAL] = { 1, 0, 1 },
        [UAM_GFX_GEQUAL] = { 0, 1, 1 },   [UAM_GFX_ALWAYS] = { 1, 1, 1 },
    };
    static const uint8_t fmt[2] = { UAM_GFX_D16, UAM_GFX_D24S8 };
    for (unsigned c = 0; c < 8 * 3 * 2 * 2 * 2; c++) {
        const unsigned func = c & 7, rel = (c >> 3) % 3, f = (c >> 3) / 3 & 1;
        const unsigned write = (c >> 3) / 6 & 1, test = (c >> 3) / 12 & 1;
        uam_gfx_state s = target(16, 16, UAM_GFX_A8R8G8B8, fmt[f]);
        s.clip_z = UAM_GFX_CLIP_Z_ZERO;
        s.depth_test = (uam_gfx_depth){ (uint8_t)test, (uint8_t)write, (uint8_t)func };
        const uint32_t max = f ? 0xFFFFFF : 0xFFFF, half = max / 2 + 1, junk = f ? 0xA5 : 0;
        /* one step of the format apart: the compare is on the stored integers */
        const uint32_t value = rel == 0 ? half - 1 : rel == 1 ? half : half + 1;
        memset(ram + (DEPTH - BASE), 0xA5, 0x1000);
        CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_DEPTH, NULL, f ? half << 8 | 0x11 : half)
              == UAM_OK, "clear");
        CHECK(word_at(&s.depth, 3, 3, 0) == (f ? half << 8 | junk : half), "the clear keeps bits");
        const float z = (float)((double)value / max);
        vtx v[3];
        for (unsigned i = 0; i < 3; i++)
            v[i] = win(&s, i == 1 ? 32 : 0, i == 2 ? 32 : 0, 0, 0xFFFFFF);
        for (unsigned i = 0; i < 3; i++)
            v[i].p[2] = z;
        const bool pass = !test || want[func][rel];
        CHECK(draw(&s, v, 3) == (pass ? 256 : 0), "func %u rel %u fmt %u test %u", func, rel, f, test);
        CHECK((color_at(&s, 3, 3) != 0) == pass, "colour, func %u rel %u", func, rel);
        const uint32_t left = test && write && pass ? value : half;
        CHECK(word_at(&s.depth, 3, 3, 0) == (f ? left << 8 | junk : left),
              "stored %x, func %u rel %u fmt %u write %u test %u", word_at(&s.depth, 3, 3, 0), func,
              rel, f, write, test);
    }
    /* the depth range, and no colour target */
    uam_gfx_state s = target(16, 16, 0, UAM_GFX_D16);
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_ALWAYS };
    s.viewport.zmin = 1;
    s.viewport.zmax = 0.5f;
    const vtx v[3] = { { { -1, -1, 1, 1 }, { 0 } }, { { 3, -1, 1, 1 }, { 0 } }, { { -1, 3, 1, 1 }, { 0 } } };
    CHECK(draw(&s, v, 3) == 256 && word_at(&s.depth, 8, 8, 0) == 0x8000, "a turned range: %x",
          word_at(&s.depth, 8, 8, 0));
    /* the surfaces' common part */
    s = target(16, 16, UAM_GFX_A8R8G8B8, UAM_GFX_D16);
    s.depth.h = 10;
    s.color[0].w = 7;
    CHECK(draw(&s, v, 3) == 70, "surfaces of two sizes");
}

/* ---- conversions and formats ---------------------------------------------------------------------- */

static void test_formats(void)
{
    where = "formats";
    CHECK(uam_gfx_format_size(UAM_GFX_NONE) == 0 && uam_gfx_format_size(99) == 0 &&
          uam_gfx_format_size(UAM_GFX_RGBA32F) == 16, "sizes");
    uam_gfx_state s = target(4, 4, UAM_GFX_A8R8G8B8, 0);
    for (unsigned be = 0; be < 2; be++) {
        s.color[0].endian = be ? UAM_ACC_BE : UAM_ACC_LE;
        const float c[4] = { 0x12 / 255.0f, 0x34 / 255.0f, 0x56 / 255.0f, 0x78 / 255.0f };
        uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0), c, 0);
        static const uint8_t bytes[2][4] = { { 0x56, 0x34, 0x12, 0x78 }, { 0x78, 0x12, 0x34, 0x56 } };
        CHECK(!memcmp(ram + 64, bytes[be], 4), "A8R8G8B8, order %u", be);
        uint32_t out[16];
        CHECK(uam_gfx_read(G, &s.color[0], NULL, out, 16) == UAM_OK && out[15] == 0x78123456, "read");
    }
    /* every value of 8 bits, just under and at its rounding boundary; the odd ones */
    for (unsigned i = 0; i < 255; i++) {
        /* the largest float below (i + 1/2) / 255, and the next one at or above it */
        float hi = (float)((i + 0.5) / 255);
        if ((double)hi * 255 < i + 0.5)
            hi = nextafterf(hi, 2);
        const float lo = nextafterf(hi, 0), c[4] = { lo, hi, 0, 0 };
        CHECK((double)lo * 255 < i + 0.5 && (double)hi * 255 >= i + 0.5, "the test's own values");
        uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0), c, 0);
        CHECK(color_at(&s, 0, 0) == (i << 16 | (i + 1) << 8), "rounding at %u: %08x", i,
              color_at(&s, 0, 0));
    }
    const float odd[4] = { NAN, -INFINITY, INFINITY, 1e-45f };
    uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0), odd, 0);
    CHECK(color_at(&s, 2, 2) == 0x000000FF, "odd values: %08x", color_at(&s, 2, 2));
    s = target(4, 4, UAM_GFX_RGBA32F, 0);
    uint32_t pay = 0xFFC12345;                  /* a NaN with a sign and a payload */
    float c[4] = { 0, -0.0f, INFINITY, 1e-45f };
    memcpy(&c[0], &pay, 4);
    uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0), c, 0);
    CHECK(word_at(&s.color[0], 3, 3, 0) == 0x7FC00000 && word_at(&s.color[0], 3, 3, 1) == 0x80000000 &&
          word_at(&s.color[0], 3, 3, 2) == 0x7F800000 && word_at(&s.color[0], 3, 3, 3) == 1,
          "RGBA32F: %08x", word_at(&s.color[0], 3, 3, 0));
    /* inf - inf inside the interpolation comes out as the one NaN */
    const vtx v[3] = { { { -1, -1, 0, 1 }, { INFINITY, 0, 0, 1 } }, { { 3, -1, 0, 1 }, { INFINITY, 0, 0, 1 } },
                       { { -1, 3, 0, 1 }, { INFINITY, 0, 0, 1 } } };
    draw(&s, v, 3);
    CHECK(word_at(&s.color[0], 1, 1, 0) == 0x7FC00000, "a NaN drawn: %08x", word_at(&s.color[0], 1, 1, 0));
    /* a part of a surface read back, with its frame a frame of video.h */
    s = target(100, 9, UAM_GFX_A8R8G8B8, UAM_GFX_D16);
    for (unsigned i = 0; i < sizeof ram; i++)
        ram[i] = (uint8_t)rnd();
    static uint32_t out[100 * 9];
    const uam_gfx_rect r = { 3, 2, 90, 5 };
    out[5 * 91] = 0x5A5A5A5A;
    CHECK(uam_gfx_read(G, &s.color[0], &r, out, 91 * 4) == UAM_OK, "a part");
    for (unsigned y = 0; y < 5; y++)
        for (unsigned x = 0; x < 90; x++)
            CHECK(out[y * 91 + x] == color_at(&s, x + 3, y + 2), "part at %u %u", x, y);
    CHECK(out[5 * 91] == 0x5A5A5A5A, "nothing past it");
    CHECK(uam_gfx_read(G, &s.depth, NULL, out, 400) == UAM_OK && out[101] == word_at(&s.depth, 1, 1, 0),
          "a depth surface");
}

/* ---- interpolation ----------------------------------------------------------------------------------- */

static void test_perspective(void)
{
    where = "perspective";
    double worst = 0, worst_z = 0;
    for (unsigned round = 0; round < 200; round++) {
        uam_gfx_state s = target(64, 64, UAM_GFX_RGBA32F, UAM_GFX_D24S8);
        s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_ALWAYS };
        /* corners on whole pixels of the window, so that snapping moves none; w a power of two */
        vtx v[3];
        double X[3], Y[3], W[3];
        for (unsigned i = 0; i < 3; i++) {
            X[i] = rnd_in(0, 64);
            Y[i] = rnd_in(0, 64);
            W[i] = 1 << rnd_in(0, 4);
            v[i] = win(&s, (float)X[i], (float)Y[i], (float)rnd_in(-100, 100) / 100, 0);
            for (unsigned k = 0; k < 4; k++) {
                v[i].p[k] *= (float)W[i];
                v[i].c[k] = (float)rnd_in(-1000, 1000) / 1000;
            }
        }
        const double area = (X[1] - X[0]) * (Y[2] - Y[0]) - (Y[1] - Y[0]) * (X[2] - X[0]);
        if (fabs(area) < 64)
            continue;
        const float none[4] = { 9, 9, 9, 9 };
        uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0), none, 0);
        draw(&s, v, 3);
        for (unsigned y = 0; y < 64; y++)
            for (unsigned x = 0; x < 64; x++) {
                if (float_at(&s, x, y, 0) == 9.0f)
                    continue;
                const double px = x + 0.5, py = y + 0.5;
                const double b1 = ((px - X[0]) * (Y[2] - Y[0]) - (py - Y[0]) * (X[2] - X[0])) / area;
                const double b2 = ((X[1] - X[0]) * (py - Y[0]) - (Y[1] - Y[0]) * (px - X[0])) / area;
                const double b[3] = { 1 - b1 - b2, b1, b2 };
                double iw = 0, z = 0;
                for (unsigned i = 0; i < 3; i++) {
                    iw += b[i] / W[i];
                    z += b[i] * ((double)v[i].p[2] / W[i] + 1) / 2;
                }
                for (unsigned k = 0; k < 4; k++) {
                    double want = 0;
                    for (unsigned i = 0; i < 3; i++)
                        want += b[i] / W[i] / iw * (double)v[i].c[k];
                    worst = fmax(worst, fabs(want - (double)float_at(&s, x, y, k)));
                }
                worst_z = fmax(worst_z, fabs(z * 0xFFFFFF - (word_at(&s.depth, x, y, 0) >> 8)));
            }
    }
    CHECK(worst < 1e-6, "an attribute off by %g", worst);
    CHECK(worst_z < 4, "a depth off by %g steps of 24 bits", worst_z);
    /* clipped against unclipped: the part inside shows the same attributes */
    uam_gfx_state s = target(64, 64, UAM_GFX_RGBA32F, 0);
    const vtx v[3] = { { { -3, -2, 0, 1 }, { 0, 0, 1, 1 } }, { { 12, -4, 0, 2 }, { 1, 0, 1, 1 } },
                       { { -6, 14, 0, 2 }, { 0, 1, 1, 1 } } };
    CHECK(draw(&s, v, 3) == 4096, "a clipped triangle fills the target");
    worst = 0;
    for (unsigned y = 0; y < 64; y++)
        for (unsigned x = 0; x < 64; x++) {
            /* the plane by hand: corners at window x, y = -3 -2, 6 -2, -3 7 (over w) */
            const double nx = (x + 0.5) / 32 - 1, ny = (y + 0.5) / 32 - 1;
            const double b1 = (nx + 3) / 9, b2 = (ny + 2) / 9, b0 = 1 - b1 - b2;
            const double iw = b0 + b1 / 2 + b2 / 2;
            worst = fmax(worst, fabs(b1 / 2 / iw - (double)float_at(&s, x, y, 0)));
            worst = fmax(worst, fabs(b2 / 2 / iw - (double)float_at(&s, x, y, 1)));
            CHECK(float_at(&s, x, y, 2) == 1.0f, "a constant attribute stays: %.9g",
                  (double)float_at(&s, x, y, 2));
        }
    /* the corners the clip made are snapped to 1/256 pixel, 1/8192 of the volume's half */
    CHECK(worst < 5e-5, "clipped, off by %g", worst);
}

/* ---- scenes ---------------------------------------------------------------------------------------------- */

typedef struct scene {
    const char    *name;
    uam_gfx_state  s;
} scene;

static void scene_clear(uam_gfx_state *s, float r, float g, float b, uint32_t zs)
{
    const float c[4] = { r, g, b, 1 };
    CHECK(uam_gfx_clear(G, s, (s->ncolor ? UAM_GFX_CLEAR_COLOR(0) : 0) |
                        (s->depth.format ? UAM_GFX_CLEAR_DEPTH : 0), c, zs) == UAM_OK, "clear");
}

/* One triangle, a colour at each corner. */
static uam_gfx_state scene_gouraud(void)
{
    uam_gfx_state s = target(256, 192, UAM_GFX_A8R8G8B8, 0);
    scene_clear(&s, 0.1f, 0.1f, 0.2f, 0);
    const vtx v[3] = { { { 0, -0.8f, 0, 1 }, { 1, 0, 0, 1 } }, { { 0.8f, 0.7f, 0, 1 }, { 0, 1, 0, 1 } },
                       { { -0.8f, 0.7f, 0, 1 }, { 0, 0, 1, 1 } } };
    draw(&s, v, 3);
    return s;
}

/* A floor of squares that runs under the eye, flat colours, clipped near; y up. */
static uam_gfx_state scene_floor(void)
{
    uam_gfx_state s = target(256, 192, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
    s.viewport.y = 192;
    s.viewport.h = -192;
    s.flat = 1;
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_LESS };
    scene_clear(&s, 0.4f, 0.6f, 0.9f, 0xFFFFFFFF);
    static vtx v[24 * 24 * 6];
    unsigned n = 0;
    for (int z = -4; z < 20; z++)
        for (int x = -12; x < 12; x++) {
            static const int8_t q[6][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 0 }, { 1, 1 }, { 0, 1 } };
            for (unsigned i = 0; i < 6; i++) {
                const float X = (float)(x + q[i][0]) + 0.3f, Z = (float)(z + q[i][1]) + 0.1f;
                const float c = (x + z) & 1 ? 0.9f : 0.2f;
                /* near 0.5, far 30 */
                v[n++] = (vtx){ { X, -1, (Z * 30.5f - 30) / 29.5f, Z }, { c, c * 0.8f, 0.1f, 1 } };
            }
        }
    draw(&s, v, n);
    return s;
}

/* Two cubes, turned, through each other: depth, back faces dropped; y up. */
static uam_gfx_state scene_cubes(unsigned color, unsigned depth)
{
    uam_gfx_state s = target(256, 192, color, depth);
    s.viewport.y = 192;
    s.viewport.h = -192;
    s.cull = UAM_GFX_CULL_BACK;
    s.clip_z = UAM_GFX_CLIP_Z_ZERO;
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_LEQUAL };
    scene_clear(&s, 0, 0, 0, 0xFFFFFFFF);
    /* rotations with exact entries: (3 4 5), (5 12 13) and (8 15 17) */
    static const float rot[2][4] = { { 0.8f, 0.6f, 12 / 13.0f, 5 / 13.0f },
                                     { 15 / 17.0f, -8 / 17.0f, 0.6f, 0.8f } };
    for (unsigned c = 0; c < 2; c++) {
        vtx v[36];
        unsigned n = 0;
        for (unsigned f = 0; f < 6; f++) {
            const unsigned ax = f / 2, u = (ax + 1) % 3, w = (ax + 2) % 3;
            const float side = f & 1 ? 1 : -1;
            static const float q[6][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, -1 }, { 1, 1 }, { -1, 1 } };
            for (unsigned i = 0; i < 6; i++) {
                float p[3];
                p[ax] = side;
                p[u] = q[i][0] * side;
                p[w] = q[i][1];
                const float *r = rot[c];
                const float x1 = r[0] * p[0] + r[1] * p[2], z1 = r[0] * p[2] - r[1] * p[0];
                const float y1 = r[2] * p[1] - r[3] * z1, z2 = r[2] * z1 + r[3] * p[1];
                const float X = x1 + (c ? 0.7f : -0.5f), Y = y1 + (c ? 0.3f : 0), Z = 5 - z2;
                v[n++] = (vtx){ { X * 1.5f, Y * 2, (Z - 1) * 10 / 9, Z },
                                { (p[0] + 1) / 2, (p[1] + 1) / 2, (p[2] + 1) / 2, 1 } };
            }
        }
        draw(&s, v, n);
    }
    return s;
}

/* Two thousand small and large triangles, some behind the eye, more than a batch. */
#define SOUP 2000
static const vtx *soup(void)
{
    static vtx v[3 * SOUP];
    rng = 0x243F6A8885A308D3u;
    for (unsigned t = 0; t < SOUP; t++) {
        const float cx = (float)rnd_in(-1200, 1200) / 1000, cy = (float)rnd_in(-1200, 1200) / 1000;
        const int size = t % 50 ? 150 : 3000;
        for (unsigned i = 0; i < 3; i++) {
            const float w = (float)rnd_in(-100, 900) / 256;
            vtx *o = &v[3 * t + i];
            o->p[0] = (cx + (float)rnd_in(-size, size) / 1000) * w;
            o->p[1] = (cy + (float)rnd_in(-size, size) / 1000) * w;
            o->p[2] = (float)rnd_in(-1100, 1100) / 1000 * w;
            o->p[3] = w;
            for (unsigned k = 0; k < 4; k++)
                o->c[k] = (float)rnd_in(-100, 1100) / 1000;
        }
    }
    return v;
}
static uam_gfx_state scene_soup(unsigned per_draw)
{
    uam_gfx_state s = target(256, 192, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
    s.color[0].endian = UAM_ACC_BE;
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_LESS };
    s.scissor_on = 1;
    s.scissor = (uam_gfx_rect){ 5, 3, 240, 180 };
    scene_clear(&s, 0.5f, 0.5f, 0.5f, 0xFFFFFF00);
    const vtx *v = soup();
    for (unsigned t = 0; t < SOUP; t += per_draw)
        draw(&s, v + 3 * t, 3 * (SOUP - t < per_draw ? SOUP - t : per_draw));
    return s;
}

static uint64_t surface_hash(const uam_gfx_surface *s)
{
    return hash(HASH0, ram + (s->addr - BASE), (size_t)s->h * s->pitch);
}

#define SCENES 5
static scene run_scene(unsigned i)
{
    scene r = { 0 };
    switch (i) {
    case 0: r.name = "gouraud"; r.s = scene_gouraud(); break;
    case 1: r.name = "floor"; r.s = scene_floor(); break;
    case 2: r.name = "cubes"; r.s = scene_cubes(UAM_GFX_A8R8G8B8, UAM_GFX_D16); break;
    case 3: r.name = "cubes-float"; r.s = scene_cubes(UAM_GFX_RGBA32F, UAM_GFX_D24S8); break;
    default: r.name = "soup"; r.s = scene_soup(SOUP); break;
    }
    return r;
}

/* One draw, a draw a triangle, and pieces that end inside a batch: the same bytes. */
static void test_batches(void)
{
    where = "batches";
    uam_gfx_state s = scene_soup(SOUP);
    const uint64_t c = surface_hash(&s.color[0]), z = surface_hash(&s.depth);
    static const unsigned per[] = { 1, 7, 1024, 1500 };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(per); i++) {
        s = scene_soup(per[i]);
        CHECK(surface_hash(&s.color[0]) == c && surface_hash(&s.depth) == z,
              "%u triangles a draw", per[i]);
    }
}

static int write_golden(const char *path)
{
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        return 1;
    }
    fprintf(fp, "# test_gfx: scene, hash of the colour surface's bytes, of the depth surface's (0: none)\n");
    for (unsigned i = 0; i < SCENES; i++) {
        const scene r = run_scene(i);
        fprintf(fp, "%s %016llx %016llx\n", r.name, (unsigned long long)surface_hash(&r.s.color[0]),
                r.s.depth.format ? (unsigned long long)surface_hash(&r.s.depth) : 0ull);
    }
    return fclose(fp) ? 1 : 0;
}

static void check_golden(const char *path)
{
    where = "golden";
    FILE *fp = fopen(path, "r");
    CHECK(fp != NULL, "open %s", path);
    if (!fp)
        return;
    unsigned n = 0;
    char line[256];
    while (fgets(line, sizeof line, fp)) {
        if (line[0] == '#' || line[0] == '\n')
            continue;
        char name[32];
        unsigned long long c, z;
        if (n >= SCENES || sscanf(line, "%31s %llx %llx", name, &c, &z) != 3) {
            CHECK(0, "golden line: %s", line);
            continue;
        }
        const scene r = run_scene(n++);
        CHECK(!strcmp(name, r.name), "golden line %s, scene %s", name, r.name);
        const unsigned long long gc = surface_hash(&r.s.color[0]);
        const unsigned long long gz = r.s.depth.format ? surface_hash(&r.s.depth) : 0;
        CHECK(gc == c, "%s, colour: got %016llx, golden %016llx (how to read this: top of %s)",
              name, gc, c, __FILE__);
        CHECK(gz == z, "%s, depth: got %016llx, golden %016llx", name, gz, z);
    }
    fclose(fp);
    CHECK(n == SCENES, "%u scenes in %s, want %u", n, path, SCENES);
}

static int write_ppm(const char *dir)
{
    static uint32_t px[256 * 192];
    for (unsigned i = 0; i < SCENES; i++) {
        const scene r = run_scene(i);
        const unsigned w = r.s.color[0].w, h = r.s.color[0].h;
        char path[4096];
        snprintf(path, sizeof path, "%s/%s.ppm", dir, r.name);
        FILE *fp = fopen(path, "wb");
        if (!fp || uam_gfx_read(G, &r.s.color[0], NULL, px, w * 4) != UAM_OK) {
            perror(path);
            return 1;
        }
        fprintf(fp, "P6\n%u %u\n255\n", w, h);
        for (unsigned k = 0; k < w * h; k++) {
            const uint8_t b[3] = { (uint8_t)(px[k] >> 16), (uint8_t)(px[k] >> 8), (uint8_t)px[k] };
            fwrite(b, 1, 3, fp);
        }
        fclose(fp);
        printf("%s: frame digest %016llx\n", path,
               (unsigned long long)uam_video_frame_digest(w, h, UAM_PIXEL_XRGB8888, px, w * 4));
    }
    return 0;
}

/* ---- faults and refusals ------------------------------------------------------------------------------------ */

static void test_faults(void)
{
    where = "faults";
    uam_gfx_state s = target(64, 64, UAM_GFX_A8R8G8B8, 0);
    const vtx v[3] = { { { -1, -1, 0, 1 }, { 1, 1, 1, 1 } }, { { 3, -1, 0, 1 }, { 1, 1, 1, 1 } },
                       { { -1, 3, 0, 1 }, { 1, 1, 1, 1 } } };
    const uam_gfx_draw_info d = { .ninputs = 2, .count = 3, .inputs = v[0].p };
    uam_gfx_counts c;
    bad_lo = s.color[0].addr + 5 * s.color[0].pitch;    /* rows 5 and 6 */
    bad_hi = bad_lo + 2 * s.color[0].pitch;
    CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &d, &c) == UAM_ERR_FAULT, "a draw's fault");
    CHECK(c.samples == 4096 && c.faults == 2 && c.fault_addr == bad_lo, "counts: %llu %llu",
          (unsigned long long)c.samples, (unsigned long long)c.faults);
    for (unsigned y = 0; y < 64; y++)
        CHECK((color_at(&s, 9, y) != 0) == (y != 5 && y != 6), "row %u", y);
    const float half[4] = { 0.5f, 0.5f, 0.5f, 0.5f };
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0), half, 0) == UAM_ERR_FAULT &&
          color_at(&s, 0, 7) == 0x80808080 && color_at(&s, 0, 6) == 0, "a clear's fault");
    static uint32_t out[4096];
    memset(out, 0xEE, sizeof out);
    CHECK(uam_gfx_read(G, &s.color[0], NULL, out, 256) == UAM_ERR_FAULT && out[5 * 64] == 0 &&
          out[7 * 64] == 0x80808080, "a read's fault");
    bad_lo = bad_hi = 0;
    CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &d, NULL) == UAM_OK, "the fault is not kept");
    /* only what is drawn is reached: one pixel is one read and one write */
    const vtx one[3] = { win(&s, 40, 40, 0, 1), win(&s, 41.5f, 40, 0, 1), win(&s, 40, 41.5f, 0, 1) };
    reads = writes = 0;
    CHECK(draw(&s, one, 3) == 1 && reads == 1 && writes == 1, "one pixel: %lu reads, %lu writes",
          reads, writes);
}

static void test_refusals(void)
{
    where = "refusals";
    const uam_gfx_state good = target(16, 16, UAM_GFX_A8R8G8B8, UAM_GFX_D16);
    const vtx v[3] = { { { -1, -1, 0, 1 }, { 1, 1, 1, 1 } }, { { 3, -1, 0, 1 }, { 1, 1, 1, 1 } },
                       { { -1, 3, 0, 1 }, { 1, 1, 1, 1 } } };
    const uam_gfx_draw_info d = { .ninputs = 2, .count = 3, .inputs = v[0].p };
    const float c[4] = { 1, 1, 1, 1 };
    uam_gfx_counts out;
    reads = writes = 0;
#define REFUSED(what) do {                                                                  \
        uam_gfx_state s = good;                                                             \
        what;                                                                               \
        memset(&out, 0xFF, sizeof out);                                                     \
        CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &d, &out) == UAM_ERR_INVALID &&         \
              !out.samples && !out.faults, "draw: " #what);                                 \
    } while (0)
    REFUSED(s.ncolor = 2);
    REFUSED(s.ncolor = 0; s.depth.format = 0);
    REFUSED(s.color[0].format = 0);
    REFUSED(s.color[0].format = UAM_GFX_D16);
    REFUSED(s.color[0].format = 77);
    REFUSED(s.color[0].layout = 3);
    REFUSED(s.color[0].endian = 0);
    REFUSED(s.color[0].endian = UAM_ACC_LE | UAM_ACC_BE);
    REFUSED(s.color[0].w = 0);
    REFUSED(s.color[0].h = 0);
    REFUSED(s.color[0].w = UAM_GFX_MAX_DIM + 1; s.color[0].pitch = 1u << 20);
    REFUSED(s.color[0].pitch = 63);
    REFUSED(s.color[0].addr = UINT64_MAX - 100);
    REFUSED(s.depth.format = UAM_GFX_A8R8G8B8);
    REFUSED(s.depth.pitch = 31);
    REFUSED(s.scissor_on = 2);
    REFUSED(s.cull = 4);
    REFUSED(s.front = 2);
    REFUSED(s.clip_z = 2);
    REFUSED(s.provoking = 2);
    REFUSED(s.depth_test.test = 2);
    REFUSED(s.depth_test.write = 2);
    REFUSED(s.depth_test.func = 8);
    REFUSED(s.viewport.x = NAN);
    REFUSED(s.viewport.w = INFINITY);
    REFUSED(s.viewport.y = -40000);
    REFUSED(s.viewport.zmax = 1.5f);
    REFUSED(s.viewport.zmin = -0.5f);
#undef REFUSED
    const uam_gfx_draw_info bad[] = { { .ninputs = 0, .count = 3, .inputs = v[0].p },
                                      { .ninputs = 17, .count = 3, .inputs = v[0].p },
                                      { .ninputs = 2, .count = 3 },
                                      { .prim = 3, .ninputs = 2, .count = 3, .inputs = v[0].p } };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(bad); i++)
        CHECK(uam_gfx_draw(G, &good, NULL, NULL, NULL, &bad[i], NULL) == UAM_ERR_INVALID, "draw %u", i);
    /* a program of the other stage (test_gfx_ir.c has the rest about programs) */
    const uam_gfx_ins end = { 0 };
    for (uint8_t stage = 0; stage < 2; stage++) {
        uam_gfx_program *p = uam_gfx_program_create(&(uam_gfx_code){ .stage = stage, .nins = 1,
                                                                     .ins = &end }, NULL, 0);
        CHECK(p != NULL, "an empty program");
        CHECK(uam_gfx_draw(G, &good, stage == UAM_GFX_STAGE_FRAGMENT ? p : NULL,
                           stage == UAM_GFX_STAGE_VERTEX ? p : NULL, NULL, &d, NULL)
              == UAM_ERR_INVALID, "a program of the other stage");
        uam_gfx_program_destroy(p);
    }
    CHECK(uam_gfx_clear(G, &good, UAM_GFX_CLEAR_COLOR(1), c, 0) == UAM_ERR_INVALID &&
          uam_gfx_clear(G, &good, 1u << 9, c, 0) == UAM_ERR_INVALID &&
          uam_gfx_clear(G, &good, UAM_GFX_CLEAR_COLOR(0), NULL, 0) == UAM_ERR_INVALID, "clear");
    uint32_t px[256];
    const uam_gfx_rect past = { 10, 0, 7, 1 };
    CHECK(uam_gfx_read(G, &good.color[0], &past, px, 64) == UAM_ERR_INVALID &&
          uam_gfx_read(G, &good.color[0], NULL, px, 60) == UAM_ERR_INVALID &&
          uam_gfx_read(G, &good.color[0], NULL, px, 66) == UAM_ERR_INVALID, "read");
    CHECK(reads == 0 && writes == 0, "a refused call reaches no memory");
    CHECK(!uam_gfx_create(&(uam_gfx_mem){ mem_read, NULL, NULL }) && !uam_gfx_create(NULL), "create");
    uam_gfx_destroy(NULL);
    /* no attribute: white */
    uam_gfx_state s = good;
    const float pos[12] = { -1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1 };
    const uam_gfx_draw_info bare = { .ninputs = 1, .count = 3, .inputs = pos };
    CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &bare, &out) == UAM_OK && out.samples == 256 &&
          color_at(&s, 5, 5) == 0xFFFFFFFF, "no attribute");
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3 || (argc == 3) != (argv[1][0] == '-')) {
        fprintf(stderr, "usage: test_gfx GOLDEN | --write FILE | --ppm DIR\n");
        return 2;
    }
    G = uam_gfx_create(&(uam_gfx_mem){ mem_read, mem_write, NULL });
    if (!G)
        return 1;
    if (argc == 3) {
        const int rc = !strcmp(argv[1], "--write") ? write_golden(argv[2])
                     : !strcmp(argv[1], "--ppm") ? write_ppm(argv[2]) : 2;
        uam_gfx_destroy(G);
        return rc || n_failed;
    }
    test_fill_rule();
    test_mesh();
    test_mesh_clipped();
    test_slivers();
    test_clip();
    test_cull();
    test_prims();
    test_scissor();
    test_depth();
    test_formats();
    test_perspective();
    test_batches();
    test_faults();
    test_refusals();
    check_golden(argv[1]);
    uam_gfx_destroy(G);
    printf("test_gfx: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
