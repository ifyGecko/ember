/*
 * z80_ref.c - "z80-ref": the Z80 reference board. 64 KiB of RAM, and on the I/O ports a
 * 16550 UART, a Z80 CTC and a simulation finisher; no other peripheral of any system.
 *
 * -o model= picks the core (uam/isa/z80.h): nmos (default) or cmos.
 *
 * Memory: RAM from 0 (--ram sets its size, at most 64 KiB; nothing above it), into which an
 * image is loaded (a raw binary at 0). Execution starts at 0.
 * I/O ports (the low byte decoded, as most Z80 systems do):
 *   0x00-0x07  16550 UART, the console ("uart0" input route)
 *   0x10-0x13  CTC channels 0-3 (uam/dev/z80_ctc.h)
 *   0xF0-0xFF  test finisher (byte commands: uam/dev/test_finisher.h)
 * /INT is the UART's interrupt ORed with the CTC's, by a wired-OR, "int" (uam/wire.h). The
 * hart's ports "inta" and "reti" are joined to the CTC's (uam/port.h): in IM 2 the CTC
 * answers the interrupt acknowledge with its vector, and with nothing pending (the UART
 * has no vector) the bus reads 0xFF, RST 38h in IM 0; RETI ends the CTC channel in
 * service. A Z80 board has one processor: -o cpus
 * is 1.
 *
 * Time, -o clock=insn|cycle|unit (insn the default) and -o osc=HZ:
 *   insn   the machine's instruction clock: every instruction one tick, the CTC's
 *          prescaler counting instructions
 *   cycle  the processor's clock is the root clock, at osc (default 4000000 Hz); the hart
 *          counts T-states on a cycle clock "hart0.clock" at that rate, each instruction
 *          charged its T-states (uam/isa/z80.h), and the CTC's prescaler counts those
 *          T-states, as the part's counts its system clock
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

#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/unknown_mmio.h"
#include "uam/dev/z80_ctc.h"
#include "uam/isa/z80.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#define UART_PORT 0x00u
#define CTC_PORT  0x10u
#define TEST_PORT 0xF0u

typedef struct z80_ref {
    uam_device *uart, *ctc;
} z80_ref;

static uam_status uart_input(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)m;
    uam_uart16550_feed(ctx, data, len);
    return UAM_OK;
}

static void board_fini(uam_machine *m)
{
    free(uam_machine_board_data(m));
    uam_machine_set_board_data(m, NULL, NULL);
}

/* A device the machine has created (NULL: its create function failed, logged). */
static uam_status made(const uam_device *d)
{
    return d ? UAM_OK : UAM_ERR_INVALID;
}

static uam_status z80_ref_build(uam_world *w, const uam_board_config *cfg)
{
    const char *mname = uam_board_config_option(cfg, "model");
    const uam_z80_config *model = !mname || strcmp(mname, "nmos") == 0 ? &uam_z80_nmos_ref
                                  : strcmp(mname, "cmos") == 0         ? &uam_z80_cmos_ref
                                                                       : NULL;
    if (!model) {
        uam_log(UAM_LOG_ERROR, "z80-ref", "model=%s: nmos or cmos", mname);
        return UAM_ERR_INVALID;
    }
    const char *ncpu = uam_board_config_option(cfg, "cpus");
    if (ncpu && strtoul(ncpu, NULL, 0) != 1) {
        uam_log(UAM_LOG_ERROR, "z80-ref", "cpus=%s: a Z80 board has one processor", ncpu);
        return UAM_ERR_INVALID;
    }
    if (cfg->ram_size > 0x10000) {
        uam_log(UAM_LOG_ERROR, "z80-ref", "--ram: at most 64 KiB");
        return UAM_ERR_INVALID;
    }

    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_z80, 1);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "z80-ref");
    uam_machine_set_reset_pc(m, 0);
    if ((st = uam_z80_configure(uam_machine_hart(m, 0), model)) != UAM_OK
        || (st = uam_z80_set_io_decode(uam_machine_hart(m, 0), 0x00FF)) != UAM_OK)
        return st;

    z80_ref *b = calloc(1, sizeof(*b));
    if (!b)
        return UAM_ERR_NOMEM;
    uam_machine_set_board_data(m, b, board_fini);

    uam_space *space = uam_machine_space(m);
    if ((st = uam_space_map_ram(space, "ram", 0, cfg->ram_size ? cfg->ram_size : 0x10000)) != UAM_OK)
        return st;
    b->uart = uam_uart16550_create(m, "uart0", cfg->console);
    b->ctc = uam_z80_ctc_create(m, "ctc");
    uam_device *test = uam_test_finisher_create(m, "test");
    uam_brick *irq_or = uam_wire_or(m, "int");
    if ((st = made(b->uart)) != UAM_OK || (st = made(b->ctc)) != UAM_OK || (st = made(test)) != UAM_OK)
        return st;
    if (!irq_or)
        return UAM_ERR_INVALID;
    if ((st = uam_space_map_device(space, b->uart, UAM_Z80_IO_BASE + UART_PORT, UAM_UART16550_REGS, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, b->ctc, UAM_Z80_IO_BASE + CTC_PORT, UAM_Z80_CTC_SIZE, NULL)) != UAM_OK
        || (st = uam_space_map_device(space, test, UAM_Z80_IO_BASE + TEST_PORT, 0x10, NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK
        || (st = uam_wire_named(m, "uart0:irq", "int:in")) != UAM_OK
        || (st = uam_wire_named(m, "ctc:irq", "int:in")) != UAM_OK
        || (st = uam_wire_named(m, "int:out", "hart0:int")) != UAM_OK
        || (st = uam_port_join_named(m, "hart0:inta", "ctc:inta")) != UAM_OK
        || (st = uam_port_join_named(m, "hart0:reti", "ctc:reti")) != UAM_OK)
        return st;
    if ((st = uam_machine_add_input(m, "uart0", uart_input, b->uart)) != UAM_OK)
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
static uam_status clock_options(uam_machine *m, const uam_board_config *cfg, uam_device *ctc)
{
    const char *osc = uam_board_config_option(cfg, "osc");
    const char *clock = uam_board_config_option(cfg, "clock");
    const bool cycle = clock && strcmp(clock, "cycle") == 0;
    if (clock && !cycle && strcmp(clock, "insn") && strcmp(clock, "unit")) {
        uam_log(UAM_LOG_ERROR, "z80-ref", "clock=%s: insn, cycle or unit", clock);
        return UAM_ERR_INVALID;
    }
    uint64_t hz = UINT64_C(4000000);
    if (osc) {
        char *end;
        hz = strtoull(osc, &end, 0);
        if (!*osc || *end || !hz) {
            uam_log(UAM_LOG_ERROR, "z80-ref", "osc=%s: the processor's clock in Hz", osc);
            return UAM_ERR_INVALID;
        }
    }
    uam_status st = UAM_OK;
    if ((osc || cycle) && (st = uam_clock_set_hz(uam_machine_clock(m), hz)) != UAM_OK)
        return st;
    if (!cycle)
        return uam_board_clock_option(m, cfg);   /* insn or unit */
    uam_hart *h = uam_machine_hart(m, 0);
    uam_clock *tc = uam_cycle_clock(m, "hart0.clock", uam_machine_clock(m), 1, 1);
    if (!tc)
        return UAM_ERR_INVALID;
    if ((st = uam_hart_set_clock(h, tc)) != UAM_OK || (st = uam_hart_set_unit_cost(h, false)) != UAM_OK)
        return st;
    return uam_device_set_clock(ctc, tc);   /* the CTC's prescaler counts T-states */
}

/* The board, and its clock options. */
static uam_status z80_ref_build_clocked(uam_world *w, const uam_board_config *cfg)
{
    const uam_status st = z80_ref_build(w, cfg);
    if (st != UAM_OK)
        return st;
    uam_machine *m = uam_world_machine(w, 0);
    return clock_options(m, cfg, ((z80_ref *)uam_machine_board_data(m))->ctc);
}

const uam_board uam_board_z80_ref = {
    .name = "z80-ref",
    .description = "Z80 reference board (-o model=nmos|cmos, clock=insn|cycle|unit, osc=HZ; 64 KiB RAM, a 16550, a CTC and a test finisher on I/O ports)",
    .build = z80_ref_build_clocked,
};
