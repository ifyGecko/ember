/*
 * spi.c - The SPI bus (uam/spi.h, REDESIGN 25.5): a brick that hands its controller's
 * transfers to the targets whose select is up (positions.h) and puts what they send together.
 */
#include <stdio.h>

#include "uam/positions.h"
#include "uam/spi.h"
#include "uam/wire.h"

const uam_port_type uam_port_spi_bus    = { .name = "spi-bus" };
const uam_port_type uam_port_spi_target = { .name = "spi-target" };

_Static_assert(UAM_SPI_POSITIONS_MAX == UAM_POSITIONS_MAX, "the header's bound is the code's");

/* pos.sel: the levels of the select lines, whatever is at their positions. */
typedef struct spi_bus {
    uam_device    dev;
    uam_positions pos;
} spi_bus;

static spi_bus *bus_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), spi_bus, dev); }

static void __attribute__((noinline)) tell(spi_bus *b, const uam_spi_event *e)
{
    uam_subs *l = &b->dev.brick.machine->spi_obs;
    for (uint32_t i = 0, n = uam_subs_begin(l); i < n; i++) {
        uam_sub s;
        if (uam_subs_at(l, i, &s))
            ((uam_spi_observer_fn)s.fn)(s.ctx, &b->dev, e);
    }
    uam_subs_end(l);
}

static inline bool observed(const spi_bus *b) { return b->dev.brick.machine->spi_obs.live; }

/* ---- the transfer ------------------------------------------------------------------------ */

static uint32_t bus_transfer(void *ctx, uint32_t out, unsigned bits, unsigned mode)
{
    spi_bus *b = ctx;
    const uam_port_ref *r;
    uint64_t left = b->pos.sel, sent = 0;
    unsigned k;
    uint32_t in = UINT32_MAX;
    if (bits - 1 < 32) {
        in >>= 32 - bits;
        out &= in;
    } else {
        left = 0;
    }
    mode &= 3;
    while ((r = uam_positions_next(&b->pos, &left, &k))) {
        in &= ((const uam_port_spi_ops *)r->ops)->transfer(r->ctx, out, bits, mode);
        sent |= UINT64_C(1) << k;
    }
    if (observed(b))
        tell(b, &(uam_spi_event){ .kind = UAM_SPI_TRANSFER, .out = out, .in = in, .bits = bits,
                                  .mode = mode, .answered = sent });
    return in;
}

static const uam_port_spi_ops bus_calls = { .transfer = bus_transfer };

/* ---- the selects ------------------------------------------------------------------------- */

/* The target at position k is told its select; whether there is one. */
static bool target_select(const spi_bus *b, unsigned k, bool on)
{
    const uam_port_ref *r = &b->pos.ref[k];
    if (!uam_port_joined(r))
        return false;
    const uam_port_spi_ops *ops = r->ops;
    if (ops->select)
        ops->select(r->ctx, on);
    return true;
}

/* The input line "select<k>". A level it has already is a line being connected. */
static void bus_select(void *ctx, unsigned k, int level)
{
    spi_bus *b = ctx;
    const uint64_t bit = UINT64_C(1) << k;
    const bool on = level != 0;
    if (on == ((b->pos.sel & bit) != 0))
        return;
    b->pos.sel ^= bit;
    const bool there = target_select(b, k, on);
    if (observed(b))
        tell(b, &(uam_spi_event){ .kind = UAM_SPI_SELECT, .position = k, .on = on,
                                  .answered = there ? bit : 0 });
}

/* A slot changed what is at position k: what came in under a select that is up is selected. */
static void bus_moved(uam_device *dev, unsigned k)
{
    const spi_bus *b = UAM_CONTAINER_OF(dev, spi_bus, dev);
    if (b->pos.sel >> k & 1)
        target_select(b, k, true);
}

/* ---- the brick --------------------------------------------------------------------------- */

/* No reset op: the bus holds nothing but the levels of lines, which are their drivers'. For
 * the same reason nothing is left to do when it is taken out of a slot, whose lines have gone
 * to their idle levels by then. */
static void bus_detach(uam_brick *b) { (void)b; }

static void bus_save(uam_brick *b, uam_state_writer *w) { uam_positions_save(&bus_of(b)->pos, w); }

static void bus_restore(uam_brick *b, uam_state_reader *r)
{
    uam_positions_restore(&bus_of(b)->pos, r);
}

static void bus_describe(uam_brick *b, void (*line)(void *ctx, const char *text), void *ctx)
{
    const spi_bus *s = bus_of(b);
    char t[64];
    snprintf(t, sizeof(t), "selects 0x%llx", (unsigned long long)s->pos.sel);
    line(ctx, t);
    uam_positions_describe(&s->pos, line, ctx);
}

static const uam_device_ops bus_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "spi-bus", .save = bus_save,
               .restore = bus_restore, .describe = bus_describe, .detach = bus_detach },
};

uam_device *uam_spi_bus_create(uam_machine *m, const char *name, unsigned positions)
{
    if (!uam_positions_valid("SPI bus", name, positions))
        return NULL;
    spi_bus *b = uam_device_new(m, name, uam_positions_size(sizeof(*b), positions), &bus_ops);
    if (!b)
        return NULL;
    uam_positions_init(&b->pos, &b->dev, sizeof(*b), positions, &uam_port_spi_target, bus_moved);
    uam_port_offer(&b->dev.brick, "bus", &uam_port_spi_bus, &bus_calls, b);
    uam_line_ins(&b->dev.brick, "select", bus_select, b, 0, positions);
    return &b->dev;
}

int uam_machine_add_spi_observer(uam_machine *m, uam_spi_observer_fn fn, void *ctx)
{
    return m && fn ? uam_subs_add(&m->spi_obs, (uam_sub_fn)fn, NULL, ctx) : -1;
}

void uam_machine_remove_spi_observer(uam_machine *m, int id)
{
    if (m)
        uam_subs_remove(&m->spi_obs, id);
}
