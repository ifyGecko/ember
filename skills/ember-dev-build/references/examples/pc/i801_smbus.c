/*
 * i801_smbus.c - Intel SMBus host controller with SPD EEPROMs (i801_smbus.h).
 *
 * Semantics as the firmware's SMBus library uses them (edk2 SmbusLib/PchSmbusLib,
 * coreboot southbridge/intel/common/smbus.c): clear HST_STS, write XMIT_SLVA, HST_CMD (and
 * HST_D0 for a write), then HST_CNT = START | command; poll HST_STS until INTR (done) or an
 * error bit; read HST_D0/HST_D1. An address with nothing on it answers DEV_ERR, which is
 * how firmware finds empty DIMM slots. The block, process-call and I2C-read commands are
 * not modelled (FAILED).
 * Local emulation model; not part of ember.
 */
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "uam/regs.h"

#include "i801_smbus.h"

enum { HST_STS = 0, HST_CNT = 2, HST_CMD = 3, XMIT_SLVA = 4, HST_D0 = 5, HST_D1 = 6, BLOCK_DB = 7 };
#define ST_BUSY      0x01u
#define ST_INTR      0x02u
#define ST_DEV_ERR   0x04u
#define ST_FAILED    0x10u
#define ST_INUSE     0x40u
#define ST_W1C       0xBEu      /* INTR..BYTE_DONE; INUSE is cleared by a 1 as well */
#define CNT_INTREN   0x01u
#define CNT_START    0x40u
enum { CMD_QUICK = 0, CMD_BYTE = 1, CMD_BYTE_DATA = 2, CMD_WORD_DATA = 3 };
#define HOSTC        0x40       /* PCI config: HST_EN bit 0 */
#define SPD_FIRST    0x50u
#define SPD_N        8u
#define SPD_MAX      512u

typedef struct i801 {
    uam_device   dev;           /* owns everything */
    uam_reg_device io;          /* BAR4: a register table over the state below */
    uam_pci_func fn;
    /* configuration: the EEPROMs (read-only to the guest) */
    uint8_t     *spd[SPD_N];
    size_t       spd_len[SPD_N];
    /* guest-visible state (saved) */
    uint8_t      regs[I801_SMBUS_IO_SIZE];
    uint8_t      page;          /* DDR4 SPD page (0/1), shared by every EEPROM */
    uint8_t      ptr[SPD_N];    /* each EEPROM's current address (byte read, no command) */
} i801;

static i801 *from_dev(uam_device *d) { return UAM_CONTAINER_OF(d, i801, dev); }
static i801 *of_io(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, i801, io); }

static void update_intx(i801 *s)
{
    uam_pci_set_intx(&s->fn, (s->regs[HST_CNT] & CNT_INTREN) && (s->regs[HST_STS] & ST_INTR));
}

/* Run the command in HST_CNT; the transaction completes at once. */
static void transact(i801 *s)
{
    uint8_t cnt = s->regs[HST_CNT], slva = s->regs[XMIT_SLVA];
    unsigned cmd = (cnt >> 2) & 7, addr = slva >> 1;
    bool rd = slva & 1;
    uint8_t st = 0;
    if (!(s->fn.cfg[HOSTC] & 1)) {
        st = ST_FAILED;
    } else if ((addr == 0x36 || addr == 0x37) && !rd) {     /* DDR4 SPD page select */
        s->page = (uint8_t)(addr - 0x36);
        st = ST_INTR;
    } else if (addr < SPD_FIRST || addr >= SPD_FIRST + SPD_N || !s->spd[addr - SPD_FIRST]) {
        st = ST_DEV_ERR;                                     /* nobody acknowledged */
    } else {
        unsigned n = addr - SPD_FIRST;
        const uint8_t *mem = s->spd[n];
        size_t len = s->spd_len[n];
        unsigned base = s->page * 256u;
        st = ST_INTR;
        switch (cmd) {
        case CMD_QUICK:
            break;
        case CMD_BYTE:                                       /* read at the current address */
            if (rd) {
                unsigned a = base + s->ptr[n];
                s->regs[HST_D0] = a < len ? mem[a] : 0xFF;
                s->ptr[n]++;
            } else {
                s->ptr[n] = s->regs[HST_CMD];
            }
            break;
        case CMD_BYTE_DATA:
        case CMD_WORD_DATA: {
            unsigned a = base + s->regs[HST_CMD];
            if (rd) {
                s->regs[HST_D0] = a < len ? mem[a] : 0xFF;
                if (cmd == CMD_WORD_DATA)
                    s->regs[HST_D1] = a + 1 < len ? mem[a + 1] : 0xFF;
                s->ptr[n] = (uint8_t)(s->regs[HST_CMD] + (cmd == CMD_WORD_DATA ? 2 : 1));
            }                                                /* SPD writes: ignored */
            break;
        }
        default:
            st = ST_FAILED;
            uam_log(UAM_LOG_WARN, "i801-smbus", "%s: SMBus command %u not modelled",
                    s->dev.brick.name, cmd);
        }
    }
    s->regs[HST_CNT] &= (uint8_t)~CNT_START;
    s->regs[HST_STS] = (uint8_t)((s->regs[HST_STS] & ST_INUSE) | st);
    update_intx(s);
}

/* ---- BAR4: the registers, a table over regs[] -------------------------------------- */

/* HST_STS read: the value, then the INUSE semaphore is taken (a side effect: the entry
 * gives a `peek` for debuggers, which takes nothing). */
static uam_status sts_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    i801 *s = of_io(rd);
    *val = s->regs[HST_STS];
    s->regs[HST_STS] |= ST_INUSE;
    return UAM_OK;
}

static uam_status sts_peek(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = of_io(rd)->regs[HST_STS];
    return UAM_OK;
}

/* HST_STS write: the library cleared the written w1c bits; the interrupt follows. */
static uam_status sts_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                            uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    update_intx(of_io(rd));
    return UAM_OK;
}

/* HST_CNT write: stored; START runs the command. */
static uam_status cnt_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                            uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old;
    if (val & mask & CNT_START)
        transact(of_io(rd));
    return UAM_OK;
}

/* The other bytes of the BAR (the block, I2C and auxiliary registers, not modelled):
 * plain storage. UAM_REGS_OTHER sends them here, `i` being the offset. */
static uam_status other_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r;
    *val = of_io(rd)->regs[i];
    return UAM_OK;
}

static uam_status other_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                              uint64_t val, uint64_t mask)
{
    (void)r; (void)old;
    i801 *s = of_io(rd);
    s->regs[i] = (uint8_t)((s->regs[i] & ~mask) | (val & mask));
    return UAM_OK;
}

static const uam_field sts_fields[] = {
    { "HOST_BUSY", 0, 1 }, { "INTR", 1, 1 }, { "DEV_ERR", 2, 1 }, { "BUS_ERR", 3, 1 },
    { "FAILED", 4, 1 }, { "SMBALERT_STS", 5, 1 }, { "INUSE_STS", 6, 1 }, { "BYTE_DONE_STS", 7, 1 },
};
static const uam_field cnt_fields[] = {
    { "INTREN", 0, 1 }, { "KILL", 1, 1 }, { "SMB_CMD", 2, 3 }, { "LAST_BYTE", 5, 1 },
    { "START", 6, 1 }, { "PEC_EN", 7, 1 },
};

static const uam_reg io_regs[] = {
    { .name = "HST_STS", .off = HST_STS, .width = 1, .store = UAM_REG_INT,
      .at = offsetof(i801, regs) + HST_STS, .swidth = 1, .w1c = ST_W1C | ST_INUSE,
      .read = sts_read, .peek = sts_peek, .write = sts_write,
      .fields = sts_fields, .nfields = 8 },
    { .name = "HST_CNT", .off = HST_CNT, .width = 1, .store = UAM_REG_INT,
      .at = offsetof(i801, regs) + HST_CNT, .swidth = 1, .wmask = 0xFF, .write = cnt_write,
      .fields = cnt_fields, .nfields = 6 },
    { .name = "HST_CMD", .off = HST_CMD, .width = 1, .store = UAM_REG_INT,
      .at = offsetof(i801, regs) + HST_CMD, .swidth = 1, .wmask = 0xFF },
    { .name = "XMIT_SLVA", .off = XMIT_SLVA, .width = 1, .store = UAM_REG_INT,
      .at = offsetof(i801, regs) + XMIT_SLVA, .swidth = 1, .wmask = 0xFF },
    { .name = "HST_D0", .off = HST_D0, .width = 1, .store = UAM_REG_INT,
      .at = offsetof(i801, regs) + HST_D0, .swidth = 1, .wmask = 0xFF },
    { .name = "HST_D1", .off = HST_D1, .width = 1, .store = UAM_REG_INT,
      .at = offsetof(i801, regs) + HST_D1, .swidth = 1, .wmask = 0xFF },
    { .name = "HOST_BLOCK_DB", .off = BLOCK_DB, .width = 1, .store = UAM_REG_INT,
      .at = offsetof(i801, regs) + BLOCK_DB, .swidth = 1, .wmask = 0xFF },
};

/* A stateless view: storage counts from the i801 (its `base`), and the i801 itself
 * resets and saves regs[] with the rest of its state. */
static const uam_reg_table io_table = {
    .name = "i801-smbus", .regs = io_regs, .nregs = UAM_ARRAY_LEN(io_regs),
    .unlisted = UAM_REGS_OTHER, .other_read = other_read, .other_write = other_write,
};

static void smb_reset(uam_brick *brick, uam_reset_kind kind)
{
    uam_device *d = uam_device_of(brick);
    (void)kind;
    i801 *s = from_dev(d);
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->ptr, 0, sizeof(s->ptr));
    s->page = 0;
}

static void smb_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    i801 *s = from_dev(d);
    uam_reg_device_fini(&s->io);
    for (unsigned i = 0; i < SPD_N; i++)
        free(s->spd[i]);
}

static void smb_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    i801 *s = from_dev(d);
    uam_state_put_bytes(w, s->regs, sizeof(s->regs));
    uam_state_put_u8(w, s->page);
    uam_state_put_bytes(w, s->ptr, sizeof(s->ptr));
}

static void smb_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    i801 *s = from_dev(d);
    uam_state_get_bytes(r, s->regs, sizeof(s->regs));
    s->page = uam_state_get_u8(r) & 1;
    uam_state_get_bytes(r, s->ptr, sizeof(s->ptr));
}

static const uam_device_ops smb_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "intel,i801-smbus", .reset = smb_reset,
               .save = smb_save, .restore = smb_restore, .destroy = smb_destroy },
};
static const uam_device_ops io_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "intel,i801-smbus-io",
               .flags = UAM_BRICK_STATELESS,                   /* reset and saved by its owner */
               .describe = uam_regs_describe },
    .impl_min = 1, .impl_max = 1,
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *i801_smbus_create(uam_machine *m, const char *name, uint16_t vendor, uint16_t device)
{
    i801 *s = uam_device_new(m, name, sizeof(*s), &smb_ops);
    if (!s)
        return NULL;
    name = uam_brick_name(&s->dev.brick);
    if (uam_reg_device_init(&s->io, &io_ops, name, &io_table, s) != UAM_OK)
        return NULL;   /* the table was refused (logged); s stays in m, unmapped */
    uam_pci_func *f = &s->fn;
    uam_pci_func_init(f, name, vendor, device, 0x0C050000, NULL, s);
    uam_pci_func_bar(f, 4, I801_SMBUS_IO_SIZE, UAM_PCI_BAR_IO, &s->io.dev);
    f->cfg[UAM_PCI_INT_PIN] = 2;               /* INTB */
    f->wmask[HOSTC] = 0x1F;
    return &s->dev;
}

uam_pci_func *i801_smbus_func(uam_device *d) { return &from_dev(d)->fn; }

uam_status i801_smbus_add_spd(uam_device *d, uint8_t addr, const uint8_t *data, size_t len)
{
    i801 *s = from_dev(d);
    if (addr < SPD_FIRST || addr >= SPD_FIRST + SPD_N || !len || len > SPD_MAX)
        return UAM_ERR_INVALID;
    unsigned n = addr - SPD_FIRST;
    uint8_t *copy = malloc(len);
    if (!copy)
        return UAM_ERR_NOMEM;
    memcpy(copy, data, len);
    free(s->spd[n]);
    s->spd[n] = copy;
    s->spd_len[n] = len;
    return UAM_OK;
}
