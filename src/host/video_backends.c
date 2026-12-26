/*
 * video_backends.c - Sinks for video streams (uam/video.h): digest, file (one binary PPM a
 * frame) and pipe (raw frames with a header, to a FIFO, a file or a descriptor; the writer
 * is media_sink.c's, shared with the audio sinks); the frame digest. Each is a brick of the
 * world (uam/backend.h), its type named after its constructor; the world frees the instance
 * after the type's destroy op.
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/video.h"

#include "media_sink.h"

/* ---- the frame digest --------------------------------------------------------------------- */

/* The pixels as 0x00RRGGBB values in row order, two to a 64-bit word (the first in the low
 * half), word k into lane k mod 4; an odd last pixel alone in its word. Then the width, the
 * height and the four lanes, chained. */
typedef struct fdig {
    uint64_t l[4];
    uint64_t k;       /* words fed */
    uint32_t carry;   /* a pixel waiting for its pair */
    bool     has;
} fdig;

static void fdig_word(fdig *d, uint64_t w)
{
    d->l[d->k & 3] = media_mix(d->l[d->k & 3], w);
    d->k++;
}

/* n pixels, 0x00RRGGBB each (the top byte cleared here). */
static void fdig_px(fdig *d, const uint32_t *p, size_t n)
{
    size_t i = 0;
    if (d->has && n) {
        fdig_word(d, d->carry | (uint64_t)(p[0] & 0xFFFFFFu) << 32);
        d->has = false;
        i = 1;
    }
    while (i + 2 <= n && (d->k & 3))
        fdig_word(d, (p[i] & 0xFFFFFFu) | (uint64_t)(p[i + 1] & 0xFFFFFFu) << 32), i += 2;
    /* Four independent lanes: the chains run side by side. */
    uint64_t a = d->l[0], b = d->l[1], c = d->l[2], e = d->l[3];
    for (; i + 8 <= n; i += 8) {
        a = media_mix(a, (p[i] & 0xFFFFFFu) | (uint64_t)(p[i + 1] & 0xFFFFFFu) << 32);
        b = media_mix(b, (p[i + 2] & 0xFFFFFFu) | (uint64_t)(p[i + 3] & 0xFFFFFFu) << 32);
        c = media_mix(c, (p[i + 4] & 0xFFFFFFu) | (uint64_t)(p[i + 5] & 0xFFFFFFu) << 32);
        e = media_mix(e, (p[i + 6] & 0xFFFFFFu) | (uint64_t)(p[i + 7] & 0xFFFFFFu) << 32);
        d->k += 4;
    }
    d->l[0] = a, d->l[1] = b, d->l[2] = c, d->l[3] = e;
    for (; i + 2 <= n; i += 2)
        fdig_word(d, (p[i] & 0xFFFFFFu) | (uint64_t)(p[i + 1] & 0xFFFFFFu) << 32);
    if (i < n) {
        d->carry = p[i] & 0xFFFFFFu;
        d->has = true;
    }
}

/* Row y of a frame as 0x00RRGGBB values: the row itself (XRGB8888, aligned) or `tmp`. */
static const uint32_t *row_xrgb(const uam_video_frame_info *f, uint32_t y, uint32_t *tmp)
{
    const uint8_t *r = (const uint8_t *)f->pixels + (size_t)y * f->stride;
    if (f->format == UAM_PIXEL_XRGB8888) {
        if (!((uintptr_t)r & 3))
            return (const uint32_t *)(const void *)r;
        memcpy(tmp, r, (size_t)f->w * 4);
        return tmp;
    }
    for (uint32_t x = 0; x < f->w; x++, r += 3)
        tmp[x] = (uint32_t)r[0] << 16 | (uint32_t)r[1] << 8 | r[2];
    return tmp;
}

static uint64_t digest_of(const uam_video_frame_info *f, uint32_t *tmp)
{
    fdig d = { .l = { MEDIA_K, 2 * MEDIA_K, 3 * MEDIA_K, 4 * MEDIA_K } };
    if (f->format == UAM_PIXEL_XRGB8888 && f->stride == (size_t)f->w * 4
        && !((uintptr_t)f->pixels & 3)) {
        fdig_px(&d, f->pixels, (size_t)f->w * f->h);   /* rows back to back: one run */
    } else {
        for (uint32_t y = 0; y < f->h; y++)
            fdig_px(&d, row_xrgb(f, y, tmp), f->w);
    }
    if (d.has)
        fdig_word(&d, d.carry);
    uint64_t h = media_mix(0, f->w | (uint64_t)f->h << 32);
    for (unsigned i = 0; i < 4; i++)
        h = media_mix(h, d.l[i]);
    return h;
}

uint64_t uam_video_frame_digest(unsigned w, unsigned h, uam_pixel_format format,
                                const void *pixels, size_t stride)
{
    const size_t px = uam_pixel_size(format);
    if (!pixels || !px || !w || !h || w > UAM_VIDEO_MAX_DIM || h > UAM_VIDEO_MAX_DIM
        || stride < (size_t)w * px)
        return 0;
    const uam_video_frame_info f = { .w = w, .h = h, .format = format, .pixels = pixels,
                                     .stride = stride };
    uint32_t *tmp = malloc((size_t)w * 4);
    if (!tmp)
        return 0;
    const uint64_t d = digest_of(&f, tmp);
    free(tmp);
    return d;
}

/* Row y as RGB888 bytes: the row itself (RGB888) or `tmp`. */
static const uint8_t *row_rgb(const uam_video_frame_info *f, uint32_t y, uint8_t *tmp)
{
    const uint8_t *r = (const uint8_t *)f->pixels + (size_t)y * f->stride;
    if (f->format == UAM_PIXEL_RGB888)
        return r;
    for (uint32_t x = 0; x < f->w; x++) {
        uint32_t v;
        memcpy(&v, r + 4 * (size_t)x, 4);
        tmp[3 * x] = (uint8_t)(v >> 16);
        tmp[3 * x + 1] = (uint8_t)(v >> 8);
        tmp[3 * x + 2] = (uint8_t)v;
    }
    return tmp;
}

/* ---- digest ------------------------------------------------------------------------------- */

/* The chain (count, running) is the stream's state in the snapshots of the machine that
 * took it (snapshot.c, backend.h: Media chains); the marks are the last n frames' up to the count,
 * each with the running digest after it (after[], so that a restore keeps the marks that
 * still lead to its chain and drops the rest). */
typedef struct digest_sink {
    uam_video       v;
    uint64_t        running, count;
    uam_video_mark *marks;
    uint64_t       *after;
    size_t          n, cap;
    void           *tmp;   /* a row as 0x00RRGGBB */
    size_t          tmp_cap;
} digest_sink;

static bool digest_frame(uam_video *v, const uam_video_frame_info *f)
{
    digest_sink *s = UAM_CONTAINER_OF(v, digest_sink, v);
    uint32_t *tmp = media_buf_at_least(&s->tmp, &s->tmp_cap, (size_t)f->w * 4);
    if (!tmp)
        return false;
    if (s->n == s->cap) {
        size_t cap = s->cap ? 2 * s->cap : 64;
        uam_video_mark *m = realloc(s->marks, cap * sizeof(*m));
        if (m)
            s->marks = m;
        uint64_t *a = m ? realloc(s->after, cap * sizeof(*a)) : NULL;
        if (!a)
            return false;
        s->after = a;
        s->cap = cap;
    }
    const uint64_t d = digest_of(f, tmp);
    s->running = media_mix(media_mix(s->running, f->time), d);
    s->marks[s->n] = (uam_video_mark){ f->time, d };
    s->after[s->n++] = s->running;
    s->count++;
    return true;
}

static void digest_destroy(uam_brick *b)
{
    digest_sink *s = (digest_sink *)(void *)b;
    free(s->marks);
    free(s->after);
    free(s->tmp);
}

static bool digest_chain(const uam_backend *b, uint64_t c[3])
{
    const digest_sink *s = (const digest_sink *)(const void *)b;
    c[0] = s->count;
    c[1] = 0;
    c[2] = s->running;
    return true;
}

static void digest_set_chain(uam_backend *b, const uint64_t c[3])
{
    digest_sink *s = (digest_sink *)(void *)b;
    /* The marks held are those of frames base .. count - 1; those up to the restored count
     * stay where the chain they lead to is the restored one. */
    const uint64_t base = s->count - s->n;
    s->n = c[0] > base && c[0] <= s->count && s->after[c[0] - base - 1] == c[2]
         ? (size_t)(c[0] - base) : 0;
    s->count = c[0];
    s->running = c[2];
}

static const uam_video_ops digest_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "video-digest",
                            .destroy = digest_destroy },
                 .chain = digest_chain, .set_chain = digest_set_chain },
    .frame = digest_frame,
};

uam_video *uam_video_digest_create(uam_world *w, const char *name)
{
    return uam_video_new(w, name, sizeof(digest_sink), &digest_ops);
}

bool uam_video_digest_get(const uam_video *v, uint64_t *frames, uint64_t *running)
{
    if (!v || v->ops != &digest_ops)
        return false;
    const digest_sink *s = UAM_CONTAINER_OF(v, digest_sink, v);
    if (frames)
        *frames = s->count;
    if (running)
        *running = s->running;
    return true;
}


size_t uam_video_digest_marks(const uam_video *v, uam_video_mark *out, size_t max)
{
    if (!v || v->ops != &digest_ops)
        return 0;
    const digest_sink *s = UAM_CONTAINER_OF(v, digest_sink, v);
    for (size_t i = 0; out && i < max && i < s->n; i++)
        out[i] = s->marks[i];
    return s->n;
}

/* ---- file: one binary PPM a frame ----------------------------------------------------------- */

typedef struct file_sink {
    uam_video v;
    char     *prefix;
    bool      warned;
    void     *row;
    size_t    row_cap;
} file_sink;

static bool file_frame(uam_video *v, const uam_video_frame_info *f)
{
    file_sink *s = UAM_CONTAINER_OF(v, file_sink, v);
    const size_t len = strlen(s->prefix) + 32;
    char *path = malloc(len);
    uint8_t *row = media_buf_at_least(&s->row, &s->row_cap, (size_t)f->w * 3);
    FILE *out = path && row ? (snprintf(path, len, "%s%06llu.ppm", s->prefix,
                                        (unsigned long long)f->index), fopen(path, "wb")) : NULL;
    bool ok = out && fprintf(out, "P6\n%u %u\n255\n", f->w, f->h) > 0;
    for (uint32_t y = 0; ok && y < f->h; y++)
        ok = fwrite(row_rgb(f, y, row), 1, (size_t)f->w * 3, out) == (size_t)f->w * 3;
    if (out && fclose(out) != 0)
        ok = false;
    if (!ok && !s->warned) {
        s->warned = true;
        uam_log(UAM_LOG_WARN, "video", "/%s: cannot write %s: %s (frames it cannot write are "
                "dropped)", v->backend.brick.name, path ? path : s->prefix, strerror(errno));
    }
    free(path);
    return ok;
}

static void file_destroy(uam_brick *b)
{
    file_sink *s = (file_sink *)(void *)b;
    free(s->prefix);
    free(s->row);
}

static const uam_video_ops file_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "video-file",
                            .destroy = file_destroy } },
    .frame = file_frame,
};

uam_video *uam_video_file_create(uam_world *w, const char *name, const char *prefix)
{
    char *p = prefix && *prefix ? strdup(prefix) : NULL;
    if (!p) {
        uam_log(UAM_LOG_ERROR, "video", "file:PREFIX: %s", prefix && *prefix ? "out of memory"
                : "the prefix is empty");
        return NULL;
    }
    file_sink *s = uam_video_new(w, name, sizeof(file_sink), &file_ops);
    if (!s) {
        free(p);
        return NULL;
    }
    s->prefix = p;
    return &s->v;
}

/* ---- pipe: raw frames with a header --------------------------------------------------------- */

#define HDR 32u

typedef struct pipe_sink {
    uam_video  v;
    media_pipe p;
} pipe_sink;

static bool pipe_frame(uam_video *v, const uam_video_frame_info *f)
{
    pipe_sink *s = UAM_CONTAINER_OF(v, pipe_sink, v);
    const size_t len = HDR + (size_t)f->w * f->h * 3;
    uint8_t *p = media_pipe_begin(&s->p, len);
    if (!p)
        return false;
    memcpy(p, "UAMV", 4);
    media_put_le(p + 4, 1, 4);
    media_put_le(p + 8, f->time, 8);
    media_put_le(p + 16, f->index, 8);
    media_put_le(p + 24, f->w, 4);
    media_put_le(p + 28, f->h, 4);
    for (uint32_t y = 0; y < f->h; y++) {
        uint8_t *dst = p + HDR + (size_t)y * f->w * 3;
        const uint8_t *src = row_rgb(f, y, dst);
        if (src != dst)
            memcpy(dst, src, (size_t)f->w * 3);
    }
    return media_pipe_send(&s->p, len);
}

static void pipe_destroy(uam_brick *b)
{
    media_pipe_close(&((pipe_sink *)(void *)b)->p);
}

static const uam_video_ops pipe_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "video-pipe",
                            .destroy = pipe_destroy } },
    .frame = pipe_frame,
};

/* The sink around an opened pipe writer, which it then owns (closed if the sink is not made). */
static uam_video *pipe_new(uam_world *w, const char *name, media_pipe *p)
{
    pipe_sink *s = uam_video_new(w, name, sizeof(pipe_sink), &pipe_ops);
    if (!s) {
        media_pipe_close(p);
        return NULL;
    }
    s->p = *p;
    s->p.name = s->v.backend.brick.name;
    return &s->v;
}

uam_video *uam_video_pipe_create(uam_world *w, const char *name, const char *path)
{
    media_pipe p;
    return media_pipe_open_path(&p, "video", "frame", path) ? pipe_new(w, name, &p) : NULL;
}

uam_video *uam_video_fd_create(uam_world *w, const char *name, int fd)
{
    media_pipe p;
    return media_pipe_open_fd(&p, "video", "frame", fd) ? pipe_new(w, name, &p) : NULL;
}

/* ---- spec ----------------------------------------------------------------------------------- */

uam_video *uam_video_open(uam_world *w, const char *name, const char *spec)
{
    if (!spec)
        spec = "";
    if (!strcmp(spec, "digest"))
        return uam_video_digest_create(w, name);
    if (!strncmp(spec, "file:", 5))
        return uam_video_file_create(w, name, spec + 5);
    if (!strncmp(spec, "pipe:", 5))
        return uam_video_pipe_create(w, name, spec + 5);
    if (!strncmp(spec, "fd:", 3)) {
        int fd;
        return media_fd_number("video", spec + 3, &fd) ? uam_video_fd_create(w, name, fd) : NULL;
    }
    uam_log(UAM_LOG_ERROR, "video", "unknown video sink '%s' (digest, file:PREFIX, pipe:PATH, "
            "fd:N)", spec);
    return NULL;
}
