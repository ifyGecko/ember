/*
 * test_hostile.c - uam-gfx-view's renderer fed bytes that are no stream, or a bad one: whole
 * streams with bytes changed, numbers made huge, pieces cut out, doubled and joined. What the reader
 * lets through is drawn, within limits; nothing may crash, hang or lose the driver (run it under the
 * sanitizers too: docs/gfx-view.md). After it all the renderer still draws a whole stream as before.
 *
 *   test_hostile STREAM...
 * Exit: 0, 1 failed, 77 this machine gives no OpenGL 4.5.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "uam/gfx_stream.h"

#include "gl.h"
#include "render.h"

static uint64_t rng = 0x243F6A8885A308D3u;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}
static uint32_t below(uint32_t n) { return rnd() % n; }

typedef struct {
    uam_gfx_reader *r;
    gv_render      *gpu;
    uam_gfx        *g;
    uint64_t        frames, hash;
} player;

static void quiet(const char *line) { (void)line; }
static void on_reset(void *c) { gv_render_reset(((player *)c)->gpu); }
static void on_memory(void *c, uint64_t addr, uint64_t n) { gv_render_memory(((player *)c)->gpu, addr, n); }
static void on_program(void *c, const uam_gfx_program *p, bool made)
{
    if (!made)
        gv_render_drop(((player *)c)->gpu, p);
}
static void on_clear(void *c, const uam_gfx_state *s, unsigned what, const float rgba[4], uint32_t zs)
{
    gv_render_clear(((player *)c)->gpu, s, what, rgba, zs);
}
static void on_draw(void *c, const uam_gfx_state *s, const uam_gfx_program *vp, const uam_gfx_program *fp,
                    const uam_gfx_consts *k, const uam_gfx_draw_info *d)
{
    gv_render_draw(((player *)c)->gpu, s, vp, fp, k, d);
}
static void on_present(void *c, uint64_t time, const uam_gfx_surface *s)
{
    player *p = c;
    const size_t n = (size_t)s->w * s->h;
    uint32_t *px = calloc(n, 4);
    (void)time;
    gv_render_store(p->gpu, s);
    if (px)
        uam_gfx_read(p->g, s, NULL, px, s->w * (size_t)4);
    for (size_t i = 0; px && i < n; i++)
        p->hash = (p->hash ^ px[i]) * 0x100000001B3u;
    free(px);
    p->frames++;
}

/* Play the bytes. False: the driver is lost. */
static bool play(const uint8_t *bytes, size_t n, uint64_t *hash)
{
    player p = { .hash = 0xCBF29CE484222325u };
    const gv_limits limits = { .gpu_bytes = 48u << 20, .draw_seconds = 0.2 };
    p.r = uam_gfx_reader_create(&(uam_gfx_player){ .ctx = &p, .reset = on_reset, .memory = on_memory,
        .program = on_program, .clear = on_clear, .draw = on_draw, .present = on_present,
        .max_memory = 32u << 20, .max_vertices = 1u << 14 });
    const uam_gfx_mem m = uam_gfx_reader_mem(p.r);
    p.gpu = gv_render_create(&m, &limits, quiet);
    p.g = uam_gfx_create(&m);
    uam_gfx_reader_feed(p.r, bytes, n);
    const bool alive = gv_render_alive(p.gpu);
    uam_gfx_reader_destroy(p.r);        /* first: it tells the renderer of its programs' end */
    gv_render_destroy(p.gpu);
    uam_gfx_destroy(p.g);
    *hash = p.hash;
    return alive;
}

static uint32_t word(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
/* The start of a record picked at random, past the header. */
static size_t record(const uint8_t *b, size_t n)
{
    size_t at = UAM_GFX_STREAM_HEADER, starts[4096];
    unsigned k = 0;
    while (at + 8 <= n && k < 4096) {
        starts[k++] = at;
        at += 8 + (size_t)word(b + at + 4);
    }
    return k ? starts[below(k)] : 0;
}

int main(int argc, char **argv)
{
    char why[300];
    static uint8_t whole[1 << 24], b[1 << 24];
    int failed = 0;
    if (!gv_headless_open(why, sizeof why)) {
        printf("skipped: %s\n", why);
        return 77;
    }
    for (int f = 1; f < argc; f++) {
        FILE *in = fopen(argv[f], "rb");
        /* the first frames are enough, and quick */
        const size_t n = in ? fread(whole, 1, 200000, in) : 0;
        uint64_t before, after, any;
        if (in)
            fclose(in);
        if (!n || !play(whole, n, &before)) {
            printf("FAIL %s: not played\n", argv[f]);
            return 1;
        }
        for (unsigned round = 0; round < 40; round++) {
            const size_t at = record(whole, n);
            const uint32_t len = word(whole + at + 4);
            size_t k = n;
            memcpy(b, whole, n);
            switch (round % 5) {
            case 0:                                         /* bytes anywhere */
                for (unsigned i = 0; i < 1 + round; i++)
                    b[below((uint32_t)n)] = (uint8_t)rnd();
                break;
            case 1:                                         /* a word of a record: large, or odd */
            case 2:
                for (unsigned i = 0; i < 6; i++) {
                    static const uint32_t odd[] = { 0, 1, 0xFFFF, 0x4000, 0x7FFFFFFF, 0xFFFFFFFF, 0x7FC00000,
                                                    0x7F800000, 0x4B000000, 0x01010101 };
                    const size_t to = record(whole, n);
                    const uint32_t l = word(whole + to + 4), v = odd[below(10)];
                    if (l >= 4 && to + 8 + l <= n) {
                        const size_t w = to + 8 + 4 * (size_t)below(l / 4);
                        for (unsigned j = 0; j < (round % 5 == 1 ? 4 : 1 + below(2)); j++)
                            b[w + j] = (uint8_t)(v >> 8 * j);
                    }
                }
                break;
            case 3:                                         /* a record less */
                if (at + 8 + len <= n) {
                    memmove(b + at, b + at + 8 + len, n - at - 8 - len);
                    k = n - 8 - len;
                }
                break;
            default:                                        /* cut, and made-up ones after it */
                k = at + 8 * below(4);
                while (k < at + 4000) {
                    const uint32_t l = 4 * below(80);
                    const uint8_t head[8] = { (uint8_t)(1 + below(16)), 0, 0, 0, (uint8_t)l, (uint8_t)(l >> 8) };
                    memcpy(b + k, head, 8);
                    for (uint32_t i = 0; i < l; i++)
                        b[k + 8 + i] = (uint8_t)(below(3) ? 0 : rnd());
                    k += 8 + l;
                }
                break;
            }
            const clock_t start = clock();
            if (!play(b, k, &any)) {
                printf("FAIL %s, round %u: the driver is lost\n", argv[f], round);
                return 1;
            }
            if (getenv("VERBOSE"))
                printf("%s round %u: %.2f s of CPU\n", argv[f], round, (double)(clock() - start) / CLOCKS_PER_SEC);
        }
        if (!play(whole, n, &after) || before != after) {
            printf("FAIL %s: other frames after the bad ones\n", argv[f]);
            failed = 1;
        }
    }
    gv_headless_close();
    printf("test_hostile: %d streams, %s\n", argc - 1, failed ? "failed" : "ok");
    return failed;
}
