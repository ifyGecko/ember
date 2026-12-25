/*
 * m6502_test_board.c - the skills tests' bus-timing board (ember-dev-build's
 * references/bus-timing.md), in place of the m6502 scaffold's: a 6502 on a cycle clock at
 * 1 MHz, RAM, ROM with the image, and the example DMA engine (references/examples/soc_dma.c)
 * at 0x7F00 behind one wait state.
 *
 *   0x0000-0x7EFF  RAM
 *   0x7F00         soc_dma (SOC_DMA_SIZE bytes)
 *   0x8000-0xFFFF  ROM: the image (--image os=), the vectors at its top
 *
 * Options: bus=1 places bus timing on the hart (uam_hart_set_bus_timing); clock=insn keeps
 * the instruction clock (bus=1 is then refused at sealing); ws=N the engine's wait states
 * (default 1).
 */
#include <stdlib.h>
#include <string.h>

#include "uam/clock.h"
#include "uam/hart.h"
#include "uam/isa/m6502.h"
#include "uam/loader.h"
#include "uam/machine.h"
#include "uam/world.h"

#include "m6502_test_board.h"
#include "soc_dma.h"

#define RAM_BASE 0x0000u
#define RAM_SIZE 0x7F00u
#define DMA_BASE 0x7F00u
#define ROM_BASE 0x8000u
#define ROM_SIZE 0x8000u
#define OSC_HZ   1000000u

typedef struct board {
    char *os_path;
} board;

static void board_fini(uam_machine *m)
{
    board *b = uam_machine_board_data(m);
    if (b)
        free(b->os_path);
    free(b);
    uam_machine_set_board_data(m, NULL, NULL);
}

/* The engine takes the bus: the board, which knows the hart, passes the steal on. */
static void dma_steal(void *ctx, uint64_t when, uint64_t cycles)
{
    uam_hart_steal(ctx, when, cycles);
}

static uam_status build(uam_world *w, const uam_board_config *cfg)
{
    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_m6502, 1);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "m6502-test");
    uam_hart *h = uam_machine_hart(m, 0);
    if ((st = uam_m6502_configure(h, &uam_m6502_nmos)) != UAM_OK)
        return st;

    /* Time: the oscillator is the root, the hart counts its cycles (docs/clock.md). */
    const char *clock = uam_board_config_option(cfg, "clock");
    if (!clock || strcmp(clock, "insn")) {
        uam_clock *osc = uam_machine_clock(m);
        uam_clock_set_hz(osc, OSC_HZ);
        uam_clock *hc = uam_cycle_clock(m, "hart0.clock", osc, 1, 1);
        if (!hc || (st = uam_hart_set_clock(h, hc)) != UAM_OK)
            return hc ? st : UAM_ERR_INVALID;
    }
    /* Bus timing (docs/clock.md "Bus timing"): each access at its cycle inside its
     * instruction. Before sealing; sealing refuses it, naming the hart, off a cycle clock. */
    const char *bus = uam_board_config_option(cfg, "bus");
    if (bus && !strcmp(bus, "1") && (st = uam_hart_set_bus_timing(h, true)) != UAM_OK)
        return st;

    board *b = calloc(1, sizeof(*b));
    if (!b)
        return UAM_ERR_NOMEM;
    uam_machine_set_board_data(m, b, board_fini);

    uam_space *space = uam_machine_space(m);
    if ((st = uam_space_map_ram(space, "ram", RAM_BASE, RAM_SIZE)) != UAM_OK)
        return st;
    uint8_t *erased = malloc(ROM_SIZE);
    if (!erased)
        return UAM_ERR_NOMEM;
    memset(erased, 0xFF, ROM_SIZE);
    st = uam_space_map_rom(space, "rom", ROM_BASE, ROM_SIZE, erased, ROM_SIZE);
    free(erased);
    if (st != UAM_OK)
        return st;

    /* The DMA engine: its wait states and the most it adds are declared in its create. */
    const char *ws = uam_board_config_option(cfg, "ws");
    uam_device *dma = soc_dma_create(m, "dma", space, ws ? (unsigned)strtoul(ws, NULL, 0) : 1,
                                     dma_steal, h);
    if (!dma)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, dma, DMA_BASE, SOC_DMA_SIZE, NULL)) != UAM_OK)
        return st;

    const char *os = uam_board_config_image(cfg, "os");
    if (os) {
        uam_image_info info;
        if (!(b->os_path = strdup(os)))
            return UAM_ERR_NOMEM;
        if ((st = uam_machine_add_image(m, h, b->os_path, ROM_BASE, &info)) != UAM_OK)
            return st;
    }
    uam_machine_set_reset_pc(m, ROM_BASE);   /* the 6502 starts at its reset vector */
    return UAM_OK;
}

const uam_board m6502_test_board = {
    .name = "m6502-test",
    .description = "skills tests: a 6502 with a DMA engine, bus timing with -o bus=1",
    .build = build,
};
