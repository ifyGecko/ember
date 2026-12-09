/*
 * uam/dev/hpet.h - High Precision Event Timer (IA-PC HPET specification 1.0a):
 * a 64-bit main counter at 14.31818 MHz and three comparators, in a 1 KiB
 * register block (PC: 0xFED00000).
 *
 * Timer 0 can be periodic; every timer can run in 32-bit mode, edge- or
 * level-triggered. Interrupts go to I/O APIC pins (each timer's route field),
 * or, with legacy replacement enabled, timer 0 to ISA IRQ 0 and timer 1 to
 * IRQ 8. Front-side-bus (MSI) delivery is not offered.
 *
 * Line ends (uam/wire.h): outputs "route0" .. "route31", the I/O APIC pin a
 * route field names, and "legacy-irq0", "legacy-irq8", the ISA IRQs of legacy
 * replacement. The pins a comparator may be routed to (Tn_INT_ROUTE_CAP) are
 * the routes the board wired. A route that two timers drive is high from the
 * first that raises it until one lowers it.
 */
#ifndef UAM_DEV_HPET_H
#define UAM_DEV_HPET_H

#include "uam/device.h"
#include "uam/machine.h"
#include "uam/signal.h"

#define UAM_HPET_SIZE   0x400u
#define UAM_HPET_HZ     14318180u
#define UAM_HPET_TIMERS 3u

/* An HPET in m, counting on its clock (m's unless the board sets another) at that clock's
 * rate (uam_clock_hz); NULL with the reason logged. */
uam_device *uam_hpet_create(uam_machine *m, const char *name);
/* Legacy replacement is on: the board may silence the 8254 and RTC lines. */
bool        uam_hpet_legacy(uam_device *dev);

/* The PCI vendor ID the capabilities register reports (default 0). */
void        uam_hpet_set_vendor(uam_device *dev, uint16_t vendor);

#endif /* UAM_DEV_HPET_H */
