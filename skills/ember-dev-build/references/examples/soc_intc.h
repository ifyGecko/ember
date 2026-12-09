/*
 * soc_intc.h - <SoC> cascaded interrupt controller: 32 inputs, one output.
 */
#ifndef SOC_INTC_H
#define SOC_INTC_H

#include "uam/access.h"
#include "uam/device.h"
#include "uam/machine.h"
#include "uam/signal.h"

#define SOC_INTC_SIZE 0x8u

/* The controller, created in m; NULL with the reason logged. Line ends (uam/wire.h):
 * inputs "in0" .. "in31" (bit n of STATUS), output "out" (wire it to a CPU input such as
 * "hart0:hw0", or to a parent controller's input). */
uam_device *soc_intc_create(uam_machine *m, const char *name);

#endif
