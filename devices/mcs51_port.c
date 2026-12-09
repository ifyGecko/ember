/*
 * mcs51_port.c - Single-byte 8051 SFRs: a port and a plain register
 * (uam/dev/mcs51_port.h).
 */
#include <stdlib.h>

#include "uam/dev/mcs51_port.h"
#include "uam/port.h"

typedef struct m51byte {
    uam_device          dev;
    uint8_t             value, pins, reset_value;
    uam_port_notify_ref told;   /* a register's port "value": told every value */
} m51byte;

static void tell(m51byte *b)
{
    if (uam_port_joined(&b->told.ref))
        uam_port_call_notify(&b->told, b->value);
}

static m51byte *to_b(uam_device *d) { return UAM_CONTAINER_OF(d, m51byte, dev); }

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

static void byte_reset(uam_brick *brick, uam_reset_kind kind)
{
    uam_device *d = uam_device_of(brick);
    (void)kind;
    m51byte *b = to_b(d);
    b->value = b->reset_value;
    tell(b);
}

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
    .brick = { .kind = UAM_KIND_DEVICE, .type = "uam,mcs51-sfr-byte", .reset = byte_reset,
               .save = byte_save, .restore = byte_restore },
    .impl_min = 1, .impl_max = 1, .read = port_read, .peek = port_read, .write = byte_write,
};

static m51byte *create(uam_machine *m, const char *name, uint8_t reset_value)
{
    m51byte *b = uam_device_new(m, name, sizeof(*b), &byte_ops);
    if (!b)
        return NULL;
    b->value = b->reset_value = reset_value;
    b->pins = 0xFF;
    return b;
}

uam_device *uam_mcs51_port_create(uam_machine *m, const char *name)
{
    m51byte *b = create(m, name, 0xFF);
    return b ? &b->dev : NULL;
}

void uam_mcs51_port_set_pins(uam_device *d, uint8_t pins) { to_b(d)->pins = pins; }

uam_device *uam_mcs51_reg_create(uam_machine *m, const char *name, uint8_t reset_value)
{
    m51byte *b = create(m, name, reset_value);
    if (!b)
        return NULL;
    uam_port_need_notify(&b->dev.brick, "value", &b->told, 0);
    return &b->dev;
}
