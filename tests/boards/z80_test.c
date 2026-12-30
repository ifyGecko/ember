/*
 * z80_test.c - "z80-test": z80-ref (boards/z80_ref.c) plus a cycle-stamping test device
 * (stamp.h) and a logging memory device (busram.h) in memory and on the I/O ports, and bus
 * timing on its hart as an option. ember's tests only: only uam-test-run registers it.
 *
 * Memory: z80-ref's RAM, at most 0xE000 bytes (--ram as z80-ref's; its default 64 KiB is
 * cut there), a page of devices, and RAM again in the last page (the stack z80-ref's start
 * code sets, at 0xFF00, in RAM; the devices in a page of their own, so that the RAM pages
 * stay in the JIT's data TLB):
 *   0xE040  "stamp" (TEST_STAMP_SIZE bytes): a read returns the low byte of the access's
 *           time, every access logged; its line (a write of bit 0 at 0xE07F) is ORed into
 *           /INT ("int", as the UART's and the CTC's are)
 *   0xE080  "mram", 128 bytes of logging memory (every access logged with its time)
 *   0xF000  "ram-top", 4 KiB of RAM
 * I/O ports (beside z80-ref's, the low byte decoded as there):
 *   0x40    "iostamp" (TEST_STAMP_SIZE ports): as "stamp"; its line (port 0x7F) drives /NMI
 *   0x80    "ioram", 64 ports of logging memory
 *
 * Options, beside z80-ref's (model, clock, osc):
 *   bus=1  bus timing on the hart (uam_hart_set_bus_timing; needs clock=cycle, which
 *          sealing checks): each access at its T-state inside its instruction, due timers
 *          fired before a device access, the model's sample point. Off by default: the hart
 *          is z80-ref's.
 *   calls=1  its RSTs offered to an instrument that answers some (calls8.h): the UART at port
 *          0, the line ORed into /INT
 * With clock=cycle the four devices count the hart's T-states, as z80-ref's CTC does.
 */
#include <string.h>

#include "uam/boards.h"
#include "uam/isa/z80.h"
#include "uam/wire.h"
#include "uam/world.h"

#include "busram.h"
#include "calls8.h"
#include "stamp.h"
#include "test_boards.h"

#define RAM_TOP     0xE000u
#define STAMP_BASE  0xE040u
#define MRAM_BASE   0xE080u
#define TOP_BASE    0xF000u
#define TOP_SIZE    0x1000u
#define MRAM_SIZE   0x80u
#define IOSTAMP_PORT 0x40u
#define IORAM_PORT  0x80u
#define IORAM_SIZE  0x40u

static uam_status place(uam_machine *m, uam_device *dev, uint64_t at, uint64_t size, uam_clock *hc)
{
    if (!dev)
        return UAM_ERR_INVALID;
    uam_status st = uam_space_map_device(uam_machine_space(m), dev, at, size, NULL);
    if (st == UAM_OK && hc != uam_machine_clock(m))
        st = uam_device_set_clock(dev, hc);
    return st;
}

static uam_status z80_test_build(uam_world *w, const uam_board_config *cfg)
{
    uam_board_config c = *cfg;
    if (!c.ram_size || c.ram_size > RAM_TOP)
        c.ram_size = RAM_TOP;
    uam_status st = uam_board_z80_ref.build(w, &c);
    if (st != UAM_OK)
        return st;
    uam_machine *m = uam_world_machine(w, 0);
    uam_machine_set_board_name(m, "z80-test");
    uam_hart *h = uam_machine_hart(m, 0);
    uam_clock *hc = uam_hart_clock(h);

    if ((st = uam_space_map_ram(uam_machine_space(m), "ram-top", TOP_BASE, TOP_SIZE)) != UAM_OK
        || (st = place(m, test_stamp_create(m, "stamp"), STAMP_BASE, TEST_STAMP_SIZE, hc)) != UAM_OK
        || (st = place(m, test_busram_create(m, "mram", MRAM_BASE, MRAM_SIZE), MRAM_BASE, MRAM_SIZE, hc)) != UAM_OK
        || (st = place(m, test_stamp_create(m, "iostamp"), UAM_Z80_IO_BASE + IOSTAMP_PORT, TEST_STAMP_SIZE, hc))
               != UAM_OK
        || (st = place(m, test_busram_create(m, "ioram", (uint32_t)(UAM_Z80_IO_BASE + IORAM_PORT), IORAM_SIZE),
                       UAM_Z80_IO_BASE + IORAM_PORT, IORAM_SIZE, hc)) != UAM_OK
        || (st = uam_wire_named(m, "stamp:irq", "int:in")) != UAM_OK
        || (st = uam_wire_named(m, "iostamp:irq", "hart0:nmi")) != UAM_OK)
        return st;

    if ((st = test_calls8_add(m, cfg, "z80-test", "af", 8, UAM_Z80_IO_BASE, "int:in")) != UAM_OK)
        return st;

    const char *bus = uam_board_config_option(cfg, "bus");
    if (bus && strcmp(bus, "0") && strcmp(bus, "1")) {
        uam_log(UAM_LOG_ERROR, "z80-test", "bus=%s: 1 or 0", bus);
        return UAM_ERR_INVALID;
    }
    if (bus && !strcmp(bus, "1"))
        return uam_hart_set_bus_timing(h, true);
    return UAM_OK;
}

const uam_board test_board_z80 = {
    .name = "z80-test",
    .description = "z80-ref plus cycle-stamping and logging memory devices in memory (0xE040, 0xE080) "
                   "and on ports (0x40, 0x80) and, with -o bus=1, bus timing on the hart; -o calls=1: "
                   "RSTs answered (tests only)",
    .build = z80_test_build,
};
