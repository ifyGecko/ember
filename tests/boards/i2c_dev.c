/*
 * i2c_dev.c - A controller and a memory for the I2C bus (i2c_dev.h).
 */
#include <string.h>

#include "uam/clock.h"
#include "uam/device.h"
#include "uam/state.h"

#include "i2c_dev.h"

/* ---- the memory ------------------------------------------------------------------------- */

typedef struct mem {
    uam_device dev;
    uint8_t    addr, ptr;
    bool       first;           /* the next byte written is the pointer */
    bool       quiet;           /* a read was not acknowledged: nothing more is sent */
    uint8_t    byte[TEST_I2CMEM_BYTES];
} mem;

static mem *mem_of(uam_device *d) { return UAM_CONTAINER_OF(d, mem, dev); }

static bool mem_start(void *ctx, uint8_t addr, bool read)
{
    mem *s = ctx;
    s->first = s->quiet = false;
    if (addr != s->addr)
        return false;
    s->first = !read;
    return true;
}

static bool mem_write(void *ctx, uint8_t byte)
{
    mem *s = ctx;
    if (s->first) {
        s->ptr = byte;
        s->first = false;
        return true;
    }
    if (s->ptr >= TEST_I2CMEM_RO)
        return false;
    s->byte[s->ptr++] = byte;
    return true;
}

static uint8_t mem_read(void *ctx, bool ack)
{
    mem *s = ctx;
    if (s->quiet)
        return 0xFF;
    s->quiet = !ack;
    return s->byte[s->ptr++];
}

static void mem_stop(void *ctx)
{
    mem *s = ctx;
    s->first = s->quiet = false;
}

static const uam_port_i2c_ops mem_calls = {
    .start = mem_start, .write = mem_write, .read = mem_read, .stop = mem_stop,
};

static void mem_forget(mem *s)
{
    s->ptr = 0;
    s->first = s->quiet = false;
}

static void mem_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    mem_forget(mem_of(uam_device_of(b)));
}

static void mem_detach(uam_brick *b) { mem_forget(mem_of(uam_device_of(b))); }

static void mem_save(uam_brick *b, uam_state_writer *w)
{
    const mem *s = mem_of(uam_device_of(b));
    uam_state_put_u8(w, s->ptr);
    uam_state_put_bool(w, s->first);
    uam_state_put_bool(w, s->quiet);
    uam_state_put_bytes(w, s->byte, sizeof(s->byte));
}

static void mem_restore(uam_brick *b, uam_state_reader *r)
{
    mem *s = mem_of(uam_device_of(b));
    s->ptr = uam_state_get_u8(r);
    s->first = uam_state_get_bool(r);
    s->quiet = uam_state_get_bool(r);
    uam_state_get_bytes(r, s->byte, sizeof(s->byte));
}

static const uam_device_ops mem_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,i2c-mem", .reset = mem_reset,
               .save = mem_save, .restore = mem_restore, .detach = mem_detach },
};

uam_device *test_i2cmem_create(uam_machine *m, const char *name, uint8_t addr, uint8_t seed)
{
    mem *s = uam_device_new(m, name, sizeof(*s), &mem_ops);
    if (!s)
        return NULL;
    s->addr = addr;
    for (unsigned i = 0; i < TEST_I2CMEM_BYTES; i++)
        s->byte[i] = (uint8_t)(seed + 7 * i);
    uam_port_offer_i2c_target(&s->dev.brick, "i2c", &mem_calls, s);
    return &s->dev;
}

uint8_t *test_i2cmem_bytes(uam_device *dev) { return mem_of(dev)->byte; }

/* ---- the controller ------------------------------------------------------------------------ */

typedef struct ctl {
    uam_device       dev;
    uam_port_i2c_ref bus;
    mem             *own;       /* test_i2cctl_builtin */
    uam_clock       *clock;
    uam_timer        timer;     /* armed: a command runs */
    uam_signal       irq;
    uint32_t         addr, out, in, cmd, status, ctrl, time;
} ctl;

static ctl *ctl_of(uam_device *d) { return UAM_CONTAINER_OF(d, ctl, dev); }

static void ctl_irq(ctl *c)
{
    uam_signal_set(&c->irq, (c->ctrl & 1) && (c->status & TEST_I2C_DONE));
}

static bool do_start(const ctl *c, uint8_t addr, bool read)
{
    if (c->own)
        return mem_start(c->own, addr, read);
    return uam_port_joined(&c->bus.ref) && uam_i2c_start(&c->bus, addr, read);
}

static bool do_write(const ctl *c, uint8_t byte)
{
    if (c->own)
        return mem_write(c->own, byte);
    return uam_port_joined(&c->bus.ref) && uam_i2c_write(&c->bus, byte);
}

static uint8_t do_read(const ctl *c, bool ack)
{
    if (c->own)
        return mem_read(c->own, ack);
    return uam_port_joined(&c->bus.ref) ? uam_i2c_read(&c->bus, ack) : 0xFF;
}

static void do_stop(const ctl *c)
{
    if (c->own)
        mem_stop(c->own);
    else if (uam_port_joined(&c->bus.ref))
        uam_i2c_stop(&c->bus);
}

static void ctl_run(void *ctx)
{
    ctl *c = ctx;
    bool acked = true;
    if (c->cmd & TEST_I2C_START)
        acked = do_start(c, c->addr & 0x7F, c->addr >> 7 & 1);
    if (c->cmd & TEST_I2C_WRITE)
        acked = do_write(c, (uint8_t)c->out);
    if (c->cmd & TEST_I2C_READ)
        c->in = do_read(c, !(c->cmd & TEST_I2C_LAST));
    if (c->cmd & TEST_I2C_STOP)
        do_stop(c);
    c->status = TEST_I2C_DONE | (acked ? 0 : TEST_I2C_NACK);
    ctl_irq(c);
}

static uam_status ctl_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    const ctl *c = ctl_of(dev);
    switch (off) {
    case TEST_I2CCTL_ADDR:   *val = c->addr; break;
    case TEST_I2CCTL_DATA:   *val = c->in; break;
    case TEST_I2CCTL_CMD:    *val = c->cmd; break;
    case TEST_I2CCTL_STATUS: *val = c->status; break;
    case TEST_I2CCTL_CTRL:   *val = c->ctrl; break;
    case TEST_I2CCTL_TIME:   *val = c->time; break;
    default:                 *val = 0; break;
    }
    return UAM_OK;
}

static uam_status ctl_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    ctl *c = ctl_of(dev);
    switch (off) {
    case TEST_I2CCTL_ADDR: c->addr = (uint32_t)val & 0xFF; break;
    case TEST_I2CCTL_DATA: c->out = (uint32_t)val & 0xFF; break;
    case TEST_I2CCTL_CMD:
        if (c->status & TEST_I2C_BUSY)
            break;
        c->cmd = (uint32_t)val & 0x1F;
        if (!c->time) {
            ctl_run(c);
            break;
        }
        c->status |= TEST_I2C_BUSY;
        uam_clock_arm(c->clock, &c->timer, uam_device_now(dev) + c->time);
        break;
    case TEST_I2CCTL_STATUS:
        c->status &= ~((uint32_t)val & TEST_I2C_DONE);
        ctl_irq(c);
        break;
    case TEST_I2CCTL_CTRL:
        c->ctrl = (uint32_t)val & 1;
        ctl_irq(c);
        break;
    case TEST_I2CCTL_TIME: c->time = (uint32_t)val; break;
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
    c->addr = c->out = c->in = c->cmd = c->status = c->ctrl = 0;
    c->time = 100;
    uam_signal_set(&c->irq, 0);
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
    const uint32_t v[] = { c->addr, c->out, c->in, c->cmd, c->status, c->ctrl, c->time };
    uam_state_put_timer(w, &c->timer);
    uam_state_put_signal(w, &c->irq);
    for (unsigned i = 0; i < UAM_ARRAY_LEN(v); i++)
        uam_state_put_u32(w, v[i]);
}

static void ctl_restore(uam_brick *b, uam_state_reader *r)
{
    ctl *c = ctl_of(uam_device_of(b));
    uint32_t *const v[] = { &c->addr, &c->out, &c->in, &c->cmd, &c->status, &c->ctrl, &c->time };
    uam_state_get_timer(r, &c->timer);
    uam_state_get_signal(r, &c->irq);
    for (unsigned i = 0; i < UAM_ARRAY_LEN(v); i++)
        *v[i] = uam_state_get_u32(r);
}

static const uam_device_ops ctl_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,i2c-ctl", .seal = ctl_seal,
               .reset = ctl_reset, .save = ctl_save, .restore = ctl_restore,
               .destroy = ctl_destroy },
    .read = ctl_read, .write = ctl_write,
};

uam_device *test_i2cctl_create(uam_machine *m, const char *name)
{
    ctl *c = uam_device_new(m, name, sizeof(*c), &ctl_ops);
    if (!c)
        return NULL;
    uam_timer_init(&c->timer, ctl_run, c);
    uam_line_out(&c->dev.brick, "irq", &c->irq);
    uam_port_need_i2c_bus(&c->dev.brick, "bus", &c->bus, 0);
    return &c->dev;
}

void test_i2cctl_builtin(uam_device *dev, uam_device *target)
{
    ctl_of(dev)->own = mem_of(target);
}

/* ---- a bus with both ------------------------------------------------------------------------ */

uam_slot *test_i2c_add(uam_machine *m)
{
    if (!uam_i2c_bus_create(m, "i2c0", 4) || !test_i2cctl_create(m, "i2cctl"))
        return NULL;
    uam_device *m0 = test_i2cmem_create(m, "mem0", 0x50, 0x80);
    uam_device *m1 = test_i2cmem_create(m, "mem1", 0x51, 0x11);
    uam_device *m2 = test_i2cmem_create(m, "mem2", 0x51, 0x22);
    uam_device *m3 = test_i2cmem_create(m, "mem3", 0x50, 0x80);
    uam_slot *s = uam_slot_add(m, "i2cslot");
    if (!m0 || !m1 || !m2 || !m3 || !s)
        return NULL;
    for (unsigned i = 0; i < TEST_I2CMEM_BYTES; i++)
        test_i2cmem_bytes(m3)[i] &= 0x7F;
    if (uam_slot_port(s, "i2c", &uam_port_i2c_target, true) != UAM_OK
        || uam_slot_occupant(s, m1) != UAM_OK || uam_slot_occupant(s, m2) != UAM_OK
        || uam_slot_port_to(s, "i2c", m1, "i2c") != UAM_OK
        || uam_slot_port_to(s, "i2c", m2, "i2c") != UAM_OK
        || uam_slot_initial(s, m1) != UAM_OK
        || uam_port_join_named(m, "i2cctl:bus", "i2c0:bus") != UAM_OK
        || uam_port_join_named(m, "i2c0:t0", "mem0:i2c") != UAM_OK
        || uam_port_join_named(m, "i2c0:t1", "i2cslot:i2c") != UAM_OK
        || uam_port_join_named(m, "i2c0:t2", "mem3:i2c") != UAM_OK)
        return NULL;
    return s;
}
