/*
 * m6502_ref.c - "6502-ref": the 6502 reference board. RAM, ROM, a 16550 console, two
 * general-purpose timers and a simulation finisher in one I/O page; no chip of any
 * 6502 computer.
 *
 * -o model= picks the core (uam/isa/m6502.h):
 *
 *   model  core
 *   nmos   uam_m6502_nmos     NMOS 6502 with its undefined opcodes (default)
 *   2a03   uam_m6502_2a03     the same without decimal mode
 *   65c02  uam_m6502_w65c02   WDC W65C02S
 *
 * Memory:
 *   0x0000-0x7EFF  RAM (zero page, stack, data; --ram sets its size, at most 0x7F00)
 *   0x7F00         NS16550A UART (byte registers), the console: IRQ line 0
 *   0x7F10         test finisher (byte commands: uam/dev/test_finisher.h)
 *   0x7F20         general-purpose timer 0 (uam/dev/gptimer.h): IRQ line 1
 *   0x7F30         general-purpose timer 1: the NMI
 *   0x8000-0xFFFF  ROM, the vectors at its top. A raw image is loaded at 0x8000
 *                  (--raw-base moves it); reset starts at the reset vector.
 * The timers' flags stay set until the program clears them (STATUS), as a 6502
 * peripheral's do: the core does not acknowledge interrupts. A 6502 has one
 * processor: -o cpus is 1.
 *
 * The board places and records; the caller seals the world, which maps the devices,
 * connects the lines and resets the machine (uam/world.h).
 */
#include "uam/boards.h"
#include <stdlib.h>
#include <string.h>

#include "uam/dev/gptimer.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/unknown_mmio.h"
#include "uam/isa/m6502.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#define IO_BASE   0x7F00u
#define ROM_BASE  0x8000u
#define UART_LINE  "hart0:irq0"
#define TIMER_LINE "hart0:irq1"

typedef struct m6502_model {
    const char             *name;
    const uam_m6502_config *cfg;
} m6502_model;

static const m6502_model models[] = {
    { "nmos",  &uam_m6502_nmos },
    { "2a03",  &uam_m6502_2a03 },
    { "65c02", &uam_m6502_w65c02 },
};

static uam_status m6502_ref_build(uam_world *w, const uam_board_config *cfg)
{
    const char *mname = uam_board_config_option(cfg, "model");
    const m6502_model *md = NULL;
    for (size_t i = 0; i < UAM_ARRAY_LEN(models); i++)
        if (!mname ? strcmp(models[i].name, "nmos") == 0 : strcmp(models[i].name, mname) == 0)
            md = &models[i];
    if (!md) {
        uam_log(UAM_LOG_ERROR, "6502-ref", "model=%s: nmos, 2a03 or 65c02", mname);
        return UAM_ERR_INVALID;
    }
    const char *ncpu = uam_board_config_option(cfg, "cpus");
    if (ncpu && strtoul(ncpu, NULL, 0) != 1) {
        uam_log(UAM_LOG_ERROR, "6502-ref", "cpus=%s: a 6502 has one processor", ncpu);
        return UAM_ERR_INVALID;
    }
    if (cfg->ram_size > IO_BASE) {
        uam_log(UAM_LOG_ERROR, "6502-ref", "--ram: at most 0x%x bytes of RAM", IO_BASE);
        return UAM_ERR_INVALID;
    }

    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_m6502, 1);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "6502-ref");
    uam_machine_set_reset_pc(m, ROM_BASE);
    if ((st = uam_m6502_configure(uam_machine_hart(m, 0), md->cfg)) != UAM_OK)
        return st;

    /* ROM, erased (0xFF) until the image is loaded. */
    const uint32_t rom = 0x10000u - ROM_BASE;
    uint8_t *erased = malloc(rom);
    if (!erased)
        return UAM_ERR_NOMEM;
    memset(erased, 0xFF, rom);
    uam_space *space = uam_machine_space(m);
    st = uam_space_map_rom(space, "rom", ROM_BASE, rom, erased, rom);
    free(erased);
    if (st != UAM_OK)
        return st;
    if ((st = uam_space_map_ram(space, "ram", 0, cfg->ram_size ? cfg->ram_size : IO_BASE)) != UAM_OK)
        return st;

    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);
    uam_device *test = uam_test_finisher_create(m, "test");
    uam_device *timer0 = uam_gptimer_create(m, "timer0");
    uam_device *timer1 = uam_gptimer_create(m, "timer1");
    if (!uart || !test || !timer0 || !timer1)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, uart, IO_BASE, 8, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, test, IO_BASE + 0x10, 0x10, NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = uam_space_map_device(space, timer0, IO_BASE + 0x20, UAM_GPTIMER_SIZE, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, timer1, IO_BASE + 0x30, UAM_GPTIMER_SIZE, NULL)) != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", UART_LINE)) != UAM_OK
        || (st = uam_wire_named(m, "timer0:irq", TIMER_LINE)) != UAM_OK
        || (st = uam_wire_named(m, "timer1:irq", "hart0:nmi")) != UAM_OK)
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
static uam_status m6502_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = m6502_ref_build(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_m6502_ref = {
    .name = "6502-ref",
    .description = "6502 reference board (-o model=nmos|2a03|65c02; NS16550A UART, timers, test finisher)",
    .build = m6502_ref_build_clocked,
};
