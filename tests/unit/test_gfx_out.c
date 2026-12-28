/*
 * test_gfx_out.c - What becomes of a shaded pixel in the 3D library (uam/gfx.h; docs/gfx.md,
 * "The pixel's way to memory"): the alpha, stencil and depth tests, blending, masks, several
 * colour targets, the depth offset, and the clears that go with them.
 *
 * Exact checks: every stencil function and operation at 0, 255 and between, one- and two-sided;
 * every factor and equation against tables worked out by hand (by exact fractions) for integer
 * and float targets; cases in which each pair of steps the other way round gives another
 * picture; what is written where, and what is not. Then random state on small targets against
 * a second model of the whole way, written another way, one pixel at a time.
 *
 *   test_gfx_out GOLDEN          check
 *   test_gfx_out --write FILE    write the hashes (a new golden file; by hand only)
 *   test_gfx_out --ppm DIR       write the scene's targets to DIR/yard.ppm and DIR/yard-1.ppm, to
 *                                be looked at
 *
 * The golden file (tests/unit/gfx_out_golden.txt) has a scene's hashes and the hash of what the
 * random draws gave. One file serves every host: how to read a mismatch is at the top of
 * test_gfx.c.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/gfx_ir.h"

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
static unsigned below(unsigned n) { return rnd() % n; }

static uint32_t bits(float v)
{
    uint32_t b;
    memcpy(&b, &v, sizeof b);
    return b;
}
static float flt(uint32_t b)
{
    float v;
    memcpy(&v, &b, sizeof v);
    return v;
}
static uint64_t hash(uint64_t h, const void *p, size_t n)       /* FNV-1a */
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * UINT64_C(0x100000001B3);
    return h;
}
#define HASH0 UINT64_C(0xCBF29CE484222325)

/* ---- memory ------------------------------------------------------------------------------ */

#define BASE     UINT64_C(0x1234500000)
#define COLOR(i) (BASE + 0x100000 * (i))        /* colour target i */
#define DEPTH    (BASE + 0x400000)
#define TEX      (BASE + 0x480000)
static uint8_t  ram[0x500000];
static uint64_t bad_lo, bad_hi;                 /* addresses that fail */
static unsigned long reads, writes;

static bool reach(uint64_t addr, size_t n)
{
    if (addr < BASE || addr - BASE > sizeof ram || n > sizeof ram - (addr - BASE)) {
        CHECK(false, "access outside memory: %llx + %zu", (unsigned long long)addr, n);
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

static void put(uint64_t addr, uint32_t v, unsigned n, unsigned endian)
{
    for (unsigned i = 0; i < n; i++)
        ram[addr - BASE + i] = (uint8_t)(v >> 8 * (endian == UAM_ACC_BE ? n - 1 - i : i));
}
static uint32_t get(uint64_t addr, unsigned n, unsigned endian)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v |= (uint32_t)ram[addr - BASE + i] << 8 * (endian == UAM_ACC_BE ? n - 1 - i : i);
    return v;
}

/* ---- targets, draws -------------------------------------------------------------------------- */

static unsigned px_size(unsigned format) { return (unsigned)uam_gfx_format_size(format); }

/* n colour targets of `format` and a depth surface (0: none), w x h, cleared to 0. */
static uam_gfx_state target(unsigned w, unsigned h, unsigned n, unsigned format, unsigned zformat)
{
    uam_gfx_state s;
    memset(&s, 0, sizeof s);
    s.ncolor = (uint8_t)n;
    for (unsigned i = 0; i < n; i++) {
        s.color[i] = (uam_gfx_surface){ .addr = COLOR(i), .pitch = w * px_size(format), .w = (uint16_t)w,
            .h = (uint16_t)h, .format = (uint8_t)format, .endian = i & 1 ? UAM_ACC_BE : UAM_ACC_LE };
        memset(ram + (COLOR(i) - BASE), 0, (size_t)h * s.color[i].pitch);
    }
    if (zformat) {
        s.depth = (uam_gfx_surface){ .addr = DEPTH, .pitch = w * px_size(zformat), .w = (uint16_t)w,
            .h = (uint16_t)h, .format = (uint8_t)zformat, .endian = UAM_ACC_BE };
        memset(ram + (DEPTH - BASE), 0, (size_t)h * s.depth.pitch);
    }
    s.viewport = (uam_gfx_viewport){ 0, 0, (float)w, (float)h, 0, 1 };
    s.clip_z = UAM_GFX_CLIP_Z_ZERO;
    s.front = UAM_GFX_FRONT_CW;         /* cover()'s triangle faces front */
    s.flat = 1;                         /* and its colour stays as it is, an infinity too */
    return s;
}
static uint64_t px_at(const uam_gfx_surface *s, unsigned x, unsigned y)
{
    return s->addr + y * s->pitch + x * px_size(s->format);
}
static uint32_t word_at(const uam_gfx_surface *s, unsigned x, unsigned y)
{
    return get(px_at(s, x, y), px_size(s->format), s->endian);
}
static void set_word(const uam_gfx_surface *s, unsigned x, unsigned y, uint32_t v)
{
    put(px_at(s, x, y), v, px_size(s->format), s->endian);
}
static void floats_at(const uam_gfx_surface *s, unsigned x, unsigned y, float out[4])
{
    for (unsigned i = 0; i < 4; i++)
        out[i] = flt(get(px_at(s, x, y) + 4 * i, 4, s->endian));
}
static void set_floats(const uam_gfx_surface *s, unsigned x, unsigned y, const float v[4])
{
    for (unsigned i = 0; i < 4; i++)
        put(px_at(s, x, y) + 4 * i, bits(v[i]), 4, s->endian);
}

/* One triangle over the whole viewport: a depth, a colour, all of it equal everywhere. `back`: it
 * faces away. */
static uam_gfx_counts last;
static uam_status cover_with(const uam_gfx_state *s, const uam_gfx_program *fp, const uam_gfx_consts *k,
                             float z, const float c[4], bool back)
{
    float v[3][2][4] = { { { -1, -1, z, 1 } }, { { 3, -1, z, 1 } }, { { -1, 3, z, 1 } } };
    for (unsigned i = 0; i < 3; i++)
        memcpy(v[i][1], c, sizeof v[i][1]);
    if (back) {
        v[1][0][0] = -1, v[1][0][1] = 3;
        v[2][0][0] = 3, v[2][0][1] = -1;
    }
    return uam_gfx_draw(G, s, NULL, fp, k, &(uam_gfx_draw_info){ .count = 3, .ninputs = 2, .inputs = v[0][0] }, &last);
}
static uint64_t cover(const uam_gfx_state *s, float z, const float c[4], bool back)
{
    const uam_status st = cover_with(s, NULL, NULL, z, c, back);
    CHECK(st == UAM_OK, "draw: %s", uam_status_str(st));
    return last.samples;
}
#define RGBA(...) ((const float[4]){ __VA_ARGS__ })
static const float white[4] = { 1, 1, 1, 1 };

#define T(i)  { .file = UAM_GFX_FILE_TEMP, .index = (i), .swz = UAM_GFX_XYZW }
#define I(i)  { .file = UAM_GFX_FILE_INPUT, .index = (i), .swz = UAM_GFX_XYZW }
#define C(i)  { .file = UAM_GFX_FILE_CONST, .index = (i), .swz = UAM_GFX_XYZW }
#define CX(i, c) { .file = UAM_GFX_FILE_CONST, .index = (i), .swz = UAM_GFX_SWZ(c, c, c, c) }
#define TX(i, c) { .file = UAM_GFX_FILE_TEMP, .index = (i), .swz = UAM_GFX_SWZ(c, c, c, c) }
#define TO_T(i, m) .file = UAM_GFX_FILE_TEMP, .dst = (i), .mask = (m)
#define TO_O(i, m) .file = UAM_GFX_FILE_OUTPUT, .dst = (i), .mask = (m)
#define OP(name, ...) { .op = UAM_GFX_OP_##name, __VA_ARGS__ }
#define SRC(...) .src = { __VA_ARGS__ }

static uam_gfx_program *make(unsigned stage, const uam_gfx_ins *ins, unsigned n)
{
    char why[128];
    uam_gfx_program *p = uam_gfx_program_create(&(uam_gfx_code){ .stage = (uint8_t)stage, .ins = ins, .nins = n },
                                                why, sizeof why);
    CHECK(p != NULL, "refused: %s", why);
    if (!p)
        exit(1);
    return p;
}
#define FRAGMENT(...) make(UAM_GFX_STAGE_FRAGMENT, (const uam_gfx_ins[]){ __VA_ARGS__ },      \
        sizeof (const uam_gfx_ins[]){ __VA_ARGS__ } / sizeof(uam_gfx_ins))

/* ---- the stencil test ---------------------------------------------------------------------------- */

static const uam_gfx_stencil always_replace = { .func = UAM_GFX_ALWAYS, .ref = 0xA5, .mask = 255,
    .fail = UAM_GFX_STENCIL_REPLACE, .zfail = UAM_GFX_STENCIL_REPLACE, .zpass = UAM_GFX_STENCIL_REPLACE };

static void test_stencil_funcs(void)
{
    where = "stencil functions";
    uam_gfx_state s = target(1, 1, 1, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
    s.stencil_test = UAM_GFX_STENCIL_ON;
    /* which of ref < stored, ref == stored, ref > stored pass */
    static const char *const want[8] = {
        [UAM_GFX_NEVER] = "000", [UAM_GFX_LESS] = "100", [UAM_GFX_EQUAL] = "010", [UAM_GFX_LEQUAL] = "110",
        [UAM_GFX_GREATER] = "001", [UAM_GFX_NOTEQUAL] = "101", [UAM_GFX_GEQUAL] = "011", [UAM_GFX_ALWAYS] = "111" };
    static const struct { uint8_t ref, stored, mask, how; } cases[] = {
        { 0, 1, 255, 0 }, { 0, 0, 255, 1 }, { 1, 0, 255, 2 }, { 254, 255, 255, 0 }, { 255, 255, 255, 1 },
        { 255, 0, 255, 2 }, { 0, 255, 255, 0 }, { 128, 127, 255, 2 },
        /* both sides go through the mask */
        { 0xF1, 0x02, 0x0F, 0 }, { 0xF1, 0x01, 0x0F, 1 }, { 0x12, 0xF1, 0x0F, 2 }, { 0xFF, 0x00, 0x00, 1 },
        { 0x80, 0x7F, 0x80, 2 }, { 0x7F, 0x80, 0x80, 0 },
    };
    for (unsigned f = 0; f < 8; f++)
        for (unsigned i = 0; i < UAM_ARRAY_LEN(cases); i++) {
            s.stencil[0] = (uam_gfx_stencil){ .func = (uint8_t)f, .ref = cases[i].ref, .mask = cases[i].mask,
                .fail = UAM_GFX_STENCIL_KEEP, .zpass = UAM_GFX_STENCIL_KEEP };
            set_word(&s.depth, 0, 0, 0xABCDEF00u | cases[i].stored);
            set_word(&s.color[0], 0, 0, 0);
            const bool pass = want[f][cases[i].how] == '1';
            const uint64_t n = cover(&s, 0, white, false);
            CHECK(n == pass && word_at(&s.color[0], 0, 0) == (pass ? 0xFFFFFFFF : 0), "function %u, case %u", f, i);
            CHECK(word_at(&s.depth, 0, 0) == (0xABCDEF00u | cases[i].stored), "function %u, case %u: kept", f, i);
        }
}

static void test_stencil_ops(void)
{
    where = "stencil operations";
    uam_gfx_state s = target(1, 1, 1, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
    static const uint8_t from[7] = { 0, 1, 0x5A, 127, 128, 254, 255 };
    static const uint8_t want[8][7] = {         /* the reference is 0x3C */
        [UAM_GFX_STENCIL_KEEP]      = { 0, 1, 0x5A, 127, 128, 254, 255 },
        [UAM_GFX_STENCIL_ZERO]      = { 0, 0, 0, 0, 0, 0, 0 },
        [UAM_GFX_STENCIL_REPLACE]   = { 0x3C, 0x3C, 0x3C, 0x3C, 0x3C, 0x3C, 0x3C },
        [UAM_GFX_STENCIL_INCR]      = { 1, 2, 0x5B, 128, 129, 255, 255 },
        [UAM_GFX_STENCIL_DECR]      = { 0, 0, 0x59, 126, 127, 253, 254 },
        [UAM_GFX_STENCIL_INVERT]    = { 255, 254, 0xA5, 128, 127, 1, 0 },
        [UAM_GFX_STENCIL_INCR_WRAP] = { 1, 2, 0x5B, 128, 129, 255, 0 },
        [UAM_GFX_STENCIL_DECR_WRAP] = { 255, 0, 0x59, 126, 127, 253, 254 },
    };
    /* each way out of the tests takes its own operation; depth is 0.5 against `depth` */
    static const struct { uint8_t func, ztest; uint32_t depth; } ways[] = {
        { UAM_GFX_NEVER, 1, 0xFFFFFF },         /* fail: although the depth would pass */
        { UAM_GFX_ALWAYS, 1, 0x100000 },        /* zfail */
        { UAM_GFX_ALWAYS, 1, 0xFFFFFF },        /* zpass */
        { UAM_GFX_ALWAYS, 0, 0x100000 },        /* no depth test: zpass */
    };
    static const uint8_t keeps[4] = { 0, 0xFF, 0x0F, 0x81 };
    for (unsigned way = 0; way < 4; way++)
        for (unsigned op = 0; op < 8; op++)
            for (unsigned i = 0; i < 7; i++)
                for (unsigned k = 0; k < 4; k++) {
                    const unsigned other = (op + 1) % 8;
                    s.stencil_test = UAM_GFX_STENCIL_ON;
                    /* the mask is the comparison's only: the operation sees all of the values */
                    s.stencil[0] = (uam_gfx_stencil){ .func = ways[way].func, .ref = 0x3C, .mask = 0x10, .keep = keeps[k],
                        .fail = (uint8_t)(way == 0 ? op : other), .zfail = (uint8_t)(way == 1 ? op : other),
                        .zpass = (uint8_t)(way >= 2 ? op : other) };
                    /* one-sided: the other side's is not looked at, whichever way it faces */
                    s.stencil[1] = always_replace;
                    s.depth_test = (uam_gfx_depth){ ways[way].ztest, 1, UAM_GFX_LESS };
                    set_word(&s.depth, 0, 0, ways[way].depth << 8 | from[i]);
                    const uint64_t n = cover(&s, 0.5f, white, k & 1);
                    const uint32_t st = (want[op][i] & ~(unsigned)keeps[k] & 255) | (from[i] & keeps[k]);
                    const uint32_t z = way == 2 ? 0x800000 : ways[way].depth;
                    CHECK(n == (way >= 2) && word_at(&s.depth, 0, 0) == (z << 8 | st), "way %u, operation %u, %u, keep %x: %08x",
                          way, op, from[i], keeps[k], word_at(&s.depth, 0, 0));
                }
}

static void test_stencil_sides(void)
{
    where = "stencil sides";
    uam_gfx_state s = target(1, 1, 1, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
    s.stencil[0] = (uam_gfx_stencil){ .func = UAM_GFX_EQUAL, .ref = 7, .mask = 255, .keep = 0xF0,
        .fail = UAM_GFX_STENCIL_INCR, .zpass = UAM_GFX_STENCIL_ZERO };
    s.stencil[1] = (uam_gfx_stencil){ .func = UAM_GFX_NOTEQUAL, .ref = 0x17, .mask = 0xF0, .keep = 0x0F,
        .fail = UAM_GFX_STENCIL_DECR_WRAP, .zpass = UAM_GFX_STENCIL_INVERT };
    static const struct { uint8_t from, front, back, pass; } want[] = {   /* pass: bit 0 front, bit 1 back */
        { 0x07, 0x00, 0xF7, 3 }, { 0x0F, 0x00, 0xFF, 2 }, { 0x17, 0x18, 0x17, 0 }, { 0x10, 0x11, 0x00, 0 },
    };
    for (unsigned way = 0; way < 2; way++) {
        s.front = way ? UAM_GFX_FRONT_CCW : UAM_GFX_FRONT_CW;
        for (unsigned i = 0; i < UAM_ARRAY_LEN(want); i++)
            for (unsigned back = 0; back < 2; back++) {
                const bool turned = back ^ way;
                s.stencil_test = UAM_GFX_STENCIL_TWO_SIDED;
                set_word(&s.depth, 0, 0, 0x12345600u | want[i].from);
                uint64_t n = cover(&s, 0.5f, white, turned);
                const uint32_t st = back ? want[i].back : want[i].front;
                CHECK(n == (want[i].pass >> back & 1) && word_at(&s.depth, 0, 0) == (0x12345600u | st),
                      "case %u, %s: %08x", i, back ? "back" : "front", word_at(&s.depth, 0, 0));
                s.stencil_test = UAM_GFX_STENCIL_ON;
                set_word(&s.depth, 0, 0, 0x12345600u | want[i].from);
                n = cover(&s, 0.5f, white, turned);
                CHECK(n == (want[i].pass & 1) && word_at(&s.depth, 0, 0) == (0x12345600u | want[i].front),
                      "case %u, one side: %08x", i, word_at(&s.depth, 0, 0));
            }
    }
    /* no stencil in the surface, or no surface: no test, nothing stored */
    s.stencil_test = UAM_GFX_STENCIL_ON;
    s.stencil[0] = always_replace;
    s.stencil[0].func = UAM_GFX_NEVER;
    s.depth.format = UAM_GFX_D16;
    set_word(&s.depth, 0, 0, 0x1234);
    CHECK(cover(&s, 0.5f, white, false) == 1 && word_at(&s.depth, 0, 0) == 0x1234, "D16");
    s.depth.format = 0;
    CHECK(cover(&s, 0.5f, white, false) == 1, "no depth surface");
    /* a stencil without colours: a count only */
    s = target(3, 3, 0, 0, UAM_GFX_D24S8);
    s.stencil_test = UAM_GFX_STENCIL_ON;
    s.stencil[0] = always_replace;
    CHECK(cover(&s, 0.5f, white, false) == 9 && word_at(&s.depth, 2, 2) == 0xA5 && word_at(&s.depth, 0, 0) == 0xA5,
          "no colour target");
}

/* ---- the alpha test -------------------------------------------------------------------------------- */

static void test_alpha(void)
{
    where = "alpha test";
    uam_gfx_state s = target(1, 1, 1, UAM_GFX_A8R8G8B8, 0);
    static const char *const want[8] = {    /* below, equal, above, NaN */
        [UAM_GFX_NEVER] = "0000", [UAM_GFX_LESS] = "1000", [UAM_GFX_EQUAL] = "0100", [UAM_GFX_LEQUAL] = "1100",
        [UAM_GFX_GREATER] = "0010", [UAM_GFX_NOTEQUAL] = "1011", [UAM_GFX_GEQUAL] = "0110", [UAM_GFX_ALWAYS] = "1111" };
    const float alpha[4] = { 0x1.fffffep-2f, 0.5f, 0x1.000002p-1f, NAN };
    uam_gfx_program *fp = FRAGMENT(OP(MOV, TO_O(0, 15), SRC(I(0))));
    for (unsigned f = 0; f < 8; f++)
        for (unsigned i = 0; i < 4; i++) {
            const float c[4] = { 1, 1, 1, alpha[i] };
            s.alpha_test = (uam_gfx_alpha){ 1, (uint8_t)f, 0.5f };
            CHECK(cover(&s, 0, c, false) == (uint64_t)(want[f][i] - '0'), "function %u, value %u", f, i);
            CHECK(cover_with(&s, fp, NULL, 0, c, false) == UAM_OK && last.samples == (uint64_t)(want[f][i] - '0'),
                  "function %u, value %u, with a program", f, i);
            s.alpha_test.test = 0;
            CHECK(cover(&s, 0, c, false) == 1, "off");
        }
    /* no clamp, neither side; an attribute that is not there is white; without a target too */
    s.alpha_test = (uam_gfx_alpha){ 1, UAM_GFX_GREATER, 1.5f };
    CHECK(cover(&s, 0, RGBA(0, 0, 0, 2), false) == 1 && cover(&s, 0, white, false) == 0, "above 1");
    s = target(2, 2, 0, 0, UAM_GFX_D24S8);
    s.alpha_test = (uam_gfx_alpha){ 1, UAM_GFX_LESS, 0.5f };
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_ALWAYS };
    CHECK(cover(&s, 1, RGBA(0, 0, 0, 0.25f), false) == 4 && word_at(&s.depth, 1, 1) == 0xFFFFFF00, "depth only");
    CHECK(cover(&s, 0, white, false) == 0 && word_at(&s.depth, 1, 1) == 0xFFFFFF00, "depth only, not drawn");
    uam_gfx_program_destroy(fp);
}

/* ---- blending ---------------------------------------------------------------------------------------- */

/* Colours of A8R8G8B8 as R, G, B, A. */
static uint32_t argb(const uint8_t c[4]) { return (uint32_t)c[3] << 24 | (uint32_t)c[0] << 16 | (uint32_t)c[1] << 8 | c[2]; }

static void test_blend_integers(void)
{
    where = "blending integers";
    static const uint8_t S[4] = { 51, 102, 153, 204 }, D[4] = { 170, 85, 34, 119 };     /* C: 255, 0, 64, 128 */
    /* S * factor and D * factor, by exact fractions */
    static const struct { uint8_t f, s[4], d[4]; } factors[] = {
        { UAM_GFX_BLEND_ZERO, { 0, 0, 0, 0 }, { 0, 0, 0, 0 } },
        { UAM_GFX_BLEND_ONE, { 51, 102, 153, 204 }, { 170, 85, 34, 119 } },
        { UAM_GFX_BLEND_SRC_COLOR, { 10, 41, 92, 163 }, { 34, 34, 20, 95 } },
        { UAM_GFX_BLEND_ONE_MINUS_SRC_COLOR, { 41, 61, 61, 41 }, { 136, 51, 14, 24 } },
        { UAM_GFX_BLEND_SRC_ALPHA, { 41, 82, 122, 163 }, { 136, 68, 27, 95 } },
        { UAM_GFX_BLEND_ONE_MINUS_SRC_ALPHA, { 10, 20, 31, 41 }, { 34, 17, 7, 24 } },
        { UAM_GFX_BLEND_DST_COLOR, { 34, 34, 20, 95 }, { 113, 28, 5, 56 } },
        { UAM_GFX_BLEND_ONE_MINUS_DST_COLOR, { 17, 68, 133, 109 }, { 57, 57, 29, 63 } },
        { UAM_GFX_BLEND_DST_ALPHA, { 24, 48, 71, 95 }, { 79, 40, 16, 56 } },
        { UAM_GFX_BLEND_ONE_MINUS_DST_ALPHA, { 27, 54, 82, 109 }, { 91, 45, 18, 63 } },
        { UAM_GFX_BLEND_CONST_COLOR, { 51, 0, 38, 102 }, { 170, 0, 9, 60 } },
        { UAM_GFX_BLEND_ONE_MINUS_CONST_COLOR, { 0, 102, 115, 102 }, { 0, 85, 25, 59 } },
        { UAM_GFX_BLEND_CONST_ALPHA, { 26, 51, 77, 102 }, { 85, 43, 17, 60 } },
        { UAM_GFX_BLEND_ONE_MINUS_CONST_ALPHA, { 25, 51, 76, 102 }, { 85, 42, 17, 59 } },
        { UAM_GFX_BLEND_SRC_ALPHA_SAT, { 27, 54, 82, 204 }, { 91, 45, 18, 119 } },
    };
    static const struct { uint8_t op, v[4]; } ops[] = {     /* with factors of 1 */
        { UAM_GFX_BLEND_ADD, { 221, 187, 187, 255 } }, { UAM_GFX_BLEND_SUB, { 0, 17, 119, 85 } },
        { UAM_GFX_BLEND_RSUB, { 119, 0, 0, 0 } }, { UAM_GFX_BLEND_MIN, { 51, 85, 34, 119 } },
        { UAM_GFX_BLEND_MAX, { 170, 102, 153, 204 } },
    };
    const float src[4] = { 0.2f, 0.4f, 0.6f, 0.8f };
    uam_gfx_state s = target(1, 1, 1, UAM_GFX_A8R8G8B8, 0);
    const uam_gfx_blend base = { .on = 1, .constant = { 7, -3, 64 / 255.0f, 128 / 255.0f } };    /* clamped */
    for (unsigned be = 0; be < 2; be++) {
        s.color[0].endian = be ? UAM_ACC_BE : UAM_ACC_LE;
        CHECK(UAM_ARRAY_LEN(factors) == UAM_GFX_BLEND_SRC_ALPHA_SAT + 1, "every factor");
        for (unsigned i = 0; i < UAM_ARRAY_LEN(factors); i++)
            for (unsigned side = 0; side < 2; side++) {
                s.blend = base;
                *(side ? &s.blend.dst_rgb : &s.blend.src_rgb) = factors[i].f;
                *(side ? &s.blend.dst_a : &s.blend.src_a) = factors[i].f;
                set_word(&s.color[0], 0, 0, argb(D));
                cover(&s, 0, src, false);
                CHECK(word_at(&s.color[0], 0, 0) == argb(side ? factors[i].d : factors[i].s), "factor %u of %s: %08x, want %08x",
                      factors[i].f, side ? "the stored" : "the drawn", word_at(&s.color[0], 0, 0), argb(side ? factors[i].d : factors[i].s));
                /* alpha has its own */
                *(side ? &s.blend.dst_a : &s.blend.src_a) = UAM_GFX_BLEND_ZERO;
                *(side ? &s.blend.src_a : &s.blend.dst_a) = UAM_GFX_BLEND_ONE;
                set_word(&s.color[0], 0, 0, argb(D));
                cover(&s, 0, src, false);
                CHECK(word_at(&s.color[0], 0, 0) == ((argb(side ? factors[i].d : factors[i].s) & 0xFFFFFF) |
                      (uint32_t)(side ? S[3] : D[3]) << 24), "factor %u for the colour only", factors[i].f);
            }
        for (unsigned i = 0; i < UAM_ARRAY_LEN(ops); i++) {
            s.blend = base;
            s.blend.op_rgb = s.blend.op_a = ops[i].op;
            s.blend.src_rgb = s.blend.dst_rgb = s.blend.src_a = s.blend.dst_a = UAM_GFX_BLEND_ONE;
            set_word(&s.color[0], 0, 0, argb(D));
            cover(&s, 0, src, false);
            CHECK(word_at(&s.color[0], 0, 0) == argb(ops[i].v), "equation %u: %08x", ops[i].op, word_at(&s.color[0], 0, 0));
            s.blend.op_a = UAM_GFX_BLEND_ADD;
            s.blend.src_a = UAM_GFX_BLEND_ZERO;
            if (ops[i].op >= UAM_GFX_BLEND_MIN)     /* these have no factors */
                s.blend.src_rgb = s.blend.dst_rgb = UAM_GFX_BLEND_ZERO;
            set_word(&s.color[0], 0, 0, argb(D));
            cover(&s, 0, src, false);
            CHECK(word_at(&s.color[0], 0, 0) == ((argb(ops[i].v) & 0xFFFFFF) | (uint32_t)D[3] << 24), "equation %u for the colour only", ops[i].op);
        }
    }
    /* one rounding, of the sum: 1 * 127 / 255 + 1 * 128 / 255 is 1, though each rounds to 0 or 1 */
    s.color[0].endian = UAM_ACC_LE;
    s.blend = (uam_gfx_blend){ .on = 1, .src_rgb = UAM_GFX_BLEND_SRC_ALPHA, .dst_rgb = UAM_GFX_BLEND_ONE_MINUS_SRC_ALPHA,
                               .src_a = UAM_GFX_BLEND_ONE, .dst_a = UAM_GFX_BLEND_ZERO };
    set_word(&s.color[0], 0, 0, 0x00010203);
    cover(&s, 0, RGBA(1 / 255.0f, 2 / 255.0f, 3 / 255.0f, 127 / 255.0f), false);
    CHECK(word_at(&s.color[0], 0, 0) == 0x7F010203, "equal colours over each other: %08x", word_at(&s.color[0], 0, 0));
    /* over all alphas and stored values: the nearest integer, and the ends exact */
    s = target(256, 256, 1, UAM_GFX_A8R8G8B8, 0);
    s.blend = (uam_gfx_blend){ .on = 1, .src_rgb = UAM_GFX_BLEND_SRC_ALPHA, .dst_rgb = UAM_GFX_BLEND_ONE_MINUS_SRC_ALPHA,
                               .src_a = UAM_GFX_BLEND_ONE, .dst_a = UAM_GFX_BLEND_ZERO };
    /* alpha is y / 255 exactly enough: a program makes it of the pixel's centre */
    uam_gfx_program *fp = FRAGMENT(OP(MOV, TO_O(0, 7), SRC(CX(0, 0))),
        OP(MAD, TO_O(0, 8), SRC({ .file = UAM_GFX_FILE_INPUT, .index = UAM_GFX_IN_WINDOW, .swz = 0x55 }, CX(0, 1), CX(0, 2))));
    for (unsigned v = 0; v < 256; v += 51) {
        const float k[4] = { (float)v / 255, 1 / 255.0f, -0.5f / 255, 0 };
        for (unsigned y = 0; y < 256; y++)
            for (unsigned x = 0; x < 256; x++)
                set_word(&s.color[0], x, y, x);
        CHECK(cover_with(&s, fp, &(uam_gfx_consts){ .fragment = k, .nfragment = 1 }, 0, white, false) == UAM_OK, "draw");
        unsigned wrong = 0;
        for (unsigned y = 0; y < 256; y++)
            for (unsigned x = 0; x < 256; x++) {
                const uint32_t got = word_at(&s.color[0], x, y);
                const int off = (int)((got & 255) * 255) - (int)(v * y + x * (255 - y));
                wrong += got >> 24 != y || off > 127 || off < -127;
            }
        CHECK(!wrong, "%u over every value with every alpha: %u wrong", v, wrong);
    }
    uam_gfx_program_destroy(fp);
}

static void test_blend_floats(void)
{
    where = "blending floats";
    static const float S[4] = { 0.5f, 0.25f, 2, 0.75f }, D[4] = { 1, -0.5f, 4, 0.125f };
    /* S * factor and D * factor; every one is exact in binary32 */
    static const struct { uint8_t f; float s[4], d[4]; } factors[] = {
        { UAM_GFX_BLEND_ZERO, { 0, 0, 0, 0 }, { 0, 0, 0, 0 } },
        { UAM_GFX_BLEND_ONE, { 0.5f, 0.25f, 2, 0.75f }, { 1, -0.5f, 4, 0.125f } },
        { UAM_GFX_BLEND_SRC_COLOR, { 0.25f, 0.0625f, 4, 0.5625f }, { 0.5f, -0.125f, 8, 0.09375f } },
        { UAM_GFX_BLEND_ONE_MINUS_SRC_COLOR, { 0.25f, 0.1875f, -2, 0.1875f }, { 0.5f, -0.375f, -4, 0.03125f } },
        { UAM_GFX_BLEND_SRC_ALPHA, { 0.375f, 0.1875f, 1.5f, 0.5625f }, { 0.75f, -0.375f, 3, 0.09375f } },
        { UAM_GFX_BLEND_ONE_MINUS_SRC_ALPHA, { 0.125f, 0.0625f, 0.5f, 0.1875f }, { 0.25f, -0.125f, 1, 0.03125f } },
        { UAM_GFX_BLEND_DST_COLOR, { 0.5f, -0.125f, 8, 0.09375f }, { 1, 0.25f, 16, 0.015625f } },
        { UAM_GFX_BLEND_ONE_MINUS_DST_COLOR, { 0, 0.375f, -6, 0.65625f }, { 0, -0.75f, -12, 0.109375f } },
        { UAM_GFX_BLEND_DST_ALPHA, { 0.0625f, 0.03125f, 0.25f, 0.09375f }, { 0.125f, -0.0625f, 0.5f, 0.015625f } },
        { UAM_GFX_BLEND_ONE_MINUS_DST_ALPHA, { 0.4375f, 0.21875f, 1.75f, 0.65625f }, { 0.875f, -0.4375f, 3.5f, 0.109375f } },
        { UAM_GFX_BLEND_CONST_COLOR, { -0.5f, 0.03125f, 6, 0.46875f }, { -1, -0.0625f, 12, 0.078125f } },
        { UAM_GFX_BLEND_ONE_MINUS_CONST_COLOR, { 1, 0.21875f, -4, 0.28125f }, { 2, -0.4375f, -8, 0.046875f } },
        { UAM_GFX_BLEND_CONST_ALPHA, { 0.3125f, 0.15625f, 1.25f, 0.46875f }, { 0.625f, -0.3125f, 2.5f, 0.078125f } },
        { UAM_GFX_BLEND_ONE_MINUS_CONST_ALPHA, { 0.1875f, 0.09375f, 0.75f, 0.28125f }, { 0.375f, -0.1875f, 1.5f, 0.046875f } },
        { UAM_GFX_BLEND_SRC_ALPHA_SAT, { 0.375f, 0.1875f, 1.5f, 0.75f }, { 0.75f, -0.375f, 3, 0.125f } },
    };
    static const struct { uint8_t op; float v[4]; } ops[] = {
        { UAM_GFX_BLEND_ADD, { 1.5f, -0.25f, 6, 0.875f } }, { UAM_GFX_BLEND_SUB, { -0.5f, 0.75f, -2, 0.625f } },
        { UAM_GFX_BLEND_RSUB, { 0.5f, -0.75f, 2, -0.625f } }, { UAM_GFX_BLEND_MIN, { 0.5f, -0.5f, 2, 0.125f } },
        { UAM_GFX_BLEND_MAX, { 1, 0.25f, 4, 0.75f } },
    };
#define SAME(got, want) (bits((got)[0]) == bits((want)[0]) && bits((got)[1]) == bits((want)[1]) &&         \
                         bits((got)[2]) == bits((want)[2]) && bits((got)[3]) == bits((want)[3]))
    uam_gfx_state s = target(1, 1, 1, UAM_GFX_RGBA32F, 0);
    const uam_gfx_blend base = { .on = 1, .constant = { -1, 0.125f, 3, 0.625f } };       /* not clamped */
    float got[4];
    for (unsigned be = 0; be < 2; be++) {
        s.color[0].endian = be ? UAM_ACC_BE : UAM_ACC_LE;
        CHECK(UAM_ARRAY_LEN(factors) == UAM_GFX_BLEND_SRC_ALPHA_SAT + 1, "every factor");
        for (unsigned i = 0; i < UAM_ARRAY_LEN(factors); i++)
            for (unsigned side = 0; side < 2; side++) {
                s.blend = base;
                *(side ? &s.blend.dst_rgb : &s.blend.src_rgb) = factors[i].f;
                *(side ? &s.blend.dst_a : &s.blend.src_a) = factors[i].f;
                set_floats(&s.color[0], 0, 0, D);
                cover(&s, 0, S, false);
                floats_at(&s.color[0], 0, 0, got);
                CHECK(SAME(got, side ? factors[i].d : factors[i].s), "factor %u of %s: %g %g %g %g", factors[i].f, side ? "the stored" : "the drawn",
                      (double)got[0], (double)got[1], (double)got[2], (double)got[3]);
            }
        for (unsigned i = 0; i < UAM_ARRAY_LEN(ops); i++) {
            s.blend = base;
            s.blend.op_rgb = s.blend.op_a = ops[i].op;
            if (ops[i].op < UAM_GFX_BLEND_MIN)
                s.blend.src_rgb = s.blend.dst_rgb = s.blend.src_a = s.blend.dst_a = UAM_GFX_BLEND_ONE;
            set_floats(&s.color[0], 0, 0, D);
            cover(&s, 0, S, false);
            floats_at(&s.color[0], 0, 0, got);
            CHECK(SAME(got, ops[i].v), "equation %u: %g %g %g %g", ops[i].op, (double)got[0], (double)got[1], (double)got[2], (double)got[3]);
        }
    }
    /* A ZERO leaves its term out, so what was there does not matter; a factor that is 0 does not.
     * Each product and the sum round on their own. */
    const uint8_t zero = UAM_GFX_BLEND_ZERO, one = UAM_GFX_BLEND_ONE, sa = UAM_GFX_BLEND_SRC_ALPHA;
    const float nan = flt(0x7FC00000);
    const struct { uint8_t op, src, dst; float s, a, d, want; } odd[] = {
        { UAM_GFX_BLEND_ADD, one, zero, 3, 1, INFINITY, 3 },
        { UAM_GFX_BLEND_ADD, one, zero, 3, 1, NAN, 3 },
        { UAM_GFX_BLEND_ADD, one, sa, 3, 0, INFINITY, nan },
        { UAM_GFX_BLEND_ADD, one, one, -INFINITY, 1, INFINITY, nan },
        { UAM_GFX_BLEND_ADD, one, one, 1, 1, NAN, nan },
        { UAM_GFX_BLEND_ADD, one, zero, -0.0f, 1, 5, 0 },
        { UAM_GFX_BLEND_SUB, one, zero, -0.0f, 1, 5, -0.0f },
        { UAM_GFX_BLEND_MIN, zero, zero, NAN, 1, 5, 5 },
        { UAM_GFX_BLEND_MIN, zero, zero, 5, 1, NAN, 5 },
        { UAM_GFX_BLEND_MAX, zero, zero, NAN, 1, 5, 5 },
        { UAM_GFX_BLEND_MAX, zero, zero, 5, 1, NAN, 5 },
        { UAM_GFX_BLEND_MAX, zero, zero, NAN, 1, NAN, nan },
        { UAM_GFX_BLEND_MIN, zero, zero, 0.0f, 1, -0.0f, -0.0f },
        /* (1 + 2^-12)^2 - (1 + 2^-11) is 2^-24, or 0 where the product rounds first */
        { UAM_GFX_BLEND_SUB, sa, one, 0x1.001p0f, 0x1.001p0f, 0x1.002p0f, 0 },
    };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(odd); i++) {
        s.blend = (uam_gfx_blend){ .on = 1, .op_rgb = odd[i].op, .src_rgb = odd[i].src, .dst_rgb = odd[i].dst, .src_a = one };
        set_floats(&s.color[0], 0, 0, RGBA(odd[i].d, odd[i].d, odd[i].d, 0));
        cover(&s, 0, RGBA(odd[i].s, odd[i].s, odd[i].s, odd[i].a), false);
        floats_at(&s.color[0], 0, 0, got);
        CHECK(bits(got[0]) == bits(odd[i].want), "odd case %u: %08x", i, bits(got[0]));
    }
}

/* ---- the order of the steps ------------------------------------------------------------------------------ */

static void test_order(void)
{
    where = "order";
    uam_gfx_program *kil = FRAGMENT(OP(MOV, TO_T(0, 1), .cc_write = 1, SRC(CX(0, 0))),
        OP(KIL, .cc_test = UAM_GFX_CC_NE, .cc_swz = 0), OP(MOV, TO_O(0, 15), SRC(I(0))));
    uam_gfx_program *deep = FRAGMENT(OP(MOV, TO_O(UAM_GFX_OUT_DEPTH, 1), SRC(CX(0, 0))), OP(MOV, TO_O(0, 15), SRC(I(0))));
    uam_gfx_state s = target(4, 4, 1, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
    s.stencil_test = UAM_GFX_STENCIL_ON;
    s.stencil[0] = (uam_gfx_stencil){ .func = UAM_GFX_ALWAYS, .mask = 255, .fail = UAM_GFX_STENCIL_INCR,
        .zfail = UAM_GFX_STENCIL_INCR, .zpass = UAM_GFX_STENCIL_INCR };
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_LESS };
    const float black[4] = { 0 };
#define START() CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0) | UAM_GFX_CLEAR_DEPTH | UAM_GFX_CLEAR_STENCIL, black, \
                                    0x80000010) == UAM_OK, "clear")
#define LEFT(z, c, what) CHECK(word_at(&s.depth, 1, 1) == (z) && word_at(&s.color[0], 1, 1) == (c), "%s: %08x %08x", what,    \
                               word_at(&s.depth, 1, 1), word_at(&s.color[0], 1, 1))
    /* the scissor before the stencil test */
    START();
    s.scissor_on = 1;
    s.scissor = (uam_gfx_rect){ 2, 0, 2, 4 };
    CHECK(cover(&s, 0.25f, white, false) == 8, "scissor");
    LEFT(0x80000010, 0, "scissor before stencil");
    CHECK(word_at(&s.depth, 2, 1) == 0x40000011, "inside the scissor");
    s.scissor_on = 0;
    /* the alpha test before the stencil test */
    START();
    s.alpha_test = (uam_gfx_alpha){ 1, UAM_GFX_GREATER, 0.5f };
    CHECK(cover(&s, 0.25f, RGBA(1, 1, 1, 0.25f), false) == 0, "alpha");
    LEFT(0x80000010, 0, "alpha before stencil");
    CHECK(cover(&s, 0.25f, white, false) == 16, "alpha");
    LEFT(0x40000011, 0xFFFFFFFF, "alpha passes");
    s.alpha_test.test = 0;
    /* a killed pixel does not come to the stencil test; nor one whose program goes first for it */
    START();
    CHECK(cover_with(&s, kil, &(uam_gfx_consts){ .fragment = white, .nfragment = 1 }, 0.25f, white, false) == UAM_OK && !last.samples, "KIL");
    LEFT(0x80000010, 0, "KIL before stencil");
    CHECK(cover_with(&s, kil, NULL, 0.25f, white, false) == UAM_OK && last.samples == 16, "no KIL");
    LEFT(0x40000011, 0xFFFFFFFF, "a KIL that takes nothing");
    /* the stencil test before the depth test: a pixel it drops stores no depth, and takes `fail` */
    START();
    s.stencil[0].func = UAM_GFX_NEVER;
    s.stencil[0].fail = UAM_GFX_STENCIL_DECR;
    CHECK(cover(&s, 0.25f, white, false) == 0, "stencil");
    LEFT(0x8000000F, 0, "stencil before depth");
    /* a pixel that fails both takes `fail`, not `zfail` */
    CHECK(cover(&s, 0.75f, white, false) == 0, "both");
    LEFT(0x8000000E, 0, "both fail");
    s.stencil[0].func = UAM_GFX_ALWAYS;
    CHECK(cover(&s, 0.75f, white, false) == 0, "depth");
    LEFT(0x8000000F, 0, "depth fails: no blending, zfail");
    /* the stencil test sees the value from before the draw's own change */
    s.stencil[0].func = UAM_GFX_EQUAL;
    s.stencil[0].ref = 0x0F;
    CHECK(cover(&s, 0.25f, white, false) == 16, "equal");
    LEFT(0x40000010, 0xFFFFFFFF, "compared, then changed");
    /* the depth a program gives is the one tested, after the stencil test */
    START();
    s.stencil[0] = (uam_gfx_stencil){ .func = UAM_GFX_ALWAYS, .mask = 255, .zfail = UAM_GFX_STENCIL_INVERT, .zpass = UAM_GFX_STENCIL_ZERO };
    CHECK(cover_with(&s, deep, &(uam_gfx_consts){ .fragment = RGBA(0.625f), .nfragment = 1 }, 0.25f, white, false) == UAM_OK && !last.samples, "deep");
    LEFT(0x800000EF, 0, "the program's depth fails");
    CHECK(cover_with(&s, deep, &(uam_gfx_consts){ .fragment = RGBA(0.375f), .nfragment = 1 }, 0.75f, white, false) == UAM_OK && last.samples == 16, "deep");
    LEFT(0x60000000, 0xFFFFFFFF, "the program's depth passes");
    /* blending before the mask: a masked alpha is still the stored one and the drawn one in it */
    s = target(4, 4, 1, UAM_GFX_A8R8G8B8, 0);
    set_word(&s.color[0], 1, 1, 0x80FF0000);
    s.color_keep[0] = 8 | 1;
    s.blend = (uam_gfx_blend){ .on = 1, .src_rgb = UAM_GFX_BLEND_SRC_ALPHA, .dst_rgb = UAM_GFX_BLEND_DST_ALPHA, .src_a = UAM_GFX_BLEND_ONE };
    cover(&s, 0, RGBA(1, 1, 1, 0.2f), false);
    CHECK(word_at(&s.color[0], 1, 1) == 0x80FF3333, "blending, then the mask: %08x", word_at(&s.color[0], 1, 1));
    /* triangles one after the other: the second blends with the first of the same draw */
    s = target(4, 4, 1, UAM_GFX_A8R8G8B8, 0);
    s.blend = (uam_gfx_blend){ .on = 1, .src_rgb = UAM_GFX_BLEND_SRC_ALPHA, .dst_rgb = UAM_GFX_BLEND_ONE_MINUS_SRC_ALPHA, .src_a = UAM_GFX_BLEND_ONE };
    float v[6][2][4];
    for (unsigned i = 0; i < 6; i++) {
        const float p[4] = { i % 3 == 1 ? 3 : -1, i % 3 == 2 ? 3 : -1, 0, 1 }, c[4] = { i < 3, i >= 3, 0, 0.4f };
        memcpy(v[i][0], p, sizeof p);
        memcpy(v[i][1], c, sizeof c);
    }
    CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &(uam_gfx_draw_info){ .count = 6, .ninputs = 2, .inputs = v[0][0] }, NULL) == UAM_OK, "two");
    /* 102; then 102 * 153 / 255 = 61.2 and 102 */
    CHECK(word_at(&s.color[0], 1, 1) == 0x663D6600, "in the draw's order: %08x", word_at(&s.color[0], 1, 1));
#undef START
#undef LEFT
    uam_gfx_program_destroy(kil);
    uam_gfx_program_destroy(deep);
}

/* ---- masks, clears ------------------------------------------------------------------------------------------ */

static void test_masks(void)
{
    where = "masks";
    static const uint32_t part[4] = { 0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000 };
    const float c[4] = { 0.2f, 0.4f, 0.6f, 0.8f }, stored[4] = { 1, NAN, 3, -0.0f };
    for (unsigned keep = 0; keep < 16; keep++) {
        uint32_t stay = 0;
        for (unsigned i = 0; i < 4; i++)
            stay |= keep >> i & 1 ? part[i] : 0;
        const uint32_t want = (0x12345678 & stay) | (0xCC336699 & ~stay);
        for (unsigned way = 0; way < 4; way++) {        /* drawn, blended with factors of 1 and 0, cleared */
            uam_gfx_state s = target(5, 3, 2, UAM_GFX_A8R8G8B8, 0);
            s.color[1].format = UAM_GFX_RGBA32F;
            s.color[1].pitch = 5 * 16;
            s.color_keep[0] = s.color_keep[1] = (uint8_t)keep;
            set_word(&s.color[0], 1, 1, 0x12345678);
            set_word(&s.color[0], 0, 0, 0x12345678);
            set_floats(&s.color[1], 1, 1, stored);
            s.scissor_on = 1;
            s.scissor = (uam_gfx_rect){ 1, 1, 3, 2 };
            if (way == 1)
                s.blend = (uam_gfx_blend){ .on = 3, .src_rgb = UAM_GFX_BLEND_ONE, .src_a = UAM_GFX_BLEND_ONE };
            uam_gfx_program *fp = FRAGMENT(OP(MOV, TO_O(0, 15), SRC(I(0))), OP(MOV, TO_O(1, 15), SRC(I(0))));
            writes = 0;
            if (way == 3)
                CHECK(uam_gfx_clear(G, &s, 3, c, 0) == UAM_OK, "clear");
            else
                CHECK(cover_with(&s, fp, NULL, 0, c, false) == UAM_OK && last.samples == 6, "draw");
            uam_gfx_program_destroy(fp);
            CHECK((writes == 0) == (keep == 15), "keep %x, way %u: %lu writes", keep, way, writes);
            CHECK(word_at(&s.color[0], 1, 1) == want && word_at(&s.color[0], 0, 0) == 0x12345678, "keep %x, way %u: %08x", keep, way,
                  word_at(&s.color[0], 1, 1));
            for (unsigned i = 0; i < 4; i++) {
                const uint32_t got = get(px_at(&s.color[1], 1, 1) + 4 * i, 4, UAM_ACC_BE);
                CHECK(got == bits(keep >> i & 1 ? stored[i] : c[i]), "keep %x, way %u, float %u: %08x", keep, way, i, got);
            }
        }
    }
    /* the stencil: its bits, its mask, its own flag, the scissor */
    uam_gfx_state s = target(70, 3, 0, 0, UAM_GFX_D24S8);
    memset(ram + (DEPTH - BASE), 0x5A, 70 * 4 * 3);
    s.scissor_on = 1;
    s.scissor = (uam_gfx_rect){ 1, 1, 68, 1 };
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_STENCIL, NULL, 0x123456C3) == UAM_OK, "clear");
    CHECK(word_at(&s.depth, 1, 1) == 0x5A5A5AC3 && word_at(&s.depth, 68, 1) == 0x5A5A5AC3 && word_at(&s.depth, 0, 1) == 0x5A5A5A5A &&
          word_at(&s.depth, 69, 1) == 0x5A5A5A5A && word_at(&s.depth, 1, 0) == 0x5A5A5A5A, "stencil only");
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_DEPTH, NULL, 0x12345677) == UAM_OK && word_at(&s.depth, 1, 1) == 0x123456C3, "depth only");
    reads = 0;
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_DEPTH | UAM_GFX_CLEAR_STENCIL, NULL, 0xFEDCBA98) == UAM_OK &&
          word_at(&s.depth, 1, 1) == 0xFEDCBA98 && !reads, "both");
    s.stencil[0].keep = 0x0F;
    s.stencil[1].keep = 0xFF;
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_DEPTH | UAM_GFX_CLEAR_STENCIL, NULL, 0x01020304) == UAM_OK &&
          word_at(&s.depth, 1, 1) == 0x01020308, "the front's mask");
    writes = 0;
    s.stencil[0].keep = 0xFF;
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_STENCIL, NULL, 0) == UAM_OK && word_at(&s.depth, 1, 1) == 0x01020308 && !writes, "all kept");
    s.depth.format = UAM_GFX_D16;
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_STENCIL, NULL, 0) == UAM_ERR_INVALID, "D16 has no stencil");
}

/* ---- several targets --------------------------------------------------------------------------------------------- */

static void test_targets(void)
{
    where = "targets";
    uam_gfx_program *fp = FRAGMENT(OP(MOV, TO_O(0, 15), SRC(C(0))), OP(MOV, TO_O(1, 15), SRC(C(1))),
                                   OP(MOV, TO_O(2, 7), SRC(C(2))), OP(MOV, TO_O(3, 15), SRC(C(3))));
    const float k[4][4] = { { 1, 0, 0, 1 }, { 5, -6, 7, 0.5f }, { 0.2f, 0.4f, 0.6f, 0 }, { 0, 0, 1, 0.4f } };
    const uam_gfx_consts c = { .fragment = k[0], .nfragment = 4 };
    for (unsigned n = 1; n <= 4; n++) {
        uam_gfx_state s = target(70, 9, 4, UAM_GFX_A8R8G8B8, UAM_GFX_D16);
        s.ncolor = (uint8_t)n;
        s.color[1].format = UAM_GFX_RGBA32F;
        s.color[1].pitch = 70 * 16 + 3;
        s.color[2].w = 67;                      /* the common part is 67 x 7 */
        s.color[2].h = 7;
        const unsigned w = n > 2 ? 67 : 70, h = n > 2 ? 7 : 9;
        CHECK(uam_gfx_clear(G, &s, (1u << n) - 1, RGBA(0, 1, 0, 0.6f), 0) == UAM_OK, "clear of %u", n);
        CHECK(word_at(&s.color[0], 69, 8) == 0x9900FF00 && (n < 4 || word_at(&s.color[3], 69, 8) == 0x9900FF00), "each to its own size");
        s.blend = (uam_gfx_blend){ .on = 8 | 2, .src_rgb = UAM_GFX_BLEND_ONE, .dst_rgb = UAM_GFX_BLEND_ONE, .src_a = UAM_GFX_BLEND_ONE };
        s.color_keep[2] = 2;
        CHECK(cover_with(&s, fp, &c, 0, white, false) == UAM_OK && last.samples == w * h, "%u targets: %llu", n, (unsigned long long)last.samples);
        CHECK(word_at(&s.color[0], 66, 6) == 0xFFFF0000, "target 0 of %u: %08x", n, word_at(&s.color[0], 66, 6));
        CHECK(word_at(&s.color[0], w - 1, h - 1) == 0xFFFF0000 && (n < 3 || word_at(&s.color[0], 67, 6) == 0x9900FF00), "the common part of %u", n);
        if (n > 1) {
            float got[4];
            floats_at(&s.color[1], 66, 6, got);
            CHECK(SAME(got, RGBA(5, -5, 7, 0.5f)), "target 1: %g %g %g %g", (double)got[0], (double)got[1], (double)got[2], (double)got[3]);
        }
        if (n > 2)      /* alpha was not written by the program: 1; green is kept */
            CHECK(word_at(&s.color[2], 66, 6) == 0xFF33FF99, "target 2: %08x", word_at(&s.color[2], 66, 6));
        if (n > 3)
            CHECK(word_at(&s.color[3], 66, 6) == 0x6600FFFF, "target 3: %08x", word_at(&s.color[3], 66, 6));
        /* those past ncolor stay */
        CHECK(n == 4 || word_at(&s.color[3], 3, 3) == 0, "target 3 is not in use");
        /* the fixed stage gives colour 0; the others are 0, 0, 0, 1 */
        s.blend.on = 0;
        s.color_keep[2] = 0;
        cover(&s, 0, RGBA(0.2f, 0.2f, 0.2f, 0.2f), false);
        CHECK(word_at(&s.color[0], 0, 0) == 0x33333333, "fixed, target 0");
        CHECK(n < 3 || word_at(&s.color[2], 0, 0) == 0xFF000000, "fixed, target 2: %08x", word_at(&s.color[2], 0, 0));
        /* a depth test counts for all */
        s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_GREATER };
        CHECK(cover_with(&s, fp, &c, 0, white, false) == UAM_OK && !last.samples && word_at(&s.color[0], 0, 0) == 0x33333333, "none pass");
    }
    uam_gfx_program_destroy(fp);

    /* memory that cannot be read or written: its pixels stay, all others are right */
    uam_gfx_state s = target(8, 8, 2, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
    s.blend = (uam_gfx_blend){ .on = 3, .src_rgb = UAM_GFX_BLEND_ONE, .dst_rgb = UAM_GFX_BLEND_ONE };
    s.stencil_test = UAM_GFX_STENCIL_ON;
    s.stencil[0] = always_replace;
    bad_lo = COLOR(1) + 3 * 32;
    bad_hi = bad_lo + 32;
    CHECK(cover_with(&s, NULL, NULL, 0, white, false) == UAM_ERR_FAULT && last.faults && last.fault_addr == bad_lo && last.samples == 64, "fault");
    bad_lo = bad_hi = 0;
    CHECK(word_at(&s.color[1], 3, 3) == 0 && word_at(&s.color[0], 3, 3) == 0x00FFFFFF && word_at(&s.depth, 3, 3) == 0xA5 &&
          word_at(&s.color[0], 3, 4) == 0x00FFFFFF, "round a fault");
}

/* ---- the depth offset ------------------------------------------------------------------------------------------------ */

static void test_offset(void)
{
    where = "depth offset";
    for (unsigned f = 0; f < 2; f++) {
        const unsigned format = f ? UAM_GFX_D24S8 : UAM_GFX_D16, shift = f ? 8 : 0;
        const uint32_t quarter = f ? 0x400000 : 0x4000, max = f ? 0xFFFFFF : 0xFFFF;
        uam_gfx_state s = target(16, 16, 0, 0, format);
        s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_ALWAYS };
        /* so many steps of the surface's depth, whichever way the triangle faces */
        for (int n = -300; n <= 300; n += n < -3 || n > 2 ? 99 : 1) {
            s.depth_offset = (uam_gfx_offset){ .steps = (float)n };
            cover(&s, 0.25f, white, n & 1);
            CHECK((word_at(&s.depth, 7, 9) >> shift) == quarter + (uint32_t)n, "%d steps: %x", n, word_at(&s.depth, 7, 9));
        }
        s.depth_offset.steps = 1e30f;
        cover(&s, 0.25f, white, false);
        CHECK((word_at(&s.depth, 7, 9) >> shift) == max, "not above 1");
        s.depth_offset.steps = -1e30f;
        cover(&s, 0.25f, white, false);
        CHECK((word_at(&s.depth, 7, 9) >> shift) == 0, "not below 0");
        /* a flat triangle has no slope, however large the factor */
        s.depth_offset = (uam_gfx_offset){ .slope = 1e30f };
        cover(&s, 0.25f, white, false);
        CHECK((word_at(&s.depth, 7, 9) >> shift) == quarter, "no slope");
        /* z rises by 1/64 a pixel along one axis and falls by 1/128 along the other: twice the
         * larger is 1/32 */
        for (unsigned turn = 0; turn < 2; turn++) {
            const float v[3][4] = { { -1, -1, 0.5f, 1 }, { turn ? -1 : 3, turn ? 3 : -1, 1, 1 }, { turn ? 3 : -1, turn ? -1 : 3, 0.25f, 1 } };
            uint32_t plain[16][16];
            memset(plain, 0, sizeof plain);
            for (unsigned way = 0; way < 2; way++) {
                s.depth_offset = (uam_gfx_offset){ .slope = way ? 2 : 0 };
                CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &(uam_gfx_draw_info){ .count = 3, .ninputs = 1, .inputs = v[0] }, NULL) == UAM_OK, "slope");
                for (unsigned y = 0; y < 16; y++)
                    for (unsigned x = 0; x < 16; x++) {
                        const uint32_t z = word_at(&s.depth, x, y) >> shift;
                        const int32_t off = (int32_t)(z - plain[y][x]) - (int32_t)(max / 32);
                        CHECK(!way || (off >= -1 && off <= 2), "slope, at %u %u: off by %d", x, y, off);
                        plain[y][x] = z;
                    }
            }
        }
    }
    /* the larger of the two slopes, its size only: 1/128 in x, -1/32 in y */
    uam_gfx_state s = target(16, 16, 0, 0, UAM_GFX_D24S8);
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_ALWAYS };
    s.depth_offset.slope = 1;
    const float tri[3][4] = { { -1, -1, 0.5f, 1 }, { 1, -1, 0.625f, 1 }, { -1, 1, 0, 1 } };
    CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &(uam_gfx_draw_info){ .count = 3, .ninputs = 1, .inputs = tri[0] }, NULL) == UAM_OK, "tri");
    /* at (4.5, 2.5): 0.5 + 4.5 / 128 - 2.5 / 32 + 1 / 32 */
    CHECK(abs((int)(word_at(&s.depth, 4, 2) >> 8) - (int)(0.48828125 * 16777215 + 0.5)) <= 2, "the steeper one: %x", word_at(&s.depth, 4, 2));
    /* a program sees it, and a depth of its own is as it gives it */
    uam_gfx_program *copy = FRAGMENT(OP(MOV, TO_O(UAM_GFX_OUT_DEPTH, 1), SRC({ .file = UAM_GFX_FILE_INPUT, .index = UAM_GFX_IN_WINDOW, .swz = 0xAA })));
    uam_gfx_program *own = FRAGMENT(OP(MOV, TO_O(UAM_GFX_OUT_DEPTH, 1), SRC(CX(0, 0))));
    s.depth_offset = (uam_gfx_offset){ .steps = 5 };
    CHECK(cover_with(&s, copy, NULL, 0.25f, white, false) == UAM_OK && word_at(&s.depth, 3, 3) == 0x40000500, "the window's z: %x", word_at(&s.depth, 3, 3));
    CHECK(cover_with(&s, own, &(uam_gfx_consts){ .fragment = RGBA(0.375f), .nfragment = 1 }, 0.25f, white, false) == UAM_OK &&
          word_at(&s.depth, 3, 3) == 0x60000000, "its own: %x", word_at(&s.depth, 3, 3));
    uam_gfx_program_destroy(copy);
    uam_gfx_program_destroy(own);
}

/* ---- refusals ---------------------------------------------------------------------------------------------------------- */

static void test_refusals(void)
{
    where = "refusals";
    uam_gfx_state good = target(4, 4, 2, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
    reads = writes = 0;
#define REFUSED(what) do {                                                                          \
        uam_gfx_state s = good;                                                                     \
        what;                                                                                       \
        CHECK(cover_with(&s, NULL, NULL, 0, white, false) == UAM_ERR_INVALID && !last.samples, "draw: " #what); \
    } while (0)
    REFUSED(s.ncolor = 3);
    REFUSED(s.ncolor = 5);
    REFUSED(s.ncolor = 255);
    REFUSED(s.color[1].format = 0);
    REFUSED(s.color[1].format = UAM_GFX_D24S8);
    REFUSED(s.color[1].format = UAM_GFX_R5G6B5);
    REFUSED(s.color[1].pitch = 15);
    REFUSED(s.stencil_test = 3);
    REFUSED(s.stencil[0].func = 8);
    REFUSED(s.stencil[1].func = 8);
    REFUSED(s.stencil[0].fail = 8);
    REFUSED(s.stencil[1].zfail = 8);
    REFUSED(s.stencil[0].zpass = 8);
    REFUSED(s.alpha_test.test = 2);
    REFUSED(s.alpha_test.func = 8);
    REFUSED(s.blend.on = 16);
    REFUSED(s.blend.op_rgb = 5);
    REFUSED(s.blend.op_a = 5);
    REFUSED(s.blend.src_rgb = 15);
    REFUSED(s.blend.dst_rgb = 15);
    REFUSED(s.blend.src_a = 255);
    REFUSED(s.blend.dst_a = 15);
    REFUSED(s.color_keep[0] = 16);
    REFUSED(s.color_keep[3] = 16);
    REFUSED(s.depth_offset.slope = NAN);
    REFUSED(s.depth_offset.slope = INFINITY);
    REFUSED(s.depth_offset.steps = -INFINITY);
#undef REFUSED
    CHECK(uam_gfx_clear(G, &good, UAM_GFX_CLEAR_COLOR(2), white, 0) == UAM_ERR_INVALID && uam_gfx_clear(G, &good, 1u << 10, white, 0) == UAM_ERR_INVALID,
          "clear of nothing");
    uam_gfx_state s = good;
    s.color[1].format = 0;
    CHECK(uam_gfx_clear(G, &s, 3, white, 0) == UAM_ERR_INVALID && uam_gfx_clear(G, &s, 1, NULL, 0) == UAM_ERR_INVALID, "clear of a bad one");
    s = good;
    s.color_keep[1] = 16;
    CHECK(uam_gfx_clear(G, &s, 1, white, 0) == UAM_ERR_INVALID, "clear with a bad mask");
    s = good;
    s.ncolor = 5;
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_DEPTH, NULL, 0) == UAM_ERR_INVALID, "clear with five targets");
    CHECK(!reads && !writes, "a refused call reaches no memory");
}

/* ---- random state against a second model ------------------------------------------------------------------------------------ */

static bool m_pass(unsigned func, double v, double stored)     /* a NaN: neither below, equal nor above */
{
    const unsigned how = v < stored ? 1 : v == stored ? 2 : v > stored ? 4 : 0;
    /* func's bits are just these; a NaN is not equal, and always passes ALWAYS */
    return how ? func & how : func == UAM_GFX_NOTEQUAL || func == UAM_GFX_ALWAYS;
}
static uint8_t m_op(unsigned op, uint8_t v, uint8_t ref)
{
    const int up = v + 1, down = v - 1;
    const uint8_t all[8] = { v, 0, ref, (uint8_t)(up > 255 ? 255 : up), (uint8_t)(down < 0 ? 0 : down), (uint8_t)~v,
                             (uint8_t)up, (uint8_t)down };
    return all[op];
}
/* The factor over `one` (1, or 255 for integers), and whether its term is there at all. */
static float m_factor(unsigned f, const float s[4], const float d[4], const float c[4], unsigned i, float one)
{
    volatile float r = one;
    switch (f) {
    case UAM_GFX_BLEND_ONE:                   return one;
    case UAM_GFX_BLEND_SRC_COLOR:             return s[i];
    case UAM_GFX_BLEND_ONE_MINUS_SRC_COLOR:   r -= s[i]; return r;
    case UAM_GFX_BLEND_SRC_ALPHA:             return s[3];
    case UAM_GFX_BLEND_ONE_MINUS_SRC_ALPHA:   r -= s[3]; return r;
    case UAM_GFX_BLEND_DST_COLOR:             return d[i];
    case UAM_GFX_BLEND_ONE_MINUS_DST_COLOR:   r -= d[i]; return r;
    case UAM_GFX_BLEND_DST_ALPHA:             return d[3];
    case UAM_GFX_BLEND_ONE_MINUS_DST_ALPHA:   r -= d[3]; return r;
    case UAM_GFX_BLEND_CONST_COLOR:           return c[i];
    case UAM_GFX_BLEND_ONE_MINUS_CONST_COLOR: r -= c[i]; return r;
    case UAM_GFX_BLEND_CONST_ALPHA:           return c[3];
    case UAM_GFX_BLEND_ONE_MINUS_CONST_ALPHA: r -= c[3]; return r;
    case UAM_GFX_BLEND_SRC_ALPHA_SAT:
        r -= d[3];
        return i == 3 ? one : isnan(r) || s[3] < r ? s[3] : r;
    default:                                  return 0;
    }
}
/* Volatile: no compiler makes one operation of the products and the sum. */
static float m_blend(const uam_gfx_blend *b, const float s[4], const float d[4], const float c[4], unsigned i, float one)
{
    const unsigned op = i == 3 ? b->op_a : b->op_rgb, fs = i == 3 ? b->src_a : b->src_rgb, fd = i == 3 ? b->dst_a : b->dst_rgb;
    if (op == UAM_GFX_BLEND_MIN)
        return isnan(s[i]) ? d[i] : isnan(d[i]) ? s[i] : s[i] < d[i] ? s[i] : d[i];
    if (op == UAM_GFX_BLEND_MAX)
        return isnan(s[i]) ? d[i] : isnan(d[i]) ? s[i] : s[i] > d[i] ? s[i] : d[i];
    volatile float x = fs ? s[i] * m_factor(fs, s, d, c, i, one) : 0;
    volatile float y = fd ? d[i] * m_factor(fd, s, d, c, i, one) : 0;
    return op == UAM_GFX_BLEND_SUB ? x - y : op == UAM_GFX_BLEND_RSUB ? y - x : x + y;
}
static float m_unorm(float v) { return isnan(v) ? 0 : (float)floor(fmin(fmax((double)v, 0), 1) * 255 + 0.5); }

static float some(void)         /* a value for a colour: mostly near 0..1 */
{
    static const float odd[] = { INFINITY, -INFINITY, NAN, -0.0f, 0, 1, 1e38f, 0x1p-140f };
    const unsigned kind = below(16);
    const uint32_t v = rnd();
    return kind == 0 ? odd[v % 8] : kind < 4 ? (float)(int32_t)(v % 4001) / 1000 - 2 : (float)(v % 256) / 255;
}

#define SIDE 6u
static uint64_t test_random(unsigned rounds)
{
    where = "random state";
    uam_gfx_program *fp = FRAGMENT(OP(MOV, TO_O(3, 15), SRC(C(3))), OP(MOV, TO_O(2, 15), SRC(C(2))), OP(MOV, TO_O(1, 15), SRC(C(1))),
                                   OP(MOV, TO_O(0, 15), SRC(C(0))));
    /* the same with a KIL that takes nothing: the tests after the program */
    uam_gfx_program *late = FRAGMENT(OP(MOV, TO_O(3, 15), SRC(C(3))), OP(MOV, TO_O(2, 15), SRC(C(2))), OP(MOV, TO_O(1, 15), SRC(C(1))),
                                     OP(MOV, TO_O(0, 15), SRC(C(0))), OP(KIL, .cc_test = UAM_GFX_CC_NE));
    uint64_t h = HASH0;
    unsigned drawn = 0;
    for (unsigned round = 0; round < rounds; round++) {
        const unsigned zf = below(8), nc = below(5);
        const unsigned zformat = zf == 0 ? 0 : zf == 1 ? UAM_GFX_D16 : UAM_GFX_D24S8;
        uam_gfx_state s = target(SIDE, SIDE, nc || !zformat ? nc ? nc : 1 : 0, UAM_GFX_A8R8G8B8, zformat);
        for (unsigned i = 0; i < s.ncolor; i++)
            if (rnd() & 1) {
                s.color[i].format = UAM_GFX_RGBA32F;
                s.color[i].pitch = SIDE * 16;
            }
        s.depth_test.test = below(4) != 0;
        s.depth_test.write = below(3) != 0;
        s.depth_test.func = (uint8_t)below(8);
        s.stencil_test = (uint8_t)below(3);
        for (unsigned i = 0; i < 2; i++) {
            uam_gfx_stencil *k = &s.stencil[i];
            uint8_t *f[] = { &k->func, &k->fail, &k->zfail, &k->zpass };
            for (unsigned j = 0; j < 4; j++)
                *f[j] = (uint8_t)below(8);
            k->ref = (uint8_t)below(4);
            k->ref = below(3) ? k->ref : (uint8_t)(255 - k->ref);
            k->mask = below(3) ? 255 : (uint8_t)rnd();
            k->keep = below(3) ? 0 : (uint8_t)rnd();
        }
        s.alpha_test.test = below(4) == 0;
        s.alpha_test.func = (uint8_t)below(8);
        s.alpha_test.ref = some();
        s.blend.on = (uint8_t)below(16);
        uint8_t *f[] = { &s.blend.src_rgb, &s.blend.dst_rgb, &s.blend.src_a, &s.blend.dst_a };
        for (unsigned j = 0; j < 4; j++)
            *f[j] = (uint8_t)below(UAM_GFX_BLEND_SRC_ALPHA_SAT + 1);
        s.blend.op_rgb = (uint8_t)below(5);
        s.blend.op_a = (uint8_t)below(5);
        float k[4][4];
        for (unsigned i = 0; i < 4; i++) {
            s.blend.constant[i] = some();
            s.color_keep[i] = (uint8_t)(below(3) ? 0 : below(16));
            for (unsigned j = 0; j < 4; j++)
                k[i][j] = some();
        }
        const uint32_t zi = rnd() % ((1u << 20) + 1);
        const float z = (float)zi / 0x1p20f;                    /* exact */
        const bool back = rnd() & 1;
        const uam_gfx_program *with = below(3) == 0 ? late : fp;

        /* what is there, and what is to be */
        struct { uint32_t zs; float c[4][4]; } want[SIDE][SIDE];
        uint64_t samples = 0;
        for (unsigned y = 0; y < SIDE; y++)
            for (unsigned x = 0; x < SIDE; x++) {
                const uint32_t max = zformat == UAM_GFX_D16 ? 0xFFFF : 0xFFFFFF;
                const uint32_t mine = (uint32_t)floor((double)z * max + 0.5);
                uint32_t depth = below(3) ? rnd() & max : mine;
                uint8_t st = (uint8_t)below(4);
                st = rnd() & 1 ? st : (uint8_t)(255 - st);
                const bool has_st = zformat == UAM_GFX_D24S8;
                if (zformat)
                    set_word(&s.depth, x, y, has_st ? depth << 8 | st : depth);
                float d[4][4] = { { 0 } };
                for (unsigned i = 0; i < s.ncolor; i++) {
                    const uint32_t word = rnd();
                    for (unsigned j = 0; j < 4; j++)
                        d[i][j] = some();
                    if (s.color[i].format == UAM_GFX_RGBA32F) {
                        set_floats(&s.color[i], x, y, d[i]);
                    } else {
                        set_word(&s.color[i], x, y, word);
                        for (unsigned j = 0; j < 4; j++)
                            d[i][j] = (float)(word >> (const uint8_t[]){ 16, 8, 0, 24 }[j] & 255);
                    }
                }
                const uam_gfx_stencil *t = &s.stencil[s.stencil_test == 2 && back];
                bool pass = !s.alpha_test.test || m_pass(s.alpha_test.func, (double)k[0][3], (double)s.alpha_test.ref);
                if (pass && has_st && s.stencil_test) {
                    const bool zpass = !s.depth_test.test || m_pass(s.depth_test.func, mine, depth);
                    pass = m_pass(t->func, t->ref & t->mask, st & t->mask);
                    const uint8_t n = m_op(!pass ? t->fail : !zpass ? t->zfail : t->zpass, st, t->ref);
                    st = (uint8_t)((st & t->keep) | (n & ~t->keep));
                }
                if (pass && zformat && s.depth_test.test) {
                    pass = m_pass(s.depth_test.func, mine, depth);
                    if (pass && s.depth_test.write)
                        depth = mine;
                }
                samples += pass;
                for (unsigned i = 0; pass && i < s.ncolor; i++) {
                    const bool isf = s.color[i].format == UAM_GFX_RGBA32F, on = s.blend.on >> i & 1;
                    float src[4], con[4], r[4];
                    for (unsigned j = 0; j < 4; j++) {
                        src[j] = isf ? k[i][j] : m_unorm(k[i][j]);
                        con[j] = isf ? s.blend.constant[j] : m_unorm(s.blend.constant[j]);
                    }
                    for (unsigned j = 0; j < 4; j++) {
                        const unsigned op = j == 3 ? s.blend.op_a : s.blend.op_rgb;
                        r[j] = on ? m_blend(&s.blend, src, d[i], con, j, isf ? 1 : 255) : src[j];
                        if (on && !isf && op < UAM_GFX_BLEND_MIN)
                            r[j] = (float)floor(fmin(fmax((double)r[j] / 255, 0), 255) + 0.5);
                    }
                    for (unsigned j = 0; j < 4; j++)
                        if (!(s.color_keep[i] >> j & 1))
                            d[i][j] = isnan(r[j]) ? flt(0x7FC00000) : r[j];
                }
                want[y][x].zs = has_st ? depth << 8 | st : depth;
                memcpy(want[y][x].c, d, sizeof d);
            }

        CHECK(cover_with(&s, with, &(uam_gfx_consts){ .fragment = k[0], .nfragment = 4 }, z, white, back) == UAM_OK, "round %u", round);
        CHECK(last.samples == samples, "round %u: %llu drawn, want %llu", round, (unsigned long long)last.samples, (unsigned long long)samples);
        drawn += samples != 0;
        for (unsigned y = 0; y < SIDE; y++)
            for (unsigned x = 0; x < SIDE; x++) {
                if (zformat)
                    CHECK(word_at(&s.depth, x, y) == want[y][x].zs, "round %u, %u %u: depth %08x, want %08x", round, x, y,
                          word_at(&s.depth, x, y), want[y][x].zs);
                for (unsigned i = 0; i < s.ncolor; i++) {
                    const float *w = want[y][x].c[i];
                    float got[4];
                    if (s.color[i].format == UAM_GFX_RGBA32F) {
                        floats_at(&s.color[i], x, y, got);
                        CHECK(SAME(got, w), "round %u, %u %u, target %u: %g %g %g %g, want %g %g %g %g", round, x, y, i, (double)got[0],
                              (double)got[1], (double)got[2], (double)got[3], (double)w[0], (double)w[1], (double)w[2], (double)w[3]);
                    } else {
                        const uint32_t v = (uint32_t)w[3] << 24 | (uint32_t)w[0] << 16 | (uint32_t)w[1] << 8 | (uint32_t)w[2];
                        CHECK(word_at(&s.color[i], x, y) == v, "round %u, %u %u, target %u: %08x, want %08x", round, x, y, i,
                              word_at(&s.color[i], x, y), v);
                    }
                }
            }
        for (unsigned i = 0; i < s.ncolor; i++)
            h = hash(h, ram + (COLOR(i) - BASE), SIDE * s.color[i].pitch);
        h = hash(h, ram + (DEPTH - BASE), zformat ? SIDE * s.depth.pitch : 0);
    }
    CHECK(drawn > rounds / 4, "%u of %u rounds drew something", drawn, rounds);
    uam_gfx_program_destroy(fp);
    uam_gfx_program_destroy(late);
    return h;
}

/* ---- the scene ----------------------------------------------------------------------------------------------------------- */

typedef struct vtx { float p[4], t[4], c[4]; } vtx;     /* position, texture place, light and alpha */
static vtx      list[256];
static unsigned nlist;

/* a b c d run round the side; its texture place goes 0..rs along a b and 0..rt along b c. */
static void quad(const float a[3], const float b[3], const float c[3], const float d[3], float rs, float rt, float light, float alpha)
{
    const float *const p[6] = { a, b, c, a, c, d };
    const float t[6][2] = { { 0, rt }, { rs, rt }, { rs, 0 }, { 0, rt }, { rs, 0 }, { 0, 0 } };
    for (unsigned i = 0; i < 6; i++)
        list[nlist++] = (vtx){ { p[i][0], p[i][1], p[i][2], 1 }, { t[i][0], t[i][1], 0, 1 }, { light, light, light, alpha } };
}
/* A box of six sides from its corners (bit 0 of the number: x, 1: y, 2: z), each side
 * counter-clockwise from outside. */
static void box(const float p[8][3])
{
    static const uint8_t sides[6][4] = { { 4, 0, 2, 6 }, { 1, 5, 7, 3 }, { 0, 4, 5, 1 }, { 2, 3, 7, 6 }, { 0, 1, 3, 2 }, { 5, 4, 6, 7 } };
    static const float light[6] = { 0.55f, 0.7f, 0.3f, 1, 0.85f, 0.45f };
    for (unsigned i = 0; i < 6; i++) {
        const uint8_t *q = sides[i];
        quad(p[q[0]], p[q[1]], p[q[2]], p[q[3]], 1, 1, light[i], 1);
    }
}
static void crate(float x, float z, float size)
{
    float p[8][3];
    for (unsigned i = 0; i < 8; i++) {
        p[i][0] = x + (i & 1 ? size : 0);
        p[i][1] = i & 2 ? size : 0;
        p[i][2] = z + (i & 4 ? size : 0);
    }
    box(p);
}

/* A yard with a wet floor that mirrors what stands on it (stencil bit 7: where it is wet, and
 * one-sided tests), the shadow of a board overhead counted in the other bits by the two sides
 * of its volume, a label on a crate held off it by the depth offset, a wire fence cut out by
 * the alpha test, two panes of coloured glass, a lamp's glow added. Target 1 takes for every
 * pixel how near it is, what it shows, and the glow. */
static uam_gfx_state scene_yard(void)
{
    memset(ram, 0, sizeof ram);
    uam_gfx_state s = target(320, 200, 2, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
    s.color[0].endian = UAM_ACC_BE;
    s.color[1] = (uam_gfx_surface){ .addr = COLOR(1), .pitch = 320 * 16, .w = 320, .h = 200, .format = UAM_GFX_RGBA32F, .endian = UAM_ACC_LE };
    s.viewport = (uam_gfx_viewport){ 0, 200, 320, -200, 0, 1 };
    s.front = UAM_GFX_FRONT_CCW;
    s.flat = 0;
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0) | UAM_GFX_CLEAR_DEPTH | UAM_GFX_CLEAR_STENCIL, RGBA(0.35f, 0.45f, 0.6f, 1), 0xFFFFFF00) == UAM_OK &&
          uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(1), RGBA(0, 0, 0, 0), 0) == UAM_OK, "clear");
    /* unit 0: paving; 1: a crate's boards; 2: a label; 3: a wire fence; 4: a round glow; 5: white */
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++) {
            const unsigned grain = (x * 5 + y * 3 + x * y) % 13;
            const bool joint = x == 0 || y == 0, frame = x < 4 || y < 4 || x > 27 || y > 27 || x == y;
            const int dx = 2 * (int)x - 31, dy = 2 * (int)y - 31;
            const unsigned r2 = (unsigned)(dx * dx + dy * dy), glow = r2 < 961 ? 255 - r2 * 255 / 961 : 0;
            const unsigned stone = (joint ? 70 : 150) + grain, wood = (frame ? 190 : 140) + grain - (y % 7 == 0 ? 40 : 0);
            const bool wire = (x + y) % 16 < 3 || (x + 32 - y) % 16 < 3, ink = (x / 4 + y / 8) % 3 == 0;
            const uint32_t px[6] = { 0xFF000000 | stone << 16 | stone << 8 | (stone + 10), 0xFF000000 | wood << 16 | (wood * 2 / 3) << 8 | wood / 3,
                ink ? 0xFF202060 : 0xFFF0F0E0, wire ? 0xFFB0B8B0 : 0x00B0B8B0, 0xFF000000 | glow << 16 | (glow * 3 / 4) << 8 | glow / 3, 0xFFFFFFFF };
            for (unsigned i = 0; i < 6; i++)
                put(TEX + i * 0x1000 + y * 128 + x * 4, px[i], 4, UAM_ACC_BE);
        }
    for (unsigned i = 0; i < 6; i++)
        s.tex[i] = (uam_gfx_texture){ .addr = TEX + i * 0x1000, .pitch = 128, .w = 32, .h = 32, .format = UAM_GFX_A8R8G8B8, .endian = UAM_ACC_BE,
            .shape = UAM_GFX_TEX_2D, .mag = UAM_GFX_FILTER_LINEAR, .min = UAM_GFX_FILTER_LINEAR };

    /* c0: the projection; c1: a scale (y of -1 mirrors in the floor); c2: minus the eye */
    const uam_gfx_ins vs[] = {
        OP(MAD, TO_T(0, 7), SRC(I(0), C(1), C(2))),
        OP(MUL, TO_O(0, 3), SRC(T(0), C(0))),
        OP(MAD, TO_O(0, 4), SRC(T(0), C(0), CX(0, 3))),
        OP(MOV, TO_O(0, 8), SRC(TX(0, 2))),
        OP(MOV, TO_O(1, 15), SRC(I(1))),
        OP(MOV, TO_O(2, 15), SRC(I(2))),
    };
    uam_gfx_program *vp = make(UAM_GFX_STAGE_VERTEX, vs, UAM_ARRAY_LEN(vs)), *fp[6];
    /* c0: a tint; c1: what target 1 takes for it, x times 1 / w */
    for (unsigned i = 0; i < 6; i++)
        fp[i] = FRAGMENT(OP(TEX, TO_T(0, 15), .unit = (uint8_t)i, .target = UAM_GFX_TEX_2D, SRC(I(0))),
            OP(MUL, TO_T(0, 15), SRC(T(0), I(1))), OP(MUL, TO_O(0, 15), SRC(T(0), C(0))),
            OP(MOV, TO_T(1, 14), SRC(C(1))), OP(MUL, TO_T(1, 1), SRC({ .file = UAM_GFX_FILE_INPUT, .index = UAM_GFX_IN_WINDOW, .swz = 0xFF }, C(1))),
            OP(MOV, TO_O(1, 15), SRC(T(1))));
    float vk[3][4] = { { 1.25f, 2, 1.01f, -0.505f }, { 1, 1, 1, 0 }, { 0, -2, 0, 0 } };
    float fk[2][4];
    const uam_gfx_consts k = { .vertex = vk[0], .nvertex = 3, .fragment = fk[0], .nfragment = 2 };
    const uam_gfx_blend over = { .on = 1, .src_rgb = UAM_GFX_BLEND_SRC_ALPHA, .dst_rgb = UAM_GFX_BLEND_ONE_MINUS_SRC_ALPHA,
                                 .src_a = UAM_GFX_BLEND_ZERO, .dst_a = UAM_GFX_BLEND_ONE };
#define DRAW(tex, id, ...) do {                                                                              \
        memcpy(fk[0], RGBA(__VA_ARGS__), sizeof fk[0]);                                                      \
        memcpy(fk[1], RGBA(1, id, (tex) == 5, 1), sizeof fk[1]);                                                      \
        CHECK(uam_gfx_draw(G, &s, vp, fp[tex], &k, &(uam_gfx_draw_info){ .count = nlist, .ninputs = 3,       \
                           .inputs = list[0].p }, &last) == UAM_OK && last.samples > 100, "part %d", __LINE__);  \
    } while (0)
#define P(...) ((const float[3]){ __VA_ARGS__ })

    /* where the floor is wet: stencil only */
    s.depth_test = (uam_gfx_depth){ 1, 0, UAM_GFX_LESS };
    s.color_keep[0] = s.color_keep[1] = 15;
    s.stencil_test = UAM_GFX_STENCIL_ON;
    s.stencil[0] = (uam_gfx_stencil){ .func = UAM_GFX_ALWAYS, .ref = 0x80, .mask = 0x80, .keep = 0x7F, .zpass = UAM_GFX_STENCIL_REPLACE };
    nlist = 0;
    quad(P(-6, 0, 2), P(6, 0, 2), P(6, 0, 11), P(-6, 0, 11), 6, 4.5f, 1, 1);
    DRAW(5, 0, 1, 1, 1, 1);
    /* the crates upside down, there only */
    s.color_keep[0] = s.color_keep[1] = 0;
    s.stencil[0] = (uam_gfx_stencil){ .func = UAM_GFX_EQUAL, .ref = 0x80, .mask = 0x80, .keep = 255 };
    s.depth_test.write = 1;
    s.cull = UAM_GFX_CULL_BACK;
    s.front = UAM_GFX_FRONT_CW;
    vk[1][1] = -1;
    nlist = 0;
    crate(-3, 6, 2);
    crate(1, 7.5f, 1.5f);
    DRAW(1, 1, 0.7f, 0.75f, 0.85f, 1);
    vk[1][1] = 1;
    s.front = UAM_GFX_FRONT_CCW;
    s.cull = 0;
    /* the floor over them, half seen through; then dry ground round it, without the stencil test */
    s.depth_test.func = UAM_GFX_ALWAYS;
    s.blend = over;
    nlist = 0;
    quad(P(-6, 0, 2), P(6, 0, 2), P(6, 0, 11), P(-6, 0, 11), 6, 4.5f, 0.8f, 0.65f);
    DRAW(0, 2, 1, 1, 1, 1);
    s.stencil_test = 0;
    s.blend.on = 0;
    s.depth_test.func = UAM_GFX_LESS;
    nlist = 0;
    quad(P(-40, -0.01f, 0.5f), P(40, -0.01f, 0.5f), P(40, -0.01f, 60), P(-40, -0.01f, 60), 40, 30, 1, 1);
    DRAW(0, 3, 0.75f, 0.65f, 0.45f, 1);
    /* the crates, and a label on the face of one in its very plane */
    s.cull = UAM_GFX_CULL_BACK;
    nlist = 0;
    crate(-3, 6, 2);
    crate(1, 7.5f, 1.5f);
    DRAW(1, 1, 1, 1, 1, 1);
    s.cull = 0;
    s.depth_offset = (uam_gfx_offset){ .slope = -1, .steps = -2 };
    nlist = 0;
    quad(P(-2.6f, 0.7f, 6), P(-1.4f, 0.7f, 6), P(-1.4f, 1.5f, 6), P(-2.6f, 1.5f, 6), 1, 1, 0.9f, 1);
    DRAW(2, 4, 1, 1, 1, 1);
    s.depth_offset = (uam_gfx_offset){ 0 };
    /* a board overhead, and the volume its shadow fills, slanting down to below the floor */
    float board[8][3], volume[8][3];
    for (unsigned i = 0; i < 8; i++) {
        const float x = i & 1 ? 1.2f : -0.8f, z = i & 4 ? 7.0f : 5.2f;
        memcpy(board[i], P(x, i & 2 ? 3.0f : 2.9f, z), sizeof board[i]);
        memcpy(volume[i], i & 2 ? P(x, 2.9f, z) : P(x - 1.8f, -0.1f, z + 0.6f), sizeof volume[i]);
    }
    nlist = 0;
    box(board);
    DRAW(1, 5, 0.8f, 1, 0.8f, 1);
    /* behind what is seen: up where the volume is left, down where it is entered */
    s.color_keep[0] = s.color_keep[1] = 15;
    s.depth_test.write = 0;
    s.stencil_test = UAM_GFX_STENCIL_TWO_SIDED;
    s.stencil[0] = (uam_gfx_stencil){ .func = UAM_GFX_ALWAYS, .keep = 0x80, .zfail = UAM_GFX_STENCIL_DECR_WRAP };
    s.stencil[1] = (uam_gfx_stencil){ .func = UAM_GFX_ALWAYS, .keep = 0x80, .zfail = UAM_GFX_STENCIL_INCR_WRAP };
    nlist = 0;
    box(volume);
    DRAW(5, 0, 1, 1, 1, 1);
    /* darker where the count is not 0: a factor of the constant, over the whole picture */
    s.color_keep[0] = 0;
    s.stencil_test = UAM_GFX_STENCIL_ON;
    s.stencil[0] = (uam_gfx_stencil){ .func = UAM_GFX_NOTEQUAL, .mask = 0x7F };
    s.blend = (uam_gfx_blend){ .on = 1, .dst_rgb = UAM_GFX_BLEND_CONST_COLOR, .dst_a = UAM_GFX_BLEND_ONE, .constant = { 0.4f, 0.4f, 0.5f, 1 } };
    s.depth_test.test = 0;
    nlist = 0;
    quad(P(-40, -40, 20), P(40, -40, 20), P(40, 40, 20), P(-40, 40, 20), 1, 1, 1, 1);
    DRAW(5, 0, 1, 1, 1, 1);
    s.stencil_test = 0;
    s.blend.on = 0;
    s.color_keep[1] = 0;
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_LESS };
    /* the fence */
    s.alpha_test = (uam_gfx_alpha){ 1, UAM_GFX_GEQUAL, 0.5f };
    nlist = 0;
    quad(P(0.6f, 0, 4.5f), P(4.6f, 0, 6.5f), P(4.6f, 1.4f, 6.5f), P(0.6f, 1.4f, 4.5f), 4, 1.5f, 1, 1);
    DRAW(3, 6, 1, 1, 1, 1);
    s.alpha_test.test = 0;
    /* glass, the far pane first */
    s.depth_test.write = 0;
    s.blend = over;
    s.color_keep[1] = 15 & ~4;          /* which panes: a mark in B */
    nlist = 0;
    quad(P(-1.2f, 0, 5), P(0.4f, 0, 5), P(0.4f, 2, 5), P(-1.2f, 2, 5), 1, 1, 1, 0.45f);
    DRAW(5, 7, 0.9f, 0.3f, 0.2f, 1);
    nlist = 0;
    quad(P(-2.2f, 0.1f, 4), P(-0.5f, 0.1f, 4), P(-0.5f, 1.8f, 4), P(-2.2f, 1.8f, 4), 1, 1, 1, 0.5f);
    DRAW(5, 7, 0.2f, 0.5f, 0.9f, 1);
    /* the glow, added in both */
    s.color_keep[1] = 0;
    s.blend = (uam_gfx_blend){ .on = 3, .src_rgb = UAM_GFX_BLEND_ONE, .dst_rgb = UAM_GFX_BLEND_ONE, .op_a = UAM_GFX_BLEND_MAX };
    nlist = 0;
    quad(P(1.4f, 1.6f, 6), P(4, 1.6f, 6), P(4, 4.2f, 6), P(1.4f, 4.2f, 6), 1, 1, 1, 1);
    DRAW(4, 8, 1, 1, 1, 1);
#undef DRAW
#undef P
    for (unsigned i = 0; i < 6; i++)
        uam_gfx_program_destroy(fp[i]);
    uam_gfx_program_destroy(vp);
    return s;
}

/* ---- the golden file --------------------------------------------------------------------------------------------------------- */

static void golden_text(char *buf, size_t n)
{
    const uint64_t random = test_random(20000);
    const uam_gfx_state s = scene_yard();
    uint64_t h[3];
    for (unsigned i = 0; i < 3; i++) {
        const uam_gfx_surface *t = i < 2 ? &s.color[i] : &s.depth;
        h[i] = hash(HASH0, ram + (t->addr - BASE), (size_t)t->h * t->pitch);
    }
    snprintf(buf, n, "yard %016llx %016llx %016llx\nrandom %016llx\n", (unsigned long long)h[0], (unsigned long long)h[1],
             (unsigned long long)h[2], (unsigned long long)random);
}
static void check_golden(const char *path)
{
    where = "golden";
    char got[256], want[256] = "", line[256];
    golden_text(got, sizeof got);
    FILE *fp = fopen(path, "r");
    CHECK(fp != NULL, "open %s", path);
    if (!fp)
        return;
    while (fgets(line, sizeof line, fp))
        if (line[0] != '#')
            snprintf(want + strlen(want), sizeof want - strlen(want), "%s", line);
    fclose(fp);
    CHECK(!strcmp(got, want), "got\n%sgolden\n%s(how to read this: top of tests/unit/test_gfx.c)", got, want);
}

static int write_golden(const char *path)
{
    char text[256];
    golden_text(text, sizeof text);
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        return 1;
    }
    fprintf(fp, "# test_gfx_out: the scene's two colour targets and its depth surface; what the random draws gave\n%s", text);
    return fclose(fp) ? 1 : 0;
}

static int write_ppm(const char *dir)
{
    static uint32_t px[320 * 200];
    const uam_gfx_state s = scene_yard();
    for (unsigned i = 0; i < 2; i++) {
        char path[4096];
        snprintf(path, sizeof path, "%s/yard%s.ppm", dir, i ? "-1" : "");
        FILE *fp = fopen(path, "wb");
        if (!fp || uam_gfx_read(G, &s.color[i], NULL, px, 320 * 4) != UAM_OK) {
            perror(path);
            return 1;
        }
        fprintf(fp, "P6\n320 200\n255\n");
        for (unsigned k = 0; k < 320 * 200; k++) {
            const uint8_t b[3] = { (uint8_t)(px[k] >> 16), (uint8_t)(px[k] >> 8), (uint8_t)px[k] };
            fwrite(b, 1, 3, fp);
        }
        if (fclose(fp))
            return 1;
    }
    return 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2 || argc > 3 || (argc == 3) != (argv[1][0] == '-')) {
        fprintf(stderr, "usage: test_gfx_out GOLDEN | --write FILE | --ppm DIR\n");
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
    test_stencil_funcs();
    test_stencil_ops();
    test_stencil_sides();
    test_alpha();
    test_blend_integers();
    test_blend_floats();
    test_order();
    test_masks();
    test_targets();
    test_offset();
    test_refusals();
    check_golden(argv[1]);
    uam_gfx_destroy(G);
    printf("test_gfx_out: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
