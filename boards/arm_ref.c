/*
 * arm_ref.c - "arm-ref" / "armeb-ref": the ARMv7-A reference boards, little- and
 * big-endian (BE8: big-endian data, little-endian code). RAM, a GIC, a 16550
 * console and a simulation finisher.
 *
 *   0x00000000  RAM (64 MiB; the exception vectors at 0 are in RAM)
 *   0x1c000000  NS16550A UART (byte registers)            GIC SPI 32
 *   0x1c001000  test finisher
 *   0x1c010000  GIC distributor (96 interrupt ids)
 *   0x1c020000  GIC CPU interface
 *
 * The generic timer is inside the CPU; its physical timer drives PPI 30 and its
 * virtual timer PPI 27. The GIC's output is the CPU's IRQ input. The devices'
 * registers are little-endian on both boards: a big-endian guest byte-swaps its
 * 32-bit GIC accesses, as on BE8 hardware.
 *
 * -o cpus=N (up to 8) adds processors: every one starts at the reset address and
 * reads its number in MPIDR.Aff0; each has its own generic timer (its PPIs) and
 * GIC CPU interface (banked at the same address), and they interrupt each other
 * with SGIs. SPIs reach the processors their ITARGETSR byte names.
 *
 * The board places and records; the caller seals the world, which maps the devices,
 * connects the lines and resets the machine (uam/world.h).
 */
#include <stdio.h>
#include <stdlib.h>

#include "uam/boards.h"
#include "uam/dev/gic.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/unknown_mmio.h"
#include "uam/isa/arm.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#define ARM_RAM_BASE   UINT64_C(0x00000000)
#define ARM_RAM_SIZE   (UINT64_C(64) << 20)
#define ARM_UART_BASE  UINT64_C(0x1c000000)
#define ARM_TEST_BASE  UINT64_C(0x1c001000)
#define ARM_GICD_BASE  UINT64_C(0x1c010000)
#define ARM_GICC_BASE  UINT64_C(0x1c020000)
#define ARM_GIC_IRQS   96u
#define ARM_UART_SPI   "gic:in32"
#define ARM_PPI_PTIMER 30u
#define ARM_PPI_VTIMER 27u
#define ARM_MAX_CPUS   8u

static uam_status arm_ref_build_order(uam_world *w, const uam_board_config *cfg, bool big)
{
    const char *board = big ? "armeb-ref" : "arm-ref";
    const char *ncpu_opt = uam_board_config_option(cfg, "cpus");
    unsigned ncpu = ncpu_opt ? (unsigned)strtoul(ncpu_opt, NULL, 0) : 1;
    if (ncpu < 1 || ncpu > ARM_MAX_CPUS) {
        uam_log(UAM_LOG_ERROR, board, "cpus=%s: 1..%u", ncpu_opt, ARM_MAX_CPUS);
        return UAM_ERR_INVALID;
    }
    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_arm, ncpu);
    for (unsigned i = 0; st == UAM_OK && i < ncpu; i++)
        st = uam_hart_set_big_endian(uam_machine_hart(m, i), big);   /* the reset order */
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, board);
    uam_machine_set_reset_pc(m, 0);   /* the reset vector; overridden by the loaded image's entry */

    uam_space *space = uam_machine_space(m);
    st = uam_space_map_ram(space, "ram", ARM_RAM_BASE, cfg->ram_size ? cfg->ram_size : ARM_RAM_SIZE);
    if (st != UAM_OK)
        return st;

    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);
    uam_device *test = uam_test_finisher_create(m, "test");
    uam_device *gic = uam_gic_create(m, "gic", ARM_GIC_IRQS, ncpu);   /* and "gic-cpu" */
    if (!uart || !test || !gic)
        return UAM_ERR_INVALID;
    uam_device *gicc = uam_gic_cpu_iface(gic);
    if ((st = uam_space_map_device(space, uart, ARM_UART_BASE, 8, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, test, ARM_TEST_BASE, 0x10, NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = uam_space_map_device(space, gic, ARM_GICD_BASE, UAM_GIC_DIST_SIZE,
                                      &(uam_map_attrs){ .name = "gicd" })) != UAM_OK
        || (st = uam_space_map_device(space, gicc, ARM_GICC_BASE, UAM_GIC_CPU_SIZE,
                                      &(uam_map_attrs){ .name = "gicc" })) != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", ARM_UART_SPI)) != UAM_OK)
        return st;
    /* CPU i: its IRQ from the GIC, its generic timers to its own PPIs */
    char out[32], in[32];
    for (unsigned i = 0; i < ncpu; i++) {
        snprintf(out, sizeof(out), "gic:irq%u", i);
        snprintf(in, sizeof(in), "hart%u:irq", i);
        if ((st = uam_wire_named(m, out, in)) != UAM_OK)
            return st;
        snprintf(out, sizeof(out), "hart%u:cntp", i);
        snprintf(in, sizeof(in), "gic:ppi%u.%u", i, ARM_PPI_PTIMER);
        if ((st = uam_wire_named(m, out, in)) != UAM_OK)
            return st;
        snprintf(out, sizeof(out), "hart%u:cntv", i);
        snprintf(in, sizeof(in), "gic:ppi%u.%u", i, ARM_PPI_VTIMER);
        if ((st = uam_wire_named(m, out, in)) != UAM_OK)
            return st;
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

static uam_status arm_ref_build(uam_world *w, const uam_board_config *cfg)
{
    return arm_ref_build_order(w, cfg, false);
}

static uam_status armeb_ref_build(uam_world *w, const uam_board_config *cfg)
{
    return arm_ref_build_order(w, cfg, true);
}

/* The board, and -o clock=insn|unit on its harts (boards.h). */
static uam_status arm_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = arm_ref_build(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_arm_ref = {
    .name = "arm-ref",
    .description = "ARMv7-A reference board (GIC, generic timer, NS16550A UART, test finisher; "
                   "-o cpus=N)",
    .build = arm_ref_build_clocked,
};

/* The board, and -o clock=insn|unit on its harts (boards.h). */
static uam_status armeb_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = armeb_ref_build(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_armeb_ref = {
    .name = "armeb-ref",
    .description = "ARMv7-A big-endian (BE8) reference board (GIC, generic timer, NS16550A UART, "
                   "test finisher; -o cpus=N)",
    .build = armeb_ref_build_clocked,
};
