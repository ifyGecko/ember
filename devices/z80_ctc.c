/*
 * z80_ctc.c - Z80 CTC (uam/dev/z80_ctc.h).
 *
 * Register names for tools: a names-only table (uam/regs.h, UAM_REGS_DESCRIBE) through the
 * `regs` op, one port per channel; the decode below does not use it. Which word a write
 * is (a channel control word, a time constant, the vector) depends on its value and on
 * the control word before it, and is not named.
 */
#include <stdlib.h>

#include "uam/dev/z80_ctc.h"
#include "uam/regs.h"

enum { C_CTRL = 0x01, C_RESET = 0x02, C_TC = 0x04, C_TRIG = 0x08, C_P256 = 0x20, C_COUNTER = 0x40,
       C_IE = 0x80 };

typedef struct ctc_chan {
    uint8_t   ctrl;
    uint16_t  tc;          /* time constant, 1-256 */
    uint16_t  count;       /* counter mode: the down-counter */
    bool      want_tc;     /* the next write is the time constant */
    bool      running;     /* timer mode: counting since t0 */
    bool      armed;       /* timer mode with a trigger start: waiting for the edge */
    uint64_t  t0;          /* timer mode: the period started */
    bool      ip, ius;     /* interrupt pending, in service */
    uam_timer t;
} ctc_chan;

typedef struct z80_ctc {
    uam_device dev;
    uam_clock *clock;
    uam_signal irq;
    uint8_t    vector;
    ctc_chan   ch[4];
} z80_ctc;

static z80_ctc *to_ctc(uam_device *d) { return UAM_CONTAINER_OF(d, z80_ctc, dev); }

static unsigned presc(const ctc_chan *c) { return (c->ctrl & C_P256) ? 256u : 16u; }

/* The channel the daisy chain lets interrupt, or -1. */
static int requester(const z80_ctc *t)
{
    for (int i = 0; i < 4; i++) {
        if (t->ch[i].ius)
            return -1;
        if (t->ch[i].ip)
            return i;
    }
    return -1;
}

static void update_irq(z80_ctc *t) { uam_signal_set(&t->irq, requester(t) >= 0); }

static void zero(z80_ctc *t, ctc_chan *c)
{
    if (c->ctrl & C_IE) {
        c->ip = true;
        update_irq(t);
    }
}

static void start_timer(z80_ctc *t, ctc_chan *c, uint64_t when)
{
    c->running = true;
    c->armed = false;
    c->t0 = when;
    uam_clock_arm(t->clock, &c->t, when + (uint64_t)c->tc * presc(c));
}

static void chan_fired(z80_ctc *t, unsigned i)
{
    ctc_chan *c = &t->ch[i];
    start_timer(t, c, c->t0 + (uint64_t)c->tc * presc(c));
    zero(t, c);
}
static void fired0(void *ctx) { chan_fired(ctx, 0); }
static void fired1(void *ctx) { chan_fired(ctx, 1); }
static void fired2(void *ctx) { chan_fired(ctx, 2); }
static void fired3(void *ctx) { chan_fired(ctx, 3); }

static uint8_t chan_read(z80_ctc *t, ctc_chan *c)
{
    if (c->ctrl & C_COUNTER)
        return (uint8_t)c->count;
    if (!c->running)
        return (uint8_t)c->tc;
    const uint64_t done = (uam_device_now(&t->dev) - c->t0) / presc(c);
    return (uint8_t)(c->tc - (done % c->tc));
}

static void chan_write(z80_ctc *t, unsigned i, uint8_t v)
{
    ctc_chan *c = &t->ch[i];
    if (c->want_tc) {
        c->want_tc = false;
        c->tc = v ? v : 256;
        c->count = c->tc;
        if (!(c->ctrl & C_COUNTER)) {
            if (c->ctrl & C_TRIG) {
                c->armed = true;
            } else {
                uam_clock_cancel(t->clock, &c->t);
                start_timer(t, c, uam_device_now(&t->dev));
            }
        }
        return;
    }
    if (!(v & C_CTRL)) {
        if (i == 0)
            t->vector = v & 0xF8;
        return;
    }
    c->ctrl = v;
    c->want_tc = (v & C_TC) != 0;
    if (!(v & C_IE))
        c->ip = false;
    if (v & C_RESET) {
        uam_clock_cancel(t->clock, &c->t);
        c->running = c->armed = false;
    }
    update_irq(t);
}

static uam_status ctc_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    z80_ctc *t = to_ctc(d);
    *val = off < 4 ? chan_read(t, &t->ch[off]) : 0;
    return UAM_OK;
}

static uam_status ctc_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    if (off < 4)
        chan_write(to_ctc(d), (unsigned)off, (uint8_t)val);
    return UAM_OK;
}

static void ctc_reset(uam_brick *brick, uam_reset_kind kind)
{
    uam_device *d = uam_device_of(brick);
    (void)kind;
    z80_ctc *t = to_ctc(d);
    for (unsigned i = 0; i < 4; i++) {
        ctc_chan *c = &t->ch[i];
        uam_clock_cancel(t->clock, &c->t);
        c->ctrl = C_RESET;
        c->tc = 256;
        c->count = 0;
        c->want_tc = c->running = c->armed = c->ip = c->ius = false;
        c->t0 = 0;
    }
    t->vector = 0;
    update_irq(t);
}

static void ctc_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    z80_ctc *t = to_ctc(d);
    for (unsigned i = 0; t->clock && i < 4; i++)   /* no clock: never sealed, never armed */
        uam_clock_cancel(t->clock, &t->ch[i].t);
}

/* The channels count on the device's clock: its machine's unless the board set another. */
static void ctc_seal(uam_brick *brick)
{
    to_ctc(uam_device_of(brick))->clock = uam_device_clock(uam_device_of(brick));
}

static void ctc_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    z80_ctc *t = to_ctc(d);
    uam_state_put_u32(w, t->vector);
    for (unsigned i = 0; i < 4; i++) {
        const ctc_chan *c = &t->ch[i];
        const uint8_t b[] = { c->ctrl, c->want_tc, c->running, c->armed, c->ip, c->ius };
        uam_state_put_bytes(w, b, sizeof(b));
        uam_state_put_u32(w, c->tc);
        uam_state_put_u32(w, c->count);
        uam_state_put_u64(w, c->t0);
        uam_state_put_timer(w, &c->t);
    }
    uam_state_put_signal(w, &t->irq);
}

static void ctc_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    z80_ctc *t = to_ctc(d);
    t->vector = (uint8_t)uam_state_get_u32(r);
    for (unsigned i = 0; i < 4; i++) {
        ctc_chan *c = &t->ch[i];
        uint8_t b[6];
        uam_state_get_bytes(r, b, sizeof(b));
        c->ctrl = b[0]; c->want_tc = b[1] != 0; c->running = b[2] != 0; c->armed = b[3] != 0;
        c->ip = b[4] != 0; c->ius = b[5] != 0;
        c->tc = (uint16_t)uam_state_get_u32(r);
        if (c->tc == 0 || c->tc > 256)
            c->tc = 256;
        c->count = (uint16_t)uam_state_get_u32(r);
        c->t0 = uam_state_get_u64(r);
        uam_state_get_timer(r, &c->t);
    }
    uam_state_get_signal(r, &t->irq);
}

/* Interrupt acknowledge (port "inta"): byte 0 is the vector of the channel taken, which
 * goes in service; with nothing pending, and for any other byte, the bus reads 0xFF. */
static uint32_t ctc_ack(void *ctx, unsigned n)
{
    z80_ctc *t = ctx;
    const int i = n == 0 ? requester(t) : -1;
    if (i < 0)
        return 0xFF;
    t->ch[i].ip = false;
    t->ch[i].ius = true;
    update_irq(t);
    return (uint8_t)(t->vector | (unsigned)i << 1);
}

/* RETI (port "reti"): the highest-priority channel in service ends its service. */
static void ctc_reti(void *ctx, uint64_t arg)
{
    (void)arg;
    z80_ctc *t = ctx;
    for (unsigned i = 0; i < 4; i++)
        if (t->ch[i].ius) {
            t->ch[i].ius = false;
            break;
        }
    update_irq(t);
}

static const uam_port_irq_ack_ops ctc_inta_ops = { .ack = ctc_ack };
static const uam_port_notify_ops ctc_reti_ops = { .notify = ctc_reti };

/* ---- names for tools (the Z80 CTC's channels) ---- */

static const uam_reg ctc_names[] = {
    { .name = "CH", .off = 0, .width = 1, .count = 4, .stride = 1 },
};
static const uam_reg_table ctc_table = {
    .name = "z80-ctc", .regs = ctc_names, .nregs = UAM_ARRAY_LEN(ctc_names),
    .flags = UAM_REGS_DESCRIBE,
};

static bool ctc_regs(const uam_device *d, uam_reg_view *v)
{
    (void)d;
    v->table = &ctc_table;
    return true;
}

static const uam_device_ops ctc_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "zilog,z80-ctc", .seal = ctc_seal,
               .reset = ctc_reset,
               .save = ctc_save, .restore = ctc_restore, .destroy = ctc_destroy },
    .impl_min = 1, .impl_max = 1, .read = ctc_read, .peek = ctc_read, .write = ctc_write,
    .regs = ctc_regs,
};

uam_device *uam_z80_ctc_create(uam_machine *m, const char *name)
{
    z80_ctc *t = uam_device_new(m, name, sizeof(*t), &ctc_ops);
    if (!t)
        return NULL;
    static void (*const fns[4])(void *) = { fired0, fired1, fired2, fired3 };
    for (unsigned i = 0; i < 4; i++) {
        uam_timer_init(&t->ch[i].t, fns[i], t);
        t->ch[i].tc = 256;
        t->ch[i].ctrl = C_RESET;
    }
    uam_signal_init(&t->irq);
    uam_line_out(&t->dev.brick, "irq", &t->irq);
    uam_port_offer_irq_ack(&t->dev.brick, "inta", &ctc_inta_ops, t);
    uam_port_offer_notify(&t->dev.brick, "reti", &ctc_reti_ops, t);
    return &t->dev;
}

bool uam_z80_ctc_pending(uam_device *d) { return requester(to_ctc(d)) >= 0; }

void uam_z80_ctc_trigger(uam_device *d, unsigned ch)
{
    z80_ctc *t = to_ctc(d);
    if (ch >= 4)
        return;
    ctc_chan *c = &t->ch[ch];
    if (c->ctrl & C_RESET)
        return;
    if (c->ctrl & C_COUNTER) {
        if (--c->count == 0) {
            c->count = c->tc;
            zero(t, c);
        }
    } else if (c->armed) {
        start_timer(t, c, uam_clock_now(t->clock));
    }
}
