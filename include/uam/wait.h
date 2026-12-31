/*
 * uam/wait.h - Running a machine until something has happened in it: a time, a frame, a place
 * in the guest's run reached, a condition true.
 *
 * The words are those of the scripted input file's waits (input.h), and of the monitor's
 * `until` (monitor.h):
 *
 *   wait TIME          TIME after now
 *   at TIME            at TIME of the machine's root clock
 *   frame N            at the tick frame N begins (uam_machine_set_frames)
 *   wait N frames      at the N-th frame to begin after now (N at least 1)
 *   on WHERE[,hart=NAME][,space=NAME][,len=N][,if COND]...[,count=N]
 *                      a tick after the place was reached the N-th time (1 unless given): the
 *                      WHERE, items and expressions of a rule (rules.h) with no action
 *   poll TIME [hart=NAME] COND
 *                      at the first of now + TIME, now + 2 TIME, ... at which COND is not 0: for
 *                      what no access of a hart shows, such as memory a device writes. The
 *                      registers and the mapping are the named hart's, else the first's
 *
 * TIME is N (ticks), or N ns, us, ms or s, rounded up to ticks. A time or a frame past passes at
 * once. What a condition cannot read (an unmapped address, a device with no peek handler) counts
 * as 0, and so does memory seen through a window to another machine (remote windows, world.h),
 * whose time a look does not bring up: a line at UAM_LOG_INFO says so once.
 *
 * Every wait passes at a tick the guest's run decides, the same on the interpreter and the JIT
 * and however the run was cut before. The guest cannot see a run that stopped for one: go on,
 * and it is the run that never stopped. So a program that runs until a wait passes, acts, and
 * runs until the next makes one run every time, and a recording of it replays (record.h).
 *
 * A place, in more detail. A pc counts on arrival, before its instruction executes; an access as
 * its instruction completes. Where harts of a machine on cycle clocks stand apart in time (a run
 * paused inside a round, clock.h), a poll sees what a run bounded at that tick leaves.
 *
 * Dependencies: machine.h, rules.h.
 */
#ifndef UAM_WAIT_H
#define UAM_WAIT_H

#include "uam/machine.h"
#include "uam/rules.h"

/*
 * Run m until `wait` ("frame 120", "at 2 s", "on pc=main_loop,count=3", "poll 1000 [x]==1")
 * passes, or limit ticks have gone by (0: none).
 *
 *   UAM_STOP_NONE        the wait passed: m stands at its tick
 *   UAM_STOP_TIME_LIMIT  the limit came first, or m's own (uam_machine_set_max_time)
 *   UAM_STOP_ERROR       refused, m not run and `why` (n bytes; NULL: logged) says it: words that
 *                        are no wait, a place or condition m does not have, frames it does not
 *                        declare, a world not sealed, of several machines (their scripts can
 *                        wait, input.h) or on threads, a call from inside m's run. Or the run
 *                        itself ended in an error, with `why` empty
 *   else                 the run's own reason (uam_machine_run): the wait has not passed. Called
 *                        again, an `on` counts from 0, a poll and a `wait` from the time then
 *
 * Another hook that stops the run where the wait's last arrival is counted wins: UAM_STOP_HOOK. A
 * machine asleep with nothing armed goes on to the tick of a time, a frame, a look or the limit;
 * an `on` without a limit ends there as a run does (UAM_STOP_DEADLOCK). A poll that finds no
 * instruction executed between uam_machine_set_max_stall of its looks in a row ends as a
 * livelock does.
 */
uam_stop_reason uam_machine_run_until(uam_machine *m, const char *wait, uint64_t limit, char *why,
                                      size_t n);

/* What a name in a wait's expressions is worth, where it is no register: for the waits of every
 * script whose stream m takes and of every run until one passes, read from now on (NULL: no
 * names, as before the first call). uam-run gives its image's symbols. */
void uam_machine_set_wait_symbols(uam_machine *m, uam_rule_symbol_fn fn, void *ctx);

#endif /* UAM_WAIT_H */
