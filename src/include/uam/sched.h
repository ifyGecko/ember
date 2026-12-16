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
 * Dependencies: common.h, clock.h.
 */
#ifndef UAM_SCHED_H
#define UAM_SCHED_H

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
