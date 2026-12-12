/*
 * ioapic.c - x86 I/O APIC (uam/dev/apic.h).
 *
 * IOREGSEL at 0x00, IOWIN at 0x10 and the EOI register at 0x40. Registers:
 * 0x00 ID, 0x01 version (24 entries), 0x02 arbitration, 0x10 + 2n the
 * redirection entries. Edge-triggered entries deliver on an asserting edge;
 * level-triggered ones deliver while asserted and Remote IRR is clear, which
 * the local APIC's EOI broadcast (or the EOI register) clears again.
 * Polarity applies to the input pins.
 */
#include <stdlib.h>

#include "uam/dev/apic.h"
#include "uam/port.h"
#include "uam/regs.h"

#define RTE_VECTOR   0xFFull
#define RTE_MODE(e)  ((unsigned)((e) >> 8) & 7)
#define RTE_LOGICAL  (1ull << 11)
#define RTE_LOW      (1ull << 13)   /* active-low input */
#define RTE_RIRR     (1ull << 14)
#define RTE_LEVEL    (1ull << 15)
#define RTE_MASKED   (1ull << 16)
#define RTE_RW_MASK  0xFF0000000001AFFFull

typedef struct ioapic {
    uam_reg_device  rd;         /* first: a table device is a device */
    uint8_t         id;
    uint8_t         sel;
    uint32_t        lines;      /* raw pin levels */
    uint64_t        rte[UAM_IOAPIC_PINS];
    uam_apic_port_msg_ref target;   /* port "msg" */
} ioapic;

static ioapic *from_dev(uam_device *d) { return UAM_CONTAINER_OF(d, ioapic, rd.dev); }
static ioapic *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, ioapic, rd); }

static bool asserted(const ioapic *io, unsigned pin)
{
    bool raw = (io->lines >> pin) & 1;
    return (io->rte[pin] & RTE_LOW) ? !raw : raw;
}

static void deliver(ioapic *io, unsigned pin)
{
    uint64_t e = io->rte[pin];
    if (e & RTE_MASKED)
        return;
    bool level = (e & RTE_LEVEL) != 0;
    if (level) {
        if (e & RTE_RIRR)
            return;
        io->rte[pin] |= RTE_RIRR;
    }
    if (uam_port_joined(&io->target.ref))
        uam_apic_call_msg(&io->target, (uint8_t)(e & RTE_VECTOR), RTE_MODE(e), level,
                          (uint8_t)(e >> 56), (e & RTE_LOGICAL) != 0);
}

/* Level-triggered entries re-deliver while asserted. */
static void service_level(ioapic *io, unsigned pin)
{
    if ((io->rte[pin] & RTE_LEVEL) && asserted(io, pin))
        deliver(io, pin);
}

static void pin_input(void *ctx, unsigned pin, int level)
{
    ioapic *io = from_dev(ctx);
    if (pin >= UAM_IOAPIC_PINS)
        return;
    bool before = asserted(io, pin);
    if (level) io->lines |= 1u << pin;
    else       io->lines &= ~(1u << pin);
    bool now = asserted(io, pin);
    if (io->rte[pin] & RTE_LEVEL)
        service_level(io, pin);
    else if (now && !before)
        deliver(io, pin);
}

/* Inline in each caller: the EOI register's write is on the interrupt path. */
static inline __attribute__((always_inline)) void ioapic_eoi(ioapic *io, uint8_t vector)
{
    for (unsigned pin = 0; pin < UAM_IOAPIC_PINS; pin++) {
        if ((io->rte[pin] & RTE_VECTOR) == vector && (io->rte[pin] & RTE_RIRR)) {
            io->rte[pin] &= ~RTE_RIRR;
            service_level(io, pin);
        }
    }
}

/* The port "eoi": a local APIC's EOI broadcast for a level-triggered vector. */
static void eoi_notify(void *ctx, uint64_t vector) { ioapic_eoi(ctx, (uint8_t)vector); }
static const uam_port_notify_ops eoi_ops = { .notify = eoi_notify };

/* An entry's half written: edge mode drops Remote IRR; unmasking a held level line
 * delivers it. */
static void rte_written(ioapic *io, unsigned pin)
{
    if (!(io->rte[pin] & RTE_LEVEL))
        io->rte[pin] &= ~RTE_RIRR;
    service_level(io, pin);
}

/* ---- the table ---------------------------------------------------------------------- */

/* ID and ARB: the APIC ID in bits 27:24. */
static uam_status id_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = (uint32_t)(of_rd(rd)->id & 0xF) << 24;
    return UAM_OK;
}

static uam_status id_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                           uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    of_rd(rd)->id = (val >> 24) & 0xF;
    return UAM_OK;
}

static uam_status rte_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                            uint64_t val, uint64_t mask)
{
    (void)r; (void)old; (void)val; (void)mask;
    rte_written(of_rd(rd), i);
    return UAM_OK;
}

static uam_status eoi_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                            uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)mask;
    ioapic_eoi(of_rd(rd), (uint8_t)val);
    return UAM_OK;
}

#define VER_VALUE (((UAM_IOAPIC_PINS - 1) << 16) | 0x20)   /* 24 entries, version 0x20 */

static const uam_field id_fields[] = { { "ID", 24, 4 } };
static const uam_field ver_fields[] = { { "VERSION", 0, 8 }, { "MAXREDIR", 16, 8 } };
static const uam_field lo_fields[] = {
    { "VECTOR", 0, 8 }, { "DELMOD", 8, 3 }, { "DESTMOD", 11, 1 }, { "INTPOL", 13, 1 },
    { "RIRR", 14, 1 }, { "TRIGGER", 15, 1 }, { "MASK", 16, 1 },
};
static const uam_field hi_fields[] = { { "DEST", 24, 8 } };

/* The registers IOREGSEL selects (offsets are index values): an entry is one 64-bit
 * store seen as two 32-bit halves. */
static const uam_reg win_regs[] = {
    { .name = "ID", .off = 0x00, .width = 4, .flags = UAM_REG_PURE, .read = id_read,
      .write = id_write, .fields = id_fields, .nfields = 1 },
    { .name = "VER", .off = 0x01, .width = 4, .reset = VER_VALUE, .fields = ver_fields,
      .nfields = 2 },
    { .name = "ARB", .off = 0x02, .width = 4, .flags = UAM_REG_PURE, .read = id_read,
      .fields = id_fields, .nfields = 1 },
    { .name = "RTE.lo", .off = 0x10, .width = 4, .count = UAM_IOAPIC_PINS, .stride = 2,
      UAM_REG_ARRAY_AT(ioapic, rte), .reset = RTE_MASKED, .wmask = (uint32_t)RTE_RW_MASK,
      .write = rte_write, .fields = lo_fields, .nfields = 7 },
    { .name = "RTE.hi", .off = 0x11, .width = 4, .count = UAM_IOAPIC_PINS, .stride = 2,
      UAM_REG_ARRAY_AT(ioapic, rte), .slsb = 32, .wmask = RTE_RW_MASK >> 32,
      .write = rte_write, .fields = hi_fields, .nfields = 1 },
};

static const uam_reg_table win_table = { .name = "ioapic-window", .regs = win_regs,
                                         .nregs = 5 };

/* IOREGSEL is its 8 bits: a 32-bit access is served by it whole (UAM_REGS_WHOLE), the
 * upper bytes reading 0. */
static const uam_reg io_regs[] = {
    { .name = "IOREGSEL", .off = 0x00, .width = 1, UAM_REG_AT(ioapic, sel), .wmask = 0xFF },
    { .name = "IOWIN", .off = 0x10, .width = 4, .flags = UAM_REG_WINDOW, .window = &win_table,
      UAM_REG_INDEX_AT(ioapic, sel, 0xFF) },
    { .name = "EOI", .off = 0x40, .width = 4, .flags = UAM_REG_WR, .write = eoi_write },
};

/* Reset: IOREGSEL 0, every entry masked; the ID (no storage) and the pins stay. */
static const uam_reg_table io_table = {
    .name = "ioapic", .regs = io_regs, .nregs = 3, .flags = UAM_REGS_WHOLE,
};

/* ---- the ops: the interrupt path in front of the table ------------------------------ */

/* IOREGSEL, IOWIN and EOI, what a driver goes through for every redirection entry it
 * touches and every interrupt it ends, are served here, the window by its own decode;
 * every other offset goes to the table, which reads 0 and ignores a write there. */
static uam_status ioapic_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    ioapic *io = from_dev(d);
    if (off == 0x00) {
        *val = io->sel;
        return UAM_OK;
    }
    if (off != 0x10)
        return uam_regs_read(d, off, size, val);
    const unsigned r = io->sel;
    if (r >= 0x10 && r < 0x10 + 2 * UAM_IOAPIC_PINS) {
        const uint64_t e = io->rte[(r - 0x10) / 2];
        *val = (r & 1) ? (uint32_t)(e >> 32) : (uint32_t)e;
    } else if (r == 0 || r == 2) {
        *val = (uint32_t)(io->id & 0xF) << 24;   /* ID, ARB */
    } else {
        *val = r == 1 ? VER_VALUE : 0;
    }
    return UAM_OK;
}

/* IOWIN's write: the register IOREGSEL selects. */
static uam_status win_write(ioapic *io, uint64_t v)
{
    const unsigned r = io->sel;
    if (r == 0) {
        io->id = (v >> 24) & 0xF;
    } else if (r >= 0x10 && r < 0x10 + 2 * UAM_IOAPIC_PINS) {
        const unsigned pin = (r - 0x10) / 2;
        uint64_t e = io->rte[pin];
        if (r & 1)
            e = (e & 0xFFFFFFFFull) | ((uint64_t)(uint32_t)v << 32);
        else
            e = (e & ~0xFFFFFFFFull) | (uint32_t)v;
        io->rte[pin] = (io->rte[pin] & ~RTE_RW_MASK) | (e & RTE_RW_MASK);
        rte_written(io, pin);
    }
    return UAM_OK;
}

static uam_status ioapic_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    ioapic *io = from_dev(d);
    if (off == 0x00) {
        io->sel = (uint8_t)v;
        return UAM_OK;
    }
    if (off == 0x40) {
        ioapic_eoi(io, (uint8_t)v);
        return UAM_OK;
    }
    if (off != 0x10)
        return uam_regs_write(d, off, size, v);
    return win_write(io, v);
}

static void ioapic_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    ioapic *io = from_dev(d);
    uam_state_put_u8(w, io->id);
    uam_state_put_u8(w, io->sel);
    uam_state_put_u32(w, io->lines);
    for (unsigned i = 0; i < UAM_IOAPIC_PINS; i++)
        uam_state_put_u64(w, io->rte[i]);
}

static void ioapic_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    ioapic *io = from_dev(d);
    io->id = uam_state_get_u8(r);
    io->sel = uam_state_get_u8(r);
    io->lines = uam_state_get_u32(r);
    for (unsigned i = 0; i < UAM_IOAPIC_PINS; i++)
        io->rte[i] = uam_state_get_u64(r);
}

static const uam_device_ops ioapic_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "x86,ioapic", .reset = uam_regs_reset,
               .save = ioapic_save, .restore = ioapic_restore, .describe = uam_regs_describe },
    .impl_min = 4, .impl_max = 4, .read = ioapic_read, .write = ioapic_write,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *uam_ioapic_create(uam_machine *m, const char *name, uint8_t id)
{
    ioapic *io = uam_reg_device_new(m, name, sizeof(*io), &ioapic_ops, &io_table);
    if (!io)
        return NULL;
    io->id = id;
    uam_line_ins(&io->rd.dev.brick, "in", pin_input, &io->rd.dev, 0, UAM_IOAPIC_PINS);
    uam_port_offer_notify(&io->rd.dev.brick, "eoi", &eoi_ops, io);
    uam_apic_need_msg(&io->rd.dev.brick, "msg", &io->target, 0);
    return &io->rd.dev;
}
