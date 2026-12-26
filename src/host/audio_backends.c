/*
 * audio_backends.c - Sinks for audio streams (uam/audio.h): digest, WAV file (16-bit PCM,
 * its header right after every chunk) and pipe (raw chunks with a header, to a FIFO, a file
 * or a descriptor; the writer is media_sink.c's, shared with the video sinks); the chunk
 * digest. Each is a brick of the world (uam/backend.h), its type named after its
 * constructor; the world frees the instance after the type's destroy op.
 */
#define _POSIX_C_SOURCE 200809L   /* pwrite, ftruncate */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uam/audio.h"

#include "media_sink.h"

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define HOST_LE 1
#else
#define HOST_LE 0
#endif

/* ---- sample values ---------------------------------------------------------------------- */

/* Sample i of the chunk's data as its value (audio.h): S16's own, U8's (u - 128) * 256, as
 * the 16 bits of an int16_t. */
static inline uint16_t sample_at(const uam_audio_chunk *c, size_t i)
{
    const uint8_t *p = c->data;
    if (c->format == UAM_SAMPLE_U8)
        return (uint16_t)((p[i] ^ 0x80u) << 8);
    int16_t v;
    memcpy(&v, p + 2 * i, 2);
    return (uint16_t)v;
}

/* Four samples from i as one word, the first in the low 16 bits. */
static inline uint64_t word_at(const uam_audio_chunk *c, size_t i)
{
    uint64_t w;
    if (c->format == UAM_SAMPLE_S16 && HOST_LE) {
        memcpy(&w, (const uint8_t *)c->data + 2 * i, 8);
        return w;
    }
    w = 0;
    for (unsigned j = 0; j < 4; j++)
        w |= (uint64_t)sample_at(c, i + j) << (16 * j);
    return w;
}

/* The chunk's samples as S16 little-endian bytes into out (n * channels * 2). */
static void to_s16le(const uam_audio_chunk *c, uint8_t *out)
{
    const size_t total = (size_t)c->n * c->channels;
    if (c->format == UAM_SAMPLE_S16 && HOST_LE) {
        memcpy(out, c->data, total * 2);
        return;
    }
    for (size_t i = 0; i < total; i++) {
        const uint16_t v = sample_at(c, i);
        out[2 * i] = (uint8_t)v;
        out[2 * i + 1] = (uint8_t)(v >> 8);
    }
}

/* ---- the chunk digest ------------------------------------------------------------------- */

/* The values four to a 64-bit word (the first in the low 16 bits; a last word short of four
 * padded with 0), word k into lane k mod 4, four lanes of the snapshot digest's step side
 * by side. Then the rate and channels, the frame count and the four lanes, chained. */
static uint64_t digest_of(const uam_audio_chunk *c)
{
    uint64_t l[4] = { MEDIA_K, 2 * MEDIA_K, 3 * MEDIA_K, 4 * MEDIA_K };
    const size_t total = (size_t)c->n * c->channels;
    size_t i = 0;
    for (; i + 16 <= total; i += 16) {
        l[0] = media_mix(l[0], word_at(c, i));
        l[1] = media_mix(l[1], word_at(c, i + 4));
        l[2] = media_mix(l[2], word_at(c, i + 8));
        l[3] = media_mix(l[3], word_at(c, i + 12));
    }
    for (unsigned k = 0; i < total; k++) {
        uint64_t w = 0;
        for (unsigned j = 0; j < 4 && i < total; j++, i++)
            w |= (uint64_t)sample_at(c, i) << (16 * j);
        l[k] = media_mix(l[k], w);
    }
    uint64_t h = media_mix(0, c->rate | (uint64_t)c->channels << 32);
    h = media_mix(h, c->n);
    for (unsigned k = 0; k < 4; k++)
        h = media_mix(h, l[k]);
    return h;
}

uint64_t uam_audio_chunk_digest(unsigned rate, unsigned channels, uam_sample_format format,
                                const void *data, size_t n)
{
    if (!data || !uam_sample_size(format) || !n || n > UAM_AUDIO_MAX_FRAMES || !rate
        || rate > UAM_AUDIO_MAX_RATE || !channels || channels > UAM_AUDIO_MAX_CHANNELS)
        return 0;
    const uam_audio_chunk c = { .rate = rate, .channels = channels, .format = format,
                                .data = data, .n = (uint32_t)n };
    return digest_of(&c);
}

/* ---- digest ------------------------------------------------------------------------------- */

/* The chain (count, frames, running) is the stream's state in the snapshots of the machine
 * that took it (snapshot.c, backend.h: Media chains); the marks are the last n chunks' up to the
 * count, each with the running digest after it (as the video digest sink's). */
typedef struct digest_sink {
    uam_audio       a;
    uint64_t        running, frames, count;
    uam_audio_mark *marks;
    uint64_t       *after;
    size_t          n, cap;
} digest_sink;

static bool digest_chunk(uam_audio *a, const uam_audio_chunk *c)
{
    digest_sink *s = UAM_CONTAINER_OF(a, digest_sink, a);
    if (s->n == s->cap) {
        size_t cap = s->cap ? 2 * s->cap : 256;
        uam_audio_mark *m = realloc(s->marks, cap * sizeof(*m));
        if (m)
            s->marks = m;
        uint64_t *af = m ? realloc(s->after, cap * sizeof(*af)) : NULL;
        if (!af)
            return false;
        s->after = af;
        s->cap = cap;
    }
    const uint64_t d = digest_of(c);
    s->running = media_mix(media_mix(s->running, c->time), d);
    s->marks[s->n] = (uam_audio_mark){ c->time, d, c->n };
    s->after[s->n++] = s->running;
    s->frames += c->n;
    s->count++;
    return true;
}

static void digest_destroy(uam_brick *b)
{
    free(((digest_sink *)(void *)b)->marks);
    free(((digest_sink *)(void *)b)->after);
}

static bool digest_chain(const uam_backend *b, uint64_t c[3])
{
    const digest_sink *s = (const digest_sink *)(const void *)b;
    c[0] = s->count;
    c[1] = s->frames;
    c[2] = s->running;
    return true;
}

static void digest_set_chain(uam_backend *b, const uint64_t c[3])
{
    digest_sink *s = (digest_sink *)(void *)b;
    const uint64_t base = s->count - s->n;
    s->n = c[0] > base && c[0] <= s->count && s->after[c[0] - base - 1] == c[2]
         ? (size_t)(c[0] - base) : 0;
    s->count = c[0];
    s->frames = c[1];
    s->running = c[2];
}

static const uam_audio_ops digest_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "audio-digest",
                            .destroy = digest_destroy },
                 .chain = digest_chain, .set_chain = digest_set_chain },
    .chunk = digest_chunk,
};

uam_audio *uam_audio_digest_create(uam_world *w, const char *name)
{
    return uam_audio_new(w, name, sizeof(digest_sink), &digest_ops);
}

bool uam_audio_digest_get(const uam_audio *a, uint64_t *chunks, uint64_t *frames,
                          uint64_t *running)
{
    if (!a || a->ops != &digest_ops)
        return false;
    const digest_sink *s = UAM_CONTAINER_OF(a, digest_sink, a);
    if (chunks)
        *chunks = s->count;
    if (frames)
        *frames = s->frames;
    if (running)
        *running = s->running;
    return true;
}


size_t uam_audio_digest_marks(const uam_audio *a, uam_audio_mark *out, size_t max)
{
    if (!a || a->ops != &digest_ops)
        return 0;
    const digest_sink *s = UAM_CONTAINER_OF(a, digest_sink, a);
    for (size_t i = 0; out && i < max && i < s->n; i++)
        out[i] = s->marks[i];
    return s->n;
}

/* ---- wav: 16-bit PCM, the header right after every chunk ----------------------------------- */

#define WAV_HDR      44u
#define WAV_MAX_DATA (UINT32_MAX - 36u)   /* the RIFF length, 36 + data, in 32 bits */

typedef struct wav_sink {
    uam_audio a;
    char     *path;
    int       fd;          /* -1: a file could not be begun (every later chunk dropped) */
    unsigned  files;       /* files begun: 0 until the first chunk */
    uint32_t  rate, channels;
    uint64_t  data;        /* sample bytes in the current file */
    bool      warned;
    void     *buf;
    size_t    cap;
} wav_sink;

static bool write_all(int fd, const uint8_t *p, size_t n)
{
    while (n) {
        ssize_t k = write(fd, p, n);
        if (k < 0 && errno == EINTR)
            continue;
        if (k <= 0)
            return false;
        p += k;
        n -= (size_t)k;
    }
    return true;
}

static bool pwrite_le32(int fd, uint32_t v, off_t at)
{
    uint8_t b[4];
    media_put_le(b, v, 4);
    ssize_t k;
    do
        k = pwrite(fd, b, 4, at);
    while (k < 0 && errno == EINTR);
    return k == 4;
}

static void wav_warn(wav_sink *s, const char *what)
{
    if (s->warned)
        return;
    s->warned = true;
    uam_log(UAM_LOG_WARN, "audio", "/%s: %s: %s (chunks it cannot write are dropped)",
            s->a.backend.brick.name, what, strerror(errno));
}

/* The file for a chunk of c's rate and channels, its header written: the one open (the
 * first, opened at create, or one whose rate and channels these are, with room), or the
 * next. A file that could not be begun ends the sink: false for every later chunk. */
static bool wav_file_for(wav_sink *s, const uam_audio_chunk *c, size_t bytes)
{
    if (s->fd < 0)
        return false;
    if (s->files && c->rate == s->rate && c->channels == s->channels
        && s->data + bytes <= WAV_MAX_DATA)
        return true;
    if (s->files) {   /* another rate or channel count, or full: the next file */
        close(s->fd);
        s->fd = -1;
        const size_t len = strlen(s->path) + 16;
        char *next = malloc(len);
        if (!next) {
            wav_warn(s, s->path);
            return false;
        }
        snprintf(next, len, "%s.%u", s->path, s->files);
        s->fd = open(next, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        if (s->fd < 0)
            wav_warn(s, next);
        free(next);
        s->files++;
        if (s->fd < 0)
            return false;
    } else {
        s->files = 1;
    }
    s->rate = c->rate;
    s->channels = c->channels;
    s->data = 0;
    uint8_t h[WAV_HDR];
    memcpy(h, "RIFF", 4);
    media_put_le(h + 4, 36, 4);
    memcpy(h + 8, "WAVEfmt ", 8);
    media_put_le(h + 16, 16, 4);
    media_put_le(h + 20, 1, 2);                                /* PCM */
    media_put_le(h + 22, c->channels, 2);
    media_put_le(h + 24, c->rate, 4);
    media_put_le(h + 28, (uint64_t)c->rate * c->channels * 2, 4);   /* bytes a second */
    media_put_le(h + 32, c->channels * 2, 2);                  /* bytes a frame */
    media_put_le(h + 34, 16, 2);                               /* bits a sample */
    memcpy(h + 36, "data", 4);
    media_put_le(h + 40, 0, 4);
    if (!write_all(s->fd, h, WAV_HDR)) {
        wav_warn(s, s->path);
        close(s->fd);
        s->fd = -1;
        return false;
    }
    return true;
}

static bool wav_chunk(uam_audio *a, const uam_audio_chunk *c)
{
    wav_sink *s = UAM_CONTAINER_OF(a, wav_sink, a);
    const size_t bytes = (size_t)c->n * c->channels * 2;
    if (!wav_file_for(s, c, bytes))
        return false;
    uint8_t *out = media_buf_at_least(&s->buf, &s->cap, bytes);
    if (!out)
        return false;
    to_s16le(c, out);
    const uint64_t data = s->data + bytes;
    if (!write_all(s->fd, out, bytes) || !pwrite_le32(s->fd, (uint32_t)(36 + data), 4)
        || !pwrite_le32(s->fd, (uint32_t)data, 40)) {
        wav_warn(s, s->path);
        /* What the header says stays what the file holds: the chunk's bytes cut off. */
        (void)(ftruncate(s->fd, (off_t)(WAV_HDR + s->data)) == 0
               && pwrite_le32(s->fd, (uint32_t)(36 + s->data), 4)
               && pwrite_le32(s->fd, (uint32_t)s->data, 40));
        return false;
    }
    s->data = data;
    return true;
}

static void wav_destroy(uam_brick *b)
{
    wav_sink *s = (wav_sink *)(void *)b;
    if (s->fd >= 0)
        close(s->fd);
    free(s->path);
    free(s->buf);
}

static const uam_audio_ops wav_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "audio-wav",
                            .destroy = wav_destroy } },
    .chunk = wav_chunk,
};

uam_audio *uam_audio_wav_create(uam_world *w, const char *name, const char *path)
{
    char *p = path && *path ? strdup(path) : NULL;
    if (!p) {
        uam_log(UAM_LOG_ERROR, "audio", "wav:PATH: %s", path && *path ? "out of memory"
                : "the path is empty");
        return NULL;
    }
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) {
        uam_log(UAM_LOG_ERROR, "audio", "cannot open %s: %s", p, strerror(errno));
        free(p);
        return NULL;
    }
    wav_sink *s = uam_audio_new(w, name, sizeof(wav_sink), &wav_ops);
    if (!s) {
        close(fd);
        free(p);
        return NULL;
    }
    s->path = p;
    s->fd = fd;
    return &s->a;
}

unsigned uam_audio_wav_files(const uam_audio *a)
{
    return a && a->ops == &wav_ops ? UAM_CONTAINER_OF(a, wav_sink, a)->files : 0;
}

/* ---- pipe: raw chunks with a header --------------------------------------------------------- */

#define HDR 40u

typedef struct pipe_sink {
    uam_audio  a;
    media_pipe p;
} pipe_sink;

static bool pipe_chunk(uam_audio *a, const uam_audio_chunk *c)
{
    pipe_sink *s = UAM_CONTAINER_OF(a, pipe_sink, a);
    const size_t bytes = (size_t)c->n * c->channels * 2;
    uint8_t *p = media_pipe_begin(&s->p, HDR + bytes);
    if (!p)
        return false;
    memcpy(p, "UAMA", 4);
    media_put_le(p + 4, 1, 4);
    media_put_le(p + 8, c->time, 8);
    media_put_le(p + 16, c->index, 8);
    media_put_le(p + 24, c->rate, 4);
    media_put_le(p + 28, c->channels, 4);
    media_put_le(p + 32, c->n, 4);
    media_put_le(p + 36, bytes, 4);
    to_s16le(c, p + HDR);
    return media_pipe_send(&s->p, HDR + bytes);
}

static void pipe_destroy(uam_brick *b)
{
    media_pipe_close(&((pipe_sink *)(void *)b)->p);
}

static const uam_audio_ops pipe_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "audio-pipe",
                            .destroy = pipe_destroy } },
    .chunk = pipe_chunk,
};

/* The sink around an opened pipe writer, which it then owns (closed if the sink is not made). */
static uam_audio *pipe_new(uam_world *w, const char *name, media_pipe *p)
{
    pipe_sink *s = uam_audio_new(w, name, sizeof(pipe_sink), &pipe_ops);
    if (!s) {
        media_pipe_close(p);
        return NULL;
    }
    s->p = *p;
    s->p.name = s->a.backend.brick.name;
    return &s->a;
}

uam_audio *uam_audio_pipe_create(uam_world *w, const char *name, const char *path)
{
    media_pipe p;
    return media_pipe_open_path(&p, "audio", "chunk", path) ? pipe_new(w, name, &p) : NULL;
}

uam_audio *uam_audio_fd_create(uam_world *w, const char *name, int fd)
{
    media_pipe p;
    return media_pipe_open_fd(&p, "audio", "chunk", fd) ? pipe_new(w, name, &p) : NULL;
}

/* ---- spec ----------------------------------------------------------------------------------- */

uam_audio *uam_audio_open(uam_world *w, const char *name, const char *spec)
{
    if (!spec)
        spec = "";
    if (!strcmp(spec, "digest"))
        return uam_audio_digest_create(w, name);
    if (!strncmp(spec, "wav:", 4))
        return uam_audio_wav_create(w, name, spec + 4);
    if (!strncmp(spec, "pipe:", 5))
        return uam_audio_pipe_create(w, name, spec + 5);
    if (!strncmp(spec, "fd:", 3)) {
        int fd;
        return media_fd_number("audio", spec + 3, &fd) ? uam_audio_fd_create(w, name, fd) : NULL;
    }
    uam_log(UAM_LOG_ERROR, "audio", "unknown audio sink '%s' (digest, wav:PATH, pipe:PATH, "
            "fd:N)", spec);
    return NULL;
}
