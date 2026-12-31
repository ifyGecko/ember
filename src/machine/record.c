/*
 * record.c - The recorder and the replayer (uam/record.h, REDESIGN 23.8): live input kept
 * between the host loop and the machine and entered from a timer one tick after the poll
 * that read it, each entry written to a log; and the log entered again, at its times,
 * through the same path.
 *
 * A stream is taken by setting its gate (uam_backend.gate, machine_core.h): every input a
 * source passes then comes here (uam_gate_input_). A recorder keeps it, per stream, and
 * arms the stream's timer (a host timer: no snapshot holds it, no other timer's rank
 * counts it) for the taking machine's root time plus one, in UAM_TIMER_ORDER_INPUT; the
 * timer enters what the stream has room for and writes it to the log. A replayer drops what
 * the source passes (it reads nothing from the host: its gate says no room) and arms one
 * timer per taking machine, for that machine's next entry, re-armed after each one so that
 * what an entry makes due at its own tick runs before the next entry of that tick, as in
 * the recording, where each stream's timer was armed at its poll. Each machine's timer is
 * fired by the thread that runs the machine (the threaded runner's worker): what it touches
 * is that machine's.
 *
 * The place. Each stream counts the entries it entered and chains a hash over them (their
 * time, length and bytes): recorder and replayer alike, so that a snapshot of the taking
 * machine holds the same record ("replay/STREAM") at the same point of a recording and of
 * its replay, and a snapshot taken during either tells a replay where in the log it stands.
 *
 * A slot (slot.h) and a drive (media.h) are sources like a stream, of their machine, taken
 * with no call: what a recorder logs of them are the changes from outside, which change.c
 * keeps and enters from a timer of the same order, with a recorder or without one
 * (uam_record_change_); a replayer makes them from its machine's timer.
 *
 * A link node on a hub outside the process (REDESIGN 25.7) is a source as a whole: what the hub
 * sends it goes through its gate (uam_link_gate, link_route.h) into its queue, which is saved
 * state, and into the log, both as it arrives; its line events enter from a timer as a stream's
 * input does. Its place counts what arrived. A replayer connects the node to a transport of its
 * own, which takes what is sent, and puts the log's messages into the queue: always a prefix of
 * the log, taken from a host timer that stands before the node's delivery at the tick the
 * next is due, or as the machine is saved, up to what had arrived by then. A console or a
 * network port on such a port is fed by the node, and no source itself.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "uam/blockdev.h"
#include "uam/change.h"
#include "uam/chardev.h"
#include "uam/input.h"
#include "uam/instrument.h"
#include "uam/link_route.h"
#include "uam/machine_core.h"
#include "uam/name.h"
#include "uam/netdev.h"
#include "uam/record.h"
#include "uam/snapshot.h"
#include "uam/state.h"

#define LOG_MAGIC "UAMRLOG"   /* 8 bytes with its NUL */
enum { TAG_ENTRY = 1, TAG_CLOSE = 2, TAG_CHANGE = 3, TAG_MESSAGE = 4, TAG_LINE = 5 };
/* A source's class (format 4): a stream's uam_backend_class, or one of these. */
enum { SRC_SLOT = UAM_CHANGE_SLOT, SRC_DRIVE = UAM_CHANGE_DRIVE, SRC_NODE = 18 };

/* What a recorder and a replayer begin with: a brick of the world (w->rec). */
struct uam_record_brick {
    uam_brick  brick;
    uam_world *w;
    bool       replay;
    bool       begun, ended;
};

/* A stream's place: the entries it entered, and the hash chained over them. */
typedef struct place {
    uint64_t n, h;
} place;

#define PLACE_SEED UINT64_C(0xcbf29ce484222325)

static uint64_t mix_bytes(uint64_t h, const void *data, size_t len)
{
    const uint8_t *p = data;
    for (size_t i = 0; i < len; i++)
        h = (h ^ p[i]) * UINT64_C(0x100000001b3);
    return h;
}

/* An entry's time and its length; its bytes follow (mix_bytes). */
static uint64_t mix_head(uint64_t h, uint64_t time, size_t len)
{
    const uint64_t prime = UINT64_C(0x100000001b3);
    if (!h)
        h = PLACE_SEED;
    h = (h ^ time) * prime;
    return (h ^ (uint64_t)len) * prime;
}

static uint64_t place_mix(uint64_t h, uint64_t time, const void *data, size_t len)
{
    return mix_bytes(mix_head(h, time, len), data, len);
}

/* ---- the brick list, the start, refusals: both sides ------------------------------- */

static const char *str_or_empty(const char *s) { return s ? s : ""; }

/* The machine's altering instruments in the order placed (the snapshot's rule). */
static uint32_t altering(const uam_machine *m, const uam_brick **v)
{
    uint32_t n = 0;
    for (uint32_t k = 0; k < m->n_instr; k++)
        if (uam_instrument_altering(m->instr[k].i)) {
            if (v)
                v[n] = &m->instr[k].i->brick;
            n++;
        }
    return n;
}

/* The first altering instrument of w that does not do the same twice (calls.h, uses_host), of
 * which a replay could make nothing; NULL: none. */
static const uam_instrument *unrepeatable(const uam_world *w)
{
    for (unsigned i = 0; i < w->n; i++)
        for (uint32_t k = 0; k < w->machines[i]->n_instr; k++)
            if (uam_instrument_unrepeatable(w->machines[i]->instr[k].i))
                return w->machines[i]->instr[k].i;
    return NULL;
}

/* What is refused (record.h), as a reason; NULL: taken. */
static const char *refused(const uam_world *w, bool replay, char *buf, size_t n)
{
    const uam_instrument *i = unrepeatable(w);
    if (i) {
        snprintf(buf, n, "%s/%s (%s) is nondeterministic, and determinism is needed",
                 uam_machine_name(i->brick.machine), i->brick.name, i->brick.type->type);
        return buf;
    }
    if (!replay && w->runner && w->runner->thr) {
        snprintf(buf, n, "the world runs on the threaded runner: recording on threads is "
                 "refused, as live input is (REDESIGN 23.16, decision 9; the turn runner "
                 "records, and a log replays on threads)");
        return buf;
    }
    return NULL;
}

/* The first thing of w that writes through to a host file as the guest runs (a persistent
 * store a device took: uam_machine_note_write_through), as a reason; NULL:
 * none. A replay would start from the file the recording left, and leave another itself. */
static const char *refused_store(const uam_world *w, char *buf, size_t n)
{
    for (unsigned i = 0; i < w->n; i++) {
        const uam_machine *m = w->machines[i];
        for (uint32_t k = 0; k < uam_machine_n_unrestorable(m); k++) {
            if (!uam_machine_writes_through(m, k))
                continue;
            const char *remedy, *what = uam_machine_unrestorable(m, k, &remedy);
            snprintf(buf, n, "%s: a replay would start from what the recording left there; %s",
                     what, remedy);
            return buf;
        }
    }
    return NULL;
}

/* The store b is, if a device took it: what a log names and a replay compares. */
static uam_blockdev *taken_store(uam_brick *b)
{
    uam_blockdev *bd = uam_brick_blockdev(b);
    return bd && bd->backend.taker && bd->backend.taker->machine ? bd : NULL;
}

/* The identity of every such store of w, worked out now (it is kept with the store): NULL,
 * or why one has none. */
static const char *unnamed_store(const uam_world *w, char *buf, size_t n)
{
    for (uam_brick *b = w->own; b; b = b->next) {
        uam_blockdev *bd = taken_store(b);
        uint64_t id;
        const uam_status st = bd ? uam_blockdev_identity(bd, &id) : UAM_OK;
        if (st == UAM_OK)
            continue;
        snprintf(buf, n, "the store /%s (%s): its image cannot be named in a log: %s", b->name,
                 b->type->type, st == UAM_ERR_ILLEGAL
                 ? "the backend cannot tell what it held (blockdev.h, read_image)"
                 : st == UAM_ERR_NOMEM ? "out of memory" : "reading it failed");
        return buf;
    }
    return NULL;
}

/* A node on a hub outside the process that keeps time, where the grants it waits for decide more
 * than when the machine waits: as a reason; NULL: none. The grants' ticks are the host's timing.
 * Harts on cycle clocks take turns that end at every armed timer, the wait for a grant among
 * them, so how the harts interleave would follow them; in a world of several machines the hub
 * and the world's runner would both keep the machine's time (REDESIGN 21.17). */
static const char *refused_node(const uam_world *w, char *buf, size_t n)
{
    for (unsigned i = 0; i < w->n; i++) {
        const uam_machine *m = w->machines[i];
        const uam_link_node *ln;
        for (unsigned k = 0; (ln = uam_machine_bound_node(m, k)); k++) {
            if (!uam_link_node_outside(ln) || uam_link_node_sync(ln) == UAM_LINK_FREE
                || (w->n == 1 && !(m->nharts > 1 && m->cycle)))
                continue;
            snprintf(buf, n, "the link node %s is on a hub that keeps time, and machine %s %s: "
                     "such a run is not recorded (a hub that keeps no time is)",
                     uam_machine_bound_name(m, ln), m->name,
                     w->n > 1 ? "is one of several" : "has several harts on cycle clocks");
            return buf;
        }
    }
    return NULL;
}

/* The outside node (link_route.h) of machine m that feeds stream b; NULL: none. */
static const uam_link_node *feeding_node(const uam_machine *m, const uam_backend *b)
{
    const uam_link_node *ln;
    for (unsigned k = 0; m && (ln = uam_machine_bound_node(m, k)); k++)
        if (uam_link_node_outside(ln) && uam_link_node_feeds(ln, b))
            return ln;
    return NULL;
}

static void record_fit(uam_brick *b, uam_fit *f)
{
    const struct uam_record_brick *rb = (const struct uam_record_brick *)(const void *)b;
    char why[300];
    if (refused(rb->w, rb->replay, why, sizeof(why)))
        uam_fit_refuse(f, b, NULL, "%s", why);
}

/* The world's state digest now (a snapshot taken and let go); false: no snapshot (a
 * device that does not save, a machine ahead of a stop on threads). `each`: every
 * machine's own, when not NULL. */
static bool world_digest(uam_world *w, uint64_t *all, uint64_t *each)
{
    uam_world_snapshot *ws = NULL;
    if (uam_world_snapshot_take(w, &ws) != UAM_OK || !ws)
        return false;
    if (all)
        *all = uam_world_snapshot_digest(ws);
    for (unsigned i = 0; each && i < uam_world_snapshot_nmachines(ws); i++)
        each[i] = uam_snapshot_digest(uam_world_snapshot_machine(ws, i));
    uam_world_snapshot_forget(w, ws);
    uam_world_snapshot_free(ws);
    return true;
}

static const char *class_name(uint8_t cls)
{
    return cls == UAM_BACKEND_CHARDEV ? "chardev" : cls == UAM_BACKEND_NETDEV ? "netdev"
           : cls == UAM_BACKEND_INPUT ? "input stream" : cls == SRC_SLOT ? "slot"
           : cls == SRC_DRIVE ? "drive" : cls == SRC_NODE ? "link node" : "?";
}

/* A digest sink of w (an output stream whose ops give a chain: video.h, audio.h): its chain
 * into c. false: b is none. */
static bool media_chain(uam_brick *b, uint64_t c[3])
{
    const uam_backend *be = uam_brick_backend(b);
    if (!be || (be->cls != UAM_BACKEND_VIDEO && be->cls != UAM_BACKEND_AUDIO))
        return false;
    const uam_backend_ops *ops = (const uam_backend_ops *)(const void *)be->brick.type;
    return ops->chain && ops->chain(be, c);
}

static const char *media_name(uint8_t cls)
{
    return cls == UAM_BACKEND_VIDEO ? "video stream" : "audio stream";
}

/* A source for a person: "the stream /tty", "the slot slot0". */
static const char *source_text(char *buf, size_t n, uint8_t cls, const char *name)
{
    if (cls < SRC_SLOT)
        snprintf(buf, n, "the stream /%s", name);
    else
        snprintf(buf, n, "the %s %s", class_name(cls), name);
    return buf;
}

/* The name of a source's place in a snapshot, after "replay/": a stream's its own, which has
 * no ':', another's led by what it is. */
static const char *place_name(char *buf, size_t n, uint8_t cls, const char *name)
{
    snprintf(buf, n, "%s%s", cls == SRC_SLOT ? "slot:" : cls == SRC_DRIVE ? "media:"
                             : cls == SRC_NODE ? "node:" : "", name);
    return buf;
}

static void save_place(uam_state_writer *w, uint8_t cls, const char *name, const place *at)
{
    char nm[UAM_NAME_MAX + 8], key[UAM_NAME_MAX + 16];
    if (!at->n)
        return;
    snprintf(key, sizeof(key), "replay/%s", place_name(nm, sizeof(nm), cls, name));
    uam_state_begin(w, key);
    uam_state_put_u64(w, at->n);
    uam_state_put_u64(w, at->h);
    uam_state_end(w);
}

static unsigned machine_index(const uam_world *w, const uam_machine *m)
{
    for (unsigned i = 0; i < w->n; i++)
        if (w->machines[i] == m)
            return i;
    return 0;
}

/* Place rb (allocated by the caller) in w, named `name`; false with the reason logged. */
static bool place_brick(uam_world *w, struct uam_record_brick *rb, const uam_brick_type *type,
                        const char *name)
{
    const char *what = type->type;
    if (!w) {
        uam_log(UAM_LOG_ERROR, "record", "placing %s \"%s\": no world", what, str_or_empty(name));
        return false;
    }
    if (!uam_brick_name_valid(name)) {
        uam_log(UAM_LOG_ERROR, "record", "placing %s \"%s\": a name is [a-z0-9_.-]+", what,
                str_or_empty(name));
        return false;
    }
    for (const uam_brick *b = w->own; b; b = b->next)
        if (!strcmp(b->name, name)) {
            uam_log(UAM_LOG_ERROR, "record", "placing %s \"%s\": the world has \"/%s\" (%s) "
                    "already", what, name, b->name, b->type->type);
            return false;
        }
    if (w->rec) {
        uam_log(UAM_LOG_ERROR, "record", "placing %s \"%s\": the world has the %s \"/%s\" "
                "already (one recorder or replayer a world)", what, name,
                w->rec->brick.type->type, w->rec->brick.name);
        return false;
    }
    char *nm = strdup(name);
    if (!nm) {
        uam_log(UAM_LOG_ERROR, "record", "placing %s \"%s\": out of memory", what, name);
        return false;
    }
    rb->brick = (uam_brick){ .type = type, .name = nm };
    rb->w = w;
    uam_world_own_add(w, &rb->brick);
    w->rec = rb;
    return true;
}

/* ---- the recorder ------------------------------------------------------------------- */

/* What the log has entries of: a stream, a slot, a drive or a link node. */
typedef struct rec_source {
    uint8_t      cls;              /* a uam_backend_class, or SRC_* */
    const char  *name;             /* its brick's; a drive's DEVICE.DRIVE; a node's bound name */
    uam_machine *m;                /* whose device took it, or whose it is: its root clock */
    uam_change  *chg;              /* a slot's or a drive's */
    uint32_t     index;            /* in the log's table */
    place        at, start;        /* its place now; at the current log's start */
    place        got;              /* a restore's (record "replay/NAME"; none: 0, 0) */
    uam_timer    rest;             /* once input was stopped: at the tick an entry was to come */
    uint64_t     rest_at;          /* that tick (0: none was to) */
} rec_source;

typedef struct rec_stream {
    struct uam_stream_gate gate;   /* first: the gate is the stream */
    rec_source    src;
    uam_recorder *r;
    uam_backend  *b;
    uam_timer     t;
    uint64_t      due;
    uint8_t      *buf;             /* kept: a chardev's bytes; a netdev's frames, each a u32
                                    * length and its bytes */
    size_t        len, cap;
} rec_stream;

/* A link node on a hub outside the process: its messages are logged as they arrive, its line
 * events kept and entered at the next tick. */
typedef struct rec_node {
    struct uam_link_gate gate;     /* first: the gate is the node's */
    rec_source     src;
    uam_recorder  *r;
    uam_link_node *n;              /* NULL: destroyed since */
    uam_timer      t;
    uint64_t       due;
    uint8_t        ev[4];          /* line events seen and not entered, in order */
    unsigned       n_ev;
} rec_node;

typedef struct rec_spec {
    uam_backend *b;
    char        *spec;
} rec_spec;

/* A place restored for a stream not watched yet (a snapshot restored between placing the
 * recorder and watching): the stream takes it as its place when watched. */
typedef struct rec_held {
    uam_machine *m;
    char        *name;
    place        at, got;   /* as a rec_source's */
} rec_held;

struct uam_recorder {
    struct uam_record_brick head;
    char         *path;   /* the first log's */
    char         *cur;    /* the current log's: path, then path.1, path.2 ... */
    unsigned      logs;   /* logs begun */
    FILE         *f;
    bool          io_failed;
    bool          no_log;     /* what happened cannot be in the log (said when it did) */
    bool          reopen;     /* a restore ended the log: the next begins after it */
    bool          no_input;   /* uam_recorder_stop_input */
    rec_stream  **s;
    uint32_t      n;
    rec_node    **nd;
    uint32_t      n_nd;
    rec_source  **src;        /* every source: the streams', the nodes', and the slots' and
                               * drives' (allocated here) */
    uint32_t      n_src;
    bool          have_changes; /* the slots and drives are among them (take_changes) */
    rec_spec     *specs;
    uint32_t      n_specs;
    rec_held     *held;
    uint32_t      n_held;
    uint64_t      entries;
    uint8_t      *ob;     /* the log's bytes not yet written: one write a OUT_BUF */
    size_t        on;
};

#define OUT_BUF (1u << 16)

static const uam_brick_type recorder_type = {
    .kind = UAM_KIND_RECORDER, .type = "recorder", .flags = UAM_BRICK_NONDETERMINISTIC,
    .fit = record_fit,
};

static void flush_out(uam_recorder *r)
{
    if (r->on && fwrite(r->ob, 1, r->on, r->f) != r->on)
        r->io_failed = true;
    r->on = 0;
}

static void put_bytes(uam_recorder *r, const void *p, size_t n)
{
    if (n > OUT_BUF - r->on) {
        flush_out(r);
        if (n > OUT_BUF) {
            if (fwrite(p, 1, n, r->f) != n)
                r->io_failed = true;
            return;
        }
    }
    memcpy(r->ob + r->on, p, n);
    r->on += n;
}

static void put_le(uam_recorder *r, uint64_t v, unsigned n)
{
    uint8_t b[8];
    for (unsigned i = 0; i < n; i++)
        b[i] = (uint8_t)(v >> (8 * i));
    put_bytes(r, b, n);
}

static void put_str(uam_recorder *r, const char *s)
{
    size_t n = strlen(str_or_empty(s));
    if (n > 0xffff)
        n = 0xffff;
    put_le(r, n, 2);
    put_bytes(r, str_or_empty(s), n);
}

static void set_le(uint8_t *b, uint64_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        b[i] = (uint8_t)(v >> (8 * i));
}

/* An entry record: tag, time, source, a stream's length, bytes; the source's place moves on. */
static void put_entry(uam_recorder *r, uint8_t tag, rec_source *s, uint64_t time,
                      const void *data, size_t len)
{
    enum { HEAD = 17 };
    if (HEAD > OUT_BUF - r->on)
        flush_out(r);
    uint8_t *h = r->ob + r->on;
    h[0] = tag;
    set_le(h + 1, time, 8);
    set_le(h + 9, s->index, 4);
    set_le(h + 13, (uint32_t)len, 4);
    r->on += tag == TAG_ENTRY ? HEAD : HEAD - 4;
    put_bytes(r, data, len);
    r->entries++;
    s->at.n++;
    s->at.h = place_mix(s->at.h, time, data, len);
}

/* A stopped source's tick: nothing enters (uam_recorder_stop_input). */
static void rest_fire(void *ctx) { (void)ctx; }

/* s among the recorder's sources, at the next index. */
static bool add_source(uam_recorder *r, rec_source *s)
{
    rec_source **v = realloc(r->src, sizeof(*v) * (r->n_src + 1));
    if (!v)
        return false;
    r->src = v;
    s->index = r->n_src;
    uam_timer_init(&s->rest, rest_fire, s);
    s->rest.host = true;
    s->rest.order = UAM_TIMER_ORDER_INPUT;
    r->src[r->n_src++] = s;
    return true;
}

/* Every slot and drive of the sealed world a source, once: as recording begins, or a snapshot
 * is restored before. */
static bool take_changes(uam_recorder *r)
{
    const uam_world *w = r->head.w;
    for (unsigned i = 0; !r->have_changes && i < w->n; i++)
        for (uam_change *c = w->machines[i]->changes; c; c = c->next) {
            bool had = false;   /* (out of memory the last time) */
            for (uint32_t j = 0; j < r->n_src && !had; j++)
                had = r->src[j]->chg == c;
            if (had)
                continue;
            rec_source *s = calloc(1, sizeof(*s));
            if (s)
                *s = (rec_source){ .cls = c->ops->cls, .name = c->name, .m = c->m, .chg = c };
            if (!s || !add_source(r, s)) {
                free(s);
                return false;
            }
        }
    r->have_changes = true;
    return true;
}

/* ---- a link node's (REDESIGN 25.7) ---- */

static uint64_t pending_time(const uam_recorder *r, uint32_t k);

enum { MSG_HEAD = 1 + 8 + 4 + 8 + 8 + 4 + 4 + 4 + 4 + 4 };   /* a message's record after its
                                                              * source, before its payload */

/* The earliest entry to come of node s's machine; UINT64_MAX: none. */
static uint64_t to_come(const rec_node *s)
{
    uint64_t t = UINT64_MAX;
    for (uint32_t k = 0; k < s->r->n_src; k++)
        if (s->r->src[k]->m == s->src.m) {
            const uint64_t p = pending_time(s->r, k);
            t = p < t ? p : t;
        }
    return t;
}

/* The hub is not read while an entry of the machine is to come at a tick already past (harts in
 * rounds enter between turns): the log never goes back. */
static bool node_hold(struct uam_link_gate *g)
{
    const rec_node *s = (const rec_node *)(const void *)g;
    return to_come(s) < uam_clock_now(uam_machine_clock(s->src.m));
}

/* A message arrived (uam_link_gate): its entry. Read where the node waited for a grant, it can
 * come between two entries whose ticks a last instruction ran over (one is to come yet, and
 * enters next): it takes that one's time, and nothing was saved between the two. */
static void node_message(struct uam_link_gate *g, unsigned port, const uam_link_msg *m,
                         bool in_time, uint64_t due, uint64_t at)
{
    rec_node *s = (rec_node *)(void *)g;
    uam_recorder *r = s->r;
    if (!r->f)   /* a restore ended the last log and no other could begin */
        return;
    enum { HEAD = 13 + MSG_HEAD };
    if (HEAD > OUT_BUF - r->on)
        flush_out(r);
    const uint64_t t = to_come(s);
    at = t < at ? t : at;
    uint8_t *h = r->ob + r->on, *b = h + 13;
    h[0] = TAG_MESSAGE;
    set_le(h + 1, at, 8);
    set_le(h + 9, s->src.index, 4);
    b[0] = in_time;
    set_le(b + 1, due, 8);
    set_le(b + 9, port, 4);
    set_le(b + 13, m->time, 8);
    set_le(b + 21, m->key, 8);
    set_le(b + 29, m->flags, 4);
    set_le(b + 33, m->kind, 4);
    set_le(b + 37, m->src, 4);
    set_le(b + 41, m->seq, 4);
    set_le(b + 45, m->len, 4);
    uint64_t hash = mix_head(s->src.at.h, at, MSG_HEAD + (size_t)m->len);
    hash = mix_bytes(hash, b, MSG_HEAD);
    s->src.at.h = mix_bytes(hash, m->data, m->len);
    s->src.at.n++;
    r->entries++;
    r->on += HEAD;
    put_bytes(r, m->data, m->len);
}

static void node_line(struct uam_link_gate *g, uam_link_event ev)
{
    rec_node *s = (rec_node *)(void *)g;
    if (s->n_ev == UAM_ARRAY_LEN(s->ev))
        return;   /* (at most a rewind and a loss wait) */
    s->ev[s->n_ev++] = (uint8_t)ev;
    if (!s->t.armed) {
        uam_clock *root = uam_machine_clock(s->src.m);
        s->due = uam_clock_now(root) + 1;
        uam_clock_arm(root, &s->t, s->due);
    }
}

/* The node's timer: the line events seen enter. */
static void node_fire(void *ctx)
{
    rec_node *s = ctx;
    const unsigned n = s->n_ev;
    s->n_ev = 0;
    for (unsigned i = 0; i < n && s->n; i++) {
        if (s->r->f)
            put_entry(s->r, TAG_LINE, &s->src, s->due, &s->ev[i], 1);
        uam_link_node_line(s->n, (uam_link_event)s->ev[i]);
    }
}

static void node_moved(struct uam_link_gate *g)
{
    rec_node *s = (rec_node *)(void *)g;
    uam_log(UAM_LOG_ERROR, "record", "recorder /%s: the link node %s was connected anew or taken "
            "off its hub while recording, which no log holds", s->r->head.brick.name,
            s->src.name);
    s->r->no_log = true;
}

static void node_gone(struct uam_link_gate *g)
{
    rec_node *s = (rec_node *)(void *)g;
    uam_clock_cancel(uam_machine_clock(s->src.m), &s->t);
    s->n = NULL;
    s->n_ev = 0;
}

static void adopt_held(uam_recorder *r, rec_source *s);

static bool add_node(uam_recorder *r, uam_machine *m, uam_link_node *n)
{
    rec_node **v = realloc(r->nd, sizeof(*v) * (r->n_nd + 1));
    rec_node *s = v ? calloc(1, sizeof(*s)) : NULL;
    if (v)
        r->nd = v;
    if (!s || !add_source(r, &s->src)) {
        free(s);
        return false;
    }
    s->gate = (struct uam_link_gate){ .message = node_message, .line = node_line,
                                      .moved = node_moved, .gone = node_gone,
                                      .hold = node_hold, .saved = UINT64_MAX };
    s->r = r;
    s->n = n;
    s->src.cls = SRC_NODE;
    s->src.name = uam_machine_bound_name(m, n);
    s->src.m = m;
    uam_timer_init(&s->t, node_fire, s);
    s->t.host = true;
    s->t.order = UAM_TIMER_ORDER_INPUT;
    adopt_held(r, &s->src);
    r->nd[r->n_nd++] = s;
    return true;
}

static bool has_node(const uam_recorder *r, const uam_link_node *n)
{
    for (uint32_t i = 0; i < r->n_nd; i++)
        if (r->nd[i]->n == n)
            return true;
    return false;
}

/* Every node on a hub outside the process a source, once; *n: how many are new. */
static bool take_nodes(uam_recorder *r, unsigned *n)
{
    const uam_world *w = r->head.w;
    for (unsigned i = 0; i < w->n; i++) {
        uam_link_node *ln;
        for (unsigned k = 0; (ln = uam_machine_bound_node(w->machines[i], k)); k++) {
            if (!uam_link_node_outside(ln) || has_node(r, ln))
                continue;
            if (!add_node(r, w->machines[i], ln))
                return false;
            ++*n;
        }
    }
    return true;
}

uam_status uam_recorder_watch_node(uam_recorder *r, uam_link_node *n)
{
    if (!r)
        return UAM_ERR_INVALID;
    const uam_clock *c = n ? uam_link_node_clock(n) : NULL;
    uam_machine *m = c ? c->brick.machine : NULL;
    const char *why = r->head.begun ? "after begin"
                      : !m || m->world != r->head.w || !uam_machine_bound_name(m, n)
                      ? "not a node bound to a machine of the recorder's world"
                      : !uam_link_node_outside(n) ? "on no hub outside the process"
                      : has_node(r, n) ? "watched already" : NULL;
    if (why) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: watching the link node %s: %s",
                r->head.brick.name, n ? uam_link_node_name(n) : "?", why);
        return UAM_ERR_INVALID;
    }
    return add_node(r, m, n) ? UAM_OK : UAM_ERR_NOMEM;
}

/* Input kept until its timer fires. (Inline in the gate, which every recorded input goes through:
 * a call here costs an entry 1 ns.) */
static inline __attribute__((always_inline)) bool keep(rec_stream *s, const void *data,
                                                       size_t len)
{
    const bool frame = s->b->cls == UAM_BACKEND_NETDEV;
    const size_t need = s->len + len + (frame ? 4 : 0);
    if (need > s->cap) {
        size_t cap = s->cap ? s->cap : 256;
        while (cap < need)
            cap *= 2;
        uint8_t *nb = realloc(s->buf, cap);
        if (!nb)
            return false;
        s->buf = nb;
        s->cap = cap;
    }
    if (frame) {
        for (unsigned i = 0; i < 4; i++)
            s->buf[s->len + i] = (uint8_t)((uint32_t)len >> (8 * i));
        s->len += 4;
    }
    memcpy(s->buf + s->len, data, len);
    s->len += len;
    s->gate.kept += frame ? 1 : len;
    return true;
}

static void drop_front(rec_stream *s, size_t n)
{
    memmove(s->buf, s->buf + n, s->len - n);
    s->len -= n;
}

static void arm_next_tick(rec_stream *s)
{
    uam_clock *root = uam_machine_clock(s->src.m);
    s->due = uam_clock_now(root) + 1;
    uam_clock_arm(root, &s->t, s->due);
}

/* What the stream has room for: bytes, whole events in bytes, or frames. */
static size_t room_of(const rec_stream *s)
{
    const void *b = s->b;
    if (s->b->cls == UAM_BACKEND_CHARDEV)
        return UAM_CHARDEV_RXBUF - ((const uam_chardev *)b)->rx_len;
    if (s->b->cls == UAM_BACKEND_NETDEV)
        return UAM_NETDEV_QUEUE - ((const uam_netdev *)b)->q_len;
    return (UAM_INPUT_QUEUE - ((const uam_input *)b)->q_len) * UAM_INPUT_EVENT_SIZE;
}

/* The timer armed for what is kept, if the stream has room for any of it now; if not, a later
 * poll looks again. An armed timer ends the turns of harts in rounds (run.c), and only an entry
 * tells the replay where: one that fired with no room would enter nothing, and the recording's
 * harts would take turns the replay's do not. Room there is at the poll there is at the tick
 * (nothing but this timer enters input), so every one that fires writes an entry. */
static void arm_if_room(rec_stream *s)
{
    if (!s->t.armed && room_of(s))
        arm_next_tick(s);
}

/* Something is left of what s kept. What a tool entered goes on at once, not at a poll: the
 * ticks are those of the run without a recorder (input_tool.c). Out of the way of rec_fire. */
static __attribute__((noinline)) void rest_goes_on(rec_stream *s)
{
    if (s->b->cls == UAM_BACKEND_INPUT && ((const uam_input *)(const void *)s->b)->tool)
        arm_if_room(s);
}

/* The stream's timer: enter what it has room for, each entry written. */
static void rec_fire(void *ctx)
{
    rec_stream *s = ctx;
    uam_recorder *r = s->r;
    const uint64_t t = s->due;
    if (s->b->cls != UAM_BACKEND_NETDEV) {
        /* bytes as the ring has room for them; an input stream's whole events as its queue
         * has (input.h) */
        size_t n = room_of(s);
        if (n > s->len)
            n = s->len;
        s->gate.entering = true;
        size_t got = uam_stream_input(s->b, t, s->buf, n);
        s->gate.entering = false;
        put_entry(r, TAG_ENTRY, &s->src, t, s->buf, got);
        drop_front(s, got);
        s->gate.kept = s->len;
        if (__builtin_expect(s->len != 0, 0))
            rest_goes_on(s);
        return;
    }
    while (s->gate.kept && room_of(s)) {
        const uint32_t len = (uint32_t)s->buf[0] | (uint32_t)s->buf[1] << 8
                           | (uint32_t)s->buf[2] << 16 | (uint32_t)s->buf[3] << 24;
        s->gate.entering = true;
        uam_stream_input(s->b, t, s->buf + 4, len);
        s->gate.entering = false;
        put_entry(r, TAG_ENTRY, &s->src, t, s->buf + 4, len);
        drop_front(s, 4 + (size_t)len);
        s->gate.kept--;
    }
}

uam_recorder *uam_world_add_recorder(uam_world *w, const char *name, const char *path)
{
    uam_recorder *r = calloc(1, sizeof(*r));
    char *p = path ? strdup(path) : NULL;
    if (!r || !p) {
        uam_log(UAM_LOG_ERROR, "record", "placing recorder \"%s\": %s", str_or_empty(name),
                path ? "out of memory" : "no log file named");
        free(r);
        free(p);
        return NULL;
    }
    r->path = p;
    if (!place_brick(w, &r->head, &recorder_type, name)) {
        free(p);
        free(r);
        return NULL;
    }
    return r;
}

uam_brick *uam_recorder_brick(uam_recorder *r) { return r ? &r->head.brick : NULL; }

uint64_t uam_recorder_entries(const uam_recorder *r) { return r ? r->entries : 0; }

const char *uam_recorder_log(const uam_recorder *r)
{
    return r ? (r->cur ? r->cur : r->path) : NULL;
}

/* Why b cannot be watched (NULL: it can). */
static const char *unwatchable(const uam_recorder *r, const uam_backend *b)
{
    if (!b || b->world != r->head.w || b->cls == UAM_BACKEND_BLOCKDEV)
        return "not a stream of the recorder's world";
    if (b->cls == UAM_BACKEND_VIDEO)
        return "a video stream (output only: nothing enters it)";
    if (b->cls == UAM_BACKEND_AUDIO)
        return "an audio stream (output only: nothing enters it)";
    if (b->cls == UAM_BACKEND_GFX)
        return "a stream of 3D calls (output only: nothing enters it)";
    const uam_backend_ops *ops = (const uam_backend_ops *)(const void *)b->brick.type;
    if (ops->digest)
        return "scripted (it is named in the log, not recorded)";
    if (!b->taker || !b->taker->machine)
        return "taken by no device";
    if (feeding_node(b->taker->machine, b))
        return "on a port of a link node, whose messages are recorded (uam_recorder_watch_node)";
    for (uint32_t i = 0; i < r->n; i++)
        if (r->s[i]->b == b)
            return "watched already";
    return NULL;
}

/* A place a snapshot restored for source s before it was one is its place. */
static void adopt_held(uam_recorder *r, rec_source *s)
{
    char pn[UAM_NAME_MAX + 8];
    place_name(pn, sizeof(pn), s->cls, s->name);
    for (uint32_t i = 0; i < r->n_held; i++) {
        rec_held *h = &r->held[i];
        if (h->m == s->m && !strcmp(h->name, pn)) {
            s->at = h->at;
            free(h->name);
            r->held[i] = r->held[--r->n_held];
            return;
        }
    }
}

uam_status uam_recorder_watch(uam_recorder *r, uam_backend *b)
{
    if (!r)
        return UAM_ERR_INVALID;
    if (r->head.begun) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: watching /%s: after begin",
                r->head.brick.name, b ? b->brick.name : "?");
        return UAM_ERR_INVALID;
    }
    const char *why = unwatchable(r, b);
    if (why) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: watching /%s: %s", r->head.brick.name,
                b ? b->brick.name : "?", why);
        return UAM_ERR_INVALID;
    }
    rec_stream **v = realloc(r->s, sizeof(*v) * (r->n + 1));
    rec_stream *s = v ? calloc(1, sizeof(*s)) : NULL;
    if (v)
        r->s = v;
    if (!s || !add_source(r, &s->src)) {
        free(s);
        return UAM_ERR_NOMEM;
    }
    s->r = r;
    s->b = b;
    s->src.cls = (uint8_t)b->cls;
    s->src.name = b->brick.name;
    s->src.m = b->taker->machine;
    uam_timer_init(&s->t, rec_fire, s);
    s->t.host = true;   /* the host's input: no snapshot holds it, no rank counts it */
    s->t.order = UAM_TIMER_ORDER_INPUT;
    adopt_held(r, &s->src);
    r->s[r->n++] = s;
    return UAM_OK;
}

/* Whether b's input comes over the world's own links: the machines that send it run in the
 * replay too and send it again, on the turn runner as on threads, so it is no host input. */
static bool fed_by_world(const uam_backend *b)
{
    return b->taker && b->taker->machine
           && uam_link_node_feeds(b->taker->machine->link_node, b);
}

unsigned uam_recorder_watch_all(uam_recorder *r)
{
    unsigned n = 0;
    for (uam_brick *b = r ? r->head.w->own : NULL; b; b = b->next) {
        uam_backend *be = uam_brick_backend(b);
        if (be && !unwatchable(r, be) && !fed_by_world(be) && uam_recorder_watch(r, be) == UAM_OK)
            n++;
    }
    if (r && !r->head.begun && !take_nodes(r, &n))
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: out of memory", r->head.brick.name);
    return n;
}

uam_status uam_recorder_script_spec(uam_recorder *r, uam_backend *b, const char *spec)
{
    if (!r || !b || !spec || r->head.begun)
        return UAM_ERR_INVALID;
    rec_spec *v = realloc(r->specs, sizeof(*v) * (r->n_specs + 1));
    char *s = v ? strdup(spec) : NULL;
    if (v)
        r->specs = v;
    if (!s)
        return UAM_ERR_NOMEM;
    r->specs[r->n_specs++] = (rec_spec){ b, s };
    return UAM_OK;
}

static const char *spec_of(const uam_recorder *r, const uam_backend *b)
{
    const char *s = "";
    for (uint32_t i = 0; i < r->n_specs; i++)
        if (r->specs[i].b == b)
            s = r->specs[i].spec;
    return s;
}

/* The header: magic, format, version, brick lists, start, sources (streams, slots and
 * drives, with their places at the start), scripts, stores. */
static void put_header(uam_recorder *r, uam_record_start start, bool have, uint64_t digest)
{
    uam_world *w = r->head.w;
    put_bytes(r, LOG_MAGIC, 8);
    put_le(r, UAM_RECORD_FORMAT, 4);
    put_le(r, 0, 4);
    char ver[32];
    snprintf(ver, sizeof(ver), "ABI %u", uam_abi_version());
    put_str(r, ver);
    put_le(r, w->n, 4);
    for (unsigned i = 0; i < w->n; i++) {
        const uam_machine *m = w->machines[i];
        put_str(r, m->name);
        put_le(r, m->nlist, 4);
        for (uint32_t k = 0; k < m->nlist; k++) {
            put_le(r, (uint8_t)m->list[k]->type->kind, 1);
            put_str(r, m->list[k]->type->type);
            put_str(r, m->list[k]->name);
        }
        const uint32_t na = altering(m, NULL);
        const uam_brick **alt = calloc(na ? na : 1, sizeof(*alt));
        if (!alt) {
            r->io_failed = true;
            return;
        }
        altering(m, alt);
        put_le(r, na, 4);
        for (uint32_t k = 0; k < na; k++) {
            put_str(r, alt[k]->type->type);
            put_str(r, alt[k]->name);
        }
        free(alt);
    }
    put_le(r, (uint8_t)start, 1);
    put_le(r, have, 1);
    put_le(r, have ? digest : 0, 8);
    put_le(r, r->n_src, 4);
    for (uint32_t i = 0; i < r->n_src; i++) {
        const rec_source *s = r->src[i];
        put_le(r, s->cls, 1);
        put_str(r, s->name);
        put_le(r, machine_index(w, s->m), 4);
        put_le(r, s->start.n, 8);
        put_le(r, s->start.h, 8);
        if (s->cls != SRC_NODE)
            continue;
        const uam_link_node *n = UAM_CONTAINER_OF((rec_source *)(uintptr_t)s, rec_node, src)->n;
        const unsigned np = n ? uam_link_node_ports(n) : 0;
        put_le(r, n ? (uint8_t)uam_link_node_sync(n) : 0, 1);
        put_le(r, n ? uam_link_node_unit_hz(n) : 0, 8);
        put_le(r, n ? uam_link_node_tick_hz(n) : 0, 8);
        put_le(r, np && uam_link_port_up(uam_link_node_port(n, 0)), 1);
        put_le(r, np, 4);
        for (unsigned k = 0; k < np; k++) {
            const uam_link_port *p = uam_link_node_port(n, k);
            put_str(r, uam_link_port_name(p));
            put_str(r, uam_link_port_bus(p));
            put_le(r, uam_link_port_latency(p), 8);
        }
    }
    /* The scripted streams a device took, in the order opened. */
    uint32_t ns = 0;
    for (uam_brick *b = w->own; b; b = b->next) {
        const uam_backend *be = uam_brick_backend(b);
        const uam_backend_ops *ops = be ? (const uam_backend_ops *)(const void *)b->type : NULL;
        ns += ops && ops->digest && be->taker && be->taker->machine;
    }
    put_le(r, ns, 4);
    for (uam_brick *b = w->own; b; b = b->next) {
        const uam_backend *be = uam_brick_backend(b);
        const uam_backend_ops *ops = be ? (const uam_backend_ops *)(const void *)b->type : NULL;
        if (!ops || !ops->digest || !be->taker || !be->taker->machine)
            continue;
        put_str(r, b->name);
        put_str(r, spec_of(r, be));
        put_le(r, ops->digest(be), 8);
    }
    /* The stores a device took, in the order opened (their identities known: begin). */
    uint32_t nst = 0;
    for (uam_brick *b = w->own; b; b = b->next)
        nst += taken_store(b) != NULL;
    put_le(r, nst, 4);
    for (uam_brick *b = w->own; b; b = b->next) {
        uam_blockdev *bd = taken_store(b);
        uint64_t id = 0;
        if (!bd)
            continue;
        if (uam_blockdev_identity(bd, &id) != UAM_OK)
            r->io_failed = true;
        put_str(r, b->name);
        put_le(r, (uint8_t)bd->backend.mode, 1);
        put_le(r, bd->sector_size, 4);
        put_le(r, bd->sectors, 8);
        put_le(r, id, 8);
    }
}

/* What a tool entered into stream s before the log began is the log's, at the tick it was to
 * come in at. What waits for its machine to be woken comes through the gate then. */
static __attribute__((noinline)) void take_kept(rec_stream *s)
{
    uam_input *in = (uam_input *)(void *)s->b;
    const uint8_t *data;
    uint64_t due;
    bool waits;
    const size_t n = uam_input_tool_kept_(in, &data, &due, &waits);
    if (!n || waits)
        return;
    if (!keep(s, data, n)) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: out of memory keeping input of /%s",
                s->r->head.brick.name, s->b->brick.name);
        s->r->no_log = true;
        return;
    }
    uam_input_forget_(in);
    if (due == UINT64_MAX)
        return;   /* no room for it yet */
    s->due = due;
    uam_clock_arm(uam_machine_clock(s->src.m), &s->t, due);
}

/* An input stream with something a tool entered that r does not take: no log would hold it. */
static const uam_backend *lost_input(const uam_recorder *r)
{
    for (uam_brick *b = r->head.w->own; b; b = b->next) {
        const uam_input *in = uam_brick_input(b);
        const uint8_t *data;
        uint64_t due;
        bool waits, had = !in || !uam_input_tool_kept_(in, &data, &due, &waits);
        for (uint32_t i = 0; i < r->n && !had; i++)
            had = r->s[i]->b == &in->backend;
        if (!had)
            return &in->backend;
    }
    return NULL;
}

/* Open the current log and write its header (the world's digest now), the streams taken. */
static uam_status rec_open(uam_recorder *r, uam_record_start start)
{
    uam_world *w = r->head.w;
    const char *nm = r->head.brick.name;
    for (uint32_t i = 0; i < r->n_src; i++)
        r->src[i]->start = r->src[i]->at;
    uint64_t digest = 0;
    const bool have = world_digest(w, &digest, NULL);
    if (!have)
        uam_log(UAM_LOG_WARN, "record", "recorder /%s: no snapshot of the world (%s): the log "
                "has no digests", nm, uam_snapshot_error());
    if (!r->ob && !(r->ob = malloc(OUT_BUF))) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: out of memory", nm);
        return UAM_ERR_INVALID;
    }
    free(r->cur);
    r->cur = NULL;
    if (r->logs) {
        const size_t len = strlen(r->path) + 16;
        if ((r->cur = malloc(len)))
            snprintf(r->cur, len, "%s.%u", r->path, r->logs);
    } else {
        r->cur = strdup(r->path);
    }
    if (!r->cur || !(r->f = fopen(r->cur, "wb"))) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: cannot write %s", nm,
                r->cur ? r->cur : r->path);
        return UAM_ERR_INVALID;
    }
    r->io_failed = r->no_log = false;
    r->on = 0;
    r->entries = 0;
    r->logs++;
    put_header(r, start, have, digest);
    flush_out(r);
    if (r->io_failed) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: writing %s failed", nm, r->cur);
        fclose(r->f);
        r->f = NULL;
        return UAM_ERR_INVALID;
    }
    for (uint32_t i = 0; i < r->n; i++) {
        r->s[i]->gate.replay = r->no_input;
        r->s[i]->b->gate = &r->s[i]->gate;
        if (r->s[i]->b->cls == UAM_BACKEND_INPUT)
            take_kept(r->s[i]);
    }
    /* What a node's ports have not heard yet, a restore before this log or the hub's loss under
     * the last one, is this log's to enter. */
    for (uint32_t i = 0; i < r->n_nd; i++) {
        rec_node *s = r->nd[i];
        if (!s->n)
            continue;
        s->gate.closed = r->no_input;
        uam_link_node_set_gate(s->n, &s->gate);
        if (uam_link_node_take_rewound(s->n) && !r->no_input)
            node_line(&s->gate, UAM_LINK_EV_REWOUND);
        if (uam_link_node_line_held(s->n) && !r->no_input)
            node_line(&s->gate, UAM_LINK_EV_DOWN);
    }
    return UAM_OK;
}

uam_status uam_recorder_begin(uam_recorder *r, uam_record_start start)
{
    if (!r)
        return UAM_ERR_INVALID;
    uam_world *w = r->head.w;
    const char *nm = r->head.brick.name;
    char why[600];
    if (r->head.begun) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: begun already", nm);
        return UAM_ERR_INVALID;
    }
    if (w->phase != UAM_SEAL_FIXED) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: the world is not sealed", nm);
        return UAM_ERR_INVALID;
    }
    if (refused(w, false, why, sizeof(why))) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: %s", nm, why);
        return UAM_ERR_INVALID;
    }
    if (refused_store(w, why, sizeof(why)) || refused_node(w, why, sizeof(why))
        || unnamed_store(w, why, sizeof(why))) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: %s", nm, why);
        return UAM_ERR_INVALID;
    }
    const uam_backend *lost = lost_input(r);
    if (lost) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: /%s: what a tool entered has not come in, "
                "and the recorder does not take the stream", nm, lost->brick.name);
        return UAM_ERR_INVALID;
    }
    unsigned more = 0;
    if (!take_nodes(r, &more) || !take_changes(r)) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: out of memory", nm);
        return UAM_ERR_INVALID;
    }
    const uam_status st = rec_open(r, start);
    if (st == UAM_OK)
        r->head.begun = true;
    return st;
}

/* Let go of every watched stream: gates off, timers cancelled, kept input dropped (what a tool
 * entered given back first: tools_back). */
static void rec_release(uam_recorder *r)
{
    for (uint32_t i = 0; i < r->n; i++) {
        rec_stream *s = r->s[i];
        if (s->b->gate == &s->gate)
            s->b->gate = NULL;
        uam_clock_cancel(uam_machine_clock(s->src.m), &s->t);
        s->len = 0;
        s->gate.kept = 0;
    }
    for (uint32_t i = 0; i < r->n_nd; i++) {
        rec_node *s = r->nd[i];
        if (s->n)
            uam_link_node_set_gate(s->n, NULL);
        uam_clock_cancel(uam_machine_clock(s->src.m), &s->t);
        s->n_ev = 0;
    }
    for (uint32_t i = 0; i < r->n_src; i++) {
        uam_clock_cancel(uam_machine_clock(r->src[i]->m), &r->src[i]->rest);
        r->src[i]->rest_at = 0;
    }
}

/* As a log closes, what tools entered and the log does not have is theirs again, at the same
 * ticks: a change of a slot asked for stands after a recording's end, too. */
static void tools_back(rec_stream *s)
{
    uam_input *in = s->b->cls == UAM_BACKEND_INPUT ? (uam_input *)(void *)s->b : NULL;
    if (in && in->tool && s->len
        && !uam_input_tool_back_(in, s->buf, s->len, s->t.armed ? s->due : UINT64_MAX))
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: out of memory: what a tool entered into "
                "/%s is lost", s->r->head.brick.name, s->b->brick.name);
}

/* Source k's entry armed and not entered: its time (a stream's what is kept, a slot's or
 * a drive's a change from outside, a node's a line event; the one a stop let go of, reached
 * since or not); UINT64_MAX: none. */
static uint64_t pending_time(const uam_recorder *r, uint32_t k)
{
    const rec_source *s = r->src[k];
    uint64_t when;
    if (s->rest_at)
        return s->rest_at;
    if (s->chg)
        return uam_change_asked(s->chg, NULL, &when) ? when : UINT64_MAX;
    if (s->cls == SRC_NODE) {
        const rec_node *nd = UAM_CONTAINER_OF((rec_source *)(uintptr_t)s, rec_node, src);
        return nd->t.armed ? nd->due : UINT64_MAX;
    }
    const rec_stream *st = UAM_CONTAINER_OF((rec_source *)(uintptr_t)s, rec_stream, src);
    return st->t.armed ? st->due : UINT64_MAX;
}

/* Whether machine m's harts all wait and nothing is to come (rec_close's `waits`). The wait for
 * a grant is none: the hub's progress, not the machine's. Where a hub keeps the time a machine
 * goes on, waiting, to its run's limit, and one that stands there did not stop by itself. */
static bool waits_on(const uam_machine *m)
{
    const uam_clock *c = uam_machine_clock((uam_machine *)(uintptr_t)m);
    for (const uam_timer *t = m->sched.head; t; t = t->next)
        if (t->when != UAM_SCHED_PARKED && !uam_link_grant_timer(t))
            return false;
    for (uint32_t h = 0; h < m->nharts; h++)
        if (!m->harts[h]->cpu->waiting)
            return false;
    const uam_link_node *n;
    for (unsigned k = 0; (n = uam_machine_bound_node(m, k)); k++)
        if (uam_link_node_outside(n) && uam_link_node_timed(n) && m->run.max_time
            && uam_clock_now(c) >= m->run.max_time)
            return false;
    return true;
}

/* The closing record: every machine's time and digest, the world's digest and time, and
 * the bound of the world's last run when it ended there; the log closed. */
static uam_status rec_close(uam_recorder *r)
{
    /* Every source's pending time: an entry armed and not entered when the log closes, or
     * let go of by a stop (UINT64_MAX: none), ascending on each machine, each time once. A
     * timer is a barrier of harts in rounds (run.c): one due before the log's end and not
     * entered (harts in rounds enter between turns) decides where a hart's turn ended and so
     * where the later harts stand: the replay arms one at each, entering nothing. (One due at
     * the end decides nothing: the time limit is tested before the barrier, run.c.) */
    const uint32_t ns = r->n_src;
    uint64_t *pend = malloc((ns ? 2 * (size_t)ns : 1) * sizeof(*pend));   /* and a sorting row */
    if (!pend)
        return UAM_ERR_NOMEM;
    /* A machine whose harts all wait with nothing armed (its own entries included) stands
     * where nothing can move it: its run stops there short of any limit, and the replay,
     * whose stop at the end is a time limit, is given one tick more to stop the same way
     * (an idle round of its harts, then the same stop). */
    uam_world *w = r->head.w;
    bool *waits = calloc(w->n ? w->n : 1, sizeof(*waits));
    if (!waits) {
        free(pend);
        return UAM_ERR_NOMEM;
    }
    for (unsigned i = 0; i < w->n; i++)
        waits[i] = waits_on(w->machines[i]);
    for (uint32_t k = 0; k < ns; k++) {
        pend[k] = pending_time(r, k);
        for (uint32_t j = 0; j < k && pend[k] != UINT64_MAX; j++)
            if (r->src[j]->m == r->src[k]->m && pend[j] == pend[k])
                pend[k] = UINT64_MAX;
    }
    for (uint32_t i = 0; i < r->n; i++)
        tools_back(r->s[i]);
    rec_release(r);
    uint64_t *each = calloc(w->n ? w->n : 1, sizeof(*each)), all = 0;
    const bool have = each && world_digest(w, &all, each);
    put_le(r, TAG_CLOSE, 1);
    /* The end a replay of one machine runs to: where it stands, or the time limit it was
     * held short of (a hart on a cost table, before an instruction that would end past it):
     * the replay, run to that limit, is held at the same place. */
    const uam_machine *m0 = w->machines[0];
    uint64_t end = uam_clock_now(uam_machine_clock(w->machines[0]));
    if (m0->run.max_time > end && uam_run_hold(&m0->run))
        end = m0->run.max_time;
    put_le(r, end, 8);
    put_le(r, w->n, 4);
    for (unsigned i = 0; i < w->n; i++) {
        put_le(r, uam_clock_now(uam_machine_clock(w->machines[i])), 8);
        put_le(r, have, 1);
        put_le(r, have ? each[i] : 0, 8);
    }
    free(each);
    const uam_runner *ru = w->runner;
    put_le(r, have, 1);
    put_le(r, have ? all : 0, 8);
    put_le(r, uam_world_time(w), 8);
    put_le(r, ru && ru->last_bounded ? ru->last_until : UAM_LINK_NEVER, 8);
    /* Every machine's pending times (taken before the release), ascending */
    uint64_t *t = pend + ns;
    for (unsigned i = 0; i < w->n; i++) {
        uint32_t np = 0;
        for (uint32_t k = 0; k < ns; k++) {
            if (r->src[k]->m != w->machines[i] || pend[k] == UINT64_MAX)
                continue;
            uint32_t j = np++;
            for (; j && t[j - 1] > pend[k]; j--)
                t[j] = t[j - 1];
            t[j] = pend[k];
        }
        put_le(r, np, 4);
        for (uint32_t k = 0; k < np; k++)
            put_le(r, t[k], 8);
        put_le(r, waits[i], 1);
    }
    /* Every digest sink's chain (format 3), in the order opened: what a replay with
     * uam_replayer_compare_media compares. */
    uint32_t nmedia = 0;
    uint64_t c[3];
    for (uam_brick *b = w->own; b; b = b->next)
        nmedia += media_chain(b, c);
    put_le(r, nmedia, 4);
    for (uam_brick *b = w->own; b; b = b->next) {
        if (!media_chain(b, c))
            continue;
        put_le(r, uam_brick_backend(b)->cls, 1);
        put_str(r, b->name);
        for (int k = 0; k < 3; k++)
            put_le(r, c[k], 8);
    }
    /* Every source's place at the end: what its entries above come to. */
    for (uint32_t i = 0; i < ns; i++) {
        put_le(r, r->src[i]->at.n, 8);
        put_le(r, r->src[i]->at.h, 8);
    }
    free(pend);
    free(waits);
    flush_out(r);
    if (fclose(r->f) != 0)
        r->io_failed = true;
    r->f = NULL;
    if (r->no_log) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: %s does not hold the run (above)",
                r->head.brick.name, r->cur);
        return UAM_ERR_INVALID;
    }
    if (r->io_failed) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: writing %s failed", r->head.brick.name,
                r->cur);
        return UAM_ERR_INVALID;
    }
    return UAM_OK;
}

uam_status uam_recorder_end(uam_recorder *r)
{
    if (!r || !r->head.begun)
        return UAM_ERR_INVALID;
    if (r->head.ended)
        return UAM_OK;
    r->head.ended = true;
    if (!r->f)   /* a restore ended the last log and no other could begin */
        return UAM_ERR_INVALID;
    return rec_close(r);
}

uam_status uam_recorder_stop_input(uam_recorder *r)
{
    if (!r || !r->head.begun || r->head.ended)
        return UAM_ERR_INVALID;
    if (r->no_input)
        return UAM_OK;
    r->no_input = true;
    /* What was to enter is let go of, its tick is not: harts in rounds may have ended their
     * turns at it already (run.c), so the others end theirs there too, and the log has it
     * among its pending times, where the replay's do. */
    for (uint32_t i = 0; i < r->n_src; i++) {
        rec_source *s = r->src[i];
        const uint64_t at = pending_time(r, i);
        if (at == UINT64_MAX)
            continue;
        s->rest_at = at;
        uam_clock_arm(uam_machine_clock(s->m), &s->rest, at);
    }
    for (uint32_t i = 0; i < r->n; i++) {
        rec_stream *s = r->s[i];
        uam_clock_cancel(uam_machine_clock(s->src.m), &s->t);
        s->len = 0;
        s->gate.kept = 0;
        s->gate.replay = true;   /* as a replay's gate past its last entry: no room, no fd */
        if (s->b->cls == UAM_BACKEND_INPUT)
            uam_input_forget_((uam_input *)(void *)s->b);
    }
    for (uint32_t i = 0; i < r->n_nd; i++) {
        rec_node *s = r->nd[i];
        uam_clock_cancel(uam_machine_clock(s->src.m), &s->t);
        s->n_ev = 0;
        s->gate.closed = true;   /* nothing read, no grant waited for */
    }
    for (uint32_t i = 0; i < r->n_src; i++)
        if (r->src[i]->chg)
            uam_change_forget(r->src[i]->chg);
    return UAM_OK;
}

static void recorder_free(uam_recorder *r)
{
    if (r->head.begun && !r->head.ended)
        uam_recorder_end(r);
    rec_release(r);
    for (uint32_t i = 0; i < r->n_src; i++)
        if (r->src[i]->chg)
            free(r->src[i]);
    free(r->src);
    for (uint32_t i = 0; i < r->n; i++) {
        free(r->s[i]->buf);
        free(r->s[i]);
    }
    for (uint32_t i = 0; i < r->n_nd; i++)
        free(r->nd[i]);
    free(r->nd);
    for (uint32_t i = 0; i < r->n_specs; i++)
        free(r->specs[i].spec);
    free(r->specs);
    for (uint32_t i = 0; i < r->n_held; i++)
        free(r->held[i].name);
    free(r->held);
    free(r->s);
    free(r->path);
    free(r->cur);
    free(r->ob);
}

/* ---- the gate ------------------------------------------------------------------------ */

size_t uam_gate_input_(uam_backend *b, uint64_t time, const void *data, size_t len)
{
    (void)time;   /* it enters at the poll's time plus one, whatever the source said */
    struct uam_stream_gate *g = b->gate;
    if (g->replay)
        return len;   /* the log's input, not the host's */
    rec_stream *s = (rec_stream *)(void *)g;
    if (!keep(s, data, len)) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: out of memory keeping input of /%s",
                s->r->head.brick.name, b->brick.name);
        return 0;
    }
    arm_if_room(s);
    return len;
}

void uam_gate_poll_(uam_backend *b)
{
    struct uam_stream_gate *g = b->gate;
    if (g->replay || !g->kept)
        return;
    rec_stream *s = (rec_stream *)(void *)g;
    arm_if_room(s);   /* what an earlier entry had no room for */
}

uint64_t uam_gate_due_(const uam_backend *b)
{
    const struct uam_stream_gate *g = b->gate;
    if (g->replay)
        return UINT64_MAX;
    const rec_stream *s = (const rec_stream *)(const void *)g;
    return s->t.armed ? s->due : UINT64_MAX;
}

/* ---- the replayer ------------------------------------------------------------------- */

typedef struct log_port {
    char    *name, *bus;
    uint64_t latency;
} log_port;

struct rep_mach;

/* A source of the log. */
typedef struct rep_stream {
    struct uam_stream_gate gate;   /* first: the gate is the stream */
    uint8_t      cls;              /* a uam_backend_class, or SRC_* (format 4) */
    char        *name;
    uint32_t     machine;
    uam_backend *b;                /* a stream's, found at begin */
    uam_change  *chg;              /* a slot's or a drive's, likewise */
    place        start;            /* the log's, at its start */
    place        at;               /* now */
    place        got;              /* a restore's (record "replay/NAME"; none: 0, 0) */
    uint64_t     count;            /* the log's entries of it */
    /* A link node's: what the log says of it (format 4), and its replay. Its entries `ne` (indices
     * into the log's) in the order they arrived: the first k are in, messages in the node's queue
     * or handed over, line events entered. soon[i]: the earliest delivery among the messages from
     * the i-th on, where `feed` stands for i = k (nothing of the guest's: a host's timer). */
    uint8_t      sync, up;
    uint64_t     unit, tick_hz;
    uint32_t     nports;
    log_port    *ports;
    uam_link_node *n;              /* connected (uam_replayer_connect) */
    struct rep_mach *mm;
    uint64_t    *ne, *soon;
    uint64_t     k;
    uam_timer    feed;
} rep_stream;

/* A store the log names (format 4). */
typedef struct log_store {
    char    *name;
    uint8_t  mode;
    uint32_t sector_size;
    uint64_t sectors, identity;
} log_store;

typedef struct rep_entry {
    uint64_t time;
    uint32_t stream, len;
    size_t   off;                  /* of its bytes in the file (a stream's: what enters it;
                                    * another source's: the record after the source) */
    uint64_t h;                    /* its stream's place hash once it entered */
} rep_entry;

typedef struct log_brick {
    uint8_t kind;
    char   *type, *name;
} log_brick;

typedef struct log_machine {
    char      *name;
    uint32_t   nb, na;
    log_brick *b;       /* nb sealed bricks, then na altering instruments (kind unused) */
    uint64_t   now;     /* the closing record's */
    bool       has_digest;
    uint64_t   digest;
    uint64_t   last;    /* parsing: its last entry's time */
    uint64_t  *pend;    /* the closing record's pending times, ascending (format 2) */
    uint32_t   npend;
    bool       waits;   /* its harts all waited with nothing armed at the close */
} log_machine;

typedef struct log_script {
    char    *name, *spec;
    uint64_t digest;
} log_script;

/* A digest sink's chain at the log's close (format 3). */
typedef struct log_media {
    uint8_t  cls;
    char    *name;
    uint64_t c[3];
} log_media;

/* A taking machine's part of the replay: its entries (indices into the log's), its next,
 * its timer. Touched only by the thread that runs the machine. */
typedef struct rep_mach {
    uam_replayer *p;
    uam_machine  *m;
    uint64_t     *e;
    uint64_t      ne, next;
    uam_timer     t;
    uam_timer     pt;      /* the log's pending times, once its entries are all in */
    uint32_t      pnext;
    bool          diverged;
    char          why[256];
} rep_mach;

struct uam_replayer {
    struct uam_record_brick head;
    char        *path;
    uint8_t     *data;
    size_t       size;
    uint32_t     format;
    char        *version;
    uint32_t     nm;
    log_machine *ms;
    uint8_t      start;
    bool         has_start;
    uint64_t     start_digest;
    uint32_t     ns;
    rep_stream  *s;
    uint32_t     nscripts;
    log_script  *scripts;
    uint32_t     nstores;       /* format 4 */
    log_store   *stores;
    rep_entry   *e;
    uint64_t     ne;
    uint64_t     end_time;
    bool         has_world;     /* the closing record's world digest (format 2) */
    uint64_t     world_digest, world_time, until;
    rep_mach    *rm;            /* by machine of the log, made at begin */
    uint32_t     nmedia;        /* the closing record's digest sinks (format 3) */
    log_media   *media;
    bool         cmp_media;     /* uam_replayer_compare_media */
    uint64_t     limit;         /* a world of one machine: the time limit set for the log's end;
                                 * 0: the caller's own comes first */
};

static const uam_brick_type replayer_type = {
    .kind = UAM_KIND_RECORDER, .type = "replayer", .fit = record_fit,
};

/* A bounded reader over the file. */
typedef struct rd {
    const uint8_t *p;
    size_t         left, at;
    bool           bad;
} rd;

static uint64_t get_le(rd *r, unsigned n)
{
    if (r->bad || r->left < n) {
        r->bad = true;
        return 0;
    }
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v |= (uint64_t)r->p[i] << (8 * i);
    r->p += n;
    r->left -= n;
    r->at += n;
    return v;
}

static char *get_str(rd *r)
{
    const size_t n = (size_t)get_le(r, 2);
    if (r->bad || r->left < n) {
        r->bad = true;
        return NULL;
    }
    char *s = malloc(n + 1);
    if (!s) {
        r->bad = true;
        return NULL;
    }
    memcpy(s, r->p, n);
    s[n] = 0;
    r->p += n;
    r->left -= n;
    r->at += n;
    return s;
}

static void replayer_free(uam_replayer *p);

static const uint8_t *skip(rd *r, size_t n)
{
    if (r->bad || r->left < n) {
        r->bad = true;
        return NULL;
    }
    const uint8_t *p = r->p;
    r->p += n;
    r->left -= n;
    r->at += n;
    return p;
}

/* Pass over a str; its length. */
static size_t skip_str(rd *r)
{
    const size_t n = (size_t)get_le(r, 2);
    skip(r, n);
    return n;
}

static bool stream_class(uint8_t cls)
{
    return cls == UAM_BACKEND_CHARDEV || cls == UAM_BACKEND_NETDEV || cls == UAM_BACKEND_INPUT;
}

static bool is_stream(const rep_stream *s) { return stream_class(s->cls); }

static bool is_node(const rep_stream *s) { return s->cls == SRC_NODE; }
/* Whether an entry of a link node is a line event (a message's record is longer). */
static bool is_line(const rep_entry *e) { return e->len == 1; }

/* What follows the source in an entry of `tag`, of source s (its fields checked, r past
 * them): the bytes that enter a stream; else the record's own, which the place hashes. *len:
 * how many. NULL: truncated, or no such entry. */
static const uint8_t *entry_body(rd *r, uint8_t tag, const rep_stream *s, uint64_t time,
                                 uint32_t *len)
{
    const uint8_t *body = r->p;
    const size_t at = r->at;
    bool ok = false;
    switch (tag) {
    case TAG_ENTRY:
        *len = (uint32_t)get_le(r, 4);
        return is_stream(s) ? skip(r, *len) : NULL;
    case TAG_CHANGE: {
        const uint32_t index = (uint32_t)get_le(r, 4);
        const size_t name = skip_str(r);
        ok = (s->cls == SRC_SLOT || s->cls == SRC_DRIVE) && !index == !name;
        break;
    }
    case TAG_MESSAGE: {
        const uint64_t in_time = get_le(r, 1), due = get_le(r, 8), port = get_le(r, 4);
        skip(r, 8 + 8 + 4 + 4 + 4 + 4);   /* its time, key, flags, kind, sender, sequence */
        const uint32_t n = (uint32_t)get_le(r, 4);
        skip(r, n);
        ok = s->cls == SRC_NODE && in_time <= 1 && due >= time && port < s->nports
             && n <= UAM_LINK_MAX_MSG;
        break;
    }
    case TAG_LINE:
        ok = get_le(r, 1) <= UAM_LINK_EV_REWOUND && s->cls == SRC_NODE;
        break;
    }
    *len = (uint32_t)(r->at - at);
    return ok && !r->bad ? body : NULL;
}

/* Read and check the whole log; false with the reason in why. */
static bool parse(uam_replayer *p, char *why, size_t nwhy)
{
    rd r = { p->data, p->size, 0, false };
    if (p->size < 16 || memcmp(p->data, LOG_MAGIC, 8)) {
        snprintf(why, nwhy, "not a recorder's log");
        return false;
    }
    get_le(&r, 8);
    const uint32_t format = (uint32_t)get_le(&r, 4);
    if (format < 1 || format > UAM_RECORD_FORMAT) {
        snprintf(why, nwhy, "a log of format %u, which this ember (formats 1 to %u) does not "
                 "read", format, UAM_RECORD_FORMAT);
        return false;
    }
    p->format = format;
    get_le(&r, 4);   /* flags */
    p->version = get_str(&r);
    p->nm = (uint32_t)get_le(&r, 4);
    if (r.bad || p->nm == 0 || p->nm > r.left) {
        snprintf(why, nwhy, "truncated or corrupt (its machines)");
        return false;
    }
    p->ms = calloc(p->nm, sizeof(*p->ms));
    if (!p->ms) {
        snprintf(why, nwhy, "out of memory");
        return false;
    }
    for (uint32_t i = 0; i < p->nm && !r.bad; i++) {
        log_machine *m = &p->ms[i];
        m->name = get_str(&r);
        m->nb = (uint32_t)get_le(&r, 4);
        if (r.bad || m->nb > r.left / 5) {
            r.bad = true;
            break;
        }
        m->b = calloc(m->nb + 1, sizeof(*m->b));
        if (!m->b) {
            r.bad = true;
            break;
        }
        for (uint32_t k = 0; k < m->nb && !r.bad; k++) {
            m->b[k].kind = (uint8_t)get_le(&r, 1);
            m->b[k].type = get_str(&r);
            m->b[k].name = get_str(&r);
        }
        const uint32_t na = (uint32_t)get_le(&r, 4);
        if (r.bad || na > r.left / 4) {
            r.bad = true;
            break;
        }
        log_brick *nb = realloc(m->b, sizeof(*nb) * ((size_t)m->nb + na + 1));
        if (!nb) {
            r.bad = true;
            break;
        }
        memset(nb + m->nb, 0, sizeof(*nb) * ((size_t)na + 1));
        m->b = nb;
        m->na = na;   /* (what replayer_free frees: only now is there room for them) */
        for (uint32_t k = 0; k < m->na && !r.bad; k++) {
            m->b[m->nb + k] = (log_brick){ UAM_KIND_INSTRUMENT, get_str(&r), NULL };
            m->b[m->nb + k].name = get_str(&r);
        }
    }
    p->start = (uint8_t)get_le(&r, 1);
    p->has_start = get_le(&r, 1) != 0;
    p->start_digest = get_le(&r, 8);
    p->ns = (uint32_t)get_le(&r, 4);
    if (r.bad || p->start > UAM_RECORD_RESTORED || p->ns > r.left / (format >= 2 ? 23 : 7)) {
        snprintf(why, nwhy, "truncated or corrupt (its header)");
        return false;
    }
    p->s = calloc(p->ns + 1, sizeof(*p->s));
    if (!p->s) {
        snprintf(why, nwhy, "out of memory");
        return false;
    }
    for (uint32_t i = 0; i < p->ns && !r.bad; i++) {
        p->s[i].gate.replay = true;
        p->s[i].cls = (uint8_t)get_le(&r, 1);
        p->s[i].name = get_str(&r);
        p->s[i].machine = (uint32_t)get_le(&r, 4);
        if (format >= 2) {
            p->s[i].start.n = get_le(&r, 8);
            p->s[i].start.h = get_le(&r, 8);
        }
        p->s[i].at = p->s[i].start;
        const uint8_t cls = p->s[i].cls;
        if (cls == SRC_NODE && format >= 4) {
            rep_stream *s = &p->s[i];
            s->sync = (uint8_t)get_le(&r, 1);
            s->unit = get_le(&r, 8);
            s->tick_hz = get_le(&r, 8);
            s->up = (uint8_t)get_le(&r, 1);
            const uint32_t np = (uint32_t)get_le(&r, 4);
            if (r.bad || s->sync > UAM_LINK_EXACT || np > r.left / 12) {
                r.bad = true;
                break;
            }
            if (!(s->ports = calloc((size_t)np + 1, sizeof(*s->ports)))) {
                snprintf(why, nwhy, "out of memory");
                return false;
            }
            s->nports = np;
            for (uint32_t k = 0; k < np && !r.bad; k++) {
                s->ports[k].name = get_str(&r);
                s->ports[k].bus = get_str(&r);
                s->ports[k].latency = get_le(&r, 8);
            }
        }
        if (!r.bad && (p->s[i].machine >= p->nm
                       || !(stream_class(cls) || (format >= 4 && cls >= SRC_SLOT
                                                  && cls <= SRC_NODE))))
            r.bad = true;
    }
    p->nscripts = (uint32_t)get_le(&r, 4);
    if (r.bad || p->nscripts > r.left / 12) {
        snprintf(why, nwhy, "truncated or corrupt (its header)");
        return false;
    }
    p->scripts = calloc(p->nscripts + 1, sizeof(*p->scripts));
    if (!p->scripts) {
        snprintf(why, nwhy, "out of memory");
        return false;
    }
    for (uint32_t i = 0; i < p->nscripts && !r.bad; i++) {
        p->scripts[i].name = get_str(&r);
        p->scripts[i].spec = get_str(&r);
        p->scripts[i].digest = get_le(&r, 8);
    }
    if (format >= 4) {
        const uint32_t n = (uint32_t)get_le(&r, 4);
        if (r.bad || n > r.left / 23) {
            snprintf(why, nwhy, "truncated or corrupt (its header)");
            return false;
        }
        p->stores = calloc(n + 1, sizeof(*p->stores));
        if (!p->stores) {
            snprintf(why, nwhy, "out of memory");
            return false;
        }
        for (; p->nstores < n && !r.bad; p->nstores++) {
            log_store *st = &p->stores[p->nstores];
            st->name = get_str(&r);
            st->mode = (uint8_t)get_le(&r, 1);
            st->sector_size = (uint32_t)get_le(&r, 4);
            st->sectors = get_le(&r, 8);
            st->identity = get_le(&r, 8);
            if (st->mode != UAM_STORE_READ_ONLY && st->mode != UAM_STORE_VOLATILE)
                r.bad = true;   /* (one written through is not recorded) */
        }
    }
    if (r.bad) {
        snprintf(why, nwhy, "truncated or corrupt (its header)");
        return false;
    }
    /* The records: count the entries, then keep them. Each machine's entries go forward in
     * its time (machines' times are their own). */
    size_t cap = 0;
    for (;;) {
        if (!r.left) {
            snprintf(why, nwhy, "truncated: no closing record (the recording did not end)");
            return false;
        }
        const uint8_t tag = (uint8_t)get_le(&r, 1);
        if (tag == TAG_ENTRY || (format >= 4 && tag >= TAG_CHANGE && tag <= TAG_LINE)) {
            const uint64_t t = get_le(&r, 8);
            const uint32_t st = (uint32_t)get_le(&r, 4);
            uint32_t len = 0;
            const uint8_t *body = !r.bad && st < p->ns
                                  ? entry_body(&r, tag, &p->s[st], t, &len) : NULL;
            if (!body) {
                snprintf(why, nwhy, "truncated or corrupt (entry %llu at byte %zu)",
                         (unsigned long long)p->ne + 1, r.at);
                return false;
            }
            rep_stream *s = &p->s[st];
            log_machine *lm = &p->ms[s->machine];
            if (t < lm->last) {
                snprintf(why, nwhy, "corrupt: entry %llu goes back in machine %s's time",
                         (unsigned long long)p->ne + 1, lm->name);
                return false;
            }
            lm->last = t;
            if (p->ne == cap) {
                cap = cap ? 2 * cap : 64;
                rep_entry *ne = realloc(p->e, sizeof(*ne) * cap);
                if (!ne) {
                    snprintf(why, nwhy, "out of memory");
                    return false;
                }
                p->e = ne;
            }
            s->at.h = place_mix(s->at.h, t, body, len);
            s->count++;
            p->e[p->ne++] = (rep_entry){ t, st, len, (size_t)(body - p->data), s->at.h };
        } else if (tag == TAG_CLOSE) {
            p->end_time = get_le(&r, 8);
            const uint32_t n = (uint32_t)get_le(&r, 4);
            if (r.bad || n != p->nm) {
                snprintf(why, nwhy, "corrupt closing record");
                return false;
            }
            for (uint32_t i = 0; i < n; i++) {
                p->ms[i].now = get_le(&r, 8);
                p->ms[i].has_digest = get_le(&r, 1) != 0;
                p->ms[i].digest = get_le(&r, 8);
            }
            p->until = UAM_LINK_NEVER;
            if (format >= 2) {
                p->has_world = get_le(&r, 1) != 0;
                p->world_digest = get_le(&r, 8);
                p->world_time = get_le(&r, 8);
                p->until = get_le(&r, 8);
                for (uint32_t i = 0; i < n && !r.bad; i++) {
                    const uint32_t np = (uint32_t)get_le(&r, 4);
                    if (r.bad || np > r.left / 8) {
                        r.bad = true;
                        break;
                    }
                    p->ms[i].pend = np ? malloc(np * sizeof(uint64_t)) : NULL;
                    if (np && !p->ms[i].pend) {
                        snprintf(why, nwhy, "out of memory");
                        return false;
                    }
                    p->ms[i].npend = np;
                    for (uint32_t k = 0; k < np; k++) {
                        p->ms[i].pend[k] = get_le(&r, 8);
                        if (k && p->ms[i].pend[k] <= p->ms[i].pend[k - 1]) {
                            snprintf(why, nwhy, "corrupt closing record (pending times)");
                            return false;
                        }
                    }
                    p->ms[i].waits = get_le(&r, 1) != 0;
                }
            }
            if (format >= 3) {
                const uint32_t nm = (uint32_t)get_le(&r, 4);
                if (!r.bad && nm <= r.left / 27
                    && (!nm || (p->media = calloc(nm, sizeof(*p->media))))) {
                    for (uint32_t i = 0; i < nm && !r.bad; i++, p->nmedia++) {
                        log_media *lm = &p->media[i];
                        lm->cls = (uint8_t)get_le(&r, 1);
                        lm->name = get_str(&r);
                        for (int k = 0; k < 3; k++)
                            lm->c[k] = get_le(&r, 8);
                        if (lm->cls != UAM_BACKEND_VIDEO && lm->cls != UAM_BACKEND_AUDIO)
                            r.bad = true;
                    }
                } else {
                    r.bad = true;
                }
            }
            /* Every source's place at the end: the one its entries came to. */
            for (uint32_t i = 0; format >= 4 && i < p->ns && !r.bad; i++) {
                const rep_stream *s = &p->s[i];
                const uint64_t en = get_le(&r, 8), eh = get_le(&r, 8);
                if (!r.bad && (en != s->start.n + s->count || eh != s->at.h)) {
                    snprintf(why, nwhy, "corrupt: the %s %s's entries are not those of the "
                             "closing record", class_name(s->cls), s->name);
                    return false;
                }
            }
            if (r.bad || r.left) {
                snprintf(why, nwhy, r.bad ? "truncated closing record"
                                          : "bytes after the closing record");
                return false;
            }
            for (uint32_t i = 0; i < p->ns; i++)
                p->s[i].at = p->s[i].start;
            return true;
        } else {
            snprintf(why, nwhy, "corrupt: a record of tag %u at byte %zu", tag, r.at - 1);
            return false;
        }
    }
}

uam_replayer *uam_world_add_replayer(uam_world *w, const char *name, const char *path)
{
    uam_replayer *p = calloc(1, sizeof(*p));
    if (!p || !path) {
        uam_log(UAM_LOG_ERROR, "record", "placing replayer \"%s\": %s", str_or_empty(name),
                path ? "out of memory" : "no log file named");
        free(p);
        return NULL;
    }
    char why[256] = "";
    FILE *f = fopen(path, "rb");
    long sz = -1;
    if (f && fseek(f, 0, SEEK_END) == 0)
        sz = ftell(f);
    if (f && sz >= 0 && fseek(f, 0, SEEK_SET) == 0 && (p->data = malloc(sz ? (size_t)sz : 1))
        && fread(p->data, 1, (size_t)sz, f) == (size_t)sz)
        p->size = (size_t)sz;
    else
        snprintf(why, sizeof(why), "cannot read it");
    if (f)
        fclose(f);
    p->path = strdup(path);
    if (!why[0] && !parse(p, why, sizeof(why)) && !why[0])
        snprintf(why, sizeof(why), "corrupt");
    if (why[0] || !p->path) {
        uam_log(UAM_LOG_ERROR, "record", "placing replayer \"%s\": the log %s: %s",
                str_or_empty(name), path, why[0] ? why : "out of memory");
        replayer_free(p);
        free(p);
        return NULL;
    }
    for (uint32_t i = 0; i < p->ns; i++)
        p->s[i].gate.replay = true;
    if (!place_brick(w, &p->head, &replayer_type, name)) {
        replayer_free(p);
        free(p);
        return NULL;
    }
    p->head.replay = true;
    return p;
}

uam_brick *uam_replayer_brick(uam_replayer *p) { return p ? &p->head.brick : NULL; }

uam_status uam_replayer_compare_media(uam_replayer *p, bool on)
{
    if (!p || p->head.begun)
        return UAM_ERR_INVALID;
    p->cmp_media = on;
    return UAM_OK;
}

uint64_t uam_replayer_until(const uam_replayer *p) { return p ? p->until : UAM_LINK_NEVER; }

/* A brick of the log for a person: kind, type (or "?") and name. */
static const char *brick_text(char *buf, size_t n, uint8_t kind, const char *type,
                              const char *name)
{
    snprintf(buf, n, "%s %s \"%s\"", uam_kind_name((uam_kind)kind),
             type && *type ? type : "?", str_or_empty(name));
    return buf;
}

/* Whether machine m's brick list is the log's machine i's; the first difference in why. */
static bool same_bricks(const log_machine *lm, const uam_machine *m, char *why, size_t n)
{
    char a[200], b[200];
    const uint32_t k = lm->nb < m->nlist ? lm->nb : m->nlist;
    for (uint32_t j = 0; j < k; j++) {
        const log_brick *lb = &lm->b[j];
        const uam_brick *mb = m->list[j];
        if (lb->kind != (uint8_t)mb->type->kind || strcmp(lb->type, str_or_empty(mb->type->type))
            || strcmp(lb->name, mb->name)) {
            snprintf(why, n, "machine %s's brick %u is %s in the log, %s in the world", m->name,
                     (unsigned)j, brick_text(a, sizeof(a), lb->kind, lb->type, lb->name),
                     brick_text(b, sizeof(b), (uint8_t)mb->type->kind, mb->type->type,
                                mb->name));
            return false;
        }
    }
    if (lm->nb != m->nlist) {
        const bool log_more = lm->nb > m->nlist;
        if (log_more)
            brick_text(a, sizeof(a), lm->b[k].kind, lm->b[k].type, lm->b[k].name);
        else
            brick_text(a, sizeof(a), (uint8_t)m->list[k]->type->kind, m->list[k]->type->type,
                       m->list[k]->name);
        snprintf(why, n, "machine %s has %u bricks in the log, %u in the world: the %s has no "
                 "brick %u, %s", m->name, (unsigned)lm->nb, (unsigned)m->nlist,
                 log_more ? "world" : "log", (unsigned)k, a);
        return false;
    }
    const uint32_t na = altering(m, NULL);
    const uam_brick **alt = calloc(na ? na : 1, sizeof(*alt));
    if (!alt) {
        snprintf(why, n, "out of memory");
        return false;
    }
    altering(m, alt);
    bool ok = na == lm->na;
    for (uint32_t j = 0; ok && j < na; j++)
        ok = !strcmp(lm->b[lm->nb + j].type, str_or_empty(alt[j]->type->type))
          && !strcmp(lm->b[lm->nb + j].name, alt[j]->name);
    if (!ok)
        snprintf(why, n, "machine %s's altering instruments differ from the log's (%u in the "
                 "log, %u in the world)", m->name, (unsigned)lm->na, (unsigned)na);
    free(alt);
    return ok;
}

/* Whether the stores w's devices took are the log's, by name: each of the same mode, size and
 * image; the first difference in why. */
static bool same_stores(const uam_replayer *p, char *why, size_t n)
{
    const uam_world *w = p->head.w;
    char a[300];
    if (unnamed_store(w, a, sizeof(a))) {
        snprintf(why, n, "%s", a);
        return false;
    }
    for (uint32_t i = 0; i < p->nstores; i++) {
        const log_store *st = &p->stores[i];
        uam_blockdev *bd = NULL;
        for (uam_brick *b = w->own; b && !bd; b = b->next)
            bd = !strcmp(b->name, st->name) ? taken_store(b) : NULL;
        uint64_t id = 0;
        if (!bd)
            snprintf(why, n, "the log's store /%s is not in the world (no device took one of "
                     "that name)", st->name);
        else if (bd->backend.mode != (uam_store_mode)st->mode)
            snprintf(why, n, "the store /%s is %s in the log, %s in the world", st->name,
                     uam_store_mode_name((uam_store_mode)st->mode),
                     uam_store_mode_name(bd->backend.mode));
        else if (bd->sectors != st->sectors || bd->sector_size != st->sector_size)
            snprintf(why, n, "the store /%s has %llu sectors of %u bytes in the log, %llu of %u "
                     "in the world", st->name, (unsigned long long)st->sectors,
                     (unsigned)st->sector_size, (unsigned long long)bd->sectors,
                     (unsigned)bd->sector_size);
        else if (uam_blockdev_identity(bd, &id) == UAM_OK && id != st->identity)
            snprintf(why, n, "the store /%s's image differs from the log's (digest 0x%016llx, "
                     "the log's 0x%016llx)", st->name, (unsigned long long)id,
                     (unsigned long long)st->identity);
        else
            continue;
        return false;
    }
    for (uam_brick *b = w->own; b; b = b->next) {
        bool in_log = !taken_store(b);
        for (uint32_t i = 0; i < p->nstores && !in_log; i++)
            in_log = !strcmp(p->stores[i].name, b->name);
        if (!in_log) {
            snprintf(why, n, "the store /%s is not in the log", b->name);
            return false;
        }
    }
    return true;
}

/* ---- a link node's messages (REDESIGN 25.7) ---- */

/* The replay's transport: takes everything, keeps no one waiting, says nothing. How time is
 * kept is the log's (uam_link_node_set_sync), so messages have the ticks they had. */
static bool rep_send(void *ctx, unsigned port, const uam_link_msg *m)
{
    (void)ctx;
    (void)port;
    (void)m;
    return true;
}

static const uam_link_transport rep_transport = { .type = UAM_LINK_REPLAY, .send = rep_send };

/* The next entry of node s, a message, goes into its queue; false: none, or a line event,
 * which its machine's timer enters. */
static bool feed_one(rep_stream *s)
{
    const uam_replayer *p = s->mm->p;
    if (s->k == s->count)
        return false;
    const rep_entry *e = &p->e[s->ne[s->k]];
    if (is_line(e))
        return false;
    rd r = { p->data + e->off, e->len, e->off, false };
    const bool in_time = get_le(&r, 1) != 0;
    const uint64_t due = get_le(&r, 8);
    const uint32_t port = (uint32_t)get_le(&r, 4);
    uam_link_msg m = { .time = get_le(&r, 8) };
    m.key = get_le(&r, 8);
    m.flags = (uint32_t)get_le(&r, 4);
    m.kind = (uint32_t)get_le(&r, 4);
    m.src = (uint32_t)get_le(&r, 4);
    m.seq = (uint32_t)get_le(&r, 4);
    m.len = (uint32_t)get_le(&r, 4);
    m.data = r.p;
    if (uam_link_node_take(s->n, port, &m, due, !in_time) != UAM_OK)
        uam_log(UAM_LOG_ERROR, "record", "replay /%s: out of memory: a message is lost",
                p->head.brick.name);
    s->k++;
    s->at.n++;
    s->at.h = e->h;
    return true;
}

static void feed_arm(rep_stream *s)
{
    uam_clock *c = uam_machine_clock(s->mm->m);
    if (s->k < s->count && s->soon[s->k] != UINT64_MAX)
        uam_clock_arm(c, &s->feed, s->soon[s->k]);
    else
        uam_clock_cancel(c, &s->feed);
}

/* The tick a message is due at, before the node's delivery of that tick: it and those that
 * arrived before it are in the queue then. */
static void feed_fire(void *ctx)
{
    rep_stream *s = ctx;
    uam_clock *c = uam_machine_clock(s->mm->m);
    const uint64_t now = uam_sched_due_now(uam_clock_sched(c), uam_clock_now(c));
    while (s->k < s->count && s->soon[s->k] <= now)
        if (!feed_one(s))
            return;   /* a line event of an earlier tick, not entered yet: it goes on (below) */
    feed_arm(s);
}

/* Line event e of node s enters: what arrived before it is in first. */
static void line_enters(rep_stream *s, const rep_entry *e)
{
    const uam_replayer *p = s->mm->p;
    while (s->k < s->count && &p->e[s->ne[s->k]] != e && feed_one(s))
        ;
    s->k++;
    s->at.n++;
    s->at.h = e->h;
    feed_arm(s);
    uam_link_node_line(s->n, (uam_link_event)p->data[e->off]);
}

/* Whether node s's next entry, a message, had arrived in a machine saved at `now`. */
static bool had_by(const uam_replayer *p, const rep_stream *s, uint64_t now)
{
    const rep_entry *e = &p->e[s->ne[s->k]];
    if (is_line(e) || e->time > now)
        return false;
    rd r = { p->data + e->off, e->len, e->off, false };
    get_le(&r, 1);
    return get_le(&r, 8) > e->time;
}

/* Machine m is about to be saved. A recording notes when (uam_link_gate.saved). A replay's nodes
 * take in what had arrived by now, as the recording's had, and at the log's end all of it; what
 * was due at its very arrival is not among it: the feed's (one not in yet came after). */
void uam_record_saving_(uam_machine *m)
{
    struct uam_record_brick *rb = m->world->rec;
    if (!rb->replay) {
        uam_recorder *r = (uam_recorder *)(void *)rb;
        for (uint32_t i = 0; i < r->n_nd; i++)
            if (r->nd[i]->src.m == m)
                r->nd[i]->gate.saved = uam_clock_now(uam_machine_clock(m));
        return;
    }
    if (!rb->begun || rb->ended)
        return;
    uam_replayer *p = (uam_replayer *)(void *)rb;
    const unsigned mi = machine_index(m->world, m);
    if (mi >= p->nm || p->rm[mi].m != m || p->rm[mi].diverged)
        return;
    const uint64_t now = uam_clock_now(uam_machine_clock(m));
    for (uint32_t i = 0; i < p->ns; i++) {
        rep_stream *s = &p->s[i];
        if (!is_node(s) || s->mm != &p->rm[mi])
            continue;
        const uint64_t k = s->k;
        while (s->k < s->count && (now >= p->ms[mi].now || had_by(p, s, now)) && feed_one(s))
            ;
        if (s->k != k)
            feed_arm(s);
    }
}

/* How many entries of machine mm are in; *of: of how many. */
static uint64_t mach_entered(const rep_mach *mm, uint64_t *of)
{
    const uam_replayer *p = mm->p;
    uint64_t n = mm->next;
    *of = mm->ne;
    for (uint32_t i = 0; i < p->ns; i++) {
        const rep_stream *s = &p->s[i];
        if (!is_node(s) || s->mm != mm)
            continue;
        for (uint64_t j = 0; j < s->count; j++) {
            const bool message = !is_line(&p->e[s->ne[j]]);   /* (line events: mm->e's) */
            *of += message;
            n += message && j < s->k;
        }
    }
    return n;
}

/* How far the hub of the log's node s granted time: to the log's end, or to its loss, whose
 * event entered a tick after it. A hub that keeps no time grants nothing. */
static uint64_t granted_until(const uam_replayer *p, const rep_stream *s)
{
    if (s->sync == UAM_LINK_FREE)
        return 0;
    for (uint64_t j = 0; j < s->count; j++) {
        const rep_entry *e = &p->e[s->ne[j]];
        if (is_line(e) && p->data[e->off] == UAM_LINK_EV_DOWN)
            return e->time - 1;
    }
    return p->ms[s->machine].now;
}

/* The nodes of mm stand at the first k entries their places say, and go on from there. */
static void nodes_stand(rep_mach *mm)
{
    uam_replayer *p = mm->p;
    mm->m->run.hub_until = 0;
    for (uint32_t i = 0; i < p->ns; i++) {
        rep_stream *s = &p->s[i];
        if (!is_node(s) || s->mm != mm)
            continue;
        s->k = s->at.n - s->start.n;
        bool lost = false;
        for (uint64_t j = 0; j < s->k; j++) {
            const rep_entry *e = &p->e[s->ne[j]];
            lost |= is_line(e) && p->data[e->off] == UAM_LINK_EV_DOWN;
        }
        uam_link_node_set_line(s->n, !lost);
        (void)uam_link_node_take_rewound(s->n);   /* the log has it, where one was */
        const uint64_t until = granted_until(p, s);
        if (until > mm->m->run.hub_until)
            mm->m->run.hub_until = until;
        feed_arm(s);
    }
}

static void rep_arm(rep_mach *mm)
{
    if (mm->next < mm->ne) {
        uam_clock_arm(uam_machine_clock(mm->m), &mm->t, mm->p->e[mm->e[mm->next]].time);
        return;
    }
    const log_machine *lm = &mm->p->ms[machine_index(mm->p->head.w, mm->m)];
    if (mm->pnext < lm->npend)
        uam_clock_arm(uam_machine_clock(mm->m), &mm->pt, lm->pend[mm->pnext]);
}

/* A pending time of the log reached: nothing to enter (the recording's entry was armed
 * there and never entered: closed before it, or stopped); the next. */
static void rep_pend_fire(void *ctx)
{
    rep_mach *mm = ctx;
    mm->pnext++;
    rep_arm(mm);
}

/* Take machine mm's gates off and stop entering on it: its replay has ended where it is. */
static void rep_release(rep_mach *mm)
{
    uam_replayer *p = mm->p;
    for (uint32_t i = 0; i < p->ns; i++)
        if (p->s[i].b && p->s[i].b->gate == &p->s[i].gate && p->s[i].b->taker
            && p->s[i].b->taker->machine == mm->m)
            p->s[i].b->gate = NULL;
    for (uint32_t i = 0; i < p->ns; i++)
        if (p->s[i].mm == mm)
            uam_clock_cancel(uam_machine_clock(mm->m), &p->s[i].feed);
    mm->m->run.hub_until = 0;
    mm->m->run.sleep_to = 0;
    uam_clock_cancel(uam_machine_clock(mm->m), &mm->t);
    uam_clock_cancel(uam_machine_clock(mm->m), &mm->pt);
}

/* Machine mm's streams taken again (a restore brought it back into the log). */
static void rep_take(rep_mach *mm)
{
    uam_replayer *p = mm->p;
    for (uint32_t i = 0; i < p->ns; i++)
        if (p->s[i].b && p->s[i].b->taker && p->s[i].b->taker->machine == mm->m)
            p->s[i].b->gate = &p->s[i].gate;
}

static void diverge(rep_mach *mm, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void diverge(rep_mach *mm, const char *fmt, ...)
{
    if (mm->diverged)
        return;
    mm->diverged = true;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(mm->why, sizeof(mm->why), fmt, ap);
    va_end(ap);
    rep_release(mm);
    uint64_t of;
    const uint64_t in = mach_entered(mm, &of);
    uam_log(UAM_LOG_WARN, "record", "replay /%s: diverged at machine %s's time %llu: %s; the "
            "replay ends there (%llu of its %llu entries entered)", mm->p->head.brick.name,
            mm->m->name, (unsigned long long)uam_clock_now(uam_machine_clock(mm->m)), mm->why,
            (unsigned long long)in, (unsigned long long)of);
}

/* The occupant or medium a change entry names (0: out). */
static uint32_t change_index(const uam_replayer *p, const rep_entry *e)
{
    rd r = { p->data + e->off, e->len, e->off, false };
    return (uint32_t)get_le(&r, 4);
}

/* A world of one machine whose log ends in the tick of its last entry: the recording stopped as
 * that entered (a lost hub's handler asked for it), which a time limit at that tick comes before.
 * The replay's limit is a tick later, and it stops as the entry enters. Not where every hart
 * waited (`waits`, rec_close): that limit is a tick later as it is, and ends the same way. */
static bool ends_entering(const rep_mach *mm)
{
    const uam_replayer *p = mm->p;
    return p->nm == 1 && !p->ms[0].waits && mm->ne
           && p->e[mm->e[mm->ne - 1]].time == p->end_time && p->end_time < UINT64_MAX - 1;
}

/* The log's end as mm's time limit, from where the replay stands. Harts asleep with nothing
 * armed go on to it: a recording run until a wait passed (uam/wait.h) went on so. */
static void rep_limit(rep_mach *mm)
{
    uam_replayer *p = mm->p;
    if (p->nm != 1)
        return;
    const uint64_t lim = uam_machine_max_time(mm->m);
    const bool more = (p->ms[0].waits && p->end_time < UINT64_MAX - 1)
                      || (ends_entering(mm) && mm->next < mm->ne);
    const uint64_t end = p->end_time + more;
    mm->m->run.sleep_to = p->end_time;
    if (!lim || end < lim || lim == p->limit) {
        uam_machine_set_max_time(mm->m, end);
        p->limit = end;
    }
}

static void rep_enter(rep_mach *mm);

static void rep_fire(void *ctx)
{
    rep_mach *mm = ctx;
    rep_enter(mm);
    if (!mm->diverged && mm->next == mm->ne && ends_entering(mm))
        uam_machine_stop(mm->m, 0);
}

static void rep_enter(rep_mach *mm)
{
    uam_replayer *p = mm->p;
    const rep_entry *e = &p->e[mm->e[mm->next]];
    rep_stream *s = &p->s[e->stream];
    size_t got = e->len;
    if (is_node(s)) {
        mm->next++;
        rep_arm(mm);
        line_enters(s, e);
        return;
    }
    if (s->chg) {
        s->chg->ops->make(s->chg, change_index(p, e));
    } else {
        s->gate.entering = true;
        got = uam_stream_input(s->b, e->time, p->data + e->off, e->len);
        s->gate.entering = false;
    }
    mm->next++;
    s->at.n++;
    s->at.h = e->h;
    if (s->cls != UAM_BACKEND_NETDEV && got != e->len) {
        diverge(mm, "the stream /%s took %zu of the entry's %u bytes", s->name, got,
                (unsigned)e->len);
        return;
    }
    rep_arm(mm);
}

/* Where machine mm stands in the log, from its sources' places (`at`): its next entry in
 * *next. NULL, or why the places are not a point of this log. *start: every source at the
 * log's start. */
static const char *rep_locate(uam_replayer *p, const rep_mach *mm, uint64_t *next, bool *start,
                              char *buf, size_t n)
{
    const unsigned mi = machine_index(p->head.w, mm->m);
    uint64_t *k = calloc(p->ns ? p->ns : 1, sizeof(*k)), *c = calloc(p->ns ? p->ns : 1,
                                                                       sizeof(*c));
    const char *why = NULL;
    char a[UAM_NAME_MAX + 24];
    if (!k || !c) {
        free(k);
        free(c);
        return "out of memory";
    }
    for (uint32_t i = 0; i < p->ns && !why; i++) {
        const rep_stream *s = &p->s[i];
        if (s->machine != mi)
            continue;
        if (s->at.n < s->start.n || s->at.n - s->start.n > s->count) {
            snprintf(buf, n, "%s has entered %llu entries, the log takes it from %llu to %llu",
                     source_text(a, sizeof(a), s->cls, s->name), (unsigned long long)s->at.n,
                     (unsigned long long)s->start.n,
                     (unsigned long long)(s->start.n + s->count));
            why = buf;
        } else {
            k[i] = s->at.n - s->start.n;
            if (k[i])
                *start = false;
            if (is_node(s) ? s->at.h != (k[i] ? p->e[s->ne[k[i] - 1]].h : s->start.h)
                           : !k[i] && s->at.h != s->start.h) {
                snprintf(buf, n, "%s's entries so far are not the log's",
                         source_text(a, sizeof(a), s->cls, s->name));
                why = buf;
            }
            if (is_node(s)) {   /* of its entries the line events are among the machine's */
                uint64_t lines = 0;
                for (uint64_t j = 0; j < k[i]; j++)
                    lines += is_line(&p->e[s->ne[j]]);
                k[i] = lines;
            }
        }
    }
    uint64_t j = 0;
    for (; !why && j < mm->ne; j++) {
        const rep_entry *e = &p->e[mm->e[j]];
        if (c[e->stream] == k[e->stream])
            break;
        if (++c[e->stream] == k[e->stream] && !is_node(&p->s[e->stream])
            && e->h != p->s[e->stream].at.h) {
            snprintf(buf, n, "%s's entries so far are not the log's",
                     source_text(a, sizeof(a), p->s[e->stream].cls, p->s[e->stream].name));
            why = buf;
        }
    }
    for (uint32_t i = 0; i < p->ns && !why; i++)
        if (p->s[i].machine == mi && c[i] != k[i]) {
            snprintf(buf, n, "the sources of machine %s stand at no one point of the log",
                     mm->m->name);
            why = buf;
        }
    free(k);
    free(c);
    *next = j;
    return why;
}

/* The log's slot or drive s on machine m, found; the changes the log makes of it are of what
 * it has declared, by index and name, and none asked for before waits to enter. The first
 * difference in why. */
static void find_change(const uam_replayer *p, uint32_t i, const uam_machine *m, char *why,
                        size_t n)
{
    rep_stream *s = &p->s[i];
    const char *what = class_name(s->cls);
    uam_change *c = m->changes;
    while (c && (c->ops->cls != s->cls || strcmp(c->name, s->name)))
        c = c->next;
    if (!c) {
        snprintf(why, n, "the log's %s %s is no %s of machine %s", what, s->name, what, m->name);
        return;
    }
    for (uint32_t k = 0; k < i; k++)
        if (p->s[k].chg == c) {
            snprintf(why, n, "the %s %s is twice in the log", what, s->name);
            return;
        }
    if (uam_change_asked(c, NULL, NULL)) {
        snprintf(why, n, "%s: a change from outside asked for before the replay has not entered",
                 s->name);
        return;
    }
    for (uint64_t j = 0; j < p->ne; j++) {
        const rep_entry *e = &p->e[j];
        const uint32_t k = e->stream == i ? change_index(p, e) : 0;
        if (!k)
            continue;
        const char *name = (const char *)p->data + e->off + 6;   /* (after its length) */
        const char *here = c->ops->name(c, k);
        const size_t len = e->len - 6;
        if (here && strlen(here) == len && !memcmp(here, name, len))
            continue;
        snprintf(why, n, "the %s %s's %s %u is %.*s in the log, %s in the world", what, s->name,
                 c->ops->item, (unsigned)k, len < UAM_NAME_MAX ? (int)len : UAM_NAME_MAX, name,
                 here ? here : "none");
        return;
    }
    s->chg = c;
}

/* Every slot and drive of the world is in the log, whose format 4 names them all: a drive is no
 * brick, so the brick lists do not show one more. */
static void same_changes(const uam_replayer *p, const uam_world *w, char *why, size_t n)
{
    for (unsigned i = 0; i < w->n; i++)
        for (const uam_change *c = w->machines[i]->changes; c; c = c->next) {
            bool in_log = false;
            for (uint32_t k = 0; k < p->ns && !in_log; k++)
                in_log = p->s[k].chg == c;
            if (!in_log) {
                snprintf(why, n, "the %s %s of machine %s is not in the log",
                         class_name(c->ops->cls), c->name, w->machines[i]->name);
                return;
            }
        }
}

/* ps as a person writes it: "50 us". */
static const char *latency_text(char *buf, size_t n, uint64_t ps)
{
    static const char *const unit[] = { "ps", "ns", "us", "ms", "s" };
    unsigned u = 0;
    while (u + 1 < UAM_ARRAY_LEN(unit) && ps && ps % 1000 == 0) {
        ps /= 1000;
        u++;
    }
    snprintf(buf, n, "%llu %s", (unsigned long long)ps, unit[u]);
    return buf;
}

/* Whether node n has the ports of the log's node s; else the first difference in why (NULL: not
 * asked). */
static bool same_ports(const rep_stream *s, const uam_link_node *n, char *why, size_t nw)
{
    char a[48], b[48];
    const unsigned np = uam_link_node_ports(n);
    for (uint32_t k = 0; k < s->nports && k < np; k++) {
        const log_port *lp = &s->ports[k];
        const uam_link_port *p = uam_link_node_port(n, k);
        if (strcmp(lp->name, uam_link_port_name(p)))
            snprintf(why, nw, "the link node %s's port %u is %s in the log, %s in the world",
                     s->name, (unsigned)k, lp->name, uam_link_port_name(p));
        else if (strcmp(lp->bus, uam_link_port_bus(p)))
            snprintf(why, nw, "the link node %s's port %s is on the bus %s in the log, %s in the "
                     "world", s->name, lp->name, lp->bus, uam_link_port_bus(p));
        else if (lp->latency != uam_link_port_latency(p))
            snprintf(why, nw, "the link node %s's port %s has latency %s in the log, %s in the "
                     "world", s->name, lp->name, latency_text(a, sizeof(a), lp->latency),
                     latency_text(b, sizeof(b), uam_link_port_latency(p)));
        else
            continue;
        return false;
    }
    if (s->nports != np)
        snprintf(why, nw, "the link node %s has %u ports in the log, %u in the world", s->name,
                 (unsigned)s->nports, np);
    return s->nports == np;
}

/* The log's link node s, in the world: bound to its machine m under its name, as the log has it,
 * and connected to this replay. */
static void find_node(const rep_stream *s, const uam_machine *m, char *why, size_t n)
{
    uam_link_node *ln = NULL;
    for (unsigned k = 0; (ln = uam_machine_bound_node(m, k)); k++)
        if (!strcmp(uam_machine_bound_name(m, ln), s->name))
            break;
    if (!ln)
        snprintf(why, n, "the log's link node %s is no node of machine %s", s->name, m->name);
    else if (!same_ports(s, ln, why, n))
        return;
    else if (uam_link_node_tick_hz(ln) != s->tick_hz)
        snprintf(why, n, "the link node %s has %llu ticks a second in the log, %llu in the world",
                 s->name, (unsigned long long)s->tick_hz,
                 (unsigned long long)uam_link_node_tick_hz(ln));
    else if (s->n != ln || uam_link_node_transport(ln, NULL) != &rep_transport)
        snprintf(why, n, "the link node %s is not connected to the replay (uam_replayer_connect)",
                 s->name);
}

/* What a hub outside the process sends is in the log: every node on one is refused, but one of a
 * log made before nodes were recorded, whose streams have it (their hub keeps no time). */
static void same_nodes(const uam_replayer *p, const uam_world *w, char *why, size_t n)
{
    for (unsigned i = 0; i < w->n; i++) {
        const uam_machine *m = w->machines[i];
        const uam_link_node *ln;
        for (unsigned k = 0; (ln = uam_machine_bound_node(m, k)); k++) {
            if (!uam_link_node_outside(ln))
                continue;
            bool known = uam_link_node_sync(ln) == UAM_LINK_FREE;
            for (unsigned j = 0; j < uam_link_node_ports(ln) && known; j++) {
                known = false;
                for (uint32_t s = 0; s < p->ns && !known; s++)
                    known = p->s[s].b
                            && uam_link_port_feeds(uam_link_node_port(ln, j), p->s[s].b);
            }
            if (!known) {
                snprintf(why, n, "the link node %s of machine %s, on a hub, is not in the log",
                         uam_machine_bound_name(m, ln), m->name);
                return;
            }
        }
    }
}

uam_status uam_replayer_connect(uam_replayer *p, uam_link_node *n)
{
    if (!p || !n || p->head.begun)
        return UAM_ERR_INVALID;
    const char *name = uam_link_node_name(n);
    const size_t len = strlen(name);
    char why[256];
    uam_status st = UAM_ERR_REJECTED;
    for (uint32_t i = 0; i < p->ns; i++) {
        rep_stream *s = &p->s[i];
        /* (its name, or "NAME#2" of a machine with several of the name) */
        if (!is_node(s) || strncmp(s->name, name, len)
            || (s->name[len] && s->name[len] != '#'))
            continue;
        st = UAM_ERR_INVALID;
        if (s->n || !same_ports(s, n, why, sizeof(why)))
            continue;
        s->n = n;
        uam_link_node_set_sync(n, (uam_link_sync)s->sync, s->unit);
        uam_link_node_set_transport(n, &rep_transport, NULL);
        return UAM_OK;
    }
    return st;
}

uam_status uam_replayer_begin(uam_replayer *p, uam_record_start start, char *why, size_t n)
{
    char local[300];
    if (!why || !n) {
        why = local;
        n = sizeof(local);
    }
    why[0] = 0;
    if (!p)
        return UAM_ERR_INVALID;
    uam_world *w = p->head.w;
    char a[600];
    if (p->head.begun)
        snprintf(why, n, "begun already");
    else if (w->phase != UAM_SEAL_FIXED)
        snprintf(why, n, "the world is not sealed");
    else if (refused(w, true, a, sizeof(a)) || refused_store(w, a, sizeof(a)))
        snprintf(why, n, "%s", a);
    else if (p->nm != w->n)
        snprintf(why, n, "the log is of %u machines, the world has %u", (unsigned)p->nm, w->n);
    for (uint32_t i = 0; !why[0] && i < p->nm; i++) {
        const uam_machine *m = w->machines[i];
        if (p->nm > 1 && strcmp(p->ms[i].name, m->name))
            snprintf(why, n, "machine %u is %s in the log, %s in the world", (unsigned)i,
                     p->ms[i].name, m->name);
        else
            same_bricks(&p->ms[i], m, why, n);
    }
    for (uint32_t i = 0; !why[0] && i < p->ns; i++) {
        rep_stream *s = &p->s[i];
        if (s->cls == SRC_SLOT || s->cls == SRC_DRIVE) {
            find_change(p, i, w->machines[s->machine], why, n);
            continue;
        }
        if (is_node(s)) {
            find_node(s, w->machines[s->machine], why, n);
            continue;
        }
        char path[UAM_NAME_MAX + 2];
        snprintf(path, sizeof(path), "/%s", s->name);
        uam_backend *be = uam_brick_backend(uam_world_find(w, path));
        const uam_backend_ops *ops = be ? (const uam_backend_ops *)(const void *)be->brick.type
                                        : NULL;
        if (!be)
            snprintf(why, n, "the log's %s /%s is not in the world", class_name(s->cls), s->name);
        else if (be->cls != s->cls)
            snprintf(why, n, "/%s is a %s in the log, a %s in the world", s->name,
                     class_name(s->cls), class_name((uint8_t)be->cls));
        else if (!be->taker || be->taker->machine != w->machines[s->machine])
            snprintf(why, n, "/%s is taken by a device of machine %s in the log, not in the "
                     "world", s->name, p->ms[s->machine].name);
        else if (ops->digest)
            snprintf(why, n, "/%s is recorded in the log, scripted in the world", s->name);
        else
            s->b = be;
        for (uint32_t k = 0; !why[0] && k < i; k++)
            if (p->s[k].b == be)
                snprintf(why, n, "/%s is twice in the log", s->name);
    }
    if (!why[0] && p->format >= 4)
        same_changes(p, w, why, n);
    for (uam_brick *b = w->own; !why[0] && b; b = b->next) {
        const uam_input *in = uam_brick_input(b);
        const uint8_t *data;
        uint64_t due;
        bool waits;
        if (in && uam_input_tool_kept_(in, &data, &due, &waits))
            snprintf(why, n, "/%s: what a tool entered before the replay has not come in", b->name);
    }
    if (!why[0])
        same_nodes(p, w, why, n);
    for (uint32_t i = 0; !why[0] && i < p->nscripts; i++) {
        const log_script *sc = &p->scripts[i];
        char path[UAM_NAME_MAX + 2];
        snprintf(path, sizeof(path), "/%s", sc->name);
        const uam_backend *be = uam_brick_backend(uam_world_find(w, path));
        const uam_backend_ops *ops = be ? (const uam_backend_ops *)(const void *)be->brick.type
                                        : NULL;
        if (!ops || !ops->digest)
            snprintf(why, n, "the log's scripted stream /%s (%s) is not scripted in the world",
                     sc->name, *sc->spec ? sc->spec : "spec not named");
        else if (ops->digest(be) != sc->digest)
            snprintf(why, n, "the scripted stream /%s differs from the log's (%s): digest "
                     "0x%016llx, the log's 0x%016llx", sc->name,
                     *sc->spec ? sc->spec : "spec not named",
                     (unsigned long long)ops->digest(be), (unsigned long long)sc->digest);
    }
    /* The stores the devices took: the log's, one for one by name. */
    if (!why[0] && p->format < 4) {
        uam_log(UAM_LOG_INFO, "record", "replay /%s: the log (format %u) names no store: no "
                "disk image is compared", p->head.brick.name, (unsigned)p->format);
    } else if (!why[0]) {
        same_stores(p, why, n);
    }
    /* The media digests to compare (uam_replayer_compare_media): the log's digest sinks and
     * the world's, one for one by name and class. */
    if (!why[0] && p->cmp_media) {
        if (p->format < 3)
            snprintf(why, n, "media digests: the log (format %u) holds none (a log of format 3 "
                     "on does, of a recording with a digest sink)", (unsigned)p->format);
        else if (!p->nmedia)
            snprintf(why, n, "media digests: the log holds none (the recording had no digest "
                     "sink: --video digest, --audio digest)");
    }
    for (uint32_t i = 0; !why[0] && p->cmp_media && i < p->nmedia; i++) {
        const log_media *lm = &p->media[i];
        char path[UAM_NAME_MAX + 2];
        snprintf(path, sizeof(path), "/%s", lm->name);
        uam_brick *b = uam_world_find(w, path);
        const uam_backend *be = uam_brick_backend(b);
        uint64_t c[3];
        if (!be || be->cls != lm->cls || !media_chain(b, c))
            snprintf(why, n, "media digests: the log holds the digest of the %s /%s; this run "
                     "has no digest sink /%s of that class", media_name(lm->cls), lm->name,
                     lm->name);
    }
    for (uam_brick *b = w->own; !why[0] && p->cmp_media && b; b = b->next) {
        uint64_t c[3];
        if (!media_chain(b, c))
            continue;
        bool in_log = false;
        for (uint32_t i = 0; i < p->nmedia && !in_log; i++)
            in_log = !strcmp(p->media[i].name, b->name);
        if (!in_log)
            snprintf(why, n, "media digests: this run's digest sink /%s (%s) has no digest in "
                     "the log", b->name, media_name((uint8_t)uam_brick_backend(b)->cls));
    }
    /* Each machine's entries; where the world stands in the log (the sources' places, which
     * a snapshot restored before begin set). */
    if (!why[0] && !(p->rm = calloc(p->nm, sizeof(*p->rm))))
        snprintf(why, n, "out of memory");
    for (uint32_t i = 0; !why[0] && i < p->nm; i++) {
        rep_mach *mm = &p->rm[i];
        mm->p = p;
        mm->m = w->machines[i];
        for (uint64_t j = 0; j < p->ne; j++)
            mm->ne += p->s[p->e[j].stream].machine == i;   /* (as many at most) */
        if (!(mm->e = calloc(mm->ne ? mm->ne : 1, sizeof(*mm->e)))) {
            snprintf(why, n, "out of memory");
            break;
        }
        mm->ne = 0;
        for (uint64_t j = 0; j < p->ne; j++) {
            const rep_stream *s = &p->s[p->e[j].stream];
            if (s->machine == i && !(is_node(s) && !is_line(&p->e[j])))
                mm->e[mm->ne++] = j;   /* a link node's messages go another way (feed_one) */
        }
    }
    for (uint32_t i = 0; !why[0] && i < p->ns; i++) {
        rep_stream *s = &p->s[i];
        if (!is_node(s))
            continue;
        s->mm = &p->rm[s->machine];
        free(s->ne);     /* (of a begin refused) */
        free(s->soon);
        s->ne = calloc((size_t)s->count + 1, sizeof(*s->ne));
        s->soon = calloc((size_t)s->count + 1, sizeof(*s->soon));
        if (!s->ne || !s->soon) {
            snprintf(why, n, "out of memory");
            break;
        }
        uint64_t k = 0, soon = UINT64_MAX;
        for (uint64_t j = 0; j < p->ne; j++)
            if (p->e[j].stream == i)
                s->ne[k++] = j;
        s->soon[k] = soon;
        while (k--) {
            const rep_entry *e = &p->e[s->ne[k]];
            rd r = { p->data + e->off, e->len, e->off, false };
            get_le(&r, 1);
            const uint64_t due = is_line(e) ? UINT64_MAX : get_le(&r, 8);
            s->soon[k] = soon = due < soon ? due : soon;
        }
        uam_timer_init(&s->feed, feed_fire, s);
        s->feed.host = true;
        s->feed.order = UAM_TIMER_ORDER_FEED;
    }
    bool at_start = true;
    for (uint32_t i = 0; !why[0] && i < p->nm; i++) {
        const char *bad = rep_locate(p, &p->rm[i], &p->rm[i].next, &at_start, a, sizeof(a));
        if (bad)
            snprintf(why, n, "the world stands at a place not in this log (a snapshot of "
                     "another run): %s", bad);
    }
    if (!why[0] && at_start && p->start != (uint8_t)start)
        snprintf(why, n, "the log's run began from %s, this one from %s",
                 p->start == UAM_RECORD_RESTORED ? "a restored snapshot" : "power-on",
                 start == UAM_RECORD_RESTORED ? "a restored snapshot" : "power-on");
    /* Last: a script that differs changes the state too, and is named above. A world in
     * the middle of the log (a snapshot taken while recording or replaying) is placed by
     * its sources' places; its state is the closing digests'. */
    uint64_t digest = 0;
    if (!why[0] && at_start && p->has_start && world_digest(w, &digest, NULL)
        && digest != p->start_digest)
        snprintf(why, n, "the world's state differs from the log's start (digest 0x%016llx, "
                 "the log's 0x%016llx: another image, %s, or options that change the machine)",
                 (unsigned long long)digest, (unsigned long long)p->start_digest,
                 start == UAM_RECORD_RESTORED ? "another snapshot" : "another reset entry");
    for (uint32_t i = 0; !why[0] && i < p->nm; i++) {
        const rep_mach *mm = &p->rm[i];
        const uint64_t now = uam_clock_now(uam_machine_clock(mm->m));
        if (p->ms[i].now < now)
            snprintf(why, n, "the log ends at machine %s's time %llu, before its time now (%llu)",
                     mm->m->name, (unsigned long long)p->ms[i].now, (unsigned long long)now);
        else if (at_start && mm->next < mm->ne && p->e[mm->e[mm->next]].time <= now)
            /* (in the middle of the log the next entry may be due already: a snapshot taken
             * where it was, not yet entered, as harts in rounds enter between rounds; it is
             * entered at once, as the recording went on) */
            snprintf(why, n, "machine %s's next entry in the log is at time %llu, not after "
                     "its time now (%llu)", mm->m->name,
                     (unsigned long long)p->e[mm->e[mm->next]].time, (unsigned long long)now);
    }
    if (why[0]) {
        for (uint32_t i = 0; i < p->ns; i++) {
            p->s[i].b = NULL;
            p->s[i].chg = NULL;
            p->s[i].mm = NULL;
        }
        for (uint32_t i = 0; p->rm && i < p->nm; i++)
            free(p->rm[i].e);
        free(p->rm);
        p->rm = NULL;
        uam_log(UAM_LOG_ERROR, "record", "replay /%s of %s refused: %s", p->head.brick.name,
                p->path, why);
        return UAM_ERR_INVALID;
    }
    for (uint32_t i = 0; i < p->ns; i++)
        if (p->s[i].b)
            p->s[i].b->gate = &p->s[i].gate;
    for (uint32_t i = 0; i < p->nm; i++) {
        rep_mach *mm = &p->rm[i];
        uam_timer_init(&mm->t, rep_fire, mm);
        mm->t.host = true;   /* the log's place is the sources' (records "replay/NAME") */
        mm->t.order = UAM_TIMER_ORDER_INPUT;
        uam_timer_init(&mm->pt, rep_pend_fire, mm);
        mm->pt.host = true;
        mm->pt.order = UAM_TIMER_ORDER_INPUT;
        nodes_stand(mm);
        rep_arm(mm);
    }
    /* A world of one machine stops at the log's end; a world of several is run to the
     * bound of the recording's last run (uam_replayer_until). */
    p->limit = 0;
    rep_limit(&p->rm[0]);
    p->head.begun = true;
    return UAM_OK;
}

void uam_replayer_result(uam_replayer *p, uam_replay_result *out)
{
    memset(out, 0, sizeof(*out));
    out->differs = -1;
    if (!p)
        return;
    uam_world *w = p->head.w;
    out->end_time = p->end_time;
    out->entries = p->ne;
    if (!p->head.begun) {
        snprintf(out->why, sizeof(out->why), "not begun");
        return;
    }
    const rep_mach *dv = NULL;
    for (uint32_t i = 0; i < p->nm; i++) {
        const rep_mach *mm = &p->rm[i];
        if (mm->diverged && !dv)
            dv = mm;
    }
    out->diverged = dv != NULL;
    out->now = uam_clock_now(uam_machine_clock(w->machines[0]));
    out->reached_end = true;
    uam_machine *short_m = NULL;
    for (unsigned i = 0; i < w->n && i < p->nm; i++) {
        if (uam_world_ahead(w, i)) {
            out->ahead = true;
            continue;
        }
        const uint64_t now = uam_clock_now(uam_machine_clock(w->machines[i]));
        if (now != p->ms[i].now && !short_m)
            short_m = w->machines[i];
        out->reached_end &= now == p->ms[i].now;
    }
    uint64_t *each = calloc(w->n ? w->n : 1, sizeof(*each)), all = 0;
    bool have = !out->ahead && each && world_digest(w, &all, each);
    for (uint32_t i = 0; i < p->nm; i++)
        have &= p->ms[i].has_digest;
    out->have_digests = have;
    for (uint32_t i = 0; i < p->nm; i++) {   /* (after the snapshot, which takes in what arrived) */
        uint64_t of;
        out->entered += mach_entered(&p->rm[i], &of);
    }
    for (uint32_t i = 0; have && i < p->nm && out->differs < 0; i++)
        if (each[i] != p->ms[i].digest)
            out->differs = (int)i;
    out->world_differs = have && p->has_world && out->differs < 0 && all != p->world_digest;
    /* The media digests (uam_replayer_compare_media), once every machine's agrees. */
    const log_media *mdiff = NULL;
    uint64_t mc[3] = { 0, 0, 0 };
    out->media_compared = p->cmp_media && have && out->reached_end && !out->diverged
                          && out->differs < 0 && !out->world_differs;
    for (uint32_t i = 0; out->media_compared && i < p->nmedia && !mdiff; i++) {
        char path[UAM_NAME_MAX + 2];
        snprintf(path, sizeof(path), "/%s", p->media[i].name);
        if (!media_chain(uam_world_find(w, path), mc) || memcmp(mc, p->media[i].c, sizeof(mc)))
            mdiff = &p->media[i];
    }
    out->media_differs = mdiff != NULL;
    if (dv)
        snprintf(out->why, sizeof(out->why), "%s", dv->why);
    else if (!out->reached_end) {
        const unsigned si = machine_index(w, short_m);
        const uint64_t now = uam_clock_now(uam_machine_clock(short_m));
        snprintf(out->why, sizeof(out->why), "machine %s stands at time %llu, %s the log's end "
                 "at %llu", short_m->name, (unsigned long long)now,
                 now < p->ms[si].now ? "short of" : "past", (unsigned long long)p->ms[si].now);
    } else if (out->entered != out->entries)
        snprintf(out->why, sizeof(out->why), "%llu of the log's %llu entries entered",
                 (unsigned long long)out->entered, (unsigned long long)out->entries);
    else if (out->ahead)
        snprintf(out->why, sizeof(out->why), "no digests compared: the run ended at a machine's "
                 "stop with machines ahead of it, where host timing left them (on threads, "
                 "REDESIGN 22.6); bound the run in world time for digests");
    else if (out->differs >= 0)
        snprintf(out->why, sizeof(out->why), "machine %s's state digest 0x%016llx differs from "
                 "the log's 0x%016llx", w->machines[out->differs]->name,
                 (unsigned long long)each[out->differs],
                 (unsigned long long)p->ms[out->differs].digest);
    else if (out->world_differs)
        snprintf(out->why, sizeof(out->why), "the world's state digest 0x%016llx differs from "
                 "the log's 0x%016llx (the machines' agree: the world's turns differ)",
                 (unsigned long long)all, (unsigned long long)p->world_digest);
    else if (mdiff)
        snprintf(out->why, sizeof(out->why), "the %s /%s's digest 0x%016llx (%llu %s) differs "
                 "from the log's 0x%016llx (%llu) (every machine's state digest agrees)",
                 media_name(mdiff->cls), mdiff->name, (unsigned long long)mc[2],
                 (unsigned long long)mc[0], mdiff->cls == UAM_BACKEND_VIDEO ? "frames" : "chunks",
                 (unsigned long long)mdiff->c[2], (unsigned long long)mdiff->c[0]);
    free(each);
    out->agree = !out->why[0];
}

static void replayer_free(uam_replayer *p)
{
    for (uint32_t i = 0; p->media && i < p->nmedia; i++)
        free(p->media[i].name);
    free(p->media);
    for (uint32_t i = 0; p->rm && i < p->nm; i++) {
        rep_release(&p->rm[i]);
        free(p->rm[i].e);
    }
    free(p->rm);
    for (uint32_t i = 0; p->ms && i < p->nm; i++) {
        for (uint32_t k = 0; p->ms[i].b && k < p->ms[i].nb + p->ms[i].na; k++) {
            free(p->ms[i].b[k].type);
            free(p->ms[i].b[k].name);
        }
        free(p->ms[i].b);
        free(p->ms[i].name);
        free(p->ms[i].pend);
    }
    for (uint32_t i = 0; p->s && i < p->ns; i++) {
        for (uint32_t k = 0; k < p->s[i].nports; k++) {
            free(p->s[i].ports[k].name);
            free(p->s[i].ports[k].bus);
        }
        free(p->s[i].ports);
        free(p->s[i].ne);
        free(p->s[i].soon);
        free(p->s[i].name);
    }
    for (uint32_t i = 0; p->scripts && i < p->nscripts; i++) {
        free(p->scripts[i].name);
        free(p->scripts[i].spec);
    }
    for (uint32_t i = 0; p->stores && i <= p->nstores; i++)
        free(p->stores[i].name);   /* (one more than read whole: the array has a spare) */
    free(p->stores);
    free(p->ms);
    free(p->s);
    free(p->scripts);
    free(p->e);
    free(p->data);
    free(p->version);
    free(p->path);
}

/* ---- the world, snapshots and the tools --------------------------------------------- */

void uam_world_records_free(uam_world *w)
{
    struct uam_record_brick *rb = w->rec;
    if (!rb)
        return;
    if (rb->replay)
        replayer_free((uam_replayer *)(void *)rb);
    else
        recorder_free((uam_recorder *)(void *)rb);
    uam_world_own_remove(w, &rb->brick);
    w->rec = NULL;
    free((char *)rb->brick.name);
    free(rb);
}

/* Whether the world's recorder records, or its replayer replays, now (some machine of it
 * not diverged). */
static bool active(const struct uam_record_brick *rb)
{
    if (!rb || !rb->begun || rb->ended)
        return false;
    if (!rb->replay)
        return true;
    const uam_replayer *p = (const uam_replayer *)(const void *)rb;
    for (uint32_t i = 0; i < p->nm; i++)
        if (!p->rm[i].diverged)
            return true;
    return false;
}

bool uam_record_replays_(const uam_backend *b)
{
    const struct uam_record_brick *rb = b->world ? b->world->rec : NULL;
    if (!rb || !rb->replay || rb->ended)
        return false;
    const uam_replayer *p = (const uam_replayer *)(const void *)rb;
    for (uint32_t i = 0; i < p->ns; i++)
        if (is_stream(&p->s[i]) && !strcmp(p->s[i].name, b->brick.name))
            return !rb->begun || p->s[i].b->gate == &p->s[i].gate;
    return false;
}

bool uam_record_takes_(const uam_world *w, const uam_machine *m)
{
    const struct uam_record_brick *rb = w->rec;
    if (!rb || !rb->begun || rb->ended)
        return false;
    if (!rb->replay) {
        const uam_recorder *r = (const uam_recorder *)(const void *)rb;
        for (uint32_t i = 0; i < r->n_src; i++)
            if (r->src[i]->m == m)
                return true;
        return false;
    }
    const uam_replayer *p = (const uam_replayer *)(const void *)rb;
    for (uint32_t i = 0; i < p->ns; i++)
        if (p->s[i].machine < w->n && w->machines[p->s[i].machine] == m)
            return true;
    return false;
}

/* Machine m's sources' places, the records "replay/NAME" (those that entered anything):
 * the same from a recorder and from a replayer at the same point of a run. */
void uam_record_save_(const uam_machine *m, uam_state_writer *w)
{
    /* The streams', then the slots', the drives' and the link nodes' (the order they were taken in is no part
     * of the state: a restore before the recorder's streams are watched takes the others
     * first). */
    static const uint8_t rank[] = { 0, SRC_SLOT, SRC_DRIVE, SRC_NODE };   /* 0: every stream */
    const struct uam_record_brick *rb = m->world->rec;
    const unsigned mi = machine_index(m->world, m);
    for (unsigned k = 0; k < UAM_ARRAY_LEN(rank); k++) {
        if (!rb->replay) {
            const uam_recorder *r = (const uam_recorder *)(const void *)rb;
            for (uint32_t i = 0; i < r->n_src; i++)
                if (r->src[i]->m == m
                    && (r->src[i]->cls < SRC_SLOT ? 0 : r->src[i]->cls) == rank[k])
                    save_place(w, r->src[i]->cls, r->src[i]->name, &r->src[i]->at);
            continue;
        }
        const uam_replayer *p = (const uam_replayer *)(const void *)rb;
        for (uint32_t i = 0; i < p->ns; i++) {
            const rep_stream *s = &p->s[i];
            if ((is_stream(s) ? 0 : s->cls) == rank[k] && s->machine == mi
                && mi < m->world->n && m->world->machines[mi] == m)
                save_place(w, s->cls, s->name, &s->at);
        }
    }
}

/* A restore of machine m begins: its sources' restored places are none until read. */
void uam_record_restore_begin_(uam_machine *m)
{
    struct uam_record_brick *rb = m->world->rec;
    if (!rb->replay) {
        uam_recorder *r = (uam_recorder *)(void *)rb;
        if (!take_changes(r))   /* (their places are read next) */
            uam_log(UAM_LOG_ERROR, "record", "recorder /%s: out of memory: the places of the "
                    "slots and drives are not kept", rb->brick.name);
        for (uint32_t i = 0; i < r->n_src; i++)
            if (r->src[i]->m == m)
                r->src[i]->got = (place){ 0, 0 };
        for (uint32_t i = 0; i < r->n_held; i++)
            if (r->held[i].m == m)
                r->held[i].got = (place){ 0, 0 };
        return;
    }
    uam_replayer *p = (uam_replayer *)(void *)rb;
    const unsigned mi = machine_index(m->world, m);
    for (uint32_t i = 0; i < p->ns; i++)
        if (p->s[i].machine == mi)
            p->s[i].got = (place){ 0, 0 };
}

/* The record "replay/NAME" restored into machine m (a stream the world's recorder or
 * replayer does not take is passed over: a run of the snapshot without it). */
void uam_record_place_(uam_machine *m, const char *name, uam_state_reader *r)
{
    const place got = { uam_state_get_u64(r), uam_state_get_u64(r) };
    char pn[UAM_NAME_MAX + 8];
    struct uam_record_brick *rb = m->world->rec;
    if (!rb)
        return;
    if (!rb->replay) {
        uam_recorder *rc = (uam_recorder *)(void *)rb;
        for (uint32_t i = 0; i < rc->n_src; i++) {
            rec_source *s = rc->src[i];
            if (s->m == m && !strcmp(place_name(pn, sizeof(pn), s->cls, s->name), name)) {
                s->got = got;
                return;
            }
        }
        /* not watched (yet): held for uam_recorder_watch */
        for (uint32_t i = 0; i < rc->n_held; i++)
            if (rc->held[i].m == m && !strcmp(rc->held[i].name, name)) {
                rc->held[i].got = got;
                return;
            }
        rec_held *v = realloc(rc->held, sizeof(*v) * (rc->n_held + 1));
        char *nm = v ? strdup(name) : NULL;
        if (v)
            rc->held = v;
        if (!nm) {
            uam_log(UAM_LOG_ERROR, "record", "recorder /%s: out of memory: the place of /%s "
                    "is not kept", rb->brick.name, name);
            return;
        }
        rc->held[rc->n_held++] = (rec_held){ m, nm, { 0, 0 }, got };
        return;
    }
    uam_replayer *p = (uam_replayer *)(void *)rb;
    const unsigned mi = machine_index(m->world, m);
    for (uint32_t i = 0; i < p->ns; i++)
        if (p->s[i].machine == mi
            && !strcmp(place_name(pn, sizeof(pn), p->s[i].cls, p->s[i].name), name))
            p->s[i].got = got;
}

/* Machine m was restored: its sources stand at the places restored. A recorder drops what
 * it kept (its timers were cancelled with the machine's). A replay begun goes on from where
 * the places put the machine in the log (a snapshot of another run ends it as diverged). */
void uam_record_restored_(uam_machine *m)
{
    struct uam_record_brick *rb = m->world->rec;
    if (!rb->replay) {
        uam_recorder *r = (uam_recorder *)(void *)rb;
        for (uint32_t i = 0; i < r->n; i++) {
            rec_stream *s = r->s[i];
            if (s->src.m != m)
                continue;
            s->len = 0;
            s->gate.kept = 0;
        }
        for (uint32_t i = 0; i < r->n_nd; i++)
            if (r->nd[i]->src.m == m)
                r->nd[i]->n_ev = 0;
        for (uint32_t i = 0; i < r->n_src; i++)
            if (r->src[i]->m == m)
                r->src[i]->at = r->src[i]->got;
        for (uint32_t i = 0; i < r->n_held; i++)
            if (r->held[i].m == m)
                r->held[i].at = r->held[i].got;
        return;
    }
    uam_replayer *p = (uam_replayer *)(void *)rb;
    const unsigned mi = machine_index(m->world, m);
    for (uint32_t i = 0; i < p->ns; i++)
        if (p->s[i].machine == mi)
            p->s[i].at = p->s[i].got;
    if (!rb->begun || mi >= p->nm || m->world->machines[mi] != m)
        return;
    rep_mach *mm = &p->rm[mi];
    char buf[256];
    bool start = true;
    uint64_t next = 0;
    const char *bad = rep_locate(p, mm, &next, &start, buf, sizeof(buf));
    uam_clock_cancel(uam_machine_clock(m), &mm->t);
    uam_clock_cancel(uam_machine_clock(m), &mm->pt);
    mm->pnext = 0;
    if (bad) {
        mm->diverged = false;   /* (said again: this is why it ends now) */
        diverge(mm, "a snapshot restored stands at a place not in the log: %s", bad);
        return;
    }
    mm->diverged = false;
    mm->why[0] = 0;
    mm->next = next;
    rep_take(mm);
    nodes_stand(mm);
    rep_arm(mm);
    rep_limit(mm);
}

/* A restore of the world (or of its one machine) is about to change it: a recorder ends its
 * log here (its closing record of the state before the restore). */
void uam_record_before_restore_(uam_world *w)
{
    struct uam_record_brick *rb = w->rec;
    if (rb->replay || !rb->begun || rb->ended)
        return;
    uam_recorder *r = (uam_recorder *)(void *)rb;
    if (!r->f)
        return;
    const char *was = r->cur;
    if (rec_close(r) != UAM_OK)
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: closing %s at a restore failed",
                rb->brick.name, was);
    r->reopen = true;
}

/* ... and has: the recorder begins its next log, whose start is the restored state. */
void uam_record_after_restore_(uam_world *w)
{
    struct uam_record_brick *rb = w->rec;
    if (rb->replay || !rb->begun || rb->ended)
        return;
    uam_recorder *r = (uam_recorder *)(void *)rb;
    if (!r->reopen)
        return;
    r->reopen = false;
    if (rec_open(r, UAM_RECORD_RESTORED) != UAM_OK)
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: no log after the restore: the run is "
                "no longer recorded", rb->brick.name);
    else
        uam_log(UAM_LOG_INFO, "record", "recorder /%s: a restore ended the log; recording on "
                "in %s", rb->brick.name, r->cur);
}

void uam_record_change_(uam_change *c, uint64_t time, uint32_t k)
{
    struct uam_record_brick *rb = c->m->world->rec;
    if (rb->replay || !rb->begun || rb->ended)
        return;   /* (a replay's own goes another way; one that diverged logs nothing) */
    uam_recorder *r = (uam_recorder *)(void *)rb;
    if (!r->f)   /* a restore ended the last log and no other could begin */
        return;
    const char *name = str_or_empty(k ? c->ops->name(c, k) : NULL);
    size_t len = strlen(name);
    if (len > 0xffff)
        len = 0xffff;
    uint8_t *b = malloc(6 + len);
    if (!b) {
        r->io_failed = true;   /* the log lacks it: said when it is closed */
        return;
    }
    for (unsigned i = 0; i < 4; i++)
        b[i] = (uint8_t)(k >> (8 * i));
    b[4] = (uint8_t)len;
    b[5] = (uint8_t)(len >> 8);
    memcpy(b + 6, name, len);
    for (uint32_t i = 0; i < r->n_src; i++)
        if (r->src[i]->chg == c)
            put_entry(r, TAG_CHANGE, r->src[i], time, b, 6 + len);
    free(b);
}

bool uam_record_no_input_(const uam_machine *m, char *why, size_t n)
{
    const struct uam_record_brick *rb = m->world->rec;
    if (!rb->begun || rb->ended)
        return false;
    if (!rb->replay) {
        if (!((const uam_recorder *)(const void *)rb)->no_input)
            return false;
        snprintf(why, n, "the recorder /%s takes no more input: the recording is ending",
                 rb->brick.name);
        return true;
    }
    const uam_replayer *p = (const uam_replayer *)(const void *)rb;
    if (p->rm[machine_index(m->world, m)].diverged)
        return false;
    snprintf(why, n, "the replay /%s follows its log, whose input it enters", rb->brick.name);
    return true;
}

bool uam_record_no_tool_(const uam_backend *b, char *why, size_t n)
{
    const struct uam_record_brick *rb = b->world->rec;
    char what[200];
    if (!rb->begun || rb->ended)
        return false;
    if (uam_record_no_input_(b->taker->machine, what, sizeof(what))) {
        snprintf(why, n, "input from a tool is refused: %s", what);
        return true;
    }
    if (rb->replay || b->gate)
        return false;
    if (((const uam_backend_ops *)(const void *)b->brick.type)->digest)
        snprintf(why, n, "a script feeds it, which the log names and does not record; record "
                 "with --input tool");
    else
        snprintf(why, n, "input from a tool is refused: the recorder /%s does not watch the "
                 "stream", rb->brick.name);
    return true;
}

/* A tool acts on a world a replay follows: the replay ends as diverged. */
static void tool_diverge(struct uam_record_brick *rb, const char *tool, const char *what)
{
    uam_replayer *p = (uam_replayer *)(void *)rb;
    for (uint32_t i = 0; i < p->nm; i++)
        diverge(&p->rm[i], "%s by %s", str_or_empty(what), str_or_empty(tool));
}

void uam_record_tool_input(uam_world *w, const char *tool, const char *what)
{
    struct uam_record_brick *rb = w ? w->rec : NULL;
    if (active(rb) && rb->replay)
        tool_diverge(rb, tool, what);
}

bool uam_record_tool_write(uam_world *w, const char *tool, const char *what, char *why,
                           size_t n)
{
    struct uam_record_brick *rb = w ? w->rec : NULL;
    if (!active(rb))
        return true;
    if (!rb->replay) {
        if (why && n)
            snprintf(why, n, "%s refused: the recorder /%s records this run, and its log holds "
                     "no tool's writes (REDESIGN 23.16, decision 8); reads are free",
                     str_or_empty(what), rb->brick.name);
        return false;
    }
    tool_diverge(rb, tool, what);
    return true;
}
