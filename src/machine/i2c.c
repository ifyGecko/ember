/*
 * i2c.c - The I2C bus (uam/i2c.h, REDESIGN 25.4): a brick that passes its controller's calls
 * on to the targets at its positions (positions.h) and puts their answers together.
 */
#include "uam/i2c.h"
#include "uam/positions.h"

const uam_port_type uam_port_i2c_bus    = { .name = "i2c-bus" };
const uam_port_type uam_port_i2c_target = { .name = "i2c-target" };

_Static_assert(UAM_I2C_POSITIONS_MAX == UAM_POSITIONS_MAX, "the header's bound is the code's");

/* pos.sel: the targets that acknowledged the last start, since when no stop was made. */
typedef struct i2c_bus {
    uam_device    dev;
    uam_positions pos;
    bool          read;         /* the direction of the last start */
} i2c_bus;

static i2c_bus *bus_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), i2c_bus, dev); }

static const uam_port_i2c_ops *ops_of(const uam_port_ref *r) { return r->ops; }

static void __attribute__((noinline)) tell(i2c_bus *b, const uam_i2c_event *e)
{
    uam_subs *l = &b->dev.brick.machine->i2c_obs;
    for (uint32_t i = 0, n = uam_subs_begin(l); i < n; i++) {
        uam_sub s;
        if (uam_subs_at(l, i, &s))
            ((uam_i2c_observer_fn)s.fn)(s.ctx, &b->dev, e);
    }
    uam_subs_end(l);
}

static inline bool observed(const i2c_bus *b) { return b->dev.brick.machine->i2c_obs.live; }

/* ---- the calls ------------------------------------------------------------------------- */

static bool bus_start(void *ctx, uint8_t addr, bool read)
{
    i2c_bus *b = ctx;
    const uam_port_ref *r;
    uint64_t left = uam_positions_all(&b->pos), sel = 0;
    unsigned k;
    addr &= 0x7F;
    while ((r = uam_positions_next(&b->pos, &left, &k)))
        if (ops_of(r)->start(r->ctx, addr, read))
            sel |= UINT64_C(1) << k;
    b->pos.sel = sel;
    b->read = read;
    if (observed(b))
        tell(b, &(uam_i2c_event){ .kind = UAM_I2C_START, .addr = addr, .read = read,
                                  .ack = sel != 0, .answered = sel });
    return sel != 0;
}

static bool bus_write(void *ctx, uint8_t byte)
{
    i2c_bus *b = ctx;
    const uam_port_ref *r;
    uint64_t left = b->read ? 0 : b->pos.sel, acked = 0;
    unsigned k;
    while ((r = uam_positions_next(&b->pos, &left, &k)))
        if (ops_of(r)->write(r->ctx, byte))
            acked |= UINT64_C(1) << k;
    if (observed(b))
        tell(b, &(uam_i2c_event){ .kind = UAM_I2C_WRITE, .byte = byte, .ack = acked != 0,
                                  .answered = acked });
    return acked != 0;
}

static uint8_t bus_read(void *ctx, bool ack)
{
    i2c_bus *b = ctx;
    const uam_port_ref *r;
    uint64_t left = b->read ? b->pos.sel : 0, sent = 0;
    unsigned k;
    uint8_t byte = 0xFF;
    while ((r = uam_positions_next(&b->pos, &left, &k))) {
        byte &= ops_of(r)->read(r->ctx, ack);
        sent |= UINT64_C(1) << k;
    }
    if (observed(b))
        tell(b, &(uam_i2c_event){ .kind = UAM_I2C_READ, .byte = byte, .ack = ack,
                                  .answered = sent });
    return byte;
}

static void bus_stop(void *ctx)
{
    i2c_bus *b = ctx;
    const uam_port_ref *r;
    uint64_t left = b->pos.sel, told = 0;
    unsigned k;
    b->pos.sel = 0;
    while ((r = uam_positions_next(&b->pos, &left, &k))) {
        ops_of(r)->stop(r->ctx);
        told |= UINT64_C(1) << k;
    }
    if (observed(b))
        tell(b, &(uam_i2c_event){ .kind = UAM_I2C_STOP, .answered = told });
}

static const uam_port_i2c_ops bus_calls = {
    .start = bus_start, .write = bus_write, .read = bus_read, .stop = bus_stop,
};

/* ---- the brick --------------------------------------------------------------------------- */

/* A slot changed what is at position k: whatever it is now, it did not answer this start. */
static void bus_moved(uam_device *dev, unsigned k)
{
    UAM_CONTAINER_OF(dev, i2c_bus, dev)->pos.sel &= ~(UINT64_C(1) << k);
}

static void bus_idle(i2c_bus *b)
{
    b->pos.sel = 0;
    b->read = false;
}

static void bus_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    bus_idle(bus_of(b));
}

static void bus_detach(uam_brick *b) { bus_idle(bus_of(b)); }

static void bus_save(uam_brick *b, uam_state_writer *w)
{
    const i2c_bus *s = bus_of(b);
    uam_positions_save(&s->pos, w);
    uam_state_put_bool(w, s->read);
}

static void bus_restore(uam_brick *b, uam_state_reader *r)
{
    i2c_bus *s = bus_of(b);
    uam_positions_restore(&s->pos, r);
    s->read = uam_state_get_bool(r);
}

static void bus_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const i2c_bus *s = bus_of(b);
    line(ctx, !s->pos.sel ? "no transaction" : s->read ? "a transaction, reading"
                                                       : "a transaction, writing");
    uam_positions_describe(&s->pos, line, ctx);
}

static const uam_device_ops bus_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "i2c-bus", .reset = bus_reset, .save = bus_save,
               .restore = bus_restore, .describe = bus_describe, .detach = bus_detach },
};

uam_device *uam_i2c_bus_create(uam_machine *m, const char *name, unsigned positions)
{
    if (!uam_positions_valid("I2C bus", name, positions))
        return NULL;
    i2c_bus *b = uam_device_new(m, name, uam_positions_size(sizeof(*b), positions), &bus_ops);
    if (!b)
        return NULL;
    uam_positions_init(&b->pos, &b->dev, sizeof(*b), positions, &uam_port_i2c_target, bus_moved);
    uam_port_offer(&b->dev.brick, "bus", &uam_port_i2c_bus, &bus_calls, b);
    return &b->dev;
}

int uam_machine_add_i2c_observer(uam_machine *m, uam_i2c_observer_fn fn, void *ctx)
{
    return m && fn ? uam_subs_add(&m->i2c_obs, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_machine_remove_i2c_observer(uam_machine *m, int id)
{
    if (m)
        uam_subs_remove(&m->i2c_obs, id);
}
