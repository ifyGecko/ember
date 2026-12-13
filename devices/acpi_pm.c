/*
 * acpi_pm.c - ACPI fixed-hardware power-management registers
 * (uam/dev/acpi_pm.h).
 *
 * The PM timer is derived from virtual time. TMR_STS is evaluated lazily from
 * the number of top-bit toggles since it was last cleared; while TMR_EN is
 * set a timer is armed for the next toggle so the SCI is raised on
 * time.
 *
 * The blocks the layout places are a table (uam/regs.h) built for each device: reset,
 * peek, the register listing and the names tools show come from it; offsets that are
 * none of its registers belong to the board's hooks. Every access is served by the
 * device's own ops in front of the table: a driver reads the PM timer in delay loops and
 * the status, enable and GPE registers on every SCI.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/dev/acpi_pm.h"
#include "uam/dev/clock.h"
#include "uam/regs.h"

#define PM1_STS_MASK 0x8731u
#define PM1_EN_MASK  0x0721u
#define PM1_CNT_MASK 0x1C07u
#define SLP_EN       (1u << 13)

enum { BLK_EVT = 1, BLK_CNT = 2, BLK_TMR = 4, BLK_GPE = 8 };

typedef struct acpi_pm {
    uam_reg_device     rd;          /* first: a table device is a device */
    uam_reg_table     *table;       /* this block's (it follows the layout); destroy frees it */
    unsigned           blocks;      /* BLK_*: the blocks the table holds */
    uam_clock         *clock;
    uam_acpi_pm_layout lay;
    uam_acpi_pm_hooks  hooks;
    uam_signal         sci;
    uam_timer          timer;
    uint16_t           pm1_sts, pm1_en, pm1_cnt;
    uint64_t           tmr_epoch;   /* toggle count when TMR_STS was last cleared */
    uint8_t            gpe[16];     /* status half, then enable half */
} acpi_pm;

static acpi_pm *from_dev(uam_device *d) { return UAM_CONTAINER_OF(d, acpi_pm, rd.dev); }

/* The PM timer's input clock now: at the time of the access while one is served, at the
 * clock's now anywhere else. */
static uint64_t cycles(acpi_pm *p)
{
    return uam_clock_cycles(p->clock, uam_device_now(&p->rd.dev), UAM_ACPI_PM_TMR_HZ);
}

static unsigned tmr_bits(const acpi_pm *p) { return p->lay.tmr_32bit ? 32 : 24; }

/* Number of times the timer's top bit has toggled. */
static uint64_t toggles(acpi_pm *p) { return cycles(p) >> (tmr_bits(p) - 1); }

static uint16_t pm1_sts(acpi_pm *p)
{
    uint16_t s = p->pm1_sts;
    if (toggles(p) != p->tmr_epoch)
        s |= UAM_ACPI_PM1_TMR;
    return s;
}

static bool gpe_pending(const acpi_pm *p)
{
    unsigned half = p->lay.gpe0_len / 2;
    for (unsigned i = 0; i < half; i++)
        if (p->gpe[i] & p->gpe[half + i])
            return true;
    return false;
}

static void update(acpi_pm *p)
{
    bool ev = (pm1_sts(p) & p->pm1_en & PM1_EN_MASK) || gpe_pending(p);
    uam_signal_set(&p->sci, (p->pm1_cnt & 1) && ev);
    uam_clock_cancel(p->clock, &p->timer);
    if ((p->pm1_en & UAM_ACPI_PM1_TMR) && !(pm1_sts(p) & UAM_ACPI_PM1_TMR)) {
        uint64_t next = (p->tmr_epoch + 1) << (tmr_bits(p) - 1);
        uam_clock_arm(p->clock, &p->timer, uam_clock_ticks(p->clock, next, UAM_ACPI_PM_TMR_HZ));
    }
}

static void timer_fired(void *ctx) { update(ctx); }

uint32_t uam_acpi_pm_timer(uam_device *d)
{
    acpi_pm *p = from_dev(d);
    uint64_t c = cycles(p);
    return p->lay.tmr_32bit ? (uint32_t)c : (uint32_t)c & 0xFFFFFF;
}

void uam_acpi_pm_event(uam_device *d, uint16_t bits)
{
    acpi_pm *p = from_dev(d);
    p->pm1_sts |= bits & PM1_STS_MASK & ~UAM_ACPI_PM1_TMR;
    update(p);
}

static void gpe_input(void *ctx, unsigned bit, int level)
{
    acpi_pm *p = from_dev(ctx);
    if (bit >= (p->lay.gpe0_len / 2) * 8 || !level)
        return;
    p->gpe[bit / 8] |= (uint8_t)(1u << (bit % 8));
    update(p);
}

/* ---- registers ----------------------------------------------------------- */

static bool in(uint32_t base, uint32_t len, uint64_t off)
{
    return base != UAM_ACPI_PM_ABSENT && off >= base && off < (uint64_t)base + len;
}

static uint64_t bytes_of(uint64_t reg, uint64_t at, unsigned size)
{
    return (reg >> (8 * at)) & uam_mask(size * 8);
}

static uam_status pm_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    acpi_pm *p = from_dev(d);
    const uam_acpi_pm_layout *l = &p->lay;
    if (in(l->pm1_evt, 4, off)) {
        uint32_t evt = pm1_sts(p) | (uint32_t)p->pm1_en << 16;
        *val = bytes_of(evt, off - l->pm1_evt, size);
    } else if (in(l->pm1_cnt, 2, off)) {
        *val = bytes_of(p->pm1_cnt, off - l->pm1_cnt, size);
    } else if (in(l->pm_tmr, 4, off)) {
        *val = bytes_of(uam_acpi_pm_timer(d), off - l->pm_tmr, size);
    } else if (in(l->gpe0, l->gpe0_len, off)) {
        uint64_t v = 0;
        for (unsigned i = 0; i < size && off - l->gpe0 + i < l->gpe0_len; i++)
            v |= (uint64_t)p->gpe[off - l->gpe0 + i] << (8 * i);
        *val = v;
    } else if (p->hooks.read) {
        return p->hooks.read(p->hooks.ctx, off, size, val);
    } else {
        *val = 0;
    }
    return UAM_OK;
}

static uam_status pm_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    acpi_pm *p = from_dev(d);
    const uam_acpi_pm_layout *l = &p->lay;
    if (in(l->pm1_evt, 4, off)) {
        unsigned at = (unsigned)(off - l->pm1_evt);
        uint32_t w = (uint32_t)((v & uam_mask(size * 8)) << (8 * at));
        uint32_t m = (uint32_t)(uam_mask(size * 8) << (8 * at));
        uint16_t clr = (uint16_t)(w & PM1_STS_MASK);
        p->pm1_sts &= (uint16_t)~clr;
        if (clr & UAM_ACPI_PM1_TMR)
            p->tmr_epoch = toggles(p);
        if (m >> 16)
            p->pm1_en = (uint16_t)(((p->pm1_en & ~(m >> 16)) | (w >> 16)) & PM1_EN_MASK);
    } else if (in(l->pm1_cnt, 2, off)) {
        unsigned at = (unsigned)(off - l->pm1_cnt);
        uint16_t w = (uint16_t)((v & uam_mask(size * 8)) << (8 * at));
        uint16_t m = (uint16_t)(uam_mask(size * 8) << (8 * at));
        p->pm1_cnt = (uint16_t)(((p->pm1_cnt & ~m) | (w & m)) & PM1_CNT_MASK);
        if (w & m & SLP_EN) {
            unsigned typ = (p->pm1_cnt >> 10) & 7;
            if (p->hooks.sleep)
                p->hooks.sleep(p->hooks.ctx, typ);
        }
    } else if (in(l->pm_tmr, 4, off)) {
        /* read-only */
    } else if (in(l->gpe0, l->gpe0_len, off)) {
        unsigned half = l->gpe0_len / 2;
        for (unsigned i = 0; i < size && off - l->gpe0 + i < l->gpe0_len; i++) {
            unsigned b = (unsigned)(off - l->gpe0) + i;
            uint8_t x = (uint8_t)(v >> (8 * i));
            if (b < half) p->gpe[b] &= (uint8_t)~x;
            else          p->gpe[b] = x;
        }
    } else if (p->hooks.write) {
        return p->hooks.write(p->hooks.ctx, off, size, v);
    }
    update(p);
    return UAM_OK;
}

/* ---- the table ----------------------------------------------------------- */

static acpi_pm *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, acpi_pm, rd); }

/* PM1_STS with TMR_STS as the timer's toggles give it. */
static uam_status sts_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = pm1_sts(of_rd(rd));
    return UAM_OK;
}

static uam_status tmr_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = uam_acpi_pm_timer(&rd->dev);
    return UAM_OK;
}

/* The board's hooks: offsets of the window that are no register of the table. */
static uam_status other_read(uam_reg_device *rd, const uam_reg *r, unsigned off, uint64_t *val)
{
    (void)r;
    acpi_pm *p = of_rd(rd);
    if (p->hooks.read)
        return p->hooks.read(p->hooks.ctx, off, uam_regs_access_size(rd), val);
    *val = 0;
    return UAM_OK;
}

static uam_status other_write(uam_reg_device *rd, const uam_reg *r, unsigned off, uint64_t old,
                              uint64_t val, uint64_t mask)
{
    (void)r; (void)old; (void)mask;
    acpi_pm *p = of_rd(rd);
    if (p->hooks.write)
        return p->hooks.write(p->hooks.ctx, off, uam_regs_access_size(rd), val);
    return UAM_OK;
}

static const uam_field sts_fields[] = {
    { "TMR_STS", 0, 1 }, { "BM_STS", 4, 1 }, { "GBL_STS", 5, 1 }, { "PWRBTN_STS", 8, 1 },
    { "SLPBTN_STS", 9, 1 }, { "RTC_STS", 10, 1 }, { "WAK_STS", 15, 1 },
};
static const uam_field en_fields[] = {
    { "TMR_EN", 0, 1 }, { "GBL_EN", 5, 1 }, { "PWRBTN_EN", 8, 1 }, { "SLPBTN_EN", 9, 1 },
    { "RTC_EN", 10, 1 },
};
static const uam_field cnt_fields[] = {
    { "SCI_EN", 0, 1 }, { "BM_RLD", 1, 1 }, { "GBL_RLS", 2, 1 }, { "SLP_TYP", 10, 3 },
    { "SLP_EN", 13, 1 },
};
static const uam_field tmr24_fields[] = { { "TMR_VAL", 0, 24 } };
static const uam_field tmr32_fields[] = { { "TMR_VAL", 0, 32 } };

static void pm_reset_hook(uam_reg_device *rd, uam_reset_kind kind);

static bool meets(uint32_t a, uint32_t alen, uint32_t b, uint32_t blen)
{
    return (uint64_t)a < (uint64_t)b + blen && (uint64_t)b < (uint64_t)a + alen;
}

/* The table of the blocks the layout places, in the order the ops decode them. A block
 * that meets one before it (a layout whose blocks overlap) is left out: the ops still
 * decode it as before, only its names and peek are missing. Reset: every register 0.
 * NULL when there is none (*none set) or no memory. */
static uam_reg_table *table_new(const uam_acpi_pm_layout *l, unsigned *blocks, bool *none)
{
    const uint32_t at[4] = { l->pm1_evt, l->pm1_cnt, l->pm_tmr, l->gpe0 };
    const uint32_t len[4] = { 4, 2, 4, l->gpe0_len };
    unsigned have = 0;
    for (unsigned b = 0; b < 4; b++) {
        if (at[b] == UAM_ACPI_PM_ABSENT || len[b] < 2)
            continue;
        bool free_ = true;
        for (unsigned q = 0; q < b; q++)
            if ((have >> q & 1) && meets(at[q], len[q], at[b], len[b]))
                free_ = false;
        if (free_)
            have |= 1u << b;
    }
    *blocks = have;
    *none = !have;
    if (!have)
        return NULL;
    uam_reg_table *t = calloc(1, sizeof(*t) + 6 * sizeof(uam_reg));
    if (!t)
        return NULL;
    uam_reg *r = (uam_reg *)(t + 1);
    unsigned n = 0;
    if (have & BLK_EVT) {
        r[n++] = (uam_reg){ .name = "PM1_STS", .off = l->pm1_evt, .width = 2,
                            UAM_REG_AT(acpi_pm, pm1_sts), .w1c = PM1_STS_MASK,
                            .flags = UAM_REG_PURE, .read = sts_read, .fields = sts_fields,
                            .nfields = 7 };
        r[n++] = (uam_reg){ .name = "PM1_EN", .off = l->pm1_evt + 2, .width = 2,
                            UAM_REG_AT(acpi_pm, pm1_en), .wmask = PM1_EN_MASK,
                            .fields = en_fields, .nfields = 5 };
    }
    if (have & BLK_CNT)
        r[n++] = (uam_reg){ .name = "PM1_CNT", .off = l->pm1_cnt, .width = 2,
                            UAM_REG_AT(acpi_pm, pm1_cnt), .wmask = PM1_CNT_MASK,
                            .fields = cnt_fields, .nfields = 5 };
    if (have & BLK_TMR)
        r[n++] = (uam_reg){ .name = "PM_TMR", .off = l->pm_tmr, .width = 4,
                            .flags = UAM_REG_RD | UAM_REG_PURE, .read = tmr_read,
                            .fields = l->tmr_32bit ? tmr32_fields : tmr24_fields,
                            .nfields = 1 };
    if (have & BLK_GPE) {
        const unsigned half = l->gpe0_len / 2;
        r[n++] = (uam_reg){ .name = "GPE0_STS", .off = l->gpe0, .width = 1,
                            .count = (uint16_t)half, .stride = 1,
                            UAM_REG_ARRAY_AT(acpi_pm, gpe), .w1c = 0xFF };
        r[n++] = (uam_reg){ .name = "GPE0_EN", .off = l->gpe0 + half, .width = 1,
                            .count = (uint16_t)half, .stride = 1, .store = UAM_REG_INT,
                            .at = offsetof(acpi_pm, gpe) + half, .swidth = 1, .wmask = 0xFF };
    }
    t->name = "acpi-pm";
    t->regs = r;
    t->nregs = (uint16_t)n;
    t->unlisted = UAM_REGS_OTHER;
    t->other_read = other_read;
    t->other_write = other_write;
    t->reset = pm_reset_hook;
    return t;
}

/* After the table's values: what it does not hold (the blocks the layout leaves out are
 * cleared all the same), then the timer's status starts over and the SCI follows. */
static void pm_reset_rest(acpi_pm *p)
{
    if (!(p->blocks & BLK_EVT))
        p->pm1_sts = p->pm1_en = 0;
    if (!(p->blocks & BLK_CNT))
        p->pm1_cnt = 0;
    const unsigned in_table = (p->blocks & BLK_GPE) ? p->lay.gpe0_len : 0;
    memset(p->gpe + in_table, 0, sizeof(p->gpe) - in_table);
    p->tmr_epoch = toggles(p);
    update(p);
}

static void pm_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    pm_reset_rest(of_rd(rd));
}

/* A layout that places no block: no table. */
static void pm_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    pm_reset_rest(from_dev(uam_device_of(brick)));
}

static void pm_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    acpi_pm *p = from_dev(d);
    free(p->table);
    if (p->clock)   /* no clock: never sealed, never armed */
        uam_clock_cancel(p->clock, &p->timer);
}

/* The PM timer counts on the device's clock: its machine's unless the board set another. */
static void pm_seal(uam_brick *brick)
{
    from_dev(uam_device_of(brick))->clock = uam_device_clock(uam_device_of(brick));
}

static void pm_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    acpi_pm *p = from_dev(d);
    uam_state_put_u16(w, p->pm1_sts);
    uam_state_put_u16(w, p->pm1_en);
    uam_state_put_u16(w, p->pm1_cnt);
    uam_state_put_u64(w, p->tmr_epoch);
    uam_state_put_bytes(w, p->gpe, sizeof(p->gpe));
    uam_state_put_timer(w, &p->timer);
    uam_state_put_signal(w, &p->sci);
}

static void pm_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    acpi_pm *p = from_dev(d);
    p->pm1_sts = uam_state_get_u16(r);
    p->pm1_en = uam_state_get_u16(r);
    p->pm1_cnt = uam_state_get_u16(r);
    p->tmr_epoch = uam_state_get_u64(r);
    uam_state_get_bytes(r, p->gpe, sizeof(p->gpe));
    uam_state_get_timer(r, &p->timer);
    uam_state_get_signal(r, &p->sci);
}

static const uam_device_ops pm_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "acpi,pm-registers", .seal = pm_seal,
               .reset = uam_regs_reset,
               .save = pm_save, .restore = pm_restore, .destroy = pm_destroy,
               .describe = uam_regs_describe },
    .read = pm_read, .write = pm_write, .peek = uam_regs_peek, .regs = uam_regs_view,
};
/* A layout that places no block (every offset the board's): no table. */
static const uam_device_ops pm_plain_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "acpi,pm-registers", .seal = pm_seal,
               .reset = pm_reset,
               .save = pm_save, .restore = pm_restore, .destroy = pm_destroy },
    .read = pm_read, .write = pm_write,
};

uam_device *uam_acpi_pm_create(uam_machine *m, const char *name, const uam_acpi_pm_layout *layout,
                               const uam_acpi_pm_hooks *hooks)
{
    if (layout->gpe0 != UAM_ACPI_PM_ABSENT && (layout->gpe0_len > 16 || (layout->gpe0_len & 1))) {
        uam_log(UAM_LOG_ERROR, "acpi-pm", "%s: a GPE0 block of %u bytes (an even number up to 16)",
                name ? name : "", (unsigned)layout->gpe0_len);
        return NULL;
    }
    uam_acpi_pm_layout lay = *layout;
    if (lay.gpe0 == UAM_ACPI_PM_ABSENT)
        lay.gpe0_len = 0;
    unsigned blocks = 0;
    bool none = false;
    uam_reg_table *t = table_new(&lay, &blocks, &none);
    if (!t && !none)
        return NULL;
    acpi_pm *p = t ? uam_reg_device_new(m, name, sizeof(*p), &pm_ops, t)
                   : uam_device_new(m, name, sizeof(*p), &pm_plain_ops);
    if (!p) {
        free(t);
        return NULL;
    }
    p->table = t;
    p->blocks = blocks;
    p->lay = lay;
    if (hooks)
        p->hooks = *hooks;
    uam_signal_init(&p->sci);
    uam_line_out(&p->rd.dev.brick, "sci", &p->sci);
    uam_line_ins(&p->rd.dev.brick, "gpe", gpe_input, &p->rd.dev, 0, (p->lay.gpe0_len / 2) * 8);
    uam_timer_init(&p->timer, timer_fired, p);
    return &p->rd.dev;
}
