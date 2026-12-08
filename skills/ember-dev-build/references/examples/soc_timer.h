/*
 * soc_timer.h - <SoC> free-running timer with a compare-match interrupt.
 */
#ifndef SOC_TIMER_H
#define SOC_TIMER_H

#include "uam/access.h"
#include "uam/device.h"
#include "uam/machine.h"
#include "uam/signal.h"

#define SOC_TIMER_SIZE 0x10u

/* The timer, created in m and counting on m's clock. ticks_per_count: virtual ticks
 * (= guest instructions) per counter increment; the board chooses it from the counter's
 * clock and its own ticks-per-microsecond. NULL with the reason logged. */
uam_device *soc_timer_create(uam_machine *m, const char *name, uint64_t ticks_per_count);
uam_signal *soc_timer_irq_line(uam_device *dev);

#endif
