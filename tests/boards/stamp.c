/*
 * stamp.c - A cycle-stamping test device (stamp.h).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/device.h"
#include "uam/signal.h"
#include "uam/state.h"

#include "stamp.h"

typedef struct stamp {
    uam_device       dev;
    uam_signal       irq;
    bool             level;
    uint64_t         total;   /* accesses since reset */
    test_stamp_entry log[TEST_STAMP_LOG];
} stamp;

static stamp *to_stamp(const uam_device *d) { return UAM_CONTAINER_OF(d, stamp, dev); }

static void note(stamp *s, uint64_t off, uint64_t val, bool write)
{
    if (s->total < TEST_STAMP_LOG)
        s->log[s->total] = (test_stamp_entry){ .time = uam_device_now(&s->dev), .value = val,
                                               .off = (uint16_t)off, .write = write };
    s->total++;
}

static uint64_t low(uint64_t v, unsigned size)
{
    return size >= 8 ? v : v & ((UINT64_C(1) << (8 * size)) - 1);
}

static uam_status stamp_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    stamp *s = to_stamp(d);
    *val = low(uam_device_now(d), size);
    note(s, off, *val, false);
    return UAM_OK;
}

static uam_status stamp_peek(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    *val = to_stamp(d)->level;
    return UAM_OK;
}

static uam_status stamp_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    stamp *s = to_stamp(d);
    val = low(val, size);
    note(s, off, val, true);
    if (off == TEST_STAMP_LINE) {
        s->level = val & 1;
        uam_signal_set(&s->irq, s->level);
    }
    return UAM_OK;
}

static void stamp_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    stamp *s = to_stamp(uam_device_of(b));
    s->total = 0;
    s->level = false;
    uam_signal_set(&s->irq, 0);
}

static void stamp_save(uam_brick *b, uam_state_writer *w)
{
    const stamp *s = to_stamp(uam_device_of(b));
    uam_state_put_u8(w, s->level);
    uam_state_put_u64(w, s->total);
    const uint64_t n = s->total < TEST_STAMP_LOG ? s->total : TEST_STAMP_LOG;
    for (uint64_t i = 0; i < n; i++) {
        const test_stamp_entry *e = &s->log[i];
        uam_state_put_u64(w, e->time);
        uam_state_put_u64(w, e->value);
        uam_state_put_u32(w, (uint32_t)e->off | (e->write ? 1u << 16 : 0));
    }
}

static void stamp_restore(uam_brick *b, uam_state_reader *r)
{
    stamp *s = to_stamp(uam_device_of(b));
    s->level = uam_state_get_u8(r) & 1;
    s->total = uam_state_get_u64(r);
    const uint64_t n = s->total < TEST_STAMP_LOG ? s->total : TEST_STAMP_LOG;
    for (uint64_t i = 0; i < n && uam_state_ok(r); i++) {
        test_stamp_entry *e = &s->log[i];
        e->time = uam_state_get_u64(r);
        e->value = uam_state_get_u64(r);
        const uint32_t k = uam_state_get_u32(r);
        e->off = (uint16_t)k;
        e->write = (k >> 16) & 1;
    }
    uam_signal_set(&s->irq, s->level);
}

static const uam_device_ops stamp_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,stamp", .reset = stamp_reset,
               .save = stamp_save, .restore = stamp_restore },
    .impl_min = 1, .impl_max = 8,
    .read = stamp_read, .peek = stamp_peek, .write = stamp_write,
};

uam_device *test_stamp_create(uam_machine *m, const char *name)
{
    stamp *s = uam_device_new(m, name, sizeof(stamp), &stamp_ops);
    if (!s)
        return NULL;
    uam_signal_init(&s->irq);
    uam_line_out(&s->dev.brick, "irq", &s->irq);
    return &s->dev;
}

const test_stamp_entry *test_stamp_log(const uam_device *dev, size_t *n, uint64_t *total)
{
    const stamp *s = to_stamp(dev);
    if (n)
        *n = s->total < TEST_STAMP_LOG ? (size_t)s->total : TEST_STAMP_LOG;
    if (total)
        *total = s->total;
    return s->log;
}

void test_stamp_clear(uam_device *dev)
{
    to_stamp(dev)->total = 0;
}
