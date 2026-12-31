/*
 * gfx_test.c - "rv32-gfx-test": rv32-ref plus gfxtoy (gfxtoy.h), a 3D device over the 3D
 * library, and with the world's video stream "/video" (uam-run --video SINK) the scan-out
 * presenter (uam/dev/scanout.h) of what it shows. ember's tests only.
 *
 *   0x10060000  gfxtoy (GFXTOY_SIZE bytes), its interrupt to PLIC source 11
 *
 * With the world's stream "/gfx" (uam-run --gfx SINK) gfxtoy's calls are written there.
 * -o gfx=capture: it draws nothing itself; -o gfx=draw, the default: it does.
 *
 * -o gfx-hz=N: frames a second of virtual time (default 60). The firmware is
 * tests/firmware/gfxtest.c.
 */
#include <stdlib.h>
#include <string.h>

#include "uam/boards.h"
#include "uam/clock.h"
#include "uam/dev/scanout.h"
#include "uam/gfx_sink.h"
#include "uam/wire.h"
#include "uam/world.h"

#include "gfxtoy.h"
#include "test_boards.h"

#define GFXTOY_BASE UINT64_C(0x10060000)

static uam_status presenter_add(uam_world *w, uam_machine *m, uam_device *toy,
                                const uam_board_config *cfg)
{
    const char *hz = uam_board_config_option(cfg, "gfx-hz");
    char *end = NULL;
    const unsigned long long fps = hz ? strtoull(hz, &end, 10) : 60;
    const uint64_t root = uam_clock_hz(uam_machine_clock(m));
    if (!fps || (hz && (!*hz || *end)) || fps > root) {
        uam_log(UAM_LOG_ERROR, "rv32-gfx-test", "bad -o gfx-hz=%s: frames a second, 1 to the "
                "root clock's rate", hz ? hz : "");
        return UAM_ERR_INVALID;
    }
    uam_video *video = uam_brick_video(uam_world_find(w, "/video"));
    const uint64_t period = (root + fps / 2) / fps;
    if (video && !uam_scanout_presenter_create(m, NULL, NULL, test_gfxtoy_shown, toy, video, period))
        return UAM_ERR_INVALID;
    return uam_machine_set_frames(m, 0, period);   /* with a presenter or without */
}

static uam_status rv32_gfx_test_build(uam_world *w, const uam_board_config *cfg)
{
    uam_status st = uam_board_rv32_ref.build(w, cfg);
    if (st != UAM_OK)
        return st;
    uam_machine *m = uam_world_machine(w, 0);
    uam_machine_set_board_name(m, "rv32-gfx-test");
    const char *how = uam_board_config_option(cfg, "gfx");
    if (how && strcmp(how, "draw") && strcmp(how, "capture")) {
        uam_log(UAM_LOG_ERROR, "rv32-gfx-test", "bad -o gfx=%s: draw or capture", how);
        return UAM_ERR_INVALID;
    }
    uam_device *toy = test_gfxtoy_create(m, "gfxtoy", NULL,
                                         uam_brick_gfx_sink(uam_world_find(w, "/gfx")),
                                         how && !strcmp(how, "capture"));
    if (!toy)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(uam_machine_space(m), toy, GFXTOY_BASE, GFXTOY_SIZE, NULL)) != UAM_OK
        || (st = uam_wire_named(m, "gfxtoy:irq", "plic:in11")) != UAM_OK)
        return st;
    return presenter_add(w, m, toy, cfg);
}

const uam_board test_board_rv32_gfx = {
    .name = "rv32-gfx-test",
    .description = "rv32-ref plus a 3D test device, shown on the world's video stream (--video, "
                   "-o gfx-hz=N), its calls on --gfx, -o gfx=capture (tests only)",
    .build = rv32_gfx_test_build,
};
