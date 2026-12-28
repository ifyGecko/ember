/*
 * test_gfx_layout.c - Layouts and packed formats of the 3D library (uam/gfx.h; docs/gfx.md,
 * "Memory and surfaces", "Textures", "Compressed blocks").
 *
 * Exact checks: the swizzled order against lists written out by hand and against a rule
 * written another way, square and not; every texel of every level of swizzled and packed images;
 * swizzled targets against linear ones, pixel by pixel; the packed target formats' bits, masks
 * and blending against a second model; every way of a compressed block against texels
 * worked out by hand, then random blocks against a second decoder; sizes that are no multiple
 * of 4; blocks that cannot be read; refusals. Random descriptions go through a draw, where any
 * access outside the image described is an error.
 *
 *   test_gfx_layout GOLDEN          check
 *   test_gfx_layout --write FILE    write the hashes (a new golden file; by hand only)
 *   test_gfx_layout --ppm DIR       write the scene's colours to DIR/sign.ppm, to be looked at
 *
 * How to read a mismatch of the golden file (tests/unit/gfx_layout_golden.txt) is at the top of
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
static unsigned long reads, writes;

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
        CHECK(addr - ok_lo <= ok_hi - ok_lo && n <= ok_hi - addr, "read outside the texture: %llx + %zu",
              (unsigned long long)addr, n);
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

/* ---- sampling ---------------------------------------------------------------------------- */

#define I(i)  { .file = UAM_GFX_FILE_INPUT, .index = (i), .swz = UAM_GFX_XYZW }
#define C(i)  { .file = UAM_GFX_FILE_CONST, .index = (i), .swz = UAM_GFX_XYZW }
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

/* Texel (x, y) of a level, by a sample at its middle. */
static void texel(uam_gfx_texture t, unsigned level, unsigned x, unsigned y, float out[4])
{
    const unsigned w = t.w >> level ? t.w >> level : 1, h = t.h >> level ? t.h >> level : 1;
    t.mip = UAM_GFX_MIP_NEAREST;
    sample(&t, ((float)x + 0.5f) / (float)w, ((float)y + 0.5f) / (float)h, 0, (float)level, out);
}

/* ---- the swizzled order --------------------------------------------------------------------- */

/* Another way: halve the image along y, then along x, as long as that leaves whole squares; a long
 * one is a row of squares first. */
static uint32_t place(unsigned x, unsigned y, unsigned w, unsigned h)
{
    if (w == 1 && h == 1)
        return 0;
    if (w > h)
        return x / h * h * h + place(x % h, y, h, h);
    if (h > w)
        return y / w * w * w + place(x, y % w, w, w);
    const unsigned n = w / 2;
    return (y / n * 2 + x / n) * n * n + place(x % n, y % n, n, n);
}

static void test_order(void)
{
    where = "order";
    static const uint8_t s4[16] = { 0, 1, 4, 5,  2, 3, 6, 7,  8, 9, 12, 13,  10, 11, 14, 15 };
    static const uint8_t s8x2[16] = { 0, 1, 4, 5, 8, 9, 12, 13,  2, 3, 6, 7, 10, 11, 14, 15 };
    static const uint8_t s2x8[16] = { 0, 1,  2, 3,  4, 5,  6, 7,  8, 9,  10, 11,  12, 13,  14, 15 };
    static const uint8_t s4x8[32] = { 0, 1, 4, 5,  2, 3, 6, 7,  8, 9, 12, 13,  10, 11, 14, 15,
        16, 17, 20, 21,  18, 19, 22, 23,  24, 25, 28, 29,  26, 27, 30, 31 };
#define LIST(list, w, h) for (unsigned i = 0; i < (w) * (h); i++)                                   \
        CHECK(uam_gfx_swizzled(i % (w), i / (w), w, h) == (list)[i], #list " %u", i)
    LIST(s4, 4, 4);
    LIST(s8x2, 8, 2);
    LIST(s2x8, 2, 8);
    LIST(s4x8, 4, 8);
#undef LIST
    for (unsigned i = 0; i < 16; i++)
        CHECK(uam_gfx_swizzled(i, 0, 16, 1) == i && uam_gfx_swizzled(0, i, 1, 16) == i, "a line %u", i);
    for (unsigned w = 1; w <= 128; w *= 2)
        for (unsigned h = 1; h <= 128; h *= 2) {
            static uint8_t seen[128 * 128];
            memset(seen, 0, sizeof seen);
            for (unsigned i = 0; i < w * h; i++) {
                const uint32_t n = uam_gfx_swizzled(i % w, i / w, w, h);
                CHECK(n == place(i % w, i / w, w, h), "%u x %u: %u", w, h, i);
                CHECK(n < w * h && !seen[n]++, "%u x %u: %u is taken", w, h, n);
            }
        }
    CHECK(uam_gfx_swizzled(16383, 16383, 16384, 16384) == (1u << 28) - 1, "the last");
    CHECK(uam_gfx_swizzled(16383, 0, 16384, 2) == 32765, "the last of a row");
}

/* ---- images in both layouts without a pitch ------------------------------------------------------ */

static void test_images(void)
{
    where = "images";
    static const uint8_t formats[] = { UAM_GFX_L8, UAM_GFX_R5G6B5, UAM_GFX_A8R8G8B8, UAM_GFX_RGBA16F,
                                       UAM_GFX_RGBA32F };
    static const uint8_t sizes[][2] = { { 16, 16 }, { 32, 4 }, { 4, 32 }, { 64, 1 }, { 1, 16 }, { 2, 8 } };
    for (unsigned f = 0; f < UAM_ARRAY_LEN(formats); f++)
        for (unsigned n = 0; n < UAM_ARRAY_LEN(sizes) + 1; n++)
            for (unsigned swizzled = 0; swizzled < 2; swizzled++) {
                /* the last one: a size only PACKED can have */
                const bool odd = n == UAM_ARRAY_LEN(sizes);
                const unsigned w = odd ? 13 : sizes[n][0], h = odd ? 6 : sizes[n][1];
                if (odd && swizzled)
                    continue;
                const unsigned size = (unsigned)uam_gfx_format_size(formats[f]);
                const bool cube = w == 16 && h == 16;
                uam_gfx_texture a = texture(formats[f], w, h), b = a;
                a.levels = b.levels = 9;
                b.layout = swizzled ? UAM_GFX_SWIZZLED : UAM_GFX_PACKED;
                b.pitch = 0;
                b.addr = TEX + 0x40000;
                a.shape = b.shape = cube ? UAM_GFX_TEX_CUBE : UAM_GFX_TEX_2D;
                a.face_pitch = 0x8000;
                b.face_pitch = 0x4000;
                for (unsigned i = 0; i < 0x30000; i++)
                    ram[TEX - BASE + i] = formats[f] == UAM_GFX_RGBA16F && i % 2 ? 0x3C : (uint8_t)below(0x70);
                uint64_t end = 0;
                for (unsigned face = 0; face < (cube ? 6 : 1); face++) {
                    uint64_t from = a.addr + face * a.face_pitch, to = b.addr + face * b.face_pitch;
                    for (unsigned lw = w, lh = h;; lw = lw / 2 ? lw / 2 : 1, lh = lh / 2 ? lh / 2 : 1) {
                        for (unsigned i = 0; i < lw * lh; i++)
                            memcpy(ram + (to - BASE) + (swizzled ? place(i % lw, i / lw, lw, lh) : i) * size,
                                   ram + (from - BASE) + i / lw * a.pitch + i % lw * size, size);
                        from += lh * a.pitch;
                        to += lw * lh * size;
                        if (lw == 1 && lh == 1)
                            break;
                    }
                    end = to;
                }
                for (unsigned i = 0; i < 400; i++) {
                    float at[4], p[4], q[4];
                    for (unsigned c = 0; c < 3; c++)
                        at[c] = (float)below(4096) / 1024 - 2;
                    at[3] = (float)below(3 * 1024) / 512;
                    a.mag = a.min = b.mag = b.min = (uint8_t)below(2);
                    a.mip = b.mip = (uint8_t)below(3);
                    ok_lo = TEX;
                    ok_hi = b.addr;
                    sample(&a, at[0], at[1], at[2], at[3], p);
                    ok_lo = b.addr;
                    ok_hi = end;
                    sample(&b, at[0], at[1], at[2], at[3], q);
                    CHECK(!memcmp(p, q, sizeof p), "format %u, %u x %u, layout %u at %g %g %g %g", formats[f], w, h,
                          b.layout, (double)at[0], (double)at[1], (double)at[2], (double)at[3]);
                }
                ok_lo = BASE;
                ok_hi = BASE + sizeof ram;
            }
}

/* ---- targets --------------------------------------------------------------------------------------- */

static uint32_t get(uint64_t addr, unsigned n, unsigned endian)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v |= (uint32_t)ram[addr - BASE + i] << 8 * (endian == UAM_ACC_BE ? n - 1 - i : i);
    return v;
}

#define COLOR2 (BASE + 0x40000)
#define DEPTH2 (BASE + 0xC0000)

/* Triangles, clears, tests and blending, into linear surfaces and into swizzled ones. */
static void test_targets(void)
{
    where = "targets";
    static const uint8_t formats[] = { UAM_GFX_A8R8G8B8, UAM_GFX_R5G6B5, UAM_GFX_RGBA32F };
    static const uint16_t sizes[][2] = { { 64, 64 }, { 256, 32 }, { 8, 128 }, { 128, 128 }, { 1, 32 }, { 64, 1 } };
    for (unsigned round = 0; round < 180; round++) {
        const unsigned w = sizes[round % 6][0], h = sizes[round % 6][1], f = formats[round / 6 % 3];
        const unsigned size = (unsigned)uam_gfx_format_size(f), zsize = round % 5 < 2 ? 2 : 4;
        uam_gfx_state s[2];
        s[0] = target(w, h);
        s[0].color[0].format = (uint8_t)f;
        s[0].color[0].pitch = w * size;
        s[0].color[0].endian = round & 1 ? UAM_ACC_BE : UAM_ACC_LE;
        s[0].depth = (uam_gfx_surface){ .addr = DEPTH, .pitch = w * zsize, .w = (uint16_t)w, .h = (uint16_t)h,
            .format = zsize == 2 ? UAM_GFX_D16 : UAM_GFX_D24S8, .endian = UAM_ACC_BE };
        s[0].depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_LEQUAL };
        s[0].stencil_test = zsize == 4;
        s[0].stencil[0] = (uam_gfx_stencil){ .func = UAM_GFX_ALWAYS, .mask = 255, .keep = 0x81, .zpass = UAM_GFX_STENCIL_INCR };
        s[0].blend = (uam_gfx_blend){ .on = round >> 1 & 1, .src_rgb = UAM_GFX_BLEND_SRC_ALPHA, .src_a = UAM_GFX_BLEND_ONE,
                                      .dst_rgb = UAM_GFX_BLEND_ONE_MINUS_SRC_ALPHA, .dst_a = UAM_GFX_BLEND_ZERO };
        s[0].color_keep[0] = round % 7 == 3 ? 5 : 0;
        s[0].scissor_on = round % 3 == 0;
        s[0].scissor = (uam_gfx_rect){ (uint16_t)(w / 5), (uint16_t)(h / 7), (uint16_t)(w / 2 + 1), (uint16_t)(h / 2 + 1) };
        s[1] = s[0];
        s[1].color[0].addr = COLOR2;
        s[1].depth.addr = DEPTH2;
        s[1].color[0].layout = s[1].depth.layout = UAM_GFX_SWIZZLED;
        s[1].color[0].pitch = s[1].depth.pitch = 0;
        memset(ram, 0x11, 0x100000);
        float v[12][2][4], rgba[4];
        for (unsigned i = 0; i < 96; i++) {
            float *at = &v[0][0][0] + i;
            *at = (float)below(1025) / 1024;
            if (i % 8 < 2)
                *at = *at * 3 - 1.5f;
            if (i % 8 == 3)
                *at = 1;
        }
        for (unsigned i = 0; i < 4; i++)
            rgba[i] = (float)below(256) / 255;
        uam_gfx_counts c[2];
        for (unsigned k = 0; k < 2; k++) {
            CHECK(uam_gfx_clear(G, &s[k], UAM_GFX_CLEAR_COLOR(0) | UAM_GFX_CLEAR_DEPTH, rgba, 0xF0F0F0F0) == UAM_OK, "clear");
            CHECK(uam_gfx_draw(G, &s[k], NULL, NULL, NULL, &(uam_gfx_draw_info){ .count = 12, .ninputs = 2,
                  .inputs = v[0][0] }, &c[k]) == UAM_OK, "draw");
        }
        CHECK(!memcmp(&c[0], &c[1], sizeof c[0]), "counts");
        unsigned wrong = 0;
        for (unsigned y = 0; y < h; y++)
            for (unsigned x = 0; x < w; x++) {
                wrong += memcmp(ram + (y * w + x) * size, ram + (COLOR2 - BASE) + place(x, y, w, h) * size, size) != 0;
                wrong += memcmp(ram + (DEPTH - BASE) + (y * w + x) * zsize,
                                ram + (DEPTH2 - BASE) + place(x, y, w, h) * zsize, zsize) != 0;
            }
        CHECK(!wrong, "round %u: %u x %u, format %u: %u pixels differ", round, w, h, f, wrong);
        CHECK(ram[COLOR2 - BASE + w * h * size] == 0x11 && ram[DEPTH2 - BASE + w * h * zsize] == 0x11, "past the end");
        static uint32_t out[2][128 * 128];
        const uam_gfx_rect r = { (uint16_t)(w / 3), (uint16_t)(h / 3), (uint16_t)(w - w / 3), (uint16_t)(h - h / 3) };
        for (unsigned k = 0; k < 2; k++)
            CHECK(uam_gfx_read(G, &s[k].color[0], &r, out[k], (size_t)r.w * 4) == UAM_OK, "read");
        CHECK(!memcmp(out[0], out[1], (size_t)r.w * r.h * 4), "round %u: read back", round);
    }
    /* what cannot be read is not written */
    uam_gfx_state s = target(4, 4);
    s.color[0].format = UAM_GFX_A8R8G8B8;
    s.color[0].layout = UAM_GFX_SWIZZLED;
    memset(ram, 0x11, 128);
    bad_lo = BASE + 32;                     /* pixels 8 to 15: the lower half */
    bad_hi = BASE + 64;
    uam_gfx_counts c;
    CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &full_draw, &c) == UAM_ERR_FAULT && c.faults == 4 && c.fault_addr == BASE + 32,
          "%llu faults, %llx", (unsigned long long)c.faults, (unsigned long long)c.fault_addr);
    bad_lo = bad_hi = 0;
    CHECK(get(BASE + 28, 4, UAM_ACC_LE) == 0xFFFFFFFF && get(BASE + 32, 4, UAM_ACC_LE) == 0x11111111, "the halves");
}

static const struct { uint8_t format, size; uint8_t shift[4], bits[4]; } packed[] = {
    { UAM_GFX_A8R8G8B8, 4, { 16, 8, 0, 24 }, { 8, 8, 8, 8 } }, { UAM_GFX_A8B8G8R8, 4, { 0, 8, 16, 24 }, { 8, 8, 8, 8 } },
    { UAM_GFX_R8G8B8A8, 4, { 24, 16, 8, 0 }, { 8, 8, 8, 8 } }, { UAM_GFX_B8G8R8A8, 4, { 8, 16, 24, 0 }, { 8, 8, 8, 8 } },
    { UAM_GFX_R5G6B5, 2, { 11, 5, 0, 0 }, { 5, 6, 5, 0 } }, { UAM_GFX_A1R5G5B5, 2, { 10, 5, 0, 15 }, { 5, 5, 5, 1 } },
    { UAM_GFX_R5G5B5A1, 2, { 11, 6, 1, 0 }, { 5, 5, 5, 1 } }, { UAM_GFX_A4R4G4B4, 2, { 8, 4, 0, 12 }, { 4, 4, 4, 4 } },
};

/* Factor f for component i, from the drawn colour, the stored one and the constant, all of 0..255. */
static int factor(unsigned f, unsigned i, const int s[4], const int d[4], const int c[4])
{
    const int v[] = { 0, 255, s[i], 255 - s[i], s[3], 255 - s[3], d[i], 255 - d[i], d[3], 255 - d[3], c[i], 255 - c[i],
                      c[3], 255 - c[3], i == 3 ? 255 : s[3] + d[3] < 255 ? s[3] : 255 - d[3] };
    return v[f];
}

static void test_packed(void)
{
    where = "packed targets";
    /* words by hand: 0.5 is 128, 16, 32, 8 and 1 (15.5, 31.5, 7.5 and 0.5, a tie up) */
    static const uint32_t hand[8][2] = {
        { 0x80FF4000, 0xFF8080FF }, { 0x800040FF, 0xFFFF8080 }, { 0xFF400080, 0x8080FFFF }, { 0x0040FF80, 0xFF8080FF },
        { 0xFA00, 0x841F }, { 0xFD00, 0xC21F }, { 0xFA01, 0x843F }, { 0x8F40, 0xF88F } };
    for (unsigned f = 0; f < 8; f++)
        for (unsigned be = 0; be < 2; be++) {
            uam_gfx_state s = target(1, 1);
            s.color[0].format = packed[f].format;
            s.color[0].endian = be ? UAM_ACC_BE : UAM_ACC_LE;
            CHECK(uam_gfx_clear(G, &s, 1, (const float[4]){ 1, 64 / 255.0f, 0, 0.5f }, 0) == UAM_OK, "clear");
            CHECK(get(BASE, packed[f].size, s.color[0].endian) == hand[f][0], "format %u: %x", packed[f].format,
                  get(BASE, packed[f].size, s.color[0].endian));
            CHECK(uam_gfx_clear(G, &s, 1, (const float[4]){ 0.5f, 0.5f, 1, 1 }, 0) == UAM_OK, "clear");
            CHECK(get(BASE, packed[f].size, s.color[0].endian) == hand[f][1], "format %u: %x", packed[f].format,
                  get(BASE, packed[f].size, s.color[0].endian));
        }
    /* reading back: n / 31 and the others brought to 0..255 */
    static const struct { uint8_t format; uint16_t word; uint32_t want; } back[] = {
        { UAM_GFX_R5G6B5, 0x8C23, 0xFF8C8619 },         /* 17/31 139.8, 33/63 133.6, 3/31 24.7 */
        { UAM_GFX_A1R5G5B5, 0x0C3F, 0x001908FF }, { UAM_GFX_R5G5B5A1, 0x8C2F, 0xFF8C84BD },
        { UAM_GFX_A4R4G4B4, 0x3F71, 0x33FF7711 } };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(back); i++) {
        uint32_t out = 0;
        put(BASE, back[i].word, 2, UAM_ACC_LE);
        const uam_gfx_surface t = { .addr = BASE, .pitch = 2, .w = 1, .h = 1, .format = back[i].format, .endian = UAM_ACC_LE };
        CHECK(uam_gfx_read(G, &t, NULL, &out, 4) == UAM_OK && out == back[i].want, "read %u: %08x", i, out);
    }
    /* random states against the rule in docs/gfx.md, by quotients */
    for (unsigned round = 0; round < 60000; round++) {
        const unsigned f = below(8), keep = below(3) ? 0 : below(16);
        uam_gfx_state s = target(1, 1);
        uam_gfx_blend *b = &s.blend;
        s.color[0].format = packed[f].format;
        s.color[0].endian = below(2) ? UAM_ACC_BE : UAM_ACC_LE;
        s.color_keep[0] = (uint8_t)keep;
        b->on = below(8) != 0;
        b->op_rgb = (uint8_t)below(5);
        b->op_a = (uint8_t)below(5);
        b->src_rgb = (uint8_t)below(15);
        b->dst_rgb = (uint8_t)below(15);
        b->src_a = (uint8_t)below(15);
        b->dst_a = (uint8_t)below(15);
        float v[3][2][4];
        int src[4], dst[4], con[4];
        memcpy(v[0][0], full[0][0], sizeof v[0][0]);
        memcpy(v[1][0], full[1][0], sizeof v[1][0]);
        memcpy(v[2][0], full[2][0], sizeof v[2][0]);
        for (unsigned i = 0; i < 4; i++) {
            v[0][1][i] = v[1][1][i] = v[2][1][i] = (float)below(4097) / 4096;
            b->constant[i] = (float)below(4097) / 4096;
            src[i] = (int)floor((double)v[0][1][i] * 255 + 0.5);
            con[i] = (int)floor((double)b->constant[i] * 255 + 0.5);
        }
        const uint32_t old = packed[f].size == 4 ? rnd() : rnd() & 0xFFFF;
        put(BASE, old, packed[f].size, s.color[0].endian);
        for (unsigned i = 0; i < 4; i++) {
            const uint32_t one = (1u << packed[f].bits[i]) - 1;
            dst[i] = one ? (int)floor((old >> packed[f].shift[i] & one) * 255.0 / one + 0.5) : 255;
        }
        uint32_t want = old;
        for (unsigned i = 0; i < 4; i++) {
            const uint32_t one = (1u << packed[f].bits[i]) - 1;
            if (!one || keep >> i & 1)
                continue;
            const double S = floor((double)v[0][1][i] * one + 0.5), D = old >> packed[f].shift[i] & one;
            const unsigned op = i < 3 ? b->op_rgb : b->op_a;
            const double x = S * factor(i < 3 ? b->src_rgb : b->src_a, i, src, dst, con) / 255;
            const double y = D * factor(i < 3 ? b->dst_rgb : b->dst_a, i, src, dst, con) / 255;
            double r = !b->on ? S : op == 0 ? x + y : op == 1 ? x - y : op == 2 ? y - x : op == 3 ? fmin(S, D) : fmax(S, D);
            r = floor(fmin(fmax(r, 0), one) + 0.5);
            want = (want & ~(one << packed[f].shift[i])) | (uint32_t)r << packed[f].shift[i];
        }
        CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &(uam_gfx_draw_info){ .count = 3, .ninputs = 2, .inputs = v[0][0] },
              NULL) == UAM_OK, "draw");
        const uint32_t got = get(BASE, packed[f].size, s.color[0].endian);
        CHECK(got == want, "round %u, format %u: %x over %x, want %x", round, packed[f].format, got, old, want);
        /* a clear keeps the same components */
        put(BASE, old, packed[f].size, s.color[0].endian);
        uint32_t clear = old;
        for (unsigned i = 0; i < 4; i++)
            if (!(keep >> i & 1))
                clear |= ((1u << packed[f].bits[i]) - 1) << packed[f].shift[i];
        CHECK(uam_gfx_clear(G, &s, 1, (const float[4]){ 1, 1, 1, 1 }, 0) == UAM_OK &&
              get(BASE, packed[f].size, s.color[0].endian) == clear, "clear, format %u", packed[f].format);
    }
}

/* ---- compressed blocks ---------------------------------------------------------------------------- */

static void block(uint64_t at, const uint8_t *bytes, unsigned n) { memcpy(ram + (at - BASE), bytes, n); }

static void test_blocks(void)
{
    where = "blocks";
    float out[4];
    CHECK(uam_gfx_format_size(UAM_GFX_BC1) == 8 && uam_gfx_format_size(UAM_GFX_BC2) == 16 &&
          uam_gfx_format_size(UAM_GFX_BC3) == 16 && uam_gfx_format_block(UAM_GFX_BC1) == 4 &&
          uam_gfx_format_block(UAM_GFX_L8) == 1 && uam_gfx_format_block(UAM_GFX_D16) == 1 &&
          uam_gfx_format_block(0) == 0 && uam_gfx_format_block(200) == 0, "sizes");
    /* Endpoints 0xF81F (31, 0, 31) and 0x07E3 (0, 63, 3); rows 0123, 3210, 0000, 1111. */
    static const uint8_t four[8] = { 0x1F, 0xF8, 0xE3, 0x07, 0xE4, 0x1B, 0x00, 0x55 };
    const float c4[4][4] = { { 1, 0, 1, 1 }, { 0, 1, 3 / 31.0f, 1 },
        { 62 / 93.0f, 63 / 189.0f, 65 / 93.0f, 1 }, { 31 / 93.0f, 126 / 189.0f, 37 / 93.0f, 1 } };
    /* the same the other way round: the first is not above the second, so three colours */
    static const uint8_t three[8] = { 0xE3, 0x07, 0x1F, 0xF8, 0xE4, 0x1B, 0x00, 0x55 };
    const float c3[4][4] = { { 0, 1, 3 / 31.0f, 1 }, { 1, 0, 1, 1 }, { 0.5f, 0.5f, 34 / 62.0f, 1 }, { 0, 0, 0, 0 } };
    static const uint8_t rows[4][4] = { { 0, 1, 2, 3 }, { 3, 2, 1, 0 }, { 0, 0, 0, 0 }, { 1, 1, 1, 1 } };
    uam_gfx_texture t = texture(UAM_GFX_BC1, 4, 4);
    t.pitch = 8;
    for (unsigned way = 0; way < 2; way++) {
        block(TEX, way ? three : four, 8);
        for (unsigned be = 0; be < 2; be++)
            for (unsigned i = 0; i < 16; i++) {
                const float *w = (way ? c3 : c4)[rows[i / 4][i % 4]];
                t.endian = be ? UAM_ACC_BE : UAM_ACC_LE;            /* a block is bytes */
                texel(t, 0, i % 4, i / 4, out);
                IS(out, w[0], w[1], w[2], w[3]);
            }
    }
    /* equal endpoints are three colours too */
    block(TEX, (const uint8_t[]){ 0x23, 0x8C, 0x23, 0x8C, 0xE4, 0, 0, 0 }, 8);
    texel(t, 0, 2, 0, out);
    IS(out, 17 / 31.0f, 33 / 63.0f, 3 / 31.0f, 1.0f);
    texel(t, 0, 3, 0, out);
    IS(out, 0.0f, 0.0f, 0.0f, 0.0f);

    /* BC2: 4 bits a texel, row by row, the left one lowest; always four colours */
    static const uint8_t explicit_a[8] = { 0x10, 0x32, 0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE };
    t = texture(UAM_GFX_BC2, 4, 4);
    t.pitch = 16;
    block(TEX, explicit_a, 8);
    block(TEX + 8, three, 8);
    for (unsigned i = 0; i < 16; i++) {
        /* c4 with the endpoints changed over */
        const float *w = c4[rows[i / 4][i % 4] ^ 1];
        texel(t, 0, i % 4, i / 4, out);
        IS(out, w[0], w[1], w[2], (float)i / 15);
    }
    /* BC3: codes 0 to 7, then 7 to 0, in 48 bits: 0xFAC688 and 0x053977, low byte first */
    static const uint8_t codes[6] = { 0x88, 0xC6, 0xFA, 0x77, 0x39, 0x05 };
    t.format = UAM_GFX_BC3;
    for (unsigned way = 0; way < 2; way++) {
        const unsigned a0 = way ? 10 : 220, a1 = way ? 220 : 10;
        const float want[2][8] = {
            { 220 / 255.0f, 10 / 255.0f, 190 / 255.0f, 160 / 255.0f, 130 / 255.0f, 100 / 255.0f, 70 / 255.0f, 40 / 255.0f },
            { 10 / 255.0f, 220 / 255.0f, 52 / 255.0f, 94 / 255.0f, 136 / 255.0f, 178 / 255.0f, 0, 1 } };
        ram[TEX - BASE] = (uint8_t)a0;
        ram[TEX - BASE + 1] = (uint8_t)a1;
        block(TEX + 2, codes, 6);
        for (unsigned i = 0; i < 16; i++) {
            texel(t, 0, i % 4, i / 4, out);
            CHECK(bits(out[3]) == bits(want[way][i < 8 ? i : 15 - i]), "BC3 way %u, %u: %.9g", way, i, (double)out[3]);
        }
    }
    /* values between two integers of 0..255 stay there: 1/7 and 1/5 of a step */
    ram[TEX - BASE] = 1;
    ram[TEX - BASE + 1] = 0;
    texel(t, 0, 2, 0, out);
    CHECK(bits(out[3]) == bits(6 / 1785.0f), "sevenths: %.9g", (double)out[3]);
    ram[TEX - BASE] = 0;
    ram[TEX - BASE + 1] = 1;
    texel(t, 0, 2, 0, out);
    CHECK(bits(out[3]) == bits(1 / 1275.0f), "fifths: %.9g", (double)out[3]);

    /* a filter between two blocks: half of (31, 0, 31) and half of (17, 33, 3) */
    t = texture(UAM_GFX_BC1, 8, 4);
    t.pitch = 16;
    t.mag = UAM_GFX_FILTER_LINEAR;
    block(TEX, (const uint8_t[]){ 0x1F, 0xF8, 0, 0, 0, 0, 0, 0 }, 8);
    block(TEX + 8, (const uint8_t[]){ 0x23, 0x8C, 0, 0, 0, 0, 0, 0 }, 8);
    sample(&t, 0.5f, 0.5f, 0, 0, out);
    IS(out, 48 / 62.0f, 33 / 126.0f, 34 / 62.0f, 1.0f);
    /* the border: rounded as an endpoint, its alpha to the format's bits */
    static const struct { uint8_t format; float a; } edge[] = {
        { UAM_GFX_BC1, 1 }, { UAM_GFX_BC2, 9 / 15.0f }, { UAM_GFX_BC3, 153 / 255.0f } };
    for (unsigned i = 0; i < 3; i++) {
        t = texture(edge[i].format, 4, 4);
        t.pitch = 16;
        t.wrap_s = UAM_GFX_WRAP_BORDER;
        memcpy(t.border, (const float[4]){ 0.5f, 0.5f, 0.25f, 0.6f }, sizeof t.border);
        sample(&t, -3, 0, 0, 0, out);
        IS(out, 16 / 31.0f, 32 / 63.0f, 8 / 31.0f, edge[i].a);
    }
}

/* Texel (x, y) of a block, another way: all colours first, fractions of 31 and 63. */
static void model_block(unsigned format, const uint8_t *b, unsigned x, unsigned y, float out[4])
{
    const uint8_t *q = format == UAM_GFX_BC1 ? b : b + 8;
    const unsigned c0 = q[0] + 256u * q[1], c1 = q[2] + 256u * q[3], n = 4 * y + x;
    uint64_t codes = 0;
    for (unsigned i = 0; i < 4; i++)
        codes += (uint64_t)q[4 + i] << 8 * i;
    const unsigned code = (unsigned)(codes / (1ull << 2 * n) % 4);
    const unsigned p[3] = { c0 / 2048, c0 / 32 % 64, c0 % 32 }, r[3] = { c1 / 2048, c1 / 32 % 64, c1 % 32 };
    const bool none = format == UAM_GFX_BC1 && c0 <= c1;
    for (unsigned i = 0; i < 3; i++) {
        const float one = i == 1 ? 63 : 31;
        out[i] = code == 0 ? (float)p[i] / one : code == 1 ? (float)r[i] / one
               : none ? code == 2 ? (float)(p[i] + r[i]) / (2 * one) : 0
               : (float)(code == 2 ? 2 * p[i] + r[i] : p[i] + 2 * r[i]) / (3 * one);
    }
    out[3] = 1;
    if (format == UAM_GFX_BC1) {
        out[3] = none && code == 3 ? 0 : 1;
    } else {
        uint64_t a = 0;
        for (unsigned i = 0; i < 8; i++)
            a += (uint64_t)b[i] << 8 * i;
        if (format == UAM_GFX_BC2) {
            out[3] = (float)(a >> 4 * n & 15) / 15;
        } else {
            const unsigned k = a >> (16 + 3 * n) & 7;
            const float a0 = b[0], a1 = b[1];
            out[3] = k == 0 ? a0 / 255 : k == 1 ? a1 / 255
                   : a0 > a1 ? ((float)(8 - k) * a0 + (float)(k - 1) * a1) / (7 * 255)
                   : k == 6 ? 0 : k == 7 ? 1 : ((float)(6 - k) * a0 + (float)(k - 1) * a1) / (5 * 255);
        }
    }
}

static void test_compressed(void)
{
    where = "compressed images";
    for (unsigned round = 0; round < 900; round++) {
        const unsigned f = UAM_GFX_BC1 + round % 3, layout = round / 3 % 3;
        const unsigned size = f == UAM_GFX_BC1 ? 8 : 16;
        const unsigned w = layout == UAM_GFX_SWIZZLED ? 1u << below(6) : 1 + below(37);
        const unsigned h = layout == UAM_GFX_SWIZZLED ? 1u << below(6) : 1 + below(37);
        uam_gfx_texture t = texture(f, w, h);
        t.layout = (uint8_t)layout;
        t.levels = 9;
        t.pitch = layout == UAM_GFX_LINEAR ? (w + 3) / 4 * size + below(9) : 0;
        t.addr += below(64);
        for (unsigned i = 0; i < 0x3000; i++)
            ram[TEX - BASE + i] = (uint8_t)(below(4) ? rnd() : 0);
        /* the bytes of all levels, and no other */
        uint64_t at[9], end = t.addr;
        unsigned n = 0;
        for (unsigned lw = w, lh = h;; lw = lw / 2 ? lw / 2 : 1, lh = lh / 2 ? lh / 2 : 1) {
            const unsigned bw = (lw + 3) / 4, bh = (lh + 3) / 4;
            at[n++] = end;
            end += layout == UAM_GFX_LINEAR ? bh * t.pitch : bw * bh * size;
            if (lw == 1 && lh == 1)
                break;
        }
        ok_lo = t.addr;
        ok_hi = end;
        for (unsigned i = 0; i < 60; i++) {
            const unsigned l = below(n), lw = w >> l ? w >> l : 1, lh = h >> l ? h >> l : 1;
            const unsigned x = below(lw), y = below(lh), bw = (lw + 3) / 4, bh = (lh + 3) / 4;
            const uint64_t from = at[l] + (layout == UAM_GFX_LINEAR ? y / 4 * t.pitch + x / 4 * size
                : (layout == UAM_GFX_PACKED ? y / 4 * bw + x / 4 : place(x / 4, y / 4, bw, bh)) * size);
            float got[4], want[4];
            texel(t, l, x, y, got);
            model_block(f, ram + (from - BASE), x % 4, y % 4, want);
            CHECK(!memcmp(got, want, sizeof got), "round %u, format %u, layout %u, %u x %u, level %u, %u %u: %g %g %g %g, "
                  "want %g %g %g %g", round, f, layout, w, h, l, x, y, (double)got[0], (double)got[1], (double)got[2],
                  (double)got[3], (double)want[0], (double)want[1], (double)want[2], (double)want[3]);
        }
        ok_lo = BASE;
        ok_hi = BASE + sizeof ram;
    }
    /* a block that cannot be read is zeros, black and there, and its neighbour is right */
    uam_gfx_texture t = texture(UAM_GFX_BC1, 8, 4);
    t.pitch = 16;
    for (unsigned layout = 0; layout < 3; layout++) {
        float out[4];
        t.layout = (uint8_t)layout;
        memset(ram + (TEX - BASE), 0xFF, 16);
        bad_lo = TEX + 15;
        bad_hi = TEX + 16;
        for (unsigned x = 0; x < 8; x++) {
            sample_op(&t, UAM_GFX_OP_TXL, (const float[4]){ ((float)x + 0.5f) / 8, 0.5f, 0, 0 }, NULL, NULL, out);
            const bool there = x < 4;
            CHECK(last_status == (there ? UAM_OK : UAM_ERR_FAULT) && last_counts.faults == !there &&
                  last_counts.fault_addr == (there ? 0 : TEX + 8), "layout %u, %u: %llx", layout, x,
                  (unsigned long long)last_counts.fault_addr);
            if (there)
                IS(out, 0.0f, 0.0f, 0.0f, 0.0f);        /* code 3 of equal endpoints */
            else
                IS(out, 0.0f, 0.0f, 0.0f, 1.0f);
        }
        bad_lo = bad_hi = 0;
    }
}

/* ---- refusals ----------------------------------------------------------------------------------------- */

static void test_refusals(void)
{
    where = "refusals";
    const uam_gfx_texture good = { .addr = TEX, .w = 16, .h = 8, .format = UAM_GFX_BC1, .endian = UAM_ACC_LE,
                                   .layout = UAM_GFX_SWIZZLED, .shape = UAM_GFX_TEX_2D, .levels = 5 };
    ok_lo = 1;                  /* the target moves about as well, up to 2^64 */
    ok_hi = 0;
#define TRY(status, what) do {                                                                     \
        uam_gfx_state s = target(2, 2);                                                            \
        uam_gfx_surface *c = &s.color[0];                                                          \
        uam_gfx_texture *t = &s.tex[15];                                                           \
        c->layout = UAM_GFX_SWIZZLED;                                                              \
        c->pitch = 0;                                                                              \
        *t = good;                                                                                 \
        what;                                                                                      \
        (void)c;                                                                                   \
        reads = writes = 0;                                                                        \
        roam = true;                                                                               \
        CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &full_draw, NULL) == (status), #what);         \
        CHECK((status) != UAM_ERR_INVALID || !(reads | writes), "no access: " #what);              \
        roam = false;                                                                              \
    } while (0)
#define NO(what)  TRY(UAM_ERR_INVALID, what)
#define YES(what) TRY(UAM_OK, what)
    YES((void)0);
    YES(t->layout = UAM_GFX_PACKED);
    NO(t->layout = UAM_GFX_LINEAR);                     /* it needs a pitch: 4 blocks */
    NO(t->layout = UAM_GFX_LINEAR; t->pitch = 31);
    YES(t->layout = UAM_GFX_LINEAR; t->pitch = 32);
    NO(t->layout = 3);
    NO(t->w = 15);
    NO(t->h = 12);
    NO(t->w = 0);
    NO(t->h = 0);
    NO(t->w = 2 * UAM_GFX_MAX_DIM);
    YES(t->w = 15; t->h = 13; t->layout = UAM_GFX_PACKED);
    NO(t->endian = 0);
    NO(t->format = UAM_GFX_BC3 + 1);
    /* 4 x 2, 2 x 1 and three times one block are 13 of 8 bytes; the last may be memory's last */
    YES(t->addr = UINT64_MAX - (13 * 8 - 1));
    NO(t->addr = UINT64_MAX - (13 * 8 - 2));
    YES(t->addr = UINT64_MAX - (13 * 8 - 1); t->layout = UAM_GFX_PACKED);
    NO(t->addr = UINT64_MAX - (13 * 8 - 2); t->layout = UAM_GFX_PACKED);
    YES(t->addr = UINT64_MAX - (4 * 32 - 1); t->layout = UAM_GFX_LINEAR; t->pitch = 32; t->levels = 2; t->h = 9);
    YES(t->w = t->h = UAM_GFX_MAX_DIM; t->shape = UAM_GFX_TEX_CUBE; t->face_pitch = UINT32_MAX; t->format = UAM_GFX_RGBA32F);
    NO(c->w = 3);
    NO(c->h = 3);
    NO(c->layout = UAM_GFX_PACKED; c->pitch = 32);
    NO(c->layout = UAM_GFX_LINEAR);
    NO(c->format = UAM_GFX_BC1);
    NO(c->format = UAM_GFX_L8);
    NO(c->addr = UINT64_MAX - 62);
    TRY(UAM_ERR_FAULT, c->addr = UINT64_MAX - 63);
#undef TRY
#undef NO
#undef YES
    ok_lo = BASE;
    ok_hi = BASE + sizeof ram;
    uint32_t word[4];
    const uam_gfx_surface bc = { .addr = TEX, .pitch = 64, .w = 2, .h = 2, .format = UAM_GFX_BC2, .endian = UAM_ACC_LE };
    CHECK(uam_gfx_read(G, &bc, NULL, word, 8) == UAM_ERR_INVALID, "reading a block back");
}

/* ---- random draws ------------------------------------------------------------------------------------------ */

static float any_value(void)
{
    switch (below(8)) {
    case 0:  return flt(rnd());
    case 1:  return (float)below(8) - 4;
    default: return ((float)below(65536) - 32768) / 8192;
    }
}

/* The bytes of an image, first and past the last; false: it would be refused. */
static bool extent(const uam_gfx_texture *t, uint64_t *end)
{
    const unsigned size = (unsigned)uam_gfx_format_size(t->format), b = uam_gfx_format_block(t->format);
    unsigned __int128 n = 0, last = 0;
    if (!b || !t->w || !t->h)
        return false;
    for (unsigned l = 0;; l++) {
        const unsigned w = t->w >> l ? t->w >> l : 1, h = t->h >> l ? t->h >> l : 1;
        const uint64_t bw = (w + b - 1) / b, bh = (h + b - 1) / b;
        last = t->layout == UAM_GFX_LINEAR ? n + (bh - 1) * t->pitch + bw * size : n + bw * bh * size;
        n = t->layout == UAM_GFX_LINEAR ? n + (unsigned __int128)bh * t->pitch : last;
        if ((w == 1 && h == 1) || l + 1 >= t->levels)
            break;
    }
    last += t->addr;
    last += t->shape == UAM_GFX_TEX_CUBE ? 5 * (uint64_t)t->face_pitch : 0;
    *end = (uint64_t)last;
    return last <= (unsigned __int128)1 << 64;
}

static uint64_t test_random(unsigned rounds, bool hostile)
{
    where = hostile ? "hostile descriptions" : "random draws";
    rng = 0xD1B54A32D192ED03u;
    static uint32_t back[64 * 64];
    uint64_t h = HASH0;
    unsigned drawn = 0, faults = 0;
    uam_gfx_program *p[2];
    for (unsigned i = 0; i < 2; i++) {
        const uam_gfx_ins in = OP(TEX, TO_O(0, 15), .unit = UNIT, .target = i ? UAM_GFX_TEX_CUBE : UAM_GFX_TEX_2D, SRC(I(0)));
        p[i] = make(UAM_GFX_STAGE_FRAGMENT, &in, 1, NULL, 0);
    }
    for (unsigned i = 0; i < 0x40000; i++)
        ram[TEX - BASE + i] = (uint8_t)rnd();
    roam = hostile;
    for (unsigned round = 0; round < rounds; round++) {
        static const uint8_t formats[] = { UAM_GFX_BC1, UAM_GFX_BC2, UAM_GFX_BC3, UAM_GFX_L8, UAM_GFX_R5G6B5, UAM_GFX_A8R8G8B8 };
        const bool swizzled = below(2);
        const unsigned w = swizzled ? 1u << below(7) : 1 + below(60), ht = swizzled ? 1u << below(7) : 1 + below(60);
        const bool cube = below(4) == 0;
        const unsigned cw = 1u << below(6), ch = 1u << below(6);
        uam_gfx_state s = target(cw, ch);
        s.color[0].format = packed[below(8)].format;
        s.color[0].layout = (uint8_t)below(2);
        s.color[0].endian = below(2) ? UAM_ACC_BE : UAM_ACC_LE;
        uam_gfx_texture *t = &s.tex[UNIT];
        *t = texture(formats[below(6)], w, cube ? w : ht);
        t->shape = cube ? UAM_GFX_TEX_CUBE : UAM_GFX_TEX_2D;
        t->layout = swizzled ? UAM_GFX_SWIZZLED : below(2) ? UAM_GFX_PACKED : UAM_GFX_LINEAR;
        t->pitch = t->layout == UAM_GFX_LINEAR ? t->pitch + below(9) : 0;
        t->face_pitch = below(8192);
        t->levels = (uint8_t)below(8);
        t->mag = (uint8_t)below(2);
        t->min = (uint8_t)below(2);
        t->mip = (uint8_t)below(3);
        t->wrap_s = (uint8_t)below(4);
        t->wrap_t = (uint8_t)below(4);
        t->addr += below(4096);
        for (unsigned i = 0; i < 4; i++)
            t->border[i] = (float)below(256) / 255;
        if (hostile) {
            switch (below(4)) {
            case 0: t->addr = BASE + sizeof ram - below(4096); break;
            case 1: t->addr = UINT64_MAX - below(1u << below(24)); break;
            case 2: t->addr = BASE - below(4096); break;
            default: break;
            }
            if (!below(3))
                t->w = t->h = (uint16_t)(1 + below(20000));
            if (!below(3))
                t->w = t->h = (uint16_t)(1u << below(16));
            if (!below(3))
                t->levels = (uint8_t)rnd();
            if (!below(3))
                t->pitch = rnd() >> below(32);
            if (!below(3))
                t->face_pitch = rnd() >> below(32);
            if (!below(3))
                t->format = (uint8_t)below(30);
            if (!below(6))
                t->layout = (uint8_t)rnd();
        }
        uint64_t end = 0;
        const bool sound = extent(t, &end);
        ok_lo = t->addr;
        ok_hi = end;
        float v[3][2][4];
        for (unsigned i = 0; i < 3; i++) {
            memcpy(v[i][0], full[i][0], sizeof v[i][0]);
            for (unsigned k = 0; k < 4; k++)
                v[i][1][k] = hostile ? any_value() : ((float)below(65536) - 32768) / 8192;
        }
        memset(ram, 0xEE, 64 * 64 * 4);
        uam_gfx_counts c;
        const uam_status st = uam_gfx_draw(G, &s, NULL, p[cube], NULL, &(uam_gfx_draw_info){ .count = 3, .ninputs = 2,
                                           .inputs = v[0][0] }, &c);
        CHECK(st == UAM_OK || (hostile && (st == UAM_ERR_INVALID || st == UAM_ERR_FAULT)), "round %u: %s", round, uam_status_str(st));
        CHECK(st == UAM_ERR_INVALID || t->format == 0 || sound, "round %u: an image past 2^64 was taken", round);
        drawn += st != UAM_ERR_INVALID;
        faults += st == UAM_ERR_FAULT;
        h = hash(h, ram, 64 * 64 * 4);
        ok_lo = BASE;
        ok_hi = BASE + sizeof ram;
        CHECK(uam_gfx_read(G, &s.color[0], NULL, back, 64 * 4) == UAM_OK, "read back");
        for (unsigned y = 0; y < s.color[0].h; y++)
            h = hash(h, back + y * 64, s.color[0].w * 4u);
    }
    if (hostile) {
        printf("hostile descriptions: %u of %u drawn, %u with faults\n", drawn, rounds, faults);
        CHECK(drawn > rounds / 5 && drawn < rounds && faults > rounds / 20, "the descriptions test little");
    }
    roam = false;
    uam_gfx_program_destroy(p[0]);
    uam_gfx_program_destroy(p[1]);
    return h;
}

/* ---- the scene ----------------------------------------------------------------------------------------------- */

/* The nearest of a block's four colours for each of 16 texels (r, g, b of 0..255), as BC1 bytes: the
 * endpoints are the darkest and the lightest texel. */
static void encode_colors(const uint8_t px[16][3], uint8_t out[8])
{
    unsigned lo = 0, hi = 0;
#define SUM(i) (px[i][0] + px[i][1] + px[i][2])
    for (unsigned i = 1; i < 16; i++) {
        lo = SUM(i) < SUM(lo) ? i : lo;
        hi = SUM(i) > SUM(hi) ? i : hi;
    }
#undef SUM
    unsigned e[2];
    for (unsigned i = 0; i < 2; i++) {
        const uint8_t *c = px[i ? lo : hi];
        e[i] = (unsigned)(c[0] / 8) << 11 | (unsigned)(c[1] / 4) << 5 | c[2] / 8;
    }
    if (e[0] < e[1]) {
        const unsigned x = e[0];
        e[0] = e[1];
        e[1] = x;
    }
    uint32_t codes = 0;
    for (unsigned i = 0; i < 16; i++) {
        unsigned best = 0, least = UINT32_MAX;
        for (unsigned k = 0; k < (e[0] == e[1] ? 1 : 4); k++) {
            const int w = k == 0 ? 3 : k == 1 ? 0 : k == 2 ? 2 : 1;
            const int r = (w * (int)(e[0] >> 11) + (3 - w) * (int)(e[1] >> 11)) * 255 / 93 - px[i][0];
            const int g = (w * (int)(e[0] >> 5 & 63) + (3 - w) * (int)(e[1] >> 5 & 63)) * 255 / 189 - px[i][1];
            const int b = (w * (int)(e[0] & 31) + (3 - w) * (int)(e[1] & 31)) * 255 / 93 - px[i][2];
            const unsigned far = (unsigned)(r * r + g * g + b * b);
            if (far < least) {
                least = far;
                best = k;
            }
        }
        codes |= best << 2 * i;
    }
    const uint8_t bytes[8] = { (uint8_t)e[0], (uint8_t)(e[0] >> 8), (uint8_t)e[1], (uint8_t)(e[1] >> 8), (uint8_t)codes,
        (uint8_t)(codes >> 8), (uint8_t)(codes >> 16), (uint8_t)(codes >> 24) };
    memcpy(out, bytes, 8);
}

/* A brick wall, compressed with all its levels, runs off to the left in a swizzled target of 16-bit
 * pixels with a 16-bit depth; on it a round sign with a soft edge (BC3) and a paper with holes (BC1's
 * texels that are not there); a swizzled patch of paint in front. */
static uam_gfx_state scene_sign(void)
{
    memset(ram, 0, sizeof ram);
    uam_gfx_state s = target(256, 128);
    s.color[0].format = UAM_GFX_R5G6B5;
    s.color[0].layout = UAM_GFX_SWIZZLED;
    s.color[0].endian = UAM_ACC_BE;
    s.depth = (uam_gfx_surface){ .addr = DEPTH, .w = 256, .h = 128, .format = UAM_GFX_D16, .endian = UAM_ACC_BE,
                                 .layout = UAM_GFX_SWIZZLED };
    s.viewport = (uam_gfx_viewport){ 0, 128, 256, -128, 0, 1 };
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_LEQUAL };
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0) | UAM_GFX_CLEAR_DEPTH, (const float[4]){ 0.4f, 0.5f, 0.65f, 1 }, 0xFFFF)
          == UAM_OK, "clear");
    uint64_t at = TEX;
    for (unsigned n = 64; n; n /= 2)                        /* 64, 32, ... : the wall */
        for (unsigned b = 0; b < (n + 3) / 4 * ((n + 3) / 4); b++, at += 8) {
            uint8_t px[16][3];
            for (unsigned i = 0; i < 16; i++) {
                const unsigned x = (b % ((n + 3) / 4) * 4 + i % 4) * 64 / n, y = (b / ((n + 3) / 4) * 4 + i / 4) * 64 / n;
                const bool joint = y % 16 < 2 || (x + (y / 16 & 1) * 16) % 32 < 2;
                const unsigned v = joint ? 150 : 90 + (x * 7 + y * 5 + x * y / 3) % 50;
                px[i][0] = (uint8_t)(joint ? v : v + 60);
                px[i][1] = (uint8_t)v;
                px[i][2] = (uint8_t)(joint ? v : v - 20);
            }
            encode_colors((const uint8_t (*)[3])px, ram + (at - BASE));
        }
    const uint64_t sign = at;
    for (unsigned b = 0; b < 9 * 9; b++, at += 16) {        /* 34 x 34 texels in 9 x 9 blocks */
        uint8_t px[16][3], a[16];
        for (unsigned i = 0; i < 16; i++) {
            const int x = 2 * (int)(b % 9 * 4 + i % 4) - 33, y = 2 * (int)(b / 9 * 4 + i / 4) - 33, r = x * x + y * y;
            const bool ring = r > 24 * 24, bar = y > -7 && y < 7 && x > -20 && x < 20;
            px[i][0] = 230;
            px[i][1] = px[i][2] = (uint8_t)(ring ? 30 : bar ? 40 : 230);
            a[i] = (uint8_t)(r < 30 * 30 ? 7 : r > 33 * 33 ? 0 : (33 * 33 - r) * 7 / (33 * 33 - 30 * 30));
        }
        /* alpha n / 7 of 255: codes 1 for 0, 0 for 7, 9 - n between */
        uint64_t code = 0;
        for (unsigned i = 0; i < 16; i++)
            code |= (uint64_t)(a[i] == 0 ? 1u : a[i] == 7 ? 0u : 8u - a[i]) << 3 * i;
        ram[at - BASE] = 255;
        for (unsigned i = 0; i < 6; i++)
            ram[at - BASE + 2 + i] = (uint8_t)(code >> 8 * i);
        encode_colors((const uint8_t (*)[3])px, ram + (at - BASE) + 8);
    }
    const uint64_t paper = at;                              /* one block, three colours and holes */
    block(paper, (const uint8_t[]){ 0x49, 0x4A, 0x9C, 0xEF, 0x57, 0x91, 0x46, 0xD5 }, 8);
    const uint64_t paint = paper + 64;
    for (unsigned i = 0; i < 32 * 8; i++)
        put(paint + 2 * place(i % 32, i / 32, 32, 8), (i % 32 / 4 & 1 ? 0xF000 : 0xC000) | (i % 32 / 2) << 8 | (15 - i / 32) << 4 | 4, 2, UAM_ACC_BE);

    const uam_gfx_ins in = OP(TEX, TO_O(0, 15), .unit = 0, .target = UAM_GFX_TEX_2D, SRC(I(0)));
    uam_gfx_program *fp = make(UAM_GFX_STAGE_FRAGMENT, &in, 1, NULL, 0);
    /* left, bottom, right, top; w at the left and right; z; how often the image */
    static const float quads[4][8] = {
        { -1, -1, 1, 1, 3, 1, 0.9f, 4 }, { -0.35f, -0.35f, 0.2f, 0.65f, 1.5f, 1.25f, 0.8f, 1 },
        { 0.5f, -0.5f, 0.8f, 0.3f, 1.125f, 1.0625f, 0.8f, 1 }, { -0.8f, -0.9f, 0.6f, -0.55f, 1, 1, 0.5f, 1 } };
    const uam_gfx_texture tex[4] = {
        { .addr = TEX, .w = 64, .h = 64, .format = UAM_GFX_BC1, .layout = UAM_GFX_PACKED, .levels = 7, .mip = UAM_GFX_MIP_LINEAR },
        { .addr = sign, .pitch = 9 * 16, .w = 34, .h = 34, .format = UAM_GFX_BC3 },
        { .addr = paper, .w = 4, .h = 4, .format = UAM_GFX_BC1, .layout = UAM_GFX_SWIZZLED },
        { .addr = paint, .w = 32, .h = 8, .format = UAM_GFX_A4R4G4B4, .layout = UAM_GFX_SWIZZLED } };
    for (unsigned q = 0; q < 4; q++) {
        const float *k = quads[q];
        float v[4][2][4];
        for (unsigned i = 0; i < 4; i++) {
            const float w = i & 1 ? k[5] : k[4];
            const float x = i & 1 ? k[2] : k[0], y = i & 2 ? k[3] : k[1];
            memcpy(v[i], (const float[2][4]){ { x * w, y * w, k[6] * w, w },
                   { i & 1 ? k[7] : 0, i & 2 ? 0 : q ? 1 : 2, 0, 1 } }, sizeof v[i]);
        }
        s.tex[0] = tex[q];
        s.tex[0].endian = UAM_ACC_BE;
        s.tex[0].shape = UAM_GFX_TEX_2D;
        s.tex[0].mag = q == 2 ? UAM_GFX_FILTER_NEAREST : UAM_GFX_FILTER_LINEAR;
        s.tex[0].min = UAM_GFX_FILTER_LINEAR;
        s.tex[0].wrap_s = s.tex[0].wrap_t = q ? UAM_GFX_WRAP_CLAMP : UAM_GFX_WRAP_REPEAT;
        s.alpha_test = (uam_gfx_alpha){ q == 2, UAM_GFX_GREATER, 0.5f };
        s.blend = (uam_gfx_blend){ .on = q != 2, .src_rgb = UAM_GFX_BLEND_SRC_ALPHA, .dst_rgb = UAM_GFX_BLEND_ONE_MINUS_SRC_ALPHA };
        uam_gfx_counts c;
        CHECK(uam_gfx_draw(G, &s, NULL, fp, NULL, &(uam_gfx_draw_info){ .prim = UAM_GFX_TRIANGLE_STRIP, .count = 4, .ninputs = 2,
              .inputs = v[0][0] }, &c) == UAM_OK && c.samples > 500, "quad %u", q);
    }
    uam_gfx_program_destroy(fp);
    return s;
}

/* ---- the golden file ----------------------------------------------------------------------------------------------- */

static void golden_text(char *buf, size_t n)
{
    const uint64_t draws = test_random(6000, false);
    const uam_gfx_state s = scene_sign();
    snprintf(buf, n, "sign %016llx %016llx\ndraws %016llx\n", (unsigned long long)hash(HASH0, ram, 256 * 128 * 2),
             (unsigned long long)hash(HASH0, ram + (s.depth.addr - BASE), 256 * 128 * 2), (unsigned long long)draws);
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
    fprintf(fp, "# test_gfx_layout: the scene's colour and depth surfaces; what the random draws gave\n%s", text);
    return fclose(fp) ? 1 : 0;
}

static int write_ppm(const char *dir)
{
    static uint32_t px[256 * 128];
    const uam_gfx_state s = scene_sign();
    char path[4096];
    snprintf(path, sizeof path, "%s/sign.ppm", dir);
    FILE *fp = fopen(path, "wb");
    if (!fp || uam_gfx_read(G, &s.color[0], NULL, px, 256 * 4) != UAM_OK) {
        perror(path);
        return 1;
    }
    fprintf(fp, "P6\n256 128\n255\n");
    for (unsigned k = 0; k < 256 * 128; k++) {
        const uint8_t b[3] = { (uint8_t)(px[k] >> 16), (uint8_t)(px[k] >> 8), (uint8_t)px[k] };
        fwrite(b, 1, 3, fp);
    }
    return fclose(fp) ? 1 : 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2 || argc > 3 || (argc == 3) != (argv[1][0] == '-')) {
        fprintf(stderr, "usage: test_gfx_layout GOLDEN | --write FILE | --ppm DIR\n");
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
    test_order();
    test_images();
    test_targets();
    test_packed();
    test_blocks();
    test_compressed();
    test_refusals();
    test_random(40000, true);
    check_golden(argv[1]);
    uam_gfx_destroy(G);
    printf("test_gfx_layout: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
