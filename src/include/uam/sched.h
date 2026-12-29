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
 * skipped while it waited. That is the instruction clock; where the harts count on cycle
 * clocks `icount` points at the running hart's cycles, or at the tick they come to, and now
 * follows that hart's time ("A cycle clock", below).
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
    /* Passive timers (clock.h, uam_clock_arm_passive), sorted by `when`, ties in the order
     * armed: never a deadline of anything the guest's run reads (uam_sched_next never sees
     * them: not a barrier of rounds, an idle's target, a stall round or a wake), in no
     * snapshot. NULL: none, and then nothing of them is read but this pointer. */
    uam_timer        *passive;
    uam_timer        *passive_firing;   /* the one whose callback runs (re-armed after it
                                         * unless the callback armed or cancelled it) */
    uint64_t          due_to;   /* while uam_sched_run_due_to fires: its T; else UINT64_MAX */
    uint64_t          ran_to;   /* the time limit the machine's last run ended at, where its
                                 * time rests past it (a clock slower than its root, a branch's
                                 * delay slot: at most an instruction); else UINT64_MAX. In no
                                 * snapshot */
    uint32_t          grants;   /* grant timers fired (a link node's wait for its hub, link.c)
                                 * since the run loop last looked: no stall rounds (run.c) */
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

/* The brick types of a clock node ("clock-node") and of a cycle clock ("cycle-clock"),
 * clock_node.c. */
extern const uam_brick_type uam_clock_node_type;
extern const uam_brick_type uam_cycle_clock_type;

/* A derived clock: a node, or a cycle clock (a node too, below); not the root. */
static inline bool uam_clock_is_node(const uam_clock *c)
{
    return c->brick.type == &uam_clock_node_type || c->brick.type == &uam_cycle_clock_type;
}
static inline bool uam_clock_is_cycle(const uam_clock *c)
{
    return c->brick.type == &uam_cycle_clock_type;
}
/* The node a clock is (uam_clock_is_node). */
static inline uam_node_clock *uam_node_of(const uam_clock *c)
{
    return UAM_CONTAINER_OF((uam_clock *)c, uam_node_clock, clock);
}

/*
 * A cycle clock (clock.h, uam_cycle_clock): a node whose count is not derived from the
 * timeline but is its hart's time, cpu->cycles, which the hart advances by the cost of
 * what it runs; the timeline follows it instead. Its ratio, gate, epoch and index are a
 * node's (it is in the machine's node table, of type uam_cycle_clock_type), and its
 * timers are a node's: a count of it, at the tick the hart reaches it, tick(due). With
 * its hart running, the timeline stands at tick(cycles) (sched.h's `now`):
 *
 *   ratio 1 (num == den): the scheduler counts the hart's cycles themselves, icount =
 *     &cpu->cycles and idle = t0 - c0, so that nothing is done per instruction;
 *   otherwise: it counts `tl`, tick(cycles) (shadow true). The run loop and the
 *     interpreter's cycle form set it whenever cycles move; native code does not, nor do
 *     its bridges: the run loop sets it once native code returns, and what reads the time
 *     from within a bridge sets it first (uam_machine_time_sync: uam_clock_now,
 *     uam_device_now, a clock's change), so that a reader sees what it would have had the
 *     timeline followed every cycle.
 *
 * When the timeline has moved ahead of the hart (an idle skip, a skip of the host or a
 * link node, between runs), the hart catches up to the first of its cycles at or past it,
 * uam_cycle_first: those are its idle cycles.
 *
 * On a machine of several harts (`shared`, REDESIGN 19.9) the harts keep time apart and
 * take turns in rounds of time (run.c); the timeline is monotone: the latest time any hart
 * has shown it. A hart that runs is followed through its shadow at every ratio, `tl` being
 * the later of `lo` (the timeline when its turn began) and tick(cycles); a hart behind the
 * timeline runs from its own time and does not catch up to it (it catches up only when it
 * waits, to the end of its turn, run.c). `cur` is the machine's slot naming the cycle clock
 * of the hart that runs (uam_machine.cycle, machine_core.h), which the run loop points at
 * each hart's as its turn begins, so that the readers sync that hart's shadow.
 */
typedef struct uam_cycle_node {
    uam_node_clock node;       /* first: a cycle clock is a node */
    uint64_t      *cycles;     /* its hart's cpu->cycles (sealing binds it); NULL before */
    uint64_t       tl;         /* the timeline while the ratio is not 1 (shadow) */
    bool           shadow;     /* the scheduler counts tl, kept at tick(*cycles) */
    uint64_t       idle;       /* cycles its hart caught up while waiting (--stats) */
    /* Several harts (above); 0, false and NULL on a machine of one. */
    uint64_t       lo;         /* the timeline when its hart's turn began: tl is not below */
    bool           shared;     /* its machine has several harts, each on a cycle clock */
    struct uam_cycle_node **cur;   /* the machine's slot of the running hart's cycle clock */
} uam_cycle_node;

static inline uam_cycle_node *uam_cycle_of(const uam_clock *c)
{
    return UAM_CONTAINER_OF((uam_clock *)c, uam_cycle_node, node.clock);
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
/* A cycle clock: the first of its counts at whose tick the timeline is at or past T (its
 * epoch's c0 if T is at or before t0): count(T - 1) + 1 by the epoch, the hart's deadline
 * for a timer due at T. Saturating at UINT64_MAX. Inline at ratio 1 (no division) and at
 * a whole divider (a division in 64 bits); uam_cycle_first_ratio otherwise. */
uint64_t uam_cycle_first_ratio(const uam_cycle_node *cc, uint64_t T);
static inline uint64_t uam_cycle_first(const uam_cycle_node *cc, uint64_t T)
{
    const uam_node_clock *c = &cc->node;
    if (c->num != c->den) {
        if (c->num != 1 || T <= c->t0)
            return uam_cycle_first_ratio(cc, T);
        /* a whole divider: count(T - 1) + 1 in 64 bits (< 2^64 / den + c0 + 1) */
        const uint64_t r = (T - 1 - c->t0) / c->den;
        return r >= UINT64_MAX - c->c0 ? UINT64_MAX : c->c0 + r + 1;
    }
    if (T <= c->t0)   /* ratio 1: no division */
        return c->c0;
    return T - c->t0 > UINT64_MAX - c->c0 ? UINT64_MAX : c->c0 + (T - c->t0);
}
/* Point s at the hart's time under cc's epoch (above): the timeline now stands at
 * tick(*cc->cycles) (several harts: at the later of that and lo). */
void     uam_cycle_follow(uam_sched *s, uam_cycle_node *cc);
/* The hart catches up with the timeline if it is ahead (its cycles to uam_cycle_first of
 * now, counted idle), then s follows it. Inline when nothing moved: s counts the hart's
 * cycles under its epoch (ratio 1), or its shadow with nothing added. On a machine of
 * several harts the hart does not catch up: the timeline stands where it is (lo = now)
 * and follows the hart from there once it is past. */
void     uam_cycle_catch_up_moved(uam_sched *s, uam_cycle_node *cc);
static inline void uam_cycle_catch_up(uam_sched *s, uam_cycle_node *cc)
{
    const uam_node_clock *c = &cc->node;
    if (cc->shadow ? s->icount == &cc->tl && !s->idle
                   : s->icount == cc->cycles && s->idle == c->t0 - c->c0 && c->num == c->den)
        return;
    uam_cycle_catch_up_moved(s, cc);
}
/* uam_clock_tick_of of a cycle clock: its first tick at count `cyc`. At a whole divider
 * (num 1: a clock at 1/den of the root, an 8051's twelfth) a multiply, t0 + (cyc - c0) *
 * den, saturating as uam_clock_tick_of does (uam_cycle_tick_whole); at any other ratio
 * the division. */
static inline uint64_t uam_cycle_tick_whole(const uam_cycle_node *cc, uint64_t cyc)
{
    const uam_node_clock *c = &cc->node;
    if (cyc <= c->c0)
        return c->t0;
    uint64_t d, r;
    if (__builtin_mul_overflow(cyc - c->c0, c->den, &d) || __builtin_add_overflow(d, c->t0, &r))
        return UINT64_MAX;
    return r;
}
static inline uint64_t uam_cycle_tick(const uam_cycle_node *cc, uint64_t cyc)
{
    return cc->node.num == 1 ? uam_cycle_tick_whole(cc, cyc)
                             : uam_clock_tick_of(&cc->node.clock, cyc);
}
/* The hart's cycles moved (a cost, a stall), or the time is read: the timeline with them,
 * never below where it stood when the hart's turn began (lo: 0 on a machine of one hart). */
static inline void uam_cycle_moved(uam_cycle_node *cc)
{
    if (cc->shadow) {
        const uint64_t t = uam_cycle_tick(cc, *cc->cycles);
        cc->tl = t < cc->lo ? cc->lo : t;
    }
}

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
/* The next word of a record, not taken from it; 0: the record ends before (state.c). */
uint32_t uam_state_peek_u32_(const struct uam_state_reader *r);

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
/* The same for timers whose deadline is <= T, whatever now is: on a machine of several harts
 * on cycle clocks, where a timer fires once every hart has reached it (run.c, rounds). */
unsigned uam_sched_run_due_to(uam_sched *s, uint64_t T);
/* (Both below in the ticks of the root clock, as `now` is: a machine's own clock's.) */
/* The tick up to which things are due, for a timer's callback that hands over a queue of its
 * own by deadline (now: the clock's): now, but in uam_sched_run_due_to at most its T. On a machine in rounds now
 * is the time of the hart furthest on: what is due past T comes in a later round, whether or
 * not it is queued already. */
static inline uint64_t uam_sched_due_now(const uam_sched *s, uint64_t now)
{
    return now < s->due_to ? now : s->due_to;
}
/* The tick an event from another machine is on time from (now: the clock's): now, or the limit of the last run
 * where the machine rests past it. The limit is what the machine was granted, and an event
 * due exactly there may still come: it is queued for its tick as one that came before the
 * run is, and fires when the machine runs next. */
static inline uint64_t uam_sched_on_time(const uam_sched *s, uint64_t now)
{
    return now < s->ran_to ? now : s->ran_to;
}
/* uam_sched_run_due, with the deadline of each timer in *at while its callback runs (a
 * bus-timed hart's, exec.h: the time a change its callback makes is stamped with). */
unsigned uam_sched_run_due_noting(uam_sched *s, uint64_t *at);
/* Idle: advance time to `when` (no-op if in the past), saturating at
 * UAM_SCHED_TIME_MAX. */
void     uam_sched_skip_to(uam_sched *s, uint64_t when);

/* Passive timers (clock.h; run.c says where each form of the run fires them). Arm t to
 * fire at the multiples of `period` (>= 1) from the first at or past `settled` (and
 * `period`), re-armed a period on after each fire: its period kept in t->due, t->clock
 * NULL; cancel it. */
void     uam_sched_arm_passive(uam_sched *s, uam_timer *t, uint64_t settled, uint64_t period);
void     uam_sched_cancel_passive(uam_sched *s, uam_timer *t);
/* The tick at whose completion the first fires, when + 1 (UINT64_MAX: none; a passive
 * timer's tick is at most UAM_SCHED_TIME_MAX). */
static inline uint64_t uam_sched_passive_end(const uam_sched *s)
{
    return s->passive ? s->passive->when + 1 : UINT64_MAX;
}
/* Fire every passive timer due before T (when < T: its tick complete), in order, each
 * re-armed a period on; one re-armed before T fires in the same call. Out of line. */
void     uam_sched_run_passive(uam_sched *s, uint64_t T);
static inline void uam_sched_run_passive_before(uam_sched *s, uint64_t T)
{
    if (__builtin_expect(s->passive != NULL, 0) && s->passive->when < T)
        uam_sched_run_passive(s, T);
}
/* After a restore: every passive timer to its first tick at or past `settled` (and its
 * period), the phase k * period (uam_machine_settled, clock.h). */
void     uam_sched_passive_rearm(uam_sched *s, uint64_t settled);

/* Consistency checks for tests: the timer list is acyclic, sorted, and every
 * linked timer is marked armed. */
bool     uam_sched_check(const uam_sched *s);
unsigned uam_sched_count(const uam_sched *s);

#endif /* UAM_SCHED_H */
