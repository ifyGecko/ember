/*
 * test_record.c - The recorder and the replayer (uam/record.h, REDESIGN 23.8; stage B1).
 *
 * A 6502 machine with RAM and a test port: its program takes every byte of a chardev and
 * every byte of every frame of a netdev, mixing each with the low byte of the time it is
 * read at, into RAM. Both streams are TEST LIVE SOURCES: flagged nondeterministic, their
 * input placed at the host loop's polls by a generator seeded from the host's clock, at
 * polls it picks by the host's clock again (so no two recordings are alike), one of them a
 * burst larger than a chardev's ring and a netdev's queue, so that the recorder keeps what
 * has no room and enters it later. A scripted chardev (string:) feeds a second port.
 *
 * On the instruction clock, a cycle clock of unit cost and a cycle clock with the 6502's cost
 * table, on the interpreter and on the JIT: a run is recorded, then replayed twice; the
 * world's state digest at every pause point (snapshots at four times) and the closing
 * digests are equal in all three, every entry entered, and the live sources are never
 * polled during a replay. Two recordings differ. Refusals: a log of another format, not a
 * log, truncated; a replay on a world whose brick list, start (kind, state) or scripted
 * stream differs; a tool's write while recording (the API, and the monitor's `write`) and a
 * restore while recording; a tool's write during a replay ends it as diverged; a world of
 * several machines, a machine of several harts, the threaded runner (recording and replay).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/chardev.h"
#include "uam/host.h"
#include "uam/isa/m6502.h"
#include "uam/isa/riscv.h"
#include "uam/monitor.h"
#include "uam/netdev.h"
#include "uam/record.h"
#include "uam/snapshot.h"

static int n_checks, n_failed;
static const char *where = "";

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__, where); \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

static uint64_t host_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t rng_next(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

/* ---- the test live sources ---------------------------------------------------------- */

/* At a poll the generator picks by the host clock, a few bytes (a chardev) or a frame (a
 * netdev) drawn from a host-seeded generator; at the fourth poll that gives anything, a
 * burst larger than the stream's ring or queue. */
typedef struct gen {
    uint64_t rng;
    unsigned polls, given;
} gen;

static void gen_seed(gen *g, unsigned salt)
{
    g->rng = host_ns() ^ ((uint64_t)getpid() << 32) ^ (uint64_t)salt * 0x9E3779B97F4A7C15u;
    if (!g->rng)
        g->rng = 1;
    g->polls = g->given = 0;
}

/* Whether this poll gives: by the host clock's low bits and the generator, and every
 * fourth poll at least (so that a loaded host still gives often enough for the burst). */
static bool gen_gives(gen *g)
{
    g->polls++;
    return ((host_ns() >> 6) ^ rng_next(&g->rng)) % 3 == 0 || g->polls % 4 == 0;
}

typedef struct live_cd {
    uam_chardev cd;
    gen         g;
} live_cd;

static size_t live_cd_write(uam_chardev *cd, const void *buf, size_t len)
{
    (void)cd; (void)buf;
    return len;
}

static int no_fd(uam_chardev *cd) { (void)cd; return -1; }

static void live_cd_poll(uam_chardev *cd)
{
    live_cd *l = UAM_CONTAINER_OF(cd, live_cd, cd);
    if (!gen_gives(&l->g))
        return;
    static uint8_t buf[UAM_CHARDEV_RXBUF + 1000];
    const size_t n = ++l->g.given == 4 ? sizeof(buf) : 1 + rng_next(&l->g.rng) % 12;
    for (size_t i = 0; i < n; i++)
        buf[i] = (uint8_t)rng_next(&l->g.rng);
    uam_stream_input(&cd->backend, uam_backend_now(&cd->backend), buf, n);
}

static const uam_chardev_ops live_cd_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "chardev-test-live",
                            .flags = UAM_BRICK_NONDETERMINISTIC } },
    .write = live_cd_write, .fd = no_fd, .poll = live_cd_poll,
};

typedef struct live_nd {
    uam_netdev nd;
    gen        g;
} live_nd;

static bool live_nd_send(uam_netdev *nd, const void *f, size_t len)
{
    (void)nd; (void)f; (void)len;
    return true;
}

static int no_nfd(uam_netdev *nd) { (void)nd; return -1; }

static void live_nd_poll(uam_netdev *nd)
{
    live_nd *l = UAM_CONTAINER_OF(nd, live_nd, nd);
    if (!gen_gives(&l->g))
        return;
    const unsigned frames = ++l->g.given == 4 ? UAM_NETDEV_QUEUE + 20 : 1;
    for (unsigned k = 0; k < frames && uam_netdev_can_input(nd); k++) {
        uint8_t f[64];
        const size_t n = 1 + rng_next(&l->g.rng) % sizeof(f);
        for (size_t i = 0; i < n; i++)
            f[i] = (uint8_t)rng_next(&l->g.rng);
        uam_stream_input(&nd->backend, uam_backend_now(&nd->backend), f, n);
    }
}

static const uam_netdev_ops live_nd_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "netdev-test-live",
                            .flags = UAM_BRICK_NONDETERMINISTIC } },
    .send = live_nd_send, .fd = no_nfd, .poll = live_nd_poll,
};

/* ---- the port --------------------------------------------------------------------------- */

/* 0: status (bit 0 a byte, bit 1 a frame's byte); 1: the next byte; 2: the frame's next
 * byte; 4: the low byte of the time of the read. Eight bytes of FIFO and one frame. */
typedef struct port {
    uam_device   dev;
    uam_chardev *cd;
    uam_netdev  *nd;
    uint8_t      fifo[8];
    unsigned     n;
    uint8_t      frame[64];
    unsigned     flen, fpos;
} port;

static size_t port_can(void *ctx) { return sizeof(((port *)ctx)->fifo) - ((port *)ctx)->n; }

static void port_rx(void *ctx, const uint8_t *b, size_t len)
{
    port *p = ctx;
    for (size_t i = 0; i < len && p->n < sizeof(p->fifo); i++)
        p->fifo[p->n++] = b[i];
}

static bool port_ncan(void *ctx) { return ((port *)ctx)->fpos == ((port *)ctx)->flen; }

static void port_nrx(void *ctx, const uint8_t *f, size_t len)
{
    port *p = ctx;
    p->flen = (unsigned)(len < sizeof(p->frame) ? len : sizeof(p->frame));
    memcpy(p->frame, f, p->flen);
    p->fpos = 0;
}

static uam_status port_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    port *p = UAM_CONTAINER_OF(d, port, dev);
    *val = 0;
    if (off == 0) {
        *val = (p->n ? 1u : 0u) | (p->fpos < p->flen ? 2u : 0u);
    } else if (off == 1 && p->n) {
        *val = p->fifo[0];
        memmove(p->fifo, p->fifo + 1, --p->n);
        if (p->cd)
            uam_chardev_accept_input(p->cd);
    } else if (off == 2 && p->fpos < p->flen) {
        *val = p->frame[p->fpos++];
        if (p->fpos == p->flen && p->nd)
            uam_netdev_accept_input(p->nd);
    } else if (off == 4) {
        *val = uam_device_now(d) & 0xff;
    }
    return UAM_OK;
}

static uam_status port_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_OK;
}

static void port_seal(uam_brick *b)
{
    port *p = UAM_CONTAINER_OF(uam_device_of(b), port, dev);
    if (p->cd)
        uam_chardev_set_frontend(p->cd, port_can, port_rx, p);
    if (p->nd)
        uam_netdev_set_frontend(p->nd, port_ncan, port_nrx, NULL, p);
}

static void port_destroy(uam_brick *b)
{
    port *p = UAM_CONTAINER_OF(uam_device_of(b), port, dev);
    if (p->cd)
        uam_chardev_set_frontend(p->cd, NULL, NULL, NULL);
    if (p->nd)
        uam_netdev_set_frontend(p->nd, NULL, NULL, NULL, NULL);
}

static void port_save(uam_brick *b, uam_state_writer *w)
{
    port *p = UAM_CONTAINER_OF(uam_device_of(b), port, dev);
    uam_state_put_u32(w, p->n);
    uam_state_put_bytes(w, p->fifo, sizeof(p->fifo));
    uam_state_put_u32(w, p->flen);
    uam_state_put_u32(w, p->fpos);
    uam_state_put_bytes(w, p->frame, sizeof(p->frame));
}

static void port_restore(uam_brick *b, uam_state_reader *r)
{
    port *p = UAM_CONTAINER_OF(uam_device_of(b), port, dev);
    p->n = uam_state_get_u32(r);
    uam_state_get_bytes(r, p->fifo, sizeof(p->fifo));
    p->flen = uam_state_get_u32(r);
    p->fpos = uam_state_get_u32(r);
    uam_state_get_bytes(r, p->frame, sizeof(p->frame));
}

static const uam_device_ops port_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,port", .seal = port_seal,
               .destroy = port_destroy, .save = port_save, .restore = port_restore },
    .read = port_read, .write = port_write,
};

/* ---- the machine ---------------------------------------------------------------------- */

/* At 0x0400: take a byte (mixed with the time of a read into $10, stored at $0200 + $11),
 * a frame's byte (summed into $12, counted in $13), count a pass in $14, and again. The
 * scripted port at 0xD010 is drained into $15 the same way. */
static const uint8_t program[] = {
    0xAD, 0x00, 0xD0,   /* 0400 LDA $D000 */
    0x29, 0x01,         /* 0403 AND #1 */
    0xF0, 0x12,         /* 0405 BEQ 0419 */
    0xAD, 0x01, 0xD0,   /* 0407 LDA $D001 */
    0x4D, 0x04, 0xD0,   /* 040A EOR $D004 */
    0x18,               /* 040D CLC */
    0x65, 0x10,         /* 040E ADC $10 */
    0x85, 0x10,         /* 0410 STA $10 */
    0xA6, 0x11,         /* 0412 LDX $11 */
    0x9D, 0x00, 0x02,   /* 0414 STA $0200,X */
    0xE6, 0x11,         /* 0417 INC $11 */
    0xAD, 0x00, 0xD0,   /* 0419 LDA $D000 */
    0x29, 0x02,         /* 041C AND #2 */
    0xF0, 0x0A,         /* 041E BEQ 042A */
    0xAD, 0x02, 0xD0,   /* 0420 LDA $D002 */
    0x18,               /* 0423 CLC */
    0x65, 0x12,         /* 0424 ADC $12 */
    0x85, 0x12,         /* 0426 STA $12 */
    0xE6, 0x13,         /* 0428 INC $13 */
    0xE6, 0x14,         /* 042A INC $14 */
    0xAD, 0x11, 0xD0,   /* 042C LDA $D011 (the scripted port's byte, 0 when none) */
    0x18,               /* 042F CLC */
    0x65, 0x15,         /* 0430 ADC $15 */
    0x85, 0x15,         /* 0432 STA $15 */
    0x4C, 0x00, 0x04,   /* 0434 JMP 0400 */
};

typedef enum { CLOCK_INSN, CLOCK_UNIT, CLOCK_CYCLE } clock_kind;
static const char *const kind_name[] = { "instruction clock", "cycle clock, unit cost",
                                         "cycle clock, cost table" };

typedef struct rig {
    uam_world   *w;
    uam_machine *m;
    live_cd     *cd;
    live_nd     *nd;
    uam_chardev *script;
    uam_host    *host;
} rig;

typedef enum { PLACE_NONE, PLACE_RECORDER, PLACE_REPLAYER } place_kind;

typedef struct opts {
    clock_kind  k;
    bool        jit;
    const char *script;      /* the scripted stream's text (NULL: "abc") */
    bool        extra;       /* a further device: another brick list */
    place_kind  place;
    const char *log;
} opts;

static uam_recorder *g_rec;
static uam_replayer *g_rep;

/* Built, sealed, the program loaded, the host loop attached; the recorder or replayer
 * placed before sealing. false: sealing refused (the rig freed). */
static bool rig_make(rig *g, const opts *o)
{
    memset(g, 0, sizeof(*g));
    g_rec = NULL;
    g_rep = NULL;
    g->w = uam_world_new();
    g->m = uam_machine_new(g->w, "main");
    uam_hart *h = uam_machine_add_hart(g->m, "hart0", &uam_isa_m6502);
    CHECK(h && uam_m6502_configure(h, &uam_m6502_nmos) == UAM_OK, "the hart");
    uam_space *sp = uam_machine_space(g->m);
    CHECK(uam_space_map_ram(sp, "ram", 0, 0xD000) == UAM_OK, "ram");
    CHECK(uam_space_map_ram(sp, "high", 0xE000, 0x2000) == UAM_OK, "high ram");
    if (o->k != CLOCK_INSN) {
        uam_clock *root = uam_machine_clock(g->m);
        CHECK(uam_clock_set_hz(root, 1000000) == UAM_OK, "the clock");
        uam_clock *hc = uam_cycle_clock(g->m, "hart0.clock", root, 1, 1);
        CHECK(hc && uam_hart_set_clock(h, hc) == UAM_OK, "the hart on a cycle clock");
        CHECK(uam_hart_set_unit_cost(h, o->k == CLOCK_UNIT) == UAM_OK, "unit cost");
    }
    g->cd = uam_chardev_new(g->w, "tty", sizeof(live_cd), &live_cd_ops);
    g->nd = uam_netdev_new(g->w, "net", sizeof(live_nd), &live_nd_ops);
    g->script = uam_chardev_open(g->w, "script", o->script ? o->script : "string:abc");
    CHECK(g->cd && g->nd && g->script, "the streams");
    gen_seed(&g->cd->g, 1);
    gen_seed(&g->nd->g, 2);
    port *p = uam_device_new(g->m, "port", sizeof(port), &port_ops);
    port *q = uam_device_new(g->m, "sport", sizeof(port), &port_ops);
    CHECK(p && q, "the ports");
    p->cd = &g->cd->cd;
    p->nd = &g->nd->nd;
    q->cd = g->script;
    CHECK(uam_space_map_device(sp, &p->dev, 0xD000, 0x10, NULL) == UAM_OK, "map the port");
    CHECK(uam_space_map_device(sp, &q->dev, 0xD010, 0x10, NULL) == UAM_OK, "map the sport");
    if (o->extra)
        CHECK(uam_device_new(g->m, "extra", sizeof(port), &port_ops) != NULL, "the extra");
    if (o->place == PLACE_RECORDER)
        CHECK((g_rec = uam_world_add_recorder(g->w, "rec", o->log)) != NULL, "the recorder");
    if (o->place == PLACE_REPLAYER)
        g_rep = uam_world_add_replayer(g->w, "rep", o->log);
    uam_machine_set_reset_pc(g->m, 0x0400);
    if (uam_world_seal(g->w) != UAM_OK) {
        uam_world_free(g->w);
        g->w = NULL;
        return false;
    }
    uam_bus_load_bytes(uam_machine_bus(g->m), 0x0400, program, sizeof(program));
    if (o->jit)
        CHECK(uam_machine_set_jit(g->m, true), "the JIT");
    g->host = uam_host_create();
    CHECK(g->host && uam_host_add_chardev(g->host, &g->cd->cd) == UAM_OK
          && uam_host_add_netdev(g->host, &g->nd->nd) == UAM_OK
          && uam_host_attach(g->host, g->w) == UAM_OK, "the host loop");
    return true;
}

static void rig_free(rig *g)
{
    uam_host_destroy(g->host);
    uam_world_free(g->w);
    memset(g, 0, sizeof(*g));
}

static uint64_t digest_now(uam_world *w)
{
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(w, &ws) == UAM_OK, "a snapshot: %s", uam_snapshot_error());
    const uint64_t d = ws ? uam_world_snapshot_digest(ws) : 0;
    if (ws) {
        uam_world_snapshot_forget(w, ws);
        uam_world_snapshot_free(ws);
    }
    return d;
}

#define NPAUSE 4
static const uint64_t pause_at[NPAUSE] = { 30000, 90000, 160000, 240000 };

/* Run to each pause point, the world's digest there. */
static void run_pauses(rig *g, uint64_t *d)
{
    for (unsigned i = 0; i < NPAUSE; i++) {
        uam_machine_set_max_time(g->m, pause_at[i]);
        uam_stop_reason why = uam_machine_run(g->m, 0);
        CHECK(why == UAM_STOP_TIME_LIMIT, "pause %u: stopped by %s", i, uam_stop_reason_str(why));
        d[i] = digest_now(g->w);
    }
}

/* Record a run into `log`: the digests at the pause points; the live sources' polls. */
static uint64_t record_run(const opts *base, const char *log, uint64_t *d, unsigned *polls)
{
    opts o = *base;
    o.place = PLACE_RECORDER;
    o.log = log;
    rig g;
    if (!rig_make(&g, &o)) {
        CHECK(false, "the recording's world sealed");
        return 0;
    }
    CHECK(uam_recorder_watch_all(g_rec) == 2, "two live streams watched");
    CHECK(uam_recorder_script_spec(g_rec, &g.script->backend, "string:abc") == UAM_OK, "spec");
    CHECK(uam_recorder_begin(g_rec, UAM_RECORD_POWER_ON) == UAM_OK, "begin");
    run_pauses(&g, d);
    const uint64_t entries = uam_recorder_entries(g_rec);
    CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
    *polls = g.cd->g.polls + g.nd->g.polls;
    CHECK(g.cd->g.given >= 4 && g.nd->g.given >= 4, "the sources gave (%u, %u times), the "
          "burst among them", g.cd->g.given, g.nd->g.given);
    rig_free(&g);
    return entries;
}

/* Replay `log`: the digests at the pause points; the result. */
static void replay_run(const opts *base, const char *log, uint64_t *d, uam_replay_result *res,
                       unsigned *polls)
{
    opts o = *base;
    o.place = PLACE_REPLAYER;
    o.log = log;
    rig g;
    if (!rig_make(&g, &o) || !g_rep) {
        CHECK(false, "the replay's world sealed, the log read");
        if (g.w)
            rig_free(&g);
        return;
    }
    char why[256];
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK,
          "begin: %s", why);
    run_pauses(&g, d);
    uam_replayer_result(g_rep, res);
    *polls = g.cd->g.polls + g.nd->g.polls;
    rig_free(&g);
}

static char logdir[64];

static void path_of(char *buf, size_t n, const char *name)
{
    snprintf(buf, n, "%s/%s", logdir, name);
}

static bool read_all(const char *path, uint8_t **data, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    rewind(f);
    *data = malloc(sz > 0 ? (size_t)sz : 1);
    *len = *data ? fread(*data, 1, (size_t)sz, f) : 0;
    fclose(f);
    return *data && *len == (size_t)sz;
}

static void write_all(const char *path, const uint8_t *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    CHECK(f && fwrite(data, 1, len, f) == len, "writing %s", path);
    if (f)
        fclose(f);
}

/* ---- record and replay, every clock and executor ------------------------------------- */

static void test_exact(clock_kind k, bool jit)
{
    char buf[128];
    snprintf(buf, sizeof(buf), "%s, %s", kind_name[k], jit ? "jit" : "interpreter");
    where = buf;
    const opts o = { .k = k, .jit = jit };
    char log[128], log2[128];
    path_of(log, sizeof(log), "a.log");
    path_of(log2, sizeof(log2), "b.log");
    uint64_t rd[NPAUSE], pd[NPAUSE], qd[NPAUSE], sd[NPAUSE];
    unsigned polls = 0;
    const uint64_t entries = record_run(&o, log, rd, &polls);
    CHECK(entries > 8, "entries recorded: %llu", ULL(entries));
    CHECK(polls > 20, "the sources were polled (%u)", polls);
    for (unsigned r = 0; r < 2; r++) {
        uam_replay_result res;
        replay_run(&o, log, r ? qd : pd, &res, &polls);
        CHECK(res.agree, "replay %u agrees: %s", r + 1, res.why);
        CHECK(res.reached_end && !res.diverged && res.have_digests, "replay %u: end %d "
              "diverged %d digests %d", r + 1, res.reached_end, res.diverged, res.have_digests);
        CHECK(res.entered == entries && res.entries == entries, "replay %u entered %llu of "
              "%llu (recorded %llu)", r + 1, ULL(res.entered), ULL(res.entries), ULL(entries));
        CHECK(polls == 0, "replay %u polled the live sources %u times", r + 1, polls);
        for (unsigned i = 0; i < NPAUSE; i++)
            CHECK((r ? qd : pd)[i] == rd[i], "replay %u: pause %u at %llu: digest 0x%016llx, "
                  "recorded 0x%016llx", r + 1, i, ULL(pause_at[i]), ULL((r ? qd : pd)[i]),
                  ULL(rd[i]));
    }
    /* Another recording: other input, other times. */
    record_run(&o, log2, sd, &polls);
    uint8_t *a = NULL, *b = NULL;
    size_t na = 0, nb = 0;
    CHECK(read_all(log, &a, &na) && read_all(log2, &b, &nb), "the logs");
    CHECK(na != nb || memcmp(a, b, na), "two recordings differ");
    CHECK(memcmp(rd, sd, sizeof(rd)), "two recordings' digests differ");
    free(a);
    free(b);
}

/* ---- refusals ------------------------------------------------------------------------- */

static void test_refusals(void)
{
    where = "refusals";
    const opts o = { .k = CLOCK_CYCLE, .jit = false };
    char log[128], bad[128];
    path_of(log, sizeof(log), "r.log");
    path_of(bad, sizeof(bad), "bad.log");
    uint64_t d[NPAUSE];
    unsigned polls;
    record_run(&o, log, d, &polls);
    uint8_t *data = NULL;
    size_t len = 0;
    CHECK(read_all(log, &data, &len) && len > 64, "the log");
    opts r = o;
    r.place = PLACE_REPLAYER;
    rig g;

    /* The file: another format, not a log, truncated. */
    uint8_t *c = malloc(len);
    memcpy(c, data, len);
    c[8] = 2;
    write_all(bad, c, len);
    r.log = bad;
    CHECK(rig_make(&g, &r) && !g_rep, "a log of format 2 refused");
    rig_free(&g);
    memcpy(c, data, len);
    c[0] = 'X';
    write_all(bad, c, len);
    CHECK(rig_make(&g, &r) && !g_rep, "not a log refused");
    rig_free(&g);
    write_all(bad, data, len - 10);
    CHECK(rig_make(&g, &r) && !g_rep, "a truncated log refused");
    rig_free(&g);
    free(c);

    /* The world: another brick list, another start, another script. */
    char why[256];
    r.log = log;
    r.extra = true;
    CHECK(rig_make(&g, &r) && g_rep, "the extra world");
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_ERR_INVALID
          && strstr(why, "brick"), "another brick list refused: %s", why);
    rig_free(&g);
    r.extra = false;
    CHECK(rig_make(&g, &r) && g_rep, "the world");
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_RESTORED, why, sizeof(why)) == UAM_ERR_INVALID
          && strstr(why, "power-on"), "another start refused: %s", why);
    rig_free(&g);
    CHECK(rig_make(&g, &r) && g_rep, "the world");
    const uint8_t poke = 0x5a;
    uam_bus_load_bytes(uam_machine_bus(g.m), 0x0300, &poke, 1);
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_ERR_INVALID
          && strstr(why, "digest"), "another start state refused: %s", why);
    rig_free(&g);
    r.script = "string:abd";
    CHECK(rig_make(&g, &r) && g_rep, "the world");
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_ERR_INVALID
          && strstr(why, "/script") && strstr(why, "string:abc"),
          "a changed script refused: %s", why);
    rig_free(&g);
    r.script = NULL;

    /* A tool's write during a replay ends it as diverged; the live sources are polled again. */
    CHECK(rig_make(&g, &r) && g_rep, "the world");
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK, "begin");
    uam_machine_set_max_time(g.m, pause_at[0]);
    uam_machine_run(g.m, 0);
    CHECK(uam_record_tool_write(g.w, "the test", "a memory write", why, sizeof(why)),
          "a write during a replay goes ahead");
    uam_machine_set_max_time(g.m, pause_at[NPAUSE - 1]);
    uam_machine_run(g.m, 0);
    uam_replay_result res;
    uam_replayer_result(g_rep, &res);
    CHECK(res.diverged && !res.agree && strstr(res.why, "a memory write by the test"),
          "diverged: %s", res.why);
    CHECK(!g.cd->cd.backend.gate && !g.nd->nd.backend.gate && uam_chardev_fd(&g.cd->cd) == -1
          && uam_netdev_can_input(&g.nd->nd) == (g.nd->nd.q_len < UAM_NETDEV_QUEUE),
          "the streams are let go after the replay ended (live input read again)");
    rig_free(&g);

    /* While recording: a tool's write refused (the API and the monitor), a restore refused,
     * UAM_NEED_RESTORABLE refused. */
    opts w = o;
    w.place = PLACE_RECORDER;
    w.log = bad;
    CHECK(rig_make(&g, &w) && g_rec, "the recording world");
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(g.w, &ws) == UAM_OK, "a snapshot before begin");
    uam_recorder_watch_all(g_rec);
    CHECK(uam_recorder_begin(g_rec, UAM_RECORD_POWER_ON) == UAM_OK, "begin");
    uam_machine_set_max_time(g.m, 5000);
    uam_machine_run(g.m, 0);
    CHECK(!uam_record_tool_write(g.w, "the test", "a memory write", why, sizeof(why))
          && strstr(why, "/rec"), "a write while recording refused: %s", why);
    uam_monitor *mon = uam_monitor_create(g.m, g.host, &(uam_monitor_config){ 0 });
    char *out = NULL;
    CHECK(mon && uam_monitor_execute(mon, "write 0x300 w1 7", &out) == UAM_ERR_REJECTED
          && out && strstr(out, "/rec"), "the monitor's write refused: %s", out ? out : "");
    free(out);
    out = NULL;
    CHECK(mon && uam_monitor_execute(mon, "x 0x300 4", &out) == UAM_OK, "a read is free: %s",
          out ? out : "");
    free(out);
    uam_monitor_destroy(mon);
    CHECK(uam_world_snapshot_restore(g.w, ws) == UAM_ERR_INVALID
          && strstr(uam_snapshot_error(), "B2"), "a restore while recording refused: %s",
          uam_snapshot_error());
    CHECK(uam_world_require(g.w, UAM_NEED_RESTORABLE, "the test") == UAM_ERR_INVALID,
          "UAM_NEED_RESTORABLE refused");
    CHECK(uam_world_require(g.w, UAM_NEED_DETERMINISTIC, "the test") == UAM_ERR_INVALID,
          "a recorded run is live");
    CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
    CHECK(uam_world_snapshot_restore(g.w, ws) == UAM_OK, "a restore after the end");
    uam_world_snapshot_forget(g.w, ws);
    uam_world_snapshot_free(ws);
    rig_free(&g);

    /* A replayed run is deterministic. */
    CHECK(rig_make(&g, &r) && g_rep, "the world");
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK, "begin");
    CHECK(uam_world_require(g.w, UAM_NEED_DETERMINISTIC, "the test") == UAM_OK,
          "a replayed run is deterministic");
    rig_free(&g);
    free(data);
}

/* Stage B1 refuses at sealing: several machines, several harts, the threaded runner. */
static void test_not_yet(void)
{
    where = "not yet";
    char log[128];
    path_of(log, sizeof(log), "n.log");
    for (int rep = 0; rep < 2; rep++) {
        uam_world *w = uam_world_new();
        uam_machine *a = uam_machine_new(w, "a"), *b = uam_machine_new(w, "b");
        uam_machine_add_hart(a, "hart0", &uam_isa_rv32);
        uam_machine_add_hart(b, "hart0", &uam_isa_rv32);
        if (rep)
            CHECK(uam_world_add_recorder(w, "rec", log) != NULL, "placed");
        else
            CHECK(uam_world_add_replayer(w, "rep", log) == NULL, "no such log: refused");
        if (rep)
            CHECK(uam_world_seal(w) == UAM_ERR_INVALID
                  && strstr(uam_world_fit_error(w), "several machines"), "two machines: %s",
                  uam_world_fit_error(w));
        uam_world_free(w);

        uam_machine *m = tm_new(&uam_isa_rv32);
        uam_machine_add_hart(m, "hart1", &uam_isa_rv32);
        CHECK(uam_world_add_recorder(uam_machine_world(m), "rec", log) != NULL, "placed");
        CHECK(uam_world_seal(uam_machine_world(m)) == UAM_ERR_INVALID
              && strstr(uam_world_fit_error(uam_machine_world(m)), "harts"), "two harts: %s",
              uam_world_fit_error(uam_machine_world(m)));
        tm_free(m);

        m = tm_new(&uam_isa_rv32);
        CHECK(uam_world_add_threaded_runner(uam_machine_world(m), "runner", NULL), "threads");
        CHECK(uam_world_add_recorder(uam_machine_world(m), "rec", log) != NULL, "placed");
        CHECK(uam_world_seal(uam_machine_world(m)) == UAM_ERR_INVALID
              && strstr(uam_world_fit_error(uam_machine_world(m)), "decision 9"),
              "the threaded runner: %s", uam_world_fit_error(uam_machine_world(m)));
        tm_free(m);
    }
    /* The replayer on threads: stage B2. */
    char good[128];
    path_of(good, sizeof(good), "r.log");
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(uam_world_add_threaded_runner(uam_machine_world(m), "runner", NULL), "threads");
    CHECK(uam_world_add_replayer(uam_machine_world(m), "rep", good) != NULL, "placed");
    CHECK(uam_world_seal(uam_machine_world(m)) == UAM_ERR_INVALID
          && strstr(uam_world_fit_error(uam_machine_world(m)), "replay on threads"),
          "replay on the threaded runner: %s", uam_world_fit_error(uam_machine_world(m)));
    tm_free(m);
    /* One recorder or replayer a world; a scripted stream is not watched. */
    m = tm_new(&uam_isa_rv32);
    uam_world *w = uam_machine_world(m);
    uam_recorder *r = uam_world_add_recorder(w, "rec", log);
    CHECK(r && !uam_world_add_recorder(w, "rec2", log), "a second recorder refused");
    CHECK(uam_world_find(w, "/rec") == uam_recorder_brick(r)
          && uam_brick_kind(uam_recorder_brick(r)) == UAM_KIND_RECORDER, "found as /rec");
    uam_chardev *s = uam_chardev_open(w, "s", "string:x");
    CHECK(uam_recorder_watch(r, &s->backend) == UAM_ERR_INVALID, "a scripted stream refused");
    tm_free(m);
}

int main(void)
{
    uam_log_set_threshold(UAM_LOG_ERROR);
    snprintf(logdir, sizeof(logdir), "/tmp/test_record.XXXXXX");
    if (getenv("TMPDIR"))
        snprintf(logdir, sizeof(logdir), "%.40s/test_record.XXXXXX", getenv("TMPDIR"));
    if (!mkdtemp(logdir)) {
        perror("mkdtemp");
        return 1;
    }
    for (int k = CLOCK_INSN; k <= CLOCK_CYCLE; k++) {
        test_exact((clock_kind)k, false);
        test_exact((clock_kind)k, true);
    }
    test_refusals();
    test_not_yet();
    const char *names[] = { "a.log", "b.log", "r.log", "bad.log", "n.log" };
    for (size_t i = 0; i < UAM_ARRAY_LEN(names); i++) {
        char p[128];
        path_of(p, sizeof(p), names[i]);
        unlink(p);
    }
    rmdir(logdir);
    printf("test_record: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
