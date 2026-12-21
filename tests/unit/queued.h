/*
 * queued.h - The world tests on the crossing queues' path (REDESIGN 22.4, step 9's T2).
 *
 * Included first of the project's headers by a world test built a second time with
 * -DUAM_TEST_QUEUED (tests/meson.build: the `-queued` tests): every world the test seals
 * has its crossing events between thread groups go through crossing queues
 * (uam_world_set_crossing_queues, the internal switch the threaded runner turns on), on the
 * turn runner. What the test checks must come out the same as on the sender's path: same
 * logs, digests and records. A program whose worlds took no event in through a queue fails
 * at its end. (Not for the pair boards' tests: a remote window puts their two machines in
 * one thread group, whose events take the sender's way on either path.)
 */
#ifndef TEST_QUEUED_H
#define TEST_QUEUED_H

#include "threaded.h"   /* the -threaded builds (tests/unit/threaded.h) */

#ifdef UAM_TEST_QUEUED
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "uam/machine_core.h"

/* How many events the worlds freed took in through their queues: none at the end fails
 * the program (the path was not taken). */
static uint64_t test_queued_taken;

static void test_queued_report(void)
{
    if (!test_queued_taken) {
        fprintf(stderr, "queued: no crossing event went through a queue\n");
        fflush(NULL);
        _exit(1);
    }
}

static inline uam_status test_seal_queued(uam_world *w)
{
    static int told;
    if (!told++)
        atexit(test_queued_report);
    uam_world_set_crossing_queues(w, true);
    return (uam_world_seal)(w);
}

static inline void test_free_queued(uam_world *w)
{
    for (unsigned i = 0; w && i < w->n; i++)
        test_queued_taken += w->machines[i]->xin_taken;
    (uam_world_free)(w);
}
#define uam_world_seal(w) test_seal_queued(w)
#define uam_world_free(w) test_free_queued(w)
#endif

#endif /* TEST_QUEUED_H */
