/*
 * reg_stride.c - adapter that puts a byte-register device (e.g. ember's uam_uart16550)
 * behind a SoC bus that spaces its registers 1 << shift bytes apart ("reg-shift 2": one
 * 8-bit register per 32-bit word). The inner device is a device of the same machine,
 * which resets, saves and destroys it; the adapter only forwards accesses, and holds no
 * state of its own.
 *
 * The bus does the lane work: the adapter implements 4-byte accesses only, so a byte
 * load from any lane of a word reaches it as that word, and the board picks the word's
 * byte order with the mapping (uam_map_attrs.endian) - a big-endian SoC's "sb" to
 * base+3 lands in the low byte, as on the hardware.
 *
 * Ember's 16550 has this layout built in (uam_uart16550_create_cfg): use the adapter for
 * a byte-register device with no spacing option. It also shows a device reaching another.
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

/* The address space syncs the adapter before an access: pass it on to an inner device
 * that catches up lazily. */
static void rs_sync(uam_device *d, uint64_t time)
{
    reg_stride *r = to_rs(d);
    if (uam_device_ops_of(r->inner)->sync)
        uam_device_ops_of(r->inner)->sync(r->inner, time);
}

static const uam_device_ops reg_stride_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "reg-stride", .flags = UAM_BRICK_STATELESS },
    .impl_min = 4, .impl_max = 4, .read = rs_read, .write = rs_write,
    .write_masked = rs_write_masked, .sync = rs_sync,
};

uam_device *reg_stride_create(uam_machine *m, const char *name, uam_device *inner, unsigned shift)
{
    if (!inner || shift < 2) {
        uam_log(UAM_LOG_ERROR, "reg-stride", "%s: %s", name ? name : "",
                inner ? "a shift of 2 or more" : "no inner device");
        return NULL;
    }
    reg_stride *r = uam_device_new(m, name, sizeof(*r), &reg_stride_ops);
    if (!r)
        return NULL;
    r->inner = inner;
    r->shift = shift;
    return &r->dev;
}
