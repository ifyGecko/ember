/*
 * test_fuzz_events.c - The fuzz route events:/STREAM[,every=TICKS] (uam/fuzz.h; REDESIGN
 * 26.6, stage S9).
 *
 *   decoding     every byte string is a sequence of events: random ones of every length against
 *                the documented reading, written out here again; a byte more never takes an
 *                event away, a byte less never adds one;
 *   recorded     the bytes a stream's observer was told of a session, as a recorder logs them, are
 *                an input that enters the same events, at once or spaced;
 *   ticks        each event the stream was given, against the rule: record k at the begin plus
 *                k * every, whatever the guest does, one the queue has no room for lost alone;
 *   determinism  guests on RV32, MIPS32 (big-endian), a machine of both, one asleep between
 *                events that interrupt it, and a world of two machines, interpreter and JIT, by
 *                each grouping: hundreds of inputs again and again in a seeded order on one
 *                harness, each ending as it did on a harness of its own that ran nothing before
 *                (verdict, detail, group, instructions, map, the state's digest, the events),
 *                with compares logged or not, the state looked at or not. Among them empty,
 *                one byte, part of a record, a mebibyte, spacings that end long after the
 *                iteration does;
 *   leaks        an input that left events behind, then an empty one: it sees none;
 *   too many     more events at the begin than the stream has room for: rejected, and nothing
 *                of them in the next input's run;
 *   the crash    two events in their order, found by its input and by no other;
 *   uninit       the second run of --fuzz-uninit gets the same events;
 *   other routes a route selected after this one gets no event of its;
 *   refusals     by name, before the run and by an input after one was selected.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/fuzz.h"
#include "uam/input.h"
#include "uam/isa/mips32.h"
#include "uam/isa/riscv.h"
#include "uam/record.h"
#include "uam/snapshot.h"
#include "uam/uninit.h"
#include "uam/world.h"

static int n_checks, n_failed;
static const char *where = "";

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__, where); \
            fprintf(stderr, __VA_ARGS__);                                  \
            fprintf(stderr, "\n");                                         \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

static uint64_t rng_next(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

static uint64_t mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * UINT64_C(0x9E3779B97F4A7C15);
    return h ^ h >> 29;
}

/* ---- the reading, as documented (docs/fuzz-formats.md "Event inputs") ----------------------- */

/* Record k of an input as the 8 bytes the stream carries. */
static void doc_record(const uint8_t *in, size_t len, size_t k, uint8_t out[8])
{
    for (size_t i = 0; i < 8; i++)
        out[i] = 8 * k + i < len ? in[8 * k + i] : 0;
    static const uint8_t kind[4] = { UAM_INPUT_AXIS, UAM_INPUT_KEY, UAM_INPUT_BUTTON, UAM_INPUT_MOTION };
    out[1] = kind[out[1] % 4];
    if (out[1] <= 2) {
        out[4] %= 2;
        out[5] = out[6] = out[7] = 0;
    }
}

static size_t doc_count(size_t len) { return (len + 7) / 8; }

static void test_decode(void)
{
    where = "decode";
    uint64_t s = 0x5EED;
    for (unsigned round = 0; round < 4000; round++) {
        uint8_t in[80];
        const size_t len = round % (sizeof(in) + 1);
        for (size_t i = 0; i < len; i++)
            in[i] = (uint8_t)rng_next(&s);
        uam_input_event ev[12];
        memset(ev, 0xEE, sizeof(ev));
        const size_t n = uam_fuzz_events(in, len, ev, 11);
        CHECK(n == doc_count(len), "%zu bytes: %zu events", len, n);
        for (size_t k = 0; k < n; k++) {
            uint8_t want[8], got[8];
            doc_record(in, len, k, want);
            uam_input_encode(&ev[k], 1, got);
            CHECK(!memcmp(want, got, 8), "%zu bytes, record %zu", len, k);
        }
        CHECK(ev[n].device == 0xEE, "written past the events there are");
        CHECK(!len || uam_fuzz_events(in, len - 1, NULL, 0) + 1 >= n, "a byte is an event at most");
    }
    CHECK(uam_fuzz_events(NULL, 0, NULL, 0) == 0, "no bytes, no events");
    /* the kind byte: each value is one kind, the encoding's own numbers are themselves */
    for (unsigned b = 0; b < 256; b++) {
        const uint8_t in[8] = { 3, (uint8_t)b, 0x34, 0x12, 1 };
        uam_input_event e, own;
        CHECK(uam_fuzz_events(in, 8, &e, 1) == 1 && e.kind >= UAM_INPUT_KEY && e.kind <= UAM_INPUT_AXIS,
              "kind byte %u", b);
        if (uam_input_decode(in, 8, &own, 1) == 1)
            CHECK(b == e.kind && own.kind == e.kind && own.device == e.device && own.code == e.code
                  && own.value == e.value, "kind %u of the encoding is read as %u", b, e.kind);
        else
            CHECK(b < UAM_INPUT_KEY || b > UAM_INPUT_AXIS, "the encoding has kind %u", b);
    }
}

/* ---- a device that takes a stream: a port a guest reads events from -------------------------- */

#define FIFO 4u

typedef struct evport {
    uam_device      dev;
    uam_input      *in;
    uam_signal      irq;       /* high while there is something to read */
    uam_input_event q[FIFO];   /* state from here */
    uint32_t        n;
    int32_t         value;     /* of the event read last */
    uint64_t        hash, count;
} evport;

static evport *port_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), evport, dev); }

static size_t port_can(void *ctx) { return FIFO - ((evport *)ctx)->n; }

static void port_rx(void *ctx, const uam_input_event *ev, size_t n)
{
    evport *p = ctx;
    for (size_t i = 0; i < n; i++) {
        uint8_t b[UAM_INPUT_EVENT_SIZE];
        uint64_t v;
        uam_input_encode(&ev[i], 1, b);
        memcpy(&v, b, sizeof(v));
        p->hash = mix(mix(p->hash, uam_clock_now(uam_machine_clock(p->dev.brick.machine))), v);
        p->count++;
        p->q[p->n++] = ev[i];
    }
    uam_signal_set(&p->irq, p->n != 0);
}

/* 0: the next event, device | kind << 8 | code << 16 (0: none); 4: its value. */
static uam_status port_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    evport *p = UAM_CONTAINER_OF(d, evport, dev);
    if (off) {
        *val = (uint32_t)p->value;
        return UAM_OK;
    }
    *val = 0;
    if (p->n) {
        const uam_input_event e = p->q[0];
        *val = e.device | (uint32_t)e.kind << 8 | (uint32_t)e.code << 16;
        p->value = e.value;
        memmove(p->q, p->q + 1, sizeof(p->q[0]) * --p->n);
        uam_signal_set(&p->irq, p->n != 0);
        uam_input_accept_input(p->in);
    }
    return UAM_OK;
}

static void port_seal(uam_brick *b)
{
    if (port_of(b)->in)
        uam_input_set_frontend(port_of(b)->in, port_can, port_rx, port_of(b));
}

static void port_destroy(uam_brick *b)
{
    if (port_of(b)->in)
        uam_input_set_frontend(port_of(b)->in, NULL, NULL, NULL);
}

static void port_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    evport *p = port_of(b);
    memset(p->q, 0, sizeof(p->q));
    p->n = 0;
    p->value = 0;
    p->hash = p->count = 0;
    uam_signal_set(&p->irq, 0);
}

static void port_save(uam_brick *b, uam_state_writer *w)
{
    evport *p = port_of(b);
    uint8_t q[FIFO * UAM_INPUT_EVENT_SIZE] = { 0 };
    uam_input_encode(p->q, p->n, q);
    uam_state_put_bytes(w, q, sizeof(q));
    uam_state_put_u32(w, p->n);
    uam_state_put_u32(w, (uint32_t)p->value);
    uam_state_put_u64(w, p->hash);
    uam_state_put_u64(w, p->count);
    uam_state_put_signal(w, &p->irq);
}

static void port_restore(uam_brick *b, uam_state_reader *r)
{
    evport *p = port_of(b);
    uint8_t q[FIFO * UAM_INPUT_EVENT_SIZE];
    uam_state_get_bytes(r, q, sizeof(q));
    p->n = uam_state_get_u32(r) % (FIFO + 1);
    uam_input_decode(q, sizeof(q), p->q, p->n);
    p->value = (int32_t)uam_state_get_u32(r);
    p->hash = uam_state_get_u64(r);
    p->count = uam_state_get_u64(r);
    uam_state_get_signal(r, &p->irq);
}

static const uam_device_ops port_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,evport", .seal = port_seal,
               .destroy = port_destroy, .reset = port_reset, .save = port_save,
               .restore = port_restore },
    .read = port_read,
};

/* ---- the guests ------------------------------------------------------------------------------ */

#define P0        0x100u                /* the begin: an iteration ends where it began */
#define PORT      0x10000u
#define ITER      8000u                 /* the budget: an iteration that is polling ends before */
#define POLLS     100u

static uint32_t rv_i(uint32_t op, uint32_t rd, uint32_t f3, uint32_t rs, int32_t imm)
{
    return (uint32_t)imm << 20 | rs << 15 | f3 << 12 | rd << 7 | op;
}
#define LI(rd, v)       rv_i(0x13, rd, 0, 0, v)
#define ADDI(rd, rs, v) rv_i(0x13, rd, 0, rs, v)
#define LW(rd, off, rs) rv_i(0x03, rd, 2, rs, off)
#define LUI(rd, v)      ((uint32_t)(v) << 12 | (rd) << 7 | 0x37)
#define ADD(rd, a, b)   ((b) << 20 | (a) << 15 | (rd) << 7 | 0x33)

static uint32_t rv_sw(uint32_t rs2, int32_t off, uint32_t rs1)
{
    const uint32_t o = (uint32_t)off;
    return (o >> 5 & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | 2u << 12 | (o & 31) << 7 | 0x23;
}

static uint32_t rv_b(uint32_t f3, uint32_t a, uint32_t b, int32_t insns)
{
    const uint32_t o = (uint32_t)(insns * 4);
    return (o >> 12 & 1) << 31 | (o >> 5 & 0x3F) << 25 | b << 20 | a << 15 | f3 << 12
         | (o >> 1 & 0xF) << 8 | (o >> 11 & 1) << 7 | 0x63;
}

static uint32_t rv_jal(int32_t insns)
{
    const uint32_t o = (uint32_t)(insns * 4);
    return (o >> 20 & 1) << 31 | (o >> 1 & 0x3FF) << 21 | (o >> 11 & 1) << 20
         | (o >> 12 & 0xFF) << 12 | 0x6F;
}

static void words(uint8_t *p, const uint32_t *w, size_t n, bool big)
{
    for (size_t i = 0; i < 4 * n; i++)
        p[i] = (uint8_t)(w[i / 4] >> 8 * (big ? 3 - i % 4 : i % 4));
}

/* The planted bug on every guest: key 5 pressed, and later an event on axis 7 (device 0). */
#define KEY5  0x00050100
#define AXIS7 0x00070400
static const uint8_t crash_input[] = { 0, 1, 5, 0, 1, 0, 0, 0, 0, 3, 0, 0, 1, 1, 1, 1, 0, 4, 7, 0 };

static void rv_guest(uint8_t *ram, bool sleeps)
{
    const uint32_t boot[] = {
        LUI(5, 1), ADDI(5, 5, -2048),          /* mie.MEIE; interrupts stay off: wfi goes on */
        0x30429073,                            /* csrw mie, t0 */
        ADDI(9, 0, 3), ADDI(9, 9, -1), rv_b(1, 9, 0, -1),
        rv_jal((int32_t)(P0 / 4) - 6),
    };
    const uint32_t poll[] = {
        LI(8, POLLS), LUI(15, PORT >> 12), LUI(6, KEY5 >> 12), ADDI(6, 6, KEY5 & 0xFFF),
        LUI(7, AXIS7 >> 12), ADDI(7, 7, AXIS7 & 0xFFF), LI(9, 0),
        /* 7, loop: */ LW(10, 0, 15), rv_b(0, 10, 0, 12), LW(11, 4, 15),
        LW(12, 0x404, 0), ADD(12, 12, 11), rv_sw(12, 0x404, 0),
        rv_b(1, 10, 6, 3), rv_b(0, 11, 0, 2), LI(9, 1),
        /* 16: */ rv_b(1, 10, 7, 4), rv_b(0, 9, 0, 3), LUI(13, 0x40000), LW(13, 0, 13),
        /* 20, next: */ ADDI(8, 8, -1), rv_b(1, 8, 0, -14), rv_jal(-22),
    };
    const uint32_t sleep[] = {
        LI(8, 3), LUI(15, PORT >> 12),
        /* 2, loop: */ 0x10500073, LW(10, 0, 15), rv_b(0, 10, 0, -2),
        rv_sw(10, 0x408, 0), ADDI(8, 8, -1), rv_b(1, 8, 0, -5), rv_jal(-8),
    };
    words(ram, boot, UAM_ARRAY_LEN(boot), false);
    if (sleeps)
        words(ram + P0, sleep, UAM_ARRAY_LEN(sleep), false);
    else
        words(ram + P0, poll, UAM_ARRAY_LEN(poll), false);
}

#define M_I(op, rs, rt, imm) ((uint32_t)(op) << 26 | (rs) << 21 | (rt) << 16 | ((uint32_t)(imm) & 0xFFFF))

static void mips_guest(uint8_t *ram)
{
    /* the same poll loop; t8 the port (uncached), s1 the key seen, a delay slot behind each branch */
    const uint32_t boot[] = { M_I(4, 0, 0, P0 / 4 - 1), 0 };
    const uint32_t poll[] = {
        M_I(9, 0, 16, POLLS), M_I(15, 0, 24, 0xA001), M_I(15, 0, 8, KEY5 >> 16), M_I(13, 8, 8, KEY5 & 0xFFFF),
        M_I(15, 0, 9, AXIS7 >> 16), M_I(13, 9, 9, AXIS7 & 0xFFFF), M_I(9, 0, 17, 0), M_I(15, 0, 25, 0x8000),
        /* 8, loop: */ M_I(35, 24, 4, 0), M_I(4, 4, 0, 19), 0, M_I(35, 24, 5, 4),
        M_I(35, 25, 6, 0x404), 5u << 21 | 6u << 16 | 6u << 11 | 0x21, M_I(43, 25, 6, 0x404),
        M_I(5, 4, 8, 4), 0, M_I(4, 5, 0, 2), 0, M_I(9, 0, 17, 1),
        /* 20: */ M_I(5, 4, 9, 8), 0, M_I(4, 17, 0, 6), 0, M_I(15, 0, 7, 0xA400), M_I(35, 7, 7, 0),
        0, 0, 0,
        /* 29, next: */ M_I(9, 16, 16, -1), M_I(5, 16, 0, -23), 0, M_I(4, 0, 0, -33), 0,
    };
    words(ram, boot, UAM_ARRAY_LEN(boot), true);
    words(ram + P0, poll, UAM_ARRAY_LEN(poll), true);
}

/* ---- the machines ----------------------------------------------------------------------------- */

typedef enum { G_RV, G_MIPS, G_MIXED, G_SLEEP, G_WORLD } guest;
static const char *const guest_name[] = { "rv32", "mips32eb", "rv32 and mips32eb", "asleep", "world" };

typedef struct shape {
    guest        g;
    bool         jit;
    uam_group_by by;
    uint64_t     every;
    bool         uninit;
} shape;

#define SEEN 4096u

typedef struct rig {
    uam_world   *w;
    uam_machine *m, *other;
    uam_input   *in;
    evport      *p;
    uam_fuzz    *f;
    uint64_t     begin;             /* the tick of it */
    /* what the stream was given, from its observer */
    size_t       n_seen;
    uint64_t     at[SEEN];
    uint8_t      ev[SEEN][UAM_INPUT_EVENT_SIZE];
} rig;

static void seen(void *ctx, uam_backend *b, uint64_t time, const uint8_t *data, size_t len)
{
    (void)b;
    rig *r = ctx;
    for (size_t i = 0; i + UAM_INPUT_EVENT_SIZE <= len; i += UAM_INPUT_EVENT_SIZE, r->n_seen++)
        if (r->n_seen < SEEN) {
            r->at[r->n_seen] = time;
            memcpy(r->ev[r->n_seen], data + i, UAM_INPUT_EVENT_SIZE);
        }
}

/* the port as a big-endian hart's bus has it */
static const uam_map_attrs big_port = { .endian = UAM_ACC_BE };

static evport *port_new(uam_machine *m, uam_input *in, bool big)
{
    evport *p = uam_device_new(m, "port", sizeof(*p), &port_ops);
    p->in = in;
    uam_line_out(&p->dev.brick, "irq", &p->irq);
    CHECK(uam_space_map_device(uam_machine_space(m), &p->dev, PORT, 8, big ? &big_port : NULL) == UAM_OK,
          "the port");
    return p;
}

/* A machine with the guest, taking `in` (NULL: a port nothing feeds). */
static uam_machine *machine(uam_world *w, const char *name, const shape *s, uam_input *in, evport **p)
{
    uam_machine *m = uam_machine_new(w, name);
    const bool mips = s->g == G_MIPS;
    uam_hart *h = uam_machine_add_hart(m, "hart0", mips ? &uam_isa_mips32 : &uam_isa_rv32);
    CHECK(h && uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x10000) == UAM_OK, "%s", name);
    uint8_t *ram = uam_bus_region(uam_machine_bus(m), "ram")->host;
    if (mips) {
        CHECK(uam_hart_set_big_endian(h, true) == UAM_OK, "big-endian");
        mips_guest(ram);
        uam_machine_set_reset_pc(m, 0x80000000);
    } else {
        rv_guest(ram, s->g == G_SLEEP);
        uam_machine_set_reset_pc(m, 0);
    }
    if (s->g == G_MIXED) {   /* and a MIPS hart with a space, a port and a loop of its own */
        uam_space *sp = uam_space_new(m, "second");
        uam_hart *h2 = uam_machine_add_hart(m, "hart1", &uam_isa_mips32);
        CHECK(sp && h2 && uam_space_map_ram(sp, "ram2", 0, 0x10000) == UAM_OK
              && uam_hart_set_space(h2, sp) == UAM_OK && uam_hart_set_big_endian(h2, true) == UAM_OK,
              "the second hart");
        mips_guest(uam_space_region(sp, "ram2")->host);
        uam_hart_set_reset_pc(h2, 0x80000000);
        evport *q = uam_device_new(m, "port2", sizeof(*q), &port_ops);
        uam_line_out(&q->dev.brick, "irq", &q->irq);
        CHECK(uam_space_map_device(sp, &q->dev, PORT, 8, &big_port) == UAM_OK, "its port");
        uam_machine_set_quantum(m, 17);
    }
    evport *q = port_new(m, in, mips);
    if (!mips)
        CHECK(uam_wire(uam_line_of(&q->dev.brick, "irq"), uam_line_of(uam_hart_brick(h), "mei")) == UAM_OK,
              "the wire");
    if (p)
        *p = q;
    return m;
}

static void rig_free(rig *r)
{
    if (!r)
        return;
    uam_fuzz_destroy(r->f);
    uam_world_free(r->w);
    free(r);
}

static uint64_t begin_of(const shape *s) { return s->g == G_MIPS ? 0x80000000 + P0 : P0; }

/* Everything but the harness; the stream `in` opened by the caller, or a tool's. */
static rig *rig_make(const shape *s)
{
    rig *r = calloc(1, sizeof(*r));
    r->w = uam_world_new();
    r->in = uam_input_tool_open(r->w, "input");
    r->m = machine(r->w, "main", s, r->in, &r->p);
    if (s->g == G_WORLD)
        r->other = machine(r->w, "other", s, NULL, NULL);
    if (s->uninit)
        CHECK(uam_uninit_create(r->m, "uninit", NULL, UAM_UNINIT_DEFAULT_PATTERN), "uninit");
    CHECK(uam_world_seal(r->w) == UAM_OK, "sealed");
    for (unsigned i = 0; i < uam_world_nmachines(r->w); i++)
        if (s->jit)
            CHECK(uam_machine_set_jit(uam_world_machine(r->w, i), true), "the JIT");
    CHECK(uam_stream_add_observer(&r->in->backend, seen, r) >= 0, "observed");
    return r;
}

static void route_of(char *b, size_t n, uint64_t every)
{
    if (every)
        snprintf(b, n, "events:/input,every=%llu", ULL(every));
    else
        snprintf(b, n, "events:/input");
}

static bool harness(rig *r, const shape *s)
{
    const uam_fuzz_config cfg = { .begin_pc = begin_of(s), .iter_insns = ITER, .boot_insns = 10000,
                                  .crash_exc = UAM_FUZZ_EXC_DEFAULT, .map_size = 4096,
                                  .group_by = s->by, .hart = uam_machine_default_hart(r->m) };
    char err[400] = "", route[64];
    r->f = uam_fuzz_create(r->m, &cfg, err, sizeof(err));
    CHECK(r->f, "create: %s", err);
    if (!r->f)
        return false;
    route_of(route, sizeof(route), s->every);
    CHECK(uam_fuzz_set_block_coverage(r->f) == UAM_OK, "coverage");
    CHECK(uam_fuzz_set_cmp(r->f, UAM_FUZZ_CMP_LOG) == UAM_OK, "compares");
    CHECK(uam_fuzz_select_route(r->f, route, err, sizeof(err)) == UAM_OK, "route: %s", err);
    uam_fuzz_set_uninit_policy(r->f, UAM_FUZZ_UNINIT_ALL);
    uam_fuzz_result b;
    const uam_status st = uam_fuzz_boot(r->f, &b);
    CHECK(st == UAM_OK, "boot: %s", uam_stop_reason_str(b.stop));
    r->begin = uam_clock_now(uam_machine_clock(r->m));
    return st == UAM_OK;
}

/* ---- inputs --------------------------------------------------------------------------------- */

typedef struct input { uint8_t *b; size_t n; } input;
#define N_INPUTS 40u
#define I_EMPTY  0u
#define I_CRASH  1u
#define I_LONG   2u      /* 100 events: with any spacing from 80 on most are left over */
#define I_HUGE   3u
#define BIG      (1u << 20)
static input inputs[N_INPUTS];

static void make_inputs(void)
{
    static const size_t len[] = { 0, sizeof(crash_input), 800, BIG, 1, 7, 8, 9, 15, 16, 17, 64, 256,
                                  2047, 2048, 2080, 2081, 5000 };
    uint64_t s = 0xFEED5;
    for (unsigned i = 0; i < N_INPUTS; i++) {
        inputs[i].n = i < UAM_ARRAY_LEN(len) ? len[i] : rng_next(&s) % 300;
        inputs[i].b = malloc(inputs[i].n + 1);
        for (size_t k = 0; k < inputs[i].n; k++)
            inputs[i].b[k] = (uint8_t)rng_next(&s);
        /* some with codes the guest looks at, but never the bug: no press of key 5 */
        for (size_t k = 0; i % 3 == 0 && k + 8 <= inputs[i].n; k += 8) {
            inputs[i].b[k] = 0;
            inputs[i].b[k + 2] = 7;
            inputs[i].b[k + 3] = 0;
        }
    }
    memcpy(inputs[I_CRASH].b, crash_input, sizeof(crash_input));
}

/* ---- one input's run --------------------------------------------------------------------------- */

typedef struct outcome {
    uam_fuzz_verdict verdict;
    uint64_t         detail, insns, map, digest, events, hash, count;
    unsigned         group;
} outcome;

static bool same(const outcome *a, const outcome *b)
{
    return a->verdict == b->verdict && a->detail == b->detail && a->insns == b->insns
        && a->map == b->map && a->group == b->group && a->events == b->events && a->hash == b->hash
        && a->count == b->count && (!a->digest || !b->digest || a->digest == b->digest);
}

static uint64_t digest_of(uam_machine *m)
{
    uam_snapshot *s = NULL;
    const uam_status st = uam_snapshot_take(m, &s);
    CHECK(st == UAM_OK, "a snapshot after an iteration: %s", uam_snapshot_error());
    const uint64_t d = st == UAM_OK ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    return d;
}

static outcome run(rig *r, const input *in, bool look, bool cmp)
{
    outcome o = { 0 };
    uam_fuzz_result res;
    r->n_seen = 0;
    if (cmp)
        CHECK(uam_fuzz_cmp_arm(r->f), "compares armed");
    /* its own copy, gone as the run returns */
    uint8_t *own = malloc(in->n + 1);
    memcpy(own, in->b, in->n);
    const uam_status st = uam_fuzz_run_one(r->f, own, in->n, &res);
    memset(own, 0xA5, in->n);
    free(own);
    CHECK(st == UAM_OK, "%zu bytes: %s", in->n, uam_status_str(st));
    size_t n;
    const uint8_t *map = uam_fuzz_map(r->f, &n);
    o.map = 1;
    for (size_t i = 0; i < n; i++)
        if (map[i])
            o.map = mix(mix(o.map, i), map[i]);
    o.verdict = res.verdict;
    o.detail = res.detail;
    o.insns = res.insns;
    o.group = res.group;
    o.events = r->n_seen;
    o.hash = r->p->hash;
    o.count = r->p->count;
    if (look) {
        o.digest = digest_of(r->m) | 1;
        if (r->other)
            o.digest = mix(o.digest, digest_of(r->other)) | 1;
    }
    if (res.uninit.checked) {   /* run again: the same events once more */
        const size_t half = r->n_seen / 2;
        CHECK(!res.uninit.diverged, "%zu bytes: the filled run differs (kinds 0x%x)", in->n,
              res.uninit.kinds);
        CHECK(r->n_seen == 2 * half && (r->n_seen > SEEN
              || (!memcmp(r->at, r->at + half, half * sizeof(r->at[0]))
                  && !memcmp(r->ev, r->ev + half, half * sizeof(r->ev[0])))),
              "%zu bytes: the filled run got other events", in->n);
        r->n_seen = half;
        o.events = half;
    }
    return o;
}

/* What the stream was given is the input's records at their ticks. */
static void check_ticks(const rig *r, const shape *s, const input *in, const outcome *o)
{
    const size_t n = doc_count(in->n), got = r->n_seen < SEEN ? r->n_seen : SEEN;
    if (o->verdict == UAM_FUZZ_REJECTED) {
        CHECK(!s->every && n > UAM_INPUT_QUEUE + FIFO, "%zu events at once are rejected", n);
        return;
    }
    CHECK(s->every || (r->n_seen == n && n <= UAM_INPUT_QUEUE + FIFO), "all at the begin: %zu of %zu",
          r->n_seen, n);
    /* A timer runs at the first boundary at or past its tick: with a delay slot one later, with
     * harts in rounds by a turn of each and what a turn ends at. */
    const uint64_t late = s->g == G_MIPS ? 1 : s->g == G_MIXED ? 40 : 0;
    size_t k = 0;
    for (size_t i = 0; i < got; i++, k++) {
        uint8_t want[UAM_INPUT_EVENT_SIZE];
        const uint64_t t = r->at[i] - r->begin;
        doc_record(in->b, in->n, k, want);
        /* some before may have found no room */
        while (s->every && i >= UAM_INPUT_QUEUE && k + 1 < n
               && (k * s->every + late < t || memcmp(want, r->ev[i], sizeof(want)) != 0))
            doc_record(in->b, in->n, ++k, want);
        if (k >= n || t < k * s->every || t > k * s->every + late
            || memcmp(want, r->ev[i], sizeof(want)) != 0) {
            CHECK(false, "%zu bytes, event %zu: record %zu at %llu", in->n, i, k, ULL(t));
            return;
        }
    }
    /* a lost one is lost alone: a guest that reads on gets events until its end */
    if (s->every == 1 && n > ITER && s->g != G_SLEEP) {
        const uint64_t end = uam_clock_now(uam_machine_clock(r->m)) - r->begin;
        CHECK(r->n_seen > UAM_INPUT_QUEUE + FIFO + 8 && r->n_seen < SEEN && got < end
              && r->at[got - 1] - r->begin + 60 > end, "%zu events, the last at %llu of %llu",
              r->n_seen, ULL(got ? r->at[got - 1] - r->begin : 0), ULL(end));
    }
    /* none missing that was due: the iteration's last tick */
    if (s->every && got < UAM_INPUT_QUEUE && s->g != G_MIXED && o->verdict == UAM_FUZZ_OK) {
        const uint64_t end = uam_clock_now(uam_machine_clock(r->m)) - r->begin;
        const uint64_t due = (end - (end > late ? late + 1 : end)) / s->every + 1;
        CHECK(got >= (due < n ? due : n), "%zu bytes: %zu events by tick %llu", in->n, got, ULL(end));
    }
}

static void test_shape(const shape *s, unsigned rounds)
{
    char what[128];
    snprintf(what, sizeof(what), "%s, %s, by %u, every %llu%s", guest_name[s->g], s->jit ? "jit" : "interp",
             (unsigned)s->by, ULL(s->every), s->uninit ? ", uninit" : "");
    where = what;
    outcome want[N_INPUTS], jit[N_INPUTS];
    /* each alone, on the interpreter and as the shape says: nothing ran before it */
    for (unsigned i = 0; i < N_INPUTS; i++) {
        if (i > 20 && i % 4)
            continue;
        for (int j = 0; j <= (int)s->jit; j++) {
            shape one = *s;
            one.jit = j;
            rig *r = rig_make(&one);
            if (harness(r, &one)) {
                *(j ? &jit[i] : &want[i]) = run(r, &inputs[i], true, false);
                check_ticks(r, &one, &inputs[i], j ? &jit[i] : &want[i]);
            }
            rig_free(r);
        }
        CHECK(!s->jit || same(&want[i], &jit[i]), "input %u: the interpreter and the JIT", i);
    }
    CHECK(want[I_EMPTY].verdict == (s->g == G_SLEEP ? UAM_FUZZ_HANG : UAM_FUZZ_OK)
          && !want[I_EMPTY].events && !want[I_EMPTY].count, "no bytes, no events");
    if (s->g != G_SLEEP && s->every * 2 < 200)
        CHECK(want[I_CRASH].verdict == UAM_FUZZ_CRASH_FAULT, "the crash: %s",
              uam_fuzz_verdict_str(want[I_CRASH].verdict));
    rig *r = rig_make(s);
    if (harness(r, s)) {
        uint64_t seed = 77 + s->every;
        for (unsigned k = 0; k < rounds; k++) {
            unsigned i = (unsigned)(rng_next(&seed) % N_INPUTS);
            if (i > 20 && i % 4)
                i = k % 2 ? I_EMPTY : I_LONG;
            if (i == I_HUGE && k % 5)
                i = I_CRASH;
            const outcome o = run(r, &inputs[i], k % 7 == 0, k % 3 == 0);
            if (!same(&o, &want[i])) {
                CHECK(false, "round %u, input %u: %s after %llu insns, %llu events; alone %s, %llu, %llu",
                      k, i, uam_fuzz_verdict_str(o.verdict), ULL(o.insns), ULL(o.events),
                      uam_fuzz_verdict_str(want[i].verdict), ULL(want[i].insns), ULL(want[i].events));
                break;
            }
            n_checks++;
            CHECK(i == I_CRASH || o.verdict != UAM_FUZZ_CRASH_FAULT, "input %u crashed", i);
        }
        if (s->uninit)
            CHECK(uam_fuzz_get_stats(r->f)->uninit_checked, "no run was repeated");
    }
    rig_free(r);
}

/* A fixed run of what is left over: 100 events 80 ticks apart in an iteration of a few hundred. */
static void test_leak(bool jit)
{
    const shape s = { .g = G_RV, .jit = jit, .every = 80 };
    where = jit ? "leak, jit" : "leak, interp";
    rig *r = rig_make(&s);
    if (harness(r, &s))
        for (unsigned k = 0; k < 50; k++) {
            const outcome a = run(r, &inputs[I_LONG], k & 1, false);
            CHECK(a.events > 1 && a.events < 100, "%llu events came in", ULL(a.events));
            CHECK(uam_clock_next(uam_machine_clock(r->m)) == UINT64_MAX, "a timer is left");
            const outcome b = run(r, &inputs[I_EMPTY], k & 2, false);
            CHECK(!b.events && !b.count && b.verdict == UAM_FUZZ_OK, "an empty input saw %llu events",
                  ULL(b.count));
        }
    rig_free(r);
}

/* What a session's stream was told, recorded, is a seed as it is: the same events once more. */
static void test_recorded(bool jit)
{
    static const uam_input_event session[] = {
        { 0, UAM_INPUT_KEY, UAM_KEY_A, 1 },    { 0, UAM_INPUT_KEY, UAM_KEY_A, 0 },
        { 0, UAM_INPUT_BUTTON, 0, 1 },         { 0, UAM_INPUT_MOTION, UAM_MOTION_X, -5 },
        { 0, UAM_INPUT_MOTION, UAM_MOTION_WHEEL, INT32_MIN }, { 0, UAM_INPUT_BUTTON, 0, 0 },
        { 1, UAM_INPUT_AXIS, 3, 70000 },       { 0, UAM_INPUT_KEY, 5, 1 },
        { 0, UAM_INPUT_KEY, 5, 0 },            { 0, UAM_INPUT_AXIS, 7, INT32_MAX },
    };
    enum { N = UAM_ARRAY_LEN(session) };
    where = jit ? "recorded, jit" : "recorded, interp";
    uint8_t bytes[N * UAM_INPUT_EVENT_SIZE];
    const shape live = { .g = G_RV, .jit = jit };
    rig *r = rig_make(&live);
    CHECK(uam_input_push(r->in, session, N) == N && r->n_seen == N, "the session: %zu events", r->n_seen);
    memcpy(bytes, r->ev, sizeof(bytes));
    rig_free(r);
    static const uint64_t every[] = { 0, 20 };
    for (size_t e = 0; e < UAM_ARRAY_LEN(every); e++) {
        const shape s = { .g = G_RV, .jit = jit, .every = every[e] };
        r = rig_make(&s);
        if (harness(r, &s)) {
            const outcome o = run(r, &(input){ bytes, sizeof(bytes) }, false, false);
            CHECK(r->n_seen == N && !memcmp(r->ev, bytes, sizeof(bytes)), "every %llu: %zu events, or others",
                  ULL(every[e]), r->n_seen);
            CHECK(o.verdict == UAM_FUZZ_CRASH_FAULT, "every %llu: the session's bug: %s", ULL(every[e]),
                  uam_fuzz_verdict_str(o.verdict));
        }
        rig_free(r);
    }
}

static unsigned g_other;
static uam_status other_route(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)ctx, (void)m, (void)data, (void)len;
    g_other++;
    return UAM_OK;
}

static void test_other_route(void)
{
    const shape s = { .g = G_RV, .every = 50 };
    where = "another route after it";
    rig *r = rig_make(&s);
    char err[300];
    if (harness(r, &s)) {
        CHECK(run(r, &inputs[I_LONG], false, false).events > 1, "events");
        CHECK(uam_fuzz_add_route(r->f, "other", other_route, NULL) == UAM_OK
              && uam_fuzz_select_route(r->f, "other", err, sizeof(err)) == UAM_OK, "%s", err);
        CHECK(!run(r, &inputs[I_LONG], true, false).events && g_other == 1, "none");
        CHECK(uam_fuzz_select_route(r->f, "mem:0x800,max=16", err, sizeof(err)) == UAM_OK, "%s", err);
        CHECK(!run(r, &inputs[I_LONG], true, false).events, "none");
        CHECK(uam_fuzz_select_route(r->f, "events:/input", err, sizeof(err)) == UAM_OK, "%s", err);
        CHECK(run(r, &inputs[I_LONG], true, false).events == 100, "all, at the begin");
    }
    rig_free(r);
}

/* ---- refusals ------------------------------------------------------------------------------------ */

static int  own_fd(uam_input *in) { (void)in; return -1; }
static const uam_input_ops own_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "test-source" } }, .fd = own_fd,
};

static void refused(rig *r, const char *route, const char *want)
{
    char err[400] = "";
    CHECK(uam_fuzz_select_route(r->f, route, err, sizeof(err)) == UAM_ERR_INVALID && strstr(err, want),
          "%s: '%s', wanted '%s'", route, err, want);
}

/* A machine that takes a stream of `kind` (0 a script's, 1 a source of its own). */
static void refused_source(int kind, const char *want)
{
    const shape s = { .g = G_RV };
    char why[200] = "";
    rig *r = calloc(1, sizeof(*r));
    r->w = uam_world_new();
    r->in = kind ? uam_input_new(r->w, "input", sizeof(uam_input), &own_ops)
                 : uam_input_script_create(r->w, "input", "wait 5\npress a\n", 15, "t", why, sizeof(why));
    r->m = machine(r->w, "main", &s, r->in, &r->p);
    const uam_fuzz_config cfg = { .begin_pc = P0, .boot_insns = 10000 };
    CHECK(uam_world_seal(r->w) == UAM_OK
          && (r->f = uam_fuzz_create(r->m, &cfg, why, sizeof(why))) != NULL, "%s", why);
    if (r->f)
        refused(r, "events:/input", want);
    rig_free(r);
}

static void test_refusals(void)
{
    where = "refusals";
    const shape s = { .g = G_WORLD };
    rig *r = rig_make(&s);
    if (!harness(r, &s)) {
        rig_free(r);
        return;
    }
    static const char *const shapes[] = {
        "events:", "events:/", "events:input", "events:/input,", "events:/input,every=",
        "events:/input,every=0", "events:/input,every=-1", "events:/input,every=5x",
        "events:/input,every= 5", "events:/input,each=5", "events:/input,every=5,every=6",
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(shapes); i++)
        refused(r, shapes[i], "expected events:/STREAM[,every=TICKS]");
    refused(r, "events:/pad", "events:/pad: there is no input stream of that name");
    refused(r, "events:/main", "there is no input stream of that name");
    refused(r, "nothing", "events:/STREAM");
    /* refused, a route selected before stays */
    CHECK(run(r, &inputs[I_LONG], false, false).events == 100, "the route there was");
    uam_input_hold(r->in, true);
    refused(r, "events:/input", "it is held");
    uam_fuzz_result res;
    uam_log_set_threshold((uam_log_level)-1);
    CHECK(uam_fuzz_run_one(r->f, inputs[I_LONG].b, 800, &res) == UAM_ERR_ILLEGAL, "held: an input");
    uam_log_set_threshold(UAM_LOG_WARN);
    uam_input_hold(r->in, false);
    /* the other machine under test */
    uam_fuzz_destroy(r->f);
    const uam_fuzz_config cfg = { .begin_pc = P0, .boot_insns = 10000 };
    char err[300] = "";
    r->f = uam_fuzz_create(r->other, &cfg, err, sizeof(err));
    CHECK(r->f, "%s", err);
    if (r->f)
        refused(r, "events:/input", "machine main takes it, not the machine under test (other)");
    rig_free(r);

    refused_source(0, "events:/input: a script feeds it; open it with --input tool");
    refused_source(1, "a source of its own feeds it (test-source)");

    /* a stream nobody takes; one a recorder keeps */
    const shape rv = { .g = G_RV };
    r = calloc(1, sizeof(*r));
    r->w = uam_world_new();
    CHECK(uam_input_tool_open(r->w, "spare") != NULL, "a stream");
    r->in = uam_input_tool_open(r->w, "input");
    r->m = machine(r->w, "main", &rv, r->in, &r->p);
    char log[] = "/tmp/uam-events-XXXXXX";
    const char *dir = getenv("TMPDIR");
    char path[600];
    snprintf(path, sizeof(path), "%s%s", dir ? dir : "", dir ? log + 4 : log);
    const int fd = mkstemp(path);
    CHECK(fd >= 0, "a file");
    if (fd >= 0)
        close(fd);
    uam_recorder *rec = uam_world_add_recorder(r->w, "rec", path);
    CHECK(rec && uam_world_seal(r->w) == UAM_OK, "sealed");
    CHECK((r->f = uam_fuzz_create(r->m, &cfg, err, sizeof(err))) != NULL, "%s", err);
    if (r->f && rec) {
        refused(r, "events:/spare", "no device of a machine takes it");
        CHECK(uam_recorder_watch_all(rec) && uam_recorder_begin(rec, UAM_RECORD_POWER_ON) == UAM_OK,
              "recording");
        refused(r, "events:/input", "a recorder or a replay holds it");
        uam_recorder_end(rec);
    }
    rig_free(r);
    unlink(path);
}

int main(void)
{
    make_inputs();
    test_decode();
    static const uint64_t every[] = { 0, 1, 2, 7, 50, 1000, UINT64_C(1) << 61, UINT64_MAX };
    for (int j = 0; j < 2; j++) {
        for (size_t e = 0; e < UAM_ARRAY_LEN(every); e++) {
            test_shape(&(shape){ .g = G_RV, .jit = j, .every = every[e] }, 3000);
            test_shape(&(shape){ .g = G_MIPS, .jit = j, .every = every[e] }, 300);
            test_shape(&(shape){ .g = G_SLEEP, .jit = j, .every = every[e] }, 300);
            test_shape(&(shape){ .g = G_WORLD, .jit = j, .every = every[e] }, 200);
        }
        for (unsigned by = 0; by < 3; by++)
            for (size_t e = 0; e < 5; e++)
                test_shape(&(shape){ .g = G_MIXED, .jit = j, .every = every[e], .by = (uam_group_by)by }, 200);
        test_shape(&(shape){ .g = G_RV, .jit = j, .uninit = true }, 200);
        test_shape(&(shape){ .g = G_RV, .jit = j, .every = 30, .uninit = true }, 200);
        test_leak(j);
        test_recorded(j);
    }
    test_other_route();
    test_refusals();
    for (unsigned i = 0; i < N_INPUTS; i++)
        free(inputs[i].b);
    printf("test_fuzz_events: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
