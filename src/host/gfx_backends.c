/*
 * gfx_backends.c - Sinks for streams of 3D calls (uam/gfx_sink.h): digest, file and pipe. Each is a
 * brick of the world (uam/backend.h), as the video sinks are; the pipe's writer is media_sink.c's,
 * waiting for its reader.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "uam/gfx_sink.h"

#include "media_sink.h"

/* ---- digest --------------------------------------------------------------------------------- */

typedef struct digest_sink {
    uam_gfx_sink k;
    uint64_t     h, word;       /* the chain over whole words; the bytes of the next one */
} digest_sink;

static bool digest_write(uam_gfx_sink *k, const uint8_t *p, size_t n)
{
    digest_sink *s = UAM_CONTAINER_OF(k, digest_sink, k);
    for (uint64_t at = k->bytes; n; at++, p++, n--) {
        s->word |= (uint64_t)*p << at % 8 * 8;
        if (at % 8 == 7) {
            s->h = media_mix(s->h, s->word);
            s->word = 0;
        }
    }
    return true;
}

static const uam_gfx_sink_ops digest_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "gfx-digest" } },
    .write = digest_write,
};

uam_gfx_sink *uam_gfx_sink_digest_create(uam_world *w, const char *name)
{
    return uam_gfx_sink_new(w, name, sizeof(digest_sink), &digest_ops);
}

bool uam_gfx_sink_digest_get(const uam_gfx_sink *k, uint64_t *bytes, uint64_t *digest)
{
    if (!k || k->ops != &digest_ops)
        return false;
    const digest_sink *s = UAM_CONTAINER_OF(k, digest_sink, k);
    if (bytes)
        *bytes = k->bytes;
    if (digest)
        *digest = media_mix(media_mix(s->h, s->word), k->bytes);
    return true;
}

/* ---- file ------------------------------------------------------------------------------------- */

typedef struct file_sink {
    uam_gfx_sink k;
    FILE        *f;
} file_sink;

static bool file_failed(uam_gfx_sink *k)
{
    uam_log(UAM_LOG_WARN, "gfx", "/%s: cannot write the file: %s (the stream ends here)",
            k->backend.brick.name, strerror(errno));
    return false;
}

static bool file_write(uam_gfx_sink *k, const uint8_t *p, size_t n)
{
    file_sink *s = UAM_CONTAINER_OF(k, file_sink, k);
    return fwrite(p, 1, n, s->f) == n || file_failed(k);
}

static void file_destroy(uam_brick *b)
{
    file_sink *s = (file_sink *)(void *)b;
    if (s->f && fclose(s->f) && !s->k.closed)
        file_failed(&s->k);
}

static const uam_gfx_sink_ops file_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "gfx-file",
                            .destroy = file_destroy } },
    .write = file_write,
};

static bool is_fifo(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISFIFO(st.st_mode);
}

uam_gfx_sink *uam_gfx_sink_file_create(uam_world *w, const char *name, const char *path)
{
    if (!path || !*path || is_fifo(path)) {
        uam_log(UAM_LOG_ERROR, "gfx", "file:PATH: %s", path && *path ? "it is a FIFO: pipe:PATH"
                                                                     : "the path is empty");
        return NULL;
    }
    FILE *f = fopen(path, "wb");
    if (!f) {
        uam_log(UAM_LOG_ERROR, "gfx", "cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    file_sink *s = uam_gfx_sink_new(w, name, sizeof(file_sink), &file_ops);
    if (!s) {
        fclose(f);
        return NULL;
    }
    s->f = f;
    return &s->k;
}

/* ---- pipe ------------------------------------------------------------------------------------------ */

typedef struct pipe_sink {
    uam_gfx_sink k;
    media_pipe   p;
    int          timeout;       /* ms */
    size_t       have;          /* bytes kept back */
    uint8_t      buf[1 << 16];
} pipe_sink;

static bool pipe_flush(uam_gfx_sink *k)
{
    pipe_sink *s = UAM_CONTAINER_OF(k, pipe_sink, k);
    const size_t n = s->have;
    s->have = 0;
    if (!n)
        return true;
    uint8_t *m = media_pipe_begin(&s->p, n);
    if (!m)
        return false;
    memcpy(m, s->buf, n);
    return media_pipe_send_all(&s->p, n, s->timeout);
}

static bool pipe_write(uam_gfx_sink *k, const uint8_t *p, size_t n)
{
    pipe_sink *s = UAM_CONTAINER_OF(k, pipe_sink, k);
    while (n) {
        const size_t room = sizeof s->buf - s->have, m = n < room ? n : room;
        memcpy(s->buf + s->have, p, m);
        s->have += m;
        p += m;
        n -= m;
        if (s->have == sizeof s->buf && !pipe_flush(k))
            return false;
    }
    return true;
}

static void pipe_destroy(uam_brick *b)
{
    pipe_sink *s = (pipe_sink *)(void *)b;
    if (!s->k.closed)
        pipe_flush(&s->k);
    media_pipe_close(&s->p);
}

static const uam_gfx_sink_ops pipe_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "gfx-pipe",
                            .destroy = pipe_destroy } },
    .write = pipe_write,
    .flush = pipe_flush,
};

uam_gfx_sink *uam_gfx_sink_pipe_create(uam_world *w, const char *name, const char *path,
                                       unsigned timeout_ms)
{
    if (!path || !is_fifo(path)) {
        uam_log(UAM_LOG_ERROR, "gfx", "pipe:PATH: '%s' is not a FIFO (mkfifo makes one; "
                "file:PATH writes a file)", path ? path : "");
        return NULL;
    }
    /* Opened without blocking it fails while there is no reader: ask until there is one. */
    int fd;
    for (unsigned waited = 0; ; waited += 10) {
        fd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0 || errno != ENXIO || waited >= timeout_ms)
            break;
        const struct timespec ten = { 0, 10 * 1000 * 1000 };
        nanosleep(&ten, NULL);
    }
    media_pipe p;
    if (fd < 0 || !media_pipe_open_fd(&p, "gfx", "call", fd)) {
        if (fd < 0)
            uam_log(UAM_LOG_ERROR, "gfx", "cannot open %s: %s", path, errno == ENXIO
                    ? "no reader came to it" : strerror(errno));
        else
            close(fd);
        return NULL;
    }
    p.own = true;
    pipe_sink *s = uam_gfx_sink_new(w, name, sizeof(pipe_sink), &pipe_ops);
    if (!s) {
        media_pipe_close(&p);
        return NULL;
    }
    s->p = p;
    s->p.name = s->k.backend.brick.name;
    s->timeout = timeout_ms > 1 << 30 ? 1 << 30 : (int)timeout_ms;
    return &s->k;
}

/* ---- spec ------------------------------------------------------------------------------------------- */

static uam_gfx_sink *open_pipe(uam_world *w, const char *name, const char *spec)
{
    static const char key[] = ",timeout=";
    const char *t = strstr(spec, key);
    char *end = NULL;
    const unsigned long s = t ? strtoul(t + strlen(key), &end, 10) : UAM_GFX_SINK_TIMEOUT_MS / 1000;
    if (t && (t[strlen(key)] < '0' || t[strlen(key)] > '9' || *end || !s || s > 86400)) {
        uam_log(UAM_LOG_ERROR, "gfx", "pipe:%s: timeout=SECONDS, 1 to 86400", spec);
        return NULL;
    }
    char *path = strdup(spec);
    if (!path)
        return NULL;
    if (t)
        path[t - spec] = 0;
    uam_gfx_sink *k = uam_gfx_sink_pipe_create(w, name, path, (unsigned)s * 1000);
    free(path);
    return k;
}

uam_gfx_sink *uam_gfx_sink_open(uam_world *w, const char *name, const char *spec)
{
    if (!spec)
        spec = "";
    if (!strcmp(spec, "digest"))
        return uam_gfx_sink_digest_create(w, name);
    if (!strncmp(spec, "file:", 5))
        return uam_gfx_sink_file_create(w, name, spec + 5);
    if (!strncmp(spec, "pipe:", 5))
        return open_pipe(w, name, spec + 5);
    uam_log(UAM_LOG_ERROR, "gfx", "unknown sink '%s' (digest, file:PATH, "
            "pipe:PATH[,timeout=SECONDS])", spec);
    return NULL;
}
