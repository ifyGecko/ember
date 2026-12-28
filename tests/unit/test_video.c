/*
 * test_video.c - Video streams (uam/video.h, REDESIGN 23.9; stage B3): the class, the frame
 * digest, the digest, file and pipe sinks, a device presenting to a sink.
 *
 * The frame digest: one picture in either format and at any stride has one digest; a pixel,
 * the width or the height changed changes it; the top byte of an XRGB8888 pixel does not.
 * The digest sink: every frame's time and digest, the running digest as video.h defines it,
 * the count. The file sink: one binary PPM a frame, named PREFIX<n>.ppm, read back and
 * compared byte for byte with the frame. The pipe sink: to a regular file (every header
 * field and every payload byte), to a pipe of one page that is not read (frames dropped
 * whole, none written in part, the run never blocked), to a pipe whose reader closed (the
 * process lives, frames dropped), to a FIFO with no reader, then a reader, then none, then
 * another (each reader starts at a header). Specs and refusals. The class: never live, no
 * input, no observer, not watched by a recorder, found as "/NAME".
 *
 * A device presenting: an RV32 machine whose program writes a counter into a test device's
 * sixteen pixel registers and, every eighth count, writes its present register, which gives
 * the sink a 4x4 frame at the access's time (uam_device_now). With and without a sink the
 * machine's state digest is the same (a video stream holds nothing a snapshot keeps); two
 * runs present the same frames at the same times; a snapshot taken mid-run and restored runs
 * on to the same state, and the sink, which a restore leaves as it is, gets the same frames
 * again after it; interpreter and JIT; UAM_NEED_DETERMINISTIC takes the world; a world of
 * two such machines on the threaded runner presents what the turn runner does.
 *
 * The VGA presenter (dev/vga.h, on a passive timer, clock.h): RV32 machines of one hart, or
 * two in rounds of 97 on unit-cost cycle clocks, writing pixels into a VGA set to 160 x 100
 * in 256 colours, presented every 1000 ticks; on the instruction clock and on cycle clocks,
 * interpreter and JIT: the guest's state with the presenter is the one without; a frame at
 * every multiple of the period, stamped with it, the picture moving; cut once anywhere the
 * same frames and state; restored from a snapshot at the cut in a new world, the frames
 * after the cut exactly (none lost, none repeated); a world of two on the turn runner and on
 * the threaded runner, in seven runs: the same frames and states.
 */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/dev/vga.h"
#include "uam/isa/riscv.h"
#include "uam/record.h"
#include "uam/snapshot.h"
#include "uam/video.h"
#include "uam/world.h"

static int n_checks, n_failed;
static const char *where = "";

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__, where); \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

static char tmpdir[256];

static uint64_t rng = 0x243F6A8885A308D3u;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}

/* A test picture of w x h: XRGB8888 with junk in the top bytes, at a stride of `pad` pixels
 * more than w; and the same picture as RGB888 bytes, packed. */
typedef struct pic {
    unsigned  w, h;
    uint32_t *xrgb;
    size_t    xstride;   /* bytes */
    uint8_t  *rgb;
} pic;

static pic pic_new(unsigned w, unsigned h, unsigned pad)
{
    pic p = { w, h, calloc((size_t)(w + pad) * h, 4), (size_t)(w + pad) * 4,
              malloc((size_t)w * h * 3) };
    for (unsigned y = 0; y < h; y++)
        for (unsigned x = 0; x < w; x++) {
            uint32_t v = rnd();
            p.xrgb[(size_t)y * (w + pad) + x] = v;   /* the top byte is junk, ignored */
            uint8_t *q = p.rgb + ((size_t)y * w + x) * 3;
            q[0] = (uint8_t)(v >> 16), q[1] = (uint8_t)(v >> 8), q[2] = (uint8_t)v;
        }
    return p;
}

static void pic_free(pic *p)
{
    free(p->xrgb);
    free(p->rgb);
}

static uint64_t mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * UINT64_C(0x9E3779B97F4A7C15);
    return h ^ (h >> 29);
}

/* ---- the frame digest ------------------------------------------------------------------- */

static void test_digest(void)
{
    where = "frame digest";
    static const unsigned sizes[][2] = { { 1, 1 }, { 3, 1 }, { 1, 5 }, { 7, 3 }, { 16, 9 },
                                         { 33, 17 }, { 320, 240 } };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(sizes); k++) {
        const unsigned w = sizes[k][0], h = sizes[k][1];
        pic p = pic_new(w, h, k & 1 ? 3 : 0), q = pic_new(w, h, 0);
        for (unsigned i = 0; i < w * h; i++)   /* q: the same picture, packed, top bytes 0 */
            q.xrgb[i] = p.xrgb[(i / w) * (p.xstride / 4) + i % w] & 0xFFFFFFu;
        const uint64_t a = uam_video_frame_digest(w, h, UAM_PIXEL_XRGB8888, p.xrgb, p.xstride);
        const uint64_t b = uam_video_frame_digest(w, h, UAM_PIXEL_RGB888, p.rgb, (size_t)w * 3);
        const uint64_t c = uam_video_frame_digest(w, h, UAM_PIXEL_XRGB8888, q.xrgb, (size_t)w * 4);
        CHECK(a && a == b && a == c, "%ux%u: XRGB %016llx, RGB %016llx, packed %016llx", w, h,
              ULL(a), ULL(b), ULL(c));
        /* RGB888 at a padded stride */
        const size_t rs = (size_t)w * 3 + 5;
        uint8_t *r = calloc(rs, h);
        for (unsigned y = 0; y < h; y++)
            memcpy(r + y * rs, p.rgb + (size_t)y * w * 3, (size_t)w * 3);
        CHECK(uam_video_frame_digest(w, h, UAM_PIXEL_RGB888, r, rs) == a,
              "%ux%u: RGB at a padded stride", w, h);
        /* An XRGB frame that is not 4-aligned in memory. */
        uint8_t *u = malloc((size_t)w * h * 4 + 1);
        memcpy(u + 1, q.xrgb, (size_t)w * h * 4);
        CHECK(uam_video_frame_digest(w, h, UAM_PIXEL_XRGB8888, u + 1, (size_t)w * 4) == a,
              "%ux%u: unaligned", w, h);
        free(u);
        /* One bit of one pixel, anywhere. */
        const unsigned at = rnd() % (w * h);
        q.xrgb[at] ^= 1u << (rnd() % 24);
        CHECK(uam_video_frame_digest(w, h, UAM_PIXEL_XRGB8888, q.xrgb, (size_t)w * 4) != a,
              "%ux%u: a pixel changed", w, h);
        q.xrgb[at] ^= 0xFF000000u;   /* the top byte: no change from the line above's */
        free(r);
        if (w * h > 1 && w != h) {
            CHECK(uam_video_frame_digest(h, w, UAM_PIXEL_RGB888, p.rgb, (size_t)h * 3) != a,
                  "%ux%u: the sizes swapped", w, h);
        }
        pic_free(&p);
        pic_free(&q);
    }
    uint32_t px = 0;
    CHECK(!uam_video_frame_digest(0, 1, UAM_PIXEL_XRGB8888, &px, 4)
          && !uam_video_frame_digest(1, 1, (uam_pixel_format)7, &px, 4)
          && !uam_video_frame_digest(2, 1, UAM_PIXEL_XRGB8888, &px, 4)
          && !uam_video_frame_digest(1, 1, UAM_PIXEL_XRGB8888, NULL, 4),
          "a frame uam_video_frame refuses has digest 0");
    CHECK(uam_pixel_size(UAM_PIXEL_XRGB8888) == 4 && uam_pixel_size(UAM_PIXEL_RGB888) == 3
          && !uam_pixel_size((uam_pixel_format)0), "pixel sizes");
}

/* ---- the digest sink and the class -------------------------------------------------------- */

static void test_digest_sink(void)
{
    where = "digest sink";
    uam_world *w = uam_world_new();
    uam_video *v = uam_video_open(w, "video", "digest");
    CHECK(v && uam_brick_video(uam_world_find(w, "/video")) == v, "opened, found as /video");
    if (!v)
        return;
    CHECK(!strcmp(uam_brick_type_name(&v->backend.brick), "video-digest"), "its type");
    CHECK(!uam_backend_live(&v->backend) && !uam_backend_is_store(&v->backend),
          "never live, not a store");
    uint8_t byte = 1;
    CHECK(uam_stream_input(&v->backend, 0, &byte, 1) == 0, "no input enters");
    CHECK(uam_stream_add_observer(&v->backend, (uam_stream_observer_fn)(void (*)(void))abort,
                                  NULL) < 0, "no observer of input");
    uint64_t frames = 1, running = 1;
    CHECK(uam_video_digest_get(v, &frames, &running) && frames == 0 && running == 0, "empty");
    uint64_t chain = 0;
    uam_video_mark want[6];
    for (unsigned i = 0; i < 6; i++) {
        pic p = pic_new(5 + i, 4, i);
        const uint64_t t = 1000 * (i + 1) + i;
        const bool rgb = i & 1;
        CHECK(uam_video_frame(v, t, p.w, p.h, rgb ? UAM_PIXEL_RGB888 : UAM_PIXEL_XRGB8888,
                              rgb ? (const void *)p.rgb : p.xrgb, rgb ? p.w * 3 : p.xstride)
              == UAM_OK, "frame %u", i);
        want[i] = (uam_video_mark){ t, uam_video_frame_digest(p.w, p.h, UAM_PIXEL_RGB888, p.rgb,
                                                              p.w * 3) };
        chain = mix(mix(chain, t), want[i].digest);
        pic_free(&p);
    }
    uam_video_mark got[8];
    CHECK(uam_video_digest_marks(v, got, 8) == 6 && !memcmp(got, want, sizeof(want)),
          "each frame's time and digest");
    CHECK(uam_video_digest_marks(v, NULL, 0) == 6 && uam_video_digest_marks(v, got, 2) == 6,
          "the count, whatever is copied");
    CHECK(uam_video_digest_get(v, &frames, &running) && frames == 6 && running == chain,
          "the running digest chains time and digest (%016llx, %016llx)", ULL(running),
          ULL(chain));
    CHECK(uam_video_frames(v) == 6 && uam_video_dropped(v) == 0, "counted, none dropped");
    /* Refused frames: nothing presented. */
    uint32_t px[4] = { 0 };
    CHECK(uam_video_frame(v, 0, 0, 1, UAM_PIXEL_XRGB8888, px, 4) == UAM_ERR_INVALID
          && uam_video_frame(v, 0, 1, 0, UAM_PIXEL_XRGB8888, px, 4) == UAM_ERR_INVALID
          && uam_video_frame(v, 0, UAM_VIDEO_MAX_DIM + 1, 1, UAM_PIXEL_RGB888, px, 1u << 20)
             == UAM_ERR_INVALID
          && uam_video_frame(v, 0, 2, 2, UAM_PIXEL_XRGB8888, px, 7) == UAM_ERR_INVALID
          && uam_video_frame(v, 0, 1, 1, (uam_pixel_format)3, px, 4) == UAM_ERR_INVALID
          && uam_video_frame(v, 0, 1, 1, UAM_PIXEL_XRGB8888, NULL, 4) == UAM_ERR_INVALID
          && uam_video_frame(NULL, 0, 1, 1, UAM_PIXEL_XRGB8888, px, 4) == UAM_ERR_INVALID,
          "malformed frames refused");
    CHECK(uam_video_frames(v) == 6 && uam_video_digest_marks(v, NULL, 0) == 6,
          "a refused frame is not presented");
    /* A second stream of the name is refused; specs. */
    CHECK(!uam_video_open(w, "video", "digest"), "a name taken");
    CHECK(!uam_video_open(w, "v2", "window") && !uam_video_open(w, "v3", "fd:x")
          && !uam_video_open(w, "v4", "fd:") && !uam_video_open(w, "v5", "file:")
          && !uam_video_open(w, "v6", "pipe:") && !uam_video_open(w, "v7", NULL),
          "unknown or empty specs refused");
    int pfd[2];
    if (pipe(pfd) == 0) {
        CHECK(!uam_video_open(w, "v8", "fd:999999"), "a descriptor not open");
        char spec[32];
        snprintf(spec, sizeof(spec), "fd:%d", pfd[0]);
        CHECK(!uam_video_open(w, "v9", spec), "a descriptor open for reading only");
        close(pfd[0]);
        close(pfd[1]);
    }
    CHECK(!uam_video_digest_get(NULL, NULL, NULL), "not a digest sink");
    uam_backend_close(&v->backend);
    CHECK(!uam_world_find(w, "/video"), "closed early");
    uam_world_free(w);
}

/* ---- the file sink ----------------------------------------------------------------------- */

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint8_t *b = malloc(n > 0 ? (size_t)n : 1);
    *len = b && n > 0 ? fread(b, 1, (size_t)n, f) : 0;
    fclose(f);
    return b;
}

static void test_file_sink(void)
{
    where = "file sink";
    uam_world *w = uam_world_new();
    char prefix[300], spec[310], path[340];
    snprintf(prefix, sizeof(prefix), "%s/frame-", tmpdir);
    snprintf(spec, sizeof(spec), "file:%s", prefix);
    uam_video *v = uam_video_open(w, "video", spec);
    CHECK(v && !strcmp(uam_brick_type_name(&v->backend.brick), "video-file"), "opened");
    if (!v)
        return;
    pic p[3];   /* pic_new draws: one a statement */
    p[0] = pic_new(13, 7, 0);
    p[1] = pic_new(320, 240, 2);
    p[2] = pic_new(1, 1, 0);
    for (unsigned i = 0; i < 3; i++) {
        const bool rgb = i == 2;
        CHECK(uam_video_frame(v, 77 + i, p[i].w, p[i].h, rgb ? UAM_PIXEL_RGB888
                              : UAM_PIXEL_XRGB8888, rgb ? (const void *)p[i].rgb : p[i].xrgb,
                              rgb ? p[i].w * 3 : p[i].xstride) == UAM_OK, "frame %u", i);
    }
    for (unsigned i = 0; i < 3; i++) {
        snprintf(path, sizeof(path), "%s%06u.ppm", prefix, i);
        size_t len = 0;
        uint8_t *b = slurp(path, &len);
        char head[64];
        const int hl = snprintf(head, sizeof(head), "P6\n%u %u\n255\n", p[i].w, p[i].h);
        const size_t want = (size_t)hl + (size_t)p[i].w * p[i].h * 3;
        CHECK(b && len == want && !memcmp(b, head, (size_t)hl)
              && !memcmp(b + hl, p[i].rgb, (size_t)p[i].w * p[i].h * 3),
              "%s: %zu bytes, want %zu, the header and every pixel", path, len, want);
        free(b);
        unlink(path);
        pic_free(&p[i]);
    }
    CHECK(uam_video_frames(v) == 3 && uam_video_dropped(v) == 0, "three written");
    uam_world_free(w);
    /* A prefix in a directory that does not exist: frames dropped, the run goes on. */
    w = uam_world_new();
    snprintf(spec, sizeof(spec), "file:%s/none/f", tmpdir);
    v = uam_video_open(w, "video", spec);
    uint32_t px = 0x123456;
    CHECK(v && uam_video_frame(v, 1, 1, 1, UAM_PIXEL_XRGB8888, &px, 4) == UAM_OK
          && uam_video_frame(v, 2, 1, 1, UAM_PIXEL_XRGB8888, &px, 4) == UAM_OK
          && uam_video_dropped(v) == 2, "a file that cannot be written: dropped");
    uam_world_free(w);
}

/* ---- the pipe sink ----------------------------------------------------------------------- */

static uint64_t le(const uint8_t *p, unsigned n)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/* The raw stream `b` (len bytes) holds whole frames, each with its header; *n gets how many,
 * idx[] their indexes, and each payload is checked against the picture its index names
 * (pics[index % npics]) and its time against 10 * index + 3. */
static bool parse_stream(const uint8_t *b, size_t len, const pic *pics, unsigned npics,
                         unsigned *n, uint64_t *idx, unsigned max)
{
    size_t at = 0;
    *n = 0;
    while (at < len) {
        if (len - at < 32 || memcmp(b + at, "UAMV", 4) || le(b + at + 4, 4) != 1)
            return false;
        const uint64_t t = le(b + at + 8, 8), i = le(b + at + 16, 8);
        const uint32_t w = (uint32_t)le(b + at + 24, 4), h = (uint32_t)le(b + at + 28, 4);
        const pic *p = &pics[i % npics];
        if (w != p->w || h != p->h || t != 10 * i + 3 || len - at - 32 < (size_t)w * h * 3
            || memcmp(b + at + 32, p->rgb, (size_t)w * h * 3))
            return false;
        if (*n < max)
            idx[*n] = i;
        (*n)++;
        at += 32 + (size_t)w * h * 3;
    }
    return true;
}

static void present(uam_video *v, const pic *pics, unsigned npics, uint64_t i)
{
    const pic *p = &pics[i % npics];
    (void)uam_video_frame(v, 10 * i + 3, p->w, p->h, UAM_PIXEL_XRGB8888, p->xrgb, p->xstride);
}

static size_t drain(int fd, uint8_t *buf, size_t cap, size_t at)
{
    for (;;) {
        ssize_t n = read(fd, buf + at, cap - at);
        if (n <= 0)
            return at;
        at += (size_t)n;
    }
}

static void test_pipe_sink(void)
{
    where = "pipe sink, file";
    pic pics[3];
    pics[0] = pic_new(9, 5, 1);
    pics[1] = pic_new(64, 64, 0);
    pics[2] = pic_new(2, 3, 0);
    char path[320], spec[330];
    snprintf(path, sizeof(path), "%s/raw", tmpdir);
    snprintf(spec, sizeof(spec), "pipe:%s", path);
    uam_world *w = uam_world_new();
    uam_video *v = uam_video_open(w, "video", spec);
    CHECK(v && !strcmp(uam_brick_type_name(&v->backend.brick), "video-pipe"), "opened");
    for (uint64_t i = 0; v && i < 7; i++)
        present(v, pics, 3, i);
    uam_world_free(w);
    size_t len = 0;
    uint8_t *b = slurp(path, &len);
    unsigned n = 0;
    uint64_t idx[64];
    CHECK(b && parse_stream(b, len, pics, 3, &n, idx, 64) && n == 7,
          "seven frames, every header field and payload byte (%u, %zu bytes)", n, len);
    for (unsigned i = 0; i < n && i < 7; i++)
        CHECK(idx[i] == i, "frame %u's index %llu", i, ULL(idx[i]));
    /* The header, spelt out once. */
    CHECK(b && len >= 32 && !memcmp(b, "UAMV\1\0\0\0\3\0\0\0\0\0\0\0\0\0\0\0\0\0\0\0"
                                       "\x09\0\0\0\x05\0\0\0", 32), "the first header's bytes");
    free(b);
    unlink(path);

    where = "pipe sink, a reader that does not read";
    int pfd[2];
    if (pipe(pfd) != 0)
        return;
#ifdef F_SETPIPE_SZ
    fcntl(pfd[1], F_SETPIPE_SZ, 4096);
#endif
    fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL) | O_NONBLOCK);
    snprintf(spec, sizeof(spec), "fd:%d", pfd[1]);
    w = uam_world_new();
    v = uam_video_open(w, "video", spec);
    CHECK(v != NULL, "fd: opened");
    const size_t cap = 1u << 22;
    uint8_t *buf = malloc(cap);
    size_t got = 0;
    /* 40 frames, a few read now and then: most cannot be written; none is in part. */
    for (uint64_t i = 0; v && i < 40; i++) {
        present(v, pics, 3, i);
        if (i % 13 == 12)
            got = drain(pfd[0], buf, cap, got);
    }
    got = drain(pfd[0], buf, cap, got);
    CHECK(v && uam_video_frames(v) == 40 && uam_video_dropped(v) > 0,
          "frames dropped (%llu of 40)", ULL(uam_video_dropped(v)));
    n = 0;
    CHECK(parse_stream(buf, got, pics, 3, &n, idx, 64) && n > 0
          && n + uam_video_dropped(v) <= 40, "what reached the reader is whole frames (%u)", n);
    for (unsigned i = 1; i < n && i < 64; i++)
        CHECK(idx[i] > idx[i - 1], "indexes rise: a gap is a frame dropped");

    where = "pipe sink, a reader gone";
    close(pfd[0]);
    const uint64_t dropped = uam_video_dropped(v);
    present(v, pics, 3, 40);   /* EPIPE: SIGPIPE is kept from the process */
    present(v, pics, 3, 41);
    CHECK(uam_video_dropped(v) == dropped + 2, "the frames after it dropped");
    sigset_t pend;
    sigpending(&pend);
    CHECK(!sigismember(&pend, SIGPIPE), "no SIGPIPE left pending");
    uam_world_free(w);
    close(pfd[1]);

    where = "pipe sink, a FIFO";
    snprintf(path, sizeof(path), "%s/fifo", tmpdir);
    snprintf(spec, sizeof(spec), "pipe:%s", path);
    CHECK(mkfifo(path, 0600) == 0, "mkfifo");
    w = uam_world_new();
    v = uam_video_open(w, "video", spec);
    CHECK(v != NULL, "opened with no reader, not blocking");
    present(v, pics, 3, 0);
    present(v, pics, 3, 1);
    CHECK(v && uam_video_dropped(v) == 2, "no reader: dropped");
    int rd = open(path, O_RDONLY | O_NONBLOCK);
    present(v, pics, 3, 2);
    present(v, pics, 3, 3);
    got = drain(rd, buf, cap, 0);
    n = 0;
    CHECK(parse_stream(buf, got, pics, 3, &n, idx, 64) && n == 2 && idx[0] == 2 && idx[1] == 3,
          "a reader: the frames from then on (%u)", n);
    close(rd);
    present(v, pics, 3, 4);   /* the reader closed: opened again later */
    present(v, pics, 3, 5);
    rd = open(path, O_RDONLY | O_NONBLOCK);
    present(v, pics, 3, 6);
    got = drain(rd, buf, cap, 0);
    n = 0;
    CHECK(parse_stream(buf, got, pics, 3, &n, idx, 64) && n == 1 && idx[0] == 6,
          "the next reader starts at a header (%u frames)", n);
    CHECK(uam_video_frames(v) == 7 && uam_video_dropped(v) == 4, "counted (%llu dropped)",
          ULL(uam_video_dropped(v)));
    uam_world_free(w);
    close(rd);
    unlink(path);
    free(buf);
    for (unsigned i = 0; i < 3; i++)
        pic_free(&pics[i]);
}

/* ---- a device presenting ------------------------------------------------------------------ */

#define FB_BASE 0x10000u

typedef struct fb {
    uam_device dev;
    uam_video *v;
    uint32_t   px[16];
} fb;

static uam_status fb_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    fb *f = UAM_CONTAINER_OF(d, fb, dev);
    *val = off < 64 ? f->px[off / 4] : 0;
    return UAM_OK;
}

static uam_status fb_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    fb *f = UAM_CONTAINER_OF(d, fb, dev);
    if (off < 64)
        f->px[off / 4] = (uint32_t)val;
    else if (off == 64 && f->v)
        uam_video_frame(f->v, uam_device_now(d), 4, 4, UAM_PIXEL_XRGB8888, f->px, 16);
    return UAM_OK;
}

static void fb_seal(uam_brick *b)
{
    fb *f = UAM_CONTAINER_OF(uam_device_of(b), fb, dev);
    if (f->v)
        uam_backend_take(&f->v->backend, b);
}

static void fb_save(uam_brick *b, uam_state_writer *w)
{
    fb *f = UAM_CONTAINER_OF(uam_device_of(b), fb, dev);
    uam_state_put_bytes(w, f->px, sizeof(f->px));
}

static void fb_restore(uam_brick *b, uam_state_reader *r)
{
    fb *f = UAM_CONTAINER_OF(uam_device_of(b), fb, dev);
    uam_state_get_bytes(r, f->px, sizeof(f->px));
}

static const uam_device_ops fb_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,fb", .seal = fb_seal, .save = fb_save,
               .restore = fb_restore },
    .read = fb_read, .write = fb_write,
};

/* t0 = FB_BASE; loop: t1++; fb[t1 % 16] = t1; every eighth: present; */
static const uint32_t fb_code[] = {
    0x000102B7u, 0x00000313u, 0x00130313u, 0x00F37393u, 0x00239393u, 0x00728E33u,
    0x006E2023u, 0x00737E93u, 0xFE0E94E3u, 0x0462A023u, 0xFE1FF06Fu,
};

/* Machine `name` of w: RAM with the program, the test device, presenting to v (NULL: none). */
static uam_machine *fb_machine(uam_world *w, const char *name, uam_video *v, bool jit)
{
    uam_machine *m = uam_machine_new(w, name);
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32))
        return NULL;
    uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1u << 16);
    memcpy(uam_bus_region(uam_machine_bus(m), "ram")->host, fb_code, sizeof(fb_code));
    fb *f = uam_device_new(m, "fb", sizeof(fb), &fb_ops);
    if (!f)
        return NULL;
    f->v = v;
    uam_space_map_device(uam_machine_space(m), &f->dev, FB_BASE, 0x100, NULL);
    uam_machine_set_reset_pc(m, 0);
    if (jit)
        uam_machine_set_jit(m, true);
    return m;
}

static uint64_t digest_of_machine(uam_machine *m)
{
    uam_snapshot *s = NULL;
    if (uam_snapshot_take(m, &s) != UAM_OK)
        return 0;
    const uint64_t d = uam_snapshot_digest(s);
    uam_snapshot_free(s);
    return d;
}

static void test_presenting(bool jit)
{
    where = jit ? "a device presenting, JIT" : "a device presenting, interpreter";
    enum { RUN = 20000 };
    /* Without a sink. */
    uam_world *w0 = uam_world_new();
    uam_machine *m0 = fb_machine(w0, "main", NULL, jit);
    CHECK(m0 && uam_world_seal(w0) == UAM_OK, "sealed without a sink");
    if (!m0)
        return;
    uam_machine_run(m0, RUN);
    const uint64_t plain = digest_of_machine(m0);
    uam_world_free(w0);

    /* With a digest sink, twice. */
    uam_video_mark *marks[2] = { NULL, NULL };
    size_t nm[2] = { 0, 0 };
    uint64_t run_d[2] = { 0, 0 };
    for (unsigned k = 0; k < 2; k++) {
        uam_world *w = uam_world_new();
        uam_video *v = uam_video_digest_create(w, "video");
        uam_machine *m = fb_machine(w, "main", v, jit);
        CHECK(m && uam_world_seal(w) == UAM_OK, "sealed with a sink");
        if (!m)
            return;
        CHECK(uam_backend_taker(&v->backend) == uam_machine_find(m, "fb"), "the device took it");
        CHECK(uam_world_require(w, UAM_NEED_DETERMINISTIC, "test") == UAM_OK,
              "UAM_NEED_DETERMINISTIC takes a video stream");
        uam_machine_run(m, RUN);
        CHECK(digest_of_machine(m) == plain, "the state digest is the one without a sink");
        nm[k] = uam_video_digest_marks(v, NULL, 0);
        marks[k] = calloc(nm[k] + 1, sizeof(uam_video_mark));
        uam_video_digest_marks(v, marks[k], nm[k]);
        uam_video_digest_get(v, NULL, &run_d[k]);
        uam_world_free(w);
    }
    CHECK(nm[0] > 100 && nm[0] == nm[1] && !memcmp(marks[0], marks[1], nm[0] * sizeof(**marks))
          && run_d[0] == run_d[1], "two runs, the same frames at the same times (%zu)", nm[0]);
    for (size_t i = 1; i < nm[0]; i++)
        if (marks[0][i].time <= marks[0][i - 1].time) {
            CHECK(false, "frame %zu's time does not rise", i);
            break;
        }

    /* A recorder neither watches nor names it. */
    {
        uam_world *w = uam_world_new();
        uam_video *v = uam_video_digest_create(w, "video");
        uam_machine *m = fb_machine(w, "main", v, jit);
        uam_recorder *rec = uam_world_add_recorder(w, "rec", "/dev/null");
        CHECK(m && rec && uam_world_seal(w) == UAM_OK, "sealed with a recorder");
        CHECK(rec && uam_recorder_watch_all(rec) == 0
              && uam_recorder_watch(rec, &v->backend) != UAM_OK, "a recorder does not watch it");
        uam_world_free(w);
    }

    /* A snapshot mid-run, restored: the machine runs on to the same state, and the sink's
     * chain is state (backend.h, Media chains): back to the snapshot's, then on to the
     * uncut run's, its marks those of the uncut run. */
    uam_world *w = uam_world_new();
    uam_video *v = uam_video_digest_create(w, "video");
    uam_machine *m = fb_machine(w, "main", v, jit);
    CHECK(m && uam_world_seal(w) == UAM_OK, "sealed");
    if (!m)
        return;
    uam_snapshot *s0 = NULL;
    CHECK(uam_snapshot_take(m, &s0) == UAM_OK, "a snapshot before any frame");
    uam_machine_run(m, RUN / 2);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "snapshot mid-run");
    const size_t at = uam_video_digest_marks(v, NULL, 0);
    uint64_t at_n = 0, at_d = 0;
    uam_video_digest_get(v, &at_n, &at_d);
    CHECK(at > 0 && at_n == at, "frames before the snapshot (%zu)", at);
    uam_machine_run(m, RUN - RUN / 2);
    const uint64_t end1 = digest_of_machine(m);
    const size_t n1 = uam_video_digest_marks(v, NULL, 0);
    CHECK(end1 == plain && n1 == nm[0], "split by a snapshot: as one run");
    CHECK(s && uam_snapshot_restore(m, s) == UAM_OK, "restored");
    uint64_t r_n = 0, r_d = 0;
    uam_video_digest_get(v, &r_n, &r_d);
    CHECK(r_n == at_n && r_d == at_d && uam_video_digest_marks(v, NULL, 0) == at,
          "a restore puts the digest sink at the snapshot's chain (%llu frames, %zu marks)",
          (unsigned long long)r_n, uam_video_digest_marks(v, NULL, 0));
    uam_machine_run(m, RUN - RUN / 2);
    CHECK(digest_of_machine(m) == plain, "run on from the snapshot: the same state");
    const size_t n2 = uam_video_digest_marks(v, NULL, 0);
    uam_video_mark *all = calloc(n2 + 1, sizeof(*all));
    uam_video_digest_marks(v, all, n2);
    uint64_t e_d = 0;
    uam_video_digest_get(v, NULL, &e_d);
    CHECK(n2 == nm[0] && !memcmp(all, marks[0], n2 * sizeof(*all)) && e_d == run_d[0],
          "run on from the restore: the uncut run's frames and digest (%zu of %zu)", n2, nm[0]);
    free(all);
    /* The snapshot before any frame holds no chain: restored, the sink has presented
     * nothing, and runs on to the uncut run's. */
    CHECK(s0 && uam_snapshot_restore(m, s0) == UAM_OK, "restored to the start");
    uam_video_digest_get(v, &r_n, &r_d);
    CHECK(r_n == 0 && r_d == 0 && uam_video_digest_marks(v, NULL, 0) == 0,
          "a snapshot without the chain: nothing presented");
    uam_machine_run(m, RUN);
    uam_video_digest_get(v, &r_n, &r_d);
    CHECK(r_n == nm[0] && r_d == run_d[0], "and on to the uncut run's chain");
    /* Saved to a file and loaded into another world: the chain goes with it, the marks of
     * the frames before it are not there (they begin at the restored count). */
    char path[300];
    snprintf(path, sizeof(path), "%s/chain.snap", tmpdir);
    CHECK(uam_snapshot_save(s, path) == UAM_OK, "saved");
    uam_snapshot *sl = NULL;
    CHECK(uam_snapshot_load(path, &sl) == UAM_OK, "loaded");
    unlink(path);
    for (int with_sink = 1; with_sink >= 0; with_sink--) {
        uam_world *w2 = uam_world_new();
        uam_video *v2 = with_sink ? uam_video_digest_create(w2, "video") : NULL;
        uam_machine *m2 = fb_machine(w2, "main", v2, jit);
        CHECK(m2 && uam_world_seal(w2) == UAM_OK, "another world sealed");
        if (!m2)
            break;
        CHECK(sl && uam_snapshot_restore(m2, sl) == UAM_OK, "the chain restored in another world "
              "(%s a sink)", with_sink ? "with" : "without");
        if (v2) {
            uam_video_digest_get(v2, &r_n, &r_d);
            CHECK(r_n == at_n && r_d == at_d && uam_video_digest_marks(v2, NULL, 0) == 0,
                  "another world's sink at the snapshot's chain, no marks before it");
        }
        uam_machine_run(m2, RUN - RUN / 2);
        CHECK(digest_of_machine(m2) == plain, "the uncut run's state");
        if (v2) {
            uam_video_digest_get(v2, &r_n, &r_d);
            const size_t held = uam_video_digest_marks(v2, NULL, 0);
            uam_video_mark *tail = calloc(held + 1, sizeof(*tail));
            uam_video_digest_marks(v2, tail, held);
            CHECK(r_n == nm[0] && r_d == run_d[0] && held == nm[0] - at
                  && !memcmp(tail, marks[0] + at, held * sizeof(*tail)),
                  "another world ends with the uncut run's chain, the marks after the cut");
            free(tail);
        }
        uam_world_free(w2);
    }
    uam_snapshot_free(sl);
    uam_snapshot_free(s0);
    uam_snapshot_free(s);
    uam_world_free(w);
    free(marks[0]);
    free(marks[1]);
}

/* A replay that compares media digests (record.h, uam_replayer_compare_media): the recorder
 * writes every digest sink's chain at the close; the replay with the comparison agrees, a
 * replay whose frames differ disagrees naming the stream, and begin refuses a log or a world
 * without the other's sinks. */
static void test_replay_media(void)
{
    where = "a replay comparing media digests";
    enum { RUN = 20000 };
    char log[300], nolog[300];
    snprintf(log, sizeof(log), "%s/media.log", tmpdir);
    snprintf(nolog, sizeof(nolog), "%s/nomedia.log", tmpdir);
    for (int with_sink = 1; with_sink >= 0; with_sink--) {
        uam_world *w = uam_world_new();
        uam_video *v = with_sink ? uam_video_digest_create(w, "video") : NULL;
        uam_machine *m = fb_machine(w, "main", v, false);
        uam_recorder *rec = uam_world_add_recorder(w, "rec", with_sink ? log : nolog);
        CHECK(m && rec && uam_world_seal(w) == UAM_OK
              && uam_recorder_begin(rec, UAM_RECORD_POWER_ON) == UAM_OK, "recording");
        uam_machine_run(m, RUN);
        CHECK(uam_recorder_end(rec) == UAM_OK, "the log closed");
        uam_world_free(w);
    }
    /* kind 0: the same frames; 1: the device presents none (the guest's state the same);
     * 3: compare off with no sink (as before); 4: the log without sinks; 5: a run without a
     * sink. (A replay cut by a snapshot: tests/runner/record-run.sh, whose log has entries.) */
    for (int kind = 0; kind <= 5; kind++) {
        if (kind == 2)
            continue;
        uam_world *w = uam_world_new();
        uam_video *v = kind == 5 || kind == 3 ? NULL : uam_video_digest_create(w, "video");
        uam_machine *m = fb_machine(w, "main", kind == 1 ? NULL : v, false);
        uam_replayer *p = uam_world_add_replayer(w, "rep", kind == 4 ? nolog : log);
        CHECK(m && p && uam_world_seal(w) == UAM_OK, "sealed (%d)", kind);
        if (!m || !p)
            return;
        CHECK(uam_replayer_compare_media(p, kind != 3) == UAM_OK, "compare set");
        char why[300] = "";
        const uam_status st = uam_replayer_begin(p, UAM_RECORD_POWER_ON, why, sizeof(why));
        if (kind >= 4) {
            CHECK(st != UAM_OK && strstr(why, "media digests"), "refused (%d): %s", kind, why);
            uam_world_free(w);
            continue;
        }
        CHECK(st == UAM_OK, "begun (%d): %s", kind, why);
        uam_machine_run(m, 0);
        uam_replay_result res;
        uam_replayer_result(p, &res);
        if (kind == 1)
            CHECK(!res.agree && res.media_compared && res.media_differs && res.differs < 0
                  && strstr(res.why, "/video"), "other frames: disagrees, naming /video (%s)",
                  res.why);
        else
            CHECK(res.agree && res.media_compared == (kind != 3) && !res.media_differs,
                  "agrees (%d): %s", kind, res.why);
        uam_world_free(w);
    }
    /* A log of format 2 (the one without sinks, which has no source, script, store or entry: its
     * format set to 2, the header without the stores' count, the closing record without the
     * sinks'): replayed as before, refused with the comparison. */
    FILE *f = fopen(nolog, "rb");
    uint8_t *buf = malloc(1 << 20);
    size_t len = f && buf ? fread(buf, 1, 1 << 20, f) : 0;
    if (f)
        fclose(f);
    enum { CLOSE = 64 };   /* the closing record of one machine, nothing pending, no sink */
    CHECK(len > 16 + CLOSE && buf[8] == 4 && buf[len - CLOSE] == 2
          && !memcmp(buf + len - CLOSE - 12, (const uint8_t[12]){ 0 }, 12)
          && !memcmp(buf + len - 4, "\0\0\0\0", 4), "a format 4 log, no sinks");
    char old2[300];
    snprintf(old2, sizeof(old2), "%s/format2.log", tmpdir);
    if (len > 16 + CLOSE) {
        buf[8] = 2;
        memmove(buf + len - CLOSE - 4, buf + len - CLOSE, CLOSE);
        len -= 4;
        f = fopen(old2, "wb");
        CHECK(f && fwrite(buf, 1, len - 4, f) == len - 4, "the format 2 log written");
        if (f)
            fclose(f);
    }
    free(buf);
    for (int cmp = 0; cmp < 2; cmp++) {
        uam_world *w = uam_world_new();
        uam_video *v = uam_video_digest_create(w, "video");
        uam_machine *m = fb_machine(w, "main", v, false);
        uam_replayer *p = uam_world_add_replayer(w, "rep", old2);
        CHECK(m && p && uam_world_seal(w) == UAM_OK, "a format 2 log read");
        if (!m || !p)
            break;
        uam_replayer_compare_media(p, cmp);
        char why[300] = "";
        const uam_status st = uam_replayer_begin(p, UAM_RECORD_POWER_ON, why, sizeof(why));
        if (cmp) {
            CHECK(st != UAM_OK && strstr(why, "format 2"), "format 2, comparing: refused (%s)", why);
        } else {
            CHECK(st == UAM_OK, "format 2: begun (%s)", why);
            uam_machine_run(m, 0);
            uam_replay_result res;
            uam_replayer_result(p, &res);
            CHECK(res.agree && !res.media_compared, "format 2: agrees, no media compared (%s)",
                  res.why);
        }
        uam_world_free(w);
    }
    unlink(old2);
    unlink(log);
    unlink(nolog);
}

/* Two machines presenting, each to its sink, on the turn runner and on the threaded runner:
 * the same frames. */
static void test_world(void)
{
    where = "a world of two, turn and threaded runners";
    uint64_t running[2][2] = { { 0 } };
    size_t frames[2][2] = { { 0 } };
    for (unsigned thr = 0; thr < 2; thr++) {
        uam_world *w = uam_world_new();
        uam_video *v[2] = { uam_video_digest_create(w, "video0"),
                            uam_video_digest_create(w, "video1") };
        uam_machine *m[2] = { fb_machine(w, "a", v[0], false), fb_machine(w, "b", v[1], true) };
        if (thr) {
            const uam_threaded_runner_config cfg = { .threads = 2 };
            CHECK(uam_world_add_threaded_runner(w, "threads", &cfg) != NULL, "threaded runner");
        }
        CHECK(m[0] && m[1] && uam_world_seal(w) == UAM_OK, "sealed (%s runner)",
              thr ? "threaded" : "turn");
        if (!m[0] || !m[1])
            return;
        uam_world_run(w, 200000000);   /* 200 us */
        for (unsigned k = 0; k < 2; k++) {
            uam_video_digest_get(v[k], NULL, &running[thr][k]);
            frames[thr][k] = uam_video_digest_marks(v[k], NULL, 0);
        }
        uam_world_free(w);
    }
    for (unsigned k = 0; k < 2; k++)
        CHECK(frames[0][k] > 100 && frames[0][k] == frames[1][k]
              && running[0][k] == running[1][k],
              "machine %u: %zu frames, %016llx on the turn runner; %zu, %016llx on threads", k,
              frames[0][k], ULL(running[0][k]), frames[1][k], ULL(running[1][k]));
}

/* ---- the VGA presenter (dev/vga.h, REDESIGN 23.19 P2b) ----------------------------------- */

#define VGA_IO  0x20000u   /* ports 0x3B0-0x3DF */
#define VGA_MEM 0x40000u   /* the first 64 KiB of the legacy window (0xA0000 in a PC) */
#define VGA_T   200000u    /* ticks a run */
#define VGA_P   1000u      /* the presenter's period */

/* t0 = VGA_MEM; t1 = 0; loop: t1 += STEP; t2 = t1 & 0x3FFF; *(uint8_t *)(t0 + t2) = t1; */
static const uint32_t vga_code[] = {
    0x000402B7u, 0x00000313u, 0x00130313u, 0x01231393u, 0x0123D393u, 0x00728E33u,
    0x006E0023u, 0xFEDFF06Fu,
};

static void vga_out(uam_machine *m, unsigned port, unsigned val)
{
    uam_space_write(uam_machine_space(m), VGA_IO + port - 0x3B0u, 1, 0, val);
}

/* What a BIOS would do: 160 x 100 in 256 colours, chain-4 (a pixel a byte of the window),
 * and a palette in which every index is its own colour. */
static void vga_mode(uam_machine *m)
{
    static const uint8_t seq[][2] = { { 2, 0x0F }, { 4, 0x0E } };
    static const uint8_t gc[][2] = { { 5, 0x40 }, { 6, 0x05 } };
    static const uint8_t crtc[][2] = { { 1, 39 }, { 7, 0 }, { 9, 0 }, { 0x12, 99 },
                                       { 0x13, 20 }, { 0x14, 0x40 }, { 0x17, 0xA3 } };
    for (unsigned i = 0; i < 2; i++) {
        vga_out(m, 0x3C4, seq[i][0]);
        vga_out(m, 0x3C5, seq[i][1]);
        vga_out(m, 0x3CE, gc[i][0]);
        vga_out(m, 0x3CF, gc[i][1]);
    }
    for (unsigned i = 0; i < sizeof(crtc) / sizeof(crtc[0]); i++) {
        vga_out(m, 0x3B4, crtc[i][0]);
        vga_out(m, 0x3B5, crtc[i][1]);
    }
    uint64_t v;
    uam_space_read(uam_machine_space(m), VGA_IO + 0x3BAu - 0x3B0u, 1, 0, &v);   /* flip-flop */
    vga_out(m, 0x3C0, 0x30);   /* mode control, palette on */
    vga_out(m, 0x3C0, 0x41);
    vga_out(m, 0x3C6, 0xFF);
    vga_out(m, 0x3C8, 0);
    for (unsigned i = 0; i < 256; i++) {
        vga_out(m, 0x3C9, i & 0x3F);
        vga_out(m, 0x3C9, (i >> 2) & 0x3F);
        vga_out(m, 0x3C9, (255 - i) & 0x3F);
    }
}

/* Machine `name` of w: `harts` RV32 harts (on unit-cost cycle clocks: in rounds of 97 with
 * more than one) writing pixels into a VGA, and its presenter to v every VGA_P ticks (v
 * NULL: none). */
static uam_machine *vga_machine(uam_world *w, const char *name, unsigned harts, bool cycles,
                                bool jit, uam_video *v)
{
    uam_machine *m = uam_machine_new(w, name);
    if (!m)
        return NULL;
    for (unsigned h = 0; h < harts; h++) {
        char hn[16], cn[24];
        snprintf(hn, sizeof(hn), "hart%u", h);
        snprintf(cn, sizeof(cn), "hart%u.clock", h);
        uam_hart *hart = uam_machine_add_hart(m, hn, &uam_isa_rv32);
        if (!hart)
            return NULL;
        if (cycles) {
            uam_clock *c = uam_cycle_clock(m, cn, uam_machine_clock(m), 1, 1);
            if (!c || uam_hart_set_clock(hart, c) != UAM_OK
                || uam_hart_set_unit_cost(hart, true) != UAM_OK)
                return NULL;
        }
    }
    if (harts > 1)
        uam_machine_set_quantum(m, 97);
    uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1u << 16);
    uint8_t *ram = uam_bus_region(uam_machine_bus(m), "ram")->host;
    memcpy(ram, vga_code, sizeof(vga_code));
    uint32_t other[sizeof(vga_code) / 4];
    memcpy(other, vga_code, sizeof(other));
    other[2] = 0x00730313u;   /* hart 1 and on: t1 += 7 */
    memcpy(ram + 0x100, other, sizeof(other));
    uam_device *vga = uam_vga_create(m, "vga", 0xFFFEu, 4, 0);
    if (!vga
        || uam_space_map_device(uam_machine_space(m), uam_vga_io(vga), VGA_IO, UAM_VGA_IO_SIZE,
                                NULL) != UAM_OK
        || uam_space_map_device(uam_machine_space(m), uam_vga_mem(vga), VGA_MEM, 0x10000,
                                &(uam_map_attrs){ .name = "vga-mem" }) != UAM_OK)
        return NULL;
    if (v && !uam_vga_presenter_create(m, NULL, vga, v, VGA_P))
        return NULL;
    uam_machine_set_reset_pc(m, 0);
    if (jit)
        uam_machine_set_jit(m, true);
    return m;
}

/* After sealing: the mode set and the other harts at their own loop. */
static void vga_start(uam_machine *m)
{
    vga_mode(m);
    for (unsigned h = 1; h < uam_machine_nharts(m); h++)
        uam_hart_set_pc(uam_machine_hart(m, h), 0x100);
}

static uam_stop_reason run_to(uam_machine *m, uint64_t t)
{
    uam_machine_set_max_time(m, t);
    return uam_machine_run(m, 0);
}

typedef struct vga_run {
    uint64_t        digest;   /* the machine's state at VGA_T */
    size_t          n, at;    /* frames; of them, presented by the cut */
    uam_video_mark *marks;
    uint64_t        count, running;   /* the sink's chain at VGA_T */
} vga_run;

/* A run to VGA_T, cut at `cut` (0: none); `restore`: from a snapshot at the cut, restored
 * in a new world whose sink starts empty (the snapshot's chain then its own). */
static vga_run vga_go(unsigned harts, bool cycles, bool jit, bool present, uint64_t cut,
                      bool restore)
{
    vga_run r = { 0 };
    uam_world *w = uam_world_new();
    uam_video *v = present ? uam_video_digest_create(w, "video") : NULL;
    uam_machine *m = w ? vga_machine(w, "main", harts, cycles, jit, v) : NULL;
    if (!m || uam_world_seal(w) != UAM_OK) {
        CHECK(false, "a VGA machine (%u harts) built", harts);
        uam_world_free(w);
        return r;
    }
    vga_start(m);
    if (cut) {
        run_to(m, cut);
        r.at = v ? uam_video_digest_marks(v, NULL, 0) : 0;
        if (restore) {
            uam_snapshot *s = NULL;
            CHECK(uam_snapshot_take(m, &s) == UAM_OK, "a snapshot at %llu", ULL(cut));
            uam_world *w2 = uam_world_new();
            uam_video *v2 = present ? uam_video_digest_create(w2, "video") : NULL;
            uam_machine *m2 = vga_machine(w2, "main", harts, cycles, jit, v2);
            CHECK(m2 && uam_world_seal(w2) == UAM_OK && s && uam_snapshot_restore(m2, s) == UAM_OK,
                  "restored in a new world");
            uam_snapshot_free(s);
            uam_world_free(w);
            w = w2;
            m = m2;
            v = v2;
        }
    }
    run_to(m, VGA_T);
    r.digest = digest_of_machine(m);
    if (v) {
        r.n = uam_video_digest_marks(v, NULL, 0);
        r.marks = calloc(r.n + 1, sizeof(*r.marks));
        uam_video_digest_marks(v, r.marks, r.n);
        uam_video_digest_get(v, &r.count, &r.running);
    }
    uam_world_free(w);
    return r;
}

static void test_vga_presenter(void)
{
    static const uint64_t cuts[] = { 1, 97, 499, 999, 1000, 1001, 4321, 77777, 150013 };
    for (unsigned harts = 1; harts <= 2; harts++)
        for (int cycles = 0; cycles <= 1; cycles++)
            for (int jit = 0; jit <= 1; jit++) {
                char wh[96];
                snprintf(wh, sizeof(wh), "the VGA presenter, %u hart%s, %s, %s", harts,
                         harts > 1 ? "s" : "", cycles ? "unit-cost cycle clocks" : "instruction clock",
                         jit ? "JIT" : "interpreter");
                where = wh;
                const vga_run plain = vga_go(harts, cycles, jit, false, 0, false);
                vga_run whole = vga_go(harts, cycles, jit, true, 0, false);
                CHECK(whole.digest == plain.digest, "the guest's state with the presenter is the "
                      "one without");
                /* (the frame of tick VGA_T fires once that tick is complete: not in a run to it) */
                CHECK(whole.n == VGA_T / VGA_P - 1, "a frame every %u ticks (%zu)", VGA_P, whole.n);
                bool rises = true, varies = false;
                for (size_t i = 0; i < whole.n; i++) {
                    rises &= whole.marks[i].time == (i + 1) * VGA_P;
                    varies |= i && whole.marks[i].digest != whole.marks[i - 1].digest;
                }
                CHECK(rises && varies, "stamped with their ticks, and the picture moves");
                unsigned bad_cut = 0, bad_rest = 0;
                for (unsigned k = 0; k < sizeof(cuts) / sizeof(cuts[0]); k++) {
                    vga_run c = vga_go(harts, cycles, jit, true, cuts[k], false);
                    bad_cut += c.digest != whole.digest || c.n != whole.n
                               || memcmp(c.marks, whole.marks, c.n * sizeof(*c.marks));
                    free(c.marks);
                    vga_run rr = vga_go(harts, cycles, jit, true, cuts[k], true);
                    bad_rest += rr.digest != whole.digest || rr.at > whole.n
                                || rr.n != whole.n - rr.at || rr.count != whole.count
                                || rr.running != whole.running
                                || memcmp(rr.marks, whole.marks + rr.at, rr.n * sizeof(*rr.marks));
                    free(rr.marks);
                }
                CHECK(bad_cut == 0, "cut once: %u of %zu runs differ in frames or state", bad_cut,
                      sizeof(cuts) / sizeof(cuts[0]));
                CHECK(bad_rest == 0, "restored from a snapshot at the cut: %u of %zu runs differ "
                      "in the frames after it, the sink's chain or in state", bad_rest, sizeof(cuts) / sizeof(cuts[0]));
                free(whole.marks);
            }

    /* A world of two (one hart; two in rounds), each presenting to its sink, on the turn
     * runner and on the threaded runner: the same frames. */
    where = "the VGA presenter, a world of two, turn and threaded runners";
    uint64_t running[2][2] = { { 0 } }, state[2][2] = { { 0 } };
    uint64_t frames[2][2] = { { 0 } };
    for (unsigned thr = 0; thr < 2; thr++) {
        uam_world *w = uam_world_new();
        uam_video *v[2] = { uam_video_digest_create(w, "video0"),
                            uam_video_digest_create(w, "video1") };
        uam_machine *m[2] = { vga_machine(w, "a", 1, false, false, v[0]),
                              vga_machine(w, "b", 2, true, true, v[1]) };
        if (thr) {
            const uam_threaded_runner_config cfg = { .threads = 2 };
            CHECK(uam_world_add_threaded_runner(w, "threads", &cfg) != NULL, "threaded runner");
        }
        CHECK(m[0] && m[1] && uam_world_seal(w) == UAM_OK, "sealed (%s runner)",
              thr ? "threaded" : "turn");
        if (!m[0] || !m[1])
            return;
        vga_start(m[0]);
        vga_start(m[1]);
        for (unsigned piece = 1; piece <= 7; piece++)
            uam_world_run(w, uam_machine_world_span(m[0], VGA_T * piece / 7));
        for (unsigned k = 0; k < 2; k++) {
            uam_video_digest_get(v[k], &frames[thr][k], &running[thr][k]);
            state[thr][k] = digest_of_machine(m[k]);
        }
        uam_world_free(w);
    }
    for (unsigned k = 0; k < 2; k++)
        CHECK(frames[0][k] >= VGA_T / VGA_P - 1 && frames[0][k] == frames[1][k]
              && running[0][k] == running[1][k] && state[0][k] == state[1][k],
              "machine %u: %llu frames, %016llx on the turn runner; %llu, %016llx on threads", k,
              ULL(frames[0][k]), ULL(running[0][k]), ULL(frames[1][k]), ULL(running[1][k]));
}

/* What a digest sink costs a frame (23.11: reported, not a bar): `test_video --bench`. */
static void bench(void)
{
    static const unsigned sizes[][2] = { { 320, 240 }, { 640, 480 } };
    for (unsigned k = 0; k < 2; k++) {
        pic p = pic_new(sizes[k][0], sizes[k][1], 0);
        uam_world *w = uam_world_new();
        uam_video *v = uam_video_digest_create(w, "video");
        double best = 1e30;
        for (int round = 0; round < 7; round++) {
            struct timespec a, b;
            enum { N = 200 };
            clock_gettime(CLOCK_MONOTONIC, &a);
            for (unsigned i = 0; i < N; i++)
                uam_video_frame(v, i, p.w, p.h, UAM_PIXEL_XRGB8888, p.xrgb, p.xstride);
            clock_gettime(CLOCK_MONOTONIC, &b);
            const double us = ((double)(b.tv_sec - a.tv_sec) * 1e9
                               + (double)(b.tv_nsec - a.tv_nsec)) / 1e3 / N;
            best = us < best ? us : best;
        }
        printf("digest sink, %ux%u XRGB8888: %.1f us a frame (best of 7 rounds of 200)\n",
               p.w, p.h, best);
        uam_world_free(w);
        pic_free(&p);
    }
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "--bench")) {
        bench();
        return 0;
    }
    const char *t = getenv("TMPDIR");
    snprintf(tmpdir, sizeof(tmpdir), "%s/test_video.XXXXXX", t && *t ? t : "/tmp");
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return 1;
    }
    test_digest();
    test_digest_sink();
    test_file_sink();
    test_pipe_sink();
    test_presenting(false);
    test_presenting(true);
    test_world();
    test_replay_media();
    test_vga_presenter();
    rmdir(tmpdir);
    printf("test_video: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
