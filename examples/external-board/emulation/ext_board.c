/*
 * ext_board.c - "ext-mips": a board defined outside the UAM tree.
 *
 * The same memory map as the stock mips-ref board (so the MIPS self-test runs
 * on it), plus what out-of-tree boards typically need: a CPU identity of the
 * board's own (here derived from the reference identity), a catch-all window for the not-yet-modelled peripheral block
 * under the real devices, a device of the project's own (ext_id.c), a board option
 * (-o banner=TEXT), a named image slot (--image rom=FILE, loaded at the reset vector) and
 * a monitor command of the board's own ("ext-id", for uam-run --monitor).
 *
 * The board wires: it creates its machine and processor, maps memory, places images,
 * creates devices in the machine and records their mappings and lines. Device behaviour
 * lives in the device files. Its caller seals the world, which maps the devices, connects
 * the lines and resets the machine (uam/world.h).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/unimp.h"
#include "uam/isa/mips32.h"
#include "uam/loader.h"
#include "uam/monitor.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#include "ext_board.h"
#include "ext_id.h"

#define RAM_SIZE   (UINT64_C(32) << 20)
#define PERIPH     UINT64_C(0x1fd00000)   /* peripheral block */
#define UART_PHYS  UINT64_C(0x1fd003f8)
#define TEST_PHYS  UINT64_C(0x1fd00010)
#define ID_PHYS    UINT64_C(0x1fd00100)
#define ROM_PHYS   UINT64_C(0x1fc00000)

/* Maps a device just created in m (NULL: its creation failed, the reason logged). */
static uam_status map(uam_machine *m, uam_device *dev, uint64_t base, uint64_t size)
{
    if (!dev)
        return UAM_ERR_INVALID;
    return uam_space_map_device(uam_machine_space(m), dev, base, size, NULL);
}

/* "ext-id [scratch VALUE]" in the monitor: the ID block's registers, and the scratch
 * register set. Ember knows nothing of this device; the board offers the command. */
static void cmd_ext_id(uam_monitor_call *c, void *ctx)
{
    uam_device *id = ctx;
    if (uam_monitor_argc(c) == 3 && !strcmp(uam_monitor_arg(c, 1), "scratch")) {
        char *end;
        unsigned long v = strtoul(uam_monitor_arg(c, 2), &end, 0);
        if (*end || v > 0xffffffffu) {
            uam_monitor_fail(c, "ext-id: scratch takes a 32-bit value");
            return;
        }
        ext_id_set_scratch(id, (uint32_t)v);
    } else if (uam_monitor_argc(c) != 1) {
        uam_monitor_fail(c, "ext-id [scratch VALUE]");
        return;
    }
    uam_monitor_field(c, "id", "0x%08x", (unsigned)ext_id_value(id));
    uam_monitor_field(c, "scratch", "0x%08x", (unsigned)ext_id_scratch(id));
}

static uam_status build(uam_world *w, const uam_board_config *cfg)
{
    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_mips32, 1);
    if (st == UAM_OK)
        st = uam_hart_set_big_endian(uam_machine_hart(m, 0), true);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "ext-mips");
    uam_machine_set_reset_pc(m, 0xBFC00000u);
    /* A board describes its own processor; this one keeps the reference
     * feature set under its own name. */
    uam_mips_config cpu = uam_mips_ref;
    cpu.name = "ext-core";
    if ((st = uam_mips_configure(uam_machine_hart(m, 0), &cpu)) != UAM_OK)
        return st;

    uam_space *space = uam_machine_space(m);
    if ((st = uam_space_map_ram(space, "ram", 0, cfg->ram_size ? cfg->ram_size : RAM_SIZE)) != UAM_OK)
        return st;

    /* Everything in the peripheral block that is not modelled reads as zero. */
    uam_device *gaps = uam_unimp_create(m, "periph", PERIPH);
    if (!gaps)
        return UAM_ERR_INVALID;
    st = uam_space_map_device(space, gaps, PERIPH, 0x10000,
                              &(uam_map_attrs){ .prio = UAM_PRIO_BACKGROUND });
    if (st != UAM_OK)
        return st;

    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);
    uam_machine_stops(m);   /* the finisher's port ends the run through "stop:status" */
    if ((st = map(m, uart, UART_PHYS, 8)) != UAM_OK
        || (st = map(m, uam_test_finisher_create(m, "test"), TEST_PHYS, 0x10)) != UAM_OK
        || (st = uam_port_join_named(m, "test:finish", "stop:status")) != UAM_OK
        || (st = map(m, ext_id_create(m, "id", 0x45585431 /* "EXT1" */), ID_PHYS, EXT_ID_SIZE)) != UAM_OK)
        return st;
    st = uam_monitor_offer_command(m, "ext-id", "[scratch VALUE]",
                                   "the ID block: its ID, and its scratch register (set it)",
                                   UAM_MONITOR_STOPPED_ONLY | UAM_MONITOR_CHANGES, cmd_ext_id,
                                   uam_brick_device(uam_machine_find(m, "id")));
    if (st != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", "hart0:hw0")) != UAM_OK)
        return st;

    const char *rom = uam_board_config_image(cfg, "rom");
    if (rom) {
        if ((st = uam_space_map_rom(space, "rom", ROM_PHYS, 0x400000, NULL, 0)) != UAM_OK)
            return st;
        uam_image_info info;
        if ((st = uam_load_raw(space, NULL, rom, ROM_PHYS, &info)) != UAM_OK)
            return st;
    }

    const char *banner = uam_board_config_option(cfg, "banner");
    if (banner)
        fprintf(stderr, "ext-mips: %s\n", banner);
    return UAM_OK;
}

const uam_board ext_board_mips = {
    .name = "ext-mips",
    .description = "out-of-tree example: MIPS32 BE, mips-ref-like map",
    .build = build,
};
