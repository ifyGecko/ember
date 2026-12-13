/*
 * soc_timer.c - <SoC> timer @ phys 0x........: a free-running 32-bit up-counter with one
 * compare-match interrupt. Driver: sysClkInt 0x........ acks STATUS, adds the period to
 * COMPARE. The counter is derived from virtual time, so it never needs ticking: ember
 * fires its timer at the exact tick the match happens.
 */
#include <stddef.h>
#include <stdlib.h>

#include "uam/clock.h"
#include "uam/regs.h"

#include "soc_timer.h"

#define  CTRL_IRQ_EN  (1u << 1)
#define  ST_MATCH     (1u << 0)

typedef struct soc_timer {
    uam_reg_device rd;          /* FIRST member: a register-table device is a device */
    uam_clock  *clock;
    uam_signal  irq;
    uam_timer   match;          /* initialised once at create, re-armed, never re-initialised */
    uint64_t    ticks_per_count;
    uint64_t    base;           /* tick at which COUNT was 0 */
    uint32_t    compare, ctrl, status;   /* the registers' values: the table points at them */
} soc_timer;

static soc_timer *to_timer(uam_device *d) { return UAM_CONTAINER_OF(d, soc_timer, rd.dev); }
static soc_timer *of_rd(uam_reg_device *rd) { return UAM_CONTAINER_OF(rd, soc_timer, rd); }

/* COUNT at the time the device acts: the access's while it serves one (uam_device_now). */
static uint64_t count64(soc_timer *t)
{
    return (uam_device_now(&t->rd.dev) - t->base) / t->ticks_per_count;
}

static void update(soc_timer *t)
{
    uam_signal_set(&t->irq, (t->status & ST_MATCH) && (t->ctrl & CTRL_IRQ_EN));
}

/* Arm the wake-up for the next COUNT == COMPARE (modulo 2^32). */
static void arm(soc_timer *t)
{
    uint64_t c = count64(t);
    uint32_t delta = t->compare - (uint32_t)c;
    uint64_t steps = delta ? delta : UINT64_C(1) << 32;
    uam_clock_arm(t->clock, &t->match, t->base + (c + steps) * t->ticks_per_count);
}

/* One-shot: the driver re-programs COMPARE for the next tick. The hardware would match
 * again after a full wrap, but an armed timer lets an idle hart skip ahead to it; re-arming
 * here would turn "interrupt not wired" into a stall that ember only ends after --max-stall
 * timer events (exit 128, livelock) instead of an immediate, clean deadlock (exit 125). */
static void match_fired(void *ctx)
{
    soc_timer *t = ctx;
    t->status |= ST_MATCH;
    update(t);
}

/* ---- the registers: a table, and a callback where an access does more than store ---- */

/* COUNT: computed, not stored. PURE: reading it changes nothing, so a debugger may too. */
static uam_status count_read(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t *val)
{
    (void)r; (void)i;
    *val = (uint32_t)count64(of_rd(rd));
    return UAM_OK;
}

/* COMPARE: the library has stored the new value; re-arm for it. */
static uam_status compare_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                                uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    arm(of_rd(rd));
    update(of_rd(rd));
    return UAM_OK;
}

/* CTRL and STATUS: stored (STATUS: a written 1 clears, w1c); the line follows. */
static uam_status line_write(uam_reg_device *rd, const uam_reg *r, unsigned i, uint64_t old,
                             uint64_t val, uint64_t mask)
{
    (void)r; (void)i; (void)old; (void)val; (void)mask;
    update(of_rd(rd));
    return UAM_OK;
}

static const uam_field ctrl_fields[] = { { "IRQ_EN", 1, 1 } };
static const uam_field status_fields[] = { { "MATCH", 0, 1 } };

static const uam_reg timer_regs[] = {
    { .name = "COUNT", .off = 0x0, .width = 4, .flags = UAM_REG_PURE, .read = count_read },
    { .name = "COMPARE", .off = 0x4, .width = 4, UAM_REG_AT(soc_timer, compare),
      .reset = 0xFFFFFFFFu, .wmask = 0xFFFFFFFFu, .write = compare_write },
    { .name = "CTRL", .off = 0x8, .width = 4, UAM_REG_AT(soc_timer, ctrl),
      .wmask = 0xFFFFFFFFu, .write = line_write, .fields = ctrl_fields, .nfields = 1 },
    { .name = "STATUS", .off = 0xc, .width = 4, UAM_REG_AT(soc_timer, status),
      .w1c = 0xFFFFFFFFu, .write = line_write, .fields = status_fields, .nfields = 1 },
};

/* Reset: the table sets every register to its .reset (0 unless given), then this runs. */
static void timer_reset_hook(uam_reg_device *rd, uam_reset_kind kind)
{
    (void)kind;
    soc_timer *t = of_rd(rd);
    t->base = uam_clock_now(t->clock);
    uam_clock_cancel(t->clock, &t->match);   /* nothing armed until the guest asks */
    update(t);
}

/* Offsets no register covers read 0 and ignore writes (UAM_REGS_RAZ_WI, the default). */
static const uam_reg_table timer_table = {
    .name = "soc-timer", .regs = timer_regs, .nregs = 4, .reset = timer_reset_hook,
};

static void timer_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    soc_timer *t = to_timer(d);
    if (t->clock)   /* no clock: never sealed, never armed */
        uam_clock_cancel(t->clock, &t->match);
}

/* Sealing: the timer counts on the device's clock (its machine's unless the board set
 * another). Nothing runs before it: the first reset comes after. */
static void timer_seal(uam_brick *brick)
{
    to_timer(uam_device_of(brick))->clock = uam_device_clock(uam_device_of(brick));
}

/* Snapshots: the time base is an absolute tick and virtual time is restored with the
 * machine, so COUNT carries on exactly. The armed timer must be saved by its owner (taking
 * a snapshot fails otherwise); restore re-arms it in its original order among ties. */
static void timer_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    soc_timer *t = to_timer(d);
    uam_state_put_u64(w, t->base);
    uam_state_put_u32(w, t->compare);
    uam_state_put_u32(w, t->ctrl);
    uam_state_put_u32(w, t->status);
    uam_state_put_timer(w, &t->match);
    uam_state_put_signal(w, &t->irq);
}

static void timer_restore(uam_brick *brick, uam_state_reader *r)
{
    uam_device *d = uam_device_of(brick);
    soc_timer *t = to_timer(d);
    t->base = uam_state_get_u64(r);
    t->compare = uam_state_get_u32(r);
    t->ctrl = uam_state_get_u32(r);
    t->status = uam_state_get_u32(r);
    uam_state_get_timer(r, &t->match);
    uam_state_get_signal(r, &t->irq);
}

/* The library's ops serve the accesses, reset, peek and the names; the save and restore
 * stay the device's own: the time base and the armed timer are not registers. */
static const uam_device_ops soc_timer_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "soc-timer", .seal = timer_seal,
               .reset = uam_regs_reset, .save = timer_save, .restore = timer_restore,
               .describe = uam_regs_describe, .destroy = timer_destroy },
    .endian = UAM_ACC_BE, .impl_min = 4, .impl_max = 4,
    .read = uam_regs_read, .write = uam_regs_write, .write_masked = uam_regs_write_masked,
    .peek = uam_regs_peek, .regs = uam_regs_view,
};

uam_device *soc_timer_create(uam_machine *m, const char *name, uint64_t ticks_per_count)
{
    soc_timer *t = uam_reg_device_new(m, name, sizeof(*t), &soc_timer_ops, &timer_table);
    if (!t)
        return NULL;
    t->ticks_per_count = ticks_per_count ? ticks_per_count : 1;
    uam_signal_init(&t->irq);
    uam_timer_init(&t->match, match_fired, t);
    uam_line_out(&t->rd.dev.brick, "irq", &t->irq);
    return &t->rd.dev;
}
