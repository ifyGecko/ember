/*
 * test_cross_wire.c - Cross wires (uam/wire.h, uam_wire_cross): a line from one machine of
 * a world into another, with a latency. The tick a change arrives at, both ways and between
 * machines at unlike clock rates, whole and not; several changes within one latency and at
 * one tick, in order; a fan-out of cross wires from one output and a wired-OR across
 * machines; ties at one tick (the machine's own timer, two wires of one sender in the order
 * made, two senders in the order created, a link message); a waiting machine woken by a
 * wire and passing it on along a chain of three machines in time; changes in flight through
 * the world's snapshot, and a restore that has none; resets of either machine; the
 * sealing refusals, each naming both ends; what tools see (peers, latency, levels, line
 * observers, an input held high); the interpreter and the JIT alike, and a run twice alike.
 * Every scenario's log is hashed and printed, so two runs of the program can be compared.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "queued.h"   /* the -queued build: crossing queues (tests/unit/queued.h) */
#include "test_machine.h"
#include "uam/isa/riscv.h"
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

/* ---- what the log said ---------------------------------------------------------------- */

static FILE *log_file;
static int   saved_stderr = -1;

static void log_capture(void)
{
    fflush(stderr);
    log_file = tmpfile();
    saved_stderr = dup(2);
    dup2(fileno(log_file), 2);
}

static const char *log_release(void)
{
    static char buf[8192];
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    size_t n = fread(buf, 1, sizeof(buf) - 1, log_file);
    buf[n] = 0;
    fclose(log_file);
    return buf;
}

static uint64_t fnv(uint64_t h, uint64_t v)
{
    for (unsigned i = 0; i < 8; i++, v >>= 8)
        h = (h ^ (v & 0xFF)) * UINT64_C(0x100000001B3);
    return h;
}

/* ---- RV32 encodings ---------------------------------------------------------------- */

enum { X0 = 0, T0 = 5, T1 = 6, T2 = 7, S1 = 9 };

static uint32_t rv_i(unsigned op, unsigned f3, unsigned rd, unsigned rs1, int imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}

static uint32_t rv_s(unsigned rs2, unsigned rs1, int imm)
{
    uint32_t u = (uint32_t)imm;
    return (u >> 5 & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | 2u << 12 | (u & 0x1F) << 7 | 0x23;
}

static uint32_t rv_b(unsigned f3, unsigned rs1, unsigned rs2, int off)
{
    uint32_t u = (uint32_t)off;
    return (u >> 12 & 1) << 31 | (u >> 5 & 0x3F) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12
           | (u >> 1 & 0xF) << 8 | (u >> 11 & 1) << 7 | 0x63;
}

static uint32_t rv_lui(unsigned rd, uint32_t v) { return (v & 0xFFFFF000u) | rd << 7 | 0x37; }

static uint32_t rv_j(int off)
{
    uint32_t u = (uint32_t)off;
    return (u >> 20 & 1) << 31 | (u >> 1 & 0x3FF) << 21 | (u >> 11 & 1) << 20
           | (u >> 12 & 0xFF) << 12 | 0x6F;
}

#define CODE 0x1000u
#define DRV  0x10000000u
#define RCV  0x10001000u

/* ---- a driver: outputs changed on a schedule, or by the guest -------------------------- */

#define SCHED_MAX 16

typedef struct step {
    uint64_t tick;
    int      line;    /* 0: out, 1: out1, 2: a link message on its port */
    int      level;
} step;

typedef struct drv {
    uam_device     dev;
    uam_machine   *m;
    uam_clock     *clock;
    uam_signal     out, out1;
    uam_timer      t;
    step           s[SCHED_MAX];
    unsigned       n, at;
    uam_link_port *port;
} drv;

static void drv_arm(drv *d)
{
    uint64_t now = uam_clock_now(d->clock);
    while (d->at < d->n && d->s[d->at].tick < now)
        d->at++;
    if (d->at < d->n)
        uam_clock_arm(d->clock, &d->t, d->s[d->at].tick);
}

static void drv_tick(void *ctx)
{
    drv *d = ctx;
    uint64_t now = uam_clock_now(d->clock);
    for (; d->at < d->n && d->s[d->at].tick <= now; d->at++) {
        const step *e = &d->s[d->at];
        if (e->line == 2) {
            const uint8_t f[1] = { (uint8_t)e->level };
            uam_link_send(d->port, 0, 0, UAM_LINK_DATA, f, 1);
        } else {
            uam_signal_set(e->line ? &d->out1 : &d->out, e->level);
        }
    }
    drv_arm(d);
}

/* Its reset drives both outputs low, as a device's reset does. */
static void drv_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    drv *d = UAM_CONTAINER_OF(uam_device_of(b), drv, dev);
    uam_signal_set(&d->out, 0);
    uam_signal_set(&d->out1, 0);
    drv_arm(d);
}

static void drv_save(uam_brick *b, uam_state_writer *w)
{
    drv *d = UAM_CONTAINER_OF(uam_device_of(b), drv, dev);
    uam_state_put_u32(w, d->at);
    uam_state_put_bool(w, d->out.level);
    uam_state_put_bool(w, d->out1.level);
    uam_state_put_timer(w, &d->t);
}

static void drv_restore(uam_brick *b, uam_state_reader *r)
{
    drv *d = UAM_CONTAINER_OF(uam_device_of(b), drv, dev);
    d->at = uam_state_get_u32(r);
    d->out.level = uam_state_get_bool(r);
    d->out1.level = uam_state_get_bool(r);
    uam_state_get_timer(r, &d->t);
}

static void drv_destroy(uam_brick *b)
{
    drv *d = UAM_CONTAINER_OF(uam_device_of(b), drv, dev);
    uam_clock_cancel(d->clock, &d->t);
}

/* Offset 0: out takes bit 0 of what the guest writes. */
static uam_status drv_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)dev, (void)off, (void)size;
    *val = 0;
    return UAM_OK;
}

static uam_status drv_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    drv *d = UAM_CONTAINER_OF(dev, drv, dev);
    if (off == 0)
        uam_signal_set(&d->out, (int)(val & 1));
    return UAM_OK;
}

static const uam_device_ops drv_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-cross-driver", .reset = drv_reset,
               .save = drv_save, .restore = drv_restore, .destroy = drv_destroy },
    .read = drv_read, .write = drv_write,
};

/* ---- a receiver: what reaches its inputs, its own timer and its port, logged ------------ */

#define LOG_MAX 64

typedef struct entry {
    uint64_t tick;
    char     kind;     /* 'w' a wire's change, 'o' its own timer, 'l' a link message */
    unsigned input;
    int      level;
} entry;

typedef struct rcv {
    uam_device     dev;
    uam_machine   *m;
    uam_clock     *clock;
    uam_timer      own, arm;     /* own: logs; arm: arms `own` for own_at, at arm_at */
    uint64_t       own_at, arm_at;
    uam_signal     fwd;          /* follows in0 when forwarding */
    bool           forward;
    entry          log[LOG_MAX];
    unsigned       n;
    unsigned       replays;      /* levels handed over while the world was sealed */
    int            replayed;
    uam_link_port *port;
} rcv;

static void rcv_note(rcv *r, char kind, unsigned input, int level)
{
    if (r->n < LOG_MAX)
        r->log[r->n] = (entry){ .tick = uam_clock_now(r->clock), .kind = kind, .input = input,
                                .level = level };
    r->n++;
}

static void rcv_sink(void *ctx, unsigned input, int level)
{
    rcv *r = ctx;
    if (!uam_world_sealed(uam_machine_world(r->m))) {   /* sealing hands the level over */
        r->replays++;
        r->replayed |= level;
        return;
    }
    rcv_note(r, 'w', input, level);
    if (r->forward && input == 0)
        uam_signal_set(&r->fwd, level);
}

static void rcv_own(void *ctx) { rcv_note(ctx, 'o', 0, 0); }

static void rcv_arm(void *ctx)
{
    rcv *r = ctx;
    uam_clock_arm(r->clock, &r->own, r->own_at);
}

static bool rcv_can(void *ctx) { (void)ctx; return true; }

static void rcv_rx(void *ctx, const uam_link_msg *msg)
{
    rcv_note(ctx, 'l', 0, msg->len ? msg->data[0] : 0);
}

static void rcv_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    rcv *r = UAM_CONTAINER_OF(uam_device_of(b), rcv, dev);
    uint64_t now = uam_clock_now(r->clock);
    if (r->arm_at && r->arm_at >= now)
        uam_clock_arm(r->clock, &r->arm, r->arm_at);
}

static void rcv_save(uam_brick *b, uam_state_writer *w)
{
    rcv *r = UAM_CONTAINER_OF(uam_device_of(b), rcv, dev);
    uam_state_put_u32(w, r->n);
    for (unsigned i = 0; i < r->n && i < LOG_MAX; i++) {
        uam_state_put_u64(w, r->log[i].tick);
        uam_state_put_u32(w, (uint32_t)r->log[i].kind);
        uam_state_put_u32(w, r->log[i].input);
        uam_state_put_bool(w, r->log[i].level);
    }
    uam_state_put_bool(w, r->fwd.level);
    uam_state_put_timer(w, &r->own);
    uam_state_put_timer(w, &r->arm);
}

static void rcv_restore(uam_brick *b, uam_state_reader *rd)
{
    rcv *r = UAM_CONTAINER_OF(uam_device_of(b), rcv, dev);
    r->n = uam_state_get_u32(rd);
    for (unsigned i = 0; i < r->n && i < LOG_MAX; i++) {
        r->log[i].tick = uam_state_get_u64(rd);
        r->log[i].kind = (char)uam_state_get_u32(rd);
        r->log[i].input = uam_state_get_u32(rd);
        r->log[i].level = uam_state_get_bool(rd);
    }
    r->fwd.level = uam_state_get_bool(rd);
    uam_state_get_timer(rd, &r->own);
    uam_state_get_timer(rd, &r->arm);
}

static void rcv_destroy(uam_brick *b)
{
    rcv *r = UAM_CONTAINER_OF(uam_device_of(b), rcv, dev);
    uam_clock_cancel(r->clock, &r->own);
    uam_clock_cancel(r->clock, &r->arm);
}

/* Offset 0: how many entries the log has. */
static uam_status rcv_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    rcv *r = UAM_CONTAINER_OF(dev, rcv, dev);
    *val = off == 0 ? r->n : 0;
    return UAM_OK;
}

static uam_status rcv_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)dev, (void)off, (void)size, (void)val;
    return UAM_OK;
}

static const uam_device_ops rcv_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-cross-receiver", .reset = rcv_reset,
               .save = rcv_save, .restore = rcv_restore, .destroy = rcv_destroy },
    .read = rcv_read, .write = rcv_write,
};

/* ---- machines ------------------------------------------------------------------------ */

enum guest { SPIN, SLEEP, WRITER, READER };

typedef struct tm {
    uam_machine *m;
    drv         *d;
    rcv         *r;
} tm;

static void put_code(uam_machine *m, const uint32_t *p, size_t n)
{
    memcpy(uam_bus_region(uam_machine_bus(m), "ram")->host + CODE, p, n * 4);
}

static void put_guest(uam_machine *m, enum guest g)
{
    static const uint32_t spin[] = { 0x0000006Fu };                    /* j . */
    static const uint32_t sleep[] = { 0x10500073u, 0xFFDFF06Fu };      /* wfi; j .-4 */
    if (g == SPIN) {
        put_code(m, spin, 1);
    } else if (g == SLEEP) {
        put_code(m, sleep, 2);
    } else if (g == WRITER) {
        /* every 32nd round, out takes bit 5 of the count */
        const uint32_t p[] = { rv_lui(S1, DRV), rv_i(0x13, 0, T0, T0, 1), rv_i(0x13, 7, T1, T0, 31),
                               rv_b(1, T1, X0, -8), rv_i(0x13, 5, T2, T0, 5), rv_s(T2, S1, 0),
                               rv_j(-20) };
        put_code(m, p, 7);
    } else {
        /* the receiver's count, stored at 0x100 */
        const uint32_t p[] = { rv_lui(S1, RCV), rv_i(0x03, 2, T0, S1, 0), rv_s(T0, X0, 0x100),
                               rv_i(0x13, 0, T1, T1, 1), rv_j(-12) };
        put_code(m, p, 5);
    }
}

/* Machine `name` of w at `hz`: one RV32 hart running guest g, a driver and a receiver
 * (inputs in0 .. in3, output fwd). */
static tm mk(uam_world *w, const char *name, uint64_t hz, enum guest g)
{
    tm t = { 0 };
    uam_machine *m = uam_machine_new(w, name);
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32)
        || uam_space_map_ram(uam_machine_space(m), "ram", 0, 1u << 16) != UAM_OK
        || uam_clock_set_hz(uam_machine_clock(m), hz) != UAM_OK)
        return t;
    put_guest(m, g);
    uam_machine_set_reset_pc(m, CODE);
    drv *d = uam_device_new(m, "drv", sizeof(*d), &drv_ops);
    rcv *r = uam_device_new(m, "rcv", sizeof(*r), &rcv_ops);
    if (!d || !r || uam_space_map_device(uam_machine_space(m), &d->dev, DRV, 0x100, NULL) != UAM_OK
        || uam_space_map_device(uam_machine_space(m), &r->dev, RCV, 0x100, NULL) != UAM_OK)
        return t;
    d->m = r->m = m;
    d->clock = r->clock = uam_machine_clock(m);
    uam_signal_init(&d->out);
    uam_signal_init(&d->out1);
    uam_signal_init(&r->fwd);
    uam_timer_init(&d->t, drv_tick, d);
    uam_timer_init(&r->own, rcv_own, r);
    uam_timer_init(&r->arm, rcv_arm, r);
    uam_line_out(&d->dev.brick, "out", &d->out);
    uam_line_out(&d->dev.brick, "out1", &d->out1);
    uam_line_ins(&r->dev.brick, "in", rcv_sink, r, 0, 4);
    uam_line_out(&r->dev.brick, "fwd", &r->fwd);
    t.m = m;
    t.d = d;
    t.r = r;
    return t;
}

static uam_line *L(tm *t, const char *brick, const char *line)
{
    return uam_line_of(uam_machine_find(t->m, brick), line);
}

static void sched(tm *t, uint64_t tick, int line, int level)
{
    if (t->d->n < SCHED_MAX)
        t->d->s[t->d->n++] = (step){ .tick = tick, .line = line, .level = level };
}

/* r's log as "tick:kind input level" items, and its hash. */
static const char *log_text(const rcv *r, char *buf, size_t n)
{
    size_t k = 0;
    buf[0] = 0;
    for (unsigned i = 0; i < r->n && i < LOG_MAX && k < n; i++)
        k += (size_t)snprintf(buf + k, n - k, "%s%llu:%c%u=%d", i ? " " : "",
                              (unsigned long long)r->log[i].tick, r->log[i].kind,
                              r->log[i].input, r->log[i].level);
    return buf;
}

static uint64_t log_hash(uint64_t h, const rcv *r)
{
    h = fnv(h, r->n);
    for (unsigned i = 0; i < r->n && i < LOG_MAX; i++)
        h = fnv(fnv(fnv(h, r->log[i].tick), (uint64_t)r->log[i].kind << 8 | r->log[i].input),
                (uint64_t)r->log[i].level);
    return h;
}

/* The inbox's late count, through the public reader (uam_machine_cross_late), which must
 * give what the inbox holds. */
static uint64_t late(const tm *t)
{
    const uint64_t own = t->m->cross_in ? t->m->cross_in->late : 0;
    if (uam_machine_cross_late(t->m) != own) {
        fprintf(stderr, "FAIL: uam_machine_cross_late gives %llu, the inbox holds %llu\n",
                (unsigned long long)uam_machine_cross_late(t->m), (unsigned long long)own);
        return UINT64_MAX;
    }
    return own;
}

static uint64_t digests = UINT64_C(1469598103934665603);   /* every scenario's, printed */

/* ---- the tick of delivery ------------------------------------------------------------- */

/* a at 1 GHz, b at 250 MHz (4 ns a tick), c at 300 MHz (3.33 ns: no whole picoseconds). */
static void test_delivery(void)
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, SPIN), b = mk(w, "b", 250000000u, SPIN);
    tm c = mk(w, "c", 300000000u, SPIN);
    CHECK(a.m && b.m && c.m, "three machines");
    CHECK(uam_wire_cross(L(&a, "drv", "out"), L(&b, "rcv", "in0"), 10000) == UAM_OK
          && uam_wire_cross(L(&b, "drv", "out"), L(&a, "rcv", "in0"), 4000) == UAM_OK
          && uam_wire_cross(L(&a, "drv", "out1"), L(&c, "rcv", "in0"), 5000) == UAM_OK
          && uam_wire_cross(L(&a, "drv", "out"), L(&c, "rcv", "in1"), 7000) == UAM_OK,
          "four cross wires recorded");
    sched(&a, 100, 0, 1);
    sched(&a, 100, 1, 1);
    sched(&a, 101, 1, 0);
    sched(&a, 150, 0, 0);
    sched(&b, 10, 0, 1);
    sched(&b, 11, 0, 0);
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    CHECK(!uam_world_run(w, 1000000), "ran to 1 us");
    char t[1024];
    /* a: 100 ns + 10 ns = 110 ns, b's tick 27.5 -> 28; 160 ns -> 40 */
    CHECK(!strcmp(log_text(b.r, t, sizeof(t)), "28:w0=1 40:w0=0"), "b: %s", t);
    /* b: tick 10 = 40 ns, + 4 ns: a's tick 44; tick 11 -> 48 */
    CHECK(!strcmp(log_text(a.r, t, sizeof(t)), "44:w0=1 48:w0=0"), "a: %s", t);
    /* out1: 105 ns and 106 ns are c's ticks 31.5 and 31.8: both at 32, in order; out: 107 ns
     * (32.1 -> 33) and 157 ns (47.1 -> 48) */
    CHECK(!strcmp(log_text(c.r, t, sizeof(t)), "32:w0=1 32:w0=0 33:w1=1 48:w1=0"), "c: %s", t);
    CHECK(!late(&a) && !late(&b) && !late(&c), "nothing late");
    CHECK(a.r->replays == 1 && b.r->replays == 1 && c.r->replays == 2 && !c.r->replayed,
          "sealing handed each input its level, low");
    CHECK(uam_world_time(w) == 1000000, "the world at 1 us");
    digests = log_hash(log_hash(log_hash(digests, a.r), b.r), c.r);
    uam_world_free(w);
}

/* ---- several changes within one latency, edges, a wired-OR across machines ------------- */

static void test_window(void)
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, SPIN), r = mk(w, "r", 1000000000u, SPIN);
    tm c = mk(w, "c", 1000000000u, SPIN);
    uam_brick *or = uam_wire_or(r.m, "or0");
    CHECK(a.m && r.m && c.m && or, "machines, a wired-OR in r");
    CHECK(uam_wire_cross(L(&a, "drv", "out"), L(&r, "rcv", "in0"), 50000) == UAM_OK
          && uam_wire_cross(L(&a, "drv", "out1"), uam_line_of(or, "in"), 50000) == UAM_OK
          && uam_wire_cross(L(&c, "drv", "out"), uam_line_of(or, "in"), 50000) == UAM_OK
          && uam_wire(uam_line_of(or, "out"), L(&r, "rcv", "in1")) == UAM_OK, "wires");
    sched(&a, 100, 0, 1);
    sched(&a, 102, 0, 0);
    sched(&a, 104, 0, 1);
    sched(&a, 104, 0, 0);
    sched(&a, 106, 0, 1);
    sched(&a, 200, 1, 1);
    sched(&a, 300, 1, 0);
    sched(&c, 250, 0, 1);
    sched(&c, 400, 0, 0);
    c.d->out1.level = 1;   /* high before time begins */
    CHECK(uam_wire_cross(L(&c, "drv", "out1"), L(&r, "rcv", "in3"), 50000) == UAM_OK, "and one");
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    CHECK(r.r->replayed && uam_line_level(L(&r, "rcv", "in3")) == 1,
          "sealing handed r's input the high level at once");
    CHECK(!uam_world_run(w, 1000000), "ran to 1 us");
    char t[1024];
    CHECK(!strcmp(log_text(r.r, t, sizeof(t)),
                  "50:w3=0 150:w0=1 152:w0=0 154:w0=1 154:w0=0 156:w0=1 250:w1=1 450:w1=0"),
          "c's reset sends out1 low; every change at its time, a pulse at one tick as two; "
          "the OR of a and c: %s",
          t);
    unsigned rises = 0;
    for (unsigned i = 0; i < r.r->n; i++)
        rises += r.r->log[i].input == 0 && r.r->log[i].level;
    CHECK(rises == 3, "an edge-sensitive sink sees three rising edges: %u", rises);
    digests = log_hash(digests, r.r);
    uam_world_free(w);
}

/* ---- ties at one tick ----------------------------------------------------------------- */

/* x (created first), r, y. At r's tick 150: r's own timer (armed at 149, after the changes
 * were in flight), x's out1 and out (changed in that order at 100, wires drawn the other
 * way), y's out (changed at 120, 30 ns), and x's link message (sent at 100, 50 ns). */
static void test_ties(void)
{
    uam_world *w = uam_world_new();
    tm x = mk(w, "x", 1000000000u, SPIN), r = mk(w, "r", 1000000000u, SPIN);
    tm y = mk(w, "y", 1000000000u, SPIN);
    CHECK(x.m && r.m && y.m, "three machines");
    CHECK(uam_wire_cross(L(&x, "drv", "out"), L(&r, "rcv", "in0"), 50000) == UAM_OK
          && uam_wire_cross(L(&x, "drv", "out1"), L(&r, "rcv", "in1"), 50000) == UAM_OK
          && uam_wire_cross(L(&y, "drv", "out"), L(&r, "rcv", "in2"), 30000) == UAM_OK, "wires");
    x.d->port = uam_machine_add_link_port(x.m, "p", "bus", 50000);
    r.r->port = uam_machine_add_link_port(r.m, "p", "bus", 50000);
    CHECK(x.d->port && r.r->port, "ports");
    uam_link_port_set_frontend(r.r->port, rcv_can, rcv_rx, NULL, r.r);
    sched(&x, 100, 2, 9);
    sched(&x, 100, 1, 1);
    sched(&x, 100, 0, 1);
    sched(&y, 120, 0, 1);
    r.r->arm_at = 149;
    r.r->own_at = 150;
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    CHECK(!uam_world_run(w, 1000000), "ran to 1 us");
    char t[1024];
    CHECK(!strcmp(log_text(r.r, t, sizeof(t)), "150:o0=0 150:w1=1 150:w0=1 150:w2=1 150:l0=9"),
          "own timer, x's two in the order made, y's, the message: %s", t);
    digests = log_hash(digests, r.r);
    uam_world_free(w);
}

/* ---- a waiting machine woken, along a chain ------------------------------------------- */

/* a (busy) -> p (asleep in wfi, nothing armed: it waits) -> c (busy): p wakes at 1.1 us and
 * passes the level on at once; c, which hears only from p, gets it at 1.15 us, in time: a
 * waiting machine holds back what hears from it by when a change can reach it. */
static void test_chain(void)
{
    uam_world *w = uam_world_new();
    /* Created last to first: ties would favour c, which must still wait. */
    tm c = mk(w, "c", 1000000000u, SPIN), p = mk(w, "p", 1000000000u, SLEEP);
    tm a = mk(w, "a", 1000000000u, SPIN);
    CHECK(a.m && p.m && c.m, "three machines");
    CHECK(uam_wire_cross(L(&a, "drv", "out"), L(&p, "rcv", "in0"), 100000) == UAM_OK
          && uam_wire_cross(L(&p, "rcv", "fwd"), L(&c, "rcv", "in0"), 50000) == UAM_OK
          && uam_wire_cross(L(&c, "drv", "out"), L(&a, "rcv", "in1"), 200000) == UAM_OK,
          "wires, and one back from c to a, so that a runs in turns");
    p.r->forward = true;
    sched(&a, 1000, 0, 1);
    sched(&a, 3000, 0, 0);
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    CHECK(!uam_world_run(w, 5000000), "ran to 5 us");
    char t[1024];
    CHECK(!strcmp(log_text(p.r, t, sizeof(t)), "1100:w0=1 3100:w0=0"), "p woke: %s", t);
    CHECK(!strcmp(log_text(c.r, t, sizeof(t)), "1150:w0=1 3150:w0=0"), "c in time: %s", t);
    CHECK(!late(&c) && !late(&p), "nothing late");
    CHECK(uam_machine_icount(p.m) < 20 && uam_world_reason(w, 1) == UAM_STOP_NONE,
          "p waited (%llu instructions), and did not stop",
          (unsigned long long)uam_machine_icount(p.m));
    digests = log_hash(log_hash(digests, p.r), c.r);
    uam_world_free(w);
}

/* ---- through snapshots --------------------------------------------------------------- */

typedef struct pair {
    uam_world *w;
    tm         a, b;
} pair;

/* a -> b at 1 us; a's out up at 100, down at 200, up at 1500 (ns). */
static pair pair_new(void)
{
    pair p = { .w = uam_world_new() };
    p.a = mk(p.w, "a", 1000000000u, SPIN);
    p.b = mk(p.w, "b", 1000000000u, SPIN);
    if (!p.a.m || !p.b.m
        || uam_wire_cross(L(&p.a, "drv", "out"), L(&p.b, "rcv", "in0"), 1000000) != UAM_OK)
        return p;
    sched(&p.a, 100, 0, 1);
    sched(&p.a, 200, 0, 0);
    sched(&p.a, 1500, 0, 1);
    if (uam_world_seal(p.w) != UAM_OK)
        p.a.m = NULL;
    return p;
}

static uint64_t state_digest(uam_machine *m)
{
    uam_snapshot *s = NULL;
    uint64_t d = uam_snapshot_take(m, &s) == UAM_OK ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    return d;
}

static void test_snapshot(void)
{
    char t0[1024], t1[1024], t2[1024];
    /* Uninterrupted. */
    pair p = pair_new();
    CHECK(p.a.m, "a pair");
    CHECK(!uam_world_run(p.w, 3000000), "ran to 3 us");
    log_text(p.b.r, t0, sizeof(t0));
    CHECK(!strcmp(t0, "1100:w0=1 1200:w0=0 2500:w0=1"), "uninterrupted: %s", t0);
    const uint64_t da = state_digest(p.a.m), db = state_digest(p.b.m);
    uam_world_free(p.w);

    /* Cut at 300 ns, two changes in flight: the world's snapshot, on to 3 us; restored,
     * on to 3 us again. */
    p = pair_new();
    uam_world_snapshot *s0 = NULL, *s1 = NULL;
    CHECK(uam_world_snapshot_take(p.w, &s0) == UAM_OK, "a snapshot at sealing, nothing in flight");
    CHECK(!uam_world_run(p.w, 300000), "ran to 300 ns");
    CHECK(p.b.m->cross_in && p.b.m->cross_in->n == 2, "two changes in flight to b: %zu",
          p.b.m->cross_in ? p.b.m->cross_in->n : 0);
    CHECK(!p.a.m->cross_in, "a has no cross wire into it, and no record");
    CHECK(uam_world_snapshot_take(p.w, &s1) == UAM_OK, "a snapshot at 300 ns");
    CHECK(!uam_world_run(p.w, 3000000), "on to 3 us");
    log_text(p.b.r, t1, sizeof(t1));
    CHECK(!strcmp(t1, t0), "cut: %s", t1);
    CHECK(state_digest(p.a.m) == da && state_digest(p.b.m) == db, "the same state");
    CHECK(uam_world_snapshot_restore(p.w, s1) == UAM_OK, "restored at 300 ns: %s",
          uam_snapshot_error());
    CHECK(p.b.m->cross_in->n == 2 && uam_line_level(L(&p.b, "rcv", "in0")) == 0,
          "two in flight again, nothing handed over yet");
    CHECK(!uam_world_run(p.w, 3000000), "on to 3 us again");
    log_text(p.b.r, t2, sizeof(t2));
    CHECK(!strcmp(t2, t0), "restored: %s", t2);
    CHECK(state_digest(p.a.m) == da && state_digest(p.b.m) == db,
          "restore and continue equal the uninterrupted run");
    /* Back to sealing, where nothing was in flight: what is in flight now goes. */
    CHECK(uam_world_snapshot_restore(p.w, s1) == UAM_OK
          && !uam_world_run(p.w, 1150000) && p.b.m->cross_in->n == 1, "one in flight at 1.15 us");
    CHECK(uam_world_snapshot_restore(p.w, s0) == UAM_OK && p.b.m->cross_in->n == 0 && !p.b.m->cross_in->t.armed,
          "restored to sealing: nothing in flight, no timer");
    CHECK(!uam_world_run(p.w, 3000000), "on to 3 us from sealing");
    log_text(p.b.r, t2, sizeof(t2));
    CHECK(!strcmp(t2, t0) && state_digest(p.b.m) == db, "from sealing: %s", t2);
    uam_world_snapshot_free(s0);
    uam_world_snapshot_free(s1);
    digests = fnv(fnv(digests, da), db);
    uam_world_free(p.w);
}

/* ---- resets -------------------------------------------------------------------------- */

/* A change in flight to b when b is reset arrives; a reset of a drives its out low, which
 * travels as any change. */
static void test_reset(void)
{
    pair p = pair_new();
    CHECK(p.a.m, "a pair");
    CHECK(!uam_world_run(p.w, 150000), "ran to 150 ns: out up at 100, in flight");
    CHECK(uam_machine_reset(p.b.m, CODE) == UAM_OK, "b reset");
    CHECK(p.b.m->cross_in->n == 1 && uam_machine_world_time(p.b.m) <= 150000,
          "still in flight");
    p.a.d->at = p.a.d->n;   /* a's schedule done: only its reset moves out */
    CHECK(!uam_world_run(p.w, 400000) && uam_machine_world_time(p.a.m) == 400000, "to 400 ns");
    CHECK(uam_machine_reset(p.a.m, CODE) == UAM_OK, "a reset at 400 ns: out goes low");
    CHECK(!uam_world_run(p.w, 3000000), "on to 3 us");
    char t[1024];
    CHECK(!strcmp(log_text(p.b.r, t, sizeof(t)), "1100:w0=1 1400:w0=0"), "b: %s", t);
    digests = log_hash(digests, p.b.r);
    uam_world_free(p.w);
}

/* ---- sealing refusals ----------------------------------------------------------------- */

/* Seal a world of a (1 GHz) and b (100 MHz) with `draw` drawing its wires; the log of a
 * refused sealing (NULL if it sealed). */
static const char *refused(void (*draw)(tm *a, tm *b))
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, SPIN), b = mk(w, "b", 100000000u, SPIN);
    draw(&a, &b);
    log_capture();
    uam_status st = uam_world_seal(w);
    const char *log = log_release();
    uam_world_free(w);
    return st == UAM_OK ? NULL : log;
}

static void draw_short(tm *a, tm *b)
{
    uam_wire_cross(L(a, "drv", "out"), L(b, "rcv", "in0"), 9999);
}

static void draw_tick(tm *a, tm *b)
{
    uam_wire_cross(L(a, "drv", "out"), L(b, "rcv", "in0"), 10000);
}

static void draw_one(tm *a, tm *b)
{
    (void)b;
    uam_wire_cross(L(a, "drv", "out"), L(a, "rcv", "in0"), 10000);
}

static void draw_twice(tm *a, tm *b)
{
    uam_wire_cross(L(a, "drv", "out"), L(b, "rcv", "in0"), 10000);
    uam_wire_cross(L(a, "drv", "out1"), L(b, "rcv", "in0"), 10000);
}

static void draw_local_in(tm *a, tm *b)
{
    uam_wire_cross(L(a, "drv", "out"), L(b, "rcv", "in0"), 10000);
    uam_wire(L(b, "drv", "out"), L(b, "rcv", "in0"));
}

static void draw_local_out(tm *a, tm *b)
{
    uam_wire_cross(L(a, "drv", "out"), L(b, "rcv", "in0"), 10000);
    uam_wire(L(a, "drv", "out"), L(a, "rcv", "in1"));
}

static void draw_backwards(tm *a, tm *b)
{
    uam_wire_cross(L(b, "rcv", "in0"), L(a, "drv", "out"), 10000);
}

static void draw_plain(tm *a, tm *b)
{
    uam_wire(L(a, "drv", "out"), L(b, "rcv", "in0"));
}

static void test_refusals(void)
{
    const char *log = refused(draw_short);
    CHECK(log && strstr(log, "a/drv:out") && strstr(log, "b/rcv:in0")
          && strstr(log, "below one tick of b"), "a latency below one of b's ticks: %s",
          log ? log : "sealed");
    CHECK(!refused(draw_tick), "a latency of one tick seals");
    log = refused(draw_one);
    CHECK(log && strstr(log, "a/drv:out") && strstr(log, "a/rcv:in0")
          && strstr(log, "both of a"), "two ends of one machine: %s", log ? log : "sealed");
    log = refused(draw_twice);
    CHECK(log && strstr(log, "a/drv:out1") && strstr(log, "b/rcv:in0")
          && strstr(log, "driven already (also from a/drv:out, across machines)"),
          "an input driven by two cross wires: %s", log ? log : "sealed");
    log = refused(draw_local_in);
    CHECK(log && strstr(log, "a/drv:out") && strstr(log, "b/rcv:in0")
          && strstr(log, "driven already (also from b/drv:out)"),
          "an input driven within its machine too: %s", log ? log : "sealed");
    log = refused(draw_local_out);
    CHECK(log && strstr(log, "a/drv:out") && strstr(log, "a/rcv:in1")
          && strstr(log, "wired twice"), "an output wired in its machine too: %s",
          log ? log : "sealed");
    log = refused(draw_backwards);
    CHECK(log && strstr(log, "b/rcv:in0") && strstr(log, "a/drv:out")
          && strstr(log, "other way round"), "drawn backwards: %s", log ? log : "sealed");
    log = refused(draw_plain);
    CHECK(log && strstr(log, "uam_wire_cross"), "uam_wire between machines points to the "
          "cross wire: %s", log ? log : "sealed");

    /* By path, and after sealing. */
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, SPIN), b = mk(w, "b", 1000000000u, SPIN);
    (void)a, (void)b;
    log_capture();
    uam_status st = uam_wire_cross_named(w, "drv:out", "b/rcv:in0", 1000);
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && strstr(log, "drv"), "a path without its machine: %s", log);
    log_capture();
    st = uam_wire_cross_named(w, "a/drv:nope", "b/rcv:in0", 1000);
    log = log_release();
    CHECK(st == UAM_ERR_INVALID, "a path that names no line: %s", log);
    CHECK(uam_wire_cross_named(w, "a/drv:out", "b/rcv:in0", 1000) == UAM_OK, "by path");
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    log_capture();
    st = uam_wire_cross_named(w, "a/drv:out1", "b/rcv:in1", 1000);
    log = log_release();
    CHECK(st == UAM_ERR_SEALED && strstr(log, "sealed"), "after sealing: %s", log);
    uam_world_free(w);
}

/* ---- what tools see -------------------------------------------------------------------- */

static unsigned seen;
static char seen_text[256];

static void observe(void *ctx, const uam_line *out, const uam_line *in, int level)
{
    (void)ctx;
    char a[100], b[100];
    seen++;
    snprintf(seen_text, sizeof(seen_text), "%s -> %s = %d", uam_line_world_path(out, a, sizeof(a)),
             uam_line_world_path(in, b, sizeof(b)), level);
}

static void test_tools(void)
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, SPIN), b = mk(w, "b", 1000000000u, SPIN);
    tm c = mk(w, "c", 1000000000u, SPIN);
    uam_line *out = L(&a, "drv", "out"), *in = L(&b, "rcv", "in0");
    CHECK(uam_wire_cross(out, in, 100000) == UAM_OK
          && uam_wire_cross(out, L(&c, "rcv", "in0"), 200000) == UAM_OK, "a fan-out of two");
    uam_brick *x1 = uam_machine_find(a.m, "drv.out"), *x2 = uam_machine_find(a.m, "drv.out.2");
    CHECK(x1 && x2 && !strcmp(uam_brick_type_name(x1), "cross-wire")
          && uam_brick_kind(x1) == UAM_KIND_WIRE && !uam_machine_find(b.m, "drv.out"),
          "two bricks of a, kind wire, type cross-wire");
    CHECK(uam_line_npeers(out) == 2 && uam_line_peer(out, 0) == in && uam_line_npeers(in) == 1
          && uam_line_peer(in, 0) == out, "peers both ways");
    CHECK(uam_line_latency(out, in) == 100000
          && uam_line_latency(out, L(&c, "rcv", "in0")) == 200000
          && uam_line_latency(L(&a, "rcv", "fwd"), in) == 0, "latencies");
    sched(&a, 100, 0, 1);
    sched(&a, 400, 0, 0);
    sched(&a, 600, 0, 1);
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    int id = uam_machine_add_line_observer(b.m, observe, NULL);
    CHECK(id >= 0, "an observer on b");
    CHECK(!uam_world_run(w, 150000) && uam_line_level(out) == 1 && uam_line_level(in) == 0,
          "at 150 ns: out high, b's input not yet");
    CHECK(!uam_world_run(w, 250000) && uam_line_level(in) == 1 && seen == 1
          && !strcmp(seen_text, "a/drv:out -> b/rcv:in0 = 1"), "at 250 ns b's input high, seen: "
          "%u %s", seen, seen_text);
    CHECK(uam_line_drive(in, 1) == UAM_OK && uam_line_driven(in), "a tool holds it high");
    CHECK(!uam_world_run(w, 550000) && seen == 2 && b.r->n == 1,
          "the change at 500 ns is seen and held back: %u, %u", seen, b.r->n);
    CHECK(uam_line_drive(in, 0) == UAM_OK && b.r->n == 2 && b.r->log[1].level == 0,
          "handed back: the sink sees the wire's level");
    CHECK(!uam_world_run(w, 1000000) && b.r->n == 3 && seen == 3, "on");
    uam_machine_remove_line_observer(b.m, id);
    log_capture();
    uam_status st = uam_machine_remove_device(b.m, &b.r->dev);
    const char *log = log_release();
    CHECK(st == UAM_ERR_INVALID && strstr(log, "cross wire"), "removing a device a cross wire "
          "runs into is refused: %s", log);
    char t[1024];
    CHECK(!strcmp(log_text(c.r, t, sizeof(t)), "300:w0=1 600:w0=0 800:w0=1"), "c: %s", t);
    digests = log_hash(log_hash(digests, b.r), c.r);
    uam_world_free(w);
}

/* ---- the interpreter and the JIT, twice -------------------------------------------- */

/* a's guest toggles out every 32 rounds of its loop; the cross wires carry it to b and c at
 * unlike rates and back from b to a; b's guest reads its count of changes. */
static uint64_t guest_once(bool jit)
{
    uam_world *w = uam_world_new();
    tm a = mk(w, "a", 1000000000u, WRITER), b = mk(w, "b", 400000000u, READER);
    tm c = mk(w, "c", 300000000u, SPIN);
    uint64_t h = 0;
    if (!a.m || !b.m || !c.m
        || uam_wire_cross(L(&a, "drv", "out"), L(&b, "rcv", "in0"), 7000) != UAM_OK
        || uam_wire_cross(L(&a, "drv", "out"), L(&c, "rcv", "in0"), 3500) != UAM_OK
        || uam_wire_cross(L(&b, "rcv", "fwd"), L(&a, "rcv", "in0"), 2000) != UAM_OK)
        goto out;
    b.r->forward = true;
    if (uam_world_seal(w) != UAM_OK)
        goto out;
    uam_machine_set_jit(a.m, jit);
    uam_machine_set_jit(b.m, jit);
    uam_machine_set_jit(c.m, jit);
    if (uam_world_run(w, 40000000))
        goto out;
    h = UINT64_C(1469598103934665603);
    tm *all[3] = { &a, &b, &c };
    for (unsigned i = 0; i < 3; i++) {
        h = log_hash(h, all[i]->r);
        h = fnv(fnv(h, uam_machine_icount(all[i]->m)), late(all[i]));
        h = fnv(h, state_digest(all[i]->m));
    }
    if (a.r->n < 40 || b.r->n < 40 || c.r->n < 40)
        h = 1;
out:
    uam_world_free(w);
    return h;
}

static void test_backends(void)
{
    uint64_t i1 = guest_once(false), j1 = guest_once(true), j2 = guest_once(true);
    CHECK(i1 > 1 && i1 == j1 && j1 == j2, "interpreter and JIT alike, twice: %016llx %016llx "
          "%016llx", (unsigned long long)i1, (unsigned long long)j1, (unsigned long long)j2);
    printf("test_cross_wire: guest digest %016llx\n", (unsigned long long)j1);
    digests = fnv(digests, j1);
}

int main(void)
{
    test_delivery();
    test_window();
    test_ties();
    test_chain();
    test_snapshot();
    test_reset();
    test_refusals();
    test_tools();
    test_backends();
    printf("test_cross_wire: digest %016llx\n", (unsigned long long)digests);
    printf("test_cross_wire: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
