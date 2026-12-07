/*
 * test_machine.h - A machine for a unit test.
 *
 * tm_new allocates a machine of the given ISA and initialises it (NULL if that fails,
 * with the reason logged); tm_free finishes and frees it (NULL: nothing). Unit tests are
 * tests of the core: they include the core's headers (machine_core.h) and may reach
 * inside a processor, an executor, the bus or the scheduler, through the core's
 * accessors (uam_machine_cpu, uam_machine_exec, uam_machine_bus, uam_machine_sched),
 * never through a machine's fields.
 */
#ifndef TEST_MACHINE_H
#define TEST_MACHINE_H

#include <stdlib.h>

#include "uam/machine_core.h"

static inline uam_machine *tm_new(const uam_isa *isa)
{
    uam_machine *m = calloc(1, sizeof(*m));
    if (m && uam_machine_init(m, isa) != UAM_OK) {
        uam_machine_fini(m);
        free(m);
        m = NULL;
    }
    return m;
}

static inline void tm_free(uam_machine *m)
{
    if (m) {
        uam_machine_fini(m);
        free(m);
    }
}

#endif /* TEST_MACHINE_H */
