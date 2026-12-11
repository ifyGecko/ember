/*
 * test_device_pins.c - Device pins: what every stock device with registers does, hashed.
 *
 * Each case places one device configuration (with the views and partners it needs) on a
 * sealed machine of its own and drives it through a fixed script, through the bus as a
 * guest's loads and stores reach it (uam_bus_read, uam_bus_write; never a debugger's
 * access): every register of its list at every access size, aligned and not, each byte
 * order; the offsets no register holds; the case's own scenario (input pushed into its
 * backends, time advanced, its ports called); a snapshot, a system reset, the snapshot
 * restored. Everything that comes back is an event: the value and status of each access,
 * every level an output line takes, every port call either way, the bytes a backend is
 * handed, writes to a disk, the DMA memory, the time, and the bytes of every save record
 * taken along the way. The events of one group of the script (a register, a scenario
 * phase) hash to one line of tests/unit/device_pins.txt:
 *
 *     case group events hash
 *
 * The groups after power-on run twice, each time on a fresh machine: once with every access
 * in its region's own byte order (groups named NAME@le or NAME@be after it), once in the
 * other order. Both passes run for every case: a two-, four- or eight-byte access joins
 * byte registers in the access's order too. A scenario's accesses carry their values
 * swapped in the second pass, so that the device sees what the scenario means; the sweep's
 * do not. Events an access causes (a line it moves, bytes it sends) come before the access
 * itself. No host time, host float, host file or environment shapes an event.
 *
 * Checked besides the file: every case runs twice in fresh worlds and must give the same
 * hashes (else it is nondeterministic, which is reported as such); after each group the
 * records are restored into a twin machine the script never drives, which must save the
 * same bytes again; the records after the snapshot is restored must equal those taken
 * with it. Peek is not pinned.
 *
 *   test_device_pins PINS                 check every case against PINS (the meson test)
 *   test_device_pins --write FILE         run every case, write FILE (a new pin file)
 *   test_device_pins --dump FILE [CASE]   write every event of every case (or CASE) as text
 *   test_device_pins --list [CASE]        print what each case's script touches
 *
 * The pin file is only ever rewritten by hand with --write, and only by a change that is
 * meant to move a device. A failure names the case, the group, both event counts and both
 * hashes, and marks the first mismatch of its case: state flows from group to group, so
 * the first is the one to look at. To see what moved, run --dump OUT CASE on this build
 * and on the one the pins were written on, and diff the two.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/blockdev.h"
#include "uam/chardev.h"
#include "uam/host.h"
#include "uam/netdev.h"
#include "uam/snapshot.h"
#include "uam/bus.h"
#include "uam/sched.h"
#include "uam/isa/arm.h"
#include "uam/isa/avr32.h"
#include "uam/isa/mcs51.h"
#include "uam/isa/mips32.h"
#include "uam/isa/mips32_port.h"
#include "uam/isa/riscv.h"
#include "uam/isa/x86.h"
#include "uam/isa/xtensa.h"
#include "uam/isa/z80.h"
#include "uam/dev/acpi_pm.h"
#include "uam/dev/ahci.h"
#include "uam/dev/apic.h"
#include "uam/dev/avr32_intc.h"
#include "uam/dev/clint.h"
#include "uam/dev/fdc.h"
#include "uam/dev/gic.h"
#include "uam/dev/gptimer.h"
#include "uam/dev/hpet.h"
#include "uam/dev/i8042.h"
#include "uam/dev/i8237.h"
#include "uam/dev/i8254.h"
#include "uam/dev/i8259.h"
#include "uam/dev/ide.h"
#include "uam/dev/ipi.h"
#include "uam/dev/lpt.h"
#include "uam/dev/mc146818.h"
#include "uam/dev/mcs51_port.h"
#include "uam/dev/mcs51_serial.h"
#include "uam/dev/mcs51_timer.h"
#include "uam/dev/nvme.h"
#include "uam/dev/pc_misc.h"
#include "uam/dev/pci.h"
#include "uam/dev/pic32_intc.h"
#include "uam/dev/plic.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/vga.h"
#include "uam/dev/virtio_net.h"
#include "uam/dev/z80_ctc.h"
#include "ext_id.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

/* ---- the script's vocabulary -------------------------------------------------------- */

enum { RD = 1, WR = 2, RW = 3 };

/* A register: where the guest finds it, and how many there are. An array's instances are
 * `stride` bytes apart; a register behind an index (a window) is selected by writing
 * ix_val + i * ix_step to the index register first. With `every`, every instance is
 * visited, each with one read and one write (plain storage behind a window). */
typedef struct reg {
    const char *name;
    uint32_t    off;
    uint8_t     width, region, dir, ix, every;
    uint16_t    count;
    uint32_t    stride;
    uint32_t    ix_off;
    uint8_t     ix_region, ix_width;
    uint32_t    ix_val, ix_step;
} reg;

#define REG(n, o, w, d, ...)  { .name = n, .off = o, .width = w, .dir = d, __VA_ARGS__ }
#define AT(r)                 .region = (r)
#define ARR(n, s)             .count = (n), .stride = (s)
#define WIN(r, o, w, v)       .ix = 1, .ix_region = (r), .ix_off = (o), .ix_width = (w), .ix_val = (v)
#define STEP(s)               .ix_step = (s)
#define EVERY                 .every = 1

#define MAX_REGIONS 16
#define MAX_BRICKS  32
#define MAX_LINES   160
#define MAX_PORTS   48
#define MAX_BLK     4
#define MAX_REC     16

typedef struct region {
    uam_device *dev;
    uint64_t    base, size;
    unsigned    endian;     /* the mapping's override (0: the device's order) */
    const char *name;
    bool        by_case;    /* placed by the case's own setup (a PCI BAR) */
} region;

struct pm;

/* A port end of the case and the test's end joined to it. */
typedef struct portrec {
    struct pm           *p;
    char                 path[64];
    const uam_port_type *type;
    bool                 offer;        /* the case's end offers: the script calls it */
    uam_port_ref         ref;          /* the test's needing end, for an offer */
    unsigned             k;
} portrec;

/* A disk in memory: a fixed pattern, the sectors written kept in lba order. */
typedef struct tblk {
    uam_blockdev bd;
    struct pm   *p;
    unsigned     n, cap;
    uint64_t    *lba;
    uint8_t     *data;
} tblk;

typedef struct cx cx;

/* One machine of a case: A, which the script drives, or its twin B. */
typedef struct pm {
    cx          *c;            /* NULL: the twin, which records nothing */
    uam_machine *m;
    uam_bus     *bus;
    uam_sched   *sched;
    region       reg[MAX_REGIONS];
    unsigned     nreg;
    uam_device  *view[8];      /* register views placed in no machine */
    unsigned     nview;
    uam_brick   *brick[MAX_BRICKS];   /* the case's bricks, in the order placed */
    unsigned     nbrick;
    uam_brick   *saving[MAX_BRICKS];
    unsigned     nsaving;
    char         line[MAX_LINES][64];
    unsigned     nline;
    portrec      port[MAX_PORTS];
    unsigned     nport;
    uam_chardev *cd[4];
    unsigned     ncd;
    uam_netdev  *nd[2];
    tblk        *blk[MAX_BLK];
    unsigned     nblk;
    uint64_t     ram_base, ram_size;   /* DMA memory (0: none) */
    void        *h[8];         /* the case's handles */
    uint64_t     k[4];         /* the case's parameters */
} pm;

typedef struct pin_case {
    const char    *name;
    const uam_isa *isa;
    void         (*build)(pm *p);
    void         (*setup)(cx *c);      /* config accesses before the device is reachable */
    const reg     *regs;
    unsigned       nregs;
    void         (*phases)(cx *c);
} pin_case;

typedef struct result {
    unsigned  ci;
    char      group[64];
    unsigned  count;
    uint64_t  hash;
} result;

typedef struct record {
    char     name[64];
    uint8_t *data;
    size_t   len;
} record;

struct cx {
    const pin_case *pc;
    unsigned        ci;
    pm              a, b;
    unsigned        pass;          /* 0: each region's own byte order; 1: the other */
    bool            quiet;         /* events are not recorded (a pass's repeated setup) */
    char            group[64];
    bool            open;
    unsigned        count;
    uint64_t        hash;
    result         *res;
    unsigned        nres, capres;
    FILE           *dump;
    record          snap[MAX_REC];
    unsigned        nsnap;
    /* --list */
    bool            listing;
    unsigned        lsizes[2];     /* sizes read, written (bit n: 1 << n bytes) */
    unsigned        lmis[2];
    unsigned        lops[2];
};

/* ---- events -------------------------------------------------------------------------- */

static void fnv(cx *c, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++) {
        c->hash ^= b[i];
        c->hash *= UINT64_C(0x100000001b3);
    }
}

static void h_u64(cx *c, uint64_t v)
{
    uint8_t b[8];
    for (unsigned i = 0; i < 8; i++)
        b[i] = (uint8_t)(v >> (8 * i));
    fnv(c, b, 8);
}

static void h_bytes(cx *c, const void *p, size_t n)
{
    h_u64(c, n);
    fnv(c, p, n);
}

static void h_str(cx *c, const char *s) { h_bytes(c, s, strlen(s)); }

static bool rec_on(cx *c) { return c && c->open && !c->quiet; }

static void ev_tag(cx *c, char tag)
{
    uint8_t t = (uint8_t)tag;
    fnv(c, &t, 1);
    c->count++;
}

static void dump_hex(FILE *f, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        fprintf(f, "%02x", b[i]);
}

static void dump_head(cx *c, const char *kind)
{
    fprintf(c->dump, "%s %s %s", c->pc->name, c->group, kind);
}

static const char *status_name(uam_status st)
{
    switch (st) {
    case UAM_OK: return "ok";
    default: {
        static char b[16];
        snprintf(b, sizeof(b), "st%d", (int)st);
        return b;
    }
    }
}

static void ev_access(cx *c, bool write, unsigned size, unsigned ri, uint64_t off, bool be,
                      uint64_t wval, uam_status st, uint64_t rval)
{
    if (!rec_on(c))
        return;
    ev_tag(c, 'A');
    h_u64(c, write);
    h_u64(c, size);
    h_u64(c, off);
    h_u64(c, ri);
    h_u64(c, be);
    h_u64(c, write ? wval : 0);
    h_u64(c, (uint64_t)(int64_t)st);
    if (!write && st == UAM_OK)
        h_u64(c, rval);
    if (c->dump) {
        dump_head(c, "access");
        fprintf(c->dump, " %c %u r%u+0x%llx %s", write ? 'w' : 'r', size, ri,
                (unsigned long long)off, be ? "be" : "le");
        if (write)
            fprintf(c->dump, " 0x%llx", (unsigned long long)wval);
        fprintf(c->dump, " %s", status_name(st));
        if (!write && st == UAM_OK)
            fprintf(c->dump, " 0x%llx", (unsigned long long)rval);
        fputc('\n', c->dump);
    }
}

static void ev_line(cx *c, const char *path, int level)
{
    if (!rec_on(c))
        return;
    ev_tag(c, 'L');
    h_str(c, path);
    h_u64(c, (uint64_t)level);
    if (c->dump) {
        dump_head(c, "line");
        fprintf(c->dump, " %s %d\n", path, level);
    }
}

/* A port call either way, or a call the script makes into a device's API: its name, its
 * arguments and what it returned. */
static void ev_call(cx *c, char tag, const char *path, const uint64_t *args, unsigned n,
                    uint64_t reply)
{
    if (!rec_on(c))
        return;
    ev_tag(c, tag);
    h_str(c, path);
    h_u64(c, n);
    for (unsigned i = 0; i < n; i++)
        h_u64(c, args[i]);
    h_u64(c, reply);
    if (c->dump) {
        dump_head(c, tag == 'P' ? "port" : "call");
        fprintf(c->dump, " %s", path);
        for (unsigned i = 0; i < n; i++)
            fprintf(c->dump, " 0x%llx", (unsigned long long)args[i]);
        fprintf(c->dump, " -> 0x%llx\n", (unsigned long long)reply);
    }
}

static void ev_bytes(cx *c, char tag, const char *kind, const char *name, const uint8_t *b,
                     size_t n, uint64_t extra)
{
    if (!rec_on(c))
        return;
    ev_tag(c, tag);
    h_str(c, name);
    h_bytes(c, b, n);
    h_u64(c, extra);
    if (c->dump) {
        dump_head(c, kind);
        fprintf(c->dump, " %s %zu ", name, n);
        dump_hex(c->dump, b, n);
        fprintf(c->dump, " %llu\n", (unsigned long long)extra);
    }
}

static uint64_t fnv_of(const uint8_t *b, size_t n)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < n; i++) {
        h ^= b[i];
        h *= UINT64_C(0x100000001b3);
    }
    return h;
}

static void ev_u64s(cx *c, char tag, const char *kind, const char *name, const uint64_t *v,
                    unsigned n)
{
    if (!rec_on(c))
        return;
    ev_tag(c, tag);
    h_str(c, name);
    for (unsigned i = 0; i < n; i++)
        h_u64(c, v[i]);
    if (c->dump) {
        dump_head(c, kind);
        fprintf(c->dump, " %s", name);
        for (unsigned i = 0; i < n; i++)
            fprintf(c->dump, " 0x%llx", (unsigned long long)v[i]);
        fputc('\n', c->dump);
    }
}

static void ev_shape(cx *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void ev_shape(cx *c, const char *fmt, ...)
{
    if (!rec_on(c))
        return;
    char t[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof(t), fmt, ap);
    va_end(ap);
    ev_tag(c, 'S');
    h_str(c, t);
    if (c->dump) {
        dump_head(c, "shape");
        fprintf(c->dump, " %s\n", t);
    }
}

/* ---- groups -------------------------------------------------------------------------- */

static uint64_t now_of(pm *p) { return uam_sched_now(p->sched); }
static unsigned order_of(cx *c, unsigned ri);

static void group_begin(cx *c, const char *name, bool ordered)
{
    snprintf(c->group, sizeof(c->group), "%s%s", name,
             !ordered ? "" : order_of(c, 0) == UAM_ACC_BE ? "@be" : "@le");
    c->open = true;
    c->count = 0;
    c->hash = UINT64_C(0xcbf29ce484222325);
    uint64_t t = now_of(&c->a);
    ev_u64s(c, 'T', "time", "now", &t, 1);
}

static void group_end(cx *c)
{
    c->open = false;
    if (c->quiet)
        return;
    if (c->nres == c->capres) {
        c->capres = c->capres ? 2 * c->capres : 256;
        c->res = realloc(c->res, c->capres * sizeof(*c->res));
        if (!c->res) {
            fprintf(stderr, "FAIL: out of memory\n");
            exit(1);
        }
    }
    result *r = &c->res[c->nres++];
    r->ci = c->ci;
    snprintf(r->group, sizeof(r->group), "%s", c->group);
    r->count = c->count;
    r->hash = c->hash;
}

/* ---- the bus ------------------------------------------------------------------------- */

static unsigned own_order(const region *r)
{
    unsigned e = r->endian ? r->endian : uam_device_ops_of(r->dev)->endian;
    return e == UAM_ACC_BE ? UAM_ACC_BE : UAM_ACC_LE;
}

static unsigned order_of(cx *c, unsigned ri)
{
    unsigned o = own_order(&c->a.reg[ri]);
    return c->pass ? (o == UAM_ACC_BE ? UAM_ACC_LE : UAM_ACC_BE) : o;
}

static uint64_t size_mask(unsigned size)
{
    return size >= 8 ? ~UINT64_C(0) : (UINT64_C(1) << (8 * size)) - 1;
}

static uint64_t bswap(uint64_t v, unsigned size)
{
    uint64_t r = 0;
    for (unsigned i = 0; i < size; i++)
        r |= ((v >> (8 * i)) & 0xFF) << (8 * (size - 1 - i));
    return r;
}

static void list_note(cx *c, bool write, unsigned size, bool misaligned)
{
    if (!c->listing)
        return;
    unsigned s = size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3;
    c->lsizes[write] |= 1u << s;
    if (misaligned)
        c->lmis[write] |= 1u << s;
    c->lops[write]++;
}

/* An access in the pass's byte order, as the bus answers it; the value as on the bus. */
static uint64_t raw(cx *c, bool write, unsigned ri, uint64_t off, unsigned size, uint64_t val)
{
    pm *p = &c->a;
    unsigned order = order_of(c, ri);
    uint64_t v = 0;
    uam_status st;
    val &= size_mask(size);
    if (write)
        st = uam_bus_write(p->bus, p->reg[ri].base + off, size, order, val);
    else
        st = uam_bus_read(p->bus, p->reg[ri].base + off, size, order, &v);
    ev_access(c, write, size, ri, off, order == UAM_ACC_BE, val, st, v);
    list_note(c, write, size, (off & (size - 1)) != 0);
    return st == UAM_OK ? v : 0;
}

/* A scenario's access: the value as the device's own order has it, swapped on the bus in
 * the pass of the other order, so that a scenario means the same in both passes. */
static uint64_t rd(cx *c, unsigned ri, uint64_t off, unsigned size)
{
    uint64_t v = raw(c, false, ri, off, size, 0);
    return c->pass ? bswap(v, size) : v;
}

static void wr(cx *c, unsigned ri, uint64_t off, unsigned size, uint64_t val)
{
    raw(c, true, ri, off, size, c->pass ? bswap(val & size_mask(size), size) : val);
}

/* Time: forward by `ticks`, the timers due by then fired. */
static void adv(cx *c, uint64_t ticks)
{
    pm *p = &c->a;
    uam_sched_skip_to(p->sched, now_of(p) + ticks);
    while (uam_sched_run_due(p->sched) >= UAM_SCHED_MAX_FIRE)
        ;
}

/* A call into a device's API the script makes, as an event. */
static void note_call(cx *c, const char *name, uint64_t a0, uint64_t a1, uint64_t reply)
{
    uint64_t args[2] = { a0, a1 };
    ev_call(c, 'C', name, args, 2, reply);
}

/* Bytes into a stream backend, as input arriving from the host. */
static size_t push(cx *c, uam_backend *b, const void *data, size_t len)
{
    size_t n = uam_stream_input(b, now_of(&c->a), data, len);
    ev_bytes(c, 'I', "in", b->brick.name, data, len, n);
    return n;
}

/* ---- the test's bricks: line receiver, port ends ------------------------------------- */

static void line_sink(void *ctx, unsigned k, int level)
{
    pm *p = ctx;
    if (p->c && k < p->nline)
        ev_line(p->c, p->line[k], level);
}

static void port_event(portrec *r, const uint64_t *args, unsigned n, uint64_t reply)
{
    if (r->p->c)
        ev_call(r->p->c, 'P', r->path, args, n, reply);
}

static uint32_t rec_ack(void *ctx, unsigned arg)
{
    portrec *r = ctx;
    uint64_t a = arg;
    uint32_t reply = 0x40 + r->k;
    port_event(r, &a, 1, reply);
    return reply;
}

static void rec_notify(void *ctx, uint64_t arg)
{
    port_event(ctx, &arg, 1, 0);
}

static uint64_t rec_value(void *ctx)
{
    portrec *r = ctx;
    uint64_t reply = UINT64_C(0x1234500000) + r->k;
    port_event(r, NULL, 0, reply);
    return reply;
}

static void rec_msg(void *ctx, uint8_t vector, unsigned mode, bool level, uint8_t dest,
                    bool logical)
{
    uint64_t a[5] = { vector, mode, level, dest, logical };
    port_event(ctx, a, 5, 0);
}

static void rec_intx(void *ctx, unsigned slot, unsigned pin, int level)
{
    uint64_t a[3] = { slot, pin, (uint64_t)level };
    port_event(ctx, a, 3, 0);
}

static void rec_msi(void *ctx, uint64_t addr, uint32_t data)
{
    uint64_t a[2] = { addr, data };
    port_event(ctx, a, 2, 0);
}

static unsigned rec_dma(void *ctx, uint8_t *buf, unsigned len, bool *tc)
{
    (void)buf;
    uint64_t a = len;
    if (tc)
        *tc = false;
    port_event(ctx, &a, 1, 0);
    return 0;
}

static void rec_eic(void *ctx, unsigned ripl, unsigned vector, uint32_t offset, unsigned ss)
{
    uint64_t a[4] = { ripl, vector, offset, ss };
    port_event(ctx, a, 4, 0);
}

static const uam_port_irq_ack_ops     rec_ack_ops = { .ack = rec_ack };
static const uam_port_notify_ops      rec_notify_ops = { .notify = rec_notify };
static const uam_port_value_ops       rec_value_ops = { .read = rec_value };
static const uam_apic_port_msg_ops    rec_msg_ops = { .deliver = rec_msg };
static const uam_pci_port_intx_ops    rec_intx_ops = { .intx = rec_intx };
static const uam_pci_port_msi_ops     rec_msi_ops = { .msi = rec_msi };
static const uam_i8237_port_dma_ops   rec_dma_ops = { .transfer = rec_dma };
static const uam_mips_port_eic_ops    rec_eic_ops = { .request = rec_eic };

static const struct { const uam_port_type *type; const void *ops; } recorders[] = {
    { &uam_port_irq_ack, &rec_ack_ops },     { &uam_port_notify, &rec_notify_ops },
    { &uam_port_value, &rec_value_ops },     { &uam_apic_port_msg, &rec_msg_ops },
    { &uam_pci_port_intx, &rec_intx_ops },   { &uam_pci_port_msi, &rec_msi_ops },
    { &uam_i8237_port_dma, &rec_dma_ops },   { &uam_mips_port_eic, &rec_eic_ops },
};

static const uam_device_ops ports_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-ports", .flags = UAM_BRICK_STATELESS },
};

static bool is_test_brick(const uam_brick *b)
{
    const char *t = uam_brick_type_name(b);
    return !strcmp(t, "test-receiver") || !strcmp(t, "test-ports");
}

/* The script calls a port a device offers, by its path ("timer:irq"). */
static portrec *port_named(pm *p, const char *path)
{
    for (unsigned i = 0; i < p->nport; i++)
        if (p->port[i].offer && !strcmp(p->port[i].path, path))
            return &p->port[i];
    fprintf(stderr, "FAIL: %s: no offered port %s\n", p->c ? p->c->pc->name : "?", path);
    exit(1);
}

static void call_notify(cx *c, const char *path, uint64_t arg)
{
    portrec *r = port_named(&c->a, path);
    CHECK(r->type == &uam_port_notify, "%s is no notify port", path);
    port_event(r, &arg, 1, 0);
    ((const uam_port_notify_ops *)r->ref.ops)->notify(r->ref.ctx, arg);
}

static uint32_t call_ack(cx *c, const char *path, unsigned arg)
{
    portrec *r = port_named(&c->a, path);
    CHECK(r->type == &uam_port_irq_ack, "%s is no irq-ack port", path);
    uint32_t v = ((const uam_port_irq_ack_ops *)r->ref.ops)->ack(r->ref.ctx, arg);
    uint64_t a = arg;
    port_event(r, &a, 1, v);
    return v;
}


/* A port a device offers, called by the script with up to five arguments as that port
 * type takes them; the reply (0 for a call without one) is returned. */
static uint64_t call_port(cx *c, const char *path, uint64_t a0, uint64_t a1, uint64_t a2,
                          uint64_t a3, uint64_t a4)
{
    portrec *r = port_named(&c->a, path);
    const void *ops = r->ref.ops;
    void *ctx = r->ref.ctx;
    uint64_t args[5] = { a0, a1, a2, a3, a4 }, reply = 0;
    unsigned n = 1;
    if (r->type == &uam_port_notify) {
        ((const uam_port_notify_ops *)ops)->notify(ctx, a0);
    } else if (r->type == &uam_port_irq_ack) {
        reply = ((const uam_port_irq_ack_ops *)ops)->ack(ctx, (unsigned)a0);
    } else if (r->type == &uam_port_value) {
        reply = ((const uam_port_value_ops *)ops)->read(ctx);
        n = 0;
    } else if (r->type == &uam_apic_port_msg) {
        ((const uam_apic_port_msg_ops *)ops)->deliver(ctx, (uint8_t)a0, (unsigned)a1, a2 != 0,
                                                      (uint8_t)a3, a4 != 0);
        n = 5;
    } else if (r->type == &uam_pci_port_msi) {
        ((const uam_pci_port_msi_ops *)ops)->msi(ctx, a0, (uint32_t)a1);
        n = 2;
    } else if (r->type == &uam_pci_port_intx) {
        ((const uam_pci_port_intx_ops *)ops)->intx(ctx, (unsigned)a0, (unsigned)a1, (int)a2);
        n = 3;
    } else if (r->type == &uam_i8237_port_dma) {
        uint8_t buf[256];
        bool tc = false;
        for (unsigned i = 0; i < sizeof(buf); i++)
            buf[i] = (uint8_t)(i * 3 + 1);
        unsigned len = a0 < sizeof(buf) ? (unsigned)a0 : (unsigned)sizeof(buf);
        reply = ((const uam_i8237_port_dma_ops *)ops)->transfer(ctx, buf, len, &tc);
        reply |= (uint64_t)tc << 32;
        args[1] = fnv_of(buf, len);
        n = 2;
    } else {
        CHECK(0, "%s: the script cannot call a %s port", path, r->type->name);
    }
    port_event(r, args, n, reply);
    return reply;
}

/* Drive an input line of a case's brick, as a wire from elsewhere would. */
static void drive(cx *c, const char *brick, const char *line, int level)
{
    uam_brick *b = uam_machine_find(c->a.m, brick);
    uam_line *l = b ? uam_line_of(b, line) : NULL;
    uam_status st = l ? uam_line_drive(l, level) : UAM_ERR_INVALID;
    char path[96];
    snprintf(path, sizeof(path), "drive %s:%s", brick, line);
    note_call(c, path, (uint64_t)level, 0, (uint64_t)(int64_t)st);
    CHECK(st == UAM_OK, "%s: %s", c->pc->name, path);
}

/* Every output line of the case's bricks to a receiver input; every port end of theirs
 * joined to an end of the test's. Called once the case has placed what it places. */
static void wire_up(pm *p)
{
    uam_brick *list[MAX_BRICKS];
    unsigned n = 0;
    for (uam_brick *b = uam_machine_next(p->m, NULL); b; b = uam_machine_next(p->m, b))
        if (uam_brick_kind(b) == UAM_KIND_DEVICE && !is_test_brick(b) && n < MAX_BRICKS)
            list[n++] = b;
    for (unsigned i = 0; i < p->nview && n < MAX_BRICKS; i++)
        list[n++] = &p->view[i]->brick;
    p->nbrick = n;
    memcpy(p->brick, list, n * sizeof(*list));
    p->nsaving = 0;
    for (unsigned i = 0; i < n; i++) {
        const uam_brick_type *t = list[i]->type;
        if (t->save && !(t->flags & UAM_BRICK_STATELESS) && list[i]->machine)
            p->saving[p->nsaving++] = list[i];
    }

    uam_line *outs[MAX_LINES];
    unsigned nl = 0;
    for (unsigned i = 0; i < n; i++)
        for (unsigned k = 0; k < uam_brick_nlines(list[i]); k++) {
            uam_line *l = uam_brick_line_at(list[i], k);
            if (uam_line_is_out(l) && !uam_line_npeers(l) && nl < MAX_LINES) {
                outs[nl] = l;
                uam_line_path(l, p->line[nl], sizeof(p->line[nl]));
                nl++;
            }
        }
    p->nline = nl;
    if (nl) {
        uam_brick *rx = tm_receiver(p->m, "pins-lines", line_sink, p, nl);
        for (unsigned k = 0; k < nl; k++) {
            char in[16];
            snprintf(in, sizeof(in), "in%u", k);
            if (!rx || uam_wire(outs[k], uam_line_of(rx, in)) != UAM_OK) {
                fprintf(stderr, "FAIL: wiring %s\n", p->line[k]);
                exit(1);
            }
        }
    }

    uam_device *pd = uam_device_new(p->m, "pins-ports", sizeof(uam_device), &ports_ops);
    if (!pd) {
        fprintf(stderr, "FAIL: placing the test's port ends\n");
        exit(1);
    }
    for (unsigned i = 0; i < n; i++)
        for (unsigned k = 0; k < uam_brick_nports(list[i]); k++) {
            uam_port *pt = uam_brick_port_at(list[i], k);
            if (uam_port_npeers(pt))
                continue;
            if (p->nport == MAX_PORTS) {
                fprintf(stderr, "FAIL: too many ports\n");
                exit(1);
            }
            portrec *r = &p->port[p->nport];
            r->p = p;
            r->k = p->nport++;
            r->type = uam_port_type_of(pt);
            r->offer = uam_port_is_offer(pt);
            uam_port_path(pt, r->path, sizeof(r->path));
            char name[16];
            snprintf(name, sizeof(name), "p%u", r->k);
            if (r->offer) {
                uam_port_need(&pd->brick, name, r->type, &r->ref, 0);
            } else {
                const void *ops = NULL;
                for (unsigned j = 0; j < sizeof(recorders) / sizeof(recorders[0]); j++)
                    if (recorders[j].type == r->type)
                        ops = recorders[j].ops;
                if (!ops) {
                    fprintf(stderr, "FAIL: %s: port %s of type %s, which the test does not "
                            "know\n", p->c ? p->c->pc->name : "?", r->path, r->type->name);
                    exit(1);
                }
                uam_port_offer(&pd->brick, name, r->type, ops, r);
            }
            uam_port *mine = uam_port_of(&pd->brick, name);
            uam_status st = r->offer ? uam_port_join(mine, pt) : uam_port_join(pt, mine);
            if (st != UAM_OK) {
                fprintf(stderr, "FAIL: joining %s\n", r->path);
                exit(1);
            }
        }
}

/* ---- the case's backends ------------------------------------------------------------- */

static void chardev_tap(void *ctx, const uint8_t *buf, size_t len)
{
    pm *p = ctx;
    if (p->c)
        ev_bytes(p->c, 'O', "out", "chardev", buf, len, 0);
}

static void net_tap(void *ctx, const uint8_t *frame, size_t len, bool to_host)
{
    pm *p = ctx;
    if (p->c)
        ev_bytes(p->c, 'O', "out", "netdev", frame, len, to_host);
}

static const uam_netdev_tap net_tap_ops = { .frame = net_tap };

static void fail_exit(const char *what, const char *name)
{
    fprintf(stderr, "FAIL: %s %s\n", what, name);
    exit(1);
}

/* A null chardev with a tap: what the device writes is an event. */
static uam_chardev *null_cd(pm *p, const char *name)
{
    uam_chardev *cd = uam_chardev_null_create(uam_machine_world(p->m), name);
    if (!cd || uam_chardev_add_tap(cd, chardev_tap, p) < 0)
        fail_exit("chardev", name);
    p->cd[p->ncd++] = cd;
    return cd;
}

/* A netdev pair: the device's end, and the far end whose frames are events. */
static uam_netdev *net_pair(pm *p)
{
    uam_netdev *a = NULL, *b = NULL;
    if (uam_netdev_pair_create(uam_machine_world(p->m), "net-a", "net-b", &a, &b) != UAM_OK ||
        uam_netdev_add_tap(b, &net_tap_ops, p) < 0)
        fail_exit("netdev", "pair");
    p->nd[0] = a;
    p->nd[1] = b;
    return a;
}

/* The test disk: sector s byte i of the pattern is (s * 7 + i * 13 + seed) mod 256. */
static void blk_fill(tblk *t, uint64_t lba, uint8_t *buf)
{
    for (unsigned i = 0; i < t->bd.sector_size; i++)
        buf[i] = (uint8_t)(lba * 7 + i * 13 + t->bd.sectors);
    for (unsigned k = 0; k < t->n; k++)
        if (t->lba[k] == lba)
            memcpy(buf, t->data + (size_t)k * t->bd.sector_size, t->bd.sector_size);
}

static uam_status blk_read(uam_blockdev *bd, uint64_t lba, void *buf, uint32_t count)
{
    tblk *t = (tblk *)(void *)bd;
    for (uint32_t i = 0; i < count; i++)
        blk_fill(t, lba + i, (uint8_t *)buf + (size_t)i * bd->sector_size);
    return UAM_OK;
}

static void blk_put(tblk *t, uint64_t lba, const uint8_t *sec)
{
    unsigned k = 0;
    while (k < t->n && t->lba[k] < lba)
        k++;
    if (k == t->n || t->lba[k] != lba) {
        if (t->n == t->cap) {
            t->cap = t->cap ? 2 * t->cap : 16;
            t->lba = realloc(t->lba, t->cap * sizeof(*t->lba));
            t->data = realloc(t->data, (size_t)t->cap * t->bd.sector_size);
            if (!t->lba || !t->data)
                exit(1);
        }
        memmove(t->lba + k + 1, t->lba + k, (t->n - k) * sizeof(*t->lba));
        memmove(t->data + (size_t)(k + 1) * t->bd.sector_size,
                t->data + (size_t)k * t->bd.sector_size, (size_t)(t->n - k) * t->bd.sector_size);
        t->lba[k] = lba;
        t->n++;
    }
    memcpy(t->data + (size_t)k * t->bd.sector_size, sec, t->bd.sector_size);
}

static uam_status blk_write(uam_blockdev *bd, uint64_t lba, const void *buf, uint32_t count)
{
    tblk *t = (tblk *)(void *)bd;
    if (t->p->c) {
        uint64_t v[3] = { lba, count, fnv_of(buf, (size_t)count * bd->sector_size) };
        ev_u64s(t->p->c, 'B', "block", bd->backend.brick.name, v, 3);
    }
    for (uint32_t i = 0; i < count; i++)
        blk_put(t, lba + i, (const uint8_t *)buf + (size_t)i * bd->sector_size);
    return UAM_OK;
}

static void blk_save(uam_blockdev *bd, uam_state_writer *w)
{
    tblk *t = (tblk *)(void *)bd;
    uam_state_put_u32(w, t->n);
    for (unsigned k = 0; k < t->n; k++) {
        uam_state_put_u64(w, t->lba[k]);
        uam_state_put_bytes(w, t->data + (size_t)k * bd->sector_size, bd->sector_size);
    }
}

static void blk_load(uam_blockdev *bd, uam_state_reader *r)
{
    tblk *t = (tblk *)(void *)bd;
    uint32_t n = uam_state_get_u32(r);
    uint8_t *sec = malloc(bd->sector_size);
    if (!sec)
        exit(1);
    t->n = 0;
    for (uint32_t k = 0; k < n && uam_state_ok(r); k++) {
        uint64_t lba = uam_state_get_u64(r);
        uam_state_get_bytes(r, sec, bd->sector_size);
        if (uam_state_ok(r))
            blk_put(t, lba, sec);
    }
    free(sec);
}

static void blk_destroy(uam_brick *b)
{
    tblk *t = (tblk *)(void *)b;
    free(t->lba);
    free(t->data);
}

static const uam_blockdev_ops blk_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "blockdev-test",
                            .destroy = blk_destroy } },
    .read = blk_read, .write = blk_write, .save = blk_save, .load = blk_load,
};

static uam_blockdev *test_disk(pm *p, const char *name, uint32_t sector_size, uint64_t sectors)
{
    tblk *t = uam_blockdev_new(uam_machine_world(p->m), name, sizeof(*t), &blk_ops,
                               UAM_STORE_VOLATILE);
    if (!t)
        fail_exit("blockdev", name);
    t->bd.sector_size = sector_size;
    t->bd.sectors = sectors;
    t->p = p;
    p->blk[p->nblk++] = t;
    return &t->bd;
}

/* ---- records and the twin ------------------------------------------------------------ */

static void take_record(pm *p, uam_brick *b, record *out)
{
    uam_state_writer *w = uam_state_writer_new(p->sched);
    char name[64];
    snprintf(name, sizeof(name), "dev/%s", b->name);
    uam_state_begin(w, name);
    b->type->save(b, w);
    uam_state_end(w);
    size_t len = 0;
    const uint8_t *d = uam_state_writer_data(w, &len);
    snprintf(out->name, sizeof(out->name), "%s", name);
    out->data = malloc(len ? len : 1);
    if (!out->data || !uam_state_writer_ok(w)) {
        fprintf(stderr, "FAIL: saving %s\n", name);
        exit(1);
    }
    memcpy(out->data, d, len);
    out->len = len;
    uam_state_writer_free(w);
}

static void free_records(record *r, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        free(r[i].data);
        r[i].data = NULL;
    }
}

static unsigned records(cx *c, record *out)
{
    pm *p = &c->a;
    for (unsigned i = 0; i < p->nsaving; i++) {
        take_record(p, p->saving[i], &out[i]);
        ev_bytes(c, 'R', "record", out[i].name, out[i].data, out[i].len, 0);
    }
    return p->nsaving;
}

/* A's records into the twin's bricks, one stream as a snapshot restore reads it; then the
 * twin saves again and must give the same bytes. */
static void twin(cx *c, const record *rec, unsigned n)
{
    pm *b = &c->b;
    if (c->quiet || !n)
        return;
    size_t len = 0;
    for (unsigned i = 0; i < n; i++)
        len += rec[i].len;
    uint8_t *all = malloc(len);
    if (!all)
        exit(1);
    size_t at = 0;
    for (unsigned i = 0; i < n; i++) {
        memcpy(all + at, rec[i].data, rec[i].len);
        at += rec[i].len;
    }
    uam_sched_skip_to(b->sched, now_of(&c->a));
    uam_state_reader *r = uam_state_reader_new(all, len, b->sched);
    for (unsigned i = 0; i < n && uam_state_ok(r); i++) {
        const char *name = uam_state_next(r);
        CHECK(name && !strcmp(name, rec[i].name), "%s %s: the twin's stream has %s for %s",
              c->pc->name, c->group, name ? name : "nothing", rec[i].name);
        if (!name)
            break;
        b->saving[i]->type->restore(b->saving[i], r);
        uam_state_leave(r, rec[i].name);
    }
    CHECK(uam_state_ok(r), "%s %s: the twin's restore fails: %s", c->pc->name, c->group,
          uam_state_error(r));
    uam_state_arm_timers(r);
    uam_state_reader_free(r);
    for (unsigned i = 0; i < n; i++) {
        record again;
        take_record(b, b->saving[i], &again);
        size_t k = 0;
        while (k < again.len && k < rec[i].len && again.data[k] == rec[i].data[k])
            k++;
        CHECK(again.len == rec[i].len && k == again.len,
              "%s %s: %s saves other bytes after a restore (first at byte %zu; %zu bytes, "
              "were %zu)", c->pc->name, c->group, rec[i].name, k, again.len, rec[i].len);
        free(again.data);
    }
    free(all);
}

/* The record bytes of every saving brick (and the DMA memory), then the round trip. */
static void close_group(cx *c, bool round_trip)
{
    record rec[MAX_REC];
    pm *p = &c->a;
    if (p->ram_size) {
        uint64_t h = UINT64_C(0xcbf29ce484222325);
        for (uint64_t a = p->ram_base; a < p->ram_base + p->ram_size; a += UAM_PAGE_SIZE) {
            const uint8_t *page = uam_bus_page_host(p->bus, a, false);
            uint8_t zero[UAM_PAGE_SIZE];
            if (!page) {
                memset(zero, 0, sizeof(zero));
                page = zero;
            }
            for (size_t i = 0; i < UAM_PAGE_SIZE; i++) {
                h ^= page[i];
                h *= UINT64_C(0x100000001b3);
            }
        }
        ev_u64s(c, 'M', "memory", "ram", &h, 1);
    }
    unsigned n = records(c, rec);
    if (round_trip)
        twin(c, rec, n);
    free_records(rec, n);
    group_end(c);
}

/* ---- the machines -------------------------------------------------------------------- */

static void map(pm *p, uam_device *dev, uint64_t base, uint64_t size, unsigned endian,
                const char *name)
{
    region *r = &p->reg[p->nreg++];
    r->dev = dev;
    r->base = base;
    r->size = size;
    r->endian = endian;
    r->name = name;
    r->by_case = false;
    uam_map_attrs at = { .endian = endian, .name = name };
    if (!dev || uam_space_map_device(uam_machine_space(p->m), dev, base, size, &at) != UAM_OK) {
        fprintf(stderr, "FAIL: mapping %s\n", name ? name : dev ? dev->brick.name : "?");
        exit(1);
    }
}

/* A region the case's setup places itself (a BAR): known to the script, not mapped here. */
static void region_by_case(pm *p, uam_device *dev, uint64_t base, uint64_t size,
                           const char *name)
{
    region *r = &p->reg[p->nreg++];
    r->dev = dev;
    r->base = base;
    r->size = size;
    r->endian = 0;
    r->name = name;
    r->by_case = true;
}

static void ram(pm *p, uint64_t base, uint64_t size)
{
    if (uam_space_map_ram(uam_machine_space(p->m), "ram", base, size) != UAM_OK) {
        fprintf(stderr, "FAIL: RAM\n");
        exit(1);
    }
    p->ram_base = base;
    p->ram_size = size;
}

static void build(cx *c, pm *p, bool twin_machine)
{
    memset(p, 0, sizeof(*p));
    p->c = twin_machine ? NULL : c;
    p->m = tm_new(c->pc->isa);
    if (!p->m) {
        fprintf(stderr, "FAIL: %s: no machine\n", c->pc->name);
        exit(1);
    }
    c->pc->build(p);
    wire_up(p);
    tm_sealed(p->m);
    p->bus = uam_machine_bus(p->m);
    p->sched = uam_clock_sched(uam_machine_clock(p->m));
}

static void unbuild(pm *p)
{
    tm_free(p->m);
    p->m = NULL;
}

/* ---- the script ---------------------------------------------------------------------- */

static void shape(cx *c)
{
    pm *p = &c->a;
    group_begin(c, "shape", false);
    for (unsigned i = 0; i < p->nbrick; i++) {
        uam_brick *b = p->brick[i];
        ev_shape(c, "brick %s %s stateless=%d placed=%d", b->name, uam_brick_type_name(b),
                 !!(b->type->flags & UAM_BRICK_STATELESS), b->machine != NULL);
        const uam_device_ops *o = uam_device_ops_of(uam_brick_device(b));
        ev_shape(c, "ops endian=%u impl=%u/%u", o->endian, o->impl_min, o->impl_max);
        for (unsigned k = 0; k < uam_brick_nlines(b); k++) {
            uam_line *l = uam_brick_line_at(b, k);
            ev_shape(c, "line %s %s", uam_line_name(l), uam_line_is_out(l) ? "out" : "in");
        }
        for (unsigned k = 0; k < uam_brick_nports(b); k++) {
            uam_port *pt = uam_brick_port_at(b, k);
            ev_shape(c, "port %s %s %s", uam_port_name(pt), uam_port_type_of(pt)->name,
                     uam_port_is_offer(pt) ? "offer" : "need");
        }
    }
    for (unsigned i = 0; i < p->nreg; i++)
        ev_shape(c, "region %u %s 0x%llx 0x%llx endian=%u", i,
                 p->reg[i].name ? p->reg[i].name : p->reg[i].dev->brick.name,
                 (unsigned long long)p->reg[i].base, (unsigned long long)p->reg[i].size,
                 p->reg[i].endian);
    group_end(c);
}

/* The instances the sweep visits: the first, its neighbour, the middle one and the last. */
static unsigned count_of(const reg *r) { return r->count ? r->count : 1; }

static unsigned visits(const reg *r, unsigned *out)
{
    const unsigned cnt = count_of(r);
    unsigned n = 0, cand[4] = { 0, 1, cnt / 2, cnt - 1u };
    if (r->every) {
        for (unsigned i = 0; i < cnt; i++)
            out[n++] = i;
        return n;
    }
    for (unsigned k = 0; k < 4; k++) {
        if (cand[k] >= cnt)
            continue;
        bool dup = false;
        for (unsigned j = 0; j < n; j++)
            dup |= out[j] == cand[k];
        if (!dup)
            out[n++] = cand[k];
    }
    for (unsigned i = 1; i < n; i++)          /* ascending */
        for (unsigned j = i; j > 0 && out[j - 1] > out[j]; j--) {
            unsigned t = out[j];
            out[j] = out[j - 1];
            out[j - 1] = t;
        }
    return n;
}

static uint64_t inst_off(const reg *r, unsigned i)
{
    return r->off + (r->ix ? 0 : (uint64_t)i * r->stride);
}

static void select_inst(cx *c, const reg *r, unsigned i)
{
    if (r->ix)
        wr(c, r->ix_region, r->ix_off, r->ix_width, r->ix_val + i * r->ix_step);
}

static const uint64_t patterns[] = {
    0, ~UINT64_C(0), UINT64_C(0x5555555555555555), UINT64_C(0xAAAAAAAAAAAAAAAA),
    UINT64_C(0x0123456789ABCDEF),
};

static void sweep(cx *c, const reg *r)
{
    unsigned inst[1024];
    unsigned n = visits(r, inst);
    for (unsigned j = 0; j < n; j++) {
        const unsigned i = inst[j], w = r->width, ri = r->region;
        const uint64_t o = inst_off(r, i);
        select_inst(c, r, i);
        if (r->every) {
            raw(c, false, ri, o, w, 0);
            raw(c, true, ri, o, w, (uint64_t)(0x5A + 0x11 * i) * UINT64_C(0x0101010101010101));
            continue;
        }
        for (unsigned s = 1; s <= 8; s *= 2)
            for (unsigned k = 0; k < (w > s ? w / s : 1); k++)
                raw(c, false, ri, o + k * s, s, 0);
        for (unsigned s = 2; s <= 8; s *= 2)
            raw(c, false, ri, o + 1, s, 0);
        for (unsigned k = 0; k < sizeof(patterns) / sizeof(patterns[0]); k++) {
            raw(c, true, ri, o, w, patterns[k]);
            raw(c, false, ri, o, w, 0);
        }
        for (unsigned s = 1; s < w; s *= 2)
            for (unsigned k = 0; k < w / s; k++) {
                raw(c, true, ri, o + k * s, s, ~UINT64_C(0));
                raw(c, false, ri, o, w, 0);
            }
        if (w < 8) {
            raw(c, true, ri, o, 8, patterns[4]);
            raw(c, false, ri, o, w, 0);
        }
        raw(c, true, ri, o + 1, 2, patterns[4]);
        raw(c, false, ri, o, w, 0);
    }
}

/* Offsets no register holds: past the last, one inside each of the first eight gaps of
 * four bytes or more, the region's last byte. */
static void unlisted(cx *c)
{
    pm *p = &c->a;
    group_begin(c, "unlisted", true);
    for (unsigned ri = 0; ri < p->nreg; ri++) {
        uint64_t lo[256], hi[256];
        unsigned n = 0;
        for (unsigned k = 0; k < c->pc->nregs && n < 256; k++) {
            const reg *r = &c->pc->regs[k];
            if (r->region != ri || r->ix)
                continue;
            lo[n] = r->off;
            hi[n] = r->off + r->width + (uint64_t)(count_of(r) - 1) * r->stride;
            n++;
        }
        for (unsigned i = 1; i < n; i++)
            for (unsigned j = i; j > 0 && lo[j - 1] > lo[j]; j--) {
                uint64_t t = lo[j]; lo[j] = lo[j - 1]; lo[j - 1] = t;
                t = hi[j]; hi[j] = hi[j - 1]; hi[j - 1] = t;
            }
        uint64_t at[16];
        unsigned na = 0;
        uint64_t end = 0;
        for (unsigned i = 0; i < n; i++)
            end = hi[i] > end ? hi[i] : end;
        if (n && end < p->reg[ri].size)
            at[na++] = end;
        uint64_t reach = n ? hi[0] : 0;
        for (unsigned i = 1, gaps = 0; i < n && gaps < 8; i++) {
            if (lo[i] >= reach + 4) {
                at[na++] = reach;
                gaps++;
            }
            reach = hi[i] > reach ? hi[i] : reach;
        }
        at[na++] = p->reg[ri].size - 1;
        for (unsigned k = 0; k < na; k++) {
            bool dup = false;
            for (unsigned j = 0; j < k; j++)
                dup |= at[j] == at[k];
            if (dup)
                continue;
            for (unsigned s = 1; s <= 8; s *= 2)
                raw(c, false, ri, at[k], s, 0);
            for (unsigned s = 1; s <= 8; s *= 2)
                raw(c, true, ri, at[k], s, patterns[4]);
        }
    }
    close_group(c, true);
}

/* One full-width read of every register instance the sweep visited, in offset order. */
static void read_pass(cx *c)
{
    for (unsigned k = 0; k < c->pc->nregs; k++) {
        const reg *r = &c->pc->regs[k];
        unsigned inst[1024];
        unsigned n = visits(r, inst);
        for (unsigned j = 0; j < n; j++) {
            select_inst(c, r, inst[j]);
            raw(c, false, r->region, inst_off(r, inst[j]), r->width, 0);
        }
    }
}

/* A scenario phase: a group of its own, closed with the records and the round trip. */
static void phase(cx *c, const char *name) { group_begin(c, name, true); }
static void phase_end(cx *c) { close_group(c, true); }

static void list_reg(cx *c, const reg *r)
{
    unsigned inst[1024];
    unsigned n = visits(r, inst);
    printf("  %-22s r%u+0x%-6x w%u x%u/%u %s%s", r->name, r->region, (unsigned)r->off,
           (unsigned)r->width, n, count_of(r),
           r->dir == RD ? "ro" : r->dir == WR ? "wo" : "rw", r->ix ? " window" : "");
    for (unsigned d = 0; d < 2; d++) {
        printf(" %s", d ? "writes" : "reads");
        for (unsigned s = 0; s < 4; s++)
            if (c->lsizes[d] & (1u << s))
                printf(" %u%s", 1u << s, c->lmis[d] & (1u << s) ? "+mis" : "");
        printf(" (%u)", c->lops[d]);
    }
    printf(" orders le+be\n");
}

static void run_pass(cx *c, unsigned pass)
{
    c->pass = pass;
    build(c, &c->a, false);
    build(c, &c->b, true);
    if (pass == 0) {
        shape(c);
        if (c->pc->setup) {
            group_begin(c, "setup", false);
            c->pc->setup(c);
            close_group(c, true);
        }
        group_begin(c, "power-on", false);
        close_group(c, true);
    } else if (c->pc->setup) {
        c->quiet = true;
        c->open = true;
        c->pc->setup(c);
        c->open = false;
        c->quiet = false;
    }
    for (unsigned k = 0; k < c->pc->nregs; k++) {
        const reg *r = &c->pc->regs[k];
        group_begin(c, r->name, true);
        adv(c, 9973);
        memset(c->lsizes, 0, sizeof(c->lsizes));
        memset(c->lmis, 0, sizeof(c->lmis));
        memset(c->lops, 0, sizeof(c->lops));
        sweep(c, r);
        if (c->listing && pass == 0)
            list_reg(c, r);
        close_group(c, true);
    }
    unlisted(c);
    if (c->pc->phases)
        c->pc->phases(c);

    uam_snapshot *s = NULL;
    group_begin(c, "snapshot", true);
    CHECK(uam_snapshot_take(c->a.m, &s) == UAM_OK, "%s: snapshot", c->pc->name);
    c->nsnap = records(c, c->snap);
    group_end(c);

    group_begin(c, "reset", true);
    uam_machine_reset_now(c->a.m, UAM_RESET_SYSTEM, NULL);
    record rec[MAX_REC];
    free_records(rec, records(c, rec));
    read_pass(c);
    group_end(c);

    group_begin(c, "restore", true);
    CHECK(s && uam_snapshot_restore(c->a.m, s) == UAM_OK, "%s: restore", c->pc->name);
    unsigned n = records(c, rec);
    for (unsigned i = 0; i < n && !c->quiet; i++) {
        size_t k = 0;
        while (k < rec[i].len && k < c->snap[i].len && rec[i].data[k] == c->snap[i].data[k])
            k++;
        CHECK(rec[i].len == c->snap[i].len && k == rec[i].len,
              "%s %s: %s after the restore differs from the snapshot's (first at byte %zu)",
              c->pc->name, c->group, rec[i].name, k);
    }
    free_records(rec, n);
    free_records(c->snap, c->nsnap);
    read_pass(c);
    group_end(c);
    uam_snapshot_free(s);
    unbuild(&c->b);
    unbuild(&c->a);
}

/* ---- the cases ----------------------------------------------------------------------- */

#define BASE(i) (UINT64_C(0x40000000) + (uint64_t)(i) * UINT64_C(0x01000000))
#define NREGS(a) (sizeof(a) / sizeof((a)[0]))
#define CASE(n, isa, b, regs, ph) { n, isa, b, NULL, regs, NREGS(regs), ph }
#define CASE_SETUP(n, isa, b, setup, regs, ph) { n, isa, b, setup, regs, NREGS(regs), ph }

/* uam,ipi: four doorbells. */
static void ipi_build(pm *p)
{
    uam_device *d = uam_ipi_create(p->m, "ipi", 4);
    map(p, d, BASE(0), UAM_IPI_SIZE, 0, NULL);
}

static const reg ipi_regs[] = {
    REG("DOORBELL[]", 0x0, 4, RW, ARR(4, 4)),
};

static void ipi_phases(cx *c)
{
    phase(c, "doorbells");
    for (unsigned i = 0; i < 4; i++) {
        wr(c, 0, 4 * i, 4, 1);
        for (unsigned j = 0; j < 4; j++)
            rd(c, 0, 4 * j, 4);
        wr(c, 0, 4 * i, 4, 0);
        rd(c, 0, 4 * i, 4);
    }
    phase_end(c);
}

/* uam,gptimer, mapped in its own order and with the region big-endian. */
static void gpt_build(pm *p)
{
    map(p, uam_gptimer_create(p->m, "timer"), BASE(0), UAM_GPTIMER_SIZE, 0, NULL);
}

static void gpt_build_be(pm *p)
{
    map(p, uam_gptimer_create(p->m, "timer"), BASE(0), UAM_GPTIMER_SIZE, UAM_ACC_BE, NULL);
}

static const reg gpt_regs[] = {
    REG("CTRL", 0x0, 4, RW), REG("STATUS", 0x4, 4, RW), REG("LOAD", 0x8, 4, RW),
    REG("CURRENT", 0xC, 4, RD),
};

static void gpt_phases(cx *c)
{
    phase(c, "oneshot");
    wr(c, 0, 0x8, 4, 1000);
    wr(c, 0, 0x0, 4, 5);              /* EN | IE */
    adv(c, 400);
    rd(c, 0, 0xC, 4);
    adv(c, 1100);
    rd(c, 0, 0x4, 4);
    rd(c, 0, 0x0, 4);
    wr(c, 0, 0x4, 4, 1);              /* IF, write one to clear */
    rd(c, 0, 0x4, 4);
    phase_end(c);

    phase(c, "periodic");
    wr(c, 0, 0x8, 4, 500);
    wr(c, 0, 0x0, 4, 7);              /* EN | PERIODIC | IE */
    for (unsigned k = 0; k < 3; k++) {
        adv(c, 250);
        rd(c, 0, 0xC, 4);
        adv(c, 250);
        rd(c, 0, 0x4, 4);
        wr(c, 0, 0x4, 4, 1);
    }
    wr(c, 0, 0x0, 4, 0);
    rd(c, 0, 0xC, 4);
    phase_end(c);

    phase(c, "ack-port");
    wr(c, 0, 0x8, 4, 100);
    wr(c, 0, 0x0, 4, 5);
    adv(c, 200);
    rd(c, 0, 0x4, 4);
    call_notify(c, "timer:irq", 1);
    rd(c, 0, 0x4, 4);
    wr(c, 0, 0x8, 4, 0);
    wr(c, 0, 0x0, 4, 1);              /* EN with LOAD 0: nothing counts */
    rd(c, 0, 0xC, 4);
    phase_end(c);
}

/* 16550a-uart: k[0] reg_shift, k[1] the device's order, k[2] the region's override. */
static void uart_build(pm *p, unsigned shift, unsigned endian, unsigned ovr)
{
    p->k[0] = shift;
    const uam_uart16550_cfg cfg = { .reg_shift = shift, .endian = endian };
    uam_chardev *cd = null_cd(p, "console");
    map(p, uam_uart16550_create_cfg(p->m, "uart", cd, &cfg), BASE(0), UAM_UART16550_SIZE,
        ovr, NULL);
}
static void uart_le_s0(pm *p) { uart_build(p, 0, UAM_ACC_LE, 0); }
static void uart_be_s0(pm *p) { uart_build(p, 0, UAM_ACC_BE, 0); }
static void uart_le_s2(pm *p) { uart_build(p, 2, UAM_ACC_LE, 0); }
static void uart_be_s2(pm *p) { uart_build(p, 2, UAM_ACC_BE, 0); }
static void uart_le_s0_be(pm *p) { uart_build(p, 0, UAM_ACC_LE, UAM_ACC_BE); }

#define UART_REGS(sh)                                                                      \
    REG("RBR/THR/DLL", 0 << (sh), 1 << (sh), RW), REG("IER/DLM", 1 << (sh), 1 << (sh), RW), \
    REG("IIR/FCR", 2 << (sh), 1 << (sh), RW), REG("LCR", 3 << (sh), 1 << (sh), RW),       \
    REG("MCR", 4 << (sh), 1 << (sh), RW), REG("LSR", 5 << (sh), 1 << (sh), RD),           \
    REG("MSR", 6 << (sh), 1 << (sh), RD), REG("SCR", 7 << (sh), 1 << (sh), RW)

static const reg uart_s0_regs[] = { UART_REGS(0) };
static const reg uart_s2_regs[] = { UART_REGS(2) };

static uint64_t urd(cx *c, unsigned n)
{
    unsigned sh = (unsigned)c->a.k[0];
    return rd(c, 0, (uint64_t)n << sh, 1u << sh);
}

static void uwr(cx *c, unsigned n, uint64_t v)
{
    unsigned sh = (unsigned)c->a.k[0];
    wr(c, 0, (uint64_t)n << sh, 1u << sh, v);
}

/* Read LSR and RBR until the FIFO is empty (or `max` bytes). */
static void uart_drain(cx *c, unsigned max)
{
    for (unsigned i = 0; i < max && (urd(c, 5) & 1); i++)
        urd(c, 0);
}

static void uart_phases(cx *c)
{
    uam_backend *cd = &c->a.cd[0]->backend;
    uint8_t buf[5000];
    for (unsigned i = 0; i < sizeof(buf); i++)
        buf[i] = (uint8_t)(i * 31 + 7);

    phase(c, "rx");
    uwr(c, 3, 0x03);
    push(c, cd, buf, 20);
    uwr(c, 1, 0x01);                  /* IER RDI */
    urd(c, 2);
    uart_drain(c, 64);
    urd(c, 2);
    phase_end(c);

    phase(c, "rx-full");
    push(c, cd, buf, sizeof(buf));
    uart_drain(c, 100);
    push(c, cd, buf, 10);
    phase_end(c);

    phase(c, "tx");
    uwr(c, 1, 0x02);                  /* IER THRI: the THR-empty condition latches */
    urd(c, 2);
    for (unsigned i = 0; i < 5; i++) {
        uwr(c, 0, 'A' + i);
        urd(c, 2);
        urd(c, 2);
    }
    uwr(c, 1, 0x00);
    phase_end(c);

    phase(c, "fcr");
    uwr(c, 2, 0x01);
    urd(c, 2);
    push(c, cd, buf, 5);
    urd(c, 5);
    uwr(c, 2, 0x03);                  /* CLRRX with bytes queued */
    urd(c, 5);
    urd(c, 0);
    uwr(c, 2, 0x00);
    phase_end(c);

    phase(c, "dlab");
    uwr(c, 3, 0x83);
    uwr(c, 0, 0x0C);
    uwr(c, 1, 0x01);
    urd(c, 0);
    urd(c, 1);
    uwr(c, 3, 0x03);
    urd(c, 0);
    urd(c, 1);
    phase_end(c);
}

/* ---- embedded interrupt controllers, 8051, Z80, the example board -------------------- */

/* riscv,plic0: the reference board's 96 sources, one hart's two contexts. */
#define PLIC_SOURCES 96u

static void plic_build(pm *p)
{
    uam_device *d = uam_plic_create(p->m, "plic", PLIC_SOURCES, 2);
    p->h[0] = d;
    map(p, d, BASE(0), UAM_PLIC_SIZE, 0, NULL);
}

static const reg plic_regs[] = {
    REG("PRIORITY[]", 0x0, 4, RW, ARR(PLIC_SOURCES, 4)),
    REG("PENDING[]", 0x1000, 4, RD, ARR(PLIC_SOURCES / 32, 4)),
    REG("ENABLE0[]", 0x2000, 4, RW, ARR(PLIC_SOURCES / 32, 4)),
    REG("ENABLE1[]", 0x2080, 4, RW, ARR(PLIC_SOURCES / 32, 4)),
    REG("THRESHOLD0", 0x200000, 4, RW), REG("CLAIM0/COMPLETE0", 0x200004, 4, RW),
    REG("THRESHOLD1", 0x201000, 4, RW), REG("CLAIM1/COMPLETE1", 0x201004, 4, RW),
};

static void plic_src(cx *c, unsigned s, int level)
{
    char in[16];
    snprintf(in, sizeof(in), "in%u", s);
    drive(c, "plic", in, level);
}

static void plic_phases(cx *c)
{
    const uint64_t ctx0 = 0x200000, ctx1 = 0x201000;
    phase(c, "claim");
    wr(c, 0, 4 * 1, 4, 3);
    wr(c, 0, 4 * 5, 4, 5);
    wr(c, 0, 4 * (PLIC_SOURCES - 1), 4, 7);
    wr(c, 0, 0x2000, 4, (1u << 1) | (1u << 5));
    wr(c, 0, 0x2008, 4, 1u << 31);
    wr(c, 0, 0x2080, 4, (1u << 1) | (1u << 5));
    wr(c, 0, ctx0, 4, 0);
    wr(c, 0, ctx1, 4, 0);
    plic_src(c, 1, 1);
    plic_src(c, 5, 1);
    plic_src(c, PLIC_SOURCES - 1, 1);
    rd(c, 0, 0x1000, 4);
    rd(c, 0, 0x1008, 4);
    uint64_t a = rd(c, 0, ctx0 + 4, 4);
    uint64_t b = rd(c, 0, ctx1 + 4, 4);
    uint64_t a2 = rd(c, 0, ctx0 + 4, 4);
    rd(c, 0, ctx1 + 4, 4);
    plic_src(c, 1, 0);
    plic_src(c, 5, 0);
    plic_src(c, PLIC_SOURCES - 1, 0);
    wr(c, 0, ctx0 + 4, 4, a);
    wr(c, 0, ctx1 + 4, 4, b);
    wr(c, 0, ctx0 + 4, 4, a2);
    wr(c, 0, ctx1 + 4, 4, PLIC_SOURCES - 1);   /* not enabled for context 1: ignored */
    wr(c, 0, ctx0 + 4, 4, PLIC_SOURCES);       /* no such source */
    wr(c, 0, ctx0 + 4, 4, 0);
    rd(c, 0, 0x1000, 4);
    rd(c, 0, ctx0 + 4, 4);
    /* the source sink beyond the sources, and source 0 */
    uam_plic_input(c->a.h[0], 0, 1);
    note_call(c, "uam_plic_input", 0, 1, 0);
    uam_plic_input(c->a.h[0], PLIC_SOURCES, 1);
    note_call(c, "uam_plic_input", PLIC_SOURCES, 1, 0);
    rd(c, 0, 0x1000, 4);
    phase_end(c);

    phase(c, "level");
    wr(c, 0, 4 * 10, 4, 2);
    wr(c, 0, 0x2000, 4, 1u << 10);
    plic_src(c, 10, 1);
    rd(c, 0, 0x1000, 4);
    uint64_t s = rd(c, 0, ctx0 + 4, 4);
    rd(c, 0, 0x1000, 4);
    plic_src(c, 10, 0);
    plic_src(c, 10, 1);                        /* high again while in service */
    rd(c, 0, 0x1000, 4);
    wr(c, 0, ctx0 + 4, 4, s);                  /* complete: still high, pending again */
    rd(c, 0, 0x1000, 4);
    s = rd(c, 0, ctx0 + 4, 4);
    plic_src(c, 10, 0);
    wr(c, 0, ctx0 + 4, 4, s);
    rd(c, 0, 0x1000, 4);
    phase_end(c);

    phase(c, "threshold");
    wr(c, 0, 4 * 7, 4, 2);
    wr(c, 0, 0x2000, 4, 1u << 7);
    plic_src(c, 7, 1);
    wr(c, 0, ctx0, 4, 3);
    rd(c, 0, ctx0, 4);
    rd(c, 0, ctx0 + 4, 4);                     /* masked: 0 */
    wr(c, 0, ctx0, 4, 1);
    s = rd(c, 0, ctx0 + 4, 4);
    wr(c, 0, ctx0 + 4, 4, s);
    plic_src(c, 7, 0);
    wr(c, 0, ctx0, 4, 0xFF);                   /* kept to three bits */
    rd(c, 0, ctx0, 4);
    rd(c, 0, ctx0 + 8, 4);                     /* a context offset with no register */
    wr(c, 0, ctx0 + 8, 4, 1);
    rd(c, 0, 0x200000 + 2 * 0x1000, 4);        /* a context that is not there */
    wr(c, 0, 0x200000 + 2 * 0x1000, 4, 1);
    rd(c, 0, 0x2000 + 2 * 0x80, 4);            /* an enable block of no context */
    wr(c, 0, 0x2000 + 2 * 0x80, 4, 1);
    phase_end(c);
}

/* riscv,aclint: two harts. */
static void clint_build(pm *p)
{
    map(p, uam_clint_create(p->m, "clint", 2), BASE(0), UAM_CLINT_SIZE, 0, NULL);
}

static const reg clint_regs[] = {
    REG("MSIP[]", 0x0, 4, RW, ARR(2, 4)),
    REG("MTIMECMP[]", 0x4000, 8, RW, ARR(2, 8)),
    REG("MTIME", 0xBFF8, 8, RW),
};

static void clint_phases(cx *c)
{
    phase(c, "timer");
    uint64_t t = rd(c, 0, 0xBFF8, 8);
    wr(c, 0, 0x4000, 8, t + 5000);             /* hart 0: above mtime */
    wr(c, 0, 0x4008, 8, t - 10);               /* hart 1: below */
    rd(c, 0, 0xBFF8, 4);
    rd(c, 0, 0xBFFC, 4);
    adv(c, 2000);
    rd(c, 0, 0x4000, 8);
    adv(c, 4000);                              /* hart 0's comparison becomes true */
    wr(c, 0, 0x4000, 4, (uint32_t)(t + 20000));   /* low half alone */
    wr(c, 0, 0x4004, 4, (uint32_t)((t + 20000) >> 32));
    rd(c, 0, 0x4004, 4);
    wr(c, 0, 0x4008, 8, ~UINT64_C(0));         /* never */
    wr(c, 0, 0x0, 4, 3);                       /* msip keeps bit 0 */
    rd(c, 0, 0x0, 4);
    wr(c, 0, 0x4, 4, 1);
    wr(c, 0, 0x4, 4, 0);
    phase_end(c);

    phase(c, "mtime");
    wr(c, 0, 0xBFF8, 8, UINT64_C(0x100000000));   /* the offset moves, the timers re-arm */
    rd(c, 0, 0xBFF8, 8);
    wr(c, 0, 0xBFFC, 4, 0);                    /* the high half alone */
    rd(c, 0, 0xBFF8, 8);
    wr(c, 0, 0xBFF8, 4, 1000);
    adv(c, 500);
    rd(c, 0, 0xBFF8, 8);
    wr(c, 0, 0x4000, 8, 30000);
    adv(c, 40000);
    rd(c, 0, 0xBFF8, 8);
    rd(c, 0, 0xBFFC, 8);                       /* crossing the end: reads 0 */
    wr(c, 0, 0xBFFC, 8, 5);                    /* ignored */
    rd(c, 0, 0x400C, 8);                       /* crossing mtimecmp[1]'s end */
    wr(c, 0, 0x400C, 8, 5);
    phase_end(c);
}

/* avr32,intc: the board's 32 groups, big-endian. */
#define AVR32_GROUPS 32u

static void avr32_build(pm *p)
{
    uam_device *d = uam_avr32_intc_create(p->m, "intc", AVR32_GROUPS);
    p->h[0] = d;
    map(p, d, BASE(0), UAM_AVR32_INTC_SIZE, 0, NULL);
}

static const reg avr32_regs[] = {
    REG("IPR[]", 0x000, 4, RW, ARR(AVR32_GROUPS, 4)),
    REG("IRR[]", 0x100, 4, RD, ARR(AVR32_GROUPS, 4)),
    REG("ICR3", 0x200, 4, RD), REG("ICR2", 0x204, 4, RD), REG("ICR1", 0x208, 4, RD),
    REG("ICR0", 0x20C, 4, RD),
};

static void avr32_in(cx *c, unsigned line, int level)
{
    char in[16];
    snprintf(in, sizeof(in), "in%u", line);
    drive(c, "intc", in, level);
}

static void avr32_phases(cx *c)
{
    phase(c, "requests");
    wr(c, 0, 4 * 0, 4, (0u << 30) | 0x10);
    wr(c, 0, 4 * 1, 4, (1u << 30) | 0x20);
    wr(c, 0, 4 * 2, 4, (2u << 30) | 0x30);
    wr(c, 0, 4 * (AVR32_GROUPS - 1), 4, (3u << 30) | 0x3FFF);
    avr32_in(c, 0, 1);
    avr32_in(c, 32 + 3, 1);
    avr32_in(c, 64 + 31, 1);
    avr32_in(c, 32 * (AVR32_GROUPS - 1) + 7, 1);
    for (unsigned k = 0; k < 4; k++)
        rd(c, 0, 0x200 + 4 * k, 4);
    rd(c, 0, 0x100, 4);
    rd(c, 0, 0x104, 4);
    rd(c, 0, 0x100 + 4 * (AVR32_GROUPS - 1), 4);
    wr(c, 0, 4 * 1, 4, (3u << 30) | 0x21);     /* group 1 moves to level 3 */
    for (unsigned k = 0; k < 4; k++)
        rd(c, 0, 0x200 + 4 * k, 4);
    avr32_in(c, 32 + 3, 0);
    avr32_in(c, 0, 0);
    for (unsigned k = 0; k < 4; k++)
        rd(c, 0, 0x200 + 4 * k, 4);
    uam_avr32_intc_input(c->a.h[0], 32 * AVR32_GROUPS, 1);   /* no such group */
    note_call(c, "uam_avr32_intc_input", 32 * AVR32_GROUPS, 1, 0);
    phase_end(c);

    phase(c, "autovector");
    for (unsigned l = 0; l < 5; l++)
        call_ack(c, "intc:autovector", l);
    avr32_in(c, 64 + 31, 0);
    avr32_in(c, 32 * (AVR32_GROUPS - 1) + 7, 0);
    for (unsigned l = 0; l < 4; l++)
        call_ack(c, "intc:autovector", l);
    phase_end(c);
}

/* pic32,intc: the reference board's mx (fixed offsets, 96 sources, 64 vectors, shadow set
 * at level 7) and mz (variable offsets, 256 sources) configurations. */
static void pic32_build_mx(pm *p)
{
    const uam_pic32_intc_config cfg = { .n_irqs = 96, .n_vectors = 64, .variable_offset = false,
                                        .srs_priority = 7 };
    p->k[0] = 0;
    map(p, uam_pic32_intc_create(p->m, "intc", &cfg), BASE(0), UAM_PIC32_INTC_SIZE, 0, NULL);
}

static void pic32_build_mz(pm *p)
{
    const uam_pic32_intc_config cfg = { .n_irqs = 256, .n_vectors = 256, .variable_offset = true,
                                        .srs_priority = 0 };
    p->k[0] = 1;
    map(p, uam_pic32_intc_create(p->m, "intc", &cfg), BASE(0), UAM_PIC32_INTC_SIZE, 0, NULL);
}

#define PIC32_ALIASES(n, a, o, ...)                                                       \
    REG(n a, (o), 4, RW, __VA_ARGS__), REG(n "CLR" a, (o) + 4, 4, WR, __VA_ARGS__),      \
    REG(n "SET" a, (o) + 8, 4, WR, __VA_ARGS__), REG(n "INV" a, (o) + 0xC, 4, WR, __VA_ARGS__)

static const reg pic32_mx_regs[] = {
    PIC32_ALIASES("INTCON", "", 0x000, .count = 1),
    PIC32_ALIASES("INTSTAT", "", 0x010, .count = 1),
    PIC32_ALIASES("IPTMR", "", 0x020, .count = 1),
    PIC32_ALIASES("IFS", "[]", 0x030, ARR(3, 0x10)),
    PIC32_ALIASES("IEC", "[]", 0x060, ARR(3, 0x10)),
    PIC32_ALIASES("IPC", "[]", 0x090, ARR(16, 0x10)),
};

static const reg pic32_mz_regs[] = {
    PIC32_ALIASES("INTCON", "", 0x000, .count = 1),
    PIC32_ALIASES("PRISS", "", 0x010, .count = 1),
    PIC32_ALIASES("INTSTAT", "", 0x020, .count = 1),
    PIC32_ALIASES("IPTMR", "", 0x030, .count = 1),
    PIC32_ALIASES("IFS", "[]", 0x040, ARR(8, 0x10)),
    PIC32_ALIASES("IEC", "[]", 0x0C0, ARR(8, 0x10)),
    PIC32_ALIASES("IPC", "[]", 0x140, ARR(64, 0x10)),
    REG("OFF[]", 0x540, 4, RW, ARR(256, 4)),
};

static void pic32_in(cx *c, unsigned irq, int level)
{
    char in[16];
    snprintf(in, sizeof(in), "in%u", irq);
    drive(c, "intc", in, level);
}

static void pic32_phases(cx *c)
{
    const bool mz = c->a.k[0] != 0;
    const uint64_t ifs = mz ? 0x040 : 0x030, iec = mz ? 0x0C0 : 0x060, ipc = mz ? 0x140 : 0x090;
    const uint64_t intstat = mz ? 0x020 : 0x010;

    phase(c, "aliases");
    const uint64_t regs[3] = { ifs, iec, ipc };
    for (unsigned k = 0; k < 3; k++) {
        wr(c, 0, regs[k], 4, 0x0F0F00F0);
        wr(c, 0, regs[k] + 8, 4, 0x00000F0F);      /* SET */
        rd(c, 0, regs[k], 4);
        wr(c, 0, regs[k] + 4, 4, 0x0000F0F0);      /* CLR */
        rd(c, 0, regs[k], 4);
        wr(c, 0, regs[k] + 0xC, 4, 0xFFFF0000);    /* INV */
        rd(c, 0, regs[k], 4);
        wr(c, 0, regs[k] + 1, 1, 0x5A);            /* a byte into lane 1 of the plain alias */
        rd(c, 0, regs[k], 4);
        wr(c, 0, regs[k] + 0xA, 2, 0x8001);        /* a halfword into the SET alias's upper lane */
        rd(c, 0, regs[k], 4);
        wr(c, 0, regs[k], 4, 0);
    }
    wr(c, 0, 0x008, 4, 1u << 12);                  /* INTCON SET MVEC */
    rd(c, 0, 0x000, 4);
    wr(c, 0, 0x004, 4, 1u << 12);                  /* CLR */
    wr(c, 0, 0x00C, 4, 0xFFFFFFFF);                /* INV: only writable bits move */
    rd(c, 0, 0x000, 4);
    wr(c, 0, 0x000, 4, 0);
    phase_end(c);

    phase(c, "sources");
    /* from a quiet controller: what the sweep left set is cleared first */
    const unsigned nreg = mz ? 8 : 3, nipc = mz ? 64 : 16;
    for (unsigned k = 0; k < nreg; k++) {
        wr(c, 0, iec + 0x10 * k, 4, 0);
        wr(c, 0, ifs + 0x10 * k, 4, 0);
    }
    for (unsigned k = 0; k < nipc; k++)
        wr(c, 0, ipc + 0x10 * k, 4, 0);
    wr(c, 0, 0x000, 4, 0);
    rd(c, 0, intstat, 4);
    /* irq 4 (vector 4: IPC1 byte 0) at priority 5 sub 2; irq 5 at 5 sub 3; irq 6 at 5 sub 3;
     * irq 68 (vector 4 on mx, which folds 68 onto it) */
    wr(c, 0, ipc + 0x10, 4, (5u << 2 | 2) | (5u << 2 | 3) << 8 | (5u << 2 | 3) << 16);
    wr(c, 0, iec + 8, 4, 0x70);                    /* IEC0 SET bits 4-6 */
    pic32_in(c, 4, 1);
    rd(c, 0, intstat, 4);
    pic32_in(c, 6, 1);
    rd(c, 0, intstat, 4);
    pic32_in(c, 5, 1);                             /* ties: lower vector wins */
    rd(c, 0, intstat, 4);
    wr(c, 0, 0x008, 4, 1u << 12);                  /* multi-vector */
    rd(c, 0, intstat, 4);
    if (mz) {
        wr(c, 0, 0x540 + 4 * 5, 4, 0x12345);      /* OFF5 */
        wr(c, 0, 0x010, 4, 0x00500000);           /* PRISS: level 5 -> set 5 */
        rd(c, 0, 0x540 + 4 * 5, 4);
        rd(c, 0, 0x540 + 4 * 300, 4);             /* past the vectors */
        wr(c, 0, 0x540 + 4 * 300, 4, 1);
    }
    wr(c, 0, ipc + 0x10, 4, (7u << 2) | (5u << 2 | 3) << 8);   /* level 7: shadow set on mx */
    rd(c, 0, intstat, 4);
    pic32_in(c, 4, 0);
    pic32_in(c, 5, 0);
    pic32_in(c, 6, 0);
    rd(c, 0, ifs, 4);
    wr(c, 0, ifs + 4, 4, 0x70);                    /* IFS0 CLR */
    rd(c, 0, intstat, 4);
    wr(c, 0, 0x004, 4, 1u << 12);                  /* single vector */
    if (mz)
        wr(c, 0, 0x010, 4, 1);                     /* PRISS SS0 */
    else
        wr(c, 0, 0x008, 4, 1u << 16);              /* INTCON SS0 */
    wr(c, 0, ipc + 0x10 + 0x10 * (mz ? 16 : 0), 4, 0);
    pic32_in(c, mz ? 68 : 68, 1);                  /* mx: vector 4; mz: vector 68 */
    wr(c, 0, iec + 0x28, 4, 0x10);                 /* IEC2 SET bit 4 (irq 68) */
    wr(c, 0, ipc + 0x10 * (mz ? 17 : 1), 4, (3u << 2) | 1);
    rd(c, 0, intstat, 4);
    wr(c, 0, ifs + 0x24, 4, 0x10);                 /* IFS2 CLR: the input still high keeps it */
    rd(c, 0, ifs + 0x20, 4);
    pic32_in(c, 68, 0);
    wr(c, 0, ifs + 0x24, 4, 0x10);
    wr(c, 0, ipc + 0x10, 4, 0);
    wr(c, 0, ipc + 0x10 * (mz ? 17 : 1), 4, 0);
    pic32_in(c, 2, 1);                             /* priority 0: never presented */
    wr(c, 0, iec + 8, 4, 0x4);
    rd(c, 0, intstat, 4);
    pic32_in(c, 2, 0);
    rd(c, 0, 0x1F0, 4);                            /* lanes 1-3 of a register read 0 */
    rd(c, 0, 0x001, 1);
    phase_end(c);
}

/* uam,mcs51-sfr-byte: a port latch, and a plain register (reset value 0x07) whose value is
 * told through its port "value". */
static void sfr_build_port(pm *p)
{
    uam_device *d = uam_mcs51_port_create(p->m, "p1");
    p->h[0] = d;
    map(p, d, BASE(0), 1, 0, NULL);
}

static void sfr_build_reg(pm *p)
{
    uam_device *d = uam_mcs51_reg_create(p->m, "psbank", 0x07);
    p->h[0] = d;
    map(p, d, BASE(0), 1, 0, NULL);
}

static const reg sfr_regs[] = { REG("SFR", 0x0, 1, RW) };

static void sfr_pins(cx *c, uint8_t pins)
{
    uam_mcs51_port_set_pins(c->a.h[0], pins);
    note_call(c, "uam_mcs51_port_set_pins", pins, 0, 0);
}

static void sfr_phases(cx *c)
{
    phase(c, "pins");
    static const uint8_t pins[] = { 0xFF, 0x0F, 0xF0, 0x00, 0xA5 };
    static const uint8_t latch[] = { 0xFF, 0x3C, 0x00 };
    for (unsigned i = 0; i < sizeof(pins); i++) {
        sfr_pins(c, pins[i]);
        for (unsigned j = 0; j < sizeof(latch); j++) {
            wr(c, 0, 0, 1, latch[j]);
            rd(c, 0, 0, 1);
        }
    }
    sfr_pins(c, 0x5A);
    phase_end(c);
}

/* uam,mcs51-serial with a null chardev. */
static void m51ser_build(pm *p)
{
    uam_chardev *cd = null_cd(p, "console");
    map(p, uam_mcs51_serial_create(p->m, "serial0", cd), BASE(0), UAM_MCS51_SERIAL_SIZE, 0, NULL);
}

static const reg m51ser_regs[] = { REG("SCON", 0x0, 1, RW), REG("SBUF", 0x1, 1, RW) };

static void m51ser_phases(cx *c)
{
    uam_backend *cd = &c->a.cd[0]->backend;
    uint8_t buf[300];
    for (unsigned i = 0; i < sizeof(buf); i++)
        buf[i] = (uint8_t)(i * 7 + 3);

    phase(c, "rx");
    wr(c, 0, 0, 1, 0x00);
    push(c, cd, buf, 5);
    rd(c, 0, 0, 1);
    wr(c, 0, 0, 1, 0x10);                      /* REN: the first byte into SBUF */
    for (unsigned i = 0; i < 6; i++) {
        rd(c, 0, 0, 1);
        rd(c, 0, 1, 1);
        wr(c, 0, 0, 1, 0x10);                  /* RI cleared: the next byte */
    }
    push(c, cd, buf, sizeof(buf));             /* more than the FIFO holds */
    for (unsigned i = 0; i < 4; i++) {
        rd(c, 0, 1, 1);
        wr(c, 0, 0, 1, 0x10);
    }
    phase_end(c);

    phase(c, "tx");
    wr(c, 0, 0, 1, 0x00);
    for (unsigned i = 0; i < 3; i++) {
        wr(c, 0, 1, 1, 'a' + i);
        rd(c, 0, 0, 1);
        wr(c, 0, 0, 1, 0x00);                  /* TI cleared */
        rd(c, 0, 0, 1);
    }
    phase_end(c);
}

/* uam,mcs51-timer. */
static void m51tim_build(pm *p)
{
    map(p, uam_mcs51_timer_create(p->m, "timer"), BASE(0), UAM_MCS51_TIMER_SIZE, 0, NULL);
}

static const reg m51tim_regs[] = {
    REG("TCON", 0x0, 1, RW), REG("TMOD", 0x1, 1, RW), REG("TL0", 0x2, 1, RW),
    REG("TL1", 0x3, 1, RW), REG("TH0", 0x4, 1, RW), REG("TH1", 0x5, 1, RW),
};

static void m51tim_read_all(cx *c)
{
    for (unsigned r = 0; r < 6; r++)
        rd(c, 0, r, 1);
}

static void m51tim_phases(cx *c)
{
    phase(c, "modes");
    for (unsigned m = 0; m < 4; m++) {
        wr(c, 0, 0, 1, 0x00);                  /* stop, clear the flags */
        wr(c, 0, 1, 1, m | (m == 3 ? 0x10 : m << 4));   /* mode 3: timer 1 in mode 1 */
        wr(c, 0, 2, 1, 0xF0);
        wr(c, 0, 3, 1, 0xE0);
        wr(c, 0, 4, 1, m == 2 ? 0xF0 : 0xFF);
        wr(c, 0, 5, 1, m == 2 ? 0xE0 : 0xFF);
        wr(c, 0, 0, 1, 0x50);                  /* TR0 | TR1 */
        adv(c, 5);                             /* short of an overflow */
        m51tim_read_all(c);
        adv(c, 100);
        m51tim_read_all(c);
        adv(c, 9000);
        m51tim_read_all(c);
        call_notify(c, "timer:tf0", 0);
        call_notify(c, "timer:tf1", 0);
        rd(c, 0, 0, 1);
        adv(c, 70000);
        m51tim_read_all(c);
    }
    wr(c, 0, 1, 1, 0x33);                      /* timer 1 in mode 3: stopped */
    wr(c, 0, 0, 1, 0x50);
    adv(c, 300);
    m51tim_read_all(c);
    wr(c, 0, 1, 1, 0x44);                      /* counters (C/T): not timed */
    adv(c, 300);
    m51tim_read_all(c);
    phase_end(c);

    phase(c, "pins");
    wr(c, 0, 0, 1, 0x00);
    wr(c, 0, 1, 1, 0x99);                      /* GATE, mode 1, both */
    wr(c, 0, 2, 1, 0x00);
    wr(c, 0, 4, 1, 0xFF);
    wr(c, 0, 0, 1, 0x50);
    drive(c, "timer", "int0", 0);              /* GATE: INT0 low stops timer 0; IE0 follows */
    adv(c, 500);
    m51tim_read_all(c);
    drive(c, "timer", "int0", 1);
    adv(c, 500);
    m51tim_read_all(c);
    wr(c, 0, 0, 1, 0x55);                      /* IT0 | IT1: edge-triggered */
    drive(c, "timer", "int0", 0);
    drive(c, "timer", "int1", 0);
    rd(c, 0, 0, 1);
    call_notify(c, "timer:ie0", 0);
    call_notify(c, "timer:ie1", 0);
    rd(c, 0, 0, 1);
    drive(c, "timer", "int0", 1);
    drive(c, "timer", "int1", 1);
    wr(c, 0, 0, 1, 0x00);                      /* level-triggered: IE follows the pins */
    drive(c, "timer", "int1", 0);
    rd(c, 0, 0, 1);
    call_notify(c, "timer:ie1", 0);            /* level: the acknowledge leaves it */
    call_notify(c, "timer:ie0", 0);
    rd(c, 0, 0, 1);
    drive(c, "timer", "int1", 1);
    rd(c, 0, 0, 1);
    phase_end(c);
}

/* zilog,z80-ctc. */
static void ctc_build(pm *p)
{
    uam_device *d = uam_z80_ctc_create(p->m, "ctc");
    p->h[0] = d;
    map(p, d, BASE(0), UAM_Z80_CTC_SIZE, 0, NULL);
}

static const reg ctc_regs[] = {
    REG("CH0", 0x0, 1, RW), REG("CH1", 0x1, 1, RW), REG("CH2", 0x2, 1, RW), REG("CH3", 0x3, 1, RW),
};

static void ctc_trigger(cx *c, unsigned ch)
{
    uam_z80_ctc_trigger(c->a.h[0], ch);
    note_call(c, "uam_z80_ctc_trigger", ch, 0, 0);
}

static void ctc_pending(cx *c)
{
    note_call(c, "uam_z80_ctc_pending", 0, 0, uam_z80_ctc_pending(c->a.h[0]));
}

static void ctc_phases(cx *c)
{
    phase(c, "timer");
    for (unsigned ch = 0; ch < 4; ch++) {
        /* IE | TC | control; channel 1 with the 256 prescaler, channel 3 trigger-started */
        wr(c, 0, ch, 1, 0x85 | (ch == 1 ? 0x20 : 0) | (ch == 3 ? 0x08 : 0));
        wr(c, 0, ch, 1, ch == 2 ? 0 : 10 + ch);   /* 0: 256 */
    }
    for (unsigned k = 0; k < 3; k++) {
        adv(c, 77);
        for (unsigned ch = 0; ch < 4; ch++)
            rd(c, 0, ch, 1);
    }
    ctc_trigger(c, 3);
    adv(c, 300);
    for (unsigned ch = 0; ch < 4; ch++)
        rd(c, 0, ch, 1);
    adv(c, 5000);                              /* every channel past its period */
    for (unsigned ch = 0; ch < 4; ch++)
        rd(c, 0, ch, 1);
    ctc_pending(c);
    wr(c, 0, 2, 1, 0x45 | 0x80);               /* channel 2: counter, IE, TC */
    wr(c, 0, 2, 1, 3);
    for (unsigned k = 0; k < 4; k++) {
        ctc_trigger(c, 2);
        rd(c, 0, 2, 1);
    }
    ctc_trigger(c, 4);                         /* no such channel */
    wr(c, 0, 3, 1, 0x03);                      /* reset channel 3 */
    ctc_trigger(c, 3);                         /* in reset: ignored */
    rd(c, 0, 3, 1);
    wr(c, 0, 1, 1, 0x01);                      /* control without IE: its request drops */
    phase_end(c);

    phase(c, "vector");
    wr(c, 0, 0, 1, 0x56);                      /* bit 0 clear: the vector (0x50) */
    wr(c, 0, 1, 1, 0x56);                      /* on another channel: nothing */
    rd(c, 0, 0, 1);
    phase_end(c);

    phase(c, "inta-reti");
    ctc_pending(c);
    for (unsigned k = 0; k < 3; k++) {
        call_ack(c, "ctc:inta", 0);
        ctc_pending(c);
        call_ack(c, "ctc:inta", 1);            /* another byte: 0xFF */
        call_notify(c, "ctc:reti", 0);
        ctc_pending(c);
        adv(c, 400);
    }
    for (unsigned ch = 0; ch < 4; ch++)
        wr(c, 0, ch, 1, 0x03);
    call_ack(c, "ctc:inta", 0);                /* nothing pending: 0xFF */
    call_notify(c, "ctc:reti", 0);
    phase_end(c);
}

/* arm,gicv2-dist and arm,gicv2-cpu: the reference board's 96 ids, one CPU. */
#define GIC_IRQS 96u

static void gic_build(pm *p)
{
    uam_device *d = uam_gic_create(p->m, "gic", GIC_IRQS, 1);
    map(p, d, BASE(0), UAM_GIC_DIST_SIZE, 0, NULL);
    map(p, d ? uam_gic_cpu_iface(d) : NULL, BASE(1), UAM_GIC_CPU_SIZE, 0, NULL);
}

static const reg gic_regs[] = {
    REG("GICD_CTLR", 0x000, 4, RW), REG("GICD_TYPER", 0x004, 4, RD),
    REG("GICD_IIDR", 0x008, 4, RD), REG("GICD_IGROUPR[]", 0x080, 4, RW, ARR(GIC_IRQS / 32, 4)),
    REG("GICD_ISENABLER[]", 0x100, 4, RW, ARR(GIC_IRQS / 32, 4)),
    REG("GICD_ICENABLER[]", 0x180, 4, RW, ARR(GIC_IRQS / 32, 4)),
    REG("GICD_ISPENDR[]", 0x200, 4, RW, ARR(GIC_IRQS / 32, 4)),
    REG("GICD_ICPENDR[]", 0x280, 4, RW, ARR(GIC_IRQS / 32, 4)),
    REG("GICD_ISACTIVER[]", 0x300, 4, RW, ARR(GIC_IRQS / 32, 4)),
    REG("GICD_ICACTIVER[]", 0x380, 4, RW, ARR(GIC_IRQS / 32, 4)),
    REG("GICD_IPRIORITYR[]", 0x400, 4, RW, ARR(GIC_IRQS / 4, 4)),
    REG("GICD_ITARGETSR[]", 0x800, 4, RW, ARR(GIC_IRQS / 4, 4)),
    REG("GICD_ICFGR[]", 0xC00, 4, RW, ARR(GIC_IRQS / 16, 4)),
    REG("GICD_SGIR", 0xF00, 4, WR),
    REG("GICC_CTLR", 0x00, 4, RW, AT(1)), REG("GICC_PMR", 0x04, 4, RW, AT(1)),
    REG("GICC_BPR", 0x08, 4, RW, AT(1)), REG("GICC_IAR", 0x0C, 4, RD, AT(1)),
    REG("GICC_EOIR", 0x10, 4, WR, AT(1)), REG("GICC_RPR", 0x14, 4, RD, AT(1)),
    REG("GICC_HPPIR", 0x18, 4, RD, AT(1)), REG("GICC_IIDR", 0xFC, 4, RD, AT(1)),
};

/* Claim (IAR), the pending and active words, then EOI of what was claimed. */
static uint64_t gic_claim(cx *c)
{
    uint64_t id = rd(c, 1, 0x0C, 4);
    rd(c, 1, 0x14, 4);
    rd(c, 1, 0x18, 4);
    for (unsigned w = 0; w < GIC_IRQS / 32; w++) {
        rd(c, 0, 0x200 + 4 * w, 4);
        rd(c, 0, 0x300 + 4 * w, 4);
    }
    return id;
}

static void gic_phases(cx *c)
{
    phase(c, "spi");
    wr(c, 0, 0x000, 4, 1);
    wr(c, 1, 0x00, 4, 1);
    wr(c, 1, 0x04, 4, 0xF0);
    wr(c, 0, 0x100 + 4, 4, (1u << 8) | (1u << 9));       /* enable ids 40, 41 */
    wr(c, 0, 0x400 + 40, 1, 0x80);
    wr(c, 0, 0x400 + 41, 1, 0x40);
    wr(c, 0, 0x800 + 40, 1, 0x01);                       /* one CPU: ignored */
    wr(c, 0, 0xC00 + 8, 4, 2u << (2 * 9));               /* id 41 edge-triggered */
    rd(c, 0, 0xC00 + 8, 4);
    drive(c, "gic", "in40", 1);
    drive(c, "gic", "in41", 1);
    uint64_t a = gic_claim(c);                           /* 41: higher priority */
    uint64_t b = gic_claim(c);                           /* 40 is masked by the running priority */
    wr(c, 1, 0x10, 4, a);
    b = gic_claim(c);
    drive(c, "gic", "in41", 0);
    drive(c, "gic", "in40", 0);
    wr(c, 1, 0x10, 4, b);
    drive(c, "gic", "in41", 1);                          /* an edge latches */
    drive(c, "gic", "in41", 0);
    gic_claim(c);
    wr(c, 1, 0x10, 4, 41);
    wr(c, 1, 0x10, 4, 41);                               /* not active: ignored */
    wr(c, 1, 0x10, 4, 1023);
    uam_gic_input(uam_machine_find(c->a.m, "gic"), 5, 1);         /* an SGI id: ignored */
    note_call(c, "uam_gic_input", 5, 1, 0);
    uam_gic_input(uam_machine_find(c->a.m, "gic"), GIC_IRQS, 1);  /* beyond the ids */
    note_call(c, "uam_gic_input", GIC_IRQS, 1, 0);
    wr(c, 0, 0x200 + 4, 4, 1u << 8);                     /* ISPENDR: 40 pending by software */
    wr(c, 0, 0x300 + 4, 4, 1u << 9);                     /* ISACTIVER: 41 active by software */
    gic_claim(c);
    wr(c, 0, 0x280 + 4, 4, 1u << 8);
    wr(c, 0, 0x380 + 4, 4, 1u << 9);
    wr(c, 0, 0x180 + 4, 4, 1u << 8);
    rd(c, 0, 0x100 + 4, 4);
    phase_end(c);

    phase(c, "sgi");
    wr(c, 0, 0x100, 4, 0xFFFF);                          /* SGIs enabled */
    wr(c, 0, 0x400 + 3, 1, 0x20);
    for (unsigned f = 0; f < 4; f++) {
        wr(c, 0, 0xF00, 4, (f << 24) | (1u << 16) | 3);
        rd(c, 0, 0x200, 4);
        uint64_t id = gic_claim(c);
        wr(c, 1, 0x10, 4, id);
    }
    wr(c, 0, 0x200, 4, 1u << 3 | 1u << 20);             /* ISPENDR word 0: SGI from itself */
    rd(c, 0, 0x200, 4);
    wr(c, 0, 0x280, 4, 1u << 3);
    rd(c, 0, 0x200, 4);
    wr(c, 0, 0x200, 4, 1u << 3);
    uint64_t id = gic_claim(c);
    wr(c, 1, 0x10, 4, id);
    phase_end(c);

    phase(c, "ppi");
    wr(c, 0, 0x100, 4, 1u << 27);
    wr(c, 0, 0x400 + 27, 1, 0x10);
    drive(c, "gic", "ppi0.27", 1);
    id = gic_claim(c);
    drive(c, "gic", "ppi0.27", 0);
    wr(c, 1, 0x10, 4, id);
    gic_claim(c);
    phase_end(c);

    phase(c, "pmr");
    wr(c, 0, 0x100 + 4, 4, 1u << 10);
    wr(c, 0, 0x400 + 42, 1, 0xA0);
    drive(c, "gic", "in42", 1);
    wr(c, 1, 0x04, 4, 0x80);                             /* masked by PMR */
    gic_claim(c);
    wr(c, 1, 0x04, 4, 0x1FF);                            /* kept to eight bits */
    rd(c, 1, 0x04, 4);
    wr(c, 1, 0x08, 4, 0xF);                              /* BPR kept to three bits */
    rd(c, 1, 0x08, 4);
    id = gic_claim(c);
    wr(c, 1, 0x10, 4, id);
    wr(c, 1, 0x00, 4, 0);                                /* the interface off: spurious */
    gic_claim(c);
    wr(c, 1, 0x00, 4, 1);
    drive(c, "gic", "in42", 0);
    rd(c, 1, 0x20, 4);                                   /* no register */
    wr(c, 1, 0x20, 4, 1);
    phase_end(c);
}

/* ext-id: the example board's block, big-endian, ID 0x12345678. */
static void extid_build(pm *p)
{
    map(p, ext_id_create(p->m, "ext-id", 0x12345678), BASE(0), EXT_ID_SIZE, 0, NULL);
}

static const reg extid_regs[] = { REG("ID", 0x0, 4, RD), REG("SCRATCH", 0x4, 4, RW) };

/* ---- x86 platform: ioapic, port92, postcode, smi-port, debug-console, lpt ------------- */

/* x86,ioapic: IOREGSEL, IOWIN (a window into ID, VER, ARB and the 24 entries), EOI. */
static void ioapic_build(pm *p)
{
    map(p, uam_ioapic_create(p->m, "ioapic", 0), BASE(0), UAM_IOAPIC_SIZE, 0, NULL);
}

static const reg ioapic_regs[] = {
    REG("IOREGSEL", 0x00, 4, RW),
    REG("IOWIN", 0x10, 4, RW),
    REG("IOWIN:ID", 0x10, 4, RW, WIN(0, 0x00, 4, 0x00)),
    REG("IOWIN:VER", 0x10, 4, RD, WIN(0, 0x00, 4, 0x01)),
    REG("IOWIN:ARB", 0x10, 4, RD, WIN(0, 0x00, 4, 0x02)),
    REG("IOWIN:RTE[].lo", 0x10, 4, RW, ARR(24, 0), WIN(0, 0x00, 4, 0x10), STEP(2)),
    REG("IOWIN:RTE[].hi", 0x10, 4, RW, ARR(24, 0), WIN(0, 0x00, 4, 0x11), STEP(2)),
    REG("IOWIN:[0x40]", 0x10, 4, RW, WIN(0, 0x00, 4, 0x40)),
    REG("EOI", 0x40, 4, WR),
};

static void ioapic_rte(cx *c, unsigned pin, uint64_t e)
{
    wr(c, 0, 0x00, 4, 0x10 + 2 * pin);
    wr(c, 0, 0x10, 4, (uint32_t)e);
    wr(c, 0, 0x00, 4, 0x11 + 2 * pin);
    wr(c, 0, 0x10, 4, (uint32_t)(e >> 32));
    wr(c, 0, 0x00, 4, 0x10 + 2 * pin);
    rd(c, 0, 0x10, 4);
}

static void ioapic_phases(cx *c)
{
    phase(c, "edge");
    ioapic_rte(c, 0, UINT64_C(0x0100000000000030));            /* fixed, physical, dest 1 */
    ioapic_rte(c, 23, UINT64_C(0x0300000000002931));           /* logical, lowest, active low */
    drive(c, "ioapic", "in0", 1);
    drive(c, "ioapic", "in0", 1);
    drive(c, "ioapic", "in0", 0);
    drive(c, "ioapic", "in23", 1);
    drive(c, "ioapic", "in23", 0);                             /* asserted: active low */
    drive(c, "ioapic", "in23", 1);
    ioapic_rte(c, 0, UINT64_C(0x10030));                        /* masked */
    drive(c, "ioapic", "in0", 1);
    drive(c, "ioapic", "in0", 0);
    phase_end(c);

    phase(c, "level");
    ioapic_rte(c, 23, UINT64_C(0x0200000000018041));           /* level, masked */
    drive(c, "ioapic", "in23", 1);
    ioapic_rte(c, 23, UINT64_C(0x0200000000008041));           /* unmasked: the held level */
    drive(c, "ioapic", "in23", 1);                             /* Remote IRR: no repeat */
    wr(c, 0, 0x40, 4, 0x41);                                   /* EOI, still asserted */
    drive(c, "ioapic", "in23", 0);
    wr(c, 0, 0x40, 4, 0x41);
    wr(c, 0, 0x40, 4, 0x99);
    drive(c, "ioapic", "in23", 1);
    ioapic_rte(c, 23, UINT64_C(0x0200000000000041));           /* edge: Remote IRR clears */
    drive(c, "ioapic", "in23", 0);
    phase_end(c);

    phase(c, "eoi-port");
    ioapic_rte(c, 5, UINT64_C(0x8052));
    drive(c, "ioapic", "in5", 1);
    call_port(c, "ioapic:eoi", 0x52, 0, 0, 0, 0);
    call_port(c, "ioapic:eoi", 0x53, 0, 0, 0, 0);
    drive(c, "ioapic", "in5", 0);
    call_port(c, "ioapic:eoi", 0x52, 0, 0, 0, 0);
    wr(c, 0, 0x00, 4, 0x00);
    wr(c, 0, 0x10, 4, 0x0F000000);
    rd(c, 0, 0x10, 4);
    wr(c, 0, 0x00, 4, 0x02);
    rd(c, 0, 0x10, 4);
    phase_end(c);
}

/* pc,port92: A20 and the reset pulse. */
static void port92_build(pm *p)
{
    map(p, uam_pc_sysctl_create(p->m, "port92"), BASE(0), 1, 0, NULL);
}

static const reg port92_regs[] = { REG("PORT92", 0x0, 1, RW) };

static void port92_phases(cx *c)
{
    phase(c, "a20");
    wr(c, 0, 0, 1, 0x02);
    rd(c, 0, 0, 1);
    wr(c, 0, 0, 1, 0xFE);
    rd(c, 0, 0, 1);
    wr(c, 0, 0, 1, 0x00);
    rd(c, 0, 0, 1);
    phase_end(c);

    phase(c, "reset-pulse");
    wr(c, 0, 0, 1, 0x02);
    wr(c, 0, 0, 1, 0x03);             /* bit 0 rises: a pulse */
    wr(c, 0, 0, 1, 0x03);             /* held: none */
    wr(c, 0, 0, 1, 0x00);
    wr(c, 0, 0, 1, 0x01);
    rd(c, 0, 0, 1);
    phase_end(c);
}

/* pc,postcode, pc,smi-port, debug-console: one register each. */
static void postcode_build(pm *p)
{
    map(p, uam_postcode_create(p->m, "post"), BASE(0), 1, 0, NULL);
}

static const reg postcode_regs[] = { REG("POST", 0x0, 1, RW) };

static void smiport_build(pm *p)
{
    map(p, uam_smi_port_create(p->m, "smi"), BASE(0), 1, 0, NULL);
}

static const reg smiport_regs[] = { REG("APM_CNT", 0x0, 1, RW) };

static void debugcon_build(pm *p)
{
    uam_chardev *cd = null_cd(p, "debug");
    map(p, uam_debugcon_create(p->m, "debugcon", cd, 0xE9), BASE(0), 1, 0, NULL);
}

static const reg debugcon_regs[] = { REG("DATA", 0x0, 1, RW) };

/* pc,parallel: data, status, control. */
static void lpt_build(pm *p)
{
    uam_chardev *cd = null_cd(p, "printer");
    map(p, uam_lpt_create(p->m, "lpt", cd), BASE(0), 3, 0, NULL);
}

static const reg lpt_regs[] = {
    REG("DATA", 0x0, 1, RW), REG("STATUS", 0x1, 1, RD), REG("CONTROL", 0x2, 1, RW),
};

static void lpt_phases(cx *c)
{
    phase(c, "strobe");
    wr(c, 0, 2, 1, 0x0C);
    wr(c, 0, 0, 1, 0x41);
    wr(c, 0, 2, 1, 0x1D);             /* STROBE high, IRQ enabled */
    wr(c, 0, 2, 1, 0x1C);             /* falling edge: the byte goes out, ACK pulses */
    wr(c, 0, 0, 1, 0x42);
    wr(c, 0, 2, 1, 0x0D);
    wr(c, 0, 2, 1, 0x0C);             /* without IRQ: the byte only */
    rd(c, 0, 1, 1);
    wr(c, 0, 2, 1, 0x2C);             /* DIR: the data port reads the lines */
    rd(c, 0, 0, 1);
    rd(c, 0, 2, 1);
    wr(c, 0, 2, 1, 0x0C);
    rd(c, 0, 0, 1);
    phase_end(c);
}

/* ---- i8237: two controllers and the page registers ------------------------------------- */

static void i8237_build(pm *p)
{
    ram(p, 0, 0x10000);
    uam_device *d = uam_i8237_create(p->m, "dma", uam_machine_space(p->m));
    p->h[0] = d;
    p->view[p->nview++] = uam_i8237_dma2(d);
    p->view[p->nview++] = uam_i8237_page(d);
    map(p, d, BASE(0), 16, 0, NULL);
    map(p, uam_i8237_dma2(d), BASE(1), 32, 0, "dma2");
    map(p, uam_i8237_page(d), BASE(2), 15, 0, "dma-page");
}

#define I8237_CTL(r, sh, sfx)                                                                 \
    REG("ADDR0" sfx, 0x0 << (sh), 1, RW, AT(r)), REG("COUNT0" sfx, 0x1 << (sh), 1, RW, AT(r)), \
    REG("ADDR1" sfx, 0x2 << (sh), 1, RW, AT(r)), REG("COUNT1" sfx, 0x3 << (sh), 1, RW, AT(r)), \
    REG("ADDR2" sfx, 0x4 << (sh), 1, RW, AT(r)), REG("COUNT2" sfx, 0x5 << (sh), 1, RW, AT(r)), \
    REG("ADDR3" sfx, 0x6 << (sh), 1, RW, AT(r)), REG("COUNT3" sfx, 0x7 << (sh), 1, RW, AT(r)), \
    REG("STATUS/COMMAND" sfx, 0x8 << (sh), 1, RW, AT(r)),                                     \
    REG("REQUEST" sfx, 0x9 << (sh), 1, WR, AT(r)),                                            \
    REG("SINGLE_MASK" sfx, 0xA << (sh), 1, WR, AT(r)),                                        \
    REG("MODE" sfx, 0xB << (sh), 1, WR, AT(r)),                                               \
    REG("CLEAR_FF" sfx, 0xC << (sh), 1, WR, AT(r)),                                           \
    REG("TEMP/MASTER_CLEAR" sfx, 0xD << (sh), 1, RW, AT(r)),                                  \
    REG("CLEAR_MASK" sfx, 0xE << (sh), 1, WR, AT(r)),                                         \
    REG("MASK" sfx, 0xF << (sh), 1, RW, AT(r))

static const reg i8237_regs[] = {
    I8237_CTL(0, 0, ""),
    I8237_CTL(1, 1, ".2"),
    REG("PAGE[]", 0x0, 1, RW, AT(2), ARR(15, 1)),
};

static void i8237_xfer(cx *c, unsigned chan, unsigned len)
{
    uint8_t buf[128];
    bool tc = false;
    for (unsigned i = 0; i < sizeof(buf); i++)
        buf[i] = (uint8_t)(0xC0 + i);
    unsigned n = uam_i8237_transfer(c->a.h[0], chan, buf, len, &tc);
    char nm[48];
    snprintf(nm, sizeof(nm), "uam_i8237_transfer ch%u", chan);
    note_call(c, nm, len, fnv_of(buf, sizeof(buf)), (uint64_t)n | (uint64_t)tc << 32);
}

static void i8237_phases(cx *c)
{
    phase(c, "program");
    wr(c, 0, 0xD, 1, 0);              /* master clear */
    wr(c, 0, 0xC, 1, 0);              /* flip-flop */
    wr(c, 0, 0x2, 1, 0x00);           /* channel 1 address 0x1000 */
    wr(c, 0, 0x2, 1, 0x10);
    wr(c, 0, 0x3, 1, 0x0F);           /* count 0x000F: 16 bytes */
    wr(c, 0, 0x3, 1, 0x00);
    wr(c, 0, 0xB, 1, 0x45);           /* single, write transfer, channel 1 */
    wr(c, 2, 0x2, 1, 0x00);           /* channel 1's page */
    wr(c, 0, 0xA, 1, 0x01);           /* unmask channel 1 */
    wr(c, 0, 0x4, 1, 0x00);           /* channel 2: 0x2010, count 7, decrement, autoinit, read */
    wr(c, 0, 0x4, 1, 0x20);
    wr(c, 0, 0x5, 1, 0x07);
    wr(c, 0, 0x5, 1, 0x00);
    wr(c, 0, 0xB, 1, 0x7A);
    wr(c, 0, 0xA, 1, 0x02);
    wr(c, 0, 0xB, 1, 0x43);           /* channel 3: verify */
    wr(c, 0, 0xA, 1, 0x03);
    wr(c, 1, 0xC << 1, 1, 0);         /* controller 2: channel 5 at word 0x0800, count 3 */
    wr(c, 1, 0x2 << 1, 1, 0x00);
    wr(c, 1, 0x2 << 1, 1, 0x08);
    wr(c, 1, 0x3 << 1, 1, 0x03);
    wr(c, 1, 0x3 << 1, 1, 0x00);
    wr(c, 1, 0xB << 1, 1, 0x49);      /* single, read transfer, channel 5 */
    wr(c, 2, 0xA, 1, 0x00);           /* channel 5's page */
    wr(c, 1, 0xA << 1, 1, 0x01);
    rd(c, 0, 0x2, 1);
    rd(c, 0, 0x2, 1);
    rd(c, 0, 0xF, 1);
    rd(c, 1, 0xF << 1, 1);
    phase_end(c);

    phase(c, "transfer");
    i8237_xfer(c, 1, 64);             /* to terminal count: masked after */
    i8237_xfer(c, 1, 4);
    i8237_xfer(c, 2, 5);
    i8237_xfer(c, 2, 16);             /* auto-initialises */
    i8237_xfer(c, 3, 3);
    i8237_xfer(c, 5, 16);
    i8237_xfer(c, 4, 8);
    i8237_xfer(c, 8, 8);
    i8237_xfer(c, 0, 8);              /* masked */
    note_call(c, "uam_i8237_writes_memory", 1, uam_i8237_writes_memory(c->a.h[0], 1), 0);
    note_call(c, "uam_i8237_writes_memory", 2, uam_i8237_writes_memory(c->a.h[0], 2), 0);
    note_call(c, "uam_i8237_writes_memory", 9, uam_i8237_writes_memory(c->a.h[0], 9), 0);
    wr(c, 0, 0xA, 1, 0x02);           /* channel 2 through its port */
    call_port(c, "dma:ch2", 6, 0, 0, 0, 0);
    wr(c, 0, 0x8, 1, 0x04);           /* the controller disabled */
    call_port(c, "dma:ch2", 6, 0, 0, 0, 0);
    wr(c, 0, 0x8, 1, 0x00);
    phase_end(c);

    phase(c, "status");
    wr(c, 0, 0x9, 1, 0x06);           /* request channel 2 */
    wr(c, 0, 0x9, 1, 0x07);
    wr(c, 0, 0x9, 1, 0x03);           /* cleared */
    rd(c, 0, 0x8, 1);                 /* terminal counts, then cleared by the read */
    rd(c, 0, 0x8, 1);
    rd(c, 1, 0x8 << 1, 1);
    rd(c, 1, 0x8 << 1, 1);
    rd(c, 0, 0xD, 1);
    wr(c, 0, 0xE, 1, 0);              /* clear mask */
    rd(c, 0, 0xF, 1);
    wr(c, 0, 0xF, 1, 0x0A);
    rd(c, 0, 0xF, 1);
    wr(c, 0, 0xA, 1, 0x04 | 0x01);
    rd(c, 0, 0xF, 1);
    rd(c, 1, (0xF << 1) | 1, 1);      /* the odd byte of controller 2 */
    wr(c, 1, (0x8 << 1) | 1, 1, 0x55);
    rd(c, 2, 0x7, 1);
    phase_end(c);
}

/* ---- mc146818: the RTC and its second bank --------------------------------------------- */

#define RTC_EPOCH UINT64_C(1767225600)     /* 2026-01-01 00:00:00 UTC */
#define RTC_SEC   UINT64_C(100000000)      /* ticks of a second: the default clock */

static void rtc_build(pm *p)
{
    uam_device *d = uam_mc146818_create(p->m, "rtc", RTC_EPOCH);
    p->h[0] = d;
    p->view[p->nview++] = uam_mc146818_bank1(d);
    map(p, d, BASE(0), 2, 0, NULL);
    map(p, uam_mc146818_bank1(d), BASE(1), 2, 0, "rtc-bank1");
}

#define RTC_NAMED(n, i) REG("DATA:" n, 0x1, 1, RW, WIN(0, 0x0, 1, i))

static const reg rtc_regs[] = {
    REG("INDEX", 0x0, 1, RW),
    REG("DATA", 0x1, 1, RW),
    RTC_NAMED("SEC", 0x0), RTC_NAMED("SEC_ALARM", 0x1), RTC_NAMED("MIN", 0x2),
    RTC_NAMED("MIN_ALARM", 0x3), RTC_NAMED("HOUR", 0x4), RTC_NAMED("HOUR_ALARM", 0x5),
    RTC_NAMED("WDAY", 0x6), RTC_NAMED("MDAY", 0x7), RTC_NAMED("MON", 0x8),
    RTC_NAMED("YEAR", 0x9), RTC_NAMED("A", 0xA), RTC_NAMED("B", 0xB), RTC_NAMED("C", 0xC),
    RTC_NAMED("D", 0xD), RTC_NAMED("CENTURY", 0x32),
    REG("DATA:RAM[]", 0x1, 1, RW, ARR(128, 0), WIN(0, 0x0, 1, 0), STEP(1), EVERY),
    REG("INDEX1", 0x0, 1, RW, AT(1)),
    REG("DATA1", 0x1, 1, RW, AT(1)),
    REG("DATA1:RAM[]", 0x1, 1, RW, AT(1), ARR(128, 0), WIN(1, 0x0, 1, 0), STEP(1), EVERY),
};

static uint64_t rtc_get(cx *c, unsigned i)
{
    wr(c, 0, 0, 1, i);
    return rd(c, 0, 1, 1);
}

static void rtc_put(cx *c, unsigned i, uint64_t v)
{
    wr(c, 0, 0, 1, i);
    wr(c, 0, 1, 1, v);
}

static void rtc_time(cx *c)
{
    static const unsigned t[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 0x32 };
    for (unsigned k = 0; k < sizeof(t) / sizeof(t[0]); k++)
        rtc_get(c, t[k]);
}

static void rtc_phases(cx *c)
{
    uam_device *d = c->a.h[0];

    phase(c, "ram");
    wr(c, 0, 0, 1, 0x90);             /* NMI masked, index 0x10 */
    note_call(c, "uam_mc146818_nmi_masked", 0, 0, uam_mc146818_nmi_masked(d));
    wr(c, 0, 1, 1, 0x3C);
    rd(c, 0, 1, 1);
    rd(c, 0, 0, 1);
    wr(c, 0, 0, 1, 0x10);
    note_call(c, "uam_mc146818_nmi_masked", 0, 0, uam_mc146818_nmi_masked(d));
    rd(c, 0, 1, 1);
    wr(c, 1, 0, 1, 0x85);             /* bank 1: index 0x05, bit 7 ignored */
    wr(c, 1, 1, 1, 0xC3);
    rd(c, 1, 1, 1);
    rd(c, 1, 0, 1);
    uam_mc146818_nvram_set(d, 0x40, 0x12);
    uam_mc146818_nvram_set(d, 0x0B, 0x12);    /* a clock register: refused */
    uam_mc146818_nvram_set(d, 0x85, 0x34);
    note_call(c, "uam_mc146818_nvram_get", 0x40, 0, uam_mc146818_nvram_get(d, 0x40));
    note_call(c, "uam_mc146818_nvram_get", 0x85, 0, uam_mc146818_nvram_get(d, 0x85));
    note_call(c, "uam_mc146818_nvram_get", 0x100, 0, uam_mc146818_nvram_get(d, 0x100));
    rtc_get(c, 0x40);
    phase_end(c);

    phase(c, "modes");
    static const uint8_t bs[] = { 0x02, 0x06, 0x00, 0x04 };
    for (unsigned k = 0; k < 4; k++) {
        rtc_put(c, 0xB, bs[k]);
        rtc_time(c);
        rtc_get(c, 0xB);
    }
    rtc_put(c, 0xB, 0x00);            /* 12-hour BCD: 3 PM */
    rtc_put(c, 0x4, 0x83);
    rtc_get(c, 0x4);
    rtc_put(c, 0x4, 0x12);            /* 12 AM */
    rtc_get(c, 0x4);
    rtc_put(c, 0xB, 0x02);
    rtc_get(c, 0x4);
    phase_end(c);

    phase(c, "set");
    rtc_put(c, 0xB, 0x82);            /* SET, 24-hour BCD */
    rtc_put(c, 0x0, 0x45);
    rtc_put(c, 0x2, 0x30);
    rtc_put(c, 0x4, 0x23);
    rtc_put(c, 0x6, 0x03);            /* ignored: follows from the date */
    rtc_put(c, 0x7, 0x00);            /* 0: day 1 */
    rtc_put(c, 0x7, 0x29);
    rtc_put(c, 0x8, 0x13);            /* out of range: month 1 */
    rtc_put(c, 0x8, 0x02);
    rtc_put(c, 0x9, 0x28);
    rtc_put(c, 0x32, 0x20);
    rtc_put(c, 0x5, 0x23);            /* an alarm byte: plain storage */
    adv(c, 2 * RTC_SEC);
    rtc_time(c);
    rtc_get(c, 0xA);                  /* no UIP while SET */
    rtc_put(c, 0xB, 0x02);
    adv(c, RTC_SEC);
    rtc_time(c);
    rtc_put(c, 0xD, 0x00);            /* read-only */
    rtc_put(c, 0xC, 0xFF);
    rtc_get(c, 0xD);
    phase_end(c);

    phase(c, "irq");
    rtc_put(c, 0xA, 0x26);            /* 1024 Hz */
    rtc_put(c, 0xB, 0x42);            /* PIE */
    adv(c, 300000);
    rtc_get(c, 0xC);
    rtc_get(c, 0xC);
    rtc_put(c, 0xA, 0x21);            /* rate 1: 256 Hz */
    adv(c, 500000);
    rtc_get(c, 0xC);
    rtc_put(c, 0xA, 0x20);            /* rate 0: none */
    rtc_put(c, 0x1, 0xC0);            /* alarms: any second, minute and hour */
    rtc_put(c, 0x3, 0xC0);
    rtc_put(c, 0x5, 0xC0);
    rtc_put(c, 0xB, 0x32);            /* AIE, UIE */
    adv(c, 2 * RTC_SEC);
    rtc_get(c, 0xC);
    rtc_put(c, 0x1, 0x59);            /* an alarm that does not match */
    adv(c, RTC_SEC);
    rtc_get(c, 0xC);
    rtc_put(c, 0xB, 0x82);            /* SET forces UIE off; no update while set */
    rtc_get(c, 0xB);
    rtc_put(c, 0xB, 0x02);
    uint64_t frac = uam_sched_now(c->a.sched) % RTC_SEC;
    adv(c, RTC_SEC - frac - 10000);   /* inside the last 244 us of a second: UIP */
    rtc_get(c, 0xA);
    rtc_get(c, 0x0);
    phase_end(c);
}

/* ---- hpet ------------------------------------------------------------------------------ */

static void hpet_build(pm *p)
{
    uam_device *d = uam_hpet_create(p->m, "hpet");
    p->h[0] = d;
    map(p, d, BASE(0), UAM_HPET_SIZE, 0, NULL);
}

static const reg hpet_regs[] = {
    REG("GCAP_ID", 0x000, 8, RD),
    REG("GEN_CONF", 0x010, 8, RW),
    REG("GINTR_STA", 0x020, 8, RW),
    REG("MAIN_CNT", 0x0F0, 8, RW),
    REG("TIMn_CONF[]", 0x100, 8, RW, ARR(3, 0x20)),
    REG("TIMn_COMP[]", 0x108, 8, RW, ARR(3, 0x20)),
    REG("TIMn_FSB[]", 0x110, 8, RW, ARR(3, 0x20)),
};

static void hpet_phases(cx *c)
{
    phase(c, "run");
    wr(c, 0, 0x010, 8, 0);
    wr(c, 0, 0x0F0, 8, 0);
    wr(c, 0, 0x100, 8, 0x4C);         /* T0: interrupt, periodic, value set */
    wr(c, 0, 0x108, 8, 1000);         /* the first comparator */
    wr(c, 0, 0x108, 8, 1000);         /* then the period */
    wr(c, 0, 0x120, 8, 0x406);        /* T1: level, interrupt, route 2 */
    wr(c, 0, 0x128, 8, 3000);
    wr(c, 0, 0x140, 8, 0xB04);        /* T2: edge, 32-bit, route 5 */
    wr(c, 0, 0x148, 8, 5000);
    wr(c, 0, 0x010, 8, 1);
    for (unsigned k = 0; k < 4; k++) {
        adv(c, 12000);
        rd(c, 0, 0x0F0, 8);
        rd(c, 0, 0x020, 8);
    }
    wr(c, 0, 0x020, 8, 2);            /* T1's status, write one to clear */
    rd(c, 0, 0x020, 8);
    wr(c, 0, 0x100, 8, 0x44);         /* T0 periodic: a comparator write sets the period */
    wr(c, 0, 0x108, 8, 500);
    adv(c, 10000);
    rd(c, 0, 0x108, 8);
    wr(c, 0, 0x120, 8, 0x406);
    wr(c, 0, 0x128, 8, 0);            /* far in the past: a full wrap away */
    wr(c, 0, 0x140, 8, 0xB04);
    wr(c, 0, 0x148, 8, 0);
    wr(c, 0, 0x100, 8, 0x0);
    wr(c, 0, 0x010, 8, 0);
    phase_end(c);

    phase(c, "halted-counter");
    wr(c, 0, 0x0F0, 8, 0x1234);
    rd(c, 0, 0x0F0, 8);
    wr(c, 0, 0x0F4, 4, 0x1);
    rd(c, 0, 0x0F0, 8);
    wr(c, 0, 0x010, 8, 1);
    adv(c, 7000);
    wr(c, 0, 0x0F0, 8, 0x55);         /* running: ignored */
    rd(c, 0, 0x0F0, 8);
    wr(c, 0, 0x010, 8, 0);
    rd(c, 0, 0x0F0, 4);
    rd(c, 0, 0x0F4, 4);
    phase_end(c);

    phase(c, "legacy");
    wr(c, 0, 0x100, 8, 0x06);         /* T0, T1 level */
    wr(c, 0, 0x120, 8, 0x06);
    wr(c, 0, 0x0F0, 8, 0);
    wr(c, 0, 0x108, 8, 100);
    wr(c, 0, 0x128, 8, 200);
    wr(c, 0, 0x010, 8, 3);            /* enabled, legacy replacement */
    note_call(c, "uam_hpet_legacy", 0, 0, uam_hpet_legacy(c->a.h[0]));
    adv(c, 5000);
    rd(c, 0, 0x020, 8);
    wr(c, 0, 0x010, 8, 1);            /* held levels move back to their routes */
    wr(c, 0, 0x020, 8, 3);
    wr(c, 0, 0x120, 8, 0x04);         /* edge: its status clears */
    wr(c, 0, 0x010, 8, 0);
    note_call(c, "uam_hpet_legacy", 0, 0, uam_hpet_legacy(c->a.h[0]));
    wr(c, 0, 0x120, 8, 0x606);        /* T1 level on route 3, its level left held */
    wr(c, 0, 0x0F0, 8, 0);
    wr(c, 0, 0x128, 8, 400);
    wr(c, 0, 0x010, 8, 1);
    adv(c, 5000);
    wr(c, 0, 0x010, 8, 0);
    rd(c, 0, 0x020, 8);
    phase_end(c);
}

/* ---- acpi_pm: the full block (the skills' LPC layout) and PM1 alone ---------------------- */

static void acpipm_sleep(void *ctx, unsigned typ)
{
    pm *p = ctx;
    uint64_t a = typ;
    if (p->c)
        ev_call(p->c, 'P', "hooks:sleep", &a, 1, 0);
}

static uam_status acpipm_hread(void *ctx, uint64_t off, unsigned size, uint64_t *val)
{
    pm *p = ctx;
    uint64_t a[2] = { off, size };
    *val = UINT64_C(0x5A00) + off;
    if (p->c)
        ev_call(p->c, 'P', "hooks:read", a, 2, *val);
    return UAM_OK;
}

static uam_status acpipm_hwrite(void *ctx, uint64_t off, unsigned size, uint64_t val)
{
    pm *p = ctx;
    uint64_t a[3] = { off, size, val };
    if (p->c)
        ev_call(p->c, 'P', "hooks:write", a, 3, 0);
    return UAM_OK;
}

static void acpipm_full_build(pm *p)
{
    const uam_acpi_pm_layout lay = { .size = 0x80, .pm1_evt = 0x00, .pm1_cnt = 0x04,
                                     .pm_tmr = 0x08, .gpe0 = 0x20, .gpe0_len = 16,
                                     .tmr_32bit = false };
    const uam_acpi_pm_hooks hooks = { .ctx = p, .sleep = acpipm_sleep, .read = acpipm_hread,
                                      .write = acpipm_hwrite };
    uam_device *d = uam_acpi_pm_create(p->m, "pm", &lay, &hooks);
    p->h[0] = d;
    map(p, d, BASE(0), lay.size, 0, NULL);
}

static void acpipm_pm1_build(pm *p)
{
    const uam_acpi_pm_layout lay = { .size = 0x10, .pm1_evt = 0x00, .pm1_cnt = 0x04,
                                     .pm_tmr = UAM_ACPI_PM_ABSENT, .gpe0 = UAM_ACPI_PM_ABSENT,
                                     .gpe0_len = 0, .tmr_32bit = true };
    uam_device *d = uam_acpi_pm_create(p->m, "pm", &lay, NULL);
    p->h[0] = d;
    map(p, d, BASE(0), lay.size, 0, NULL);
}

static const reg acpipm_full_regs[] = {
    REG("PM1_STS", 0x00, 2, RW), REG("PM1_EN", 0x02, 2, RW), REG("PM1_CNT", 0x04, 2, RW),
    REG("PM_TMR", 0x08, 4, RD), REG("GPE0_STS", 0x20, 8, RW), REG("GPE0_EN", 0x28, 8, RW),
};

static const reg acpipm_pm1_regs[] = {
    REG("PM1_STS", 0x00, 2, RW), REG("PM1_EN", 0x02, 2, RW), REG("PM1_CNT", 0x04, 2, RW),
};

static void acpipm_event(cx *c, uint16_t bits)
{
    uam_acpi_pm_event(c->a.h[0], bits);
    note_call(c, "uam_acpi_pm_event", bits, 0, 0);
}

static void acpipm_phases(cx *c)
{
    const bool gpe = strstr(c->pc->name, "full") != NULL;

    phase(c, "sleep");
    wr(c, 0, 0x04, 2, 0x0001);        /* SCI_EN */
    wr(c, 0, 0x04, 2, 0x2001 | (5u << 10));   /* SLP_TYP 5, SLP_EN */
    rd(c, 0, 0x04, 2);
    wr(c, 0, 0x05, 1, 0x20 | (3u << 2));      /* the high byte alone */
    wr(c, 0, 0x04, 1, 0x01);
    rd(c, 0, 0x04, 2);
    phase_end(c);

    phase(c, "events");
    wr(c, 0, 0x04, 2, 0x0001);
    wr(c, 0, 0x02, 2, 0x0300);        /* PWRBTN, SLPBTN enabled */
    acpipm_event(c, UAM_ACPI_PM1_PWRBTN | UAM_ACPI_PM1_WAK | UAM_ACPI_PM1_TMR);
    rd(c, 0, 0x00, 4);
    wr(c, 0, 0x00, 2, UAM_ACPI_PM1_PWRBTN);   /* write one to clear */
    rd(c, 0, 0x00, 2);
    acpipm_event(c, UAM_ACPI_PM1_SLPBTN);
    wr(c, 0, 0x01, 1, 0x82);          /* WAK, SLPBTN through the high byte */
    rd(c, 0, 0x00, 4);
    wr(c, 0, 0x02, 2, 0);
    if (gpe) {
        wr(c, 0, 0x28, 1, 0x09);      /* GPE 0 and 3 enabled */
        wr(c, 0, 0x2F, 1, 0x80);      /* GPE 63 enabled */
        drive(c, "pm", "gpe3", 1);
        drive(c, "pm", "gpe3", 0);
        drive(c, "pm", "gpe63", 1);
        drive(c, "pm", "gpe12", 1);
        rd(c, 0, 0x20, 8);
        rd(c, 0, 0x26, 2);
        wr(c, 0, 0x20, 1, 0x08);      /* GPE 3's status, write one to clear */
        wr(c, 0, 0x27, 1, 0x80);
        rd(c, 0, 0x20, 8);
        wr(c, 0, 0x2E, 4, 0xFFFFFFFF);    /* runs past the block: truncated */
        rd(c, 0, 0x2E, 4);
        wr(c, 0, 0x28, 8, 0);
    }
    wr(c, 0, 0x04, 2, 0);
    phase_end(c);

    phase(c, "timer");
    if (gpe)
        rd(c, 0, 0x08, 4);
    note_call(c, "uam_acpi_pm_timer", 0, 0, uam_acpi_pm_timer(c->a.h[0]));
    wr(c, 0, 0x00, 2, UAM_ACPI_PM1_TMR);      /* TMR_STS cleared: a new epoch */
    wr(c, 0, 0x04, 2, 0x0001);
    wr(c, 0, 0x02, 2, UAM_ACPI_PM1_TMR);      /* TMR_EN: a timer for the next toggle */
    rd(c, 0, 0x00, 4);
    adv(c, gpe ? UINT64_C(250000000) : UINT64_C(60000000000));   /* past a top-bit toggle */
    rd(c, 0, 0x00, 4);
    if (gpe)
        rd(c, 0, 0x08, 4);
    wr(c, 0, 0x00, 2, UAM_ACPI_PM1_TMR);
    rd(c, 0, 0x00, 4);
    wr(c, 0, 0x02, 2, 0);
    wr(c, 0, 0x04, 2, 0);
    phase_end(c);
}

/* ---- storage controllers on a PCI bus of their own: ahci, nvme, ide ----------------- */

#define STOR_VENDOR 0xFFFEu
#define STOR_IO     UINT64_C(0x60000000)    /* the bus's I/O BARs: STOR_IO + port */
#define STOR_DEVFN  (1u << 3)                /* 00:01.0 */
#define STOR_RAM    (UINT64_C(1) << 20)

/* A configuration access through the CAM (region 0): CONFIG_ADDRESS, then CONFIG_DATA. */
static void stor_cfg_wr(cx *c, unsigned at, unsigned size, uint64_t val)
{
    wr(c, 0, 0, 4, 0x80000000u | STOR_DEVFN << 8 | (at & 0xFCu));
    wr(c, 0, 4 + (at & 3u), size, val);
}

static uint64_t stor_cfg_rd(cx *c, unsigned at, unsigned size)
{
    wr(c, 0, 0, 4, 0x80000000u | STOR_DEVFN << 8 | (at & 0xFCu));
    return rd(c, 0, 4 + (at & 3u), size);
}

/* The configuration offset of capability `id`, walking the list as a driver does. */
static unsigned stor_find_cap(cx *c, unsigned id)
{
    unsigned at = (unsigned)stor_cfg_rd(c, UAM_PCI_CAP_PTR, 1);
    for (unsigned n = 0; at && n < 16; n++) {
        if (stor_cfg_rd(c, at, 1) == id)
            return at;
        at = (unsigned)stor_cfg_rd(c, at + 1, 1);
    }
    return 0;
}

/* Guest memory the controllers master, written as a driver would before a doorbell. */
static void stor_mem(cx *c, uint64_t addr, const void *data, size_t len)
{
    const uint8_t *b = data;
    uam_space *s = uam_machine_space(c->a.m);
    for (size_t i = 0; i < len; i++) {
        uam_status st = uam_space_write(s, addr + i, 1, UAM_ACC_LE, b[i]);
        CHECK(st == UAM_OK, "%s: memory %#llx st %d", c->pc->name, (unsigned long long)(addr + i), (int)st);
    }
}

/* The function programmed again as a driver finds it: the `unlisted` group's sweep of the
 * CAM reaches 00:01.0's configuration space and leaves BARs, COMMAND and the message
 * capabilities as it wrote them. */
static void stor_reprogram(cx *c, void (*setup)(cx *))
{
    setup(c);
    unsigned msi = stor_find_cap(c, UAM_PCI_CAP_MSI);
    if (msi)
        stor_cfg_wr(c, msi + 2, 2, 0);
    unsigned x = stor_find_cap(c, UAM_PCI_CAP_MSIX);
    if (x)
        stor_cfg_wr(c, x + 2, 2, 0);
}

static void stor_put(uint8_t *p, unsigned n, uint64_t v)
{
    for (unsigned i = 0; i < n; i++)
        p[i] = (uint8_t)(v >> (8 * i));
}

static void stor_bus(pm *p, uam_pci_bus **out)
{
    uam_pci_bus *pb = uam_pci_bus_create(p->m, "pci", uam_machine_space(p->m), STOR_IO);
    if (!pb)
        fail_exit("pci bus", "pci");
    map(p, uam_pci_cam(pb), BASE(0), 8, 0, NULL);
    *out = pb;
}

static void stor_ok(uam_status st, const char *what)
{
    if (st != UAM_OK)
        fail_exit("placing", what);
}

/* ---- ahci ------------------------------------------------------------------------------ */

#define AHCI_PORTS 3u     /* port 2 has nothing on its link */
#define AHCI_CLB(pi)  (UINT64_C(0x1000) + (pi) * 0x400u)
#define AHCI_FB(pi)   (UINT64_C(0x2000) + (pi) * 0x100u)
#define AHCI_CTBA(pi) (UINT64_C(0x4000) + (pi) * 0x800u)
#define AHCI_BUF(pi)  (UINT64_C(0x10000) + (pi) * 0x10000u)
#define AHCI_MAX_PRD  80u        /* 80 x 64 KiB: a transfer longer than the 4 MiB bounce */

static void ahci_build(pm *p)
{
    uam_pci_bus *pb;
    stor_bus(p, &pb);
    uam_device *d = uam_ahci_create(p->m, "ahci", AHCI_PORTS, STOR_VENDOR, 0x0001, 0);
    if (!d)
        fail_exit("ahci", "create");
    stor_ok(uam_pci_register(pb, uam_ahci_func(d), 1, 0), "ahci");
    stor_ok(uam_ahci_attach(d, 0, test_disk(p, "disk", 512, 12288), false), "disk");
    stor_ok(uam_ahci_attach(d, 1, test_disk(p, "disc", 2048, 512), true), "disc");
    region_by_case(p, d, BASE(1), 0x1000, "ahci.bar5");
    ram(p, 0, STOR_RAM);
}

static void ahci_setup(cx *c)
{
    stor_cfg_rd(c, UAM_PCI_VENDOR, 4);
    stor_cfg_wr(c, UAM_PCI_BAR0 + 5 * 4, 4, BASE(1));
    stor_cfg_wr(c, UAM_PCI_COMMAND, 2, UAM_PCI_CMD_MEM | UAM_PCI_CMD_MASTER);
    stor_cfg_rd(c, UAM_PCI_BAR0 + 5 * 4, 4);
}

#define AHCI_P(n, o, d) REG(n, 0x100 + (o), 4, d, AT(1), ARR(AHCI_PORTS, 0x80))

static const reg ahci_regs[] = {
    REG("CAP", 0x00, 4, RD, AT(1)),      REG("GHC", 0x04, 4, RW, AT(1)),
    REG("IS", 0x08, 4, RW, AT(1)),       REG("PI", 0x0C, 4, RD, AT(1)),
    REG("VS", 0x10, 4, RD, AT(1)),       REG("CCC_CTL", 0x14, 4, RW, AT(1)),
    REG("CCC_PORTS", 0x18, 4, RW, AT(1)), REG("EM_LOC", 0x1C, 4, RD, AT(1)),
    REG("EM_CTL", 0x20, 4, RW, AT(1)),   REG("CAP2", 0x24, 4, RD, AT(1)),
    REG("BOHC", 0x28, 4, RW, AT(1)),
    AHCI_P("P_CLB[]", 0x00, RW),  AHCI_P("P_CLBU[]", 0x04, RW), AHCI_P("P_FB[]", 0x08, RW),
    AHCI_P("P_FBU[]", 0x0C, RW),  AHCI_P("P_IS[]", 0x10, RW),   AHCI_P("P_IE[]", 0x14, RW),
    AHCI_P("P_CMD[]", 0x18, RW),  AHCI_P("P_TFD[]", 0x20, RD),  AHCI_P("P_SIG[]", 0x24, RD),
    AHCI_P("P_SSTS[]", 0x28, RD), AHCI_P("P_SCTL[]", 0x2C, RW), AHCI_P("P_SERR[]", 0x30, RW),
    AHCI_P("P_SACT[]", 0x34, RW), AHCI_P("P_CI[]", 0x38, RW),   AHCI_P("P_SNTF[]", 0x3C, RW),
    AHCI_P("P_FBS[]", 0x40, RW),
};

static uint64_t ahci_prd(cx *c, unsigned pi, unsigned r) { return rd(c, 1, 0x100 + pi * 0x80 + r, 4); }
static void ahci_pwr(cx *c, unsigned pi, unsigned r, uint64_t v) { wr(c, 1, 0x100 + pi * 0x80 + r, 4, v); }

/* Port pi's command list, FIS area and memory programmed, FIS receive and start on. */
static void ahci_port_on(cx *c, unsigned pi)
{
    ahci_pwr(c, pi, 0x00, AHCI_CLB(pi));
    ahci_pwr(c, pi, 0x04, 0);
    ahci_pwr(c, pi, 0x08, AHCI_FB(pi));
    ahci_pwr(c, pi, 0x0C, 0);
    ahci_pwr(c, pi, 0x14, 0xFFFFFFFFu);      /* IE: everything */
    ahci_pwr(c, pi, 0x18, 0x10);             /* FRE */
    ahci_pwr(c, pi, 0x18, 0x11);             /* FRE | ST */
}

/* One command in slot 0 of port pi: a host-to-device FIS (or `raw` as the whole FIS), an
 * ATAPI packet, one PRD of `len` bytes at the port's buffer; then CI, the status read. */
static void ahci_cmd_prds(cx *c, unsigned pi, const uint8_t *fis, const uint8_t *cdb,
                          unsigned nprd, uint64_t dba, uint32_t len, bool write)
{
    static uint8_t tbl[0x80 + 16 * AHCI_MAX_PRD];
    uint8_t hdr[32] = { 0 };
    memset(tbl, 0, sizeof(tbl));
    stor_put(hdr, 4, 5u | (cdb ? 1u << 5 : 0) | (write ? 1u << 6 : 0) | nprd << 16);
    stor_put(hdr + 8, 8, AHCI_CTBA(pi));
    memcpy(tbl, fis, 20);
    if (cdb)
        memcpy(tbl + 0x40, cdb, 12);
    for (unsigned i = 0; i < nprd; i++) {
        stor_put(tbl + 0x80 + 16 * i, 8, dba);
        stor_put(tbl + 0x8C + 16 * i, 4, (len - 1) | (i + 1 == nprd ? 1u << 31 : 0));
    }
    stor_mem(c, AHCI_CLB(pi), hdr, sizeof(hdr));
    stor_mem(c, AHCI_CTBA(pi), tbl, 0x80 + 16 * (nprd ? nprd : 1));
    ahci_pwr(c, pi, 0x38, 1);
    ahci_prd(c, pi, 0x10);
    ahci_prd(c, pi, 0x20);
    rd(c, 1, 0x08, 4);
    ahci_pwr(c, pi, 0x10, 0xFFFFFFFFu);      /* P_IS: write ones to clear */
    wr(c, 1, 0x08, 4, 0xFFFFFFFFu);          /* IS */
}

static void ahci_cmd(cx *c, unsigned pi, const uint8_t *fis, const uint8_t *cdb, uint32_t len,
                     bool write)
{
    ahci_cmd_prds(c, pi, fis, cdb, len ? 1 : 0, AHCI_BUF(pi), len, write);
}

static void ahci_fis(uint8_t *f, uint8_t cmd, uint64_t lba, uint16_t count, uint16_t feat)
{
    memset(f, 0, 20);
    f[0] = 0x27;
    f[1] = 0x80;
    f[2] = cmd;
    f[3] = (uint8_t)feat;
    stor_put(f + 4, 3, lba);
    f[7] = 0x40;
    stor_put(f + 8, 3, lba >> 24);
    f[11] = (uint8_t)(feat >> 8);
    stor_put(f + 12, 2, count);
}

static void ahci_ata(cx *c, unsigned pi, uint8_t cmd, uint64_t lba, uint16_t count,
                     uint16_t feat, uint32_t len, bool write)
{
    uint8_t f[20] = { 0x27, 0x80, cmd, (uint8_t)feat };
    stor_put(f + 4, 3, lba);
    f[7] = 0x40;
    stor_put(f + 8, 3, lba >> 24);
    f[11] = (uint8_t)(feat >> 8);
    stor_put(f + 12, 2, count);
    ahci_cmd(c, pi, f, NULL, len, write);
}

static void ahci_packet(cx *c, const uint8_t *cdb, uint32_t len)
{
    const uint8_t f[20] = { 0x27, 0x80, 0xA0, 0x00 };
    ahci_cmd(c, 1, f, cdb, len, false);
}

static void ahci_phases(cx *c)
{
    phase(c, "identify");
    stor_reprogram(c, ahci_setup);
    wr(c, 1, 0x04, 4, 1);                    /* GHC.HR */
    rd(c, 1, 0x04, 4);
    wr(c, 1, 0x04, 4, 0x80000002u);          /* AE | IE */
    for (unsigned pi = 0; pi < AHCI_PORTS; pi++) {
        ahci_prd(c, pi, 0x20);
        ahci_prd(c, pi, 0x24);
        ahci_prd(c, pi, 0x28);
        ahci_port_on(c, pi);
        ahci_prd(c, pi, 0x18);
    }
    ahci_ata(c, 0, 0xEC, 0, 0, 0, 512, false);                 /* IDENTIFY DEVICE */
    ahci_ata(c, 2, 0xEC, 0, 0, 0, 512, false);                 /* to an empty port */
    phase_end(c);

    phase(c, "read");
    ahci_ata(c, 0, 0x25, 2, 2, 0, 1024, false);                /* READ DMA EXT */
    ahci_ata(c, 0, 0xC8, 7, 1, 0, 512, false);                 /* READ DMA */
    ahci_ata(c, 0, 0x20, 1, 1, 0, 512, false);                 /* READ SECTORS (PIO) */
    ahci_ata(c, 0, 0x24, 3, 1, 0, 512, false);                 /* READ SECTORS EXT */
    ahci_ata(c, 0, 0x25, 0, 3, 0, 2048, false);                /* PRDs longer than the data */
    uint8_t big[20];
    ahci_fis(big, 0x25, 0, 10240, 0);                          /* 5 MiB: in two pieces */
    ahci_cmd_prds(c, 0, big, NULL, AHCI_MAX_PRD, AHCI_BUF(0), 0x10000, false);
    phase_end(c);

    phase(c, "atapi");
    static const uint8_t cdbs[][12] = {
        { 0x12, 0, 0, 0, 36 },                     /* INQUIRY: no unit attention */
        { 0x00 },                                  /* TEST UNIT READY: unit attention */
        { 0x03, 0, 0, 0, 18 },                     /* REQUEST SENSE */
        { 0x00 }, { 0x1B }, { 0x1E }, { 0x35 },
        { 0x12, 1, 0, 0, 36 },                     /* INQUIRY of a VPD page */
        { 0x25 },                                  /* READ CAPACITY */
        { 0x28, 0, 0, 0, 0, 1, 0, 0, 1 },          /* READ(10) one block */
        { 0xA8, 0, 0, 0, 0, 2, 0, 0, 0, 1 },       /* READ(12) one block */
        { 0x28, 0, 0, 0, 0x10, 0, 0, 0, 1 },       /* READ(10) past the end */
        { 0x43, 0, 0, 0, 0, 0, 0, 0, 20 },         /* READ TOC, format 0 */
        { 0x43, 2, 0, 0, 0, 0, 0, 0, 20 },         /* in MSF */
        { 0x43, 0, 1, 0, 0, 0, 0, 0, 12 },         /* format 1 */
        { 0x43, 0, 0, 0, 0, 0, 0, 0, 12, 0x40 },   /* format 1 from the control byte */
        { 0x43, 0, 3, 0, 0, 0, 0, 0, 12 },         /* format 3: refused */
        { 0x1A, 0, 0x2A, 0, 40 },                  /* MODE SENSE(6) capabilities */
        { 0x5A, 0, 0x3F, 0, 0, 0, 0, 0, 40 },      /* MODE SENSE(10) all pages */
        { 0x5A, 0, 0x01, 0, 0, 0, 0, 0, 40 },
        { 0x1A, 0, 0x05, 0, 40 },                  /* a page it lacks */
        { 0x46, 0, 0, 0, 0, 0, 0, 0, 8 },          /* GET CONFIGURATION */
        { 0x4A, 1, 0, 0, 0, 0, 0, 0, 8 },          /* GET EVENT STATUS, polled */
        { 0x4A, 0, 0, 0, 0, 0, 0, 0, 8 },          /* not polled: refused */
        { 0x51, 0, 0, 0, 0, 0, 0, 0, 34 },         /* READ DISC INFORMATION */
        { 0xFF },                                  /* an unknown operation */
        { 0x03, 0, 0, 0, 18 },
    };
    for (unsigned i = 0; i < sizeof(cdbs) / sizeof(cdbs[0]); i++)
        ahci_packet(c, cdbs[i], 4096);
    ahci_ata(c, 1, 0xA1, 0, 0, 0, 512, false);                 /* IDENTIFY PACKET DEVICE */
    ahci_ata(c, 1, 0xEC, 0, 0, 0, 512, false);                 /* ATA on a packet device */
    ahci_ata(c, 1, 0x08, 0, 0, 0, 0, false);                   /* DEVICE RESET */
    ahci_ata(c, 1, 0xE5, 0, 0, 0, 0, false);
    phase_end(c);

    phase(c, "write");
    ahci_ata(c, 0, 0xCA, 5, 1, 0, 512, true);                  /* WRITE DMA */
    ahci_ata(c, 0, 0x35, 9, 2, 0, 1024, true);                 /* WRITE DMA EXT */
    ahci_ata(c, 0, 0x25, 5, 1, 0, 512, false);                 /* read it back */
    phase_end(c);

    phase(c, "errors");
    ahci_ata(c, 0, 0x25, 12288, 1, 0, 512, false);             /* an absent LBA */
    ahci_ata(c, 0, 0x35, 12287, 2, 0, 1024, true);             /* running past the end */
    ahci_ata(c, 0, 0xA1, 0, 0, 0, 512, false);                 /* IDENTIFY PACKET on a disk */
    uint8_t f[20];
    ahci_fis(f, 0x25, 0, 1, 0);                                /* a PRD nobody decodes */
    ahci_cmd_prds(c, 0, f, NULL, 1, UINT64_C(0x7FFF0000), 512, false);
    ahci_fis(f, 0x35, 0, 2, 0);                                /* PRDs short of the data */
    ahci_cmd_prds(c, 0, f, NULL, 1, AHCI_BUF(0), 512, true);
    static const uint8_t nodata[] = { 0xE7, 0xEA, 0xE5, 0xF8, 0x27, 0x08, 0xEF, 0xC6, 0x91,
                                      0x00, 0xE0, 0x40, 0x70, 0x55 };
    for (unsigned i = 0; i < sizeof(nodata); i++)
        ahci_ata(c, 0, nodata[i], 0, 1, 0, 0, false);
    const uint8_t bad[20] = { 0x34 };                          /* not a host-to-device FIS */
    ahci_cmd(c, 0, bad, NULL, 0, false);
    uint8_t srst[20] = { 0x27, 0x00 };                         /* device control: SRST */
    srst[15] = 0x04;
    ahci_cmd(c, 0, srst, NULL, 0, false);
    srst[15] = 0x00;
    ahci_cmd(c, 0, srst, NULL, 0, false);
    ahci_cmd(c, 1, srst, NULL, 0, false);
    phase_end(c);

    phase(c, "link");
    for (unsigned pi = 0; pi < AHCI_PORTS; pi++) {
        ahci_pwr(c, pi, 0x18, 0x10);                           /* stop: CI and SACT clear */
        ahci_pwr(c, pi, 0x2C, 1);                              /* COMRESET asserted */
        ahci_prd(c, pi, 0x28);
        ahci_prd(c, pi, 0x20);
        ahci_pwr(c, pi, 0x2C, 0);                              /* released: the link comes up */
        ahci_prd(c, pi, 0x28);
        ahci_prd(c, pi, 0x30);
        ahci_pwr(c, pi, 0x30, 0xFFFFFFFFu);                    /* SERR */
        ahci_pwr(c, pi, 0x2C, 4);                              /* offline */
        ahci_prd(c, pi, 0x28);
        ahci_pwr(c, pi, 0x2C, 0);
        ahci_pwr(c, pi, 0x18, 0x00);                           /* FIS receive off */
        ahci_pwr(c, pi, 0x2C, 1);
        ahci_pwr(c, pi, 0x2C, 0);                              /* the signature waits */
        ahci_pwr(c, pi, 0x18, 0x10);                           /* and goes now */
        ahci_pwr(c, pi, 0x18, 0x18);                           /* CLO */
        ahci_pwr(c, pi, 0x34, 3);                              /* SACT while stopped */
        ahci_pwr(c, pi, 0x38, 1);                              /* CI while stopped */
        ahci_pwr(c, pi, 0x18, 0x11);
        ahci_pwr(c, pi, 0x34, 6);                              /* SACT while running */
        ahci_prd(c, pi, 0x34);
        ahci_pwr(c, pi, 0x3C, 0xFFFF);                         /* SNTF */
        ahci_pwr(c, pi, 0x14, 0);                              /* IE off */
        ahci_ata(c, pi, 0xE5, 0, 0, 0, 0, false);
        rd(c, 1, 0x08, 4);
    }
    wr(c, 1, 0x28, 4, 0x01);                                   /* BOHC: BIOS owns */
    rd(c, 1, 0x28, 4);
    wr(c, 1, 0x28, 4, 0x03);                                   /* OS asks: BIOS lets go */
    rd(c, 1, 0x28, 4);
    wr(c, 1, 0x28, 4, 0x1F);
    rd(c, 1, 0x28, 4);
    phase_end(c);

    phase(c, "msi");
    unsigned msi = stor_find_cap(c, UAM_PCI_CAP_MSI);
    stor_cfg_wr(c, msi + 4, 4, 0xFEE00000u);
    stor_cfg_wr(c, msi + 8, 4, 0);
    stor_cfg_wr(c, msi + 12, 2, 0x0045);
    stor_cfg_wr(c, msi + 2, 2, 0x0001);                        /* MSI on */
    wr(c, 1, 0x04, 4, 0x80000002u);
    ahci_pwr(c, 0, 0x14, 0xFFFFFFFFu);
    ahci_ata(c, 0, 0xE5, 0, 0, 0, 0, false);
    ahci_pwr(c, 0, 0x14, 0x1);
    ahci_ata(c, 0, 0xE5, 0, 0, 0, 0, false);
    stor_cfg_wr(c, msi + 2, 2, 0x0000);
    wr(c, 1, 0x04, 4, 0x80000000u);                            /* IE off */
    ahci_ata(c, 0, 0xE5, 0, 0, 0, 0, false);
    phase_end(c);
}

/* ---- nvme ------------------------------------------------------------------------------ */

#define NVME_ASQ  UINT64_C(0x10000)
#define NVME_ACQ  UINT64_C(0x11000)
#define NVME_ISQ  UINT64_C(0x12000)
#define NVME_ICQ  UINT64_C(0x13000)
#define NVME_DATA UINT64_C(0x20000)
#define NVME_LIST UINT64_C(0x30000)

static void nvme_build(pm *p)
{
    uam_pci_bus *pb;
    stor_bus(p, &pb);
    uam_device *d = uam_nvme_create(p->m, "nvme", STOR_VENDOR, 0x0002, 0);
    if (!d)
        fail_exit("nvme", "create");
    stor_ok(uam_pci_register(pb, uam_nvme_func(d), 1, 0), "nvme");
    stor_ok(uam_nvme_attach(d, 1, test_disk(p, "disk", 512, 16384)), "disk");
    region_by_case(p, d, BASE(1), 0x4000, "nvme.bar0");
    ram(p, 0, STOR_RAM);
}

static void nvme_setup(cx *c)
{
    stor_cfg_rd(c, UAM_PCI_VENDOR, 4);
    stor_cfg_wr(c, UAM_PCI_BAR0, 4, BASE(1));
    stor_cfg_wr(c, UAM_PCI_BAR0 + 4, 4, 0);
    stor_cfg_wr(c, UAM_PCI_COMMAND, 2, UAM_PCI_CMD_MEM | UAM_PCI_CMD_MASTER);
    stor_cfg_rd(c, UAM_PCI_BAR0, 4);
}

static const reg nvme_regs[] = {
    REG("CAP", 0x00, 8, RD, AT(1)),   REG("VS", 0x08, 4, RD, AT(1)),
    REG("INTMS", 0x0C, 4, RW, AT(1)), REG("INTMC", 0x10, 4, RW, AT(1)),
    REG("CC", 0x14, 4, RW, AT(1)),    REG("CSTS", 0x1C, 4, RD, AT(1)),
    REG("NSSR", 0x20, 4, WR, AT(1)),  REG("AQA", 0x24, 4, RW, AT(1)),
    REG("ASQ", 0x28, 8, RW, AT(1)),   REG("ACQ", 0x30, 8, RW, AT(1)),
    REG("DBL[]", 0x1000, 4, WR, AT(1), ARR(34, 4)),
    REG("MSIX_ADDR[]", 0x2000, 8, RW, AT(1), ARR(17, 16)),
    REG("MSIX_DATA[]", 0x2008, 4, RW, AT(1), ARR(17, 16)),
    REG("MSIX_CTRL[]", 0x200C, 4, RW, AT(1), ARR(17, 16)),
    REG("PBA", 0x3000, 8, RD, AT(1)),
};

/* The script's view of the queues: submission tails, completion heads. */
typedef struct nvme_q {
    unsigned sq_tail[2], cq_head[2], size[2];
    uint64_t sq[2];
    uint16_t cid;
} nvme_q;

/* One command on queue q (0 admin, 1 I/O): the entry written at the tail, the tail
 * doorbell rung, the completion's head doorbell after it. */
static void nvme_cmd(cx *c, nvme_q *s, unsigned q, uint8_t op, uint32_t nsid, uint64_t prp1,
                     uint64_t prp2, uint32_t cdw10, uint32_t cdw11, uint32_t cdw12)
{
    uint8_t e[64] = { op };
    stor_put(e + 2, 2, ++s->cid);
    stor_put(e + 4, 4, nsid);
    stor_put(e + 24, 8, prp1);
    stor_put(e + 32, 8, prp2);
    stor_put(e + 40, 4, cdw10);
    stor_put(e + 44, 4, cdw11);
    stor_put(e + 48, 4, cdw12);
    if (s->sq[q] < STOR_RAM)                 /* an unreadable queue gets no entry */
        stor_mem(c, s->sq[q] + s->sq_tail[q] * 64ull, e, 64);
    s->sq_tail[q] = (s->sq_tail[q] + 1) % s->size[q];
    wr(c, 1, 0x1000 + 8 * q, 4, s->sq_tail[q]);
    rd(c, 1, 0x1C, 4);
    s->cq_head[q] = (s->cq_head[q] + 1) % s->size[q];
    wr(c, 1, 0x1004 + 8 * q, 4, s->cq_head[q]);
}

static void nvme_enable(cx *c, nvme_q *s, uint64_t asq)
{
    memset(s, 0, sizeof(*s));
    s->size[0] = s->size[1] = 16;
    s->sq[0] = asq;
    s->sq[1] = NVME_ISQ;
    wr(c, 1, 0x24, 4, 0x000F000Fu);                     /* AQA: 16 entries each */
    wr(c, 1, 0x28, 8, asq);
    wr(c, 1, 0x30, 4, NVME_ACQ);                        /* as two halves */
    wr(c, 1, 0x34, 4, 0);
    wr(c, 1, 0x14, 4, 0x00460001u);                     /* CC: EN, IOSQES 6, IOCQES 4 */
    rd(c, 1, 0x1C, 4);
}

static void nvme_phases(cx *c)
{
    nvme_q s;

    phase(c, "enable");
    stor_reprogram(c, nvme_setup);
    wr(c, 1, 0x14, 4, 0);                    /* disabled first, whatever the sweeps left */
    rd(c, 1, 0x00, 4);
    rd(c, 1, 0x04, 4);
    wr(c, 1, 0x24, 4, 0x00000000u);                     /* a one-entry admin queue */
    wr(c, 1, 0x14, 4, 1);
    rd(c, 1, 0x1C, 4);                                  /* fatal status */
    wr(c, 1, 0x14, 4, 0);
    wr(c, 1, 0x2C, 4, 0);                               /* ASQ's high half alone */
    wr(c, 1, 0x28, 4, 0x1000);
    rd(c, 1, 0x28, 8);
    nvme_enable(c, &s, NVME_ASQ);
    phase_end(c);

    phase(c, "identify");
    nvme_cmd(c, &s, 0, 0x06, 0, NVME_DATA, 0, 1, 0, 0);             /* controller */
    nvme_cmd(c, &s, 0, 0x06, 1, NVME_DATA, 0, 0, 0, 0);             /* namespace 1 */
    nvme_cmd(c, &s, 0, 0x06, 2, NVME_DATA, 0, 0, 0, 0);             /* an empty namespace */
    nvme_cmd(c, &s, 0, 0x06, 0, NVME_DATA, 0, 0, 0, 0);             /* namespace 0 */
    nvme_cmd(c, &s, 0, 0x06, 0, NVME_DATA, 0, 2, 0, 0);             /* active list */
    nvme_cmd(c, &s, 0, 0x06, 1, NVME_DATA, 0, 3, 0, 0);             /* descriptors */
    nvme_cmd(c, &s, 0, 0x06, 2, NVME_DATA, 0, 3, 0, 0);
    nvme_cmd(c, &s, 0, 0x06, 0, NVME_DATA, 0, 9, 0, 0);             /* a CNS it lacks */
    nvme_cmd(c, &s, 0, 0x06, 0, NVME_DATA + 0x800, NVME_DATA + 0x1000, 1, 0, 0);
    nvme_cmd(c, &s, 0, 0x0A, 0, 0, 0, 0x07, 0, 0);                  /* number of queues */
    nvme_cmd(c, &s, 0, 0x09, 0, 0, 0, 0x06, 1, 0);                  /* write cache on */
    nvme_cmd(c, &s, 0, 0x0A, 0, 0, 0, 0x06, 0, 0);
    nvme_cmd(c, &s, 0, 0x0A, 0, 0, 0, 0x05, 0, 0);
    nvme_cmd(c, &s, 0, 0x0A, 0, 0, 0, 0x00, 0, 0);                  /* feature 0 */
    nvme_cmd(c, &s, 0, 0x02, 0, NVME_DATA, 0, 0x00FF0001u, 0, 0);   /* get log page */
    nvme_cmd(c, &s, 0, 0x02, 0, NVME_DATA, 0, 0xFFFF0001u, 1, 0);   /* longer than a page */
    nvme_cmd(c, &s, 0, 0x0C, 0, 0, 0, 0, 0, 0);                     /* AER: held */
    nvme_cmd(c, &s, 0, 0x08, 0, 0, 0, 0, 0, 0);                     /* abort */
    nvme_cmd(c, &s, 0, 0x7F, 0, 0, 0, 0, 0, 0);                     /* unknown */
    phase_end(c);

    phase(c, "io-queue");
    nvme_cmd(c, &s, 0, 0x05, 0, NVME_ICQ, 0, 0x000F0000u, 3, 0);     /* CQ id 0 */
    nvme_cmd(c, &s, 0, 0x05, 0, NVME_ICQ, 0, 0x00000001u, 3, 0);     /* one entry */
    nvme_cmd(c, &s, 0, 0x05, 0, NVME_ICQ, 0, 0x000F0001u, 2, 0);     /* not contiguous */
    nvme_cmd(c, &s, 0, 0x05, 0, NVME_ICQ, 0, 0x000F0001u, 0x00200003u, 0);   /* vector 32 */
    nvme_cmd(c, &s, 0, 0x05, 0, NVME_ICQ, 0, 0x000F0001u, 0x00010003u, 0);   /* CQ 1 */
    nvme_cmd(c, &s, 0, 0x05, 0, NVME_ICQ, 0, 0x000F0001u, 3, 0);     /* again: taken */
    nvme_cmd(c, &s, 0, 0x01, 0, NVME_ISQ, 0, 0x000F0000u, 0x00010001u, 0);
    nvme_cmd(c, &s, 0, 0x01, 0, NVME_ISQ, 0, 0x00000001u, 0x00010001u, 0);
    nvme_cmd(c, &s, 0, 0x01, 0, NVME_ISQ, 0, 0x000F0001u, 0x00010000u, 0);
    nvme_cmd(c, &s, 0, 0x01, 0, NVME_ISQ, 0, 0x000F0001u, 0x00050001u, 0);   /* no CQ 5 */
    nvme_cmd(c, &s, 0, 0x01, 0, NVME_ISQ, 0, 0x000F0001u, 0x00010001u, 0);   /* SQ 1 */
    nvme_cmd(c, &s, 0, 0x01, 0, NVME_ISQ, 0, 0x000F0001u, 0x00010001u, 0);   /* taken */
    nvme_cmd(c, &s, 1, 0x01, 1, NVME_DATA, 0, 3, 0, 0);                      /* write LBA 3 */
    nvme_cmd(c, &s, 1, 0x02, 1, NVME_DATA + 0x1000, 0, 3, 0, 0);             /* read it */
    nvme_cmd(c, &s, 1, 0x02, 1, NVME_DATA + 0x200, NVME_DATA + 0x2000, 0, 0, 7);  /* 2 pages */
    uint8_t list[16];
    stor_put(list, 8, NVME_DATA + 0x5000);
    stor_put(list + 8, 8, NVME_DATA + 0x6000);
    stor_mem(c, NVME_LIST, list, sizeof(list));
    nvme_cmd(c, &s, 1, 0x02, 1, NVME_DATA + 0x4000, NVME_LIST, 0, 0, 23);    /* a PRP list */
    nvme_cmd(c, &s, 1, 0x01, 1, NVME_DATA + 0x4000, NVME_LIST, 8, 0, 23);
    uint8_t chain[4096] = { 0 };                     /* a list whose last slot chains on */
    for (unsigned i = 0; i < 511; i++)
        stor_put(chain + 8 * i, 8, NVME_DATA + 0x1000);
    stor_put(chain + 8 * 511, 8, NVME_LIST + 0x1000);
    stor_mem(c, NVME_LIST + 0x1000, chain, sizeof(chain));
    nvme_cmd(c, &s, 1, 0x02, 1, NVME_DATA, NVME_LIST + 0x1000, 0, 0, 1023);  /* 128 pages */
    uint8_t link[16];                          /* a list starting in its page's last slots */
    stor_put(link, 8, NVME_DATA + 0x1000);
    stor_put(link + 8, 8, NVME_LIST + 0x1000);
    stor_mem(c, NVME_LIST + 0x2FF0, link, sizeof(link));
    nvme_cmd(c, &s, 1, 0x02, 1, NVME_DATA, NVME_LIST + 0x2FF0, 0, 0, 31);    /* chained on */
    stor_put(link, 8, NVME_LIST + 0x3FF8);     /* a list whose last slot points at itself */
    stor_mem(c, NVME_LIST + 0x3FF8, link, 8);
    nvme_cmd(c, &s, 1, 0x02, 1, NVME_DATA, NVME_LIST + 0x3FF8, 0, 0, 23);
    nvme_cmd(c, &s, 1, 0x02, 1, NVME_DATA, NVME_LIST, 0, 0, 2047);           /* too long */
    nvme_cmd(c, &s, 1, 0x02, 1, NVME_DATA, UINT64_C(0x7FFFF000), 0, 0, 23);  /* list unmapped */
    nvme_cmd(c, &s, 1, 0x02, 1, UINT64_C(0x7FFF0000), 0, 0, 0, 0);           /* data unmapped */
    nvme_cmd(c, &s, 1, 0x01, 1, UINT64_C(0x7FFF0000), 0, 0, 0, 0);
    nvme_cmd(c, &s, 1, 0x08, 1, 0, 0, 10, 0, 3);                             /* write zeroes */
    nvme_cmd(c, &s, 1, 0x00, 1, 0, 0, 0, 0, 0);                              /* flush */
    nvme_cmd(c, &s, 1, 0x09, 1, 0, 0, 0, 0, 0);                              /* DSM */
    nvme_cmd(c, &s, 1, 0x02, 2, NVME_DATA, 0, 0, 0, 0);                      /* no namespace */
    nvme_cmd(c, &s, 1, 0x02, 1, NVME_DATA, 0, 16383, 0, 1);                  /* past the end */
    nvme_cmd(c, &s, 1, 0x08, 1, 0, 0, 16384, 0, 0);
    nvme_cmd(c, &s, 1, 0x7E, 1, 0, 0, 0, 0, 0);                              /* unknown */
    nvme_cmd(c, &s, 0, 0x04, 0, 0, 0, 1, 0, 0);       /* delete CQ 1: SQ 1 still uses it */
    nvme_cmd(c, &s, 0, 0x00, 0, 0, 0, 0, 0, 0);       /* delete SQ 0: refused */
    nvme_cmd(c, &s, 0, 0x04, 0, 0, 0, 0, 0, 0);
    phase_end(c);

    phase(c, "intms");
    wr(c, 1, 0x0C, 4, 1);                                       /* INTMS: vector 0 masked */
    rd(c, 1, 0x10, 4);
    nvme_cmd(c, &s, 1, 0x00, 1, 0, 0, 0, 0, 0);
    wr(c, 1, 0x1004 + 8, 4, s.cq_head[1] ? s.cq_head[1] - 1 : 15);   /* an entry pending */
    wr(c, 1, 0x10, 4, 1);                                       /* INTMC: unmasked */
    rd(c, 1, 0x0C, 4);
    wr(c, 1, 0x1004 + 8, 4, s.cq_head[1]);
    wr(c, 1, 0x1004 + 8, 4, 99);                                /* beyond the queue */
    wr(c, 1, 0x1000 + 8 * 20, 4, 1);                            /* beyond the queues */
    phase_end(c);

    phase(c, "msix");
    unsigned x = stor_find_cap(c, UAM_PCI_CAP_MSIX);
    stor_cfg_rd(c, x + 4, 4);
    stor_cfg_rd(c, x + 8, 4);
    wr(c, 1, 0x2000, 8, 0xFEE00000u);                           /* vector 0 */
    wr(c, 1, 0x2008, 4, 0x41);
    wr(c, 1, 0x200C, 4, 0);
    wr(c, 1, 0x2010, 4, 0xFEE00000u);                           /* vector 1: masked */
    wr(c, 1, 0x2014, 4, 0);
    wr(c, 1, 0x2018, 4, 0x42);
    wr(c, 1, 0x201C, 4, 0x00000003u);                           /* only bit 0 is kept */
    rd(c, 1, 0x201C, 4);
    stor_cfg_wr(c, x + 2, 2, 0x8000);                           /* MSI-X on */
    nvme_cmd(c, &s, 0, 0x0A, 0, 0, 0, 0x07, 0, 0);
    nvme_cmd(c, &s, 1, 0x00, 1, 0, 0, 0, 0, 0);
    rd(c, 1, 0x3000, 8);
    wr(c, 1, 0x201C, 4, 0);                                     /* unmasked: the message goes */
    rd(c, 1, 0x3000, 8);
    wr(c, 1, 0x0C, 4, 1);
    nvme_cmd(c, &s, 0, 0x0A, 0, 0, 0, 0x07, 0, 0);
    wr(c, 1, 0x10, 4, 1);
    stor_cfg_wr(c, x + 2, 2, 0x0000);
    nvme_cmd(c, &s, 0, 0x00, 0, 0, 0, 1, 0, 0);       /* delete SQ 1, */
    nvme_cmd(c, &s, 0, 0x04, 0, 0, 0, 1, 0, 0);       /* then CQ 1 */
    phase_end(c);

    phase(c, "shutdown");
    wr(c, 1, 0x14, 4, 0x00464001u);                             /* SHN normal */
    rd(c, 1, 0x1C, 4);
    wr(c, 1, 0x14, 4, 0x00460001u);
    rd(c, 1, 0x1C, 4);
    wr(c, 1, 0x14, 4, 0x00460000u);                             /* disabled */
    rd(c, 1, 0x1C, 4);
    nvme_enable(c, &s, UINT64_C(0x7FFF0000));                   /* an unreadable queue */
    nvme_cmd(c, &s, 0, 0x06, 0, NVME_DATA, 0, 1, 0, 0);
    rd(c, 1, 0x1C, 4);
    wr(c, 1, 0x14, 4, 0);
    nvme_enable(c, &s, NVME_ASQ);
    wr(c, 1, 0x14, 4, 0);                       /* 64 KiB pages: 8 MiB transfers, in pieces */
    wr(c, 1, 0x14, 4, 0x00460201u);
    rd(c, 1, 0x1C, 4);
    nvme_cmd(c, &s, 0, 0x05, 0, NVME_ICQ, 0, 0x000F0001u, 1, 0);
    nvme_cmd(c, &s, 0, 0x01, 0, NVME_ISQ, 0, 0x000F0001u, 0x00010001u, 0);
    static uint8_t pages[8 * 127];
    for (unsigned i = 0; i < 127; i++)
        stor_put(pages + 8 * i, 8, UINT64_C(0x80000));
    stor_mem(c, UINT64_C(0x60000), pages, sizeof(pages));
    nvme_cmd(c, &s, 1, 0x02, 1, UINT64_C(0x80000), UINT64_C(0x60000), 0, 0, 16383);
    nvme_cmd(c, &s, 1, 0x01, 1, UINT64_C(0x80000), UINT64_C(0x60000), 0, 0, 16383);
    wr(c, 1, 0x14, 4, 0);
    nvme_enable(c, &s, NVME_ASQ);
    phase_end(c);
}

/* ---- ide ------------------------------------------------------------------------------- */

#define IDE_BM_PORT 0xC000u
#define IDE_PRD     UINT64_C(0x8000)
#define IDE_BUF     UINT64_C(0x10000)

/* Regions: 0 the CAM, 1 and 2 channel 0's command and control blocks, 3 and 4 channel
 * 1's, 5 the bus master (BAR4). */
static void ide_build(pm *p)
{
    uam_pci_bus *pb;
    stor_bus(p, &pb);
    uam_device *d = uam_ide_create(p->m, "ide", STOR_VENDOR, 0x0003, 0);
    if (!d)
        fail_exit("ide", "create");
    stor_ok(uam_pci_register(pb, uam_ide_func(d), 1, 0), "ide");
    for (unsigned ch = 0; ch < 2; ch++) {
        p->view[p->nview++] = uam_ide_cmd(d, ch);
        p->view[p->nview++] = uam_ide_ctl(d, ch);
        map(p, uam_ide_cmd(d, ch), BASE(1 + 2 * ch), 8, 0, ch ? "ide1" : "ide0");
        map(p, uam_ide_ctl(d, ch), BASE(2 + 2 * ch), 1, 0, ch ? "ide1-ctl" : "ide0-ctl");
    }
    stor_ok(uam_ide_attach(d, 0, 0, test_disk(p, "disk", 512, 12288), false), "disk");
    stor_ok(uam_ide_attach(d, 1, 0, test_disk(p, "disc", 2048, 512), true), "disc");
    region_by_case(p, uam_ide_bm(d), STOR_IO + IDE_BM_PORT, 16, "ide.bar4");
    ram(p, 0, STOR_RAM);
}

static void ide_setup(cx *c)
{
    stor_cfg_rd(c, UAM_PCI_VENDOR, 4);
    stor_cfg_wr(c, UAM_PCI_BAR0 + 4 * 4, 4, IDE_BM_PORT);
    stor_cfg_wr(c, UAM_PCI_COMMAND, 2, UAM_PCI_CMD_IO | UAM_PCI_CMD_MASTER);
    stor_cfg_rd(c, UAM_PCI_BAR0 + 4 * 4, 4);
}

#define IDE_CMD(ch, n, o, w, d) REG(n, o, w, d, AT(1 + 2 * (ch)))

static const reg ide_regs[] = {
    IDE_CMD(0, "DATA", 0, 2, RW),        IDE_CMD(0, "ERR/FEAT", 1, 1, RW),
    IDE_CMD(0, "COUNT", 2, 1, RW),       IDE_CMD(0, "LBA0", 3, 1, RW),
    IDE_CMD(0, "LBA1", 4, 1, RW),        IDE_CMD(0, "LBA2", 5, 1, RW),
    IDE_CMD(0, "DEVICE", 6, 1, RW),      IDE_CMD(0, "STATUS/COMMAND", 7, 1, RW),
    REG("ALTSTATUS/DEVCTL", 0, 1, RW, AT(2)),
    IDE_CMD(1, "DATA.1", 0, 2, RW),      IDE_CMD(1, "ERR/FEAT.1", 1, 1, RW),
    IDE_CMD(1, "COUNT.1", 2, 1, RW),     IDE_CMD(1, "LBA0.1", 3, 1, RW),
    IDE_CMD(1, "LBA1.1", 4, 1, RW),      IDE_CMD(1, "LBA2.1", 5, 1, RW),
    IDE_CMD(1, "DEVICE.1", 6, 1, RW),    IDE_CMD(1, "STATUS/COMMAND.1", 7, 1, RW),
    REG("ALTSTATUS/DEVCTL.1", 0, 1, RW, AT(4)),
    REG("BMICOM[]", 0, 1, RW, AT(5), ARR(2, 8)),
    REG("BMISTA[]", 2, 1, RW, AT(5), ARR(2, 8)),
    REG("BMIDTP[]", 4, 4, RW, AT(5), ARR(2, 8)),
};

static uint64_t ide_r(cx *c, unsigned ch, unsigned r) { return rd(c, 1 + 2 * ch, r, 1); }
static void ide_w(cx *c, unsigned ch, unsigned r, uint64_t v) { wr(c, 1 + 2 * ch, r, 1, v); }

/* The task file of a command: LBA mode, drive `dev`, then the command. */
static void ide_issue(cx *c, unsigned ch, uint8_t dev, uint8_t cmd, uint32_t lba, uint8_t count,
                      uint8_t feat)
{
    ide_w(c, ch, 1, feat);
    ide_w(c, ch, 2, count);
    ide_w(c, ch, 3, lba & 0xFF);
    ide_w(c, ch, 4, (lba >> 8) & 0xFF);
    ide_w(c, ch, 5, (lba >> 16) & 0xFF);
    ide_w(c, ch, 6, dev | ((lba >> 24) & 0x0F));
    ide_w(c, ch, 7, cmd);
    rd(c, 2 + 2 * ch, 0, 1);                 /* alternate status */
}

/* Read the data port while DRQ is set (at most `max` reads of `size` bytes). */
static void ide_drain(cx *c, unsigned ch, unsigned size, unsigned max)
{
    for (unsigned i = 0; i < max && (ide_r(c, ch, 7) & 0x08); i++)
        for (unsigned k = 0; k < 64; k++)
            rd(c, 1 + 2 * ch, 0, size);
}

static void ide_fill(cx *c, unsigned ch, unsigned max)
{
    for (unsigned i = 0; i < max && (ide_r(c, ch, 7) & 0x08); i++)
        for (unsigned k = 0; k < 128; k++)
            wr(c, 1 + 2 * ch, 0, 4, 0x01010101u * (i + k));
}

/* An ATAPI packet by PIO on channel 1 with byte-count limit `limit`, its reply read. */
static void ide_packet(cx *c, const uint8_t *cdb, uint16_t limit, uint8_t feat)
{
    ide_issue(c, 1, 0xA0, 0xA0, (uint32_t)limit << 8, 0, feat);
    ide_r(c, 1, 2);
    for (unsigned i = 0; i < 6; i++)
        wr(c, 3, 0, 2, (uint64_t)cdb[2 * i] | (uint64_t)cdb[2 * i + 1] << 8);
    for (unsigned n = 0; n < 64 && (ide_r(c, 1, 7) & 0x08); n++) {
        ide_r(c, 1, 2);
        unsigned bytes = (unsigned)(ide_r(c, 1, 4) | ide_r(c, 1, 5) << 8);
        for (unsigned k = 0; k < bytes && k < 4096; k += 2)
            rd(c, 3, 0, 2);
    }
    ide_r(c, 1, 1);
    ide_r(c, 1, 2);
}

/* A PRD table: `n` entries of `len` bytes (0: 64 KiB) from IDE_BUF, the last EOT. */
static void ide_prd(cx *c, unsigned ch, unsigned n, uint32_t len)
{
    uint8_t t[64] = { 0 };
    for (unsigned i = 0; i < n; i++) {
        stor_put(t + 8 * i, 4, IDE_BUF + 0x10000u * i);
        stor_put(t + 8 * i + 4, 2, len);
        t[8 * i + 7] = i + 1 == n ? 0x80 : 0;
    }
    stor_mem(c, IDE_PRD + 0x100 * ch, t, 8 * n);
    wr(c, 5, 8 * ch + 4, 4, IDE_PRD + 0x100 * ch);
}

/* The high-order bytes of a 48-bit command: written first, then the low ones by ide_issue. */
static void ide_hob0(cx *c, unsigned ch)
{
    for (unsigned r = 1; r < 6; r++)
        ide_w(c, ch, r, 0);
}

/* `n` PRDs of 64 KiB, all on one buffer: a transfer longer than the 4 MiB bounce. */
static void ide_prd_many(cx *c, unsigned n)
{
    static uint8_t t[8 * 128];
    for (unsigned i = 0; i < n; i++) {
        stor_put(t + 8 * i, 4, IDE_BUF);
        stor_put(t + 8 * i + 4, 4, i + 1 == n ? 0x80000000u : 0);
    }
    stor_mem(c, IDE_PRD + 0x1000, t, 8 * n);
    wr(c, 5, 4, 4, IDE_PRD + 0x1000);
}

static void ide_bm_go(cx *c, unsigned ch, uint8_t cmd)
{
    wr(c, 5, 8 * ch, 1, cmd);
    rd(c, 5, 8 * ch + 2, 1);
    ide_r(c, ch, 7);
    wr(c, 5, 8 * ch, 1, 0);
    wr(c, 5, 8 * ch + 2, 1, 0x06);           /* ERR and INT: write one to clear */
    rd(c, 5, 8 * ch + 2, 1);
}

static void ide_phases(cx *c)
{
    phase(c, "identify");
    stor_reprogram(c, ide_setup);
    wr(c, 2, 0, 1, 0x04);                    /* both channels reset as a driver starts */
    wr(c, 2, 0, 1, 0x00);
    wr(c, 4, 0, 1, 0x04);
    wr(c, 4, 0, 1, 0x00);
    ide_issue(c, 0, 0xE0, 0xEC, 0, 0, 0);
    ide_r(c, 0, 7);
    for (unsigned i = 0; i < 128; i++)       /* the data port at 2 bytes, then 4 */
        rd(c, 1, 0, 2);
    for (unsigned i = 0; i < 64; i++)
        rd(c, 1, 0, 4);
    ide_r(c, 0, 7);
    rd(c, 1, 0, 2);                          /* no data phase */
    ide_issue(c, 1, 0xA0, 0xA1, 0, 0, 0);    /* IDENTIFY PACKET DEVICE */
    ide_drain(c, 1, 4, 4);
    ide_issue(c, 0, 0xE0, 0xA1, 0, 0, 0);    /* on a disk: aborted */
    ide_issue(c, 1, 0xA0, 0xEC, 0, 0, 0);    /* on a disc: aborted, signature */
    ide_r(c, 1, 4);
    ide_r(c, 1, 5);
    ide_issue(c, 0, 0xF0, 0xEC, 0, 0, 0);    /* the absent slave: nobody answers */
    ide_r(c, 0, 1);
    ide_r(c, 0, 6);
    ide_w(c, 0, 6, 0xE0);
    phase_end(c);

    phase(c, "pio-rw");
    ide_issue(c, 0, 0xE0, 0x20, 1, 2, 0);    /* READ SECTORS, two */
    ide_drain(c, 0, 4, 4);
    ide_issue(c, 0, 0xE0, 0x30, 4, 2, 0);    /* WRITE SECTORS, two */
    ide_fill(c, 0, 4);
    ide_r(c, 0, 7);
    ide_issue(c, 0, 0xE0, 0xC4, 0, 4, 0);    /* READ MULTIPLE before SET MULTIPLE */
    ide_issue(c, 0, 0xE0, 0xC6, 0, 3, 0);    /* SET MULTIPLE: not a power of two */
    ide_issue(c, 0, 0xE0, 0xC6, 0, 2, 0);
    ide_issue(c, 0, 0xE0, 0xC4, 8, 4, 0);    /* READ MULTIPLE */
    ide_drain(c, 0, 4, 8);
    ide_issue(c, 0, 0xE0, 0xC5, 12, 3, 0);   /* WRITE MULTIPLE */
    ide_fill(c, 0, 8);
    for (unsigned k = 0; k < 4; k++) {       /* the EXT commands: HOB bytes written first */
        static const uint8_t ext[4] = { 0x24, 0x34, 0x29, 0x39 };
        ide_w(c, 0, 2, 0);
        ide_w(c, 0, 3, 0);
        ide_w(c, 0, 4, 0);
        ide_w(c, 0, 5, 0);
        ide_issue(c, 0, 0xE0, ext[k], 20 + k * 4, 2, 0);
        if (ext[k] & 0x10)
            ide_fill(c, 0, 4);
        else
            ide_drain(c, 0, 4, 4);
    }
    ide_issue(c, 0, 0xE0, 0x20, 12287, 2, 0);   /* running past the end */
    ide_issue(c, 0, 0xE0, 0x91, 0, 0, 0);    /* INITIALIZE DEVICE PARAMETERS: none */
    ide_issue(c, 0, 0xE3, 0x91, 0, 32, 0);   /* 4 heads, 32 sectors */
    ide_w(c, 0, 2, 1);                       /* CHS: cylinder 1, head 2, sector 3 */
    ide_w(c, 0, 3, 3);
    ide_w(c, 0, 4, 1);
    ide_w(c, 0, 5, 0);
    ide_w(c, 0, 6, 0xA2);
    ide_w(c, 0, 7, 0x20);
    ide_drain(c, 0, 2, 4);
    ide_w(c, 0, 3, 0);                       /* sector 0 */
    ide_w(c, 0, 6, 0xA0);
    ide_w(c, 0, 7, 0x20);
    ide_drain(c, 0, 4, 2);
    ide_issue(c, 0, 0xE0, 0xEC, 0, 0, 0);    /* IDENTIFY with the new geometry */
    ide_drain(c, 0, 4, 2);
    static const uint8_t nodata[] = { 0xF8, 0x27, 0x08, 0xE5, 0xE7, 0xEF, 0x40, 0x90, 0x00 };
    for (unsigned i = 0; i < sizeof(nodata); i++) {
        ide_issue(c, 0, 0xE0, nodata[i], 0x123456, 1, 0);
        ide_r(c, 0, 1);
        ide_r(c, 0, 2);
        ide_r(c, 0, 3);
        ide_r(c, 0, 6);
    }
    ide_issue(c, 1, 0xA0, 0x20, 0, 1, 0);    /* ATA reads on the disc: aborted */
    ide_issue(c, 1, 0xA0, 0xC6, 0, 2, 0);
    ide_issue(c, 1, 0xA0, 0x91, 0, 2, 0);
    ide_issue(c, 0, 0xE0, 0xA0, 0, 0, 0);    /* PACKET on a disk */
    ide_issue(c, 1, 0xA0, 0xE5, 0, 0, 0);
    ide_issue(c, 1, 0xA0, 0x08, 0, 0, 0);
    ide_issue(c, 0, 0xE0, 0x20, 0, 2, 0);    /* the slave selected before the next block */
    for (unsigned k = 0; k < 127; k++)
        rd(c, 1, 0, 4);
    ide_w(c, 0, 6, 0xF0);
    for (unsigned k = 0; k < 129; k++)
        rd(c, 1, 0, 4);
    ide_w(c, 0, 6, 0xE0);
    ide_r(c, 0, 7);
    ide_issue(c, 0, 0xE0, 0x30, 0, 1, 0);    /* and mid-write */
    ide_w(c, 0, 6, 0xF0);
    ide_fill(c, 0, 1);
    for (unsigned k = 0; k < 128; k++)
        wr(c, 1, 0, 4, k);
    ide_w(c, 0, 6, 0xE0);
    ide_r(c, 0, 7);
    phase_end(c);

    phase(c, "dma");
    ide_prd(c, 0, 1, 1024);
    ide_issue(c, 0, 0xE0, 0xC8, 3, 2, 0);    /* READ DMA: waits for the bus master */
    ide_bm_go(c, 0, 0x09);
    wr(c, 5, 0, 1, 0x09);                    /* started first, */
    ide_hob0(c, 0);
    ide_issue(c, 0, 0xE0, 0x25, 6, 2, 0);    /* then READ DMA EXT */
    ide_bm_go(c, 0, 0x00);
    ide_prd(c, 0, 1, 512);
    ide_issue(c, 0, 0xE0, 0xCA, 9, 1, 0);    /* WRITE DMA */
    ide_bm_go(c, 0, 0x01);
    ide_hob0(c, 0);
    ide_issue(c, 0, 0xE0, 0x35, 11, 2, 0);   /* WRITE DMA EXT, PRDs too short */
    ide_bm_go(c, 0, 0x01);
    ide_prd_many(c, 80);                     /* 5 MiB by READ DMA EXT: in two pieces */
    ide_w(c, 0, 2, 0x28);                    /* count 0x2800 */
    ide_w(c, 0, 3, 0);
    ide_w(c, 0, 4, 0);
    ide_w(c, 0, 5, 0);
    ide_issue(c, 0, 0xE0, 0x25, 0, 0, 0);
    ide_bm_go(c, 0, 0x09);
    ide_prd(c, 0, 2, 0);                     /* two of 64 KiB */
    ide_issue(c, 0, 0xE0, 0xC8, 0, 0, 0);    /* 256 sectors */
    ide_bm_go(c, 0, 0x09);
    ide_issue(c, 0, 0xE0, 0xC8, 0, 1, 0);    /* the slave selected before START */
    ide_w(c, 0, 6, 0xF0);
    ide_bm_go(c, 0, 0x09);
    ide_w(c, 0, 6, 0xE0);
    ide_issue(c, 1, 0xA0, 0xC8, 0, 1, 0);    /* DMA on the disc: aborted */
    ide_prd(c, 1, 1, 2048);
    static const uint8_t rd10[12] = { 0x28, 0, 0, 0, 0, 2, 0, 0, 1 };
    ide_packet(c, rd10, 0, 0x01);            /* PACKET with DMA: waits for the bus master */
    ide_bm_go(c, 1, 0x09);
    static const uint8_t inq36[12] = { 0x12, 0, 0, 0, 36 };
    ide_prd(c, 1, 1, 16);                    /* PRDs short of the reply's 36 bytes */
    ide_packet(c, inq36, 0, 0x01);
    ide_bm_go(c, 1, 0x09);
    ide_prd(c, 1, 1, 2048);
    ide_packet(c, rd10, 0, 0x01);
    ide_w(c, 1, 6, 0xB0);
    ide_bm_go(c, 1, 0x09);
    ide_w(c, 1, 6, 0xA0);
    wr(c, 5, 4, 4, 0xFFFFFFFFu);             /* PRD pointer: low bits forced 0 */
    rd(c, 5, 4, 4);
    wr(c, 5, 2, 1, 0x60);                    /* DMA capable bits */
    rd(c, 5, 0, 8);
    phase_end(c);

    phase(c, "atapi");
    static const uint8_t inq[12] = { 0x12, 0, 0, 0, 36 };
    static const uint8_t tur[12] = { 0x00 };
    static const uint8_t sense[12] = { 0x03, 0, 0, 0, 18 };
    static const uint8_t rd1[12] = { 0x28, 0, 0, 0, 0, 1, 0, 0, 1 };
    ide_packet(c, inq, 16, 0);               /* in 16-byte pieces */
    ide_packet(c, tur, 0, 0);                /* unit attention */
    ide_packet(c, sense, 0xFFFF, 0);
    ide_packet(c, rd1, 0, 0);                /* 2048 bytes, limit 0xFFFE */
    ide_packet(c, rd1, 0x0801, 0);           /* an odd limit */
    static const uint8_t bad[12] = { 0xFF };
    ide_packet(c, bad, 0, 0);                /* refused: no data phase */
    ide_packet(c, sense, 0, 0);
    ide_issue(c, 1, 0xA0, 0xA0, 0, 0, 0);    /* the CDB comes to an absent drive */
    ide_w(c, 1, 6, 0xB0);
    for (unsigned i = 0; i < 6; i++)
        wr(c, 3, 0, 2, 0);
    ide_r(c, 1, 7);
    ide_w(c, 1, 6, 0xA0);
    phase_end(c);

    phase(c, "srst");
    ide_issue(c, 0, 0xE0, 0x20, 0, 1, 0);
    wr(c, 2, 0, 1, 0x02);                    /* nIEN: the line drops */
    ide_r(c, 0, 7);
    wr(c, 2, 0, 1, 0x06);                    /* SRST held */
    rd(c, 2, 0, 1);
    ide_r(c, 0, 7);
    wr(c, 2, 0, 1, 0x00);                    /* released: signature */
    for (unsigned r = 1; r < 8; r++)
        ide_r(c, 0, r);
    wr(c, 4, 0, 1, 0x04);
    wr(c, 4, 0, 1, 0x00);
    for (unsigned r = 1; r < 8; r++)
        ide_r(c, 1, r);
    ide_w(c, 0, 6, 0xF0);                    /* the absent slave's status */
    rd(c, 2, 0, 1);
    ide_r(c, 0, 7);
    ide_w(c, 0, 6, 0xE0);
    ide_issue(c, 0, 0xE0, 0x90, 0, 0, 0);    /* EXECUTE DEVICE DIAGNOSTIC */
    ide_r(c, 0, 1);
    phase_end(c);

    phase(c, "hob");
    for (unsigned r = 1; r < 6; r++) {       /* each written twice: the first is the HOB */
        ide_w(c, 0, r, 0x10 + r);
        ide_w(c, 0, r, 0x20 + r);
    }
    wr(c, 2, 0, 1, 0x80);                    /* HOB */
    for (unsigned r = 1; r < 6; r++)
        ide_r(c, 0, r);
    ide_w(c, 0, 2, 0x01);                    /* a task-file write clears HOB */
    for (unsigned r = 1; r < 6; r++)
        ide_r(c, 0, r);
    wr(c, 2, 0, 1, 0x00);
    phase_end(c);
}

/* ---- virtio-net-mmio ----------------------------------------------------------------- */

/* The guest's rings and buffers, in the case's RAM at 0: queue 0 (receive) and queue 1
 * (transmit), eight entries each. */
#define VNP_RXD  0x1000u
#define VNP_RXA  0x1100u
#define VNP_RXU  0x1200u
#define VNP_TXD  0x2000u
#define VNP_TXA  0x2100u
#define VNP_TXU  0x2200u
#define VNP_TXB  0x3000u
#define VNP_RXB  0x4000u
#define VNP_HOLE UINT64_C(0x00F00000)   /* past the RAM: DMA there faults */

static void vnp_build(pm *p)
{
    static const uint8_t mac[6] = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
    ram(p, 0, 0x100000);
    uam_netdev *nd = net_pair(p);
    map(p, uam_virtio_net_create(p->m, "net", uam_machine_space(p->m), nd, mac), BASE(0),
        UAM_VIRTIO_MMIO_SIZE, 0, NULL);
}

static const reg vnp_regs[] = {
    REG("MagicValue", 0x000, 4, RD), REG("Version", 0x004, 4, RD),
    REG("DeviceID", 0x008, 4, RD), REG("VendorID", 0x00C, 4, RD),
    REG("DeviceFeatures", 0x010, 4, RD),
    REG("DeviceFeatures[sel]", 0x010, 4, RD, ARR(3, 0), WIN(0, 0x014, 4, 0), STEP(1)),
    REG("DeviceFeaturesSel", 0x014, 4, WR),
    REG("DriverFeatures", 0x020, 4, WR),
    REG("DriverFeatures[sel]", 0x020, 4, WR, ARR(3, 0), WIN(0, 0x024, 4, 0), STEP(1)),
    REG("DriverFeaturesSel", 0x024, 4, WR),
    REG("QueueSel", 0x030, 4, WR),
    REG("QueueNumMax", 0x034, 4, RD),
    REG("QueueNumMax[q]", 0x034, 4, RD, ARR(3, 0), WIN(0, 0x030, 4, 0), STEP(1)),
    REG("QueueNum", 0x038, 4, WR),
    REG("QueueNum[q]", 0x038, 4, WR, ARR(3, 0), WIN(0, 0x030, 4, 0), STEP(1)),
    REG("QueueReady", 0x044, 4, RW),
    REG("QueueReady[q]", 0x044, 4, RW, ARR(3, 0), WIN(0, 0x030, 4, 0), STEP(1)),
    REG("QueueNotify", 0x050, 4, WR),
    REG("InterruptStatus", 0x060, 4, RD), REG("InterruptACK", 0x064, 4, WR),
    REG("Status", 0x070, 4, RW),
    REG("QueueDescLow", 0x080, 4, WR), REG("QueueDescHigh", 0x084, 4, WR),
    REG("QueueDesc[q]", 0x080, 4, WR, ARR(3, 0), WIN(0, 0x030, 4, 0), STEP(1)),
    REG("QueueDriverLow", 0x090, 4, WR), REG("QueueDriverHigh", 0x094, 4, WR),
    REG("QueueDriver[q]", 0x090, 4, WR, ARR(3, 0), WIN(0, 0x030, 4, 0), STEP(1)),
    REG("QueueDeviceLow", 0x0A0, 4, WR), REG("QueueDeviceHigh", 0x0A4, 4, WR),
    REG("QueueDevice[q]", 0x0A0, 4, WR, ARR(3, 0), WIN(0, 0x030, 4, 0), STEP(1)),
    REG("ConfigGeneration", 0x0FC, 4, RD),
    REG("Config[]", 0x100, 4, RD, ARR(4, 4)),
};

static uint64_t vnp_r(cx *c, unsigned off) { return rd(c, 0, off, 4); }
static void vnp_w(cx *c, unsigned off, uint64_t v) { wr(c, 0, off, 4, v); }

static void vnp_mem(cx *c, uint64_t addr, const void *data, size_t len)
{
    uam_status st = uam_space_load_bytes(uam_machine_space(c->a.m), addr, data, len);
    note_call(c, "memory", addr, len, (uint64_t)(int64_t)st);
}

static void vnp_put16(uint8_t *b, uint16_t v) { b[0] = (uint8_t)v; b[1] = (uint8_t)(v >> 8); }

/* Descriptor i of the table at `table`. */
static void vnp_desc(cx *c, uint64_t table, unsigned i, uint64_t addr, uint32_t len,
                     uint16_t flags, uint16_t next)
{
    uint8_t b[16];
    for (unsigned k = 0; k < 8; k++)
        b[k] = (uint8_t)(addr >> (8 * k));
    for (unsigned k = 0; k < 4; k++)
        b[8 + k] = (uint8_t)(len >> (8 * k));
    vnp_put16(b + 12, flags);
    vnp_put16(b + 14, next);
    vnp_mem(c, table + 16u * i, b, 16);
}

/* The available ring: flags, idx, and entry (idx - 1) set to head. */
static void vnp_avail(cx *c, uint64_t ring, uint16_t flags, uint16_t idx, uint16_t head)
{
    uint8_t b[4];
    vnp_put16(b, flags);
    vnp_put16(b + 2, idx);
    vnp_mem(c, ring, b, 4);
    vnp_put16(b, head);
    vnp_mem(c, ring + 4 + 2u * ((idx - 1u) % 8u), b, 2);
}

static void vnp_queue(cx *c, unsigned q, uint64_t d, uint64_t a, uint64_t u)
{
    vnp_w(c, 0x030, q);
    vnp_r(c, 0x034);
    vnp_w(c, 0x038, 8);
    vnp_w(c, 0x080, (uint32_t)d);
    vnp_w(c, 0x084, d >> 32);
    vnp_w(c, 0x090, (uint32_t)a);
    vnp_w(c, 0x094, a >> 32);
    vnp_w(c, 0x0A0, (uint32_t)u);
    vnp_w(c, 0x0A4, u >> 32);
    vnp_w(c, 0x044, 1);
    for (unsigned off = 0x034; off <= 0x0A4; off += 4)
        vnp_r(c, off);
}

/* A frame sent by the far end of the cable. */
static void vnp_send(cx *c, unsigned len, uint8_t seed)
{
    uint8_t f[128];
    for (unsigned i = 0; i < sizeof(f); i++)
        f[i] = (uint8_t)(seed + i * 7);
    bool ok = uam_netdev_send(c->a.nd[1], f, len);
    ev_bytes(c, 'I', "in", "net-b", f, len, ok);
}

/* Reset, negotiate, both queues set up, DRIVER_OK. */
static void vnp_bring_up(cx *c)
{
    vnp_w(c, 0x070, 0);
    vnp_w(c, 0x070, 1);
    vnp_w(c, 0x070, 3);
    vnp_w(c, 0x024, 0);
    vnp_w(c, 0x020, 0x10020);
    vnp_w(c, 0x024, 1);
    vnp_w(c, 0x020, 1);
    vnp_w(c, 0x070, 0xB);
    static const uint8_t empty[4];            /* both available rings empty again */
    vnp_mem(c, VNP_RXA, empty, 4);
    vnp_mem(c, VNP_TXA, empty, 4);
    vnp_queue(c, 0, VNP_RXD, VNP_RXA, VNP_RXU);
    vnp_queue(c, 1, VNP_TXD, VNP_TXA, VNP_TXU);
    vnp_w(c, 0x070, 0xF);
    vnp_r(c, 0x070);
}

static void vnp_phases(cx *c)
{
    uint8_t buf[256];
    for (unsigned i = 0; i < sizeof(buf); i++)
        buf[i] = (uint8_t)(i * 5 + 3);

    phase(c, "negotiate");
    vnp_w(c, 0x070, 0);
    vnp_r(c, 0x070);
    vnp_w(c, 0x070, 1);
    vnp_w(c, 0x070, 3);
    for (unsigned sel = 0; sel < 3; sel++) {
        vnp_w(c, 0x014, sel);
        vnp_r(c, 0x010);
    }
    for (unsigned sel = 0; sel < 3; sel++) {
        vnp_w(c, 0x024, sel);
        vnp_w(c, 0x020, sel == 0 ? 0x10020 : sel == 1 ? 1 : 5);
    }
    vnp_w(c, 0x070, 0xB);
    vnp_r(c, 0x070);
    for (unsigned off = 0x100; off < 0x108; off++)
        rd(c, 0, off, 1);
    vnp_r(c, 0x0FC);
    phase_end(c);

    phase(c, "queues");
    vnp_queue(c, 0, VNP_RXD, VNP_RXA, VNP_RXU);
    vnp_queue(c, 1, VNP_TXD, VNP_TXA, VNP_TXU);
    vnp_w(c, 0x030, 2);                       /* no such queue: writes go nowhere */
    vnp_w(c, 0x038, 4);
    vnp_w(c, 0x044, 1);
    vnp_w(c, 0x080, 0x1234);
    for (unsigned off = 0x034; off <= 0x0A4; off += 4)
        vnp_r(c, off);
    vnp_w(c, 0x030, 0);
    vnp_w(c, 0x038, 1000);                    /* clamped to the maximum */
    vnp_r(c, 0x038);
    vnp_w(c, 0x038, 8);
    vnp_w(c, 0x044, 1);
    vnp_w(c, 0x070, 0xF);                     /* DRIVER_OK */
    vnp_r(c, 0x070);
    phase_end(c);

    phase(c, "tx");
    vnp_mem(c, VNP_TXB, buf, sizeof(buf));
    /* a header, a device-writable buffer (skipped), the frame */
    vnp_desc(c, VNP_TXD, 0, VNP_TXB, 12, 1, 1);
    vnp_desc(c, VNP_TXD, 1, VNP_RXB, 16, 3, 2);
    vnp_desc(c, VNP_TXD, 2, VNP_TXB + 16, 60, 0, 0);
    vnp_avail(c, VNP_TXA, 0, 1, 0);
    vnp_w(c, 0x050, 1);
    vnp_r(c, 0x060);
    vnp_w(c, 0x064, 1);
    vnp_r(c, 0x060);
    /* again, with interrupts suppressed */
    vnp_desc(c, VNP_TXD, 3, VNP_TXB, 80, 0, 0);
    vnp_avail(c, VNP_TXA, 1, 2, 3);
    vnp_w(c, 0x050, 1);
    vnp_r(c, 0x060);
    /* a header alone (nothing to send), and a frame too long to carry */
    vnp_desc(c, VNP_TXD, 4, VNP_TXB, 12, 0, 0);
    vnp_avail(c, VNP_TXA, 0, 3, 4);
    vnp_desc(c, VNP_TXD, 5, VNP_TXB, 0x10000, 0, 0);
    vnp_avail(c, VNP_TXA, 0, 4, 5);
    vnp_w(c, 0x050, 1);
    /* a chain that loops on itself */
    vnp_desc(c, VNP_TXD, 6, VNP_TXB, 16, 1, 6);
    vnp_avail(c, VNP_TXA, 0, 5, 6);
    vnp_w(c, 0x050, 1);
    vnp_w(c, 0x050, 7);                       /* no such queue */
    vnp_r(c, 0x060);
    vnp_w(c, 0x064, 3);
    phase_end(c);

    phase(c, "rx");
    vnp_desc(c, VNP_RXD, 0, VNP_RXB, 2048, 2, 0);
    vnp_avail(c, VNP_RXA, 0, 1, 0);
    vnp_w(c, 0x050, 0);
    vnp_send(c, 64, 0x11);                    /* into the posted buffer */
    vnp_r(c, 0x060);
    vnp_w(c, 0x064, 1);
    vnp_send(c, 70, 0x22);                    /* no buffer: the netdev holds it */
    vnp_r(c, 0x060);
    /* a read-only descriptor (skipped), then a buffer too small: the frame is cut */
    vnp_desc(c, VNP_RXD, 1, VNP_TXB, 32, 1, 2);
    vnp_desc(c, VNP_RXD, 2, VNP_RXB + 0x800, 20, 2, 0);
    vnp_avail(c, VNP_RXA, 0, 2, 1);
    vnp_w(c, 0x050, 0);
    vnp_r(c, 0x060);
    /* link down and up, the config space following */
    uam_netdev_set_link(c->a.nd[0], false);
    note_call(c, "uam_netdev_set_link", 0, 0, 0);
    rd(c, 0, 0x106, 2);
    uam_netdev_set_link(c->a.nd[0], true);
    note_call(c, "uam_netdev_set_link", 1, 0, 0);
    rd(c, 0, 0x106, 2);
    vnp_r(c, 0x060);
    vnp_w(c, 0x064, 3);
    phase_end(c);

    phase(c, "errors");
    /* a descriptor index past the queue's size */
    vnp_bring_up(c);
    vnp_desc(c, VNP_TXD, 0, VNP_TXB, 12, 1, 9);
    vnp_avail(c, VNP_TXA, 0, 1, 0);
    vnp_w(c, 0x050, 1);
    vnp_r(c, 0x070);
    vnp_r(c, 0x060);
    /* a buffer that is not memory */
    vnp_bring_up(c);
    vnp_desc(c, VNP_TXD, 0, VNP_HOLE, 64, 0, 0);
    vnp_avail(c, VNP_TXA, 0, 1, 0);
    vnp_w(c, 0x050, 1);
    vnp_r(c, 0x070);
    /* a used ring that is not memory */
    vnp_bring_up(c);
    vnp_w(c, 0x030, 1);
    vnp_w(c, 0x0A0, (uint32_t)VNP_HOLE);
    vnp_desc(c, VNP_TXD, 0, VNP_TXB, 64, 0, 0);
    vnp_avail(c, VNP_TXA, 0, 1, 0);
    vnp_w(c, 0x050, 1);
    vnp_r(c, 0x070);
    /* an available ring that is not memory */
    vnp_bring_up(c);
    vnp_w(c, 0x030, 1);
    vnp_w(c, 0x090, (uint32_t)VNP_HOLE);
    vnp_w(c, 0x050, 1);
    vnp_r(c, 0x070);
    /* receive: a bad descriptor index, then a buffer that is not memory */
    vnp_bring_up(c);
    vnp_desc(c, VNP_RXD, 0, VNP_RXB, 8, 3, 12);    /* too small: the chain goes on */
    vnp_avail(c, VNP_RXA, 0, 1, 0);
    vnp_w(c, 0x050, 0);
    vnp_send(c, 64, 0x33);
    vnp_r(c, 0x070);
    vnp_bring_up(c);
    vnp_desc(c, VNP_RXD, 0, VNP_HOLE, 2048, 2, 0);
    vnp_avail(c, VNP_RXA, 0, 1, 0);
    vnp_w(c, 0x050, 0);
    vnp_send(c, 64, 0x44);
    vnp_r(c, 0x070);
    vnp_r(c, 0x060);
    phase_end(c);

    phase(c, "status-reset");
    vnp_w(c, 0x070, 0);
    for (unsigned off = 0; off < 0x108; off += 4)
        vnp_r(c, off);
    phase_end(c);
}


/* ---- vga, vga-memory ----------------------------------------------------------------- */

#define PCIP_VENDOR 0xFFFEu

/* The adapter's ports (region 0, port 0x3B0 at offset 0) and its memory window
 * (region 1); its function on a bus of its own, which maps nothing of it. */
static void vgap_build(pm *p)
{
    uam_pci_bus *pb = uam_pci_bus_create(p->m, "pci", uam_machine_space(p->m), BASE(8));
    uam_device *v = uam_vga_create(p->m, "vga", PCIP_VENDOR, 0x0004, 0);
    if (!pb || !v || uam_pci_register(pb, uam_vga_func(v), 1, 0) != UAM_OK)
        fail_exit("vga", "on its bus");
    p->view[p->nview++] = uam_vga_mem(v);
    p->h[0] = v;
    map(p, uam_vga_io(v), BASE(0), UAM_VGA_IO_SIZE, 0, "vga-io");
    map(p, uam_vga_mem(v), BASE(1), UAM_VGA_MEM_SIZE, 0, "vga-mem");
}

static const reg vgap_regs[] = {
    REG("CRTC-INDEX-MONO", 0x04, 1, RW),
    REG("CRTC-DATA-MONO", 0x05, 1, RW),
    REG("CRTC-MONO[]", 0x05, 1, RW, ARR(32, 0), WIN(0, 0x04, 1, 0), STEP(1), EVERY),
    REG("ST1/FCR-MONO", 0x0A, 1, RW),
    REG("ATTR-INDEX/DATA", 0x10, 1, RW),
    REG("ATTR-DATA-READ", 0x11, 1, RD),
    REG("ATTR[]", 0x11, 1, RD, ARR(32, 0), WIN(0, 0x10, 1, 0), STEP(1), EVERY),
    REG("MISC-WRITE/ST0", 0x12, 1, RW),
    REG("VSS", 0x13, 1, RW),
    REG("SEQ-INDEX", 0x14, 1, RW),
    REG("SEQ-DATA", 0x15, 1, RW),
    REG("SEQ[]", 0x15, 1, RW, ARR(8, 0), WIN(0, 0x14, 1, 0), STEP(1), EVERY),
    REG("DAC-MASK", 0x16, 1, RW),
    REG("DAC-READ-INDEX/STATE", 0x17, 1, RW),
    REG("DAC-WRITE-INDEX", 0x18, 1, RW),
    REG("DAC-DATA", 0x19, 1, RW),
    REG("DAC-read[]", 0x19, 1, RD, ARR(256, 0), WIN(0, 0x17, 1, 0), STEP(1)),
    REG("DAC-write[]", 0x19, 1, WR, ARR(256, 0), WIN(0, 0x18, 1, 0), STEP(1)),
    REG("FEATURE-READ", 0x1A, 1, RD),
    REG("MISC-READ", 0x1C, 1, RD),
    REG("GC-INDEX", 0x1E, 1, RW),
    REG("GC-DATA", 0x1F, 1, RW),
    REG("GC[]", 0x1F, 1, RW, ARR(16, 0), WIN(0, 0x1E, 1, 0), STEP(1), EVERY),
    REG("CRTC-INDEX-COLOUR", 0x24, 1, RW),
    REG("CRTC-DATA-COLOUR", 0x25, 1, RW),
    REG("CRTC-COLOUR[]", 0x25, 1, RW, ARR(32, 0), WIN(0, 0x24, 1, 0), STEP(1), EVERY),
    REG("ST1/FCR-COLOUR", 0x2A, 1, RW),
    REG("VRAM[]", 0x0, 4, RW, AT(1), ARR(0x8000, 4)),
};

static uint64_t vgap_in(cx *c, unsigned port) { return rd(c, 0, port - 0x3B0, 1); }
static void vgap_out(cx *c, unsigned port, uint64_t v) { wr(c, 0, port - 0x3B0, 1, v); }

static void vgap_seq(cx *c, unsigned i, uint64_t v) { vgap_out(c, 0x3C4, i); vgap_out(c, 0x3C5, v); }
static void vgap_gc(cx *c, unsigned i, uint64_t v) { vgap_out(c, 0x3CE, i); vgap_out(c, 0x3CF, v); }

static void vgap_planes(cx *c, uint64_t off)
{
    for (unsigned pl = 0; pl < 4; pl++) {
        vgap_gc(c, 4, pl);
        rd(c, 1, off, 1);
    }
}

static uam_device *vgap_dev(cx *c) { return c->a.h[0]; }

/* A digest of what a display call returned. */
static void vgap_hash(cx *c, const char *what, const void *b, size_t len, uint64_t a1,
                      uint64_t a2)
{
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < len; i++) {
        h ^= ((const uint8_t *)b)[i];
        h *= UINT64_C(0x100000001b3);
    }
    note_call(c, what, a1, a2, h);
}

static void vgap_render(cx *c, uint32_t *rgb, unsigned maxw, unsigned maxh)
{
    unsigned w = 0, h = 0;
    memset(rgb, 0, sizeof(uint32_t) * 720 * 400);
    bool ok = uam_vga_render(vgap_dev(c), rgb, maxw, maxh, &w, &h);
    vgap_hash(c, "uam_vga_render", rgb, ok ? (size_t)w * h * 4 : 0, ok, (uint64_t)w << 32 | h);
}

static void vgap_phases(cx *c)
{
    phase(c, "mono-colour");
    for (unsigned colour = 0; colour < 2; colour++) {
        vgap_out(c, 0x3C2, colour);
        vgap_in(c, 0x3CC);
        vgap_in(c, 0x3C2);
        for (unsigned base = 0x3B4; base <= 0x3D4; base += 0x20) {
            vgap_out(c, base, 0x0E);
            vgap_out(c, base + 1, 0x12 + colour);
            vgap_in(c, base);
            vgap_in(c, base + 1);
            vgap_in(c, base + 6);              /* input status 1 */
            vgap_out(c, base + 6, 0x40 + colour);
            vgap_in(c, 0x3CA);
        }
    }
    phase_end(c);

    phase(c, "files");
    vgap_out(c, 0x3C2, 0x01);
    for (unsigned i = 0; i < 8; i++) {
        vgap_seq(c, i, 0x10 + i);
        vgap_in(c, 0x3C5);
        vgap_in(c, 0x3C4);
    }
    for (unsigned i = 0; i < 16; i++) {
        vgap_gc(c, i, 0x20 + i);
        vgap_in(c, 0x3CF);
        vgap_in(c, 0x3CE);
    }
    vgap_out(c, 0x3D4, 0x11);
    vgap_out(c, 0x3D5, 0x00);
    for (unsigned i = 0; i < 32; i++) {
        vgap_out(c, 0x3D4, i);
        vgap_out(c, 0x3D5, i == 0x11 ? 0x0E : 0x30 + i);
        vgap_in(c, 0x3D5);
        vgap_in(c, 0x3D4);
    }
    vgap_out(c, 0x3D4, 0x11);
    vgap_out(c, 0x3D5, 0x8E);                 /* protect CRTC 0-7, but bit 4 of 7 */
    for (unsigned i = 0; i < 9; i++) {
        vgap_out(c, 0x3D4, i);
        vgap_out(c, 0x3D5, 0xFF);
        vgap_in(c, 0x3D5);
    }
    vgap_in(c, 0x3DA);                        /* the attribute flip-flop to the index */
    for (unsigned i = 0; i < 32; i++) {
        vgap_out(c, 0x3C0, 0x20 | i);
        vgap_out(c, 0x3C0, 0x40 + i);
        vgap_in(c, 0x3C1);
        vgap_in(c, 0x3C0);
    }
    for (unsigned k = 0; k < 8; k++)
        vgap_in(c, 0x3DA);                    /* the retrace pattern */
    vgap_out(c, 0x3C0, 0x05);                 /* the flip-flop: index, then data */
    vgap_in(c, 0x3DA);
    vgap_out(c, 0x3C0, 0x06);
    vgap_out(c, 0x3C0, 0x3F);
    vgap_in(c, 0x3C1);
    phase_end(c);

    phase(c, "dac");
    vgap_out(c, 0x3C6, 0xFE);
    vgap_in(c, 0x3C6);
    vgap_out(c, 0x3C8, 0x00);
    for (unsigned k = 0; k < 9; k++)
        vgap_out(c, 0x3C9, 0x3A + 3 * k);     /* values over 0x3F lose their top bits */
    vgap_in(c, 0x3C7);
    vgap_in(c, 0x3C8);
    vgap_out(c, 0x3C7, 0x00);
    vgap_in(c, 0x3C7);
    for (unsigned k = 0; k < 9; k++)
        vgap_in(c, 0x3C9);
    vgap_out(c, 0x3C8, 0xFF);
    for (unsigned k = 0; k < 4; k++)
        vgap_out(c, 0x3C9, 0x11 * k);         /* the last entry, then wrapping to 0 */
    vgap_out(c, 0x3C7, 0xFF);
    for (unsigned k = 0; k < 4; k++)
        vgap_in(c, 0x3C9);
    vgap_out(c, 0x3C8, 0x01);
    vgap_out(c, 0x3C9, 0x05);
    vgap_out(c, 0x3C8, 0x02);                 /* a new index starts at red again */
    vgap_in(c, 0x3C8);
    phase_end(c);

    phase(c, "memory");
    vgap_seq(c, 2, 0x0F);
    vgap_seq(c, 4, 0x06);                     /* planar */
    vgap_gc(c, 6, 0x00);
    vgap_gc(c, 8, 0xFF);
    for (unsigned mode = 0; mode < 4; mode++) {
        vgap_gc(c, 5, mode);
        vgap_gc(c, 0, 0x05);                  /* set/reset */
        vgap_gc(c, 1, mode == 0 ? 0x03 : 0x00);
        for (unsigned fn = 0; fn < 4; fn++) {
            vgap_gc(c, 3, fn << 3 | (fn + mode));   /* function and rotate */
            vgap_gc(c, 8, fn & 1 ? 0xF0 : 0xFF);
            rd(c, 1, 0x10, 1);                /* the latches */
            wr(c, 1, 0x20 + 0x10 * mode + fn, 1, 0x5A + mode * 0x11 + fn);
            vgap_planes(c, 0x20 + 0x10 * mode + fn);
        }
    }
    vgap_gc(c, 3, 0);
    vgap_gc(c, 8, 0xFF);
    vgap_gc(c, 5, 0x00);
    vgap_seq(c, 2, 0x05);                     /* planes 0 and 2 only */
    wr(c, 1, 0x80, 4, 0xA5C3E1F0);
    vgap_planes(c, 0x80);
    vgap_seq(c, 2, 0x0F);
    vgap_gc(c, 5, 0x08);                      /* read mode 1: colour compare */
    vgap_gc(c, 2, 0x05);
    vgap_gc(c, 7, 0x0F);
    rd(c, 1, 0x20, 1);
    rd(c, 1, 0x30, 2);
    vgap_gc(c, 7, 0x03);
    rd(c, 1, 0x40, 4);
    vgap_gc(c, 7, 0x00);                      /* no plane compared: every bit matches */
    rd(c, 1, 0x40, 1);
    vgap_gc(c, 5, 0x00);
    vgap_seq(c, 4, 0x02);                     /* odd/even */
    wr(c, 1, 0x100, 2, 0x4241);
    vgap_seq(c, 2, 0x03);
    wr(c, 1, 0x102, 2, 0x4443);
    vgap_seq(c, 2, 0x0F);
    vgap_gc(c, 4, 0);
    rd(c, 1, 0x100, 4);
    vgap_gc(c, 4, 2);
    rd(c, 1, 0x100, 4);
    vgap_seq(c, 4, 0x0E);                     /* chain-4 */
    wr(c, 1, 0x200, 4, 0x13121110);
    vgap_seq(c, 2, 0x05);
    wr(c, 1, 0x204, 4, 0x17161514);
    rd(c, 1, 0x200, 8);
    vgap_seq(c, 2, 0x0F);
    vgap_seq(c, 4, 0x06);
    static const uint64_t probe[] = { 0x0, 0x8000, 0xFFFF, 0x10000, 0x17FFF, 0x18000,
                                      0x1FFFF };
    for (unsigned m = 0; m < 4; m++) {
        vgap_gc(c, 6, m << 2);                /* the four memory maps */
        for (unsigned k = 0; k < sizeof(probe) / sizeof(probe[0]); k++) {
            wr(c, 1, probe[k], 1, 0x60 + m * 8 + k);
            rd(c, 1, probe[k], 1);
        }
    }
    vgap_gc(c, 6, 0);
    rd(c, 1, 0x1FFFC, 8);                     /* past the window's end */
    /* the side-effect-free read: latches untouched */
    uam_space *sp = uam_machine_space(c->a.m);
    const uam_region *r = uam_space_find(sp, BASE(1));
    for (unsigned k = 0; k < 3; k++) {
        static const uint64_t at[] = { 0x20, 0x200, 0x1FFFE };
        uint64_t v = 0;
        uam_status st = uam_space_region_peek(sp, r, at[k], 2 + 2 * (k & 1), &v);
        note_call(c, "uam_space_region_peek", at[k], v, (uint64_t)(int64_t)st);
    }
    rd(c, 1, 0x10, 1);
    phase_end(c);

    phase(c, "display");
    static uint32_t rgb[720 * 400];
    uint16_t cells[80 * 25];
    unsigned cols, rows;
    vgap_out(c, 0x3C2, 0x67);
    vgap_out(c, 0x3D4, 0x11);
    vgap_out(c, 0x3D5, 0x0E);
    static const uint8_t crtc[][2] = { { 0x01, 79 }, { 0x07, 0x1F }, { 0x09, 0x0F },
                                       { 0x0C, 0x00 }, { 0x0D, 0x00 }, { 0x12, 0x8F },
                                       { 0x13, 40 }, { 0x14, 0x1F }, { 0x17, 0xE3 } };
    for (unsigned k = 0; k < sizeof(crtc) / sizeof(crtc[0]); k++) {
        vgap_out(c, 0x3D4, crtc[k][0]);
        vgap_out(c, 0x3D5, crtc[k][1]);
    }
    vgap_seq(c, 3, 0x00);
    vgap_seq(c, 4, 0x02);
    vgap_seq(c, 2, 0x03);
    vgap_gc(c, 5, 0x10);
    vgap_gc(c, 6, 0x0E);
    vgap_in(c, 0x3DA);
    for (unsigned i = 0; i < 0x15; i++) {
        vgap_out(c, 0x3C0, 0x20 | i);
        vgap_out(c, 0x3C0, i < 16 ? i : i == 0x10 ? 0x0C : i == 0x12 ? 0x0F : 0);
    }
    for (unsigned i = 0; i < 160; i += 2)
        wr(c, 1, 0x18000 + i, 2, (uint64_t)(0x1F00 | (0x41 + i / 2 % 26)));
    bool text = uam_vga_text_mode(vgap_dev(c), &cols, &rows);
    note_call(c, "uam_vga_text_mode", text, cols, rows);
    unsigned n = uam_vga_text(vgap_dev(c), cells, 80 * 25);
    vgap_hash(c, "uam_vga_text", cells, n * sizeof(cells[0]), n, 0);
    vgap_render(c, rgb, 720, 400);
    vgap_render(c, rgb, 320, 200);            /* too small */
    char *dump = NULL;
    size_t dlen = 0;
    FILE *f = open_memstream(&dump, &dlen);
    if (!f)
        fail_exit("vga", "a memory stream");
    uam_vga_text_dump(vgap_dev(c), f);
    fclose(f);
    vgap_hash(c, "uam_vga_text_dump", dump, dlen, dlen, 0);
    free(dump);
    vgap_out(c, 0x3D4, 0x14);                 /* doubleword, then word addressing */
    vgap_out(c, 0x3D5, 0x40);
    n = uam_vga_text(vgap_dev(c), cells, 80 * 25);
    vgap_hash(c, "uam_vga_text", cells, n * sizeof(cells[0]), n, 0);
    vgap_out(c, 0x3D5, 0x00);
    vgap_out(c, 0x3D4, 0x17);
    vgap_out(c, 0x3D5, 0x83);
    n = uam_vga_text(vgap_dev(c), cells, 80 * 25);
    vgap_hash(c, "uam_vga_text", cells, n * sizeof(cells[0]), n, 0);
    /* 256 colours, chain-4, doubled scan lines */
    vgap_in(c, 0x3DA);
    vgap_out(c, 0x3C0, 0x30);
    vgap_out(c, 0x3C0, 0x41);
    vgap_gc(c, 6, 0x05);
    vgap_gc(c, 5, 0x40);
    vgap_seq(c, 4, 0x0E);
    vgap_out(c, 0x3D4, 0x09);
    vgap_out(c, 0x3D5, 0x81);
    vgap_out(c, 0x3D4, 0x01);
    vgap_out(c, 0x3D5, 39);
    vgap_render(c, rgb, 720, 400);
    vgap_render(c, rgb, 100, 100);
    /* 16 colours, planar, then a shift mode */
    vgap_in(c, 0x3DA);
    vgap_out(c, 0x3C0, 0x30);
    vgap_out(c, 0x3C0, 0x01);
    vgap_gc(c, 5, 0x00);
    vgap_out(c, 0x3D4, 0x09);
    vgap_out(c, 0x3D5, 0x00);
    vgap_out(c, 0x3D4, 0x01);
    vgap_out(c, 0x3D5, 79);
    vgap_render(c, rgb, 720, 400);
    vgap_render(c, rgb, 100, 100);
    vgap_in(c, 0x3DA);                        /* palette bits 5-4 from the colour select */
    vgap_out(c, 0x3C0, 0x30);
    vgap_out(c, 0x3C0, 0x81);
    vgap_render(c, rgb, 720, 400);
    vgap_gc(c, 5, 0x20);
    vgap_render(c, rgb, 720, 400);
    vgap_hash(c, "uam_vga_vram", uam_vga_vram(vgap_dev(c)), UAM_VGA_VRAM_SIZE, 0, 0);
    phase_end(c);
}

/* ---- pci,host-cam, pci,host-ecam, configuration space -------------------------------- */

/* One bus: ahci 00:01.0, nvme 00:02.0, vga 00:03.0, ide 00:04.0, a bridge 00:1f.0 of the
 * test's own (with configuration callbacks) and behind it on bus 1 a function of the
 * test's own whose BARs and expansion ROM an option-ROM image serves; a port the CAM
 * passes its other address-register accesses to (pc,port92). */
#define PCIP_IO    BASE(8)
#define PCIP_AHCI  BASE(2)
#define PCIP_NVME  BASE(3)
#define PCIP_LEAF  BASE(4)
#define PCIP_MOVED BASE(5)
#define PCIP_PREF  UINT64_C(0x100000000)
#define PCIP_ROM   (PCIP_LEAF + 0x10000)

typedef struct pcip_funcs {
    uam_device   dev;
    uam_pci_func bridge, leaf;
} pcip_funcs;

static const uam_device_ops pcip_funcs_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-pci-functions",
               .flags = UAM_BRICK_STATELESS },
};

static void pcip_cb_read(uam_pci_func *f, unsigned off, unsigned size)
{
    pm *p = f->ctx;
    if (p->c)
        note_call(p->c, "bridge config_read", off, size, 0);
}

static void pcip_cb_write(uam_pci_func *f, unsigned off, unsigned size, uint32_t val)
{
    pm *p = f->ctx;
    if (p->c)
        note_call(p->c, "bridge config_write", off, (uint64_t)size << 32 | val, 0);
}

static void pcip_cb_reset(uam_pci_func *f)
{
    pm *p = f->ctx;
    if (p->c)
        note_call(p->c, "bridge reset", 0, 0, 0);
}

static const uam_pci_func_ops pcip_bridge_ops = {
    .config_read = pcip_cb_read, .config_write = pcip_cb_write, .reset = pcip_cb_reset,
};

static void pcip_build(pm *p)
{
    uam_machine *m = p->m;
    uam_pci_bus *pb = uam_pci_bus_create(m, "pci", uam_machine_space(m), PCIP_IO);
    uam_device *ahci = uam_ahci_create(m, "ahci", 2, PCIP_VENDOR, 0x0001, 0);
    uam_device *nvme = uam_nvme_create(m, "nvme", PCIP_VENDOR, 0x0002, 0);
    uam_device *vga = uam_vga_create(m, "vga", PCIP_VENDOR, 0x0004, 0);
    uam_device *ide = uam_ide_create(m, "ide", PCIP_VENDOR, 0x0003, 0);
    uam_device *thr = uam_pc_sysctl_create(m, "port-through");
    static uint8_t image[96];
    for (unsigned i = 0; i < sizeof(image); i++)
        image[i] = (uint8_t)(0x55 ^ (i * 11));
    image[0] = 0x55;
    image[1] = 0xAA;
    uam_device *rom = uam_pci_rom_image_create(m, "leaf-rom", image, sizeof(image));
    pcip_funcs *x = uam_device_new(m, "pci-test", sizeof(*x), &pcip_funcs_ops);
    if (!pb || !ahci || !nvme || !vga || !ide || !thr || !rom || !x)
        fail_exit("pci", "devices");
    uam_pci_bridge_init(&x->bridge, "bridge", PCIP_VENDOR, 0x0010, 0x06040000u,
                        &pcip_bridge_ops, p);
    uam_pci_add_pcie_cap(&x->bridge, UAM_PCIE_ROOT_PORT, 1);
    uam_pci_func_init(&x->leaf, "leaf", PCIP_VENDOR, 0x0011, 0xFF000000u, NULL, NULL);
    uam_pci_func_bar(&x->leaf, 0, 0x1000, UAM_PCI_BAR_MEM, rom);
    uam_pci_func_bar(&x->leaf, 1, 16, UAM_PCI_BAR_IO, rom);
    uam_pci_func_bar(&x->leaf, 2, 0x1000, UAM_PCI_BAR_MEM | UAM_PCI_BAR_64 |
                     UAM_PCI_BAR_PREFETCH, rom);
    uam_pci_func_rom(&x->leaf, 2048, rom);
    x->leaf.cfg[UAM_PCI_INT_PIN] = 2;
    uam_pci_msi_init(&x->leaf, 2, false, true);
    if (uam_pci_register(pb, uam_ahci_func(ahci), 1, 0) != UAM_OK ||
        uam_pci_register(pb, uam_nvme_func(nvme), 2, 0) != UAM_OK ||
        uam_pci_register(pb, uam_vga_func(vga), 3, 0) != UAM_OK ||
        uam_pci_register(pb, uam_ide_func(ide), 4, 0) != UAM_OK ||
        uam_pci_register(pb, &x->bridge, 0x1F, 0) != UAM_OK ||
        uam_pci_register_at(pb, &x->bridge, &x->leaf, 0, 0) != UAM_OK)
        fail_exit("pci", "registering");
    uam_pci_cam_passthrough(pb, thr);
    p->h[0] = pb;
    p->h[1] = uam_ahci_func(ahci);
    p->h[2] = uam_nvme_func(nvme);
    p->h[3] = &x->leaf;
    p->h[4] = uam_ide_func(ide);
    p->view[p->nview++] = uam_pci_ecam(pb);
    map(p, uam_pci_cam(pb), BASE(0), 8, 0, "pci-cam");
    map(p, uam_pci_ecam(pb), BASE(1), UAM_PCI_ECAM_SIZE(1), 0, "pci-ecam");
    region_by_case(p, ahci, PCIP_AHCI, 0x1000, "ahci.bar5");
    region_by_case(p, nvme, PCIP_NVME, 0x4000, "nvme.bar0");
    region_by_case(p, ide, PCIP_IO + 0xC000, 16, "ide.bar4");
    region_by_case(p, rom, PCIP_LEAF, 0x1000, "leaf.bar0");
    region_by_case(p, rom, PCIP_IO + 0xD000, 16, "leaf.bar1");
    region_by_case(p, rom, PCIP_PREF, 0x1000, "leaf.bar2");
    region_by_case(p, rom, PCIP_ROM, 2048, "leaf.rom");
    region_by_case(p, ahci, PCIP_MOVED, 0x1000, "ahci.bar5-moved");
}

static uint32_t pcip_addr(unsigned bus, unsigned dev, unsigned fn, unsigned off)
{
    return 0x80000000u | bus << 16 | dev << 11 | fn << 8 | (off & 0xFC);
}

static void pcip_w(cx *c, unsigned bus, unsigned dev, unsigned off, unsigned size, uint64_t v)
{
    wr(c, 0, 0, 4, pcip_addr(bus, dev, 0, off));
    wr(c, 0, 4 + (off & 3), size, v);
}

static uint64_t pcip_r(cx *c, unsigned bus, unsigned dev, unsigned off, unsigned size)
{
    wr(c, 0, 0, 4, pcip_addr(bus, dev, 0, off));
    return rd(c, 0, 4 + (off & 3), size);
}

/* BARs and decoding as the setup places them. */
static void pcip_setup(cx *c)
{
    pcip_w(c, 0, 1, 0x24, 4, PCIP_AHCI);
    pcip_w(c, 0, 1, 0x04, 2, 0x0006);
    pcip_w(c, 0, 2, 0x10, 4, (uint32_t)PCIP_NVME);
    pcip_w(c, 0, 2, 0x14, 4, 0);
    pcip_w(c, 0, 2, 0x04, 2, 0x0006);
    pcip_w(c, 0, 3, 0x04, 2, 0x0003);
    pcip_w(c, 0, 4, 0x20, 4, 0xC001);
    pcip_w(c, 0, 4, 0x04, 2, 0x0005);
    pcip_w(c, 0, 0x1F, 0x18, 4, 0x00010100);  /* primary 0, secondary 1, subordinate 1 */
    pcip_w(c, 0, 0x1F, 0x1C, 2, 0xD0D0);      /* I/O 0xD000-0xDFFF */
    pcip_w(c, 0, 0x1F, 0x20, 4, (uint32_t)(PCIP_LEAF >> 16 | PCIP_LEAF));   /* 1 MiB */
    pcip_w(c, 0, 0x1F, 0x24, 4, 0);           /* prefetchable at 4 GiB */
    pcip_w(c, 0, 0x1F, 0x28, 4, 1);
    pcip_w(c, 0, 0x1F, 0x2C, 4, 1);
    pcip_w(c, 0, 0x1F, 0x04, 2, 0x0007);
    pcip_w(c, 1, 0, 0x10, 4, (uint32_t)PCIP_LEAF);
    pcip_w(c, 1, 0, 0x14, 4, 0xD001);
    pcip_w(c, 1, 0, 0x18, 4, 0);
    pcip_w(c, 1, 0, 0x1C, 4, 1);
    pcip_w(c, 1, 0, 0x30, 4, (uint32_t)PCIP_ROM | 1);
    pcip_w(c, 1, 0, 0x04, 2, 0x0007);
}

/* The BAR regions first: the configuration groups after them move and switch off BARs. */
static const reg pcip_regs[] = {
    REG("MSIX-table[]:addr-lo", 0x2000, 4, RW, AT(3), ARR(17, 16)),
    REG("MSIX-table[]:addr-hi", 0x2004, 4, RW, AT(3), ARR(17, 16)),
    REG("MSIX-table[]:data", 0x2008, 4, RW, AT(3), ARR(17, 16)),
    REG("MSIX-table[]:control", 0x200C, 4, RW, AT(3), ARR(17, 16)),
    REG("MSIX-PBA", 0x3000, 8, RW, AT(3)),
    REG("rom-image[]", 0x0, 4, RD, AT(8), ARR(512, 4)),
    REG("CONFIG_ADDRESS", 0x0, 4, RW),
    REG("CONFIG_DATA", 0x4, 4, RW),
    REG("CONFIG_DATA[dev]:ID", 0x4, 4, RD, ARR(6, 0), WIN(0, 0x0, 4, 0x80000000),
        STEP(0x800), EVERY),
    REG("CONFIG_DATA[dev]:COMMAND", 0x4, 4, RW, ARR(6, 0), WIN(0, 0x0, 4, 0x80000004),
        STEP(0x800), EVERY),
    REG("CONFIG_DATA[dev]:BAR0", 0x4, 4, RW, ARR(6, 0), WIN(0, 0x0, 4, 0x80000010),
        STEP(0x800), EVERY),
    REG("ECAM:COMMAND[dev]", 0x4, 4, RW, AT(1), ARR(32, 0x8000)),
    REG("ECAM:ahci[]", 0x1000, 4, RW, AT(1), ARR(64, 4)),
    REG("ECAM:nvme-ext[]", 0x10100, 4, RW, AT(1), ARR(960, 4)),
};

/* Every header offset of a function at 4, 2 and 1 bytes. */
static void pcip_read_header(cx *c, unsigned ri, unsigned bus, unsigned dev, unsigned to)
{
    for (unsigned off = 0; off < to; off += 4) {
        uint64_t at;
        if (ri == 0) {
            wr(c, 0, 0, 4, pcip_addr(bus, dev, 0, off));
            at = 4;
        } else {
            at = (uint64_t)dev << 15 | off;
        }
        rd(c, ri, at, 4);
        rd(c, ri, at, 2);
        rd(c, ri, at + 2, 2);
        for (unsigned b = 0; b < 4; b++)
            rd(c, ri, at + b, 1);
    }
}

/* All ones then zero into every header dword (BAR sizing, COMMAND, STATUS), read back. */
static void pcip_write_header(cx *c, unsigned ri, unsigned bus, unsigned dev, unsigned from,
                              unsigned to)
{
    for (unsigned off = from; off < to; off += 4)
        for (unsigned k = 0; k < 2; k++) {
            uint64_t v = k ? 0 : 0xFFFFFFFF;
            if (ri == 0) {
                pcip_w(c, bus, dev, off, 4, v);
                rd(c, 0, 4, 4);
            } else {
                wr(c, ri, (uint64_t)dev << 15 | off, 4, v);
                rd(c, ri, (uint64_t)dev << 15 | off, 4);
            }
        }
}

static const unsigned pcip_devs[][2] = {
    { 0, 0 }, { 0, 1 }, { 0, 2 }, { 0, 3 }, { 0, 4 }, { 0, 5 }, { 0, 0x1F }, { 1, 0 }, { 1, 1 },
    { 2, 0 },
};

static void pcip_note(cx *c, const char *what, uam_pci_func *f, uint64_t arg)
{
    note_call(c, what, f->devfn, arg, 0);
}

static void pcip_phases(cx *c)
{
    pm *p = &c->a;
    uam_pci_func *ahci = p->h[1], *nvme = p->h[2], *leaf = p->h[3];
    const unsigned nd = sizeof(pcip_devs) / sizeof(pcip_devs[0]);

    phase(c, "cam");
    pcip_setup(c);
    for (unsigned i = 0; i < nd; i++)
        pcip_read_header(c, 0, pcip_devs[i][0], pcip_devs[i][1], 0x100);
    /* CONFIG_ADDRESS: narrower writes are not decoded; other accesses to it go through */
    wr(c, 0, 0, 2, 0x0004);
    wr(c, 0, 2, 1, 0x00);
    rd(c, 0, 0, 1);
    rd(c, 0, 1, 2);
    rd(c, 0, 0, 4);
    wr(c, 0, 0, 4, 0x00000800);               /* enable bit clear: no cycle */
    rd(c, 0, 4, 4);
    wr(c, 0, 4, 4, 0x12345678);
    for (unsigned i = 0; i < nd; i++)
        pcip_write_header(c, 0, pcip_devs[i][0], pcip_devs[i][1], 0x04, 0x40);
    pcip_setup(c);
    for (unsigned i = 1; i < 5; i++)          /* the capability lists */
        pcip_write_header(c, 0, 0, pcip_devs[i][1], 0x40, 0x100);
    pcip_write_header(c, 0, 0, 0x1F, 0x40, 0x100);
    pcip_write_header(c, 0, 1, 0, 0x40, 0x100);
    for (unsigned i = 0; i < nd; i++)
        pcip_read_header(c, 0, pcip_devs[i][0], pcip_devs[i][1], 0x100);
    pcip_setup(c);
    phase_end(c);

    phase(c, "ecam");
    for (unsigned i = 0; i < 7; i++)
        if (pcip_devs[i][0] == 0)
            pcip_read_header(c, 1, 0, pcip_devs[i][1], 0x100);
    rd(c, 1, 1u << 15 | 0x100, 4);
    rd(c, 1, 2u << 15 | 0xFFC, 4);
    rd(c, 1, 2u << 15 | 0xFFE, 4);            /* past the function's 4 KiB */
    wr(c, 1, 2u << 15 | 0xFFE, 4, 0xFFFFFFFF);
    rd(c, 1, 0x1FF000, 4);                    /* bus 1 lies outside a one-bus window */
    for (unsigned i = 1; i < 5; i++)
        pcip_write_header(c, 1, 0, pcip_devs[i][1], 0x04, 0x100);
    pcip_write_header(c, 1, 0, 0x1F, 0x04, 0x40);
    pcip_write_header(c, 1, 0, 5, 0x00, 0x10);
    pcip_setup(c);
    phase_end(c);

    phase(c, "bars");
    pcip_setup(c);
    for (unsigned ri = 2; ri <= 8; ri++) {
        rd(c, ri, 0, 4);
        rd(c, ri, 4, 4);
    }
    rd(c, 8, 0x5C, 8);                        /* the ROM image's end, then 0xFF */
    /* the ahci BAR moved and back */
    pcip_w(c, 0, 1, 0x24, 4, PCIP_MOVED);
    rd(c, 2, 0, 4);
    rd(c, 9, 0, 4);
    pcip_w(c, 0, 1, 0x24, 4, PCIP_AHCI);
    rd(c, 2, 0, 4);
    pcip_w(c, 0, 1, 0x04, 2, 0x0000);         /* memory decoding off, on */
    rd(c, 2, 0, 4);
    pcip_w(c, 0, 1, 0x04, 2, 0x0006);
    /* the nvme BAR as 64 bits; its MSI-X table and pending bits */
    rd(c, 3, 0, 8);
    for (unsigned k = 0; k < 4; k++) {
        rd(c, 3, 0x2000 + 4 * k, 4);
        wr(c, 3, 0x2010 + 4 * k, 4, 0xFFFFFFFF);
    }
    rd(c, 3, 0x2010, 8);
    rd(c, 3, 0x2018, 8);
    wr(c, 3, 0x2020, 8, UINT64_C(0xFEE0000012345678));
    rd(c, 3, 0x2020, 8);
    rd(c, 3, 0x3000, 8);
    wr(c, 3, 0x3000, 8, ~UINT64_C(0));
    rd(c, 3, 0x3000, 4);
    rd(c, 3, 0x2110, 4);                      /* past the table */
    /* an I/O BAR running past 64 KiB decodes nowhere */
    pcip_w(c, 0, 4, 0x20, 4, 0xFFF9);
    rd(c, 4, 0, 4);
    pcip_w(c, 0, 4, 0x20, 4, 0xC001);
    rd(c, 4, 0, 4);
    /* behind the bridge: its windows, its bus numbers, its decoding */
    pcip_w(c, 1, 0, 0x10, 4, (uint32_t)PCIP_MOVED);   /* outside the memory window */
    rd(c, 5, 0, 4);
    pcip_w(c, 1, 0, 0x10, 4, (uint32_t)PCIP_LEAF);
    pcip_w(c, 0, 0x1F, 0x1C, 2, 0xE0E0);      /* the I/O window elsewhere */
    rd(c, 6, 0, 4);
    pcip_w(c, 0, 0x1F, 0x1C, 2, 0xD0D0);
    pcip_w(c, 0, 0x1F, 0x2C, 4, 0);           /* prefetchable window below its base */
    rd(c, 7, 0, 4);
    pcip_w(c, 0, 0x1F, 0x2C, 4, 1);
    pcip_w(c, 1, 0, 0x30, 4, (uint32_t)PCIP_ROM);     /* ROM disabled */
    rd(c, 8, 0, 4);
    pcip_w(c, 1, 0, 0x30, 4, (uint32_t)PCIP_ROM | 1);
    pcip_w(c, 0, 0x1F, 0x04, 2, 0x0000);      /* the bridge forwards nothing */
    for (unsigned ri = 5; ri <= 8; ri++)
        rd(c, ri, 0, 4);
    pcip_w(c, 0, 0x1F, 0x04, 2, 0x0007);
    pcip_w(c, 0, 0x1F, 0x18, 4, 0x00000000);  /* no secondary bus: bus 1 unreachable */
    pcip_r(c, 1, 0, 0x00, 4);
    rd(c, 5, 0, 4);
    pcip_w(c, 0, 0x1F, 0x18, 4, 0x00020200);  /* secondary 2: the leaf answers nowhere */
    pcip_r(c, 1, 0, 0x00, 4);
    pcip_r(c, 2, 0, 0x00, 4);
    pcip_w(c, 0, 0x1F, 0x18, 4, 0x00010100);
    for (unsigned ri = 5; ri <= 8; ri++)
        rd(c, ri, 0, 4);
    phase_end(c);

    phase(c, "irq");
    pcip_setup(c);
    uam_pci_set_intx(ahci, 1);
    pcip_note(c, "uam_pci_set_intx", ahci, 1);
    pcip_r(c, 0, 1, 0x04, 4);
    pcip_w(c, 0, 1, 0x04, 2, 0x0406);         /* INTx disabled */
    pcip_w(c, 0, 1, 0x04, 2, 0x0006);
    uam_pci_set_intx(ahci, 0);
    pcip_note(c, "uam_pci_set_intx", ahci, 0);
    uam_pci_set_intx(leaf, 1);                /* swizzled through the bridge */
    pcip_note(c, "uam_pci_set_intx", leaf, 1);
    uam_pci_set_intx(nvme, 1);
    pcip_note(c, "uam_pci_set_intx", nvme, 1);
    uam_pci_set_intx(leaf, 0);
    pcip_note(c, "uam_pci_set_intx", leaf, 0);
    uam_pci_set_intx(nvme, 0);
    pcip_note(c, "uam_pci_set_intx", nvme, 0);
    /* MSI, 64-bit with a per-vector mask: pending while masked, sent when unmasked */
    unsigned mc = nvme->msi_cap;
    pcip_w(c, 0, 2, mc + 4, 4, 0xFEE00000);
    pcip_w(c, 0, 2, mc + 8, 4, 0);
    pcip_w(c, 0, 2, mc + 0x0C, 2, 0x0041);
    pcip_w(c, 0, 2, mc + 0x10, 4, 1);
    pcip_w(c, 0, 2, mc + 2, 2, 0x0001);
    uam_pci_set_intx(nvme, 1);                /* MSI on: no INTx */
    pcip_note(c, "uam_pci_set_intx", nvme, 1);
    uam_pci_set_intx(nvme, 0);
    pcip_note(c, "uam_pci_set_intx", nvme, 0);
    uam_pci_msi_notify(nvme, 0);
    pcip_note(c, "uam_pci_msi_notify", nvme, 0);
    pcip_r(c, 0, 2, mc + 0x14, 4);
    pcip_w(c, 0, 2, mc + 0x10, 4, 0);
    uam_pci_msi_notify(nvme, 0);
    pcip_note(c, "uam_pci_msi_notify", nvme, 0);
    uam_pci_msi_notify(nvme, 5);              /* beyond the vectors enabled */
    pcip_note(c, "uam_pci_msi_notify", nvme, 5);
    pcip_w(c, 0, 2, 0x04, 2, 0x0002);         /* no bus mastering: nothing is sent */
    uam_pci_msi_notify(nvme, 0);
    pcip_note(c, "uam_pci_msi_notify", nvme, 0);
    pcip_w(c, 0, 2, 0x04, 2, 0x0006);
    pcip_w(c, 0, 2, mc + 2, 2, 0x0000);
    /* MSI, 32-bit with four vectors behind the bridge */
    mc = leaf->msi_cap;
    pcip_w(c, 1, 0, mc + 4, 4, 0xFEE02000);
    pcip_w(c, 1, 0, mc + 8, 2, 0x0050);
    pcip_w(c, 1, 0, mc + 0x0C, 4, 0x2);
    pcip_w(c, 1, 0, mc + 2, 2, 0x0021);       /* four vectors enabled */
    for (unsigned v = 0; v < 3; v++) {
        uam_pci_msi_notify(leaf, v);
        pcip_note(c, "uam_pci_msi_notify", leaf, v);
    }
    pcip_r(c, 1, 0, mc + 0x10, 4);
    pcip_w(c, 1, 0, mc + 0x0C, 4, 0);
    pcip_w(c, 1, 0, mc + 2, 2, 0x0000);
    /* MSI without a mask (ahci) */
    mc = ahci->msi_cap;
    pcip_w(c, 0, 1, mc + 4, 4, 0xFEE03000);
    pcip_w(c, 0, 1, mc + 0x0C, 2, 0x0061);
    pcip_w(c, 0, 1, mc + 2, 2, 0x0001);
    uam_pci_msi_notify(ahci, 0);
    pcip_note(c, "uam_pci_msi_notify", ahci, 0);
    pcip_w(c, 0, 1, mc + 2, 2, 0x0000);
    uam_pci_msi_notify(ahci, 0);              /* MSI off: nothing */
    pcip_note(c, "uam_pci_msi_notify", ahci, 0);
    /* MSI-X: entry 0 open, entry 1 masked, the function mask */
    unsigned xc = nvme->msix_cap;
    wr(c, 3, 0x2000, 4, 0xFEE01000);
    wr(c, 3, 0x2004, 4, 0);
    wr(c, 3, 0x2008, 4, 0x42);
    wr(c, 3, 0x200C, 4, 0);
    wr(c, 3, 0x2010, 8, 0xFEE01004);
    wr(c, 3, 0x2018, 4, 0x43);
    wr(c, 3, 0x201C, 4, 1);
    pcip_w(c, 0, 2, xc + 2, 2, 0x8000);
    for (unsigned v = 0; v < 3; v++) {
        uam_pci_msi_notify(nvme, v);
        pcip_note(c, "uam_pci_msi_notify", nvme, v);
    }
    uam_pci_msi_notify(nvme, 99);             /* no such entry */
    pcip_note(c, "uam_pci_msi_notify", nvme, 99);
    rd(c, 3, 0x3000, 8);
    wr(c, 3, 0x201C, 4, 0);                   /* unmasked: the pending one is sent */
    rd(c, 3, 0x3000, 8);
    pcip_w(c, 0, 2, xc + 2, 2, 0xC000);       /* the function mask */
    uam_pci_msi_notify(nvme, 0);
    pcip_note(c, "uam_pci_msi_notify", nvme, 0);
    rd(c, 3, 0x3000, 8);
    pcip_w(c, 0, 2, xc + 2, 2, 0x8000);
    rd(c, 3, 0x3000, 8);
    pcip_w(c, 0, 2, xc + 2, 2, 0x0000);
    uam_pci_msi_notify(nvme, 1);              /* neither MSI nor MSI-X: nothing */
    pcip_note(c, "uam_pci_msi_notify", nvme, 1);
    /* DMA as the function, mastering and not (system memory has no RAM here) */
    uint8_t b[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    for (unsigned k = 0; k < 2; k++) {
        pcip_w(c, 1, 0, 0x04, 2, k ? 0x0003 : 0x0007);
        uam_status st = uam_pci_dma_write(leaf, PCIP_LEAF, b, 4);
        note_call(c, "uam_pci_dma_write", leaf->devfn, k, (uint64_t)(int64_t)st);
        st = uam_pci_dma_read(leaf, PCIP_LEAF, b, 8);
        note_call(c, "uam_pci_dma_read", leaf->devfn, b[0] | (uint64_t)b[7] << 8,
                  (uint64_t)(int64_t)st);
    }
    pcip_w(c, 1, 0, 0x04, 2, 0x0007);
    uam_pci_bus *pb = p->h[0];
    note_call(c, "uam_pci_bus_of", uam_pci_bus_of(uam_pci_bus_device(pb)) == pb,
              uam_pci_bus_of(uam_pci_ecam(pb)) == NULL, 0);
    phase_end(c);
}

/* ---- i8259: the cascaded pair and its ELCR ------------------------------------------- */

static void d8259_build(pm *p)
{
    uam_device *d = uam_i8259_create(p->m, "pic");
    p->view[p->nview++] = uam_i8259_slave(d);
    p->view[p->nview++] = uam_i8259_elcr(d);
    map(p, d, BASE(0), 2, 0, "pic-master");
    map(p, uam_i8259_slave(d), BASE(1), 2, 0, "pic-slave");
    map(p, uam_i8259_elcr(d), BASE(2), 2, 0, "pic-elcr");
}

static const reg d8259_regs[] = {
    REG("M:ICW1/OCW2/OCW3/IRR/ISR", 0, 1, RW), REG("M:ICW2-4/IMR", 1, 1, RW),
    REG("S:ICW1/OCW2/OCW3/IRR/ISR", 0, 1, RW, AT(1)), REG("S:ICW2-4/IMR", 1, 1, RW, AT(1)),
    REG("ELCR1", 0, 1, RW, AT(2)), REG("ELCR2", 1, 1, RW, AT(2)),
};

/* Both chips in the PC's cascade: vectors 0x20 and 0x28, ICW4 with `icw4`. */
static void d8259_init(cx *c, uint8_t icw1, uint8_t icw4)
{
    wr(c, 0, 0, 1, icw1);
    wr(c, 0, 1, 1, 0x20);
    wr(c, 0, 1, 1, 0x04);
    if (icw1 & 1)
        wr(c, 0, 1, 1, icw4);
    wr(c, 1, 0, 1, icw1);
    wr(c, 1, 1, 1, 0x28);
    wr(c, 1, 1, 1, 0x02);
    if (icw1 & 1)
        wr(c, 1, 1, 1, icw4);
}

/* IRR and ISR of chip r (OCW3 read register selects), and its IMR. */
static void d8259_regs_read(cx *c, unsigned r)
{
    wr(c, r, 0, 1, 0x0A);
    rd(c, r, 0, 1);
    wr(c, r, 0, 1, 0x0B);
    rd(c, r, 0, 1);
    wr(c, r, 0, 1, 0x08);              /* OCW3 without RR: the selection stays */
    rd(c, r, 0, 1);
    rd(c, r, 1, 1);
}

static void d8259_phases(cx *c)
{
    phase(c, "init");
    d8259_init(c, 0x11, 0x01);
    wr(c, 0, 1, 1, 0x00);
    wr(c, 1, 1, 1, 0x00);
    rd(c, 0, 1, 1);
    rd(c, 1, 1, 1);
    d8259_regs_read(c, 0);
    d8259_regs_read(c, 1);
    phase_end(c);

    phase(c, "irq");
    drive(c, "pic", "in0", 1);
    d8259_regs_read(c, 0);
    call_ack(c, "pic:inta", 0);
    drive(c, "pic", "in3", 1);         /* below the level in service: held back */
    d8259_regs_read(c, 0);
    call_ack(c, "pic:inta", 0);
    wr(c, 0, 0, 1, 0x20);              /* non-specific EOI */
    call_ack(c, "pic:inta", 0);
    wr(c, 0, 0, 1, 0x63);              /* specific EOI, level 3 */
    drive(c, "pic", "in0", 0);
    drive(c, "pic", "in3", 0);
    drive(c, "pic", "in9", 1);         /* through the cascade */
    d8259_regs_read(c, 1);
    call_ack(c, "pic:inta", 0);
    d8259_regs_read(c, 1);
    wr(c, 1, 0, 1, 0x61);
    wr(c, 0, 0, 1, 0x62);
    drive(c, "pic", "in9", 0);
    drive(c, "pic", "in10", 1);        /* the slave asks, then drops before the cycle */
    drive(c, "pic", "in10", 0);
    call_ack(c, "pic:inta", 0);        /* the slave's spurious vector */
    wr(c, 0, 0, 1, 0x20);
    call_ack(c, "pic:inta", 0);        /* nothing pending: the master's spurious vector */
    wr(c, 0, 1, 1, 0xFF);              /* IMR masks */
    drive(c, "pic", "in1", 1);
    d8259_regs_read(c, 0);
    wr(c, 0, 1, 1, 0x00);
    call_ack(c, "pic:inta", 0);
    wr(c, 0, 0, 1, 0xA0);              /* rotate on non-specific EOI */
    drive(c, "pic", "in1", 0);
    drive(c, "pic", "in4", 1);
    call_ack(c, "pic:inta", 0);
    wr(c, 0, 0, 1, 0xE4);              /* rotate on specific EOI */
    wr(c, 0, 0, 1, 0xC5);              /* set priority */
    wr(c, 0, 0, 1, 0x40);              /* rotate in auto-EOI: no effect here */
    wr(c, 0, 0, 1, 0x00);
    wr(c, 0, 0, 1, 0xA0);              /* rotate with nothing in service */
    drive(c, "pic", "in4", 0);
    d8259_regs_read(c, 0);
    /* level-triggered by ICW1.LTIM, auto-EOI */
    d8259_init(c, 0x19, 0x03);
    drive(c, "pic", "in5", 1);
    call_ack(c, "pic:inta", 0);
    d8259_regs_read(c, 0);
    drive(c, "pic", "in5", 0);
    d8259_regs_read(c, 0);
    /* single mode, with and without ICW4; a cascade without ICW4 */
    wr(c, 0, 0, 1, 0x13);
    wr(c, 0, 1, 1, 0x40);
    wr(c, 0, 1, 1, 0x01);
    drive(c, "pic", "in10", 1);        /* master input 2 in single mode is no cascade */
    call_ack(c, "pic:inta", 0);
    drive(c, "pic", "in10", 0);
    wr(c, 0, 0, 1, 0x20);
    wr(c, 0, 0, 1, 0x12);
    wr(c, 0, 1, 1, 0x48);
    wr(c, 0, 1, 1, 0x55);              /* operational already: IMR */
    wr(c, 0, 0, 1, 0x10);
    wr(c, 0, 1, 1, 0x20);
    wr(c, 0, 1, 1, 0x04);
    wr(c, 0, 1, 1, 0x00);
    d8259_regs_read(c, 0);
    phase_end(c);

    phase(c, "elcr");
    d8259_init(c, 0x11, 0x01);
    wr(c, 2, 0, 1, 0xFF);
    wr(c, 2, 1, 1, 0xFF);
    rd(c, 2, 0, 1);
    rd(c, 2, 1, 1);
    drive(c, "pic", "in5", 1);         /* level-triggered by the ELCR */
    call_ack(c, "pic:inta", 0);
    wr(c, 0, 0, 1, 0x20);
    d8259_regs_read(c, 0);
    drive(c, "pic", "in5", 0);
    d8259_regs_read(c, 0);
    drive(c, "pic", "in11", 1);
    call_ack(c, "pic:inta", 0);
    wr(c, 1, 0, 1, 0x20);
    wr(c, 0, 0, 1, 0x20);
    d8259_regs_read(c, 1);
    drive(c, "pic", "in11", 0);
    wr(c, 2, 0, 1, 0x00);
    wr(c, 2, 1, 1, 0x00);
    phase_end(c);
}

/* ---- i8254: the PIT and port 61h ---------------------------------------------------- */

static void d8254_build(pm *p)
{
    uam_device *d = uam_i8254_create(p->m, "pit");
    p->view[p->nview++] = uam_i8254_port61(d);
    map(p, d, BASE(0), 4, 0, "pit");
    map(p, uam_i8254_port61(d), BASE(1), 1, 0, "port61");
}

static const reg d8254_regs[] = {
    REG("COUNTER0", 0, 1, RW), REG("COUNTER1", 1, 1, RW), REG("COUNTER2", 2, 1, RW),
    REG("CONTROL", 3, 1, WR), REG("PORT61", 0, 1, RW, AT(1)),
};

/* Counter `n` in a mode by a control word, loaded with `count` as rw 3 (LSB, MSB). */
static void d8254_load(cx *c, unsigned n, uint8_t ctl, unsigned count)
{
    wr(c, 0, 3, 1, ctl);
    unsigned rw = (ctl >> 4) & 3;
    if (rw == 1 || rw == 3)
        wr(c, 0, n, 1, count & 0xFF);
    if (rw == 2 || rw == 3)
        wr(c, 0, n, 1, (count >> 8) & 0xFF);
}

static void d8254_count(cx *c, unsigned n)
{
    rd(c, 0, n, 1);
    rd(c, 0, n, 1);
}

static void d8254_phases(cx *c)
{
    phase(c, "modes");
    static const uint8_t modes[] = { 0x30, 0x34, 0x36, 0x32, 0x38, 0x3A, 0x3C, 0x3E };
    for (unsigned k = 0; k < sizeof(modes); k++) {
        d8254_load(c, 0, modes[k], k == 2 ? 1 : 3000);
        d8254_count(c, 0);
        adv(c, 1500);
        d8254_count(c, 0);
        adv(c, 400000);
        d8254_count(c, 0);
    }
    wr(c, 0, 3, 1, 0x34);              /* a control word: not loaded */
    d8254_count(c, 0);
    adv(c, 100);
    d8254_load(c, 0, 0x14, 0x40);      /* LSB only */
    rd(c, 0, 0, 1);
    adv(c, 500);
    d8254_load(c, 0, 0x24, 0x0200);    /* MSB only */
    rd(c, 0, 0, 1);
    d8254_load(c, 0, 0x30, 0);         /* 0 counts 65536 */
    d8254_count(c, 0);
    d8254_load(c, 1, 0x75, 0x1234);    /* counter 1, BCD bit */
    d8254_count(c, 1);
    d8254_load(c, 0, 0x36, 0x2000);
    phase_end(c);

    phase(c, "latch");
    d8254_load(c, 0, 0x34, 5000);
    adv(c, 700);
    wr(c, 0, 3, 1, 0x00);              /* latch counter 0 */
    adv(c, 300);
    wr(c, 0, 3, 1, 0x00);              /* latched already: ignored */
    d8254_count(c, 0);
    d8254_count(c, 0);
    wr(c, 0, 3, 1, 0xC2);              /* read-back: count and status of counter 0 */
    rd(c, 0, 0, 1);
    d8254_count(c, 0);
    wr(c, 0, 3, 1, 0xDE);              /* read-back: status of every counter */
    wr(c, 0, 3, 1, 0xDE);
    rd(c, 0, 0, 1);
    rd(c, 0, 1, 1);
    rd(c, 0, 2, 1);
    wr(c, 0, 3, 1, 0xEE);              /* read-back: counts only */
    wr(c, 0, 3, 1, 0xEE);
    d8254_count(c, 0);
    d8254_count(c, 1);
    d8254_count(c, 2);
    d8254_load(c, 1, 0x54, 0x99);      /* LSB only, latched */
    wr(c, 0, 3, 1, 0x40);
    rd(c, 0, 1, 1);
    d8254_load(c, 1, 0x64, 0x9900);    /* MSB only, latched */
    wr(c, 0, 3, 1, 0x40);
    rd(c, 0, 1, 1);
    d8254_load(c, 1, 0x74, 0x100);
    wr(c, 0, 3, 1, 0x40);
    rd(c, 0, 1, 1);                    /* half of a latch: the second byte still latched */
    rd(c, 0, 1, 1);
    phase_end(c);

    phase(c, "gate");
    wr(c, 1, 0, 1, 0x00);              /* gate low */
    d8254_load(c, 2, 0xB6, 0x0100);    /* mode 3, waiting for the gate */
    rd(c, 1, 0, 1);
    adv(c, 200);
    wr(c, 1, 0, 1, 0x03);              /* gate high, speaker */
    for (unsigned k = 0; k < 4; k++) {
        adv(c, 7);
        rd(c, 1, 0, 1);
    }
    wr(c, 1, 0, 1, 0x00);              /* stop a mode 3 count */
    rd(c, 1, 0, 1);
    d8254_load(c, 2, 0xB0, 0x0800);    /* mode 0, gate low: not counting */
    wr(c, 1, 0, 1, 0x01);
    adv(c, 100);
    wr(c, 1, 0, 1, 0x00);              /* freezes */
    d8254_count(c, 2);
    adv(c, 100);
    d8254_count(c, 2);
    wr(c, 1, 0, 1, 0x01);              /* resumes */
    adv(c, 100);
    d8254_count(c, 2);
    d8254_load(c, 2, 0xB2, 0x0400);    /* mode 1: a gate edge triggers */
    rd(c, 1, 0, 1);
    wr(c, 1, 0, 1, 0x00);
    wr(c, 1, 0, 1, 0x01);
    adv(c, 100);
    rd(c, 1, 0, 1);
    d8254_count(c, 2);
    wr(c, 1, 0, 1, 0x01);              /* no edge */
    d8254_load(c, 2, 0xBA, 0x0040);    /* mode 5 */
    wr(c, 1, 0, 1, 0x00);
    wr(c, 1, 0, 1, 0x01);
    adv(c, 50);
    rd(c, 1, 0, 1);
    wr(c, 1, 0, 1, 0x00);
    wr(c, 0, 3, 1, 0xB4);              /* mode 2 not loaded, gate edge: nothing to start */
    wr(c, 1, 0, 1, 0x01);
    rd(c, 1, 0, 1);
    phase_end(c);
}

/* ---- i8042: the keyboard controller ------------------------------------------------- */

static void d8042_build(pm *p)
{
    uam_device *d = uam_i8042_create(p->m, "kbc");
    p->view[p->nview++] = uam_i8042_cmd(d);
    p->h[0] = d;
    map(p, d, BASE(0), 1, 0, "kbc-data");
    map(p, uam_i8042_cmd(d), BASE(1), 1, 0, "kbc-cmd");
}

static const reg d8042_regs[] = {
    REG("DATA", 0, 1, RW), REG("STATUS/COMMAND", 0, 1, RW, AT(1)),
};

/* Read status and data while the output buffer is full (at most `max` bytes). */
static void d8042_drain(cx *c, unsigned max)
{
    for (unsigned i = 0; i < max && (rd(c, 1, 0, 1) & 1); i++)
        rd(c, 0, 0, 1);
}

static void d8042_cmd(cx *c, uint8_t cmd) { wr(c, 1, 0, 1, cmd); }
static void d8042_data(cx *c, uint8_t b) { wr(c, 0, 0, 1, b); }

static void d8042_key(cx *c, const uint8_t *codes, size_t n)
{
    uam_i8042_key(c->a.h[0], codes, n);
    note_call(c, "uam_i8042_key", fnv_of(codes, n), n, 0);
}

static void d8042_phases(cx *c)
{
    phase(c, "self-test");
    d8042_drain(c, 70);
    static const uint8_t cmds[] = { 0xAA, 0xAB, 0xA9, 0xC0, 0xA7, 0xA8, 0xAD, 0xAE, 0x00 };
    for (unsigned k = 0; k < sizeof(cmds); k++) {
        d8042_cmd(c, cmds[k]);
        d8042_drain(c, 4);
    }
    phase_end(c);

    phase(c, "config");
    d8042_cmd(c, 0x20);
    d8042_drain(c, 4);
    d8042_cmd(c, 0x60);
    d8042_data(c, 0x67);               /* both interrupts, translation */
    d8042_cmd(c, 0x20);
    d8042_drain(c, 4);
    phase_end(c);

    phase(c, "output-port");
    d8042_cmd(c, 0xD0);
    d8042_drain(c, 4);
    d8042_cmd(c, 0xD1);
    d8042_data(c, 0x01);               /* A20 off */
    d8042_cmd(c, 0xD1);
    d8042_data(c, 0x02);               /* A20 on, bit 0 low: the reset pulse */
    d8042_cmd(c, 0xD0);
    d8042_drain(c, 4);
    d8042_cmd(c, 0xDD);
    d8042_cmd(c, 0xDF);
    d8042_cmd(c, 0xFE);                /* pulse: reset */
    d8042_cmd(c, 0xFF);                /* pulse nothing */
    d8042_cmd(c, 0xE0);
    phase_end(c);

    phase(c, "keyboard");
    static const uint8_t kb[] = { 0xFF, 0xF4, 0xF5, 0xF2, 0xEE, 0xE6, 0xF6, 0xED, 0x07, 0xF3,
                                  0x20, 0xF0, 0x00, 0xF0, 0x03, 0xF0, 0x00, 0xF0, 0x09, 0xF4 };
    for (unsigned k = 0; k < sizeof(kb); k++) {
        d8042_data(c, kb[k]);
        d8042_drain(c, 8);
    }
    static const uint8_t keys[] = { 0x1C, 0xF0, 0x1C, 0xE0, 0x75, 0xE0, 0xF0, 0x75, 0x83,
                                    0x84, 0xE1, 0x14, 0x77, 0x90 };
    d8042_key(c, keys, sizeof(keys));
    d8042_drain(c, 20);
    size_t typed = uam_i8042_type(c->a.h[0], "aB\n~\x01", 5);
    note_call(c, "uam_i8042_type", 5, 0, typed);
    d8042_drain(c, 40);
    d8042_cmd(c, 0x60);
    d8042_data(c, 0x01);               /* no translation */
    d8042_key(c, keys, 4);
    d8042_drain(c, 8);
    d8042_cmd(c, 0xAD);                /* keyboard off: keys are not taken */
    d8042_key(c, keys, 2);
    d8042_cmd(c, 0xAE);
    d8042_data(c, 0xF5);
    d8042_drain(c, 4);
    d8042_key(c, keys, 2);             /* scanning off */
    d8042_data(c, 0xF4);
    d8042_cmd(c, 0xD2);                /* as if from the keyboard */
    d8042_data(c, 0x5A);
    d8042_drain(c, 4);
    phase_end(c);

    phase(c, "aux");
    d8042_cmd(c, 0x60);
    d8042_data(c, 0x47);
    static const uint8_t aux[] = { 0xF3, 0x64, 0xE8, 0x02, 0xF2, 0xF4, 0xE9, 0xF5, 0xE9, 0xE6,
                                   0xFF };
    for (unsigned k = 0; k < sizeof(aux); k++) {
        d8042_cmd(c, 0xD4);
        d8042_data(c, aux[k]);
        d8042_drain(c, 8);
    }
    d8042_cmd(c, 0xD3);                /* as if from the mouse */
    d8042_data(c, 0x08);
    d8042_drain(c, 4);
    phase_end(c);

    phase(c, "overrun");
    for (unsigned k = 0; k < 70; k++) {
        d8042_cmd(c, 0xD2);
        d8042_data(c, (uint8_t)(0x10 + k));
    }
    d8042_drain(c, 80);
    rd(c, 0, 0, 1);                    /* empty: the last byte again */
    phase_end(c);
}

/* ---- fdc: the floppy controller, with an 8237 for its DMA ---------------------------- */

static void dfdc_build(pm *p)
{
    uam_device *f = uam_fdc_create(p->m, "fdc");
    uam_device *dma = uam_i8237_create(p->m, "dma", uam_machine_space(p->m));
    p->view[p->nview++] = uam_fdc_dir(f);
    p->view[p->nview++] = uam_i8237_page(dma);
    if (!f || !dma ||
        uam_port_join(uam_port_of(&f->brick, "dma"), uam_port_of(&dma->brick, "ch2")) != UAM_OK ||
        uam_fdc_insert(f, 0, test_disk(p, "floppy", 512, 2880), false) != UAM_OK)
        fail_exit("fdc", "partners");
    map(p, f, BASE(0), 6, 0, "fdc");
    map(p, uam_fdc_dir(f), BASE(1), 1, 0, "fdc-dir");
    map(p, dma, BASE(2), 16, 0, "dma1");
    map(p, uam_i8237_page(dma), BASE(3), 15, 0, "dma-page");
    ram(p, 0, 0x10000);
}

static const reg dfdc_regs[] = {
    REG("SRA", 0, 1, RD), REG("SRB", 1, 1, RD), REG("DOR", 2, 1, RW), REG("TDR", 3, 1, RW),
    REG("MSR/DSR", 4, 1, RW), REG("FIFO", 5, 1, RW), REG("DIR/CCR", 0, 1, RW, AT(1)),
};

/* A command and its parameters through the FIFO, with MSR read before each byte. */
static void dfdc_cmd(cx *c, const uint8_t *b, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        rd(c, 0, 4, 1);
        wr(c, 0, 5, 1, b[i]);
    }
}

/* The result phase: MSR and FIFO while MSR shows DIO (at most 12 bytes). */
static void dfdc_results(cx *c)
{
    for (unsigned i = 0; i < 12 && (rd(c, 0, 4, 1) & 0x40); i++)
        rd(c, 0, 5, 1);
}

static void dfdc_do(cx *c, const uint8_t *b, unsigned n)
{
    dfdc_cmd(c, b, n);
    dfdc_results(c);
}

/* Channel 2 of the 8237: `mode`, memory at `addr`, `count` bytes. */
static void dfdc_dma(cx *c, uint8_t mode, uint16_t addr, uint16_t count)
{
    wr(c, 2, 0xC, 1, 0);               /* flip-flop */
    wr(c, 2, 0x4, 1, addr & 0xFF);
    wr(c, 2, 0x4, 1, addr >> 8);
    wr(c, 2, 0x5, 1, (count - 1) & 0xFF);
    wr(c, 2, 0x5, 1, (count - 1) >> 8);
    wr(c, 3, 0x0, 1, 0x00);            /* channel 2's page (port 81h) */
    wr(c, 2, 0xB, 1, mode);
    wr(c, 2, 0xA, 1, 0x02);            /* unmask channel 2 */
}

static void dfdc_sense(cx *c)
{
    static const uint8_t si[] = { 0x08 };
    dfdc_do(c, si, 1);
}

static void dfdc_phases(cx *c)
{
    pm *p = &c->a;
    phase(c, "dor-reset");
    wr(c, 0, 2, 1, 0x00);              /* held in reset */
    rd(c, 0, 4, 1);
    wr(c, 0, 2, 1, 0x1C);              /* released: the reset interrupt */
    for (unsigned k = 0; k < 5; k++)
        dfdc_sense(c);
    rd(c, 1, 0, 1);
    wr(c, 1, 0, 1, 0x02);              /* CCR */
    wr(c, 0, 4, 1, 0x80);              /* DSR software reset */
    dfdc_sense(c);
    wr(c, 0, 2, 1, 0x00);
    wr(c, 0, 2, 1, 0x0C);              /* drive 0 selected, DMA on */
    for (unsigned k = 0; k < 4; k++)
        dfdc_sense(c);
    phase_end(c);

    phase(c, "specify");
    static const uint8_t spec[] = { 0x03, 0xDF, 0x02 };
    dfdc_do(c, spec, 3);
    static const uint8_t misc[][4] = {
        { 0x10 }, { 0x13, 0x00, 0x57, 0x00 }, { 0x94 }, { 0x14 }, { 0x12, 0x03 }, { 0x0E },
        { 0x04, 0x00 }, { 0x04, 0x05 }, { 0x1F },
    };
    static const uint8_t mlen[] = { 1, 4, 1, 1, 2, 1, 2, 2, 1 };
    for (unsigned k = 0; k < sizeof(mlen); k++)
        dfdc_do(c, misc[k], mlen[k]);
    rd(c, 0, 5, 1);                    /* no result phase: 0xFF */
    phase_end(c);

    phase(c, "recalibrate");
    static const uint8_t recal[] = { 0x07, 0x00 };
    dfdc_do(c, recal, 2);
    rd(c, 1, 0, 1);
    static const uint8_t seek[] = { 0x0F, 0x04, 0x05 };
    dfdc_do(c, seek, 3);
    static const uint8_t recal1[] = { 0x07, 0x01 };   /* drive 1: no disk */
    dfdc_do(c, recal1, 2);
    static const uint8_t seek1[] = { 0x0F, 0x01, 0x02 };
    dfdc_do(c, seek1, 3);
    phase_end(c);

    phase(c, "sense-interrupt");
    dfdc_sense(c);
    dfdc_sense(c);
    dfdc_sense(c);                     /* nothing pending: invalid */
    phase_end(c);

    phase(c, "read-dma");
    static const uint8_t rid[] = { 0x4A, 0x00 };
    dfdc_do(c, rid, 2);
    static const uint8_t rid1[] = { 0x4A, 0x01 };
    dfdc_do(c, rid1, 2);
    dfdc_dma(c, 0x46, 0x1000, 512);    /* write transfer (to memory), terminal count */
    static const uint8_t rd1[] = { 0x46, 0x00, 0x00, 0x00, 0x01, 0x02, 0x12, 0x1B, 0xFF };
    dfdc_do(c, rd1, 9);
    rd(c, 2, 0x8, 1);                  /* the 8237's status: TC */
    dfdc_dma(c, 0x46, 0x2000, 0x4000); /* more than the track: end of cylinder */
    static const uint8_t rd2[] = { 0x46, 0x00, 0x01, 0x00, 0x11, 0x02, 0x12, 0x1B, 0xFF };
    dfdc_do(c, rd2, 9);
    dfdc_dma(c, 0x46, 0x2000, 0x8000); /* multi-track: head 0 runs on to head 1 */
    static const uint8_t rd3[] = { 0xC6, 0x00, 0x02, 0x00, 0x12, 0x02, 0x12, 0x1B, 0xFF };
    dfdc_do(c, rd3, 9);
    static const uint8_t rd4[] = { 0xC6, 0x04, 0x02, 0x01, 0x12, 0x02, 0x12, 0x1B, 0xFF };
    dfdc_do(c, rd4, 9);                /* multi-track ending on head 1 */
    static const uint8_t bad[][9] = {
        { 0x46, 0x00, 0x00, 0x00, 0x00, 0x02, 0x12, 0x1B, 0xFF },   /* sector 0 */
        { 0x46, 0x00, 0x00, 0x00, 0x01, 0x03, 0x12, 0x1B, 0xFF },   /* N 3 */
        { 0x46, 0x01, 0x00, 0x00, 0x01, 0x02, 0x12, 0x1B, 0xFF },   /* drive 1: no disk */
        { 0x46, 0x00, 0x50, 0x00, 0x01, 0x02, 0x12, 0x1B, 0xFF },   /* cylinder 80 */
    };
    for (unsigned k = 0; k < 4; k++)
        dfdc_do(c, bad[k], 9);
    wr(c, 2, 0xA, 1, 0x06);            /* channel 2 masked: nothing moves */
    dfdc_do(c, rd1, 9);
    static const uint8_t vfy[] = { 0x56, 0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0x1B, 0xFF };
    dfdc_dma(c, 0x42, 0x3000, 512);    /* verify */
    dfdc_do(c, vfy, 9);
    phase_end(c);

    phase(c, "write-dma");
    for (unsigned i = 0; i < 1024; i++)
        uam_space_write(uam_machine_space(p->m), 0x4000 + i, 1, 0, (uint8_t)(i * 5 + 3));
    dfdc_dma(c, 0x4A, 0x4000, 1024);   /* read transfer (from memory) */
    static const uint8_t wd[] = { 0x45, 0x00, 0x01, 0x00, 0x03, 0x02, 0x04, 0x1B, 0xFF };
    dfdc_do(c, wd, 9);
    dfdc_dma(c, 0x4A, 0x4000, 100);    /* too short: overrun */
    dfdc_do(c, wd, 9);
    static const uint8_t wd1[] = { 0x45, 0x01, 0x01, 0x00, 0x03, 0x02, 0x04, 0x1B, 0xFF };
    dfdc_do(c, wd1, 9);                /* drive 1: no disk */
    static const uint8_t fmt_id[] = { 0x03, 0x01, 0x01, 0x02, 0x03, 0x01, 0x02, 0x02,
                                      0x03, 0x01, 0x30, 0x02 };   /* the last: no such sector */
    for (unsigned i = 0; i < sizeof(fmt_id); i++)
        uam_space_write(uam_machine_space(p->m), 0x5000 + i, 1, 0, fmt_id[i]);
    static const uint8_t seek3[] = { 0x0F, 0x04, 0x03 };
    dfdc_do(c, seek3, 3);
    dfdc_dma(c, 0x4A, 0x5000, 12);
    static const uint8_t fmt[] = { 0x4D, 0x04, 0x02, 0x04, 0x1B, 0xE5 };
    dfdc_do(c, fmt, 6);                /* the third id ends the transfer, the fourth fails */
    static const uint8_t fmt1[] = { 0x4D, 0x01, 0x02, 0x01, 0x1B, 0xE5 };
    dfdc_do(c, fmt1, 6);
    phase_end(c);

    phase(c, "pio");
    static const uint8_t nd[] = { 0x03, 0xDF, 0x03 };   /* non-DMA */
    dfdc_do(c, nd, 3);
    static const uint8_t prd[] = { 0x46, 0x00, 0x00, 0x00, 0x02, 0x02, 0x03, 0x1B, 0xFF };
    dfdc_cmd(c, prd, 9);
    for (unsigned i = 0; i < 1024 + 2; i++) {
        if (i % 128 == 0)
            rd(c, 0, 4, 1);
        rd(c, 0, 5, 1);
    }
    dfdc_results(c);
    static const uint8_t pwr[] = { 0x45, 0x00, 0x00, 0x00, 0x05, 0x02, 0x06, 0x1B, 0xFF };
    dfdc_cmd(c, pwr, 9);
    for (unsigned i = 0; i < 1024 + 2; i++) {
        if (i % 128 == 0)
            rd(c, 0, 4, 1);
        wr(c, 0, 5, 1, (uint8_t)(i * 7));
    }
    dfdc_results(c);
    static const uint8_t prd0[] = { 0x46, 0x00, 0x00, 0x00, 0x13, 0x02, 0x13, 0x1B, 0xFF };
    dfdc_do(c, prd0, 9);               /* past the track: no data */
    static const uint8_t prd1[] = { 0x46, 0x00, 0x00, 0x00, 0x12, 0x02, 0x12, 0x1B, 0xFF };
    dfdc_cmd(c, prd1, 9);              /* the last sector of the track: then the cylinder */
    for (unsigned i = 0; i < 512; i++)
        rd(c, 0, 5, 1);
    dfdc_results(c);
    dfdc_cmd(c, prd1, 9);              /* a reset in the middle of a sector */
    rd(c, 0, 5, 1);
    rd(c, 0, 4, 1);
    wr(c, 0, 4, 1, 0x80);
    for (unsigned k = 0; k < 4; k++)
        dfdc_sense(c);
    static const uint8_t dmaon[] = { 0x03, 0xDF, 0x02 };
    dfdc_do(c, dmaon, 3);
    phase_end(c);
}

/* ---- lapic: one local APIC on an APIC bus, its window and MSR views ------------------- */

static void dlapic_build(pm *p)
{
    uam_device *a = uam_lapic_create(p->m, "lapic", 1000000000u, 0);
    uam_apic_bus *bus = uam_apic_bus_create(p->m, "apic-bus");
    if (!a || !bus || uam_apic_bus_add(bus, a) != UAM_OK)
        fail_exit("lapic", "bus");
    uam_device *win = uam_lapic_window_create(p->m, "lapic-window", &a, 1);
    p->h[0] = a;
    p->view[p->nview++] = uam_lapic_x2apic_msrs(a);
    p->view[p->nview++] = uam_lapic_tsc_deadline_msr(a);
    map(p, a, BASE(0), UAM_LAPIC_SIZE, 0, "lapic");
    map(p, win, BASE(1), UAM_LAPIC_SIZE, 0, "lapic-window");
    map(p, uam_lapic_x2apic_msrs(a), BASE(2), 8 * UAM_LAPIC_X2APIC_MSRS, 0, "x2apic-msrs");
    map(p, uam_lapic_tsc_deadline_msr(a), BASE(3), 8, 0, "tsc-deadline");
}

#define DLAPIC_X(n, r) REG("X2:" n, 8 * (r), 8, RW, AT(2))

static const reg dlapic_regs[] = {
    REG("ID", 0x20, 4, RW), REG("VER", 0x30, 4, RD), REG("TPR", 0x80, 4, RW),
    REG("APR", 0x90, 4, RD), REG("PPR", 0xA0, 4, RD), REG("EOI", 0xB0, 4, WR),
    REG("RRD", 0xC0, 4, RD), REG("LDR", 0xD0, 4, RW), REG("DFR", 0xE0, 4, RW),
    REG("SVR", 0xF0, 4, RW), REG("ISR[]", 0x100, 4, RD, ARR(8, 0x10)),
    REG("TMR[]", 0x180, 4, RD, ARR(8, 0x10)), REG("IRR[]", 0x200, 4, RD, ARR(8, 0x10)),
    REG("ESR", 0x280, 4, RW), REG("LVT_CMCI", 0x2F0, 4, RW), REG("ICR_LO", 0x300, 4, RW),
    REG("ICR_HI", 0x310, 4, RW), REG("LVT_TIMER", 0x320, 4, RW), REG("LVT_THERM", 0x330, 4, RW),
    REG("LVT_PERF", 0x340, 4, RW), REG("LVT_LINT0", 0x350, 4, RW),
    REG("LVT_LINT1", 0x360, 4, RW), REG("LVT_ERR", 0x370, 4, RW),
    REG("TIMER_INIT", 0x380, 4, RW), REG("TIMER_CUR", 0x390, 4, RD),
    REG("TIMER_DIV", 0x3E0, 4, RW), REG("SELF_IPI", 0x3F0, 4, WR),
    REG("W:ID", 0x20, 4, RW, AT(1)), REG("W:TPR", 0x80, 4, RW, AT(1)),
    REG("W:SVR", 0xF0, 4, RW, AT(1)), REG("W:TIMER_CUR", 0x390, 4, RD, AT(1)),
    DLAPIC_X("ID", 0x02), DLAPIC_X("VER", 0x03), DLAPIC_X("TPR", 0x08), DLAPIC_X("PPR", 0x0A),
    DLAPIC_X("EOI", 0x0B), DLAPIC_X("LDR", 0x0D), DLAPIC_X("SVR", 0x0F),
    REG("X2:ISR[]", 8 * 0x10, 8, RD, AT(2), ARR(8, 8)),
    REG("X2:TMR[]", 8 * 0x18, 8, RD, AT(2), ARR(8, 8)),
    REG("X2:IRR[]", 8 * 0x20, 8, RD, AT(2), ARR(8, 8)), DLAPIC_X("ESR", 0x28),
    DLAPIC_X("LVT_CMCI", 0x2F), DLAPIC_X("ICR", 0x30), DLAPIC_X("LVT_TIMER", 0x32),
    DLAPIC_X("LVT_THERM", 0x33), DLAPIC_X("LVT_PERF", 0x34), DLAPIC_X("LVT_LINT0", 0x35),
    DLAPIC_X("LVT_LINT1", 0x36), DLAPIC_X("LVT_ERR", 0x37), DLAPIC_X("TIMER_INIT", 0x38),
    DLAPIC_X("TIMER_CUR", 0x39), DLAPIC_X("TIMER_DIV", 0x3E), DLAPIC_X("SELF_IPI", 0x3F),
    REG("TSC_DEADLINE", 0, 8, RW, AT(3)),
};

static void dlapic_w(cx *c, unsigned r, uint32_t v) { wr(c, 0, 16 * r, 4, v); }
static uint64_t dlapic_r(cx *c, unsigned r) { return rd(c, 0, 16 * r, 4); }

static void dlapic_x2w(cx *c, unsigned r, uint64_t v) { wr(c, 2, 8 * r, 8, v); }
static uint64_t dlapic_x2r(cx *c, unsigned r) { return rd(c, 2, 8 * r, 8); }

static void dlapic_irr(cx *c)
{
    for (unsigned i = 0; i < 8; i++)
        dlapic_r(c, 0x20 + i);
    dlapic_r(c, 0x0A);
}

static void dlapic_set_x2apic(cx *c, bool on)
{
    uam_lapic_set_x2apic(c->a.h[0], on);
    note_call(c, "uam_lapic_set_x2apic", on, 0, 0);
}

static void dlapic_set_enabled(cx *c, bool on)
{
    uam_lapic_set_enabled(c->a.h[0], on);
    note_call(c, "uam_lapic_set_enabled", on, 0, 0);
}

/* Take the highest vector pending and end it. */
static void dlapic_take(cx *c)
{
    call_ack(c, "lapic:inta", 0);
    dlapic_irr(c);
    dlapic_w(c, 0x0B, 0);
}

static void dlapic_phases(cx *c)
{
    phase(c, "timer");
    dlapic_w(c, 0x0F, 0x1FF);          /* software enabled */
    dlapic_w(c, 0x3E, 0xB);            /* divide by 1 */
    dlapic_w(c, 0x32, 0x40);           /* one-shot, vector 0x40 */
    dlapic_w(c, 0x38, 1000);
    dlapic_r(c, 0x39);
    adv(c, 50);
    dlapic_r(c, 0x39);
    adv(c, 100);
    dlapic_r(c, 0x39);
    dlapic_take(c);
    dlapic_w(c, 0x32, 0x20041);        /* periodic */
    dlapic_w(c, 0x38, 500);
    adv(c, 120);
    dlapic_r(c, 0x39);
    dlapic_w(c, 0x3E, 0x3);            /* divide by 16 while running */
    dlapic_r(c, 0x39);
    adv(c, 2000);
    dlapic_r(c, 0x39);
    dlapic_take(c);
    dlapic_w(c, 0x3E, 0x0);
    dlapic_w(c, 0x32, 0x40042);        /* TSC-deadline */
    dlapic_w(c, 0x38, 777);            /* ignored in this mode */
    dlapic_r(c, 0x39);
    rd(c, 3, 0, 8);
    wr(c, 3, 0, 8, UINT64_C(0x1234500000) + 5000);
    rd(c, 3, 0, 8);
    adv(c, 6000);
    rd(c, 3, 0, 8);
    dlapic_take(c);
    wr(c, 3, 0, 8, 0);                 /* disarmed */
    wr(c, 3, 0, 8, UINT64_C(0x1234500000));   /* due at once */
    adv(c, 1);
    dlapic_take(c);
    wr(c, 3, 0, 8, ~UINT64_C(0));      /* never */
    dlapic_w(c, 0x32, 0x60043);        /* mode 3 is reserved: one-shot */
    dlapic_r(c, 0x32);
    wr(c, 3, 0, 8, 99);                /* not in deadline mode: ignored */
    rd(c, 3, 0, 8);
    dlapic_w(c, 0x38, 0);
    dlapic_w(c, 0x3E, 0x3);            /* stopped: only the divisor changes */
    dlapic_w(c, 0x32, 0x10040);        /* masked */
    dlapic_w(c, 0x38, 10);
    adv(c, 100);
    dlapic_irr(c);
    phase_end(c);

    phase(c, "ipi");
    dlapic_w(c, 0x31, 0x00000000);
    static const uint32_t icr[] = {
        0x00040050, 0x00080051, 0x000C0052, 0x00000053, 0x00000154, 0x00004555, 0x00000556,
        0x00040400, 0x00040200, 0x00044500, 0x00048500, 0x00040657, 0x00040700, 0x00040300,
        0x00000008,
    };
    for (unsigned k = 0; k < sizeof(icr) / sizeof(icr[0]); k++) {
        dlapic_w(c, 0x30, icr[k]);
        dlapic_r(c, 0x30);
        dlapic_irr(c);
    }
    dlapic_r(c, 0x28);
    dlapic_w(c, 0x28, 0);
    dlapic_w(c, 0x31, 0x05000000);     /* another processor's id: not ours */
    dlapic_w(c, 0x30, 0x00000058);
    dlapic_w(c, 0x0E, 0xFFFFFFFF);     /* flat model */
    dlapic_w(c, 0x0D, 0x01000000);     /* logical id 1 */
    dlapic_w(c, 0x31, 0x01000000);
    dlapic_w(c, 0x30, 0x00000859);
    dlapic_w(c, 0x31, 0x02000000);
    dlapic_w(c, 0x30, 0x0000085A);     /* logical, no match */
    dlapic_w(c, 0x0E, 0x0FFFFFFF);     /* cluster */
    dlapic_w(c, 0x31, 0x01000000);
    dlapic_w(c, 0x30, 0x0000085B);
    dlapic_w(c, 0x31, 0xFF000000);
    dlapic_w(c, 0x30, 0x0000085C);     /* broadcast */
    dlapic_w(c, 0x31, 0x00000000);
    dlapic_w(c, 0x30, 0x0000015D);     /* lowest priority: one recipient */
    dlapic_irr(c);
    for (unsigned k = 0; k < 8; k++)
        dlapic_take(c);
    phase_end(c);

    phase(c, "eoi");
    call_port(c, "lapic:msg", 0x60, UAM_APIC_FIXED, 1, 0, 0);   /* level-triggered */
    dlapic_irr(c);
    dlapic_take(c);                    /* the EOI is broadcast */
    call_port(c, "lapic:msg", 0x61, UAM_APIC_LOWEST, 1, 0, 0);
    dlapic_w(c, 0x0F, 0x11FF);         /* no broadcast */
    dlapic_take(c);
    dlapic_w(c, 0x0F, 0x1FF);
    dlapic_w(c, 0x0B, 0);              /* nothing in service */
    call_port(c, "lapic:msg", 0x05, UAM_APIC_FIXED, 0, 0, 0);   /* an illegal vector */
    dlapic_r(c, 0x28);
    call_port(c, "lapic:msg", 0, UAM_APIC_NMI, 0, 0, 0);
    call_port(c, "lapic:msg", 0, UAM_APIC_SMI, 0, 0, 0);
    call_port(c, "lapic:msg", 0, UAM_APIC_INIT, 0, 0, 0);
    call_port(c, "lapic:msg", 0x9A, UAM_APIC_SIPI, 0, 0, 0);
    call_port(c, "lapic:msg", 0, UAM_APIC_EXTINT, 0, 0, 0);
    call_port(c, "lapic:msg", 0, 3, 0, 0, 0);
    call_port(c, "lapic:msi", 0xFEE00000, 0x8062, 0, 0, 0);
    call_port(c, "lapic:msi", 0xFED00000, 0x0063, 0, 0, 0);    /* not an interrupt message */
    call_port(c, "apic-bus:msg", 0x64, UAM_APIC_FIXED, 0, 0, 0);
    call_port(c, "apic-bus:msg", 0x65, UAM_APIC_FIXED, 0, 7, 0); /* another destination */
    call_port(c, "apic-bus:msi", 0xFEE00000, 0x0066, 0, 0, 0);
    call_port(c, "apic-bus:msi", 0xFED00000, 0x0067, 0, 0, 0);
    dlapic_w(c, 0x08, 0x70);           /* TPR holds back */
    dlapic_irr(c);
    call_ack(c, "lapic:inta", 0);
    dlapic_w(c, 0x08, 0x00);
    for (unsigned k = 0; k < 6; k++)
        dlapic_take(c);
    phase_end(c);

    phase(c, "svr");
    dlapic_w(c, 0x35, 0x700);          /* LINT0 ExtINT */
    drive(c, "lapic", "lint0", 1);
    call_ack(c, "lapic:inta", 0);      /* the 8259's vector, through "extint" */
    drive(c, "lapic", "lint0", 0);
    dlapic_w(c, 0x35, 0x8030);         /* LINT0 fixed, level */
    drive(c, "lapic", "lint0", 1);
    dlapic_take(c);
    drive(c, "lapic", "lint0", 0);
    dlapic_w(c, 0x36, 0x400);          /* LINT1 NMI */
    drive(c, "lapic", "lint1", 1);
    drive(c, "lapic", "lint1", 0);
    dlapic_w(c, 0x36, 0x200);          /* LINT1 SMI */
    drive(c, "lapic", "lint1", 1);
    drive(c, "lapic", "lint1", 0);
    dlapic_w(c, 0x36, 0x700);          /* LINT1 ExtINT: no meaning */
    drive(c, "lapic", "lint1", 1);
    drive(c, "lapic", "lint1", 0);
    dlapic_w(c, 0x36, 0x10031);        /* masked */
    drive(c, "lapic", "lint1", 1);
    drive(c, "lapic", "lint1", 0);
    dlapic_w(c, 0x0F, 0x0FF);          /* software disabled: every LVT masked */
    for (unsigned r = 0x32; r <= 0x37; r++)
        dlapic_r(c, r);
    dlapic_r(c, 0x2F);
    dlapic_w(c, 0x35, 0x700);
    drive(c, "lapic", "lint0", 1);     /* the processor's INTR pin */
    call_ack(c, "lapic:inta", 0);
    drive(c, "lapic", "lint0", 0);
    drive(c, "lapic", "lint1", 1);     /* the processor's NMI pin */
    drive(c, "lapic", "lint1", 0);
    call_ack(c, "lapic:inta", 0);      /* spurious */
    dlapic_w(c, 0x0F, 0x1FF);
    dlapic_set_enabled(c, false);      /* IA32_APIC_BASE: off */
    dlapic_r(c, 0x0F);
    dlapic_set_enabled(c, false);
    dlapic_set_enabled(c, true);
    dlapic_w(c, 0x0F, 0x1FF);
    phase_end(c);

    phase(c, "x2apic");
    dlapic_set_x2apic(c, true);
    dlapic_x2r(c, 0x02);
    dlapic_x2r(c, 0x0D);
    dlapic_x2r(c, 0x30);
    dlapic_r(c, 0x02);                 /* the page too: the 32-bit ID */
    dlapic_r(c, 0x0D);
    dlapic_x2w(c, 0x02, 5);            /* read-only or absent: ignored */
    dlapic_x2w(c, 0x0D, 5);
    dlapic_x2w(c, 0x0E, 5);
    dlapic_x2w(c, 0x31, 5);
    dlapic_x2w(c, 0x08, 0x10);
    dlapic_x2w(c, 0x30, 0x00000000000000A0);   /* physical, id 0 */
    dlapic_x2w(c, 0x30, 0x00000007000000A1);   /* physical, another id */
    dlapic_x2w(c, 0x30, 0x00000001000008A2);   /* logical cluster 0, bit 0 */
    dlapic_x2w(c, 0x30, 0x00010001000008A3);   /* logical, another cluster */
    dlapic_x2w(c, 0x30, 0xFFFFFFFF000000A4);   /* broadcast */
    dlapic_x2w(c, 0x3F, 0xA5);
    dlapic_x2r(c, 0x30);
    for (unsigned i = 0; i < 8; i++)
        dlapic_x2r(c, 0x20 + i);
    for (unsigned k = 0; k < 6; k++) {
        call_ack(c, "lapic:inta", 0);
        dlapic_x2w(c, 0x0B, 0);
    }
    dlapic_x2w(c, 0x08, 0);
    dlapic_set_x2apic(c, false);
    dlapic_x2r(c, 0x02);               /* refused */
    dlapic_x2w(c, 0x08, 0x20);
    dlapic_r(c, 0x02);
    phase_end(c);
}

static const pin_case cases[] = {
    CASE("ipi", &uam_isa_mips32, ipi_build, ipi_regs, ipi_phases),
    CASE("gptimer", &uam_isa_xtensa, gpt_build, gpt_regs, gpt_phases),
    CASE("gptimer-ovr-be", &uam_isa_xtensa, gpt_build_be, gpt_regs, gpt_phases),
    CASE("16550-le-s0", &uam_isa_rv32, uart_le_s0, uart_s0_regs, uart_phases),
    CASE("16550-be-s0", &uam_isa_rv32, uart_be_s0, uart_s0_regs, uart_phases),
    CASE("16550-le-s2", &uam_isa_rv32, uart_le_s2, uart_s2_regs, uart_phases),
    CASE("16550-be-s2", &uam_isa_rv32, uart_be_s2, uart_s2_regs, uart_phases),
    CASE("16550-le-s0-ovr-be", &uam_isa_rv32, uart_le_s0_be, uart_s0_regs, uart_phases),
    CASE("plic", &uam_isa_rv32, plic_build, plic_regs, plic_phases),
    CASE("ioapic", &uam_isa_x86_64, ioapic_build, ioapic_regs, ioapic_phases),
    CASE("port92", &uam_isa_x86_64, port92_build, port92_regs, port92_phases),
    CASE("postcode", &uam_isa_x86_64, postcode_build, postcode_regs, NULL),
    CASE("smi-port", &uam_isa_x86_64, smiport_build, smiport_regs, NULL),
    CASE("debug-console", &uam_isa_x86_64, debugcon_build, debugcon_regs, NULL),
    CASE("lpt", &uam_isa_x86_64, lpt_build, lpt_regs, lpt_phases),
    CASE("i8237", &uam_isa_x86_64, i8237_build, i8237_regs, i8237_phases),
    CASE("rtc", &uam_isa_x86_64, rtc_build, rtc_regs, rtc_phases),
    CASE("hpet", &uam_isa_x86_64, hpet_build, hpet_regs, hpet_phases),
    CASE("acpi-pm-full", &uam_isa_x86_64, acpipm_full_build, acpipm_full_regs, acpipm_phases),
    CASE("acpi-pm-pm1", &uam_isa_x86_64, acpipm_pm1_build, acpipm_pm1_regs, acpipm_phases),
    CASE_SETUP("ahci", &uam_isa_x86_64, ahci_build, ahci_setup, ahci_regs, ahci_phases),
    CASE_SETUP("nvme", &uam_isa_x86_64, nvme_build, nvme_setup, nvme_regs, nvme_phases),
    CASE("virtio-net", &uam_isa_rv32, vnp_build, vnp_regs, vnp_phases),
    CASE("clint", &uam_isa_rv32, clint_build, clint_regs, clint_phases),
    CASE("avr32-intc", &uam_isa_avr32, avr32_build, avr32_regs, avr32_phases),
    CASE("pic32-intc-mx", &uam_isa_mips32, pic32_build_mx, pic32_mx_regs, pic32_phases),
    CASE("pic32-intc-mz", &uam_isa_mips32, pic32_build_mz, pic32_mz_regs, pic32_phases),
    CASE("sfr-byte-port", &uam_isa_mcs51, sfr_build_port, sfr_regs, sfr_phases),
    CASE("sfr-byte-reg", &uam_isa_mcs51, sfr_build_reg, sfr_regs, sfr_phases),
    CASE("mcs51-serial", &uam_isa_mcs51, m51ser_build, m51ser_regs, m51ser_phases),
    CASE("vga", &uam_isa_x86_64, vgap_build, vgap_regs, vgap_phases),
    CASE_SETUP("pci", &uam_isa_x86_64, pcip_build, pcip_setup, pcip_regs, pcip_phases),
    CASE("lapic", &uam_isa_x86_64, dlapic_build, dlapic_regs, dlapic_phases),
    CASE_SETUP("ide", &uam_isa_x86_64, ide_build, ide_setup, ide_regs, ide_phases),
    CASE("fdc", &uam_isa_x86_64, dfdc_build, dfdc_regs, dfdc_phases),
    CASE("i8259", &uam_isa_x86_64, d8259_build, d8259_regs, d8259_phases),
    CASE("i8254", &uam_isa_x86_64, d8254_build, d8254_regs, d8254_phases),
    CASE("i8042", &uam_isa_x86_64, d8042_build, d8042_regs, d8042_phases),
    CASE("gic", &uam_isa_arm, gic_build, gic_regs, gic_phases),
    CASE("mcs51-timer", &uam_isa_mcs51, m51tim_build, m51tim_regs, m51tim_phases),
    CASE("z80-ctc", &uam_isa_z80, ctc_build, ctc_regs, ctc_phases),
    CASE("ext-id", &uam_isa_mips32, extid_build, extid_regs, NULL),
};
#define N_CASES NREGS(cases)

/* ---- running, checking, writing ------------------------------------------------------ */

static void run_case(cx *c, unsigned ci)
{
    c->pc = &cases[ci];
    c->ci = ci;
    run_pass(c, 0);
    run_pass(c, 1);
}

typedef struct pinline {
    char     cs[64], group[64];
    unsigned count;
    uint64_t hash;
    bool     seen;
} pinline;

static pinline *read_pins(const char *path, unsigned *n)
{
    FILE *f = fopen(path, "r");
    CHECK(f != NULL, "open %s", path);
    if (!f)
        return NULL;
    pinline *v = NULL;
    unsigned cap = 0;
    char line[512];
    *n = 0;
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '#' || line[0] == '\n')
            continue;
        if (*n == cap) {
            cap = cap ? 2 * cap : 1024;
            v = realloc(v, cap * sizeof(*v));
            if (!v)
                exit(1);
        }
        pinline *p = &v[*n];
        unsigned long long h;
        if (sscanf(line, "%63s %63s %u %llx", p->cs, p->group, &p->count, &h) != 4) {
            CHECK(0, "pin line: %s", line);
            continue;
        }
        p->hash = h;
        p->seen = false;
        (*n)++;
    }
    fclose(f);
    return v;
}

int main(int argc, char **argv)
{
    const char *pins = NULL, *out = NULL, *only = NULL;
    FILE *dump = NULL;
    bool listing = false;
    if (argc >= 3 && !strcmp(argv[1], "--write")) {
        out = argv[2];
    } else if (argc >= 3 && !strcmp(argv[1], "--dump")) {
        dump = fopen(argv[2], "w");
        only = argc >= 4 ? argv[3] : NULL;
        if (!dump) {
            fprintf(stderr, "cannot write %s\n", argv[2]);
            return 1;
        }
    } else if (argc >= 2 && !strcmp(argv[1], "--list")) {
        listing = true;
        only = argc >= 3 ? argv[2] : NULL;
    } else if (argc == 2 && argv[1][0] != '-') {
        pins = argv[1];
    } else {
        fprintf(stderr, "usage: %s PINS | --write FILE | --dump FILE [CASE] | --list [CASE]\n",
                argv[0]);
        return 2;
    }
    uam_log_set_threshold(UAM_LOG_ERROR);

    static cx c1, c2;
    unsigned ran = 0;
    for (unsigned ci = 0; ci < N_CASES; ci++) {
        if (only && strcmp(only, cases[ci].name))
            continue;
        ran++;
        if (listing) {
            printf("%s (%s)\n", cases[ci].name, cases[ci].isa->name);
            c1.listing = true;
            c1.quiet = false;
            run_case(&c1, ci);
            continue;
        }
        c1.dump = dump;
        unsigned from1 = c1.nres, from2 = c2.nres;
        run_case(&c1, ci);
        if (dump)
            continue;
        run_case(&c2, ci);
        unsigned n1 = c1.nres - from1, n2 = c2.nres - from2;
        CHECK(n1 == n2, "%s: %u groups in one run, %u in the other", cases[ci].name, n1, n2);
        for (unsigned i = 0; i < n1 && i < n2; i++) {
            const result *a = &c1.res[from1 + i], *b = &c2.res[from2 + i];
            CHECK(!strcmp(a->group, b->group) && a->count == b->count && a->hash == b->hash,
                  "%s %s: not deterministic: %u events %016llx, then %u events %016llx",
                  cases[ci].name, a->group, a->count, (unsigned long long)a->hash, b->count,
                  (unsigned long long)b->hash);
        }
    }
    if (only && !ran) {
        fprintf(stderr, "no case %s\n", only);
        return 2;
    }
    if (dump) {
        fclose(dump);
        return 0;
    }
    if (listing)
        return 0;
    if (out) {
        if (n_failed) {
            fprintf(stderr, "test_device_pins: %d failed; %s not written\n", n_failed, out);
            return 1;
        }
        FILE *f = fopen(out, "w");
        if (!f) {
            fprintf(stderr, "cannot write %s\n", out);
            return 1;
        }
        fprintf(f, "# test_device_pins: case, group, events, hash (FNV-1a 64); "
                   "regenerate with --write only\n");
        for (unsigned i = 0; i < c1.nres; i++)
            fprintf(f, "%s %s %u %016llx\n", cases[c1.res[i].ci].name, c1.res[i].group,
                    c1.res[i].count, (unsigned long long)c1.res[i].hash);
        fclose(f);
        return 0;
    }

    unsigned np = 0;
    pinline *pl = read_pins(pins, &np);
    unsigned moved = 0;
    const char *first_of = "";
    for (unsigned i = 0; i < c1.nres; i++) {
        const result *r = &c1.res[i];
        const char *cs = cases[r->ci].name;
        pinline *hit = NULL;
        for (unsigned j = 0; j < np && !hit; j++)
            if (!pl[j].seen && !strcmp(pl[j].cs, cs) && !strcmp(pl[j].group, r->group))
                hit = &pl[j];
        if (!hit) {
            CHECK(0, "PIN %s %s: in the run, not in %s", cs, r->group, pins);
            continue;
        }
        hit->seen = true;
        bool first = strcmp(first_of, cs) != 0;
        if (hit->count != r->count || hit->hash != r->hash) {
            CHECK(0, "PIN %s %s: %u events %016llx, pinned %u events %016llx%s", cs, r->group,
                  r->count, (unsigned long long)r->hash, hit->count,
                  (unsigned long long)hit->hash, first ? " (first in case)" : "");
            first_of = cs;
            moved++;
        }
    }
    for (unsigned j = 0; j < np; j++)
        CHECK(pl[j].seen, "PIN %s %s: in %s, not in the run", pl[j].cs, pl[j].group, pins);
    if (moved)
        fprintf(stderr, "see what moved: test_device_pins --dump OUT CASE on this build and on "
                        "the reference, then diff\n");
    free(pl);
    free(c1.res);
    free(c2.res);
    printf("test_device_pins: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
