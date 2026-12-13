/*
 * i8237.c - The PC's two 8237 DMA controllers and page registers (uam/dev/i8237.h).
 *
 * A controller's sixteen ports are a table (uam/regs.h), its storage counted from the
 * controller's state: controller 1 is the device, controller 2 a view of the same table on
 * even ports (slot shift 1), the page registers a view of their own. Reset, peek, the
 * register listing and the names tools show come from the tables. Every access is served
 * by the device's own ops in front of them: a driver programs the address and count
 * through the flip-flop, the mode, the mask and the page for every transfer and polls the
 * status for its end.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/dev/i8237.h"
#include "uam/regs.h"

typedef struct dma_ctl {
    uint16_t base_addr[4], cur_addr[4], base_count[4], cur_count[4];
    uint8_t  mode[4];
    uint8_t  command, status, request, mask, temp;
    bool     flip;           /* byte pointer: the next access is the high byte */
} dma_ctl;

typedef struct i8237 i8237;

typedef struct dma_chan {   /* a channel's port: the controller and the channel number */
    i8237   *k;
    unsigned n;
} dma_chan;

struct i8237 {
    uam_reg_device rd;       /* controller 1; first: a table device is a device */
    uam_reg_device dev2;     /* controller 2 (stateless view) */
    uam_reg_device page_view;  /* page registers (stateless view) */
    uam_space *space;
    dma_ctl    c[2];
    uint8_t    page[15];     /* ports 0x81-0x8F */
    dma_chan   chan[8];      /* ports "ch<n>" (not 4, the cascade) */
};

const uam_port_type uam_i8237_port_dma = { .name = "i8237-dma" };

/* page register (port - 0x81) of each channel */
static const uint8_t page_of[8] = { 0x6, 0x2, 0x0, 0x1, 0xE, 0xA, 0x8, 0x9 };

enum { MODE_VERIFY = 0, MODE_WRITE = 1, MODE_READ = 2 };
#define MODE_AUTOINIT 0x10u
#define MODE_DEC      0x20u
#define CMD_DISABLE   0x04u

static i8237 *from1(uam_device *d) { return UAM_CONTAINER_OF(d, i8237, rd.dev); }
static i8237 *from2(uam_device *d) { return UAM_CONTAINER_OF(d, i8237, dev2.dev); }
static i8237 *fromp(uam_device *d) { return UAM_CONTAINER_OF(d, i8237, page_view.dev); }

static void master_clear(dma_ctl *c)
{
    c->command = c->status = c->request = c->temp = 0;
    c->mask = 0xF;
    c->flip = false;
}

static uint8_t reg_read(dma_ctl *c, unsigned r)
{
    if (r < 8) {
        unsigned n = r / 2;
        uint16_t v = (r & 1) ? c->cur_count[n] : c->cur_addr[n];
        uint8_t b = c->flip ? (uint8_t)(v >> 8) : (uint8_t)v;
        c->flip = !c->flip;
        return b;
    }
    switch (r) {
    case 0x8: {   /* status: TC bits clear on read */
        uint8_t v = (uint8_t)(c->status | (c->request << 4));
        c->status &= 0xF0;
        return v;
    }
    case 0xD: return c->temp;
    case 0xF: return (uint8_t)(0xF0 | c->mask);
    default:  return 0xFF;
    }
}

static void reg_write(dma_ctl *c, unsigned r, uint8_t v)
{
    if (r < 8) {
        unsigned n = r / 2;
        uint16_t *base = (r & 1) ? &c->base_count[n] : &c->base_addr[n];
        uint16_t *cur = (r & 1) ? &c->cur_count[n] : &c->cur_addr[n];
        uint16_t nv = c->flip ? (uint16_t)((*base & 0x00FF) | (v << 8)) : (uint16_t)((*base & 0xFF00) | v);
        *base = *cur = nv;
        c->flip = !c->flip;
        return;
    }
    switch (r) {
    case 0x8: c->command = v; break;
    case 0x9:
        if (v & 4) c->request |= (uint8_t)(1u << (v & 3));
        else       c->request &= (uint8_t)~(1u << (v & 3));
        break;
    case 0xA:
        if (v & 4) c->mask |= (uint8_t)(1u << (v & 3));
        else       c->mask &= (uint8_t)~(1u << (v & 3));
        break;
    case 0xB: c->mode[v & 3] = v; break;
    case 0xC: c->flip = false; break;
    case 0xD: master_clear(c); break;
    case 0xE: c->mask = 0; break;
    case 0xF: c->mask = v & 0xF; break;
    default: break;
    }
}

static uam_status dma1_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    *val = reg_read(&from1(d)->c[0], (unsigned)off & 0xF);
    return UAM_OK;
}

static uam_status dma1_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    reg_write(&from1(d)->c[0], (unsigned)off & 0xF, (uint8_t)val);
    return UAM_OK;
}

static uam_status dma2_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    *val = (off & 1) ? 0xFF : reg_read(&from2(d)->c[1], (unsigned)(off >> 1) & 0xF);
    return UAM_OK;
}

static uam_status dma2_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    if (!(off & 1))
        reg_write(&from2(d)->c[1], (unsigned)(off >> 1) & 0xF, (uint8_t)val);
    return UAM_OK;
}

static uam_status page_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    *val = off < 15 ? fromp(d)->page[off] : 0xFF;
    return UAM_OK;
}

static uam_status page_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    if (off < 15)
        fromp(d)->page[off] = (uint8_t)val;
    return UAM_OK;
}

/* ---- transfers ------------------------------------------------------------ */

bool uam_i8237_writes_memory(uam_device *d, unsigned chan)
{
    i8237 *k = from1(d);
    return chan < 8 && ((k->c[chan / 4].mode[chan % 4] >> 2) & 3) == MODE_WRITE;
}

unsigned uam_i8237_transfer(uam_device *d, unsigned chan, uint8_t *buf, unsigned len, bool *tc)
{
    i8237 *k = from1(d);
    if (tc)
        *tc = false;
    if (chan >= 8 || chan == 4)
        return 0;
    dma_ctl *c = &k->c[chan / 4];
    unsigned n = chan % 4;
    if ((c->mask >> n) & 1 || (c->command & CMD_DISABLE))
        return 0;
    bool word = chan >= 4;
    unsigned unit = word ? 2u : 1u;
    uint8_t mode = c->mode[n];
    unsigned type = (mode >> 2) & 3;
    unsigned done = 0;
    while (done + unit <= len) {
        uint64_t pa = word ? ((uint64_t)(k->page[page_of[chan]] & 0xFE) << 16) | ((uint64_t)c->cur_addr[n] << 1)
                           : ((uint64_t)k->page[page_of[chan]] << 16) | c->cur_addr[n];
        if (type == MODE_WRITE)
            uam_space_dma_write(k->space, &k->rd.dev, pa, buf + done, unit);
        else if (type == MODE_READ)
            uam_space_dma_read(k->space, &k->rd.dev, pa, buf + done, unit);
        done += unit;
        c->cur_addr[n] = (uint16_t)(c->cur_addr[n] + ((mode & MODE_DEC) ? -1 : 1));
        if (c->cur_count[n]-- == 0) {             /* terminal count */
            c->status |= (uint8_t)(1u << n);
            c->request &= (uint8_t)~(1u << n);
            if (tc)
                *tc = true;
            if (mode & MODE_AUTOINIT) {
                c->cur_addr[n] = c->base_addr[n];
                c->cur_count[n] = c->base_count[n];
            } else {
                c->mask |= (uint8_t)(1u << n);
            }
            break;
        }
    }
    return done;
}

static unsigned chan_transfer(void *ctx, uint8_t *buf, unsigned len, bool *tc)
{
    dma_chan *ch = ctx;
    return uam_i8237_transfer(&ch->k->rd.dev, ch->n, buf, len, tc);
}

static const uam_i8237_port_dma_ops chan_ops = { .transfer = chan_transfer };

/* ---- the tables ------------------------------------------------------------- */

/* A controller's table: storage counts from its dma_ctl (the view's base). */
static dma_ctl *ctl_of(uam_reg_device *rd) { return rd->base; }

/* ADDR and COUNT: the byte the flip-flop points at; a read toggles it, a peek does not. */
static uam_status addr_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    *val = reg_read(ctl_of(rd), 2 * i + (r->off & 1));
    return UAM_OK;
}

static uam_status addr_peek(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    const dma_ctl *c = ctl_of(rd);
    const uint16_t v = (r->off & 1) ? c->cur_count[i] : c->cur_addr[i];
    *val = c->flip ? (uint8_t)(v >> 8) : (uint8_t)v;
    return UAM_OK;
}

/* STATUS: the stored terminal-count bits and the request bits; reading clears the first
 * (rc). */
static uam_status status_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    const dma_ctl *c = ctl_of(rd);
    *val = (uint8_t)(c->status | (c->request << 4));
    return UAM_OK;
}

static uam_status mask_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = 0xF0u | ctl_of(rd)->mask;
    return UAM_OK;
}

/* The write-only ports read 0xFF. */
static uam_status wo_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)rd; (void)r; (void)i;
    *val = 0xFF;
    return UAM_OK;
}

static uam_status wo_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                           uint64_t val, uint64_t mask)
{
    (void)rd; (void)r; (void)i; (void)old; (void)val; (void)mask;
    return UAM_OK;
}

static const uam_field status_fields[] = {
    { "TC0", 0, 1 }, { "TC1", 1, 1 }, { "TC2", 2, 1 }, { "TC3", 3, 1 },
    { "REQ0", 4, 1 }, { "REQ1", 5, 1 }, { "REQ2", 6, 1 }, { "REQ3", 7, 1 },
};
static const uam_field command_fields[] = {
    { "MEM2MEM", 0, 1 }, { "CH0_HOLD", 1, 1 }, { "DISABLE", 2, 1 }, { "COMPRESSED", 3, 1 },
    { "ROTATING", 4, 1 }, { "EXT_WRITE", 5, 1 }, { "DREQ_LOW", 6, 1 }, { "DACK_HIGH", 7, 1 },
};
static const uam_field chan_bit_fields[] = { { "CHAN", 0, 2 }, { "SET", 2, 1 } };
static const uam_field mode_fields[] = {
    { "CHAN", 0, 2 }, { "XFER", 2, 2 }, { "AUTOINIT", 4, 1 }, { "DEC", 5, 1 }, { "MODE", 6, 2 },
};
static const uam_field mask_fields[] = {
    { "MASK0", 0, 1 }, { "MASK1", 1, 1 }, { "MASK2", 2, 1 }, { "MASK3", 3, 1 },
};

/* Reset (controller 1's from here; controller 2's through its view): status, command and
 * temp 0, every channel masked; the rest is hidden (dma_reset_hook). */
static const uam_reg ctl_regs[] = {
    { .name = "ADDR", .off = 0x0, .width = 1, .count = 4, .stride = 2, .read = addr_read,
      .peek = addr_peek },
    { .name = "COUNT", .off = 0x1, .width = 1, .count = 4, .stride = 2, .read = addr_read,
      .peek = addr_peek },
    { .name = "STATUS", .off = 0x8, .width = 1, UAM_REG_AT(dma_ctl, status), .rc = 0x0F,
      .flags = UAM_REG_RD | UAM_REG_PURE, .read = status_read, .fields = status_fields,
      .nfields = 8 },
    { .name = "COMMAND", .off = 0x8, .width = 1, UAM_REG_AT(dma_ctl, command), .wmask = 0xFF,
      .flags = UAM_REG_WR, .fields = command_fields, .nfields = 8 },
    { .name = "REQUEST", .off = 0x9, .width = 1, .flags = UAM_REG_WR,
      .fields = chan_bit_fields, .nfields = 2 },
    { .name = "SINGLE_MASK", .off = 0xA, .width = 1, .flags = UAM_REG_WR,
      .fields = chan_bit_fields, .nfields = 2 },
    { .name = "MODE", .off = 0xB, .width = 1, .flags = UAM_REG_WR, .fields = mode_fields,
      .nfields = 5 },
    { .name = "CLEAR_FF", .off = 0xC, .width = 1, .flags = UAM_REG_WR },
    { .name = "TEMP", .off = 0xD, .width = 1, UAM_REG_AT(dma_ctl, temp), .flags = UAM_REG_RD },
    { .name = "MASTER_CLEAR", .off = 0xD, .width = 1, .flags = UAM_REG_WR },
    { .name = "CLEAR_MASK", .off = 0xE, .width = 1, .flags = UAM_REG_WR },
    { .name = "MASK", .off = 0xF, .width = 1, UAM_REG_AT(dma_ctl, mask), .reset = 0xF,
      .wmask = 0x0F, .flags = UAM_REG_PURE, .read = mask_read, .fields = mask_fields,
      .nfields = 4 },
};

static void dma_reset_hook(uam_reg_device *rd, uam_reset_kind kind);

static const uam_reg_table dma1_table = {
    .name = "i8237", .regs = ctl_regs, .nregs = sizeof(ctl_regs) / sizeof(ctl_regs[0]),
    .unlisted = UAM_REGS_OTHER, .other_read = wo_read, .other_write = wo_write,
    .reset = dma_reset_hook,
};
/* Controller 2: the same registers, reset by controller 1's hook. */
static const uam_reg_table dma2_table = {
    .name = "i8237", .regs = ctl_regs, .nregs = sizeof(ctl_regs) / sizeof(ctl_regs[0]),
    .unlisted = UAM_REGS_OTHER, .other_read = wo_read, .other_write = wo_write,
};

/* The page registers, ports 0x81-0x8F, named by the channel whose page each holds
 * (page_of); the others are spare. */
#define PAGE(nm, n) { .name = nm, .off = (n), .width = 1, .store = UAM_REG_INT, \
                      .at = offsetof(i8237, page) + (n), .swidth = 1, .wmask = 0xFF }
static const uam_reg page_regs[] = {
    PAGE("PAGE_CH2", 0x0), PAGE("PAGE_CH3", 0x1), PAGE("PAGE_CH1", 0x2), PAGE("PAGE_84", 0x3),
    PAGE("PAGE_85", 0x4), PAGE("PAGE_86", 0x5), PAGE("PAGE_CH0", 0x6), PAGE("PAGE_88", 0x7),
    PAGE("PAGE_CH6", 0x8), PAGE("PAGE_CH7", 0x9), PAGE("PAGE_CH5", 0xA), PAGE("PAGE_8C", 0xB),
    PAGE("PAGE_8D", 0xC), PAGE("PAGE_8E", 0xD), PAGE("PAGE_CH4", 0xE),
};
#undef PAGE

static const uam_reg_table page_table = {
    .name = "i8237-page", .regs = page_regs, .nregs = sizeof(page_regs) / sizeof(page_regs[0]),
};

/* After controller 1's registers: controller 2's and the page registers' through their
 * views, then what no register holds (the base and current address and count, the modes,
 * the request bits, the flip-flops). */
static void dma_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    i8237 *k = UAM_CONTAINER_OF(rd, i8237, rd);
    uam_regs_reset(&k->dev2.dev.brick, kind);
    uam_regs_reset(&k->page_view.dev.brick, kind);
    for (unsigned i = 0; i < 2; i++) {
        dma_ctl *c = &k->c[i];
        memset(c->base_addr, 0, sizeof(c->base_addr));
        memset(c->cur_addr, 0, sizeof(c->cur_addr));
        memset(c->base_count, 0, sizeof(c->base_count));
        memset(c->cur_count, 0, sizeof(c->cur_count));
        memset(c->mode, 0, sizeof(c->mode));
        c->request = 0;
        c->flip = false;
    }
}

/* Controller 2's odd ports read 0xFF, as its read op gives. */
static uam_status dma2_peek(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    if (off & 1) {
        *val = 0xFF;
        return UAM_OK;
    }
    return uam_regs_peek(d, off, size, val);
}

/* ---- lifecycle -------------------------------------------------------------- */

static void i8237_destroy(uam_brick *brick)
{
    i8237 *k = from1(uam_device_of(brick));
    uam_reg_device_fini(&k->dev2);
    uam_reg_device_fini(&k->page_view);
}

static void i8237_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    i8237 *k = from1(d);
    for (unsigned i = 0; i < 2; i++) {
        const dma_ctl *c = &k->c[i];
        for (unsigned n = 0; n < 4; n++) {
            uam_state_put_u16(w, c->base_addr[n]);
            uam_state_put_u16(w, c->cur_addr[n]);
            uam_state_put_u16(w, c->base_count[n]);
            uam_state_put_u16(w, c->cur_count[n]);
            uam_state_put_u8(w, c->mode[n]);
        }
        const uint8_t b[] = { c->command, c->status, c->request, c->mask, c->temp, c->flip };
        uam_state_put_bytes(w, b, sizeof(b));
    }
    uam_state_put_bytes(w, k->page, sizeof(k->page));
}

static void i8237_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    i8237 *k = from1(d);
    for (unsigned i = 0; i < 2; i++) {
        dma_ctl *c = &k->c[i];
        for (unsigned n = 0; n < 4; n++) {
            c->base_addr[n] = uam_state_get_u16(r);
            c->cur_addr[n] = uam_state_get_u16(r);
            c->base_count[n] = uam_state_get_u16(r);
            c->cur_count[n] = uam_state_get_u16(r);
            c->mode[n] = uam_state_get_u8(r);
        }
        uint8_t b[6];
        uam_state_get_bytes(r, b, sizeof(b));
        c->command = b[0]; c->status = b[1]; c->request = b[2]; c->mask = b[3]; c->temp = b[4];
        c->flip = b[5] != 0;
    }
    uam_state_get_bytes(r, k->page, sizeof(k->page));
}

static const uam_device_ops dma1_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pc,8237-dma", .reset = uam_regs_reset,
               .save = i8237_save, .restore = i8237_restore, .destroy = i8237_destroy,
               .describe = uam_regs_describe },
    .impl_min = 1, .impl_max = 1, .read = dma1_read, .write = dma1_write,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};
static const uam_device_ops dma2_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pc,8237-dma2", .flags = UAM_BRICK_STATELESS,
               .describe = uam_regs_describe },
    .impl_min = 1, .impl_max = 1, .read = dma2_read, .write = dma2_write,
    .peek = dma2_peek, .regs = uam_regs_view,
};
static const uam_device_ops page_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pc,dma-page", .flags = UAM_BRICK_STATELESS,
               .describe = uam_regs_describe },
    .impl_min = 1, .impl_max = 1, .read = page_read, .write = page_write,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *uam_i8237_create(uam_machine *m, const char *name, uam_space *space)
{
    i8237 *k = uam_reg_device_new(m, name, sizeof(*k), &dma1_ops, &dma1_table);
    if (!k)
        return NULL;
    uam_reg_device_set_base(&k->rd, &k->c[0]);
    const char *bn = uam_brick_name(&k->rd.dev.brick);
    if (uam_reg_device_init(&k->dev2, &dma2_ops, bn, &dma2_table, &k->c[1]) != UAM_OK
        || uam_reg_device_init(&k->page_view, &page_ops, bn, &page_table, k) != UAM_OK)
        return NULL;
    uam_reg_device_set_slots(&k->dev2, 1);
    k->space = space;
    for (unsigned n = 0; n < 8; n++) {
        if (n == 4)
            continue;
        char port[4] = { 'c', 'h', (char)('0' + n), 0 };
        k->chan[n] = (dma_chan){ .k = k, .n = n };
        uam_i8237_offer_dma(&k->rd.dev.brick, port, &chan_ops, &k->chan[n]);
    }
    return &k->rd.dev;
}

uam_device *uam_i8237_dma1(uam_device *d) { return d; }
uam_device *uam_i8237_dma2(uam_device *d) { return &from1(d)->dev2.dev; }
uam_device *uam_i8237_page(uam_device *d) { return &from1(d)->page_view.dev; }
