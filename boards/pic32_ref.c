/*
 * pic32_ref.c - "pic32-ref": the PIC32 reference board, a little-endian MIPS
 * microcontroller with the PIC32 memory map, its vectored interrupt controller,
 * a 16550 console, a general-purpose timer and a simulation finisher.
 *
 *   -o model=mx (the default)  uam_mips_m16_ref: MIPS32r2 + MIPS16e, fixed mapping;
 *                              computed-offset interrupt controller, 96 sources, 64 vectors
 *                              (priority 7 uses shadow set 1); 128 KiB RAM, 512 KiB flash
 *   -o model=mm                uam_mips_umips_ref: microMIPS only, fixed mapping;
 *                              variable-offset controller, 64 sources; 32 KiB RAM, 256 KiB flash
 *   -o model=mz                uam_mips_mz_ref: MIPS32r2 + microMIPS, TLB, FPU, DSP r2;
 *                              variable-offset controller, 256 sources; 512 KiB RAM, 2 MiB flash
 *   -o bootisa=micromips       (mz) reset into microMIPS (Config3.ISA = 3)
 *
 * Physical map (kseg0 = phys + 0x80000000, kseg1 = phys + 0xa0000000):
 *   0x00000000  RAM (--ram overrides the size)
 *   0x1d000000  program flash (read-only; loaded from the image)
 *   0x1f810000  interrupt controller, variable-offset layout (mm, mz)
 *   0x1f820000  NS16550A UART (byte registers), source 3
 *   0x1f820100  test finisher
 *   0x1f820200  general-purpose timer (uam/dev/gptimer.h), source 4
 *   0x1f881000  interrupt controller, computed-offset layout (mx)
 *   0x1fc00000  boot flash (read-only, 64 KiB); the reset address is 0xbfc00000
 *
 * Interrupt sources 0, 1 and 2 are the processor's own: the Count/Compare timer
 * and the two software interrupts (Cause.IP0/1).
 *
 * The board places and records; the caller seals the world, which maps the devices,
 * carries out the wires and resets the machine (uam/world.h).
 */
#include "uam/boards.h"
#include <stdlib.h>
#include <string.h>

#include "uam/dev/gptimer.h"
#include "uam/dev/pic32_intc.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/unknown_mmio.h"
#include "uam/isa/mips32.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#define PIC32_RAM_BASE    UINT64_C(0x00000000)
#define PIC32_FLASH_BASE  UINT64_C(0x1d000000)
#define PIC32_INTC_VO     UINT64_C(0x1f810000)
#define PIC32_UART_BASE   UINT64_C(0x1f820000)
#define PIC32_TEST_BASE   UINT64_C(0x1f820100)
#define PIC32_TIMER_BASE  UINT64_C(0x1f820200)
#define PIC32_INTC_CO     UINT64_C(0x1f881000)
#define PIC32_BOOT_BASE   UINT64_C(0x1fc00000)
#define PIC32_BOOT_SIZE   (UINT64_C(64) << 10)

/* The controller's sources: the processor's timer and software interrupts, the UART, the timer. */
#define IRQ_CORE_TIMER "intc:in0"
#define IRQ_CORE_SW0   "intc:in1"
#define IRQ_CORE_SW1   "intc:in2"
#define IRQ_UART       "intc:in3"
#define IRQ_TIMER      "intc:in4"

typedef struct pic32_model {
    const char             *name;
    const uam_mips_config  *cpu;
    bool                    variable_offset;
    unsigned                n_irqs, n_vectors;
    uint64_t                ram, flash;
} pic32_model;

static const pic32_model models[] = {
    { "mx", &uam_mips_m16_ref,   false, 96, 64, UINT64_C(128) << 10, UINT64_C(512) << 10 },
    { "mm", &uam_mips_umips_ref, true,  64, 64, UINT64_C(32) << 10,  UINT64_C(256) << 10 },
    { "mz", &uam_mips_mz_ref,    true, 256, 256, UINT64_C(512) << 10, UINT64_C(2) << 20 },
};

static uam_status map_flash(uam_machine *m, const char *name, uint64_t base, uint64_t size)
{
    uint8_t *erased = malloc((size_t)size);
    if (!erased)
        return UAM_ERR_NOMEM;
    memset(erased, 0xFF, (size_t)size);
    uam_status st = uam_space_map_rom(uam_machine_space(m), name, base, size, erased, (size_t)size);
    free(erased);
    return st;
}

static uam_status pic32_ref_build(uam_world *w, const uam_board_config *cfg)
{
    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_mips32, 1);   /* little-endian */
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "pic32-ref");
    const char *model = uam_board_config_option(cfg, "model");
    const pic32_model *md = &models[0];
    if (model) {
        md = NULL;
        for (size_t i = 0; i < UAM_ARRAY_LEN(models); i++)
            if (!strcmp(model, models[i].name))
                md = &models[i];
        if (!md) {
            uam_log(UAM_LOG_ERROR, uam_machine_board_name(m), "model=%s: mx, mm or mz", model);
            return UAM_ERR_INVALID;
        }
    }
    uam_mips_config cpu = *md->cpu;
    const char *bootisa = uam_board_config_option(cfg, "bootisa");
    if (bootisa) {
        bool um = !strcmp(bootisa, "micromips");
        if ((!um && strcmp(bootisa, "mips32")) || ((cpu.config3 >> 14) & 3) < 2) {
            uam_log(UAM_LOG_ERROR, uam_machine_board_name(m),
                    "bootisa=%s: mips32 or micromips, on a model with both (mz)", bootisa);
            return UAM_ERR_INVALID;
        }
        cpu.config3 = (cpu.config3 & ~(3u << 14)) | ((um ? 3u : 2u) << 14);
        if (um)
            cpu.config3 |= 1u << 16;   /* ISAOnExc: handlers in microMIPS too */
    }
    if ((st = uam_mips_configure(uam_machine_hart(m, 0), &cpu)) != UAM_OK)
        return st;
    uam_machine_set_reset_pc(m, 0xBFC00000u);   /* overridden by the loaded image's entry */

    uam_space *space = uam_machine_space(m);
    if ((st = uam_space_map_ram(space, "ram", PIC32_RAM_BASE,
                                cfg->ram_size ? cfg->ram_size : md->ram)) != UAM_OK
        || (st = map_flash(m, "flash", PIC32_FLASH_BASE, md->flash)) != UAM_OK
        || (st = map_flash(m, "boot-flash", PIC32_BOOT_BASE, PIC32_BOOT_SIZE)) != UAM_OK)
        return st;

    const uam_pic32_intc_config icfg = {
        .n_irqs = md->n_irqs, .n_vectors = md->n_vectors,
        .variable_offset = md->variable_offset, .srs_priority = md->variable_offset ? 0 : 7,
    };
    uam_device *intc = uam_pic32_intc_create(m, "intc", &icfg);
    uam_device *uart = uam_uart16550_create(m, "uart0", cfg->console);
    uam_device *test = uam_test_finisher_create(m, "test");
    uam_device *timer = uam_gptimer_create(m, "timer");
    if (!intc || !uart || !test || !timer)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, intc, md->variable_offset ? PIC32_INTC_VO : PIC32_INTC_CO,
                                   UAM_PIC32_INTC_SIZE, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, uart, PIC32_UART_BASE, 8, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, test, PIC32_TEST_BASE, 0x10, NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = uam_space_map_device(space, timer, PIC32_TIMER_BASE, UAM_GPTIMER_SIZE, NULL)) != UAM_OK)
        return st;

    if ((st = uam_port_join_named(m, "intc:eic", "hart0:eic")) != UAM_OK
        || (st = uam_wire_named(m, "hart0:timer", IRQ_CORE_TIMER)) != UAM_OK
        || (st = uam_wire_named(m, "hart0:swint0", IRQ_CORE_SW0)) != UAM_OK
        || (st = uam_wire_named(m, "hart0:swint1", IRQ_CORE_SW1)) != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", IRQ_UART)) != UAM_OK
        || (st = uam_wire_named(m, "timer:irq", IRQ_TIMER)) != UAM_OK)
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
static uam_status pic32_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = pic32_ref_build(w, cfg);
    return st != UAM_OK ? st : uam_board_clock_option(uam_world_machine(w, 0), cfg);
}

const uam_board uam_board_pic32_ref = {
    .name = "pic32-ref",
    .description = "PIC32 reference board (vectored interrupt controller, NS16550A UART, timer, "
                   "test finisher; -o model=mx|mm|mz: MIPS16e, microMIPS-only, or microMIPS "
                   "with FPU and DSP)",
    .build = pic32_ref_build_clocked,
};
