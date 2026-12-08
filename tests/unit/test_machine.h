/*
 * test_machine.h - A machine for a unit test.
 *
 * tm_new makes a world of one machine, "main", with one hart of the given ISA, and
 * returns the machine (NULL if that fails, with the reason logged); tm_free frees its
 * world (NULL: nothing); tm_board is the machine of a board's world. Unit tests are tests of the core: they include the core's
 * headers (machine_core.h) and may reach inside a processor, an executor, the bus or the
 * scheduler, through the core's accessors (uam_machine_cpu, uam_machine_exec,
 * uam_machine_bus, uam_machine_sched), never through a machine's fields.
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

/* The machine "main" of a world `board` built from cfg (NULL if the build failed, the
 * world freed); tm_free frees it. */
static inline uam_machine *tm_board(const uam_board *board, const uam_board_config *cfg)
{
    uam_world *w = uam_world_new();
    /* TEMPORARY (stage 3b): uam_board_build in place of board->build */
    if (w && uam_board_build(board, w, cfg) == UAM_OK && uam_world_nmachines(w) == 1)
        return uam_world_machine(w, 0);
    uam_world_free(w);
    return NULL;
}

static inline void tm_free(uam_machine *m)
{
    if (m)
        uam_world_free(uam_machine_world(m));
}

#endif /* TEST_MACHINE_H */
