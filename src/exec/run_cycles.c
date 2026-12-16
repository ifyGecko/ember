/*
 * run_cycles.c - The run loop's cycle form (uam_run_harts_cycles, exec.h).
 *
 * run.c's run loop and uam_run_harts with UAM_RUN_CYCLES 1, in a translation unit of
 * their own so that the instruction clock's run loop in run.c is compiled exactly as
 * before (REDESIGN 19.6): the loop's body is run_loop.inc with `cyc` true, the clock
 * follows the hart's time (run_on, below), and blocks run on the interpreter's cycle form.
 * The helpers of run.c it does not use (those of run.c's public functions, which are
 * run.c's own) are left unused here.
 */
#include "uam/exec.h"

#include "uam/sched.h"

/* The timeline follows the time of the hart about to run (run_on), which catches up with
 * it first if the timeline moved ahead while it did not run. */
#define cycles_on(r, cpu) uam_cycle_catch_up((r)->sched, uam_cycle_of((cpu)->clock))

#pragma GCC diagnostic ignored "-Wunused-function"
#define UAM_RUN_CYCLES 1
#define uam_run_harts uam_run_harts_cycles
#include "run.c"
