/*
 * pci.c - PCI configuration space, BAR decoding, bridges, INTx and MSI
 * (uam/dev/pci.h).
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/dev/pci.h"
#include "uam/regs.h"

/* BARs decode below RAM and real devices of the board, above catch-all windows. */
#define PCI_BAR_PRIO (-10)

struct uam_pci_bus {
    uam_device    cam;          /* owns the bus (reset, snapshots) */
    uam_device    ecam;
    uam_space    *sys;
    uint64_t      io_base;
    uint32_t      addr;         /* CONFIG_ADDRESS */
    uam_device   *cam_through;  /* other accesses to CONFIG_ADDRESS (uam_pci_cam_passthrough) */
    uam_pci_func *funcs;
    uam_pci_port_intx_ref intx; /* port "intx": the router */
    uam_signal    intx_line[4]; /* "inta" .. "intd": the lines without a router */
    uam_pci_port_msi_ref msi;   /* port "msi" */
    struct pci_names *names;    /* register names for tools, built when asked */
};

struct uam_pci_msix {
    unsigned  n;
    unsigned  table_bar, pba_bar;
    uint32_t  table_off, pba_off;
    uint8_t  *table;          /* 16 bytes per entry, as the function's BAR shows them (LE) */
    uint8_t  *pba;            /* the pending bits, bit v in byte v / 8 (LE qwords) */
};

/* Little-endian values of 1-8 bytes (MSI-X structures take qword accesses). */
static uint64_t get_le(const uint8_t *p, unsigned size)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < size; i++)
        v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void put_le(uint8_t *p, unsigned size, uint64_t v)
{
    for (unsigned i = 0; i < size; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

/* The MSI-X table's dwords: entry v's dword k. */
static uint32_t tab_get(const uam_pci_msix *x, unsigned v, unsigned k)
{
    return (uint32_t)get_le(x->table + v * 16 + k * 4, 4);
}

static uam_pci_bus *from_cam(uam_device *d)  { return UAM_CONTAINER_OF(d, uam_pci_bus, cam); }
static uam_pci_bus *from_ecam(uam_device *d) { return UAM_CONTAINER_OF(d, uam_pci_bus, ecam); }

static uint16_t cmd_of(const uam_pci_func *f)
{
    return (uint16_t)uam_pci_get(f->cfg, UAM_PCI_COMMAND, 2);
}

/* The bus number a function answers on, or -1 while the bridges above it do
 * not forward configuration cycles to it. */
static int func_bus(const uam_pci_func *f)
{
    if (!f->parent)
        return 0;
    unsigned n = f->parent->cfg[UAM_PCI_SECONDARY_BUS];
    for (const uam_pci_func *a = f->parent; a; a = a->parent) {
        unsigned sec = a->cfg[UAM_PCI_SECONDARY_BUS], sub = a->cfg[UAM_PCI_SUBORDINATE_BUS];
        if (sec == 0 || n < sec || n > sub)
            return -1;
    }
    return func_bus(f->parent) < 0 ? -1 : (int)n;
}

static uam_pci_func *find(uam_pci_bus *pb, unsigned bus, unsigned devfn)
{
    for (uam_pci_func *f = pb->funcs; f; f = f->next)
        if (f->devfn == devfn && func_bus(f) == (int)bus)
            return f;
    return NULL;
}

/* ---- bridge windows ------------------------------------------------------ */

static bool in_window(uint64_t a, uint64_t size, uint64_t base, uint64_t limit)
{
    return base <= limit && a >= base && a + size - 1 <= limit;
}

/* Does every bridge above `f` forward [a, a+size) to it? */
static bool forwarded(const uam_pci_func *f, uint64_t a, uint64_t size, bool io)
{
    for (const uam_pci_func *b = f->parent; b; b = b->parent) {
        const uint8_t *c = b->cfg;
        if (!(cmd_of(b) & (io ? UAM_PCI_CMD_IO : UAM_PCI_CMD_MEM)))
            return false;
        if (io) {
            uint64_t base = (uint64_t)(c[UAM_PCI_IO_BASE] & 0xF0) << 8 |
                            (uint64_t)uam_pci_get(c, UAM_PCI_IO_BASE_HI, 2) << 16;
            uint64_t limit = (uint64_t)(c[UAM_PCI_IO_LIMIT] & 0xF0) << 8 | 0xFFF |
                             (uint64_t)uam_pci_get(c, UAM_PCI_IO_LIMIT_HI, 2) << 16;
            if (!in_window(a, size, base, limit))
                return false;
            continue;
        }
        uint64_t mb = (uint64_t)(uam_pci_get(c, UAM_PCI_MEM_BASE, 2) & 0xFFF0) << 16;
        uint64_t ml = (uint64_t)(uam_pci_get(c, UAM_PCI_MEM_LIMIT, 2) & 0xFFF0) << 16 | 0xFFFFF;
        uint64_t pbase = (uint64_t)(uam_pci_get(c, UAM_PCI_PREF_BASE, 2) & 0xFFF0) << 16 |
                         (uint64_t)uam_pci_get(c, UAM_PCI_PREF_BASE_HI, 4) << 32;
        uint64_t plim = (uint64_t)(uam_pci_get(c, UAM_PCI_PREF_LIMIT, 2) & 0xFFF0) << 16 | 0xFFFFF |
                        (uint64_t)uam_pci_get(c, UAM_PCI_PREF_LIMIT_HI, 4) << 32;
        if (!in_window(a, size, mb, ml) && !in_window(a, size, pbase, plim))
            return false;
    }
    return true;
}

static bool mastering(const uam_pci_func *f)
{
    for (; f; f = f->parent)
        if (!(cmd_of(f) & UAM_PCI_CMD_MASTER))
            return false;
    return true;
}

/* ---- functions ----------------------------------------------------------- */

void uam_pci_func_init(uam_pci_func *f, const char *name, uint16_t vendor, uint16_t device,
                       uint32_t class_rev, const uam_pci_func_ops *ops, void *ctx)
{
    memset(f, 0, sizeof(*f));
    f->name = name;
    f->ops = ops;
    f->ctx = ctx;
    uam_pci_set(f->cfg, UAM_PCI_VENDOR, 2, vendor);
    uam_pci_set(f->cfg, UAM_PCI_DEVICE, 2, device);
    uam_pci_set(f->cfg, UAM_PCI_REVISION, 4, class_rev);
    uam_pci_set(f->wmask, UAM_PCI_COMMAND, 2, 0x0547);   /* I/O, memory, master, parity, SERR, INTx disable */
    f->wmask[0x0D] = 0xFF;                               /* latency timer */
    f->wmask[0x0C] = 0xFF;                               /* cache line size */
    f->wmask[UAM_PCI_INT_LINE] = 0xFF;
    f->w1c[UAM_PCI_STATUS + 1] = 0xF9;                   /* error bits */
    f->cap_free = 0x40;
}

void uam_pci_bridge_init(uam_pci_func *f, const char *name, uint16_t vendor, uint16_t device,
                         uint32_t class_rev, const uam_pci_func_ops *ops, void *ctx)
{
    uam_pci_func_init(f, name, vendor, device, class_rev, ops, ctx);
    f->bridge = true;
    f->cfg[UAM_PCI_HEADER] = 0x01;
    memset(f->wmask + UAM_PCI_PRIMARY_BUS, 0xFF, 4);         /* bus numbers, latency */
    f->cfg[UAM_PCI_IO_BASE] = f->cfg[UAM_PCI_IO_LIMIT] = 0x01;      /* 32-bit I/O */
    f->wmask[UAM_PCI_IO_BASE] = f->wmask[UAM_PCI_IO_LIMIT] = 0xF0;
    f->w1c[UAM_PCI_SEC_STATUS + 1] = 0xF9;
    uam_pci_set(f->wmask, UAM_PCI_MEM_BASE, 4, 0xFFF0FFF0);
    uam_pci_set(f->cfg, UAM_PCI_PREF_BASE, 4, 0x00010001);          /* 64-bit prefetchable */
    uam_pci_set(f->wmask, UAM_PCI_PREF_BASE, 4, 0xFFF0FFF0);
    uam_pci_set(f->wmask, UAM_PCI_PREF_BASE_HI, 4, 0xFFFFFFFF);
    uam_pci_set(f->wmask, UAM_PCI_PREF_LIMIT_HI, 4, 0xFFFFFFFF);
    uam_pci_set(f->wmask, UAM_PCI_IO_BASE_HI, 4, 0xFFFFFFFF);
    uam_pci_set(f->wmask, UAM_PCI_BRIDGE_CTL, 2, 0x0FFF);
}

unsigned uam_pci_add_cap(uam_pci_func *f, uint8_t id, unsigned len)
{
    unsigned off = (f->cap_free + 3) & ~3u;
    if (len < 2 || off + len > 0x100)
        return 0;
    f->cap_free = off + len;
    f->cfg[off] = id;
    f->cfg[off + 1] = 0;
    /* append, keeping the list in the order the capabilities were added */
    unsigned link = UAM_PCI_CAP_PTR;
    while (f->cfg[link])
        link = f->cfg[link] + 1u;
    f->cfg[link] = (uint8_t)off;
    f->cfg[UAM_PCI_STATUS] |= UAM_PCI_STATUS_CAPS;
    return off;
}

unsigned uam_pci_add_pcie_cap(uam_pci_func *f, unsigned port_type, unsigned slot_nr)
{
    unsigned o = uam_pci_add_cap(f, UAM_PCI_CAP_PCIE, 0x3C);
    if (!o)
        return 0;
    bool slot = port_type == UAM_PCIE_ROOT_PORT || port_type == UAM_PCIE_DOWNSTREAM;
    uam_pci_set(f->cfg, o + 2, 2, 0x2 | (port_type & 0xF) << 4 | (slot ? 1u << 8 : 0));
    uam_pci_set(f->cfg, o + 4, 4, 1u << 15);                 /* devcap: role-based error reporting */
    uam_pci_set(f->wmask, o + 8, 2, 0x7CFF);                 /* device control */
    f->w1c[o + 0x0A] = 0x0F;                                 /* device status error bits */
    uam_pci_set(f->cfg, o + 0x0C, 4, (slot_nr & 0xFF) << 24 | 1u << 20 | 1u << 4 | 1);
    uam_pci_set(f->wmask, o + 0x10, 2, 0x0FFB);               /* link control */
    uam_pci_set(f->cfg, o + 0x12, 2, 1u << 13 | 1u << 4 | 1);  /* link up, x1, 2.5 GT/s */
    if (slot) {
        uam_pci_set(f->cfg, o + 0x14, 4, (slot_nr & 0x1FFF) << 19 | 1u << 6);  /* hot-plug surprise */
        uam_pci_set(f->wmask, o + 0x18, 2, 0x1FFF);           /* slot control */
        uam_pci_set(f->cfg, o + 0x1A, 2, 1u << 6);            /* presence detected */
        f->w1c[o + 0x1A] = 0x1F;
        uam_pci_set(f->wmask, o + 0x1C, 2, 0x001F);           /* root control */
        f->w1c[o + 0x22] = 0x01;                              /* root status: PME */
    }
    uam_pci_set(f->cfg, o + 0x24, 4, 1u << 4);                /* devcap2: completion timeout disable */
    uam_pci_set(f->wmask, o + 0x28, 2, 0x0410);
    uam_pci_set(f->cfg, o + 0x2C, 4, 0x2);                    /* linkcap2: 2.5 GT/s */
    uam_pci_set(f->cfg, o + 0x30, 2, 0x1);                    /* link control 2: target speed */
    uam_pci_set(f->wmask, o + 0x30, 2, 0x000F);
    return o;
}

/* ---- MSI ----------------------------------------------------------------- */

static unsigned msi_ctl(const uam_pci_func *f)
{
    return uam_pci_get(f->cfg, f->msi_cap + 2, 2);
}

static unsigned msi_data_off(const uam_pci_func *f)
{
    return f->msi_cap + ((msi_ctl(f) & 0x80) ? 0x0C : 0x08);
}

unsigned uam_pci_msi_init(uam_pci_func *f, unsigned log2_vectors, bool addr64, bool maskable)
{
    if (log2_vectors > 5)
        log2_vectors = 5;
    unsigned len = (addr64 ? 0x0E : 0x0A) + (maskable ? 0x0A : 0);
    unsigned o = uam_pci_add_cap(f, UAM_PCI_CAP_MSI, len);
    if (!o)
        return 0;
    f->msi_cap = o;
    uam_pci_set(f->cfg, o + 2, 2, log2_vectors << 1 | (addr64 ? 0x80u : 0) | (maskable ? 0x100u : 0));
    uam_pci_set(f->wmask, o + 2, 2, 0x0071);
    uam_pci_set(f->wmask, o + 4, 4, 0xFFFFFFFC);
    if (addr64)
        uam_pci_set(f->wmask, o + 8, 4, 0xFFFFFFFF);
    unsigned d = o + (addr64 ? 0x0C : 0x08);
    uam_pci_set(f->wmask, d, 2, 0xFFFF);
    if (maskable)
        uam_pci_set(f->wmask, d + 4, 4, (uint32_t)((1ull << (1u << log2_vectors)) - 1));
    return o;
}

static bool msi_on(const uam_pci_func *f)  { return f->msi_cap && (msi_ctl(f) & 1); }
static bool msix_on(const uam_pci_func *f)
{
    return f->msix_cap && (uam_pci_get(f->cfg, f->msix_cap + 2, 2) & 0x8000);
}

bool uam_pci_msi_enabled(const uam_pci_func *f) { return msi_on(f) || msix_on(f); }

static void send_msg(uam_pci_func *f, uint64_t addr, uint32_t data)
{
    if (!mastering(f))
        return;
    uam_pci_bus *pb = f->bus;
    if (uam_port_joined(&pb->msi.ref)) {
        uam_pci_call_msi(&pb->msi, addr, data);
    } else {
        uint8_t b[4];                /* PCI is little-endian */
        put_le(b, 4, data);
        (void)uam_space_dma_write(pb->sys, uam_pci_func_device(f), addr, b, 4);
    }
}

static void msi_send(uam_pci_func *f, unsigned vec)
{
    unsigned ctl = msi_ctl(f), o = f->msi_cap;
    uint64_t addr = uam_pci_get(f->cfg, o + 4, 4);
    if (ctl & 0x80)
        addr |= (uint64_t)uam_pci_get(f->cfg, o + 8, 4) << 32;
    unsigned mme = (ctl >> 4) & 7;
    uint32_t data = uam_pci_get(f->cfg, msi_data_off(f), 2);
    uint32_t low = (1u << mme) - 1;
    send_msg(f, addr, (data & ~low) | (vec & low));
}

static void msi_retry(uam_pci_func *f)
{
    if (!f->msi_pending || !msi_on(f))
        return;
    uint32_t mask = (msi_ctl(f) & 0x100) ? uam_pci_get(f->cfg, msi_data_off(f) + 4, 4) : 0;
    for (unsigned v = 0; v < 32; v++)
        if ((f->msi_pending & ~mask) >> v & 1) {
            f->msi_pending &= ~(1u << v);
            msi_send(f, v);
        }
    if (msi_ctl(f) & 0x100)
        uam_pci_set(f->cfg, msi_data_off(f) + 8, 4, f->msi_pending);
}

/* ---- MSI-X --------------------------------------------------------------- */

void uam_pci_func_fini(uam_pci_func *f)
{
    if (f->msix) {
        free(f->msix->table);
        free(f->msix->pba);
        free(f->msix);
        f->msix = NULL;
    }
}

unsigned uam_pci_msix_init(uam_pci_func *f, unsigned n, unsigned table_bar, uint32_t table_off,
                           unsigned pba_bar, uint32_t pba_off)
{
    if (n == 0 || n > 2048 || table_bar > 5 || pba_bar > 5 || ((table_off | pba_off) & 7))
        return 0;
    uam_pci_msix *x = calloc(1, sizeof(*x));
    if (!x)
        return 0;
    x->table = calloc(n, 16);
    x->pba = calloc((n + 63) / 64, 8);
    if (!x->table || !x->pba) {
        free(x->table); free(x->pba); free(x);
        return 0;
    }
    unsigned o = uam_pci_add_cap(f, UAM_PCI_CAP_MSIX, 12);
    if (!o) {
        free(x->table); free(x->pba); free(x);
        return 0;
    }
    x->n = n;
    x->table_bar = table_bar; x->table_off = table_off;
    x->pba_bar = pba_bar; x->pba_off = pba_off;
    for (unsigned i = 0; i < n; i++)
        x->table[i * 16 + 12] = 1;           /* vector control: masked */
    f->msix = x;   /* freed by uam_pci_func_fini */
    f->msix_cap = o;
    uam_pci_set(f->cfg, o + 2, 2, n - 1);
    uam_pci_set(f->wmask, o + 2, 2, 0xC000);
    uam_pci_set(f->cfg, o + 4, 4, table_off | table_bar);
    uam_pci_set(f->cfg, o + 8, 4, pba_off | pba_bar);
    return o;
}

static bool msix_masked(const uam_pci_func *f, unsigned v)
{
    return (uam_pci_get(f->cfg, f->msix_cap + 2, 2) & 0x4000) || (tab_get(f->msix, v, 3) & 1);
}

static void msix_retry(uam_pci_func *f)
{
    uam_pci_msix *x = f->msix;
    if (!x || !msix_on(f))
        return;
    for (unsigned v = 0; v < x->n; v++)
        if ((x->pba[v / 8] >> (v % 8) & 1) && !msix_masked(f, v)) {
            x->pba[v / 8] &= (uint8_t)~(1u << (v % 8));
            send_msg(f, tab_get(x, v, 0) | (uint64_t)tab_get(x, v, 1) << 32, tab_get(x, v, 2));
        }
}

bool uam_pci_msix_access(uam_pci_func *f, unsigned bar, uint64_t off, unsigned size, bool write,
                         uint64_t *val)
{
    uam_pci_msix *x = f->msix;
    if (!x)
        return false;
    if (bar == x->table_bar && off >= x->table_off && off + size <= x->table_off + x->n * 16ull) {
        uint64_t o = off - x->table_off;
        if (!write) {
            *val = get_le(x->table + o, size);
            return true;
        }
        put_le(x->table + o, size, *val);
        unsigned v = (unsigned)(o / 16);
        put_le(x->table + v * 16 + 12, 4, tab_get(x, v, 3) & 1);   /* only the mask bit is defined */
        msix_retry(f);
        return true;
    }
    uint64_t pba_len = ((x->n + 63) / 64) * 8ull;
    if (bar == x->pba_bar && off >= x->pba_off && off + size <= x->pba_off + pba_len) {
        if (!write)
            *val = get_le(x->pba + (off - x->pba_off), size);
        return true;                         /* the PBA is read-only */
    }
    return false;
}

void uam_pci_msi_notify(uam_pci_func *f, unsigned vector)
{
    if (msix_on(f)) {
        uam_pci_msix *x = f->msix;
        if (vector >= x->n)
            return;
        if (msix_masked(f, vector)) {
            x->pba[vector / 8] |= (uint8_t)(1u << (vector % 8));
            return;
        }
        send_msg(f, tab_get(x, vector, 0) | (uint64_t)tab_get(x, vector, 1) << 32,
                 tab_get(x, vector, 2));
        return;
    }
    if (!msi_on(f) || vector >= (1u << ((msi_ctl(f) >> 4) & 7)) || vector >= 32)
        return;
    if (msi_ctl(f) & 0x100) {
        uint32_t mask = uam_pci_get(f->cfg, msi_data_off(f) + 4, 4);
        if (mask >> vector & 1) {
            f->msi_pending |= 1u << vector;
            uam_pci_set(f->cfg, msi_data_off(f) + 8, 4, f->msi_pending);
            return;
        }
    }
    msi_send(f, vector);
}

/* ---- INTx ---------------------------------------------------------------- */

/* The root-bus slot and pin (0-3) a function's INTx arrives on. */
static void intx_route(const uam_pci_func *f, unsigned *slot, unsigned *pin)
{
    unsigned p = (f->cfg[UAM_PCI_INT_PIN] - 1u) & 3;
    for (; f->parent; f = f->parent)
        p = (p + (f->devfn >> 3)) & 3;
    *slot = f->devfn >> 3;
    *pin = p;
}

/* The level of the bus's line k: a wired-OR of the functions whose root-bus device and
 * pin swizzle onto it. */
static int intx_line_level(const uam_pci_bus *pb, unsigned k)
{
    for (const uam_pci_func *g = pb->funcs; g; g = g->next) {
        unsigned s, p;
        if (!g->intx_out)
            continue;
        intx_route(g, &s, &p);
        if (((s + p) & 3) == k)
            return 1;
    }
    return 0;
}

static void intx_update(uam_pci_func *f)
{
    uam_pci_bus *pb = f->bus;
    bool out = f->intx && f->cfg[UAM_PCI_INT_PIN] && !(cmd_of(f) & UAM_PCI_CMD_INTX_OFF) &&
               !uam_pci_msi_enabled(f);
    if (f->intx)
        f->cfg[UAM_PCI_STATUS] |= UAM_PCI_STATUS_INTX;
    else
        f->cfg[UAM_PCI_STATUS] &= (uint8_t)~UAM_PCI_STATUS_INTX;
    if (!pb || out == f->intx_out)
        return;
    f->intx_out = out;
    unsigned slot, pin;
    if (!uam_port_joined(&pb->intx.ref)) {
        intx_route(f, &slot, &pin);
        unsigned k = (slot + pin) & 3;
        uam_signal_set(&pb->intx_line[k], intx_line_level(pb, k));
        return;
    }
    intx_route(f, &slot, &pin);
    bool any = false;                         /* wired-OR with the other functions */
    for (uam_pci_func *g = pb->funcs; g && !any; g = g->next) {
        unsigned s2, p2;
        if (!g->intx_out)
            continue;
        intx_route(g, &s2, &p2);
        any = s2 == slot && p2 == pin;
    }
    uam_pci_call_intx(&pb->intx, slot, pin, any);
}

void uam_pci_set_intx(uam_pci_func *f, int level)
{
    f->intx = level != 0;
    intx_update(f);
}

const uam_port_type uam_pci_port_intx = { .name = "pci-intx" };
const uam_port_type uam_pci_port_msi = { .name = "pci-msi", .flags = UAM_PORT_MANY };

/* ---- DMA ----------------------------------------------------------------- */

uam_device *uam_pci_func_device(const uam_pci_func *f)
{
    for (unsigned i = 0; i < 6; i++)
        if (f->bar[i].dev)
            return f->bar[i].dev;
    return f->rom.dev;
}

uam_status uam_pci_dma_read(uam_pci_func *f, uint64_t addr, void *buf, size_t len)
{
    if (!f->bus || !mastering(f))
        return UAM_ERR_FAULT;
    return uam_space_dma_read(f->bus->sys, uam_pci_func_device(f), addr, buf, len);
}

uam_status uam_pci_dma_write(uam_pci_func *f, uint64_t addr, const void *buf, size_t len)
{
    if (!f->bus || !mastering(f))
        return UAM_ERR_FAULT;
    return uam_space_dma_write(f->bus->sys, uam_pci_func_device(f), addr, buf, len);
}

void uam_pci_func_bar(uam_pci_func *f, unsigned idx, uint64_t size, unsigned flags, uam_device *dev)
{
    if (idx >= 6 || (size & (size - 1)))
        return;
    if (!(flags & UAM_PCI_BAR_IO) && size < 16) size = 16;
    if ((flags & UAM_PCI_BAR_IO) && size < 4) size = 4;
    f->bar[idx] = (uam_pci_bar){ .size = size, .flags = flags, .dev = dev };
    unsigned off = UAM_PCI_BAR0 + idx * 4;
    uint32_t low = (flags & UAM_PCI_BAR_IO) ? 1u
                 : (((flags & UAM_PCI_BAR_64) ? 4u : 0u) | ((flags & UAM_PCI_BAR_PREFETCH) ? 8u : 0u));
    uint64_t mask = ~(size - 1);
    uam_pci_set(f->cfg, off, 4, low);
    uam_pci_set(f->wmask, off, 4, (uint32_t)mask & ((flags & UAM_PCI_BAR_IO) ? ~3u : ~15u));
    if ((flags & UAM_PCI_BAR_64) && idx < 5)
        uam_pci_set(f->wmask, off + 4, 4, (uint32_t)(mask >> 32));
}

void uam_pci_func_rom(uam_pci_func *f, uint64_t size, uam_device *dev)
{
    if (f->bridge || size < 2048 || (size & (size - 1)) || size > (1ull << 31))
        return;
    f->rom = (uam_pci_bar){ .size = size, .flags = UAM_PCI_BAR_MEM, .dev = dev };
    uam_pci_set(f->cfg, 0x30, 4, 0);
    uam_pci_set(f->wmask, 0x30, 4, ((uint32_t)~(size - 1) & 0xFFFFF800u) | 1u);
}

/* Enable, move or disable one BAR's region as decoding says. The region is mapped
 * disabled when the function is registered (record_bars), and is there from sealing on.
 * Where it cannot decode at the address software programmed (it would overlap another
 * region of its priority), it decodes nowhere. */
static void decode_bar(uam_pci_func *f, uam_pci_bar *b, bool on, uint64_t sys)
{
    uam_pci_bus *pb = f->bus;
    if (!b->region && !(b->region = uam_space_region(pb->sys, b->rname)))
        return;
    if (on && (uam_space_region_move(pb->sys, b->region, sys) != UAM_OK
               || uam_space_region_enable(pb->sys, b->region, true) != UAM_OK))
        on = false;
    if (!on)
        uam_space_region_enable(pb->sys, b->region, false);
}

/* Map one BAR's region on the system bus, disabled, named "<function>.<what>": a join
 * (uam_space_map_device), carried out when the world is sealed. */
static uam_status record_bar(uam_pci_func *f, uam_pci_bar *b, const char *what)
{
    if (!b->size || !b->dev)
        return UAM_OK;
    snprintf(b->rname, sizeof(b->rname), "%s.%s", f->name, what);
    b->region = NULL;
    uam_map_attrs at = { .prio = PCI_BAR_PRIO, .disabled = true, .name = b->rname };
    return uam_space_map_device(f->bus->sys, b->dev, 0, b->size, &at);
}

static uam_status record_bars(uam_pci_func *f)
{
    uam_status st = UAM_OK;
    for (unsigned i = 0; i < (f->bridge ? 2u : 6u) && st == UAM_OK; i++) {
        char what[8];
        snprintf(what, sizeof(what), "bar%u", i);
        st = record_bar(f, &f->bar[i], what);
    }
    return st == UAM_OK && f->rom.size ? record_bar(f, &f->rom, "rom") : st;
}

static uint64_t bar_addr(const uam_pci_func *f, unsigned i)
{
    uint32_t lo = uam_pci_get(f->cfg, UAM_PCI_BAR0 + i * 4, 4);
    if (f->bar[i].flags & UAM_PCI_BAR_IO)
        return lo & ~3u;
    uint64_t a = lo & ~15u;
    if ((f->bar[i].flags & UAM_PCI_BAR_64) && i < 5)
        a |= (uint64_t)uam_pci_get(f->cfg, UAM_PCI_BAR0 + i * 4 + 4, 4) << 32;
    return a;
}

void uam_pci_update_bars(uam_pci_func *f)
{
    uam_pci_bus *pb = f->bus;
    if (!pb)
        return;
    uint16_t cmd = cmd_of(f);
    bool reach = func_bus(f) >= 0;
    for (unsigned i = 0; i < (f->bridge ? 2u : 6u); i++) {
        uam_pci_bar *b = &f->bar[i];
        if (!b->size || !b->dev)
            continue;
        bool io = b->flags & UAM_PCI_BAR_IO;
        uint64_t a = bar_addr(f, i);
        bool on = (cmd & (io ? UAM_PCI_CMD_IO : UAM_PCI_CMD_MEM)) && a != 0
                  && a + b->size - 1 > a && (!io || a + b->size <= 0x10000)
                  && reach && forwarded(f, a, b->size, io);
        decode_bar(f, b, on, io ? pb->io_base + a : a);
    }
    if (f->rom.size && f->rom.dev) {   /* the expansion ROM: enabled by bit 0 */
        uint32_t r = uam_pci_get(f->cfg, 0x30, 4);
        uint64_t a = r & 0xFFFFF800u;
        bool on = (cmd & UAM_PCI_CMD_MEM) && (r & 1) && a != 0 && reach &&
                  forwarded(f, a, f->rom.size, false);
        decode_bar(f, &f->rom, on, a);
    }
}

/* ---- option ROM images --------------------------------------------------- */

typedef struct rom_image {
    uam_device dev;
    size_t     len;
    uint8_t    data[];
} rom_image;

static uam_status rom_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    rom_image *r = UAM_CONTAINER_OF(d, rom_image, dev);
    *val = 0;
    for (unsigned i = 0; i < size; i++)
        *val |= (uint64_t)(off + i < r->len ? r->data[off + i] : 0xFF) << (8 * i);
    return UAM_OK;
}

static uam_status rom_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_OK;
}

static const uam_device_ops rom_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pci-rom-image", .flags = UAM_BRICK_STATELESS },
    .read = rom_read, .write = rom_write, .peek = rom_read,   /* reads are pure */
};

uam_device *uam_pci_rom_image_create(uam_machine *m, const char *name, const uint8_t *data,
                                     size_t len)
{
    rom_image *r = uam_device_new(m, name, sizeof(*r) + len, &rom_ops);
    if (!r)
        return NULL;
    r->len = len;
    memcpy(r->data, data, len);
    return &r->dev;
}

static void update_all(uam_pci_bus *pb)
{
    for (uam_pci_func *f = pb->funcs; f; f = f->next)
        uam_pci_update_bars(f);
}

static bool names_ok(const uam_pci_func *f);

uam_status uam_pci_register_at(uam_pci_bus *pb, uam_pci_func *bridge, uam_pci_func *f,
                               unsigned dev, unsigned fn)
{
    unsigned devfn = (dev & 31) << 3 | (fn & 7);
    if (bridge && (!bridge->bridge || bridge->bus != pb))
        return UAM_ERR_INVALID;
    for (uam_pci_func *g = pb->funcs; g; g = g->next)
        if (g->parent == bridge && g->devfn == devfn)
            return UAM_ERR_INVALID;
    if (!names_ok(f))
        return UAM_ERR_INVALID;
    f->bus = pb;
    f->parent = bridge;
    f->devfn = devfn;
    uam_status st = record_bars(f);
    if (st != UAM_OK) {
        f->bus = NULL;
        return st;
    }
    memcpy(f->init, f->cfg, sizeof(f->cfg));
    f->next = pb->funcs;
    pb->funcs = f;
    return UAM_OK;
}

uam_status uam_pci_register(uam_pci_bus *pb, uam_pci_func *f, unsigned dev, unsigned fn)
{
    return uam_pci_register_at(pb, NULL, f, dev, fn);
}

/* ---- configuration access ------------------------------------------------ */

uint32_t uam_pci_cfg_read(uam_pci_bus *pb, unsigned bus, unsigned devfn, unsigned off, unsigned size)
{
    uam_pci_func *f = find(pb, bus, devfn);
    if (!f || off + size > UAM_PCI_CFG_SIZE)
        return (uint32_t)((1ull << (8 * size)) - 1);
    if (f->ops && f->ops->config_read)
        f->ops->config_read(f, off, size);
    return uam_pci_get(f->cfg, off, size);
}

void uam_pci_cfg_write(uam_pci_bus *pb, unsigned bus, unsigned devfn, unsigned off, unsigned size,
                       uint32_t val)
{
    uam_pci_func *f = find(pb, bus, devfn);
    if (!f || off + size > UAM_PCI_CFG_SIZE)
        return;
    bool bars = false, all = false, intr = false;
    for (unsigned i = 0; i < size; i++) {
        unsigned o = off + i;
        uint8_t v = (uint8_t)(val >> (8 * i));
        f->cfg[o] = (uint8_t)((f->cfg[o] & ~f->wmask[o]) | (v & f->wmask[o]));
        f->cfg[o] &= (uint8_t)~(v & f->w1c[o]);
        if ((o >= UAM_PCI_BAR0 && o < UAM_PCI_BAR0 + 24) || o == UAM_PCI_COMMAND ||
            (!f->bridge && o >= 0x30 && o < 0x34))
            bars = true;
        if (f->bridge && (o == UAM_PCI_COMMAND || (o >= UAM_PCI_PRIMARY_BUS && o < 0x34)))
            all = true;                    /* bus numbers or windows: the subtree */
        if (o == UAM_PCI_COMMAND + 1 || (f->msi_cap && o >= f->msi_cap && o < f->msi_cap + 0x18) ||
            (f->msix_cap && o >= f->msix_cap + 2 && o < f->msix_cap + 4))
            intr = true;
    }
    if (f->ops && f->ops->config_write)
        f->ops->config_write(f, off, size, val);
    if (intr) {
        intx_update(f);
        msi_retry(f);
        msix_retry(f);
    }
    if (all)
        update_all(pb);
    else if (bars)
        uam_pci_update_bars(f);
}

/* ---- configuration mechanism #1 (CONFIG_ADDRESS / CONFIG_DATA) ------------ */

/* Only a dword access to CONFIG_ADDRESS is a configuration access (PCI Local Bus
 * spec, configuration mechanism #1); the bridge passes any other one through. */
static bool cam_through(const uam_pci_bus *pb, uint64_t off, unsigned size)
{
    return off < 4 && !(off == 0 && size == 4) && pb->cam_through;
}

/* The device behind the bridge is accessed as through an address space: one with a sync
 * op is brought up to the time of the access first. */
static const uam_device_ops *through_ops(uam_device *t)
{
    const uam_device_ops *o = uam_device_ops_of(t);
    if (o->sync)
        o->sync(t, uam_device_now(t));
    return o;
}

static uam_status cam_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    uam_pci_bus *pb = from_cam(d);
    if (cam_through(pb, off, size))
        return through_ops(pb->cam_through)->read(pb->cam_through, off, size, val);
    if (off < 4) {
        *val = (pb->addr >> (8 * off)) & (uint32_t)((1ull << (8 * size)) - 1);
        return UAM_OK;
    }
    if (!(pb->addr & 0x80000000u)) {
        *val = (1ull << (8 * size)) - 1;
        return UAM_OK;
    }
    unsigned reg = (pb->addr & 0xFC) + (unsigned)(off - 4);
    *val = uam_pci_cfg_read(pb, (pb->addr >> 16) & 0xFF, (pb->addr >> 8) & 0xFF, reg, size);
    return UAM_OK;
}

static uam_status cam_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    uam_pci_bus *pb = from_cam(d);
    if (cam_through(pb, off, size))
        return through_ops(pb->cam_through)->write(pb->cam_through, off, size, v);
    if (off < 4) {
        if (off == 0 && size == 4)
            pb->addr = (uint32_t)v & 0x80FFFFFCu;
        return UAM_OK;                     /* narrower address writes are not decoded */
    }
    if (!(pb->addr & 0x80000000u))
        return UAM_OK;
    unsigned reg = (pb->addr & 0xFC) + (unsigned)(off - 4);
    uam_pci_cfg_write(pb, (pb->addr >> 16) & 0xFF, (pb->addr >> 8) & 0xFF, reg, size, (uint32_t)v);
    return UAM_OK;
}

/* ---- ECAM ---------------------------------------------------------------- */

static uam_status ecam_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    uam_pci_bus *pb = from_ecam(d);
    *val = uam_pci_cfg_read(pb, (unsigned)(off >> 20) & 0xFF, (unsigned)(off >> 12) & 0xFF,
                            (unsigned)off & 0xFFF, size);
    return UAM_OK;
}

static uam_status ecam_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    uam_pci_bus *pb = from_ecam(d);
    uam_pci_cfg_write(pb, (unsigned)(off >> 20) & 0xFF, (unsigned)(off >> 12) & 0xFF,
                      (unsigned)off & 0xFFF, size, (uint32_t)v);
    return UAM_OK;
}

/* ---- the bus device ------------------------------------------------------ */

static void bus_reset(uam_brick *brick, uam_reset_kind kind)
{
    uam_device *d = uam_device_of(brick);
    (void)kind;
    uam_pci_bus *pb = from_cam(d);
    pb->addr = 0;
    for (uam_pci_func *f = pb->funcs; f; f = f->next) {
        memcpy(f->cfg, f->init, sizeof(f->cfg));
        f->msi_pending = 0;
        f->intx_out = false;
        if (f->msix) {
            memset(f->msix->table, 0, f->msix->n * 16ull);
            for (unsigned i = 0; i < f->msix->n; i++)
                f->msix->table[i * 16 + 12] = 1;
            memset(f->msix->pba, 0, (f->msix->n + 63) / 64 * 8ull);
        }
        if (f->ops && f->ops->reset)
            f->ops->reset(f);
        uam_pci_update_bars(f);
        intx_update(f);
    }
    for (unsigned k = 0; k < 4 && !uam_port_joined(&pb->intx.ref); k++)
        uam_signal_set(&pb->intx_line[k], 0);
}

static void bus_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    uam_pci_bus *pb = from_cam(d);
    uam_state_put_u32(w, pb->addr);
    for (uam_pci_func *f = pb->funcs; f; f = f->next) {
        uam_state_put_bytes(w, f->cfg, sizeof(f->cfg));
        uam_state_put_u32(w, f->msi_pending);
        uam_state_put_u32(w, (uint32_t)f->intx | (uint32_t)f->intx_out << 1);
        if (f->msix) {
            uam_state_put_bytes(w, f->msix->table, f->msix->n * 16ull);
            uam_state_put_bytes(w, f->msix->pba, (f->msix->n + 63) / 64 * 8ull);
        }
    }
}

static void bus_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    uam_pci_bus *pb = from_cam(d);
    pb->addr = uam_state_get_u32(r);
    for (uam_pci_func *f = pb->funcs; f; f = f->next) {
        uam_state_get_bytes(r, f->cfg, sizeof(f->cfg));
        f->msi_pending = uam_state_get_u32(r);
        uint32_t ix = uam_state_get_u32(r);
        f->intx = ix & 1;
        f->intx_out = ix >> 1 & 1;
        if (f->msix) {
            uam_state_get_bytes(r, f->msix->table, f->msix->n * 16ull);
            uam_state_get_bytes(r, f->msix->pba, (f->msix->n + 63) / 64 * 8ull);
        }
    }
    /* The lines' levels follow the functions' (their receivers restored their inputs). */
    for (unsigned k = 0; k < 4; k++)
        pb->intx_line[k].level = uam_port_joined(&pb->intx.ref) ? 0 : intx_line_level(pb, k);
    update_all(pb);
}

/* ---- names for tools ------------------------------------------------------ */

/*
 * The configuration registers are named for tools (uam/regs.h, UAM_REGS_DESCRIBE) through
 * the `regs` ops of the CAM and the ECAM, from what the configuration spaces hold when a
 * tool asks: the standard header of each function (type 0 or 1), and the registers of
 * every capability its list reaches (PCI Local Bus and PCI Express names). The CAM names
 * CONFIG_ADDRESS and the registers of the dword CONFIG_DATA reaches now
 * ("CONFIG_DATA:00:1f.0:COMMAND"; a byte no name covers as its offset, "+0x90"); the ECAM
 * names every register of every function a configuration cycle reaches now
 * ("00:1f.0:COMMAND"). A function model's own registers come from its ops' `names` table
 * (checked by uam_pci_register): they are added first, so where one shares a byte with a
 * header or capability register, the function's name is kept and the bus's register left
 * out (uam/dev/pci.h, "Names"). The tables are the bus's, built on the tool's call: the
 * CAM's every time, the ECAM's when the functions or their capability lists changed; a
 * table stays valid until the second call after it. Nothing on an access reaches any of
 * this.
 */

#define NAME_LEN 64u
#define OWN_NAME_MAX 32u   /* a function's own name with its index ("PAM[6]") */

typedef struct cfg_name {
    uint16_t off;
    uint8_t width;
    const char *name;
    const uam_field *fields;
    uint8_t nfields;
} cfg_name;

static const uam_field command_fields[] = {
    { "IO_SPACE", 0, 1 }, { "MEM_SPACE", 1, 1 }, { "BUS_MASTER", 2, 1 },
    { "SPECIAL_CYCLES", 3, 1 }, { "MWI_ENABLE", 4, 1 }, { "VGA_SNOOP", 5, 1 },
    { "PARITY_ERR_RESP", 6, 1 }, { "SERR_ENABLE", 8, 1 }, { "FAST_B2B_ENABLE", 9, 1 },
    { "INTX_DISABLE", 10, 1 },
};
static const uam_field status_fields[] = {
    { "INTX_STATUS", 3, 1 }, { "CAP_LIST", 4, 1 }, { "66MHZ", 5, 1 }, { "FAST_B2B", 7, 1 },
    { "MDPE", 8, 1 }, { "DEVSEL_TIMING", 9, 2 }, { "STA", 11, 1 }, { "RTA", 12, 1 },
    { "RMA", 13, 1 }, { "SSE", 14, 1 }, { "DPE", 15, 1 },
};
#define FIELDS(a) a, UAM_ARRAY_LEN(a)

static const cfg_name hdr_common[] = {
    { 0x00, 2, "VENDOR_ID", NULL, 0 }, { 0x02, 2, "DEVICE_ID", NULL, 0 },
    { 0x04, 2, "COMMAND", FIELDS(command_fields) }, { 0x06, 2, "STATUS", FIELDS(status_fields) },
    { 0x08, 1, "REVISION_ID", NULL, 0 }, { 0x09, 1, "PROG_IF", NULL, 0 },
    { 0x0A, 1, "SUBCLASS", NULL, 0 }, { 0x0B, 1, "BASE_CLASS", NULL, 0 },
    { 0x0C, 1, "CACHE_LINE_SIZE", NULL, 0 }, { 0x0D, 1, "LATENCY_TIMER", NULL, 0 },
    { 0x0E, 1, "HEADER_TYPE", NULL, 0 }, { 0x0F, 1, "BIST", NULL, 0 },
    { 0x34, 1, "CAP_PTR", NULL, 0 }, { 0x3C, 1, "INT_LINE", NULL, 0 },
    { 0x3D, 1, "INT_PIN", NULL, 0 },
};
static const cfg_name hdr_type0[] = {
    { 0x10, 4, "BAR0", NULL, 0 }, { 0x14, 4, "BAR1", NULL, 0 }, { 0x18, 4, "BAR2", NULL, 0 },
    { 0x1C, 4, "BAR3", NULL, 0 }, { 0x20, 4, "BAR4", NULL, 0 }, { 0x24, 4, "BAR5", NULL, 0 },
    { 0x28, 4, "CARDBUS_CIS", NULL, 0 }, { 0x2C, 2, "SUBSYS_VENDOR_ID", NULL, 0 },
    { 0x2E, 2, "SUBSYS_ID", NULL, 0 }, { 0x30, 4, "EXP_ROM_BAR", NULL, 0 },
    { 0x3E, 1, "MIN_GNT", NULL, 0 }, { 0x3F, 1, "MAX_LAT", NULL, 0 },
};
static const cfg_name hdr_type1[] = {
    { 0x10, 4, "BAR0", NULL, 0 }, { 0x14, 4, "BAR1", NULL, 0 },
    { 0x18, 1, "PRIMARY_BUS", NULL, 0 }, { 0x19, 1, "SECONDARY_BUS", NULL, 0 },
    { 0x1A, 1, "SUBORDINATE_BUS", NULL, 0 }, { 0x1B, 1, "SEC_LATENCY_TIMER", NULL, 0 },
    { 0x1C, 1, "IO_BASE", NULL, 0 }, { 0x1D, 1, "IO_LIMIT", NULL, 0 },
    { 0x1E, 2, "SEC_STATUS", FIELDS(status_fields) }, { 0x20, 2, "MEM_BASE", NULL, 0 },
    { 0x22, 2, "MEM_LIMIT", NULL, 0 }, { 0x24, 2, "PREF_MEM_BASE", NULL, 0 },
    { 0x26, 2, "PREF_MEM_LIMIT", NULL, 0 }, { 0x28, 4, "PREF_BASE_UPPER", NULL, 0 },
    { 0x2C, 4, "PREF_LIMIT_UPPER", NULL, 0 }, { 0x30, 2, "IO_BASE_UPPER", NULL, 0 },
    { 0x32, 2, "IO_LIMIT_UPPER", NULL, 0 }, { 0x38, 4, "EXP_ROM_BAR", NULL, 0 },
    { 0x3E, 2, "BRIDGE_CONTROL", NULL, 0 },
};

/* Capability registers, offsets from the capability's start (its ID and NEXT bytes are
 * named for every capability). */
static const cfg_name cap_pm[] = {
    { 2, 2, "PMC", NULL, 0 }, { 4, 2, "PMCSR", NULL, 0 }, { 6, 1, "PMCSR_BSE", NULL, 0 },
    { 7, 1, "DATA", NULL, 0 },
};
static const cfg_name cap_msix[] = {
    { 2, 2, "CTRL", NULL, 0 }, { 4, 4, "TABLE", NULL, 0 }, { 8, 4, "PBA", NULL, 0 },
};
static const cfg_name cap_pcie[] = {
    { 0x02, 2, "CAP", NULL, 0 }, { 0x04, 4, "DEVCAP", NULL, 0 }, { 0x08, 2, "DEVCTL", NULL, 0 },
    { 0x0A, 2, "DEVSTA", NULL, 0 }, { 0x0C, 4, "LNKCAP", NULL, 0 },
    { 0x10, 2, "LNKCTL", NULL, 0 }, { 0x12, 2, "LNKSTA", NULL, 0 },
    { 0x14, 4, "SLTCAP", NULL, 0 }, { 0x18, 2, "SLTCTL", NULL, 0 },
    { 0x1A, 2, "SLTSTA", NULL, 0 }, { 0x1C, 2, "RTCTL", NULL, 0 }, { 0x1E, 2, "RTCAP", NULL, 0 },
    { 0x20, 4, "RTSTA", NULL, 0 }, { 0x24, 4, "DEVCAP2", NULL, 0 },
    { 0x28, 2, "DEVCTL2", NULL, 0 }, { 0x2A, 2, "DEVSTA2", NULL, 0 },
    { 0x2C, 4, "LNKCAP2", NULL, 0 }, { 0x30, 2, "LNKCTL2", NULL, 0 },
    { 0x32, 2, "LNKSTA2", NULL, 0 },
};
static const cfg_name cap_ssvid[] = {
    { 4, 2, "SSVID", NULL, 0 }, { 6, 2, "SSID", NULL, 0 },
};
static const cfg_name cap_sata[] = {
    { 2, 2, "SATACR0", NULL, 0 }, { 4, 4, "SATACR1", NULL, 0 },
};
static const cfg_name cap_vendor[] = { { 2, 1, "LEN", NULL, 0 } };

/* A table being built: its entries and their names, side by side. */
typedef struct gen {
    uam_reg  *regs;
    char    (*names)[NAME_LEN];
    unsigned  n, cap;
    uint64_t  hash;        /* hash-only pass: no entries, the hash of what they would be */
    bool      count_only;
    uint8_t   used[UAM_PCI_CFG_SIZE / 8];   /* the current function's named bytes */
} gen;

static void gen_hash(gen *g, uint64_t x)
{
    g->hash = (g->hash ^ x) * UINT64_C(0x100000001B3);
}

/* One register at `at` in the device's region, configuration offset `off`. */
static void gen_add(gen *g, uint32_t at, unsigned off, unsigned width, const char *pfx,
                    const char *mid, const char *name, const uam_field *f, unsigned nf)
{
    if (off + width > UAM_PCI_CFG_SIZE)
        return;
    for (unsigned b = off; b < off + width; b++)
        if (g->used[b / 8] & (1u << (b % 8)))
            return;
    for (unsigned b = off; b < off + width; b++)
        g->used[b / 8] |= (uint8_t)(1u << (b % 8));
    if (g->count_only) {
        gen_hash(g, (uint64_t)at << 8 | width);
        gen_hash(g, (uint64_t)(uintptr_t)name ^ (uint64_t)(uintptr_t)mid);
        g->n++;
        return;
    }
    if (g->n == g->cap) {
        unsigned c = g->cap ? 2 * g->cap : 64;
        uam_reg *r = realloc(g->regs, c * sizeof(*r));
        if (r)
            g->regs = r;
        char (*nm)[NAME_LEN] = realloc(g->names, c * sizeof(*nm));
        if (nm)
            g->names = nm;
        if (!r || !nm || g->n >= 0xFFFF)
            return;
        g->cap = c;
    }
    snprintf(g->names[g->n], NAME_LEN, "%s%s%s", pfx, mid ? mid : "", name);
    g->regs[g->n++] = (uam_reg){ .off = at, .width = (uint8_t)width, .fields = f,
                                 .nfields = (uint8_t)nf };
}

static void gen_list(gen *g, uint32_t base, unsigned cap, const char *pfx, const char *mid,
                     const cfg_name *l, unsigned n, unsigned lo, unsigned hi)
{
    for (unsigned k = 0; k < n; k++) {
        const unsigned off = cap + l[k].off;
        if (off >= lo && off + l[k].width <= hi)
            gen_add(g, base + off - lo, off, l[k].width, pfx, mid, l[k].name, l[k].fields,
                    l[k].nfields);
    }
}

/* The function's own name for instance i of r: "NAME", or "NAME[i]" with the index before
 * the first '.'; false when it is longer than OWN_NAME_MAX. */
static bool own_name(char *buf, size_t n, const uam_reg *r, unsigned i)
{
    const char *dot = strchr(r->name, '.');
    int k;
    if (r->count <= 1)
        k = snprintf(buf, n, "%s", r->name);
    else if (dot)
        k = snprintf(buf, n, "%.*s[%u]%s", (int)(dot - r->name), r->name, i, dot);
    else
        k = snprintf(buf, n, "%s[%u]", r->name, i);
    return k > 0 && (unsigned)k <= OWN_NAME_MAX;
}

/* The function's own registers (its ops' `names`) in [lo, hi), before the bus's. */
static void gen_own(gen *g, const uam_pci_func *f, uint32_t base, const char *pfx,
                    unsigned lo, unsigned hi)
{
    const uam_reg_table *t = f->ops ? f->ops->names : NULL;
    if (!t)
        return;
    for (unsigned e = 0; e < t->nregs; e++) {
        const uam_reg *r = &t->regs[e];
        const unsigned cnt = r->count > 1 ? r->count : 1;
        for (unsigned i = 0; i < cnt; i++) {
            const unsigned off = r->off + i * r->stride;
            char nm[OWN_NAME_MAX + 1];
            if (off < lo || off + r->width > hi || !own_name(nm, sizeof(nm), r, i))
                continue;
            if (g->count_only)
                gen_hash(g, (uint64_t)(uintptr_t)r);
            gen_add(g, base + off - lo, off, r->width, pfx, NULL, nm, r->fields, r->nfields);
        }
    }
}

/* The registers of f whose configuration offsets lie in [lo, hi), at base + (off - lo). */
static void gen_func(gen *g, const uam_pci_func *f, uint32_t base, const char *pfx,
                     unsigned lo, unsigned hi)
{
    const uint8_t *c = f->cfg;
    memset(g->used, 0, sizeof(g->used));
    gen_own(g, f, base, pfx, lo, hi);
    gen_list(g, base, 0, pfx, NULL, hdr_common, UAM_ARRAY_LEN(hdr_common), lo, hi);
    const unsigned type = c[UAM_PCI_HEADER] & 0x7F;
    if (type == 0)
        gen_list(g, base, 0, pfx, NULL, hdr_type0, UAM_ARRAY_LEN(hdr_type0), lo, hi);
    else if (type == 1)
        gen_list(g, base, 0, pfx, NULL, hdr_type1, UAM_ARRAY_LEN(hdr_type1), lo, hi);
    if (!(c[UAM_PCI_STATUS] & UAM_PCI_STATUS_CAPS))
        return;
    bool pcie = false;
    unsigned p = c[UAM_PCI_CAP_PTR] & 0xFC;
    for (unsigned k = 0; k < 48 && p >= 0x40 && p < 0x100; k++, p = c[p + 1] & 0xFC) {
        const unsigned id = c[p];
        const char *mid;
        char other[12];
        const cfg_name *l = NULL;
        unsigned n = 0;
        cfg_name msi[6];
        switch (id) {
        case UAM_PCI_CAP_PM:     mid = "PM."; l = cap_pm; n = UAM_ARRAY_LEN(cap_pm); break;
        case UAM_PCI_CAP_VENDOR: mid = "VNDR."; l = cap_vendor; n = 1; break;
        case UAM_PCI_CAP_SSVID:  mid = "SSVID."; l = cap_ssvid; n = 2; break;
        case UAM_PCI_CAP_SATA:   mid = "SATA."; l = cap_sata; n = 2; break;
        case UAM_PCI_CAP_MSIX:   mid = "MSIX."; l = cap_msix; n = 3; break;
        case UAM_PCI_CAP_PCIE:
            mid = "PCIE.";
            l = cap_pcie;
            n = (c[p + 2] & 0xF) >= 2 ? UAM_ARRAY_LEN(cap_pcie) : 12;
            pcie = true;
            break;
        case UAM_PCI_CAP_MSI: {
            /* Its layout follows its control word: 64-bit addresses, per-vector masks. */
            const unsigned ctl = uam_pci_get(c, p + 2, 2);
            const bool a64 = ctl & 0x80, pvm = ctl & 0x100;
            const unsigned d = a64 ? 0x0C : 0x08;
            mid = "MSI.";
            msi[n++] = (cfg_name){ 2, 2, "CTRL", NULL, 0 };
            msi[n++] = (cfg_name){ 4, 4, "ADDR", NULL, 0 };
            if (a64)
                msi[n++] = (cfg_name){ 8, 4, "ADDR_HI", NULL, 0 };
            msi[n++] = (cfg_name){ (uint16_t)d, 2, "DATA", NULL, 0 };
            if (pvm) {
                msi[n++] = (cfg_name){ (uint16_t)(d + 4), 4, "MASK", NULL, 0 };
                msi[n++] = (cfg_name){ (uint16_t)(d + 8), 4, "PENDING", NULL, 0 };
            }
            l = msi;
            break;
        }
        default:
            snprintf(other, sizeof(other), "CAP_%02X.", id);
            mid = other;
            break;
        }
        const cfg_name hdr[] = { { 0, 1, "ID", NULL, 0 }, { 1, 1, "NEXT", NULL, 0 } };
        if (g->count_only)
            gen_hash(g, (uint64_t)p << 8 | id);
        gen_list(g, base, p, pfx, mid, hdr, 2, lo, hi);
        gen_list(g, base, p, pfx, mid, l, n, lo, hi);
    }
    /* PCI Express extended capabilities: each one's header. */
    p = 0x100;
    for (unsigned k = 0; pcie && k < 64 && p >= 0x100 && p < UAM_PCI_CFG_SIZE; k++) {
        const uint32_t h = uam_pci_get(c, p, 4);
        if (h == 0 || h == 0xFFFFFFFFu)
            break;
        char mid[16];
        snprintf(mid, sizeof(mid), "ECAP_%04X.", (unsigned)(h & 0xFFFF));
        if (g->count_only)
            gen_hash(g, (uint64_t)p << 32 | h);
        const cfg_name hdr[] = { { 0, 4, "HEADER", NULL, 0 } };
        gen_list(g, base, p, pfx, mid, hdr, 1, lo, hi);
        p = (h >> 20) & 0xFFC;
    }
}

/* Whether f has a PCI Express capability, and so extended configuration space. */
static bool has_pcie(const uam_pci_func *f)
{
    const uint8_t *c = f->cfg;
    if (!(c[UAM_PCI_STATUS] & UAM_PCI_STATUS_CAPS))
        return false;
    unsigned p = c[UAM_PCI_CAP_PTR] & 0xFC;
    for (unsigned k = 0; k < 48 && p >= 0x40 && p < 0x100; k++, p = c[p + 1] & 0xFC)
        if (c[p] == UAM_PCI_CAP_PCIE)
            return true;
    return false;
}

static bool names_refuse(const uam_pci_func *f, const uam_reg_table *t, int k,
                         const char *fmt, ...) __attribute__((format(printf, 4, 5)));

/* One line: "registering NAME: names table T[, register K (R)]: REASON". */
static bool names_refuse(const uam_pci_func *f, const uam_reg_table *t, int k,
                         const char *fmt, ...)
{
    char reason[160], who[96] = "";
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(reason, sizeof(reason), fmt, ap);
    va_end(ap);
    if (k >= 0) {
        const char *rn = t->regs[k].name;
        if (rn && *rn)
            snprintf(who, sizeof(who), ", register %d (%s)", k, rn);
        else
            snprintf(who, sizeof(who), ", register %d", k);
    }
    uam_log(UAM_LOG_ERROR, "pci", "registering %s: names table %s%s: %s",
            f->name ? f->name : "?", t->name ? t->name : "", who, reason);
    return false;
}

/* The function's own names (its ops' `names`) as uam/dev/pci.h's "Names" allows them; a
 * refusal logs why. Run by uam_pci_register, never on an access. */
static bool names_ok(const uam_pci_func *f)
{
    const uam_reg_table *t = f->ops ? f->ops->names : NULL;
    if (!t)
        return true;
    if (!t->regs || !t->nregs)
        return names_refuse(f, t, -1, "no registers");
    if (t->flags != UAM_REGS_DESCRIBE)
        return names_refuse(f, t, -1, "is not names-only (flags 0x%x, not UAM_REGS_DESCRIBE "
                            "alone)", t->flags);
    if (t->other_read || t->other_write || t->after || t->save || t->nsave || t->restored
        || t->reset || t->unlisted != UAM_REGS_RAZ_WI)
        return names_refuse(f, t, -1, "has callbacks, a save layout or an unlisted rule "
                            "(a function's names name, they never serve)");
    const unsigned size = has_pcie(f) ? UAM_PCI_CFG_SIZE : 0x100;
    uint8_t used[UAM_PCI_CFG_SIZE / 8] = { 0 };
    for (unsigned k = 0; k < t->nregs; k++) {
        const uam_reg *r = &t->regs[k];
        const int K = (int)k;
        if (!r->name || !*r->name)
            return names_refuse(f, t, K, "has no name");
        if (r->width != 1 && r->width != 2 && r->width != 4)
            return names_refuse(f, t, K, "width %u is not 1, 2 or 4", r->width);
        if (r->store != UAM_REG_NONE || r->swidth || r->slsb || r->sstride || r->at)
            return names_refuse(f, t, K, "has storage (the configuration space is the "
                                "bus's)");
        if (r->flags || r->cond.width || r->bank.width || r->index.width || r->window
            || r->alias)
            return names_refuse(f, t, K, "has flags, a condition, a bank, a window or an "
                                "alias");
        if (r->read || r->peek || r->write)
            return names_refuse(f, t, K, "has callbacks");
        if (r->reset || r->wmask || r->w1c || r->w1s || r->rc || r->sc)
            return names_refuse(f, t, K, "has a reset value or write rules (the masks are "
                                "the function's wmask and w1c)");
        if (r->count == 0xFFFF)
            return names_refuse(f, t, K, "count 65535 is reserved");
        const unsigned cnt = r->count > 1 ? r->count : 1;
        if (cnt > 1 && r->stride < r->width)
            return names_refuse(f, t, K, "stride %u is less than its width %u", r->stride,
                                r->width);
        for (unsigned fl = 0; fl < r->nfields; fl++) {
            const uam_field *fd = r->fields ? &r->fields[fl] : NULL;
            if (!fd || !fd->name || !fd->bits || fd->lsb + fd->bits > 8u * r->width)
                return names_refuse(f, t, K, "field %u lies outside its %u bits or has no "
                                    "name", fl, 8u * r->width);
        }
        char nm[OWN_NAME_MAX + 1];
        for (unsigned i = 0; i < cnt; i++) {
            const uint64_t off = r->off + (uint64_t)i * r->stride;
            if (!own_name(nm, sizeof(nm), r, i))
                return names_refuse(f, t, K, "name is longer than %u characters",
                                    OWN_NAME_MAX);
            if (off + r->width > size)
                return names_refuse(f, t, K, "%s at 0x%llx reaches past the function's "
                                    "0x%x-byte configuration space%s", nm,
                                    (unsigned long long)off, size,
                                    size == 0x100 ? " (no PCI Express capability)" : "");
            if (off / 4 != (off + r->width - 1) / 4)
                return names_refuse(f, t, K, "%s at 0x%llx crosses a dword boundary", nm,
                                    (unsigned long long)off);
            for (uint64_t b = off; b < off + r->width; b++) {
                if (used[b / 8] & (1u << (b % 8)))
                    return names_refuse(f, t, K, "%s overlaps another register of the "
                                        "table at 0x%llx", nm, (unsigned long long)b);
                used[b / 8] |= (uint8_t)(1u << (b % 8));
            }
        }
    }
    return true;
}

/* A built table: entries with their names, the table that holds them. */
typedef struct pci_table {
    uam_reg_table t;
    gen           g;
} pci_table;

typedef struct pci_names {
    pci_table cam[2], ecam[2];
    unsigned  cam_at, ecam_at;
    uint64_t  ecam_hash;
    bool      ecam_built;
} pci_names;

static void table_free(pci_table *t)
{
    free(t->g.regs);
    free(t->g.names);
    memset(t, 0, sizeof(*t));
}

/* Start building into t (its entries kept for reuse). */
static void table_begin(pci_table *t)
{
    t->g.n = 0;
    t->g.count_only = false;
}

static bool table_end(pci_table *t, const char *name)
{
    for (unsigned k = 0; k < t->g.n; k++)
        t->g.regs[k].name = t->g.names[k];
    t->t = (uam_reg_table){ .name = name, .regs = t->g.regs, .nregs = (uint16_t)t->g.n,
                            .flags = UAM_REGS_DESCRIBE };
    return t->g.n > 0;
}

static pci_names *names_of(const uam_pci_bus *cpb)
{
    uam_pci_bus *pb = (uam_pci_bus *)(uintptr_t)cpb;
    if (!pb->names)
        pb->names = calloc(1, sizeof(*pb->names));
    return pb->names;
}

static void bdf(char *buf, size_t n, unsigned bus, unsigned devfn, const char *pre)
{
    snprintf(buf, n, "%s%02x:%02x.%x:", pre, bus, devfn >> 3, devfn & 7);
}

static const uam_field addr_fields[] = {
    { "REGISTER", 2, 6 }, { "FUNCTION", 8, 3 }, { "DEVICE", 11, 5 }, { "BUS", 16, 8 },
    { "ENABLE", 31, 1 },
};

/* The bytes of the dword at reg no name covers: their offsets ("+0x91"), or the dword's
 * when none is named. */
static void gen_gaps(gen *g, const char *pfx, unsigned reg)
{
    unsigned free_bytes = 0;
    for (unsigned b = reg; b < reg + 4; b++)
        free_bytes += !(g->used[b / 8] & (1u << (b % 8)));
    for (unsigned b = reg; b < reg + 4; b++) {
        if (g->used[b / 8] & (1u << (b % 8)))
            continue;
        char off[8];
        snprintf(off, sizeof(off), "+0x%02x", free_bytes == 4 ? reg : b);
        gen_add(g, 4 + b - reg, b, free_bytes == 4 ? 4 : 1, pfx, NULL, off, NULL, 0);
        if (free_bytes == 4)
            break;
    }
}

static bool cam_regs(const uam_device *d, uam_reg_view *v)
{
    uam_pci_bus *pb = UAM_CONTAINER_OF(d, uam_pci_bus, cam);
    pci_names *nm = names_of(pb);
    if (!nm)
        return false;
    pci_table *t = &nm->cam[nm->cam_at ^= 1];
    table_begin(t);
    gen *g = &t->g;
    memset(g->used, 0, sizeof(g->used));
    /* CONFIG_ADDRESS: only a dword access reaches it; with a device passed narrower ones
     * (a reset-control register at the next port), its first byte alone is named. */
    if (pb->cam_through)
        gen_add(g, 0, 0, 1, "", NULL, "CONFIG_ADDRESS", NULL, 0);
    else
        gen_add(g, 0, 0, 4, "", NULL, "CONFIG_ADDRESS", FIELDS(addr_fields));
    const uint32_t a = pb->addr;
    const uam_pci_func *f = (a & 0x80000000u) ? find(pb, (a >> 16) & 0xFF, (a >> 8) & 0xFF)
                                               : NULL;
    if (!f) {
        memset(g->used, 0, sizeof(g->used));
        gen_add(g, 4, 0, 4, "", NULL, "CONFIG_DATA", NULL, 0);
    } else {
        const unsigned reg = a & 0xFC;
        char pfx[40];
        bdf(pfx, sizeof(pfx), (a >> 16) & 0xFF, (a >> 8) & 0xFF, "CONFIG_DATA:");
        gen_func(g, f, 4, pfx, reg, reg + 4);
        gen_gaps(g, pfx, reg);
    }
    if (!table_end(t, "pci-cam"))
        return false;
    v->table = &t->t;
    return true;
}


/* Every function a configuration cycle reaches now, at its ECAM offset. */
static void gen_ecam(gen *g, const uam_pci_bus *pb)
{
    for (const uam_pci_func *f = pb->funcs; f; f = f->next) {
        const int bus = func_bus(f);
        if (bus < 0)
            continue;
        char pfx[24];
        bdf(pfx, sizeof(pfx), (unsigned)bus, f->devfn, "");
        gen_func(g, f, (uint32_t)bus << 20 | f->devfn << 12, pfx, 0, UAM_PCI_CFG_SIZE);
    }
}

static bool ecam_regs(const uam_device *d, uam_reg_view *v)
{
    uam_pci_bus *pb = UAM_CONTAINER_OF(d, uam_pci_bus, ecam);
    pci_names *nm = names_of(pb);
    if (!nm)
        return false;
    gen *h = calloc(1, sizeof(*h));
    if (!h)
        return false;
    h->count_only = true;
    h->hash = UINT64_C(0xCBF29CE484222325);
    gen_ecam(h, pb);
    const uint64_t hash = h->hash;
    free(h);
    if (!nm->ecam_built || hash != nm->ecam_hash) {
        pci_table *t = &nm->ecam[nm->ecam_at ^= 1];
        table_begin(t);
        gen_ecam(&t->g, pb);
        table_end(t, "pci-ecam");
        nm->ecam_hash = hash;
        nm->ecam_built = true;
    }
    pci_table *t = &nm->ecam[nm->ecam_at];
    if (!t->t.nregs)
        return false;
    v->table = &t->t;
    return true;
}

static void bus_destroy(uam_brick *brick)
{
    uam_pci_bus *pb = from_cam(uam_device_of(brick));
    if (!pb->names)
        return;
    for (unsigned k = 0; k < 2; k++) {
        table_free(&pb->names->cam[k]);
        table_free(&pb->names->ecam[k]);
    }
    free(pb->names);
    pb->names = NULL;
}

/* The bus's destroy frees only the names tools asked for; each function's model frees
 * what its function holds (uam_pci_func_fini). */
static const uam_device_ops cam_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pci,host-cam", .reset = bus_reset,
               .save = bus_save, .restore = bus_restore, .destroy = bus_destroy },
    .impl_min = 1, .impl_max = 4, .read = cam_read, .write = cam_write, .regs = cam_regs,
};
static const uam_device_ops ecam_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "pci,host-ecam", .flags = UAM_BRICK_STATELESS },
    .impl_min = 1, .impl_max = 4, .read = ecam_read, .write = ecam_write, .regs = ecam_regs,
};

uam_pci_bus *uam_pci_bus_create(uam_machine *m, const char *name, uam_space *sys,
                                 uint64_t io_base)
{
    uam_pci_bus *pb = uam_device_new(m, name, sizeof(*pb), &cam_ops);
    if (!pb)
        return NULL;
    uam_device_init(&pb->ecam, &ecam_ops, uam_brick_name(&pb->cam.brick));
    pb->sys = sys;
    pb->io_base = io_base;
    static const char *const names[4] = { "inta", "intb", "intc", "intd" };
    for (unsigned k = 0; k < 4; k++) {
        uam_signal_init(&pb->intx_line[k]);
        uam_line_out(&pb->cam.brick, names[k], &pb->intx_line[k]);
    }
    uam_pci_need_intx(&pb->cam.brick, "intx", &pb->intx, 0);
    uam_pci_need_msi(&pb->cam.brick, "msi", &pb->msi, 0);
    return pb;
}

uam_device *uam_pci_bus_device(uam_pci_bus *pb) { return &pb->cam; }
uam_device *uam_pci_cam(uam_pci_bus *pb)        { return &pb->cam; }
uam_device *uam_pci_ecam(uam_pci_bus *pb)       { return &pb->ecam; }

uam_pci_bus *uam_pci_bus_of(uam_device *cam)
{
    /* cam comes first */
    return cam && cam->brick.type == &cam_ops.brick ? (uam_pci_bus *)cam : NULL;
}

void uam_pci_cam_passthrough(uam_pci_bus *pb, uam_device *dev)
{
    pb->cam_through = dev;
}
