/*
 * uam/dev/gptimer.h - A general-purpose timer: one down-counter in ticks of its clock
 * (the machine's, or the one the board joins it to: a hart's cycle clock counts that
 * hart's cycles), one-shot or periodic, with an interrupt line. For boards whose CPU
 * architecture has no timer of its own (8-bit AVR).
 *
 * Register map (offsets from base), 32 bits each, little-endian; any access width
 * (an 8-bit CPU programs a register a byte at a time):
 *   0x0 CTRL    bit 0 EN (counting), bit 1 PERIODIC (reload on expiry), bit 2 IE.
 *               Setting EN starts a period of LOAD ticks; clearing it stops the count.
 *   0x4 STATUS  bit 0 IF: set when the count expires; write 1 to clear.
 *   0x8 LOAD    ticks per period (0: never expires). Writing it while counting starts
 *               a new period.
 *   0xC COUNT   ticks left in the current period (read-only; 0 when stopped)
 * The line is IF & IE. A one-shot timer clears EN when it expires.
 *
 * Line ends (uam/wire.h): output "irq", IF & IE. Port ends (uam/port.h): offer "irq", a
 * notify that clears IF (its argument is not read), the acknowledge of a CPU that clears
 * the flag when it takes the vector (an AVR hart's "ack<v>").
 */
#ifndef UAM_DEV_GPTIMER_H
#define UAM_DEV_GPTIMER_H

#include "uam/device.h"
#include "uam/machine.h"
#include "uam/signal.h"

#define UAM_GPTIMER_SIZE 0x10u

/* A timer in m, counting on m's clock; NULL with the reason logged. */
uam_device *uam_gptimer_create(uam_machine *m, const char *name);

#endif /* UAM_DEV_GPTIMER_H */
