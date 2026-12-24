/*
 * interp_bus.c - The interpreter's bus-timed form (uam_interp_block_bus, exec.h).
 *
 * interp.c's cycle form with the accesses of a block made at their offsets (bus timing,
 * ir.h, "An access's offset"; REDESIGN 23.3), in a translation unit of its own and outside
 * the hot group (hot.h): the run loop's cycle form calls it for a hart placed with
 * uam_hart_set_bus_timing, and every other hart's cycle form is compiled as it was.
 */
#define UAM_INTERP_CYCLES 1
#define UAM_INTERP_BUS 1
#include "interp.c"
