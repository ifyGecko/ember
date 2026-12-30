/*
 * m6502_test.c - "6502-test": 6502-ref (boards/m6502_ref.c) plus a cycle-stamping test
 * device (stamp.h), and bus timing on its hart as an option. ember's tests only: only
 * uam-test-run registers it.
 *
 *   0x7F40  the stamping device "stamp" (TEST_STAMP_SIZE bytes): a read returns the low
 *           byte of the access's time, every access is logged; its line (a write of bit 0
 *           at 0x7F7F) is wired to IRQ line 2
 *
 * Options, beside 6502-ref's (model, clock, osc):
 *   model=r65c02  the Rockwell core (uam_m6502_r65c02), which 6502-ref does not offer
 *   bus=1         bus timing on the hart (uam_hart_set_bus_timing; needs clock=cycle,
 *                 which sealing checks): each access at its cycle inside its instruction,
 *                 due timers fired before a device access, the model's sample point.
 *                 Off by default: the hart is 6502-ref's.
 *   calls=1       its BRKs offered to an instrument that answers some (calls8.h): the UART at
 *                 0x7F00, the line on IRQ line 3
 * With clock=cycle the stamping device counts the hart's cycles, as 6502-ref's timers do.
 */
#include <string.h>

#include "uam/boards.h"
#include "uam/isa/m6502.h"
#include "uam/world.h"

#include "calls8.h"
#include "stamp.h"
#include "test_boards.h"

#define STAMP_BASE 0x7F40u

static uam_status m6502_test_build(uam_world *w, const uam_board_config *cfg)
{
    /* model=r65c02: 6502-ref built as the 65C02 it knows, the hart then given the model */
    const char *model = uam_board_config_option(cfg, "model");
    const bool r65c02 = model && !strcmp(model, "r65c02");
    uam_board_option opts[64];
    uam_board_config c = *cfg;
    if (r65c02) {
        if (cfg->n_options > UAM_ARRAY_LEN(opts))
            return UAM_ERR_INVALID;
        for (size_t i = 0; i < cfg->n_options; i++) {
            opts[i] = cfg->options[i];
            if (!strcmp(opts[i].key, "model"))
                opts[i].value = "65c02";
        }
        c.options = opts;
    }
    uam_status st = uam_board_m6502_ref.build(w, &c);
    if (st != UAM_OK)
        return st;
    uam_machine *m = uam_world_machine(w, 0);
    uam_machine_set_board_name(m, "6502-test");
    uam_hart *h = uam_machine_hart(m, 0);
    if (r65c02 && (st = uam_m6502_configure(h, &uam_m6502_r65c02)) != UAM_OK)
        return st;

    uam_device *dev = test_stamp_create(m, "stamp");
    if (!dev)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(uam_machine_space(m), dev, STAMP_BASE, TEST_STAMP_SIZE, NULL)) != UAM_OK
        || (st = uam_wire_named(m, "stamp:irq", "hart0:irq2")) != UAM_OK)
        return st;
    uam_clock *hc = uam_hart_clock(h);
    if (hc != uam_machine_clock(m) && (st = uam_device_set_clock(dev, hc)) != UAM_OK)
        return st;

    if ((st = test_calls8_add(m, cfg, "6502-test", "a", 0, 0x7F00, "hart0:irq3")) != UAM_OK)
        return st;

    const char *bus = uam_board_config_option(cfg, "bus");
    if (bus && strcmp(bus, "0") && strcmp(bus, "1")) {
        uam_log(UAM_LOG_ERROR, "6502-test", "bus=%s: 1 or 0", bus);
        return UAM_ERR_INVALID;
    }
    if (bus && !strcmp(bus, "1"))
        return uam_hart_set_bus_timing(h, true);
    return UAM_OK;
}

const uam_board test_board_m6502 = {
    .name = "6502-test",
    .description = "6502-ref plus a cycle-stamping device at 0x7F40 and, with -o bus=1, bus timing "
                   "on the hart (-o model=r65c02 too); -o calls=1: BRKs answered (tests only)",
    .build = m6502_test_build,
};
