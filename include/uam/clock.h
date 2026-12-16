/*
 * uam/clock.h - A machine's clock, as boards and devices see it.
 *
 * Virtual time is measured in ticks:
 *
 *     now = instructions issued + ticks skipped while every hart waits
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
 * Dependencies: common.h.
 */
#ifndef UAM_CLOCK_H
#define UAM_CLOCK_H

#include "uam/common.h"

typedef struct uam_clock uam_clock;
typedef struct uam_timer uam_timer;
typedef void (*uam_timer_fn)(void *ctx);

struct uam_timer {              /* the clock's to link and unlink: owners read nothing here */
    uint64_t     when;   /* absolute tick of the machine's timeline (its clock) */
    uam_timer_fn fn;
    void        *ctx;
    bool         armed;
    uam_timer   *next;   /* sorted by when, ties in the order armed; owned by the clock */
    uam_clock   *clock;  /* the clock it was last armed on; NULL: the machine's clock */
    uint64_t     due;    /* its deadline in that clock's count; unused on the machine's */
};

/* The virtual-time horizon: time saturates here, and a run stops (UAM_STOP_TIME_LIMIT)
 * instead of going past it. */
#define UAM_SCHED_TIME_MAX (UINT64_C(1) << 62)

/* Initialise a timer once, when its owner is created. Never re-initialise an
 * armed timer: cancel it (e.g. in a reset handler) instead. Debug builds abort
 * when a re-initialised timer that is still linked is armed again. */
void     uam_timer_init(uam_timer *t, uam_timer_fn fn, void *ctx);

/* The clock's rate: ticks per emulated second. A parameter of the clock, set before
 * sealing (UAM_ERR_SEALED after it; 0 is refused with UAM_ERR_INVALID); a machine's clock
 * has UAM_CLOCK_DEFAULT_HZ unless its board sets another. */
#define UAM_CLOCK_DEFAULT_HZ UINT64_C(100000000)
uam_status uam_clock_set_hz(uam_clock *c, uint64_t hz);
uint64_t   uam_clock_hz(const uam_clock *c);

/* The clock's time now, in ticks. A device serving an access asks uam_device_now
 * (device.h) instead: the time of that access. */
uint64_t uam_clock_now(const uam_clock *c);
/* Arm `t` for the absolute tick `when` (re-arming an armed timer moves it); cancel it. */
void     uam_clock_arm(uam_clock *c, uam_timer *t, uint64_t when);
void     uam_clock_cancel(uam_clock *c, uam_timer *t);
/* The earliest armed deadline, or UINT64_MAX if none. */
uint64_t uam_clock_next(const uam_clock *c);

#endif /* UAM_CLOCK_H */
