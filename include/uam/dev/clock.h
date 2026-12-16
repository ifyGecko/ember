/*
 * uam/dev/clock.h - Converting a clock's ticks to a device's own clock.
 *
 * Virtual time counts ticks; a clock's rate (uam_clock_hz, clock.h) says what a tick is
 * worth, the number of ticks per emulated second (e.g. 1000000000: one instruction is a
 * nanosecond), and the board states it once on its clock. A device with its own input
 * clock (an 8254 at 1.193182 MHz, an ACPI timer at 3.579545 MHz) converts with these
 * helpers through the clock it counts on, exactly and without drift as long as that
 * clock's rate never changes and is a whole number of Hz (uam_clock_hz is the rate
 * rounded down): every clock a board does not reprogram. A device on a clock node whose
 * ratio changes at run time (clock.h) counts that clock's cycles (uam_clock_now) instead.
 */
#ifndef UAM_DEV_CLOCK_H
#define UAM_DEV_CLOCK_H

#include "uam/clock.h"
#include "uam/common.h"

/* Device-clock cycles, at `dev_hz`, elapsed by tick `ticks` of clock `c`. */
static inline uint64_t uam_clock_cycles(const uam_clock *c, uint64_t ticks, uint64_t dev_hz)
{
    return (uint64_t)((unsigned __int128)ticks * dev_hz / uam_clock_hz(c));
}

/* The first tick of clock `c` at which `cycles` device-clock cycles, at `dev_hz`, have
 * elapsed (the ceiling); UINT64_MAX (never) when that lies beyond the range of virtual
 * time. */
static inline uint64_t uam_clock_ticks(const uam_clock *c, uint64_t cycles, uint64_t dev_hz)
{
    const uint64_t hz = uam_clock_hz(c);
    unsigned __int128 t = ((unsigned __int128)cycles * hz + dev_hz - 1) / dev_hz;
    return t > UINT64_MAX ? UINT64_MAX : (uint64_t)t;
}

#endif /* UAM_DEV_CLOCK_H */
