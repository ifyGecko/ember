/*
 * bus_timing.c - Bus timing's due timers and sample point (exec.h, uam_bus_hart; REDESIGN
 * 23.4).
 *
 * A bus-timed hart (uam_hart_set_bus_timing) makes each access at its offset inside its
 * instruction (ir.h; the interpreter's bus form, the JITs' form L). Here:
 *
 *   - Due timers fire before a device access. The interpreter's bus form and the JIT's
 *     bus bridges (jit_br_load_bus, jit_br_store_bus, here) compare the access's time
 *     with the hart's deadline, which the run loop holds (the first cycle at which the
 *     next timer is due, or the time limit's, or the instruction bound's) and with an exit
 *     request (a timer armed earlier since the deadline was set kicks one: sched.h, the
 *     kick). At or past either they call uam_bus_due_at, which does nothing for an access
 *     to RAM or ROM (or one whose translation fails), and for a device access brings the
 *     timeline to the access's time and fires every timer due by then, in the scheduler's
 *     order (one armed by a callback and due by then too). Then the bus makes the access:
 *     the device's `sync`, and its read or write. The block stops at the instruction's
 *     end: its deadline was at or before the access (or an exit was requested), and the
 *     run loop comes round with the next timer's deadline. Passive timers never fire here
 *     (their own list, clock.h). What a callback does is what it does at a boundary: a line
 *     it drives requests an exit (uam_cpu_irq_sink), a stop it asks is seen at the
 *     instruction's end (uam_machine_stop requests an exit), a message it sends is stamped
 *     with the access's time (uam_device_now in a callback is the time it fires at).
 *
 *   - The sample point. A model may sample its interrupt lines some cycles before an
 *     instruction's end (isa.h, irq_sample): a line that rises later than that is seen
 *     only after the next instruction. The rise is stamped (uam_bus_irq_stamp, from the
 *     sink) with the time it is made, in the hart's cycles: the access's (cpu->cycles,
 *     which the executors set to it), or, from a timer's callback the core fires (here or
 *     at the run loop's boundary, uam_bus_run_due), the first cycle at which that timer was
 *     due, not the later time it fires at. At the boundary (uam_bus_irq_held, the run loop
 *     before isa->irq_take) a stamp past the instruction's end less the sample point holds
 *     the interrupt for one more instruction: irq_take is not asked, an exit is requested,
 *     and the next block runs one instruction (the mechanism the 6502's own latency uses).
 *     A falling line is not held (the hart sees the line as it is at the boundary). A hart
 *     that waits samples all the time: nothing is held for it.
 *
 * A pending stamp and a hold are state of the hart, saved as the record "bus/HART" only
 * when they can still hold something (uam_bus_saves), so a bus-timed machine that holds
 * nothing saves what it saved before.
 */
#include "execops.h"
#include "jit_impl.h"
#include "uam/exec.h"
#include "uam/bus.h"
#include "uam/machine_core.h"
#include "uam/sched.h"
#include "uam/state.h"

/* Whether an access of `size` bytes at physical `pa` reaches a device: an I/O region, a
 * ROMD in device mode, or nothing mapped with the unmapped device behind it, at any of its
 * bytes (an access across regions is made byte by byte). */
static bool reaches_device(const uam_bus *bus, uint64_t pa, unsigned size)
{
    for (unsigned i = 0; i < size; i++) {
        const uam_region *r = uam_bus_find(bus, pa + i);
        if (!r) {
            if (bus->unmapped)
                return true;
            continue;
        }
        if (r->kind == UAM_REGION_ALIAS)
            r = r->target;
        if (r->kind == UAM_REGION_MMIO || (r->kind == UAM_REGION_ROMD && !r->rom_mode))
            return true;
    }
    return false;
}

static unsigned fire(uam_exec *x)
{
    x->bt.firing = true;
    const unsigned n = uam_sched_run_due_noting(x->sched, &x->bt.firing_when);
    x->bt.firing = false;
    return n;
}

void uam_bus_due_at(uam_cpu *cpu, uint64_t addr, unsigned flags, unsigned size,
                    uam_xlate_kind kind)
{
    if (!cpu->hart)
        return;
    /* Where the access goes: translated as the access will be (isa.h: a translation changes
     * no state; a bus-timed ISA has none), every page of it. */
    uint32_t xf = 0;
    bool dev;
    if (uam_execops_crosses(cpu, addr, size, flags)) {
        uint64_t p[2], fva = addr;
        unsigned n0;
        if (uam_execops_xlate2(cpu, addr, kind, flags, size, p, &n0, &xf, &fva) != UAM_OK)
            return;
        dev = p[1] == p[0] + n0 ? reaches_device(cpu->bus, p[0], size)
            : reaches_device(cpu->bus, p[0], n0) || reaches_device(cpu->bus, p[1], size - n0);
    } else {
        uint64_t pa;
        if (uam_execops_xlate(cpu, addr, kind, flags, size, &pa, &xf) != UAM_OK)
            return;
        dev = reaches_device(cpu->bus, pa, size);
    }
    if (!dev)
        return;
    uam_exec *x = cpu->hart->exec;
    /* native code leaves the timeline behind the hart (sched.h): to the access's time */
    uam_cycle_moved(uam_cycle_of(cpu->clock));
    if (uam_sched_next(x->sched) <= uam_sched_now(x->sched))
        fire(x);
}

/* The JIT's bus bridges (jit_impl.h): the compare, then the bridge every other hart calls,
 * in another translation unit, so that what jit.c inlines into it is as it was. */
static inline bool due_now(const uam_cpu *cpu)
{
    return __builtin_expect(cpu->cycles >= cpu->icount_deadline || cpu->exit_request, 0);
}

int jit_br_load_bus(uam_jit_ctx *jc, uint64_t addr, uint32_t flags, uint32_t size)
{
    uam_cpu *cpu = jc->cpu;
    if (due_now(cpu)) {
        cpu->insn_pc = jc->site->pc;   /* the instruction what fires acts inside */
        uam_bus_due_at(cpu, addr, flags, size, UAM_XLATE_LOAD);
    }
    return jit_br_load(jc, addr, flags, size);
}

int jit_br_store_bus(uam_jit_ctx *jc, uint64_t addr, uint64_t val, uint32_t flags, uint32_t size)
{
    uam_cpu *cpu = jc->cpu;
    if (due_now(cpu)) {
        cpu->insn_pc = jc->site->pc;
        uam_bus_due_at(cpu, addr, flags, size, UAM_XLATE_STORE);
    }
    return jit_br_store(jc, addr, val, flags, size);
}

unsigned uam_bus_run_due(uam_exec *x)
{
    return fire(x);
}

void uam_bus_irq_stamp(uam_exec *x)
{
    uam_bus_hart *bt = &x->bt;
    const uam_cpu *cpu = x->cpu;
    const uint64_t at = bt->firing ? uam_cycle_first(uam_cycle_of(cpu->clock), bt->firing_when)
                                   : cpu->cycles;
    if (!bt->stamped || at > bt->stamp) {
        bt->stamp = at;
        bt->stamped = true;
    }
}

bool uam_bus_irq_held(uam_exec *x)
{
    uam_bus_hart *bt = &x->bt;
    uam_cpu *cpu = x->cpu;
    if (bt->stamped) {   /* the instruction just ended at cpu->cycles */
        bt->stamped = false;
        if (!cpu->waiting && bt->stamp + bt->sample > cpu->cycles) {
            bt->held = true;
            bt->held_icount = cpu->icount;
            if (cpu->isa->irq_held)   /* the model's own latency of this poll (isa.h) */
                cpu->isa->irq_held(cpu);
        }
    }
    if (bt->held) {
        if (cpu->icount == bt->held_icount && !cpu->waiting) {
            uam_cpu_request_exit(cpu);   /* one instruction, then the boundary again */
            return true;
        }
        bt->held = false;
    }
    return false;
}

/* What can still hold something at the next boundary (where the hart stands now: nothing
 * between here and there moves its cycles or its count). */
static bool stamp_counts(const uam_exec *x)
{
    const uam_cpu *cpu = x->cpu;
    return x->bt.stamped && !cpu->waiting && x->bt.stamp + x->bt.sample > cpu->cycles;
}
static bool hold_counts(const uam_exec *x)
{
    const uam_cpu *cpu = x->cpu;
    return x->bt.held && !cpu->waiting && cpu->icount == x->bt.held_icount;
}

bool uam_bus_saves(const uam_exec *x)
{
    return stamp_counts(x) || hold_counts(x);
}

/* "bus/HART": u8 what it holds (1 a stamp, 2 a hold), u64 the stamp (0 without one). */
#define BUS_STAMP 1u
#define BUS_HELD  2u

void uam_bus_save(const uam_exec *x, uam_state_writer *w)
{
    const bool s = stamp_counts(x);
    uam_state_put_u8(w, (uint8_t)((s ? BUS_STAMP : 0) | (hold_counts(x) ? BUS_HELD : 0)));
    uam_state_put_u64(w, s ? x->bt.stamp : 0);
}

void uam_bus_restore(uam_exec *x, uam_state_reader *r)
{
    const uint8_t what = uam_state_get_u8(r);
    const uint64_t stamp = uam_state_get_u64(r);
    if (!uam_state_ok(r))
        return;
    if (!what || (what & ~(BUS_STAMP | BUS_HELD)) || (!(what & BUS_STAMP) && stamp)) {
        uam_state_fail(r, "bus: what it holds (%u, a stamp %llu)", (unsigned)what,
                       (unsigned long long)stamp);
        return;
    }
    x->bt.stamped = what & BUS_STAMP;
    x->bt.stamp = stamp;
    x->bt.held = what & BUS_HELD;
    x->bt.held_icount = x->cpu->icount;   /* (the hart's record is restored before) */
}

void uam_bus_clear(uam_exec *x)
{
    x->bt.stamped = x->bt.held = false;
    x->bt.stamp = x->bt.held_icount = 0;
}
