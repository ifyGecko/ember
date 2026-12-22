/*
 * uam/record.h - The recorder and the replayer: a run's live input kept in a file, and the
 * run made again from it (REDESIGN 23.8).
 *
 * Live input (a terminal, a socket, a host network interface: backend.h, "Live") is the one
 * thing of a run that does not follow from the machine's state. A RECORDER placed on a
 * world takes the live streams it watches between the host and the machine: under it, what
 * the host loop reads from such a stream does not enter at the poll that read it. The
 * recorder keeps it and enters it from a timer of the taking machine's clock, at the
 * poll's time plus one tick (the machine's root ticks), in the order class
 * UAM_TIMER_ORDER_INPUT (clock.h: after every other timer of its tick); the timer enters
 * what the stream has room for (a chardev's ring, a netdev's queue) and keeps the rest,
 * and the host loop reads nothing more from that stream while it keeps anything (its
 * descriptor is not polled, uam_chardev_room and uam_netdev_can_input say no room); a
 * later poll arms the timer again for what is kept. Each entry is written to the LOG
 * with its time, its stream and its bytes. A REPLAYER placed with a log in the
 * recorder's stead enters the logged bytes at the logged times through the same path, from
 * a timer of the same order class, and reads nothing from the host on the streams it
 * replays: the machine's run is then the same function of the same entries, and a replay
 * is exact by construction. A replayer is deterministic (UAM_NEED_DETERMINISTIC takes a
 * stream it replays, which is not live then); a recorder is not.
 *
 * Without a recorder or a replayer nothing of this runs: a stream enters its input at the
 * poll that read it, as always, and a world pays nothing.
 *
 * Scripted sources (string:, script:FILE, file:OUT,in=FILE; a backend with the `digest`
 * op, backend.h) are not recorded: they enter inside the guest write that matched a
 * prompt, which no timer can stand for, and a replay runs them as themselves. The log
 * names each by its stream's name, its spec (uam_recorder_script_spec; "" when not given)
 * and its digest, and a replay refuses a world whose stream of that name has another
 * digest.
 *
 * Bricks. A recorder and a replayer are bricks of the world (kind UAM_KIND_RECORDER, types
 * "recorder" and "replayer"), of no machine, found by "/NAME" (uam_world_find), listed by
 * uam_world_next, in no snapshot's brick list (a log of a run is replayed on the world
 * without the recorder). Freed with the world, before its machines; a recorder begun and
 * not ended is ended then (its closing record written).
 *
 *     uam_recorder *r = uam_world_add_recorder(w, "recorder", "session.log");
 *     uam_world_seal(w);  ...load an image, or restore a snapshot...
 *     uam_recorder_watch_all(r);                 (or uam_recorder_watch each stream)
 *     uam_recorder_begin(r, UAM_RECORD_POWER_ON);
 *     uam_machine_run(m, 0);
 *     uam_recorder_end(r);
 *
 *     uam_replayer *p = uam_world_add_replayer(w, "replayer", "session.log");
 *     uam_world_seal(w);  ...the same image or snapshot...
 *     uam_replayer_begin(p, UAM_RECORD_POWER_ON, why, sizeof(why));
 *     uam_machine_run(m, 0);                     (stops at the log's end time)
 *     uam_replayer_result(p, &res);              (res.agree: every digest equal)
 *
 * The log, format 1 (integers little-endian; str = u16 length + bytes, no NUL):
 *     "UAMRLOG\0", u32 format (1), u32 flags (0), str ember's version ("ABI N")
 *     u32 machine count, then per machine in the order created: str name, u32 brick count,
 *         per brick: u8 kind, str type, str name; u32 altering instrument count, per
 *         instrument: str type, str name (the brick list as format 5 snapshots write it)
 *     u8 start (uam_record_start), u8 has digest, u64 digest of the world's state when
 *         recording began (a restored start: the restored snapshot's digest)
 *     u32 stream count, per stream: u8 class (uam_backend_class), str name, u32 the index
 *         of the machine whose device took it
 *     u32 script count, per script: str stream name, str spec, u64 digest
 *     records, each a u8 tag:
 *         1, an entry: u64 time (the taking machine's root ticks), u32 stream index,
 *            u32 length, the bytes (a chardev's bytes as one entry, a netdev's one frame)
 *         2, the closing record, the last: u64 end time (machine 0's root ticks), u32
 *            machine count, per machine: u64 its root ticks, u8 has digest, u64 digest
 *     and nothing after the closing record.
 * A replay refuses (at uam_world_add_replayer) a file that is not a log, of a format it
 * does not read, truncated, or without its closing record; and (at uam_replayer_begin) a
 * world whose machines or brick lists differ from the log's, whose start differs (the kind,
 * or the digest), without a stream the log names (of its class, taken by a device of the
 * machine the log names), or whose scripted stream has another digest: each naming the
 * first difference. ember's version is written and shown, not compared.
 *
 * End and agreement. A replay stops at the closing record as a time limit does: begin sets
 * the machine's time limit (uam_machine_set_max_time) to the log's end time unless it has
 * an earlier one. uam_replayer_result then says whether the machine reached it, every
 * entry entered, and every machine's state digest equal to the log's.
 *
 * The tools (decision 8 of REDESIGN 23.16). The monitor and gdb read a recorded or replayed
 * run freely. A write they make (memory, a register, gdb's continue at an address, a
 * monitor `write`, `load`, `send`, `input`, `link inject`, `irq`, `reset`, `rule`,
 * `mmio-rule`) is refused while recording, naming the recorder, and ends a replay as
 * "diverged": the replayer enters nothing more, and its streams take host input again from
 * then on. uam_record_tool_write is the check a tool makes. A snapshot restore (the
 * monitor's `snap load` among them) is refused in both (below).
 *
 * Not yet (stage B2 of REDESIGN 23.13), each refused with a line rather than run
 * inexactly: a world of several machines, a machine of several harts, the threaded runner
 * (recording on threads is refused for good with live input, decision 9), a snapshot
 * restore while a recorder or replayer is begun (a replay's place is not in snapshots
 * yet; UAM_NEED_RESTORABLE refuses such a world, so does the fuzz harness). A snapshot may
 * be taken while recording or replaying (its digest is the run's); the recorder's and the
 * replayer's timers are the host's (uam_timer.host): not in it.
 *
 * Threads: the world's thread, as its backends.
 *
 * Dependencies: world.h, backend.h.
 */
#ifndef UAM_RECORD_H
#define UAM_RECORD_H

#include "uam/backend.h"
#include "uam/world.h"

typedef struct uam_recorder uam_recorder;
typedef struct uam_replayer uam_replayer;

#define UAM_RECORD_FORMAT 1u

/* How the recorded run began: from power-on (sealing, an image loaded, a reset), or from a
 * snapshot restored. Written in the log with the state's digest; a replay is begun the same
 * way. */
typedef enum uam_record_start {
    UAM_RECORD_POWER_ON = 0,
    UAM_RECORD_RESTORED = 1,
} uam_record_start;

/* ---- the recorder ---- */

/* Place a recorder named `name` in w, writing its log to `path` (created or truncated at
 * uam_recorder_begin). Before or after sealing. NULL, with the reason logged: the name is
 * not one or is taken, the world has a recorder or a replayer already. Placed before
 * sealing, sealing refuses (a "fit:" line) what it does not take yet (above). */
uam_recorder *uam_world_add_recorder(uam_world *w, const char *name, const char *path);
uam_brick    *uam_recorder_brick(uam_recorder *r);
/* Watch stream b (a chardev or a netdev of r's world a device took): from begin on, its live
 * input enters by the recorder's timers and is logged. Before begin. UAM_ERR_INVALID (a
 * line): not a stream, scripted (it has a digest: it is named, not recorded), taken by no
 * device, watched already. */
uam_status    uam_recorder_watch(uam_recorder *r, uam_backend *b);
/* Watch every stream of the world a device took that is not scripted, in the order opened;
 * how many. */
unsigned      uam_recorder_watch_all(uam_recorder *r);
/* The spec a scripted stream was opened with ("script:boot.txt"), written in the log beside
 * its digest. Before begin; optional. */
uam_status    uam_recorder_script_spec(uam_recorder *r, uam_backend *b, const char *spec);
/* Begin: the world is sealed and stands where the run starts. Writes the log's header
 * (taking a snapshot of the world for the start's digest) and takes the watched streams.
 * UAM_ERR_INVALID with the reason logged (above, or the file). */
uam_status    uam_recorder_begin(uam_recorder *r, uam_record_start start);
/* End: the streams are let go (what is kept and not entered is dropped), the closing record
 * written (a snapshot of the world for the digests), the log closed. Once; a world freed
 * with its recorder begun ends it. UAM_ERR_INVALID: not begun, or writing failed (logged). */
uam_status    uam_recorder_end(uam_recorder *r);
/* Entries written so far. */
uint64_t      uam_recorder_entries(const uam_recorder *r);

/* ---- the replayer ---- */

/* Place a replayer named `name` in w with the log at `path`, which is read whole now. NULL,
 * with the reason logged: the file (not a log, another format, truncated, no closing
 * record), the name, the world has a recorder or a replayer already. Placed before
 * sealing, sealing refuses what it does not take yet. */
uam_replayer *uam_world_add_replayer(uam_world *w, const char *name, const char *path);
uam_brick    *uam_replayer_brick(uam_replayer *p);
/* Begin, where the recording began (sealed, the same image loaded or snapshot restored):
 * checks the world against the log (above), takes the streams it names, arms its first
 * entry and the end. UAM_ERR_INVALID with the first difference in why[n] (and logged). */
uam_status    uam_replayer_begin(uam_replayer *p, uam_record_start start, char *why, size_t n);

typedef struct uam_replay_result {
    bool     reached_end;   /* every machine stands at the log's end time */
    bool     diverged;      /* a tool wrote, or a stream took other than the log says */
    bool     have_digests;  /* the log has every machine's digest and the world took one */
    bool     agree;         /* reached_end, not diverged, every entry entered, and every
                             * digest equal when have_digests (without them, unchecked) */
    uint64_t end_time;      /* the log's (machine 0's root ticks) */
    uint64_t now;           /* where machine 0 stands */
    uint64_t entries, entered;
    int      differs;       /* the first machine whose digest differs (-1: none) */
    char     why[256];      /* what diverged, or where it fell short ("" when it agrees) */
} uam_replay_result;
/* After the run: how the replay went (takes a snapshot of the world for the digests). */
void          uam_replayer_result(uam_replayer *p, uam_replay_result *out);

/* ---- the tools ---- */

/* A tool (the monitor, gdb: `tool`) is about to write to w's machines (`what`: "a memory
 * write", "a register write", "send"). true: go ahead; while a replay runs it ends it as
 * diverged (a warning line naming the tool and the write). false while recording: refused,
 * the reason in why[n] naming the recorder. Free without a recorder or replayer. */
bool          uam_record_tool_write(uam_world *w, const char *tool, const char *what, char *why,
                                    size_t n);

#endif /* UAM_RECORD_H */
