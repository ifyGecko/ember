/*
 * test_gfx_index.c - Index buffers of the 3D library (uam/gfx.h, uam_gfx_indices).
 *
 * An indexed draw against the same corners written out one after the other, for every primitive, both
 * sizes and byte orders, a `first`, flat attributes and a vertex program: the same bytes and counts.
 * Which bytes of the buffer are read: those of whole triangles, each once, and none past them.
 * Indices beyond the streams, 32-bit ones that wrap, an index or an element that cannot be read
 * (0, or zeros, and a fault). Refusals. A golden frame (tests/unit/gfx_index_golden.txt).
 *
 *   test_gfx_index GOLDEN | --write FILE | --ppm DIR       (as test_gfx; its top says how to read
 *                                                           a mismatch)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/gfx.h"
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

/* ---- memory ------------------------------------------------------------------------------ */

#define COLOR   0x00000u
#define DEPTH   0x40000u
#define VERTS   0x80000u        /* position and colour, eight floats a vertex */
#define FLATTED 0xA0000u        /* the same corners, one after the other */
#define INDICES 0xC0000u
static uint8_t  ram[0x100000];
static uint8_t  taken[0x10000];         /* how often each byte from INDICES on was read */
static uint64_t bad_lo, bad_hi;

static bool reach(uint64_t addr, size_t n)
{
    return addr < sizeof ram && n <= sizeof ram - addr && (addr + n <= bad_lo || addr >= bad_hi);
}
static bool mem_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    (void)ctx;
    if (!reach(addr, n))
        return false;
    for (size_t i = 0; i < n; i++)
        if (addr + i >= INDICES && addr + i - INDICES < sizeof taken)
            taken[addr + i - INDICES]++;
    memcpy(buf, ram + addr, n);
    return true;
}
static bool mem_write(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    (void)ctx;
    if (!reach(addr, n))
        return false;
    memcpy(ram + addr, buf, n);
    return true;
}

static uam_gfx *G;
static uam_gfx_program *VP;

static uint64_t hash(uint32_t from, size_t n)       /* FNV-1a */
{
    uint64_t h = 0xCBF29CE484222325u;
    for (size_t i = 0; i < n; i++)
        h = (h ^ ram[from + i]) * 0x100000001B3u;
    return h;
}

static uam_gfx_state target(unsigned w, unsigned h, uint64_t verts)
{
    uam_gfx_state s;
    memset(&s, 0, sizeof s);
    memset(ram, 0, VERTS);
    s.ncolor = 1;
    s.color[0] = (uam_gfx_surface){ .addr = COLOR, .pitch = w * 4, .w = (uint16_t)w,
        .h = (uint16_t)h, .format = UAM_GFX_A8R8G8B8, .endian = UAM_ACC_LE };
    s.depth = (uam_gfx_surface){ .addr = DEPTH, .pitch = w * 4, .w = (uint16_t)w,
        .h = (uint16_t)h, .format = UAM_GFX_D24S8, .endian = UAM_ACC_LE };
    s.viewport = (uam_gfx_viewport){ 0, (float)h, (float)w, -(float)h, 0, 1 };
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_GEQUAL };
    for (unsigned i = 0; i < 2; i++)
        s.stream[i] = (uam_gfx_stream){ .addr = verts + 16 * i, .stride = 32,
            .type = UAM_GFX_V_F32, .ncomp = 4, .endian = UAM_ACC_LE };
    return s;
}

static void put_index(unsigned type, unsigned endian, uint32_t i, uint32_t v)
{
    const unsigned size = type == UAM_GFX_INDEX_U16 ? 2 : 4;
    for (unsigned b = 0; b < size; b++)
        ram[INDICES + i * size + b] = (uint8_t)(v >> 8 * (endian == UAM_ACC_BE ? size - 1 - b : b));
}

static uam_gfx_counts draw(const uam_gfx_state *s, const uam_gfx_draw_info *d, uam_status want)
{
    uam_gfx_counts c;
    memset(taken, 0, sizeof taken);
    const uam_status st = uam_gfx_draw(G, s, d->instance ? VP : NULL, NULL, NULL, d, &c);
    CHECK(st == want, "status %d, want %d", (int)st, (int)want);
    return c;
}

/* ---- against the corners written out ----------------------------------------------------------- */

#define NVERTS 200u

static void random_vertices(void)
{
    for (unsigned i = 0; i < NVERTS; i++) {
        float v[8];
        for (unsigned k = 0; k < 8; k++)
            v[k] = k < 3 ? (float)((int)below(2400) - 1200) / 1000 : k == 3 ? 1.0f
                                                                 : (float)below(1000) / 999;
        memcpy(ram + VERTS + i * 32, v, 32);
    }
}

static void test_same(void)
{
    uint64_t drawn = 0;
    for (unsigned mode = 0; mode < 48; mode++) {
        static char name[64];
        const unsigned prim = mode % 3, type = 1 + (mode / 3 & 1);
        const unsigned endian = mode / 6 & 1 ? UAM_ACC_BE : UAM_ACC_LE;
        const uint32_t first = mode / 12 & 1 ? 17 : 0, count = 3 + below(180);
        snprintf(name, sizeof name, "prim %u, type %u, mode %u", prim, type, mode);
        where = name;
        random_vertices();
        for (uint32_t i = 0; i < count; i++) {
            const uint32_t v = below(NVERTS - 17);
            put_index(type, endian, i, v);
            memcpy(ram + FLATTED + i * 32, ram + VERTS + (first + v) * 32, 32);
        }
        uam_gfx_state s = target(120, 90, VERTS);
        s.flat = mode / 24 & 1;
        s.provoking = mode & 1;
        uam_gfx_draw_info d = { .prim = (uint8_t)prim, .count = count, .first = first,
            .instance = mode & 1, .index = { .addr = INDICES, .type = (uint8_t)type,
                                             .endian = (uint8_t)endian } };
        const uam_gfx_counts a = draw(&s, &d, UAM_OK);
        const uint64_t ha = hash(COLOR, 120 * 90 * 4), za = hash(DEPTH, 120 * 90 * 4);
        const uint32_t size = type == UAM_GFX_INDEX_U16 ? 2 : 4;
        const uint32_t used = prim == UAM_GFX_TRIANGLES ? count / 3 * 3 : count;
        for (uint32_t i = 0; i < sizeof taken; i++)
            if (taken[i] != (i < used * size)) {
                CHECK(0, "byte %u of the indices is read %u times", i, taken[i]);
                break;
            }
        s = target(120, 90, FLATTED);
        s.flat = mode / 24 & 1;
        s.provoking = mode & 1;
        d.first = 0;
        d.index = (uam_gfx_indices){ 0 };
        const uam_gfx_counts b = draw(&s, &d, UAM_OK);
        CHECK(a.samples == b.samples && ha == hash(COLOR, 120 * 90 * 4)
              && za == hash(DEPTH, 120 * 90 * 4), "another picture: %llu pixels, %llu written out",
              (unsigned long long)a.samples, (unsigned long long)b.samples);
        drawn += a.samples;
    }
    CHECK(drawn > 200000, "it draws little: %llu", (unsigned long long)drawn);
}

/* ---- edges ---------------------------------------------------------------------------------------- */

static const float corners[3][8] = {
    { -1, -1, 0, 1, 1, 0, 0, 1 }, { 3, -1, 0, 1, 1, 0, 0, 1 }, { -1, 3, 0, 1, 1, 0, 0, 1 },
};

static void test_edges(void)
{
    where = "edges";
    uam_gfx_draw_info d = { .count = 3, .index = { .addr = INDICES, .type = UAM_GFX_INDEX_U32,
                                                   .endian = UAM_ACC_LE } };
    memset(ram + VERTS, 0, 0x1000);
    memcpy(ram + VERTS, corners, sizeof corners);
    uam_gfx_state s = target(8, 8, VERTS);

    /* too few for a triangle: nothing is read */
    d.count = 2;
    CHECK(draw(&s, &d, UAM_OK).samples == 0 && !taken[0], "two indices");
    d.count = 0;
    draw(&s, &d, UAM_OK);

    /* numbers wrap: first + index, modulo 2^32 */
    d.count = 3;
    for (uint32_t i = 0; i < 3; i++)
        put_index(UAM_GFX_INDEX_U32, UAM_ACC_LE, i, i - 5);
    d.first = 5;
    CHECK(draw(&s, &d, UAM_OK).samples == 64, "indices below 0 with a first");
    d.first = 0;

    /* an index far beyond the streams: that element cannot be read, twice for its two inputs */
    for (uint32_t i = 0; i < 3; i++)
        put_index(UAM_GFX_INDEX_U32, UAM_ACC_LE, i, i ? i : 0xFFFFFFFFu);
    uam_gfx_counts c = draw(&s, &d, UAM_ERR_FAULT);
    CHECK(c.faults == 2 && c.fault_addr == VERTS + 0xFFFFFFFFull * 32, "%llu faults, at %llx",
          (unsigned long long)c.faults, (unsigned long long)c.fault_addr);

    /* one index cannot be read: it is 0, those beside it are right */
    for (uint32_t i = 0; i < 3; i++)
        put_index(UAM_GFX_INDEX_U32, UAM_ACC_LE, i, i ? i : 77);
    bad_lo = INDICES + 1;
    bad_hi = INDICES + 2;
    c = draw(&s, &d, UAM_ERR_FAULT);
    CHECK(c.faults == 1 && c.fault_addr == INDICES && c.samples == 64, "%llu faults at %llx, %llu "
          "pixels", (unsigned long long)c.faults, (unsigned long long)c.fault_addr,
          (unsigned long long)c.samples);
    bad_lo = bad_hi = 0;

    /* the buffer runs over the end of the address space */
    d.index.addr = UINT64_MAX - 3;
    memset(ram, 0, 16);
    CHECK(draw(&s, &d, UAM_ERR_FAULT).faults == 1, "one index is at the top, the others at 0");
    d.index.addr = INDICES;

    /* refused, nothing touched */
    memset(ram, 0xA5, 256);
    const float inputs[3 * 8] = { 0 };
    uam_gfx_draw_info r = d;
    r.index.type = 3;
    draw(&s, &r, UAM_ERR_INVALID);
    r = d;
    r.index.endian = 0x55;
    draw(&s, &r, UAM_ERR_INVALID);
    r = d;
    r.ninputs = 2;
    r.inputs = inputs;
    draw(&s, &r, UAM_ERR_INVALID);
    r.index = (uam_gfx_indices){ .endian = 0x55 };      /* no buffer: not looked at */
    CHECK(ram[0] == 0xA5 && ram[255] == 0xA5, "a refused draw changed memory");
    draw(&s, &r, UAM_OK);
}

/* ---- the scene ------------------------------------------------------------------------------------- */

/* A height field of 33 x 33 vertices: a strip a row, its indices running to and fro. */
#define N 33u
static uam_gfx_state scene_hills(void)
{
    uam_gfx_state s = target(256, 192, VERTS);
    const float sky[4] = { 0.2f, 0.3f, 0.5f, 1 };
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0) | UAM_GFX_CLEAR_DEPTH, sky, 0) == UAM_OK,
          "clear");
    for (unsigned y = 0; y < N; y++)
        for (unsigned x = 0; x < N; x++) {
            const float u = (float)x / 16 - 1, v = (float)y / 16 - 1;
            const float h = (1 - u * u) * (1 - v * v) * (float)(3 + (x * 5 + y * 3) % 4) / 6;
            const float w = 2.2f - v, p[8] = { 1.6f * u, 0.9f * h - 0.9f + 0.3f * (v + 1), 0.5f * w,
                                               w, 0.2f + 0.6f * h, 0.3f + 0.6f * h, 0.1f + h * h, 1 };
            memcpy(ram + VERTS + (y * N + x) * 32, p, 32);
        }
    uint64_t samples = 0;
    for (unsigned y = 0; y + 1 < N; y++) {
        const unsigned type = 1 + (y & 1), endian = y & 2 ? UAM_ACC_BE : UAM_ACC_LE;
        for (unsigned x = 0; x < 2 * N; x++)
            put_index(type, endian, x, (x & 1) * N + (y & 1 ? N - 1 - x / 2 : x / 2));
        samples += draw(&s, &(uam_gfx_draw_info){ .prim = UAM_GFX_TRIANGLE_STRIP, .count = 2 * N,
            .first = y * N, .index = { .addr = INDICES, .type = (uint8_t)type,
                                       .endian = (uint8_t)endian } }, UAM_OK).samples;
    }
    CHECK(samples > 10000, "%llu pixels", (unsigned long long)samples);
    return s;
}

static void golden_text(char *buf, size_t n)
{
    where = "golden";
    scene_hills();
    snprintf(buf, n, "hills %016llx %016llx\n", (unsigned long long)hash(COLOR, 256 * 192 * 4),
             (unsigned long long)hash(DEPTH, 256 * 192 * 4));
}

static void check_golden(const char *path)
{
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
    CHECK(!strcmp(got, want), "got\n%sgolden\n%s(how to read this: top of tests/unit/test_gfx.c)",
          got, want);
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
    fprintf(fp, "# test_gfx_index: the scene's colour and depth surfaces\n%s", text);
    return fclose(fp) ? 1 : 0;
}

static int write_ppm(const char *dir)
{
    static uint32_t px[256 * 192];
    const uam_gfx_state s = scene_hills();
    char path[4096];
    snprintf(path, sizeof path, "%s/hills.ppm", dir);
    FILE *fp = fopen(path, "wb");
    if (!fp || uam_gfx_read(G, &s.color[0], NULL, px, 256 * 4) != UAM_OK) {
        perror(path);
        return 1;
    }
    fprintf(fp, "P6\n256 192\n255\n");
    for (unsigned k = 0; k < 256 * 192; k++) {
        const uint8_t b[3] = { (uint8_t)(px[k] >> 16), (uint8_t)(px[k] >> 8), (uint8_t)px[k] };
        fwrite(b, 1, 3, fp);
    }
    return fclose(fp) ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc < 2 || argc > 3 || (argc == 3) != (argv[1][0] == '-')) {
        fprintf(stderr, "usage: test_gfx_index GOLDEN | --write FILE | --ppm DIR\n");
        return 2;
    }
#define MOVE(o, i) { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .dst = (o), .mask = 15,  \
                     .src = { { .file = UAM_GFX_FILE_INPUT, .index = (i), .swz = UAM_GFX_XYZW } } }
    const uam_gfx_ins ins[] = { MOVE(0, 0), MOVE(1, 1) };
    VP = uam_gfx_program_create(&(uam_gfx_code){ .stage = UAM_GFX_STAGE_VERTEX, .ins = ins,
                                                 .nins = 2 }, NULL, 0);
    G = uam_gfx_create(&(uam_gfx_mem){ mem_read, mem_write, NULL });
    if (!G || !VP)
        return 1;
    int rc = 0;
    if (argc == 3) {
        rc = !strcmp(argv[1], "--write") ? write_golden(argv[2])
           : !strcmp(argv[1], "--ppm") ? write_ppm(argv[2]) : 2;
    } else {
        test_same();
        test_edges();
        check_golden(argv[1]);
        printf("test_gfx_index: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    }
    uam_gfx_program_destroy(VP);
    uam_gfx_destroy(G);
    return rc || n_failed;
}
