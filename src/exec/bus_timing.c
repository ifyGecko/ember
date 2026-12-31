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
 *     due, not the later time it fires at. At the boundary (uam_bus_irq_boundary, the run
 *     loop before isa->irq_take) a stamp past the instruction's end less the sample point
 *     holds the interrupt for one more instruction: irq_take is not asked, an exit is
 *     requested, and the next block runs one instruction (the mechanism the 6502's own
 *     latency uses). A falling line is not held (the hart sees the line as it is at the
 *     boundary). A hart that waits samples all the time: nothing is held for it.
 *
 *   - An interrupt's entry (REDESIGN 23.18, irq-entry-past). On a hart on a cost table
 *     whose machine declares stalls, the accesses irq_take makes (its ISA's count, isa.h
 *     entry_accesses, UAM_ENTRY_IRQ) may each stall by the machine's allowance, as an
 *     instruction's may: at the same boundary, after the sample point, an interrupt pending
 *     whose entry would end past the time limit is held there (uam_bus_irq_boundary -1,
 *     x->hold the tick it would end at), as a steal is (uam_bus_steal_boundary), so that no
 *     entry carries the hart past a limit or a grant. A hart waiting wakes there, then
 *     enters. An exception's entry and a reset's are the run loop's (run.c, limit_rule and
 *     boundary_held).
 *
 *   - Stalls and steals (T5). A stall (uam_device_stall) adds to the hart at its access's
 *     time and moves the rest of the instruction. A steal (uam_hart_steal) is held here
 *     until taken: on a bus-timed hart at the first cycle at or after its time of a kind
 *     the model halts on (isa.h, steal_halts): an access's own cycle if it halts (a read,
 *     a write), an earlier cycle that is no access if those halt (an access at a later
 *     time is the first the executor sees: the cycles before it, from the steal's, are
 *     fetches and internal cycles), or at the instruction's end (the run loop's boundary,
 *     uam_bus_steal_boundary) if no access at or after it halts; on a hart without bus
 *     timing at its boundary. A hart that waits takes what is left of it at the cycle it
 *     wakes at (uam_bus_steal_woke): where an interrupt wakes it, the one before the entry,
 *     whose cycles are the hart's own, so that a steal due in them is whole. The run loop
 *     stops blocks at the first boundary at or past the steal's cycle, so the interpreter's bus form and the JIT's bus bridges see every
 *     access from it on at or past the hart's deadline; a bus-timed hart with a steal held
 *     runs on the interpreter's bus form (every access looks), and one armed inside native
 *     code empties the data-TLB so that the instruction's later accesses take the bridges.
 *     Where a stall or steal landed is noted on a hart that samples early: one at or
 *     before the poll's cycle moves the poll, a later one does not (uam_bus_poll_late).
 *
 * A pending stamp and a hold are state of the hart, saved as the record "bus/HART" only
 * when they can still hold something (uam_bus_saves), so a bus-timed machine that holds
 * nothing saves what it saved before; so are the steals not yet taken (on any hart on a
 * cycle clock) and the landings of the instruction whose boundary is not yet passed.
 */
#include <string.h>

#include "execops.h"
#include "jit_impl.h"
#include "uam/exec.h"
#include "uam/bus.h"
#include "uam/machine_core.h"
#include "uam/sched.h"
#include "uam/state.h"
#include "uam/hart.h"
#include "uam/isa.h"

_Static_assert(UAM_BUS_STEALS == UAM_HART_STEALS, "the steals a hart holds");

static inline uint64_t sat_add(uint64_t a, uint64_t b) { return a > UINT64_MAX - b ? UINT64_MAX : a + b; }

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

/* Steal 0 taken: its cycles added to the hart, landing at `land`. */
static void take_first(uam_exec *x, uint64_t land)
{
    uam_bus_hart *bt = &x->bt;
    const uint64_t n = bt->steal[0].cycles;
    bt->steal_total -= n;
    bt->n_steal--;
    memmove(bt->steal, bt->steal + 1, bt->n_steal * sizeof bt->steal[0]);
    uam_bus_land(x, land, n, false);
    uam_cycle_node *cc = uam_cycle_of(x->cpu->clock);
    *cc->cycles += n;
    uam_cycle_moved(cc);
}

/* Where a steal due at f lands that is taken before cycle `a`: at f, or where the last one
 * of this instruction ends if that is later (several follow each other), not past a. Only
 * the poll reads where (landings: kept on a hart that samples early). */
static uint64_t land_at(const uam_exec *x, uint64_t f, uint64_t a)
{
    const uam_bus_hart *bt = &x->bt;
    /* inside the cycles an earlier one added: after them (a stall's wait cycles are its
     * access's, at `at`, so after them too) */
    for (unsigned i = 0; bt->land_icount == x->cpu->icount && i < bt->n_land; i++) {
        const uam_bus_span *l = &bt->land[i];
        const uint64_t e = sat_add(l->at, l->cycles);
        if ((bt->land_stall >> i) & 1 ? f > l->at && f <= e : f >= l->at && f < e)
            f = (bt->land_stall >> i) & 1 ? sat_add(e, 1) : e;
    }
    return f < a ? f : a;
}

/* A bus-timed hart's access (a write or a read) about to be made at cpu->cycles: the steals
 * due by then taken before it, each at the first cycle at or after its own that halts the
 * hart (bt.halts): a cycle before the access that is no access of the IR's (the accesses
 * before this one were seen, at or before the steal's cycle, or did not halt), or this
 * access's own. One whose first such cycle is later waits, from the cycle after this one.
 * Whether one was taken. */
static bool steal_at_access(uam_exec *x, bool write)
{
    uam_bus_hart *bt = &x->bt;
    uam_cpu *cpu = x->cpu;
    const unsigned kind = write ? UAM_STEAL_WRITE : UAM_STEAL_READ;
    bool took = false;
    while (bt->n_steal && bt->steal[0].at <= cpu->cycles) {
        const uint64_t a = cpu->cycles, f = bt->steal[0].at;
        if (f < a && (bt->halts & UAM_STEAL_OTHER))
            take_first(x, land_at(x, f, a));
        else if (bt->halts & kind)
            take_first(x, a);
        else {
            /* this cycle does not halt: those due wait for the next that does */
            for (unsigned i = 0; i < bt->n_steal && bt->steal[i].at <= a; i++)
                bt->steal[i].at = a + 1;
            break;
        }
        took = true;
    }
    return took;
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
    uam_exec *x = cpu->hart->exec;
    for (;;) {
        if (dev) {
            /* native code leaves the timeline behind the hart (sched.h): to the access's time */
            uam_cycle_moved(uam_cycle_of(cpu->clock));
            if (uam_sched_next(x->sched) <= uam_sched_now(x->sched))
                fire(x);
        }
        /* the steals due before it (one a callback just armed among them), and then the
         * timers due in the cycles they took (a device access) */
        if (!x->bt.n_steal || !steal_at_access(x, kind == UAM_XLATE_STORE) || !dev)
            return;
    }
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

static bool irq_held(uam_exec *x)
{
    uam_bus_hart *bt = &x->bt;
    uam_cpu *cpu = x->cpu;
    if (bt->stamped) {   /* the instruction just ended at cpu->cycles */
        bt->stamped = false;
        if (!cpu->waiting && bt->stamp + bt->sample + uam_bus_poll_late(x) > cpu->cycles) {
            bt->held = true;
            bt->held_icount = cpu->icount;
            if (cpu->isa->irq_held)   /* the model's own latency of this poll (isa.h) */
                cpu->isa->irq_held(cpu);
        }
    }
    bt->n_land = 0;   /* this boundary's poll is decided */
    if (bt->held) {
        if (cpu->icount == bt->held_icount && !cpu->waiting) {
            uam_cpu_request_exit(cpu);   /* one instruction, then the boundary again */
            return true;
        }
        bt->held = false;
    }
    return false;
}

/* An interrupt's entry and the time limit T (irq-entry-past): pending (irq_wakeup: what
 * irq_take takes wakes, isa.h) and its accesses, each with the stall allowance, ending past
 * the last cycle whose tick is at or before T, it is held: x->hold the root tick it would
 * end at, as a steal's at a boundary (uam_bus_steal_boundary). Nothing changes: the run
 * that goes on comes round to this boundary and takes it there. */
static bool entry_held(uam_exec *x, uint64_t T)
{
    uam_cpu *cpu = x->cpu;
    if (T >= UAM_SCHED_TIME_MAX)
        return false;
    uam_cycle_node *cc = uam_cycle_of(cpu->clock);
    const uint64_t e = sat_add(cpu->cycles, x->bt.entry);
    if (e <= uam_cycle_first(cc, T + 1) - 1)
        return false;
    if (cpu->isa->irq_wakeup && !cpu->isa->irq_wakeup(cpu))
        return false;
    const uint64_t h = uam_cycle_tick(cc, e);
    x->hold = h ? h : 1;
    return true;
}

int uam_bus_irq_boundary(uam_exec *x, uint64_t T)
{
    if (x->bt.sample && irq_held(x))
        return 1;
    return x->bt.entry && entry_held(x, T) ? -1 : 0;
}

/* What can still hold something at the next boundary (where the hart stands now: nothing
 * between here and there moves its cycles or its count). */
static bool stamp_counts(const uam_exec *x)
{
    const uam_cpu *cpu = x->cpu;
    return x->bt.stamped && !cpu->waiting
        && x->bt.stamp + x->bt.sample + uam_bus_poll_late(x) > cpu->cycles;
}
/* The landings of the instruction that just ended, whose boundary has not decided its poll
 * yet (a timer stamping a rise there reads them). */
static bool lands_count(const uam_exec *x)
{
    return x->bt.sample && x->bt.n_land && x->bt.land_icount == x->cpu->icount;
}
static bool hold_counts(const uam_exec *x)
{
    const uam_cpu *cpu = x->cpu;
    return x->bt.held && !cpu->waiting && cpu->icount == x->bt.held_icount;
}

bool uam_bus_saves(const uam_exec *x)
{
    return stamp_counts(x) || hold_counts(x) || x->bt.n_steal || lands_count(x);
}

/* "bus/HART": u8 what it holds (1 a stamp, 2 a hold, 4 steals, 8 landings), u64 the stamp
 * (0 without one); with 4, u8 how many steals and each its cycle and cycles (u64, u64); with
 * 8, u8 how many landings and each its cycle and cycles. */
#define BUS_STAMP 1u
#define BUS_HELD  2u
#define BUS_STEAL 4u
#define BUS_LANDS 8u

void uam_bus_save(const uam_exec *x, uam_state_writer *w)
{
    const bool s = stamp_counts(x), l = lands_count(x);
    const uam_bus_hart *bt = &x->bt;
    uam_state_put_u8(w, (uint8_t)((s ? BUS_STAMP : 0) | (hold_counts(x) ? BUS_HELD : 0)
                                  | (bt->n_steal ? BUS_STEAL : 0) | (l ? BUS_LANDS : 0)));
    uam_state_put_u64(w, s ? bt->stamp : 0);
    if (bt->n_steal) {
        uam_state_put_u8(w, bt->n_steal);
        for (unsigned i = 0; i < bt->n_steal; i++) {
            uam_state_put_u64(w, bt->steal[i].at);
            uam_state_put_u64(w, bt->steal[i].cycles);
        }
    }
    if (l) {
        uam_state_put_u8(w, bt->n_land);
        for (unsigned i = 0; i < bt->n_land; i++) {
            uam_state_put_u64(w, bt->land[i].at);
            uam_state_put_u64(w, bt->land[i].cycles);
        }
        uam_state_put_u16(w, (uint16_t)(bt->land_stall & ((1u << bt->n_land) - 1)));
    }
}

/* A list of spans (steals or landings) of the record: at most `max`, each of some cycles,
 * steals in the order of their cycle. */
static unsigned get_spans(uam_state_reader *r, uam_bus_span *v, unsigned max, bool ordered,
                          const char *what)
{
    const unsigned n = uam_state_get_u8(r);
    if (!uam_state_ok(r))
        return 0;
    if (!n || n > max) {
        uam_state_fail(r, "bus: %u %s (1 to %u)", n, what, max);
        return 0;
    }
    for (unsigned i = 0; i < n; i++) {
        v[i].at = uam_state_get_u64(r);
        v[i].cycles = uam_state_get_u64(r);
        if (uam_state_ok(r) && (!v[i].cycles || (ordered && i && v[i].at < v[i - 1].at))) {
            uam_state_fail(r, "bus: %s %u (at %llu, %llu cycles)", what, i,
                           (unsigned long long)v[i].at, (unsigned long long)v[i].cycles);
            return 0;
        }
    }
    return n;
}

void uam_bus_restore(uam_exec *x, uam_state_reader *r)
{
    const uint8_t what = uam_state_get_u8(r);
    const uint64_t stamp = uam_state_get_u64(r);
    if (!uam_state_ok(r))
        return;
    const unsigned all = BUS_STAMP | BUS_HELD | BUS_STEAL | BUS_LANDS;
    if (!what || (what & ~all) || (!(what & BUS_STAMP) && stamp)
        || (!x->b.bus && (what & (BUS_STAMP | BUS_HELD | BUS_LANDS)))) {
        uam_state_fail(r, "bus: what it holds (%u, a stamp %llu)", (unsigned)what,
                       (unsigned long long)stamp);
        return;
    }
    uam_bus_hart *bt = &x->bt;
    bt->stamped = what & BUS_STAMP;
    bt->stamp = stamp;
    bt->held = what & BUS_HELD;
    bt->held_icount = x->cpu->icount;   /* (the hart's record is restored before) */
    bt->n_steal = 0;
    bt->steal_total = 0;
    if (what & BUS_STEAL) {
        bt->n_steal = (uint8_t)get_spans(r, bt->steal, UAM_BUS_STEALS, true, "steals");
        for (unsigned i = 0; i < bt->n_steal; i++)
            bt->steal_total = sat_add(bt->steal_total, bt->steal[i].cycles);
    }
    bt->n_land = 0;
    if (what & BUS_LANDS) {
        bt->n_land = (uint8_t)get_spans(r, bt->land, UAM_BUS_LANDS, false, "landings");
        bt->land_stall = uam_state_get_u16(r);
        bt->land_icount = x->cpu->icount;
        if (uam_state_ok(r) && (bt->land_stall >> bt->n_land)) {
            uam_state_fail(r, "bus: the stalls of %u landings (%#x)", bt->n_land, bt->land_stall);
            bt->n_land = 0;
        }
    }
}

void uam_bus_clear(uam_exec *x)
{
    x->bt.stamped = x->bt.held = false;
    x->bt.stamp = x->bt.held_icount = 0;
    x->bt.n_steal = x->bt.n_land = 0;
    x->bt.steal_total = x->bt.land_icount = 0;
}

/* ---- stalls and steals ---------------------------------------------------------------- */

void uam_bus_land(uam_exec *x, uint64_t at, uint64_t cycles, bool stall)
{
    uam_bus_hart *bt = &x->bt;
    if (!bt->sample || !cycles)
        return;
    const uint64_t ic = x->cpu->icount;
    if (bt->land_icount != ic)
        bt->n_land = 0;   /* an earlier instruction's, decided (or never asked) */
    if (!bt->n_land)
        bt->land_stall = 0;
    bt->land_icount = ic;
    if (bt->n_land == UAM_BUS_LANDS) {   /* (merged into the last: its poll as that one's) */
        bt->land[bt->n_land - 1].cycles = sat_add(bt->land[bt->n_land - 1].cycles, cycles);
    } else {
        bt->land_stall = (uint16_t)((bt->land_stall & ~(1u << bt->n_land)) | (unsigned)stall << bt->n_land);
        bt->land[bt->n_land++] = (uam_bus_span){ at, cycles };
    }
}

/* From the last landing back: the poll of an instruction that ended at `end` is its end less
 * the sample point less the cycles that landed after the poll; a landing at or before the
 * poll (at + cycles past it, in the time with it taken) moved it, one after it did not. */
uint64_t uam_bus_poll_late(const uam_exec *x)
{
    const uam_bus_hart *bt = &x->bt;
    if (!bt->n_land || bt->land_icount != x->cpu->icount)
        return 0;
    const uint64_t end = x->cpu->cycles;
    uint64_t late = 0;
    for (unsigned i = bt->n_land; i-- > 0;)
        if (sat_add(sat_add(bt->land[i].at, bt->land[i].cycles), sat_add(bt->sample, late)) > end)
            late = sat_add(late, bt->land[i].cycles);
    return late;
}

uint64_t uam_bus_steal_cycle(uam_exec *x, unsigned kind, uint64_t *land)
{
    uam_bus_hart *bt = &x->bt;
    const uint64_t a = x->cpu->cycles;
    if (!bt->n_steal || bt->steal[0].at > a)
        return 0;
    /* one due before this cycle (in a stall's cycles, which the walk does not visit, or in
     * the cycles of a steal just taken): those cycles are no access, as steal_at_access
     * counts them */
    const bool before = bt->steal[0].at < a && (bt->halts & UAM_STEAL_OTHER);
    if (!before && !(bt->halts & kind)) {
        for (unsigned i = 0; i < bt->n_steal && bt->steal[i].at <= a; i++)
            bt->steal[i].at = a + 1;
        return 0;
    }
    const uint64_t n = bt->steal[0].cycles;
    *land = before ? land_at(x, bt->steal[0].at, a) : a;
    take_first(x, *land);
    return n;
}

uam_status uam_hart_steal(uam_hart *h, uint64_t when, uint64_t cycles)
{
    uam_machine *m = h ? h->brick.machine : NULL;
    if (!m || !uam_world_sealed(m->world))
        return UAM_ERR_SEALED;
    uam_cpu *cpu = h->cpu;
    if (!cycles || !cpu->clock || !uam_clock_is_cycle(cpu->clock))
        return UAM_OK;   /* the instruction clock counts instructions: nothing to take */
    uam_machine_touch_(m);
    uam_exec *x = h->exec;
    uam_bus_hart *bt = &x->bt;
    if (bt->n_steal == UAM_BUS_STEALS)
        return UAM_ERR_INVALID;
    const uint64_t at = uam_cycle_first(uam_cycle_of(cpu->clock), when);
    unsigned i = bt->n_steal;
    for (; i && bt->steal[i - 1].at > at; i--)   /* in the order of their cycle, ties as armed */
        bt->steal[i] = bt->steal[i - 1];
    bt->steal[i] = (uam_bus_span){ at, cycles };
    bt->n_steal++;
    bt->steal_total = sat_add(bt->steal_total, cycles);
    /* to the run loop at the instruction's end, which stops blocks at its cycle from then
     * on; a bus-timed hart in native code takes the rest of its accesses through the bridges
     * (an empty data-TLB, nothing filled in until the native run ends) */
    uam_cpu_request_exit(cpu);
    if (x->b.bus && x->jit) {
        uam_cpu_dtlb_flush(cpu);
        x->jit->jc.dtlb_ok = false;
    }
    return UAM_OK;
}

bool uam_bus_charge(uam_exec *x, uint64_t cycles)
{
    uam_bus_hart *bt = &x->bt;
    if (bt->n_steal == UAM_BUS_STEALS)
        return false;
    const uint64_t at = x->cpu->cycles;   /* the hart's own time: the timeline may be ahead */
    unsigned i = bt->n_steal;
    for (; i && bt->steal[i - 1].at > at; i--)
        bt->steal[i] = bt->steal[i - 1];
    bt->steal[i] = (uam_bus_span){ at, cycles };
    bt->n_steal++;
    bt->steal_total = sat_add(bt->steal_total, cycles);
    return true;
}

uint64_t uam_hart_steal_pending(const uam_hart *h)
{
    return h && h->exec ? h->exec->bt.steal_total : 0;
}

int uam_bus_steal_boundary(uam_exec *x, uint64_t T)
{
    uam_bus_hart *bt = &x->bt;
    uam_cpu *cpu = x->cpu;
    if (cpu->waiting || bt->steal[0].at > cpu->cycles)
        return 0;
    uam_cycle_node *cc = uam_cycle_of(cpu->clock);
    /* those due, following each other: where they end */
    uint64_t c = cpu->cycles;
    unsigned n = 0;
    for (; n < bt->n_steal && bt->steal[n].at <= c; n++)
        c = sat_add(c, bt->steal[n].cycles);
    if (T < UAM_SCHED_TIME_MAX && c > uam_cycle_first(cc, T + 1) - 1) {
        const uint64_t h = uam_cycle_tick(cc, c);
        x->hold = h ? h : 1;   /* (the root tick they end at) */
        return -1;
    }
    /* taken: on a bus-timed hart whose model halts on cycles that are no access, the first
     * lands at its own cycle inside the instruction that ended (no access of it after that
     * cycle halted), else at the end; each later one where the one before it ends, or at
     * its own cycle if that is later */
    const bool inside = x->b.bus && (bt->halts & UAM_STEAL_OTHER);
    for (unsigned i = 0; i < n; i++)
        take_first(x, inside ? land_at(x, bt->steal[0].at, cpu->cycles) : cpu->cycles);
    return 1;
}

void uam_bus_steal_inside(uam_exec *x)
{
    uam_bus_hart *bt = &x->bt;
    if (!(bt->halts & UAM_STEAL_OTHER))
        return;
    while (bt->n_steal && bt->steal[0].at < x->cpu->cycles)
        take_first(x, land_at(x, bt->steal[0].at, x->cpu->cycles));
}

/* A call about to be offered (call.c) on a bus-timed hart that stands at the instruction's end,
 * its `cost` cycles charged: the timers due before its first cycle that nobody fired yet, as it
 * continues an instruction that made no access (the Z80's behind EI), fired at the cycle before
 * it. A line they drove is then stamped before the handler drives it, as they were due. What is
 * due inside the call waits for the boundary behind it; a steal, wherever it is due, for the
 * next access or that boundary, as behind any cycle that is no access. */
void uam_bus_reach_call(uam_exec *x, uint32_t cost)
{
    uam_cycle_node *cc = uam_cycle_of(x->cpu->clock);
    const uint64_t back = (uint64_t)cost + 1;
    if (x->cpu->cycles < back)
        return;
    x->cpu->cycles -= back;
    uam_cycle_moved(cc);
    if (uam_sched_next(x->sched) <= uam_sched_now(x->sched))
        fire(x);
    x->cpu->cycles += back;
    uam_cycle_moved(cc);
}

bool uam_bus_steal_woke(uam_exec *x, uint64_t now)
{
    uam_bus_hart *bt = &x->bt;
    bool due = false;
    for (unsigned i = 0; i < bt->n_steal && bt->steal[i].at <= now;) {
        uam_bus_span *s = &bt->steal[i];
        const uint64_t e = sat_add(s->at, s->cycles);
        bt->steal_total -= s->cycles;
        if (e <= now) {   /* over while the hart waited */
            bt->n_steal--;
            memmove(s, s + 1, (bt->n_steal - i) * sizeof *s);
            continue;
        }
        s->cycles = e - now;   /* what is left, from now */
        s->at = now;
        bt->steal_total += s->cycles;
        due = true;
        i++;
    }
    return due;
}
