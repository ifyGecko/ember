/*
 * lapic.c - x86 local APIC, xAPIC MMIO interface (uam/dev/apic.h).
 *
 * Implemented: ID, version, TPR/PPR, EOI (with the EOI broadcast for
 * level-triggered vectors), LDR/DFR, SVR, ISR/TMR/IRR, ESR, ICR (fixed IPIs
 * and NMIs; through an APIC bus to every processor, with INIT and startup
 * IPIs), the LVT with the timer in one-shot and periodic mode, and LINT0
 * and LINT1. While the APIC is disabled in IA32_APIC_BASE or in the SVR,
 * LINT0 and LINT1 act as the processor's INTR and NMI pins, so 8259
 * interrupts reach the processor before firmware programs virtual-wire mode.
 * x2APIC mode serves the same registers as MSRs (32-bit ID, derived LDR, a
 * 64-bit ICR, SELF IPI), and the timer's TSC-deadline mode arms on
 * IA32_TSC_DEADLINE. Not implemented: the thermal/performance/CMCI sources,
 * arbitration and logical-destination filtering.
 *
 * Register names for tools: a names-only table (uam/regs.h, UAM_REGS_DESCRIBE) through the
 * `regs` op of the register page, the per-processor window (the same names: which APIC
 * an access reaches is the accessing hart's, not named), the x2APIC MSR view and the
 * TSC-deadline MSR. The decode below does not use them.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/dev/apic.h"
#include "uam/dev/clock.h"
#include "uam/dev/pci.h"
#include "uam/port.h"
#include "uam/regs.h"

enum {
    R_ID = 0x02, R_VER = 0x03, R_TPR = 0x08, R_APR = 0x09, R_PPR = 0x0A, R_EOI = 0x0B,
    R_RRD = 0x0C, R_LDR = 0x0D, R_DFR = 0x0E, R_SVR = 0x0F, R_ISR = 0x10, R_TMR = 0x18,
    R_IRR = 0x20, R_ESR = 0x28, R_CMCI = 0x2F, R_ICR_LO = 0x30, R_ICR_HI = 0x31,
    R_LVT_TIMER = 0x32, R_LVT_THERM = 0x33, R_LVT_PERF = 0x34, R_LVT_LINT0 = 0x35,
    R_LVT_LINT1 = 0x36, R_LVT_ERR = 0x37, R_TIMER_INIT = 0x38, R_TIMER_CUR = 0x39,
    R_TIMER_DIV = 0x3E, R_SELF_IPI = 0x3F,
};
enum { TMODE_ONESHOT = 0, TMODE_PERIODIC = 1, TMODE_DEADLINE = 2 };
#define LVT_MASKED (1u << 16)
#define LVT_LEVEL  (1u << 15)
#define SVR_ENABLE (1u << 8)

enum { LVT_TIMER = 0, LVT_THERM, LVT_PERF, LVT_LINT0, LVT_LINT1, LVT_ERR, LVT_CMCI, N_LVT };

typedef struct lapic {
    uam_device dev;
    uam_clock *clock;
    uint64_t   bus_hz;
    uam_signal intr, nmi, smi, init;
    struct uam_apic_bus *bus;
    uam_port_notify_ref startup;   /* ports "startup", "tsc", "extint", "eoi" */
    uam_port_value_ref  tsc;
    uam_port_irq_ack_ref extint;
    uam_port_notify_ref eoi_port;
    uam_timer  timer;
    bool       hw_enabled;
    uint8_t    id;
    uint32_t   tpr, ldr, dfr, svr, esr, icr_lo, icr_hi;
    uint32_t   lvt[N_LVT];
    uint32_t   irr[8], isr[8], tmr[8];
    uint32_t   timer_init, timer_div;
    uint64_t   timer_start;     /* bus cycle the count (re)started */
    bool       timer_running;
    bool       x2apic;
    uint64_t   deadline;        /* IA32_TSC_DEADLINE, 0 = disarmed */
    bool       lint[2];         /* pin levels */
    uam_device x2apic_msrs;     /* the register views of its MSRs (uam_lapic_x2apic_msrs, */
    uam_device deadline_msr;    /* uam_lapic_tsc_deadline_msr) */
} lapic;

const uam_port_type uam_apic_port_msg = { .name = "apic-msg", .flags = UAM_PORT_MANY };

static lapic *from_dev(uam_device *d) { return UAM_CONTAINER_OF(d, lapic, dev); }

static bool sw_enabled(const lapic *a) { return (a->svr & SVR_ENABLE) != 0; }
static bool enabled(const lapic *a)    { return a->hw_enabled && sw_enabled(a); }

static int highest_bit(const uint32_t v[8])
{
    for (int i = 7; i >= 0; i--)
        if (v[i])
            return i * 32 + 31 - __builtin_clz(v[i]);
    return -1;
}

static bool test_bit(const uint32_t v[8], unsigned n) { return (v[n >> 5] >> (n & 31)) & 1; }
static void set_bit(uint32_t v[8], unsigned n)        { v[n >> 5] |= 1u << (n & 31); }
static void clear_bit(uint32_t v[8], unsigned n)      { v[n >> 5] &= ~(1u << (n & 31)); }

static uint32_t ppr(const lapic *a)
{
    int isrv = highest_bit(a->isr);
    uint32_t isr_class = isrv < 0 ? 0 : (uint32_t)isrv & 0xF0;
    return (a->tpr & 0xF0) >= isr_class ? a->tpr & 0xFF : isr_class;
}

/* The vector the processor would take, or -1. */
static int deliverable(const lapic *a)
{
    int v = highest_bit(a->irr);
    if (v < 0 || ((uint32_t)v & 0xF0) <= (ppr(a) & 0xF0))
        return -1;
    return v;
}

/* LINT0 passes the 8259 straight to INTR. */
static bool lint0_extint(const lapic *a)
{
    if (!enabled(a))
        return true;
    uint32_t l = a->lvt[LVT_LINT0];
    return !(l & LVT_MASKED) && ((l >> 8) & 7) == UAM_APIC_EXTINT;
}

static void update(lapic *a)
{
    bool ext = lint0_extint(a) && a->lint[0];
    uam_signal_set(&a->intr, ext || deliverable(a) >= 0);
}

static void accept(lapic *a, uint8_t vector, bool level)
{
    if (vector < 16) {
        a->esr |= 1u << 6;   /* received illegal vector */
        return;
    }
    set_bit(a->irr, vector);
    if (level) set_bit(a->tmr, vector);
    else       clear_bit(a->tmr, vector);
    update(a);
}

static void pulse(uam_signal *s)
{
    uam_signal_set(s, 0);
    uam_signal_set(s, 1);
    uam_signal_set(s, 0);
}

static void lapic_deliver(void *ctx, uint8_t vector, unsigned mode, bool level, uint8_t dest,
                          bool logical);

/* The ports "msg" and "msi" of a local APIC without a bus: every message is its own. */
static void lapic_msi(void *ctx, uint64_t addr, uint32_t data)
{
    if ((addr >> 20) != 0xFEE)
        return;
    lapic_deliver(ctx, (uint8_t)data, (data >> 8) & 7, (data >> 15) & 1,
                  (uint8_t)(addr >> 12), (addr >> 2) & 1);
}

static void lapic_deliver(void *ctx, uint8_t vector, unsigned mode, bool level, uint8_t dest,
                          bool logical)
{
    lapic *a = from_dev(ctx);
    (void)dest; (void)logical;   /* one processor: every message is for us */
    switch (mode) {
    case UAM_APIC_FIXED: case UAM_APIC_LOWEST:
        if (enabled(a))
            accept(a, vector, level);
        break;
    case UAM_APIC_NMI:
        pulse(&a->nmi);
        break;
    case UAM_APIC_SMI:
        pulse(&a->smi);
        break;
    case UAM_APIC_EXTINT:
        update(a);
        break;
    case UAM_APIC_INIT:                /* INIT de-asserts never reach here */
        pulse(&a->init);
        break;
    case UAM_APIC_SIPI:
        if (uam_port_joined(&a->startup.ref))
            uam_port_call_notify(&a->startup, vector);
        break;
    default:
        break;
    }
}

/* An LVT entry fires (timer, LINT pins). */
static void lvt_fire(lapic *a, unsigned idx)
{
    uint32_t l = a->lvt[idx];
    if (!enabled(a) || (l & LVT_MASKED))
        return;
    unsigned mode = (l >> 8) & 7;
    if (idx == LVT_TIMER)
        mode = UAM_APIC_FIXED;
    switch (mode) {
    case UAM_APIC_FIXED:
        accept(a, (uint8_t)l, idx == LVT_LINT0 || idx == LVT_LINT1 ? (l & LVT_LEVEL) != 0 : false);
        break;
    case UAM_APIC_NMI:
        pulse(&a->nmi);
        break;
    case UAM_APIC_SMI:
        pulse(&a->smi);
        break;
    default:
        update(a);
        break;
    }
}

static void lint_input(void *ctx, unsigned pin, int level)
{
    lapic *a = from_dev(ctx);
    if (pin > 1)
        return;
    bool rising = level && !a->lint[pin];
    a->lint[pin] = level != 0;
    if (!enabled(a)) {
        if (pin == 1 && rising)
            pulse(&a->nmi);   /* the processor's NMI pin */
        update(a);
        return;
    }
    if (pin == 0 && lint0_extint(a)) {
        update(a);
        return;
    }
    uint32_t l = a->lvt[pin ? LVT_LINT1 : LVT_LINT0];
    if (rising || ((l & LVT_LEVEL) && level))
        lvt_fire(a, pin ? LVT_LINT1 : LVT_LINT0);
}

/* The port "inta": the processor's acknowledge cycle. */
static uint32_t lapic_inta(void *ctx, unsigned arg)
{
    (void)arg;
    lapic *a = ctx;
    int v = deliverable(a);
    if (v >= 0) {
        clear_bit(a->irr, (unsigned)v);
        set_bit(a->isr, (unsigned)v);
        update(a);
        return (uint32_t)v;
    }
    if (lint0_extint(a) && a->lint[0] && uam_port_joined(&a->extint.ref)) {
        uint32_t ev = uam_port_call_ack(&a->extint, 0);
        update(a);
        return ev;
    }
    update(a);
    return a->svr & 0xFF;   /* spurious */
}

static const uam_port_irq_ack_ops inta_ops = { .ack = lapic_inta };
static const uam_apic_port_msg_ops msg_ops = { .deliver = lapic_deliver };
static const uam_pci_port_msi_ops msi_ops = { .msi = lapic_msi };

static void eoi(lapic *a)
{
    int v = highest_bit(a->isr);
    if (v < 0)
        return;
    clear_bit(a->isr, (unsigned)v);
    if (test_bit(a->tmr, (unsigned)v) && !(a->svr & (1u << 12)) && uam_port_joined(&a->eoi_port.ref))
        uam_port_call_notify(&a->eoi_port, (uint8_t)v);
    update(a);
}

/* ---- timer --------------------------------------------------------------- */

static unsigned divisor(const lapic *a)
{
    unsigned v = (a->timer_div & 3) | ((a->timer_div & 8) >> 1);
    return 1u << ((v + 1) & 7);
}

/* The APIC bus clock now: at the time of the access while one is served, at the clock's
 * now in the timer's callback (uam_device_now). */
static uint64_t bus_now(lapic *a)
{
    return uam_clock_cycles(a->clock, uam_device_now(&a->dev), a->bus_hz);
}

static unsigned timer_mode(const lapic *a) { return (a->lvt[LVT_TIMER] >> 17) & 3; }

static uint64_t tsc_now(lapic *a)
{
    return uam_port_joined(&a->tsc.ref) ? uam_port_call_read(&a->tsc) : uam_device_now(&a->dev);
}

static uint32_t timer_current(lapic *a)
{
    if (!a->timer_running || !a->timer_init || timer_mode(a) == TMODE_DEADLINE)
        return 0;
    uint64_t counts = (bus_now(a) - a->timer_start) / divisor(a);
    bool periodic = timer_mode(a) == TMODE_PERIODIC;
    if (periodic)
        return a->timer_init - (uint32_t)(counts % a->timer_init);
    return counts >= a->timer_init ? 0 : a->timer_init - (uint32_t)counts;
}

static void arm_timer(lapic *a)
{
    uam_clock_cancel(a->clock, &a->timer);
    if (timer_mode(a) == TMODE_DEADLINE) {
        if (!a->deadline)
            return;
        uint64_t now = uam_device_now(&a->dev), tsc = tsc_now(a);
        uint64_t wait = a->deadline > tsc ? a->deadline - tsc : 0;   /* the TSC counts ticks */
        uam_clock_arm(a->clock, &a->timer, wait > UINT64_MAX - now ? UINT64_MAX : now + wait);
        return;
    }
    if (!a->timer_running || !a->timer_init)
        return;
    uint64_t period = (uint64_t)a->timer_init * divisor(a);
    uint64_t done = bus_now(a) - a->timer_start;
    uint64_t next = a->timer_start + (done / period + 1) * period;
    uam_clock_arm(a->clock, &a->timer, uam_clock_ticks(a->clock, next, a->bus_hz));
}

static void timer_fired(void *ctx)
{
    lapic *a = ctx;
    if (timer_mode(a) == TMODE_DEADLINE) {
        a->deadline = 0;
        lvt_fire(a, LVT_TIMER);
        return;
    }
    bool periodic = timer_mode(a) == TMODE_PERIODIC;
    lvt_fire(a, LVT_TIMER);
    if (periodic)
        arm_timer(a);
    else
        a->timer_running = false;
}

/* ---- registers ----------------------------------------------------------- */

static uint32_t lvt_mask(unsigned idx)
{
    switch (idx) {
    case LVT_TIMER: return 0x000710FF;   /* vector, mask, mode (2 bits) */
    case LVT_LINT0: case LVT_LINT1: return 0x0001A7FF;
    case LVT_ERR:   return 0x000100FF;
    default:        return 0x000107FF;
    }
}

static int lvt_index(unsigned r)
{
    if (r == R_CMCI) return LVT_CMCI;
    if (r >= R_LVT_TIMER && r <= R_LVT_ERR) return (int)(r - R_LVT_TIMER);
    return -1;
}

static uint32_t reg_read(lapic *a, unsigned r)
{
    int li = lvt_index(r);
    if (li >= 0)
        return a->lvt[li] | (sw_enabled(a) ? 0 : LVT_MASKED);
    if (r >= R_ISR && r < R_ISR + 8) return a->isr[r - R_ISR];
    if (r >= R_TMR && r < R_TMR + 8) return a->tmr[r - R_TMR];
    if (r >= R_IRR && r < R_IRR + 8) return a->irr[r - R_IRR];
    switch (r) {
    case R_ID:         return a->x2apic ? a->id : (uint32_t)a->id << 24;
    case R_VER:        return 0x00050014;   /* 6 LVT entries (CMCI not counted), version 0x14 */
    case R_TPR:        return a->tpr;
    case R_APR:        return 0;
    case R_PPR:        return ppr(a);
    case R_LDR:        return a->x2apic ? ((uint32_t)(a->id >> 4) << 16) | (1u << (a->id & 0xF))
                                    : a->ldr;
    case R_DFR:        return a->dfr;
    case R_SVR:        return a->svr;
    case R_ESR:        return a->esr;
    case R_ICR_LO:     return a->icr_lo & ~(1u << 12);   /* delivery is immediate */
    case R_ICR_HI:     return a->icr_hi;
    case R_TIMER_INIT: return a->timer_init;
    case R_TIMER_CUR:  return timer_current(a);
    case R_TIMER_DIV:  return a->timer_div;
    default:           return 0;
    }
}

static void bus_ipi(struct uam_apic_bus *bus, lapic *src, uint32_t icr_lo, uint32_t dest);

static void send_ipi(lapic *a)
{
    if (a->bus) {
        bus_ipi(a->bus, a, a->icr_lo, a->x2apic ? a->icr_hi : a->icr_hi >> 24);
        return;
    }
    unsigned mode = (a->icr_lo >> 8) & 7, shorthand = (a->icr_lo >> 18) & 3;
    uint32_t dest = a->x2apic ? a->icr_hi : a->icr_hi >> 24;
    uint32_t bcast = a->x2apic ? 0xFFFFFFFFu : 0xFF;
    bool to_self = shorthand == 1 || shorthand == 2 ||
                   (shorthand == 0 && (dest == a->id || dest == bcast));
    if (!to_self || mode == UAM_APIC_SIPI || (mode == UAM_APIC_INIT && !((a->icr_lo >> 14) & 1)))
        return;
    lapic_deliver(&a->dev, (uint8_t)a->icr_lo, mode, false, (uint8_t)dest, false);
}

static void reg_write(lapic *a, unsigned r, uint32_t v)
{
    int li = lvt_index(r);
    if (li >= 0) {
        unsigned old_mode = timer_mode(a);
        a->lvt[li] = v & lvt_mask((unsigned)li);
        if (!sw_enabled(a))
            a->lvt[li] |= LVT_MASKED;
        if (li == LVT_TIMER) {
            if (timer_mode(a) == 3 || (timer_mode(a) == TMODE_DEADLINE && !uam_port_joined(&a->tsc.ref)))
                a->lvt[li] &= ~(3u << 17);              /* reserved: one-shot */
            if (timer_mode(a) != old_mode) {            /* a mode change disarms */
                a->deadline = 0;
                a->timer_running = false;
                a->timer_init = 0;
            }
            arm_timer(a);
        }
        update(a);
        return;
    }
    switch (r) {
    case R_TPR: a->tpr = v & 0xFF; update(a); break;
    case R_EOI: eoi(a); break;
    case R_LDR: a->ldr = v & 0xFF000000u; break;
    case R_DFR: a->dfr = v | 0x0FFFFFFFu; break;
    case R_SVR:
        a->svr = v & 0x11FF;
        if (!sw_enabled(a))
            for (unsigned i = 0; i < N_LVT; i++)
                a->lvt[i] |= LVT_MASKED;
        update(a);
        break;
    case R_ESR: a->esr = 0; break;
    case R_ICR_HI: a->icr_hi = v & 0xFF000000u; break;
    case R_SELF_IPI: break;                            /* x2APIC only */
    case R_ICR_LO: a->icr_lo = v & 0x000CDFFF; send_ipi(a); break;
    case R_TIMER_INIT:
        if (timer_mode(a) == TMODE_DEADLINE)
            break;                                     /* ignored in TSC-deadline mode */
        a->timer_init = v;
        a->timer_start = bus_now(a);
        a->timer_running = v != 0;
        arm_timer(a);
        break;
    case R_TIMER_DIV: {
        uint32_t cur = timer_current(a);
        a->timer_div = v & 0xB;
        /* keep the current count: restart from it at the new rate */
        if (a->timer_running && a->timer_init) {
            uint64_t done = (uint64_t)(a->timer_init - cur) * divisor(a);
            a->timer_start = bus_now(a) - done;
            arm_timer(a);
        }
        break;
    }
    default: break;
    }
}

static uam_status lapic_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    lapic *a = from_dev(d);
    *val = (off & 0xF) ? 0 : reg_read(a, (unsigned)(off >> 4) & 0xFF);
    return UAM_OK;
}

static uam_status lapic_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)size;
    lapic *a = from_dev(d);
    if (!(off & 0xF))
        reg_write(a, (unsigned)(off >> 4) & 0xFF, (uint32_t)v);
    return UAM_OK;
}

static void lapic_reset(uam_brick *brick, uam_reset_kind kind)
{
    uam_device *d = uam_device_of(brick);
    (void)kind;
    lapic *a = from_dev(d);
    bool lint0 = a->lint[0], lint1 = a->lint[1];
    a->tpr = a->ldr = a->esr = a->icr_lo = a->icr_hi = 0;
    a->dfr = 0xFFFFFFFFu;
    a->svr = 0xFF;
    for (unsigned i = 0; i < N_LVT; i++)
        a->lvt[i] = LVT_MASKED;
    memset(a->irr, 0, sizeof(a->irr));
    memset(a->isr, 0, sizeof(a->isr));
    memset(a->tmr, 0, sizeof(a->tmr));
    a->timer_init = a->timer_div = 0;
    a->timer_running = false;
    a->deadline = 0;
    a->x2apic = false;
    a->hw_enabled = true;
    a->lint[0] = lint0;
    a->lint[1] = lint1;
    uam_clock_cancel(a->clock, &a->timer);
    update(a);
}

static void lapic_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    lapic *a = from_dev(d);
    if (a->clock)   /* no clock: never sealed, never armed */
        uam_clock_cancel(a->clock, &a->timer);
}

/* The timer counts on the device's clock: its machine's unless the board set another. */
static void lapic_seal(uam_brick *brick)
{
    from_dev(uam_device_of(brick))->clock = uam_device_clock(uam_device_of(brick));
}

static void lapic_save(uam_brick *brick, uam_state_writer *w)
{
    uam_device *d = uam_device_of(brick);
    lapic *a = from_dev(d);
    const uint32_t r[] = { a->tpr, a->ldr, a->dfr, a->svr, a->esr, a->icr_lo, a->icr_hi,
                           a->timer_init, a->timer_div };
    for (size_t i = 0; i < UAM_ARRAY_LEN(r); i++) uam_state_put_u32(w, r[i]);
    for (unsigned i = 0; i < N_LVT; i++) uam_state_put_u32(w, a->lvt[i]);
    for (unsigned i = 0; i < 8; i++) {
        uam_state_put_u32(w, a->irr[i]);
        uam_state_put_u32(w, a->isr[i]);
        uam_state_put_u32(w, a->tmr[i]);
    }
    uam_state_put_u64(w, a->timer_start);
    uam_state_put_bool(w, a->timer_running);
    uam_state_put_bool(w, a->x2apic);
    uam_state_put_u64(w, a->deadline);
    uam_state_put_bool(w, a->hw_enabled);
    uam_state_put_bool(w, a->lint[0]);
    uam_state_put_bool(w, a->lint[1]);
    uam_state_put_timer(w, &a->timer);
    uam_state_put_signal(w, &a->intr);
    uam_state_put_signal(w, &a->nmi);
    uam_state_put_signal(w, &a->smi);
}

static void lapic_restore(uam_brick *brick, uam_state_reader *rd)
{
    uam_device *d = uam_device_of(brick);
    lapic *a = from_dev(d);
    uint32_t *const r[] = { &a->tpr, &a->ldr, &a->dfr, &a->svr, &a->esr, &a->icr_lo, &a->icr_hi,
                            &a->timer_init, &a->timer_div };
    for (size_t i = 0; i < UAM_ARRAY_LEN(r); i++) *r[i] = uam_state_get_u32(rd);
    for (unsigned i = 0; i < N_LVT; i++) a->lvt[i] = uam_state_get_u32(rd);
    for (unsigned i = 0; i < 8; i++) {
        a->irr[i] = uam_state_get_u32(rd);
        a->isr[i] = uam_state_get_u32(rd);
        a->tmr[i] = uam_state_get_u32(rd);
    }
    a->timer_start = uam_state_get_u64(rd);
    a->timer_running = uam_state_get_bool(rd);
    a->x2apic = uam_state_get_bool(rd);
    a->deadline = uam_state_get_u64(rd);
    a->hw_enabled = uam_state_get_bool(rd);
    a->lint[0] = uam_state_get_bool(rd);
    a->lint[1] = uam_state_get_bool(rd);
    uam_state_get_timer(rd, &a->timer);
    uam_state_get_signal(rd, &a->intr);
    uam_state_get_signal(rd, &a->nmi);
    uam_state_get_signal(rd, &a->smi);
}

/* ---- x2APIC and IA32_TSC_DEADLINE: the MSR views ------------------------ */

/* The x2APIC registers, in x2APIC mode: MSR 0x800 + r is register r (offset 16 * r of
 * the register page). False: not this APIC's (it is not in x2APIC mode). */
static bool x2apic_read(lapic *a, unsigned r, uint64_t *val)
{
    if (!a->x2apic)
        return false;
    if (r == R_ICR_LO) {
        *val = (uint64_t)a->icr_hi << 32 | (a->icr_lo & ~(1u << 12));
        return true;
    }
    *val = reg_read(a, r);
    return true;
}

static bool x2apic_write(lapic *a, unsigned r, uint64_t val)
{
    if (!a->x2apic)
        return false;
    switch (r) {
    case R_ICR_LO:                     /* one 64-bit write: destination in 63:32 */
        a->icr_hi = (uint32_t)(val >> 32);
        a->icr_lo = (uint32_t)val & 0x000CDFFF;
        send_ipi(a);
        return true;
    case R_SELF_IPI:
        lapic_deliver(&a->dev, (uint8_t)val, UAM_APIC_FIXED, false, (uint8_t)a->id, false);
        return true;
    case R_ID: case R_LDR: case R_DFR: case R_ICR_HI:   /* read-only or absent in x2APIC */
        return true;
    default:
        reg_write(a, r, (uint32_t)val);
        return true;
    }
}

/* The views' ops: an MSR access is 8 bytes at 8 times the MSR's number (the processor's
 * "msr" register space). UAM_ERR_INVALID declines it: the processor's MSR policy has it. */
static uam_status x2apic_msrs_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    lapic *a = UAM_CONTAINER_OF(d, lapic, x2apic_msrs);
    return x2apic_read(a, (unsigned)(off / 8), val) ? UAM_OK : UAM_ERR_INVALID;
}

static uam_status x2apic_msrs_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    lapic *a = UAM_CONTAINER_OF(d, lapic, x2apic_msrs);
    return x2apic_write(a, (unsigned)(off / 8), val) ? UAM_OK : UAM_ERR_INVALID;
}

static uam_status deadline_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    lapic *a = UAM_CONTAINER_OF(d, lapic, deadline_msr);
    *val = timer_mode(a) == TMODE_DEADLINE ? a->deadline : 0;
    return UAM_OK;
}

static uam_status deadline_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)off; (void)size;
    lapic *a = UAM_CONTAINER_OF(d, lapic, deadline_msr);
    if (timer_mode(a) == TMODE_DEADLINE) {
        a->deadline = val;
        arm_timer(a);
    }
    return UAM_OK;
}

/* ---- names for tools (the Intel SDM's local APIC register names) ---------- */

static const uam_field lvt_fields[] = {
    { "VECTOR", 0, 8 }, { "DELIVERY_MODE", 8, 3 }, { "DELIVERY_STATUS", 12, 1 },
    { "POLARITY", 13, 1 }, { "REMOTE_IRR", 14, 1 }, { "TRIGGER_MODE", 15, 1 },
    { "MASK", 16, 1 }, { "TIMER_MODE", 17, 2 },
};
static const uam_field svr_fields[] = {
    { "VECTOR", 0, 8 }, { "APIC_ENABLE", 8, 1 }, { "FOCUS_CHECK", 9, 1 },
    { "EOI_BCAST_SUPPRESS", 12, 1 },
};
static const uam_field icr_lo_fields[] = {
    { "VECTOR", 0, 8 }, { "DELIVERY_MODE", 8, 3 }, { "DEST_MODE", 11, 1 },
    { "DELIVERY_STATUS", 12, 1 }, { "LEVEL", 14, 1 }, { "TRIGGER_MODE", 15, 1 },
    { "DEST_SHORTHAND", 18, 2 },
};
#define LVT(n) .fields = lvt_fields, .nfields = (n)

/* Register r of the page at 16 * r, 4 bytes (xAPIC), or of the MSR view at 8 * r, 8 bytes
 * (x2APIC). */
#define APIC_REGS(P, S, W, ICR_NAME) \
    { .name = P "ID", .off = R_ID * S, .width = W },                                    \
    { .name = P "VERSION", .off = R_VER * S, .width = W },                              \
    { .name = P "TPR", .off = R_TPR * S, .width = W },                                  \
    { .name = P "PPR", .off = R_PPR * S, .width = W },                                  \
    { .name = P "EOI", .off = R_EOI * S, .width = W },                                  \
    { .name = P "LDR", .off = R_LDR * S, .width = W },                                  \
    { .name = P "SVR", .off = R_SVR * S, .width = W, .fields = svr_fields,              \
      .nfields = UAM_ARRAY_LEN(svr_fields) },                                          \
    { .name = P "ISR", .off = R_ISR * S, .width = W, .count = 8, .stride = S },        \
    { .name = P "TMR", .off = R_TMR * S, .width = W, .count = 8, .stride = S },        \
    { .name = P "IRR", .off = R_IRR * S, .width = W, .count = 8, .stride = S },        \
    { .name = P "ESR", .off = R_ESR * S, .width = W },                                  \
    { .name = P "LVT_CMCI", .off = R_CMCI * S, .width = W, LVT(7) },                    \
    { .name = P ICR_NAME, .off = R_ICR_LO * S, .width = W,                         \
      .fields = icr_lo_fields, .nfields = UAM_ARRAY_LEN(icr_lo_fields) },              \
    { .name = P "LVT_TIMER", .off = R_LVT_TIMER * S, .width = W, LVT(8) },              \
    { .name = P "LVT_THERMAL", .off = R_LVT_THERM * S, .width = W, LVT(7) },            \
    { .name = P "LVT_PMI", .off = R_LVT_PERF * S, .width = W, LVT(7) },                 \
    { .name = P "LVT_LINT0", .off = R_LVT_LINT0 * S, .width = W, LVT(7) },              \
    { .name = P "LVT_LINT1", .off = R_LVT_LINT1 * S, .width = W, LVT(7) },              \
    { .name = P "LVT_ERROR", .off = R_LVT_ERR * S, .width = W, LVT(7) },                \
    { .name = P "INIT_COUNT", .off = R_TIMER_INIT * S, .width = W },                    \
    { .name = P "CUR_COUNT", .off = R_TIMER_CUR * S, .width = W },                      \
    { .name = P "DIV_CONF", .off = R_TIMER_DIV * S, .width = W }

static const uam_reg xapic_names[] = {
    APIC_REGS("", 16, 4, "ICR_LO"),
    { .name = "APR", .off = R_APR * 16, .width = 4 },
    { .name = "RRD", .off = R_RRD * 16, .width = 4 },
    { .name = "DFR", .off = R_DFR * 16, .width = 4 },
    { .name = "ICR_HI", .off = R_ICR_HI * 16, .width = 4 },
};
static const uam_reg_table xapic_table = {
    .name = "xapic", .regs = xapic_names, .nregs = UAM_ARRAY_LEN(xapic_names),
    .flags = UAM_REGS_DESCRIBE,
};

static const uam_reg x2apic_names[] = {
    APIC_REGS("IA32_X2APIC_", 8, 8, "ICR"),
    { .name = "IA32_X2APIC_SELF_IPI", .off = R_SELF_IPI * 8, .width = 8 },
};
static const uam_reg_table x2apic_table = {
    .name = "x2apic-msrs", .regs = x2apic_names, .nregs = UAM_ARRAY_LEN(x2apic_names),
    .flags = UAM_REGS_DESCRIBE,
};

static const uam_reg deadline_names[] = {
    { .name = "IA32_TSC_DEADLINE", .off = 0, .width = 8 },
};
static const uam_reg_table deadline_table = {
    .name = "tsc-deadline-msr", .regs = deadline_names,
    .nregs = UAM_ARRAY_LEN(deadline_names), .flags = UAM_REGS_DESCRIBE,
};

static bool xapic_regs(const uam_device *d, uam_reg_view *v)
{
    (void)d;
    v->table = &xapic_table;
    return true;
}

static bool x2apic_regs(const uam_device *d, uam_reg_view *v)
{
    (void)d;
    v->table = &x2apic_table;
    return true;
}

static bool deadline_regs(const uam_device *d, uam_reg_view *v)
{
    (void)d;
    v->table = &deadline_table;
    return true;
}

static const uam_device_ops x2apic_msrs_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "x86,x2apic-msrs", .flags = UAM_BRICK_STATELESS },
    .impl_min = 8, .impl_max = 8, .read = x2apic_msrs_read, .write = x2apic_msrs_write,
    .regs = x2apic_regs,
};
static const uam_device_ops deadline_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "x86,tsc-deadline-msr",
               .flags = UAM_BRICK_STATELESS },
    .impl_min = 8, .impl_max = 8, .read = deadline_read, .write = deadline_write,
    .regs = deadline_regs,
};

static const uam_device_ops lapic_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "x86,xapic", .seal = lapic_seal,
               .reset = lapic_reset,
               .save = lapic_save, .restore = lapic_restore, .destroy = lapic_destroy },
    .impl_min = 4, .impl_max = 4, .read = lapic_read, .write = lapic_write,
    .regs = xapic_regs,
};

uam_device *uam_lapic_create(uam_machine *m, const char *name, uint64_t bus_hz,
                             uint8_t apic_id)
{
    lapic *a = uam_device_new(m, name, sizeof(*a), &lapic_ops);
    if (!a)
        return NULL;
    a->bus_hz = bus_hz ? bus_hz : 100000000u;
    a->id = apic_id;
    uam_signal_init(&a->intr);
    uam_signal_init(&a->nmi);
    uam_signal_init(&a->smi);
    uam_signal_init(&a->init);
    uam_line_out(&a->dev.brick, "intr", &a->intr);
    uam_line_out(&a->dev.brick, "nmi", &a->nmi);
    uam_line_out(&a->dev.brick, "smi", &a->smi);
    uam_line_out(&a->dev.brick, "init", &a->init);
    uam_line_ins(&a->dev.brick, "lint", lint_input, &a->dev, 0, 2);
    uam_port_offer_irq_ack(&a->dev.brick, "inta", &inta_ops, a);
    uam_apic_offer_msg(&a->dev.brick, "msg", &msg_ops, &a->dev);
    uam_pci_offer_msi(&a->dev.brick, "msi", &msi_ops, &a->dev);
    uam_port_need_irq_ack(&a->dev.brick, "extint", &a->extint, 0);
    uam_port_need_notify(&a->dev.brick, "eoi", &a->eoi_port, 0);
    uam_port_need_notify(&a->dev.brick, "startup", &a->startup, 0);
    uam_port_need_value(&a->dev.brick, "tsc", &a->tsc, 0);
    uam_timer_init(&a->timer, timer_fired, a);
    uam_device_init(&a->x2apic_msrs, &x2apic_msrs_ops, uam_brick_name(&a->dev.brick));
    uam_device_init(&a->deadline_msr, &deadline_ops, uam_brick_name(&a->dev.brick));
    return &a->dev;
}

void uam_lapic_set_enabled(uam_device *d, bool on)
{
    lapic *a = from_dev(d);
    if (a->hw_enabled == on)
        return;
    a->hw_enabled = on;
    if (!on) {   /* disabling resets the APIC to its power-on register state */
        bool l0 = a->lint[0], l1 = a->lint[1];
        lapic_reset(&d->brick, UAM_RESET_SYSTEM);
        a->hw_enabled = false;
        a->lint[0] = l0;
        a->lint[1] = l1;
    }
    update(a);
}

/* ---- x2APIC and IA32_TSC_DEADLINE ---------------------------------------- */

void uam_lapic_set_x2apic(uam_device *d, bool on)
{
    from_dev(d)->x2apic = on;
}

uam_device *uam_lapic_x2apic_msrs(uam_device *d)     { return &from_dev(d)->x2apic_msrs; }
uam_device *uam_lapic_tsc_deadline_msr(uam_device *d) { return &from_dev(d)->deadline_msr; }

/* ---- the APIC bus --------------------------------------------------------- */

#define BUS_MAX 256u

struct uam_apic_bus {
    uam_device dev;
    lapic     *lapics[BUS_MAX];
    unsigned   n;
};

/* Does `a` accept destination `dest` (physical or logical)? */
static bool dest_match(const lapic *a, uint32_t dest, bool logical)
{
    if (a->x2apic) {
        if (dest == 0xFFFFFFFFu)
            return true;
        if (!logical)
            return dest == a->id;
        uint32_t ldr = ((uint32_t)(a->id >> 4) << 16) | (1u << (a->id & 0xF));
        return (dest >> 16) == (ldr >> 16) && (dest & ldr & 0xFFFF);
    }
    dest &= 0xFF;
    if (dest == 0xFF)
        return true;
    if (!logical)
        return dest == a->id;
    uint32_t ldr = a->ldr >> 24;
    if ((a->dfr >> 28) == 0xF)                       /* flat model */
        return (dest & ldr) != 0;
    return (dest >> 4) == (ldr >> 4) && (dest & ldr & 0xF);   /* cluster model */
}

static void bus_send(uam_apic_bus *b, lapic *src, uint8_t vector, unsigned mode, bool level,
                     uint32_t dest, bool logical, unsigned shorthand)
{
    for (unsigned i = 0; i < b->n; i++) {
        lapic *a = b->lapics[i];
        bool hit;
        switch (shorthand) {
        case 1:  hit = a == src; break;                   /* self */
        case 2:  hit = true; break;                       /* all including self */
        case 3:  hit = a != src; break;                   /* all excluding self */
        default: hit = dest_match(a, dest, logical); break;
        }
        if (!hit)
            continue;
        lapic_deliver(&a->dev, vector, mode, level, (uint8_t)dest, logical);
        if (mode == UAM_APIC_LOWEST && shorthand == 0)
            return;                                       /* one recipient */
    }
}

static void bus_ipi(uam_apic_bus *b, lapic *src, uint32_t icr_lo, uint32_t dest)
{
    unsigned mode = (icr_lo >> 8) & 7, shorthand = (icr_lo >> 18) & 3;
    bool logical = (icr_lo >> 11) & 1, assert_ = (icr_lo >> 14) & 1;
    if (mode == UAM_APIC_INIT && !assert_)
        return;                                           /* INIT level de-assert */
    bus_send(b, src, (uint8_t)icr_lo, mode, false, dest, logical, shorthand);
}

/* The bus's ports "msg" (an I/O APIC's or chipset's message) and "msi" (an MSI write). */
static void bus_deliver(void *ctx, uint8_t vector, unsigned mode, bool level, uint8_t dest,
                        bool logical)
{
    bus_send(ctx, NULL, vector, mode, level, dest, logical, 0);
}

static void bus_msi(void *ctx, uint64_t addr, uint32_t data)
{
    if ((addr >> 20) != 0xFEE)
        return;
    bus_send(ctx, NULL, (uint8_t)data, (data >> 8) & 7, (data >> 15) & 1,
             (uint8_t)(addr >> 12), (addr >> 2) & 1, 0);
}

uam_status uam_apic_bus_add(uam_apic_bus *b, uam_device *d)
{
    if (b->n == BUS_MAX)
        return UAM_ERR_INVALID;
    lapic *a = from_dev(d);
    a->bus = b;
    b->lapics[b->n++] = a;
    return UAM_OK;
}

static const uam_device_ops bus_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "apic-bus", .flags = UAM_BRICK_STATELESS },
};

static const uam_apic_port_msg_ops bus_msg_ops = { .deliver = bus_deliver };
static const uam_pci_port_msi_ops bus_msi_ops = { .msi = bus_msi };

uam_apic_bus *uam_apic_bus_create(uam_machine *m, const char *name)
{
    uam_apic_bus *b = uam_device_new(m, name, sizeof(uam_apic_bus), &bus_ops);
    if (b) {
        uam_apic_offer_msg(&b->dev.brick, "msg", &bus_msg_ops, b);
        uam_pci_offer_msi(&b->dev.brick, "msi", &bus_msi_ops, b);
    }
    return b;
}

uam_device *uam_apic_bus_device(uam_apic_bus *b) { return &b->dev; }

/* ---- per-processor register window ---------------------------------------- */

typedef struct lapic_window {
    uam_device   dev;
    uam_device **lapics;
    unsigned     n;
} lapic_window;

/* The APIC of the hart whose access this is (uam_device_access): the one at its index.
 * An access no hart makes (a tool's, a device's DMA) reaches the first. */
static uam_device *window_target(uam_device *d)
{
    lapic_window *w = UAM_CONTAINER_OF(d, lapic_window, dev);
    const uam_access *acc = uam_device_access(d);
    uam_hart *h = acc ? uam_brick_hart(acc->master) : NULL;
    unsigned i = h ? uam_hart_index(h) : 0;
    return w->lapics[i < w->n ? i : 0];
}

/* An APIC in x2APIC mode, or disabled in IA32_APIC_BASE, has no xAPIC window: its
 * processor's access is not the window's (UAM_ERR_UNCLAIMED), as a lone APIC's window is
 * disabled by its board. */
static bool window_open(uam_device *a)
{
    const lapic *l = from_dev(a);
    return l->hw_enabled && !l->x2apic;
}

static uam_status window_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    uam_device *a = window_target(d);
    return window_open(a) ? lapic_read(a, off, size, val) : UAM_ERR_UNCLAIMED;
}

static uam_status window_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    uam_device *a = window_target(d);
    return window_open(a) ? lapic_write(a, off, size, v) : UAM_ERR_UNCLAIMED;
}

static void window_destroy(uam_brick *brick)
{
    uam_device *d = uam_device_of(brick);
    lapic_window *w = UAM_CONTAINER_OF(d, lapic_window, dev);
    free(w->lapics);
}

static const uam_device_ops window_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "x86,xapic-window",
               .flags = UAM_BRICK_STATELESS, .destroy = window_destroy },
    .impl_min = 4, .impl_max = 4, .read = window_read, .write = window_write,
    .regs = xapic_regs,
};

uam_device *uam_lapic_window_create(uam_machine *m, const char *name, uam_device *const *lapics,
                                    unsigned n)
{
    if (!n) {
        uam_log(UAM_LOG_ERROR, "lapic-window", "%s: no local APIC", name ? name : "");
        return NULL;
    }
    /* Its list first, so that only a whole window is placed. */
    uam_device **list = calloc(n, sizeof(*list));
    lapic_window *w = list ? uam_device_new(m, name, sizeof(*w), &window_ops) : NULL;
    if (!w) {
        free(list);
        return NULL;
    }
    memcpy(list, lapics, n * sizeof(*lapics));
    w->lapics = list;
    w->n = n;
    return &w->dev;
}
