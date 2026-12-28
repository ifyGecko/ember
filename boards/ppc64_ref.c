/*
 * ppc64_ref.c - "ppc64-ref": the 64-bit PowerPC reference board. RAM below and above
 * 4 GiB, a boot ROM, a 16550 console and a simulation finisher.
 *
 *   0x0_00000000  RAM (64 MiB; the interrupt vectors, at 0x100 on, are in it)
 *   0x0_f0000000  NS16550A UART (byte registers)        external interrupt source 0
 *   0x0_f0000100  test finisher
 *   0x0_f0001000  IPI doorbells (-o cpus=N, N > 1)      external interrupt source 1
 *   0x0_fff00000  boot ROM (1 MiB): the reset pc is 0xfff00100
 *   0x1_00000000  high RAM (16 MiB): real addresses that need more than 32 bits
 *
 * The decrementer and the time base are inside the processor and need no wiring.
 * The processor is the reference identity (uam_ppc64_ref); a board for a real chip
 * sets its own with uam_ppc_configure and models its implementation registers with
 * devices mapped in the processor's "spr" register space (uam_hart_reg_space). A raw boot
 * image goes to the ROM with --raw-base 0xfff00000 --entry 0xfff00100.
 *
 * -o cpus=N (up to 8) adds processors: every one starts at the reset address and tells
 * itself apart by PIR; int0 is wired to the first only. An IPI doorbell per processor
 * drives its external interrupt source 1.
 *
 * -o dbrx=1 gives the processors ldbrx and stdbrx (UAM_PPC_EXTRA_DBRX), which only some
 * implementations have. -o altivec=1 gives them the vector facility, and -o vlx=1 beside it
 * the unaligned vector loads and stores (UAM_PPC_EXTRA_VLX). 0 is each one's default.
 *
 * The board places and records; the caller seals the world, which maps the devices,
 * connects the lines and resets the machine (uam/world.h).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/boards.h"
#include "uam/dev/ipi.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/unknown_mmio.h"
#include "uam/isa/ppc.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#define PPC64_RAM_BASE   UINT64_C(0x00000000)
#define PPC64_RAM_SIZE   (UINT64_C(64) << 20)
#define PPC64_UART_BASE  UINT64_C(0xf0000000)
#define PPC64_TEST_BASE  UINT64_C(0xf0000100)
#define PPC64_IPI_BASE   UINT64_C(0xf0001000)
#define PPC64_ROM_BASE   UINT64_C(0xfff00000)
#define PPC64_ROM_SIZE   (UINT64_C(1) << 20)
#define PPC64_HIGH_BASE  UINT64_C(0x100000000)
#define PPC64_HIGH_SIZE  (UINT64_C(16) << 20)
#define PPC64_MAX_CPUS   8u

/* -o NAME=0|1; false after a report: something else */
static bool switch_option(const uam_board_config *cfg, const char *name, bool *on)
{
    const char *v = uam_board_config_option(cfg, name);
    *on = v && !strcmp(v, "1");
    if (!v || *on || !strcmp(v, "0"))
        return true;
    uam_log(UAM_LOG_ERROR, "ppc64-ref", "%s=%s: 0 or 1", name, v);
    return false;
}

static uam_status ppc64_ref_build(uam_world *w, const uam_board_config *cfg)
{
    const char *ncpu_opt = uam_board_config_option(cfg, "cpus");
    const unsigned ncpu = ncpu_opt ? (unsigned)strtoul(ncpu_opt, NULL, 0) : 1;
    if (ncpu < 1 || ncpu > PPC64_MAX_CPUS) {
        uam_log(UAM_LOG_ERROR, "ppc64-ref", "cpus=%s: 1..%u", ncpu_opt, PPC64_MAX_CPUS);
        return UAM_ERR_INVALID;
    }
    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_ppc64, ncpu);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "ppc64-ref");
    uam_machine_set_reset_pc(m, PPC64_ROM_BASE + 0x100);   /* overridden by the loaded image's entry */
    bool dbrx, vlx;
    uam_ppc_config model = uam_ppc64_ref;
    if (!switch_option(cfg, "dbrx", &dbrx) || !switch_option(cfg, "altivec", &model.altivec)
        || !switch_option(cfg, "vlx", &vlx))
        return UAM_ERR_INVALID;
    if (vlx && !model.altivec) {
        uam_log(UAM_LOG_ERROR, "ppc64-ref", "vlx=1 needs altivec=1");
        return UAM_ERR_INVALID;
    }
    model.extras = (dbrx ? UAM_PPC_EXTRA_DBRX : 0) | (vlx ? UAM_PPC_EXTRA_VLX : 0);
    if (model.extras || model.altivec) {
        for (unsigned i = 0; i < ncpu; i++)
            if ((st = uam_ppc_configure(uam_machine_hart(m, i), &model)) != UAM_OK)
                return st;
    }

    uam_space *space = uam_machine_space(m);
    if ((st = uam_space_map_ram(space, "ram", PPC64_RAM_BASE,
                                cfg->ram_size ? cfg->ram_size : PPC64_RAM_SIZE)) != UAM_OK
        || (st = uam_space_map_ram(space, "high-ram", PPC64_HIGH_BASE, PPC64_HIGH_SIZE)) != UAM_OK
        || (st = uam_space_map_rom(space, "boot-rom", PPC64_ROM_BASE, PPC64_ROM_SIZE, NULL, 0)) != UAM_OK)
        return st;

    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);
    uam_device *test = uam_test_finisher_create(m, "test");
    if (!uart || !test)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, uart, PPC64_UART_BASE, 8, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, test, PPC64_TEST_BASE, 0x10, NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", "hart0:int0")) != UAM_OK)
        return st;

    if (ncpu > 1) {
        uam_device *ipi = uam_ipi_create(m, "ipi", ncpu);
        if (!ipi)
            return UAM_ERR_INVALID;
        if ((st = uam_space_map_device(space, ipi, PPC64_IPI_BASE, UAM_IPI_SIZE, NULL)) != UAM_OK)
            return st;
        char out[16], in[24];
        for (unsigned i = 0; i < ncpu; i++) {
            snprintf(out, sizeof(out), "ipi:out%u", i);
            snprintf(in, sizeof(in), "hart%u:int1", i);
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

/* The board, and -o clock=insn|unit on its harts (boards.h). */
static uam_status ppc64_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = ppc64_ref_build(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_ppc64_ref = {
    .name = "ppc64-ref",
    .description = "64-bit PowerPC reference board (NS16550A UART, test finisher, boot ROM, RAM "
                   "above 4 GiB; -o cpus=N, -o dbrx=1, -o altivec=1, -o vlx=1)",
    .build = ppc64_ref_build_clocked,
};
