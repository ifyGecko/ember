/*
 * mcs51_ref.c - "mcs51-ref": the 8051 reference board. Program memory, external data
 * RAM, the 8051's own timer block, serial port and ports in the SFR space, and a
 * simulation finisher; no other peripheral of any part.
 *
 * -o model= picks the core (uam/isa/mcs51.h):
 *
 *   model  core                     program memory           SFR paging
 *   8051   uam_mcs51_8051_ref       64 KiB                   -
 *   8052   uam_mcs51_8052_ref       64 KiB (default)         -
 *   cip51  uam_mcs51_cip51_ref      128 KiB, banked from     SFRPAGE (0x84); the
 *                                   0x8000 (PSBANK at 0xB1:  devices are on page 0,
 *                                   IFBANK 1:0, COBANK 5:4)  P0-P3, PSBANK and EMI0CN
 *                                                            on pages 0-15, P4-P7
 *                                                            (0xC8-0xF8) on page 0x0F
 *
 * SFRs (uam/dev/mcs51_timer.h, mcs51_serial.h, mcs51_port.h):
 *   0x80 P0, 0x90 P1, 0xA0 P2, 0xB0 P3   ports (P2 also pages MOVX @Ri on 8051/8052)
 *   0x88-0x8D TCON TMOD TL0 TL1 TH0 TH1  Timer 0/1: sources 0 IE0, 1 TF0, 2 IE1, 3 TF1
 *   0x98-0x99 SCON SBUF                  serial port, the console: source 4
 *   0xAA EMI0CN (cip51)                  MOVX @Ri's page
 * External data: RAM at 0x0000-0xFEFF (--ram sets its size), and at 0xFF00 the test
 * finisher (byte commands: uam/dev/test_finisher.h). An 8051 has one processor:
 * -o cpus is 1.
 *
 * Time, -o clock=insn|cycle|unit (insn the default) and -o osc=HZ:
 *   insn   the machine's instruction clock: every instruction one tick, the timers
 *          counting instructions
 *   cycle  the oscillator is the root clock, at osc (default 11059200 Hz, the classic
 *          crystal for standard serial rates); the hart counts cycles on a cycle clock
 *          "hart0.clock" of the model's divider, each instruction charged from the
 *          model's timing column (uam/isa/mcs51.h). 8051 and 8052: machine cycles of 12
 *          oscillator periods, and Timer 0/1 count those machine cycles. cip51: system
 *          clocks, the oscillator's own rate, and Timer 0/1 count a twelfth of them, on
 *          a clock node "timer.clock" (the timers' prescaler as the part has it at reset;
 *          its clock-control register is not modelled). A model without a column is
 *          refused.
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

#include "uam/dev/mcs51_port.h"
#include "uam/dev/mcs51_serial.h"
#include "uam/dev/mcs51_timer.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/unknown_mmio.h"
#include "uam/isa/mcs51.h"
#include "uam/machine.h"
#include "uam/port.h"
#include "uam/wire.h"
#include "uam/world.h"

#define SERIAL_SOURCE "hart0:irq4"
#define XDATA_DEV     0xFF00u

typedef struct mcs51_model {
    const char             *name;
    const uam_mcs51_config *cfg;
    uint32_t                code_size;
} mcs51_model;

static const mcs51_model models[] = {
    { "8051",  &uam_mcs51_8051_ref,  64u << 10 },
    { "8052",  &uam_mcs51_8052_ref,  64u << 10 },
    { "cip51", &uam_mcs51_cip51_ref, 128u << 10 },
};

static uam_status serial_input(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)m;
    uam_mcs51_serial_feed(ctx, data, len);   /* the excess is dropped, as on a real line */
    return UAM_OK;
}

/* Map a device at SFR `sfr` on pages first..first+pages-1 (page 0 alone without
 * paging). */
static uam_status map_sfr(uam_machine *m, unsigned sfr, uint64_t size, uam_device *d,
                          unsigned first, unsigned pages)
{
    uam_status st = UAM_OK;
    for (unsigned p = first; p < first + pages && st == UAM_OK; p++)
        st = uam_space_map_device(uam_machine_space(m), d, UAM_MCS51_SFR_BASE + p * 0x100u + sfr, size,
                                  NULL);
    return st;
}

/* -o osc= and -o clock= (above). */
static uam_status clock_options(uam_machine *m, const uam_board_config *cfg, const mcs51_model *md,
                                uam_device *timer)
{
    const char *osc = uam_board_config_option(cfg, "osc");
    const char *clock = uam_board_config_option(cfg, "clock");
    const bool cycle = clock && strcmp(clock, "cycle") == 0;
    if (clock && !cycle && strcmp(clock, "insn") && strcmp(clock, "unit")) {
        uam_log(UAM_LOG_ERROR, "mcs51-ref", "clock=%s: insn, cycle or unit", clock);
        return UAM_ERR_INVALID;
    }
    uint64_t hz = UINT64_C(11059200);
    if (osc) {
        char *end;
        hz = strtoull(osc, &end, 0);
        if (!*osc || *end || !hz) {
            uam_log(UAM_LOG_ERROR, "mcs51-ref", "osc=%s: the oscillator's rate in Hz", osc);
            return UAM_ERR_INVALID;
        }
    }
    uam_status st = UAM_OK;
    if ((osc || cycle) && (st = uam_clock_set_hz(uam_machine_clock(m), hz)) != UAM_OK)
        return st;
    if (!cycle)
        return uam_board_clock_option(m, cfg);   /* insn or unit */
    const unsigned div = uam_mcs51_osc_per_cycle(md->cfg);
    if (!div) {
        uam_log(UAM_LOG_ERROR, "mcs51-ref", "clock=cycle: model %s has no cycle table", md->name);
        return UAM_ERR_INVALID;
    }
    uam_hart *h = uam_machine_hart(m, 0);
    uam_clock *mc = uam_cycle_clock(m, "hart0.clock", uam_machine_clock(m), 1, div);
    if (!mc)
        return UAM_ERR_INVALID;
    if ((st = uam_hart_set_clock(h, mc)) != UAM_OK || (st = uam_hart_set_unit_cost(h, false)) != UAM_OK)
        return st;
    if (md->cfg->timing == UAM_MCS51_TIMING_CIP51) {   /* Timer 0/1 count system clocks / 12 */
        uam_clock *tc = uam_clock_node(m, "timer.clock", uam_machine_clock(m), 1, 12);
        return tc ? uam_device_set_clock(timer, tc) : UAM_ERR_INVALID;
    }
    return uam_device_set_clock(timer, mc);   /* Timer 0/1 count machine cycles */
}

/* A device the machine has created (NULL: its create function failed, logged). */
static uam_status made(const uam_device *d)
{
    return d ? UAM_OK : UAM_ERR_INVALID;
}

static uam_status mcs51_ref_build(uam_world *w, const uam_board_config *cfg)
{
    const char *mname = uam_board_config_option(cfg, "model");
    const mcs51_model *md = NULL;
    for (size_t i = 0; i < UAM_ARRAY_LEN(models); i++)
        if (!mname ? strcmp(models[i].name, "8052") == 0 : strcmp(models[i].name, mname) == 0)
            md = &models[i];
    if (!md) {
        uam_log(UAM_LOG_ERROR, "mcs51-ref", "model=%s: 8051, 8052 or cip51", mname);
        return UAM_ERR_INVALID;
    }
    const char *ncpu = uam_board_config_option(cfg, "cpus");
    if (ncpu && strtoul(ncpu, NULL, 0) != 1) {
        uam_log(UAM_LOG_ERROR, "mcs51-ref", "cpus=%s: an 8051 has one processor", ncpu);
        return UAM_ERR_INVALID;
    }
    if (cfg->ram_size > XDATA_DEV) {
        uam_log(UAM_LOG_ERROR, "mcs51-ref", "--ram: at most 0x%x bytes of external data RAM", XDATA_DEV);
        return UAM_ERR_INVALID;
    }

    uam_machine *m = uam_machine_new(w, "main");
    if (!m)
        return UAM_ERR_NOMEM;
    uam_status st = uam_machine_add_harts(m, &uam_isa_mcs51, 1);
    if (st != UAM_OK)
        return st;
    uam_machine_set_board_name(m, "mcs51-ref");
    uam_machine_set_reset_pc(m, 0);
    if ((st = uam_mcs51_configure(uam_machine_hart(m, 0), md->cfg)) != UAM_OK)
        return st;

    /* Program memory, erased (0xFF) until the image is loaded. */
    uint8_t *erased = malloc(md->code_size);
    if (!erased)
        return UAM_ERR_NOMEM;
    memset(erased, 0xFF, md->code_size);
    uam_space *space = uam_machine_space(m);
    st = uam_space_map_rom(space, "code", 0, md->code_size, erased, md->code_size);
    free(erased);
    if (st != UAM_OK)
        return st;
    if ((st = uam_space_map_ram(space, "xram", UAM_MCS51_XDATA_BASE, cfg->ram_size ? cfg->ram_size : XDATA_DEV))
        != UAM_OK)
        return st;

    const bool cip = md->cfg->sfrpage != 0;
    const unsigned all_pages = cip ? 16 : 1;
    uam_device *timer = uam_mcs51_timer_create(m, "timer");
    uam_device *serial = uam_mcs51_serial_create(m, "serial0", cfg->console);
    uam_device *test = uam_test_finisher_create(m, "test");
    if ((st = made(timer)) != UAM_OK || (st = made(serial)) != UAM_OK || (st = made(test)) != UAM_OK)
        return st;
    if ((st = map_sfr(m, UAM_MCS51_SFR_TCON, UAM_MCS51_TIMER_SIZE, timer, 0, 1)) != UAM_OK
        || (st = map_sfr(m, UAM_MCS51_SFR_SCON, UAM_MCS51_SERIAL_SIZE, serial, 0, 1)) != UAM_OK
        || (st = uam_space_map_device(space, test, UAM_MCS51_XDATA_BASE + XDATA_DEV, 0x10, NULL)) != UAM_OK
        || (st = uam_port_join(uam_port_of(&test->brick, "finish"),
                               uam_port_of(uam_machine_stops(m), "status"))) != UAM_OK)
        return st;
    static const char *const port_names[4] = { "p0", "p1", "p2", "p3" };
    for (unsigned i = 0; i < 4; i++) {
        uam_device *p = uam_mcs51_port_create(m, port_names[i]);
        if ((st = made(p)) != UAM_OK
            || (st = map_sfr(m, UAM_MCS51_SFR_P0 + 0x10u * i, 1, p, 0, all_pages)) != UAM_OK)
            return st;
    }
    if (cip) {
        uam_device *bank = uam_mcs51_reg_create(m, "psbank", 0x11);
        uam_device *emi = uam_mcs51_reg_create(m, "emi0cn", 0x00);
        if ((st = made(bank)) != UAM_OK || (st = made(emi)) != UAM_OK
            || (st = uam_port_join_named(m, "psbank:value", "hart0:code-bank")) != UAM_OK
            || (st = map_sfr(m, 0xB1, 1, bank, 0, all_pages)) != UAM_OK
            || (st = map_sfr(m, md->cfg->xpage, 1, emi, 0, all_pages)) != UAM_OK)
            return st;
        static const char *const hi_ports[4] = { "p4", "p5", "p6", "p7" };
        for (unsigned i = 0; i < 4; i++) {
            uam_device *p = uam_mcs51_port_create(m, hi_ports[i]);
            if ((st = made(p)) != UAM_OK
                || (st = map_sfr(m, 0xC8 + 0x10u * i, 1, p, 0x0F, 1)) != UAM_OK)
                return st;
        }
    }

    /* the timers' sources 0 .. 3 in the 8051's order, then the serial port's */
    if ((st = uam_wire_named(m, "timer:ie0", "hart0:irq0")) != UAM_OK
        || (st = uam_wire_named(m, "timer:tf0", "hart0:irq1")) != UAM_OK
        || (st = uam_wire_named(m, "timer:ie1", "hart0:irq2")) != UAM_OK
        || (st = uam_wire_named(m, "timer:tf1", "hart0:irq3")) != UAM_OK
        || (st = uam_wire_named(m, "serial0:irq", SERIAL_SOURCE)) != UAM_OK
        /* taking a timer source clears its flag */
        || (st = uam_port_join_named(m, "hart0:ack0", "timer:ie0")) != UAM_OK
        || (st = uam_port_join_named(m, "hart0:ack1", "timer:tf0")) != UAM_OK
        || (st = uam_port_join_named(m, "hart0:ack2", "timer:ie1")) != UAM_OK
        || (st = uam_port_join_named(m, "hart0:ack3", "timer:tf1")) != UAM_OK)
        return st;
    if ((st = uam_machine_add_input(m, "uart0", serial_input, serial)) != UAM_OK)
        return st;

    if (cfg->unknown_mmio != UAM_UNKNOWN_FAULT) {
        uam_device *um = uam_unknown_mmio_create(
            m, "unknown-mmio", cfg->unknown_mmio == UAM_UNKNOWN_ECHO ? UAM_UNKNOWN_POLICY_ECHO
                                                                     : UAM_UNKNOWN_POLICY_ZERO);
        if (!um)
            return UAM_ERR_INVALID;
        if ((st = uam_space_set_unmapped(space, um)) != UAM_OK)
            return st;
    }
    return clock_options(m, cfg, md, timer);
}

const uam_board uam_board_mcs51_ref = {
    .name = "mcs51-ref",
    .description = "8051 reference board (-o model=8051|8052|cip51, clock=insn|cycle|unit, osc=HZ; timers, "
                   "serial port, ports, test finisher)",
    .build = mcs51_ref_build,
};
