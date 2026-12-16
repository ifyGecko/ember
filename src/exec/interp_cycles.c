/*
 * interp_cycles.c - The interpreter's cycle form (uam_interp_block_cycles, exec.h).
 *
 * interp.c's block loop with `cyc` true, in a translation unit of its own so that the
 * instruction clock's form in interp.c is compiled exactly as before (REDESIGN 19.6).
 * The run loop's cycle form (run_cycles.c) calls it, for a hart whose clock is a cycle
 * clock (sched.h).
 */
#define UAM_INTERP_CYCLES 1
#include "interp.c"
