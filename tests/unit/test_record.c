/*
 * test_record.c - The recorder and the replayer (uam/record.h, REDESIGN 23.8; stages B1, B2).
 *
 * A 6502 machine with RAM and a test port: its program takes every byte of a chardev and
 * every byte of every frame of a netdev, mixing each with the low byte of the time it is
 * read at, into RAM, and drives the port's output line with what it mixed. Both streams are
 * TEST LIVE SOURCES: flagged nondeterministic, their input placed at the host loop's polls
 * by a generator seeded from the host's clock, at polls it picks by the host's clock again
 * (so no two recordings are alike), the second a burst larger than a chardev's ring and a
 * netdev's queue, so that the recorder keeps what has no room and enters it later. A
 * scripted chardev (string:) feeds a second port.
 *
 * Configurations: the instruction clock, a cycle clock of unit cost and a cycle clock with
 * the 6502's cost table; the interpreter and the JIT; one hart, or two in rounds; a world of
 * two machines (a cross wire each way between their ports), the second either busy as the
 * first or a 65C02 asleep in WAI that only its console's input and the other machine's
 * changes wake (its live source has a descriptor: host input wakes it on the turn runner),
 * replayed on the turn runner and on the threaded runner. Each: a run recorded, then
 * replayed; the world's state digest at every pause point and the closing digests equal,
 * every entry entered, the live sources never polled in a replay. Snapshots: one taken
 * mid-replay, restored and run on; one taken while recording, replayed from (the middle of
 * the log); a restore while recording ends the log and begins the next, which replays.
 * A recording ended where the host stopped it (uam_recorder_stop_input, run on to a bound),
 * replayed whole to the log's end, harts in rounds too.
 * The tester-style loop: record and replay again and again over the configurations
 * (`test_record N` runs N rounds; the default 100), two of them with a third test live
 * source, an input stream (uam/input.h) whose events the first machine's port takes two at
 * a time, as the program reads its status, and two of two harts in rounds on their cost
 * tables whose recording and replays are each cut once more before every pause point,
 * where host timing has them.
 *
 * Changes from outside (uam_slot_change; stage S3): opts.slot gives each machine a slot with
 * two cards, one running by itself, whose memory the program reads, and a HAND that asks for
 * a change of any of them at host polls the host's clock picks (inside another machine's turn
 * and while one sleeps included), twice over at times, and between runs. Every configuration
 * above records and replays with it, on several harts, a bus-timed hart, a world, threads, from
 * snapshots in the middle. Apart from the hand: the tick a change enters, with a recorder and
 * without one; one asked for and not entered in no snapshot, dropped by a restore, its time
 * pending in the log; what refuses one; the log's own checks on a log the recorder wrote.
 * opts.drives gives each machine a device whose drive holds two media (uam/media.h), which reads
 * and writes them by itself with requests always waiting: the HAND changes its medium too, and
 * the same is checked of it, and a replay on a world with other drives or media is refused.
 * opts.link gives the last machine a link node on a hub of the test's own, free, loose or exact,
 * which sends at the host's whim and with opts.drops goes away in the middle: the node's messages
 * and line events are the log's, and the replay has no hub.
 * opts.floppy puts the floppy controller (uam/dev/fdc.h) in that drive's place, worked through
 * its registers: transfers through the FIFO in pieces, so that a change finds one under way.
 * Refusals: a log not read, the
 * world's brick list, start or script, a tool's write while recording, a write during a
 * replay ends it as diverged, recording on threads.
 *
 * The log's formats: logs of formats 1, 2 and 3, written by the embers that wrote them and kept
 * in unit/record-logs, replayed to their digests; a log of format 4 with a source and an entry
 * of every kind, put together here byte by byte,
 * read whole and refused at begin by the source's name; every field that can be wrong
 * wrong, every prefix and every byte changed, refused or read, never worse. Stores: the log
 * names those a device took, a replay on others is refused, a store that writes through
 * refuses a recording and a replay.
 */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/blockdev.h"
#include "uam/calls.h"
#include "uam/chardev.h"
#include "uam/dev/fdc.h"
#include "uam/dev/i8237.h"
#include "uam/host.h"
#include "uam/input.h"
#include "uam/isa/m6502.h"
#include "uam/isa/riscv.h"
#include "uam/isa/z80.h"
#include "uam/link.h"
#include "uam/media.h"
#include "uam/monitor.h"
#include "uam/netdev.h"
#include "uam/record.h"
#include "uam/slot.h"
#include "uam/snapshot.h"

#include "../boards/card.h"

/* atomic: a handler of calls (caller_serve) checks on its machine's thread, two at once in a
 * replay on threads */
static atomic_int n_checks, n_failed;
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
 * netdev) drawn from a host-seeded generator; at the second poll that gives anything, a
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
 * second poll at least (the polls come by the run's blocks: so many whatever the host's
 * speed, and the burst always among them). */
static bool gen_gives(gen *g)
{
    g->polls++;
    return ((host_ns() >> 6) ^ rng_next(&g->rng)) % 3 == 0 || g->polls % 2 == 0;
}

typedef struct live_cd {
    uam_chardev cd;
    gen         g;
    int         fd;   /* a descriptor always readable (a sleeping machine's), or -1 */
} live_cd;

static size_t live_cd_write(uam_chardev *cd, const void *buf, size_t len)
{
    (void)cd; (void)buf;
    return len;
}

static int live_cd_fd(uam_chardev *cd) { return UAM_CONTAINER_OF(cd, live_cd, cd)->fd; }

static void live_cd_poll(uam_chardev *cd)
{
    live_cd *l = UAM_CONTAINER_OF(cd, live_cd, cd);
    if (!gen_gives(&l->g))
        return;
    static _Thread_local uint8_t buf[UAM_CHARDEV_RXBUF + 1000];
    const size_t n = ++l->g.given == 2 ? sizeof(buf) : 1 + rng_next(&l->g.rng) % 12;
    for (size_t i = 0; i < n; i++)
        buf[i] = (uint8_t)rng_next(&l->g.rng);
    uam_stream_input(&cd->backend, uam_backend_now(&cd->backend), buf, n);
}

static const uam_chardev_ops live_cd_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "chardev-test-live",
                            .flags = UAM_BRICK_NONDETERMINISTIC } },
    .write = live_cd_write, .fd = live_cd_fd, .poll = live_cd_poll,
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
    const unsigned frames = ++l->g.given == 2 ? UAM_NETDEV_QUEUE + 20 : 1;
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

/* An input stream's: a few events, or, the second time it gives, a burst larger than the
 * queue. */
typedef struct live_in {
    uam_input in;
    gen       g;
} live_in;

static int live_in_fd(uam_input *in) { (void)in; return -1; }

static void live_in_poll(uam_input *in)
{
    live_in *l = UAM_CONTAINER_OF(in, live_in, in);
    if (!gen_gives(&l->g))
        return;
    static _Thread_local uam_input_event ev[UAM_INPUT_QUEUE + 30];
    const size_t n = ++l->g.given == 2 ? UAM_INPUT_QUEUE + 30 : 1 + rng_next(&l->g.rng) % 5;
    for (size_t i = 0; i < n; i++) {
        const uint64_t r = rng_next(&l->g.rng);
        ev[i] = (uam_input_event){ (uint8_t)(r & 1), (uint8_t)(1 + (r >> 1) % 4),
                                   (uint16_t)(r >> 8), (int32_t)(r >> 32) };
    }
    uam_input_push(in, ev, n);
}

static const uam_input_ops live_in_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "input-test-live",
                            .flags = UAM_BRICK_NONDETERMINISTIC } },
    .fd = live_in_fd, .poll = live_in_poll,
};

/* ---- the port --------------------------------------------------------------------------- */

/* 0: status (bit 0 a byte, bit 1 a frame's byte, bit 2 a change on "in"); 1: the next byte;
 * 2: the frame's next byte; 4: the low byte of the time of the read; 5: the changes seen on
 * "in" (the read takes bit 2 back); write 8: the output line "out" (bit 0). Eight bytes of
 * FIFO and one frame. Its line "irq" is high while bit 0 or bit 2 is. */
typedef struct port {
    uam_device   dev;
    uam_chardev *cd;
    uam_netdev  *nd;
    uint8_t      fifo[8];
    unsigned     n;
    uint8_t      frame[64];
    unsigned     flen, fpos;
    uam_signal   irq, out;
    uint32_t     edges;
    bool         epend;
    uam_input   *in;       /* an input stream's events, taken two a status read (NULL: none) */
    uint64_t     ihash;
    uint32_t     ibudget;
} port;

static void port_irq(port *p) { uam_signal_set(&p->irq, p->n || p->epend); }

static size_t port_can(void *ctx) { return sizeof(((port *)ctx)->fifo) - ((port *)ctx)->n; }

static void port_rx(void *ctx, const uint8_t *b, size_t len)
{
    port *p = ctx;
    for (size_t i = 0; i < len && p->n < sizeof(p->fifo); i++)
        p->fifo[p->n++] = b[i];
    port_irq(p);
}

static bool port_ncan(void *ctx) { return ((port *)ctx)->fpos == ((port *)ctx)->flen; }

static void port_nrx(void *ctx, const uint8_t *f, size_t len)
{
    port *p = ctx;
    p->flen = (unsigned)(len < sizeof(p->frame) ? len : sizeof(p->frame));
    memcpy(p->frame, f, p->flen);
    p->fpos = 0;
}

static size_t port_ican(void *ctx) { return ((port *)ctx)->ibudget; }

static void port_irx(void *ctx, const uam_input_event *ev, size_t n)
{
    port *p = ctx;
    for (size_t i = 0; i < n; i++) {
        uint8_t e[UAM_INPUT_EVENT_SIZE];
        uam_input_encode(&ev[i], 1, e);
        for (unsigned k = 0; k < sizeof(e); k++)
            p->ihash = (p->ihash ^ e[k]) * 0x100000001b3u;
    }
    p->ibudget -= (uint32_t)n;
}

static void port_in(void *ctx, unsigned input, int level)
{
    (void)input; (void)level;
    port *p = ctx;
    p->edges++;
    p->epend = true;
    port_irq(p);
}

static uam_status port_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    port *p = UAM_CONTAINER_OF(d, port, dev);
    *val = 0;
    if (off == 0) {
        *val = (p->n ? 1u : 0u) | (p->fpos < p->flen ? 2u : 0u) | (p->epend ? 4u : 0u);
        if (p->in) {
            p->ibudget = 2;
            uam_input_accept_input(p->in);
        }
    } else if (off == 1 && p->n) {
        *val = p->fifo[0];
        memmove(p->fifo, p->fifo + 1, --p->n);
        port_irq(p);
        if (p->cd)
            uam_chardev_accept_input(p->cd);
    } else if (off == 2 && p->fpos < p->flen) {
        *val = p->frame[p->fpos++];
        if (p->fpos == p->flen && p->nd)
            uam_netdev_accept_input(p->nd);
    } else if (off == 4) {
        *val = uam_device_now(d) & 0xff;
    } else if (off == 5) {
        *val = p->edges & 0xff;
        p->epend = false;
        port_irq(p);
    }
    return UAM_OK;
}

static uam_status port_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    port *p = UAM_CONTAINER_OF(d, port, dev);
    if (off == 8)
        uam_signal_set(&p->out, (int)(val & 1));
    return UAM_OK;
}

static void port_seal(uam_brick *b)
{
    port *p = UAM_CONTAINER_OF(uam_device_of(b), port, dev);
    if (p->cd)
        uam_chardev_set_frontend(p->cd, port_can, port_rx, p);
    if (p->nd)
        uam_netdev_set_frontend(p->nd, port_ncan, port_nrx, NULL, p);
    if (p->in)
        uam_input_set_frontend(p->in, port_ican, port_irx, p);
}

static void port_destroy(uam_brick *b)
{
    port *p = UAM_CONTAINER_OF(uam_device_of(b), port, dev);
    if (p->cd)
        uam_chardev_set_frontend(p->cd, NULL, NULL, NULL);
    if (p->nd)
        uam_netdev_set_frontend(p->nd, NULL, NULL, NULL, NULL);
    if (p->in)
        uam_input_set_frontend(p->in, NULL, NULL, NULL);
}

static void port_save(uam_brick *b, uam_state_writer *w)
{
    port *p = UAM_CONTAINER_OF(uam_device_of(b), port, dev);
    uam_state_put_u32(w, p->n);
    uam_state_put_bytes(w, p->fifo, sizeof(p->fifo));
    uam_state_put_u32(w, p->flen);
    uam_state_put_u32(w, p->fpos);
    uam_state_put_bytes(w, p->frame, sizeof(p->frame));
    uam_state_put_u32(w, p->edges);
    uam_state_put_bool(w, p->epend);
    uam_state_put_signal(w, &p->irq);
    uam_state_put_signal(w, &p->out);
    if (p->in) {
        uam_state_put_u64(w, p->ihash);
        uam_state_put_u32(w, p->ibudget);
    }
}

static void port_restore(uam_brick *b, uam_state_reader *r)
{
    port *p = UAM_CONTAINER_OF(uam_device_of(b), port, dev);
    p->n = uam_state_get_u32(r);
    uam_state_get_bytes(r, p->fifo, sizeof(p->fifo));
    p->flen = uam_state_get_u32(r);
    p->fpos = uam_state_get_u32(r);
    uam_state_get_bytes(r, p->frame, sizeof(p->frame));
    p->edges = uam_state_get_u32(r);
    p->epend = uam_state_get_bool(r);
    uam_state_get_signal(r, &p->irq);
    uam_state_get_signal(r, &p->out);
    if (p->in) {
        p->ihash = uam_state_get_u64(r);
        p->ibudget = uam_state_get_u32(r);
    }
}

static const uam_device_ops port_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,port", .seal = port_seal,
               .destroy = port_destroy, .save = port_save, .restore = port_restore },
    .read = port_read, .write = port_write,
};

static port *port_new(uam_machine *m, const char *name)
{
    port *p = uam_device_new(m, name, sizeof(port), &port_ops);
    if (p) {
        uam_signal_init(&p->irq);
        uam_signal_init(&p->out);
        uam_line_out(&p->dev.brick, "irq", &p->irq);
        uam_line_out(&p->dev.brick, "out", &p->out);
        uam_line_in(&p->dev.brick, "in", port_in, p, 0);
    }
    return p;
}

/* ---- a link node on a hub (uam/link.h, REDESIGN 25.7) --------------------------------- */

#define NPAUSE 4
static const uint64_t pause_at[NPAUSE] = { 30000, 90000, 160000, 240000 };

#define HUB_PORTS 2
#define HUB_BURST 40

/* A hub of the test's own at the far end of a transport, keeping time as `sync` says: at a poll
 * the generator picks (at each the node waits in) it sends a few messages, two or a burst at a
 * time, and grants more. Its times are drawn around the node's: past ones on a loose hub, and on
 * every timed one many at the ticks the drives' and cards' own timers use, or
 * at the very tick the node waits at. With `drops` it goes
 * away after so many polls that gave. */
typedef struct hub {
    uam_link_node *n;
    gen            g;
    int            fd;
    unsigned       drops;
    uint64_t       granted;   /* a tick */
    uint32_t       seq;
} hub;

static bool hub_send(void *ctx, unsigned at, const uam_link_msg *m)
{
    (void)ctx; (void)at; (void)m;
    return true;
}
static int hub_fd(void *ctx) { return ((hub *)ctx)->fd; }
static void hub_report(void *ctx, uint64_t reached, uint64_t quiet, uint64_t received)
{
    (void)ctx; (void)reached; (void)quiet; (void)received;
}

static bool hub_poll(void *ctx, int timeout_ms)
{
    hub *h = ctx;
    const uam_link_sync sync = uam_link_node_sync(h->n);
    const uint64_t now = uam_clock_now(uam_link_node_clock(h->n));
    const bool waited = timeout_ms || (sync != UAM_LINK_FREE && h->granted <= now + 1);
    if (!gen_gives(&h->g) && !waited)
        return true;
    if (h->drops && h->g.given >= h->drops)
        return false;
    const unsigned n = ++h->g.given == 2 ? HUB_BURST : (unsigned)(rng_next(&h->g.rng) % 4);
    const uint64_t from = h->granted > now ? h->granted : now;
    uint64_t span = 1 + rng_next(&h->g.rng) % 3000;
    for (unsigned i = 0; i < NPAUSE; i++)   /* some grants end where the runs are cut */
        if (from < pause_at[i] && pause_at[i] < from + span && rng_next(&h->g.rng) & 1)
            span = pause_at[i] - from;
    for (unsigned i = 0; i < n; i++) {
        uint8_t b[48];
        const size_t len = rng_next(&h->g.rng) % (sizeof(b) + 1);
        for (size_t k = 0; k < len; k++)
            b[k] = (uint8_t)rng_next(&h->g.rng);
        uint64_t t = from + rng_next(&h->g.rng) % span;
        if (sync == UAM_LINK_LOOSE && rng_next(&h->g.rng) & 1)
            t = now + rng_next(&h->g.rng) % 40 - (now > 20 ? 20 : now);
        else if (rng_next(&h->g.rng) % 4 == 0)
            t = from;               /* due as it comes, where the node waited there */
        else if (rng_next(&h->g.rng) & 1)
            t = from + (613 - from % 613) < from + span ? from + (613 - from % 613) : from;
        const uam_link_msg m = { .time = uam_link_node_from_ticks(h->n, t),
                                 .key = rng_next(&h->g.rng) % 3, .src = 1, .seq = h->seq++,
                                 .len = (uint32_t)len, .data = b };
        uam_link_node_input(h->n, (unsigned)(rng_next(&h->g.rng) % HUB_PORTS), &m);
    }
    h->granted = from + span;
    if (sync != UAM_LINK_FREE)
        uam_link_node_grant(h->n, uam_link_node_from_ticks(h->n, h->granted));
    return true;
}

static const uam_link_transport hub_ops = {
    .type = "test-hub", .send = hub_send, .report = hub_report, .fd = hub_fd, .poll = hub_poll,
};

/* The device on the node's ports: what came, when and in which order goes into its sum. It has
 * no room for 300 ticks after every fourth message, and wakes its machine through the port
 * device's line. It sends what it took back. */
typedef struct lnkdev {
    uam_device     dev;
    uam_link_port *lp[HUB_PORTS];
    port          *to;
    uam_timer      t;
    uint32_t       n, events;
    bool           full;
    uint64_t       sum;
} lnkdev;

static lnkdev *lnk_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), lnkdev, dev); }

static void lnk_mix(lnkdev *t, uint64_t v) { t->sum = (t->sum ^ v) * UINT64_C(0x100000001b3); }

static bool lnk_can(void *ctx) { return !((lnkdev *)ctx)->full; }

static void lnk_rx(lnkdev *t, unsigned i, const uam_link_msg *m)
{
    lnk_mix(t, uam_device_now(&t->dev));
    lnk_mix(t, i | (uint64_t)m->flags << 8);
    lnk_mix(t, m->time);
    for (uint32_t k = 0; k < m->len; k++)
        lnk_mix(t, m->data[k]);
    if (++t->n % 4 == 0) {
        t->full = true;
        uam_clock_arm(uam_device_clock(&t->dev), &t->t, uam_device_now(&t->dev) + 300);
    }
    uam_link_send(t->lp[i], 0, 0, UAM_LINK_DATA, m->data, m->len);
    port_in(t->to, 0, 1);
}
static void lnk_rx0(void *ctx, const uam_link_msg *m) { lnk_rx(ctx, 0, m); }
static void lnk_rx1(void *ctx, const uam_link_msg *m) { lnk_rx(ctx, 1, m); }

static void lnk_event(void *ctx, uam_link_event ev)
{
    lnkdev *t = ctx;
    t->events++;
    lnk_mix(t, uam_device_now(&t->dev) ^ (uint64_t)ev << 56);
    port_in(t->to, 0, 1);
}

static void lnk_room(void *ctx)
{
    lnkdev *t = ctx;
    t->full = false;
    for (unsigned i = 0; i < HUB_PORTS; i++)
        uam_link_accept_input(t->lp[i]);
}
static void lnk_save(uam_brick *b, uam_state_writer *w)
{
    lnkdev *t = lnk_of(b);
    uam_state_put_timer(w, &t->t);
    uam_state_put_u32(w, t->n);
    uam_state_put_u32(w, t->events);
    uam_state_put_bool(w, t->full);
    uam_state_put_u64(w, t->sum);
}
static void lnk_restore(uam_brick *b, uam_state_reader *r)
{
    lnkdev *t = lnk_of(b);
    uam_state_get_timer(r, &t->t);
    t->n = uam_state_get_u32(r);
    t->events = uam_state_get_u32(r);
    t->full = uam_state_get_bool(r);
    t->sum = uam_state_get_u64(r);
}
static const uam_device_ops lnk_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,links", .save = lnk_save,
               .restore = lnk_restore },
};

/* ---- a device with a drive (uam/media.h) ------------------------------------------------ */

/* Reads and writes by itself, a request every 613 ticks that takes 700, so that most changes
 * find some waiting: what came back and how each ended go into its sum. With `quiet` it asks
 * for nothing and arms nothing (a machine asleep). */
typedef struct unit {
    uam_device dev;
    uam_media  a, spare;     /* spare: only of opts.drives == 2 */
    uam_timer  t;
    bool       quiet;
    uint32_t   n;
    uint64_t   sum, changes;
} unit;

static unit *unit_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), unit, dev); }

static void unit_done(void *ctx, uint32_t tag, uam_status st, const uint8_t *data, uint32_t len)
{
    unit *u = ctx;
    u->sum = (u->sum ^ tag ^ (uint64_t)st << 32) * UINT64_C(0x100000001b3);
    for (uint32_t i = 0; i < len; i += 64)
        u->sum = (u->sum ^ data[i]) * UINT64_C(0x100000001b3);
}

static void unit_changed(void *ctx, uam_blockdev *now)
{
    unit *u = ctx;
    u->changes++;
    unit_done(u, now ? (uint32_t)now->sectors : 0, UAM_OK, NULL, 0);
}

static void unit_fire(void *ctx)
{
    unit *u = ctx;
    uint8_t s[512];
    memset(s, (int)(u->n * 7 + 1), sizeof(s));
    const uint64_t lba = u->n % 5;
    const uam_status st = u->n & 1 ? uam_media_read(&u->a, u->n, lba, 2)
                                   : uam_media_write(&u->a, u->n, lba, s, 1);
    if (st != UAM_OK)
        unit_done(u, u->n, st, NULL, 0);
    u->n++;
    uam_clock_arm(uam_device_clock(&u->dev), &u->t, uam_device_now(&u->dev) + 613);
}

static void unit_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    unit *u = unit_of(b);
    uam_media_cancel(&u->a);
    if (!u->quiet)
        uam_clock_arm(uam_device_clock(&u->dev), &u->t, uam_device_now(&u->dev) + 613);
}
static void unit_save(uam_brick *b, uam_state_writer *w)
{
    unit *u = unit_of(b);
    uam_state_put_timer(w, &u->t);
    uam_state_put_u32(w, u->n);
    uam_state_put_u64(w, u->sum);
    uam_state_put_u64(w, u->changes);
    uam_media_save(&u->a, w);
}
static void unit_restore(uam_brick *b, uam_state_reader *r)
{
    unit *u = unit_of(b);
    uam_state_get_timer(r, &u->t);
    u->n = uam_state_get_u32(r);
    u->sum = uam_state_get_u64(r);
    u->changes = uam_state_get_u64(r);
    uam_media_restore(&u->a, r);
}
static const uam_device_ops unit_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,unit", .reset = unit_reset,
               .save = unit_save, .restore = unit_restore },
};

/* The drive "disk.a" of machine m, with media mN-x (in at power-on) and mN-y; `order` 1: y
 * declared first; `drives` 2: a second drive "disk.b", never used. */
static unit *unit_make(uam_machine *m, unsigned i, bool quiet, unsigned order, unsigned drives)
{
    unit *u = uam_device_new(m, "disk", sizeof(*u), &unit_ops);
    CHECK(u, "the unit");
    uam_timer_init(&u->t, unit_fire, u);
    u->quiet = quiet;
    uam_media_init(&u->a, &u->dev, "a", 512, unit_done, unit_changed, u);
    uam_media_set_latency(&u->a, 700, 0);
    for (unsigned k = 0; k < 2; k++) {
        const bool y = k ^ order;
        char name[16];
        snprintf(name, sizeof(name), "m%u-%c", i, y ? 'y' : 'x');
        uam_blockdev *bd = uam_blockdev_create_memory(uam_machine_world(m), name, y ? 5 : 8, 512);
        CHECK(bd && uam_media_declare(&u->a, bd, !y) == UAM_OK, "a medium");
    }
    if (drives > 1)
        uam_media_init(&u->spare, &u->dev, "b", 512, unit_done, NULL, u);
    return u;
}

/* ---- the floppy controller, worked by a device (opts.floppy) ---------------------------- */

#define FDC_BASE 0xD020u

/* Every 613 ticks one step: the disk-change flag, then what the controller's status asks for (a
 * part of a sector in or out, a result, the next command of a read, a step and a write). All
 * that is read goes into its sum. */
typedef struct pilot {
    uam_device dev;
    uam_timer  t;
    bool       quiet;
    uint32_t   n;
    uint64_t   sum;
} pilot;

static pilot *pilot_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), pilot, dev); }

static atomic_bool fdc_refused;   /* an access of a pilot's, on whichever thread runs its machine */

static uint8_t fdc_rd(pilot *p, unsigned at)
{
    uint64_t v = 0;
    if (uam_space_read(uam_machine_space(p->dev.brick.machine), FDC_BASE + at, 1, UAM_ACC_LE, &v)
        != UAM_OK)
        atomic_store(&fdc_refused, true);
    p->sum = (p->sum ^ v ^ at << 8) * UINT64_C(0x100000001b3);
    return (uint8_t)v;
}
static void fdc_wr(pilot *p, unsigned at, uint8_t v)
{
    if (uam_space_write(uam_machine_space(p->dev.brick.machine), FDC_BASE + at, 1, UAM_ACC_LE, v)
        != UAM_OK)
        atomic_store(&fdc_refused, true);
}

static void pilot_fire(void *ctx)
{
    pilot *p = ctx;
    const uint8_t cyl = (uint8_t)(p->n % 3), sec = (uint8_t)(1 + p->n % 5);
    const uint8_t cmds[4][9] = {
        { 0x46, 0, cyl, 0, sec, 2, sec, 0x1B, 0xFF }, { 0x0F, 0, cyl },
        { 0x45, 0, cyl, 0, sec, 2, sec, 0x1B, 0xFF }, { 0x04, 0 },
    };
    static const uint8_t len[4] = { 9, 3, 9, 2 };
    if (!p->n++) {   /* out of reset, no DMA */
        fdc_wr(p, 2, 0x0C);
        fdc_wr(p, 5, 0x03), fdc_wr(p, 5, 0xDF), fdc_wr(p, 5, 0x03);
    }
    fdc_rd(p, 7);
    const uint8_t msr = fdc_rd(p, 4);
    for (unsigned i = 0; i < 200 && (msr & 0x20) && fdc_rd(p, 4) == msr; i++) {   /* data */
        if (msr & 0x40)
            fdc_rd(p, 5);
        else
            fdc_wr(p, 5, (uint8_t)(p->n + i));
    }
    for (unsigned i = 0; i < 10 && (msr & 0xF0) == 0xD0 && (fdc_rd(p, 4) & 0x40); i++)
        fdc_rd(p, 5);
    if (msr == 0x80)
        for (unsigned i = 0, k = p->n % 4; i < len[k]; i++)
            fdc_wr(p, 5, cmds[k][i]);
    uam_clock_arm(uam_device_clock(&p->dev), &p->t, uam_device_now(&p->dev) + 613);
}

static void pilot_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    pilot *p = pilot_of(b);
    p->n = 0;
    p->sum = 0;
    if (!p->quiet)
        uam_clock_arm(uam_device_clock(&p->dev), &p->t, uam_device_now(&p->dev) + 613);
}
static void pilot_save(uam_brick *b, uam_state_writer *w)
{
    pilot *p = pilot_of(b);
    uam_state_put_timer(w, &p->t);
    uam_state_put_u32(w, p->n);
    uam_state_put_u64(w, p->sum);
}
static void pilot_restore(uam_brick *b, uam_state_reader *r)
{
    pilot *p = pilot_of(b);
    uam_state_get_timer(r, &p->t);
    p->n = uam_state_get_u32(r);
    p->sum = uam_state_get_u64(r);
}
static const uam_device_ops pilot_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,pilot", .reset = pilot_reset,
               .save = pilot_save, .restore = pilot_restore },
};

/* Machine m's controller "fdc" at FDC_BASE with two disks of other sizes for drive a (the first
 * in at power-on), and its pilot. The drive. */
static uam_media *floppy_make(uam_machine *m, unsigned i, bool quiet)
{
    uam_space *sp = uam_machine_space(m);
    uam_device *dma = uam_i8237_create(m, "dma", sp), *fdc = uam_fdc_create(m, "fdc");
    pilot *p = uam_device_new(m, "pilot", sizeof(*p), &pilot_ops);
    CHECK(dma && fdc && p && uam_port_join_named(m, "fdc:dma", "dma:ch2") == UAM_OK
          && uam_space_map_device(sp, uam_fdc_regs(fdc), FDC_BASE, 6, NULL) == UAM_OK
          && uam_space_map_device(sp, uam_fdc_dir(fdc), FDC_BASE + 7, 1,
                                  &(uam_map_attrs){ .name = "fdc-dir" }) == UAM_OK, "a controller");
    uam_timer_init(&p->t, pilot_fire, p);
    p->quiet = quiet;
    for (unsigned k = 0; k < 2; k++) {
        char name[16];
        uint8_t s[512];
        snprintf(name, sizeof(name), "f%u-%c", i, k ? 'y' : 'x');
        uam_blockdev *bd = uam_blockdev_create_memory(uam_machine_world(m), name, k ? 360 : 320, 512);
        for (unsigned n = 0; bd && n < 32; n++) {
            memset(s, (int)(n + 64 * k + 1), sizeof(s));
            CHECK(uam_blockdev_write(bd, n, s, 1) == UAM_OK, "its contents");
        }
        CHECK(bd && uam_fdc_declare(fdc, 0, bd, !k) == UAM_OK, "a disk");
    }
    return uam_fdc_drive(fdc, 0);
}

/* ---- the machines --------------------------------------------------------------------- */

/* At 0x0400: take a byte (mixed with the time of a read into $10, which drives the output
 * line, stored at $0200 + $11), a frame's byte (summed into $12, counted in $13), count a
 * pass in $14, drain the scripted port at 0xD010 into $15, the other machine's changes into
 * $16, and again. */
static const uint8_t program[] = {
    0xAD, 0x00, 0xD0,   /* 0400 LDA $D000 */
    0x29, 0x01,         /* 0403 AND #1 */
    0xF0, 0x15,         /* 0405 BEQ 041C */
    0xAD, 0x01, 0xD0,   /* 0407 LDA $D001 */
    0x4D, 0x04, 0xD0,   /* 040A EOR $D004 */
    0x18,               /* 040D CLC */
    0x65, 0x10,         /* 040E ADC $10 */
    0x85, 0x10,         /* 0410 STA $10 */
    0x8D, 0x08, 0xD0,   /* 0412 STA $D008 (the output line) */
    0xA6, 0x11,         /* 0415 LDX $11 */
    0x9D, 0x00, 0x02,   /* 0417 STA $0200,X */
    0xE6, 0x11,         /* 041A INC $11 */
    0xAD, 0x00, 0xD0,   /* 041C LDA $D000 */
    0x29, 0x02,         /* 041F AND #2 */
    0xF0, 0x0A,         /* 0421 BEQ 042D */
    0xAD, 0x02, 0xD0,   /* 0423 LDA $D002 */
    0x18,               /* 0426 CLC */
    0x65, 0x12,         /* 0427 ADC $12 */
    0x85, 0x12,         /* 0429 STA $12 */
    0xE6, 0x13,         /* 042B INC $13 */
    0xE6, 0x14,         /* 042D INC $14 */
    0xAD, 0x11, 0xD0,   /* 042F LDA $D011 (the scripted port's byte, 0 when none) */
    0x18,               /* 0432 CLC */
    0x65, 0x15,         /* 0433 ADC $15 */
    0x85, 0x15,         /* 0435 STA $15 */
    0xAD, 0x05, 0xD0,   /* 0437 LDA $D005 (the other machine's changes) */
    0x85, 0x16,         /* 043A STA $16 */
    0x4C, 0x00, 0x04,   /* 043C JMP 0400 */
};

/* A 65C02 asleep: at 0x0400 CLI, then WAI for ever; its interrupt (0x0500) drains the port's
 * bytes as above (driving the output line with each), adds the other machine's changes into
 * $16, and returns to sleep. */
static const uint8_t sleeper[] = {
    0x58,               /* 0400 CLI */
    0xCB,               /* 0401 WAI */
    0x4C, 0x01, 0x04,   /* 0402 JMP 0401 */
};
static const uint8_t sleeper_irq[] = {
    0xAD, 0x00, 0xD0,   /* 0500 LDA $D000 */
    0x29, 0x01,         /* 0503 AND #1 */
    0xF0, 0x11,         /* 0505 BEQ 0518 */
    0xAD, 0x01, 0xD0,   /* 0507 LDA $D001 */
    0x4D, 0x04, 0xD0,   /* 050A EOR $D004 */
    0x18,               /* 050D CLC */
    0x65, 0x10,         /* 050E ADC $10 */
    0x85, 0x10,         /* 0510 STA $10 */
    0x8D, 0x08, 0xD0,   /* 0512 STA $D008 */
    0x4C, 0x00, 0x05,   /* 0515 JMP 0500 */
    0xAD, 0x05, 0xD0,   /* 0518 LDA $D005 */
    0x18,               /* 051B CLC */
    0x65, 0x16,         /* 051C ADC $16 */
    0x85, 0x16,         /* 051E STA $16 */
    0x40,               /* 0520 RTI */
};
/* With a slot the program goes on here before it begins again: at 0x0440 what the card in it
 * wrote to its memory last ($CFFC) into $18, its id ($B000) into $19. */
static const uint8_t slot_part[] = {
    0xAD, 0xFC, 0xCF,   /* 0440 LDA $CFFC */
    0x18,               /* 0443 CLC */
    0x65, 0x18,         /* 0444 ADC $18 */
    0x85, 0x18,         /* 0446 STA $18 */
    0xAD, 0x00, 0xB0,   /* 0448 LDA $B000 */
    0x18,               /* 044B CLC */
    0x65, 0x19,         /* 044C ADC $19 */
    0x85, 0x19,         /* 044E STA $19 */
    0x4C, 0x00, 0x04,   /* 0450 JMP 0400 */
};
/* opts.full: at 0x0400 the time of a read is added into $10 for ever and no byte is taken: the
 * streams fill and stay full. */
static const uint8_t taker_of_none[] = {
    0xAD, 0x04, 0xD0,   /* 0400 LDA $D004 */
    0x65, 0x10,         /* 0403 ADC $10 */
    0x85, 0x10,         /* 0405 STA $10 */
    0x4C, 0x00, 0x04,   /* 0407 JMP 0400 */
};
static const uint8_t vectors[] = { 0x00, 0x04, 0x00, 0x05 };   /* FFFC reset, FFFE irq */

typedef enum { CLOCK_INSN, CLOCK_UNIT, CLOCK_CYCLE } clock_kind;
static const char *const kind_name[] = { "instruction clock", "cycle clock, unit cost",
                                         "cycle clock, cost table" };

/* The shape of a world: one machine of one hart, of two harts in rounds, two machines
 * busy, two of which the second sleeps. */
typedef enum { SHAPE_ONE, SHAPE_HARTS, SHAPE_PAIR, SHAPE_SLEEPER } shape_kind;
static const char *const shape_name[] = { "one hart", "two harts in rounds",
                                          "a world of two", "a world of two, one asleep" };

static FILE *log_file;
static int   saved_stderr;

/* What is logged from here on (up to `lvl`) goes to a file; log_release gives it. */
static void log_capture(uam_log_level lvl)
{
    fflush(stderr);
    log_file = tmpfile();
    saved_stderr = dup(2);
    dup2(fileno(log_file), 2);
    uam_log_set_threshold(lvl);
}

static const char *log_release(void)
{
    static char buf[4096];
    fflush(stderr);
    uam_log_set_threshold(UAM_LOG_ERROR);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    const size_t n = fread(buf, 1, sizeof(buf) - 1, log_file);
    buf[n] = 0;
    fclose(log_file);
    return buf;
}

struct rig;
static void hand_tick(void *ctx);
static void tool_tick(void *ctx);

typedef struct rig {
    uam_world   *w;
    uam_slot    *slot[2];   /* opts.slot */
    unit        *unit[2];   /* opts.drives */
    uam_media   *drive[2];  /* theirs, or opts.floppy's */
    bool         hand;      /* asks for changes of them from outside */
    bool         pester;    /* at every poll, of the last */
    gen          hg;
    unsigned     nm;
    bool         cut;       /* opts.cut */
    uam_machine *m[2];
    live_cd     *cd[2];
    live_nd     *nd;
    live_in     *in;        /* opts.input: machine 0's input stream (NULL: none) */
    uam_input   *tin[2];    /* opts.tool: each machine's, which a tool enters into */
    gen          tg;
    uam_chardev *script;
    uam_host    *host;
    int          pipe[2];
    hub          hub;       /* opts.link: the last machine's node, and its device */
    lnkdev      *tail;
    int          hub_pipe[2];   /* always readable */
} rig;

typedef enum { PLACE_NONE, PLACE_RECORDER, PLACE_REPLAYER } place_kind;

typedef struct opts {
    clock_kind  k;
    bool        jit;
    shape_kind  shape;
    bool        threads;     /* the threaded runner (a world of two; replays only) */
    const char *script;      /* the scripted stream's text (NULL: "abc") */
    bool        extra;       /* a further device: another brick list */
    bool        input;       /* a live input stream too, taken by the first machine's port */
    bool        tool;        /* an input stream in each machine that a tool enters into, at the
                              * host's polls and between runs (pester: at every poll, the last) */
    const char *disk;        /* a store "disk" of this image, taken by the port */
    unsigned    disk_flags;  /* UAM_BLK_* */
    bool        slot;        /* a slot in each machine */
    unsigned    drives;      /* a device with that many drives in each */
    bool        floppy;      /* a floppy controller in each, in a unit's place */
    bool        shuffled;    /* ... whose occupants (its media) are declared the other way round */
    bool        still;       /* ... that no hand changes */
    bool        pester;      /* ... of the last machine, changed at every poll of the host */
    bool        timed;       /* one hart, its bus timed (CLOCK_CYCLE) */
    unsigned    link;        /* a link node of the last machine on a hub: 1 + a uam_link_sync */
    unsigned    drops;       /* ... which goes away after so many polls that gave */
    uint64_t    latency;     /* ... its first port's, in ps (0: 50 us) */
    unsigned    calls;       /* a second hart in each machine whose calls an instrument answers:
                              * 1 + a caller_kind */
    bool        full;        /* the guest takes no input: the streams stay full */
    bool        cut;         /* each run cut once more before each pause point, where host
                              * timing has it (run_to) */
    place_kind  place;
    const char *log;
} opts;

static uam_recorder *g_rec;
static uam_replayer *g_rep;

static const uint64_t HZ = 1000000;
static const uint64_t CROSS_PS = 40000000;   /* 40 ticks of a machine */

#define SLOT_BASE 0xB000u

/* A slot at SLOT_BASE: "card", which counts by itself into its memory every 977 ticks, and
 * "card2", which arms nothing (a machine asleep with it in has no timer), in at power-on. */
static uam_slot *slot_make(uam_machine *m, uam_space *sp, bool shuffled)
{
    uam_slot *s = uam_slot_add(m, "slot0");
    uam_device *c[2] = { test_card_create(m, "card", 1), test_card_create(m, "card2", 2) };
    CHECK(s && c[0] && c[1], "the slot and its cards");
    test_card_autorun(c[0], 977);
    for (unsigned k = 0; k < 2; k++) {
        uam_device *d = c[k ^ shuffled];
        const char *ram = k ^ shuffled ? "card2-ram" : "card-ram";
        test_card_memory(d, sp, SLOT_BASE + TEST_CARD_RAM_SIZE);
        CHECK(uam_space_map_ram_ex(sp, ram, SLOT_BASE + TEST_CARD_RAM_SIZE, TEST_CARD_RAM_SIZE,
                                   &(uam_map_attrs){ .disabled = true }, NULL) == UAM_OK
              && uam_slot_occupant(s, d) == UAM_OK
              && uam_slot_map(s, d, sp, SLOT_BASE, TEST_CARD_SIZE, NULL) == UAM_OK
              && uam_slot_region(s, d, sp, ram) == UAM_OK, "an occupant");
    }
    CHECK(uam_slot_initial(s, c[1]) == UAM_OK, "what is in");
    return s;
}

/* "caller": a hart that calls in a loop, and the instrument that answers most of its calls
 * (calls.h). What it gives the guest is folded from the bytes the 6502 keeps of its input and the
 * machine's time, into a state of its own, so that it tells one input, or a handler that was
 * not run again, from another. An RV32's ecall traps, every seventh declined, to a vector that
 * skips it; a 6502's BRK and a Z80's RST do not (REDESIGN 26.16, S2), and are all answered (what
 * they would enter is the first hart's memory). */
#define CALLER 0xE100u
typedef enum { CALLER_RV32, CALLER_6502, CALLER_Z80 } caller_kind;
typedef struct caller { uam_machine *m; uint32_t kept; caller_kind k; } caller;
static caller callers[2];

static uam_call_verdict caller_serve(void *ctx, uam_hart *h, uam_call *c)
{
    caller *k = ctx;
    uint64_t n, v = 0;
    static const char *const in[] = { "a0", "x", "bc" }, *const out[] = { "a1", "a", "hl" };
    static const uint32_t mask[] = { 0xFFFFFFFFu, 0xFF, 0xFFFF };
    CHECK(uam_hart_reg_read(h, in[k->k], &n) == UAM_OK, "what the caller asks");
    if (k->k == CALLER_RV32 && n % 7 == 0)
        return UAM_CALL_DECLINED;
    for (unsigned a = 0; a < 0x20; a += 4) {
        uam_space_read(uam_machine_space(k->m), a, 4, UAM_ACC_LE, &v);
        k->kept = (k->kept ^ (uint32_t)v) * 0x01000193u;
    }
    k->kept += (uint32_t)uam_clock_now(uam_machine_clock(k->m));
    uam_hart_reg_write(h, out[k->k], (k->kept + (uint32_t)n) & mask[k->k]);
    c->cycles = k->kept % 20;
    return UAM_CALL_ANSWERED;
}
static void caller_save(void *ctx, uam_state_writer *w) { uam_state_put_u32(w, ((caller *)ctx)->kept); }
static void caller_restore(void *ctx, uam_state_reader *r) { ((caller *)ctx)->kept = uam_state_get_u32(r); }

static void caller_make(uam_machine *m, unsigned i, const opts *o)
{
    static const uam_isa *const isas[] = { &uam_isa_rv32, &uam_isa_m6502, &uam_isa_z80 };
    const caller_kind k = (caller_kind)(o->calls - 1);
    uam_hart *h = uam_machine_add_hart(m, "caller", isas[k]);
    CHECK(h, "the caller");
    if (o->k != CLOCK_INSN) {
        uam_clock *hc = uam_cycle_clock(m, "caller.clock", uam_machine_clock(m), 1, 1);
        CHECK(hc && uam_hart_set_clock(h, hc) == UAM_OK
                  && uam_hart_set_unit_cost(h, o->k == CLOCK_UNIT) == UAM_OK, "its clock");
    }
    uam_hart_set_reset_pc(h, CALLER);
    callers[i] = (caller){ .m = m, .k = k };
    uam_instrument *s = uam_calls_create(m, "calls0", uam_hart_brick(h), &(uam_calls_config){
        .fn = caller_serve, .ctx = &callers[i], .max_cycles = 19, .save = caller_save,
        .restore = caller_restore });
    CHECK(s && uam_instrument_save_as(s, "calls0") == UAM_OK, "the instrument");
}

static void caller_load(uam_machine *m, caller_kind k8)
{
    /* loop: inx; brk 42; sta E200; jmp loop -- loop: inc bc; rst 10; ld (E200),hl; jp loop */
    static const uint8_t m65[] = { 0xE8, 0x00, 0x42, 0x8D, 0x00, 0xE2, 0x4C, 0x00, 0xE1 },
                         z80[] = { 0x03, 0xD7, 0x22, 0x00, 0xE2, 0xC3, 0x00, 0xE1 };
    if (k8 != CALLER_RV32) {
        uam_space_load_bytes(uam_machine_space(m), CALLER, k8 == CALLER_6502 ? m65 : z80,
                             k8 == CALLER_6502 ? sizeof m65 : sizeof z80);
        return;
    }
    /* la t0, 40; csrw mtvec, t0; lui s1, 0xE; loop: addi a0, a0, 1; ecall;
     * add s0, s0, a1; sw s0, 0x200(s1); j loop; (nop) -- 40: csrr t0, mepc; addi t0, t0, 4;
     * csrw mepc, t0; mret */
    static const uint32_t code[] = {
        0x0000E2B7, 0x12828293, 0x30529073, 0x0000E4B7, 0x00150513, 0x00000073, 0x00B40433,
        0x2084A023, 0xFF1FF06F, 0x00000013, 0x341022F3, 0x00428293, 0x34129073, 0x30200073,
    };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(code); k++)
        uam_space_write(uam_machine_space(m), CALLER + 4 * k, 4, UAM_ACC_LE, code[k]);
}

/* Machine m's node "n0" with two ports, connected to the test's hub (a replay: to the replay). */
static void lnk_make(rig *g, uam_machine *m, port *to, const opts *o)
{
    uam_link_node *n = g->hub.n = uam_link_node_create("n0");
    lnkdev *t = g->tail = uam_device_new(m, "links", sizeof(lnkdev), &lnk_ops);
    CHECK(n && t, "the node and its device");
    t->to = to;
    uam_timer_init(&t->t, lnk_room, t);
    t->lp[0] = uam_link_node_add_port(n, "p0", "b", o->latency ? o->latency : 50000000);
    t->lp[1] = uam_link_node_add_port(n, "p1", "b", 20000000);
    uam_link_port_set_frontend(t->lp[0], lnk_can, lnk_rx0, lnk_event, t);
    uam_link_port_set_frontend(t->lp[1], lnk_can, lnk_rx1, lnk_event, t);
    CHECK(uam_link_node_bind(n, m, HZ) == UAM_OK, "bound");
    g->hub.fd = g->hub_pipe[0];
    g->hub.drops = o->drops;
    gen_seed(&g->hub.g, 9);
    if (g_rep) {
        CHECK(uam_replayer_connect(g_rep, n) != UAM_ERR_NOMEM, "connected to the replay");
    } else {
        uam_link_node_set_sync(n, (uam_link_sync)(o->link - 1), UAM_LINK_UNIT_HZ);
        uam_link_node_set_transport(n, &hub_ops, &g->hub);
    }
}

static void machine_make(rig *g, unsigned i, const opts *o)
{
    const bool sleeper_m = o->shape == SHAPE_SLEEPER && i == 1;
    uam_machine *m = g->m[i] = uam_machine_new(g->w, g->nm == 1 ? "main" : i ? "b" : "a");
    const unsigned nh = o->shape == SHAPE_HARTS ? 2 : 1;
    uam_space *sp = uam_machine_space(m);
    /* (below a slot's card: what the program reads with none in) */
    CHECK(uam_space_map_ram_ex(sp, "ram", 0, 0xD000, &(uam_map_attrs){ .prio = o->slot ? -1 : 0 },
                               NULL) == UAM_OK, "ram");
    CHECK(uam_space_map_ram(sp, "high", 0xE000, 0x2000) == UAM_OK, "high ram");
    uam_clock *root = uam_machine_clock(m);
    if (o->k != CLOCK_INSN || g->nm > 1)
        CHECK(uam_clock_set_hz(root, HZ) == UAM_OK, "the clock");
    for (unsigned h = 0; h < nh; h++) {
        char name[16], cname[24];
        snprintf(name, sizeof(name), "hart%u", h);
        snprintf(cname, sizeof(cname), "hart%u.clock", h);
        uam_hart *hart = uam_machine_add_hart(m, name, &uam_isa_m6502);
        CHECK(hart && uam_m6502_configure(hart, sleeper_m ? &uam_m6502_w65c02
                                                          : &uam_m6502_nmos) == UAM_OK, "hart");
        if (o->k != CLOCK_INSN) {
            uam_clock *hc = uam_cycle_clock(m, cname, root, 1, 1);
            CHECK(hc && uam_hart_set_clock(hart, hc) == UAM_OK, "the hart on a cycle clock");
            CHECK(uam_hart_set_unit_cost(hart, o->k == CLOCK_UNIT) == UAM_OK, "unit cost");
            if (o->timed)
                CHECK(uam_hart_set_bus_timing(hart, true) == UAM_OK, "the bus timed");
        }
    }
    if (o->calls)
        caller_make(m, i, o);
    char tty[8];
    snprintf(tty, sizeof(tty), i ? "tty%u" : "tty", i);
    g->cd[i] = uam_chardev_new(g->w, tty, sizeof(live_cd), &live_cd_ops);
    CHECK(g->cd[i], "the chardev");
    gen_seed(&g->cd[i]->g, 1 + 2 * i);
    g->cd[i]->fd = sleeper_m ? g->pipe[0] : -1;
    port *p = port_new(m, "port");
    port *q = port_new(m, "sport");
    CHECK(p && q, "the ports");
    p->cd = &g->cd[i]->cd;
    if (i == 0) {
        g->nd = uam_netdev_new(g->w, "net", sizeof(live_nd), &live_nd_ops);
        g->script = uam_chardev_open(g->w, "script", o->script ? o->script : "string:abc");
        CHECK(g->nd && g->script, "the streams");
        gen_seed(&g->nd->g, 2);
        p->nd = &g->nd->nd;
        q->cd = g->script;
        if (o->input) {
            g->in = uam_input_new(g->w, "keys", sizeof(live_in), &live_in_ops);
            CHECK(g->in, "the input stream");
            gen_seed(&g->in->g, 3);
            p->in = &g->in->in;
        }
    }
    if (o->tool) {
        char hands[16];
        snprintf(hands, sizeof(hands), "hands%u", i);
        p->in = g->tin[i] = uam_input_tool_open(g->w, hands);
        CHECK(p->in, "the tool's stream");
    }
    CHECK(uam_space_map_device(sp, &p->dev, 0xD000, 0x10, NULL) == UAM_OK, "map the port");
    CHECK(uam_space_map_device(sp, &q->dev, 0xD010, 0x10, NULL) == UAM_OK, "map the sport");
    if (sleeper_m)
        CHECK(uam_wire_named(m, "port:irq", "hart0:irq0") == UAM_OK, "the sleeper's interrupt");
    if (o->disk && i == 0) {
        uam_blockdev *bd = uam_blockdev_open_file(g->w, "disk", o->disk, 512, o->disk_flags);
        CHECK(bd && uam_backend_take(&bd->backend, &p->dev.brick) == UAM_OK, "the disk");
    }
    if (o->slot)
        g->slot[i] = slot_make(m, sp, o->shuffled);
    if (o->drives)
        g->unit[i] = unit_make(m, i, sleeper_m, o->shuffled, o->drives);
    g->drive[i] = o->floppy ? floppy_make(m, i, sleeper_m) : o->drives ? &g->unit[i]->a : NULL;
    if (o->link && i == g->nm - 1)
        lnk_make(g, m, p, o);
    if (o->extra && i == 0)
        CHECK(uam_device_new(m, "extra", sizeof(port), &port_ops) != NULL, "the extra");
    uam_machine_set_reset_pc(m, 0x0400);
}

/* After the world. */
static void links_free(rig *g)
{
    if (!g->hub.n)
        return;
    uam_link_node_destroy(g->hub.n);
    close(g->hub_pipe[0]);
    close(g->hub_pipe[1]);
}

/* Built, sealed, the programs loaded and every hart reset to them, the host loop attached
 * (not on threads); the recorder or replayer placed before sealing. false: sealing refused
 * (the rig freed). */
static bool rig_make(rig *g, const opts *o)
{
    memset(g, 0, sizeof(*g));
    g->pipe[0] = g->pipe[1] = -1;
    g->cut = o->cut;
    g_rec = NULL;
    g_rep = NULL;
    g->w = uam_world_new();
    g->nm = o->shape >= SHAPE_PAIR ? 2 : 1;
    if (o->shape == SHAPE_SLEEPER) {
        /* (with a slot it stays quiet: the machine then parks, and a change wakes it) */
        CHECK(pipe(g->pipe) == 0 && (o->slot || o->drives || o->floppy || o->tool || write(g->pipe[1], "x", 1) == 1),
              "the sleeper's descriptor");
    }
    g->hub_pipe[0] = g->hub_pipe[1] = -1;
    if (o->link)
        CHECK(pipe(g->hub_pipe) == 0 && write(g->hub_pipe[1], "x", 1) == 1, "the hub's descriptor");
    if (o->place == PLACE_REPLAYER)   /* (before the links, which it connects) */
        g_rep = uam_world_add_replayer(g->w, "rep", o->log);
    for (unsigned i = 0; i < g->nm; i++)
        machine_make(g, i, o);
    if (g->nm > 1) {
        CHECK(uam_wire_cross_named(g->w, "a/port:out", "b/port:in", CROSS_PS) == UAM_OK, "a to b");
        CHECK(uam_wire_cross_named(g->w, "b/port:out", "a/port:in", CROSS_PS) == UAM_OK, "b to a");
    }
    if (o->threads)
        CHECK(uam_world_add_threaded_runner(g->w, "runner", NULL) != NULL, "the threaded runner");
    if (o->place == PLACE_RECORDER)
        CHECK((g_rec = uam_world_add_recorder(g->w, "rec", o->log)) != NULL, "the recorder");
    if (uam_world_seal(g->w) != UAM_OK) {
        uam_world_free(g->w);
        g->w = NULL;
        links_free(g);
        if (g->pipe[0] >= 0) {
            close(g->pipe[0]);
            close(g->pipe[1]);
        }
        return false;
    }
    for (unsigned i = 0; i < g->nm; i++) {
        uam_bus *bus = uam_machine_bus(g->m[i]);
        if (o->shape == SHAPE_SLEEPER && i == 1) {
            uam_bus_load_bytes(bus, 0x0400, sleeper, sizeof(sleeper));
            uam_bus_load_bytes(bus, 0x0500, sleeper_irq, sizeof(sleeper_irq));
        } else if (o->full) {
            uam_bus_load_bytes(bus, 0x0400, taker_of_none, sizeof(taker_of_none));
        } else {
            uam_bus_load_bytes(bus, 0x0400, program, sizeof(program));
            if (o->slot) {
                const uint8_t on = 0x40;   /* the last JMP: 0440 */
                uam_bus_load_bytes(bus, 0x0400 + sizeof(program) - 2, &on, 1);
                uam_bus_load_bytes(bus, 0x0440, slot_part, sizeof(slot_part));
            }
        }
        uam_bus_load_bytes(bus, 0xFFFC, vectors, sizeof(vectors));
        if (o->calls)
            caller_load(g->m[i], callers[i].k);
        CHECK(uam_machine_reset(g->m[i], 0x0400) == UAM_OK, "reset");
        if (o->calls == 1 + CALLER_6502)   /* (its reset vector is the first hart's) */
            uam_hart_set_pc(uam_brick_hart(uam_machine_find(g->m[i], "caller")), CALLER);
        if (o->jit)
            CHECK(uam_machine_set_jit(g->m[i], true), "the JIT");
    }
    if (!o->threads) {
        g->host = uam_host_create();
        CHECK(g->host && uam_host_add_netdev(g->host, &g->nd->nd) == UAM_OK, "the host loop");
        if (g->in)
            CHECK(uam_host_add_input(g->host, &g->in->in) == UAM_OK, "an input stream");
        for (unsigned i = 0; i < g->nm; i++)
            CHECK(uam_host_add_chardev(g->host, &g->cd[i]->cd) == UAM_OK, "a chardev");
        if (g->hub.n)
            CHECK(uam_host_add_link(g->host, g->hub.n) == UAM_OK, "the link node");
        CHECK(uam_host_attach(g->host, g->w) == UAM_OK, "the host loop attached");
        if ((o->slot || o->drives || o->floppy) && !o->still && o->place == PLACE_RECORDER) {
            g->hand = true;
            g->pester = o->pester;
            gen_seed(&g->hg, 7);
            CHECK(uam_host_add_tick(g->host, hand_tick, g) >= 0, "the hand");
        }
        for (unsigned i = 0; i < g->nm && g->tin[i]; i++)
            CHECK(uam_host_add_input(g->host, g->tin[i]) == UAM_OK, "the tool's stream");
        if (o->tool && !o->still && o->place == PLACE_RECORDER) {
            g->pester = o->pester;
            gen_seed(&g->tg, 9);
            CHECK(uam_host_add_tick(g->host, tool_tick, g) >= 0, "the tool");
        }
    }
    return true;
}

/* A change from outside, of machine i's drive if it has one and `drive`, else of its slot: to
 * the k-th thing it may hold (0: nothing). */
static uam_status change_of(rig *g, unsigned i, bool drive, unsigned k)
{
    if (g->drive[i] && (drive || !g->slot[i]))
        return uam_media_change(g->drive[i], k ? uam_media_at(g->drive[i], k - 1) : NULL);
    return uam_slot_change(g->slot[i], k ? uam_slot_occupant_at(g->slot[i], k - 1) : NULL);
}

/* Whether one asked of machine i has not entered, and when it does. */
static bool asked_of(const rig *g, unsigned i, bool drive, uint64_t *when)
{
    return drive ? g->drive[i] && uam_media_asked(g->drive[i], NULL, when)
                 : g->slot[i] && uam_slot_asked(g->slot[i], NULL, when);
}

/* A change of some slot or drive of the world, or two of which the later counts. */
static void hand_asks(rig *g)
{
    for (unsigned n = 1 + rng_next(&g->hg.rng) % 2; n; n--) {
        const unsigned i = (unsigned)(rng_next(&g->hg.rng) % g->nm);
        const unsigned k = (unsigned)(rng_next(&g->hg.rng) % 3);
        CHECK(change_of(g, i, rng_next(&g->hg.rng) & 1, k) == UAM_OK, "a change asked for");
    }
    g->hg.given++;
}

/* A tool's entry into the stream of machine i: a few events, or, the second time and now and
 * then after, more than the queue holds. */
static void tool_enters(rig *g, unsigned i)
{
    static uam_input_event ev[UAM_INPUT_QUEUE + 30];
    const bool burst = ++g->tg.given == 2 || rng_next(&g->tg.rng) % 16 == 0;
    const size_t n = burst ? UAM_INPUT_QUEUE + 30 : 1 + rng_next(&g->tg.rng) % 5;
    for (size_t k = 0; k < n; k++) {
        const uint64_t r = rng_next(&g->tg.rng);
        ev[k] = (uam_input_event){ (uint8_t)(r & 1), (uint8_t)(1 + (r >> 1) % 4),
                                   (uint16_t)(r >> 8), (int32_t)(r >> 32) };
    }
    uint64_t when = 0;
    const uint64_t now = uam_clock_now(uam_machine_clock(g->m[i]));
    const size_t was = uam_input_asked(g->tin[i], NULL);
    CHECK(uam_input_enter(g->tin[i], ev, n, &when) == UAM_OK, "a tool's entry");
    /* (sooner: with what was entered before, harts in rounds standing apart when a cut has them) */
    CHECK(when == UINT64_MAX || when == now + 1 || (was && when <= now), "it comes in at %llu, entered at %llu",
          ULL(when), ULL(now));
    CHECK(uam_input_asked(g->tin[i], NULL) >= n, "and has not yet");
}

static void tool_tick(void *ctx)
{
    rig *g = ctx;
    if (!g->tg.rng)
        return;
    if (g->pester)
        tool_enters(g, g->nm - 1);
    else if (gen_gives(&g->tg))
        for (unsigned n = 1 + rng_next(&g->tg.rng) % 2; n; n--)
            tool_enters(g, (unsigned)(rng_next(&g->tg.rng) % g->nm));
}

static void hand_tick(void *ctx)
{
    rig *g = ctx;
    if (g->hand && g->pester) {   /* (the quiet card or none: the machine can park) */
        CHECK(change_of(g, g->nm - 1, false, ++g->hg.given & 1 ? 2 : 0) == UAM_OK,
              "a change asked for");
    } else if (g->hand && gen_gives(&g->hg)) {
        hand_asks(g);
    }
}

static void rig_free(rig *g)
{
    if (g->host)
        uam_host_destroy(g->host);
    uam_link_node_clear_clock(g->hub.n);   /* (before the machine it is on) */
    uam_world_free(g->w);
    links_free(g);
    if (g->pipe[0] >= 0) {
        close(g->pipe[0]);
        close(g->pipe[1]);
    }
    memset(g, 0, sizeof(*g));
}

static unsigned rig_polls(const rig *g)
{
    unsigned n = g->nd->g.polls + (g->in ? g->in->g.polls : 0) + g->hub.g.polls;
    for (unsigned i = 0; i < g->nm; i++)
        n += g->cd[i]->g.polls;
    return n;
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

/* Run to time `t`: a world of one machine by its time limit, a world of two by the world's
 * run to that time. */
static void run_until(rig *g, uint64_t t)
{
    if (g->nm == 1) {
        uam_machine_set_max_time(g->m[0], t);
        uam_stop_reason why = uam_machine_run(g->m[0], 0);
        CHECK(why == UAM_STOP_TIME_LIMIT, "a cut at %llu: stopped by %s", ULL(t),
              uam_stop_reason_str(why));
    } else {
        CHECK(!uam_world_run(g->w, uam_machine_world_span(g->m[0], t)),
              "a cut at %llu: the world's run ended before its bound", ULL(t));
    }
}

/* Run to pause point i: a world of one machine by its time limit, a world of two by the
 * world's run to that time; the world's digest there. A rig of opts.cut is cut first where
 * host timing has it, between the last pause point and this one (a recording and its
 * replays each at another time: two harts in rounds, whose time limit pauses the running
 * hart inside its turn, end alike however they are cut, REDESIGN 19.9). */
static uint64_t run_to(rig *g, unsigned i)
{
    if (g->hand && host_ns() >> 6 & 1)
        hand_asks(g);   /* between two runs */
    if (g->tg.rng && host_ns() >> 6 & 1)
        tool_enters(g, (unsigned)(rng_next(&g->tg.rng) % g->nm));
    if (g->cut) {
        const uint64_t from = i ? pause_at[i - 1] : 0, span = pause_at[i] - from;
        run_until(g, from + 1 + (host_ns() >> 4) % (span - 1));
    }
    if (g->nm == 1) {
        uam_machine_set_max_time(g->m[0], pause_at[i]);
        uam_stop_reason why = uam_machine_run(g->m[0], 0);
        CHECK(why == UAM_STOP_TIME_LIMIT, "pause %u: stopped by %s", i, uam_stop_reason_str(why));
    } else {
        const bool ended = uam_world_run(g->w, uam_machine_world_span(g->m[0], pause_at[i]));
        CHECK(!ended, "pause %u: the world's run ended before its bound", i);
    }
    /* A change that waits for its machine to be woken: the machine is asleep, and marked. */
    for (unsigned k = 0; g->hand && k < 2 * g->nm; k++) {
        uam_machine *m = g->m[k / 2];
        uint64_t when = 0;
        CHECK(!asked_of(g, k / 2, k & 1, &when) || when != UINT64_MAX
              || (uam_world_machine_parked_(m) && m->run.host_input),
              "pause %u: a change of %s's %s waits for nothing", i, uam_machine_name(m),
              k & 1 ? "drive" : "slot");
    }
    for (unsigned k = 0; g->tin[0] && k < g->nm; k++)
        CHECK(!uam_machine_tools_wait_(g->m[k])
              || (uam_world_machine_parked_(g->m[k]) && g->m[k]->run.host_input),
              "pause %u: what a tool entered into %s's stream waits for nothing", i,
              uam_machine_name(g->m[k]));
    return digest_now(g->w);
}

static void run_pauses(rig *g, uint64_t *d, unsigned from)
{
    for (unsigned i = from; i < NPAUSE; i++)
        d[i] = run_to(g, i);
}

static void begin_rec(rig *g, uam_record_start start)
{
    CHECK(uam_recorder_watch_all(g_rec) == (g->tin[0] ? 2 : 1) * g->nm + 1 + (g->in != NULL) + (g->hub.n != NULL),
          "the live streams watched");
    CHECK(uam_recorder_script_spec(g_rec, &g->script->backend, "string:abc") == UAM_OK, "spec");
    CHECK(uam_recorder_begin(g_rec, start) == UAM_OK, "begin");
}

/* Record a run into `log`: the digests at the pause points; the live sources' polls. */
static uint64_t record_run(const opts *base, const char *log, uint64_t *d, unsigned *polls)
{
    opts o = *base;
    o.place = PLACE_RECORDER;
    o.threads = false;
    o.log = log;
    rig g;
    if (!rig_make(&g, &o)) {
        CHECK(false, "the recording's world sealed");
        return 0;
    }
    begin_rec(&g, UAM_RECORD_POWER_ON);
    run_pauses(&g, d, 0);
    const uint64_t entries = uam_recorder_entries(g_rec);
    if (g.hand) {
        hand_asks(&g);   /* and one the recording's end leaves waiting */
        CHECK(g.hg.given >= 3, "the hand asked %u times", g.hg.given);
    }
    size_t left = 0;
    if (g.tg.rng) {
        tool_enters(&g, 0);
        left = uam_input_asked(g.tin[0], NULL);
        CHECK(g.tg.given >= 3, "the tool entered %u times", g.tg.given);
    }
    CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
    if (g.tin[0])
        CHECK(uam_input_asked(g.tin[0], NULL) == left, "what it entered stands after the end");
    *polls = rig_polls(&g);
    CHECK(g.cd[0]->g.given >= 2 && g.nd->g.given >= 2, "the sources gave (%u, %u times), the "
          "burst among them", g.cd[0]->g.given, g.nd->g.given);
    CHECK(!g.in || g.in->g.given >= 2, "the input stream gave (%u times), the burst among "
          "them", g.in ? g.in->g.given : 0);
    CHECK(!g.hub.n || (g.hub.g.given >= 2 && g.tail->n >= HUB_BURST), "the hub sent (%u times, %u "
          "messages taken), the burst among them", g.hub.g.given, g.tail ? g.tail->n : 0);
    CHECK(!o.drops || (uam_link_node_lost(g.hub.n) && g.tail->events),
          "the hub went away while recording (%d, %u polls gave, %u events)",
          uam_link_node_lost(g.hub.n), g.hub.g.given, g.tail ? g.tail->events : 0);
    rig_free(&g);
    return entries;
}

/* Replay `log` (on `o`'s runner): the digests at the pause points; the result. */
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
    char why[300];
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK,
          "begin: %s", why);
    run_pauses(&g, d, 0);
    uam_replayer_result(g_rep, res);
    *polls = rig_polls(&g);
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

static void set_where(char *buf, size_t n, const opts *o, const char *what)
{
    static const char *const caller_name[] = { ", calls answered", ", a 6502's calls answered",
                                               ", a Z80's calls answered" };
    static const char *const link_name[] = { ", a free hub", ", a loose hub", ", an exact hub" };
    snprintf(buf, n, "%s: %s, %s, %s%s%s%s%s%s%s%s%s", what, kind_name[o->k],
             o->jit ? "jit" : "interpreter", shape_name[o->shape],
             o->slot ? ", slots" : "", o->drives ? ", drives" : o->floppy ? ", floppies" : "",
             o->link ? o->drops ? ", a hub that goes away" : link_name[o->link - 1] : "", o->timed ? ", its bus timed" : "",
             o->input ? ", an input stream" : o->tool ? ", a tool's input" : "",
             o->calls ? caller_name[o->calls - 1] : "", o->threads ? ", replayed on threads" : "",
             o->cut ? ", cut anywhere" : "");
    where = buf;
}

/* One replay of a recording checked against it. */
static void check_replay(const uam_replay_result *res, uint64_t entries, unsigned polls,
                         const uint64_t *rd, const uint64_t *pd, unsigned from, const char *what)
{
    CHECK(res->agree, "%s agrees: %s", what, res->why);
    CHECK(res->reached_end && !res->diverged && res->have_digests && !res->ahead,
          "%s: end %d diverged %d digests %d ahead %d", what, res->reached_end, res->diverged,
          res->have_digests, res->ahead);
    CHECK(res->entered == entries && res->entries == entries, "%s entered %llu of %llu "
          "(recorded %llu)", what, ULL(res->entered), ULL(res->entries), ULL(entries));
    CHECK(polls == 0, "%s polled the live sources %u times", what, polls);
    for (unsigned i = from; i < NPAUSE; i++)
        CHECK(pd[i] == rd[i], "%s: pause %u at %llu: digest 0x%016llx, recorded 0x%016llx",
              what, i, ULL(pause_at[i]), ULL(pd[i]), ULL(rd[i]));
}

/* ---- record and replay, every configuration -------------------------------------------- */

/* Record, replay `replays` times (the last on threads too for a world of two), compare. */
static void round_trip(const opts *o, unsigned replays, bool differ)
{
    char log[128], log2[128];
    path_of(log, sizeof(log), "a.log");
    path_of(log2, sizeof(log2), "b.log");
    uint64_t rd[NPAUSE] = { 0 }, pd[NPAUSE] = { 0 }, sd[NPAUSE] = { 0 };
    unsigned polls = 0;
    const uint64_t entries = record_run(o, log, rd, &polls);
    CHECK(entries > 8, "entries recorded: %llu", ULL(entries));
    CHECK(polls > 8, "the sources were polled (%u)", polls);
    for (unsigned r = 0; r < replays; r++) {
        uam_replay_result res;
        replay_run(o, log, pd, &res, &polls);
        check_replay(&res, entries, polls, rd, pd, 0, r ? "replay 2" : "replay 1");
    }
    if (o->shape >= SHAPE_PAIR) {
        opts t = *o;
        t.threads = true;
        uam_replay_result res;
        replay_run(&t, log, pd, &res, &polls);
        check_replay(&res, entries, polls, rd, pd, 0, "the replay on threads");
    }
    if (!differ)
        return;
    /* Another recording: other input, other times. */
    record_run(o, log2, sd, &polls);
    uint8_t *a = NULL, *b = NULL;
    size_t na = 0, nb = 0;
    CHECK(read_all(log, &a, &na) && read_all(log2, &b, &nb), "the logs");
    CHECK(na != nb || memcmp(a, b, na), "two recordings differ");
    CHECK(memcmp(rd, sd, sizeof(rd)), "two recordings' digests differ");
    free(a);
    free(b);
}

static void test_exact(const opts *o)
{
    char buf[200];
    set_where(buf, sizeof(buf), o, "exact");
    round_trip(o, 2, true);
}

/* ---- snapshots ------------------------------------------------------------------------ */

static void test_snapshots(const opts *base)
{
    char buf[200];
    set_where(buf, sizeof(buf), base, "snapshots");
    char log[128], log1[128], snap[128], snap2[128];
    path_of(log, sizeof(log), "s.log");
    path_of(log1, sizeof(log1), "s.log.1");
    path_of(snap, sizeof(snap), "s.snap");
    path_of(snap2, sizeof(snap2), "s2.snap");
    uint64_t rd[NPAUSE] = { 0 }, pd[NPAUSE] = { 0 }, ad[NPAUSE] = { 0 };
    char why[300];

    /* A recording: a snapshot (to a file) at pause 1; on to pause 2; then a restore of it,
     * which ends the log and begins s.log.1, recorded to the last pause. */
    opts o = *base;
    o.place = PLACE_RECORDER;
    o.log = log;
    o.threads = false;
    rig g;
    if (!rig_make(&g, &o))
        return;
    begin_rec(&g, UAM_RECORD_POWER_ON);
    rd[0] = run_to(&g, 0);
    rd[1] = run_to(&g, 1);
    CHECK(uam_world_save_snapshot(g.w, snap) == UAM_OK, "a snapshot while recording: %s",
          uam_snapshot_error());
    rd[2] = run_to(&g, 2);
    const uint64_t first_entries = uam_recorder_entries(g_rec);
    CHECK(uam_world_load_snapshot(g.w, snap) == UAM_OK, "a restore while recording: %s",
          uam_snapshot_error());
    CHECK(!strcmp(uam_recorder_log(g_rec), log1), "the next log is %s (%s)", log1,
          uam_recorder_log(g_rec));
    CHECK(digest_now(g.w) == rd[1], "restored: the state of pause 1");
    const uint32_t heard = g.tail ? g.tail->events : 0;
    ad[1] = rd[1];
    run_pauses(&g, ad, 2);
    CHECK(!g.tail || uam_link_node_lost(g.hub.n) || 
          g.tail->events == heard + (o.link == 1 + UAM_LINK_EXACT ? 0 : HUB_PORTS),
          "the restored node's ports heard of it (%u, %u)", heard, g.tail ? g.tail->events : 0);
    const uint64_t next_entries = uam_recorder_entries(g_rec);
    CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
    rig_free(&g);

    /* The first log replays to its end (pause 2, before the restore). */
    o.place = PLACE_REPLAYER;
    o.threads = base->threads;
    if (rig_make(&g, &o) && g_rep) {
        CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK,
              "begin: %s", why);
        for (unsigned i = 0; i < 3; i++)
            pd[i] = run_to(&g, i);
        uam_replay_result res;
        uam_replayer_result(g_rep, &res);
        CHECK(res.agree && res.entered == first_entries, "the first log agrees: %s (%llu of "
              "%llu)", res.why, ULL(res.entered), ULL(first_entries));
        for (unsigned i = 0; i < 3; i++)
            CHECK(pd[i] == rd[i], "the first log, pause %u", i);
        rig_free(&g);
    }

    /* The first log from the snapshot taken while recording it: the middle of the log. */
    if (rig_make(&g, &o) && g_rep) {
        CHECK(uam_world_load_snapshot(g.w, snap) == UAM_OK, "the snapshot: %s",
              uam_snapshot_error());
        CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK,
              "begin in the middle: %s", why);
        pd[2] = run_to(&g, 2);
        uam_replay_result res;
        uam_replayer_result(g_rep, &res);
        CHECK(res.agree && pd[2] == rd[2], "from the middle of the log: %s", res.why);
        rig_free(&g);
    }

    /* The log after the restore, from the snapshot restored (its start). */
    o.log = log1;
    if (rig_make(&g, &o) && g_rep) {
        CHECK(uam_replayer_begin(g_rep, UAM_RECORD_RESTORED, why, sizeof(why)) != UAM_OK,
              "the next log without its snapshot refused");
        rig_free(&g);
    }
    if (rig_make(&g, &o) && g_rep) {
        CHECK(uam_world_load_snapshot(g.w, snap) == UAM_OK, "the snapshot");
        CHECK(uam_replayer_begin(g_rep, UAM_RECORD_RESTORED, why, sizeof(why)) == UAM_OK,
              "begin the next log: %s", why);
        run_pauses(&g, pd, 2);
        uam_replay_result res;
        uam_replayer_result(g_rep, &res);
        CHECK(res.agree && res.entered == next_entries, "the next log agrees: %s", res.why);
        for (unsigned i = 2; i < NPAUSE; i++)
            CHECK(pd[i] == ad[i], "the next log, pause %u", i);

        /* A snapshot mid-replay (pause 2), run to the end, restored, run on: the same. */
        rig_free(&g);
    }
    o.log = log;
    o.place = PLACE_RECORDER;
    o.threads = false;
    if (!rig_make(&g, &o))
        return;
    begin_rec(&g, UAM_RECORD_POWER_ON);
    run_pauses(&g, rd, 0);
    const uint64_t entries = uam_recorder_entries(g_rec);
    CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
    rig_free(&g);
    o.place = PLACE_REPLAYER;
    o.threads = base->threads;
    if (rig_make(&g, &o) && g_rep) {
        CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK,
              "begin: %s", why);
        pd[0] = run_to(&g, 0);
        pd[1] = run_to(&g, 1);
        uam_world_snapshot *ws = NULL;
        CHECK(uam_world_snapshot_take(g.w, &ws) == UAM_OK, "a snapshot mid-replay");
        CHECK(uam_world_snapshot_save(ws, snap2) == UAM_OK, "saved");
        run_pauses(&g, pd, 2);
        CHECK(ws && uam_world_snapshot_restore(g.w, ws) == UAM_OK, "restored mid-replay: %s",
              uam_snapshot_error());
        CHECK(digest_now(g.w) == rd[1], "restored: pause 1's state");
        uint64_t qd[NPAUSE] = { 0 };
        run_pauses(&g, qd, 2);
        uam_replay_result res;
        uam_replayer_result(g_rep, &res);
        check_replay(&res, entries, 0, rd, pd, 0, "the replay");
        check_replay(&res, entries, 0, rd, qd, 2, "the replay restored and run on");
        /* A write ends it as diverged; a restore takes it back into the log. */
        CHECK(uam_world_snapshot_restore(g.w, ws) == UAM_OK, "restored again");
        uam_record_tool_write(g.w, "the test", "a write", why, sizeof(why));
        uam_replayer_result(g_rep, &res);
        CHECK(res.diverged, "a write diverged");
        CHECK(uam_world_snapshot_restore(g.w, ws) == UAM_OK, "restored after diverging");
        run_pauses(&g, qd, 2);
        uam_replayer_result(g_rep, &res);
        check_replay(&res, entries, 0, rd, qd, 2, "the replay back in the log");
        uam_world_snapshot_forget(g.w, ws);
        uam_world_snapshot_free(ws);
        rig_free(&g);
    }
    /* From the snapshot taken mid-replay, in a world of its own. */
    if (rig_make(&g, &o) && g_rep) {
        CHECK(uam_world_load_snapshot(g.w, snap2) == UAM_OK, "the mid-replay snapshot");
        CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK,
              "begin from the mid-replay snapshot: %s", why);
        run_pauses(&g, pd, 2);
        uam_replay_result res;
        uam_replayer_result(g_rep, &res);
        check_replay(&res, entries, rig_polls(&g), rd, pd, 2, "from the mid-replay snapshot");
        rig_free(&g);
    }
    /* A recording begun from the mid-replay snapshot (it holds the replay's places) starts
     * at them, whichever order the restore, the watching and the begin come in: restored
     * before watching (uam-run's order), watched first, or restored after begin (the next
     * log); the log replays from the snapshot and agrees. */
    for (unsigned order = 0; order < 3; order++) {
        char plog[128], pnext[128];
        path_of(plog, sizeof(plog), "p.log");
        path_of(pnext, sizeof(pnext), "p.log.1");
        opts r = o;
        r.place = PLACE_RECORDER;
        r.threads = false;
        r.log = plog;
        if (!rig_make(&g, &r))
            continue;
        uint64_t xd[NPAUSE] = { 0 }, yd[NPAUSE] = { 0 };
        if (order == 0) {
            CHECK(uam_world_load_snapshot(g.w, snap2) == UAM_OK, "order %u: restored", order);
            begin_rec(&g, UAM_RECORD_RESTORED);
        } else if (order == 1) {
            CHECK(uam_recorder_watch_all(g_rec) == (g.tin[0] ? 2 : 1) * g.nm + 1 + (g.in != NULL)
                  + (g.hub.n != NULL), "watched");
            CHECK(uam_recorder_script_spec(g_rec, &g.script->backend, "string:abc") == UAM_OK,
                  "spec");
            CHECK(uam_world_load_snapshot(g.w, snap2) == UAM_OK, "order %u: restored", order);
            CHECK(uam_recorder_begin(g_rec, UAM_RECORD_RESTORED) == UAM_OK, "begin");
        } else {
            begin_rec(&g, UAM_RECORD_POWER_ON);
            CHECK(uam_world_load_snapshot(g.w, snap2) == UAM_OK, "order %u: restored", order);
        }
        CHECK(digest_now(g.w) == rd[1], "order %u: the snapshot's state", order);
        run_pauses(&g, xd, 2);
        const uint64_t n = uam_recorder_entries(g_rec);
        CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
        rig_free(&g);
        r.place = PLACE_REPLAYER;
        r.threads = base->threads;
        r.log = order == 2 ? pnext : plog;
        if (rig_make(&g, &r) && g_rep) {
            CHECK(uam_world_load_snapshot(g.w, snap2) == UAM_OK, "order %u: the snapshot", order);
            CHECK(uam_replayer_begin(g_rep, UAM_RECORD_RESTORED, why, sizeof(why)) == UAM_OK,
                  "order %u: the recording from the snapshot replays from it: %s", order, why);
            run_pauses(&g, yd, 2);
            uam_replay_result res;
            uam_replayer_result(g_rep, &res);
            CHECK(res.agree && res.entered == n, "order %u: agrees: %s (%llu of %llu)", order,
                  res.why, ULL(res.entered), ULL(n));
            for (unsigned i = 2; i < NPAUSE; i++)
                CHECK(yd[i] == xd[i], "order %u: pause %u", order, i);
            rig_free(&g);
        } else if (g.w) {
            CHECK(false, "order %u: the replay's world", order);
            rig_free(&g);
        }
        unlink(plog);
        unlink(pnext);
    }
    /* A snapshot of another recording: not in this log. */
    o.log = log1;
    if (rig_make(&g, &o) && g_rep) {
        CHECK(uam_world_load_snapshot(g.w, snap2) == UAM_OK, "another run's snapshot");
        CHECK(uam_replayer_begin(g_rep, UAM_RECORD_RESTORED, why, sizeof(why)) == UAM_ERR_INVALID
              && strstr(why, "not in this log"), "another run's place refused: %s", why);
        rig_free(&g);
    }
}

/* A recording the host stopped: no more input, run on to a bound, closed there; its replay
 * ends there alike. */
static void test_stopped(const opts *base)
{
    char buf[200];
    set_where(buf, sizeof(buf), base, "stopped by the host");
    char log[128];
    path_of(log, sizeof(log), "h.log");
    opts o = *base;
    o.place = PLACE_RECORDER;
    o.log = log;
    rig g;
    if (!rig_make(&g, &o))
        return;
    begin_rec(&g, UAM_RECORD_POWER_ON);
    run_to(&g, 0);
    /* (stand for a signal: the host's stop lands where host timing has the run) */
    if (g.hand)
        hand_asks(&g);   /* dropped by the stop */
    if (g.tg.rng)
        tool_enters(&g, 0);
    CHECK(uam_recorder_stop_input(g_rec) == UAM_OK, "stop input");
    if (g.tin[0]) {
        g.tg.rng = 0;   /* (the tool stops with it) */
        log_capture(UAM_LOG_ERROR);
        const uam_status st = uam_input_enter(g.tin[0], &(uam_input_event){ 0, UAM_INPUT_KEY, 1, 1 },
                                              1, NULL);
        const char *said = log_release();
        CHECK(st == UAM_ERR_ILLEGAL && strstr(said, "takes no more input"),
              "refused after the stop: %s", said);
        CHECK(!uam_input_asked(g.tin[0], NULL), "what waited was let go of");
    }
    if (g.hand) {
        g.hand = false;
        log_capture(UAM_LOG_ERROR);
        bool none = change_of(&g, 0, true, 0) == UAM_ERR_ILLEGAL
                    && change_of(&g, 0, false, 0) == UAM_ERR_ILLEGAL;
        for (unsigned k = 0; k < 2 * g.nm; k++)
            none = none && !asked_of(&g, k / 2, k & 1, NULL);
        const char *said = log_release();
        CHECK(none && strstr(said, ": a change from outside is refused: the recorder /rec takes "
                             "no more input")
              && strstr(said, g.drive[0] ? uam_media_name(g.drive[0]) : "slot0:"),
              "no change after it: %s", said);
    }
    const uint64_t bound = pause_at[0] + 1 + (host_ns() >> 4) % 5000;
    if (g.nm == 1) {
        uam_machine_set_max_time(g.m[0], bound);
        uam_machine_run(g.m[0], 0);
    } else {
        uam_world_run(g.w, uam_machine_world_span(g.m[0], bound));
    }
    const uint64_t d = digest_now(g.w), entries = uam_recorder_entries(g_rec);
    CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
    rig_free(&g);
    o.place = PLACE_REPLAYER;
    if (!rig_make(&g, &o) || !g_rep)
        return;
    char why[300];
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK, "begin");
    /* Run whole to the log's end (one machine: the replayer's time limit), not cut where the
     * recording was: harts in rounds too (a time limit pauses the running hart inside its
     * turn, REDESIGN 19.9). */
    if (g.nm == 1) {
        uam_machine_run(g.m[0], 0);
    } else {
        uam_world_run(g.w, uam_replayer_until(g_rep));
    }
    uam_replay_result res;
    uam_replayer_result(g_rep, &res);
    CHECK(res.agree && res.entered == entries && digest_now(g.w) == d, "the replay: %s",
          res.why);
    rig_free(&g);
}

/* ---- the tester-style loop ------------------------------------------------------------ */

static void test_loop(unsigned rounds)
{
    static const opts cfgs[] = {
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_ONE },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_ONE },
        { .k = CLOCK_INSN, .jit = true, .shape = SHAPE_HARTS },
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_HARTS },
        { .k = CLOCK_UNIT, .jit = false, .shape = SHAPE_PAIR },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_SLEEPER },
        { .k = CLOCK_INSN, .jit = false, .shape = SHAPE_ONE, .input = true },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_PAIR, .input = true },
        /* two harts in rounds on their cost tables, the recording and each replay cut
         * where host timing has them */
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_HARTS, .cut = true },
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_HARTS, .cut = true },
        /* slots changed from outside */
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_ONE, .slot = true },
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_ONE, .slot = true, .timed = true },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_HARTS, .slot = true, .cut = true },
        { .k = CLOCK_INSN, .jit = false, .shape = SHAPE_PAIR, .slot = true },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_SLEEPER, .slot = true },
        { .k = CLOCK_INSN, .jit = false, .shape = SHAPE_SLEEPER, .slot = true },
        { .k = CLOCK_UNIT, .jit = true, .shape = SHAPE_SLEEPER, .slot = true, .pester = true },
        /* (its slot left alone: a machine asleep that only the other's wire wakes) */
        { .k = CLOCK_INSN, .jit = true, .shape = SHAPE_SLEEPER, .slot = true, .still = true },
        /* media changed from outside, requests waiting; beside slots */
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_ONE, .drives = 1 },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_HARTS, .drives = 1, .cut = true },
        { .k = CLOCK_INSN, .jit = false, .shape = SHAPE_PAIR, .drives = 1, .slot = true },
        { .k = CLOCK_UNIT, .jit = true, .shape = SHAPE_SLEEPER, .drives = 1 },
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_SLEEPER, .drives = 1, .slot = true },
        /* disks of the floppy controller, transfers under way */
        { .k = CLOCK_INSN, .jit = true, .shape = SHAPE_ONE, .floppy = true },
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_HARTS, .floppy = true, .cut = true },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_PAIR, .floppy = true },
        { .k = CLOCK_UNIT, .jit = false, .shape = SHAPE_SLEEPER, .floppy = true, .slot = true },
        /* a link node on a hub */
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_ONE, .link = 1 + UAM_LINK_FREE },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_ONE, .link = 1 + UAM_LINK_LOOSE, .drives = 1 },
        { .k = CLOCK_INSN, .jit = false, .shape = SHAPE_ONE, .link = 1 + UAM_LINK_EXACT, .slot = true },
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_ONE, .link = 1 + UAM_LINK_EXACT, .cut = true },
        { .k = CLOCK_INSN, .jit = true, .shape = SHAPE_ONE, .link = 1 + UAM_LINK_LOOSE, .drops = 3 },
        { .k = CLOCK_UNIT, .jit = true, .shape = SHAPE_ONE, .link = 1 + UAM_LINK_EXACT, .drops = 3 },
        { .k = CLOCK_INSN, .jit = true, .shape = SHAPE_HARTS, .link = 1 + UAM_LINK_EXACT },
        { .k = CLOCK_INSN, .jit = false, .shape = SHAPE_HARTS, .link = 1 + UAM_LINK_LOOSE },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_HARTS, .link = 1 + UAM_LINK_FREE, .cut = true },
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_PAIR, .link = 1 + UAM_LINK_FREE },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_SLEEPER, .link = 1 + UAM_LINK_FREE },
        { .k = CLOCK_INSN, .jit = true, .shape = SHAPE_SLEEPER, .link = 1 + UAM_LINK_FREE,
          .drops = 3 },
        /* a hart beside whose calls are answered by a handler with a state, from the input */
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_ONE, .calls = 1, .cut = true },
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_ONE, .calls = 1, .cut = true },
        { .k = CLOCK_INSN, .jit = true, .shape = SHAPE_ONE, .calls = 1 },
        { .k = CLOCK_UNIT, .jit = false, .shape = SHAPE_PAIR, .calls = 1 },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_PAIR, .calls = 1 },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_ONE, .calls = 1 + CALLER_6502, .cut = true },
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_ONE, .calls = 1 + CALLER_Z80, .cut = true },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_PAIR, .calls = 1 + CALLER_Z80 },
        { .k = CLOCK_UNIT, .jit = true, .shape = SHAPE_PAIR, .calls = 1 + CALLER_6502 },
        { .k = CLOCK_INSN, .jit = true, .shape = SHAPE_ONE, .calls = 1 + CALLER_Z80 },
        { .k = CLOCK_INSN, .jit = false, .shape = SHAPE_ONE, .calls = 1 + CALLER_6502 },
        /* what a tool enters into an input stream */
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_ONE, .tool = true },
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_ONE, .tool = true, .timed = true },
        { .k = CLOCK_INSN, .jit = true, .shape = SHAPE_HARTS, .tool = true },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_HARTS, .tool = true, .cut = true },
        { .k = CLOCK_UNIT, .jit = false, .shape = SHAPE_HARTS, .tool = true, .cut = true },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_HARTS, .tool = true, .full = true },
        { .k = CLOCK_CYCLE, .jit = false, .shape = SHAPE_PAIR, .tool = true, .slot = true },
        { .k = CLOCK_CYCLE, .jit = true, .shape = SHAPE_SLEEPER, .tool = true },
        { .k = CLOCK_INSN, .jit = false, .shape = SHAPE_SLEEPER, .tool = true, .slot = true },
        { .k = CLOCK_UNIT, .jit = true, .shape = SHAPE_SLEEPER, .tool = true, .pester = true },
    };
    const uint64_t t0 = host_ns();
    const int failed0 = n_failed;
    unsigned done = 0;
    for (unsigned r = 0; r < rounds && n_failed == failed0; r++) {
        const opts *o = &cfgs[r % UAM_ARRAY_LEN(cfgs)];
        char buf[200];
        set_where(buf, sizeof(buf), o, "loop");
        round_trip(o, 1, false);
        done++;
    }
    printf("test_record: the loop: %u rounds (record, replay, compare; worlds of two also on "
           "threads) in %.1f s%s\n", done, (double)(host_ns() - t0) / 1e9,
           n_failed != failed0 ? ", stopped at the first failure" : "");
}

/* Input asked for and let go of by a stop while harts in rounds stand between the turn it ended
 * and the tick it was to enter at: the replay's harts take the same turns. The run is paused by
 * its instructions, 1 to 39 of them past the asking, so that some pause is there; `slot`: a
 * change from outside, `tool`: what a tool entered, else bytes a poll read. */
static void test_stopped_in_turn(clock_kind k, bool jit, bool slot, bool tool)
{
    char buf[200], log[128], why[300];
    opts o = { .k = k, .jit = jit, .shape = SHAPE_HARTS, .full = true, .slot = slot, .still = true,
               .tool = tool };
    set_where(buf, sizeof(buf), &o, "stopped inside a round");
    path_of(log, sizeof(log), "h.log");
    o.log = log;
    unsigned waited = 0;
    for (unsigned n = 1; n < 40; n++) {
        rig g;
        o.place = PLACE_RECORDER;
        if (!rig_make(&g, &o))
            return;
        begin_rec(&g, UAM_RECORD_POWER_ON);
        run_until(&g, 1000);   /* (before the host's first poll) */
        if (slot)
            CHECK(uam_slot_change(g.slot[0], uam_slot_occupant_at(g.slot[0], 0)) == UAM_OK, "asked");
        else if (tool)
            CHECK(uam_input_enter(g.tin[0], &(uam_input_event){ 0, UAM_INPUT_KEY, UAM_KEY_A, 1 }, 1,
                                  NULL) == UAM_OK, "entered");
        else
            for (unsigned i = 0; i < 2; i++)   /* (the second gives, if not the first) */
                uam_chardev_poll(&g.cd[0]->cd);
        uam_machine_set_max_time(g.m[0], 0);
        uam_machine_run(g.m[0], n);
        waited += slot ? uam_slot_asked(g.slot[0], NULL, NULL) : tool ? uam_input_asked(g.tin[0], NULL)
                : !uam_recorder_entries(g_rec);
        CHECK(uam_recorder_stop_input(g_rec) == UAM_OK, "stop input");
        run_until(&g, 20000);
        const uint64_t d = digest_now(g.w), entries = uam_recorder_entries(g_rec);
        CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
        rig_free(&g);
        o.place = PLACE_REPLAYER;
        if (!rig_make(&g, &o) || !g_rep)
            return;
        CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK, "%s", why);
        uam_machine_run(g.m[0], 0);
        uam_replay_result res;
        uam_replayer_result(g_rep, &res);
        CHECK(res.agree && res.entered == entries && digest_now(g.w) == d,
              "stopped %u instructions on: %s", n, res.why);
        rig_free(&g);
    }
    CHECK(waited > 1, "%u stops came before the input entered", waited);
}

/* ---- refusals ------------------------------------------------------------------------- */

/* What a recorder refuses of a node, and a replay of a world whose node is not the log's. */
static void test_node_refusals(void)
{
    where = "link nodes refused";
    char log[128], why[300];
    path_of(log, sizeof(log), "n.log");
    rig g;
    static const struct { opts o; const char *why; } recs[] = {
        { { .k = CLOCK_CYCLE, .shape = SHAPE_HARTS, .link = 1 + UAM_LINK_EXACT },
          "has several harts on cycle clocks" },
        { { .k = CLOCK_INSN, .shape = SHAPE_PAIR, .link = 1 + UAM_LINK_LOOSE }, "is one of several" },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(recs); i++) {
        opts o = recs[i].o;
        o.place = PLACE_RECORDER;
        o.log = log;
        if (!rig_make(&g, &o)) {
            CHECK(false, "the world");
            continue;
        }
        uam_recorder_watch_all(g_rec);
        log_capture(UAM_LOG_ERROR);
        const bool no = uam_recorder_begin(g_rec, UAM_RECORD_POWER_ON) == UAM_ERR_INVALID;
        const char *said = log_release();
        CHECK(no && strstr(said, "the link node n0") && strstr(said, recs[i].why), "%s", said);
        rig_free(&g);
    }
    /* Watched by itself, once, and by begin when nobody asked. */
    opts o = { .k = CLOCK_CYCLE, .link = 1 + UAM_LINK_FREE, .place = PLACE_RECORDER, .log = log };
    if (rig_make(&g, &o)) {
        CHECK(uam_recorder_watch_node(g_rec, g.hub.n) == UAM_OK, "watched");
        log_capture(UAM_LOG_ERROR);
        const bool no = uam_recorder_watch_node(g_rec, g.hub.n) == UAM_ERR_INVALID;
        log_release();
        CHECK(no, "not twice");
        rig_free(&g);
    }
    uint64_t d[NPAUSE], n;
    if (!rig_make(&g, &o))
        return;
    CHECK(uam_recorder_watch(g_rec, &g.cd[0]->cd.backend) == UAM_OK
          && uam_recorder_watch(g_rec, &g.nd->nd.backend) == UAM_OK
          && uam_recorder_script_spec(g_rec, &g.script->backend, "string:abc") == UAM_OK
          && uam_recorder_begin(g_rec, UAM_RECORD_POWER_ON) == UAM_OK, "begun, its node not named");
    run_pauses(&g, d, 0);
    n = uam_recorder_entries(g_rec);
    CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
    CHECK(g.tail->n >= HUB_BURST, "messages came");
    rig_free(&g);
    o.place = PLACE_REPLAYER;
    uint64_t pd[NPAUSE];
    uam_replay_result res;
    unsigned polls;
    replay_run(&o, log, pd, &res, &polls);
    check_replay(&res, n, polls, d, pd, 0, "the replay");

    static const struct { opts o; bool hub; const char *why; } reps[] = {
        { { .link = 1, .latency = 60000000 }, false,
          "the link node n0's port p0 has latency 50 us in the log, 60 us in the world" },
        { { .link = 0, .extra = true }, false, "brick" },
        { { .link = 1 }, true, "the link node n0 is not connected to the replay (uam_replayer_connect)" },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(reps); i++) {
        opts r = reps[i].o;
        r.k = CLOCK_CYCLE;
        r.place = PLACE_REPLAYER;
        r.log = log;
        if (!rig_make(&g, &r) || !g_rep) {
            CHECK(false, "the world");
            continue;
        }
        if (reps[i].hub)   /* connected to a hub after all */
            uam_link_node_set_transport(g.hub.n, &hub_ops, &g.hub);
        why[0] = 0;
        const bool no = uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why))
                        == UAM_ERR_INVALID;
        CHECK(no && strstr(why, reps[i].why), "%s", why);
        rig_free(&g);
    }
}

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
    c[8] = UAM_RECORD_FORMAT + 1;
    write_all(bad, c, len);
    r.log = bad;
    CHECK(rig_make(&g, &r) && !g_rep, "a log of a later format refused");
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
    char why[300];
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
    uam_bus_load_bytes(uam_machine_bus(g.m[0]), 0x0300, &poke, 1);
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
    opts two = r;
    two.shape = SHAPE_PAIR;
    CHECK(rig_make(&g, &two) && g_rep, "a world of two");
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_ERR_INVALID
          && strstr(why, "1 machines, the world has 2"), "a log of one machine on two: %s",
          why);
    rig_free(&g);

    /* A tool's write during a replay ends it as diverged; the live sources are polled again. */
    CHECK(rig_make(&g, &r) && g_rep, "the world");
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK, "begin");
    uam_machine_set_max_time(g.m[0], pause_at[0]);
    uam_machine_run(g.m[0], 0);
    CHECK(uam_record_tool_write(g.w, "the test", "a memory write", why, sizeof(why)),
          "a write during a replay goes ahead");
    uam_machine_set_max_time(g.m[0], pause_at[NPAUSE - 1]);
    uam_machine_run(g.m[0], 0);
    uam_replay_result res;
    uam_replayer_result(g_rep, &res);
    CHECK(res.diverged && !res.agree && strstr(res.why, "a memory write by the test"),
          "diverged: %s", res.why);
    CHECK(!g.cd[0]->cd.backend.gate && !g.nd->nd.backend.gate
          && uam_chardev_fd(&g.cd[0]->cd) == -1
          && uam_netdev_can_input(&g.nd->nd) == (g.nd->nd.q_len < UAM_NETDEV_QUEUE),
          "the streams are let go after the replay ended (live input read again)");
    rig_free(&g);

    /* While recording: a tool's write refused (the API and the monitor); a restore is taken
     * (the log ends, the next begins); UAM_NEED_RESTORABLE holds. */
    opts w = o;
    w.place = PLACE_RECORDER;
    w.log = bad;
    CHECK(rig_make(&g, &w) && g_rec, "the recording world");
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(g.w, &ws) == UAM_OK, "a snapshot before begin");
    uam_recorder_watch_all(g_rec);
    CHECK(uam_recorder_begin(g_rec, UAM_RECORD_POWER_ON) == UAM_OK, "begin");
    uam_machine_set_max_time(g.m[0], 5000);
    uam_machine_run(g.m[0], 0);
    CHECK(!uam_record_tool_write(g.w, "the test", "a memory write", why, sizeof(why))
          && strstr(why, "/rec"), "a write while recording refused: %s", why);
    uam_monitor *mon = uam_monitor_create(g.m[0], g.host, &(uam_monitor_config){ 0 });
    char *out = NULL;
    CHECK(mon && uam_monitor_execute(mon, "write 0x300 w1 7", &out) == UAM_ERR_REJECTED
          && out && strstr(out, "/rec"), "the monitor's write refused: %s", out ? out : "");
    free(out);
    out = NULL;
    CHECK(mon && uam_monitor_execute(mon, "x 0x300 4", &out) == UAM_OK, "a read is free: %s",
          out ? out : "");
    free(out);
    uam_monitor_destroy(mon);
    CHECK(uam_world_require(g.w, UAM_NEED_RESTORABLE, "the test") == UAM_OK,
          "UAM_NEED_RESTORABLE holds");
    CHECK(uam_world_require(g.w, UAM_NEED_DETERMINISTIC, "the test") == UAM_ERR_INVALID,
          "a recorded run is live");
    CHECK(uam_world_snapshot_restore(g.w, ws) == UAM_OK, "a restore while recording");
    char next[140];
    snprintf(next, sizeof(next), "%s.1", bad);
    CHECK(!strcmp(uam_recorder_log(g_rec), next), "recording on in %s", uam_recorder_log(g_rec));
    CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
    CHECK(uam_world_snapshot_restore(g.w, ws) == UAM_OK, "a restore after the end");
    uam_world_snapshot_forget(g.w, ws);
    uam_world_snapshot_free(ws);
    rig_free(&g);
    unlink(next);

    /* A replayed run is deterministic. */
    CHECK(rig_make(&g, &r) && g_rep, "the world");
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK, "begin");
    CHECK(uam_world_require(g.w, UAM_NEED_DETERMINISTIC, "the test") == UAM_OK,
          "a replayed run is deterministic");
    rig_free(&g);
    free(data);
}

/* ---- the log's formats ---------------------------------------------------------------- */

/* The logs kept in unit/record-logs: each written by an ember that wrote that format (1 at
 * 5dbee45, 2 at 230c8f5, 3 at bb997e3) from this test's machines on a cycle clock with the cost
 * table, the bursts cut to 300 bytes; the state digests at the pause points as it printed
 * them. They cannot be made again from this tree. A log of format 1 was closed before the
 * streams' places were state (format 2): from its first entry on, a replay of it has them in
 * its digests and the recording had not, so it enters every entry, reaches the end and
 * disagrees there. Its digests here are a replay's (at bb997e3 as now; with the places left
 * out they are the recording's: 0x31e426e7fc5316fc, 0xad2a8e5b77e084ff, 0x55ee150cc210f8ca). */
static void test_kept(void)
{
    static const struct { const char *name; opts o; uint64_t d[NPAUSE]; } kept[] = {
        { "format1.log", { .k = CLOCK_CYCLE, .shape = SHAPE_ONE },
          { 0xb6444f19abbdd736, 0xca04a42ac9b31504, 0x5c2edca1d61d02ee, 0x8f2e43d4c6a61edf } },
        { "format2.log", { .k = CLOCK_CYCLE, .shape = SHAPE_PAIR },
          { 0x7fb28f15320db178, 0x6768e9419f50d850, 0x3a891fef1f49174b, 0xe79ebf7f8136035f } },
        { "format3.log", { .k = CLOCK_CYCLE, .shape = SHAPE_PAIR, .input = true },
          { 0x57f3c2933042d279, 0x97893295f09f0949, 0x326a0b66ad22f8fd, 0xe103024eed5f0ba8 } },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(kept); i++)
        for (int how = 0; how < 3; how++) {   /* the interpreter, the JIT, on threads */
            opts o = kept[i].o;
            o.jit = how == 1;
            o.threads = how == 2;
            if (o.threads && o.shape < SHAPE_PAIR)
                continue;
            char buf[200], path[512];
            set_where(buf, sizeof(buf), &o, kept[i].name);
            snprintf(path, sizeof(path), "%s/%s", RECORD_LOGS, kept[i].name);
            uint64_t d[NPAUSE] = { 0 };
            uam_replay_result res = { 0 };
            unsigned polls = 0;
            replay_run(&o, path, d, &res, &polls);
            if (i == 0) {
                CHECK(res.reached_end && !res.diverged && res.differs == 0
                      && res.entered == res.entries, "format 1: entered whole: %s", res.why);
                for (unsigned k = 0; k < NPAUSE; k++)
                    CHECK(d[k] == kept[i].d[k], "format 1: pause %u: digest 0x%016llx", k,
                          ULL(d[k]));
            } else {
                check_replay(&res, res.entries, polls, kept[i].d, d, 0, "a kept log");
            }
            CHECK(res.entries > 8, "it has entries (%llu)", ULL(res.entries));
        }
}

/* A log being put together. */
typedef struct bytes {
    uint8_t b[8192];
    size_t  n;
} bytes;

static void put(bytes *o, uint64_t v, unsigned n)
{
    for (unsigned i = 0; i < n && o->n < sizeof(o->b); i++)
        o->b[o->n++] = (uint8_t)(v >> (8 * i));
}

static void put_text(bytes *o, const char *s)
{
    put(o, strlen(s), 2);
    for (; *s; s++)
        put(o, (uint8_t)*s, 1);
}

static uint64_t le(const uint8_t *p, unsigned n)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < n; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

/* What the made log has wrong. */
typedef enum {
    FINE, SLOT_ONLY, DRIVE_ONLY, NODE_ONLY,   /* read whole */
    CLASS_LOW, CLASS_HIGH, MACHINE_OUT, NODE_SYNC, NODE_PORTS, STORE_THROUGH, STORE_MODE,
    ENTRY_ON_SLOT, CHANGE_ON_STREAM, CHANGE_ON_NODE, OUT_NAMED, IN_NAMELESS, MSG_ON_SLOT,
    MSG_IN_TIME, MSG_EARLY, MSG_PORT, MSG_LONG, LINE_ON_DRIVE, LINE_EVENT, NO_SOURCE, NO_TAG,
    BACK_IN_TIME, END_COUNT, END_HASH, END_SHORT, END_MORE, N_WRONG
} wrong;

/* One source's place while its entries are written. */
typedef struct made_src {
    uint64_t n, h;
} made_src;

/* The record from `from` on (its source at from + 9, its body after it) enters source s. */
static void made_entry(const bytes *o, size_t from, made_src *s, unsigned skip)
{
    const uint64_t prime = 0x100000001b3u;
    uint64_t h = s->n ? s->h : 0xcbf29ce484222325u;
    const size_t body = from + 13 + skip;
    h = (h ^ le(o->b + from + 1, 8)) * prime;
    h = (h ^ (o->n - body)) * prime;
    for (size_t i = body; i < o->n; i++)
        h = (h ^ o->b[i]) * prime;
    s->n++;
    s->h = h;
}

/* A log of format 4 with a source and an entry of every kind, of the machine list, start and
 * script of `real` (a log this ember wrote, whose two streams' entries are left out but for
 * one of the first's), with `w` wrong. false: `real` is not laid out as record.h says. */
static bool make_log(bytes *o, const uint8_t *real, size_t len, wrong w)
{
    static const uint8_t tty[] = { 2, 0, 0, 0, UAM_BACKEND_CHARDEV, 3, 0, 't', 't', 'y' };
    static const uint8_t net[] = { UAM_BACKEND_NETDEV, 3, 0, 'n', 'e', 't' };
    memset(o, 0, sizeof(*o));
    size_t src = 0;
    while (src + 200 < len && memcmp(real + src, tty, sizeof(tty)))
        src++;
    size_t at = src + sizeof(tty) + 4 + 16;
    if (src + 200 >= len || src > 2000 || memcmp(real + at, net, sizeof(net)))
        return false;
    at += sizeof(net) + 4 + 16;
    const size_t scripts = at;
    const uint64_t nscripts = le(real + at, 4);
    at += 4;
    for (uint64_t i = 0; i < nscripts; i++) {
        at += 2 + le(real + at, 2);
        at += 2 + le(real + at, 2) + 8;
    }
    const size_t stores = at;
    if (le(real + at, 4) != 0)
        return false;
    at += 4;
    while (at + 17 < len && real[at] == 1)
        at += 17 + le(real + at + 13, 4);
    if (at >= len || real[at] != 2 || len - at < 36)
        return false;
    const size_t closing = at, tail = 2 * 16;

    enum { TTY, NET, SLOT, DRIVE, NODE, NSRC };
    const bool slot = w != DRIVE_ONLY && w != NODE_ONLY, drive = w != SLOT_ONLY && w != NODE_ONLY,
               node = w != SLOT_ONLY && w != DRIVE_ONLY;
    memcpy(o->b, real, src);
    o->n = src;
    put(o, 2 + slot + drive + node, 4);
    uint32_t idx[NSRC] = { 0, 1 }, ns = 2;
    static const uint8_t cls[NSRC] = { UAM_BACKEND_CHARDEV, UAM_BACKEND_NETDEV, 16, 17, 18 };
    static const char *const name[NSRC] = { "tty", "net", "slot0", "fdc.a", "n0" };
    const bool have[NSRC] = { true, true, slot, drive, node };
    for (int k = 0; k < NSRC; k++) {
        if (!have[k])
            continue;
        if (k >= SLOT)
            idx[k] = ns++;
        put(o, k == SLOT && w == CLASS_LOW ? 15 : k == NODE && w == CLASS_HIGH ? 19 : cls[k], 1);
        put_text(o, name[k]);
        put(o, k == DRIVE && w == MACHINE_OUT ? 1 : 0, 4);
        put(o, 0, 8);
        put(o, 0, 8);
        if (k == NODE) {
            put(o, w == NODE_SYNC ? 3 : UAM_LINK_EXACT, 1);
            put(o, 1000000000000u, 8);
            put(o, 1000000, 8);
            put(o, 1, 1);
            put(o, w == NODE_PORTS ? 0xffffffffu : 2, 4);
            put_text(o, "net0");
            put_text(o, "lan");
            put(o, 50000000, 8);
            put_text(o, "msg0");
            put_text(o, "");
            put(o, 0, 8);
        }
    }
    memcpy(o->b + o->n, real + scripts, stores - scripts);
    o->n += stores - scripts;
    put(o, 2, 4);
    put_text(o, "disk");
    put(o, w == STORE_THROUGH ? UAM_STORE_PERSISTENT : w == STORE_MODE ? 200 : UAM_STORE_VOLATILE, 1);
    put(o, 512, 4);
    put(o, 128, 8);
    put(o, 0x1234, 8);
    put_text(o, "rom");
    put(o, UAM_STORE_READ_ONLY, 1);
    put(o, 2048, 4);
    put(o, 9, 8);
    put(o, 0x5678, 8);

    made_src s[NSRC] = { { 0 } };
    uint64_t t = 100;
    size_t from = o->n;
#define HEAD(tag, k) (from = o->n, put(o, (tag), 1), put(o, t++, 8), put(o, idx[k], 4))
    HEAD(1, w == ENTRY_ON_SLOT ? SLOT : TTY);
    put(o, 3, 4);
    put(o, 0x636261, 3);
    made_entry(o, from, &s[TTY], 4);
    if (slot) {
        HEAD(3, w == CHANGE_ON_STREAM ? TTY : w == CHANGE_ON_NODE ? NODE : SLOT);
        put(o, w == IN_NAMELESS ? 2 : w == OUT_NAMED ? 0 : 1, 4);
        put_text(o, w == IN_NAMELESS ? "" : "card");
        made_entry(o, from, &s[SLOT], 0);
        HEAD(3, SLOT);
        put(o, 0, 4);
        put_text(o, "");
        made_entry(o, from, &s[SLOT], 0);
    }
    if (drive) {
        HEAD(3, DRIVE);
        put(o, 2, 4);
        put_text(o, "disk2");
        made_entry(o, from, &s[DRIVE], 0);
    }
    if (node) {
        HEAD(5, w == LINE_ON_DRIVE ? DRIVE : NODE);
        put(o, w == LINE_EVENT ? 3 : UAM_LINK_EV_UP, 1);
        made_entry(o, from, &s[NODE], 0);
        for (int late = 0; late < 2; late++) {
            HEAD(4, w == MSG_ON_SLOT ? SLOT : NODE);
            put(o, w == MSG_IN_TIME ? 2 : !late, 1);
            put(o, w == MSG_EARLY ? t - 2 : t + 50, 8);
            put(o, w == MSG_PORT ? 2 : (unsigned)late, 4);
            put(o, 123456789, 8);           /* time, key, flags, kind, sender, sequence */
            put(o, 0x1122334455667788u, 8);
            for (unsigned i = 1; i <= 4; i++)
                put(o, i, 4);
            put(o, w == MSG_LONG ? 0xfffffff0u : late ? 0 : 5, 4);
            for (unsigned i = 0; i < 5 && !late; i++)
                put(o, 0xA0 + i, 1);
            made_entry(o, from, &s[NODE], 0);
        }
        HEAD(5, NODE);
        put(o, UAM_LINK_EV_DOWN, 1);
        made_entry(o, from, &s[NODE], 0);
    }
    if (w == NO_SOURCE || w == NO_TAG || w == BACK_IN_TIME) {
        if (w == BACK_IN_TIME)
            t = 50;
        HEAD(w == NO_TAG ? 6 : 1, TTY);
        if (w == NO_SOURCE)
            o->b[o->n - 4] = (uint8_t)ns;
        put(o, 0, 4);
        made_entry(o, from, &s[TTY], 4);
    }
#undef HEAD
    memcpy(o->b + o->n, real + closing, len - closing - tail);
    o->n += len - closing - tail;
    for (int k = 0; k < NSRC; k++)
        if (have[k]) {
            put(o, s[k].n + (k == NODE && w == END_COUNT), 8);
            put(o, s[k].h ^ (k == SLOT && w == END_HASH), 8);
        }
    if (w == END_SHORT)
        o->n -= 16;
    if (w == END_MORE)
        put(o, 0, 1);
    return true;
}

/* Whether a replayer takes the log `b` (its reason not to, in *why). */
static bool readable(const char *path, const uint8_t *b, size_t n, const char **why)
{
    write_all(path, b, n);
    uam_world *w = uam_world_new();
    log_capture(UAM_LOG_ERROR);
    const bool ok = uam_world_add_replayer(w, "rep", path) != NULL;
    *why = log_release();
    uam_world_free(w);
    return ok;
}

static void test_format4(void)
{
    where = "format 4";
    const opts o = { .k = CLOCK_CYCLE, .jit = false };
    char log[128], bad[128];
    path_of(log, sizeof(log), "r.log");
    path_of(bad, sizeof(bad), "bad.log");
    uint64_t d[NPAUSE];
    unsigned polls;
    record_run(&o, log, d, &polls);
    uint8_t *real = NULL;
    size_t len = 0;
    CHECK(read_all(log, &real, &len) && len > 64 && real[8] == 4, "a recording is format 4");
    bytes b;
    const char *why;
    if (!make_log(&b, real, len, FINE)) {
        CHECK(false, "a recording's log is laid out as record.h says");
        free(real);
        return;
    }
    static const struct { wrong w; const char *what, *why; } cases[N_WRONG] = {
        [FINE]             = { FINE, "every source and entry kind", NULL },
        [SLOT_ONLY]        = { SLOT_ONLY, "a slot", NULL },
        [DRIVE_ONLY]       = { DRIVE_ONLY, "a drive", NULL },
        [NODE_ONLY]        = { NODE_ONLY, "a link node", NULL },
        [CLASS_LOW]        = { CLASS_LOW, "a source of class 15", "its header" },
        [CLASS_HIGH]       = { CLASS_HIGH, "a source of class 19", "its header" },
        [MACHINE_OUT]      = { MACHINE_OUT, "a source of no machine", "its header" },
        [NODE_SYNC]        = { NODE_SYNC, "a hub of no known time", "its header" },
        [NODE_PORTS]       = { NODE_PORTS, "more ports than the file", "its header" },
        [STORE_THROUGH]    = { STORE_THROUGH, "a store written through", "its header" },
        [STORE_MODE]       = { STORE_MODE, "a store of no known mode", "its header" },
        [ENTRY_ON_SLOT]    = { ENTRY_ON_SLOT, "bytes into a slot", "entry 1 " },
        [CHANGE_ON_STREAM] = { CHANGE_ON_STREAM, "a change of a stream", "entry 2 " },
        [CHANGE_ON_NODE]   = { CHANGE_ON_NODE, "a change of a link node", "entry 2 " },
        [OUT_NAMED]        = { OUT_NAMED, "nothing in, with a name", "entry 2 " },
        [IN_NAMELESS]      = { IN_NAMELESS, "something in, with none", "entry 2 " },
        [MSG_ON_SLOT]      = { MSG_ON_SLOT, "a message to a slot", "entry 6 " },
        [MSG_IN_TIME]      = { MSG_IN_TIME, "neither in time nor at once", "entry 6 " },
        [MSG_EARLY]        = { MSG_EARLY, "due before it arrived", "entry 6 " },
        [MSG_PORT]         = { MSG_PORT, "a port the node has not", "entry 6 " },
        [MSG_LONG]         = { MSG_LONG, "a message longer than the file", "entry 6 " },
        [LINE_ON_DRIVE]    = { LINE_ON_DRIVE, "a line event of a drive", "entry 5 " },
        [LINE_EVENT]       = { LINE_EVENT, "an unknown line event", "entry 5 " },
        [NO_SOURCE]        = { NO_SOURCE, "an entry of no source", "entry 9 " },
        [NO_TAG]           = { NO_TAG, "a record of tag 6", "tag 6" },
        [BACK_IN_TIME]     = { BACK_IN_TIME, "an entry before the last", "goes back" },
        [END_COUNT]        = { END_COUNT, "another count at the end",
                               "the link node n0's entries are not those of the closing record" },
        [END_HASH]         = { END_HASH, "another hash at the end",
                               "the slot slot0's entries are not those of the closing record" },
        [END_SHORT]        = { END_SHORT, "a source without its end", "truncated closing" },
        [END_MORE]         = { END_MORE, "a byte more", "bytes after" },
    };
    for (int w = 0; w < N_WRONG; w++) {
        make_log(&b, real, len, (wrong)w);
        const bool ok = readable(bad, b.b, b.n, &why);
        CHECK(ok == !cases[w].why && (ok || strstr(why, cases[w].why)), "%s: %s: %s",
              cases[w].what, ok ? "read" : "refused", why);
    }
    /* Format 3 knows no such source and no such entry. */
    make_log(&b, real, len, FINE);
    b.b[8] = 3;
    CHECK(!readable(bad, b.b, b.n, &why) && strstr(why, "corrupt"), "in format 3: %s", why);

    /* Read whole, and refused at begin by the first source the world has not. */
    static const struct { wrong w; const char *why; unsigned n; } begun[] = {
        { FINE, "the log's slot slot0 is no slot of machine main", 8 },
        { SLOT_ONLY, "the log's slot slot0 is no slot of machine main", 3 },
        { DRIVE_ONLY, "the log's drive fdc.a is no drive of machine main", 2 },
        { NODE_ONLY, "the log's link node n0 is no node of machine main", 5 },
    };
    opts r = o;
    r.place = PLACE_REPLAYER;
    r.log = bad;
    for (size_t i = 0; i < UAM_ARRAY_LEN(begun); i++) {
        make_log(&b, real, len, begun[i].w);
        write_all(bad, b.b, b.n);
        rig g;
        char text[300] = "";
        if (!rig_make(&g, &r) || !g_rep) {
            CHECK(false, "the world with the made log");
            continue;
        }
        uam_replay_result res;
        uam_replayer_result(g_rep, &res);
        CHECK(res.entries == begun[i].n, "%llu entries read, %u written", ULL(res.entries),
              begun[i].n);
        digest_now(g.w);   /* (a snapshot with such a log placed) */
        CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, text, sizeof(text))
              == UAM_ERR_INVALID && strstr(text, begun[i].why), "refused: %s", text);
        rig_free(&g);
    }

    /* Cut anywhere it is refused; with any byte changed it is refused or read. */
    make_log(&b, real, len, FINE);
    unsigned taken = 0;
    for (size_t n = 0; n < b.n; n++)
        taken += readable(bad, b.b, n, &why);
    CHECK(!taken, "%u of the log's %zu prefixes read as a log", taken, b.n);
    for (size_t i = 0; i < b.n; i++)
        for (int k = 0; k < 3; k++) {
            static const uint8_t x[] = { 0x01, 0x80, 0xFF };
            b.b[i] ^= x[k];
            const bool ok = readable(bad, b.b, b.n, &why);
            CHECK(ok || strstr(why, "bad.log: "), "byte %zu changed: %s", i, why);
            b.b[i] ^= x[k];
        }
    free(real);
}

/* ---- changes from outside ------------------------------------------------------------------- */

static uint64_t now_of(const rig *g) { return uam_clock_now(uam_machine_clock(g->m[0])); }

static uam_device *card_of(const rig *g, unsigned i, const char *name)
{
    return uam_slot_find(g->slot[i], name);
}

/* Record six changes at given ticks (one asked for twice, one of what is in already) and one
 * the end leaves waiting; the digest at the last tick. */
#define N_ASKED 6
#define ASK_END 9000u
static uint64_t record_asked(const opts *base, const char *log, unsigned *seen)
{
    opts o = *base;
    o.place = PLACE_RECORDER;
    o.still = true;
    o.log = log;
    rig g;
    if (!rig_make(&g, &o))
        return 0;
    begin_rec(&g, UAM_RECORD_POWER_ON);
    static const char *const what[N_ASKED] = { "card", NULL, "card2", "card2", "card", NULL };
    const uint64_t before = uam_recorder_entries(g_rec);
    *seen = 0;
    for (unsigned k = 0; k < N_ASKED; k++) {
        run_until(&g, 1000 * (k + 1));
        uam_device *d = what[k] ? card_of(&g, 0, what[k]) : NULL, *want;
        uint64_t when = 0;
        if (k == 2)
            CHECK(uam_slot_change(g.slot[0], NULL) == UAM_OK, "one the next replaces");
        CHECK(uam_slot_change(g.slot[0], d) == UAM_OK, "asked for");
        CHECK(uam_slot_asked(g.slot[0], &want, &when) && want == d && when == now_of(&g) + 1,
              "it enters a tick after: at %llu, asked at %llu", ULL(when), ULL(now_of(&g)));
        CHECK(uam_slot_now(g.slot[0]) != d || k == 3, "not made yet");
        run_until(&g, 1000 * (k + 1) + 20);
        CHECK(uam_slot_now(g.slot[0]) == d && !uam_slot_asked(g.slot[0], NULL, NULL), "made");
    }
    *seen = (unsigned)(uam_recorder_entries(g_rec) - before);
    CHECK(*seen >= N_ASKED, "an entry each: %u", *seen);
    run_until(&g, ASK_END);
    const uint64_t d = digest_now(g.w);
    CHECK(uam_slot_change(g.slot[0], card_of(&g, 0, "card")) == UAM_OK
          && digest_now(g.w) == d, "one asked for and not entered is in no snapshot");
    CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
    CHECK(uam_slot_asked(g.slot[0], NULL, NULL), "it stands after the recording's end");
    run_until(&g, ASK_END + 20);
    CHECK(uam_slot_now(g.slot[0]) == card_of(&g, 0, "card"), "and enters, in no log");
    rig_free(&g);
    return d;
}

static bool begin_refused(const opts *base, const char *log, bool asked, const char *want)
{
    opts o = *base;
    o.place = PLACE_REPLAYER;
    o.log = log;
    rig g;
    char why[300] = "";
    if (!rig_make(&g, &o) || !g_rep)
        return false;
    if (asked)
        CHECK(uam_slot_change(g.slot[0], NULL) == UAM_OK, "asked for before the replay");
    log_capture(UAM_LOG_ERROR);
    const bool no = uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why))
                    == UAM_ERR_INVALID;
    log_release();
    CHECK(no && strstr(why, want), "refused by \"%s\": %s", want, why);
    rig_free(&g);
    return no;
}

/* The same of a drive: a change is made the tick after, an entry each, and at that tick in the
 * replay; what a replay refuses of a world whose drives are not the log's. */
static void test_media_changes(void)
{
    where = "changes of a medium";
    char log[128], none[128];
    path_of(log, sizeof(log), "c.log");
    path_of(none, sizeof(none), "bad.log");
    opts o = { .k = CLOCK_CYCLE, .jit = true, .drives = 1, .still = true };
    opts r = o;
    r.place = PLACE_RECORDER;
    r.log = log;
    rig g;
    if (!rig_make(&g, &r))
        return;
    begin_rec(&g, UAM_RECORD_POWER_ON);
    static const unsigned what[] = { 2, 0, 1, 1, 0, 2 };
    uam_media *a = &g.unit[0]->a;
    uint64_t at[UAM_ARRAY_LEN(what)], sums[UAM_ARRAY_LEN(what)];
    for (unsigned k = 0; k < UAM_ARRAY_LEN(what); k++) {
        run_until(&g, 5000 * (k + 1) + 7 * k);
        uam_blockdev *want = what[k] ? uam_media_at(a, what[k] - 1) : NULL, *bd;
        const uint64_t changes = g.unit[0]->changes;
        CHECK(uam_media_change(a, want) == UAM_OK && uam_media_asked(a, &bd, &at[k]) && bd == want
              && at[k] == now_of(&g) + 1, "it enters a tick after");
        run_until(&g, at[k] + 20);
        CHECK(uam_media_now(a) == want && g.unit[0]->changes == changes + (k != 3), "made");
        sums[k] = g.unit[0]->sum;
    }
    run_until(&g, 40000);
    const uint64_t d = digest_now(g.w);
    CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
    rig_free(&g);

    r.place = PLACE_REPLAYER;
    for (int jit = 0; jit < 2; jit++) {
        char why[300];
        r.jit = jit;
        if (!rig_make(&g, &r) || !g_rep) {
            CHECK(false, "the replay's world");
            return;
        }
        a = &g.unit[0]->a;
        CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK, "%s", why);
        for (unsigned k = 0; k < UAM_ARRAY_LEN(what); k++) {
            /* (an instruction takes up to 7 ticks: before it, before the tick) */
            run_until(&g, at[k] - 1);
            const uam_blockdev *was = k ? what[k - 1] ? uam_media_at(a, what[k - 1] - 1) : NULL
                                        : uam_media_at(a, 0);
            CHECK(uam_media_now(a) == was, "change %u is not made before its tick", k);
            run_until(&g, at[k] + 20);
            CHECK(uam_media_now(a) == (what[k] ? uam_media_at(a, what[k] - 1) : NULL)
                  && g.unit[0]->sum == sums[k], "change %u is made at it", k);
        }
        log_capture(UAM_LOG_ERROR);
        const uam_status st = uam_media_change(a, NULL);
        const char *said = log_release();
        CHECK(st == UAM_ERR_ILLEGAL && strstr(said, "disk.a: a change from outside is refused: "
              "the replay /rep follows its log"), "refused: %s", said);
        run_until(&g, 40000);
        uam_replay_result res;
        uam_replayer_result(g_rep, &res);
        CHECK(res.agree && digest_now(g.w) == d, "the replay agrees: %s", res.why);
        rig_free(&g);
    }

    /* Media in another order; one asked for before; a drive more than the log has; one less. */
    opts x = o;
    x.shuffled = true;
    begin_refused(&x, log, false, "the drive disk.a's medium 2 is m0-y in the log, m0-x in the world");
    x = o;
    x.drives = 2;
    begin_refused(&x, log, false, "the drive disk.b of machine main is not in the log");
    x.place = PLACE_RECORDER;
    x.log = none;
    if (!rig_make(&g, &x))
        return;
    begin_rec(&g, UAM_RECORD_POWER_ON);
    run_until(&g, 1000);
    CHECK(uam_recorder_end(g_rec) == UAM_OK, "end");
    rig_free(&g);
    begin_refused(&o, none, false, "the log's drive disk.b is no drive of machine main");
}

/* What the source's index and name stand for, and what is refused. */
static void test_changes(bool jit)
{
    where = jit ? "changes, jit" : "changes, interpreter";
    char log[128], bad[128];
    path_of(log, sizeof(log), "c.log");
    path_of(bad, sizeof(bad), "bad.log");
    opts o = { .k = CLOCK_CYCLE, .jit = jit, .slot = true };
    unsigned n = 0;
    const uint64_t d = record_asked(&o, log, &n);

    /* Replayed: the program refused a change while it follows the log, the monitor's way ends
     * the replay and is taken. */
    for (int tool = 0; tool < 2; tool++) {
        opts p = o;
        p.place = PLACE_REPLAYER;
        p.log = log;
        rig g;
        char why[300];
        if (!rig_make(&g, &p) || !g_rep) {
            CHECK(false, "the replay's world");
            return;
        }
        CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK,
              "begin: %s", why);
        run_until(&g, 3500);
        log_capture(UAM_LOG_ERROR);
        const uam_status st = uam_slot_change(g.slot[0], NULL);
        const char *said = log_release();
        CHECK(st == UAM_ERR_ILLEGAL && strstr(said, "slot0: a change from outside is refused: "
              "the replay /rep follows its log"), "refused: %s", said);
        if (tool) {
            uam_record_tool_input(g.w, "the test", "slot");
            CHECK(uam_slot_change(g.slot[0], NULL) == UAM_OK, "taken by a replay that ended");
        }
        run_until(&g, ASK_END);
        uam_replay_result res;
        uam_replayer_result(g_rep, &res);
        if (tool)
            CHECK(res.diverged && strstr(res.why, "slot by the test")
                  && uam_slot_now(g.slot[0]) == NULL, "diverged: %s", res.why);
        else
            CHECK(res.agree && res.entered == res.entries && digest_now(g.w) == d,
                  "the replay agrees: %s", res.why);
        rig_free(&g);
    }

    /* Occupants declared in another order: the brick lists differ first. A log whose entry
     * names another: by the entry. */
    opts x = o;
    x.shuffled = true;
    begin_refused(&x, log, false, "in the log");
    begin_refused(&o, log, true, "slot0: a change from outside asked for before the replay has "
                                 "not entered");
    uint8_t *b = NULL;
    size_t len = 0;
    CHECK(read_all(log, &b, &len) && len > 64, "the log");
    if (!b)
        return;
    /* (a change's entry: index 1, "card") */
    static const uint8_t in[] = { 1, 0, 0, 0, 4, 0, 'c', 'a', 'r', 'd' };
    size_t at = 0;
    for (size_t i = 0; i + sizeof(in) <= len && !at; i++)
        at = !memcmp(b + i, in, sizeof(in)) ? i : 0;
    CHECK(at, "the entry in the log");

    /* Cut anywhere it is refused; with any byte changed it is refused when read, or at begin,
     * or replays without agreeing by accident with what was not recorded. */
    if (jit) {
        free(b);
        return;
    }
    const char *why;
    unsigned taken = 0, began = 0, refused = 0;
    for (size_t i = 0; i < len; i++)
        taken += readable(bad, b, i, &why);
    CHECK(!taken, "%u of the log's %zu prefixes read as a log", taken, len);
    for (size_t i = 0; i < len; i++)
        for (int k = 0; k < 3; k++) {
            static const uint8_t f[] = { 0x01, 0x80, 0xFF };
            b[i] ^= f[k];
            const bool ok = readable(bad, b, len, &why);
            CHECK(ok || strstr(why, "bad.log: "), "byte %zu changed: %s", i, why);
            opts p = o;
            p.place = PLACE_REPLAYER;
            p.log = bad;
            rig g;
            if (ok && rig_make(&g, &p)) {
                char no[300] = "";
                log_capture(UAM_LOG_ERROR);
                const bool go = uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, no, sizeof(no))
                                == UAM_OK;
                if (go)
                    uam_machine_run(g.m[0], 3000);
                log_release();
                began += go;
                refused += !go;
                CHECK(go || no[0], "byte %zu changed: refused without a reason", i);
                CHECK(i < at - 17 || i >= at + sizeof(in) || !go, "byte %zu, of a change, "
                      "changed and taken", i);
                rig_free(&g);
            }
            b[i] ^= f[k];
        }
    CHECK(refused, "%u changed logs read were refused at begin, %u began", refused, began);
    free(b);
}

/* ---- stores ------------------------------------------------------------------------------ */

/* A store whose backend cannot tell what it held. */
static uam_status mute_io(uam_blockdev *bd, uint64_t lba, void *buf, uint32_t n)
{
    (void)lba;
    memset(buf, 0, (size_t)n * bd->sector_size);
    return UAM_OK;
}
static const uam_blockdev_ops mute_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "blockdev-test-mute" } },
    .read = mute_io,
};

/* Recording on world o: refused at begin, no log made; the line. */
static void refused_recording(const opts *base, bool flash, bool mute, const char *want)
{
    char log[128];
    path_of(log, sizeof(log), "s.log");
    unlink(log);
    opts o = *base;
    o.place = PLACE_RECORDER;
    o.log = log;
    rig g;
    if (!rig_make(&g, &o)) {
        CHECK(false, "the world");
        return;
    }
    if (flash)
        CHECK(uam_machine_note_write_through(g.m[0], "the flash main/rom writes through to its "
                                             "host file", "keep it") == UAM_OK, "a note");
    if (mute) {
        uam_blockdev *bd = uam_blockdev_new(g.w, "mute", sizeof(*bd), &mute_ops,
                                            UAM_STORE_VOLATILE);
        CHECK(bd && uam_backend_take(&bd->backend, uam_backend_taker(&g.cd[0]->cd.backend))
              == UAM_OK, "a mute store");
    }
    uam_recorder_watch_all(g_rec);
    log_capture(UAM_LOG_ERROR);
    const uam_status st = uam_recorder_begin(g_rec, UAM_RECORD_POWER_ON);
    const char *line = log_release();
    CHECK(st == UAM_ERR_INVALID && strstr(line, want), "a recording refused: %s", line);
    CHECK(access(log, F_OK) != 0, "no log made");
    rig_free(&g);
}

static void refused_replay(const opts *base, const char *log, const char *want)
{
    opts o = *base;
    o.place = PLACE_REPLAYER;
    o.log = log;
    rig g;
    char why[600] = "";
    if (!rig_make(&g, &o) || !g_rep) {
        CHECK(false, "the world");
        return;
    }
    CHECK(uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_ERR_INVALID
          && strstr(why, want), "a replay refused: %s", why);
    rig_free(&g);
}

static void test_stores(void)
{
    where = "stores";
    char img[128], other[128], big[128], log[128], none[128];
    path_of(img, sizeof(img), "disk.img");
    path_of(other, sizeof(other), "other.img");
    path_of(big, sizeof(big), "big.img");
    path_of(log, sizeof(log), "a.log");
    path_of(none, sizeof(none), "b.log");
    static uint8_t data[33 * 512];
    for (size_t i = 0; i < sizeof(data); i++)
        data[i] = (uint8_t)(i * 7 + i / 512);
    write_all(img, data, 32 * 512);
    write_all(big, data, 33 * 512);
    data[31 * 512 + 500] ^= 1;
    write_all(other, data, 32 * 512);

    opts o = { .k = CLOCK_CYCLE, .jit = false, .disk = img };
    uint64_t rd[NPAUSE] = { 0 }, pd[NPAUSE] = { 0 };
    unsigned polls = 0;
    const uint64_t entries = record_run(&o, log, rd, &polls);
    uam_replay_result res = { 0 };
    replay_run(&o, log, pd, &res, &polls);
    check_replay(&res, entries, polls, rd, pd, 0, "a replay with a disk");
    opts x = o;
    x.disk = other;
    refused_replay(&x, log, "the store /disk's image differs from the log's (digest 0x");
    x.disk = big;
    refused_replay(&x, log, "the store /disk has 32 sectors of 512 bytes in the log, 33 of 512 "
                            "in the world");
    x.disk = img;
    x.disk_flags = UAM_BLK_READONLY;
    refused_replay(&x, log, "the store /disk is volatile in the log, read-only in the world");
    x.disk_flags = UAM_BLK_WRITE_THROUGH;
#define LEFT ": a replay would start from what the recording left there; "
    refused_replay(&x, log, "writes through to its host file" LEFT "open it volatile (the default)");
    refused_recording(&x, false, false, "the store /disk (blockdev-file), taken by main/port, "
                      "writes through to its host file" LEFT "open it volatile (the default)");
    x.disk = NULL;
    refused_replay(&x, log, "the log's store /disk is not in the world");
    refused_recording(&x, true, false, "the flash main/rom writes through to its host file" LEFT
                      "keep it");
#undef LEFT
    refused_recording(&x, false, true, "the store /mute (blockdev-test-mute): its image cannot "
                      "be named in a log");
    record_run(&x, none, rd, &polls);
    refused_replay(&o, none, "the store /disk is not in the log");

    /* A log of an older format names no store: said once at info, nothing compared. */
    char path[512];
    snprintf(path, sizeof(path), "%s/format1.log", RECORD_LOGS);
    o.place = PLACE_REPLAYER;
    o.log = path;
    rig g;
    if (rig_make(&g, &o) && g_rep) {
        log_capture(UAM_LOG_INFO);
        const uam_status st = uam_replayer_begin(g_rep, UAM_RECORD_POWER_ON, NULL, 0);
        const char *line = log_release();
        CHECK(st == UAM_OK && strstr(line, "the log (format 1) names no store"),
              "a log of format 1 on a world with a disk: %s", line);
        rig_free(&g);
    }
    unlink(img);
    unlink(other);
    unlink(big);
}

/* Recording on threads is refused (decision 9); one recorder or replayer a world. */
static void test_placing(void)
{
    where = "placing";
    char log[128];
    path_of(log, sizeof(log), "n.log");
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(uam_world_add_threaded_runner(uam_machine_world(m), "runner", NULL), "threads");
    CHECK(uam_world_add_recorder(uam_machine_world(m), "rec", log) != NULL, "placed");
    CHECK(uam_world_seal(uam_machine_world(m)) == UAM_ERR_INVALID
          && strstr(uam_world_fit_error(uam_machine_world(m)), "decision 9"),
          "recording on the threaded runner: %s", uam_world_fit_error(uam_machine_world(m)));
    tm_free(m);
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


int main(int argc, char **argv)
{
    const unsigned rounds = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 10) : 100;
    uam_log_set_threshold(UAM_LOG_ERROR);
    snprintf(logdir, sizeof(logdir), "/tmp/test_record.XXXXXX");
    if (getenv("TMPDIR"))
        snprintf(logdir, sizeof(logdir), "%.40s/test_record.XXXXXX", getenv("TMPDIR"));
    if (!mkdtemp(logdir)) {
        perror("mkdtemp");
        return 1;
    }
    for (int k = CLOCK_INSN; k <= CLOCK_CYCLE; k++)
        for (int shape = SHAPE_ONE; shape <= SHAPE_SLEEPER; shape++)
            for (int jit = 0; jit < 2; jit++) {
                const opts o = { .k = (clock_kind)k, .jit = jit, .shape = (shape_kind)shape };
                test_exact(&o);
                opts c = o;
                for (c.calls = 1; c.calls <= 1 + CALLER_Z80; c.calls++)
                    test_exact(&c);
                opts s = o;
                s.slot = true;
                char buf[200];
                set_where(buf, sizeof(buf), &s, "changes from outside");
                round_trip(&s, 2, false);
                opts dr = o;
                dr.drives = 1;
                dr.slot = shape & 1;
                set_where(buf, sizeof(buf), &dr, "media from outside");
                round_trip(&dr, 2, false);
                dr.drives = 0;
                dr.floppy = true;
                set_where(buf, sizeof(buf), &dr, "disks from outside");
                round_trip(&dr, 2, false);
                opts tl = o;
                tl.tool = true;
                set_where(buf, sizeof(buf), &tl, "a tool's input");
                round_trip(&tl, 2, true);
                tl.full = true;
                set_where(buf, sizeof(buf), &tl, "a tool's input, taken by nobody");
                round_trip(&tl, 2, false);
                s.timed = true;
                if (k == CLOCK_CYCLE && shape == SHAPE_ONE) {
                    set_where(buf, sizeof(buf), &s, "changes from outside");
                    round_trip(&s, 2, false);
                }
                s.timed = false;
                s.pester = true;
                if (shape == SHAPE_SLEEPER) {
                    set_where(buf, sizeof(buf), &s, "a machine asleep changed at every poll");
                    round_trip(&s, 2, false);
                }
            }
    /* Streams that stay full while the host polls: what is kept has no room at any poll, and a
     * recording in which that ends a turn of harts in rounds, which no entry tells the replay,
     * is another run (they add up the time, which tells the turns apart). */
    for (int k = CLOCK_UNIT; k <= CLOCK_CYCLE; k++)
        for (int v = 0; v < 4; v++) {
            const opts o = { .k = (clock_kind)k, .jit = v & 1, .shape = SHAPE_HARTS, .full = true,
                             .input = true, .calls = v >> 1 };
            char buf[200];
            set_where(buf, sizeof(buf), &o, "streams that stay full");
            round_trip(&o, 2, false);
        }
    for (int shape = SHAPE_ONE; shape <= SHAPE_SLEEPER; shape++) {
        const opts o = { .k = CLOCK_CYCLE, .jit = false, .shape = (shape_kind)shape };
        test_snapshots(&o);
        test_stopped(&o);
        if (shape >= SHAPE_PAIR) {
            opts t = o;
            t.threads = true;
            test_snapshots(&t);
        }
        opts s = o;
        s.slot = true;
        test_snapshots(&s);
        test_stopped(&s);
        opts d = o;
        d.drives = 1;
        test_snapshots(&d);
        test_stopped(&d);
        opts f = o;
        f.floppy = true;
        test_snapshots(&f);
        test_stopped(&f);
        opts tl = o;
        tl.tool = true;
        test_snapshots(&tl);
        test_stopped(&tl);
        opts c = o;
        for (c.calls = 1; c.calls <= 1 + CALLER_Z80; c.calls++) {
            test_snapshots(&c);
            test_stopped(&c);
        }
        if (shape >= SHAPE_PAIR) {
            s.threads = d.threads = f.threads = true;
            test_snapshots(&s);
            test_snapshots(&d);
            test_snapshots(&f);
        }
    }
    for (unsigned k = UAM_LINK_FREE; k <= UAM_LINK_EXACT; k++)
        for (int shape = SHAPE_ONE; shape <= SHAPE_SLEEPER; shape++) {
            if (k != UAM_LINK_FREE && shape != SHAPE_ONE)
                continue;   /* refused (test_node_refusals) */
            opts o = { .k = CLOCK_CYCLE, .shape = (shape_kind)shape, .link = 1 + k };
            for (int jit = 0; jit < 2; jit++) {
                o.jit = jit;
                test_exact(&o);
                opts dr = o;
                dr.drops = 3;
                char buf[200];
                set_where(buf, sizeof(buf), &dr, "exact");
                round_trip(&dr, 2, false);
            }
            test_snapshots(&o);
            test_stopped(&o);
            o.jit = false;
            o.drops = 3;
            test_snapshots(&o);
            o.threads = shape >= SHAPE_PAIR;
            o.drops = 0;
            if (o.threads)
                test_snapshots(&o);
        }
    for (int k = CLOCK_UNIT; k <= CLOCK_CYCLE; k++)
        for (int v = 0; v < 4; v++)
            test_stopped_in_turn((clock_kind)k, v & 1, v >> 1, false);
    for (int k = CLOCK_UNIT; k <= CLOCK_CYCLE; k++)
        for (int jit = 0; jit < 2; jit++)
            test_stopped_in_turn((clock_kind)k, jit, false, true);
    test_node_refusals();
    test_refusals();
    test_kept();
    test_format4();
    test_changes(false);
    test_changes(true);
    test_media_changes();
    test_stores();
    test_placing();
    test_loop(rounds);
    CHECK(!atomic_load(&fdc_refused), "every access of a floppy controller taken");
    const char *names[] = { "a.log", "b.log", "r.log", "bad.log", "n.log", "s.log", "s.log.1",
                            "s.snap", "s2.snap", "h.log", "c.log" };
    for (size_t i = 0; i < UAM_ARRAY_LEN(names); i++) {
        char p[128];
        path_of(p, sizeof(p), names[i]);
        unlink(p);
    }
    rmdir(logdir);
    printf("test_record: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
