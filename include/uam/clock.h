/*
 * uam/clock.h - A machine's clock, as boards and devices see it.
 *
 * Virtual time is measured in ticks. On the machine's default clock, the instruction clock:
 *
 *     now = instructions issued + ticks skipped while every hart waits
 *
 * On a machine whose harts count on cycle clocks (below) now follows the harts' own times
 * instead: the tick at which a hart's clock reaches the cycles of what it ran and what it
 * skipped waiting, on several harts the latest a hart has shown.
 *
 * No host time is ever consulted, so a run is fully deterministic. A clock has a rate,
 * the ticks that make an emulated second: the board states it once, on its clock, before
 * sealing (100 M, a tick of 10 ns, unless it says otherwise), and every device and link
 * that counts on the clock converts with it. A device arms
 * timers for an absolute tick on the clock it counts on (uam_device_clock); the
 * running hart fires due timers between blocks and stops a block early (at an
 * instruction boundary) when the next timer comes due. While the harts wait (WFI)
 * with nothing else to do, time skips forward to the next timer.
 *
 * Virtual time never passes UAM_SCHED_TIME_MAX, which leaves ample headroom for the
 * `now + period` arithmetic devices use to re-arm timers: a deadline computed from
 * any reachable `now` cannot wrap past 2^64.
 *
 * A timer is embedded in its owner (a device) and saved with it (state.h:
 * uam_state_put_timer / uam_state_get_timer).
 *
 * Clock nodes. The machine's clock (uam_machine_clock) is the root: the machine's
 * timeline, in ticks. A board may derive clocks from it, on any machine: a clock node
 * has a parent (the root or another node), a multiplier and a divider (its rate is its
 * parent's times mul / div) and a gate. No clock runs faster than the root, so every
 * cycle of every clock ends on a distinct tick of the root. A node counts its own cycles:
 * uam_clock_now is its count, and a timer armed on it is armed for a count of it, which
 * the machine's one scheduler orders on the timeline. A node's ratio, gate and parent may
 * change at any time, sealed or not; its count is continuous across a change (the cycle
 * in progress restarts at the change) and stands while a gate on its path is closed, and
 * every timer armed on it or below it keeps its count and moves to the tick at which the
 * clock reaches it, exactly (integer arithmetic, no remainder carried). A device that
 * counts the cycles of its clock therefore needs nothing when its rate changes.
 *
 * Dependencies: common.h.
 */
#ifndef UAM_CLOCK_H
#define UAM_CLOCK_H

#include "uam/common.h"

typedef struct uam_clock   uam_clock;
typedef struct uam_timer   uam_timer;
typedef struct uam_machine uam_machine;
typedef void (*uam_timer_fn)(void *ctx);

struct uam_timer {              /* the clock's to link and unlink: owners read nothing here */
    uint64_t     when;   /* absolute tick of the machine's timeline (the root clock) */
    uam_timer_fn fn;
    void        *ctx;
    bool         armed;
    bool         host;   /* armed for the host's sake, not the guest's (a link node waiting
                          * for its hub's grant, link.h): uam_state_put_timer writes it as
                          * not armed, and no other timer's rank counts it. Set by its owner
                          * after uam_timer_init, which clears it. */
    uint8_t      order;  /* its place among the timers of one tick: 0 (most) in the order
                          * armed; one of a larger order after them, whenever it was armed
                          * (UAM_TIMER_ORDER_*, below: cross wires, a replayed link node's
                          * messages, a link node's deliveries, input from outside). Set by its
                          * owner after uam_timer_init, which clears it. */
    uam_timer   *next;   /* sorted by when, then order, ties in the order armed; owned by
                          * the clock */
    uam_clock   *clock;  /* the clock it was last armed on; NULL: the root */
    uint64_t     due;    /* its deadline in that clock's count; unused on the root */
};

/* uam_timer.order: the cross wires' changes handed to their inputs (wire.h), a replayer
 * putting a log's messages into a link node's queue (record.h), a link node's deliveries
 * (link.h), and input: live input entering under a recorder or from a replayer
 * (record.h), a slot's or a drive's change from outside the run (slot.h, media.h,
 * with a recorder or without one). The last things of their tick in this order, so that the
 * timer list (and a snapshot's ranks) does not depend on the moment they were armed: when a
 * message, a change or a host's input was read in, which no guest sees. */
enum { UAM_TIMER_ORDER_CROSS = 1, UAM_TIMER_ORDER_FEED = 2, UAM_TIMER_ORDER_DELIVERY = 3,
       UAM_TIMER_ORDER_INPUT = 4 };

/* The virtual-time horizon: time saturates here, and a run stops (UAM_STOP_TIME_LIMIT)
 * instead of going past it. */
#define UAM_SCHED_TIME_MAX (UINT64_C(1) << 62)

/* Initialise a timer once, when its owner is created. Never re-initialise an
 * armed timer: cancel it (e.g. in a reset handler) instead. Debug builds abort
 * when a re-initialised timer that is still linked is armed again. */
void     uam_timer_init(uam_timer *t, uam_timer_fn fn, void *ctx);

/* The root's rate: ticks per emulated second. A parameter of the machine's clock, set
 * before sealing (UAM_ERR_SEALED after it; 0 is refused with UAM_ERR_INVALID); a
 * machine's clock has UAM_CLOCK_DEFAULT_HZ unless its board sets another. On a clock node
 * or a cycle clock UAM_ERR_INVALID: its rate is its ratio. uam_clock_hz is any clock's rate rounded down. */
#define UAM_CLOCK_DEFAULT_HZ UINT64_C(100000000)
uam_status uam_clock_set_hz(uam_clock *c, uint64_t hz);
uint64_t   uam_clock_hz(const uam_clock *c);

/* The clock's count now: the root's ticks, a node's cycles, a cycle clock's hart's time. A
 * device serving an access asks uam_device_now (device.h) instead: the time of that
 * access. */
uint64_t uam_clock_now(const uam_clock *c);
/* Arm `t` for the count `when` of clock c, absolute (re-arming an armed timer moves it,
 * to this clock if it was on another); cancel it. */
void     uam_clock_arm(uam_clock *c, uam_timer *t, uint64_t when);
void     uam_clock_cancel(uam_clock *c, uam_timer *t);
/* The root: the earliest armed deadline of the machine, on the timeline. A node: the
 * earliest count a timer is armed for on it. UINT64_MAX if none. */
uint64_t uam_clock_next(const uam_clock *c);

/* ---- Passive timers ----
 * A timer for the host's sake that the guest's run never sees: a presenter rendering a
 * display to a video sink at the board's frame rate (video.h). It is on a list of its own,
 * which nothing the guest's run reads looks at: it ends no turn of harts in rounds, is
 * no target of an idle's skip, counts no stall round, keeps no machine from parking in a
 * world and is no clock's next deadline (uam_clock_next). It is in no snapshot. Its
 * callback must not change the guest's state (no access the guest could tell, no line
 * driven, no timer of the guest's armed or cancelled, no time moved); it reads (memory,
 * a device's display through the device's own reader) and hands what it read to the
 * host. A debug build aborts where a callback armed or cancelled a guest's timer.
 *
 * uam_clock_arm_passive arms t (initialised with uam_timer_init, not armed as a guest's)
 * on the machine of clock c (any of its clocks: its ticks are the root's) to fire at every
 * multiple of `period` root ticks (period >= 1; UAM_ERR_INVALID, nothing armed, for 0),
 * from the first at or past the machine's settled tick (below) and `period` itself:
 * t->when is the tick of the fire, its frame's time stamp. The clock arms it a period on
 * after each fire (unless the callback cancelled it or armed it anew), and after a
 * snapshot is restored at the first multiple at or past the restored settled tick: its
 * phase follows from virtual time and is never stored. Several of one tick fire in the
 * order armed. A fire at tick p shows tick p complete and nothing of a later one:
 *   - one hart, or harts on the instruction clock: exactly so. A block ends where tick p
 *     is complete; the timer fires there, before what is due at p + 1 (the guest's timers,
 *     a stop), or as the run returns, so that no pause leaves a complete tick unfired;
 *   - every hart waiting (an idle's skip): at its tick on the way, nothing of the guest
 *     moving;
 *   - several harts on cycle clocks, taking turns in rounds: between turns, once every
 *     hart has passed p, before the guest's timers due there: the state at the first
 *     point between turns past p, up to a round (uam_machine_set_quantum) late, earlier
 *     where a guest's timer makes such a point; never at a pause inside a turn.
 * A machine that parks in a world fires none while parked; one that waits with nothing
 * armed for ever fires none after it stopped. Cut runs, snapshot restores and the threaded
 * runner fire the same timers at the same points as one run.
 * uam_clock_cancel_passive takes it off (a timer not armed: nothing). */
uam_status uam_clock_arm_passive(uam_clock *c, uam_timer *t, uint64_t period);
void       uam_clock_cancel_passive(uam_clock *c, uam_timer *t);
/* The machine's settled tick: every passive timer of a tick before it has fired, none of a
 * later tick. Its time (uam_clock_now) on one hart or the instruction clock; on several
 * harts on cycle clocks the floor of the last point between turns (or the end of the last
 * idle's skip), which a snapshot keeps. */
uint64_t   uam_machine_settled(const uam_machine *m);

/* ---- Clock nodes (above) ----
 * uam_clock_node places a node named `name` in m, below `parent` (a clock of m), at
 * parent * mul / div (mul, div >= 1), its gate open; before sealing (NULL, logged, if
 * refused). Sealing refuses a node whose parent is of another machine or whose parents
 * form a cycle, a clock faster than the root, a ratio whose terms (the product of the
 * multipliers over the product of the dividers on its path, reduced, and its rate in Hz)
 * do not fit 64 bits, and a hart's clock with a closed gate above it.
 *
 * Any time, sealed or not: a node's new ratio to its parent, its gate, its parent. After
 * sealing a change takes effect at the timeline's now and rescales every timer armed on
 * the node and below it; refused with UAM_ERR_INVALID, changing nothing, where the result
 * would not seal (zero terms, a clock faster than the root, terms beyond 64 bits, a gate
 * closed above a hart's clock, a parent of another machine or below the node), and on
 * the root, whose rate is its hz. A refusal after sealing is the guest's doing and is
 * logged at the debug level; the device that asked decides what its register reads back. */
uam_clock *uam_clock_node(uam_machine *m, const char *name, uam_clock *parent, uint32_t mul,
                          uint32_t div);
uam_status uam_clock_node_set(uam_clock *c, uint32_t mul, uint32_t div);
uam_status uam_clock_gate(uam_clock *c, bool running);
uam_status uam_clock_node_set_parent(uam_clock *c, uam_clock *parent);

/* ---- Cycle clocks ----
 * uam_cycle_clock places a cycle clock named `name` in m, below `parent` at parent * mul /
 * div, as uam_clock_node does a node: a clock its hart advances (uam_hart_set_clock, hart.h)
 * by the cost of what the hart runs, in cycles. Its count (uam_clock_now) is the hart's time,
 * uam_hart_cycles; the machine's clock, the root, is then its timeline, which follows that
 * time: the hart stands at the first root tick at which its clock reaches its count. A
 * timer armed on it is armed for a count of it, and a device the board joins to it
 * (uam_device_set_clock) counts its cycles. Its ratio and gate change as a node's do (a
 * gate is never closed above a hart's clock). Sealing refuses a cycle clock no hart counts
 * on or more than one does, and a machine where one hart counts on a cycle clock and
 * another does not. Harts of one machine each on a cycle clock keep time apart: they take
 * turns in rounds of root ticks (uam_machine_set_quantum), no hart passing a timer before
 * every hart has reached it, and the timeline is the latest time a hart has shown it, so
 * that it never goes back; a device on a hart's own clock counts that hart's time. Before
 * sealing (NULL, logged, if refused). */
uam_clock *uam_cycle_clock(uam_machine *m, const char *name, uam_clock *parent, uint32_t mul,
                           uint32_t div);

/* ---- Every clock ---- */
/* Its parent; NULL: the root. */
uam_clock *uam_clock_parent(const uam_clock *c);
/* Its exact rate in Hz, num / den reduced (the root's: hz / 1); 0 / 1 for a node whose
 * ratio does not fit (before sealing refuses it). */
void       uam_clock_rate(const uam_clock *c, uint64_t *num, uint64_t *den);

#endif /* UAM_CLOCK_H */
