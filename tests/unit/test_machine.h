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
 */
#ifndef TEST_MACHINE_H
#define TEST_MACHINE_H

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

#endif /* TEST_MACHINE_H */
