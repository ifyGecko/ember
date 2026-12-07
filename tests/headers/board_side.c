/*
 * board_side.c - A board-side program, built with ember's installed headers alone
 * (tests/headers/header-check.sh): it places memory, reads a hart and runs the machine
 * through handles. Built with -DNAME_THE_BUS it also names the machine's bus as a field,
 * which must not compile: outside the core a machine's layout is not visible.
 */
#include <stdio.h>

#include "uam/machine.h"
#include "uam/space.h"

uam_status board_side_build(uam_machine *m);

uam_status board_side_build(uam_machine *m)
{
    uam_status st = uam_space_map_ram(uam_machine_space(m), "ram", 0, UAM_PAGE_SIZE);
    if (st != UAM_OK)
        return st;
    uam_hart *h = uam_machine_hart(m, 0);
    printf("pc=0x%llx waiting=%d\n", (unsigned long long)uam_hart_pc(h), uam_hart_waiting(h));
#ifdef NAME_THE_BUS
    (void)&m->bus;
#endif
    uam_machine_set_max_stall(m, UAM_DEFAULT_MAX_STALL);
    return uam_machine_run(m, 1) == UAM_STOP_ERROR ? UAM_ERR_INVALID : UAM_OK;
}
