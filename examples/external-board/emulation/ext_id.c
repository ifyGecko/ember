/*
 * ext_id.c - the identification block of the "ext-mips" board: one hardware component,
 * one file. It includes only ember's device-side interfaces (never the CPU or the board);
 * its create function places it in the machine it is given, and what it needs from the
 * board arrives as a parameter of that function.
 *
 *   0x0  ID       read-only: the value the board gave
 *   0x4  SCRATCH  read/write, cleared by a reset
 */
#include <stdlib.h>

#include "uam/state.h"

#include "ext_id.h"

#define R_ID      0x0u
#define R_SCRATCH 0x4u

typedef struct ext_id {
    uam_device dev;
    uint32_t   id;        /* configuration: not saved */
    uint32_t   scratch;   /* guest-visible state: saved */
} ext_id;

static ext_id *to_id(uam_device *d) { return UAM_CONTAINER_OF(d, ext_id, dev); }

static uam_status id_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    ext_id *s = to_id(d);
    (void)size;
    switch (off) {
    case R_ID:      *val = s->id; break;
    case R_SCRATCH: *val = s->scratch; break;
    default:        *val = 0; break;
    }
    return UAM_OK;
}

static uam_status id_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)size;
    if (off == R_SCRATCH)
        to_id(d)->scratch = (uint32_t)v;
    return UAM_OK;
}

static void id_reset(uam_brick *brick, uam_reset_kind kind)
{
    uam_device *d = uam_device_of(brick);
    (void)kind;
    to_id(d)->scratch = 0;
}
static void id_destroy(uam_brick *brick) { free(to_id(uam_device_of(brick))); }
static void id_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    uam_state_put_u32(w, to_id(d)->scratch);
}
static void id_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    to_id(d)->scratch = uam_state_get_u32(r);
}

static const uam_device_ops ext_id_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "ext-id", .reset = id_reset, .save = id_save,
               .restore = id_restore, .destroy = id_destroy },
    .endian = UAM_ACC_BE, .impl_min = 4, .impl_max = 4, .read = id_read, .write = id_write,
};

uam_device *ext_id_create(uam_machine *m, const char *name, uint32_t id)
{
    ext_id *s = uam_device_new(m, name, sizeof(*s), &ext_id_ops);
    if (!s)
        return NULL;
    s->id = id;
    return &s->dev;
}

uint32_t ext_id_value(uam_device *dev) { return to_id(dev)->id; }
uint32_t ext_id_scratch(uam_device *dev) { return to_id(dev)->scratch; }
void     ext_id_set_scratch(uam_device *dev, uint32_t v) { to_id(dev)->scratch = v; }
