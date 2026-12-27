/*
 * test_world_snapshot.c - A world's snapshot (uam/snapshot.h, uam_world_snapshot_take):
 * every machine of a world and the world's turns, in one snapshot and one file (format 6).
 *
 * Two machines at unlike clock rates, each sending link messages on an in-process bus and
 * changing a cross wire into the other on a timer, each guest folding what reached it into
 * its memory: a snapshot taken between two runs of the world with a message and a
 * cross-wire change in flight both ways, then run on; restored, the world runs on to the
 * same state digest and the same events in the same order, twice, and so does a fresh world
 * of the same shape restored from the snapshot's file. The same with one machine stopped
 * (its turn state comes back) and with a remote window (an owner and a reader, restored
 * together). What is refused: a world snapshot taken inside a remote window's catch-up and
 * inside a turn; one machine of a world of several restored alone; a restore into a world
 * of another shape (a machine more, the machines in another order, a machine with another
 * brick), each naming why; a file of a world of several loaded as a machine's; an older
 * format. A world of one machine: its file is a machine's, byte for byte, its digest the
 * machine's, and it takes a machine of another name. The interpreter and the JIT alike.
 */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "queued.h"   /* the -queued build: crossing queues (tests/unit/queued.h) */
#include "test_machine.h"
#include "uam/isa/riscv.h"
#include "uam/chardev.h"
#include "uam/clock.h"
#include "uam/debug.h"
#include "uam/host.h"
#include "uam/link.h"
#include "uam/snapshot.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

static uint64_t fnv(uint64_t h, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++, v >>= 8)
        h = (h ^ (v & 0xFF)) * UINT64_C(0x100000001B3);
    return h;
}

/* ---- RV32 encodings ---------------------------------------------------------------- */

enum { X0 = 0, T0 = 5, T1 = 6, T2 = 7, S1 = 9, A0 = 10, S3 = 19 };

static uint32_t rv_i(unsigned op, unsigned f3, unsigned rd, unsigned rs1, int imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}

static uint32_t rv_s(unsigned rs2, unsigned rs1, int imm)
{
    uint32_t u = (uint32_t)imm;
    return (u >> 5 & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | 2u << 12 | (u & 0x1F) << 7 | 0x23;
}

static uint32_t rv_add(unsigned rd, unsigned rs1, unsigned rs2)
{
    return rs2 << 20 | rs1 << 15 | rd << 7 | 0x33;
}

static uint32_t rv_lui(unsigned rd, uint32_t v) { return (v & 0xFFFFF000u) | rd << 7 | 0x37; }

static uint32_t rv_j(int off)
{
    uint32_t u = (uint32_t)off;
    return (u >> 20 & 1) << 31 | (u >> 1 & 0x3FF) << 21 | (u >> 11 & 1) << 20
           | (u >> 12 & 0xFF) << 12 | 0x6F;
}

#define CODE 0x1000u
#define DATA 0x8000u
#define DEV  0x10000000u
#define WIN  0x20000000u

/* ---- what happened, in the order it happened (the host's record, not saved) ------------- */

#define EV_MAX 4096

typedef struct ev {
    unsigned m;        /* the machine's index */
    uint64_t tick;
    char     kind;     /* 's' a wire change sent, 'w' one received, 'm' a message sent,
                        * 'l' one received, 'x' the machine stopped */
    uint32_t val;
} ev;

static ev       evs[EV_MAX];
static _Atomic unsigned n_ev;   /* (the threaded runner's workers add events side by side) */
static uint64_t ev_hz[3];   /* each machine's clock rate, by index */

static void ev_add(unsigned m, uint64_t tick, char kind, uint32_t val)
{
    const unsigned k = n_ev++;
    if (k < EV_MAX)
        evs[k] = (ev){ m, tick, kind, val };
}

/* ---- a node: a timer that changes a line and sends a message; what reaches it, kept ------ */

typedef struct nd {
    uam_device     dev;
    uam_machine   *m;
    uam_clock     *clock;
    unsigned       idx;
    uam_signal     out;
    uam_timer      t;
    uint64_t       period, stop_at;
    uint32_t       sent, got;
    uint64_t       hash;
    uam_link_port *port;
    bool           poke;            /* a read takes the world's snapshot (a refusal) */
    unsigned       pk_catchup, pk_turn, pk_other;
    char           pk_line[2][200];
} nd;

static void nd_tick(void *ctx)
{
    nd *d = ctx;
    const uint64_t now = uam_clock_now(d->clock);
    if (d->stop_at && now >= d->stop_at) {
        ev_add(d->idx, now, 'x', 0);
        uam_machine_stop(d->m, 7);
        return;
    }
    d->sent++;
    uam_signal_set(&d->out, (int)(d->sent & 1));
    ev_add(d->idx, now, 's', d->sent & 1);
    if (d->port) {
        const uint8_t f[4] = { (uint8_t)d->idx, (uint8_t)d->sent, (uint8_t)(d->sent >> 8), 0x5A };
        uam_link_send(d->port, 0, 0, UAM_LINK_DATA, f, sizeof(f));
        ev_add(d->idx, now, 'm', d->sent);
    }
    uam_clock_arm(d->clock, &d->t, now + d->period);
}

static void nd_got(nd *d, char kind, uint32_t val)
{
    const uint64_t now = uam_clock_now(d->clock);
    d->got++;
    d->hash = fnv(fnv(fnv(d->hash, now), (uint64_t)kind), val);
    ev_add(d->idx, now, kind, val);
}

static void nd_sink(void *ctx, unsigned input, int level)
{
    (void)input;
    nd *d = ctx;
    if (uam_world_sealed(uam_machine_world(d->m)))
        nd_got(d, 'w', (uint32_t)level);
}

static bool nd_can(void *ctx) { (void)ctx; return true; }

static void nd_rx(void *ctx, const uam_link_msg *msg)
{
    uint32_t v = 0;
    for (size_t i = 0; i < msg->len && i < 4; i++)
        v |= (uint32_t)msg->data[i] << (8 * i);
    nd_got(ctx, 'l', v ^ (msg->flags & UAM_LINK_F_LOST ? 0x80000000u : 0));   /* lost: back */
}

static void nd_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    nd *d = UAM_CONTAINER_OF(uam_device_of(b), nd, dev);
    uam_signal_set(&d->out, 0);
    uam_clock_arm(d->clock, &d->t, uam_clock_now(d->clock) + d->period);
}

static void nd_save(uam_brick *b, uam_state_writer *w)
{
    nd *d = UAM_CONTAINER_OF(uam_device_of(b), nd, dev);
    uam_state_put_u32(w, d->sent);
    uam_state_put_u32(w, d->got);
    uam_state_put_u64(w, d->hash);
    uam_state_put_bool(w, d->out.level);
    uam_state_put_timer(w, &d->t);
}

static void nd_restore(uam_brick *b, uam_state_reader *r)
{
    nd *d = UAM_CONTAINER_OF(uam_device_of(b), nd, dev);
    d->sent = uam_state_get_u32(r);
    d->got = uam_state_get_u32(r);
    d->hash = uam_state_get_u64(r);
    d->out.level = uam_state_get_bool(r);
    uam_state_get_timer(r, &d->t);
}

static void nd_destroy(uam_brick *b)
{
    nd *d = UAM_CONTAINER_OF(uam_device_of(b), nd, dev);
    if (d->clock)
        uam_clock_cancel(d->clock, &d->t);
}

/* Offset 0: what reached it, folded (and, poked, the world's snapshot tried). */
static uam_status nd_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    nd *d = UAM_CONTAINER_OF(dev, nd, dev);
    if (off == 4) {   /* a read that changes the device (a FIFO's pop) */
        d->got++;
        *val = d->got;
        return UAM_OK;
    }
    if (d->poke) {
        uam_world_snapshot *ws = NULL;
        uam_status st = uam_world_snapshot_take(uam_machine_world(d->m), &ws);
        uam_world_snapshot_free(ws);
        const char *e = uam_snapshot_error();
        if (st == UAM_OK)
            d->pk_other++;
        else if (strstr(e, "remote window, whose owner a runs")) {
            if (!d->pk_catchup++)
                snprintf(d->pk_line[0], sizeof(d->pk_line[0]), "%s", e);
        } else if (strstr(e, "machine a is in its turn")) {
            if (!d->pk_turn++)
                snprintf(d->pk_line[1], sizeof(d->pk_line[1]), "%s", e);
        } else {
            d->pk_other++;
        }
    }
    *val = (d->hash ^ d->got) & 0xFFFFFFFFu;
    return UAM_OK;
}

static uam_status nd_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)dev, (void)off, (void)size, (void)val;
    return UAM_OK;
}

static const uam_device_ops nd_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-world-node", .reset = nd_reset,
               .save = nd_save, .restore = nd_restore, .destroy = nd_destroy },
    .read = nd_read, .write = nd_write,
};

/* The outside shape's console: a device that takes the world's chardev "con" (in its seal
 * op) and folds what it receives; and a named input that sets its fold. */
static size_t con_can(void *ctx) { (void)ctx; return 64; }

static void con_rx(void *ctx, const uint8_t *buf, size_t len)
{
    for (size_t i = 0; i < len; i++)
        nd_got(ctx, 'c', buf[i]);
}

static void nd_seal_con(uam_brick *b)
{
    nd *d = UAM_CONTAINER_OF(uam_device_of(b), nd, dev);
    uam_brick *cb = uam_world_find(uam_machine_world(d->m), "/con");
    uam_chardev *cd = cb ? uam_brick_chardev(cb) : NULL;
    if (cd)
        uam_chardev_set_frontend(cd, con_can, con_rx, d);
}

static const uam_device_ops con_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-world-console", .seal = nd_seal_con,
               .save = nd_save, .restore = nd_restore },
    .read = nd_read, .write = nd_write,
};

static uam_status nd_input(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)m;
    nd *d = ctx;
    for (size_t i = 0; i < len; i++)
        d->hash = fnv(d->hash, data[i]);   /* the board's own code: no ember call */
    return UAM_OK;
}

/* ---- worlds ---------------------------------------------------------------------------- */

/* lui s1,DEV; lui a0,DATA; lui s3,SRC; loop: lw t1,0(s1); lw t2,0(s3); add t2,t2,t1;
 * lw t0,0(a0); add t0,t0,t2; addi t0,t0,1; sw t0,0(a0); j loop: what reached the node and
 * what is at SRC (its own memory, or another machine's through a window) folded in. */
static void put_guest(uam_machine *m, uint32_t src)
{
    const uint32_t p[] = { rv_lui(S1, DEV), rv_lui(A0, DATA), rv_lui(S3, src),
                           rv_i(0x03, 2, T1, S1, 0), rv_i(0x03, 2, T2, S3, 4), rv_add(T2, T2, T1),
                           rv_i(0x03, 2, T0, A0, 0), rv_add(T0, T0, T2), rv_i(0x13, 0, T0, T0, 1),
                           rv_s(T0, A0, 0), rv_j(-28) };
    memcpy(uam_bus_region(uam_machine_bus(m), "ram")->host + CODE, p, sizeof(p));
}

typedef struct shape {
    unsigned    n;
    const char *names[3];
    uint64_t    hz[3];
    uint64_t    period[3];
    bool        link, wires, window, extra_dev, poke;
    uint64_t    arb_slot;      /* the bus arbitrated on a grid of this many ps (0: broadcast) */
    bool        outside;       /* b has a console device, a named input, a clock node and a
                                * reset domain (test_outside) */
    uint64_t    stop_a;        /* a stops at this tick of its own (0: never) */
} shape;

typedef struct world {
    uam_world   *w;
    uam_machine *m[3];
    nd          *d[3];
} world;

static uam_machine *by_name(world *x, const char *name)
{
    for (unsigned i = 0; i < 3; i++)
        if (x->m[i] && !strcmp(uam_machine_name(x->m[i]), name))
            return x->m[i];
    return NULL;
}

/* The machines of `sh`, sealed, on the JIT or not; NULL world on failure (reported). */
static world build(const shape *sh, bool jit)
{
    world x = { .w = uam_world_new() };
    for (unsigned i = 0; i < sh->n; i++) {
        uam_machine *m = uam_machine_new(x.w, sh->names[i]);
        if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32)
            || uam_space_map_ram(uam_machine_space(m), "ram", 0, 1u << 16) != UAM_OK
            || uam_clock_set_hz(uam_machine_clock(m), sh->hz[i]) != UAM_OK)
            goto fail;
        uam_machine_set_reset_pc(m, CODE);
        nd *d = uam_device_new(m, "node", sizeof(*d), &nd_ops);
        if (!d || uam_space_map_device(uam_machine_space(m), &d->dev, DEV, 0x100, NULL) != UAM_OK)
            goto fail;
        d->m = m;
        d->clock = uam_machine_clock(m);
        d->period = sh->period[i];
        /* by name, not by the order created: the window's reader is index 1 */
        d->idx = !strcmp(sh->names[i], "a") ? 0 : !strcmp(sh->names[i], "b") ? 1 : 2;
        d->stop_at = d->idx == 0 ? sh->stop_a : 0;
        ev_hz[d->idx] = sh->hz[i];
        uam_timer_init(&d->t, nd_tick, d);
        uam_signal_init(&d->out);
        uam_line_out(&d->dev.brick, "out", &d->out);
        uam_line_in(&d->dev.brick, "in", nd_sink, d, 0);
        if (sh->link) {
            d->port = uam_machine_add_link_port(m, "p", "net", 2000000 + 500000 * d->idx);
            if (!d->port)
                goto fail;
            uam_link_port_set_frontend(d->port, nd_can, nd_rx, NULL, d);
        }
        if (sh->outside && d->idx == 1) {
            nd *c = uam_device_new(m, "con", sizeof(*c), &con_ops);
            uam_clock *nc = uam_clock_node(m, "half", uam_machine_clock(m), 1, 2);
            if (!c || !nc || !uam_reset_domain(m, "dom", NULL)
                || uam_machine_add_input(m, "in", nd_input, d) != UAM_OK
                || !uam_chardev_open(x.w, "con", "null"))
                goto fail;
            c->m = m;
            c->clock = uam_machine_clock(m);
        }
        if (sh->extra_dev && i == 1) {
            nd *e = uam_device_new(m, "extra", sizeof(*e), &nd_ops);
            if (!e)
                goto fail;
            e->m = m;
            e->clock = uam_machine_clock(m);
            e->period = 1000;
            uam_timer_init(&e->t, nd_tick, e);
            uam_signal_init(&e->out);
        }
        x.m[i] = m;
        x.d[i] = d;
    }
    uam_machine *a = by_name(&x, "a"), *b = by_name(&x, "b");
    nd *da = a ? x.d[a == x.m[0] ? 0 : 1] : NULL, *db = b ? x.d[b == x.m[0] ? 0 : 1] : NULL;
    if (sh->wires && a && b) {
        if (uam_wire_cross(uam_line_of(&da->dev.brick, "out"), uam_line_of(&db->dev.brick, "in"),
                           1500000) != UAM_OK
            || uam_wire_cross(uam_line_of(&db->dev.brick, "out"),
                              uam_line_of(&da->dev.brick, "in"), 1700000) != UAM_OK)
            goto fail;
    }
    if (sh->window && a && b
        && uam_space_map_remote(uam_machine_space(b), "win", WIN, 0x1000, uam_machine_space(a),
                                DATA, NULL) != UAM_OK)
        goto fail;
    if (sh->arb_slot && uam_link_hub_add_bus(uam_world_link_hub(x.w), "net", UAM_LINK_ARBITRATED,
                                             sh->arb_slot) != UAM_OK)
        goto fail;
    if (uam_world_seal(x.w) != UAM_OK) {
        fprintf(stderr, "sealing: %s\n", uam_world_fit_error(x.w) ? uam_world_fit_error(x.w) : "");
        goto fail;
    }
    for (unsigned i = 0; i < sh->n; i++) {
        put_guest(x.m[i], sh->window && x.m[i] == b ? WIN : DATA);
        uam_machine_set_jit(x.m[i], jit);
        x.d[i]->poke = sh->poke && x.m[i] == a;
    }
    return x;
fail:
    CHECK(0, "building a world of %u machines", sh->n);
    uam_world_free(x.w);
    return (world){ 0 };
}

static uint64_t world_digest(uam_world *w)
{
    uam_world_snapshot *ws = NULL;
    uint64_t d = uam_world_snapshot_take(w, &ws) == UAM_OK ? uam_world_snapshot_digest(ws) : 0;
    if (ws)
        uam_world_snapshot_forget(w, ws);
    uam_world_snapshot_free(ws);
    return d;
}

/* Run the world to `t` ps in steps of `cut` ps (0: one run). */
static void run_to(uam_world *w, uint64_t t, uint64_t cut)
{
    for (uint64_t at = cut; cut && at < t; at += cut)
        uam_world_run(w, at);
    uam_world_run(w, t);
}

/* The events in the world's order: by their time in the world, then by machine; each
 * machine's own in the order they happened (the host's record interleaves the machines as
 * their turns ran, which is not the guests' to see). */
static uint64_t ev_ps(const ev *e)
{
    return (uint64_t)((unsigned __int128)e->tick * 1000000000000u / ev_hz[e->m]);
}

static void world_order(ev *v, unsigned n)
{
    for (unsigned i = 1; i < n; i++) {   /* stable */
        ev e = v[i];
        unsigned j = i;
        for (; j > 0 && (ev_ps(&v[j - 1]) > ev_ps(&e)
                         || (ev_ps(&v[j - 1]) == ev_ps(&e) && v[j - 1].m > e.m)); j--)
            v[j] = v[j - 1];
        v[j] = e;
    }
}

static bool same_events(const ev *a, unsigned na, const ev *b, unsigned nb, unsigned *at)
{
    static ev x[EV_MAX], y[EV_MAX];
    if (na > EV_MAX || nb > EV_MAX)
        return false;
    memcpy(x, a, sizeof(ev) * na);
    memcpy(y, b, sizeof(ev) * nb);
    world_order(x, na);
    world_order(y, nb);
    for (*at = 0; *at < na && *at < nb; (*at)++)
        if (x[*at].m != y[*at].m || x[*at].tick != y[*at].tick || x[*at].kind != y[*at].kind
            || x[*at].val != y[*at].val)
            return false;
    return na == nb;
}

/* Sent and not yet received, of each kind, by the events so far. */
static void in_flight(unsigned *wires, unsigned *msgs)
{
    int w = 0, m = 0;
    for (unsigned i = 0; i < n_ev && i < EV_MAX; i++) {
        w += evs[i].kind == 's' ? 1 : evs[i].kind == 'w' ? -1 : 0;
        m += evs[i].kind == 'm' ? 1 : evs[i].kind == 'l' ? -1 : 0;
    }
    *wires = w > 0 ? (unsigned)w : 0;
    *msgs = m > 0 ? (unsigned)m : 0;
}

static char tmpdir[256];

static const char *tmp_path(const char *name)
{
    static char p[2][400];
    static int k;
    k ^= 1;
    snprintf(p[k], sizeof(p[k]), "%s/%s", tmpdir, name);
    return p[k];
}

/*
 * Save, run, restore, run again: the world `sh` run to END uninterrupted gives a digest and
 * events; cut at MID (its runs cut elsewhere), a snapshot, on to END: the same; restored,
 * on to END: the same, twice; a fresh world restored from the file: the same. With `late`,
 * a second snapshot after a stopped: its turn state comes back.
 */
#define MID UINT64_C(17300000)
#define LATE UINT64_C(33100000)
#define END UINT64_C(40000000)

static void round_trip(const shape *sh, bool jit, const char *what)
{
    static ev ref[EV_MAX], pre[EV_MAX];
    /* Uninterrupted. */
    n_ev = 0;
    world x = build(sh, jit);
    if (!x.w)
        return;
    run_to(x.w, END, 0);
    const uint64_t d_end = world_digest(x.w);
    const unsigned n_ref = n_ev;
    memcpy(ref, evs, sizeof(ev) * (n_ev < EV_MAX ? n_ev : EV_MAX));
    uam_world_free(x.w);
    CHECK(n_ref > 50 && n_ref < EV_MAX, "%s: %u events", what, n_ref);

    /* Cut at MID, a snapshot there, on to END. */
    n_ev = 0;
    x = build(sh, jit);
    if (!x.w)
        return;
    run_to(x.w, MID, 3700000);
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(x.w, &ws) == UAM_OK, "%s: taken: %s", what, uam_snapshot_error());
    if (!ws) {
        uam_world_free(x.w);
        return;
    }
    const unsigned mark = n_ev;
    memcpy(pre, evs, sizeof(ev) * (mark < EV_MAX ? mark : EV_MAX));
    unsigned fw, fm;
    in_flight(&fw, &fm);
    if (sh->wires)
        CHECK(fw > 0, "%s: a cross-wire change in flight at the snapshot (%u)", what, fw);
    if (sh->link)
        CHECK(fm > 0, "%s: a link message in flight at the snapshot (%u)", what, fm);
    CHECK(uam_world_snapshot_nmachines(ws) == sh->n && uam_world_snapshot_time(ws) <= MID
          && uam_world_snapshot_machine(ws, sh->n - 1) && !uam_world_snapshot_machine(ws, sh->n),
          "%s: %u machines, at %llu ps", what, uam_world_snapshot_nmachines(ws),
          (unsigned long long)uam_world_snapshot_time(ws));
    const uint64_t d_mid = uam_world_snapshot_digest(ws);
    const char *file = tmp_path("world.snap");
    CHECK(uam_world_snapshot_save(ws, file) == UAM_OK, "%s: saved", what);
    uam_world_snapshot *ws2 = NULL;
    if (sh->stop_a) {
        run_to(x.w, LATE, 0);
        CHECK(uam_world_reason(x.w, 0) == UAM_STOP_REQUEST
              && uam_world_reason(x.w, 1) == UAM_STOP_NONE, "%s: a stopped, b runs on", what);
        CHECK(uam_world_snapshot_take(x.w, &ws2) == UAM_OK, "%s: taken after a stopped", what);
    }
    const unsigned mark2 = n_ev;
    run_to(x.w, END, 0);
    unsigned at = 0;
    CHECK(world_digest(x.w) == d_end && same_events(evs, n_ev, ref, n_ref, &at),
          "%s: cut and snapshot taken, as uninterrupted (event %u of %u, %u)", what, at, n_ev,
          n_ref);

    for (int k = 0; k < 2; k++) {
        CHECK(uam_world_snapshot_restore(x.w, ws) == UAM_OK, "%s: restored: %s", what,
              uam_snapshot_error());
        CHECK(world_digest(x.w) == d_mid, "%s: the restored world's digest is the snapshot's",
              what);
        CHECK(uam_world_reason(x.w, 0) == UAM_STOP_NONE, "%s: a runs again", what);
        n_ev = mark;
        run_to(x.w, END, k ? 1100000 : 0);
        CHECK(world_digest(x.w) == d_end && same_events(evs, n_ev, ref, n_ref, &at),
              "%s: restored (%d), ran on as uninterrupted: the same digest and events (event %u "
              "of %u, %u)", what, k, at, n_ev, n_ref);
    }
    if (ws2) {
        CHECK(uam_world_snapshot_restore(x.w, ws2) == UAM_OK, "%s: restored after a stopped", what);
        CHECK(uam_world_reason(x.w, 0) == UAM_STOP_REQUEST
              && uam_world_reason(x.w, 1) == UAM_STOP_NONE,
              "%s: the turn state came back: a stopped, b not", what);
        n_ev = mark2;
        run_to(x.w, END, 0);
        CHECK(world_digest(x.w) == d_end && same_events(evs, n_ev, ref, n_ref, &at),
              "%s: and ran on as uninterrupted (event %u)", what, at);
    }
    uam_world_snapshot_forget(x.w, NULL);
    uam_world_snapshot_free(ws);
    uam_world_snapshot_free(ws2);
    uam_world_free(x.w);

    /* A fresh world of the shape, from the file. */
    x = build(sh, jit);
    if (!x.w)
        return;
    CHECK(uam_world_snapshot_load(file, &ws) == UAM_OK, "%s: loaded: %s", what,
          uam_snapshot_error());
    if (ws) {
        CHECK(uam_world_snapshot_digest(ws) == d_mid, "%s: the file's digest", what);
        CHECK(uam_world_snapshot_restore(x.w, ws) == UAM_OK, "%s: restored from the file: %s", what,
              uam_snapshot_error());
        memcpy(evs, pre, sizeof(ev) * mark);
        n_ev = mark;
        run_to(x.w, END, 0);
        CHECK(world_digest(x.w) == d_end && same_events(evs, n_ev, ref, n_ref, &at),
              "%s: a fresh world from the file ran on as uninterrupted (event %u)", what, at);
        uam_world_snapshot_forget(x.w, ws);
        uam_world_snapshot_free(ws);
    }
    uam_world_free(x.w);
    remove(file);
}

static const shape pair_shape = {
    .n = 2, .names = { "a", "b" }, .hz = { 1000000000u, 400000000u }, .period = { 700, 300 },
    .link = true, .wires = true,
};

static void test_pair(void)
{
    for (int jit = 0; jit < 2; jit++) {
        round_trip(&pair_shape, jit, jit ? "pair, JIT" : "pair, interpreter");
        shape st = pair_shape;
        st.stop_a = 30000;   /* 30 us */
        round_trip(&st, jit, jit ? "a stops, JIT" : "a stops, interpreter");
    }
}

/* An owner a and a reader b of a window onto a's memory, with a cross wire each way. */
static const shape window_shape = {
    .n = 2, .names = { "a", "b" }, .hz = { 1000000000u, 400000000u }, .period = { 900, 500 },
    .wires = true, .window = true,
};

static void test_window(void)
{
    for (int jit = 0; jit < 2; jit++)
        round_trip(&window_shape, jit, jit ? "window, JIT" : "window, interpreter");

    /* The owner or the reader restored alone: refused, naming the world. */
    world x = build(&window_shape, false);
    if (!x.w)
        return;
    run_to(x.w, MID, 0);
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(x.w, &ws) == UAM_OK, "window: taken");
    run_to(x.w, END, 0);
    for (unsigned i = 0; ws && i < 2; i++) {
        CHECK(uam_snapshot_restore(x.m[i], uam_world_snapshot_machine(ws, i)) == UAM_ERR_INVALID
              && strstr(uam_snapshot_error(), "one of the 2 machines of its world")
              && strstr(uam_snapshot_error(), "uam_world_snapshot_restore"),
              "machine %s restored alone: refused: %s", uam_machine_name(x.m[i]),
              uam_snapshot_error());
    }
    /* A machine's own snapshot in a world of several is taken (for its digest). */
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(x.m[0], &s) == UAM_OK, "a machine's own snapshot taken");
    uam_snapshot_free(s);
    uam_world_snapshot_forget(x.w, NULL);
    uam_world_snapshot_free(ws);
    uam_world_free(x.w);
}

/* The owner's guest reads its node, which tries the world's snapshot: refused inside a
 * catch-up (the reader in the middle of its window access) and inside the owner's turn. */
static void test_busy(void)
{
    shape sh = window_shape;
    sh.poke = true;
    world x = build(&sh, false);
    if (!x.w)
        return;
    uam_world_run(x.w, 2000000);
    nd *d = x.d[0];
    CHECK(d->pk_catchup > 0 && d->pk_turn > 0 && !d->pk_other,
          "a world snapshot from inside the world's run refused: %u in a catch-up, %u in a "
          "turn, %u otherwise", d->pk_catchup, d->pk_turn, d->pk_other);
    CHECK(strstr(d->pk_line[0], "machine b is in the middle of an access through a remote "
                 "window, whose owner a runs"), "named: %s", d->pk_line[0]);
    CHECK(strstr(d->pk_line[1], "between two runs of the world"), "named: %s", d->pk_line[1]);
    d->poke = false;
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(x.w, &ws) == UAM_OK, "between two runs: taken");
    uam_world_snapshot_forget(x.w, ws);
    uam_world_snapshot_free(ws);
    uam_world_free(x.w);
}

/* ---- an arbitrated bus ------------------------------------------------------------------ */

/* a and b sending on one arbitrated bus, contending at every slot: a message held in the
 * hub (sent, not yet settled) at a cut is the world's, in its snapshot. */
static const shape arb_shape = {
    .n = 2, .names = { "a", "b" }, .hz = { 1000000000u, 400000000u }, .period = { 700, 300 },
    .link = true, .wires = true, .arb_slot = 3000000,
};

/* Cut the world on an arbitrated bus at every 100 ns from 10 us to 22 us (every turn there
 * and more: the lookahead is 2 us): at each a world snapshot, then the run on to END, a
 * restore into the world that ran past it (whole, and partial), on to END again, and every
 * fourth cut a fresh world restored from the snapshot's file: each END the uncut run's
 * (digest and events), and the snapshot's digest the same however reached. */
static __attribute__((unused)) void test_arbitrated(void)
{
    static ev ref[EV_MAX];
    for (int jit = 0; jit < 2; jit++) {
        const char *be = jit ? "JIT" : "interpreter";
        n_ev = 0;
        world x = build(&arb_shape, jit);
        if (!x.w)
            return;
        run_to(x.w, END, 0);
        const uint64_t d_end = world_digest(x.w);
        const unsigned n_ref = n_ev;
        memcpy(ref, evs, sizeof(ev) * (n_ev < EV_MAX ? n_ev : EV_MAX));
        unsigned lost = 0;
        for (unsigned i = 0; i < n_ref && i < EV_MAX; i++)
            lost += ref[i].kind == 'l' && (ref[i].val & 0x80000000u);
        uam_world_free(x.w);
        CHECK(lost > 5 && n_ref < EV_MAX, "arbitrated (%s): %u messages lost to contention, "
              "%u events", be, lost, n_ref);
        /* A snapshot holding nothing (taken before the first send) restored into the world
         * whose hub holds messages at END: the hub lets them go. */
        x = build(&arb_shape, jit);
        if (!x.w)
            return;
        uam_world_snapshot *w0 = NULL;
        CHECK(uam_world_snapshot_take(x.w, &w0) == UAM_OK
              && !uam_link_hub_holds(uam_world_link_hub(x.w)), "arbitrated: taken at 0");
        const uint64_t d0 = w0 ? uam_world_snapshot_digest(w0) : 0;
        run_to(x.w, END, 0);
        CHECK(uam_link_hub_holds(uam_world_link_hub(x.w)), "arbitrated: the hub holds at END");
        CHECK(w0 && uam_world_snapshot_restore(x.w, w0) == UAM_OK
              && !uam_link_hub_holds(uam_world_link_hub(x.w)) && world_digest(x.w) == d0
              && (run_to(x.w, END, 0), world_digest(x.w) == d_end),
              "arbitrated (%s): restored to 0 from END, the hub holds nothing, and END again", be);
        uam_world_snapshot_forget(x.w, w0);
        uam_world_snapshot_free(w0);
        uam_world_free(x.w);
        unsigned cuts = 0, held = 0, bad_on = 0, bad_whole = 0, bad_part = 0, bad_file = 0,
                 bad_digest = 0, part_kept = 0;
        for (uint64_t t1 = 10000000; t1 <= 22000000; t1 += 100000, cuts++) {
            x = build(&arb_shape, jit);
            if (!x.w)
                return;
            run_to(x.w, t1, 0);
            const bool holds = uam_link_hub_holds(uam_world_link_hub(x.w));
            held += holds;
            uam_world_snapshot *ws = NULL;
            if (uam_world_snapshot_take(x.w, &ws) != UAM_OK) {
                CHECK(0, "arbitrated (%s): taken at %llu: %s", be, (unsigned long long)t1,
                      uam_snapshot_error());
                uam_world_free(x.w);
                continue;
            }
            const uint64_t d_ws = uam_world_snapshot_digest(ws);
            run_to(x.w, END, 0);
            bad_on += world_digest(x.w) != d_end;
            /* restored into the world that ran on, whole */
            bad_whole += uam_world_snapshot_restore(x.w, ws) != UAM_OK
                         || world_digest(x.w) != d_ws
                         || (run_to(x.w, END, 0), world_digest(x.w) != d_end);
            /* and partial: the turn that ran on is undone, whatever it touched */
            unsigned nr = 0;
            bad_part += uam_world_snapshot_restore(x.w, ws) != UAM_OK
                        || (run_to(x.w, END, 0), uam_world_snapshot_restore_changed(x.w, ws, &nr)
                            != UAM_OK)
                        || world_digest(x.w) != d_ws
                        || (run_to(x.w, END, 0), world_digest(x.w) != d_end);
            part_kept += nr < 2;
            if (cuts % 4 == 0) {
                const char *file = tmp_path("arb.snap");
                world y = build(&arb_shape, jit);
                bad_file += !y.w || uam_world_snapshot_save(ws, file) != UAM_OK
                            || uam_world_load_snapshot(y.w, file) != UAM_OK
                            || world_digest(y.w) != d_ws
                            || (run_to(y.w, END, 0), world_digest(y.w) != d_end);
                remove(file);
                uam_world_free(y.w);
            }
            /* reached in pieces of 300 ns, the snapshot's digest the same */
            world z = build(&arb_shape, jit);
            if (z.w) {
                run_to(z.w, t1, 300000);
                bad_digest += world_digest(z.w) != d_ws;
                uam_world_free(z.w);
            }
            uam_world_snapshot_forget(x.w, ws);
            uam_world_snapshot_free(ws);
            uam_world_free(x.w);
        }
        CHECK(held > 10, "arbitrated (%s): the hub held a message at %u of %u cuts", be, held,
              cuts);
        CHECK(!bad_on && !bad_whole && !bad_part && !bad_file && !bad_digest,
              "arbitrated (%s): of %u cuts (%u with a message held), END differs from the "
              "uncut run's: run on %u, restored whole %u, partial %u, from the file %u; the "
              "snapshot's digest reached in pieces differs %u", be, cuts, held, bad_on,
              bad_whole, bad_part, bad_file, bad_digest);
        (void)part_kept;
    }
}

/* ---- changes made from outside a run ---------------------------------------------------- */

/* Each way a machine can change from outside a run of the world: a partial restore
 * (uam_world_snapshot_restore_changed) after it restores the machine changed, and the world
 * stands as the snapshot (its digest); with nothing changed it restores nothing. */
static void test_outside(void)
{
    shape sh = pair_shape;
    sh.outside = true;
    static const char *const what[] = {
        "uam_machine_run", "uam_space_write", "uam_space_read (a device's pop)",
        "uam_space_dma_write", "uam_space_load_bytes", "uam_space_region_enable",
        "uam_space_region_move", "uam_hart_reg_write", "uam_hart_set_pc", "uam_cpu_set_pc",
        "uam_debug_reg_write", "uam_debug_write_space", "uam_line_drive",
        "uam_stream_input (host input)", "uam_link_send", "uam_link_port_inject",
        "uam_clock_node_set", "uam_clock_gate", "uam_reset_domain_pulse", "uam_machine_reset",
        "a named input (uam_machine_note_changed)", "uam_space_romd_dirty"
    };
    const unsigned n_paths = sizeof(what) / sizeof(what[0]);
    for (int jit = 0; jit < 2; jit++) {
        world x = build(&sh, jit);
        if (!x.w)
            return;
        run_to(x.w, MID, 0);
        uam_world_snapshot *ws = NULL;
        CHECK(uam_world_snapshot_take(x.w, &ws) == UAM_OK, "outside: taken");
        if (!ws) {
            uam_world_free(x.w);
            return;
        }
        const uint64_t want = uam_world_snapshot_digest(ws);
        unsigned nr = 9;
        CHECK(uam_world_snapshot_restore_changed(x.w, ws, &nr) == UAM_OK && nr == 0
              && world_digest(x.w) == want, "outside: nothing changed, nothing restored (%u)", nr);
        uam_machine *b = by_name(&x, "b");
        nd *db = x.d[b == x.m[0] ? 0 : 1];
        uam_space *sp = uam_machine_space(b);
        uam_hart *h = uam_machine_hart(b, 0);
        uam_cpu *cpu = uam_hart_cpu(h);
        uam_brick *hb = uam_machine_find(b, "half");
        uam_clock *half = hb ? uam_brick_clock(hb) : NULL;
        for (unsigned p = 0; p < n_paths; p++) {
            uint8_t bytes[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
            uint64_t v = 0;
            bool done = true;
            switch (p) {
            case 0: done = uam_machine_run(b, 50) != UAM_STOP_ERROR; break;
            case 1: done = uam_space_write(sp, DATA, 4, UAM_ACC_LE, 0x12345678u) == UAM_OK; break;
            case 2: done = uam_space_read(sp, DEV + 4, 4, UAM_ACC_LE, &v) == UAM_OK; break;
            case 3: done = uam_space_dma_write(sp, &db->dev, DATA + 8, bytes, 8) == UAM_OK; break;
            case 4: done = uam_space_load_bytes(sp, DATA + 16, bytes, 8) == UAM_OK; break;
            case 5: done = uam_space_region_enable(sp, uam_space_region(sp, "node"), false)
                           == UAM_OK; break;
            case 6: done = uam_space_region_move(sp, uam_space_region(sp, "node"), DEV + 0x1000)
                           == UAM_OK; break;
            case 7: done = uam_hart_reg_write(h, "a0", 0xabcdu) == UAM_OK; break;
            case 8: uam_hart_set_pc(h, CODE + 12); break;
            case 9: uam_cpu_set_pc(cpu, CODE + 16); break;
            case 10: done = uam_debug_reg_write(cpu, 10, 0x5151u, NULL); break;
            case 11: done = uam_debug_write_space(sp, DATA + 24, bytes, 4, NULL, 0) == 4; break;
            case 12: done = uam_line_drive(uam_line_of(&db->dev.brick, "in"), 1) == UAM_OK; break;
            case 13: {
                uam_brick *cb = uam_world_find(x.w, "/con");
                uam_backend *be = cb ? uam_brick_backend(cb) : NULL;
                done = be && uam_stream_input(be, uam_backend_now(be), "hi", 2) == 2;
                break;
            }
            case 14: done = uam_link_send(db->port, 0, 0, UAM_LINK_DATA, bytes, 4); break;
            case 15: {
                const uam_link_msg m = { .time = 0, .kind = UAM_LINK_DATA, .len = 4, .data = bytes };
                done = uam_link_port_inject(db->port, &m, uam_clock_now(uam_machine_clock(b)) + 3)
                       == UAM_OK;
                break;
            }
            case 16: done = half && uam_clock_node_set(half, 1, 4) == UAM_OK; break;
            case 17: done = half && uam_clock_gate(half, false) == UAM_OK; break;
            case 18: uam_reset_domain_pulse(uam_machine_find(b, "dom")); break;
            case 19: done = uam_machine_reset(b, CODE) == UAM_OK; break;
            case 20: {
                const uam_machine_input *in = uam_machine_find_input(b, "in");
                uam_machine_note_changed(b);
                done = in && in->fn(in->ctx, b, bytes, 4) == UAM_OK;
                break;
            }
            case 21: done = true; break;   /* (no ROMD on this world: read in the code) */
            }
            CHECK(done, "outside (%s): %s done", jit ? "JIT" : "interpreter", what[p]);
            /* (no snapshot between the change and the partial restore: a snapshot taken
             * becomes the machines' baseline) */
            nr = 0;
            CHECK(uam_world_snapshot_restore_changed(x.w, ws, &nr) == UAM_OK
                  && (p == 21 || nr >= 1), "outside (%s): %s, then a partial restore: b "
                  "restored (%u machines restored)", jit ? "JIT" : "interpreter", what[p], nr);
            if (p == 12) {   /* hand the line back, and again */
                CHECK(uam_line_drive(uam_line_of(&db->dev.brick, "in"), 0) == UAM_OK,
                      "outside: the line handed back");
                CHECK(uam_world_snapshot_restore_changed(x.w, ws, &nr) == UAM_OK,
                      "outside: handed back, restored");
            }
            CHECK(world_digest(x.w) == want, "outside (%s): %s, then a partial restore: the "
                  "snapshot's state", jit ? "JIT" : "interpreter", what[p]);
            /* the baseline again (the digest's snapshot took it), nothing changed */
            CHECK(uam_world_snapshot_restore(x.w, ws) == UAM_OK
                  && uam_world_snapshot_restore_changed(x.w, ws, &nr) == UAM_OK && nr == 0,
                  "outside: the baseline again (%u)", nr);
        }
        /* And on from there: the run as the uncut world's. */
        run_to(x.w, END, 0);
        const uint64_t end1 = world_digest(x.w);
        uam_world_snapshot_forget(x.w, ws);
        uam_world_snapshot_free(ws);
        uam_world_free(x.w);
        x = build(&sh, jit);
        if (x.w) {
            run_to(x.w, MID, 0);
            run_to(x.w, END, 0);
            CHECK(world_digest(x.w) == end1, "outside (%s): on to END as the uncut run",
                  jit ? "JIT" : "interpreter");
            uam_world_free(x.w);
        }
    }
}

/* ---- refusals ---------------------------------------------------------------------------- */

static void test_shapes(void)
{
    world x = build(&pair_shape, false);
    if (!x.w)
        return;
    run_to(x.w, MID, 0);
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(x.w, &ws) == UAM_OK, "taken");
    const char *file = tmp_path("pair.snap");
    CHECK(ws && uam_world_snapshot_save(ws, file) == UAM_OK, "saved");
    uam_world_free(x.w);
    if (!ws)
        return;

    /* A machine more: refused, naming it. */
    shape three = pair_shape;
    three.n = 3;
    three.names[2] = "c";
    three.hz[2] = 500000000u;
    three.period[2] = 800;
    x = build(&three, false);
    if (x.w) {
        CHECK(uam_world_snapshot_restore(x.w, ws) == UAM_ERR_INVALID
              && strstr(uam_snapshot_error(), "machine c of this world is not in the snapshot"),
              "a machine more: refused: %s", uam_snapshot_error());
        uam_world_free(x.w);
    }
    /* A machine less: refused, naming it. */
    shape one = pair_shape;
    one.n = 1;
    x = build(&one, false);
    if (x.w) {
        CHECK(uam_world_snapshot_restore(x.w, ws) == UAM_ERR_INVALID
              && strstr(uam_snapshot_error(), "the snapshot's machine b is not in this world"),
              "a machine less: refused: %s", uam_snapshot_error());
        uam_world_free(x.w);
    }
    /* The machines created in another order: matched by name. A snapshot of the world a, b
     * restored into the world b, a (run away from it first) runs on to END with the events
     * of a, b's own run from the snapshot, and to the state of b, a's own run to END (a
     * machine's state names a cross wire's sender by its index in the world: b, a's
     * numbering); a snapshot of b, a taken right after the restore, restored into a, b,
     * gives back every part of the first, byte for byte in digest. */
    shape swapped = pair_shape;
    swapped.names[0] = "b", swapped.names[1] = "a";
    swapped.hz[0] = pair_shape.hz[1], swapped.hz[1] = pair_shape.hz[0];
    swapped.period[0] = pair_shape.period[1], swapped.period[1] = pair_shape.period[0];
    for (int jit = 0; jit < 2; jit++) {
        static ev ref[EV_MAX];
        const char *be = jit ? "JIT" : "interpreter";
        world y = build(&pair_shape, jit);   /* the order of the snapshot, run on */
        if (!y.w)
            break;
        uam_world_snapshot *ws2 = NULL, *ws3 = NULL;
        run_to(y.w, MID, 0);
        CHECK(uam_world_snapshot_take(y.w, &ws2) == UAM_OK, "another order: taken");
        n_ev = 0;
        run_to(y.w, END, 0);
        const unsigned n_ref = n_ev;
        memcpy(ref, evs, sizeof(ev) * (n_ev < EV_MAX ? n_ev : EV_MAX));
        uam_world_free(y.w);
        n_ev = 0;
        x = build(&swapped, jit);   /* b, a's own run to MID and END */
        if (!x.w || !ws2) {
            uam_world_snapshot_free(ws2);
            break;
        }
        run_to(x.w, MID, 0);
        const uint64_t want_mid = world_digest(x.w);
        unsigned wires = 0, msgs = 0;
        in_flight(&wires, &msgs);
        CHECK(wires > 0, "another order: cross-wire changes in flight at MID (%u)", wires);
        run_to(x.w, END, 0);
        const uint64_t want = world_digest(x.w);
        uam_world_free(x.w);
        x = build(&swapped, jit);
        if (!x.w) {
            uam_world_snapshot_free(ws2);
            break;
        }
        run_to(x.w, 3000000, 0);   /* away from the snapshot */
        const uam_status st = uam_world_snapshot_restore(x.w, ws2);
        CHECK(st == UAM_OK, "another order (%s): restored by name: %s", be, uam_snapshot_error());
        CHECK(uam_world_snapshot_take(x.w, &ws3) == UAM_OK && uam_world_snapshot_digest(ws3)
              == want_mid, "another order (%s): restored, the state of the world of that order "
              "run to MID (a cross wire's sender in its numbering)", be);
        n_ev = 0;
        run_to(x.w, END, 0);
        unsigned at = 0;
        CHECK(same_events(ref, n_ref, evs, n_ev, &at), "another order (%s): the events from "
              "MID differ from those of the snapshot's world, at %u of %u", be, at, n_ref);
        CHECK(world_digest(x.w) == want, "another order (%s): at END, the state of the "
              "world of that order run whole", be);
        uam_world_snapshot_forget(x.w, ws2);
        uam_world_snapshot_forget(x.w, ws3);
        uam_world_free(x.w);
        y = build(&pair_shape, jit);   /* and back */
        if (y.w && ws3) {
            CHECK(uam_world_snapshot_restore(y.w, ws3) == UAM_OK, "another order (%s): back: %s",
                  be, uam_snapshot_error());
            for (unsigned i = 0; i < 2; i++) {
                uam_snapshot *s1 = NULL;
                CHECK(uam_snapshot_take(y.m[i], &s1) == UAM_OK
                      && uam_snapshot_digest(s1)
                             == uam_snapshot_digest(uam_world_snapshot_machine(ws2, i)),
                      "another order (%s): back, machine %s as the first snapshot's part", be,
                      uam_machine_name(y.m[i]));
                uam_snapshot_free(s1);
            }
        }
        uam_world_free(y.w);
        uam_world_snapshot_free(ws2);
        uam_world_snapshot_free(ws3);
    }
    /* Another name: refused, naming both. */
    shape renamed = pair_shape;
    renamed.names[1] = "z";
    x = build(&renamed, false);
    if (x.w) {
        CHECK(uam_world_snapshot_restore(x.w, ws) == UAM_ERR_INVALID
              && strstr(uam_snapshot_error(), "machine z of this world is not in the snapshot")
              && strstr(uam_snapshot_error(), "its machine b is not in this world"),
              "another name: refused: %s", uam_snapshot_error());
        uam_world_free(x.w);
    }
    /* A machine with a brick more: named with its machine, nothing changed. */
    shape extra = pair_shape;
    extra.extra_dev = true;
    x = build(&extra, false);
    if (x.w) {
        const uint64_t before = world_digest(x.w);
        CHECK(uam_world_snapshot_restore(x.w, ws) == UAM_ERR_INVALID
              && !strncmp(uam_snapshot_error(), "machine b: ", 11)
              && strstr(uam_snapshot_error(), "extra"), "a brick more in b: refused: %s",
              uam_snapshot_error());
        CHECK(world_digest(x.w) == before, "and nothing changed");
        uam_world_free(x.w);
    }
    /* A file of a world of two machines, loaded as a machine's. */
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_load(file, &s) == UAM_ERR_INVALID && !s
          && strstr(uam_snapshot_error(), "a snapshot of a world of 2 machines"),
          "loaded as a machine's: refused: %s", uam_snapshot_error());
    /* A world's file without the world's state: a corrupt checksum refused. */
    FILE *f = fopen(file, "r+b");
    if (f) {
        fseek(f, -9, SEEK_END);
        int c = fgetc(f);
        fseek(f, -9, SEEK_END);
        fputc(c ^ 1, f);
        fclose(f);
    }
    uam_world_snapshot *bad = NULL;
    CHECK(uam_world_snapshot_load(file, &bad) == UAM_ERR_INVALID && !bad
          && strstr(uam_snapshot_error(), "checksum mismatch"), "a corrupt file: %s",
          uam_snapshot_error());
    /* An older format. */
    f = fopen(file, "wb");
    if (f) {
        const uint8_t old[] = { 'U', 'A', 'M', 'S', 'N', 'A', 'P', 0, 5, 0, 0, 0, 0, 0, 0, 0 };
        fwrite(old, 1, sizeof(old), f);
        fclose(f);
    }
    CHECK(uam_world_snapshot_load(file, &bad) == UAM_ERR_INVALID
          && strstr(uam_snapshot_error(), "older ember (format version 5; this one reads "
                    "version 6)"), "format 5: refused: %s", uam_snapshot_error());
    remove(file);
    uam_world_snapshot_free(ws);
}

/* ---- a world of one machine ---------------------------------------------------------------- */

static bool same_file(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb"), *fb = fopen(b, "rb");
    bool same = fa && fb;
    for (int ca = 0, cb = 0; same && ca != EOF;) {
        ca = fgetc(fa);
        cb = fgetc(fb);
        same = ca == cb;
    }
    if (fa)
        fclose(fa);
    if (fb)
        fclose(fb);
    return same;
}

static void test_one(void)
{
    static const shape one = { .n = 1, .names = { "a" }, .hz = { 1000000000u }, .period = { 700 } };
    world x = build(&one, false);
    if (!x.w)
        return;
    uam_machine_run(x.m[0], 5000);
    uam_snapshot *s = NULL;
    uam_world_snapshot *ws = NULL;
    CHECK(uam_snapshot_take(x.m[0], &s) == UAM_OK && uam_world_snapshot_take(x.w, &ws) == UAM_OK,
          "a machine's and its world's");
    if (!s || !ws) {
        uam_world_free(x.w);
        return;
    }
    const char *fm = tmp_path("one-m.snap"), *fw = tmp_path("one-w.snap");
    CHECK(uam_snapshot_save(s, fm) == UAM_OK && uam_world_snapshot_save(ws, fw) == UAM_OK,
          "both saved");
    CHECK(same_file(fm, fw), "a world of one machine: the machine's file, byte for byte");
    CHECK(uam_world_snapshot_digest(ws) == uam_snapshot_digest(s)
          && uam_snapshot_digest(uam_world_snapshot_machine(ws, 0)) == uam_snapshot_digest(s),
          "the machine's digest");
    const uint64_t d = uam_snapshot_digest(s);
    uam_machine_run(x.m[0], 5000);
    CHECK(uam_world_snapshot_restore(x.w, ws) == UAM_OK && world_digest(x.w) == d,
          "restored as a world");
    uam_machine_run(x.m[0], 5000);
    CHECK(uam_snapshot_restore(x.m[0], s) == UAM_OK && world_digest(x.w) == d,
          "restored as a machine");
    /* Each file loads either way. */
    uam_snapshot *ls = NULL;
    uam_world_snapshot *lw = NULL;
    CHECK(uam_snapshot_load(fw, &ls) == UAM_OK && uam_world_snapshot_load(fm, &lw) == UAM_OK
          && uam_snapshot_digest(ls) == d && uam_world_snapshot_digest(lw) == d,
          "the world's file as a machine's, the machine's as a world's: %s", uam_snapshot_error());
    uam_world_snapshot_forget(x.w, NULL);
    uam_world_free(x.w);

    /* A world of one machine of another name takes it (a machine's restore does). */
    shape other = one;
    other.names[0] = "zz";
    x = build(&other, false);
    if (x.w && lw) {
        CHECK(uam_world_snapshot_restore(x.w, lw) == UAM_OK && world_digest(x.w) == d,
              "a machine of another name: restored: %s", uam_snapshot_error());
        uam_world_snapshot_forget(x.w, NULL);
    }
    uam_world_free(x.w);
    uam_snapshot_free(ls);
    uam_world_snapshot_free(lw);
    uam_snapshot_free(s);
    uam_world_snapshot_free(ws);
    remove(fm);
    remove(fw);
}

int main(void)
{
    const char *t = getenv("TMPDIR");
    snprintf(tmpdir, sizeof(tmpdir), "%s/test_world_snapshot.XXXXXX", t && *t ? t : "/tmp");
    if (!mkdtemp(tmpdir)) {
        perror("mkdtemp");
        return 1;
    }
    fprintf(stderr, "(expected snapshot errors follow)\n");
    test_pair();
    test_window();
    test_busy();
#ifndef UAM_TEST_THREADED
    test_arbitrated();   /* (the threaded runner refuses an arbitrated bus) */
#endif
    test_outside();
    test_shapes();
    test_one();
    rmdir(tmpdir);
    printf("test_world_snapshot: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
