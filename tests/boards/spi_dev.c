/*
 * spi_dev.c - A controller and a memory for the SPI bus (spi_dev.h).
 */
#include "uam/clock.h"
#include "uam/device.h"
#include "uam/state.h"
#include "uam/wire.h"

#include "spi_dev.h"

/* ---- the memory ------------------------------------------------------------------------- */

/* What the next byte is. */
enum { AT_COMMAND, AT_READ_ADDR, AT_WRITE_ADDR, AT_READ, AT_WRITE, AT_NOTHING };

typedef struct mem {
    uam_device dev;
    uint8_t    at, ptr;
    uint8_t    byte[TEST_SPIMEM_BYTES];
} mem;

static mem *mem_of(uam_device *d) { return UAM_CONTAINER_OF(d, mem, dev); }

static void mem_forget(mem *s)
{
    s->at = AT_COMMAND;
    s->ptr = 0;
}

static void mem_select(void *ctx, bool on)
{
    (void)on;
    mem_forget(ctx);
}

static uint8_t mem_byte(mem *s, uint8_t in)
{
    uint8_t out = 0xFF;
    switch (s->at) {
    case AT_COMMAND:
        s->at = in == TEST_SPI_READ ? AT_READ_ADDR : in == TEST_SPI_WRITE ? AT_WRITE_ADDR
                                                                          : AT_NOTHING;
        break;
    case AT_READ_ADDR:
    case AT_WRITE_ADDR:
        s->ptr = in;
        s->at = s->at == AT_READ_ADDR ? AT_READ : AT_WRITE;
        break;
    case AT_READ:
        out = s->byte[s->ptr++];
        break;
    case AT_WRITE:
        out = s->byte[s->ptr];
        s->byte[s->ptr++] = in;
        break;
    default:
        break;
    }
    return out;
}

static uint32_t mem_transfer(void *ctx, uint32_t out, unsigned bits, unsigned mode)
{
    mem *s = ctx;
    uint32_t in = 0;
    if (mode == 1 || mode == 2 || bits % 8)
        s->at = AT_NOTHING;
    if (s->at == AT_NOTHING)
        return UINT32_MAX;
    for (unsigned left = bits; left; left -= 8)
        in = in << 8 | mem_byte(s, (uint8_t)(out >> (left - 8)));
    return in;
}

static const uam_port_spi_ops mem_calls = { .select = mem_select, .transfer = mem_transfer };

static void mem_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    mem_forget(mem_of(uam_device_of(b)));
}

static void mem_detach(uam_brick *b) { mem_forget(mem_of(uam_device_of(b))); }

static void mem_save(uam_brick *b, uam_state_writer *w)
{
    const mem *s = mem_of(uam_device_of(b));
    uam_state_put_u8(w, s->at);
    uam_state_put_u8(w, s->ptr);
    uam_state_put_bytes(w, s->byte, sizeof(s->byte));
}

static void mem_restore(uam_brick *b, uam_state_reader *r)
{
    mem *s = mem_of(uam_device_of(b));
    s->at = uam_state_get_u8(r);
    s->ptr = uam_state_get_u8(r);
    uam_state_get_bytes(r, s->byte, sizeof(s->byte));
}

static const uam_device_ops mem_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,spi-mem", .reset = mem_reset,
               .save = mem_save, .restore = mem_restore, .detach = mem_detach },
};

uam_device *test_spimem_create(uam_machine *m, const char *name, uint8_t seed)
{
    mem *s = uam_device_new(m, name, sizeof(*s), &mem_ops);
    if (!s)
        return NULL;
    for (unsigned i = 0; i < TEST_SPIMEM_BYTES; i++)
        s->byte[i] = (uint8_t)(seed + 7 * i);
    uam_port_offer_spi_target(&s->dev.brick, "spi", &mem_calls, s);
    return &s->dev;
}

uint8_t *test_spimem_bytes(uam_device *dev) { return mem_of(dev)->byte; }

/* ---- the controller ------------------------------------------------------------------------ */

typedef struct ctl {
    uam_device       dev;
    uam_port_spi_ref bus;
    mem             *own;       /* test_spictl_builtin */
    uam_clock       *clock;
    uam_timer        timer;     /* armed: a word is under way */
    uam_signal       irq, select[TEST_SPICTL_SELECTS];
    uint32_t         out, in, ctrl, status, time;
} ctl;

static ctl *ctl_of(uam_device *d) { return UAM_CONTAINER_OF(d, ctl, dev); }

static void ctl_irq(ctl *c)
{
    uam_signal_set(&c->irq, (c->ctrl >> 16 & 1) && (c->status & TEST_SPI_DONE));
}

static void ctl_select(ctl *c, uint32_t v)
{
    if (c->own && (v & 1) != (uint32_t)c->select[0].level)
        mem_select(c->own, v & 1);
    for (unsigned k = 0; k < TEST_SPICTL_SELECTS; k++)
        uam_signal_set(&c->select[k], v >> k & 1);
}

static uint32_t ctl_selected(const ctl *c)
{
    uint32_t v = 0;
    for (unsigned k = 0; k < TEST_SPICTL_SELECTS; k++)
        v |= (uint32_t)c->select[k].level << k;
    return v;
}

static void ctl_word(void *ctx)
{
    ctl *c = ctx;
    const unsigned bits = c->ctrl & 0x3F, mode = c->ctrl >> 8 & 3;
    if (c->own)
        c->in = mem_transfer(c->own, c->out, bits, mode);
    else
        c->in = uam_port_joined(&c->bus.ref) ? uam_spi_transfer(&c->bus, c->out, bits, mode)
                                             : UINT32_MAX;
    c->status = TEST_SPI_DONE;
    ctl_irq(c);
}

static uam_status ctl_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    const ctl *c = ctl_of(dev);
    switch (off) {
    case TEST_SPICTL_DATA:   *val = c->in; break;
    case TEST_SPICTL_CTRL:   *val = c->ctrl; break;
    case TEST_SPICTL_SELECT: *val = ctl_selected(c); break;
    case TEST_SPICTL_STATUS: *val = c->status; break;
    case TEST_SPICTL_TIME:   *val = c->time; break;
    default:                 *val = 0; break;
    }
    return UAM_OK;
}

static uam_status ctl_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    ctl *c = ctl_of(dev);
    switch (off) {
    case TEST_SPICTL_DATA:
        if (c->status & TEST_SPI_BUSY)
            break;
        c->out = (uint32_t)val;
        if (!c->time) {
            ctl_word(c);
            break;
        }
        c->status |= TEST_SPI_BUSY;
        uam_clock_arm(c->clock, &c->timer, uam_device_now(dev) + c->time);
        break;
    case TEST_SPICTL_CTRL:
        c->ctrl = (uint32_t)val & 0x1033F;
        ctl_irq(c);
        break;
    case TEST_SPICTL_SELECT: ctl_select(c, (uint32_t)val); break;
    case TEST_SPICTL_STATUS:
        c->status &= ~((uint32_t)val & TEST_SPI_DONE);
        ctl_irq(c);
        break;
    case TEST_SPICTL_TIME: c->time = (uint32_t)val; break;
    default: break;
    }
    return UAM_OK;
}

static void ctl_seal(uam_brick *b)
{
    ctl *c = ctl_of(uam_device_of(b));
    c->clock = uam_device_clock(&c->dev);
}

static void ctl_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    ctl *c = ctl_of(uam_device_of(b));
    uam_clock_cancel(c->clock, &c->timer);
    c->out = c->in = c->status = 0;
    c->ctrl = TEST_SPI_CTRL(8, 0, 0);
    c->time = 100;
    uam_signal_set(&c->irq, 0);
    ctl_select(c, 0);
}

static void ctl_destroy(uam_brick *b)
{
    ctl *c = ctl_of(uam_device_of(b));
    if (c->clock)
        uam_clock_cancel(c->clock, &c->timer);
}

static void ctl_save(uam_brick *b, uam_state_writer *w)
{
    const ctl *c = ctl_of(uam_device_of(b));
    const uint32_t v[] = { c->out, c->in, c->ctrl, c->status, c->time };
    uam_state_put_timer(w, &c->timer);
    uam_state_put_signal(w, &c->irq);
    for (unsigned k = 0; k < TEST_SPICTL_SELECTS; k++)
        uam_state_put_signal(w, &c->select[k]);
    for (unsigned i = 0; i < UAM_ARRAY_LEN(v); i++)
        uam_state_put_u32(w, v[i]);
}

static void ctl_restore(uam_brick *b, uam_state_reader *r)
{
    ctl *c = ctl_of(uam_device_of(b));
    uint32_t *const v[] = { &c->out, &c->in, &c->ctrl, &c->status, &c->time };
    uam_state_get_timer(r, &c->timer);
    uam_state_get_signal(r, &c->irq);
    for (unsigned k = 0; k < TEST_SPICTL_SELECTS; k++)
        uam_state_get_signal(r, &c->select[k]);
    for (unsigned i = 0; i < UAM_ARRAY_LEN(v); i++)
        *v[i] = uam_state_get_u32(r);
}

static const uam_device_ops ctl_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,spi-ctl", .seal = ctl_seal,
               .reset = ctl_reset, .save = ctl_save, .restore = ctl_restore,
               .destroy = ctl_destroy },
    .read = ctl_read, .write = ctl_write,
};

uam_device *test_spictl_create(uam_machine *m, const char *name)
{
    ctl *c = uam_device_new(m, name, sizeof(*c), &ctl_ops);
    if (!c)
        return NULL;
    uam_timer_init(&c->timer, ctl_word, c);
    uam_line_out(&c->dev.brick, "irq", &c->irq);
    uam_line_outs(&c->dev.brick, "select", c->select, TEST_SPICTL_SELECTS);
    uam_port_need_spi_bus(&c->dev.brick, "bus", &c->bus, 0);
    return &c->dev;
}

void test_spictl_builtin(uam_device *dev, uam_device *target)
{
    ctl_of(dev)->own = mem_of(target);
}

/* ---- a bus with both ------------------------------------------------------------------------ */

uam_slot *test_spi_add(uam_machine *m)
{
    if (!uam_spi_bus_create(m, "spi0", 4) || !test_spictl_create(m, "spictl"))
        return NULL;
    uam_device *m0 = test_spimem_create(m, "smem0", 0x80);
    uam_device *m1 = test_spimem_create(m, "smem1", 0x11);
    uam_device *m2 = test_spimem_create(m, "smem2", 0x22);
    uam_device *m3 = test_spimem_create(m, "smem3", 0x80);
    uam_slot *s = uam_slot_add(m, "spislot");
    if (!m0 || !m1 || !m2 || !m3 || !s)
        return NULL;
    for (unsigned i = 0; i < TEST_SPIMEM_BYTES; i++)
        test_spimem_bytes(m3)[i] &= 0x7F;
    if (uam_slot_port(s, "spi", &uam_port_spi_target, true) != UAM_OK
        || uam_slot_occupant(s, m1) != UAM_OK || uam_slot_occupant(s, m2) != UAM_OK
        || uam_slot_port_to(s, "spi", m1, "spi") != UAM_OK
        || uam_slot_port_to(s, "spi", m2, "spi") != UAM_OK
        || uam_slot_initial(s, m1) != UAM_OK
        || uam_port_join_named(m, "spictl:bus", "spi0:bus") != UAM_OK
        || uam_port_join_named(m, "spi0:t0", "smem0:spi") != UAM_OK
        || uam_port_join_named(m, "spi0:t1", "spislot:spi") != UAM_OK
        || uam_port_join_named(m, "spi0:t2", "smem3:spi") != UAM_OK
        || uam_wire_named(m, "spictl:select0", "spi0:select0") != UAM_OK
        || uam_wire_named(m, "spictl:select1", "spi0:select1") != UAM_OK
        || uam_wire_named(m, "spictl:select3", "spi0:select3") != UAM_OK)
        return NULL;
    return s;
}
