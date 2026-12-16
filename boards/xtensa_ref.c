/*
 * xtensa_ref.c - "xtensa-ref" and "xtensaeb-ref": the Xtensa reference boards, one per
 * byte order. RAM, a 16550 UART, two general-purpose timers and a test finisher; no
 * other peripheral of any system.
 *
 * -o model= picks the core (uam/isa/xtensa.h): lx106, lx6 (default) or lx7. -o cpus=N
 * (1..4) gives N processors, PRID 0xCDCD, 0xABAB, then 0xABAC, ... (the ESP32's two
 * cores answer 0xCDCD and 0xABAB); all start at the reset vector.
 *
 * Memory:
 *   0x40000000  RAM (--ram sets its size, default 4 MiB). The models' vectors sit at its
 *               start (VECBASE resets to 0x40000000), and so do their reset vectors:
 *               0x40000080 on the LX106, 0x40000400 on the LX6 and LX7. An ELF image
 *               starts at its entry.
 *   0x60000000  16550 UART, the console ("uart0" input route): interrupt 5 (level 1)
 *   0x60001000  timer 0 (uam/dev/gptimer.h): interrupt 10 (edge, level 1)
 *   0x60002000  timer 1: interrupt 14, the NMI
 *   0x60003000  test finisher (uam/dev/test_finisher.h)
 * The interrupt numbers are those both interrupt tables configure alike. CCOUNT and the
 * CCOMPARE timers are the core's own. On xtensaeb-ref the devices' registers are
 * big-endian, as the core is.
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
#include "uam/isa/xtensa.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#define RAM_BASE   0x40000000u
#define RAM_SIZE   (4u << 20)
#define UART_BASE  0x60000000u
#define TIMER0_BASE 0x60001000u
#define TIMER1_BASE 0x60002000u
#define TEST_BASE  0x60003000u
#define UART_IRQ   "hart0:irq5"
#define TIMER0_IRQ "hart0:irq10"
#define NMI_IRQ    "hart0:irq14"
#define MAX_CPUS   4u

/* Map a device the machine has created (NULL: its create function failed, logged); its
 * registers in the core's byte order (the timers' are little-endian). */
static uam_status map(uam_machine *m, uam_device *dev, uint64_t base, uint64_t size)
{
    if (!dev)
        return UAM_ERR_INVALID;
    uam_map_attrs attrs = { .endian = uam_hart_big_endian(uam_machine_hart(m, 0)) ? UAM_ACC_BE
                                                                              : UAM_ACC_LE };
    return uam_space_map_device(uam_machine_space(m), dev, base, size, &attrs);
}

static uam_status build(uam_world *w, const uam_board_config *cfg, bool big, const char *name)
{
    const char *mname = uam_board_config_option(cfg, "model");
    const uam_xtensa_config *model = !mname || strcmp(mname, "lx6") == 0 ? &uam_xtensa_lx6
                                     : strcmp(mname, "lx106") == 0       ? &uam_xtensa_lx106
                                     : strcmp(mname, "lx7") == 0         ? &uam_xtensa_lx7
                                                                         : NULL;
    if (!model) {
        uam_log(UAM_LOG_ERROR, name, "model=%s: lx106, lx6 or lx7", mname);
        return UAM_ERR_INVALID;
    }
    const char *ncpu_opt = uam_board_config_option(cfg, "cpus");
    unsigned ncpu = ncpu_opt ? (unsigned)strtoul(ncpu_opt, NULL, 0) : 1;
    if (ncpu < 1 || ncpu > MAX_CPUS) {
        uam_log(UAM_LOG_ERROR, name, "cpus=%s: 1..%u", ncpu_opt, MAX_CPUS);
        return UAM_ERR_INVALID;
    }

    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_xtensa, ncpu);
    for (unsigned i = 0; st == UAM_OK && i < ncpu; i++)
        st = uam_hart_set_big_endian(uam_machine_hart(m, i), big);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, name);
    uam_machine_set_reset_pc(m, model->reset_vector);
    for (unsigned i = 0; i < ncpu; i++) {
        uam_hart *hart = uam_machine_hart(m, i);
        if ((st = uam_xtensa_configure(hart, model)) != UAM_OK)
            return st;
        uam_xtensa_set_prid(hart, i == 0 ? 0xCDCDu : 0xABAAu + i);
    }

    uam_space *space = uam_machine_space(m);
    if ((st = uam_space_map_ram(space, "ram", RAM_BASE, cfg->ram_size ? cfg->ram_size : RAM_SIZE)) != UAM_OK)
        return st;
    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);
    uam_device *t0 = uam_gptimer_create(m, "timer0");
    uam_device *t1 = uam_gptimer_create(m, "timer1");
    uam_device *test = uam_test_finisher_create(m, "test");
    if ((st = map(m, uart, UART_BASE, UAM_UART16550_SIZE)) != UAM_OK
        || (st = map(m, t0, TIMER0_BASE, UAM_GPTIMER_SIZE)) != UAM_OK
        || (st = map(m, t1, TIMER1_BASE, UAM_GPTIMER_SIZE)) != UAM_OK
        || (st = map(m, test, TEST_BASE, UAM_TEST_FINISHER_SIZE)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK)
        return st;

    /* The devices interrupt the first processor. */
    if ((st = uam_wire_named(m, "uart0:irq", UART_IRQ)) != UAM_OK
        || (st = uam_wire_named(m, "timer0:irq", TIMER0_IRQ)) != UAM_OK
        || (st = uam_wire_named(m, "timer1:irq", NMI_IRQ)) != UAM_OK
        || (st = uam_board_add_uart_input(m, "uart0", uart)) != UAM_OK)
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

static uam_status xtensa_ref_build(uam_world *w, const uam_board_config *cfg)
{
    return build(w, cfg, false, "xtensa-ref");
}

static uam_status xtensaeb_ref_build(uam_world *w, const uam_board_config *cfg)
{
    return build(w, cfg, true, "xtensaeb-ref");
}

/* The board, and -o clock=insn|unit on its harts (boards.h). */
static uam_status xtensa_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = xtensa_ref_build(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_xtensa_ref = {
    .name = "xtensa-ref",
    .description = "Xtensa reference board, little-endian (-o model=lx106|lx6|lx7, -o cpus=N; "
                   "RAM, a 16550, two timers and a test finisher)",
    .build = xtensa_ref_build_clocked,
};

/* The board, and -o clock=insn|unit on its harts (boards.h). */
static uam_status xtensaeb_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = xtensaeb_ref_build(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_xtensaeb_ref = {
    .name = "xtensaeb-ref",
    .description = "Xtensa reference board, big-endian (-o model=lx106|lx6|lx7, -o cpus=N; "
                   "RAM, a 16550, two timers and a test finisher)",
    .build = xtensaeb_ref_build_clocked,
};
