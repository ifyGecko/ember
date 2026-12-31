/*
 * view_test.c - "arm-view-test" and "mips-view-test": arm-ref and mips-ref (their options too)
 * plus two copiers (copier.h) behind the first hart's own translation (uam_hart_offer_dma_map,
 * uam/dma_map.h). ember's tests only: tests/view's guest runs on both.
 *
 *   "copier0"  at 0x1C002000 on arm, physical 0x1FD02000 on mips: the hart's view "dma-map", at
 *              the supervisor's privilege
 *   "copier1"  0x100 above it: "dma-map-user", at the user's
 *
 *   -o delay=N   a copy takes place N units of the machine's clock after it is started; 0, at
 *                once, unless given
 */
#include <stdlib.h>

#include "uam/boards.h"
#include "uam/dma_map.h"
#include "uam/world.h"

#include "copier.h"
#include "test_boards.h"

static uam_status view_test_build(uam_world *w, const uam_board_config *cfg, const uam_board *ref,
                                  const char *name, uint64_t base)
{
    static const char *const dev[2] = { "copier0", "copier1" }, *const end[2] = { "dma-map", "dma-map-user" };
    static const unsigned priv[2] = { UAM_DMA_VIEW_SUPERVISOR, UAM_DMA_VIEW_USER };
    uam_status st = ref->build(w, cfg);
    if (st != UAM_OK)
        return st;
    uam_machine *m = uam_world_machine(w, 0);
    uam_machine_set_board_name(m, name);
    uam_hart *h = uam_machine_hart(m, 0);
    const char *delay = uam_board_config_option(cfg, "delay");
    for (unsigned i = 0; i < 2; i++) {
        uam_device *c = test_copier_create(m, dev[i], delay ? (uint32_t)strtoul(delay, NULL, 0) : 0);
        if (!c)
            return UAM_ERR_INVALID;
        if ((st = uam_space_map_device(uam_machine_space(m), c, base + 0x100 * i, TEST_COPIER_SIZE, NULL)) != UAM_OK
            || (st = uam_hart_offer_dma_map(h, end[i], priv[i])) != UAM_OK
            || (st = uam_port_join(uam_port_of(&c->brick, "map"), uam_port_of(uam_hart_brick(h), end[i]))) != UAM_OK)
            return st;
    }
    return UAM_OK;
}

static uam_status arm_view_test_build(uam_world *w, const uam_board_config *cfg)
{
    return view_test_build(w, cfg, &uam_board_arm_ref, "arm-view-test", 0x1C002000u);
}

static uam_status mips_view_test_build(uam_world *w, const uam_board_config *cfg)
{
    return view_test_build(w, cfg, &uam_board_mips_ref, "mips-view-test", 0x1FD02000u);
}

const uam_board test_board_arm_view = {
    .name = "arm-view-test",
    .description = "arm-ref plus two copiers behind the first hart's translation (-o delay=N; tests only)",
    .build = arm_view_test_build,
};
const uam_board test_board_mips_view = {
    .name = "mips-view-test",
    .description = "mips-ref plus two copiers behind the first hart's translation (-o delay=N; tests only)",
    .build = mips_view_test_build,
};
