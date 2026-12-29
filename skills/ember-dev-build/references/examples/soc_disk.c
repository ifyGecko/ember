/*
 * soc_disk.c - <SoC> disk controller @ phys 0x........: LBA, ADDR, CMD, STATUS. Driver:
 * diskIo 0x........ writes LBA and ADDR, then CMD, waits for DONE, checks ERROR; diskPoll
 * 0x........ reads CHANGED and SECTORS.
 *
 * On the media base (uam/media.h): which medium is in, how long a request takes, what fails
 * when the medium goes, and all of it in a snapshot are the library's. This file keeps its
 * registers and the way to guest memory. How the store keeps what is written (volatile unless
 * the board asks for more, uam/blockdev.h) is the board's business.
 */
#include <stddef.h>

#include "uam/media.h"
#include "uam/regs.h"
#include "uam/state.h"
#include "uam/wire.h"

#include "soc_disk.h"

enum { CMD_READ = 1, CMD_WRITE = 2 };
#define ST_BUSY     0x1u
#define ST_DONE     0x2u
#define ST_ERROR    0x4u
#define ST_CHANGED  0x8u
#define CTRL_IRQ_EN 0x1u

typedef struct soc_disk {
    uam_reg_device rd;          /* FIRST member: a register-table device is a device */
    uam_media      a;
    uam_space     *space;
    uam_signal     irq;
    uint32_t       lba, addr, status, ctrl;
} soc_disk;

static soc_disk *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, soc_disk, rd); }
static soc_disk *of_brick(uam_brick *b)
{
    return UAM_CONTAINER_OF(uam_device_of(b), soc_disk, rd.dev);
}

static void update(soc_disk *s)
{
    uam_signal_set(&s->irq, (s->ctrl & CTRL_IRQ_EN) && (s->status & (ST_DONE | ST_CHANGED)));
}

static void ended(soc_disk *s, uam_status st)
{
    s->status = (s->status & ~ST_BUSY) | ST_DONE | (st == UAM_OK ? 0 : ST_ERROR);
    update(s);
}

/* The library's callback: a request completed, or failed because the medium was taken out. */
static void disk_done(void *ctx, uint32_t tag, uam_status st, const uint8_t *data, uint32_t len)
{
    soc_disk *s = ctx;
    if (st == UAM_OK && tag == CMD_READ)
        st = uam_space_dma_write(s->space, &s->rd.dev, s->addr, data, len);
    ended(s, st);
}

static void disk_changed(void *ctx, uam_blockdev *now)
{
    soc_disk *s = ctx;
    (void)now;                  /* NULL: empty; SECTORS asks the library */
    s->status |= ST_CHANGED;
    update(s);
}

static uam_status cmd_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                            uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    soc_disk *s = of_rd(rd);
    uint8_t buf[SOC_DISK_SECTOR];
    uam_status st = UAM_ERR_INVALID;
    if (s->status & ST_BUSY)
        return UAM_OK;
    s->status = (s->status & ST_CHANGED) | ST_BUSY;
    if (val == CMD_READ)
        st = uam_media_read(&s->a, CMD_READ, s->lba, 1);
    else if (val == CMD_WRITE
             && (st = uam_space_dma_read(s->space, &rd->dev, s->addr, buf, sizeof(buf))) == UAM_OK)
        st = uam_media_write(&s->a, CMD_WRITE, s->lba, buf, 1);
    if (st != UAM_OK)
        ended(s, st);           /* refused: disk_done is not called for it */
    return UAM_OK;
}

static uam_status sectors_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    const uam_blockdev *bd = uam_media_now(&of_rd(rd)->a);
    *val = bd ? bd->sectors : 0;
    return UAM_OK;
}

static uam_status line_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    update(of_rd(rd));
    return UAM_OK;
}

static const uam_field status_fields[] = {
    { "BUSY", 0, 1 }, { "DONE", 1, 1 }, { "ERROR", 2, 1 }, { "CHANGED", 3, 1 },
};

static const uam_reg disk_regs[] = {
    { .name = "LBA", .off = 0x0, .width = 4, UAM_REG_AT(soc_disk, lba), .wmask = 0xFFFFFFFFu },
    { .name = "ADDR", .off = 0x4, .width = 4, UAM_REG_AT(soc_disk, addr), .wmask = 0xFFFFFFFFu },
    { .name = "CMD", .off = 0x8, .width = 4, .write = cmd_write },
    { .name = "STATUS", .off = 0xc, .width = 4, UAM_REG_AT(soc_disk, status),
      .w1c = ST_DONE | ST_ERROR | ST_CHANGED, .write = line_write, .fields = status_fields,
      .nfields = 4 },
    { .name = "SECTORS", .off = 0x10, .width = 4, .flags = UAM_REG_PURE, .read = sectors_read },
    { .name = "CTRL", .off = 0x14, .width = 4, UAM_REG_AT(soc_disk, ctrl), .wmask = CTRL_IRQ_EN,
      .write = line_write },
};

/* A reset drops what is under way; what is in the drive stays. */
static void disk_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    uam_media_cancel(&of_rd(rd)->a);
    update(of_rd(rd));
}

static const uam_reg_table disk_table = {
    .name = "soc-disk", .regs = disk_regs, .nregs = 6, .reset = disk_reset_hook,
};

static void disk_save(uam_brick *b, uam_state_writer *w)
{
    soc_disk *s = of_brick(b);
    uam_state_put_u32(w, s->lba);
    uam_state_put_u32(w, s->addr);
    uam_state_put_u32(w, s->status);
    uam_state_put_u32(w, s->ctrl);
    uam_state_put_signal(w, &s->irq);
    uam_media_save(&s->a, w);   /* last: what is in, what was written, what is under way */
}

static void disk_restore(uam_brick *b, uam_state_reader *r)
{
    soc_disk *s = of_brick(b);
    s->lba = uam_state_get_u32(r);
    s->addr = uam_state_get_u32(r);
    s->status = uam_state_get_u32(r);
    s->ctrl = uam_state_get_u32(r);
    uam_state_get_signal(r, &s->irq);
    uam_media_restore(&s->a, r);
}

static const uam_device_ops soc_disk_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "soc-disk", .reset = uam_regs_reset,
               .save = disk_save, .restore = disk_restore, .describe = uam_regs_describe },
    .endian = UAM_ACC_BE, .impl_min = 4, .impl_max = 4,
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *soc_disk_create(uam_machine *m, const char *name, uam_space *space,
                            uint64_t sector_ticks)
{
    soc_disk *s = uam_reg_device_new(m, name, sizeof(*s), &soc_disk_ops, &disk_table);
    if (!s)
        return NULL;
    s->space = space;
    uam_line_out(&s->rd.dev.brick, "irq", &s->irq);
    uam_media_init(&s->a, &s->rd.dev, "a", SOC_DISK_SECTOR, disk_done, disk_changed, s);
    uam_media_set_latency(&s->a, 0, sector_ticks);
    return &s->rd.dev;
}

uam_status soc_disk_add_medium(uam_device *dev, uam_blockdev *bd, bool initial)
{
    return uam_media_declare(&UAM_CONTAINER_OF(dev, soc_disk, rd.dev)->a, bd, initial);
}
