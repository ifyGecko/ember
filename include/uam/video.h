/*
 * uam/video.h - Video streams: frames leaving a machine with their virtual times, to a sink
 * on the host (REDESIGN 23.9).
 *
 * A video stream is a backend (backend.h) of the class UAM_BACKEND_VIDEO: a brick of the
 * world, opened under a name, in no machine's list and in no snapshot's brick list, found as
 * "/NAME", freed by the world after its machines. A device, or a board's code that presents
 * a device's display, gives it frames:
 *
 *     uam_video *v = uam_video_open(w, "video", "digest");
 *     ...
 *     uam_video_frame(v, time, width, height, UAM_PIXEL_XRGB8888, rgb, width * 4);
 *
 * `time` is the frame's virtual time on the clock of the machine that presents it (a device
 * serving an access passes uam_device_now, a timer's callback the clock's now): the sink
 * keeps it and passes it on; nothing else reads it.
 *
 * Output only. Nothing returns from a video stream to the machine: uam_video_frame returns
 * whether the frame was well formed, never whether the sink wrote it, so no guest can tell a
 * sink from none, a slow reader from a fast one, or one sink from another. A video stream is
 * never live (backend.h: UAM_NEED_DETERMINISTIC and the threaded runner take it), takes no
 * input (uam_stream_input returns 0, uam_stream_add_observer -1), and a recorder neither
 * watches nor names it (record.h).
 *
 * Taken. A device that presents to a stream may say so with uam_backend_take (backend.h), so
 * that uam_backend_taker and uam_backend_now answer for it; frames are accepted either way.
 *
 * Snapshots. A machine presenting to a sink has the state digest it has presenting to none.
 * A digest sink's chain (its frame count and running digest) is state of the machine whose
 * brick took the stream (a presenter, uam_backend_take): saved in its snapshots as the record
 * "backend/NAME" once a frame was presented, left out of the state digest (backend.h, Media
 * chains), and put back by a restore (to none where the snapshot holds none), so a run
 * restored to a state and run on ends with the frame count and running digest of the run
 * through that state, in this process or another. Its marks follow: those of the frames up
 * to the restored count stay where they lead to the restored chain (a restore to an earlier
 * snapshot of the same run), and the rest go (a restore of another run's, or another
 * process's: the marks then begin at the restored count). Any other sink keeps what it
 * wrote (a file sink's files, a pipe's bytes), and the frames presented after a restore
 * follow them, as a console's output after a restore follows what it wrote before.
 *
 * Pixel formats. Two: UAM_PIXEL_XRGB8888, a uint32_t a pixel holding 0x00RRGGBB in the
 * host's byte order, its top byte ignored (what uam_vga_render gives, dev/vga.h), and
 * UAM_PIXEL_RGB888, three bytes a pixel, red, green, blue (what the file and pipe sinks
 * write). A frame is `h` rows of `w` pixels, row r at pixels + r * stride (stride in bytes,
 * at least w times the pixel's size), rows top to bottom, pixels left to right.
 *
 * The frame digest (uam_video_frame_digest): a 64-bit digest of the width, the height and
 * each pixel's red, green and blue, the same for one picture in either format and at any
 * stride, the same on every host. Not a checksum against tampering: a fingerprint for
 * comparing runs.
 *
 * Sinks (src/host/video_backends.c), and the specs uam_video_open reads:
 *
 *   digest      keeps the digest and the time of every frame (uam_video_digest_marks), a
 *               running digest of them all and the frame count (uam_video_digest_get).
 *               The running digest chains, frame after frame, the frame's time and digest:
 *               running = mix(mix(running, time), digest), from 0, mix as the snapshot
 *               digest's; two runs that presented the same frames at the same times have
 *               the same one. It holds 16 bytes a frame for the sink's life.
 *   file:PREFIX each frame to its own file PREFIX<n>.ppm, n the frame's index in the
 *               stream counted from 0 and written as six digits at least (frame-000000.ppm
 *               for file:frame-): a binary PPM (netpbm's "P6", maxval 255, no comment):
 *               "P6\n<w> <h>\n255\n" then the rows' RGB bytes. One uncompressed file a
 *               frame, which every image tool opens as it is and which is whole once
 *               written; an existing file of the name is replaced. A file that cannot be
 *               written is a dropped frame (logged once).
 *   pipe:PATH   raw frames to PATH: a FIFO (opened without blocking; while no reader has
 *               it open, frames are dropped and the open is tried again at the next frame),
 *               or any other path, created or truncated (a regular file: every frame).
 *   fd:N        raw frames to the open descriptor N (the caller's: made non-blocking, never
 *               closed by the sink).
 *
 * The raw frame of pipe: and fd:, a 32-byte header then the pixels, every integer
 * little-endian:
 *     offset  0  4 bytes  "UAMV"
 *     offset  4  u32      1, the header's version
 *     offset  8  u64      the frame's time (as given to uam_video_frame)
 *     offset 16  u64      the frame's index in the stream, from 0 (a gap: frames dropped)
 *     offset 24  u32      width
 *     offset 28  u32      height
 *     offset 32           width * height * 3 bytes: RGB888, rows top to bottom, no padding
 * A reader that is slow or gone never blocks the run and never changes it: a frame the
 * descriptor has no room for is dropped whole (none is ever written in part: the rest of a
 * frame a write took in part is written before any later frame, and later frames are
 * dropped until it is). A reader that closes (EPIPE, with SIGPIPE kept from the process):
 * on a FIFO the frame begun is given up and the FIFO is opened again at a later frame, for
 * the next reader to start at a header; on anything else every later frame is dropped.
 * Dropping rather than blocking: a blocked write would tie the run's speed to the reader's,
 * and a guest's state depends on neither. uam_video_dropped counts the frames dropped.
 * Closing the stream writes the rest of a frame begun, waiting a second at most for room.
 *
 * Threads. A video stream is its world's, used by the thread that runs that world.
 *
 * Dependencies: backend.h.
 */
#ifndef UAM_VIDEO_H
#define UAM_VIDEO_H

#include "uam/backend.h"
#include "uam/common.h"

typedef enum uam_pixel_format {
    UAM_PIXEL_XRGB8888 = 1,   /* uint32_t 0x00RRGGBB, host byte order, top byte ignored */
    UAM_PIXEL_RGB888   = 2,   /* bytes R, G, B */
} uam_pixel_format;

/* The largest width and height a frame may have. */
#define UAM_VIDEO_MAX_DIM 16384u

typedef struct uam_video uam_video;

/* A well-formed frame, as a sink's op is given it. */
typedef struct uam_video_frame_info {
    uint64_t         time;     /* as given */
    uint64_t         index;    /* its place in the stream: frames presented before it */
    uint32_t         w, h;
    uam_pixel_format format;
    const void      *pixels;
    size_t           stride;   /* bytes from a row to the next */
} uam_video_frame_info;

typedef struct uam_video_ops {
    uam_backend_ops backend;   /* .brick.type = "video-digest", .brick.destroy */
    /* A frame to the sink. Returns false if it was dropped (uam_video_dropped). */
    bool (*frame)(uam_video *v, const uam_video_frame_info *f);
} uam_video_ops;

struct uam_video {
    uam_backend          backend;   /* first member: the brick (backend.h) */
    const uam_video_ops *ops;
    uint64_t             frames;    /* well-formed frames presented */
    uint64_t             dropped;   /* of those, the frames the sink did not write */
};

/* For a sink implementation: `size` bytes (at least sizeof(uam_video)), zeroed, beginning
 * with the stream, opened in w as `name` (backend.h). NULL, with the reason logged: the
 * name is not one or is taken (the line names the holder), out of memory. */
void       *uam_video_new(uam_world *w, const char *name, size_t size, const uam_video_ops *ops);

/* The brick as a video stream, or NULL if it is not one (or is NULL). */
static inline uam_video *uam_brick_video(uam_brick *b)
{
    uam_backend *be = uam_brick_backend(b);
    return be && be->cls == UAM_BACKEND_VIDEO ? (uam_video *)(void *)be : NULL;
}

/* Bytes a pixel of the format; 0: not a format. */
size_t      uam_pixel_size(uam_pixel_format format);

/* Present a frame (above). UAM_ERR_INVALID, nothing presented and nothing logged, when v or
 * pixels is NULL, w or h is 0 or above UAM_VIDEO_MAX_DIM, the format is not one, or the
 * stride is below a row's bytes; else UAM_OK, whatever the sink did with it. */
uam_status  uam_video_frame(uam_video *v, uint64_t time, unsigned w, unsigned h,
                            uam_pixel_format format, const void *pixels, size_t stride);
/* Frames presented, and of those dropped by the sink (0 for NULL). */
uint64_t    uam_video_frames(const uam_video *v);
uint64_t    uam_video_dropped(const uam_video *v);

/* The frame digest (above); 0 for a frame uam_video_frame would refuse. */
uint64_t    uam_video_frame_digest(unsigned w, unsigned h, uam_pixel_format format,
                                   const void *pixels, size_t stride);

/* ---- sinks (src/host) ---- */

/* The sink a spec names (above: digest, file:PREFIX, pipe:PATH, fd:N), opened in w as `name`.
 * NULL, with the reason logged: an unknown spec, a path or descriptor that cannot be
 * opened, the name refused. */
uam_video  *uam_video_open(uam_world *w, const char *name, const char *spec);
uam_video  *uam_video_digest_create(uam_world *w, const char *name);
uam_video  *uam_video_file_create(uam_world *w, const char *name, const char *prefix);
uam_video  *uam_video_pipe_create(uam_world *w, const char *name, const char *path);
uam_video  *uam_video_fd_create(uam_world *w, const char *name, int fd);

/* A digest sink's frame: its time and digest. */
typedef struct uam_video_mark {
    uint64_t time;
    uint64_t digest;
} uam_video_mark;

/* A digest sink's frame count and running digest (above); false, nothing written, if v is
 * not a digest sink. Either pointer may be NULL. */
bool        uam_video_digest_get(const uam_video *v, uint64_t *frames, uint64_t *running);
/* A digest sink's frames it holds marks for, the first of them first, up to `max` of them
 * into out (NULL with max 0: none); returns how many it holds (0 if v is not a digest sink).
 * They are the last ones up to the frame count: all of them, but after a restore that drops
 * marks (Snapshots, above), from there on. */
size_t      uam_video_digest_marks(const uam_video *v, uam_video_mark *out, size_t max);

#endif /* UAM_VIDEO_H */
