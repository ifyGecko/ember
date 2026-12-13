/*
 * clint.c - RISC-V ACLINT MSWI + MTIMER for one or more harts (uam/dev/clint.h).
 *
 * mtime is derived from virtual time, so it never needs ticking. The timer
 * line is level-high while mtime >= mtimecmp; a timer fires at the
 * exact tick the comparison becomes true. All harts share mtime; each has its
 * own msip and mtimecmp.
 *
 * The registers are a table (uam/regs.h) built for each CLINT's harts: reset, the
 * register listing and the names tools show come from it. Every access is served by the
 * device's own ops in front of it (an OS guest reads mtime and writes mtimecmp and msip
 * on every tick and IPI), and a debugger's read is that same read (it has no side
 * effects): the device decodes msip whole at any byte of its word, which byte lanes
 * would not give.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/dev/clint.h"
#include "uam/regs.h"

#define OFF_MSIP     0x0000u   /* + 4 * hart */
#define OFF_MTIMECMP 0x4000u   /* + 8 * hart */
#define OFF_MTIME    0xBFF8u

typedef struct clint_hart {
    struct clint *c;
    uam_signal  msip_line, mtip_line;
    uam_timer   timer;
    uint32_t    msip;
    uint64_t    mtimecmp;
} clint_hart;

typedef struct clint {
    uam_reg_device rd;        /* first: a table device is a device */
    uam_clock  *clock;
    uint64_t    time_offset;  /* mtime = now + time_offset (mtime is writable) */
    unsigned    n_harts;
    uam_reg_table *table;     /* this CLINT's (its arrays have n_harts); destroy frees it */
    clint_hart  hart[];
} clint;

static clint *to_clint(uam_device *d) { return UAM_CONTAINER_OF(d, clint, rd.dev); }

/* mtime at the time the CLINT acts (the access's while one is served). */
static uint64_t mtime(clint *c) { return uam_device_now(&c->rd.dev) + c->time_offset; }

/* Re-evaluate a hart's timer comparison and (re)arm its wake-up. */
static void update_timer(clint_hart *h)
{
    clint *c = h->c;
    if (mtime(c) >= h->mtimecmp) {
        uam_clock_cancel(c->clock, &h->timer);
        uam_signal_set(&h->mtip_line, 1);
    } else {
        uam_signal_set(&h->mtip_line, 0);
        if (h->mtimecmp == UINT64_MAX)
            uam_clock_cancel(c->clock, &h->timer); /* "never": no wake-up needed */
        else
            uam_clock_arm(c->clock, &h->timer, h->mtimecmp - c->time_offset);
    }
}

static void timer_fired(void *ctx) { update_timer(ctx); }

/* Accesses to the 64-bit registers may be 4 or 8 bytes wide. */
static uint64_t read64(uint64_t reg, uint64_t off, unsigned size)
{
    return (reg >> ((off & 7) * 8)) & uam_mask(size * 8);
}

static uint64_t write64(uint64_t reg, uint64_t off, unsigned size, uint64_t v)
{
    unsigned shift = (unsigned)(off & 7) * 8;
    uint64_t m = uam_mask(size * 8) << shift;
    return (reg & ~m) | ((v << shift) & m);
}

/* The hart whose msip (or mtimecmp) register `off` falls in, or NULL. */
static clint_hart *msip_of(clint *c, uint64_t off)
{
    return off < OFF_MSIP + 4u * c->n_harts ? &c->hart[(off - OFF_MSIP) / 4] : NULL;
}

static clint_hart *mtimecmp_of(clint *c, uint64_t off, unsigned size)
{
    if (off < OFF_MTIMECMP || off >= OFF_MTIMECMP + 8u * c->n_harts || size > 8 - (off & 7))
        return NULL;
    return &c->hart[(off - OFF_MTIMECMP) / 8];
}

static uam_status clint_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    clint *c = to_clint(d);
    clint_hart *h;
    if ((h = msip_of(c, off)))
        *val = h->msip;
    else if ((h = mtimecmp_of(c, off, size)))
        *val = read64(h->mtimecmp, off, size);
    else if (off >= OFF_MTIME && off < OFF_MTIME + 8 && size <= 8 - (off & 7))
        *val = read64(mtime(c), off, size);
    else
        *val = 0;
    return UAM_OK;
}

static uam_status clint_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    clint *c = to_clint(d);
    clint_hart *h;
    if ((h = msip_of(c, off))) {
        h->msip = (uint32_t)v & 1;
        uam_signal_set(&h->msip_line, (int)h->msip);
    } else if ((h = mtimecmp_of(c, off, size))) {
        h->mtimecmp = write64(h->mtimecmp, off, size, v);
        update_timer(h);
    } else if (off >= OFF_MTIME && off < OFF_MTIME + 8 && size <= 8 - (off & 7)) {
        uint64_t t = write64(mtime(c), off, size, v);
        c->time_offset = t - uam_device_now(&c->rd.dev);
        for (unsigned i = 0; i < c->n_harts; i++)
            update_timer(&c->hart[i]);
    }
    return UAM_OK;
}

/* ---- the table ----------------------------------------------------------- */

static clint *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, clint, rd); }

static uam_status mtime_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = mtime(of_rd(rd));
    return UAM_OK;
}

static const uam_field msip_fields[] = { { "MSIP", 0, 1 } };

/* The arrays' count is the CLINT's harts (table_new). Reset: msip 0, mtimecmp all ones
 * ("never"); mtime's offset and the lines in clint_reset_hook. */
static const uam_reg clint_regs[] = {
    { .name = "MSIP", .off = OFF_MSIP, .width = 4, .stride = 4,
      UAM_REG_AT(clint, hart[0].msip), .sstride = sizeof(clint_hart), .wmask = 1,
      .fields = msip_fields, .nfields = 1 },
    { .name = "MTIMECMP", .off = OFF_MTIMECMP, .width = 8, .stride = 8,
      UAM_REG_AT(clint, hart[0].mtimecmp), .sstride = sizeof(clint_hart), .reset = UINT64_MAX,
      .wmask = UINT64_MAX },
    { .name = "MTIME", .off = OFF_MTIME, .width = 8, .flags = UAM_REG_PURE, .read = mtime_read },
};

#define NREGS (sizeof(clint_regs) / sizeof(clint_regs[0]))

/* After the registers' reset values: mtime counts from 0 again, and each hart's lines
 * follow its registers, hart by hart. */
static void clint_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    clint *c = of_rd(rd);
    c->time_offset = 0;
    for (unsigned i = 0; i < c->n_harts; i++) {
        clint_hart *h = &c->hart[i];
        uam_signal_set(&h->msip_line, 0);
        update_timer(h);
    }
}

/* The table of a CLINT of n_harts harts. NULL: no memory. */
static uam_reg_table *table_new(unsigned n_harts)
{
    uam_reg_table *t = calloc(1, sizeof(*t) + sizeof(clint_regs));
    if (!t)
        return NULL;
    uam_reg *r = (uam_reg *)(t + 1);
    memcpy(r, clint_regs, sizeof(clint_regs));
    r[0].count = r[1].count = (uint16_t)n_harts;
    t->name = "clint";
    t->regs = r;
    t->nregs = (uint16_t)NREGS;
    t->reset = clint_reset_hook;
    return t;
}

/* ---- device -------------------------------------------------------------- */

static void clint_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    clint *c = to_clint(d);
    for (unsigned i = 0; c->clock && i < c->n_harts; i++)   /* no clock: never sealed, never armed */
        uam_clock_cancel(c->clock, &c->hart[i].timer);
    free(c->table);
}

/* Hart 0 first, as a one-hart CLINT always saved itself, then the others. */
static void save_hart(clint_hart *h, uam_state_writer *w, bool regs)
{
    if (regs) {
        uam_state_put_u32(w, h->msip);
        uam_state_put_u64(w, h->mtimecmp);
        return;
    }
    uam_state_put_timer(w, &h->timer);
    uam_state_put_signal(w, &h->msip_line);
    uam_state_put_signal(w, &h->mtip_line);
}

static void clint_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    clint *c = to_clint(d);
    save_hart(&c->hart[0], w, true);
    uam_state_put_u64(w, c->time_offset);
    save_hart(&c->hart[0], w, false);
    for (unsigned i = 1; i < c->n_harts; i++) {
        save_hart(&c->hart[i], w, true);
        save_hart(&c->hart[i], w, false);
    }
}

static void restore_hart(clint_hart *h, uam_state_reader *r, bool regs)
{
    if (regs) {
        h->msip = uam_state_get_u32(r);
        h->mtimecmp = uam_state_get_u64(r);
        return;
    }
    uam_state_get_timer(r, &h->timer);
    uam_state_get_signal(r, &h->msip_line);
    uam_state_get_signal(r, &h->mtip_line);
}

static void clint_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    clint *c = to_clint(d);
    restore_hart(&c->hart[0], r, true);
    c->time_offset = uam_state_get_u64(r);
    restore_hart(&c->hart[0], r, false);
    for (unsigned i = 1; i < c->n_harts; i++) {
        restore_hart(&c->hart[i], r, true);
        restore_hart(&c->hart[i], r, false);
    }
}

/* mtime counts on the CLINT's clock: its machine's unless the board set another. */
static void clint_seal(uam_brick *brick)
{
    to_clint(uam_device_of(brick))->clock = uam_device_clock(uam_device_of(brick));
}

static const uam_device_ops clint_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "riscv,aclint", .seal = clint_seal,
               .reset = uam_regs_reset,
               .save = clint_save, .restore = clint_restore, .destroy = clint_destroy,
               .describe = uam_regs_describe },
    .read = clint_read,
    .write = clint_write,
    .peek = clint_read,
    .regs = uam_regs_view,
};

uam_device *uam_clint_create(uam_machine *m, const char *name, unsigned n_harts)
{
    if (n_harts < 1 || n_harts > UAM_CLINT_MAX_HARTS) {
        uam_log(UAM_LOG_ERROR, "clint", "%s: %u harts (1..%u)", name ? name : "", n_harts,
                UAM_CLINT_MAX_HARTS);
        return NULL;
    }
    uam_reg_table *t = table_new(n_harts);
    clint *c = t ? uam_reg_device_new(m, name, sizeof(*c) + n_harts * sizeof(clint_hart),
                                      &clint_ops, t)
                 : NULL;
    if (!c) {
        free(t);
        return NULL;
    }
    c->table = t;
    c->n_harts = n_harts;
    for (unsigned i = 0; i < n_harts; i++) {
        clint_hart *h = &c->hart[i];
        h->c = c;
        uam_signal_init(&h->msip_line);
        uam_signal_init(&h->mtip_line);
        uam_timer_init(&h->timer, timer_fired, h);
        h->mtimecmp = UINT64_MAX;
    }
    char nm[24];
    for (unsigned i = 0; i < n_harts; i++) {
        snprintf(nm, sizeof(nm), "msip%u", i);
        uam_line_out(&c->rd.dev.brick, nm, &c->hart[i].msip_line);
        snprintf(nm, sizeof(nm), "mtip%u", i);
        uam_line_out(&c->rd.dev.brick, nm, &c->hart[i].mtip_line);
    }
    return &c->rd.dev;
}
