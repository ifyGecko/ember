/*
 * avr_ref.c - "avr-ref": the 8-bit AVR reference board. Program memory, internal SRAM,
 * a 16550 console, a general-purpose timer and a simulation finisher; no peripheral of
 * any AVR part.
 *
 * -o model= picks the core family and a memory layout of common devices of that family,
 * so the start-up code of their compilers runs unchanged (build the firmware for the
 * part named; only its memory layout matters):
 *
 *   model  core   program   SRAM (data addresses)  devices   compile with
 *   e      AVRe   32 KiB    0x0100-0x08FF          0x00E0    -mmcu=atmega328p
 *   eplus  AVRe+  256 KiB   0x0200-0x21FF          0x00E0    -mmcu=atmega2560 (default)
 *   xm     AVRxm  136 KiB   0x2000-0x3FFF          0x0FE0    -mmcu=atxmega128a1u
 *   xt     AVRxt  48 KiB    0x2800-0x3FFF          0x0FE0    -mmcu=atmega4809
 *   rc     AVRrc  4 KiB     0x0040-0x013F          0x1000    -mmcu=attiny40
 *
 * AVRxt and AVRrc also see program memory in the data space at 0x4000, as those devices
 * do. I/O addresses 0x00-0x1F, the ones SBI/CBI/SBIS/SBIC reach, are 32 general-purpose
 * I/O registers (plain storage, like the GPIOR registers of AVR devices). On the bus program memory is at 0 and data address a at 0x800000 + a
 * (uam/isa/avr.h). The devices, from the device base:
 *
 *   +0x00  NS16550A UART (byte registers), interrupt vector 1
 *   +0x08  test finisher (byte commands: uam/dev/test_finisher.h)
 *   +0x10  general-purpose timer (uam/dev/gptimer.h), interrupt vector 2; taking the
 *          vector clears its flag, as AVR peripherals' flags do (the hart's "ack2"
 *          joined to the timer's acknowledge, uam/port.h)
 *
 * On AVRxm both vectors are low level (PMIC.CTRL's LOLVLEN enables them), on AVRxt
 * level 0. An AVR has one processor: -o cpus is 1.
 *
 * Time, -o clock=insn|cycle|unit (insn the default) and -o osc=HZ:
 *   insn   the machine's instruction clock: every instruction one tick, the timer counting
 *          instructions
 *   cycle  the CPU clock is the root clock, at osc (default 16000000 Hz); the hart counts
 *          clocks on a cycle clock "hart0.clock" at that rate, each instruction charged its
 *          clocks from the core's column (uam/isa/avr.h), and the timer counts those clocks,
 *          as an AVR's timers count the peripheral clock with no prescaler
 *   unit   a cycle clock at the root's own rate, one cycle per instruction, every device
 *          where it is (boards.h, uam_board_clock_option)
 * osc given with insn or unit sets the root's rate; absent, they keep the machine's
 * default rate.
 *
 * The board places and records; the caller seals the world, which maps the devices,
 * connects the lines and resets the machine (uam/world.h).
 */
#include "uam/boards.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/dev/gptimer.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/unknown_mmio.h"
#include "uam/isa/avr.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#define AVR_UART_VECTOR  1u
#define AVR_TIMER_VECTOR 2u

typedef struct avr_model {
    const char           *name;
    const uam_avr_config *cfg;
    uint32_t              sram_lo, sram_hi;   /* data addresses, inclusive */
    uint32_t              dev_base;
    bool                  flash_in_data;      /* program memory at data 0x4000 */
} avr_model;

static const avr_model models[] = {
    { "e",     &uam_avr_e_ref,     0x0100, 0x08FF, 0x00E0, false },
    { "eplus", &uam_avr_eplus_ref, 0x0200, 0x21FF, 0x00E0, false },
    { "xm",    &uam_avr_xm_ref,    0x2000, 0x3FFF, 0x0FE0, false },
    { "xt",    &uam_avr_xt_ref,    0x2800, 0x3FFF, 0x0FE0, true },
    { "rc",    &uam_avr_rc_ref,    0x0040, 0x013F, 0x1000, true },
};

static uam_status avr_ref_build(uam_world *w, const uam_board_config *cfg)
{
    const char *mname = uam_board_config_option(cfg, "model");
    const avr_model *md = NULL;
    for (size_t i = 0; i < UAM_ARRAY_LEN(models); i++)
        if (!mname ? strcmp(models[i].name, "eplus") == 0 : strcmp(models[i].name, mname) == 0)
            md = &models[i];
    if (!md) {
        uam_log(UAM_LOG_ERROR, "avr-ref", "model=%s: e, eplus, xm, xt or rc", mname);
        return UAM_ERR_INVALID;
    }
    const char *ncpu = uam_board_config_option(cfg, "cpus");
    if (ncpu && strtoul(ncpu, NULL, 0) != 1) {
        uam_log(UAM_LOG_ERROR, "avr-ref", "cpus=%s: an AVR has one processor", ncpu);
        return UAM_ERR_INVALID;
    }

    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_avr, 1);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "avr-ref");
    uam_machine_set_reset_pc(m, 0);
    if ((st = uam_avr_configure(uam_machine_hart(m, 0), md->cfg)) != UAM_OK)
        return st;

    /* Program memory, erased (0xFF) until the image is loaded. */
    const uint32_t flash = md->cfg->flash_size;
    uint8_t *erased = malloc(flash);
    if (!erased)
        return UAM_ERR_NOMEM;
    memset(erased, 0xFF, flash);
    uam_space *space = uam_machine_space(m);
    st = uam_space_map_rom(space, "flash", 0, flash, erased, flash);
    free(erased);
    if (st != UAM_OK)
        return st;
    if (md->flash_in_data) {
        const uint64_t n = flash < 0xC000 ? flash : 0xC000;
        if ((st = uam_space_map_alias(space, "flash-data", UAM_AVR_DATA_BASE + 0x4000, n,
                                      uam_space_region(space, "flash"), 0, NULL)) != UAM_OK)
            return st;
    }
    if ((st = uam_space_map_ram(space, "gpior", UAM_AVR_DATA_BASE + (md->cfg->core <= UAM_AVR_EPLUS ? 0x20 : 0),
                                0x20)) != UAM_OK)
        return st;
    const uint64_t sram = cfg->ram_size ? cfg->ram_size : md->sram_hi - md->sram_lo + 1;
    if ((st = uam_space_map_ram(space, "sram", UAM_AVR_DATA_BASE + md->sram_lo, sram)) != UAM_OK)
        return st;

    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);
    uam_device *test = uam_test_finisher_create(m, "test");
    uam_device *timer = uam_gptimer_create(m, "timer0");
    if (!uart || !test || !timer)
        return UAM_ERR_INVALID;
    const uint64_t dev = UAM_AVR_DATA_BASE + md->dev_base;
    /* the hart's inputs are its vectors, "irq<v>", and their acknowledges "ack<v>" */
    char uart_in[16], timer_in[16], timer_taken[16];
    snprintf(uart_in, sizeof(uart_in), "hart0:irq%u", AVR_UART_VECTOR);
    snprintf(timer_in, sizeof(timer_in), "hart0:irq%u", AVR_TIMER_VECTOR);
    snprintf(timer_taken, sizeof(timer_taken), "hart0:ack%u", AVR_TIMER_VECTOR);
    if ((st = uam_space_map_device(space, uart, dev, 8, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, test, dev + 0x08, 4, NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = uam_space_map_device(space, timer, dev + 0x10, UAM_GPTIMER_SIZE, NULL)) != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", uart_in)) != UAM_OK
        || (st = uam_wire_named(m, "timer0:irq", timer_in)) != UAM_OK
        || (st = uam_port_join_named(m, timer_taken, "timer0:irq")) != UAM_OK)
        return st;
    if (md->cfg->core == UAM_AVR_XM || md->cfg->core == UAM_AVR_XT) {
        const unsigned lvl = md->cfg->core == UAM_AVR_XM ? 1 : 0;   /* low level / level 0 */
        uam_avr_set_irq_level(uam_machine_hart(m, 0), AVR_UART_VECTOR, lvl);
        uam_avr_set_irq_level(uam_machine_hart(m, 0), AVR_TIMER_VECTOR, lvl);
    }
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
static uam_status clock_options(uam_machine *m, const uam_board_config *cfg, uam_device *timer)
{
    const char *osc = uam_board_config_option(cfg, "osc");
    const char *clock = uam_board_config_option(cfg, "clock");
    const bool cycle = clock && strcmp(clock, "cycle") == 0;
    if (clock && !cycle && strcmp(clock, "insn") && strcmp(clock, "unit")) {
        uam_log(UAM_LOG_ERROR, "avr-ref", "clock=%s: insn, cycle or unit", clock);
        return UAM_ERR_INVALID;
    }
    uint64_t hz = UINT64_C(16000000);
    if (osc) {
        char *end;
        hz = strtoull(osc, &end, 0);
        if (!*osc || *end || !hz) {
            uam_log(UAM_LOG_ERROR, "avr-ref", "osc=%s: the CPU clock in Hz", osc);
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
    return uam_device_set_clock(timer, hc);   /* the timer counts CPU clocks */
}

/* The board, and its clock options. */
static uam_status avr_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = avr_ref_build(w, cfg);
    if (st != UAM_OK)
        return st;
    uam_machine *m = uam_world_machine(w, 0);
    return clock_options(m, cfg, uam_device_of(uam_machine_find(m, "timer0")));
}

const uam_board uam_board_avr_ref = {
    .name = "avr-ref",
    .description = "8-bit AVR reference board (-o model=e|eplus|xm|xt|rc, clock=insn|cycle|unit, osc=HZ; NS16550A UART, "
                   "timer, test finisher)",
    .build = avr_ref_build_clocked,
};
