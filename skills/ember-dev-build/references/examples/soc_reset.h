/*
 * soc_reset.h - <SoC> reset/clock block: chip reset, clock-status polls.
 */
#ifndef SOC_RESET_H
#define SOC_RESET_H

#include "uam/access.h"
#include "uam/device.h"
#include "uam/machine.h"
#include "uam/signal.h"

#define SOC_RESET_SIZE 0x100u

/* The block, created in m; NULL with the reason logged. Line end (uam/wire.h): output
 * "reset", raised when the guest resets the chip. Board: wire it to the machine's
 * "reset:system" (uam_machine_resets). */
uam_device *soc_reset_create(uam_machine *m, const char *name);

#endif
