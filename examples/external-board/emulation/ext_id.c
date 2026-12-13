/*
 * ext_id.c - the identification block of the "ext-mips" board: one hardware component,
 * one file. It includes only ember's device-side interfaces (never the CPU or the board);
 * its create function places it in the machine it is given, and what it needs from the
 * board arrives as a parameter of that function.
 *
 *   0x0  ID       read-only: the value the board gave
 *   0x4  SCRATCH  read/write, cleared by a reset
 *
 * Its registers are a register table (uam/regs.h): the table says where each value lives
 * and what a write does, and ember's register library serves the accesses, the reset, the
 * snapshot record (the registers with storage, in table order), a debugger's reads and the
 * names tools print (`--trace mmio`'s reg=SCRATCH, the monitor's `dev id`).
 */
#include <stddef.h>
#include <stdlib.h>

#include "uam/regs.h"

#include "ext_id.h"

typedef struct ext_id {
    uam_reg_device rd;    /* first: a table device is a device */
    uint32_t   id;        /* configuration: not saved, kept by a reset */
    uint32_t   scratch;   /* guest-visible state: saved */
} ext_id;

static ext_id *to_id(uam_device *d) { return UAM_CONTAINER_OF(d, ext_id, rd.dev); }

static const uam_reg id_regs[] = {
    /* wmask 0: a write changes nothing; KEEP: a reset leaves it; NOSAVE: not in the record */
    { .name = "ID", .off = 0x0, .width = 4, UAM_REG_AT(ext_id, id), .wmask = 0,
      .flags = UAM_REG_KEEP | UAM_REG_NOSAVE },
    /* reset 0 (the default), every bit written */
    { .name = "SCRATCH", .off = 0x4, .width = 4, UAM_REG_AT(ext_id, scratch),
      .wmask = 0xFFFFFFFFu },
};

/* Offsets no register covers read 0 and ignore writes (the default, UAM_REGS_RAZ_WI). */
static const uam_reg_table id_table = {
    .name = "ext-id", .regs = id_regs, .nregs = 2,
};

static const uam_device_ops ext_id_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "ext-id", .reset = uam_regs_reset,
               .save = uam_regs_save, .restore = uam_regs_restore,
               .describe = uam_regs_describe },
    .endian = UAM_ACC_BE, .impl_min = 4, .impl_max = 4,
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *ext_id_create(uam_machine *m, const char *name, uint32_t id)
{
    ext_id *s = uam_reg_device_new(m, name, sizeof(*s), &ext_id_ops, &id_table);
    if (!s)
        return NULL;
    s->id = id;
    return &s->rd.dev;
}

uint32_t ext_id_value(uam_device *dev) { return to_id(dev)->id; }
uint32_t ext_id_scratch(uam_device *dev) { return to_id(dev)->scratch; }
void     ext_id_set_scratch(uam_device *dev, uint32_t v) { to_id(dev)->scratch = v; }
