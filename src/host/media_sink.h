/*
 * media_sink.h - What the video, the audio and the 3D call sinks share (video_backends.c,
 * audio_backends.c, gfx_backends.c): the snapshot digest's step, a buffer kept between calls,
 * little-endian stores, the fd:N spec's number, and the pipe writer: whole messages (a header and
 * its payload) to a FIFO, a file or a descriptor, dropped whole when the reader has no room and
 * never blocking (uam/video.h and uam/audio.h spell out what a reader sees), or waited for
 * (uam/gfx_sink.h). Internal to src/host.
 */
#ifndef UAM_HOST_MEDIA_SINK_H
#define UAM_HOST_MEDIA_SINK_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MEDIA_K UINT64_C(0x9E3779B97F4A7C15)

/* One step of a chain: the snapshot digest's (snapshot.c). */
static inline uint64_t media_mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * MEDIA_K;
    return h ^ (h >> 29);
}

static inline void media_put_le(uint8_t *p, uint64_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* A buffer kept between calls, grown to the largest asked; NULL: out of memory (the buffer
 * as it was). */
void *media_buf_at_least(void **buf, size_t *cap, size_t n);

/* fd:N's number: false, logged under `dom`, if `s` is not one. */
bool  media_fd_number(const char *dom, const char *s, int *fd);

typedef struct media_pipe {
    const char *dom;        /* the log's domain: "video", "audio" */
    const char *unit;       /* what a message is called in the log: "frame", "chunk" */
    const char *name;       /* the stream's name (the log's "/NAME"), set once it has one */
    int         fd;
    bool        own;        /* the pipe opened fd, and closes it */
    char       *fifo;       /* a FIFO not open yet (no reader): opened again at each message */
    bool        gone;       /* the reader closed: every later message is dropped */
    uint8_t    *msg;        /* the message being written */
    size_t      cap;
    size_t      len, done;  /* its length, and what of it is written (done < len: mid-way) */
} media_pipe;

/* PATH: a FIFO (opened without blocking; no reader yet is not an error) or any other path,
 * created or truncated. fd: the caller's open descriptor, made non-blocking, never closed.
 * false, the reason logged, nothing held. */
bool     media_pipe_open_path(media_pipe *p, const char *dom, const char *unit,
                              const char *path);
bool     media_pipe_open_fd(media_pipe *p, const char *dom, const char *unit, int fd);
/* Room for the next message, `len` bytes, to fill; NULL when it is dropped: the reader is
 * gone, the rest of a message begun is still to go (written now, as far as the descriptor
 * takes it), a FIFO has no reader, out of memory. */
uint8_t *media_pipe_begin(media_pipe *p, size_t len);
/* Write the message filled (len bytes, as begun): false if it was dropped whole (no room at
 * all, or the reader gone). A message a write took in part is finished before any later one. */
bool     media_pipe_send(media_pipe *p, size_t len);
/* The same, waiting for the reader: false, logged, if it closed or took nothing for timeout_ms;
 * the pipe is `gone` then. */
bool     media_pipe_send_all(media_pipe *p, size_t len, int timeout_ms);
/* Write the rest of a message begun (a second at most), and close what the pipe opened. */
void     media_pipe_close(media_pipe *p);

#endif /* UAM_HOST_MEDIA_SINK_H */
