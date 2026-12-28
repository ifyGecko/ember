/*
 * ppc_ref.c - "ppc-ref": the 32-bit PowerPC reference board. RAM, a boot ROM
 * under the reset vector, a 16550 console and a simulation finisher.
 *
 *   0x00000000  RAM (64 MiB; the exception vectors at 0 are in RAM)
 *   0xf0000000  NS16550A UART (byte registers)        external interrupt source 0
 *   0xf0000100  test finisher
 *   0xf0001000  IPI doorbells (-o cpus=N, N > 1)       external interrupt source 1
 *   0xfff00000  boot ROM (1 MiB): the reset vector is 0xfff00100 (MSR[IP] = 1)
 *
 * The decrementer and the time base are inside the processor and need no wiring.
 * The processor is the reference identity (uam_ppc_ref); a board for a real chip
 * sets its own with uam_ppc_configure and models its implementation registers
 * (HID0 and the rest) with devices mapped in each processor's "spr" register space
 * (uam_hart_reg_space). A raw boot image goes to the ROM
 * with --raw-base 0xfff00000 --entry 0xfff00100.
 *
 * -o cpus=N (up to 8) adds processors: every one starts at the reset address and
 * reads its number in PIR (SPR 1023), and they interrupt each other through the
 * doorbells, processor n's on its external interrupt input. The UART interrupts
 * processor 0.
 *
 * -o model=booke makes the processors Book E (uam_ppc_booke_ref): the reset
 * address is 0xfffffffc, inside the boot page the reference identity maps at reset
 * (TLB1 entry 0, 0xfffff000), and a watchdog reset resets the machine (a core
 * reset, TCR[WRC] = 1, only the processors). -o model=classic is the default.
 *
 * -o altivec=1 gives the (classic) processors the vector facility: uam_isa_ppc32v with
 * the identity uam_ppc_vec_ref. -o altivec=0 is the default.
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

#define PPC_RAM_BASE   UINT64_C(0x00000000)
#define PPC_RAM_SIZE   (UINT64_C(64) << 20)
#define PPC_UART_BASE  UINT64_C(0xf0000000)
#define PPC_TEST_BASE  UINT64_C(0xf0000100)
#define PPC_IPI_BASE   UINT64_C(0xf0001000)
#define PPC_ROM_BASE   UINT64_C(0xfff00000)
#define PPC_ROM_SIZE   (UINT64_C(1) << 20)
#define PPC_UART_IRQ   "int0"
#define PPC_IPI_IRQ    "int1"
#define PPC_MAX_CPUS   8u

static uam_status ppc_ref_build(uam_world *w, const uam_board_config *cfg)
{
    const char *ncpu_opt = uam_board_config_option(cfg, "cpus");
    unsigned ncpu = ncpu_opt ? (unsigned)strtoul(ncpu_opt, NULL, 0) : 1;
    if (ncpu < 1 || ncpu > PPC_MAX_CPUS) {
        uam_log(UAM_LOG_ERROR, "ppc-ref", "cpus=%s: 1..%u", ncpu_opt, PPC_MAX_CPUS);
        return UAM_ERR_INVALID;
    }
    const char *vec_opt = uam_board_config_option(cfg, "altivec");
    const bool altivec = vec_opt && !strcmp(vec_opt, "1");
    if (vec_opt && !altivec && strcmp(vec_opt, "0")) {
        uam_log(UAM_LOG_ERROR, "ppc-ref", "altivec=%s: 0 or 1", vec_opt);
        return UAM_ERR_INVALID;
    }
    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, altivec ? &uam_isa_ppc32v : &uam_isa_ppc32, ncpu);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "ppc-ref");
    uam_machine_set_reset_pc(m, PPC_ROM_BASE + 0x100);   /* overridden by the loaded image's entry */
    const char *model = uam_board_config_option(cfg, "model");
    bool booke = model && !strcmp(model, "booke");
    if (model && !booke && strcmp(model, "classic")) {
        uam_log(UAM_LOG_ERROR, uam_machine_board_name(m), "model=%s: classic or booke", model);
        return UAM_ERR_INVALID;
    }
    if (booke && altivec) {
        uam_log(UAM_LOG_ERROR, uam_machine_board_name(m), "altivec=1 needs model=classic");
        return UAM_ERR_INVALID;
    }
    if (booke) {
        /* the watchdog's reset: WRC 1 resets the processors, 2 and 3 the whole machine */
        uam_machine_set_reset_pc(m, 0xfffffffcu);
        uam_brick *resets = uam_machine_resets(m);
        for (unsigned i = 0; i < ncpu; i++) {
            uam_hart *hart = uam_machine_hart(m, i);
            uam_brick *hb = uam_hart_brick(hart);
            if ((st = uam_ppc_configure(hart, &uam_ppc_booke_ref)) != UAM_OK
                || (st = uam_port_join(uam_port_of(hb, "reset-core"), uam_port_of(resets, "cpu"))) != UAM_OK
                || (st = uam_port_join(uam_port_of(hb, "reset-chip"), uam_port_of(resets, "system"))) != UAM_OK
                || (st = uam_port_join(uam_port_of(hb, "reset-system"), uam_port_of(resets, "system"))) != UAM_OK)
                return st;
        }
    }

    uam_space *space = uam_machine_space(m);
    if ((st = uam_space_map_ram(space, "ram", PPC_RAM_BASE,
                                cfg->ram_size ? cfg->ram_size : PPC_RAM_SIZE)) != UAM_OK
        || (st = uam_space_map_rom(space, "boot-rom", PPC_ROM_BASE, PPC_ROM_SIZE, NULL, 0)) != UAM_OK)
        return st;

    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);
    uam_device *test = uam_test_finisher_create(m, "test");
    if (!uart || !test)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, uart, PPC_UART_BASE, 8, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, test, PPC_TEST_BASE, 0x10, NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", "hart0:" PPC_UART_IRQ)) != UAM_OK)
        return st;

    if (ncpu > 1) {
        uam_device *ipi = uam_ipi_create(m, "ipi", ncpu);
        if (!ipi)
            return UAM_ERR_INVALID;
        if ((st = uam_space_map_device(space, ipi, PPC_IPI_BASE, UAM_IPI_SIZE, NULL)) != UAM_OK)
            return st;
        char out[16], in[24];
        for (unsigned i = 0; i < ncpu; i++) {
            snprintf(out, sizeof(out), "ipi:out%u", i);
            snprintf(in, sizeof(in), "hart%u:" PPC_IPI_IRQ, i);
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
static uam_status ppc_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = ppc_ref_build(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_ppc_ref = {
    .name = "ppc-ref",
    .description = "32-bit PowerPC reference board (NS16550A UART, test finisher, boot ROM; "
                   "-o cpus=N, -o model=classic|booke, -o altivec=1)",
    .build = ppc_ref_build_clocked,
};
