/*
 * uam/sched.h - The Time interface: deterministic virtual time and events (the core's).
 *
 * Virtual time is measured in ticks:
 *
 *     now = *icount + idle
 *
 * `icount` points at the instruction count of the hart running now (the run loop points
 * it there when a hart's slice starts, run_on in src/exec/run.c), or at a count that
 * stands still while none runs. Switching keeps `now`: `idle` takes up the difference, so
 * it holds the instructions every other hart has issued as well as the ticks skipped
 * while every hart waited. With one hart, now is its instruction count plus the ticks
 * skipped while it waited.
 *
 * No host time is ever consulted, so a run is fully deterministic. Devices
 * arm timers for an absolute tick; the executor fires due timers between
 * blocks and stops a block early (at an instruction boundary) when the next
 * timer comes due. While a hart waits (WFI) with nothing else to do, the
 * executor skips time forward to the next timer.
 *
 * Virtual time never passes UAM_SCHED_TIME_MAX, which leaves ample headroom
 * for the `now + period` arithmetic devices use to re-arm timers: a deadline
 * computed from any reachable `now` cannot wrap past 2^64.
 *
 * The scheduler is the clock brick's implementation (uam_clock, clock.h: the timer, the
 * time horizon and the functions boards and devices call). This header is the core's.
 *
 * Clock nodes (clock.h, uam_clock_node): a clock derived from its parent by a multiplier
 * and a divider, behind a gate. Its ratio to the root (the machine's clock) is num/den:
 * the product of the multipliers over the product of the dividers on its path, reduced,
 * never above 1; it runs while no gate on its path is closed. Since its epoch (root tick
 * t0, count c0), with T a root tick (the timeline, uam_sched_now):
 *
 *     count(T) = c0 + floor((T - t0) * num / den)      cycles completed by tick T
 *     tick(c)  = t0 + ceil((c - c0) * den / num)       the first tick at which it reaches c
 *
 * computed in 128 bits, so exact: count(T) >= c exactly when T >= tick(c) (for c > c0).
 * A stopped clock's count stands at c0. A change of a node's ratio, gate or parent at T
 * gives it and every clock below it a new epoch at T (c0 = count(T) under the old ratio:
 * a cycle in progress restarts) and moves every armed timer on them to the tick of its
 * `due` under the new epoch (UAM_SCHED_PARKED while stopped), taken out and put
 * back in order of (new `when`, old position), so that ties keep their order.
 *
 * Dependencies: common.h, clock.h, brick.h.
 */
#ifndef UAM_SCHED_H
#define UAM_SCHED_H

#include "uam/brick.h"
#include "uam/clock.h"
#include "uam/common.h"

/* Called whenever the earliest deadline may have moved (lets the executor
 * stop the current block early). */
typedef void (*uam_sched_kick_fn)(void *ctx);

typedef struct uam_sched {
    const uint64_t   *icount;   /* the running hart's instruction counter (above) */
    uint64_t          idle;     /* now - *icount: the other harts' counts, ticks skipped */
    uam_timer        *head;     /* armed timers, sorted by `when` */
    uam_sched_kick_fn kick;
    void             *kick_ctx;
} uam_sched;

/* A clock brick: the machine's clock (the root: type "instruction-clock", name "clock")
 * standing for its scheduler, or the first member of a clock node (uam_node_clock below,
 * of type uam_clock_node_type: what tells a node). */
struct uam_clock {
    uam_brick  brick;
    uam_sched *sched;
    uint64_t   hz;             /* the root's: ticks per emulated second (uam_clock_set_hz);
                                * 0 on a node */
};

typedef struct uam_node_clock uam_node_clock;

/* A machine's clock nodes, in the order placed (node i has index i + 1); NULL, 0: none,
 * and then nothing of a node is read anywhere. The machine holds it (clock_nodes, last in
 * uam_machine) and every node points at it. */
typedef struct uam_clock_nodes {
    uam_node_clock **v;
    uint32_t         n;
} uam_clock_nodes;

/* A clock node: its clock brick, then what only a node has. */
struct uam_node_clock {
    uam_clock  clock;          /* its hz 0 */
    uam_clock *parent;         /* its parent: the root or another node */
    uint32_t   mul, div;       /* its ratio to its parent, as set */
    bool       open;           /* its own gate (uam_clock_gate) */
    bool       running;        /* derived: no gate on its path is closed */
    uint16_t   index;          /* among the machine's clocks: 0 the root, nodes from 1 */
    uint64_t   num, den;       /* derived: its ratio to the root, reduced, num <= den */
    uint64_t   t0, c0;         /* its epoch: root tick and count */
    char      *name;           /* owned */
    const uam_clock_nodes *all;  /* its machine's nodes */
};

/* The brick type of a clock node ("clock-node", clock_node.c). */
extern const uam_brick_type uam_clock_node_type;

static inline bool uam_clock_is_node(const uam_clock *c)
{
    return c->brick.type == &uam_clock_node_type;
}
/* The node a clock is (uam_clock_is_node). */
static inline uam_node_clock *uam_node_of(const uam_clock *c)
{
    return UAM_CONTAINER_OF((uam_clock *)c, uam_node_clock, clock);
}

/* The deadline of a timer on a stopped clock: parked, still in the list and still saved,
 * converted again when the clock runs. Beyond the time horizon (clock.h), so that it never
 * fires, and the scheduler's "no deadline", so that a machine whose harts wait with only
 * parked timers is seen waiting on nothing. */
#define UAM_SCHED_PARKED UINT64_MAX

/* A setting being tried on node `x` (NULL: none): the path walk reads these for x instead
 * of its own. */
typedef struct uam_clock_try {
    const uam_clock *x;
    const uam_clock *parent;
    uint32_t         mul, div;
    bool             open;
} uam_clock_try;

/* Why a clock's derived ratio cannot be had. */
typedef enum uam_clock_why {
    UAM_CLOCK_FITS,            /* it can: num <= den, every term within 64 bits */
    UAM_CLOCK_CYCLE,           /* its path comes back to a clock on it */
    UAM_CLOCK_WIDE,            /* a term of its ratio to the root, or of its rate in Hz,
                                * needs more than 64 bits */
    UAM_CLOCK_FASTER,          /* it would run faster than the root */
} uam_clock_why;

/* Walk c's path to the root under `tr` (NULL: as set): its ratio to the root, reduced,
 * and whether it runs. `hz` is the root's rate: the rate num * hz / den must fit 64 bits
 * reduced too (0: not checked). */
uam_clock_why uam_clock_derive(const uam_clock *c, const uam_clock_try *tr, uint64_t hz,
                               uint64_t *num, uint64_t *den, bool *running);
/* Whether c is x or below it (under `tr`, NULL: as set). */
bool     uam_clock_below(const uam_clock *c, const uam_clock *x, const uam_clock_try *tr);
/* The count of clock c at root tick T (T itself for the root), and the first root tick at
 * which a running node reaches count `cnt` (its epoch's t0 if it has already; saturating
 * at UINT64_MAX). */
uint64_t uam_clock_count_at(const uam_clock *c, uint64_t T);
uint64_t uam_clock_tick_of(const uam_clock *c, uint64_t cnt);
/* Arm t on node c for its count `due` (clock.h: uam_clock_arm on a node). */
void     uam_sched_arm_on(uam_sched *s, uam_clock *c, uam_timer *t, uint64_t due);
/* Carry out a setting of node x already found to fit (`tr->x == x`) at root tick T:
 * the epochs, the setting, the derived values, the timers (above). Returns whether the
 * earliest deadline changed (the kick is called then). */
bool     uam_sched_change(uam_sched *s, uam_node_clock *x, const uam_clock_try *tr, uint64_t T);
/* Every armed timer on a node moved to the tick of its due under its clock's epoch now
 * (sealing: a timer armed before it). */
void     uam_sched_retime(uam_sched *s);
/* Derive every node again from its settings (sealing, a restore): false if one does not
 * fit (the first such in *bad). */
bool     uam_sched_derive_all(const uam_clock_nodes *nodes, uint64_t hz, uam_clock **bad,
                              uam_clock_why *why);
/* The clock nodes of the machine a state writer or reader serves (snapshot.c; none unless
 * set): with nodes, a timer's record names its clock (uam_state_put_timer). */
void     uam_state_writer_set_nodes(struct uam_state_writer *w, const uam_clock_nodes *nodes);
void     uam_state_reader_set_nodes(struct uam_state_reader *r, const uam_clock_nodes *nodes);

void     uam_sched_init(uam_sched *s, const uint64_t *icount);
/* The scheduler behind a clock (the machine's: uam_machine_clock). */
uam_sched *uam_clock_sched(uam_clock *c);
/* Two clock calls beside clock.h's, for the core's own users that keep time without a
 * device (the link node): they name the clock, never its scheduler.
 * uam_clock_skip_to: time skips forward to `when` while the machine idles (as
 * uam_sched_skip_to). uam_clock_next_other: the earliest armed deadline of a timer other
 * than `t`, or UINT64_MAX. */
void     uam_clock_skip_to(uam_clock *c, uint64_t when);
uint64_t uam_clock_next_other(const uam_clock *c, const uam_timer *t);
void     uam_sched_set_kick(uam_sched *s, uam_sched_kick_fn fn, void *ctx);

/* uam_sched_skip_to saturates at UAM_SCHED_TIME_MAX (clock.h). */

/* At most this many timers fire per uam_sched_run_due call, so that a timer
 * re-arming itself at or before `now` cannot trap the caller. */
#define UAM_SCHED_MAX_FIRE 4096u

static inline uint64_t uam_sched_now(const uam_sched *s) { return *s->icount + s->idle; }

/* uam_timer_init is clock.h's. */
void     uam_timer_arm(uam_sched *s, uam_timer *t, uint64_t when);
void     uam_timer_cancel(uam_sched *s, uam_timer *t);
/* Disarm every timer (snapshot restore: owners re-arm their own). */
void     uam_sched_cancel_all(uam_sched *s);

/* Earliest armed deadline, or UINT64_MAX if none. */
uint64_t uam_sched_next(const uam_sched *s);
/* Fire timers whose deadline is <= now, in deadline order, at most
 * UAM_SCHED_MAX_FIRE of them. Returns the number fired; more may still be due
 * (uam_sched_next() <= now) when it returns UAM_SCHED_MAX_FIRE. */
unsigned uam_sched_run_due(uam_sched *s);
/* Idle: advance time to `when` (no-op if in the past), saturating at
 * UAM_SCHED_TIME_MAX. */
void     uam_sched_skip_to(uam_sched *s, uint64_t when);

/* Consistency checks for tests: the timer list is acyclic, sorted, and every
 * linked timer is marked armed. */
bool     uam_sched_check(const uam_sched *s);
unsigned uam_sched_count(const uam_sched *s);

#endif /* UAM_SCHED_H */
