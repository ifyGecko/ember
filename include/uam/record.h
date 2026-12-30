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
 * what the stream has room for (a chardev's ring, a netdev's queue, an input stream's queue
 * of events) and keeps the rest, and the host loop reads nothing more from that stream
 * while it keeps anything (its descriptor is not polled, uam_chardev_room,
 * uam_netdev_can_input and uam_input_room say no room); a later poll arms the timer again
 * for what is kept, once the stream has room for some of it (a timer that entered nothing
 * would end a turn of harts in rounds, which the log could not tell the replay). Each entry is written to the LOG with its time, its stream and its
 * bytes. A REPLAYER placed with a log in the
 * recorder's stead enters the logged bytes at the logged times through the same path, from
 * a timer of the same order class, and reads nothing from the host on the streams it
 * replays: the machine's run is then the same function of the same entries, and a replay
 * is exact by construction. A replayer is deterministic (UAM_NEED_DETERMINISTIC takes a
 * stream it replays, which is not live then); a recorder is not.
 *
 * A slot (slot.h) is a source too: a change of what is in it asked for from outside the run
 * (uam_slot_change: a person, a tool, the host program) is input. It enters by the same rule,
 * a tick after it was asked for, with a recorder or without one; a recorder writes an entry,
 * and a replay makes the change at the entry's tick. A change made in the run (a device's
 * request, a hook, uam-run's --plug) is no entry: the replay's run makes it again. Every slot
 * of the world is taken, with no call to watch it. So is every drive (media.h): a change of its
 * medium from outside (uam_media_change) is an entry, one the run asks for (uam_media_request,
 * uam-run's --medium) is not. What a tool enters into an input stream it watches (input.h, "From
 * a tool") is the stream's entry, at the same tick as without a recorder. What a guest reads
 * from a store is in no entry: the replay's world has the same image (the store list, below).
 *
 * So is a link node on a hub outside the process (link.h; REDESIGN 25.7), taken as a whole: what
 * the hub sends any of its ports. A message goes into the node's queue, saved state, as it comes,
 * and its entry into the log: for its own tick where the hub keeps time and it came before it;
 * else for the tick after it came (a hub that keeps no time; one that is late, flagged so).
 * The hub's loss, and a restore under a connected node, reach the ports by the streams' rule, a
 * tick after. A console or network port on such a port is fed by the node: its bytes are in the
 * log once, as messages, and it is watched by nobody. A replayer stands in the hub's place
 * (uam_replayer_connect): it takes what is sent, grants all time to the log's end and hands
 * the node the messages of the log, so the replay needs no hub.
 *
 * Without a recorder or a replayer nothing of this runs: a stream enters its input at the
 * poll that read it, as always, and a world pays nothing.
 *
 * Scripted sources (string:, script:FILE, file:OUT,in=FILE, the scripted input file of
 * input.h; a backend with the `digest` op, backend.h) are not recorded: they enter inside
 * the guest write that matched a prompt, which no timer can stand for, or at times the
 * machine's run decides, and a replay runs them as themselves. The log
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
 * The log, format 4 (integers little-endian; str = u16 length + bytes, no NUL):
 *     "UAMRLOG\0", u32 format (4), u32 flags (0), str ember's version ("ABI N")
 *     u32 machine count, then per machine in the order created: str name, u32 brick count,
 *         per brick: u8 kind, str type, str name; u32 altering instrument count, per
 *         instrument: str type, str name (the brick list as snapshots write it, format 5 on)
 *     u8 start (uam_record_start), u8 has digest, u64 digest of the world's state when
 *         recording began (a restored start: the restored snapshot's digest)
 *     u32 source count, per source: u8 class, str name, u32 the index of its machine (a
 *         stream's: whose device took it), u64 entries and u64 hash of its place at the log's
 *         start (below; 0, 0 for a source that entered nothing before). A class below 16 is a
 *         stream's uam_backend_class; 16 is a slot (its brick's name), 17 a drive
 *         ("DEVICE.DRIVE"), 18 a link node (its name). A link node's is followed by u8 how its
 *         hub keeps time (uam_link_sync), u64 the hub's unit rate, u64 the node's tick rate,
 *         u8 line up, u32 port count, per port: str name, str bus, u64 latency
 *     u32 script count, per script: str stream name, str spec, u64 digest
 *     u32 store count, per store a device took (blockdev.h), in the order opened: str name,
 *         u8 mode (uam_store_mode: read-only or volatile), u32 sector size, u64 sectors, u64
 *         identity (uam_blockdev_identity)
 *     records, each a u8 tag; an entry (1, 3, 4, 5) goes on with u64 time (its machine's root
 *     ticks) and u32 source index, and each machine's entries are in the order of that time:
 *         1, a stream's: u32 length, the bytes (a chardev's bytes as one entry, a netdev's one
 *            frame, an input stream's events encoded as input.h has them, whole events)
 *         3, a change of a slot or a drive: u32 index (0: out; k: the k-th declared occupant
 *            or medium), str its name ("" for 0)
 *         4, a message at a link node (its time is its arrival): u8 in time (1) or at once (0),
 *            u64 the tick of its delivery (not before the arrival), u32 port, u64 time, u64 key,
 *            u32 flags, u32 kind, u32 sender, u32 sequence, u32 length, the payload
 *         5, a line event at a link node: u8 the event (uam_link_event)
 *         2, the closing record, the last: u64 end time (machine 0's root ticks), u32
 *            machine count, per machine: u64 its root ticks, u8 has digest, u64 digest;
 *            then u8 has the world's digest, u64 the world's state digest (its machines',
 *            its turns), u64 the world's time (world.h), u64 the time bound of the world's
 *            last uam_world_run when that run ended there (UAM_LINK_NEVER: it did not);
 *            then per machine: u32 pending count, u64 each pending time (ascending), u8
 *            waits (below, "End"); then u32 the world's digest sinks (video.h, audio.h:
 *            an output stream whose ops give a chain, backend.h), in the order opened, per
 *            sink: u8 class, str name, u64 its frames or chunks, u64 an audio sink's sample
 *            frames (0 for video), u64 its running digest (0 sinks without one); then per
 *            source: u64 entries and u64 hash of its place at the log's end
 *     and nothing after the closing record.
 * Formats 1 to 3 are read too. 3 has streams alone (classes and tag 1), no stores and no places
 * at the end: a replay says once, at info, that no disk image is compared. 2 has no digest
 * sinks either (a replay comparing them refuses it, as one of 1). 1 has no places at the start
 * (0, 0), no world digest and no bound; its machines' digests are of a time when places were
 * not state, so a replay of one with entries enters them all, reaches the end and disagrees.
 * A replay refuses (at uam_world_add_replayer) a file that is not a log, of a format it
 * does not read, truncated, or without its closing record; and (at uam_replayer_begin) a
 * world whose machines or brick lists differ from the log's, whose start differs (the kind,
 * or the digest), without a stream the log names (of its class, taken by a device of the
 * machine the log names), without a slot or a drive the log names, with one it does not name
 * (format 4), or with another occupant or medium where a change of the log puts one (by its place
 * in the order declared and its name), without a link node
 * the log names or with one of other ports, or with a node on a hub the log has not (but one whose
 * hub keeps no time and whose ports feed streams of the log: older logs), whose scripted
 * stream has another digest, whose stores a device took
 * are not the log's one for one (by name: the mode, the size, the identity), or that stands at a
 * place not in the log (below): each naming the first difference. ember's version is
 * written and shown, not compared.
 *
 * The place. Each source a recorder or a replayer takes counts the entries it entered and
 * chains a hash over them (time, length, bytes; for another source than a stream the bytes are
 * the entry's after its source index, and their count the length): its PLACE, state of the taking machine,
 * saved in its snapshots as the record "replay/STREAM", a slot's "replay/slot:NAME", a drive's
 * "replay/media:DEVICE.DRIVE", a link node's "replay/node:NAME", which counts the messages that
 * came, handed over or not (u64 entries, u64 hash; none while it entered nothing). A recorder and a replayer write the same records at the same point of
 * a run, so the state digests of a recording and of its replay are equal at every pause
 * point. A snapshot taken during a recording or a replay, restored before
 * uam_replayer_begin, puts the replay in the middle of the log: begin finds each machine's
 * next entry from the places (refusing places no prefix of the log gives, "a snapshot of
 * another run"), and the start's kind and digest are not compared then (a snapshot taken
 * before the log's first entry replays from the log's start only). A snapshot restored
 * DURING a replay puts the replay at the snapshot's place, whatever happened since (a
 * replay that diverged goes on again); one whose place is not in the log ends it as
 * diverged. A snapshot restored while RECORDING ends the log (its closing record of the
 * state before the restore) and begins the next, of start UAM_RECORD_RESTORED, whose
 * start digest is the restored state's: the first log is PATH, the next PATH.1, PATH.2...
 * (uam_recorder_log). A snapshot restored into a world whose recorder is placed and not
 * begun yet puts each stream at its restored place, watched before the restore or after
 * (uam_recorder_watch takes it): the log begun then starts at those places. A run of such
 * a snapshot without a recorder or replayer passes its places over.
 *
 * Worlds. A world of several machines records (on the turn runner) and replays (on the
 * turn runner or the threaded runner): each taking machine's entries are timers of its
 * own clock, fired by the thread that runs it. Under a recorder, a machine that host input
 * wakes after it waited with nothing armed (the turn runner, world.h) skips no further than
 * the earliest time a message can still reach it, so nothing reaches it late; and when a
 * world's run ends at a time bound (its until_time, or under UAM_WORLD_END_FIRST the first
 * stop's time), a machine taking a recorded or replayed stream that waits with nothing
 * armed is run on, waiting, to that bound: as it does in the replay, where the next entry
 * is armed. A world of one machine stops at the log's end by itself (above); a world of
 * several is run by its caller to uam_replayer_until (the recording's last bound), or
 * unbounded when the recording ended at a stop. A replay on threads that ends at a
 * machine's stop with machines ahead of it compares no digests (REDESIGN 22.6): the result
 * says so (`ahead`).
 *
 * Media digests. A replay may compare the digest sinks' chains too (uam_replayer_compare_media,
 * before begin; off by default): begin then refuses a log of format 1 or 2, one recorded
 * with no digest sink, and a world whose digest sinks are not the log's one for one (by name
 * and class), and the result's agreement asks, once every machine's state digest agrees,
 * that every sink's chain equal the log's (media_differs, the first in why). Off, the log's
 * digests are read and passed over: a replay with or without sinks runs as before.
 *
 * End and agreement. A replay stops at the closing record as a time limit does: begin sets
 * a world of one machine's time limit (uam_machine_set_max_time) to the log's end time
 * unless it has an earlier one. uam_replayer_result then says whether every machine reached
 * its end, every entry entered, and every machine's state digest (and the world's, format
 * 2) equal to the log's. Where the recording's last run stood decides the end: a machine
 * held short of its time limit by a hart on a cost table ends at that limit (the replay run
 * to it is held at the same place); one whose harts all wait with nothing armed ("waits")
 * is given one tick more, to stop as the recording did (an idle round, then the stop); a
 * recording that stopped as its last entry entered (the handler of a lost hub asked for it) gives
 * a replay that enters it and asks for the stop itself (UAM_STOP_REQUEST); an
 * entry armed and not entered when the log closed (a PENDING time) is a timer of the replay
 * that enters nothing, since it bounds how far harts in rounds run. Harts in rounds on a
 * cost table are not cut-insensitive where an entry falls near a cut (REDESIGN 23.19): a
 * replay of such a recording cut at other points may stand elsewhere and says so.
 *
 * The tools (decision 8 of REDESIGN 23.16). The monitor and gdb read a recorded or replayed
 * run freely. A write they make (memory, a register, gdb's continue at an address, a
 * monitor `write`, `load`, `send`, `input`, `link inject`, `irq`, `reset`, `rule`,
 * `mmio-rule`) is refused while recording, naming the recorder, and ends a replay as
 * "diverged": the replayer enters nothing more, and its streams take host input again from
 * then on. uam_record_tool_write is the check a tool makes. A change of a slot or a drive (the
 * monitor's `slot` and `medium`), or events into an input stream (its `event`), is input, which
 * a log holds: it is taken while recording, and ends a replay as a write does before it is made
 * (uam_record_tool_input). A restore is the place's (above).
 *
 * Stopping a recording from outside (a signal): uam_recorder_stop_input lets go of what is
 * kept, reads no more input (the tick an entry was to come at stays one where the turns of
 * harts in rounds end, and is in the log as a pending time), and the caller runs on to a bound of its choosing (uam-run: one
 * tick past the machine furthest on) where uam_recorder_end closes the log; the replay ends
 * there in the same state.
 *
 * Refused, with a line rather than run inexactly: recording on the threaded runner (for
 * good with live input, decision 9); by uam_recorder_begin and uam_replayer_begin, a machine
 * with something that writes through to a host file as the guest runs (a persistent store a
 * device took, a disk's or a flash's: uam_machine_note_write_through), since a replay
 * would start from what the recording left there, and by uam_recorder_begin a store whose
 * backend cannot tell its image (blockdev.h, read_image), and (before the log is made) a link node
 * on an outside hub that keeps time (exact or loose) whose machine has several harts on cycle
 * clocks or is one of several: where it waits for the hub would decide how they run. The
 * world's own links and a port on no hub are taken. A snapshot may be taken while recording
 * or replaying (its digest is the run's); the recorder's and the replayer's timers are the
 * host's (uam_timer.host): not in it, the places are.
 *
 * Threads: the world's thread, as its backends; a replay's timers each machine's.
 *
 * Dependencies: world.h, backend.h.
 */
#ifndef UAM_RECORD_H
#define UAM_RECORD_H

#include "uam/backend.h"
#include "uam/world.h"

typedef struct uam_recorder uam_recorder;
typedef struct uam_replayer uam_replayer;

#define UAM_RECORD_FORMAT 4u   /* what a recorder writes; 1 to 4 are read */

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
 * sealing, sealing refuses (a "fit:" line) the threaded runner (above). */
uam_recorder *uam_world_add_recorder(uam_world *w, const char *name, const char *path);
uam_brick    *uam_recorder_brick(uam_recorder *r);
/* Watch stream b (a chardev, a netdev or an input stream of r's world a device took): from
 * begin on, its live input enters by the recorder's timers and is logged; a place a
 * snapshot restored for it before is its place (above). Before begin.
 * UAM_ERR_INVALID (a line): not a stream, scripted (it has a digest: it is named, not
 * recorded), taken by no device, on a port of a link node on an outside hub, watched already. */
uam_status    uam_recorder_watch(uam_recorder *r, uam_backend *b);
/* Watch every stream of the world a device took that is not scripted, in the order opened;
 * how many. Not a stream on a link port of the world's own (uam_netdev_link_create on a
 * uam_machine_add_link_port): what the machines send each other the replay makes again. Nor one
 * on a port of a node on an outside hub: the node itself is taken, and counted
 * (uam_recorder_watch_node). */
unsigned      uam_recorder_watch_all(uam_recorder *r);
/* Watch link node n (link.h; bound to a machine of r's world, uam_link_node_bind, and connected
 * to a hub outside the process): what the hub sends any of its ports, a console's, a network
 * port's or a device's own, is logged. uam_recorder_watch_all watches every such node, and begin
 * takes those not watched yet, so that none is left out. Before begin. UAM_ERR_INVALID (a line):
 * not such a node, or watched already. */
uam_status    uam_recorder_watch_node(uam_recorder *r, uam_link_node *n);
/* The spec a scripted stream was opened with ("script:boot.txt"), written in the log beside
 * its digest. Before begin; optional. */
uam_status    uam_recorder_script_spec(uam_recorder *r, uam_backend *b, const char *spec);
/* Begin: the world is sealed and stands where the run starts. Writes the log's header
 * (taking a snapshot of the world for the start's digest, and reading every store's image
 * once for its identity) and takes the watched streams.
 * UAM_ERR_INVALID with the reason logged (above, or the file). */
uam_status    uam_recorder_begin(uam_recorder *r, uam_record_start start);
/* End: the streams are let go (what is kept and not entered is dropped; a slot's or a drive's
 * change from outside not entered yet enters after, in no log), the closing record
 * written (a snapshot of the world for the digests), the log closed. Once; a world freed
 * with its recorder begun ends it. UAM_ERR_INVALID: not begun, or writing failed (logged). */
uam_status    uam_recorder_end(uam_recorder *r);
/* Entries written to the current log so far. */
uint64_t      uam_recorder_entries(const uam_recorder *r);
/* The current log's path: PATH, or PATH.N after N restores while recording (above). */
const char   *uam_recorder_log(const uam_recorder *r);
/* Read no more host input: what is kept and not entered is dropped, and the streams take
 * nothing more (as a replay's past its last entry), nor the slots and the drives a change from
 * outside. For a recording that must end where the
 * host stopped it (a signal): run it on to a time bound after this, then end it; the
 * replay ends at that bound in the same state. UAM_ERR_INVALID: not begun, or ended. */
uam_status    uam_recorder_stop_input(uam_recorder *r);

/* ---- the replayer ---- */

/* Place a replayer named `name` in w with the log at `path`, which is read whole now. NULL,
 * with the reason logged: the file (not a log, another format, truncated, no closing
 * record), the name, the world has a recorder or a replayer already. */
uam_replayer *uam_world_add_replayer(uam_world *w, const char *name, const char *path);
uam_brick    *uam_replayer_brick(uam_replayer *p);
/* Connect link node n to the replay in its hub's stead: to the first node of the log of n's name
 * and ports (names, buses, latencies) that has none yet. Its ports are up from here, how time is
 * kept is the log's, what is sent goes nowhere. Before the consoles, network ports and devices
 * on its ports are made, where the recording's program connected its hub; before begin, which
 * refuses a log whose node is not in the world or not connected. Otherwise n is as it was:
 * UAM_ERR_REJECTED, the log has no node of that name; UAM_ERR_INVALID, it has, with other ports
 * (begin says which) or connected already. */
uam_status    uam_replayer_connect(uam_replayer *p, uam_link_node *n);
/* Begin, where the recording began (sealed, the same image loaded or snapshot restored), or
 * at a snapshot taken during the recording or a replay of it (restored before): checks the
 * world against the log (above), takes the streams it names, arms each machine's next entry
 * and, on a world of one machine, the end. UAM_ERR_INVALID with the first difference in
 * why[n] (and logged). */
uam_status    uam_replayer_begin(uam_replayer *p, uam_record_start start, char *why, size_t n);
/* The time bound (world units) of the recording's last uam_world_run, when that run ended
 * there: a world of several machines replays to it. UAM_LINK_NEVER: that run ended
 * otherwise (a machine's stop, every machine waiting), or the log is of format 1. */
uint64_t      uam_replayer_until(const uam_replayer *p);
/* Compare the media digests too (Media digests, above). Before begin; UAM_ERR_INVALID after
 * it or for NULL. */
uam_status    uam_replayer_compare_media(uam_replayer *p, bool on);

typedef struct uam_replay_result {
    bool     reached_end;   /* every machine stands at the log's end time */
    bool     diverged;      /* a tool wrote, or a stream took other than the log says */
    bool     have_digests;  /* the log has every machine's digest and the world took one */
    bool     ahead;         /* on threads, the run ended at a stop with machines ahead of it:
                             * those are left out of reached_end, no digest compared */
    bool     world_differs; /* the machines' digests agree, the world's (format 2) not */
    bool     media_compared;/* uam_replayer_compare_media, and every state digest agreed */
    bool     media_differs; /* of those, a digest sink's chain differs from the log's */
    bool     agree;         /* reached_end, not diverged, every entry entered, not ahead, and
                             * every digest equal when have_digests (without them, unchecked),
                             * and with media digests compared every sink's chain */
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
/* A tool is about to give w's machines input a log can hold (`what`: "slot", "medium", "event"):
 * a recorder takes it; a replay ends as diverged, as for a write, and the call that gives it
 * goes ahead. Free without either. */
void          uam_record_tool_input(uam_world *w, const char *tool, const char *what);

#endif /* UAM_RECORD_H */
