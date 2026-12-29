/*
 * cfi_flash.c - Intel/Sharp command-set NOR flash as a ROM device
 * (uam/dev/cfi_flash.h).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/dev/cfi_flash.h"
#include "uam/world.h"

enum { MODE_ARRAY, MODE_STATUS, MODE_ID, MODE_QUERY };
enum { PEND_NONE, PEND_PROGRAM, PEND_ERASE, PEND_LOCK };
enum { READ_SECTORS = 4096 };   /* of a store, in one call */
enum { SR_READY = 0x80, SR_ERASE_ERR = 0x20, SR_PROG_ERR = 0x10, SR_PROTECT = 0x02 };

typedef struct flash {
    uam_device  dev;
    uam_space  *space;
    uam_region *region;
    uint64_t    size, block;
    uint8_t     mode, pending, status;
    bool        protect;
    uint8_t     query[0x40];
    uam_cfi_flash_port_gate_ref gate;   /* port "write-gate" */
    uam_blockdev *store;     /* the image's (uam_cfi_flash_set_store), or NULL */
    uint8_t    *image;       /* what it held, until sealing puts it in the array */
    uint8_t     manuf, devid; /* read-identifier codes (board-supplied) */
} flash;

const uam_port_type uam_cfi_flash_port_gate = { .name = "cfi-gate" };

static flash *from_dev(uam_device *d) { return UAM_CONTAINER_OF(d, flash, dev); }

static void set_mode(flash *f, uint8_t mode)
{
    f->mode = mode;
    uam_space_romd_set_mode(f->space, f->region, mode == MODE_ARRAY);
}

static uint8_t read_byte(flash *f, uint64_t off)
{
    uint8_t *mem = uam_space_romd_backing(f->region);
    switch (f->mode) {
    case MODE_STATUS: return f->status;
    case MODE_ID:
        switch (off & 3) {
        case 0: return f->manuf;
        case 1: return f->devid;
        default: return 0;     /* block unlocked */
        }
    case MODE_QUERY: {
        uint64_t q = off & (f->block - 1);
        return q < sizeof(f->query) ? f->query[q] : 0;
    }
    default: return mem[off];
    }
}

static uam_status flash_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    flash *f = from_dev(d);
    uint64_t v = 0;
    for (unsigned i = 0; i < size && off + i < f->size; i++)
        v |= (uint64_t)read_byte(f, off + i) << (8 * i);
    *val = v;
    return UAM_OK;
}

static bool may_write(flash *f, uint64_t off)
{
    return !f->protect && (!uam_port_joined(&f->gate.ref) || uam_cfi_flash_call_gate(&f->gate, off));
}

/* The sectors that hold [off, off+len) of the array, to a store that writes through. Any other
 * takes nothing: the array is the machine's memory, which a snapshot holds. */
static void write_through(flash *f, uint64_t off, uint64_t len)
{
    uam_blockdev *bd = f->store;
    if (!bd || bd->backend.mode != UAM_STORE_PERSISTENT)
        return;
    const uint64_t first = off / bd->sector_size, last = (off + len - 1) / bd->sector_size;
    const uint8_t *mem = uam_space_romd_backing(f->region) + first * bd->sector_size;
    if (uam_blockdev_write(bd, first, mem, (uint32_t)(last - first + 1)) != UAM_OK)
        uam_log(UAM_LOG_WARN, "cfi-flash", "%s: write-through failed", f->dev.brick.name);
}

static void program(flash *f, uint64_t off, uint8_t v)
{
    if (!may_write(f, off)) {
        f->status |= SR_PROG_ERR | SR_PROTECT;
        return;
    }
    uint8_t *mem = uam_space_romd_backing(f->region);
    mem[off] &= v;   /* NOR programming only clears bits */
    uam_space_romd_dirty(f->space, f->region, off, 1);
    write_through(f, off, 1);
}

static void erase(flash *f, uint64_t off)
{
    if (!may_write(f, off)) {
        f->status |= SR_ERASE_ERR | SR_PROTECT;
        return;
    }
    uint64_t base = off & ~(f->block - 1);
    memset(uam_space_romd_backing(f->region) + base, 0xFF, f->block);
    uam_space_romd_dirty(f->space, f->region, base, f->block);
    write_through(f, base, f->block);
}

static void write_byte(flash *f, uint64_t off, uint8_t v)
{
    uint8_t p = f->pending;
    f->pending = PEND_NONE;
    switch (p) {
    case PEND_PROGRAM:
        program(f, off, v);
        set_mode(f, MODE_STATUS);
        return;
    case PEND_ERASE:
        if (v == 0xD0)
            erase(f, off);
        else
            f->status |= SR_ERASE_ERR | SR_PROG_ERR;   /* command sequence error */
        set_mode(f, MODE_STATUS);
        return;
    case PEND_LOCK:
        set_mode(f, MODE_STATUS);
        return;
    default:
        break;
    }
    switch (v) {
    case 0xFF: set_mode(f, MODE_ARRAY); break;
    case 0x70: set_mode(f, MODE_STATUS); break;
    case 0x50: f->status = SR_READY; break;
    case 0x90: set_mode(f, MODE_ID); break;
    case 0x98: set_mode(f, MODE_QUERY); break;
    case 0x40: case 0x10: f->pending = PEND_PROGRAM; set_mode(f, MODE_STATUS); break;
    case 0x20: f->pending = PEND_ERASE; set_mode(f, MODE_STATUS); break;
    case 0x60: f->pending = PEND_LOCK; set_mode(f, MODE_STATUS); break;
    default:   break;   /* unknown commands are ignored */
    }
}

static uam_status flash_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    flash *f = from_dev(d);
    for (unsigned i = 0; i < size && off + i < f->size; i++)
        write_byte(f, off + i, (uint8_t)(v >> (8 * i)));
    return UAM_OK;
}

static void flash_reset(uam_brick *brick, uam_reset_kind kind)
{
    uam_device *d = uam_device_of(brick);
    (void)kind;
    flash *f = from_dev(d);
    f->pending = PEND_NONE;
    f->status = SR_READY;
    set_mode(f, MODE_ARRAY);
}

static uint64_t store_size(const uam_blockdev *bd) { return bd->sectors * bd->sector_size; }

/* The array's region is there from sealing on (uam_space_map_romd). */
static void flash_seal(uam_brick *brick)
{
    flash *f = from_dev(uam_device_of(brick));
    f->region = uam_space_region(f->space, uam_brick_name(brick));
    if (f->image) {
        memcpy(uam_space_romd_backing(f->region), f->image, store_size(f->store));
        uam_space_romd_dirty(f->space, f->region, 0, store_size(f->store));
        free(f->image);
        f->image = NULL;
    }
}

static void flash_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    flash *f = from_dev(d);
    if (f->store)
        uam_backend_take(&f->store->backend, NULL);   /* the world closes it later */
    free(f->image);
}

/* The array itself is RAM-like backing store: the bus's snapshot code saves it. */
static void flash_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    flash *f = from_dev(d);
    uam_state_put_u8(w, f->mode);
    uam_state_put_u8(w, f->pending);
    uam_state_put_u8(w, f->status);
    uam_state_put_bool(w, f->protect);
}

static void flash_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    flash *f = from_dev(d);
    uint8_t mode = uam_state_get_u8(r);
    f->pending = uam_state_get_u8(r);
    f->status = uam_state_get_u8(r);
    f->protect = uam_state_get_bool(r);
    set_mode(f, mode);
}

static const uam_device_ops flash_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "cfi-flash", .seal = flash_seal,
               .reset = flash_reset,
               .save = flash_save, .restore = flash_restore, .destroy = flash_destroy },
    .read = flash_read, .write = flash_write,
};

static void build_query(flash *f)
{
    uint8_t *q = f->query;
    unsigned log2size = 0, nblocks = (unsigned)(f->size / f->block) - 1;
    while ((1ull << log2size) < f->size)
        log2size++;
    q[0x10] = 'Q'; q[0x11] = 'R'; q[0x12] = 'Y';
    q[0x13] = 0x01;                          /* Intel/Sharp extended command set */
    q[0x1B] = 0x27; q[0x1C] = 0x36;          /* Vcc 2.7-3.6 V */
    q[0x1F] = 4; q[0x21] = 10;               /* typical program 16 us, block erase 1 s */
    q[0x23] = 4; q[0x25] = 4;
    q[0x27] = (uint8_t)log2size;
    q[0x28] = 0x00;                          /* x8 interface */
    q[0x2C] = 1;                             /* one erase-block region */
    q[0x2D] = (uint8_t)nblocks; q[0x2E] = (uint8_t)(nblocks >> 8);
    q[0x2F] = (uint8_t)(f->block >> 8); q[0x30] = (uint8_t)(f->block >> 16);
}

uam_device *uam_cfi_flash_create(uam_machine *m, const char *name, uam_space *space,
                                 uint64_t base, uint64_t size, uint64_t block_size,
                                 const void *data, size_t len)
{
    if (!size || !block_size || (block_size & (block_size - 1)) || size % block_size) {
        uam_log(UAM_LOG_ERROR, "cfi-flash", "%s: size 0x%llx in blocks of 0x%llx (a power of two "
                "dividing it)", name ? name : "", (unsigned long long)size,
                (unsigned long long)block_size);
        return NULL;
    }
    flash *f = uam_device_new(m, name, sizeof(*f), &flash_ops);
    if (!f)
        return NULL;
    f->space = space;
    f->size = size;
    f->block = block_size;
    f->status = SR_READY;
    uam_cfi_flash_need_gate(&f->dev.brick, "write-gate", &f->gate, 0);
    build_query(f);
    /* Placed already: a flash that cannot be mapped stays in the machine, unmapped. The
     * array starts erased, with `data` over its first bytes. */
    uint8_t *mem = malloc(size);
    if (!mem) {
        uam_log(UAM_LOG_ERROR, "cfi-flash", "%s: out of memory", uam_brick_name(&f->dev.brick));
        return NULL;
    }
    memset(mem, 0xFF, size);
    if (data && len)
        memcpy(mem, data, len < size ? len : size);
    uam_status st = uam_space_map_romd(space, &f->dev, base, size, mem, size, NULL);
    free(mem);
    return st == UAM_OK ? &f->dev : NULL;
}

uam_region *uam_cfi_flash_region(uam_device *d) { return from_dev(d)->region; }

void uam_cfi_flash_set_protected(uam_device *d, bool on) { from_dev(d)->protect = on; }

/* Why bd cannot be f's store; NULL: it can. */
static const char *store_refused(const flash *f, const uam_blockdev *bd)
{
    const bool through = bd->backend.mode == UAM_STORE_PERSISTENT;
    if (f->store)
        return "it has a store";
    if (bd->backend.world != uam_machine_world(f->dev.brick.machine))
        return "the store is of another world";
    if (bd->backend.taker)
        return "a device took the store already";
    if (store_size(bd) > f->size)
        return "the image is larger than the flash";
    if (through && bd->cut)
        return "its image is no whole number of sectors, so it cannot be written through";
    if (through && store_size(bd) < f->size)
        return "its image is smaller than the flash, so it cannot be written through";
    return NULL;
}

uam_status uam_cfi_flash_set_store(uam_device *d, uam_blockdev *bd)
{
    flash *f = from_dev(d);
    const char *name = bd ? uam_brick_name(&bd->backend.brick) : "?";
    const bool sealed = uam_world_sealed(uam_machine_world(d->brick.machine));
    const char *why = sealed ? "the world is sealed" : !bd ? "no store" : store_refused(f, bd);
    if (why) {
        uam_log(UAM_LOG_ERROR, "cfi-flash", "%s: the store /%s: %s", uam_brick_name(&d->brick),
                name, why);
        return sealed ? UAM_ERR_SEALED : UAM_ERR_INVALID;
    }
    uint8_t *image = malloc(store_size(bd) ? store_size(bd) : 1);
    uam_status st = image ? UAM_OK : UAM_ERR_NOMEM;
    for (uint64_t at = 0, n; st == UAM_OK && at < bd->sectors; at += n) {
        n = bd->sectors - at < READ_SECTORS ? bd->sectors - at : READ_SECTORS;
        st = uam_blockdev_read(bd, at, image + at * bd->sector_size, (uint32_t)n);
    }
    if (st == UAM_OK && (st = uam_backend_take(&bd->backend, &d->brick)) != UAM_OK)
        uam_backend_take(&bd->backend, NULL);
    if (st != UAM_OK) {
        uam_log(UAM_LOG_ERROR, "cfi-flash", "%s: reading the store /%s: %s",
                uam_brick_name(&d->brick), name, uam_status_str(st));
        free(image);
        return st;
    }
    if (bd->cut)
        uam_log(UAM_LOG_WARN, "cfi-flash", "%s: the store /%s: the last %u bytes of its image are "
                "no whole sector and left out", uam_brick_name(&d->brick), name,
                (unsigned)bd->cut);
    f->store = bd;
    f->image = image;
    return UAM_OK;
}

void uam_cfi_flash_set_ids(uam_device *dev, uint8_t manufacturer, uint8_t device)
{
    flash *f = from_dev(dev);
    f->manuf = manufacturer;
    f->devid = device;
}
