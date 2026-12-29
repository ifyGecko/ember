/*
 * soc_spi.c - <SoC> SPI controller @ phys 0x........: DATA, SELECT, STATUS, CTRL. Driver:
 * spiXfer 0x........ writes a byte to DATA, polls STATUS for DONE, reads DATA.
 *
 * Two things reach a target, in two ways: the words go through the bus's port (uam/spi.h),
 * the chip selects are lines, so that a GPIO block may drive them instead of the controller.
 * The bus's select inputs are "1: selected"; for a register whose bits are active low, turn
 * them round here.
 */
#include <stddef.h>

#include "uam/clock.h"
#include "uam/regs.h"
#include "uam/spi.h"
#include "uam/state.h"
#include "uam/wire.h"

#include "soc_spi.h"

#define ST_BUSY     0x1u
#define ST_DONE     0x2u
#define CTRL_IRQ_EN 0x1u

typedef struct soc_spi {
    uam_reg_device   rd;        /* FIRST member: a register-table device is a device */
    uam_port_spi_ref bus;
    uam_clock       *clock;
    uam_timer        t;         /* armed: a byte is under way */
    uam_signal       irq, cs[SOC_SPI_SELECTS];
    uint64_t         byte_ticks;
    uint32_t         out, in, select, status, ctrl;
} soc_spi;

static soc_spi *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, soc_spi, rd); }
static soc_spi *of_brick(uam_brick *b)
{
    return UAM_CONTAINER_OF(uam_device_of(b), soc_spi, rd.dev);
}

static void update(soc_spi *s)
{
    for (unsigned k = 0; k < SOC_SPI_SELECTS; k++)
        uam_signal_set(&s->cs[k], s->select >> k & 1);
    uam_signal_set(&s->irq, (s->status & ST_DONE) && (s->ctrl & CTRL_IRQ_EN));
}

static void byte_done(void *ctx)
{
    soc_spi *s = ctx;
    s->in = uam_spi_transfer(&s->bus, s->out, 8, 0) & 0xFF;     /* 0xFF: nobody is selected */
    s->status = ST_DONE;
    update(s);
}

static uam_status data_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = of_rd(rd)->in;
    return UAM_OK;
}

static uam_status data_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    soc_spi *s = of_rd(rd);
    if (s->status & ST_BUSY)
        return UAM_OK;          /* ignored while one is under way */
    s->out = val & 0xFF;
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

static const uam_field status_fields[] = { { "BUSY", 0, 1 }, { "DONE", 1, 1 } };

static const uam_reg spi_regs[] = {
    { .name = "DATA", .off = 0x0, .width = 4, .flags = UAM_REG_PURE, .read = data_read,
      .write = data_write },
    { .name = "SELECT", .off = 0x4, .width = 4, UAM_REG_AT(soc_spi, select),
      .wmask = (1u << SOC_SPI_SELECTS) - 1, .write = line_write },
    { .name = "STATUS", .off = 0x8, .width = 4, UAM_REG_AT(soc_spi, status), .w1c = ST_DONE,
      .write = line_write, .fields = status_fields, .nfields = 2 },
    { .name = "CTRL", .off = 0xc, .width = 4, UAM_REG_AT(soc_spi, ctrl), .wmask = CTRL_IRQ_EN,
      .write = line_write },
};

static void spi_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    soc_spi *s = of_rd(rd);
    uam_clock_cancel(s->clock, &s->t);
    s->out = s->in = 0;
    update(s);                  /* the selects go down with SELECT */
}

static const uam_reg_table spi_table = {
    .name = "soc-spi", .regs = spi_regs, .nregs = 4, .reset = spi_reset_hook,
};

static void spi_seal(uam_brick *b) { of_brick(b)->clock = uam_device_clock(uam_device_of(b)); }

static void spi_destroy(uam_brick *b)
{
    if (of_brick(b)->clock)
        uam_clock_cancel(of_brick(b)->clock, &of_brick(b)->t);
}

static void spi_save(uam_brick *b, uam_state_writer *w)
{
    soc_spi *s = of_brick(b);
    uam_state_put_u32(w, s->out);
    uam_state_put_u32(w, s->in);
    uam_state_put_u32(w, s->select);
    uam_state_put_u32(w, s->status);
    uam_state_put_u32(w, s->ctrl);
    uam_state_put_timer(w, &s->t);
    uam_state_put_signal(w, &s->irq);
    for (unsigned k = 0; k < SOC_SPI_SELECTS; k++)
        uam_state_put_signal(w, &s->cs[k]);
}

static void spi_restore(uam_brick *b, uam_state_reader *r)
{
    soc_spi *s = of_brick(b);
    s->out = uam_state_get_u32(r);
    s->in = uam_state_get_u32(r);
    s->select = uam_state_get_u32(r);
    s->status = uam_state_get_u32(r);
    s->ctrl = uam_state_get_u32(r);
    uam_state_get_timer(r, &s->t);
    uam_state_get_signal(r, &s->irq);
    for (unsigned k = 0; k < SOC_SPI_SELECTS; k++)
        uam_state_get_signal(r, &s->cs[k]);
}

static const uam_device_ops soc_spi_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "soc-spi", .seal = spi_seal,
               .reset = uam_regs_reset, .save = spi_save, .restore = spi_restore,
               .describe = uam_regs_describe, .destroy = spi_destroy },
    .endian = UAM_ACC_BE, .impl_min = 4, .impl_max = 4,
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *soc_spi_create(uam_machine *m, const char *name, uint64_t byte_ticks)
{
    static const char *const cs[SOC_SPI_SELECTS] = { "cs0", "cs1", "cs2", "cs3" };
    soc_spi *s = uam_reg_device_new(m, name, sizeof(*s), &soc_spi_ops, &spi_table);
    if (!s)
        return NULL;
    s->byte_ticks = byte_ticks ? byte_ticks : 1;
    uam_timer_init(&s->t, byte_done, s);
    uam_line_out(&s->rd.dev.brick, "irq", &s->irq);
    for (unsigned k = 0; k < SOC_SPI_SELECTS; k++)
        uam_line_out(&s->rd.dev.brick, cs[k], &s->cs[k]);
    uam_port_need_spi_bus(&s->rd.dev.brick, "bus", &s->bus, UAM_PORT_REQUIRED);
    return &s->rd.dev;
}
