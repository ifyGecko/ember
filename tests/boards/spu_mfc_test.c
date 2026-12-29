/*
 * spu_mfc_test.c - "spu-mfc-test": spu-ref (boards/spu_ref.c) plus main storage, a second
 * space, and for each SPU a memory flow controller (uam/dev/spu_mfc.h) between it and the
 * SPU's local store. ember's tests only: only uam-test-run registers it.
 *
 * Main storage ("memory"), the same for every SPU:
 *   0x00000000  "main-ram", 1 MiB
 *   0xFFFF0000  "high-ram", 128 KiB: 64 KiB on either side of 4 GiB
 *
 * Options, beside spu-ref's (cpus, dfcmp, clock, --ram, --image spu=PATH):
 *   delay=N   ticks from a command to its completion (default 0: inside the wrch)
 *   queue=N   commands an SPU's queue holds (default 16)
 */
#include <stdio.h>
#include <stdlib.h>

#include "uam/boards.h"
#include "uam/dev/spu_mfc.h"
#include "uam/isa/spu.h"
#include "uam/world.h"

#include "test_boards.h"

static uam_status add_mfc(uam_machine *m, uam_space *main, unsigned i, const uam_spu_mfc_config *base)
{
    uam_hart *h = uam_machine_hart(m, i);
    char name[16], ls[16], joint[2][2][32];
    snprintf(name, sizeof(name), "mfc%u", i);
    snprintf(ls, sizeof(ls), "ls%u", i);
    uam_spu_mfc_config c = *base;
    c.local = uam_hart_space(h);
    c.main = main;
    c.local_size = (uint32_t)uam_region_info_of(uam_space_region(c.local, ls)).size;
    if (!uam_spu_mfc_create(m, name, &c))
        return UAM_ERR_INVALID;
    snprintf(joint[0][0], sizeof(joint[0][0]), "hart%u:mfc", i);
    snprintf(joint[0][1], sizeof(joint[0][1]), "mfc%u:mfc", i);
    snprintf(joint[1][0], sizeof(joint[1][0]), "mfc%u:events", i);
    snprintf(joint[1][1], sizeof(joint[1][1]), "hart%u:events", i);
    const uam_status st = uam_port_join_named(m, joint[0][0], joint[0][1]);
    return st != UAM_OK ? st : uam_port_join_named(m, joint[1][0], joint[1][1]);
}

static uam_status spu_mfc_test_build(uam_world *w, const uam_board_config *cfg)
{
    uam_status st = uam_board_spu_ref.build(w, cfg);
    if (st != UAM_OK)
        return st;
    uam_machine *m = uam_world_machine(w, 0);
    uam_machine_set_board_name(m, "spu-mfc-test");
    uam_space *main = uam_space_new(m, "memory");
    if (!main || (st = uam_space_map_ram(main, "main-ram", 0, 0x100000)) != UAM_OK
        || (st = uam_space_map_ram(main, "high-ram", 0xFFFF0000, 0x20000)) != UAM_OK)
        return main ? st : UAM_ERR_INVALID;
    const char *delay = uam_board_config_option(cfg, "delay"), *queue = uam_board_config_option(cfg, "queue");
    const uam_spu_mfc_config c = { .delay = delay ? (uint32_t)strtoul(delay, NULL, 0) : 0,
                                   .queue = queue ? (uint32_t)strtoul(queue, NULL, 0) : 0 };
    for (unsigned i = 0; st == UAM_OK && i < uam_machine_nharts(m); i++)
        st = add_mfc(m, main, i, &c);
    return st;
}

const uam_board test_board_spu_mfc = {
    .name = "spu-mfc-test",
    .description = "spu-ref plus main storage and a memory flow controller for each SPU "
                   "(-o delay=N, -o queue=N; tests only)",
    .build = spu_mfc_test_build,
};
