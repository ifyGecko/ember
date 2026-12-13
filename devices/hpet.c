/*
 * hpet.c - High Precision Event Timer (uam/dev/hpet.h).
 *
 * The main counter is derived from virtual time while enabled. Each enabled
 * comparator arms a timer for the exact counter value it matches;
 * a periodic comparator then advances by its period. Level-triggered
 * interrupts hold their line until software clears the timer's status bit.
 *
 * The registers are a table (uam/regs.h): reset, peek, the register listing and the names
 * tools show come from it. Every access is served by the device's own ops in front of
 * it: a driver reads the main counter in loops and writes a comparator and the interrupt
 * status for every timer event.
 */
#include <stdio.h>
#include <stdlib.h>

#include "uam/dev/clock.h"
#include "uam/dev/hpet.h"
#include "uam/regs.h"

#define PERIOD_FS 69841279u   /* femtoseconds per tick at 14.31818 MHz */

enum { CFG_ENABLE = 1u << 0, CFG_LEGACY = 1u << 1 };
enum {
    TN_LEVEL = 1u << 1, TN_INT_ENB = 1u << 2, TN_PERIODIC = 1u << 3, TN_PER_CAP = 1u << 4,
    TN_SIZE_CAP = 1u << 5, TN_VAL_SET = 1u << 6, TN_32BIT = 1u << 8,
};
#define TN_ROUTE_SHIFT 9
#define TN_RW_MASK (TN_LEVEL | TN_INT_ENB | TN_PERIODIC | TN_VAL_SET | TN_32BIT | (0x1Fu << TN_ROUTE_SHIFT))

#define HPET_ROUTES 32u   /* the route field's values */

typedef struct hpet_timer {
    uint64_t  config, cmp, period;
    uam_timer t;
    int       line;          /* the line it drives (pin or IRQ), -1 none */
    bool      line_legacy;   /* `line` is an ISA IRQ (legacy replacement) */
    bool      level_out;     /* its output level */
    struct hpet *h;
    unsigned  idx;
} hpet_timer;

typedef struct hpet {
    uam_reg_device rd;         /* first: a table device is a device */
    uam_clock *clock;
    uint64_t   gen_conf, isr;
    uint64_t   counter_base;   /* counter value at counter_start (while enabled) or frozen */
    uint64_t   counter_start;  /* device cycle the counter last started */
    hpet_timer tm[UAM_HPET_TIMERS];
    uam_signal route[HPET_ROUTES];   /* "route<n>": I/O APIC pin n */
    uam_signal legacy[2];            /* "legacy-irq0", "legacy-irq8" */
    uint32_t   route_cap;            /* the routes wired (bit n: route<n>), found at sealing */
    uint16_t   vendor;         /* VENDOR_ID field of the capabilities register */
} hpet;

static hpet *from_dev(uam_device *d) { return UAM_CONTAINER_OF(d, hpet, rd.dev); }

/* The counter's input clock now: at the time of the access while one is served, at the
 * clock's now in a timer's callback. */
static uint64_t cycles(hpet *h)
{
    return uam_clock_cycles(h->clock, uam_device_now(&h->rd.dev), UAM_HPET_HZ);
}

static uint64_t counter(hpet *h)
{
    if (!(h->gen_conf & CFG_ENABLE))
        return h->counter_base;
    return h->counter_base + (cycles(h) - h->counter_start);
}

/* ---- interrupt lines ----------------------------------------------------- */

static int timer_line(hpet *h, unsigned i, bool *legacy)
{
    *legacy = false;
    if ((h->gen_conf & CFG_LEGACY) && i < 2) {
        *legacy = true;
        return i == 0 ? 0 : 8;
    }
    return (int)((h->tm[i].config >> TN_ROUTE_SHIFT) & 0x1F);
}

/* The output a timer drives on `line`: a route (an I/O APIC pin), or with legacy
 * replacement IRQ 0 or 8. */
static uam_signal *out_of(hpet *h, int line, bool legacy)
{
    if (legacy)
        return &h->legacy[line ? 1 : 0];
    return line >= 0 && (unsigned)line < HPET_ROUTES ? &h->route[line] : NULL;
}

static void drive(hpet *h, unsigned i, bool level)
{
    hpet_timer *t = &h->tm[i];
    bool legacy;
    int line = timer_line(h, i, &legacy);
    if (t->level_out && (line != t->line || legacy != t->line_legacy || !level)) {
        uam_signal *o = out_of(h, t->line, t->line_legacy);
        if (o)
            uam_signal_set(o, 0);
        t->level_out = false;
    }
    t->line = line;
    t->line_legacy = legacy;
    if (level && !t->level_out) {
        uam_signal *o = out_of(h, line, legacy);
        if (o)
            uam_signal_set(o, 1);
        t->level_out = true;
    }
}

static void fire(hpet *h, unsigned i)
{
    hpet_timer *t = &h->tm[i];
    if (!(t->config & TN_INT_ENB))
        return;
    if (t->config & TN_LEVEL) {
        h->isr |= 1ull << i;
        drive(h, i, true);
    } else {
        drive(h, i, true);   /* an edge */
        drive(h, i, false);
    }
}

/* ---- comparators --------------------------------------------------------- */

static uint64_t width_mask(const hpet_timer *t)
{
    return (t->config & TN_32BIT) ? 0xFFFFFFFFull : ~0ull;
}

static void arm(hpet *h, unsigned i)
{
    hpet_timer *t = &h->tm[i];
    uam_clock_cancel(h->clock, &t->t);
    if (!(h->gen_conf & CFG_ENABLE))
        return;
    uint64_t m = width_mask(t);
    uint64_t now = counter(h);
    uint64_t delta = (t->cmp - now) & m;
    if (delta == 0)
        delta = m == ~0ull ? ~0ull : m + 1;   /* a full wrap away */
    uint64_t now_c = cycles(h);
    if (delta > UINT64_MAX - now_c)
        return;                               /* beyond the end of virtual time */
    uint64_t at = uam_clock_ticks(h->clock, now_c + delta, UAM_HPET_HZ);
    if (at != UINT64_MAX)
        uam_clock_arm(h->clock, &t->t, at);
}

static void timer_fired(void *ctx)
{
    hpet_timer *t = ctx;
    hpet *h = t->h;
    fire(h, t->idx);
    if ((t->config & TN_PERIODIC) && t->period)
        t->cmp = (t->cmp + t->period) & width_mask(t);
    arm(h, t->idx);
}

static void rearm_all(hpet *h)
{
    for (unsigned i = 0; i < UAM_HPET_TIMERS; i++)
        arm(h, i);
}

/* ---- registers ----------------------------------------------------------- */

static uint64_t cap_id(const hpet *h)
{
    return (uint64_t)PERIOD_FS << 32 | (uint64_t)h->vendor << 16 | 1u << 15 /* legacy route capable */ |
           1u << 13 /* 64-bit counter */ | (UAM_HPET_TIMERS - 1) << 8 | 0x01;
}

static uint64_t reg_read(hpet *h, uint64_t r)
{
    switch (r) {
    case 0x000: return cap_id(h);
    case 0x010: return h->gen_conf;
    case 0x020: return h->isr;
    case 0x0F0: return counter(h);
    }
    if (r >= 0x100 && r < 0x100 + 0x20 * UAM_HPET_TIMERS) {
        hpet_timer *t = &h->tm[(r - 0x100) / 0x20];
        switch ((r - 0x100) % 0x20) {
        case 0x00: return t->config | (uint64_t)h->route_cap << 32;
        case 0x08: return t->cmp;
        default:   return 0;   /* FSB route: not offered */
        }
    }
    return 0;
}

static void reg_write(hpet *h, uint64_t r, uint64_t v, uint64_t mask)
{
    switch (r) {
    case 0x010: {
        uint64_t old = h->gen_conf;
        uint64_t c = counter(h);
        h->gen_conf = ((old & ~mask) | (v & mask)) & (CFG_ENABLE | CFG_LEGACY);
        if ((old ^ h->gen_conf) & CFG_ENABLE) {
            h->counter_base = c;               /* freeze or restart from here */
            h->counter_start = cycles(h);
        }
        for (unsigned i = 0; i < UAM_HPET_TIMERS; i++)   /* re-route held levels */
            drive(h, i, (h->tm[i].config & TN_LEVEL) && (h->isr >> i & 1));
        rearm_all(h);
        return;
    }
    case 0x020:
        h->isr &= ~(v & mask);
        for (unsigned i = 0; i < UAM_HPET_TIMERS; i++)
            if (!(h->isr >> i & 1) && (h->tm[i].config & TN_LEVEL))
                drive(h, i, false);
        return;
    case 0x0F0:
        if (!(h->gen_conf & CFG_ENABLE)) {   /* writable only while halted */
            h->counter_base = (h->counter_base & ~mask) | (v & mask);
            rearm_all(h);
        }
        return;
    }
    if (r >= 0x100 && r < 0x100 + 0x20 * UAM_HPET_TIMERS) {
        unsigned i = (unsigned)((r - 0x100) / 0x20);
        hpet_timer *t = &h->tm[i];
        switch ((r - 0x100) % 0x20) {
        case 0x00: {
            uint64_t rw = TN_RW_MASK & (i == 0 ? ~0ull : ~(uint64_t)TN_PERIODIC);
            t->config = (t->config & ~(mask & rw)) | (v & mask & rw);
            if (!(t->config & TN_LEVEL)) {
                h->isr &= ~(1ull << i);
            }
            drive(h, i, (t->config & TN_LEVEL) && (h->isr >> i & 1));
            arm(h, i);
            return;
        }
        case 0x08: {
            uint64_t val = (t->cmp & ~mask) | (v & mask);
            if ((t->config & TN_PERIODIC) && !(t->config & TN_VAL_SET)) {
                t->period = val & width_mask(t);   /* writes after VAL_SET set the period */
            } else {
                t->cmp = val & width_mask(t);
                if (t->config & TN_PERIODIC)
                    t->period = t->cmp - (counter(h) & width_mask(t));
            }
            t->config &= ~(uint64_t)TN_VAL_SET;
            arm(h, i);
            return;
        }
        default:
            return;
        }
    }
}

static uam_status hpet_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    hpet *h = from_dev(d);
    uint64_t r = reg_read(h, off & ~7ull);
    *val = (r >> (8 * (off & 7))) & uam_mask(size * 8);
    return UAM_OK;
}

static uam_status hpet_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    hpet *h = from_dev(d);
    unsigned sh = 8 * (unsigned)(off & 7);
    reg_write(h, off & ~7ull, v << sh, uam_mask(size * 8) << sh);
    return UAM_OK;
}

/* ---- the table ----------------------------------------------------------- */

static hpet *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, hpet, rd); }

static uam_status cap_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = cap_id(of_rd(rd));
    return UAM_OK;
}

static uam_status counter_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = counter(of_rd(rd));
    return UAM_OK;
}

/* Tn_CONF with the routes wired (Tn_INT_ROUTE_CAP) above it. */
static uam_status tn_conf_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r;
    const hpet *h = of_rd(rd);
    *val = h->tm[i].config | (uint64_t)h->route_cap << 32;
    return UAM_OK;
}

static const uam_field cap_fields[] = {
    { "REV_ID", 0, 8 }, { "NUM_TIM_CAP", 8, 5 }, { "COUNT_SIZE_CAP", 13, 1 },
    { "LEG_RT_CAP", 15, 1 }, { "VENDOR_ID", 16, 16 }, { "COUNTER_CLK_PERIOD", 32, 32 },
};
static const uam_field conf_fields[] = { { "ENABLE_CNF", 0, 1 }, { "LEG_RT_CNF", 1, 1 } };
static const uam_field sts_fields[] = {
    { "T0_INT_STS", 0, 1 }, { "T1_INT_STS", 1, 1 }, { "T2_INT_STS", 2, 1 },
};
static const uam_field tn_fields[] = {
    { "INT_TYPE_CNF", 1, 1 }, { "INT_ENB_CNF", 2, 1 }, { "TYPE_CNF", 3, 1 },
    { "PER_INT_CAP", 4, 1 }, { "SIZE_CAP", 5, 1 }, { "VAL_SET_CNF", 6, 1 },
    { "32MODE_CNF", 8, 1 }, { "INT_ROUTE_CNF", TN_ROUTE_SHIFT, 5 }, { "INT_ROUTE_CAP", 32, 32 },
};

/* Reset: GEN_CONF and GEN_INT_STS 0, each timer 64-bit capable and its comparator all
 * ones; timer 0's periodic capability, the periods and the counter in hpet_reset_hook. */
static const uam_reg hpet_regs[] = {
    { .name = "GCAP_ID", .off = 0x000, .width = 8, .flags = UAM_REG_RD | UAM_REG_PURE,
      .read = cap_read, .fields = cap_fields, .nfields = 6 },
    { .name = "GEN_CONF", .off = 0x010, .width = 8, UAM_REG_AT(hpet, gen_conf),
      .wmask = CFG_ENABLE | CFG_LEGACY, .fields = conf_fields, .nfields = 2 },
    { .name = "GEN_INT_STS", .off = 0x020, .width = 8, UAM_REG_AT(hpet, isr),
      .w1c = (1u << UAM_HPET_TIMERS) - 1, .fields = sts_fields, .nfields = UAM_HPET_TIMERS },
    { .name = "MAIN_CNT", .off = 0x0F0, .width = 8, .flags = UAM_REG_PURE,
      .read = counter_read },
    { .name = "TIMn_CONF", .off = 0x100, .width = 8, .count = UAM_HPET_TIMERS, .stride = 0x20,
      UAM_REG_AT(hpet, tm[0].config), .sstride = sizeof(hpet_timer), .reset = TN_SIZE_CAP,
      .wmask = TN_RW_MASK, .flags = UAM_REG_PURE, .read = tn_conf_read, .fields = tn_fields,
      .nfields = 9 },
    { .name = "TIMn_COMP", .off = 0x108, .width = 8, .count = UAM_HPET_TIMERS, .stride = 0x20,
      UAM_REG_AT(hpet, tm[0].cmp), .sstride = sizeof(hpet_timer), .reset = ~0ull,
      .wmask = ~0ull },
    { .name = "TIMn_FSB_ROUTE", .off = 0x110, .width = 8, .count = UAM_HPET_TIMERS,
      .stride = 0x20 },   /* FSB delivery is not offered: reads 0 */
};

static void hpet_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    hpet *h = of_rd(rd);
    h->tm[0].config |= TN_PER_CAP;
    for (unsigned i = 0; i < UAM_HPET_TIMERS; i++)
        h->tm[i].period = 0;
    h->counter_base = 0;
    h->counter_start = cycles(h);
}

static const uam_reg_table hpet_table = {
    .name = "hpet", .regs = hpet_regs, .nregs = sizeof(hpet_regs) / sizeof(hpet_regs[0]),
    .reset = hpet_reset_hook,
};

/* Each timer's output is lowered and its timer cancelled first: the line it drives
 * follows the configuration the reset is about to clear. Then the table's values. */
static void hpet_reset(uam_brick *brick, uam_reset_kind kind)
{
    hpet *h = from_dev(uam_device_of(brick));
    for (unsigned i = 0; i < UAM_HPET_TIMERS; i++) {
        drive(h, i, false);
        uam_clock_cancel(h->clock, &h->tm[i].t);
    }
    uam_regs_reset(brick, kind);
}

static void hpet_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    hpet *h = from_dev(d);
    for (unsigned i = 0; h->clock && i < UAM_HPET_TIMERS; i++)   /* no clock: never sealed */
        uam_clock_cancel(h->clock, &h->tm[i].t);
}

/* The counter runs on the device's clock: its machine's unless the board set another. */
static void hpet_seal(uam_brick *brick)
{
    hpet *h = from_dev(uam_device_of(brick));
    h->clock = uam_device_clock(&h->rd.dev);
    /* The pins a comparator may be routed to (Tn_INT_ROUTE_CAP): the routes wired. */
    h->route_cap = 0;
    for (unsigned n = 0; n < HPET_ROUTES; n++) {
        char nm[16];
        snprintf(nm, sizeof(nm), "route%u", n);
        if (uam_line_npeers(uam_line_of(brick, nm)))
            h->route_cap |= 1u << n;
    }
}

static void hpet_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    hpet *h = from_dev(d);
    uam_state_put_u64(w, h->gen_conf);
    uam_state_put_u64(w, h->isr);
    uam_state_put_u64(w, h->counter_base);
    uam_state_put_u64(w, h->counter_start);
    for (unsigned i = 0; i < UAM_HPET_TIMERS; i++) {
        hpet_timer *t = &h->tm[i];
        uam_state_put_u64(w, t->config);
        uam_state_put_u64(w, t->cmp);
        uam_state_put_u64(w, t->period);
        uam_state_put_u32(w, (uint32_t)t->line);
        uam_state_put_bool(w, t->line_legacy);
        uam_state_put_bool(w, t->level_out);
        uam_state_put_timer(w, &t->t);
    }
}

static void hpet_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    hpet *h = from_dev(d);
    h->gen_conf = uam_state_get_u64(r);
    h->isr = uam_state_get_u64(r);
    h->counter_base = uam_state_get_u64(r);
    h->counter_start = uam_state_get_u64(r);
    for (unsigned i = 0; i < UAM_HPET_TIMERS; i++) {
        hpet_timer *t = &h->tm[i];
        t->config = uam_state_get_u64(r);
        t->cmp = uam_state_get_u64(r);
        t->period = uam_state_get_u64(r);
        t->line = (int)uam_state_get_u32(r);
        t->line_legacy = uam_state_get_bool(r);
        t->level_out = uam_state_get_bool(r);
        uam_state_get_timer(r, &t->t);
    }
    /* The outputs' levels follow the timers' (their receivers restored their own inputs). */
    for (unsigned n = 0; n < HPET_ROUTES; n++)
        h->route[n].level = 0;
    h->legacy[0].level = h->legacy[1].level = 0;
    for (unsigned i = 0; i < UAM_HPET_TIMERS; i++) {
        uam_signal *o = h->tm[i].level_out ? out_of(h, h->tm[i].line, h->tm[i].line_legacy) : NULL;
        if (o)
            o->level = 1;
    }
}

static const uam_device_ops hpet_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "ia-pc,hpet", .seal = hpet_seal,
               .reset = hpet_reset,
               .save = hpet_save, .restore = hpet_restore, .destroy = hpet_destroy,
               .describe = uam_regs_describe },
    .impl_min = 4, .impl_max = 8, .read = hpet_read, .write = hpet_write,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *uam_hpet_create(uam_machine *m, const char *name)
{
    hpet *h = uam_reg_device_new(m, name, sizeof(*h), &hpet_ops, &hpet_table);
    if (!h)
        return NULL;
    for (unsigned i = 0; i < UAM_HPET_TIMERS; i++) {
        h->tm[i].h = h;
        h->tm[i].idx = i;
        h->tm[i].line = -1;
        uam_timer_init(&h->tm[i].t, timer_fired, &h->tm[i]);
    }
    for (unsigned n = 0; n < HPET_ROUTES; n++)
        uam_signal_init(&h->route[n]);
    uam_signal_init(&h->legacy[0]);
    uam_signal_init(&h->legacy[1]);
    uam_line_outs(&h->rd.dev.brick, "route", h->route, HPET_ROUTES);
    uam_line_out(&h->rd.dev.brick, "legacy-irq0", &h->legacy[0]);
    uam_line_out(&h->rd.dev.brick, "legacy-irq8", &h->legacy[1]);
    return &h->rd.dev;
}

bool uam_hpet_legacy(uam_device *d) { return (from_dev(d)->gen_conf & CFG_LEGACY) != 0; }

void uam_hpet_set_vendor(uam_device *dev, uint16_t vendor)
{
    from_dev(dev)->vendor = vendor;
}
