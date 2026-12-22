/*
 * record.c - The recorder and the replayer (uam/record.h, REDESIGN 23.8): live input kept
 * between the host loop and the machine and entered from a timer one tick after the poll
 * that read it, each entry written to a log; and the log entered again, at its times,
 * through the same path.
 *
 * A stream is taken by setting its gate (uam_backend.gate, machine_core.h): every input a
 * source passes then comes here (uam_gate_input_). A recorder keeps it, per stream, and
 * arms the stream's timer (a host timer: no snapshot holds it, no other timer's rank
 * counts it) for the machine's root time plus one, in UAM_TIMER_ORDER_INPUT; the timer
 * enters what the stream has room for and writes it to the log. A replayer drops what the
 * source passes (it reads nothing from the host: its gate says no room) and arms one timer,
 * for its next entry, re-armed after each one so that what an entry makes due at its own
 * tick runs before the next entry of that tick, as in the recording, where each stream's
 * timer was armed at its poll.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/chardev.h"
#include "uam/instrument.h"
#include "uam/machine_core.h"
#include "uam/name.h"
#include "uam/netdev.h"
#include "uam/record.h"
#include "uam/snapshot.h"

#define LOG_MAGIC "UAMRLOG"   /* 8 bytes with its NUL */
enum { TAG_ENTRY = 1, TAG_CLOSE = 2 };

/* What a recorder and a replayer begin with: a brick of the world (w->rec). */
struct uam_record_brick {
    uam_brick  brick;
    uam_world *w;
    bool       replay;
    bool       begun, ended;
};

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

/* What stage B1 does not take yet (record.h), as a reason; NULL: taken. */
static const char *not_yet(const uam_world *w, bool replay, char *buf, size_t n)
{
    if (w->n != 1) {
        snprintf(buf, n, "the world has %u machines: %s a world of several machines comes "
                 "with stage B2 (REDESIGN 23.13)", w->n, replay ? "replaying" : "recording");
        return buf;
    }
    const uam_machine *m = w->machines[0];
    if (m->nharts > 1) {
        snprintf(buf, n, "machine %s has %u harts: %s a machine of several harts comes with "
                 "stage B2 (REDESIGN 23.13)", m->name, (unsigned)m->nharts,
                 replay ? "replaying" : "recording");
        return buf;
    }
    if (w->runner && w->runner->thr) {
        snprintf(buf, n, replay ? "the world runs on the threaded runner: replay on threads "
                                  "comes with stage B2 (REDESIGN 23.13)"
                                : "the world runs on the threaded runner: recording on "
                                  "threads is refused, as live input is (REDESIGN 23.16, "
                                  "decision 9)");
        return buf;
    }
    return NULL;
}

static void record_fit(uam_brick *b, uam_fit *f)
{
    const struct uam_record_brick *rb = (const struct uam_record_brick *)(const void *)b;
    char why[256];
    if (not_yet(rb->w, rb->replay, why, sizeof(why)))
        uam_fit_refuse(f, b, NULL, "%s", why);
}

/* The world's state digest now (a snapshot taken and let go); false: no snapshot (a
 * device that does not save). `each`: every machine's own, when not NULL. */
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
    return cls == UAM_BACKEND_CHARDEV ? "chardev" : cls == UAM_BACKEND_NETDEV ? "netdev" : "?";
}

static unsigned machine_index(const uam_world *w, const uam_machine *m)
{
    for (unsigned i = 0; i < w->n; i++)
        if (w->machines[i] == m)
            return i;
    return 0;
}

/* Place rb (allocated by the caller) in w, named `name`; false with the reason logged. */
static bool place(uam_world *w, struct uam_record_brick *rb, const uam_brick_type *type,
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

typedef struct rec_stream {
    struct uam_stream_gate gate;   /* first: the gate is the stream */
    uam_recorder *r;
    uam_backend  *b;
    uam_machine  *m;               /* whose device took it: its root clock */
    uint32_t      index;
    uam_timer     t;
    uint64_t      due;
    uint8_t      *buf;             /* kept: a chardev's bytes; a netdev's frames, each a u32
                                    * length and its bytes */
    size_t        len, cap;
} rec_stream;

typedef struct rec_spec {
    uam_backend *b;
    char        *spec;
} rec_spec;

struct uam_recorder {
    struct uam_record_brick head;
    char         *path;
    FILE         *f;
    bool          io_failed;
    rec_stream  **s;
    uint32_t      n;
    rec_spec     *specs;
    uint32_t      n_specs;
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

/* An entry record: tag, time, stream, length, bytes. */
static void put_entry(uam_recorder *r, uint64_t time, uint32_t stream, const void *data,
                      size_t len)
{
    enum { HEAD = 17 };
    if (HEAD > OUT_BUF - r->on)
        flush_out(r);
    uint8_t *h = r->ob + r->on;
    h[0] = TAG_ENTRY;
    for (unsigned i = 0; i < 8; i++)
        h[1 + i] = (uint8_t)(time >> (8 * i));
    for (unsigned i = 0; i < 4; i++) {
        h[9 + i] = (uint8_t)(stream >> (8 * i));
        h[13 + i] = (uint8_t)((uint32_t)len >> (8 * i));
    }
    r->on += HEAD;
    put_bytes(r, data, len);
    r->entries++;
}

static bool keep(rec_stream *s, const void *data, size_t len)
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
    uam_clock *root = uam_machine_clock(s->m);
    s->due = uam_clock_now(root) + 1;
    uam_clock_arm(root, &s->t, s->due);
}

/* The stream's timer: enter what it has room for, each entry written. */
static void rec_fire(void *ctx)
{
    rec_stream *s = ctx;
    uam_recorder *r = s->r;
    const uint64_t t = s->due;
    if (s->b->cls == UAM_BACKEND_CHARDEV) {
        const uam_chardev *cd = (const uam_chardev *)(const void *)s->b;
        size_t n = UAM_CHARDEV_RXBUF - cd->rx_len;
        if (n > s->len)
            n = s->len;
        if (!n)
            return;
        s->gate.entering = true;
        size_t got = uam_stream_input(s->b, t, s->buf, n);
        s->gate.entering = false;
        put_entry(r, t, s->index, s->buf, got);
        drop_front(s, got);
        s->gate.kept = s->len;
        return;
    }
    const uam_netdev *nd = (const uam_netdev *)(const void *)s->b;
    while (s->gate.kept && nd->q_len < UAM_NETDEV_QUEUE) {
        const uint32_t len = (uint32_t)s->buf[0] | (uint32_t)s->buf[1] << 8
                           | (uint32_t)s->buf[2] << 16 | (uint32_t)s->buf[3] << 24;
        s->gate.entering = true;
        uam_stream_input(s->b, t, s->buf + 4, len);
        s->gate.entering = false;
        put_entry(r, t, s->index, s->buf + 4, len);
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
    if (!place(w, &r->head, &recorder_type, name)) {
        free(p);
        free(r);
        return NULL;
    }
    return r;
}

uam_brick *uam_recorder_brick(uam_recorder *r) { return r ? &r->head.brick : NULL; }

uint64_t uam_recorder_entries(const uam_recorder *r) { return r ? r->entries : 0; }

/* Why b cannot be watched (NULL: it can). */
static const char *unwatchable(const uam_recorder *r, const uam_backend *b)
{
    if (!b || b->world != r->head.w || b->cls == UAM_BACKEND_BLOCKDEV)
        return "not a stream of the recorder's world";
    const uam_backend_ops *ops = (const uam_backend_ops *)(const void *)b->brick.type;
    if (ops->digest)
        return "scripted (it is named in the log, not recorded)";
    if (!b->taker || !b->taker->machine)
        return "taken by no device";
    for (uint32_t i = 0; i < r->n; i++)
        if (r->s[i]->b == b)
            return "watched already";
    return NULL;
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
    if (!s)
        return UAM_ERR_NOMEM;
    s->r = r;
    s->b = b;
    s->m = b->taker->machine;
    s->index = r->n;
    uam_timer_init(&s->t, rec_fire, s);
    s->t.host = true;   /* the host's input: no snapshot holds it, no rank counts it */
    s->t.order = UAM_TIMER_ORDER_INPUT;
    r->s[r->n++] = s;
    return UAM_OK;
}

unsigned uam_recorder_watch_all(uam_recorder *r)
{
    unsigned n = 0;
    for (uam_brick *b = r ? r->head.w->own : NULL; b; b = b->next) {
        uam_backend *be = uam_brick_backend(b);
        if (be && !unwatchable(r, be) && uam_recorder_watch(r, be) == UAM_OK)
            n++;
    }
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

/* The header: magic, format, version, brick lists, start, streams, scripts. */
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
    put_le(r, r->n, 4);
    for (uint32_t i = 0; i < r->n; i++) {
        put_le(r, (uint8_t)r->s[i]->b->cls, 1);
        put_str(r, r->s[i]->b->brick.name);
        put_le(r, machine_index(w, r->s[i]->m), 4);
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
}

uam_status uam_recorder_begin(uam_recorder *r, uam_record_start start)
{
    if (!r)
        return UAM_ERR_INVALID;
    uam_world *w = r->head.w;
    const char *nm = r->head.brick.name;
    char why[256];
    if (r->head.begun) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: begun already", nm);
        return UAM_ERR_INVALID;
    }
    if (w->phase != UAM_SEAL_FIXED) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: the world is not sealed", nm);
        return UAM_ERR_INVALID;
    }
    if (not_yet(w, false, why, sizeof(why))) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: %s", nm, why);
        return UAM_ERR_INVALID;
    }
    uint64_t digest = 0;
    const bool have = world_digest(w, &digest, NULL);
    if (!have)
        uam_log(UAM_LOG_WARN, "record", "recorder /%s: no snapshot of the world (%s): the log "
                "has no digests", nm, uam_snapshot_error());
    if (!r->ob && !(r->ob = malloc(OUT_BUF))) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: out of memory", nm);
        return UAM_ERR_INVALID;
    }
    if (!(r->f = fopen(r->path, "wb"))) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: cannot write %s", nm, r->path);
        return UAM_ERR_INVALID;
    }
    put_header(r, start, have, digest);
    flush_out(r);
    if (r->io_failed) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: writing %s failed", nm, r->path);
        fclose(r->f);
        r->f = NULL;
        return UAM_ERR_INVALID;
    }
    for (uint32_t i = 0; i < r->n; i++)
        r->s[i]->b->gate = &r->s[i]->gate;
    r->head.begun = true;
    return UAM_OK;
}

/* Let go of every watched stream: gates off, timers cancelled, kept input dropped. */
static void rec_release(uam_recorder *r)
{
    for (uint32_t i = 0; i < r->n; i++) {
        rec_stream *s = r->s[i];
        if (s->b->gate == &s->gate)
            s->b->gate = NULL;
        uam_clock_cancel(uam_machine_clock(s->m), &s->t);
        s->len = 0;
        s->gate.kept = 0;
    }
}

uam_status uam_recorder_end(uam_recorder *r)
{
    if (!r || !r->head.begun)
        return UAM_ERR_INVALID;
    if (r->head.ended)
        return UAM_OK;
    r->head.ended = true;
    rec_release(r);
    uam_world *w = r->head.w;
    uint64_t *each = calloc(w->n ? w->n : 1, sizeof(*each));
    const bool have = each && world_digest(w, NULL, each);
    put_le(r, TAG_CLOSE, 1);
    put_le(r, uam_clock_now(uam_machine_clock(w->machines[0])), 8);
    put_le(r, w->n, 4);
    for (unsigned i = 0; i < w->n; i++) {
        put_le(r, uam_clock_now(uam_machine_clock(w->machines[i])), 8);
        put_le(r, have, 1);
        put_le(r, have ? each[i] : 0, 8);
    }
    free(each);
    flush_out(r);
    if (fclose(r->f) != 0)
        r->io_failed = true;
    r->f = NULL;
    if (r->io_failed) {
        uam_log(UAM_LOG_ERROR, "record", "recorder /%s: writing %s failed", r->head.brick.name,
                r->path);
        return UAM_ERR_INVALID;
    }
    return UAM_OK;
}

static void recorder_free(uam_recorder *r)
{
    if (r->head.begun && !r->head.ended)
        uam_recorder_end(r);
    rec_release(r);
    for (uint32_t i = 0; i < r->n; i++) {
        free(r->s[i]->buf);
        free(r->s[i]);
    }
    for (uint32_t i = 0; i < r->n_specs; i++)
        free(r->specs[i].spec);
    free(r->specs);
    free(r->s);
    free(r->path);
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
    if (!s->t.armed)
        arm_next_tick(s);
    return len;
}

void uam_gate_poll_(uam_backend *b)
{
    struct uam_stream_gate *g = b->gate;
    if (g->replay || !g->kept)
        return;
    rec_stream *s = (rec_stream *)(void *)g;
    if (!s->t.armed)
        arm_next_tick(s);   /* what an earlier entry had no room for */
}

/* ---- the replayer ------------------------------------------------------------------- */

typedef struct rep_stream {
    struct uam_stream_gate gate;   /* first: the gate is the stream */
    uint8_t      cls;
    char        *name;
    uint32_t     machine;
    uam_backend *b;                /* found at begin */
} rep_stream;

typedef struct rep_entry {
    uint64_t time;
    uint32_t stream, len;
    size_t   off;                  /* of its bytes in the file */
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
} log_machine;

typedef struct log_script {
    char    *name, *spec;
    uint64_t digest;
} log_script;

struct uam_replayer {
    struct uam_record_brick head;
    char        *path;
    uint8_t     *data;
    size_t       size;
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
    rep_entry   *e;
    uint64_t     ne, next;
    uint64_t     end_time;
    uam_machine *tm;                /* the machine its timer is armed on */
    uam_timer    t;
    bool         diverged;
    char         why[256];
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
    if (format != UAM_RECORD_FORMAT) {
        snprintf(why, nwhy, "a log of format %u, which this ember (format %u) does not read",
                 format, UAM_RECORD_FORMAT);
        return false;
    }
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
        if (r.bad || m->nb > r.left / 5)
            break;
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
        m->na = (uint32_t)get_le(&r, 4);
        if (r.bad || m->na > r.left / 4) {
            r.bad = true;
            break;
        }
        log_brick *nb = realloc(m->b, sizeof(*nb) * (m->nb + m->na + 1));
        if (!nb) {
            r.bad = true;
            break;
        }
        m->b = nb;
        for (uint32_t k = 0; k < m->na && !r.bad; k++) {
            m->b[m->nb + k] = (log_brick){ UAM_KIND_INSTRUMENT, get_str(&r), NULL };
            m->b[m->nb + k].name = get_str(&r);
        }
    }
    p->start = (uint8_t)get_le(&r, 1);
    p->has_start = get_le(&r, 1) != 0;
    p->start_digest = get_le(&r, 8);
    p->ns = (uint32_t)get_le(&r, 4);
    if (r.bad || p->ns > r.left / 7) {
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
        if (!r.bad && (p->s[i].machine >= p->nm || (p->s[i].cls != UAM_BACKEND_CHARDEV
                                                    && p->s[i].cls != UAM_BACKEND_NETDEV)))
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
    if (r.bad) {
        snprintf(why, nwhy, "truncated or corrupt (its header)");
        return false;
    }
    /* The records: count the entries, then keep them. */
    size_t cap = 0;
    for (;;) {
        if (!r.left) {
            snprintf(why, nwhy, "truncated: no closing record (the recording did not end)");
            return false;
        }
        const uint8_t tag = (uint8_t)get_le(&r, 1);
        if (tag == TAG_ENTRY) {
            const uint64_t t = get_le(&r, 8);
            const uint32_t st = (uint32_t)get_le(&r, 4), len = (uint32_t)get_le(&r, 4);
            if (r.bad || st >= p->ns || len > r.left) {
                snprintf(why, nwhy, "truncated or corrupt (entry %llu at byte %zu)",
                         (unsigned long long)p->ne + 1, r.at);
                return false;
            }
            if (p->ne && t < p->e[p->ne - 1].time) {
                snprintf(why, nwhy, "corrupt: entry %llu goes back in time",
                         (unsigned long long)p->ne + 1);
                return false;
            }
            if (p->ne == cap) {
                cap = cap ? 2 * cap : 64;
                rep_entry *ne = realloc(p->e, sizeof(*ne) * cap);
                if (!ne) {
                    snprintf(why, nwhy, "out of memory");
                    return false;
                }
                p->e = ne;
            }
            p->e[p->ne++] = (rep_entry){ t, st, len, r.at };
            r.p += len;
            r.left -= len;
            r.at += len;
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
            if (r.bad || r.left) {
                snprintf(why, nwhy, r.bad ? "truncated closing record"
                                          : "bytes after the closing record");
                return false;
            }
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
    if (!place(w, &p->head, &replayer_type, name)) {
        replayer_free(p);
        free(p);
        return NULL;
    }
    p->head.replay = true;
    return p;
}

uam_brick *uam_replayer_brick(uam_replayer *p) { return p ? &p->head.brick : NULL; }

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

static void rep_fire(void *ctx);

static void rep_arm(uam_replayer *p)
{
    if (p->next < p->ne)
        uam_clock_arm(uam_machine_clock(p->tm), &p->t, p->e[p->next].time);
}

/* Take the gates off and stop entering: the replay has ended where it is. */
static void rep_release(uam_replayer *p)
{
    for (uint32_t i = 0; i < p->ns; i++)
        if (p->s[i].b && p->s[i].b->gate == &p->s[i].gate)
            p->s[i].b->gate = NULL;
    if (p->tm)
        uam_clock_cancel(uam_machine_clock(p->tm), &p->t);
}

static void diverge(uam_replayer *p, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void diverge(uam_replayer *p, const char *fmt, ...)
{
    if (p->diverged)
        return;
    p->diverged = true;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(p->why, sizeof(p->why), fmt, ap);
    va_end(ap);
    rep_release(p);
    uam_log(UAM_LOG_WARN, "record", "replay /%s: diverged at time %llu: %s; the replay ends "
            "here (%llu of %llu entries entered)", p->head.brick.name,
            (unsigned long long)uam_clock_now(uam_machine_clock(p->tm)), p->why,
            (unsigned long long)p->next, (unsigned long long)p->ne);
}

static void rep_fire(void *ctx)
{
    uam_replayer *p = ctx;
    const rep_entry *e = &p->e[p->next];
    rep_stream *s = &p->s[e->stream];
    s->gate.entering = true;
    const size_t got = uam_stream_input(s->b, e->time, p->data + e->off, e->len);
    s->gate.entering = false;
    p->next++;
    if (s->cls == UAM_BACKEND_CHARDEV && got != e->len) {
        diverge(p, "the stream /%s took %zu of the entry's %u bytes", s->name, got,
                (unsigned)e->len);
        return;
    }
    rep_arm(p);
}

uam_status uam_replayer_begin(uam_replayer *p, uam_record_start start, char *why, size_t n)
{
    char local[256];
    if (!why || !n) {
        why = local;
        n = sizeof(local);
    }
    why[0] = 0;
    if (!p)
        return UAM_ERR_INVALID;
    uam_world *w = p->head.w;
    char a[300];
    if (p->head.begun)
        snprintf(why, n, "begun already");
    else if (w->phase != UAM_SEAL_FIXED)
        snprintf(why, n, "the world is not sealed");
    else if (not_yet(w, true, a, sizeof(a)))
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
    if (!why[0] && p->start != (uint8_t)start)
        snprintf(why, n, "the log's run began from %s, this one from %s",
                 p->start == UAM_RECORD_RESTORED ? "a restored snapshot" : "power-on",
                 start == UAM_RECORD_RESTORED ? "a restored snapshot" : "power-on");
    for (uint32_t i = 0; !why[0] && i < p->ns; i++) {
        rep_stream *s = &p->s[i];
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
    }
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
    /* Last: a script that differs changes the state too, and is named above. */
    uint64_t digest = 0;
    if (!why[0] && p->has_start && world_digest(w, &digest, NULL) && digest != p->start_digest)
        snprintf(why, n, "the world's state differs from the log's start (digest 0x%016llx, "
                 "the log's 0x%016llx: another image, %s, or options that change the machine)",
                 (unsigned long long)digest, (unsigned long long)p->start_digest,
                 start == UAM_RECORD_RESTORED ? "another snapshot" : "another reset entry");
    uam_machine *m0 = w->n ? w->machines[0] : NULL;
    const uint64_t now = m0 ? uam_clock_now(uam_machine_clock(m0)) : 0;
    if (!why[0] && p->end_time < now)
        snprintf(why, n, "the log ends at time %llu, before the machine's time now (%llu)",
                 (unsigned long long)p->end_time, (unsigned long long)now);
    if (!why[0] && p->ne && p->e[0].time <= now)
        snprintf(why, n, "the log's first entry is at time %llu, not after the machine's time "
                 "now (%llu)", (unsigned long long)p->e[0].time, (unsigned long long)now);
    if (why[0]) {
        for (uint32_t i = 0; i < p->ns; i++)
            p->s[i].b = NULL;
        uam_log(UAM_LOG_ERROR, "record", "replay /%s of %s refused: %s", p->head.brick.name,
                p->path, why);
        return UAM_ERR_INVALID;
    }
    p->tm = m0;
    uam_timer_init(&p->t, rep_fire, p);
    p->t.host = true;   /* the log's place is not in snapshots (yet: stage B2) */
    p->t.order = UAM_TIMER_ORDER_INPUT;
    for (uint32_t i = 0; i < p->ns; i++)
        p->s[i].b->gate = &p->s[i].gate;
    const uint64_t lim = uam_machine_max_time(m0);
    if (!lim || p->end_time < lim)
        uam_machine_set_max_time(m0, p->end_time);
    p->head.begun = true;
    rep_arm(p);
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
    out->entered = p->next;
    out->diverged = p->diverged;
    if (!p->head.begun) {
        snprintf(out->why, sizeof(out->why), "not begun");
        return;
    }
    out->now = uam_clock_now(uam_machine_clock(w->machines[0]));
    out->reached_end = true;
    for (unsigned i = 0; i < w->n && i < p->nm; i++)
        out->reached_end &= uam_clock_now(uam_machine_clock(w->machines[i])) == p->ms[i].now;
    uint64_t *each = calloc(w->n ? w->n : 1, sizeof(*each));
    bool have = each && world_digest(w, NULL, each);
    for (uint32_t i = 0; i < p->nm; i++)
        have &= p->ms[i].has_digest;
    out->have_digests = have;
    for (uint32_t i = 0; have && i < p->nm && out->differs < 0; i++)
        if (each[i] != p->ms[i].digest)
            out->differs = (int)i;
    if (p->diverged)
        snprintf(out->why, sizeof(out->why), "%s", p->why);
    else if (!out->reached_end)
        snprintf(out->why, sizeof(out->why), "machine %s stands at time %llu, %s the log's end "
                 "at %llu", w->machines[0]->name, (unsigned long long)out->now,
                 out->now < p->end_time ? "short of" : "past", (unsigned long long)p->end_time);
    else if (out->entered != out->entries)
        snprintf(out->why, sizeof(out->why), "%llu of the log's %llu entries entered",
                 (unsigned long long)out->entered, (unsigned long long)out->entries);
    else if (out->differs >= 0)
        snprintf(out->why, sizeof(out->why), "machine %s's state digest 0x%016llx differs from "
                 "the log's 0x%016llx", w->machines[out->differs]->name,
                 (unsigned long long)each[out->differs],
                 (unsigned long long)p->ms[out->differs].digest);
    free(each);
    out->agree = !out->why[0];
}

static void replayer_free(uam_replayer *p)
{
    rep_release(p);
    for (uint32_t i = 0; p->ms && i < p->nm; i++) {
        for (uint32_t k = 0; p->ms[i].b && k < p->ms[i].nb + p->ms[i].na; k++) {
            free(p->ms[i].b[k].type);
            free(p->ms[i].b[k].name);
        }
        free(p->ms[i].b);
        free(p->ms[i].name);
    }
    for (uint32_t i = 0; p->s && i < p->ns; i++)
        free(p->s[i].name);
    for (uint32_t i = 0; p->scripts && i < p->nscripts; i++) {
        free(p->scripts[i].name);
        free(p->scripts[i].spec);
    }
    free(p->ms);
    free(p->s);
    free(p->scripts);
    free(p->e);
    free(p->data);
    free(p->version);
    free(p->path);
}

/* ---- the world and the tools -------------------------------------------------------- */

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

/* Whether the world's recorder records, or its replayer replays, now. */
static bool active(const struct uam_record_brick *rb)
{
    return rb && rb->begun && !rb->ended
        && !(rb->replay && ((const uam_replayer *)(const void *)rb)->diverged);
}

const char *uam_record_restore_refused_(const uam_world *w)
{
    static _Thread_local char why[300];
    const struct uam_record_brick *rb = w ? w->rec : NULL;
    if (!active(rb))
        return NULL;
    snprintf(why, sizeof(why), "a restore while the %s /%s %s is refused: a %s place in "
             "snapshots comes with stage B2 (REDESIGN 23.13)", rb->brick.type->type,
             rb->brick.name, rb->replay ? "replays" : "records",
             rb->replay ? "replay's" : "recording's");
    return why;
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
    diverge((uam_replayer *)(void *)rb, "%s by %s", str_or_empty(what), str_or_empty(tool));
    return true;
}
