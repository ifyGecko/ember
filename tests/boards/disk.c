/*
 * disk.c - A device that keeps sectors, over the media base (disk.h).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/blockdev.h"
#include "uam/clock.h"
#include "uam/device.h"
#include "uam/name.h"
#include "uam/state.h"
#include "uam/wire.h"

#include "disk.h"

#define MAX_WAITING 8u

typedef struct disk {
    uam_device dev;
    uam_media  a;
    uam_signal irq;
    bool       direct, straight;   /* test_disk_direct */
    uint8_t   *own;                /* ... and its buffer */
    uint32_t   sector, count, status, ctrl, delay, changes;
    uint32_t   result[TEST_DISK_WINDOW];
    uint8_t    window[TEST_DISK_WINDOW * TEST_DISK_SECTOR];
} disk;

static disk *disk_of(uam_device *d) { return UAM_CONTAINER_OF(d, disk, dev); }

static void disk_irq(disk *d) { uam_signal_set(&d->irq, (d->ctrl & 1) && (d->status & 3)); }

static void ended(disk *d, uint32_t w, uam_status st)
{
    d->result[w] = st == UAM_OK ? 1 : st == UAM_ERR_FAULT ? 2 : 3;
    d->status |= TEST_DISK_DONE;
    disk_irq(d);
}

static void disk_done(void *ctx, uint32_t tag, uam_status st, const uint8_t *data, uint32_t len)
{
    disk *d = ctx;
    if (len)
        memcpy(d->window + tag * TEST_DISK_SECTOR, data, len);
    ended(d, tag, st);
}

static void disk_changed(void *ctx, uam_blockdev *now)
{
    (void)now;
    disk *d = ctx;
    d->changes++;
    d->status |= TEST_DISK_CHANGED;
    disk_irq(d);
}

static void command(disk *d, uint32_t v)
{
    const uint32_t op = v & 3, w = v >> 4 & 3;
    uint8_t *at = d->window + w * TEST_DISK_SECTOR;
    if (op == TEST_DISK_CANCEL)
        uam_media_cancel(&d->a);
    if (op != TEST_DISK_READ && op != TEST_DISK_WRITE)
        return;
    d->result[w] = 0;
    uam_status st;
    if (d->count > TEST_DISK_WINDOW - w || uam_media_waiting(&d->a) == MAX_WAITING) {
        st = UAM_ERR_INVALID;
    } else if (d->direct) {   /* (what a controller without the base does) */
        uam_blockdev *bd = uam_media_now(&d->a);
        uint8_t *to = d->straight ? at : d->own;
        st = !bd ? UAM_ERR_FAULT
             : !d->count || d->sector > bd->sectors || d->count > bd->sectors - d->sector
             ? UAM_ERR_INVALID
             : op == TEST_DISK_READ ? uam_blockdev_read(bd, d->sector, to, d->count)
                                    : uam_blockdev_write(bd, d->sector, at, d->count);
        if (st == UAM_OK && op == TEST_DISK_READ && !d->straight)
            memcpy(at, to, d->count * TEST_DISK_SECTOR);
        ended(d, w, st);
        return;
    } else {
        st = op == TEST_DISK_READ ? uam_media_read(&d->a, w, d->sector, d->count)
                                  : uam_media_write(&d->a, w, d->sector, at, d->count);
    }
    if (st != UAM_OK)
        ended(d, w, st);
}

static uint32_t medium_in(const disk *d)
{
    const uam_blockdev *now = uam_media_now(&d->a);
    for (unsigned k = 0; now && k < uam_media_count(&d->a); k++)
        if (uam_media_at(&d->a, k) == now)
            return k + 1;
    return 0;
}

static uam_status disk_read(uam_device *dev, uint64_t off, unsigned size, uint64_t *val)
{
    const disk *d = disk_of(dev);
    const uam_blockdev *now = uam_media_now(&d->a);
    *val = 0;
    if (off >= TEST_DISK_DATA) {
        for (unsigned i = 0; i < size; i++)
            *val |= (uint64_t)d->window[off - TEST_DISK_DATA + i] << (8 * i);
        return UAM_OK;
    }
    if (off >= TEST_DISK_RESULT && off < TEST_DISK_RESULT + 4 * TEST_DISK_WINDOW) {
        *val = d->result[(off - TEST_DISK_RESULT) / 4];
        return UAM_OK;
    }
    switch (off) {
    case TEST_DISK_SECTOR_NO: *val = d->sector; break;
    case TEST_DISK_COUNT:     *val = d->count; break;
    case TEST_DISK_STATUS:
        *val = d->status | (now ? TEST_DISK_IN : 0) | uam_media_waiting(&d->a) << 8;
        break;
    case TEST_DISK_CTRL:      *val = d->ctrl; break;
    case TEST_DISK_MEDIUM:    *val = medium_in(d); break;
    case TEST_DISK_DELAY:     *val = d->delay; break;
    case TEST_DISK_CHANGES:   *val = d->changes; break;
    case TEST_DISK_SECTORS:   *val = now ? now->sectors : 0; break;
    default: break;
    }
    return UAM_OK;
}

static uam_status disk_write(uam_device *dev, uint64_t off, unsigned size, uint64_t val)
{
    disk *d = disk_of(dev);
    const uint32_t v = (uint32_t)val;
    if (off >= TEST_DISK_DATA) {
        for (unsigned i = 0; i < size; i++)
            d->window[off - TEST_DISK_DATA + i] = (uint8_t)(val >> (8 * i));
        return UAM_OK;
    }
    switch (off) {
    case TEST_DISK_SECTOR_NO: d->sector = v; break;
    case TEST_DISK_COUNT:     d->count = v; break;
    case TEST_DISK_CMD:       command(d, v); break;
    case TEST_DISK_STATUS:    d->status &= ~(v & 3); disk_irq(d); break;
    case TEST_DISK_CTRL:      d->ctrl = v & 1; disk_irq(d); break;
    case TEST_DISK_MEDIUM:
        if (v <= uam_media_count(&d->a))
            uam_media_request(&d->a, v ? uam_media_at(&d->a, v - 1) : NULL,
                              uam_clock_now(uam_machine_clock(dev->brick.machine)) + d->delay);
        break;
    case TEST_DISK_DELAY:     d->delay = v; break;
    default: break;
    }
    return UAM_OK;
}

static void disk_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    disk *d = disk_of(uam_device_of(b));
    uam_media_cancel(&d->a);
    d->sector = d->status = d->ctrl = d->delay = d->changes = 0;
    d->count = 1;
    memset(d->result, 0, sizeof(d->result));
    memset(d->window, 0, sizeof(d->window));
    uam_signal_set(&d->irq, 0);
}

static void disk_destroy(uam_brick *b) { free(disk_of(uam_device_of(b))->own); }

static void disk_detach(uam_brick *b) { uam_media_cancel(&disk_of(uam_device_of(b))->a); }

static void disk_save(uam_brick *b, uam_state_writer *w)
{
    disk *d = disk_of(uam_device_of(b));
    const uint32_t v[] = { d->sector, d->count, d->status, d->ctrl, d->delay, d->changes };
    uam_state_put_signal(w, &d->irq);
    for (unsigned i = 0; i < UAM_ARRAY_LEN(v); i++)
        uam_state_put_u32(w, v[i]);
    for (unsigned i = 0; i < TEST_DISK_WINDOW; i++)
        uam_state_put_u32(w, d->result[i]);
    uam_state_put_bytes(w, d->window, sizeof(d->window));
    uam_media_save(&d->a, w);
}

static void disk_restore(uam_brick *b, uam_state_reader *r)
{
    disk *d = disk_of(uam_device_of(b));
    uint32_t *const v[] = { &d->sector, &d->count, &d->status, &d->ctrl, &d->delay, &d->changes };
    uam_state_get_signal(r, &d->irq);
    for (unsigned i = 0; i < UAM_ARRAY_LEN(v); i++)
        *v[i] = uam_state_get_u32(r);
    for (unsigned i = 0; i < TEST_DISK_WINDOW; i++)
        d->result[i] = uam_state_get_u32(r);
    uam_state_get_bytes(r, d->window, sizeof(d->window));
    uam_media_restore(&d->a, r);
}

static const uam_device_ops disk_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,disk", .reset = disk_reset,
               .save = disk_save, .restore = disk_restore, .detach = disk_detach,
               .destroy = disk_destroy },
    .read = disk_read, .write = disk_write,
};

uam_device *test_disk_create(uam_machine *m, const char *name, uint64_t per_request,
                             uint64_t per_sector)
{
    disk *d = uam_device_new(m, name, sizeof(*d), &disk_ops);
    if (!d)
        return NULL;
    d->count = 1;
    uam_line_out(&d->dev.brick, "irq", &d->irq);
    uam_media_init(&d->a, &d->dev, "a", TEST_DISK_SECTOR, disk_done, disk_changed, d);
    uam_media_set_latency(&d->a, per_request, per_sector);
    return &d->dev;
}

uam_media *test_disk_drive(uam_device *dev) { return &disk_of(dev)->a; }

void test_disk_direct(uam_device *dev, bool straight)
{
    disk *d = disk_of(dev);
    d->straight = straight;
    d->own = straight ? NULL : malloc(sizeof(d->window));
    d->direct = straight || d->own;
}

uam_device *test_disk_add(uam_machine *m, const char *prefix)
{
    uam_device *dev = test_disk_create(m, "disk0", 300, 40);
    static const struct { const char *name; uint64_t sectors; } media[] = {
        { "red", 64 }, { "blue", 40 },
    };
    for (unsigned k = 0; dev && k < UAM_ARRAY_LEN(media); k++) {
        char name[UAM_NAME_MAX];
        snprintf(name, sizeof(name), "%s%s", prefix, media[k].name);
        uam_blockdev *bd = uam_blockdev_create_memory(uam_machine_world(m), name,
                                                      media[k].sectors, TEST_DISK_SECTOR);
        if (!bd || uam_media_declare(test_disk_drive(dev), bd, !k) != UAM_OK)
            return NULL;
    }
    return dev;
}
