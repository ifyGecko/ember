/*
 * avr32_ref.c - "avr32-ref": the AVR32 reference board, RAM, code memory at the
 * processor's reset address, an interrupt controller, a 16550 console and a
 * simulation finisher.
 *
 * -o model=a (the default): an AVR32A processor (uam_avr32a_ref: no MMU, an MPU).
 *   0x00000000  RAM (16 MiB)
 *   0x80000000  code memory (8 MiB, writable), the reset address
 * -o model=b: an AVR32B processor (uam_avr32b_ref: MMU, segmented memory map).
 *   phys 0x00000000  code memory (8 MiB, writable); the reset address 0xa0000000 (P2)
 *   phys 0x10000000  RAM (32 MiB): P1 0x90000000, P2 0xb0000000
 *
 * Both, at addresses that AVR32B reaches untranslated through P4:
 *   0xffff0800  interrupt controller (uam/dev/avr32_intc.h, 32 groups)
 *   0xffff1400  NS16550A UART (byte registers)
 *   0xffff1800  test finisher
 *
 * The COUNT/COMPARE request is interrupt controller group 0, line 0; the UART is
 * group 1, line 0. The controller's level outputs drive INT0..INT3 and it supplies
 * the autovectors (the hart's port "autovector" joined to the controller's).
 *
 * The board places and records; the caller seals the world, which maps the devices,
 * carries out the wires and resets the machine (uam/world.h). The COUNT/COMPARE line is
 * the processor's own output, "compare".
 */
#include "uam/boards.h"
#include <stdio.h>
#include <string.h>

#include "uam/dev/avr32_intc.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/unknown_mmio.h"
#include "uam/isa/avr32.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#define AVR32A_RAM_BASE   UINT64_C(0x00000000)
#define AVR32A_RAM_SIZE   (UINT64_C(16) << 20)
#define AVR32A_CODE_BASE  UINT64_C(0x80000000)
#define AVR32B_CODE_BASE  UINT64_C(0x00000000)
#define AVR32B_RAM_BASE   UINT64_C(0x10000000)
#define AVR32B_RAM_SIZE   (UINT64_C(32) << 20)
#define AVR32_CODE_SIZE   (UINT64_C(8) << 20)
#define AVR32_INTC_BASE   UINT64_C(0xffff0800)
#define AVR32_UART_BASE   UINT64_C(0xffff1400)
#define AVR32_TEST_BASE   UINT64_C(0xffff1800)
#define AVR32_INTC_GROUPS 32u
#define AVR32_COMPARE_IRQ "intc:in0"    /* group 0, line 0 */
#define AVR32_UART_IRQ    "intc:in32"   /* group 1, line 0 */

static uam_status avr32_ref_build(uam_world *w, const uam_board_config *cfg)
{
    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_avr32, 1);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "avr32-ref");
    const char *model = uam_board_config_option(cfg, "model");
    bool b = model && !strcmp(model, "b");
    if (model && !b && strcmp(model, "a")) {
        uam_log(UAM_LOG_ERROR, uam_machine_board_name(m), "model=%s: a or b", model);
        return UAM_ERR_INVALID;
    }
    if ((st = uam_avr32_configure(uam_machine_hart(m, 0), b ? &uam_avr32b_ref : &uam_avr32a_ref)) != UAM_OK)
        return st;
    uam_machine_set_reset_pc(m, b ? 0xa0000000u : 0x80000000u);   /* overridden by the loaded image's entry */

    uint64_t ram_base = b ? AVR32B_RAM_BASE : AVR32A_RAM_BASE;
    uint64_t ram_size = cfg->ram_size ? cfg->ram_size : b ? AVR32B_RAM_SIZE : AVR32A_RAM_SIZE;
    uam_space *space = uam_machine_space(m);
    if ((st = uam_space_map_ram(space, "ram", ram_base, ram_size)) != UAM_OK
        || (st = uam_space_map_ram(space, "code", b ? AVR32B_CODE_BASE : AVR32A_CODE_BASE,
                                   AVR32_CODE_SIZE)) != UAM_OK)
        return st;

    uam_device *intc = uam_avr32_intc_create(m, "intc", AVR32_INTC_GROUPS);
    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);
    uam_device *test = uam_test_finisher_create(m, "test");
    if (!intc || !uart || !test)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, intc, AVR32_INTC_BASE, UAM_AVR32_INTC_SIZE, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, uart, AVR32_UART_BASE, 8, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, test, AVR32_TEST_BASE, 0x10, NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK)
        return st;

    char out[16], in[16];
    for (unsigned l = 0; l < 4; l++) {
        snprintf(out, sizeof(out), "intc:int%u", l);
        snprintf(in, sizeof(in), "hart0:int%u", l);
        if ((st = uam_wire_named(m, out, in)) != UAM_OK)
            return st;
    }
    if ((st = uam_port_join_named(m, "hart0:autovector", "intc:autovector")) != UAM_OK)
        return st;
    if ((st = uam_wire_named(m, "hart0:compare", AVR32_COMPARE_IRQ)) != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", AVR32_UART_IRQ)) != UAM_OK)
        return st;
    if ((st = uam_board_add_uart_input(m, "uart0", uart)) != UAM_OK)
        return st;

    if (cfg->unknown_mmio != UAM_UNKNOWN_FAULT) {
        uam_device *um = uam_unknown_mmio_create(
            m, "unknown-mmio", cfg->unknown_mmio == UAM_UNKNOWN_ECHO ? UAM_UNKNOWN_POLICY_ECHO
                                                                     : UAM_UNKNOWN_POLICY_ZERO);
        if (!um)
            return UAM_ERR_INVALID;
        return uam_space_set_unmapped(space, um);
    }
    return UAM_OK;
}

/* The board, and -o clock=insn|unit on its harts (boards.h). */
static uam_status avr32_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = avr32_ref_build(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_avr32_ref = {
    .name = "avr32-ref",
    .description = "AVR32 reference board (interrupt controller, NS16550A UART, test finisher; "
                   "-o model=a|b: AVR32A with MPU or AVR32B with MMU)",
    .build = avr32_ref_build_clocked,
};
