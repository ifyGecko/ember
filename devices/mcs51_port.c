/*
 * mcs51_port.c - Single-byte 8051 SFRs: a port and a plain register
 * (uam/dev/mcs51_port.h).
 *
 * The byte is a register table (uam/regs.h) of one register: reset, peek, the register
 * listing and the name tools show come from it. Every access is served by the device's
 * own ops in front of the table: an 8051 reads and writes its ports and bank registers
 * in its inner loops.
 */
#include <stdlib.h>

#include "uam/dev/mcs51_port.h"
#include "uam/port.h"
#include "uam/regs.h"

typedef struct m51byte {
    uam_reg_device      rd;     /* first: a table device is a device */
    uint8_t             value, pins, reset_value;
    uam_port_notify_ref told;   /* a register's port "value": told every value */
} m51byte;

static void tell(m51byte *b)
{
    if (uam_port_joined(&b->told.ref))
        uam_port_call_notify(&b->told, b->value);
}

static m51byte *to_b(uam_device *d) { return UAM_CONTAINER_OF(d, m51byte, rd.dev); }

static uam_status port_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    m51byte *b = to_b(d);
    *val = off == 0 ? (uint8_t)(b->value & b->pins) : 0;
    return UAM_OK;
}

static uam_status byte_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    m51byte *b = to_b(d);
    if (off == 0) {
        b->value = (uint8_t)val;
        tell(b);
    }
    return UAM_OK;
}

/* ---- the table ----------------------------------------------------------- */

static m51byte *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, m51byte, rd); }

/* The latch as the pins let it through (a register's pins are all high). */
static uam_status sfr_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    const m51byte *b = of_rd(rd);
    *val = (uint8_t)(b->value & b->pins);
    return UAM_OK;
}

static uam_status sfr_written(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                              uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    tell(of_rd(rd));
    return UAM_OK;
}

/* The reset value is the instance's (a port's 0xFF, a register's own): the hook sets it. */
static const uam_reg sfr_regs[] = {
    { .name = "SFR", .off = 0, .width = 1, UAM_REG_AT(m51byte, value), .wmask = 0xFF,
      .flags = UAM_REG_PURE | UAM_REG_KEEP, .read = sfr_read, .write = sfr_written },
};

static void byte_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    m51byte *b = of_rd(rd);
    b->value = b->reset_value;
    tell(b);
}

static const uam_reg_table sfr_table = {
    .name = "mcs51-sfr-byte", .regs = sfr_regs, .nregs = 1, .reset = byte_reset_hook,
};

/* ---- state --------------------------------------------------------------- */

static void byte_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    m51byte *b = to_b(d);
    uam_state_put_u8(w, b->value);
    uam_state_put_u8(w, b->pins);
}

static void byte_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    m51byte *b = to_b(d);
    b->value = uam_state_get_u8(r);
    b->pins = uam_state_get_u8(r);
    tell(b);
}

static const uam_device_ops byte_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,mcs51-sfr-byte", .reset = uam_regs_reset,
               .save = byte_save, .restore = byte_restore, .describe = uam_regs_describe },
    .impl_min = 1, .impl_max = 1, .read = port_read, .peek = uam_regs_peek, .write = byte_write,
    .regs = uam_regs_view,
};

static m51byte *create(uam_machine *m, const char *name, uint8_t reset_value)
{
    m51byte *b = uam_reg_device_new(m, name, sizeof(*b), &byte_ops, &sfr_table);
    if (!b)
        return NULL;
    b->value = b->reset_value = reset_value;
    b->pins = 0xFF;
    return b;
}

uam_device *uam_mcs51_port_create(uam_machine *m, const char *name)
{
    m51byte *b = create(m, name, 0xFF);
    return b ? &b->rd.dev : NULL;
}

void uam_mcs51_port_set_pins(uam_device *d, uint8_t pins) { to_b(d)->pins = pins; }

uam_device *uam_mcs51_reg_create(uam_machine *m, const char *name, uint8_t reset_value)
{
    m51byte *b = create(m, name, reset_value);
    if (!b)
        return NULL;
    uam_port_need_notify(&b->rd.dev.brick, "value", &b->told, 0);
    return &b->rd.dev;
}
