/*
 * uam/backend.h - Backends: the host side of a device, bricks of the world.
 *
 * A backend is where a console's bytes, a network's frames or a disk's blocks go to and
 * come from on the host. Each is a brick of kind UAM_KIND_BACKEND owned by the world: in
 * no machine's list and in no snapshot's brick list (a snapshot does not depend on which
 * backends a run opened), listed by uam_world_next after the bricks placed before it,
 * found by the path "/NAME" (uam_world_find), and freed by the world after its machines,
 * the last opened first. Its name follows the brick name rule ([a-z0-9_.-]+) and is
 * unique among the world's own bricks: opening a second backend of a name already taken
 * is refused, with a line naming the holder. A backend is opened at any time, before or
 * after the world's machines exist and after sealing.
 *
 * Every backend is one of seven classes, each with its header: a character stream
 * (uam_chardev, chardev.h), a network stream (uam_netdev, netdev.h), a block store
 * (uam_blockdev, blockdev.h), a video stream (uam_video, video.h: frames out of a machine),
 * an audio stream (uam_audio, audio.h: samples out of a machine), a stream of 3D calls
 * (uam_gfx_sink, gfx_sink.h; these three are output only and hold nothing a snapshot keeps) or an input stream (uam_input, input.h: key, button
 * and pointer events into a machine). Each begins with a uam_backend, which
 * begins with its brick, and each type's ops begin with a uam_backend_ops, which begins with
 * its brick type ("chardev-stdio", "netdev-udp", "blockdev-file", "video-digest",
 * "audio-wav", ...). The constructors live in src/host (uam/host.h, blockdev.h, video.h,
 * audio.h) and take the world and a name first:
 *
 *     uam_chardev *cd = uam_chardev_open(w, "console", "stdio");
 *
 * A backend implementation allocates its instance with uam_chardev_new, uam_netdev_new or
 * uam_blockdev_new, which zero it, copy the name, and place it in the world; its brick
 * type's destroy op frees what it allocated itself, never the instance, which the world
 * frees.
 *
 * Taken. A device takes a stream in its seal op, by setting the stream's frontend
 * (uam_chardev_set_frontend, uam_netdev_set_frontend, uam_input_set_frontend): the stream
 * records the brick whose seal op is running as its taker, and lets go of it when the
 * frontend is set to none. A storage controller says it took a store with uam_backend_take,
 * when the store is attached to it.
 *
 * Live. A stream whose input comes from the host as the machine runs (a terminal, a
 * socket, a host network interface, a link to a hub in another process that does not keep
 * exact time) is live: its type says so with UAM_BRICK_NONDETERMINISTIC, or, where it
 * depends on the instance, answers with its `live` op (whether its input is open now). A
 * stream is not live while it is held (uam_chardev_hold, uam_input_hold) or when it was
 * opened for output only. UAM_NEED_DETERMINISTIC (world.h) refuses a world where a live
 * stream is taken by a device of one of its machines, as the moment of the check finds it.
 * File, buffer, string and script streams, and the scripted input file, are never live.
 *
 * Queued input is state. What a stream holds undelivered (a chardev's receive ring, a
 * netdev's queue of frames, an input stream's queue of events) is saved with the machine of
 * the device that took it, as the record "backend/NAME" of that machine's snapshot, only
 * when there is something in it: a machine whose streams hold nothing saves what it saved
 * before. The record also holds the place of a source that is mid-way (a script waiting on
 * its second prompt; `midway` below). A stream that is held is not the machine's yet (input waiting for the run to
 * start): it saves nothing, and a restore keeps what it holds, after what the snapshot
 * queued. A restore of a snapshot without the record empties the queue of every stream of
 * the machine that is not held, and leaves a source's place alone; a restore of one with
 * it is refused, naming the stream, when the world has no backend of that name, has one of
 * the other class (chardev, netdev, input), one no device of the machine took, one whose
 * queue is kept elsewhere (UAM_BRICK_STATELESS: a link adapter's, saved with its port), or a
 * source that is not the one whose place the snapshot holds.
 *
 * Media chains. An output stream whose ops give a chain (`chain`, `set_chain`: the digest
 * sinks of video.h and audio.h) and that a brick of a machine took (uam_backend_take: a
 * presenter, a device that makes sound) is state of that machine as far as its chain goes:
 * saved as the record "backend/NAME" (its class, video or audio, and the chain) once the
 * chain has begun, last in the snapshot, and left out of the state digest (the host's record
 * of what was presented, not the guest's: a machine presenting to a digest sink has the
 * digest it has presenting to none). A restore puts each such stream of the machine at the
 * snapshot's chain, or at none (nothing presented) where the snapshot holds none, so a run
 * restored to a state and run on ends with the chain of the run through that state. A
 * snapshot's chain for a stream this run does not have, or has as another sink, is passed
 * over. Every other output stream (a file, a pipe) keeps what it wrote.
 *
 * Stores. A store says which it is: read-only, volatile (writes kept in host memory and
 * saved by its controller with its own state) or persistent (writes reach the host file).
 * A persistent store taken by a device is noted with that device's machine
 * (uam_machine_note_write_through), so UAM_NEED_RESTORABLE, a recorder and a replayer refuse
 * the machine without the board saying so.
 *
 * Threads. A backend is its world's and is touched by the thread that runs that world:
 * input enters (uam_stream_input), observers are told, and queues are read for the time
 * and for a snapshot, on that thread, without a lock. What a backend holds that is the
 * process's (stdin and the terminal's mode, uam/host.h) is written before any world runs
 * or refused when a second owner asks for it (docs/threads.md).
 *
 * Dependencies: brick.h.
 */
#ifndef UAM_BACKEND_H
#define UAM_BACKEND_H

#include "uam/brick.h"

typedef enum uam_backend_class {
    UAM_BACKEND_CHARDEV,    /* a character stream (chardev.h) */
    UAM_BACKEND_NETDEV,     /* a network stream (netdev.h) */
    UAM_BACKEND_BLOCKDEV,   /* a block store (blockdev.h) */
    UAM_BACKEND_VIDEO,      /* a video stream, output only (video.h) */
    UAM_BACKEND_AUDIO,      /* an audio stream, output only (audio.h) */
    UAM_BACKEND_INPUT,      /* an input stream: typed events (input.h) */
    UAM_BACKEND_GFX,        /* a stream of 3D calls, output only (gfx_sink.h) */
} uam_backend_class;

typedef enum uam_store_mode {
    UAM_STORE_READ_ONLY,    /* writes are refused */
    UAM_STORE_VOLATILE,     /* writes stay in host memory; snapshots hold them */
    UAM_STORE_PERSISTENT,   /* writes reach the host file; no restore undoes them */
} uam_store_mode;

typedef struct uam_backend uam_backend;

typedef struct uam_backend_ops {
    uam_brick_type brick;   /* .kind = UAM_KIND_BACKEND, .type = "chardev-stdio", .destroy;
                             * UAM_BRICK_NONDETERMINISTIC: a stream always live while open */
    /* Optional, streams: whether this instance's input comes from the host now (it is open
     * and the host feeds it). With UAM_BRICK_NONDETERMINISTIC set it is not asked. */
    bool (*live)(const uam_backend *b);
    /* Optional, a stream whose source keeps a place of its own (a script: the step it is
     * on, how much of it is sent or matched). `midway`: the source has begun and not ended,
     * so a snapshot holds the place (Queued input, below). `save_place` writes it;
     * `restore_place` reads it and, with `apply`, moves the source there; false: the place
     * is not one of this source's (another script), the reason in why[n], nothing moved. */
    bool (*midway)(const uam_backend *b);
    void (*save_place)(const uam_backend *b, uam_state_writer *w);
    bool (*restore_place)(uam_backend *b, uam_state_reader *r, bool apply, char *why, size_t n);
    /* Optional, a scripted stream (string:, script:, in=): a digest of what it sends and
     * expects, its steps. Its presence says the stream is scripted: a recorder names it in
     * its log instead of recording it, and a replay checks it (record.h). */
    uint64_t (*digest)(const uam_backend *b);
    /* Optional, an output stream (video, audio) whose record of what it was given is a
     * chain (a digest sink, video.h and audio.h): `chain` gives it, c[0] the frames or chunks
     * so far, c[1] and c[2] the sink's own (an audio digest sink's sample frames and its
     * running digest, a video one's 0 and its running digest); false: none to give now.
     * `set_chain` puts the sink at a chain a restore gives (Media chains, below). */
    bool (*chain)(const uam_backend *b, uint64_t c[3]);
    void (*set_chain)(uam_backend *b, const uint64_t c[3]);
} uam_backend_ops;

struct uam_stream_gate;

struct uam_backend {                /* first member of every backend; authors read it */
    uam_brick          brick;       /* brick.machine is NULL: a brick of the world */
    uam_world         *world;
    uam_backend_class  cls;
    uam_store_mode     mode;        /* a store's */
    uam_brick         *taker;       /* the device that took it; NULL: none */
    uam_subs           observers;   /* a stream's: uam_stream_add_observer */
    /* A recorder or a replayer that took the stream (record.h); NULL: none, and its input
     * enters as it is read. The recorder's to set. */
    struct uam_stream_gate *gate;
};

/* The backend as itself, or NULL if the brick is not one (or is NULL). */
static inline uam_backend *uam_brick_backend(uam_brick *b)
{
    return b && b->type->kind == UAM_KIND_BACKEND ? (uam_backend *)(void *)b : NULL;
}

/* Close a backend early: it leaves the world's list, its class lets go of what it holds
 * (a chardev's and a netdev's taps, a netdev's queued frames), its type's destroy op
 * runs, and it is freed. Its taker must have let go of it first (a device's destroy op).
 * NULL: nothing. Backends not closed are closed by their world, after its machines. */
void        uam_backend_close(uam_backend *b);

uam_world  *uam_backend_world(const uam_backend *b);
/* The brick that took the backend (a device), or NULL. */
uam_brick  *uam_backend_taker(const uam_backend *b);
/* A device takes (`by`) or lets go of (NULL) the backend. A persistent store taken by a
 * brick of a machine is noted with that machine as writing through (machine.h); the status
 * is that call's. A storage controller calls it when a store is attached; a stream records its
 * taker when its frontend is set. */
uam_status  uam_backend_take(uam_backend *b, uam_brick *by);
/* Whether the stream is live now (above); false for a store and an output-only stream. */
bool        uam_backend_live(const uam_backend *b);
/* A store's mode; streams are not stores (uam_backend_is_store). */
bool        uam_backend_is_store(const uam_backend *b);
uam_store_mode uam_backend_store_mode(const uam_backend *b);
/* "read-only", "volatile", "persistent". */
const char *uam_store_mode_name(uam_store_mode mode);
/* The brick whose seal op runs in b's world now (NULL: none): what takes a stream whose
 * frontend is set (chardev.h, netdev.h). */
uam_brick  *uam_backend_sealing(const uam_backend *b);

/*
 * Stream input. Input enters a chardev, a netdev or an input stream only through
 * uam_stream_input, stamped with `time`: the virtual time, on the clock of the machine whose
 * device took the stream (uam_backend_now), at which it enters the stream. Stamping moves nothing: the input is
 * queued and handed to the frontend exactly as it would be unstamped, and `time` is what
 * the stream's observers are told. Every source passes the time it delivers at: a buffer
 * or string when the frontend takes from it (its first bytes when it is opened: 0), a
 * script inside the guest write that matched its prompt, a host descriptor at the poll
 * that read it, a link message when its port delivers it, a tool (the monitor's `send`)
 * when it injects.
 *
 * A stream a recorder watches (record.h) keeps what its source passes here and returns len:
 * it enters later, from the recorder's timer, which is when the observers are told. A
 * stream a replayer replays drops what anything but the replayer passes, returning len:
 * its input is the log's.
 *
 * A chardev takes as many bytes as its receive ring has room for and returns how many; a
 * netdev takes `data` as one frame and returns len, or 0 when it drops it (too long, the
 * line down, the queue full); an input stream takes whole encoded events (input.h), as many
 * as its queue has room for, and returns their bytes (an event of no kind ends what it
 * takes, a recorder keeping no more than the events before it either). 0 for a store and a
 * video, audio or 3D stream, which take no input.
 */
size_t      uam_stream_input(uam_backend *b, uint64_t time, const void *data, size_t len);
/* The time on the clock of the machine whose device took b (uam_backend_taker), or 0 while
 * no device of a machine has taken it: the stamp of input that enters now. */
uint64_t    uam_backend_now(const uam_backend *b);
/* An observer of a stream's input (uam_stream_add_observer): every byte a chardev takes
 * (`data`, `len` of what was queued), the encoded events an input stream queued, or frame a netdev's line passes (a frame a full queue
 * drops included), with its time, before the frontend gets it. */
typedef void (*uam_stream_observer_fn)(void *ctx, uam_backend *b, uint64_t time,
                                       const uint8_t *data, size_t len);
/* Observers of a stream's input, any number: a subscriber list (common.h), called in the
 * order added. add returns an id (>= 0; -1 when out of memory, fn is NULL, or b is a store
 * or a video, audio or 3D stream);
 * remove takes that id off, inside a call round too. Closing the stream frees the list. */
int         uam_stream_add_observer(uam_backend *b, uam_stream_observer_fn fn, void *ctx);
void        uam_stream_remove_observer(uam_backend *b, int id);

#endif /* UAM_BACKEND_H */
