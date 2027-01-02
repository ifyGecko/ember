/*
 * threaded.h - The world tests on the threaded runner (REDESIGN 22.12, step 9's T3).
 *
 * Included first of the project's headers by a world test built again with
 * -DUAM_TEST_THREADED (tests/meson.build: the `-threaded` tests): every world the test
 * seals without a runner of its own gets the threaded runner (a worker a thread group, as
 * many as the host's processors; with UAM_TEST_THREADED_SEED, a perturbed schedule,
 * uam_threaded_runner_config.perturb_seed: that seed and the count of worlds before this one,
 * one world in four on the workers its seed draws, which may be one, the others on as many as
 * they have thread groups and the host processors). What the test checks must come out as on
 * the turn runner: same logs, digests and records. A world the test gives the turn runner
 * itself (uam_world_add_turn_runner) keeps it. A program none of whose worlds ran on two
 * workers or more fails at its end (the threaded runner's path was not taken).
 */
#ifndef TEST_THREADED_H
#define TEST_THREADED_H

#ifdef UAM_TEST_THREADED
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "uam/world.h"

static unsigned test_threaded_worlds;   /* worlds sealed on two workers or more */

static void test_threaded_report(void)
{
    if (!test_threaded_worlds) {
        fprintf(stderr, "threaded: no world ran on two workers or more\n");
        fflush(NULL);
        _exit(1);
    }
}

static inline uam_status test_seal_threaded(uam_world *w)
{
    static int told;
    if (!told++)
        atexit(test_threaded_report);
    if (!uam_world_runner(w)) {
        uam_threaded_runner_config c = { 0 };
#ifdef UAM_TEST_THREADED_SEED
        static unsigned nth;
        c.perturb_seed = UAM_TEST_THREADED_SEED + nth;
        if (nth++ % 4) {   /* (drawn for every world, the one seed gave two groups one worker) */
            const long procs = sysconf(_SC_NPROCESSORS_ONLN);
            c.threads = procs < 1 ? 1 : procs > 64 ? 64 : (unsigned)procs;
        }
#endif
        uam_world_add_threaded_runner(w, "runner", &c);
    }
    const uam_status st = (uam_world_seal)(w);
    test_threaded_worlds += st == UAM_OK && uam_world_workers(w) >= 2;
    return st;
}
#define uam_world_seal(w) test_seal_threaded(w)
#endif

#endif /* TEST_THREADED_H */
