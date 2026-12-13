/*
 * virtio_net.c - virtio-net over virtio-mmio version 2 (uam/dev/virtio_net.h).
 *
 * Virtio 1.x, split virtqueues: queue 0 receives, queue 1 transmits. Every
 * buffer starts with the 12-byte virtio_net_hdr_v1; nothing is offloaded, so
 * the header is ignored on transmit and zero (num_buffers = 1) on receive.
 * Rings live in guest memory and are reached with bus DMA; all virtio
 * structures are little-endian whatever the guest's byte order.
 *
 * Registers (offsets from the slot base; all 32-bit):
 *   000 MagicValue  004 Version (2)  008 DeviceID  00c VendorID
 *   010 DeviceFeatures  014 DeviceFeaturesSel  020 DriverFeatures  024 DriverFeaturesSel
 *   030 QueueSel  034 QueueNumMax  038 QueueNum  044 QueueReady  050 QueueNotify
 *   060 InterruptStatus  064 InterruptACK  070 Status
 *   080/084 QueueDesc  090/094 QueueDriver  0a0/0a4 QueueDevice  0fc ConfigGeneration
 *   100 config: mac[6], status (u16)
 *
 * The registers are a table (uam/regs.h): reset, peek, the register listing and the names
 * tools show come from it. Every access is served by the device's own ops in front of it:
 * a driver notifies a queue for every frame it sends or buffer it gives, and reads and
 * acknowledges the interrupt status on every interrupt.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/dev/virtio_net.h"
#include "uam/regs.h"

#define VIRTIO_MAGIC     0x74726976u   /* "virt" */
#define VIRTIO_VENDOR    0x004d4155u   /* "UAM" */
#define VIRTIO_ID_NET    1u

#define R_MAGIC          0x000
#define R_VERSION        0x004
#define R_DEVICE_ID      0x008
#define R_VENDOR_ID      0x00c
#define R_DEV_FEATURES   0x010
#define R_DEV_FEAT_SEL   0x014
#define R_DRV_FEATURES   0x020
#define R_DRV_FEAT_SEL   0x024
#define R_QUEUE_SEL      0x030
#define R_QUEUE_NUM_MAX  0x034
#define R_QUEUE_NUM      0x038
#define R_QUEUE_READY    0x044
#define R_QUEUE_NOTIFY   0x050
#define R_INT_STATUS     0x060
#define R_INT_ACK        0x064
#define R_STATUS         0x070
#define R_QUEUE_DESC_LO  0x080
#define R_QUEUE_DESC_HI  0x084
#define R_QUEUE_DRV_LO   0x090
#define R_QUEUE_DRV_HI   0x094
#define R_QUEUE_DEV_LO   0x0a0
#define R_QUEUE_DEV_HI   0x0a4
#define R_CONFIG_GEN     0x0fc
#define R_CONFIG         0x100

#define F_NET_MAC        (UINT64_C(1) << 5)
#define F_NET_STATUS     (UINT64_C(1) << 16)
#define F_VERSION_1      (UINT64_C(1) << 32)
#define DEVICE_FEATURES  (F_NET_MAC | F_NET_STATUS | F_VERSION_1)

#define S_DRIVER_OK      0x04u
#define S_NEEDS_RESET    0x40u

#define INT_VRING        0x1u
#define INT_CONFIG       0x2u

#define NET_S_LINK_UP    0x1u

#define DESC_F_NEXT      0x1u
#define DESC_F_WRITE     0x2u
#define AVAIL_F_NO_INTERRUPT 0x1u

#define QUEUE_MAX        256u
#define NET_HDR_LEN      12u
#define RXQ              0u
#define TXQ              1u

typedef struct vq {
    uint32_t num;
    bool     ready;
    uint64_t desc, avail, used;
    uint16_t last_avail;   /* next available-ring entry to take */
    uint16_t used_idx;     /* next used-ring entry to fill */
} vq;

typedef struct vnet {
    uam_reg_device rd;     /* first: a table device is a device */
    uam_space  *space;
    uam_netdev *nd;
    uint32_t    dev_feat_sel, drv_feat_sel, queue_sel, status, isr;
    uint64_t    driver_features;
    vq          q[2];
    uam_signal  irq;
    uint8_t     mac[6];
    bool        link_up;
    uint8_t     buf[NET_HDR_LEN + UAM_NETDEV_MTU];
} vnet;

static vnet *to_vnet(uam_device *d) { return UAM_CONTAINER_OF(d, vnet, rd.dev); }

/* ---- guest memory (little-endian virtio structures) ----------------------- */

typedef struct desc {
    uint64_t addr;
    uint32_t len;
    uint16_t flags, next;
} desc;

static uint64_t le(const uint8_t *p, unsigned n)
{
    uint64_t v = 0;
    while (n--)
        v = v << 8 | p[n];
    return v;
}

static void put_le(uint8_t *p, uint64_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++, v >>= 8)
        p[i] = (uint8_t)v;
}

/* A malformed ring or a DMA fault: the device stops until the driver resets it. */
static void broken(vnet *s, const char *why, uint64_t addr)
{
    if (!(s->status & S_NEEDS_RESET))
        uam_log(UAM_LOG_WARN, s->rd.dev.brick.name, "%s (0x%llx): device needs reset", why,
                (unsigned long long)addr);
    s->status |= S_NEEDS_RESET;
    s->isr |= INT_CONFIG;
    uam_signal_set(&s->irq, 1);
}

static bool rd16(vnet *s, uint64_t addr, uint16_t *v)
{
    uint8_t b[2];
    if (uam_space_dma_read(s->space, &s->rd.dev, addr, b, 2) != UAM_OK) {
        broken(s, "ring read fault", addr);
        return false;
    }
    *v = (uint16_t)le(b, 2);
    return true;
}

static bool rd_desc(vnet *s, const vq *q, unsigned i, desc *d)
{
    uint8_t b[16];
    uint64_t a = q->desc + 16u * i;
    if (i >= q->num || uam_space_dma_read(s->space, &s->rd.dev, a, b, 16) != UAM_OK) {
        broken(s, "bad descriptor", a);
        return false;
    }
    d->addr = le(b, 8);
    d->len = (uint32_t)le(b + 8, 4);
    d->flags = (uint16_t)le(b + 12, 2);
    d->next = (uint16_t)le(b + 14, 2);
    return true;
}

static bool queue_live(const vnet *s, const vq *q)
{
    return q->ready && q->num && (s->status & S_DRIVER_OK) && !(s->status & S_NEEDS_RESET);
}

/* Head of the next available chain, if any. */
static bool pop(vnet *s, vq *q, uint16_t *head)
{
    uint16_t idx;
    if (!queue_live(s, q) || !rd16(s, q->avail + 2, &idx) || idx == q->last_avail)
        return false;
    if (!rd16(s, q->avail + 4 + 2u * (q->last_avail % q->num), head))
        return false;
    q->last_avail++;
    return true;
}

static void push_used(vnet *s, vq *q, uint16_t head, uint32_t len)
{
    uint8_t e[8], idx[2];
    put_le(e, head, 4);
    put_le(e + 4, len, 4);
    q->used_idx++;
    put_le(idx, q->used_idx, 2);
    uint64_t slot = q->used + 4 + 8u * ((uint16_t)(q->used_idx - 1) % q->num);
    if (uam_space_dma_write(s->space, &s->rd.dev, slot, e, 8) != UAM_OK
        || uam_space_dma_write(s->space, &s->rd.dev, q->used + 2, idx, 2) != UAM_OK)
        broken(s, "used ring write fault", q->used);
}

static void notify_guest(vnet *s, vq *q)
{
    uint16_t flags;
    if (rd16(s, q->avail, &flags) && (flags & AVAIL_F_NO_INTERRUPT))
        return;
    s->isr |= INT_VRING;
    uam_signal_set(&s->irq, 1);
}

/* ---- transmit ------------------------------------------------------------- */

static void process_tx(vnet *s)
{
    vq *q = &s->q[TXQ];
    bool any = false;
    uint16_t head;
    while (pop(s, q, &head)) {
        size_t len = 0;
        bool ok = true;
        desc d = { .flags = DESC_F_NEXT, .next = head };
        for (unsigned n = 0; ok && (d.flags & DESC_F_NEXT); n++) {
            if (n == q->num || !rd_desc(s, q, d.next, &d)) {
                ok = false;
                break;
            }
            if (d.flags & DESC_F_WRITE)
                continue;    /* a device-writable buffer has no data to send */
            size_t take = d.len;
            if (take > sizeof(s->buf) - len) {
                uam_log(UAM_LOG_WARN, s->rd.dev.brick.name, "transmit frame too long; dropped");
                ok = false;
                break;
            }
            if (uam_space_dma_read(s->space, &s->rd.dev, d.addr, s->buf + len, take) != UAM_OK) {
                broken(s, "transmit buffer fault", d.addr);
                return;
            }
            len += take;
        }
        if (s->status & S_NEEDS_RESET)
            return;
        if (ok && len > NET_HDR_LEN)
            uam_netdev_send(s->nd, s->buf + NET_HDR_LEN, len - NET_HDR_LEN);
        push_used(s, q, head, 0);
        any = true;
    }
    if (any)
        notify_guest(s, q);
}

/* ---- receive -------------------------------------------------------------- */

static bool vnet_can_receive(void *ctx)
{
    vnet *s = ctx;
    vq *q = &s->q[RXQ];
    uint16_t idx;
    return queue_live(s, q) && rd16(s, q->avail + 2, &idx) && idx != q->last_avail;
}

static void vnet_receive(void *ctx, const uint8_t *frame, size_t len)
{
    vnet *s = ctx;
    vq *q = &s->q[RXQ];
    uint16_t head;
    if (!pop(s, q, &head))
        return;
    memset(s->buf, 0, NET_HDR_LEN);
    put_le(s->buf + 10, 1, 2);                /* num_buffers */
    memcpy(s->buf + NET_HDR_LEN, frame, len);
    size_t total = NET_HDR_LEN + len, done = 0;
    desc d = { .flags = DESC_F_NEXT, .next = head };
    for (unsigned n = 0; done < total && (d.flags & DESC_F_NEXT); n++) {
        if (n == q->num || !rd_desc(s, q, d.next, &d))
            return;
        if (!(d.flags & DESC_F_WRITE))
            continue;
        size_t put = total - done < d.len ? total - done : d.len;
        if (uam_space_dma_write(s->space, &s->rd.dev, d.addr, s->buf + done, put) != UAM_OK) {
            broken(s, "receive buffer fault", d.addr);
            return;
        }
        done += put;
    }
    if (done < total) {
        /* No mergeable buffers: a chain too small for the frame truncates it;
         * the driver sees the short length and drops it. */
        uam_log(UAM_LOG_DEBUG, s->rd.dev.brick.name, "receive buffer too small (%zu < %zu)", done,
                total);
    }
    push_used(s, q, head, (uint32_t)done);
    notify_guest(s, q);
}

static void vnet_link_changed(void *ctx, bool up)
{
    vnet *s = ctx;
    if (s->link_up == up)
        return;
    s->link_up = up;
    if ((s->status & S_DRIVER_OK) && (s->driver_features & F_NET_STATUS)) {
        s->isr |= INT_CONFIG;
        uam_signal_set(&s->irq, 1);
    }
}

/* ---- registers ------------------------------------------------------------ */

/* ---- the table ------------------------------------------------------------ */

static vnet *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, vnet, rd); }

/* DeviceFeatures: the 32 bits DeviceFeaturesSel selects. */
static uam_status dev_features_read(uam_reg_device *rd, const uam_reg *r, unsigned i,
                                    uint64_t *val)
{
    (void)rd; (void)r;
    *val = (uint32_t)(DEVICE_FEATURES >> (32 * i));
    return UAM_OK;
}

static uam_status queue_ready_read(uam_reg_device *rd, const uam_reg *r, unsigned i,
                                   uint64_t *val)
{
    (void)r;
    *val = of_rd(rd)->q[i].ready;
    return UAM_OK;
}

/* The net config space's status: the link. */
static uam_status net_status_read(uam_reg_device *rd, const uam_reg *r, unsigned i,
                                  uint64_t *val)
{
    (void)r; (void)i;
    *val = of_rd(rd)->link_up ? NET_S_LINK_UP : 0;
    return UAM_OK;
}

static const uam_field isr_fields[] = { { "VRING", 0, 1 }, { "CONFIG", 1, 1 } };
static const uam_field status_fields[] = {
    { "ACKNOWLEDGE", 0, 1 }, { "DRIVER", 1, 1 }, { "DRIVER_OK", 2, 1 },
    { "FEATURES_OK", 3, 1 }, { "DEVICE_NEEDS_RESET", 6, 1 }, { "FAILED", 7, 1 },
};
static const uam_field net_status_fields[] = { { "LINK_UP", 0, 1 } };

#define QREG(nm, o, member, lsb) \
    { .name = (nm), .off = (o), .width = 4, .flags = UAM_REG_BANK, .count = 2, \
      UAM_REG_BANK_AT(vnet, queue_sel, 0xFFFFFFFFu), UAM_REG_AT(vnet, q[0].member), \
      .sstride = sizeof(vq), .slsb = (lsb), .wmask = 0xFFFFFFFFu }

/* A bank whose selector is 2 or more reaches no register: it reads 0 and takes no write,
 * as the device. Reset: every register 0; the queues' ring indexes, the driver's
 * features and the line in vnet_reset_hook. */
static const uam_reg vnet_regs[] = {
    { .name = "MagicValue", .off = R_MAGIC, .width = 4, .flags = UAM_REG_RD,
      .reset = VIRTIO_MAGIC },
    { .name = "Version", .off = R_VERSION, .width = 4, .flags = UAM_REG_RD, .reset = 2 },
    { .name = "DeviceID", .off = R_DEVICE_ID, .width = 4, .flags = UAM_REG_RD,
      .reset = VIRTIO_ID_NET },
    { .name = "VendorID", .off = R_VENDOR_ID, .width = 4, .flags = UAM_REG_RD,
      .reset = VIRTIO_VENDOR },
    { .name = "DeviceFeatures", .off = R_DEV_FEATURES, .width = 4, .flags = UAM_REG_RD |
      UAM_REG_BANK | UAM_REG_PURE, .count = 2, UAM_REG_BANK_AT(vnet, dev_feat_sel, 0xFFFFFFFFu),
      .read = dev_features_read },
    { .name = "DeviceFeaturesSel", .off = R_DEV_FEAT_SEL, .width = 4, .flags = UAM_REG_WR,
      UAM_REG_AT(vnet, dev_feat_sel), .wmask = 0xFFFFFFFFu },
    { .name = "DriverFeatures", .off = R_DRV_FEATURES, .width = 4, .flags = UAM_REG_WR |
      UAM_REG_BANK, .count = 2, UAM_REG_BANK_AT(vnet, drv_feat_sel, 0xFFFFFFFFu) },
    { .name = "DriverFeaturesSel", .off = R_DRV_FEAT_SEL, .width = 4, .flags = UAM_REG_WR,
      UAM_REG_AT(vnet, drv_feat_sel), .wmask = 0xFFFFFFFFu },
    { .name = "QueueSel", .off = R_QUEUE_SEL, .width = 4, .flags = UAM_REG_WR,
      UAM_REG_AT(vnet, queue_sel), .wmask = 0xFFFFFFFFu },
    { .name = "QueueNumMax", .off = R_QUEUE_NUM_MAX, .width = 4, .flags = UAM_REG_RD |
      UAM_REG_BANK, .count = 2, UAM_REG_BANK_AT(vnet, queue_sel, 0xFFFFFFFFu),
      .reset = QUEUE_MAX },
    QREG("QueueNum", R_QUEUE_NUM, num, 0),
    { .name = "QueueReady", .off = R_QUEUE_READY, .width = 4, .flags = UAM_REG_BANK |
      UAM_REG_PURE, .count = 2, UAM_REG_BANK_AT(vnet, queue_sel, 0xFFFFFFFFu),
      .read = queue_ready_read },
    { .name = "QueueNotify", .off = R_QUEUE_NOTIFY, .width = 4, .flags = UAM_REG_WR },
    { .name = "InterruptStatus", .off = R_INT_STATUS, .width = 4, .flags = UAM_REG_RD,
      UAM_REG_AT(vnet, isr), .wmask = INT_VRING | INT_CONFIG, .fields = isr_fields,
      .nfields = 2 },
    { .name = "InterruptACK", .off = R_INT_ACK, .width = 4, .flags = UAM_REG_WR |
      UAM_REG_ALIAS_CLR, .alias = 13 },
    { .name = "Status", .off = R_STATUS, .width = 4, UAM_REG_AT(vnet, status),
      .wmask = 0xFFFFFFFFu, .fields = status_fields, .nfields = 6 },
    QREG("QueueDescLow", R_QUEUE_DESC_LO, desc, 0),
    QREG("QueueDescHigh", R_QUEUE_DESC_HI, desc, 32),
    QREG("QueueDriverLow", R_QUEUE_DRV_LO, avail, 0),
    QREG("QueueDriverHigh", R_QUEUE_DRV_HI, avail, 32),
    QREG("QueueDeviceLow", R_QUEUE_DEV_LO, used, 0),
    QREG("QueueDeviceHigh", R_QUEUE_DEV_HI, used, 32),
    { .name = "ConfigGeneration", .off = R_CONFIG_GEN, .width = 4, .flags = UAM_REG_RD },
    { .name = "MAC", .off = R_CONFIG, .width = 1, .count = 6, .stride = 1,
      .flags = UAM_REG_RD | UAM_REG_KEEP, UAM_REG_ARRAY_AT(vnet, mac) },
    { .name = "NetStatus", .off = R_CONFIG + 6, .width = 2, .flags = UAM_REG_RD | UAM_REG_PURE,
      .read = net_status_read, .fields = net_status_fields, .nfields = 1 },
};
#undef QREG

static void vnet_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    vnet *s = of_rd(rd);
    s->driver_features = 0;
    memset(s->q, 0, sizeof(s->q));
    uam_signal_set(&s->irq, 0);
}

static const uam_reg_table vnet_table = {
    .name = "virtio-net", .regs = vnet_regs, .nregs = sizeof(vnet_regs) / sizeof(vnet_regs[0]),
    .reset = vnet_reset_hook,
};

static uint8_t config_byte(const vnet *s, uint64_t off)
{
    if (off < 6)
        return s->mac[off];
    if (off == 6)
        return s->link_up ? NET_S_LINK_UP : 0;
    return 0;
}

static uam_status vnet_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    vnet *s = to_vnet(d);
    if (off >= R_CONFIG) {
        uint64_t v = 0;
        for (unsigned i = 0; i < size; i++)
            v |= (uint64_t)config_byte(s, off - R_CONFIG + i) << (8 * i);
        *val = v;
        return UAM_OK;
    }
    vq *q = &s->q[s->queue_sel < 2 ? s->queue_sel : 0];
    bool qok = s->queue_sel < 2;
    uint32_t v = 0;
    switch (off & ~UINT64_C(3)) {
    case R_MAGIC:     v = VIRTIO_MAGIC; break;
    case R_VERSION:   v = 2; break;
    case R_DEVICE_ID: v = VIRTIO_ID_NET; break;
    case R_VENDOR_ID: v = VIRTIO_VENDOR; break;
    default:
        switch (off & ~UINT64_C(3)) {
        case R_DEV_FEATURES:
            v = s->dev_feat_sel < 2 ? (uint32_t)(DEVICE_FEATURES >> (32 * s->dev_feat_sel)) : 0;
            break;
        case R_QUEUE_NUM_MAX: v = qok ? QUEUE_MAX : 0; break;
        case R_QUEUE_NUM:     v = qok ? q->num : 0; break;
        case R_QUEUE_READY:   v = qok && q->ready; break;
        case R_INT_STATUS:    v = s->isr; break;
        case R_STATUS:        v = s->status; break;
        case R_QUEUE_DESC_LO: v = qok ? (uint32_t)q->desc : 0; break;
        case R_QUEUE_DESC_HI: v = qok ? (uint32_t)(q->desc >> 32) : 0; break;
        case R_QUEUE_DRV_LO:  v = qok ? (uint32_t)q->avail : 0; break;
        case R_QUEUE_DRV_HI:  v = qok ? (uint32_t)(q->avail >> 32) : 0; break;
        case R_QUEUE_DEV_LO:  v = qok ? (uint32_t)q->used : 0; break;
        case R_QUEUE_DEV_HI:  v = qok ? (uint32_t)(q->used >> 32) : 0; break;
        case R_CONFIG_GEN:    v = 0; break;
        default: break;
        }
    }
    *val = (v >> (8 * (off & 3))) & (uint32_t)uam_mask(8 * size);
    return UAM_OK;
}

static void set_lo(uint64_t *r, uint32_t v) { *r = (*r & ~UINT64_C(0xffffffff)) | v; }
static void set_hi(uint64_t *r, uint32_t v) { *r = (*r & UINT64_C(0xffffffff)) | (uint64_t)v << 32; }

static uam_status vnet_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    vnet *s = to_vnet(d);
    if (off >= R_CONFIG)
        return UAM_OK;   /* the net config space is read-only */
    uint32_t v = (uint32_t)val;
    vq *q = s->queue_sel < 2 ? &s->q[s->queue_sel] : NULL;
    switch (off) {
    case R_DEV_FEAT_SEL: s->dev_feat_sel = v; break;
    case R_DRV_FEAT_SEL: s->drv_feat_sel = v; break;
    case R_DRV_FEATURES:
        if (s->drv_feat_sel == 0)
            set_lo(&s->driver_features, v & (uint32_t)DEVICE_FEATURES);
        else if (s->drv_feat_sel == 1)
            set_hi(&s->driver_features, v & (uint32_t)(DEVICE_FEATURES >> 32));
        break;
    case R_QUEUE_SEL: s->queue_sel = v; break;
    case R_QUEUE_NUM:
        if (q)
            q->num = v <= QUEUE_MAX ? v : QUEUE_MAX;
        break;
    case R_QUEUE_READY:
        if (q) {
            q->ready = v & 1;
            q->last_avail = q->used_idx = 0;
        }
        break;
    case R_QUEUE_DESC_LO: if (q) set_lo(&q->desc, v); break;
    case R_QUEUE_DESC_HI: if (q) set_hi(&q->desc, v); break;
    case R_QUEUE_DRV_LO:  if (q) set_lo(&q->avail, v); break;
    case R_QUEUE_DRV_HI:  if (q) set_hi(&q->avail, v); break;
    case R_QUEUE_DEV_LO:  if (q) set_lo(&q->used, v); break;
    case R_QUEUE_DEV_HI:  if (q) set_hi(&q->used, v); break;
    case R_QUEUE_NOTIFY:
        if (v == TXQ)
            process_tx(s);
        else if (v == RXQ)
            uam_netdev_accept_input(s->nd);   /* new receive buffers */
        break;
    case R_INT_ACK:
        s->isr &= ~v;
        uam_signal_set(&s->irq, s->isr != 0);
        break;
    case R_STATUS:
        if (v == 0) {
            uam_regs_reset(&d->brick, UAM_RESET_SYSTEM);
        } else {
            bool go = (v & S_DRIVER_OK) && !(s->status & S_DRIVER_OK);
            s->status = v | (s->status & S_NEEDS_RESET);
            if (go) {
                process_tx(s);
                uam_netdev_accept_input(s->nd);
            }
        }
        break;
    default:
        break;
    }
    return UAM_OK;
}

/* The network backend's frames and link state reach the device from sealing on. */
static void vnet_seal(uam_brick *brick)
{
    vnet *s = to_vnet(uam_device_of(brick));
    uam_netdev_set_frontend(s->nd, vnet_can_receive, vnet_receive, vnet_link_changed, s);
}

static void vnet_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    vnet *s = to_vnet(d);
    uam_netdev_set_frontend(s->nd, NULL, NULL, NULL, NULL);
}

static void vnet_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    vnet *s = to_vnet(d);
    const uint32_t regs[] = { s->dev_feat_sel, s->drv_feat_sel, s->queue_sel, s->status, s->isr };
    for (size_t i = 0; i < UAM_ARRAY_LEN(regs); i++)
        uam_state_put_u32(w, regs[i]);
    uam_state_put_u64(w, s->driver_features);
    for (unsigned i = 0; i < 2; i++) {
        const vq *q = &s->q[i];
        uam_state_put_u32(w, q->num);
        uam_state_put_bool(w, q->ready);
        uam_state_put_u64(w, q->desc);
        uam_state_put_u64(w, q->avail);
        uam_state_put_u64(w, q->used);
        uam_state_put_u16(w, q->last_avail);
        uam_state_put_u16(w, q->used_idx);
    }
    uam_state_put_bool(w, s->link_up);
    uam_state_put_signal(w, &s->irq);
}

static void vnet_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    vnet *s = to_vnet(d);
    uint32_t *const regs[] = { &s->dev_feat_sel, &s->drv_feat_sel, &s->queue_sel, &s->status,
                               &s->isr };
    for (size_t i = 0; i < UAM_ARRAY_LEN(regs); i++)
        *regs[i] = uam_state_get_u32(r);
    s->driver_features = uam_state_get_u64(r);
    for (unsigned i = 0; i < 2; i++) {
        vq *q = &s->q[i];
        q->num = uam_state_get_u32(r);
        q->ready = uam_state_get_bool(r);
        q->desc = uam_state_get_u64(r);
        q->avail = uam_state_get_u64(r);
        q->used = uam_state_get_u64(r);
        q->last_avail = uam_state_get_u16(r);
        q->used_idx = uam_state_get_u16(r);
    }
    s->link_up = uam_state_get_bool(r);
    uam_state_get_signal(r, &s->irq);
    if (s->nd)
        uam_netdev_accept_input(s->nd);   /* the receive queue may have room now */
}

static const uam_device_ops vnet_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "virtio-net-mmio", .seal = vnet_seal,
               .reset = uam_regs_reset,
               .save = vnet_save, .restore = vnet_restore, .destroy = vnet_destroy,
               .describe = uam_regs_describe },
    .endian = UAM_ACC_LE,
    .impl_max = 4,
    .read = vnet_read,
    .write = vnet_write,
    .peek = uam_regs_peek,
    .regs = uam_regs_view,
};

uam_device *uam_virtio_net_create(uam_machine *m, const char *name, uam_space *space,
                                  uam_netdev *nd, const uint8_t mac[6])
{
    static const uint8_t default_mac[6] = { 0x02, 0x75, 0x61, 0x6d, 0x01, 0x00 };
    if (!nd) {
        uam_log(UAM_LOG_ERROR, "virtio-net", "%s: a netdev is required", name ? name : "");
        return NULL;
    }
    vnet *s = uam_reg_device_new(m, name, sizeof(*s), &vnet_ops, &vnet_table);
    if (!s)
        return NULL;
    s->space = space;
    s->nd = nd;
    memcpy(s->mac, mac ? mac : default_mac, 6);
    uam_signal_init(&s->irq);
    uam_line_out(&s->rd.dev.brick, "irq", &s->irq);
    s->link_up = true;
    return &s->rd.dev;
}
