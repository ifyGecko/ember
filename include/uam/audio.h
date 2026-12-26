/*
 * uam/audio.h - Audio streams: samples leaving a machine with their virtual times, to a sink
 * on the host (REDESIGN 23.9).
 *
 * An audio stream is a backend (backend.h) of the class UAM_BACKEND_AUDIO: a brick of the
 * world, opened under a name, in no machine's list and in no snapshot's brick list, found as
 * "/NAME", freed by the world after its machines. A device that makes sound gives it
 * samples, a chunk at a time, at the device's own rate:
 *
 *     uam_audio *a = uam_audio_open(w, "audio", "digest");
 *     ...
 *     uam_audio_samples(a, time, 44100, 2, UAM_SAMPLE_S16, buf, n);
 *
 * A chunk is `n` sample frames, a frame being one sample of each of `channels` channels,
 * interleaved (left, right, left, right, ... for two). `time` is the time of its first
 * frame, on the clock of the machine whose device presents it (a device serving an access
 * passes uam_device_now, a timer's callback the clock's now); `rate` is the device's sample
 * rate in frames per emulated second. The sink keeps them and passes them on; nothing else
 * reads them. No sink resamples, paces, or plays: a stream is the device's samples at the
 * device's rate, and a program on the host that plays them (reading the pipe sink) does
 * its own resampling and pacing (REDESIGN 23.16 decision 10: libuam has no host audio).
 *
 * Output only. Nothing returns from an audio stream to the machine: uam_audio_samples
 * returns whether the chunk was well formed, never whether the sink wrote it, so no guest can
 * tell a sink from none, a slow reader from a fast one, or one sink from another. An audio
 * stream is never live (backend.h: UAM_NEED_DETERMINISTIC and the threaded runner take it),
 * takes no input (uam_stream_input returns 0, uam_stream_add_observer -1), and a recorder
 * neither watches nor names it (record.h).
 *
 * Taken. A device that presents to a stream says so with uam_backend_take (backend.h), so
 * that uam_backend_taker and uam_backend_now answer for it (uam-run's --audio asks whether
 * a device took the stream); chunks are accepted either way.
 *
 * Snapshots. A machine presenting to a sink has the state digest it has presenting to none.
 * A digest sink's chain (its chunk and sample frame counts and running digest) is state of
 * the machine whose device took the stream, as video.h's digest sink's is (backend.h, Media
 * chains): a run restored to a state and run on ends with the chain of the run through that
 * state, and the marks follow as video.h's do. Any other sink keeps what it wrote (a WAV
 * file, a pipe's bytes), and the chunks presented after a restore follow it.
 *
 * Sample formats. Two, each a sample as a device's register holds it:
 *   UAM_SAMPLE_S16  int16_t, signed, in the host's byte order, 0 silence
 *   UAM_SAMPLE_U8   uint8_t, unsigned, 128 silence
 * A sample's value is its S16 value: an S16 sample's own, a U8 sample u's (u - 128) * 256.
 * The digest and the sinks take values, so one sound in either format is one sound to every
 * sink, and the file and pipe sinks write S16 little-endian whatever the device gave.
 *
 * The chunk digest (uam_audio_chunk_digest): a 64-bit digest of the rate, the channel count,
 * the frame count and every sample's value, the same for one chunk in either format, at
 * any alignment, on every host (it reads values, not the host's bytes). Not a checksum
 * against tampering: a fingerprint for comparing runs.
 *
 * Sinks (src/host/audio_backends.c), and the specs uam_audio_open reads:
 *
 *   digest      keeps the digest, the time and the frame count of every chunk
 *               (uam_audio_digest_marks), a running digest of them all, the chunk and frame
 *               counts (uam_audio_digest_get). The running digest chains, chunk after chunk,
 *               the chunk's time and digest: running = mix(mix(running, time), digest), from
 *               0, mix as the snapshot digest's; two runs that presented the same chunks at
 *               the same times have the same one. It holds 24 bytes a chunk for the sink's
 *               life.
 *   wav:PATH    a WAV file (RIFF, PCM, 16 bits a sample, little-endian, the rate and channel
 *               count of the stream's first chunk): the 44-byte canonical header, then the
 *               samples. The header's two lengths are written again after every chunk, so a
 *               run that ends without closing the stream (killed, crashed) leaves a file
 *               whose header is right for every chunk it holds whole. A chunk of another
 *               rate or channel count than the file's ends the file and begins the next,
 *               PATH.1, then PATH.2, ... (as a recorder's logs are named, record.h), each
 *               whole and right; so does a chunk that would take the file's data past what
 *               a WAV's 32-bit lengths hold. The file is created (or truncated) when the
 *               stream is opened and its header written at the first chunk: a stream that
 *               presented nothing leaves it empty. An existing file of a name is replaced.
 *               A chunk that cannot be written is dropped (logged once).
 *   pipe:PATH   raw chunks to PATH: a FIFO (opened without blocking; while no reader has
 *               it open, chunks are dropped and the open is tried again at the next chunk),
 *               or any other path, created or truncated (a regular file: every chunk).
 *   fd:N        raw chunks to the open descriptor N (the caller's: made non-blocking, never
 *               closed by the sink).
 *
 * The raw chunk of pipe: and fd:, a 40-byte header then the samples, every integer
 * little-endian:
 *     offset  0  4 bytes  "UAMA"
 *     offset  4  u32      1, the header's version
 *     offset  8  u64      the chunk's time (as given to uam_audio_samples)
 *     offset 16  u64      the chunk's index in the stream, from 0 (a gap: chunks dropped)
 *     offset 24  u32      the rate, frames per emulated second
 *     offset 28  u32      the channel count
 *     offset 32  u32      the frame count n
 *     offset 36  u32      the bytes of samples that follow: n * channels * 2
 *     offset 40           the samples: S16 little-endian, interleaved, frame after frame
 * A reader that is slow or gone never blocks the run and never changes it, exactly as for
 * video.h's pipe: a chunk the descriptor has no room for is dropped whole (none is ever
 * written in part: the rest of a chunk a write took in part is written before any later
 * chunk, and later chunks are dropped until it is); a reader that closes (EPIPE, SIGPIPE kept
 * from the process): on a FIFO the chunk begun is given up and the FIFO is opened again at a
 * later chunk, for the next reader to start at a header; on anything else every later chunk
 * is dropped. uam_audio_dropped counts the chunks dropped. Closing the stream writes the rest
 * of a chunk begun, waiting a second at most for room.
 *
 * Threads. An audio stream is its world's, used by the thread that runs the machine whose
 * device presents to it.
 *
 * Dependencies: backend.h.
 */
#ifndef UAM_AUDIO_H
#define UAM_AUDIO_H

#include "uam/backend.h"
#include "uam/common.h"

typedef enum uam_sample_format {
    UAM_SAMPLE_S16 = 1,   /* int16_t, host byte order, 0 silence */
    UAM_SAMPLE_U8  = 2,   /* uint8_t, 128 silence */
} uam_sample_format;

/* The largest rate (frames per emulated second), channel count and frame count a chunk may
 * have. */
#define UAM_AUDIO_MAX_RATE     1000000u
#define UAM_AUDIO_MAX_CHANNELS 8u
#define UAM_AUDIO_MAX_FRAMES   (1u << 20)

typedef struct uam_audio uam_audio;

/* A well-formed chunk, as a sink's op is given it. */
typedef struct uam_audio_chunk {
    uint64_t          time;       /* as given: the first frame's */
    uint64_t          index;      /* its place in the stream: chunks presented before it */
    uint32_t          rate;
    uint32_t          channels;
    uam_sample_format format;
    const void       *data;       /* n * channels samples, interleaved */
    uint32_t          n;          /* frames */
} uam_audio_chunk;

typedef struct uam_audio_ops {
    uam_backend_ops backend;   /* .brick.type = "audio-digest", .brick.destroy */
    /* A chunk to the sink. Returns false if it was dropped (uam_audio_dropped). */
    bool (*chunk)(uam_audio *a, const uam_audio_chunk *c);
} uam_audio_ops;

struct uam_audio {
    uam_backend          backend;   /* first member: the brick (backend.h) */
    const uam_audio_ops *ops;
    uint64_t             chunks;    /* well-formed chunks presented */
    uint64_t             dropped;   /* of those, the chunks the sink did not write */
    uint64_t             frames;    /* the frames of the chunks presented */
};

/* For a sink implementation: `size` bytes (at least sizeof(uam_audio)), zeroed, beginning
 * with the stream, opened in w as `name` (backend.h). NULL, with the reason logged: the
 * name is not one or is taken (the line names the holder), out of memory. */
void       *uam_audio_new(uam_world *w, const char *name, size_t size, const uam_audio_ops *ops);

/* The brick as an audio stream, or NULL if it is not one (or is NULL). */
static inline uam_audio *uam_brick_audio(uam_brick *b)
{
    uam_backend *be = uam_brick_backend(b);
    return be && be->cls == UAM_BACKEND_AUDIO ? (uam_audio *)(void *)be : NULL;
}

/* Bytes a sample of the format; 0: not a format. */
size_t      uam_sample_size(uam_sample_format format);

/* Present a chunk (above). UAM_ERR_INVALID, nothing presented and nothing logged, when a or
 * data is NULL, n is 0 or above UAM_AUDIO_MAX_FRAMES, the rate 0 or above
 * UAM_AUDIO_MAX_RATE, the channels 0 or above UAM_AUDIO_MAX_CHANNELS, or the format is not
 * one; else UAM_OK, whatever the sink did with it. */
uam_status  uam_audio_samples(uam_audio *a, uint64_t time, unsigned rate, unsigned channels,
                              uam_sample_format format, const void *data, size_t n);
/* Chunks presented, of those dropped by the sink, and the frames presented (0 for NULL). */
uint64_t    uam_audio_chunks(const uam_audio *a);
uint64_t    uam_audio_dropped(const uam_audio *a);
uint64_t    uam_audio_frames(const uam_audio *a);

/* The chunk digest (above); 0 for a chunk uam_audio_samples would refuse. */
uint64_t    uam_audio_chunk_digest(unsigned rate, unsigned channels, uam_sample_format format,
                                   const void *data, size_t n);

/* ---- sinks (src/host) ---- */

/* The sink a spec names (above: digest, wav:PATH, pipe:PATH, fd:N), opened in w as `name`.
 * NULL, with the reason logged: an unknown spec, a path or descriptor that cannot be
 * opened, the name refused. */
uam_audio  *uam_audio_open(uam_world *w, const char *name, const char *spec);
uam_audio  *uam_audio_digest_create(uam_world *w, const char *name);
uam_audio  *uam_audio_wav_create(uam_world *w, const char *name, const char *path);
uam_audio  *uam_audio_pipe_create(uam_world *w, const char *name, const char *path);
uam_audio  *uam_audio_fd_create(uam_world *w, const char *name, int fd);

/* A digest sink's chunk: its time, digest and frame count. */
typedef struct uam_audio_mark {
    uint64_t time;
    uint64_t digest;
    uint64_t frames;
} uam_audio_mark;

/* A digest sink's chunk and frame counts and running digest (above); false, nothing
 * written, if a is not a digest sink. Any pointer may be NULL. */
bool        uam_audio_digest_get(const uam_audio *a, uint64_t *chunks, uint64_t *frames,
                                 uint64_t *running);
/* A digest sink's chunks it holds marks for, the first of them first, up to `max` of them
 * into out (NULL with max 0: none); returns how many it holds (0 if a is not a digest sink):
 * the last ones up to the chunk count, as video.h's marks. */
size_t      uam_audio_digest_marks(const uam_audio *a, uam_audio_mark *out, size_t max);
/* A WAV sink's files written so far (1 after its first chunk, one more at each change); 0
 * if a is not a WAV sink. */
unsigned    uam_audio_wav_files(const uam_audio *a);

#endif /* UAM_AUDIO_H */
