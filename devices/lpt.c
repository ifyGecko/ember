/*
 * lpt.c - PC parallel port, standard mode (uam/dev/lpt.h).
 *
 * DATA, STATUS and CONTROL are a table (uam/regs.h): reset, peek, the register listing
 * and the names tools show come from it. Every read, and the writes of the three, are
 * served by the device's own ops in front of the table: a driver polls STATUS and
 * strobes every byte out through DATA and CONTROL, and an offset past CONTROL reads
 * 0xFF (STATUS is read-only: a write there is dropped). A write past CONTROL goes to the
 * table, which ignores it.
 */
#include <stdlib.h>

#include "uam/dev/lpt.h"
#include "uam/regs.h"

#define CTL_STROBE 0x01u
#define CTL_IRQ    0x10u
#define CTL_DIR    0x20u           /* bidirectional ports: input */

#define STATUS_VALUE 0xDFu         /* not busy, no ACK, paper, selected, no error */

typedef struct lpt {
    uam_reg_device rd;             /* first: a table device is a device */
    uam_chardev *out;
    uam_signal   irq;
    uint8_t      data, ctl;
} lpt;

static lpt *from_dev(uam_device *d) { return UAM_CONTAINER_OF(d, lpt, rd.dev); }
static lpt *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, lpt, rd); }

static uam_status lpt_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    lpt *p = from_dev(d);
    switch (off) {
    case 0:  *val = (p->ctl & CTL_DIR) ? 0xFF : p->data; break;
    case 1:  *val = STATUS_VALUE; break;
    case 2:  *val = 0xE0 | p->ctl; break;
    default: *val = 0xFF; break;
    }
    return UAM_OK;
}

static uam_status lpt_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    lpt *p = from_dev(d);
    uint8_t b = (uint8_t)val;
    if (off == 0) {
        p->data = b;
    } else if (off == 2) {
        bool strobe_end = (p->ctl & CTL_STROBE) && !(b & CTL_STROBE);
        p->ctl = b & 0x3F;
        if (strobe_end) {
            if (p->out)
                uam_chardev_write(p->out, &p->data, 1);
            if (p->ctl & CTL_IRQ) {  /* the printer's ACK */
                uam_signal_set(&p->irq, 1);
                uam_signal_set(&p->irq, 0);
            }
        }
    } else if (off != 1) {          /* STATUS is read-only */
        return uam_regs_write(d, off, size, val);
    }
    return UAM_OK;
}

/* ---- the table ---------------------------------------------------------------------- */

static uam_status data_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    const lpt *p = of_rd(rd);
    *val = (p->ctl & CTL_DIR) ? 0xFF : p->data;
    return UAM_OK;
}

static uam_status control_read(uam_reg_device *rd, const uam_reg *r, unsigned i,
                               uint64_t *val)
{
    (void)r; (void)i;
    *val = 0xE0 | of_rd(rd)->ctl;
    return UAM_OK;
}

/* _N: the bit is 1 while the signal is inactive. */
static const uam_field status_fields[] = {
    { "ERROR_N", 3, 1 }, { "SELECT", 4, 1 }, { "PAPEROUT", 5, 1 }, { "ACK_N", 6, 1 },
    { "BUSY_N", 7, 1 },
};
static const uam_field control_fields[] = {
    { "STROBE", 0, 1 }, { "AUTOFD", 1, 1 }, { "INIT_N", 2, 1 }, { "SELECTIN", 3, 1 },
    { "IRQ", 4, 1 }, { "DIR", 5, 1 },
};

/* Reset: DATA 0, CONTROL init high (inactive) and select; then the line low. */
static const uam_reg lpt_regs[] = {
    { .name = "DATA", .off = 0, .width = 1, UAM_REG_AT(lpt, data), .wmask = 0xFF,
      .flags = UAM_REG_PURE, .read = data_read },
    { .name = "STATUS", .off = 1, .width = 1, .reset = STATUS_VALUE,
      .fields = status_fields, .nfields = 5 },
    { .name = "CONTROL", .off = 2, .width = 1, UAM_REG_AT(lpt, ctl), .reset = 0x0C,
      .wmask = 0x3F, .flags = UAM_REG_PURE, .read = control_read,
      .fields = control_fields, .nfields = 6 },
};

static void lpt_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    uam_signal_set(&of_rd(rd)->irq, 0);
}

static const uam_reg_table lpt_table = {
    .name = "lpt", .regs = lpt_regs, .nregs = 3, .reset = lpt_reset_hook,
};

/* ---- save and restore --------------------------------------------------------------- */

static void lpt_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    uam_state_put_u8(w, from_dev(d)->data);
    uam_state_put_u8(w, from_dev(d)->ctl);
}

static void lpt_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    from_dev(d)->data = uam_state_get_u8(r);
    from_dev(d)->ctl = uam_state_get_u8(r);
}

static const uam_device_ops lpt_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pc,parallel", .reset = uam_regs_reset,
               .save = lpt_save, .restore = lpt_restore, .describe = uam_regs_describe },
    .impl_min = 1, .impl_max = 1, .read = lpt_read, .write = lpt_write,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *uam_lpt_create(uam_machine *m, const char *name, uam_chardev *out)
{
    lpt *p = uam_reg_device_new(m, name, sizeof(*p), &lpt_ops, &lpt_table);
    if (!p)
        return NULL;
    uam_signal_init(&p->irq);
    uam_line_out(&p->rd.dev.brick, "irq", &p->irq);
    p->out = out;
    return &p->rd.dev;
}
