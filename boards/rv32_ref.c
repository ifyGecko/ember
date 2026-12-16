/*
 * rv32_ref.c - "rv32-ref": the RISC-V reference board, an RV32IMAC machine
 * (M-mode; one hart, or -o cpus=N up to 8) with a CLINT, a PLIC, a 16550
 * console and a simulation finisher.
 *
 *   0x00100000  test finisher
 *   0x02000000  CLINT          hart h: msip -> MSI, mtip -> MTI
 *   0x0C000000  PLIC           context 2h -> hart h's MEI (2h + 1 = S-mode, unconnected)
 *   0x10000000  NS16550A UART  irq -> PLIC source 10
 *   0x80000000  RAM (128 MiB by default)
 *
 * An example and a starting point: a board adds its own peripherals (network,
 * storage, ...) out of tree, on these components or on this board.
 *
 * Every hart starts at the reset address; firmware tells them apart by
 * mhartid (and parks the ones it does not use).
 *
 * The board places and records; the caller seals the world, which maps the devices,
 * carries out the wires and resets the machine at RV32REF_DRAM_BASE (uam/world.h).
 *
 * This is the only file that knows both the ISA and the concrete devices.
 */
#include "uam/boards.h"
#include "uam/dev/clint.h"
#include "uam/dev/plic.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/unknown_mmio.h"
#include "uam/isa/riscv.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#include <stdio.h>
#include <stdlib.h>

#define RV32REF_TEST_BASE  UINT64_C(0x00100000)
#define RV32REF_CLINT_BASE UINT64_C(0x02000000)
#define RV32REF_PLIC_BASE  UINT64_C(0x0C000000)
#define RV32REF_UART0_BASE UINT64_C(0x10000000)
#define RV32REF_DRAM_BASE  UINT64_C(0x80000000)
#define RV32REF_DRAM_SIZE  (UINT64_C(128) << 20)
#define RV32REF_UART0_IRQ  10u
#define RV32REF_PLIC_SOURCES 96u
#define RV32REF_MAX_CPUS   8u      /* two PLIC contexts each */

/* Map a device the machine has created (NULL: its create function failed, logged). */
static uam_status map(uam_machine *m, uam_device *dev, uint64_t base, uint64_t size)
{
    if (!dev)
        return UAM_ERR_INVALID;
    return uam_space_map_device(uam_machine_space(m), dev, base, size, NULL);
}

static uam_status rv32_ref_build(uam_world *w, const uam_board_config *cfg)
{
    const char *ncpu_opt = uam_board_config_option(cfg, "cpus");
    unsigned ncpu = ncpu_opt ? (unsigned)strtoul(ncpu_opt, NULL, 0) : 1;
    if (ncpu < 1 || ncpu > RV32REF_MAX_CPUS) {
        uam_log(UAM_LOG_ERROR, "rv32-ref", "cpus=%s: 1..%u", ncpu_opt, RV32REF_MAX_CPUS);
        return UAM_ERR_INVALID;
    }
    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_INVALID;
    uam_status st = uam_machine_add_harts(m, &uam_isa_rv32, ncpu);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "rv32-ref");
    uam_machine_set_reset_pc(m, RV32REF_DRAM_BASE);

    uam_space *space = uam_machine_space(m);
    st = uam_space_map_ram(space, "dram", RV32REF_DRAM_BASE,
                           cfg->ram_size ? cfg->ram_size : RV32REF_DRAM_SIZE);
    if (st != UAM_OK)
        return st;

    uam_device *test = uam_test_finisher_create(m, "test");
    uam_device *clint = uam_clint_create(m, "clint", ncpu);
    uam_device *plic = uam_plic_create(m, "plic", RV32REF_PLIC_SOURCES, 2 * ncpu);
    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);

    if ((st = map(m, test, RV32REF_TEST_BASE, UAM_TEST_FINISHER_SIZE)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = map(m, clint, RV32REF_CLINT_BASE, UAM_CLINT_SIZE)) != UAM_OK
        || (st = map(m, plic, RV32REF_PLIC_BASE, UAM_PLIC_SIZE)) != UAM_OK
        || (st = map(m, uart, RV32REF_UART0_BASE, UAM_UART16550_SIZE)) != UAM_OK)
        return st;

    /* Interrupt wiring: hart h's msi and mti from the CLINT, its mei from PLIC context 2h
     * (its M-mode context). */
    char out[32], in[32];
    for (unsigned h = 0; h < ncpu && st == UAM_OK; h++) {
        snprintf(out, sizeof(out), "clint:msip%u", h);
        snprintf(in, sizeof(in), "hart%u:msi", h);
        if ((st = uam_wire_named(m, out, in)) != UAM_OK)
            break;
        snprintf(out, sizeof(out), "clint:mtip%u", h);
        snprintf(in, sizeof(in), "hart%u:mti", h);
        if ((st = uam_wire_named(m, out, in)) != UAM_OK)
            break;
        snprintf(out, sizeof(out), "plic:ctx%u", 2 * h);
        snprintf(in, sizeof(in), "hart%u:mei", h);
        st = uam_wire_named(m, out, in);
    }
    snprintf(in, sizeof(in), "plic:in%u", RV32REF_UART0_IRQ);
    if (st != UAM_OK || (st = uam_wire_named(m, "uart0:irq", in)) != UAM_OK)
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
static uam_status rv32_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = rv32_ref_build(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_rv32_ref = {
    .name = "rv32-ref",
    .description = "RV32IMAC reference board (CLINT, PLIC, NS16550A, test finisher; "
                   "-o cpus=N harts)",
    .build = rv32_ref_build_clocked,
};
