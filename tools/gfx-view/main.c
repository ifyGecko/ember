/*
 * uam-gfx-view - Show a stream of 3D calls (uam-run --gfx file:PATH or pipe:PATH; uam/gfx_stream.h)
 * with the host's GPU: in a window, or without one into pictures. Nothing returns to the run
 * that writes the stream; its pictures are near those of the reference rasteriser
 * (uam-gfx-replay) and not equal to them (docs/gfx-view.md).
 */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "uam/gfx_stream.h"
#include "uam/video.h"

#include "gl.h"
#include "image.h"
#include "render.h"
#include "window.h"

static const char usage[] =
    "usage: uam-gfx-view [options] FILE\n"
    "  FILE              a stream (uam-run --gfx file:FILE), or a FIFO being written; -: stdin\n"
    "  --headless        no window, no display server\n"
    "  --ppm PREFIX      each frame as a picture, PREFIX000000.ppm on (--headless)\n"
    "  --compare         draw it with the reference rasteriser too, and say for each frame how far\n"
    "                    the two are apart (--headless)\n"
    "  --tolerance D,N   with --compare: a frame fails when more than N pixels in a million have a\n"
    "                    component more than D of 255, and more than a step of the surface's, apart (2,20000)\n"
    "  --size WxH        the window (1280x720); a frame fills it as far as its shape allows\n"
    "  --fps N           no more than N frames a second (as they come)\n"
    "  --hold            leave the last frame up at the end, until the window is closed\n"
    "  --max-memory N    refuse a stream that describes more than N MiB (1024)\n"
    "  --max-gpu N       keep up to N MiB on the GPU, and no larger surface or texture (1024)\n"
    "  --max-vertices N  refuse a stream with a draw of more (1048576)\n"
    "  --draw-seconds N  leave off a draw of many triangles after N seconds (10)\n"
    "  --info            say what OpenGL there is, and end\n"
    "Exit: 0 the whole stream was drawn, or the window closed; 1 it is no stream, or ends early (the\n"
    "frames before that are drawn), or the driver failed; 2 usage; 3 a frame is out of --tolerance;\n"
    "4 this machine gives no OpenGL 4.5.\n";

/* A frame of the reference's, waiting for the viewer's. */
typedef struct frame {
    struct frame *next;
    uint64_t      time;
    unsigned      w, h;
    uint32_t     *px;
} frame;

typedef struct view {
    gv_render      *gpu;
    uam_gfx_reader *reader;
    uam_gfx        *pixels;         /* reads a surface out of the stream's memory */
    const char     *ppm;
    bool            window, open, compare, bad, apart;
    int             w, h;           /* the window asked for; 0: by the first frame */
    double          every, next;    /* seconds a frame takes at least; when the next one may come */
    unsigned        far;            /* --tolerance */
    double          share, worst_share;
    unsigned        worst;
    uint64_t        frames;
    /* the reference, a reader and a memory of its own */
    uam_gfx_reader *ref;
    uam_gfx        *draws;
    frame          *first, **last;
    gv_limits       limits;
} view;

static double now(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + 1e-9 * (double)t.tv_nsec;
}

static void warn(const char *line) { fprintf(stderr, "uam-gfx-view: %s\n", line); }

/* ---- the reference ------------------------------------------------------------------------------- */

static void ref_clear(void *ctx, const uam_gfx_state *s, unsigned what, const float rgba[4], uint32_t zs)
{
    uam_gfx_clear(((view *)ctx)->draws, s, what, rgba, zs);
}
static void ref_draw(void *ctx, const uam_gfx_state *s, const uam_gfx_program *vp,
                     const uam_gfx_program *fp, const uam_gfx_consts *k, const uam_gfx_draw_info *d)
{
    uam_gfx_draw(((view *)ctx)->draws, s, vp, fp, k, d, NULL);
}

static uint32_t *picture(uam_gfx *g, const uam_gfx_surface *s)
{
    uint32_t *px = calloc((size_t)s->w * s->h, sizeof *px);
    if (px)
        uam_gfx_read(g, s, NULL, px, s->w * (size_t)4);     /* what is in no memory is black */
    else
        warn("out of memory");
    return px;
}

static void ref_present(void *ctx, uint64_t time, const uam_gfx_surface *s)
{
    view *v = ctx;
    frame *f = calloc(1, sizeof *f);
    if (!f || !(f->px = picture(v->draws, s))) {
        free(f);
        v->bad = true;
        return;
    }
    f->time = time;
    f->w = s->w;
    f->h = s->h;
    *v->last = f;
    v->last = &f->next;
}

/* Hold the picture against the reference's of the same frame. */
static void compare(view *v, const uam_gfx_surface *s, const uint32_t *px)
{
    frame *f = v->first;
    if (!f || f->w != s->w || f->h != s->h) {
        warn("the reference has no such frame");
        v->bad = true;
        return;
    }
    const size_t n = (size_t)f->w * f->h;
    unsigned most = 0;
    size_t any = 0, far = 0, at = 0;
    unsigned step[3];               /* B G R: what may lie between two values: a step of the surface's */
    float top[4];
    gv_surface_top(s, top);
    for (unsigned c = 0; c < 3; c++) {
        const unsigned one = top[2 - c] > 1 ? (unsigned)(255 / top[2 - c] + 0.99f) : 1;
        step[c] = one > v->far ? one : v->far;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned d = 0;
        bool beyond = false;
        for (unsigned c = 0; c < 24; c += 8) {
            const int a = (int)(px[i] >> c & 255), b = (int)(f->px[i] >> c & 255);
            const unsigned e = (unsigned)(a > b ? a - b : b - a);
            d = e > d ? e : d;
            beyond |= e > step[c / 8];
        }
        any += d != 0;
        far += beyond;
        if (d > most) {
            most = d;
            at = i;
        }
    }
    const double share = 1e6 * (double)far / (double)n;
    const bool fails = share > v->share;
    v->apart |= fails;
    v->worst = most > v->worst ? most : v->worst;
    v->worst_share = share > v->worst_share ? share : v->worst_share;
    printf("frame %llu: time %llu, %u x %u, reference 0x%016llx: ", (unsigned long long)v->frames,
           (unsigned long long)f->time, f->w, f->h,
           (unsigned long long)uam_video_frame_digest(f->w, f->h, UAM_PIXEL_XRGB8888, f->px, f->w * (size_t)4));
    if (any)
        printf("%zu pixels differ, at most by %u (%zu, %zu), %.0f in a million by more than %u%s\n", any,
               most, at % f->w, at / f->w, share, v->far, fails ? ": TOO FAR" : "");
    else
        printf("the same\n");
    v->first = f->next;
    if (!v->first)
        v->last = &v->first;
    free(f->px);
    free(f);
}

/* ---- the stream ------------------------------------------------------------------------------------- */

static void on_reset(void *ctx) { gv_render_reset(((view *)ctx)->gpu); }
static void on_memory(void *ctx, uint64_t addr, uint64_t n) { gv_render_memory(((view *)ctx)->gpu, addr, n); }
static void on_program(void *ctx, const uam_gfx_program *p, bool made)
{
    if (!made)
        gv_render_drop(((view *)ctx)->gpu, p);
}
static void on_clear(void *ctx, const uam_gfx_state *s, unsigned what, const float rgba[4], uint32_t zs)
{
    gv_render_clear(((view *)ctx)->gpu, s, what, rgba, zs);
}
static void on_draw(void *ctx, const uam_gfx_state *s, const uam_gfx_program *vp,
                    const uam_gfx_program *fp, const uam_gfx_consts *k, const uam_gfx_draw_info *d)
{
    gv_render_draw(((view *)ctx)->gpu, s, vp, fp, k, d);
}

static bool write_ppm(const view *v, const uam_gfx_surface *s, const uint32_t *px)
{
    char path[4096];
    if (snprintf(path, sizeof path, "%s%06llu.ppm", v->ppm, (unsigned long long)v->frames) >= (int)sizeof path)
        return false;
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "uam-gfx-view: cannot open %s: %s\n", path, strerror(errno));
        return false;
    }
    fprintf(f, "P6\n%u %u\n255\n", s->w, s->h);
    for (size_t i = 0; i < (size_t)s->w * s->h; i++) {
        const uint8_t rgb[3] = { (uint8_t)(px[i] >> 16), (uint8_t)(px[i] >> 8), (uint8_t)px[i] };
        fwrite(rgb, 1, sizeof rgb, f);
    }
    const bool ok = !ferror(f);
    return fclose(f) == 0 && ok;
}

static void on_present(void *ctx, uint64_t time, const uam_gfx_surface *s)
{
    view *v = ctx;
    (void)time;
    if (v->window) {
        int w, h;
        gv_window_size(&w, &h);
        gv_render_show(v->gpu, s, w > 0 ? w : 1, h > 0 ? h : 1);
        gv_window_swap();
        v->open = gv_window_events();
    } else if (v->ppm || v->compare) {
        gv_render_store(v->gpu, s);
        uint32_t *px = picture(v->pixels, s);
        if (!px || (v->ppm && !write_ppm(v, s, px)))
            v->bad = true;
        if (px && v->compare)
            compare(v, s, px);
        free(px);
    } else {
        gl.Finish();
    }
    v->frames++;
    if (!gv_render_alive(v->gpu)) {
        v->bad = true;
        v->open = false;
    }
    if (v->every > 0) {
        double t = now();
        while (v->open && t < v->next) {
            const double left = v->next - t;
            const struct timespec wait = { 0, (long)(1e9 * (left < 0.02 ? left : 0.02)) };
            nanosleep(&wait, NULL);
            v->open = !v->window || gv_window_events();
            t = now();
        }
        v->next = (v->next > t - v->every ? v->next : t) + v->every;
    }
}

/* Read until the stream ends, breaks off, or the window is closed. */
static bool play(view *v, int fd)
{
    static uint8_t buf[1 << 16];
    /* the reference's frames wait in memory for the viewer's: few at a time */
    const size_t want = v->compare ? 4096 : sizeof buf;
    while (v->open && !uam_gfx_reader_ended(v->reader)) {
        struct pollfd p = { .fd = fd, .events = POLLIN };
        const int ready = v->window ? poll(&p, 1, 15) : 1;
        if (v->window && !gv_window_events())
            break;
        if (ready <= 0)
            continue;
        const ssize_t n = read(fd, buf, want);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            fprintf(stderr, "uam-gfx-view: read: %s\n", strerror(errno));
        if (n <= 0)
            break;
        /* in pieces, so that a closed window ends it soon */
        for (size_t at = 0; at < (size_t)n && v->open; at += 4096) {
            const size_t k = (size_t)n - at < 4096 ? (size_t)n - at : 4096;
            if (v->ref)
                uam_gfx_reader_feed(v->ref, buf + at, k);
            if (uam_gfx_reader_feed(v->reader, buf + at, k) != UAM_OK)
                return false;
        }
    }
    return true;
}

/* ---- the program ------------------------------------------------------------------------------------- */

static bool number(const char *text, double min, double max, double *out)
{
    char *end = NULL;
    *out = text ? strtod(text, &end) : 0;
    return text && *text && end && !*end && *out >= min && *out <= max;
}

/* The window, unless --size: it opens before the stream says how large its frames are. */
enum { WIDTH = 1280, HEIGHT = 720 };

static void close_all(view *v)
{
    uam_gfx_reader_destroy(v->reader);      /* first: it tells the renderer of its programs' end */
    uam_gfx_reader_destroy(v->ref);
    gv_render_destroy(v->gpu);
    uam_gfx_destroy(v->pixels);
    uam_gfx_destroy(v->draws);
    for (frame *f = v->first, *n; f; f = n) {
        n = f->next;
        free(f->px);
        free(f);
    }
    if (v->window)
        gv_window_close();
    else
        gv_headless_close();
}

int main(int argc, char **argv)
{
    view v = { .open = true, .window = true, .far = 2, .share = 20000 };
    const char *path = NULL;
    bool hold = false, info = false;
    double mib = 1024, gpu = 1024, vertices = 1 << 20, x;
    v.last = &v.first;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *o = i + 1 < argc ? argv[i + 1] : NULL;
        bool ok = true, takes = true;
        if (!strcmp(a, "--ppm") && o) {
            v.ppm = o;
            v.window = false;
        } else if (!strcmp(a, "--tolerance")) {
            char rest;
            ok = o && sscanf(o, "%u,%lf%c", &v.far, &v.share, &rest) == 2 && v.share >= 0;
        } else if (!strcmp(a, "--size")) {
            char rest;
            ok = o && sscanf(o, "%dx%d%c", &v.w, &v.h, &rest) == 2 && v.w > 0 && v.h > 0 &&
                 v.w <= 16384 && v.h <= 16384;
        } else if (!strcmp(a, "--fps")) {
            ok = number(o, 0.01, 1e6, &x);
            v.every = ok ? 1 / x : 0;
        } else if (!strcmp(a, "--max-memory")) {
            ok = number(o, 1, 1 << 24, &mib);
        } else if (!strcmp(a, "--max-gpu")) {
            ok = number(o, 1, 1 << 24, &gpu);
        } else if (!strcmp(a, "--max-vertices")) {
            ok = number(o, 3, 1 << 28, &vertices);
        } else if (!strcmp(a, "--draw-seconds")) {
            ok = number(o, 0.001, 1e6, &v.limits.draw_seconds);
        } else {
            takes = false;
            if (!strcmp(a, "--headless")) {
                v.window = false;
            } else if (!strcmp(a, "--compare")) {
                v.compare = true;
                v.window = false;
            } else if (!strcmp(a, "--hold")) {
                hold = true;
            } else if (!strcmp(a, "--info")) {
                info = true;
            } else if (!strcmp(a, "--help")) {
                fputs(usage, stdout);
                return 0;
            } else if ((a[0] == '-' && a[1]) || path) {
                ok = false;
            } else {
                path = a;
            }
        }
        if (!ok) {
            if (takes)
                fprintf(stderr, "uam-gfx-view: %s: not a value it takes\n", a);
            fputs(usage, stderr);
            return 2;
        }
        i += takes;
    }
    if (!path && !info) {
        fputs(usage, stderr);
        return 2;
    }

    /* a FIFO's writer comes first, then the window */
    int fd = info ? -1 : strcmp(path, "-") ? open(path, O_RDONLY) : STDIN_FILENO;
    if (!info && fd < 0) {
        fprintf(stderr, "uam-gfx-view: cannot open %s: %s\n", path, strerror(errno));
        return 1;
    }
    char why[300] = "";
    if (!(v.window ? gv_window_open("uam-gfx-view", v.w ? v.w : WIDTH, v.h ? v.h : HEIGHT, why, sizeof why)
                   : gv_headless_open(why, sizeof why))) {
        warn(why);
        return 4;
    }
    if (info) {
        printf("%s\n%s\n", (const char *)gl.GetString(GL_RENDERER), (const char *)gl.GetString(GL_VERSION));
        close_all(&v);
        return 0;
    }

    v.limits.gpu_bytes = (uint64_t)(gpu * 1048576);
    v.reader = uam_gfx_reader_create(&(uam_gfx_player){ .ctx = &v, .reset = on_reset, .memory = on_memory,
        .program = on_program, .clear = on_clear, .draw = on_draw, .present = on_present,
        .max_memory = (uint64_t)(mib * 1048576), .max_vertices = (uint32_t)vertices });
    const uam_gfx_mem mem = v.reader ? uam_gfx_reader_mem(v.reader) : (uam_gfx_mem){ 0 };
    v.gpu = v.reader ? gv_render_create(&mem, &v.limits, warn) : NULL;
    v.pixels = v.reader ? uam_gfx_create(&mem) : NULL;
    if (v.compare) {
        v.ref = uam_gfx_reader_create(&(uam_gfx_player){ .ctx = &v, .clear = ref_clear, .draw = ref_draw,
            .present = ref_present, .max_memory = (uint64_t)(mib * 1048576),
            .max_vertices = (uint32_t)vertices });
        const uam_gfx_mem m = v.ref ? uam_gfx_reader_mem(v.ref) : (uam_gfx_mem){ 0 };
        v.draws = v.ref ? uam_gfx_create(&m) : NULL;
    }
    if (!v.gpu || !v.pixels || (v.compare && !v.draws)) {
        warn("out of memory");
        close_all(&v);
        return 1;
    }

    const double start = now();
    play(&v, fd);
    const double took = now() - start;
    const bool ended = uam_gfx_reader_ended(v.reader), closed = !v.open && !v.bad;
    const char *error = uam_gfx_reader_error(v.reader);
    if (error)
        fprintf(stderr, "uam-gfx-view: %s: record %llu: %s\n", path,
                (unsigned long long)uam_gfx_reader_records(v.reader), error);
    else if (!ended && !closed && !v.bad)
        fprintf(stderr, "uam-gfx-view: %s: the stream ends early\n", path);
    const gv_stats *s = gv_render_stats(v.gpu);
    printf("%llu frames in %.2f s (%.1f a second), %llu clears, %llu draws, %llu triangles, %llu shaders, "
           "%llu uploads, %llu read back", (unsigned long long)v.frames, took,
           took > 0 ? (double)v.frames / took : 0, (unsigned long long)s->clears, (unsigned long long)s->draws,
           (unsigned long long)s->triangles, (unsigned long long)s->shaders,
           (unsigned long long)s->uploads, (unsigned long long)s->readbacks);
    if (s->skipped || s->cut)
        printf(", %llu calls left out, %llu draws cut short", (unsigned long long)s->skipped,
               (unsigned long long)s->cut);
    printf("\n");
    if (v.compare)
        printf("compared: at most %u of 255 apart, at most %.0f pixels in a million by more than %u: %s\n",
               v.worst, v.worst_share, v.far, v.apart ? "TOO FAR" : "within the tolerance");
    fflush(stdout);
    while (v.window && hold && ended && gv_window_events())
        nanosleep(&(struct timespec){ 0, 20000000 }, NULL);
    close_all(&v);
    if (fd != STDIN_FILENO)
        close(fd);
    return v.bad || error || !(ended || closed) ? 1 : v.apart ? 3 : 0;
}
