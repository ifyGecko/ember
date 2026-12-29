/*
 * testbrd_parts_board.c - the fixture board's slots, buses and drive (-o parts=1), for
 * fixture/fw/parts.c: the wiring of ember-dev-build/references/slots-buses-media.md.
 *
 *   slot0   a card (slot_card) at 0x180a0000, irq to intc:in4, present to intc:in5; `card`
 *           is in at power-on, `card2` parked
 *   i2c0    soc_i2c at 0x18080000; position 0 a memory at 0x50, position 1 a slot, slot1,
 *           empty, whose occupant `module` is a memory at 0x51
 *   spi0    soc_spi at 0x18090000; position 0 a memory on cs0
 *   disk0   soc_disk at 0x180b0000; drive a: `red`, 64 sectors in host memory, in at power-on,
 *           or the image -o disk=PATH (a store named disk, -o disk-mode= as the runner's), and
 *           `blue`, 40 sectors
 */
#include <string.h>

#include "uam/blockdev.h"
#include "uam/i2c.h"
#include "uam/port.h"
#include "uam/slot.h"
#include "uam/spi.h"
#include "uam/wire.h"
#include "uam/world.h"

#include "i2c_mem.h"
#include "slot_card.h"
#include "soc_disk.h"
#include "soc_i2c.h"
#include "soc_spi.h"
#include "spi_mem.h"
#include "testbrd_parts_board.h"

#define TRY(call) do { uam_status st_ = (call); if (st_ != UAM_OK) return st_; } while (0)

static uam_status add_card_slot(uam_machine *m)
{
    uam_slot *s = uam_slot_add(m, "slot0");
    uam_device *cards[2] = { slot_card_create(m, "card", 0xCA4D0001),
                             slot_card_create(m, "card2", 0xCA4D0002) };
    if (!s || !cards[0] || !cards[1])
        return UAM_ERR_INVALID;
    TRY(uam_slot_line_out(s, "irq", 0));
    for (unsigned k = 0; k < 2; k++) {
        TRY(uam_slot_occupant(s, cards[k]));
        TRY(uam_slot_map(s, cards[k], uam_machine_space(m), 0x180a0000, SLOT_CARD_SIZE, NULL));
        TRY(uam_slot_line_to(s, "irq", cards[k], "irq"));
    }
    TRY(uam_slot_initial(s, cards[0]));
    TRY(uam_wire_named(m, "slot0:irq", "intc:in4"));
    return uam_wire_named(m, "slot0:present", "intc:in5");
}

static uam_status add_i2c(uam_machine *m)
{
    uam_device *ctl = soc_i2c_create(m, "i2cctl", 90);
    uam_slot *s = uam_slot_add(m, "slot1");
    if (!ctl || !s || !uam_i2c_bus_create(m, "i2c0", 2)
        || !i2c_mem_create(m, "ident", 0x50, "TB-1", 4))
        return UAM_ERR_INVALID;
    uam_device *module = i2c_mem_create(m, "module", 0x51, "MOD7", 4);
    if (!module)
        return UAM_ERR_INVALID;
    TRY(uam_space_map_device(uam_machine_space(m), ctl, 0x18080000, SOC_I2C_SIZE, NULL));
    TRY(uam_port_join_named(m, "i2cctl:bus", "i2c0:bus"));
    TRY(uam_port_join_named(m, "i2c0:t0", "ident:i2c"));
    TRY(uam_slot_occupant(s, module));
    TRY(uam_slot_port(s, "i2c", &uam_port_i2c_target, true));
    TRY(uam_slot_port_to(s, "i2c", module, "i2c"));
    return uam_port_join_named(m, "i2c0:t1", "slot1:i2c");
}

static uam_status add_spi(uam_machine *m)
{
    uam_device *ctl = soc_spi_create(m, "spictl", 16);
    if (!ctl || !uam_spi_bus_create(m, "spi0", 1) || !spi_mem_create(m, "params", "PRM!", 4))
        return UAM_ERR_INVALID;
    TRY(uam_space_map_device(uam_machine_space(m), ctl, 0x18090000, SOC_SPI_SIZE, NULL));
    TRY(uam_port_join_named(m, "spictl:bus", "spi0:bus"));
    TRY(uam_port_join_named(m, "spi0:t0", "params:spi"));
    return uam_wire_named(m, "spictl:cs0", "spi0:select0");
}

static uam_status add_disk(uam_machine *m, const uam_board_config *cfg)
{
    uam_world *w = uam_machine_world(m);
    uam_blockdev *first = NULL;
    TRY(uam_board_open_disk(m, cfg, "disk", SOC_DISK_SECTOR, &first));
    if (!first)
        first = uam_blockdev_create_memory(w, "red", 64, SOC_DISK_SECTOR);
    uam_blockdev *blue = uam_blockdev_create_memory(w, "blue", 40, SOC_DISK_SECTOR);
    uam_device *disk = soc_disk_create(m, "disk0", uam_machine_space(m), 500);
    if (!first || !blue || !disk)
        return UAM_ERR_INVALID;
    TRY(soc_disk_add_medium(disk, first, true));
    TRY(soc_disk_add_medium(disk, blue, false));
    return uam_space_map_device(uam_machine_space(m), disk, 0x180b0000, SOC_DISK_SIZE, NULL);
}

uam_status testbrd_parts_install(uam_machine *m, const uam_board_config *cfg)
{
    const char *on = uam_board_config_option(cfg, "parts");
    if (!on || strcmp(on, "1") != 0)
        return UAM_OK;
    TRY(add_card_slot(m));
    TRY(add_i2c(m));
    TRY(add_spi(m));
    return add_disk(m, cfg);
}
