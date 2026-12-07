/*
 * reg_stride.c - adapter that puts a byte-register device (e.g. ember's uam_uart16550)
 * behind a SoC bus that spaces its registers 1 << shift bytes apart ("reg-shift 2": one
 * 8-bit register per 32-bit word). It owns the inner device: resets, snapshots and
 * destroys it (the machine only knows the adapter).
 *
 * The bus does the lane work: the adapter implements 4-byte accesses only, so a byte
 * load from any lane of a word reaches it as that word, and the board picks the word's
 * byte order with the mapping (uam_map_attrs.endian) - a big-endian SoC's "sb" to
 * base+3 lands in the low byte, as on the hardware.
 *
 * Ember's 16550 has this layout built in (uam_uart16550_create_cfg): use the adapter for
 * a byte-register device with no spacing option. It also shows a device owning another.
 */
#include <stdlib.h>

#include "reg_stride.h"

typedef struct reg_stride {
    uam_device  dev;
    uam_device *inner;
    unsigned    shift;
} reg_stride;

static reg_stride *to_rs(uam_device *d) { return UAM_CONTAINER_OF(d, reg_stride, dev); }

static uam_status rs_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    reg_stride *r = to_rs(d);
    uint64_t v = 0;
    (void)size;
    uam_status st = uam_device_ops_of(r->inner)->read(r->inner, off >> r->shift, 1, &v);
    *val = v & 0xFF;
    return st;
}

static uam_status rs_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    reg_stride *r = to_rs(d);
    (void)size;
    return uam_device_ops_of(r->inner)->write(r->inner, off >> r->shift, 1, v & 0xFF);
}

/* A byte store must not read the inner register first (reading RBR pops a byte). */
static uam_status rs_write_masked(uam_device *d, uint64_t off, unsigned size, uint64_t v,
                                  uint64_t mask)
{
    if (!(mask & 0xFF))
        return UAM_OK;          /* store to a padding byte of the word */
    return rs_write(d, off, size, v);
}

static void rs_reset(uam_brick *brick, uam_reset_kind kind)
{
    reg_stride *r = to_rs(uam_device_of(brick));
    if (r->inner->brick.type->reset)
        r->inner->brick.type->reset(&r->inner->brick, kind);
}

static void rs_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    reg_stride *r = to_rs(d);
    r->inner->brick.type->destroy(&r->inner->brick);
    free(r);
}

/* Snapshots: the adapter holds no state of its own; the inner device it owns (and the
 * machine never sees) saves and restores through it. */
static void rs_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    reg_stride *r = to_rs(d);
    if (r->inner->brick.type->save)
        r->inner->brick.type->save(&r->inner->brick, w);
}

static void rs_restore(uam_brick *brick, uam_state_reader *rd)
{
    uam_device *d = uam_device_of(brick);
    reg_stride *r = to_rs(d);
    if (r->inner->brick.type->restore)
        r->inner->brick.type->restore(&r->inner->brick, rd);
}

static const uam_device_ops reg_stride_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "reg-stride", .reset = rs_reset,
               .save = rs_save, .restore = rs_restore, .destroy = rs_destroy },
    .impl_min = 4, .impl_max = 4, .read = rs_read, .write = rs_write,
    .write_masked = rs_write_masked,
};

uam_device *reg_stride_create(const char *name, uam_device *inner, unsigned shift)
{
    if (!inner)
        return NULL;
    reg_stride *r = shift >= 2 ? calloc(1, sizeof(*r)) : NULL;
    /* rs_save/rs_restore stand in for the inner device: it must take part in snapshots */
    if (r && !(inner->brick.type->save && inner->brick.type->restore)
          && !(inner->brick.type->flags & UAM_BRICK_STATELESS)) {
        uam_log(UAM_LOG_ERROR, "reg-stride", "%s: inner %s has no save/restore", name,
                inner->brick.type->type);
        free(r);
        r = NULL;
    }
    if (!r) {
        inner->brick.type->destroy(&inner->brick);
        return NULL;
    }
    uam_device_init(&r->dev, &reg_stride_ops, name);
    r->inner = inner;
    r->shift = shift;
    return &r->dev;
}
