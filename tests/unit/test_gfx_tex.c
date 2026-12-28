/*
 * test_gfx_tex.c - Textures of the 3D library (uam/gfx.h, uam_gfx_texture; docs/gfx.md,
 * "Textures"), sampled by fragment programs.
 *
 * Exact checks: every format's texels against values worked out by hand, in both byte orders;
 * every way of wrapping, inside, at and far beyond the edges, against written-out lists; the
 * filters against sums worked out by hand; the level of detail read off a texture whose level
 * n is n everywhere, on both sides of each boundary; a cube's faces against each face's
 * corner and directions; the border; texels that cannot be read; refusals. Random textures
 * and samplers at coordinates that are exact in 1/256 texel against a sampler written another
 * way, to the bit. Random descriptions go through a draw: in a sanitizer build this looks
 * for an access out of bounds, and in any build for one outside the texture described.
 *
 *   test_gfx_tex GOLDEN          check
 *   test_gfx_tex --write FILE    write the hashes (a new golden file; by hand only)
 *   test_gfx_tex --ppm DIR       write the scene's colours to DIR/room.ppm, to be looked at
 *
 * The golden file (tests/unit/gfx_tex_golden.txt) has a frame's hashes and the hash of what
 * random samples gave. One file serves every host: how to read a mismatch is at the top of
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

#define BASE  UINT64_C(0x1234500000)
#define DEPTH (BASE + 0x80000)
#define TEX   (BASE + 0x100000)
static uint8_t  ram[0x200000];
static uint64_t bad_lo, bad_hi;                 /* addresses that fail */
static uint64_t ok_lo = BASE, ok_hi = BASE + sizeof ram;    /* a read elsewhere is an error */
static bool     roam;                           /* or only fails */
static unsigned long reads;

static bool reach(uint64_t addr, size_t n)
{
    if (addr < BASE || addr - BASE > sizeof ram || n > sizeof ram - (addr - BASE)) {
        CHECK(roam, "access outside memory: %llx + %zu", (unsigned long long)addr, n);
        return false;
    }
    return addr + n <= bad_lo || addr >= bad_hi;
}
static bool mem_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    (void)ctx;
    reads++;
    if (addr >= TEX)
        CHECK(addr >= ok_lo && addr + n <= ok_hi, "read outside the texture: %llx + %zu",
              (unsigned long long)addr, n);
    if (!reach(addr, n))
        return false;
    memcpy(buf, ram + (addr - BASE), n);
    return true;
}
static bool mem_write(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    (void)ctx;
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

/* ---- sampling ---------------------------------------------------------------------------- */

#define T(i)  { .file = UAM_GFX_FILE_TEMP, .index = (i), .swz = UAM_GFX_XYZW }
#define I(i)  { .file = UAM_GFX_FILE_INPUT, .index = (i), .swz = UAM_GFX_XYZW }
#define C(i)  { .file = UAM_GFX_FILE_CONST, .index = (i), .swz = UAM_GFX_XYZW }
#define L(i)  { .file = UAM_GFX_FILE_LITERAL, .index = (i), .swz = UAM_GFX_XYZW }
#define CX(i, c) { .file = UAM_GFX_FILE_CONST, .index = (i), .swz = UAM_GFX_SWZ(c, c, c, c) }
#define TX(i, c) { .file = UAM_GFX_FILE_TEMP, .index = (i), .swz = UAM_GFX_SWZ(c, c, c, c) }
#define TO_T(i, m) .file = UAM_GFX_FILE_TEMP, .dst = (i), .mask = (m)
#define TO_O(i, m) .file = UAM_GFX_FILE_OUTPUT, .dst = (i), .mask = (m)
#define OP(name, ...) { .op = UAM_GFX_OP_##name, __VA_ARGS__ }
#define SRC(...) .src = { __VA_ARGS__ }

static uam_gfx_program *make(unsigned stage, const uam_gfx_ins *ins, unsigned n, const float *lits,
                             unsigned nlits)
{
    char why[128];
    uam_gfx_program *p = uam_gfx_program_create(&(uam_gfx_code){ .stage = (uint8_t)stage, .ins = ins,
        .nins = n, .lits = lits, .nlits = nlits }, why, sizeof why);
    CHECK(p != NULL, "refused: %s", why);
    if (!p)
        exit(1);
    return p;
}

static const float full[3][1][4] = { { { -1, -1, 0, 1 } }, { { 3, -1, 0, 1 } }, { { -1, 3, 0, 1 } } };
static const uam_gfx_draw_info full_draw = { .count = 3, .ninputs = 1, .inputs = &full[0][0][0] };

/* A w x h target of floats. */
static uam_gfx_state target(unsigned w, unsigned h)
{
    uam_gfx_state s;
    memset(&s, 0, sizeof s);
    s.ncolor = 1;
    s.color[0] = (uam_gfx_surface){ .addr = BASE, .w = (uint16_t)w, .h = (uint16_t)h, .pitch = w * 16,
                                    .format = UAM_GFX_RGBA32F, .endian = UAM_ACC_LE };
    s.viewport = (uam_gfx_viewport){ 0, 0, (float)w, (float)h, 0, 1 };
    return s;
}
static void pixel(const uam_gfx_state *s, unsigned x, unsigned y, float out[4])
{
    memcpy(out, ram + y * s->color[0].pitch + x * 16, 16);      /* the hosts are little-endian */
}

/* Unit 5's texture t, once: operation `op` at a, with TXD's differences dx and dy. */
#define UNIT 5
static uam_status last_status;
static uam_gfx_counts last_counts;
static void sample_op(const uam_gfx_texture *t, unsigned op, const float a[4], const float dx[4],
                      const float dy[4], float out[4])
{
    static uam_gfx_program *made[UAM_GFX_OP_COUNT][4];
    uam_gfx_program **p = &made[op][t->shape & 3];
    if (!*p) {
        uam_gfx_ins in = OP(MOV, TO_O(0, 15), .unit = UNIT, SRC(C(0)));
        in.op = (uint8_t)op;
        in.target = t->shape & 3;
        if (op == UAM_GFX_OP_TXD) {
            in.src[1] = (uam_gfx_src)C(1);
            in.src[2] = (uam_gfx_src)C(2);
        }
        *p = make(UAM_GFX_STAGE_FRAGMENT, &in, 1, NULL, 0);
    }
    float k[3][4] = { { 0 } };
    memcpy(k[0], a, sizeof k[0]);
    if (dx)
        memcpy(k[1], dx, sizeof k[1]);
    if (dy)
        memcpy(k[2], dy, sizeof k[2]);
    uam_gfx_state s = target(1, 1);
    s.tex[UNIT] = *t;
    memset(ram, 0xEE, 16);
    last_status = uam_gfx_draw(G, &s, NULL, *p, &(uam_gfx_consts){ .fragment = k[0], .nfragment = 3 },
                               &full_draw, &last_counts);
    pixel(&s, 0, 0, out);
}
/* At (s, t, r) and level of detail lod. */
static void sample(const uam_gfx_texture *x, float s, float t, float r, float lod, float out[4])
{
    sample_op(x, UAM_GFX_OP_TXL, (const float[4]){ s, t, r, lod }, NULL, NULL, out);
    CHECK(last_status == UAM_OK, "sample: %s", uam_status_str(last_status));
}
static float sample_r(const uam_gfx_texture *x, float s, float t, float lod)
{
    float out[4];
    sample(x, s, t, 0, lod, out);
    return out[0];
}

#define IS(got, x, y, z, w) CHECK(bits((got)[0]) == bits(x) && bits((got)[1]) == bits(y) &&       \
        bits((got)[2]) == bits(z) && bits((got)[3]) == bits(w), "%.9g %.9g %.9g %.9g, want "      \
        "%.9g %.9g %.9g %.9g", (double)(got)[0], (double)(got)[1], (double)(got)[2],              \
        (double)(got)[3], (double)(x), (double)(y), (double)(z), (double)(w))

static uam_gfx_texture texture(unsigned format, unsigned w, unsigned h)
{
    return (uam_gfx_texture){ .addr = TEX, .pitch = (uint32_t)(w * uam_gfx_format_size(format)),
        .w = (uint16_t)w, .h = (uint16_t)h, .format = (uint8_t)format, .endian = UAM_ACC_LE,
        .shape = UAM_GFX_TEX_2D };
}

/* ---- formats --------------------------------------------------------------------------------- */

#define NAN_ flt(0x7FC00000)

static void test_formats(void)
{
    where = "formats";
    const struct { uint8_t format, size, word, n; uint32_t w[4]; float want[4]; } cases[] = {
        /* words with a different value in every field */
        { UAM_GFX_A8R8G8B8, 4, 4, 1, { 0x80FF4001 }, { 1, 64 / 255.0f, 1 / 255.0f, 128 / 255.0f } },
        { UAM_GFX_A8B8G8R8, 4, 4, 1, { 0x80FF4001 }, { 1 / 255.0f, 64 / 255.0f, 1, 128 / 255.0f } },
        { UAM_GFX_R8G8B8A8, 4, 4, 1, { 0x80FF4001 }, { 128 / 255.0f, 1, 64 / 255.0f, 1 / 255.0f } },
        { UAM_GFX_B8G8R8A8, 4, 4, 1, { 0x80FF4001 }, { 64 / 255.0f, 1, 128 / 255.0f, 1 / 255.0f } },
        /* 10001 100001 00011 */
        { UAM_GFX_R5G6B5, 2, 2, 1, { 0x8C23 }, { 17 / 31.0f, 33 / 63.0f, 3 / 31.0f, 1 } },
        { UAM_GFX_R5G6B5, 2, 2, 1, { 0xFFFF }, { 1, 1, 1, 1 } },
        /* 1 00011 00001 11111, and with A 0 */
        { UAM_GFX_A1R5G5B5, 2, 2, 1, { 0x8C3F }, { 3 / 31.0f, 1 / 31.0f, 1, 1 } },
        { UAM_GFX_A1R5G5B5, 2, 2, 1, { 0x0C3F }, { 3 / 31.0f, 1 / 31.0f, 1, 0 } },
        /* 10001 10000 10111 1 */
        { UAM_GFX_R5G5B5A1, 2, 2, 1, { 0x8C2F }, { 17 / 31.0f, 16 / 31.0f, 23 / 31.0f, 1 } },
        { UAM_GFX_R5G5B5A1, 2, 2, 1, { 0xFFFE }, { 1, 1, 1, 0 } },
        { UAM_GFX_A4R4G4B4, 2, 2, 1, { 0x3F71 }, { 1, 7 / 15.0f, 1 / 15.0f, 3 / 15.0f } },
        { UAM_GFX_L8, 1, 1, 1, { 0x33 }, { 0.2f, 0.2f, 0.2f, 1 } },
        { UAM_GFX_A8, 1, 1, 1, { 0x33 }, { 0, 0, 0, 0.2f } },
        { UAM_GFX_A8L8, 2, 2, 1, { 0x33FF }, { 1, 1, 1, 0.2f } },
        { UAM_GFX_L16, 2, 2, 1, { 0x3333 }, { 0.2f, 0.2f, 0.2f, 1 } },
        { UAM_GFX_R8, 1, 1, 1, { 0x66 }, { 0.4f, 0, 0, 1 } },
        { UAM_GFX_G8R8, 2, 2, 1, { 0x3366 }, { 0.4f, 0.2f, 0, 1 } },
        { UAM_GFX_G16R16, 4, 4, 1, { 0x0001FFFF }, { 1, 1 / 65535.0f, 0, 1 } },
        { UAM_GFX_R16F, 2, 2, 1, { 0xC000 }, { -2, 0, 0, 1 } },
        { UAM_GFX_RG16F, 4, 2, 2, { 0x3C01, 0x7BFF }, { 0x1.004p0f, 65504, 0, 1 } },
        { UAM_GFX_RGBA16F, 8, 2, 4, { 0x0001, 0x8000, 0xFC00, 0x7D01 }, { 0x1p-24f, -0.0f, -INFINITY, NAN_ } },
        { UAM_GFX_R32F, 4, 4, 1, { 0x3EAAAAAB }, { 0x1.555556p-2f, 0, 0, 1 } },
        { UAM_GFX_RGBA32F, 16, 4, 4, { 1, 0x7F7FFFFF, 0xFF800001, 0x80000000 },
          { 0x1p-149f, 0x1.fffffep127f, NAN_, -0.0f } },
    };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(cases); i++)
        for (unsigned be = 0; be < 2; be++) {
            const uint8_t f = cases[i].format;
            CHECK(uam_gfx_format_size(f) == cases[i].size, "format %u: size", f);
            /* texel (1, 1) of 3 x 2 with a gap after each row; the rest is another value */
            uam_gfx_texture t = texture(f, 3, 2);
            t.pitch += 5;
            t.endian = be ? UAM_ACC_BE : UAM_ACC_LE;
            memset(ram + (TEX - BASE), 0x5A, 256);
            for (unsigned c = 0; c < cases[i].n; c++)
                put(TEX + t.pitch + cases[i].size + c * cases[i].word, cases[i].w[c], cases[i].word, t.endian);
            float out[4];
            const float *w = cases[i].want;
            sample(&t, 0.5f, 0.75f, 0, 0, out);
            IS(out, w[0], w[1], w[2], w[3]);
            /* a filter in the middle of the texel gives the same bits */
            t.mag = UAM_GFX_FILTER_LINEAR;
            sample(&t, 0.5f, 0.75f, 0, 0, out);
            IS(out, w[0], w[1], w[2], w[3]);
            sample(&t, 0.1f, 0.1f, 0, 0, out);
            CHECK(out[0] != w[0] || out[3] != w[3], "format %u: another texel", f);
        }
    /* every value of the small fields, as n / max */
    uam_gfx_texture t = texture(UAM_GFX_L16, 256, 256);
    for (unsigned i = 0; i < 65536; i++)
        put(TEX + 2 * i, i, 2, UAM_ACC_LE);
    for (unsigned i = 0; i < 65536; i += i < 300 ? 1 : 97) {
        const float got = sample_r(&t, ((float)(i % 256) + 0.5f) / 256, ((float)(i / 256) + 0.5f) / 256, 0);
        CHECK(bits(got) == bits((float)i / 65535.0f), "L16 %u: %.9g", i, (double)got);
    }

    /* the remap */
    float out[4];
    t = texture(UAM_GFX_A8R8G8B8, 1, 1);
    put(TEX, 0x33FF0066, 4, UAM_ACC_LE);
    sample(&t, 0, 0, 0, 0, out);
    IS(out, 1.0f, 0.0f, 0.4f, 0.2f);
    memcpy(t.remap, (const uint8_t[]){ UAM_GFX_REMAP_B, UAM_GFX_REMAP_A, UAM_GFX_REMAP_R, UAM_GFX_REMAP_G }, 4);
    sample(&t, 0, 0, 0, 0, out);
    IS(out, 0.4f, 0.2f, 1.0f, 0.0f);
    memcpy(t.remap, (const uint8_t[]){ UAM_GFX_REMAP_ONE, UAM_GFX_REMAP_SAME, UAM_GFX_REMAP_A, UAM_GFX_REMAP_ZERO }, 4);
    sample(&t, 0, 0, 0, 0, out);
    IS(out, 1.0f, 0.0f, 0.2f, 0.0f);
}

/* ---- wrapping ------------------------------------------------------------------------------------ */

static void test_wrap(void)
{
    where = "wrap";
    /* four texels 0 1 2 3; B is the border. Texels -9 to 12. */
    static const char *const want[4] = {
        [UAM_GFX_WRAP_REPEAT] = "3012301230123012301230",
        [UAM_GFX_WRAP_MIRROR] = "0012332100123321001233",
        [UAM_GFX_WRAP_CLAMP]  = "0000000000123333333333",
        [UAM_GFX_WRAP_BORDER] = "BBBBBBBBB0123BBBBBBBBB",
    };
    uam_gfx_texture t = texture(UAM_GFX_L8, 4, 1), v = texture(UAM_GFX_L8, 1, 4);
    v.pitch = 1;
    ok_lo = TEX;
    ok_hi = TEX + 4;
    for (unsigned i = 0; i < 4; i++)
        put(TEX + i, 51 * i, 1, UAM_ACC_LE);
    t.border[0] = v.border[0] = 0.8f;
    for (unsigned mode = 0; mode < 4; mode++) {
        t.wrap_s = v.wrap_t = (uint8_t)mode;
        t.wrap_t = v.wrap_s = (uint8_t)below(3);
        for (int i = -9; i < 13; i++) {
            const char c = want[mode][i + 9], d = i < 12 ? want[mode][i + 10] : 0;
            const unsigned a = c == 'B' ? 4 : (unsigned)(c - '0'), b = d == 'B' ? 4 : (unsigned)(d - '0');
            const float mid = ((float)i + 0.5f) / 4, lo = (float)i / 4, hi = ((float)i + 1) / 4;
            t.mag = v.mag = UAM_GFX_FILTER_NEAREST;
            /* a texel's lower edge is its own, its upper one the next's; both axes */
            CHECK(sample_r(&t, mid, 0.5f, 0) == (float)(51 * a) / 255, "mode %u, middle of %d: %g", mode, i,
                  (double)sample_r(&t, mid, 0.5f, 0));
            CHECK(sample_r(&v, 0.5f, mid, 0) == (float)(51 * a) / 255, "mode %u, t, middle of %d", mode, i);
            CHECK(sample_r(&t, lo, 0.5f, 0) == (float)(51 * a) / 255, "mode %u, lower edge of %d: %g", mode, i,
                  (double)sample_r(&t, lo, 0.5f, 0));
            CHECK(sample_r(&t, hi - 0x1p-20f, 0.5f, 0) == (float)(51 * a) / 255, "mode %u, below the upper edge of %d: %g",
                  mode, i, (double)sample_r(&t, hi - 0x1p-20f, 0.5f, 0));
            if (!d)
                continue;
            /* on the upper edge the filter takes half of each side; a quarter on, a quarter less */
            t.mag = v.mag = UAM_GFX_FILTER_LINEAR;
            CHECK(sample_r(&t, hi, 0.5f, 0) == (float)(51 * (a + b)) / 510, "mode %u, filter at %d: %g", mode, i,
                  (double)sample_r(&t, hi, 0.5f, 0));
            CHECK(sample_r(&v, 0.5f, hi + 0.0625f, 0) == (float)(51 * (a + 3 * b)) / 1020, "mode %u, t, filter at %d: %g",
                  mode, i, (double)sample_r(&v, 0.5f, hi + 0.0625f, 0));
        }
        /* values that are no place: far away, and none. 2^24 + 2 is a whole number of turns */
        t.mag = UAM_GFX_FILTER_NEAREST;
        const float first = 0, last = 0.6f, edge = 0.8f;
        const float low = mode == UAM_GFX_WRAP_BORDER ? edge : first;
        const float high = mode == UAM_GFX_WRAP_BORDER ? edge : mode == UAM_GFX_WRAP_CLAMP ? last : first;
        CHECK(sample_r(&t, 0x1p24f + 2, 0.5f, 0) == high, "mode %u: far right", mode);
        CHECK(sample_r(&t, -0x1p24f - 2, 0.5f, 0) == low, "mode %u: far left", mode);
        CHECK(sample_r(&t, 0x1.fffffep127f, 0.5f, 0) == high, "mode %u: largest", mode);
        CHECK(sample_r(&t, INFINITY, 0.5f, 0) == high, "mode %u: inf", mode);
        CHECK(sample_r(&t, -INFINITY, 0.5f, 0) == low, "mode %u: -inf", mode);
        CHECK(sample_r(&t, NAN_, 0.5f, 0) == 0, "mode %u: NaN", mode);
        CHECK(sample_r(&t, -0x1p-149f, 0.5f, 0) == (mode == UAM_GFX_WRAP_REPEAT ? last : low), "mode %u: just below 0", mode);
        /* a turn is taken off before the size comes in: a fraction far out is still right */
        if (mode == UAM_GFX_WRAP_REPEAT)
            CHECK(sample_r(&t, 4194304.5f, 0.5f, 0) == 0.4f, "2^22 + 1/2");
        if (mode == UAM_GFX_WRAP_MIRROR)
            CHECK(sample_r(&t, 4194305.5f, 0.5f, 0) == 0.2f, "2^22 + 1 + 1/2, going back");
    }
    /* sizes that are no power of two */
    t = texture(UAM_GFX_L8, 3, 1);
    CHECK(sample_r(&t, -0.5f, 0, 0) == 0.2f && sample_r(&t, 5 / 3.0f + 0.1f, 0, 0) == 0.4f, "three texels");
    t.wrap_s = UAM_GFX_WRAP_MIRROR;
    CHECK(sample_r(&t, 1.1f, 0, 0) == 0.4f && sample_r(&t, 1.9f, 0, 0) == 0.0f, "three, mirrored");
    /* one texel: its own neighbour */
    t = texture(UAM_GFX_L8, 1, 1);
    t.mag = UAM_GFX_FILTER_LINEAR;
    put(TEX, 77, 1, UAM_ACC_LE);
    for (unsigned mode = 0; mode < 3; mode++) {
        t.wrap_s = t.wrap_t = (uint8_t)mode;
        CHECK(sample_r(&t, 0.123f, -7.77f, 0) == 77 / 255.0f, "one texel, mode %u", mode);
    }

    /* the border's colour is rounded to the format; what the format lacks stays 0, 0, 0, 1 */
    float out[4];
    t = texture(UAM_GFX_R5G6B5, 1, 1);
    t.wrap_s = UAM_GFX_WRAP_BORDER;
    memcpy(t.border, (const float[4]){ 0.5f, 0.5f, 7, 0.25f }, sizeof t.border);
    sample(&t, 1, 0, 0, 0, out);
    IS(out, 16 / 31.0f, 32 / 63.0f, 1.0f, 1.0f);
    t.format = UAM_GFX_A8;
    sample(&t, 1, 0, 0, 0, out);
    IS(out, 0.0f, 0.0f, 0.0f, 64 / 255.0f);
    t.border[3] = NAN_;
    sample(&t, 1, 0, 0, 0, out);
    IS(out, 0.0f, 0.0f, 0.0f, 0.0f);
    t.format = UAM_GFX_RG16F;
    t.pitch = 4;
    t.border[1] = flt(0xFFC12345);
    sample(&t, 1, 0, 0, 0, out);
    IS(out, 0.5f, NAN_, 0.0f, 1.0f);
    ok_lo = BASE;
    ok_hi = BASE + sizeof ram;
}

/* ---- filters -------------------------------------------------------------------------------------- */

static void test_filter(void)
{
    where = "filters";
    /* 10 20
     * 40 80 */
    uam_gfx_texture t = texture(UAM_GFX_L8, 2, 2);
    t.wrap_s = t.wrap_t = UAM_GFX_WRAP_CLAMP;
    t.mag = UAM_GFX_FILTER_LINEAR;
    const uint8_t four[4] = { 10, 20, 40, 80 };
    memcpy(ram + (TEX - BASE), four, 4);
    /* place in texels; the sum in 1/65536 */
    const struct { float u, v; uint32_t sum; } cases[] = {
        { 0.5f, 0.5f, 10u << 16 }, { 1.5f, 1.5f, 80u << 16 }, { 1.5f, 0.5f, 20u << 16 },
        { 1.0f, 1.0f, (10 + 20 + 40 + 80) << 14 },
        /* 3/4 to the right, half way down: (10 + 3 * 20 + 40 + 3 * 80) / 8 */
        { 1.25f, 1.0f, 350u << 13 },
        /* weights 1/256 and 255/256 */
        { 0.5f + 1 / 256.0f, 0.5f, 255 * 256 * 10 + 256 * 20 },
        { 0.5f, 0.5f + 255 / 256.0f, 256 * 10 + 255 * 256 * 40 },
        { 0.5f + 1 / 256.0f, 0.5f + 1 / 256.0f, 255 * 255 * 10 + 255 * 20 + 255 * 40 + 80 },
        /* the weight goes to the nearest 1/256, a tie up */
        { 0.5f + 1 / 512.0f, 0.5f, 255 * 256 * 10 + 256 * 20 },
        { 0.5f + 0.99f / 512, 0.5f, 10u << 16 },
        { 1.5f - 0.99f / 512, 0.5f, 20u << 16 },
        { 1.5f - 1.01f / 512, 0.5f, 256 * 10 + 255 * 256 * 20 },
        /* past the middle of the last texel there is only that one */
        { 1.75f, 5.0f, 80u << 16 }, { 0.0f, 0.25f, 10u << 16 },
    };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(cases); i++) {
        const float got = sample_r(&t, cases[i].u / 2, cases[i].v / 2, 0);
        const float want = (float)((double)cases[i].sum / (255.0 * 65536));
        CHECK(bits(got) == bits(want), "case %u: %.9g, want %.9g", i, (double)got, (double)want);
    }
    /* equal texels give that texel, whatever the weights */
    t = texture(UAM_GFX_A8R8G8B8, 4, 4);
    t.mag = UAM_GFX_FILTER_LINEAR;
    for (unsigned v = 0; v < 256; v++) {
        for (unsigned i = 0; i < 16; i++)
            put(TEX + 4 * i, v * 0x01010101u, 4, UAM_ACC_LE);
        float out[4];
        const float x = (float)below(4096) / 1024, y = (float)below(4096) / 1024;
        sample(&t, x, y, 0, 0, out);
        const float w = (float)v / 255;
        IS(out, w, w, w, w);
    }
    /* floats: a texel of weight 0 is not in the sum; one of any other is */
    t = texture(UAM_GFX_R32F, 2, 1);
    t.wrap_s = UAM_GFX_WRAP_CLAMP;
    t.mag = UAM_GFX_FILTER_LINEAR;
    put(TEX, bits(3.0f), 4, UAM_ACC_LE);
    put(TEX + 4, bits(INFINITY), 4, UAM_ACC_LE);
    CHECK(sample_r(&t, 0.25f, 0, 0) == 3 && sample_r(&t, 0.26f, 0, 0) == INFINITY, "beside an infinity");
    put(TEX + 4, 0xFFC12345, 4, UAM_ACC_LE);
    CHECK(sample_r(&t, 0.25f, 0, 0) == 3 && bits(sample_r(&t, 0.5f, 0, 0)) == 0x7FC00000, "beside a NaN");
    put(TEX + 4, bits(-5.0f), 4, UAM_ACC_LE);
    CHECK(sample_r(&t, 0.5f, 0, 0) == -1 && sample_r(&t, 0.375f, 0, 0) == 1, "floats mixed");
    /* and its place is not read */
    ok_lo = TEX;
    ok_hi = TEX + 8;
    bad_lo = TEX + 4;
    bad_hi = TEX + 8;
    CHECK(sample_r(&t, 0.25f, 0, 0) == 3, "beside a texel that cannot be read");
    bad_lo = bad_hi = 0;
    ok_lo = BASE;
    ok_hi = BASE + sizeof ram;
}

/* ---- levels ------------------------------------------------------------------------------------------ */

/* A w x h texture whose level n is n everywhere: filtered between levels it gives the level of
 * detail itself. */
static uam_gfx_texture ladder(unsigned shape, unsigned w, unsigned h)
{
    uam_gfx_texture t = texture(UAM_GFX_R32F, w, h);
    t.shape = (uint8_t)shape;
    t.pitch = w * 4 + 12;
    t.levels = 99;
    t.mip = UAM_GFX_MIP_LINEAR;
    uint64_t at = TEX;
    for (unsigned n = 0;; n++) {
        const unsigned lw = w >> n ? w >> n : 1, lh = h >> n ? h >> n : 1;
        for (unsigned y = 0; y < lh; y++, at += t.pitch) {
            for (unsigned x = 0; x < t.pitch; x++)
                ram[at - BASE + x] = 0xEE;
            for (unsigned x = 0; x < lw; x++)
                put(at + 4 * x, bits((float)n), 4, UAM_ACC_LE);
        }
        if (lw == 1 && lh == 1)
            break;
    }
    if (shape == UAM_GFX_TEX_CUBE) {
        t.face_pitch = (uint32_t)(at - TEX);
        for (unsigned f = 1; f < 6; f++)
            memcpy(ram + (TEX - BASE) + f * t.face_pitch, ram + (TEX - BASE), t.face_pitch);
    }
    return t;
}

static void test_levels(void)
{
    where = "levels";
    uam_gfx_texture t = ladder(UAM_GFX_TEX_2D, 32, 8);     /* 32x8 16x4 8x2 4x1 2x1 1x1: levels 0 to 5 */
    const struct { float lod, none, nearest, linear; } cases[] = {
        { -70, 0, 0, 0 }, { -0.5f, 0, 0, 0 }, { 0, 0, 0, 0 }, { 0.25f, 0, 0, 0.25f },
        /* to nearest, a tie up, in 1/256 */
        { 127 / 256.0f, 0, 0, 127 / 256.0f }, { 0.5f, 0, 1, 0.5f }, { 1, 0, 1, 1 }, { 1.4960937f, 0, 1, 1.49609375f },
        { 1.5f, 0, 2, 1.5f }, { 1 / 512.0f, 0, 0, 1 / 256.0f }, { 0.9f / 512, 0, 0, 0 }, { 2 + 1 / 3.0f, 0, 2, 2 + 85 / 256.0f },
        { 4.75f, 0, 5, 4.75f }, { 5, 0, 5, 5 }, { 5.5f, 0, 5, 5 }, { 1e30f, 0, 5, 5 }, { INFINITY, 0, 5, 5 }, { NAN_, 0, 0, 0 },
    };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(cases); i++)
        for (unsigned f = 0; f < 2; f++) {
            t.min = t.mag = (uint8_t)f;
            t.mip = UAM_GFX_MIP_NONE;
            const float a = sample_r(&t, 0.3f, 0.7f, cases[i].lod);
            t.mip = UAM_GFX_MIP_NEAREST;
            const float b = sample_r(&t, 0.3f, 0.7f, cases[i].lod);
            t.mip = UAM_GFX_MIP_LINEAR;
            const float c = sample_r(&t, 0.3f, 0.7f, cases[i].lod);
            CHECK(a == cases[i].none && b == cases[i].nearest && c == cases[i].linear, "lod %g: %g %g %g",
                  (double)cases[i].lod, (double)a, (double)b, (double)c);
        }
    /* fewer levels; one, and none said */
    t.levels = 3;
    CHECK(sample_r(&t, 0, 0, 1.75f) == 1.75f && sample_r(&t, 0, 0, 2.5f) == 2 && sample_r(&t, 0, 0, 9) == 2, "three levels");
    t.levels = 1;
    CHECK(sample_r(&t, 0, 0, 9) == 0, "one level");
    t.levels = 0;
    CHECK(sample_r(&t, 0, 0, 9) == 0, "no number is one level");
    t.levels = 255;
    /* bias, then the limits, the lower first */
    t.lod_bias = 0.75f;
    CHECK(sample_r(&t, 0, 0, 1) == 1.75f && sample_r(&t, 0, 0, -0.5f) == 0.25f, "bias");
    t.lod_bias = NAN_;
    CHECK(sample_r(&t, 0, 0, 1) == 1, "a bias that is no number");
    t.lod_bias = 0;
    t.lod_min = 1.25f;
    t.lod_max = 2.5f;
    CHECK(sample_r(&t, 0, 0, 0) == 0 && sample_r(&t, 0, 0, 4) == 4, "limits that are off");
    t.lod_clamp = 1;
    CHECK(sample_r(&t, 0, 0, 0) == 1.25f && sample_r(&t, 0, 0, 2) == 2 && sample_r(&t, 0, 0, 4) == 2.5f, "limits");
    t.lod_bias = -3;
    CHECK(sample_r(&t, 0, 0, 5) == 2, "bias before the limits");
    t.lod_bias = 0;
    t.lod_min = 3;
    CHECK(sample_r(&t, 0, 0, 0) == 2.5f && sample_r(&t, 0, 0, 5) == 2.5f, "limits the wrong way round");
    t.lod_max = 0;
    CHECK(sample_r(&t, 0, 0, 5) == 0, "a limit of 0");

    /* which filter: mag up to 0, min above; each level's own texels take part.
     * Level 0 is 0 4, level 1 is 9. */
    t = texture(UAM_GFX_R32F, 2, 1);
    t.wrap_s = UAM_GFX_WRAP_CLAMP;
    t.levels = 2;
    put(TEX, bits(0.0f), 4, UAM_ACC_LE);
    put(TEX + 4, bits(4.0f), 4, UAM_ACC_LE);
    put(TEX + 8, bits(9.0f), 4, UAM_ACC_LE);
    t.mag = UAM_GFX_FILTER_LINEAR;
    CHECK(sample_r(&t, 0.5f, 0, 0) == 2 && sample_r(&t, 0.5f, 0, 1 / 256.0f) == 4 && sample_r(&t, 0.5f, 0, -1) == 2 &&
          sample_r(&t, 0.5f, 0, 9) == 4, "mag linear, min nearest");
    t.mag = UAM_GFX_FILTER_NEAREST;
    t.min = UAM_GFX_FILTER_LINEAR;
    CHECK(sample_r(&t, 0.5f, 0, 0) == 4 && sample_r(&t, 0.5f, 0, 1 / 256.0f) == 2, "mag nearest, min linear");
    t.mip = UAM_GFX_MIP_LINEAR;
    /* 1/4 of the way: 3/4 * 2 + 1/4 * 9 */
    CHECK(sample_r(&t, 0.5f, 0, 0.25f) == 3.75f, "both levels filtered: %g", (double)sample_r(&t, 0.5f, 0, 0.25f));
    t.lod_clamp = 1;
    t.lod_max = 0;
    CHECK(sample_r(&t, 0.5f, 0, 7) == 4, "limited to 0 is not above 0");

    /* where the levels are: 5 x 3 is 2 x 1 and 1 x 1 after it, each row a pitch on */
    t = texture(UAM_GFX_L8, 5, 3);
    t.pitch = 7;
    t.levels = 3;
    t.mip = UAM_GFX_MIP_NEAREST;
    for (unsigned i = 0; i < 35; i++)
        put(TEX + i, i, 1, UAM_ACC_LE);
    CHECK(sample_r(&t, 0.99f, 0.99f, 0) == 18 / 255.0f && sample_r(&t, 0.1f, 0.9f, 1) == 21 / 255.0f &&
          sample_r(&t, 0.9f, 0.1f, 1) == 22 / 255.0f && sample_r(&t, 0.9f, 0.9f, 2) == 28 / 255.0f, "places of the levels");
}

/* ---- the level from differences -------------------------------------------------------------------------- */

/* The level of detail in 1/256 for a step of (x, y) texels, as docs/gfx.md has it. */
static float lod_want(double x, double y)
{
    return (float)(floor(log2(x * x + y * y) * 0.5 * 256 + 0.5) / 256);
}

static void test_lod(void)
{
    where = "level of detail";
    uam_gfx_texture t = ladder(UAM_GFX_TEX_2D, 64, 16);
    float out[4];
    /* TXD: steps in texels, across and down */
    const struct { float ux, vx, uy, vy, want; } cases[] = {
        { 0, 0, 0, 0, 0 }, { 1, 0, 0, 1, 0 }, { 0.5f, 0, 0, 0.99f, 0 }, { 2, 0, 0, 0, 1 }, { 0, 2, 0, 0, 1 },
        { 0, 0, 2, 0, 1 }, { 0, 0, 0, -2, 1 }, { 4, 0, 0, 2, 2 }, { 1, 0, 0, 8, 3 }, { 1, 1, 0, 0, 0.5f },
        { 2, -2, 1, 0, 1.5f }, { 16, 16, 0, 0, 4.5f }, { 1000, 0, 0, 0, 6 },
        /* 2^(1/512) and less: 1/256 or 0 */
        { 1.0014f, 0, 0, 0, 1 / 256.0f }, { 1.0013f, 0, 0, 0, 0 },
        { INFINITY, 0, 0, 0, 6 }, { NAN_, 0, 2, 0, 1 }, { 2, 0, NAN_, 0, 1 }, { NAN_, 0, NAN_, 0, 0 },
        { 1e-30f, 0, 0, 0, 0 }, { 1e30f, 0, 0, 0, 6 },
    };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(cases); i++) {
        const float dx[4] = { cases[i].ux / 64, cases[i].vx / 16 }, dy[4] = { cases[i].uy / 64, cases[i].vy / 16 };
        sample_op(&t, UAM_GFX_OP_TXD, (const float[4]){ 0.4f, 0.4f }, dx, dy, out);
        CHECK(out[0] == cases[i].want, "case %u: %g, want %g", i, (double)out[0], (double)cases[i].want);
    }
    for (unsigned i = 0; i < 4000; i++) {
        const float a = (float)(1 + below(4000)) / 128, b = (float)below(4000) / 128;
        const float step[4] = { a / 64, b / 16 }, small[4] = { 0.25f / 64, 0 };
        sample_op(&t, UAM_GFX_OP_TXD, (const float[4]){ 0.4f, 0.4f }, i & 1 ? step : small, i & 1 ? small : step, out);
        float want = lod_want((double)a, (double)b);
        want = want > 0 ? want < 6 ? want : 6 : 0;
        CHECK(fabsf(out[0] - want) <= 1 / 256.0f, "step %g %g: %g, want %g", (double)a, (double)b, (double)out[0], (double)want);
    }

    /* TEX, TXB, TXP: coordinates from the pixel's place, kx texels a pixel across and ky down.
     * c0: the step in the image, c1: what is added, c2: w */
    const uam_gfx_ins code[] = {
        OP(MAD, TO_T(0, 7), SRC(I(UAM_GFX_IN_WINDOW), C(0), C(1))),
        OP(MOV, TO_T(0, 8), SRC(CX(2, 0))),
        OP(TEX, TO_O(0, 15), .unit = UNIT, .target = UAM_GFX_TEX_2D, SRC(T(0))),
    };
    for (unsigned op = 0; op < 3; op++) {
        uam_gfx_ins ins[UAM_ARRAY_LEN(code)];
        memcpy(ins, code, sizeof ins);
        ins[2].op = op == 0 ? UAM_GFX_OP_TEX : op == 1 ? UAM_GFX_OP_TXB : UAM_GFX_OP_TXP;
        uam_gfx_program *p = make(UAM_GFX_STAGE_FRAGMENT, ins, 3, NULL, 0);
        const struct { float kx, ky, w, want[3]; } steps[] = {
            { 1, 1, 0.5f, { 0, 0.5f, 1 } }, { 2, 1, 0.5f, { 1, 1.5f, 2 } }, { 1, 4, -1, { 2, 1, 2 } },
            { 0.5f, 0.25f, 0.25f, { 0, 0, 1 } }, { 0.5f, 0.25f, 4, { 0, 3, 0 } }, { 3, 0, 1, { 406 / 256.0f, 662 / 256.0f, 406 / 256.0f } },
        };
        for (unsigned i = 0; i < UAM_ARRAY_LEN(steps); i++) {
            const float k[3][4] = { { steps[i].kx / 64, steps[i].ky / 16 }, { -3, 5 }, { steps[i].w } };
            uam_gfx_state s = target(6, 6);
            s.tex[UNIT] = t;
            CHECK(uam_gfx_draw(G, &s, NULL, p, &(uam_gfx_consts){ .fragment = k[0], .nfragment = 3 }, &full_draw, NULL) == UAM_OK, "draw");
            for (unsigned q = 0; q < 36; q++) {
                pixel(&s, q % 6, q / 6, out);
                CHECK(out[0] == steps[i].want[op], "op %u, steps %u, pixel %u: %g, want %g", op, i, q, (double)out[0],
                      (double)steps[i].want[op]);
            }
        }
        uam_gfx_program_destroy(p);
    }

    /* each row and column of a block has its own difference: s = x * y / 4 and more */
    const uam_gfx_ins bend[] = {
        OP(MOV, TO_T(0, 4), SRC(L(0))),
        OP(MUL, TO_T(0, 1), SRC({ .file = UAM_GFX_FILE_INPUT, .index = 16, .swz = 0 },
                                { .file = UAM_GFX_FILE_INPUT, .index = 16, .swz = UAM_GFX_SWZ(1, 1, 1, 1) })),
        OP(MUL, TO_T(0, 1), SRC(T(0), CX(0, 0))),
        OP(TEX, TO_O(0, 15), .unit = UNIT, .target = UAM_GFX_TEX_2D, SRC(T(0))),
    };
    const float zeros[4] = { 0 };
    uam_gfx_program *p = make(UAM_GFX_STAGE_FRAGMENT, bend, UAM_ARRAY_LEN(bend), zeros, 1);
    uam_gfx_state s = target(8, 8);
    s.tex[UNIT] = t;
    const float k[4] = { 1 / 64.0f };       /* texels: x * y */
    CHECK(uam_gfx_draw(G, &s, NULL, p, &(uam_gfx_consts){ .fragment = k, .nfragment = 1 }, &full_draw, NULL) == UAM_OK, "draw");
    for (unsigned y = 0; y < 8; y++)
        for (unsigned x = 0; x < 8; x++) {
            const double across = y + 0.5, down = x + 0.5, most = across > down ? across : down;
            const float want = most > 1 ? lod_want(most, 0) : 0;
            pixel(&s, x, y, out);
            CHECK(out[0] == want, "bend at %u %u: %g, want %g", x, y, (double)out[0], (double)want);
        }
    uam_gfx_program_destroy(p);

    /* 1D: the second coordinate does not count */
    t = ladder(UAM_GFX_TEX_1D, 32, 1);
    sample_op(&t, UAM_GFX_OP_TXD, (const float[4]){ 0.4f, NAN_ }, (const float[4]){ 4 / 32.0f, NAN_ },
              (const float[4]){ 0, 1000 }, out);
    CHECK(out[0] == 2, "1D: %g", (double)out[0]);
}

/* ---- cubes ------------------------------------------------------------------------------------------------- */

/* Each face: the direction of its corner s = t = 0, and how far s and t from 0 to 1 go. */
static const struct { float corner[3], s[3], t[3]; } faces[6] = {
    { {  1,  1,  1 }, { 0, 0, -2 }, { 0, -2, 0 } }, { { -1,  1, -1 }, { 0, 0, 2 }, { 0, -2, 0 } },
    { { -1,  1, -1 }, { 2, 0, 0 }, { 0, 0, 2 } },   { { -1, -1,  1 }, { 2, 0, 0 }, { 0, 0, -2 } },
    { { -1,  1,  1 }, { 2, 0, 0 }, { 0, -2, 0 } },  { {  1,  1, -1 }, { -2, 0, 0 }, { 0, -2, 0 } },
};
static void direction(unsigned f, float s, float t, float len, float d[4])
{
    for (unsigned i = 0; i < 3; i++)
        d[i] = (faces[f].corner[i] + s * faces[f].s[i] + t * faces[f].t[i]) * len;
    d[3] = 0;
}

static void test_cube(void)
{
    where = "cubes";
    /* 4 x 4 faces, texel (x, y) of face f is 40 f + 4 y + x; a gap between faces */
    uam_gfx_texture t = texture(UAM_GFX_L8, 4, 4);
    t.shape = UAM_GFX_TEX_CUBE;
    t.face_pitch = 21;
    t.wrap_s = t.wrap_t = UAM_GFX_WRAP_BORDER;      /* not looked at */
    t.border[0] = 1;
    for (unsigned i = 0; i < 6 * 16; i++)
        put(TEX + i / 16 * 21 + i % 16, i / 16 * 40 + i % 16, 1, UAM_ACC_LE);
    float d[4], out[4];
    for (unsigned f = 0; f < 6; f++)
        for (unsigned i = 0; i < 16; i++)
            for (unsigned k = 0; k < 3; k++) {
                static const float len[3] = { 1, 0x1p-20f, 777 };
                direction(f, ((float)(i % 4) + 0.5f) / 4, ((float)(i / 4) + 0.5f) / 4, len[k], d);
                t.mag = (uint8_t)(k & 1);
                sample_op(&t, UAM_GFX_OP_TXL, d, NULL, NULL, out);
                CHECK(out[0] == (float)(40 * f + i) / 255, "face %u, texel %u: %g", f, i, (double)(out[0] * 255));
            }
    /* a filter does not leave the face: along an edge, and in the corners' directions a tie
     * goes to x before y before z */
    t.mag = UAM_GFX_FILTER_LINEAR;
    direction(4, 0.999f, 0.5f, 1, d);
    sample_op(&t, UAM_GFX_OP_TXL, d, NULL, NULL, out);
    CHECK(out[0] == (float)(160 + 7 + 160 + 11) / 510, "at an edge: %g", (double)(out[0] * 255));
    t.mag = UAM_GFX_FILTER_NEAREST;
    const struct { float d[3]; unsigned want; } ties[] = {
        { { 1, 1, 1 }, 0 }, { { -1, 1, 1 }, 40 + 3 }, { { 0.5f, 1, 1 }, 80 + 15 }, { { 0.5f, 1, -1 }, 80 + 3 },
        { { 0.25f, -1, 1 }, 120 + 2 }, { { 0, 0, 0 }, 0 }, { { 0, 0, -1 }, 200 + 10 },
        { { NAN_, 1, 0 }, 80 + 8 }, { { 0, NAN_, 1 }, 160 + 2 },
    };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(ties); i++) {
        sample_op(&t, UAM_GFX_OP_TXL, (const float[4]){ ties[i].d[0], ties[i].d[1], ties[i].d[2], 0 }, NULL, NULL, out);
        CHECK(out[0] == (float)ties[i].want / 255, "direction %u: %g, want %u", i, (double)(out[0] * 255), ties[i].want);
    }

    /* the level: a step of a direction on a face 64 texels wide at distance 1 is 32 texels for 1 */
    t = ladder(UAM_GFX_TEX_CUBE, 64, 64);
    for (unsigned f = 0; f < 6; f++) {
        float dx[4] = { 0 }, dy[4] = { 0 };
        direction(f, 0.5f, 0.5f, 1, d);
        for (unsigned i = 0; i < 3; i++) {
            dx[i] = faces[f].s[i] / 16;     /* 4 texels */
            dy[i] = faces[f].t[i] / 8;      /* 8 texels */
        }
        sample_op(&t, UAM_GFX_OP_TXD, d, dx, dy, out);
        CHECK(out[0] == 3, "face %u: %g", f, (double)out[0]);
        /* towards the viewer: at the middle no step on the face; at its side, one */
        memset(dy, 0, sizeof dy);
        for (unsigned i = 0; i < 3; i++)
            dx[i] = d[i] / 8;
        sample_op(&t, UAM_GFX_OP_TXD, d, dx, dy, out);
        CHECK(out[0] == 0, "face %u, nearer: %g", f, (double)out[0]);
        direction(f, 0.75f, 0.5f, 1, d);    /* 16 texels from the middle: 1/8 of that is 2 */
        sample_op(&t, UAM_GFX_OP_TXD, d, dx, dy, out);
        CHECK(out[0] == 1, "face %u, nearer at the side: %g", f, (double)out[0]);
    }
    /* TEX across an edge between two faces: the step stays the small one it is.
     * The direction is (1, 0, z) with z from below 1 to above it, 1/64 a pixel: half a texel */
    const uam_gfx_ins code[] = {
        OP(MAD, TO_T(0, 7), SRC(I(UAM_GFX_IN_WINDOW), C(0), C(1))),
        OP(TEX, TO_O(0, 15), .unit = UNIT, .target = UAM_GFX_TEX_CUBE, SRC({ .file = UAM_GFX_FILE_TEMP, .index = 0,
                                                                    .swz = UAM_GFX_SWZ(2, 1, 0, 3) })),
    };
    uam_gfx_program *p = make(UAM_GFX_STAGE_FRAGMENT, code, 2, NULL, 0);
    uam_gfx_state s = target(8, 2);
    s.tex[UNIT] = t;
    const float k[2][4] = { { 1 / 64.0f }, { 1 - 4.5f / 64, 0, 1 } };
    CHECK(uam_gfx_draw(G, &s, NULL, p, &(uam_gfx_consts){ .fragment = k[0], .nfragment = 2 }, &full_draw, NULL) == UAM_OK, "draw");
    for (unsigned x = 0; x < 8; x++) {
        pixel(&s, x, 0, out);
        CHECK(out[0] == 0, "over an edge, pixel %u: %g", x, (double)out[0]);
    }
    uam_gfx_program_destroy(p);
}

/* ---- against another sampler --------------------------------------------------------------------------------- */

/* Coordinates are multiples of 1/256 texel here and levels of 1/256: everything is an integer
 * up to the last division. */
static int walk(int i, int n, unsigned mode)
{
    int step = 1, at = 0;       /* walk from 0 to i one texel at a time */
    if (mode == UAM_GFX_WRAP_CLAMP || mode == UAM_GFX_WRAP_BORDER)
        return i >= 0 && i < n ? i : mode == UAM_GFX_WRAP_BORDER ? -1 : i < 0 ? 0 : n - 1;
    if (i < 0) {                /* the texel before 0 */
        at = mode == UAM_GFX_WRAP_REPEAT ? n - 1 : 0;
        i = -1 - i;
        step = mode == UAM_GFX_WRAP_REPEAT ? -1 : 1;
    }
    while (i--) {
        at += step;
        if (at < 0 || at == n) {
            if (mode == UAM_GFX_WRAP_REPEAT) {
                at = at < 0 ? n - 1 : 0;
            } else {
                step = -step;
                at += step;
            }
        }
    }
    return at;
}
static int fdiv(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }

static void test_model(void)
{
    where = "another sampler";
    rng = 0xA4093822299F31D0u;
    for (unsigned round = 0; round < 60000; round++) {
        const unsigned lw = below(5), lh = below(5);
        uam_gfx_texture t = texture(UAM_GFX_A8R8G8B8, 1u << lw, 1u << lh);
        t.pitch += below(3);
        t.addr += below(64);
        t.endian = below(2) ? UAM_ACC_BE : UAM_ACC_LE;
        t.levels = (uint8_t)below(7);
        t.wrap_s = (uint8_t)below(4);
        t.wrap_t = (uint8_t)below(4);
        t.mag = (uint8_t)below(2);
        t.min = (uint8_t)below(2);
        t.mip = (uint8_t)below(3);
        uint32_t edge = 0;
        for (unsigned c = 0; c < 4; c++) {
            const unsigned v = below(256);
            t.border[c] = (float)v / 255;
            edge |= v << (c == 3 ? 24 : 16 - 8 * c);
        }
        if (round % 32 == 0)
            for (unsigned i = 0; i < 0x1000; i++)
                ram[TEX - BASE + i] = (uint8_t)rnd();
        /* 1/4096 of the image is at least 1/256 of a texel, and less for small images: take
         * steps that are whole at every size */
        const int s = (int)below(8 * 256) - 4 * 256, u = (int)below(8 * 256) - 4 * 256;
        const int lod = (int)below(7 * 256) - 256;
        const unsigned most = lw > lh ? lw : lh;
        const int last = t.levels < 2 ? 0 : t.levels - 1 < (int)most ? t.levels - 1 : (int)most;
        const bool linear = lod > 0 ? t.min : t.mag;
        int level = 0, next = 0;
        if (lod > 0 && t.mip == UAM_GFX_MIP_NEAREST)
            level = lod % 256 >= 128 ? lod / 256 + 1 : lod / 256;
        if (lod > 0 && t.mip == UAM_GFX_MIP_LINEAR) {
            level = lod / 256;
            next = lod % 256;
        }
        if (level >= last) {
            level = last;
            next = 0;
        }
        uint64_t sum[4] = { 0 };
        for (int l = level; l <= level + 1; l++) {
            const int share = l == level ? 256 - next : next;
            if (!share)
                continue;
            const int w = 1 << (lw > (unsigned)l ? lw - (unsigned)l : 0), h = 1 << (lh > (unsigned)l ? lh - (unsigned)l : 0);
            uint64_t base = t.addr;
            for (int i = 0; i < l; i++)
                base += (uint64_t)(1 << (lh > (unsigned)i ? lh - (unsigned)i : 0)) * t.pitch;
            /* each of the 256 x 256 points around the place, or the place itself */
            const int x = s * w, y = u * h;
            for (int j = 0; j < 2; j++)
                for (int i = 0; i < 2; i++) {
                    const int px = linear ? x - 128 : x, py = linear ? y - 128 : y;
                    const int fx = px - 256 * fdiv(px, 256), fy = py - 256 * fdiv(py, 256);
                    const int part = !linear ? (i | j ? 0 : 65536) : (i ? fx : 256 - fx) * (j ? fy : 256 - fy);
                    const int tx = walk(fdiv(px, 256) + i, w, t.wrap_s), ty = walk(fdiv(py, 256) + j, h, t.wrap_t);
                    uint32_t v = edge;
                    if (tx >= 0 && ty >= 0) {
                        const uint8_t *b = ram + (base - BASE) + (unsigned)ty * t.pitch + (unsigned)tx * 4;
                        v = t.endian == UAM_ACC_BE ? (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3]
                                                   : (uint32_t)b[3] << 24 | (uint32_t)b[2] << 16 | (uint32_t)b[1] << 8 | b[0];
                    }
                    for (unsigned c = 0; c < 4; c++)
                        sum[c] += (uint64_t)(v >> (c == 3 ? 24 : 16 - 8 * c) & 255) * (unsigned)part * (unsigned)share;
                }
        }
        float out[4];
        sample(&t, (float)s / 256, (float)u / 256, 0, (float)lod / 256, out);
        for (unsigned c = 0; c < 4; c++) {
            const float want = (float)sum[c] / (255 * 16777216.0f);
            CHECK(bits(out[c]) == bits(want), "round %u: %ux%u, %u levels, wrap %u %u, filter %u %u %u, at %d %d lod %d: component %u is "
                  "%.9g, want %.9g", round, t.w, t.h, t.levels, t.wrap_s, t.wrap_t, t.mag, t.min, t.mip, s, u, lod, c,
                  (double)out[c], (double)want);
        }
    }
}

/* ---- units, faults, refusals ------------------------------------------------------------------------------------ */

static void test_units(void)
{
    where = "units";
    /* sixteen units at once; one without a texture, or of another shape, is 0, 0, 0, 1 */
    uam_gfx_state s = target(2, 2);
    for (unsigned i = 0; i < 16; i++) {
        put(TEX + i, 16 * i + 1, 1, UAM_ACC_LE);
        s.tex[i] = texture(UAM_GFX_L8, 1, 1);
        s.tex[i].addr += i;
    }
    s.tex[3].format = 0;
    s.tex[7].shape = UAM_GFX_TEX_1D;
    for (unsigned i = 0; i < 16; i++) {
        uam_gfx_ins in = OP(TEX, TO_O(0, 15), .target = UAM_GFX_TEX_2D, SRC(I(UAM_GFX_IN_WINDOW)));
        in.unit = (uint8_t)i;
        uam_gfx_program *p = make(UAM_GFX_STAGE_FRAGMENT, &in, 1, NULL, 0);
        CHECK(uam_gfx_draw(G, &s, NULL, p, NULL, &full_draw, NULL) == UAM_OK, "draw");
        float out[4];
        pixel(&s, 1, 1, out);
        const float v = i == 3 || i == 7 ? 0 : (float)(16 * i + 1) / 255;
        IS(out, v, v, v, 1.0f);
        /* a run without a draw has no memory */
        float o[UAM_GFX_MAX_OUTPUTS][4];
        uam_gfx_program_run(p, NULL, NULL, 0, o);
        IS(o[0], 0.0f, 0.0f, 0.0f, 1.0f);
        uam_gfx_program_destroy(p);
    }
    /* the vertex stage has no units yet: its attribute 0 is 0, 0, 0, 1 */
    const uam_gfx_ins vs[] = { OP(MOV, TO_O(0, 15), SRC(I(0))),
                               OP(TXL, TO_O(1, 15), .target = UAM_GFX_TEX_2D, SRC(I(0))) };
    uam_gfx_program *vp = make(UAM_GFX_STAGE_VERTEX, vs, 2, NULL, 0);
    CHECK(uam_gfx_draw(G, &s, vp, NULL, NULL, &full_draw, NULL) == UAM_OK, "draw");
    float out[4];
    pixel(&s, 0, 0, out);
    IS(out, 0.0f, 0.0f, 0.0f, 1.0f);
    uam_gfx_program_destroy(vp);

    /* memory changed between two draws is seen */
    uam_gfx_texture t = texture(UAM_GFX_L8, 1, 1);
    put(TEX, 255, 1, UAM_ACC_LE);
    CHECK(sample_r(&t, 0, 0, 0) == 1, "before");
    put(TEX, 51, 1, UAM_ACC_LE);
    CHECK(sample_r(&t, 0, 0, 0) == 0.2f, "after");

    /* the texture coordinate may come from a texture; the result goes through sat, scale, mask */
    t = texture(UAM_GFX_L8, 4, 1);
    memcpy(ram + (TEX - BASE), (const uint8_t[]){ 160, 0, 255, 64 }, 4);        /* 160 -> 2.5 texels -> 255 */
    const uam_gfx_ins twice[] = {
        OP(TEX, TO_T(0, 15), .target = UAM_GFX_TEX_2D, SRC(L(0))),
        OP(TEX, TO_O(0, 5), .scale = 1, .sat = 1, .target = UAM_GFX_TEX_2D, SRC(T(0))),
    };
    const float lit[4] = { 0.1f, 0, 0, 0 };
    uam_gfx_program *p = make(UAM_GFX_STAGE_FRAGMENT, twice, 2, lit, 1);
    s.tex[0] = t;
    CHECK(uam_gfx_draw(G, &s, NULL, p, NULL, &full_draw, NULL) == UAM_OK, "draw");
    pixel(&s, 0, 0, out);
    IS(out, 1.0f, 0.0f, 1.0f, 1.0f);
    uam_gfx_program_destroy(p);
}

static void test_faults(void)
{
    where = "faults";
    /* 40 x 2: memory ends inside row 1. Its texels are zeros from there on, those before are
     * right, and a texel that is half there is not. */
    uam_gfx_texture t = texture(UAM_GFX_L16, 40, 2);
    t.addr = BASE + sizeof ram - 160 + 41;          /* the last 41 bytes are not there */
    for (unsigned i = 0; i < 119; i++)
        ram[t.addr - BASE + i] = 0x33;
    roam = true;
    ok_hi = t.addr + 160;
    for (unsigned y = 0; y < 2; y++)
        for (unsigned x = 0; x < 40; x++) {
            const bool there = 80 * y + 2 * x + 2 <= 119;
            float out[4];
            sample_op(&t, UAM_GFX_OP_TXL, (const float[4]){ ((float)x + 0.5f) / 40, ((float)y + 0.5f) / 2 }, NULL, NULL, out);
            const float v = there ? 0.2f : 0.0f;
            IS(out, v, v, v, 1.0f);
            /* one fault, at the texel; none for a texel beside it */
            CHECK(last_status == (there ? UAM_OK : UAM_ERR_FAULT) && last_counts.faults == !there &&
                  last_counts.fault_addr == (there ? 0 : t.addr + 80 * y + 2 * x), "%u %u: %s, %llu faults, %llx", x, y,
                  uam_status_str(last_status), (unsigned long long)last_counts.faults, (unsigned long long)last_counts.fault_addr);
            CHECK(last_counts.samples == 1, "the pixel is drawn");
        }
    /* nothing there at all: zeros in every format */
    t = texture(UAM_GFX_RGBA16F, 16384, 16384);
    t.addr = UINT64_C(0xFFFF000000000000);
    t.levels = 99;
    t.mip = UAM_GFX_MIP_LINEAR;
    t.min = UAM_GFX_FILTER_LINEAR;
    ok_hi = UINT64_MAX;
    float out[4];
    sample_op(&t, UAM_GFX_OP_TXL, (const float[4]){ 0.3f, 0.3f, 0, 7.5f }, NULL, NULL, out);
    IS(out, 0.0f, 0.0f, 0.0f, 0.0f);
    CHECK(last_status == UAM_ERR_FAULT && last_counts.faults == 8, "nothing there: %llu", (unsigned long long)last_counts.faults);
    roam = false;
    ok_hi = BASE + sizeof ram;
    /* and the next draw is not touched by it */
    t = texture(UAM_GFX_L8, 1, 1);
    put(TEX, 51, 1, UAM_ACC_LE);
    CHECK(sample_r(&t, 0, 0, 0) == 0.2f, "the draw after");
}

static void test_refusals(void)
{
    where = "refusals";
    const uam_gfx_texture good = { .addr = TEX, .pitch = 64, .face_pitch = 4096, .w = 16, .h = 16, .format = UAM_GFX_A8R8G8B8,
                                   .endian = UAM_ACC_LE, .shape = UAM_GFX_TEX_2D, .levels = 5 };
#define TRY(status, what) do {                                                                     \
        uam_gfx_state s = target(1, 1);                                                            \
        uam_gfx_texture *t = &s.tex[15];                                                           \
        *t = good;                                                                                 \
        what;                                                                                      \
        reads = 0;                                                                                 \
        CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &full_draw, NULL) == (status) &&               \
              (reads != 0) == ((status) == UAM_OK), #what);                                        \
    } while (0)
#define NO(what)  TRY(UAM_ERR_INVALID, what)
#define YES(what) TRY(UAM_OK, what)
    YES((void)t);
    NO(t->format = UAM_GFX_D16);
    NO(t->format = UAM_GFX_D24S8);
    NO(t->format = UAM_GFX_RGBA32F + 100);
    NO(t->format = 255);
    NO(t->w = 0);
    NO(t->h = 0);
    NO(t->w = UAM_GFX_MAX_DIM + 1; t->pitch = 1u << 20);
    NO(t->h = UAM_GFX_MAX_DIM + 1);
    NO(t->pitch = 63);
    NO(t->pitch = 0);
    NO(t->layout = 3);
    NO(t->endian = 0);
    NO(t->shape = UAM_GFX_TEX_3D);
    NO(t->shape = 4);
    NO(t->shape = UAM_GFX_TEX_1D);
    YES(t->shape = UAM_GFX_TEX_1D; t->h = 1);
    YES(t->shape = UAM_GFX_TEX_CUBE);
    NO(t->shape = UAM_GFX_TEX_CUBE; t->h = 8);
    NO(t->wrap_s = 4);
    NO(t->wrap_t = 4);
    NO(t->mag = 2);
    NO(t->min = 2);
    NO(t->mip = 3);
    NO(t->lod_clamp = 2);
    NO(t->remap[0] = 7);
    NO(t->remap[3] = 255);
    YES(t->lod_bias = t->lod_min = t->lod_max = t->border[2] = NAN_);
    /* the last byte may be the last there is: 16 + 8 + 4 + 2 rows of 64 bytes and a texel */
    YES(t->addr = UINT64_MAX - (30 * 64 + 4 - 1));
    NO(t->addr = UINT64_MAX - (30 * 64 + 4 - 2));
    YES(t->addr = UINT64_MAX - (16 * 64 - 1); t->levels = 1);
    NO(t->addr = UINT64_MAX - (16 * 64 - 2); t->levels = 0);
    YES(t->shape = UAM_GFX_TEX_CUBE; t->addr = UINT64_MAX - (5 * 4096 + 30 * 64 + 4 - 1));
    NO(t->shape = UAM_GFX_TEX_CUBE; t->addr = UINT64_MAX - (5 * 4096 + 30 * 64 + 4 - 2));
    YES(t->w = t->h = UAM_GFX_MAX_DIM; t->pitch = UINT32_MAX; t->face_pitch = UINT32_MAX; t->shape = UAM_GFX_TEX_CUBE; t->levels = 255);
    /* no texture: nothing of it is looked at */
    YES(memset(t, 0xFF, sizeof *t); t->format = 0);
    /* a texture's format is no target, and cannot be read back as one */
    NO(s.color[0].format = UAM_GFX_L8);
    NO(s.color[0].format = UAM_GFX_RGBA16F);
    uint32_t word = 0;
    const uam_gfx_surface l8 = { .addr = TEX, .pitch = 4, .w = 1, .h = 1, .format = UAM_GFX_L8, .endian = UAM_ACC_LE };
    CHECK(uam_gfx_read(G, &l8, NULL, &word, 4) == UAM_ERR_INVALID, "reading one back");
#undef TRY
#undef NO
#undef YES
}

/* ---- random samples --------------------------------------------------------------------------------------------------- */

static float any_value(void)
{
    static const uint32_t edge[] = { 0, 0x80000000, 0x7F800000, 0xFF800000, 0xFFC12345, 1, 0x7F7FFFFF, 0x3F800000 };
    switch (below(8)) {
    case 0:  return flt(rnd());
    case 1:  return flt(edge[below(UAM_ARRAY_LEN(edge))]);
    default: return (float)((int)below(8001) - 4000) / 1000;
    }
}

/* Every operation over textures of every kind, wild coordinates and samplers among them, all of
 * it hashed: what the exact checks leave to the arithmetic. With `hostile`, descriptions of
 * any bytes and addresses at the edge of memory as well. */
static uint64_t test_random(unsigned rounds, bool hostile)
{
    where = hostile ? "hostile descriptions" : "random samples";
    rng = 0x13198A2E03707344u;
    uint64_t h = HASH0;
    unsigned drawn = 0, faults = 0;
    uam_gfx_program *p[5][4];
    for (unsigned op = 0; op < 5; op++)
        for (unsigned shape = 0; shape < 4; shape++) {
            /* the coordinates bend over the block; two samples, the second at the first's colours */
            uam_gfx_ins ins[] = {
                OP(MUL, TO_T(0, 15), SRC(I(UAM_GFX_IN_WINDOW), C(0))),
                OP(MAD, TO_T(0, 15), SRC(T(0), { .file = UAM_GFX_FILE_INPUT, .index = UAM_GFX_IN_WINDOW, .swz = UAM_GFX_SWZ(1, 0, 1, 0) }, C(1))),
                OP(TEX, TO_T(1, 15), SRC(T(0))),
                OP(MAD, TO_T(2, 15), SRC(T(1), C(2), T(0))),
                OP(TEX, TO_T(2, 15), SRC(T(2))),
                OP(ADD, TO_O(0, 15), SRC(T(1), T(2))),
            };
            for (unsigned i = 2; i < 5; i += 2) {
                ins[i].op = (uint8_t)(UAM_GFX_OP_TEX + op);
                ins[i].target = (uint8_t)shape;
                ins[i].unit = (uint8_t)(i / 2);
                if (ins[i].op == UAM_GFX_OP_TXD) {
                    ins[i].src[1] = (uam_gfx_src)C(3);
                    ins[i].src[2] = (uam_gfx_src)C(4);
                }
            }
            p[op][shape] = make(UAM_GFX_STAGE_FRAGMENT, ins, UAM_ARRAY_LEN(ins), NULL, 0);
        }
    for (unsigned i = 0; i < 0x40000; i++)
        ram[TEX - BASE + i] = (uint8_t)rnd();
    roam = hostile;
    if (hostile) {
        ok_lo = 0;
        ok_hi = UINT64_MAX;
    }
    for (unsigned round = 0; round < rounds; round++) {
        uam_gfx_state s = target(8, 8);
        const unsigned shape = below(8) ? 1 + 2 * below(2) : below(4);
        for (unsigned u = 1; u < 3; u++) {
            uam_gfx_texture *t = &s.tex[u];
            unsigned f;
            do
                f = 1 + below(UAM_GFX_RGBA16F + 8);
            while (!uam_gfx_format_size(f) || f == UAM_GFX_D16 || f == UAM_GFX_D24S8 ||
                   (!hostile && uam_gfx_format_block(f) != 1));     /* those: test_gfx_layout */
            const unsigned side = 1 + below(40);
            const unsigned other = 1 + below(40);
            *t = texture(f, side, shape == UAM_GFX_TEX_CUBE ? side : shape == UAM_GFX_TEX_1D ? 1 : other);
            t->shape = (uint8_t)(shape == UAM_GFX_TEX_3D ? UAM_GFX_TEX_2D : shape);
            t->addr += below(4096);
            t->pitch += below(9);
            t->face_pitch = below(8192);
            t->endian = below(2) ? UAM_ACC_BE : UAM_ACC_LE;
            t->levels = (uint8_t)below(8);
            t->wrap_s = (uint8_t)below(4);
            t->wrap_t = (uint8_t)below(4);
            t->mag = (uint8_t)below(2);
            t->min = (uint8_t)below(2);
            t->mip = (uint8_t)below(3);
            t->lod_clamp = (uint8_t)below(2);
            t->lod_bias = any_value();
            t->lod_min = any_value();
            t->lod_max = any_value();
            for (unsigned c = 0; c < 4; c++) {
                t->border[c] = any_value();
                t->remap[c] = (uint8_t)(below(3) ? 0 : below(7));
            }
            if (!hostile)
                continue;
            switch (below(4)) {
            case 0: t->addr = BASE + sizeof ram - below(4096); break;
            case 1: t->addr = BASE - below(4096); break;
            case 2: t->addr = (uint64_t)rnd() << 40; t->addr |= rnd(); break;
            default: break;
            }
            if (!below(3))
                t->w = t->h = (uint16_t)(1 + below(20000));
            if (!below(3))
                t->pitch = rnd() >> below(32);
            if (!below(3))
                t->face_pitch = rnd() >> below(32);
            if (!below(3))
                t->levels = (uint8_t)rnd();
            if (!below(3)) {
                const unsigned at = below(sizeof *t);
                ((uint8_t *)t)[at] = (uint8_t)rnd();
            }
        }
        float k[5][4];
        for (unsigned i = 0; i < 20; i++) {
            k[i / 4][i % 4] = any_value();
            if (i < 4)
                k[0][i] = k[0][i] / (float)(1 + below(16));
        }
        memset(ram, 0xEE, 1024);
        uam_gfx_counts c;
        const uam_status st = uam_gfx_draw(G, &s, NULL, p[below(5)][shape],
                                           &(uam_gfx_consts){ .fragment = k[0], .nfragment = 5 }, &full_draw, &c);
        CHECK(st == UAM_OK || (hostile && (st == UAM_ERR_INVALID || st == UAM_ERR_FAULT)), "round %u: %s", round, uam_status_str(st));
        drawn += st != UAM_ERR_INVALID;
        faults += st == UAM_ERR_FAULT;
        h = hash(h, ram, 1024);
    }
    if (hostile) {
        printf("hostile descriptions: %u of %u drawn, %u with faults\n", drawn, rounds, faults);
        CHECK(drawn > rounds / 4 && drawn < rounds && faults > rounds / 10, "the descriptions test little");
    }
    roam = false;
    ok_lo = BASE;
    ok_hi = BASE + sizeof ram;
    for (unsigned i = 0; i < 20; i++)
        uam_gfx_program_destroy(p[i / 4][i % 4]);
    return h;
}

/* ---- the scene ----------------------------------------------------------------------------------------------------------- */

/* Levels after level 0, each texel the mean of the four above it; 32-bit pixels, big-endian or
 * little, of `size` a side. */
static void mips(const uam_gfx_texture *t, uint64_t at)
{
    for (unsigned n = t->w; n > 1; n /= 2) {
        const uint64_t to = at + (uint64_t)n * t->pitch;
        for (unsigned y = 0; y < n / 2; y++)
            for (unsigned x = 0; x < n / 2; x++)
                for (unsigned b = 0; b < 4; b++) {
                    const uint8_t *q = ram + (at - BASE) + 2 * y * t->pitch + 8 * x + b;
                    ram[to - BASE + y * t->pitch + 4 * x + b] =
                        (uint8_t)((q[0] + q[4] + q[t->pitch] + q[t->pitch + 4] + 2) / 4);
                }
        at = to;
    }
}

/* A tiled floor out to the horizon, filtered through all its levels; two crates standing on
 * it, their boards painted on, lit by the side; between them a ball that mirrors a cube of sky.
 * What is computed here is exact; the rest is the vertex programs' work. */
static uam_gfx_state scene_room(void)
{
    memset(ram, 0, sizeof ram);
    uam_gfx_state s = target(320, 200);
    s.color[0].pitch = 320 * 4;
    s.color[0].format = UAM_GFX_A8R8G8B8;
    s.color[0].endian = UAM_ACC_BE;
    s.depth = (uam_gfx_surface){ .addr = DEPTH, .pitch = 320 * 4, .w = 320, .h = 200, .format = UAM_GFX_D24S8, .endian = UAM_ACC_BE };
    s.viewport = (uam_gfx_viewport){ 0, 200, 320, -200, 0, 1 };
    s.clip_z = UAM_GFX_CLIP_Z_ZERO;
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_LESS };
    const float sky[4] = { 0.55f, 0.7f, 0.9f, 1 };
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0) | UAM_GFX_CLEAR_DEPTH, sky, 0xFFFFFFFF) == UAM_OK, "clear");

    uam_gfx_texture floor_ = { .addr = TEX, .pitch = 64 * 4, .w = 64, .h = 64, .format = UAM_GFX_A8R8G8B8, .endian = UAM_ACC_BE,
        .shape = UAM_GFX_TEX_2D, .levels = 7, .mag = UAM_GFX_FILTER_LINEAR, .min = UAM_GFX_FILTER_LINEAR, .mip = UAM_GFX_MIP_LINEAR };
    uam_gfx_texture crate = { .addr = TEX + 0x10000, .pitch = 32 * 4, .w = 32, .h = 32, .format = UAM_GFX_B8G8R8A8, .endian = UAM_ACC_LE,
        .shape = UAM_GFX_TEX_2D, .levels = 6, .wrap_s = UAM_GFX_WRAP_CLAMP, .wrap_t = UAM_GFX_WRAP_CLAMP,
        .min = UAM_GFX_FILTER_LINEAR, .mip = UAM_GFX_MIP_NEAREST };
    uam_gfx_texture cube = { .addr = TEX + 0x20000, .pitch = 16 * 4, .face_pitch = 32 * 64, .w = 16, .h = 16, .format = UAM_GFX_A8B8G8R8,
        .endian = UAM_ACC_LE, .shape = UAM_GFX_TEX_CUBE, .levels = 5, .mag = UAM_GFX_FILTER_LINEAR, .min = UAM_GFX_FILTER_LINEAR,
        .mip = UAM_GFX_MIP_LINEAR };
    for (unsigned y = 0; y < 64; y++)
        for (unsigned x = 0; x < 64; x++) {
            const bool light = (x / 32 + y / 32) & 1, joint = x % 32 < 2 || y % 32 < 2;
            const unsigned v = joint ? 60 : (light ? 215 : 120) + (x * 7 + y * 13 + x * y) % 16;
            put(TEX + y * 256 + x * 4, 0xFF000000 | v << 16 | (v - v / 8) << 8 | (v - v / 4), 4, UAM_ACC_BE);
        }
    mips(&floor_, floor_.addr);
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++) {
            const bool frame = x < 4 || y < 4 || x > 27 || y > 27 || x == y || x == y + 1;
            const unsigned v = (frame ? 200 : 140) - (y % 6 == 0 ? 50 : 0) + (x * 5 + y * 3) % 9;
            put(crate.addr + y * 128 + x * 4, v / 3 << 24 | (v * 2 / 3) << 16 | v << 8 | 0xFF, 4, UAM_ACC_LE);
        }
    mips(&crate, crate.addr);
    for (unsigned f = 0; f < 6; f++) {
        for (unsigned y = 0; y < 16; y++)
            for (unsigned x = 0; x < 16; x++) {
                /* sides: sky down to a horizon, then ground; a face of its own tint; a sun */
                const unsigned up = f == 2 ? 0 : f == 3 ? 15 : y;
                unsigned r = up < 8 ? 100 + 14 * up : 90, g = up < 8 ? 150 + 10 * up : 80, b = up < 8 ? 235 : 70;
                r += f == 0 ? 20 : 0;
                b -= f == 1 ? 40 : 0;
                if (f == 4 && x - 9 < 3 && y - 2 < 3)
                    r = g = b = 255;
                put(cube.addr + f * cube.face_pitch + y * 64 + x * 4, 0xFF000000 | b << 16 | g << 8 | r, 4, UAM_ACC_LE);
            }
        mips(&cube, cube.addr + f * cube.face_pitch);
    }
    s.tex[0] = floor_;
    s.tex[1] = crate;
    s.tex[2] = cube;

    /* The eye is at (0, 1.5, 0) and looks along z; x to the right, y up. c0: projection x, y, z
     * and its offset; c1: the object's place and size; c2: its turn (cosine, sine); c3: light */
    static const float proj[4] = { 1.25f, 2.0f, 1.01f, -0.505f };
    /* input 0: position; 1: texture place; 2: normal. attribute 0: texture place, 1: the light */
    const uam_gfx_ins vs[] = {
        /* turned about y */
        OP(MUL, TO_T(0, 5), SRC(I(0), CX(2, 0))),
        OP(MAD, TO_T(0, 5), SRC({ .file = UAM_GFX_FILE_INPUT, .index = 0, .swz = UAM_GFX_SWZ(2, 1, 0, 3) }, C(4), T(0))),
        OP(MOV, TO_T(0, 2), SRC(I(0))),
        OP(MAD, TO_T(0, 7), SRC(T(0), CX(1, 3), C(1))),
        OP(MUL, TO_T(1, 5), SRC(I(2), CX(2, 0))),
        OP(MAD, TO_T(1, 5), SRC({ .file = UAM_GFX_FILE_INPUT, .index = 2, .swz = UAM_GFX_SWZ(2, 1, 0, 3) }, C(4), T(1))),
        OP(MOV, TO_T(1, 2), SRC(I(2))),
        OP(MUL, TO_O(0, 3), SRC(T(0), C(0))),
        OP(MAD, TO_O(0, 4), SRC(T(0), C(0), CX(0, 3))),
        OP(MOV, TO_O(0, 8), SRC(TX(0, 2))),
        OP(MOV, TO_O(1, 15), SRC(I(1))),
        OP(DP3, TO_T(2, 1), SRC(T(1), C(3))),
        OP(MAX, TO_T(2, 1), SRC(T(2), L(0))),
        OP(ADD, TO_O(2, 15), SRC(TX(2, 0), CX(3, 3))),
    };
    /* the ball: input 0 is two angles; attribute 1 is the mirrored view, up to its length */
    const uam_gfx_ins ball[] = {
        OP(MUL, TO_T(0, 3), SRC(I(0), C(2))),
        OP(SIN, TO_T(1, 5), SRC(TX(0, 0))), OP(COS, TO_T(1, 2), SRC(TX(0, 0))),
        OP(COS, TO_T(2, 1), SRC(TX(0, 1))), OP(MOV, TO_T(2, 2), SRC({ .file = UAM_GFX_FILE_LITERAL, .index = 0, .swz = 0x55 })),
        OP(SIN, TO_T(2, 4), SRC(TX(0, 1))),
        OP(MUL, TO_T(1, 7), SRC(T(1), T(2))),                       /* the normal */
        OP(MAD, TO_T(0, 7), SRC(T(1), CX(1, 3), C(1))),
        OP(MUL, TO_O(0, 3), SRC(T(0), C(0))),
        OP(MAD, TO_O(0, 4), SRC(T(0), C(0), CX(0, 3))),
        OP(MOV, TO_O(0, 8), SRC(TX(0, 2))),
        OP(DP3, TO_T(3, 15), .scale = 1, SRC(T(0), T(1))),
        OP(MAD, TO_O(2, 7), SRC(T(1), { .file = UAM_GFX_FILE_TEMP, .index = 3, .swz = UAM_GFX_XYZW, .neg = 1 }, T(0))),
    };
    static const float lits[4] = { 0, 1, 0, 0 };
    uam_gfx_program *vp = make(UAM_GFX_STAGE_VERTEX, vs, UAM_ARRAY_LEN(vs), lits, 1);
    uam_gfx_program *bp = make(UAM_GFX_STAGE_VERTEX, ball, UAM_ARRAY_LEN(ball), lits, 1);
    /* the floor fades into the haze with the distance, 1 / w of the window's input */
    const uam_gfx_ins fs_floor[] = {
        OP(TEX, TO_T(0, 15), .unit = 0, .target = UAM_GFX_TEX_2D, SRC(I(0))),
        OP(MUL, TO_T(1, 15), .sat = 1, SRC({ .file = UAM_GFX_FILE_INPUT, .index = 16, .swz = 0xFF }, CX(0, 3))),
        OP(MUL, TO_T(0, 7), SRC(T(0), I(1))),
        OP(LRP, TO_O(0, 7), SRC(T(1), T(0), C(0))),
    };
    const uam_gfx_ins fs_crate[] = {
        OP(TEX, TO_T(0, 15), .unit = 1, .target = UAM_GFX_TEX_2D, SRC(I(0))),
        OP(MUL, TO_O(0, 7), SRC(T(0), I(1))),
    };
    const uam_gfx_ins fs_ball[] = {
        OP(TEX, TO_T(0, 15), .unit = 2, .target = UAM_GFX_TEX_CUBE, SRC(I(1))),
        OP(MUL, TO_O(0, 7), SRC(T(0), CX(1, 0))),
    };
    uam_gfx_program *fp[3] = {
        make(UAM_GFX_STAGE_FRAGMENT, fs_floor, UAM_ARRAY_LEN(fs_floor), NULL, 0),
        make(UAM_GFX_STAGE_FRAGMENT, fs_crate, UAM_ARRAY_LEN(fs_crate), NULL, 0),
        make(UAM_GFX_STAGE_FRAGMENT, fs_ball, UAM_ARRAY_LEN(fs_ball), NULL, 0),
    };
    const float fk[2][4] = { { 0.55f, 0.7f, 0.9f, 9 }, { 0.92f } };
    float k[5][4] = { { 0 }, { 0, -1.5f, 0, 1 }, { 1, 0 }, { -0.48f, 0.64f, -0.6f, 0.36f }, { 0 } };
    memcpy(k[0], proj, sizeof proj);
    const uam_gfx_consts c = { .vertex = k[0], .nvertex = 5, .fragment = fk[0], .nfragment = 2 };
    const uint8_t quad[6][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 0 }, { 1, 1 }, { 0, 1 } };

    float v[36][3][4];
    for (unsigned i = 0; i < 6; i++) {
        const float x = quad[i][0] ? 40 : -40, z = quad[i][1] ? 64 : 0;
        memcpy(v[i], (const float[3][4]){ { x, 0, z, 1 }, { x / 2, z / 2, 0, 1 }, { 0, 1, 0, 0 } }, sizeof v[i]);
    }
    CHECK(uam_gfx_draw(G, &s, vp, fp[0], &c, &(uam_gfx_draw_info){ .count = 6, .ninputs = 3, .inputs = v[0][0] }, NULL) == UAM_OK, "floor");

    /* a box of side 2 on y = 0: each side has an axis it stands on and two it runs along */
    for (unsigned i = 0; i < 36; i++) {
        const unsigned a = i / 12, b = (a + 1) % 3, d = (a + 2) % 3;
        const float sign = i / 6 & 1 ? 1 : -1;
        const float p = quad[i % 6][0] ? 1 : -1, q = quad[i % 6][1] ? 1 : -1;
        float pos[4] = { 0, 0, 0, 1 }, n[4] = { 0 };
        pos[a] = n[a] = sign;
        pos[b] = p;
        pos[d] = q;
        pos[1] += 1;
        memcpy(v[i], (const float[3][4]){ { pos[0], pos[1], pos[2], 1 }, { (p + 1) / 2, (q + 1) / 2, 0, 1 }, { n[0], n[1], n[2], 0 } }, sizeof v[i]);
    }
    const float boxes[2][6] = { { -1.5f, 4.5f, 0.75f, 0.8f, 0.6f }, { 2.75f, 7.5f, 1.0f, 0.96f, -0.28f } };
    for (unsigned i = 0; i < 2; i++) {
        memcpy(k[1], (const float[4]){ boxes[i][0], -1.5f, boxes[i][1], boxes[i][2] }, sizeof k[1]);
        k[2][0] = boxes[i][3];
        k[4][0] = boxes[i][4];
        k[4][2] = -boxes[i][4];
        CHECK(uam_gfx_draw(G, &s, vp, fp[1], &c, &(uam_gfx_draw_info){ .count = 36, .ninputs = 3, .inputs = v[0][0] }, NULL) == UAM_OK, "crate");
    }

    static float a[24 * 16 * 6][4];
    for (unsigned i = 0; i < 24 * 16 * 6; i++) {
        a[i][0] = (float)(i / 6 / 24 + quad[i % 6][1]);
        a[i][1] = (float)(i / 6 % 24 + quad[i % 6][0]);
    }
    memcpy(k[1], (const float[4]){ 0.75f, -0.6f, 5.25f, 0.9f }, sizeof k[1]);
    k[2][0] = 0x1.921fb6p-3f;       /* pi / 16, pi / 12 */
    k[2][1] = 0x1.0c1524p-2f;
    const uam_gfx_draw_info balls = { .count = 24 * 16 * 6, .ninputs = 1, .inputs = a[0] };
    uam_gfx_counts n;
    CHECK(uam_gfx_draw(G, &s, bp, fp[2], &c, &balls, &n) == UAM_OK && n.samples > 1000 && !n.stopped, "ball");
    for (unsigned i = 0; i < 3; i++)
        uam_gfx_program_destroy(fp[i]);
    uam_gfx_program_destroy(vp);
    uam_gfx_program_destroy(bp);
    return s;
}

/* ---- the golden file --------------------------------------------------------------------------------------------------------- */

static void golden_text(char *buf, size_t n)
{
    const uint64_t samples = test_random(6000, false);
    const uam_gfx_state s = scene_room();
    snprintf(buf, n, "room %016llx %016llx\nsamples %016llx\n",
             (unsigned long long)hash(HASH0, ram, 200 * 320 * 4),
             (unsigned long long)hash(HASH0, ram + (s.depth.addr - BASE), 200 * 320 * 4), (unsigned long long)samples);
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
    fprintf(fp, "# test_gfx_tex: the scene's colour and depth surfaces; what the random samples gave\n%s", text);
    return fclose(fp) ? 1 : 0;
}

static int write_ppm(const char *dir)
{
    static uint32_t px[320 * 200];
    const uam_gfx_state s = scene_room();
    char path[4096];
    snprintf(path, sizeof path, "%s/room.ppm", dir);
    FILE *fp = fopen(path, "wb");
    if (!fp || uam_gfx_read(G, &s.color[0], NULL, px, 320 * 4) != UAM_OK) {
        perror(path);
        return 1;
    }
    fprintf(fp, "P6\n320 200\n255\n");
    for (unsigned k = 0; k < 320 * 200; k++) {
        const uint8_t b[3] = { (uint8_t)(px[k] >> 16), (uint8_t)(px[k] >> 8), (uint8_t)px[k] };
        fwrite(b, 1, 3, fp);
    }
    return fclose(fp) ? 1 : 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2 || argc > 3 || (argc == 3) != (argv[1][0] == '-')) {
        fprintf(stderr, "usage: test_gfx_tex GOLDEN | --write FILE | --ppm DIR\n");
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
    test_formats();
    test_wrap();
    test_filter();
    test_levels();
    test_lod();
    test_cube();
    test_model();
    test_units();
    test_faults();
    test_refusals();
    test_random(40000, true);
    check_golden(argv[1]);
    uam_gfx_destroy(G);
    printf("test_gfx_tex: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
