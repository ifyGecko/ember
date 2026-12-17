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
 * Time, -o clock=insn|cycle|unit (insn the default) and -o osc=HZ:
 *   insn   the machine's instruction clock: every instruction one tick, the timers
 *          counting instructions
 *   cycle  the CPU clock (phi2) is the root clock, at osc (default 1000000 Hz); the hart
 *          counts cycles on a cycle clock "hart0.clock" at that rate, each instruction
 *          charged its cycles from the model's column (uam/isa/m6502.h), and both timers
 *          count those cycles
 *   unit   a cycle clock at the root's own rate, one cycle per instruction, every device
 *          where it is (boards.h, uam_board_clock_option)
 * osc given with insn or unit sets the root's rate; absent, they keep the machine's
 * default rate.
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

/* -o osc= and -o clock= (above). */
static uam_status clock_options(uam_machine *m, const uam_board_config *cfg)
{
    const char *osc = uam_board_config_option(cfg, "osc");
    const char *clock = uam_board_config_option(cfg, "clock");
    const bool cycle = clock && strcmp(clock, "cycle") == 0;
    if (clock && !cycle && strcmp(clock, "insn") && strcmp(clock, "unit")) {
        uam_log(UAM_LOG_ERROR, "6502-ref", "clock=%s: insn, cycle or unit", clock);
        return UAM_ERR_INVALID;
    }
    uint64_t hz = UINT64_C(1000000);
    if (osc) {
        char *end;
        hz = strtoull(osc, &end, 0);
        if (!*osc || *end || !hz) {
            uam_log(UAM_LOG_ERROR, "6502-ref", "osc=%s: the CPU clock in Hz", osc);
            return UAM_ERR_INVALID;
        }
    }
    uam_status st = UAM_OK;
    if ((osc || cycle) && (st = uam_clock_set_hz(uam_machine_clock(m), hz)) != UAM_OK)
        return st;
    if (!cycle)
        return uam_board_clock_option(m, cfg);   /* insn or unit */
    uam_hart *h = uam_machine_hart(m, 0);
    uam_clock *hc = uam_cycle_clock(m, "hart0.clock", uam_machine_clock(m), 1, 1);
    if (!hc)
        return UAM_ERR_INVALID;
    if ((st = uam_hart_set_clock(h, hc)) != UAM_OK || (st = uam_hart_set_unit_cost(h, false)) != UAM_OK)
        return st;
    for (int t = 0; t < 2; t++)   /* the timers count CPU cycles */
        if ((st = uam_device_set_clock(uam_device_of(uam_machine_find(m, t ? "timer1" : "timer0")), hc)) != UAM_OK)
            return st;
    return UAM_OK;
}

/* The board, and its clock options. */
static uam_status m6502_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = m6502_ref_build(w, cfg);
    return st != UAM_OK ? st : clock_options(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_m6502_ref = {
    .name = "6502-ref",
    .description = "6502 reference board (-o model=nmos|2a03|65c02, clock=insn|cycle|unit, osc=HZ; NS16550A UART, "
                   "timers, test finisher)",
    .build = m6502_ref_build_clocked,
};
