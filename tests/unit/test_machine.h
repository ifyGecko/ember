/*
 * test_machine.h - A machine for a unit test.
 *
 * tm_new makes a world of one machine, "main", with one hart of the given ISA, and
 * returns the machine (NULL if that fails, with the reason logged); tm_free frees its
 * world (NULL: nothing). Unit tests are tests of the core: they include the core's
 * headers (machine_core.h) and may reach inside a processor, an executor, the bus or the
 * scheduler, through the core's accessors (uam_machine_cpu, uam_machine_exec,
 * uam_machine_bus, uam_machine_sched), never through a machine's fields. tm_seal seals
 * the machine's world (uam_world_seal) once the test has placed and joined what it
 * places: joins carried out, seal ops run, the machine reset at its reset pc (unless it
 * was reset before). It returns the machine, or NULL if sealing failed.
 *
 * A test goes: tm_new, place and join (devices with uam_space_map_device and uam_connect,
 * CPU models set), then seal, then run. RAM and ROM may be mapped at any time. Most tests
 * start their code at an entry of their own: tm_seal_at(m, entry) makes entry the reset
 * pc and seals, so that the machine's first reset, sealing's, is at entry; a test resets
 * again (uam_machine_reset) only where it did before, to start over. tm_sealed seals at
 * the reset pc the machine has: a machine that only holds devices a test maps on a bus of
 * its own is sealed with it once they are placed, before the test drives them. With either,
 * a machine that does not seal ends the test there (exit status 1, the reason logged).
 */
#ifndef TEST_MACHINE_H
#define TEST_MACHINE_H

#include <stdio.h>
#include <stdlib.h>

#include "uam/machine_core.h"

static inline uam_machine *tm_new(const uam_isa *isa)
{
    uam_world *w = uam_world_new();
    uam_machine *m = w ? uam_machine_new(w, "main") : NULL;
    if (!m || !uam_machine_add_hart(m, "hart0", isa)) {
        uam_world_free(w);
        m = NULL;
    }
    return m;
}

static inline void tm_free(uam_machine *m)
{
    if (m)
        uam_world_free(uam_machine_world(m));
}

static inline uam_machine *tm_seal(uam_machine *m)
{
    return m && uam_world_seal(uam_machine_world(m)) == UAM_OK ? m : NULL;
}

static inline uam_machine *tm_sealed(uam_machine *m)
{
    if (!tm_seal(m)) {
        fprintf(stderr, "FAIL: sealing the test's machine\n");
        exit(1);
    }
    return m;
}

static inline uam_machine *tm_seal_at(uam_machine *m, uint64_t entry)
{
    if (m)
        uam_machine_set_reset_pc(m, entry);
    return tm_sealed(m);
}

#endif /* TEST_MACHINE_H */
