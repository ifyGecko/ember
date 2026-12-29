/*
 * soc_i2c.c - <SoC> I2C controller @ phys 0x........: START, WRITE, READ and STOP commands,
 * each as long as a byte on the wire. Driver: i2cXfer 0x........ writes DATA and CMD, polls
 * STATUS for DONE, checks NAK.
 *
 * The controller needs the bus's offer (uam/i2c.h) and calls it once per command. The bus
 * has no time of its own: BUSY is this device's, for as long as its timer runs. The call is
 * made when the command ends, so what is on the bus changes at that tick.
 */
#include <stddef.h>

#include "uam/clock.h"
#include "uam/i2c.h"
#include "uam/regs.h"
#include "uam/state.h"
#include "uam/wire.h"

#include "soc_i2c.h"

#define CMD_START   0x01u
#define CMD_STOP    0x02u
#define CMD_READ    0x04u
#define CMD_LAST    0x08u
#define CMD_WRITE   0x10u
#define ST_BUSY     0x1u
#define ST_DONE     0x2u
#define ST_NAK      0x4u
#define CTRL_IRQ_EN 0x1u

typedef struct soc_i2c {
    uam_reg_device   rd;        /* FIRST member: a register-table device is a device */
    uam_port_i2c_ref bus;
    uam_clock       *clock;
    uam_timer        t;         /* armed: a command runs */
    uam_signal       irq;
    uint64_t         byte_ticks;
    uint32_t         cmd, data, status, ctrl;
} soc_i2c;

static soc_i2c *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, soc_i2c, rd); }
static soc_i2c *of_brick(uam_brick *b)
{
    return UAM_CONTAINER_OF(uam_device_of(b), soc_i2c, rd.dev);
}

static void update(soc_i2c *s)
{
    uam_signal_set(&s->irq, (s->status & ST_DONE) && (s->ctrl & CTRL_IRQ_EN));
}

static void command_done(void *ctx)
{
    soc_i2c *s = ctx;
    bool ack = true;
    if (s->cmd & CMD_START)
        ack = uam_i2c_start(&s->bus, s->data >> 1 & 0x7F, s->data & 1);
    else if (s->cmd & CMD_WRITE)
        ack = uam_i2c_write(&s->bus, (uint8_t)s->data);
    else if (s->cmd & CMD_READ)
        s->data = uam_i2c_read(&s->bus, !(s->cmd & CMD_LAST));   /* 0xFF: nobody drives it */
    else if (s->cmd & CMD_STOP)
        uam_i2c_stop(&s->bus);
    s->status = ST_DONE | (ack ? 0 : ST_NAK);
    update(s);
}

static uam_status cmd_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                            uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    soc_i2c *s = of_rd(rd);
    if (s->status & ST_BUSY)
        return UAM_OK;          /* ignored while one runs */
    s->cmd = (uint32_t)val;
    s->status = ST_BUSY;
    update(s);
    uam_clock_arm(s->clock, &s->t, uam_device_now(&rd->dev) + s->byte_ticks);
    return UAM_OK;
}

static uam_status line_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    update(of_rd(rd));
    return UAM_OK;
}

static const uam_field status_fields[] = { { "BUSY", 0, 1 }, { "DONE", 1, 1 }, { "NAK", 2, 1 } };

static const uam_reg i2c_regs[] = {
    { .name = "CMD", .off = 0x0, .width = 4, .write = cmd_write },
    { .name = "DATA", .off = 0x4, .width = 4, UAM_REG_AT(soc_i2c, data), .wmask = 0xFF },
    { .name = "STATUS", .off = 0x8, .width = 4, UAM_REG_AT(soc_i2c, status), .w1c = ST_DONE,
      .write = line_write, .fields = status_fields, .nfields = 3 },
    { .name = "CTRL", .off = 0xc, .width = 4, UAM_REG_AT(soc_i2c, ctrl), .wmask = CTRL_IRQ_EN,
      .write = line_write },
};

static void i2c_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    soc_i2c *s = of_rd(rd);
    uam_clock_cancel(s->clock, &s->t);
    s->cmd = 0;
    update(s);
}

static const uam_reg_table i2c_table = {
    .name = "soc-i2c", .regs = i2c_regs, .nregs = 4, .reset = i2c_reset_hook,
};

static void i2c_seal(uam_brick *b) { of_brick(b)->clock = uam_device_clock(uam_device_of(b)); }

static void i2c_destroy(uam_brick *b)
{
    if (of_brick(b)->clock)
        uam_clock_cancel(of_brick(b)->clock, &of_brick(b)->t);
}

/* Which target is selected is the bus's state, not the controller's. */
static void i2c_save(uam_brick *b, uam_state_writer *w)
{
    soc_i2c *s = of_brick(b);
    uam_state_put_u32(w, s->cmd);
    uam_state_put_u32(w, s->data);
    uam_state_put_u32(w, s->status);
    uam_state_put_u32(w, s->ctrl);
    uam_state_put_timer(w, &s->t);
    uam_state_put_signal(w, &s->irq);
}

static void i2c_restore(uam_brick *b, uam_state_reader *r)
{
    soc_i2c *s = of_brick(b);
    s->cmd = uam_state_get_u32(r);
    s->data = uam_state_get_u32(r);
    s->status = uam_state_get_u32(r);
    s->ctrl = uam_state_get_u32(r);
    uam_state_get_timer(r, &s->t);
    uam_state_get_signal(r, &s->irq);
}

static const uam_device_ops soc_i2c_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "soc-i2c", .seal = i2c_seal,
               .reset = uam_regs_reset, .save = i2c_save, .restore = i2c_restore,
               .describe = uam_regs_describe, .destroy = i2c_destroy },
    .endian = UAM_ACC_BE, .impl_min = 4, .impl_max = 4,
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *soc_i2c_create(uam_machine *m, const char *name, uint64_t byte_ticks)
{
    soc_i2c *s = uam_reg_device_new(m, name, sizeof(*s), &soc_i2c_ops, &i2c_table);
    if (!s)
        return NULL;
    s->byte_ticks = byte_ticks ? byte_ticks : 1;
    uam_timer_init(&s->t, command_done, s);
    uam_line_out(&s->rd.dev.brick, "irq", &s->irq);
    uam_port_need_i2c_bus(&s->rd.dev.brick, "bus", &s->bus, UAM_PORT_REQUIRED);
    return &s->rd.dev;
}
