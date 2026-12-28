/*
 * uam/gfx_sink.h - Streams of 3D calls (uam/gfx_stream.h) leaving a machine, to a sink on the
 * host.
 *
 * Such a stream is a backend (backend.h) of the class UAM_BACKEND_GFX, as a video stream is one: a
 * brick of the world, found as "/NAME", in no machine's list and in no snapshot. uam-run --gfx SINK
 * opens "/gfx"; the board gives it to its 3D device:
 *
 *     uam_gfx_sink *k = uam_brick_gfx_sink(uam_world_find(w, "/gfx"));
 *     if (k)
 *         uam_gfx_capture_to(gfx, dev, space, k);         (uam/dev/gfx_capture.h)
 *
 * Output only: a guest cannot tell a sink from none, nor a slow reader from a fast one; it is never
 * live, has no input and no observer, and a recorder passes it by. A machine writing to one has the
 * state, and the state digest, of one that writes to none; its snapshots hold nothing of it.
 *
 * Sinks, and the specs uam_gfx_sink_open reads:
 *
 *   digest       counts the bytes and keeps a digest of them, to compare runs.
 *   file:PATH    the stream as a file, created or truncated. A write that fails closes the stream.
 *   pipe:PATH[,timeout=SECONDS]
 *                to a FIFO that a reader opens, a program that draws. Unlike a video frame, a call
 *                that is lost spoils every later frame, so a reader that is slow is WAITED for: the
 *                emulation stands still on the host, and no virtual time passes. A reader that
 *                closes the FIFO, or that takes nothing for SECONDS (10), closes the stream, with
 *                a warning; the run goes on without it. Opening waits as long for a reader to
 *                come, and fails if none does.
 *
 * A closed stream stays closed, and costs nothing more.
 *
 * Threads. A stream is its world's, used by the thread that runs the machine that took it.
 *
 * Dependencies: backend.h.
 */
#ifndef UAM_GFX_SINK_H
#define UAM_GFX_SINK_H

#include "uam/backend.h"
#include "uam/common.h"

struct uam_space;
typedef struct uam_gfx_sink uam_gfx_sink;

typedef struct uam_gfx_sink_ops {
    uam_backend_ops backend;    /* .brick.type = "gfx-digest", .brick.destroy */
    /* The next n bytes. false: the stream is closed (the reason is logged by the sink). */
    bool (*write)(uam_gfx_sink *k, const uint8_t *bytes, size_t n);
    /* Optional: a frame ended: what was kept back goes out. false: as write. */
    bool (*flush)(uam_gfx_sink *k);
} uam_gfx_sink_ops;

struct uam_gfx_sink {
    uam_backend             backend;    /* first member: the brick (backend.h) */
    const uam_gfx_sink_ops *ops;
    uint64_t                bytes;      /* given to the sink and taken */
    bool                    closed;
    struct uam_space       *space;      /* what the capture that writes here reads */
};

/* For a sink implementation, as uam_video_new. */
void         *uam_gfx_sink_new(uam_world *w, const char *name, size_t size,
                               const uam_gfx_sink_ops *ops);

/* The brick as a stream of 3D calls, or NULL if it is not one (or is NULL). */
static inline uam_gfx_sink *uam_brick_gfx_sink(uam_brick *b)
{
    uam_backend *be = uam_brick_backend(b);
    return be && be->cls == UAM_BACKEND_GFX ? (uam_gfx_sink *)(void *)be : NULL;
}

/* The next n bytes of the stream; the end of a frame. false: it is closed. */
bool          uam_gfx_sink_write(uam_gfx_sink *k, const void *bytes, size_t n);
bool          uam_gfx_sink_flush(uam_gfx_sink *k);

/* ---- sinks (src/host) ---- */

/* The sink a spec names (above), opened in w as `name`. NULL, with the reason logged. */
uam_gfx_sink *uam_gfx_sink_open(uam_world *w, const char *name, const char *spec);
uam_gfx_sink *uam_gfx_sink_digest_create(uam_world *w, const char *name);
uam_gfx_sink *uam_gfx_sink_file_create(uam_world *w, const char *name, const char *path);
uam_gfx_sink *uam_gfx_sink_pipe_create(uam_world *w, const char *name, const char *path,
                                       unsigned timeout_ms);
#define UAM_GFX_SINK_TIMEOUT_MS 10000u

/* A digest sink's bytes so far and their digest, which does not depend on how they were cut;
 * false, nothing written, if k is not a digest sink. Either pointer may be NULL. */
bool          uam_gfx_sink_digest_get(const uam_gfx_sink *k, uint64_t *bytes, uint64_t *digest);

#endif /* UAM_GFX_SINK_H */
