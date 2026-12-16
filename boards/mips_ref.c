/*
 * mips_ref.c - "mips-ref" / "mipsel-ref": the MIPS32 reference boards
 * (big- and little-endian), RAM plus a 16550 console and a simulation
 * finisher.
 *
 *   phys 0x00000000  RAM (32 MiB), reached via kseg0 0x80000000 / kseg1 0xa0000000
 *   phys 0x1fd003f8  NS16550A UART (byte registers), kseg1 0xbfd003f8
 *   phys 0x1fd00010  test finisher
 *
 * The UART interrupt is wired to hardware interrupt 0 (Cause.IP2). The CP0
 * Count/Compare timer is internal to the CPU and needs no wiring.
 *
 * -o cpus=N (up to 8) adds processors: every one starts at the reset address
 * and reads its number in EBase.CPUNum, and they interrupt each other through
 * IPI doorbells (uam/dev/ipi.h) at phys 0x1fd01000 (kseg1 0xbfd01000), processor
 * n's line on its hardware interrupt 1 (Cause.IP3). The UART interrupts
 * processor 0.
 *
 * The board places and records; the caller seals the world, which maps the devices,
 * connects the lines and resets the machine (uam/world.h).
 */
#include "uam/boards.h"
#include <stdio.h>
#include <stdlib.h>

#include "uam/dev/ipi.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/unknown_mmio.h"
#include "uam/isa/mips32.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#define MIPS_RAM_BASE   UINT64_C(0x00000000)
#define MIPS_RAM_SIZE   (UINT64_C(32) << 20)
#define MIPS_UART_PHYS  UINT64_C(0x1fd003f8)
#define MIPS_TEST_PHYS  UINT64_C(0x1fd00010)
#define MIPS_UART_IRQ   "hw0"             /* Cause.IP2 */
#define MIPS_IPI_PHYS   UINT64_C(0x1fd01000)
#define MIPS_IPI_IRQ    "hw1"             /* Cause.IP3 */
#define MIPS_MAX_CPUS   8u

static uam_status mips_ref_build_order(uam_world *w, const uam_board_config *cfg, bool big)
{
    const char *board = big ? "mips-ref" : "mipsel-ref";
    const char *ncpu_opt = uam_board_config_option(cfg, "cpus");
    unsigned ncpu = ncpu_opt ? (unsigned)strtoul(ncpu_opt, NULL, 0) : 1;
    if (ncpu < 1 || ncpu > MIPS_MAX_CPUS) {
        uam_log(UAM_LOG_ERROR, board, "cpus=%s: 1..%u", ncpu_opt, MIPS_MAX_CPUS);
        return UAM_ERR_INVALID;
    }
    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_mips32, ncpu);
    for (unsigned i = 0; st == UAM_OK && i < ncpu; i++)
        st = uam_hart_set_big_endian(uam_machine_hart(m, i), big);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, board);
    uam_machine_set_reset_pc(m, 0xBFC00000u); /* overridden by the loaded image's entry */

    uam_space *space = uam_machine_space(m);
    st = uam_space_map_ram(space, "ram", MIPS_RAM_BASE, cfg->ram_size ? cfg->ram_size : MIPS_RAM_SIZE);
    if (st != UAM_OK)
        return st;

    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);
    uam_device *test = uam_test_finisher_create(m, "test");
    if (!uart || !test)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, uart, MIPS_UART_PHYS, 8, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, test, MIPS_TEST_PHYS, 0x10, NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", "hart0:" MIPS_UART_IRQ)) != UAM_OK)
        return st;
    if (ncpu > 1) {
        uam_device *ipi = uam_ipi_create(m, "ipi", ncpu);
        if (!ipi)
            return UAM_ERR_INVALID;
        if ((st = uam_space_map_device(space, ipi, MIPS_IPI_PHYS, UAM_IPI_SIZE, NULL)) != UAM_OK)
            return st;
        char out[16], in[24];
        for (unsigned i = 0; i < ncpu; i++) {
            snprintf(out, sizeof(out), "ipi:out%u", i);
            snprintf(in, sizeof(in), "hart%u:" MIPS_IPI_IRQ, i);
            if ((st = uam_wire_named(m, out, in)) != UAM_OK)
                return st;
        }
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

static uam_status mips_ref_build_be(uam_world *w, const uam_board_config *cfg)
{
    return mips_ref_build_order(w, cfg, true);
}

static uam_status mips_ref_build_le(uam_world *w, const uam_board_config *cfg)
{
    return mips_ref_build_order(w, cfg, false);
}

/* The board, and -o clock=insn|unit on its harts (boards.h). */
static uam_status mips_ref_build_be_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = mips_ref_build_be(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_mips_ref = {
    .name = "mips-ref",
    .description = "MIPS32 big-endian reference board (NS16550A UART, test finisher; -o cpus=N)",
    .build = mips_ref_build_be_clocked,
};

/* The board, and -o clock=insn|unit on its harts (boards.h). */
static uam_status mips_ref_build_le_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = mips_ref_build_le(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_mipsel_ref = {
    .name = "mipsel-ref",
    .description = "MIPS32 little-endian reference board (NS16550A UART, test finisher; -o cpus=N)",
    .build = mips_ref_build_le_clocked,
};
