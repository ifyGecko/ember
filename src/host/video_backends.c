/*
 * video_backends.c - Sinks for video streams (uam/video.h): digest, file (one binary PPM a
 * frame) and pipe (raw frames with a header, to a FIFO, a file or a descriptor); the frame
 * digest. Each is a brick of the world (uam/backend.h), its type named after its
 * constructor; the world frees the instance after the type's destroy op.
 */
#define _POSIX_C_SOURCE 200809L   /* pthread_sigmask, sigtimedwait */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "uam/video.h"

/* ---- the frame digest --------------------------------------------------------------------- */

#define VK UINT64_C(0x9E3779B97F4A7C15)

/* One step of a chain: the snapshot digest's (snapshot.c). */
static inline uint64_t mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * VK;
    return h ^ (h >> 29);
}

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
    d->l[d->k & 3] = mix(d->l[d->k & 3], w);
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
        a = mix(a, (p[i] & 0xFFFFFFu) | (uint64_t)(p[i + 1] & 0xFFFFFFu) << 32);
        b = mix(b, (p[i + 2] & 0xFFFFFFu) | (uint64_t)(p[i + 3] & 0xFFFFFFu) << 32);
        c = mix(c, (p[i + 4] & 0xFFFFFFu) | (uint64_t)(p[i + 5] & 0xFFFFFFu) << 32);
        e = mix(e, (p[i + 6] & 0xFFFFFFu) | (uint64_t)(p[i + 7] & 0xFFFFFFu) << 32);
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
    fdig d = { .l = { VK, 2 * VK, 3 * VK, 4 * VK } };
    if (f->format == UAM_PIXEL_XRGB8888 && f->stride == (size_t)f->w * 4
        && !((uintptr_t)f->pixels & 3)) {
        fdig_px(&d, f->pixels, (size_t)f->w * f->h);   /* rows back to back: one run */
    } else {
        for (uint32_t y = 0; y < f->h; y++)
            fdig_px(&d, row_xrgb(f, y, tmp), f->w);
    }
    if (d.has)
        fdig_word(&d, d.carry);
    uint64_t h = mix(0, f->w | (uint64_t)f->h << 32);
    for (unsigned i = 0; i < 4; i++)
        h = mix(h, d.l[i]);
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

/* A buffer kept between frames, grown to the largest asked. */
static void *buf_at_least(void **buf, size_t *cap, size_t n)
{
    if (n <= *cap)
        return *buf;
    void *nb = realloc(*buf, n);
    if (!nb)
        return NULL;
    *buf = nb;
    *cap = n;
    return nb;
}

/* ---- digest ------------------------------------------------------------------------------- */

typedef struct digest_sink {
    uam_video       v;
    uint64_t        running;
    uam_video_mark *marks;
    size_t          n, cap;
    void           *tmp;   /* a row as 0x00RRGGBB */
    size_t          tmp_cap;
} digest_sink;

static bool digest_frame(uam_video *v, const uam_video_frame_info *f)
{
    digest_sink *s = UAM_CONTAINER_OF(v, digest_sink, v);
    uint32_t *tmp = buf_at_least(&s->tmp, &s->tmp_cap, (size_t)f->w * 4);
    if (!tmp)
        return false;
    if (s->n == s->cap) {
        size_t cap = s->cap ? 2 * s->cap : 64;
        uam_video_mark *m = realloc(s->marks, cap * sizeof(*m));
        if (!m)
            return false;
        s->marks = m;
        s->cap = cap;
    }
    const uint64_t d = digest_of(f, tmp);
    s->marks[s->n++] = (uam_video_mark){ f->time, d };
    s->running = mix(mix(s->running, f->time), d);
    return true;
}

static void digest_destroy(uam_brick *b)
{
    digest_sink *s = (digest_sink *)(void *)b;
    free(s->marks);
    free(s->tmp);
}

static const uam_video_ops digest_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "video-digest",
                            .destroy = digest_destroy } },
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
        *frames = s->n;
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
    uint8_t *row = buf_at_least(&s->row, &s->row_cap, (size_t)f->w * 3);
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
    uam_video v;
    int       fd;
    bool      own;        /* the sink opened fd, and closes it */
    char     *fifo;       /* a FIFO not open yet (no reader): opened again at each frame */
    bool      gone;       /* the reader closed: every later frame is dropped */
    uint8_t  *msg;        /* the frame being written: header and pixels */
    size_t    cap;
    size_t    len, done;  /* its length, and what of it is written (done < len: mid-frame) */
} pipe_sink;

static void put_le(uint8_t *p, uint64_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* Write what is left of the frame begun, as much as the descriptor takes now, SIGPIPE kept
 * from the process: a reader that closed is EPIPE here, and the run goes on. */
static void pipe_push(pipe_sink *s)
{
    sigset_t pipe_set, old, pending;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &pipe_set, &old);
    sigpending(&pending);
    const bool was_pending = sigismember(&pending, SIGPIPE);
    bool epipe = false;
    while (s->done < s->len) {
        ssize_t n = write(s->fd, s->msg + s->done, s->len - s->done);
        if (n > 0) {
            s->done += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EPIPE)
            epipe = true;
        if (epipe && s->fifo) {
            /* A FIFO's reader closed: the frame begun is given up, and the FIFO is opened
             * again at a later frame, for the next reader to start at a frame's header. */
            close(s->fd);
            s->fd = -1;
            s->len = s->done = 0;
            break;
        }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            s->gone = true;
            uam_log(UAM_LOG_WARN, "video", "/%s: %s (every later frame is dropped)",
                    s->v.backend.brick.name, epipe ? "the reader has closed" : strerror(errno));
        }
        break;
    }
    if (epipe && !was_pending) {
        const struct timespec zero = { 0, 0 };
        while (sigtimedwait(&pipe_set, NULL, &zero) < 0 && errno == EINTR)
            ;
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
}

static bool pipe_frame(uam_video *v, const uam_video_frame_info *f)
{
    pipe_sink *s = UAM_CONTAINER_OF(v, pipe_sink, v);
    if (s->gone)
        return false;
    if (s->done < s->len) {   /* a frame begun: finish it first; this one waits for nothing */
        pipe_push(s);
        return false;
    }
    if (s->fd < 0) {   /* a FIFO no reader had open */
        s->fd = open(s->fifo, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (s->fd < 0) {
            if (errno != ENXIO) {
                s->gone = true;
                uam_log(UAM_LOG_WARN, "video", "/%s: cannot open %s: %s (every later frame is "
                        "dropped)", v->backend.brick.name, s->fifo, strerror(errno));
            }
            return false;
        }
    }
    const size_t len = HDR + (size_t)f->w * f->h * 3;
    if (!buf_at_least((void **)&s->msg, &s->cap, len))
        return false;
    uint8_t *p = s->msg;
    memcpy(p, "UAMV", 4);
    put_le(p + 4, 1, 4);
    put_le(p + 8, f->time, 8);
    put_le(p + 16, f->index, 8);
    put_le(p + 24, f->w, 4);
    put_le(p + 28, f->h, 4);
    for (uint32_t y = 0; y < f->h; y++) {
        uint8_t *dst = p + HDR + (size_t)y * f->w * 3;
        const uint8_t *src = row_rgb(f, y, dst);
        if (src != dst)
            memcpy(dst, src, (size_t)f->w * 3);
    }
    s->len = len;
    s->done = 0;
    pipe_push(s);
    if (s->done == 0) {   /* no room at all (or no reader any more): dropped whole */
        s->len = 0;
        return false;
    }
    return !s->gone;
}

static void pipe_destroy(uam_brick *b)
{
    pipe_sink *s = (pipe_sink *)(void *)b;
    /* The rest of a frame begun, a second at most, so that the stream ends whole. */
    for (int waited = 0; s->fd >= 0 && !s->gone && s->done < s->len && waited < 1000; ) {
        struct pollfd pf = { .fd = s->fd, .events = POLLOUT };
        if (poll(&pf, 1, 50) == 0)
            waited += 50;
        pipe_push(s);
    }
    if (s->own && s->fd >= 0)
        close(s->fd);
    free(s->fifo);
    free(s->msg);
}

static const uam_video_ops pipe_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "video-pipe",
                            .destroy = pipe_destroy } },
    .frame = pipe_frame,
};

static pipe_sink *pipe_new(uam_world *w, const char *name, int fd, bool own)
{
    pipe_sink *s = uam_video_new(w, name, sizeof(pipe_sink), &pipe_ops);
    if (s) {
        s->fd = fd;
        s->own = own;
    }
    return s;
}

uam_video *uam_video_pipe_create(uam_world *w, const char *name, const char *path)
{
    if (!path || !*path) {
        uam_log(UAM_LOG_ERROR, "video", "pipe:PATH: the path is empty");
        return NULL;
    }
    struct stat st;
    if (stat(path, &st) == 0 && S_ISFIFO(st.st_mode)) {
        char *fifo = strdup(path);
        int fd = fifo ? open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC) : -1;
        if (!fifo || (fd < 0 && errno != ENXIO)) {
            uam_log(UAM_LOG_ERROR, "video", "cannot open %s: %s", path,
                    fifo ? strerror(errno) : "out of memory");
            free(fifo);
            return NULL;
        }
        pipe_sink *s = pipe_new(w, name, fd, true);
        if (!s) {
            if (fd >= 0)
                close(fd);
            free(fifo);
            return NULL;
        }
        s->fifo = fifo;
        return &s->v;
    }
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NONBLOCK | O_CLOEXEC, 0644);
    if (fd < 0) {
        uam_log(UAM_LOG_ERROR, "video", "cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    pipe_sink *s = pipe_new(w, name, fd, true);
    if (!s)
        close(fd);
    return s ? &s->v : NULL;
}

uam_video *uam_video_fd_create(uam_world *w, const char *name, int fd)
{
    int fl = fd >= 0 ? fcntl(fd, F_GETFL) : -1;
    if (fl < 0 || (fl & O_ACCMODE) == O_RDONLY) {
        uam_log(UAM_LOG_ERROR, "video", "fd:%d: %s", fd, fl < 0 ? "not an open descriptor"
                : "not open for writing");
        return NULL;
    }
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    pipe_sink *s = pipe_new(w, name, fd, false);
    return s ? &s->v : NULL;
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
        char *end = NULL;
        errno = 0;
        long fd = strtol(spec + 3, &end, 10);
        if (end == spec + 3 || *end || errno || fd < 0 || fd > 1 << 20) {
            uam_log(UAM_LOG_ERROR, "video", "fd:N: '%s' is not a descriptor number", spec + 3);
            return NULL;
        }
        return uam_video_fd_create(w, name, (int)fd);
    }
    uam_log(UAM_LOG_ERROR, "video", "unknown video sink '%s' (digest, file:PREFIX, pipe:PATH, "
            "fd:N)", spec);
    return NULL;
}
