/*
 * test_bus_probe_6502.c - The 6502's bus schedules (REDESIGN 23.3 to 23.5, stage T3): where
 * a bus-timed 6502 hart makes each access inside its instruction, on every model (NMOS
 * 6502, 2A03, WDC W65C02S, Rockwell R65C02), interpreter and JIT alike.
 *
 * A one-hart machine on a cycle clock at the root's rate, its RAM with holes for five
 * cycle-stamping test devices (tests/boards/stamp.h: each access logged with its time):
 * "z" in the zero page (0x0080), "s" in the stack page (0x0100), "d" at 0x2000, "e" at
 * 0x20C0 (the end of d's page) and, for the vector cases, "v" over the vectors (0xFFC0),
 * every one 0x40 bytes; a general-purpose timer at 0x3000 (its line IRQ 1) and d's line
 * IRQ 2; the devices on the hart's clock. What is checked:
 *
 *   - the probes: an instruction of every addressing mode and class (reads, stores,
 *     read-modify-writes, the NMOS undocumented ones, the 65C02's own, the stack, jumps,
 *     BRK, decimal arithmetic), one at a time from a fresh machine: the device accesses it
 *     makes, each at its cycle, and the instruction's cycles. Each probe's figures are
 *     worked out by hand below from the processors' documentation (the addressing-mode
 *     summaries of the MOS programming manual's appendix for the NMOS parts; the W65C02S
 *     data sheet's addressing-mode table and its table of the 65C02's differences, which
 *     the Rockwell part shares, for the CMOS ones), not taken from a run. On a hart
 *     without bus timing the same probe makes every access but the dropped ones at its
 *     instruction's end (the hart as it was before T3);
 *   - the timer read on the ISA: a timer armed by a store expires inside a later
 *     instruction; a read at or after the expiry sees it, one before does not;
 *   - the sample point: a line that rises in an instruction's last cycle is taken one
 *     instruction later, one that rises before it at the boundary, by a timer due at each
 *     cycle and by device writes; with the 6502's own latency after CLI, SEI and PLP,
 *     which adds up with a hold only where both apply; a waiting 65C02 (WAI) never held;
 *   - cuts: a loop of device accesses, page crossings and timer interrupts stopped by the
 *     time limit at every tick (no access past it), run on, and from a snapshot there
 *     restored on a fresh machine and run on: the whole run's end and log every time;
 *   - the board: 6502-test's bus=1 places the brick, without it the hart has none.
 *
 * The rule for the cycle numbers: cycle 0 is the opcode fetch; an access "at cycle k" is
 * made at the instruction's start plus k. Cycles that fetch (the operand bytes, the reads
 * of the next byte by implied and branch instructions, the 65C02's reads of the
 * instruction's last byte in its internal cycles) are not accesses, nor is the read of the
 * stack in the cycle S is incremented in (not lifted, REDESIGN 23.19 T3, departure 2). In
 * a probe's list, R and W are accesses that every hart makes, r a read only a bus-timed
 * hart makes (a dummy read: the processor drops its value).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/bus.h"
#include "uam/clock.h"
#include "uam/dev/gptimer.h"
#include "uam/isa/m6502.h"
#include "uam/snapshot.h"
#include "uam/world.h"

#include "stamp.h"
#include "test_boards.h"

static int n_checks, n_failed;
static bool jit_on;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            if (n_failed < 200) {                                          \
                fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__,   \
                        jit_on ? "jit" : "interpreter");                   \
                fprintf(stderr, __VA_ARGS__);                              \
                fputc('\n', stderr);                                       \
            }                                                              \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

typedef enum { MD_NMOS, MD_2A03, MD_W65, MD_R65, N_MODELS } model_id;
static const uam_m6502_config *const model_cfg[N_MODELS] = {
    &uam_m6502_nmos, &uam_m6502_2a03, &uam_m6502_w65c02, &uam_m6502_r65c02,
};
static bool is_cmos(model_id m) { return m >= MD_W65; }

/* ---- the rig -------------------------------------------------------------------------- */

enum { DV_Z, DV_S, DV_D, DV_E, DV_V, N_DEV };
static const char dev_letter[] = "zsdev";
static const uint16_t dev_base[N_DEV] = { 0x0080, 0x0100, 0x2000, 0x20C0, 0xFFC0 };
#define TIMER_BASE 0x3000u

typedef struct rig {
    uam_machine *m;
    uam_hart    *h;
    uam_device  *dev[N_DEV];   /* NULL: RAM there */
    uam_device  *timer;
} rig;

static void put(uam_machine *m, uint16_t a, const uint8_t *b, size_t n)
{
    uam_bus_load_bytes(uam_machine_bus(m), a, b, n);
}
static uint8_t peek8(uam_machine *m, uint16_t a)
{
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(m), a, 1, UAM_ACC_LE | UAM_ACC_DEBUG, &v);
    return (uint8_t)v;
}
static uint64_t reg(uam_hart *h, const char *n)
{
    uint64_t v = 0;
    uam_hart_reg_read(h, n, &v);
    return v;
}

/* A machine: model md, bus timing or not, the vector device or RAM over the vectors. */
static rig rig_new(model_id md, bool bus, bool vec)
{
    rig g = { 0 };
    g.m = tm_new(&uam_isa_m6502);
    if (!g.m)
        exit(1);
    g.h = uam_machine_hart(g.m, 0);
    CHECK(uam_m6502_configure(g.h, model_cfg[md]) == UAM_OK, "configure");
    uam_clock *root = uam_machine_clock(g.m);
    CHECK(uam_clock_set_hz(root, 1000000) == UAM_OK, "the clock");
    uam_clock *hc = uam_cycle_clock(g.m, "hart0.clock", root, 1, 1);
    CHECK(hc && uam_hart_set_clock(g.h, hc) == UAM_OK && uam_hart_set_unit_cost(g.h, false) == UAM_OK,
          "the hart on a cycle clock");
    CHECK(uam_hart_set_bus_timing(g.h, bus) == UAM_OK, "bus timing %d", bus);
    uam_space *sp = uam_machine_space(g.m);
    /* RAM around the devices' windows and the timer's */
    static const uint32_t ram[][2] = {
        { 0x0000, 0x0080 }, { 0x00C0, 0x0100 }, { 0x0140, 0x2000 }, { 0x2040, 0x20C0 },
        { 0x2100, 0x3000 }, { 0x3010, 0xFFC0 },
    };
    static const char *const ram_name[] = { "ram0", "ram1", "ram2", "ram3", "ram4", "ram5" };
    for (size_t i = 0; i < UAM_ARRAY_LEN(ram); i++)
        CHECK(uam_space_map_ram(sp, ram_name[i], ram[i][0], ram[i][1] - ram[i][0]) == UAM_OK, "RAM %zu", i);
    if (!vec)
        CHECK(uam_space_map_ram(sp, "ramv", 0xFFC0, 0x40) == UAM_OK, "RAM under the vectors");
    for (unsigned d = 0; d < N_DEV; d++) {
        if (d == DV_V && !vec)
            continue;
        static const char *const dev_name[N_DEV] = { "stamp-z", "stamp-s", "stamp-d", "stamp-e", "stamp-v" };
        g.dev[d] = test_stamp_create(g.m, dev_name[d]);
        CHECK(g.dev[d] && uam_space_map_device(sp, g.dev[d], dev_base[d], TEST_STAMP_SIZE, NULL) == UAM_OK
              && uam_device_set_clock(g.dev[d], hc) == UAM_OK, "device %c", dev_letter[d]);
    }
    g.timer = uam_gptimer_create(g.m, "timer");
    CHECK(g.timer && uam_space_map_device(sp, g.timer, TIMER_BASE, UAM_GPTIMER_SIZE, NULL) == UAM_OK
          && uam_device_set_clock(g.timer, hc) == UAM_OK
          && uam_wire_named(g.m, "timer:irq", "hart0:irq1") == UAM_OK
          && uam_wire_named(g.m, "stamp-d:irq", "hart0:irq2") == UAM_OK, "the timer and the lines");
    tm_seal_at(g.m, 0x0400);
    if (jit_on)
        CHECK(uam_machine_set_jit(g.m, true), "the JIT");
    /* the IRQ vector at 0x0600 when RAM holds it; the logs from here */
    const uint8_t v[6] = { 0x00, 0x06, 0x00, 0x04, 0x00, 0x06 };
    if (!vec)
        put(g.m, 0xFFFA, v, 6);
    for (unsigned d = 0; d < N_DEV; d++)
        if (g.dev[d])
            test_stamp_clear(g.dev[d]);
    uam_hart_set_pc(g.h, 0x0400);
    return g;
}

static void rig_free(rig *g)
{
    tm_free(g->m);
    g->m = NULL;
}

/* An access seen by a device: its time, kind, device and offset. */
typedef struct acc { uint64_t t; bool w; uint8_t dev; uint16_t off; uint64_t val; } acc;

static int acc_cmp(const void *a, const void *b)
{
    const acc *x = a, *y = b;
    if (x->t != y->t) return x->t < y->t ? -1 : 1;
    if (x->dev != y->dev) return x->dev - y->dev;
    if (x->off != y->off) return x->off - y->off;
    return (int)x->w - (int)y->w;
}

/* Every device's log, merged in time order (at one time: by device, offset, kind). */
static size_t gather(const rig *g, acc *out, size_t max)
{
    size_t n = 0;
    for (unsigned d = 0; d < N_DEV; d++) {
        if (!g->dev[d])
            continue;
        size_t k;
        const test_stamp_entry *e = test_stamp_log(g->dev[d], &k, NULL);
        for (size_t i = 0; i < k && n < max; i++)
            out[n++] = (acc){ e[i].time, e[i].write, (uint8_t)d, e[i].off, e[i].value };
    }
    qsort(out, n, sizeof(*out), acc_cmp);
    return n;
}

/* ---- the probes ------------------------------------------------------------------------- */

/* A probe: one instruction from a state, and what it does on each model: NULL where the
 * opcode is another instruction there and not probed; c applies to both 65C02s unless w
 * (W65C02S) or r (R65C02) differs. An expectation: tokens "Kdoo@c" (K: R or W an access
 * every hart makes, r a read only a bus-timed hart makes; d the device's letter; oo the
 * offset in it, hex; c the cycle) and "=N", the instruction's cycles. */
typedef struct probe {
    const char *what;
    uint8_t     code[3];
    uint8_t     x, y, s, p;
    uint16_t    ptr10, ptrcc;   /* the zero-page pointers at 0x10 and 0xCC */
    bool        vec;
    const char *n, *c, *w, *r;
} probe;

#define S0 0xF0   /* a stack in RAM */
#define PI 0x04   /* I set: no interrupt */

static const probe probes[] = {
    /* ---- reads. The NMOS summaries: zp: T2 the data; zp,X: T2 a read of the base (the
     * index added), T3 the data; abs: T3; abs,X: T3 a read at the base's high byte and the
     * indexed low byte (the data when no page is crossed), and on a crossing T4 the data
     * (one more cycle); (zp,X): T2 the base read, T3 T4 the pointer, T5 the data; (zp),Y:
     * T2 T3 the pointer, T4 the read in the pointer's page, on a crossing T5 the data.
     * The 65C02 table: the same data cycles; its index cycles read the operand byte and
     * its crossing cycle the instruction's last byte (fetches), so no dummy read reaches
     * a device. */
    { "LDA zp", { 0xA5, 0x85 }, 0, 0, S0, PI, 0, 0, false, "Rz05@2 =3", "Rz05@2 =3", NULL, NULL },
    { "LDA zp,X", { 0xB5, 0x82 }, 3, 0, S0, PI, 0, 0, false, "rz02@2 Rz05@3 =4", "Rz05@3 =4", NULL, NULL },
    { "LDA abs", { 0xAD, 0x05, 0x20 }, 0, 0, S0, PI, 0, 0, false, "Rd05@3 =4", "Rd05@3 =4", NULL, NULL },
    { "LDA abs,X, no crossing", { 0xBD, 0x02, 0x20 }, 3, 0, S0, PI, 0, 0, false, "Rd05@3 =4", "Rd05@3 =4",
      NULL, NULL },
    /* 0x20F0 + 0x20 = 0x2110 (RAM): the NMOS read at 0x2010 is the device's +0x10 */
    { "LDA abs,X, crossing, the wrong page's read in the device", { 0xBD, 0xF0, 0x20 }, 0x20, 0, S0, PI, 0, 0,
      false, "rd10@3 =5", "=5", NULL, NULL },
    /* 0x1FF0 + 0x15 = 0x2005: the read at 0x1F05 is RAM, the data at T4 */
    { "LDA abs,X, crossing into the device", { 0xBD, 0xF0, 0x1F }, 0x15, 0, S0, PI, 0, 0, false, "Rd05@4 =5",
      "Rd05@4 =5", NULL, NULL },
    { "LDA abs,Y, crossing, the wrong page's read in the device", { 0xB9, 0xF0, 0x20 }, 0, 0x20, S0, PI, 0, 0,
      false, "rd10@3 =5", "=5", NULL, NULL },
    /* (0xBC + 0x10) & 0xFF = 0xCC: the base read at 0xBC is z's +0x3C */
    { "LDA (zp,X), the base in the device", { 0xA1, 0xBC }, 0x10, 0, S0, PI, 0, 0x2006, false,
      "rz3c@2 Rd06@5 =6", "Rd06@5 =6", NULL, NULL },
    /* the pointer from z (bytes the times 3 and 4: 0x0403, RAM) */
    { "LDA (zp,X), the pointer in the device", { 0xA1, 0x80 }, 0, 0, S0, PI, 0, 0, false,
      "rz00@2 Rz00@3 Rz01@4 =6", "Rz00@3 Rz01@4 =6", NULL, NULL },
    { "LDA (zp),Y, no crossing", { 0xB1, 0x10 }, 0, 5, S0, PI, 0x2000, 0, false, "Rd05@4 =5", "Rd05@4 =5",
      NULL, NULL },
    { "LDA (zp),Y, crossing, the wrong page's read in the device", { 0xB1, 0x10 }, 0, 0x20, S0, PI, 0x20F0, 0,
      false, "rd10@4 =6", "=6", NULL, NULL },
    { "LDA (zp),Y, crossing into the device", { 0xB1, 0x10 }, 0, 0x15, S0, PI, 0x1FF0, 0, false, "Rd05@5 =6",
      "Rd05@5 =6", NULL, NULL },
    /* the pointer from z (bytes the times 2 and 3: 0x0302, RAM) */
    { "LDA (zp),Y, the pointer in the device", { 0xB1, 0x80 }, 0, 0, S0, PI, 0, 0, false,
      "Rz00@2 Rz01@3 =5", "Rz00@2 Rz01@3 =5", NULL, NULL },
    /* 65C02 (zp): T2 T3 the pointer, T4 the data (the NMOS 0xB2 is a JAM) */
    { "LDA (zp)", { 0xB2, 0x10 }, 0, 0, S0, PI, 0x2005, 0, false, NULL, "Rd05@4 =5", NULL, NULL },
    { "LDX zp,Y", { 0xB6, 0x82 }, 0, 3, S0, PI, 0, 0, false, "rz02@2 Rz05@3 =4", "Rz05@3 =4", NULL, NULL },
    { "LDX abs,Y, crossing, the wrong page's read in the device", { 0xBE, 0xF0, 0x20 }, 0, 0x20, S0, PI, 0, 0,
      false, "rd10@3 =5", "=5", NULL, NULL },
    /* decimal ADC: the 65C02's one more cycle after the data (D set; the 2A03 has no
     * decimal mode and the NMOS none of the cycle) */
    { "ADC abs, decimal", { 0x6D, 0x05, 0x20 }, 0, 0, S0, 0x0C, 0, 0, false, "Rd05@3 =4", "Rd05@3 =5", NULL,
      NULL },
    { "ADC (zp),Y, decimal, crossing into the device", { 0x71, 0x10 }, 0, 0x15, S0, 0x0C, 0x1FF0, 0, false,
      "Rd05@5 =6", "Rd05@5 =7", NULL, NULL },
    { "SBC zp,X, decimal", { 0xF5, 0x82 }, 3, 0, S0, 0x0C, 0, 0, false, "rz02@2 Rz05@3 =4", "Rz05@3 =5", NULL,
      NULL },
    { "BIT abs", { 0x2C, 0x05, 0x20 }, 0, 0, S0, PI, 0, 0, false, "Rd05@3 =4", "Rd05@3 =4", NULL, NULL },
    /* 0x34: the NMOS NOP zp,X (reads, as a read in its mode), the 65C02's BIT zp,X */
    { "NOP zp,X (NMOS) / BIT zp,X (65C02)", { 0x34, 0x82 }, 3, 0, S0, PI, 0, 0, false, "rz02@2 Rz05@3 =4",
      "Rz05@3 =4", NULL, NULL },
    /* 0x3C: NOP abs,X / BIT abs,X, crossing into the device */
    { "NOP abs,X (NMOS) / BIT abs,X (65C02)", { 0x3C, 0xF0, 0x1F }, 0x15, 0, S0, PI, 0, 0, false, "Rd05@4 =5",
      "Rd05@4 =5", NULL, NULL },
    /* 0x44: the NMOS NOP zp reads; the 65C02's NOP of 3 cycles reads nothing here (the
     * lifter models it as making no access) */
    { "NOP zp (0x44)", { 0x44, 0x85 }, 0, 0, S0, PI, 0, 0, false, "Rz05@2 =3", "=3", NULL, NULL },
    { "NOP abs,X (NMOS) / NOP abs (65C02), 0xDC", { 0xDC, 0x05, 0x20 }, 0, 0, S0, PI, 0, 0, false, "Rd05@3 =4",
      "=4", NULL, NULL },
    { "NOP zp,X (0x54)", { 0x54, 0x82 }, 3, 0, S0, PI, 0, 0, false, "rz02@2 Rz05@3 =4", "=4", NULL, NULL },
    { "LAX abs,Y, crossing, the wrong page's read in the device", { 0xBF, 0xF0, 0x20 }, 0, 0x20, S0, PI, 0, 0,
      false, "rd10@3 =5", NULL, NULL, NULL },
    { "LAX (zp,X), the base in the device", { 0xA3, 0xBC }, 0x10, 0, S0, PI, 0, 0x2006, false,
      "rz3c@2 Rd06@5 =6", NULL, NULL, NULL },
    { "LAS abs,Y", { 0xBB, 0x02, 0x20 }, 0, 3, S0, PI, 0, 0, false, "Rd05@3 =4", NULL, NULL, NULL },

    /* ---- stores. NMOS: zp T2; zp,X T2 the base read, T3 the write; abs T3; abs,X and
     * abs,Y T3 the read at the base's page (always: the store waits for the high byte),
     * T4 the write; (zp,X) T5; (zp),Y T2 T3 the pointer, T4 the read in its page, T5 the
     * write. 65C02: the same write cycles, the reads before them fetches. */
    { "STA zp", { 0x85, 0x85 }, 0, 0, S0, PI, 0, 0, false, "Wz05@2 =3", "Wz05@2 =3", NULL, NULL },
    { "STA zp,X", { 0x95, 0x82 }, 3, 0, S0, PI, 0, 0, false, "rz02@2 Wz05@3 =4", "Wz05@3 =4", NULL, NULL },
    { "STA abs", { 0x8D, 0x05, 0x20 }, 0, 0, S0, PI, 0, 0, false, "Wd05@3 =4", "Wd05@3 =4", NULL, NULL },
    { "STA abs,X, no crossing", { 0x9D, 0x02, 0x20 }, 3, 0, S0, PI, 0, 0, false, "rd05@3 Wd05@4 =5",
      "Wd05@4 =5", NULL, NULL },
    { "STA abs,X, crossing, the wrong page's read in the device", { 0x9D, 0xF0, 0x20 }, 0x20, 0, S0, PI, 0, 0,
      false, "rd10@3 =5", "=5", NULL, NULL },
    { "STA abs,X, crossing into the device", { 0x9D, 0xF0, 0x1F }, 0x15, 0, S0, PI, 0, 0, false, "Wd05@4 =5",
      "Wd05@4 =5", NULL, NULL },
    { "STA abs,Y, no crossing", { 0x99, 0x02, 0x20 }, 0, 3, S0, PI, 0, 0, false, "rd05@3 Wd05@4 =5",
      "Wd05@4 =5", NULL, NULL },
    { "STA (zp,X), the base in the device", { 0x81, 0xBC }, 0x10, 0, S0, PI, 0, 0x2006, false,
      "rz3c@2 Wd06@5 =6", "Wd06@5 =6", NULL, NULL },
    { "STA (zp),Y, no crossing", { 0x91, 0x10 }, 0, 5, S0, PI, 0x2000, 0, false, "rd05@4 Wd05@5 =6",
      "Wd05@5 =6", NULL, NULL },
    { "STA (zp),Y, crossing, the wrong page's read in the device", { 0x91, 0x10 }, 0, 0x20, S0, PI, 0x20F0, 0,
      false, "rd10@4 =6", "=6", NULL, NULL },
    { "STA (zp)", { 0x92, 0x10 }, 0, 0, S0, PI, 0x2005, 0, false, NULL, "Wd05@4 =5", NULL, NULL },
    { "STX zp,Y", { 0x96, 0x82 }, 0, 3, S0, PI, 0, 0, false, "rz02@2 Wz05@3 =4", "Wz05@3 =4", NULL, NULL },
    { "STY zp,X", { 0x94, 0x82 }, 3, 0, S0, PI, 0, 0, false, "rz02@2 Wz05@3 =4", "Wz05@3 =4", NULL, NULL },
    { "STZ zp", { 0x64, 0x85 }, 0, 0, S0, PI, 0, 0, false, NULL, "Wz05@2 =3", NULL, NULL },
    /* 0x9E: the 65C02's STZ abs,X; the NMOS SHX abs,Y (Y = 0: 0x2002, the read there) */
    { "SHX abs,Y (NMOS) / STZ abs,X (65C02)", { 0x9E, 0x02, 0x20 }, 3, 0, S0, PI, 0, 0, false,
      "rd02@3 Wd02@4 =5", "Wd05@4 =5", NULL, NULL },
    /* 0x9C: the NMOS SHY abs,X, the 65C02's STZ abs */
    { "SHY abs,X (NMOS) / STZ abs (65C02)", { 0x9C, 0x02, 0x20 }, 3, 0, S0, PI, 0, 0, false,
      "rd05@3 Wd05@4 =5", "Wd02@3 =4", NULL, NULL },
    { "SAX zp,Y", { 0x97, 0x82 }, 0, 3, S0, PI, 0, 0, false, "rz02@2 Wz05@3 =4", NULL, NULL, NULL },
    /* 0x93, 0x9B: on a 65C02 one-cycle NOPs */
    { "SHA (zp),Y", { 0x93, 0x10 }, 0, 5, S0, PI, 0x2000, 0, false, "rd05@4 Wd05@5 =6", "=1", NULL, NULL },
    { "TAS abs,Y", { 0x9B, 0x02, 0x20 }, 0, 3, S0, PI, 0, 0, false, "rd05@3 Wd05@4 =5", "=1", NULL, NULL },

    /* ---- read-modify-writes. NMOS: the data read, the unmodified byte written back, the
     * result written, in the last three cycles (zp 2 3 4; zp,X 3 4 5 after the base read;
     * abs 3 4 5; abs,X 4 5 6 after the read in the base's page at 3; (zp,X) and (zp),Y 5
     * 6 7). The 65C02: "two read and one write cycle": the middle one a second read of the
     * effective address; abs,X 7 cycles on the Rockwell part (data 4 5 6), the W65C02S's
     * 6 in one page (data 3 4 5) and 7 across. */
    { "INC zp", { 0xE6, 0x85 }, 0, 0, S0, PI, 0, 0, false, "Rz05@2 Wz05@3 Wz05@4 =5",
      "Rz05@2 rz05@3 Wz05@4 =5", NULL, NULL },
    { "INC zp,X", { 0xF6, 0x82 }, 3, 0, S0, PI, 0, 0, false, "rz02@2 Rz05@3 Wz05@4 Wz05@5 =6",
      "Rz05@3 rz05@4 Wz05@5 =6", NULL, NULL },
    { "INC abs", { 0xEE, 0x05, 0x20 }, 0, 0, S0, PI, 0, 0, false, "Rd05@3 Wd05@4 Wd05@5 =6",
      "Rd05@3 rd05@4 Wd05@5 =6", NULL, NULL },
    { "ASL abs", { 0x0E, 0x05, 0x20 }, 0, 0, S0, PI, 0, 0, false, "Rd05@3 Wd05@4 Wd05@5 =6",
      "Rd05@3 rd05@4 Wd05@5 =6", NULL, NULL },
    { "INC abs,X, no crossing", { 0xFE, 0x02, 0x20 }, 3, 0, S0, PI, 0, 0, false,
      "rd05@3 Rd05@4 Wd05@5 Wd05@6 =7", NULL, "Rd05@3 rd05@4 Wd05@5 =6", "Rd05@4 rd05@5 Wd05@6 =7" },
    { "INC abs,X, crossing into the device", { 0xFE, 0xF0, 0x1F }, 0x15, 0, S0, PI, 0, 0, false,
      "Rd05@4 Wd05@5 Wd05@6 =7", "Rd05@4 rd05@5 Wd05@6 =7", NULL, NULL },
    { "INC abs,X, crossing, the wrong page's read in the device", { 0xFE, 0xF0, 0x20 }, 0x20, 0, S0, PI, 0, 0,
      false, "rd10@3 =7", "=7", NULL, NULL },
    { "ROR abs,X, no crossing", { 0x7E, 0x02, 0x20 }, 3, 0, S0, PI, 0, 0, false,
      "rd05@3 Rd05@4 Wd05@5 Wd05@6 =7", NULL, "Rd05@3 rd05@4 Wd05@5 =6", "Rd05@4 rd05@5 Wd05@6 =7" },
    /* the NMOS combined instructions (on a 65C02 one-cycle NOPs) */
    { "DCP (zp),Y, no crossing", { 0xD3, 0x10 }, 0, 5, S0, PI, 0x2000, 0, false,
      "rd05@4 Rd05@5 Wd05@6 Wd05@7 =8", "=1", NULL, NULL },
    { "ISC (zp,X), the base in the device", { 0xE3, 0xBC }, 0x10, 0, S0, PI, 0, 0x2006, false,
      "rz3c@2 Rd06@5 Wd06@6 Wd06@7 =8", "=1", NULL, NULL },
    { "SLO abs,Y, crossing, the wrong page's read in the device", { 0x1B, 0xF0, 0x20 }, 0, 0x20, S0, PI, 0, 0,
      false, "rd10@3 =7", "=1", NULL, NULL },
    /* 0x77: the NMOS RRA zp,X; the 65C02's RMB7 zp (a read-modify-write of the zero page) */
    { "RRA zp,X (NMOS) / RMB7 zp (65C02)", { 0x77, 0x82 }, 3, 0, S0, PI, 0, 0, false,
      "rz02@2 Rz05@3 Wz05@4 Wz05@5 =6", "Rz02@2 rz02@3 Wz02@4 =5", NULL, NULL },
    /* 0x0C: the NMOS NOP abs, the 65C02's TSB abs */
    { "NOP abs (NMOS) / TSB abs (65C02)", { 0x0C, 0x05, 0x20 }, 0, 0, S0, PI, 0, 0, false, "Rd05@3 =4",
      "Rd05@3 rd05@4 Wd05@5 =6", NULL, NULL },
    /* 0x14: the NMOS NOP zp,X (X = 0: the base read and the data at 0x85), the 65C02's
     * TRB zp */
    { "NOP zp,X (NMOS) / TRB zp (65C02)", { 0x14, 0x85 }, 0, 0, S0, PI, 0, 0, false, "rz05@2 Rz05@3 =4",
      "Rz05@2 rz05@3 Wz05@4 =5", NULL, NULL },
    /* 0x87: the NMOS SAX zp, the 65C02's SMB0 zp */
    { "SAX zp (NMOS) / SMB0 zp (65C02)", { 0x87, 0x85 }, 0, 0, S0, PI, 0, 0, false, "Wz05@2 =3",
      "Rz05@2 rz05@3 Wz05@4 =5", NULL, NULL },
    { "INC A (65C02) / NOP (NMOS)", { 0x1A }, 0, 0, S0, PI, 0, 0, false, "=2", "=2", NULL, NULL },

    /* ---- the stack, jumps and BRK. The summaries: PHA, PHP T2 the push; PLA, PLP T3 the
     * pull (T2 reads the stack at S: not lifted); JSR T3 T4 the pushes of the return
     * address's high and low bytes (T2 the stack read: not lifted); RTS T3 T4 the pulls;
     * RTI T3 T4 T5 (P, then the pc); BRK T2 T3 T4 the pushes, T5 T6 the vector; JMP (abs)
     * T3 T4 the pointer (NMOS, its high byte from the start of the pointer's page), on the
     * 65C02 one cycle more before them, T4 T5, across a page; JMP (abs,X) T4 T5 after the
     * cycle X is added in. */
    { "PHA", { 0x48 }, 0, 0, 0x20, PI, 0, 0, false, "Ws20@2 =3", "Ws20@2 =3", NULL, NULL },
    { "PHP", { 0x08 }, 0, 0, 0x20, PI, 0, 0, false, "Ws20@2 =3", "Ws20@2 =3", NULL, NULL },
    { "PLA", { 0x68 }, 0, 0, 0x1F, PI, 0, 0, false, "Rs20@3 =4", "Rs20@3 =4", NULL, NULL },
    { "PLP", { 0x28 }, 0, 0, 0x1F, PI, 0, 0, false, "Rs20@3 =4", "Rs20@3 =4", NULL, NULL },
    { "PHX (65C02) / NOP (NMOS)", { 0xDA }, 0, 0, 0x20, PI, 0, 0, false, "=2", "Ws20@2 =3", NULL, NULL },
    { "PLY (65C02) / NOP (NMOS)", { 0x7A }, 0, 0, 0x1F, PI, 0, 0, false, "=2", "Rs20@3 =4", NULL, NULL },
    { "JSR", { 0x20, 0x00, 0x05 }, 0, 0, 0x20, PI, 0, 0, false, "Ws20@3 Ws1f@4 =6", "Ws20@3 Ws1f@4 =6", NULL,
      NULL },
    { "RTS", { 0x60 }, 0, 0, 0x1E, PI, 0, 0, false, "Rs1f@3 Rs20@4 =6", "Rs1f@3 Rs20@4 =6", NULL, NULL },
    { "RTI", { 0x40 }, 0, 0, 0x1D, PI, 0, 0, false, "Rs1e@3 Rs1f@4 Rs20@5 =6", "Rs1e@3 Rs1f@4 Rs20@5 =6", NULL,
      NULL },
    { "BRK", { 0x00, 0x00 }, 0, 0, 0x20, PI, 0, 0, true, "Ws20@2 Ws1f@3 Ws1e@4 Rv3e@5 Rv3f@6 =7",
      "Ws20@2 Ws1f@3 Ws1e@4 Rv3e@5 Rv3f@6 =7", NULL, NULL },
    { "JMP (abs)", { 0x6C, 0x00, 0x20 }, 0, 0, S0, PI, 0, 0, false, "Rd00@3 Rd01@4 =5", "Rd00@4 Rd01@5 =6",
      NULL, NULL },
    /* the pointer at 0x20FF (e's +0x3F): the NMOS takes its high byte from 0x2000 (d), the
     * 65C02 from 0x2100 (RAM) */
    { "JMP (abs), the pointer across a page", { 0x6C, 0xFF, 0x20 }, 0, 0, S0, PI, 0, 0, false,
      "Re3f@3 Rd00@4 =5", "Re3f@4 =6", NULL, NULL },
    /* 0x7C: the 65C02's JMP (abs,X) (0x1FFE + 2); the NMOS NOP abs,X crossing into d */
    { "JMP (abs,X) (65C02) / NOP abs,X (NMOS)", { 0x7C, 0xFE, 0x1F }, 2, 0, S0, PI, 0, 0, false, "Rd00@4 =5",
      "Rd00@4 Rd01@5 =6", NULL, NULL },
    /* 0x0F: the 65C02's BBR0 zp (T2 the zero-page read; the byte read is its time, 2,
     * bit 0 clear: taken, one more cycle; without bus timing the read is at the end of
     * the 5 cycles, 5, bit 0 set: not taken), "=A/B" the cycles with bus timing and
     * without; the NMOS SLO abs (0x0285, RAM) */
    { "BBR0 zp (65C02) / SLO abs (NMOS)", { 0x0F, 0x85, 0x02 }, 0, 0, S0, PI, 0, 0, false, "=6", "Rz05@2 =6/5",
      NULL, NULL },
    { "BNE, taken", { 0xD0, 0x10 }, 0, 0, S0, PI, 0, 0, false, "=3", "=3", NULL, NULL },
    { "BEQ, not taken", { 0xF0, 0x10 }, 0, 0, S0, PI, 0, 0, false, "=2", "=2", NULL, NULL },
};

typedef struct tok { char k; uint8_t dev; uint16_t off; unsigned cyc; } tok;

/* An expectation's accesses (n of them) and its cycles (with bus timing or without). */
static unsigned parse(const char *s, tok *t, unsigned *n, bool bus)
{
    unsigned cycles = 0;
    *n = 0;
    while (*s) {
        while (*s == ' ')
            s++;
        if (!*s)
            break;
        if (*s == '=') {
            cycles = (unsigned)strtoul(s + 1, (char **)&s, 10);
            if (*s == '/') {
                const unsigned plain = (unsigned)strtoul(s + 1, (char **)&s, 10);
                if (!bus)
                    cycles = plain;
            }
            continue;
        }
        tok k = { .k = s[0] };
        const char *d = strchr(dev_letter, s[1]);
        k.dev = (uint8_t)(d ? d - dev_letter : 0);
        char hex[3] = { s[2], s[3], 0 };
        k.off = (uint16_t)strtoul(hex, NULL, 16);
        k.cyc = (unsigned)strtoul(s + 5, (char **)&s, 10);
        t[(*n)++] = k;
    }
    return cycles;
}

static const char *expect_of(const probe *p, model_id md)
{
    if (!is_cmos(md))
        return p->n;
    if (md == MD_W65 && p->w)
        return p->w;
    if (md == MD_R65 && p->r)
        return p->r;
    return p->c;
}

static const char *const model_name[N_MODELS] = { "nmos", "2a03", "w65c02", "r65c02" };

/* A probe's log on the interpreter and the JIT, kept for the comparison. */
#define MAX_ACC 64
static acc logs[2][MAX_ACC];
static size_t nlogs[2];

static void run_probe(const probe *p, model_id md, bool bus)
{
    const char *want = expect_of(p, md);
    if (!want)
        return;
    tok tk[16];
    unsigned nt;
    const unsigned cycles = parse(want, tk, &nt, bus);
    for (int j = 0; j < 2; j++) {
        jit_on = j;
        rig g = rig_new(md, bus, p->vec);
        put(g.m, 0x0400, p->code, 3);
        const uint8_t z10[2] = { (uint8_t)p->ptr10, (uint8_t)(p->ptr10 >> 8) };
        const uint8_t zcc[2] = { (uint8_t)p->ptrcc, (uint8_t)(p->ptrcc >> 8) };
        put(g.m, 0x10, z10, 2);
        put(g.m, 0xCC, zcc, 2);
        uam_hart_reg_write(g.h, "a", 0x5A);
        uam_hart_reg_write(g.h, "x", p->x);
        uam_hart_reg_write(g.h, "y", p->y);
        uam_hart_reg_write(g.h, "sp", p->s);
        uam_hart_reg_write(g.h, "p", p->p);
        const uint64_t c0 = uam_hart_cycles(g.h);
        CHECK(c0 == 0, "%s on %s: starts at cycle 0 (%llu)", p->what, model_name[md], ULL(c0));
        const uam_stop_reason why = uam_machine_run(g.m, 1);
        const uint64_t dc = uam_hart_cycles(g.h) - c0;
        CHECK(uam_hart_icount(g.h) == 1, "%s on %s: one instruction (%s)", p->what, model_name[md],
              uam_stop_reason_str(why));
        CHECK(dc == cycles, "%s on %s%s: %llu cycles, want %u", p->what, model_name[md], bus ? "" : " (no bus timing)",
              ULL(dc), cycles);
        acc *a = logs[j];
        const size_t n = nlogs[j] = gather(&g, a, MAX_ACC);
        /* what the hart is to make: every access with a bus-timed hart (at its cycle),
         * without the dummy reads and at the instruction's end without */
        acc w[16];
        unsigned nw = 0;
        for (unsigned i = 0; i < nt; i++) {
            if (!bus && tk[i].k == 'r')
                continue;
            w[nw++] = (acc){ c0 + (bus ? tk[i].cyc : cycles), tk[i].k == 'W', tk[i].dev, tk[i].off, 0 };
        }
        qsort(w, nw, sizeof(*w), acc_cmp);
        bool same = n == nw;
        for (size_t i = 0; same && i < n; i++)
            same = a[i].t == w[i].t && a[i].w == w[i].w && a[i].dev == w[i].dev && a[i].off == w[i].off;
        char got[256] = "";
        size_t o = 0;
        for (size_t i = 0; i < n && o < sizeof(got) - 16; i++)
            o += (size_t)snprintf(got + o, sizeof(got) - o, "%c%c%02x@%llu ", a[i].w ? 'W' : 'R',
                                  dev_letter[a[i].dev], a[i].off, ULL(a[i].t - c0));
        CHECK(same, "%s on %s%s: the accesses %s, want %s", p->what, model_name[md],
              bus ? "" : " (no bus timing)", got, want);
        if (jit_on) {
            uam_exec_stats st;
            uam_hart_get_stats(g.h, &st);
            CHECK(st.blocks_native > 0, "%s on %s: native", p->what, model_name[md]);
        }
        rig_free(&g);
    }
    jit_on = false;
    bool same = nlogs[0] == nlogs[1];
    for (size_t i = 0; same && i < nlogs[0]; i++)
        same = !acc_cmp(&logs[0][i], &logs[1][i]) && logs[0][i].val == logs[1][i].val;
    CHECK(same, "%s on %s%s: the interpreter's accesses are the JIT's", p->what, model_name[md],
          bus ? "" : " (no bus timing)");
}

static void test_probes(void)
{
    for (unsigned md = 0; md < N_MODELS; md++)
        for (size_t i = 0; i < UAM_ARRAY_LEN(probes); i++)
            for (int bus = 1; bus >= 0; bus--)
                run_probe(&probes[i], (model_id)md, bus);
}

/* ---- the timer read ------------------------------------------------------------------- */

/* LDA #L; STA $3008 (LOAD's low byte); LDA #1; STA $3000 (CTRL = EN): the write at cycle
 * 11 (STA abs writes at T3: 2 + 3 + 2 + 3 + 1, the instructions 2, 4, 2, 4 cycles), the
 * timer due at 11 + L. Then LDA, LDX, LDY of STATUS (0x3004), reads at 15, 19 and 23: each
 * sees the expiry iff it is at or after it. Without bus timing the write is at the STA's
 * end (12, due at 12 + L), the reads at the ends (16, 20, 24), and a timer fires only at a
 * boundary: a read sees the expiry iff it was due by its instruction's start (12, 16, 20). */
static void test_timer_read(void)
{
    for (unsigned md = 0; md < N_MODELS; md++)
        for (int bus = 1; bus >= 0; bus--)
            for (unsigned L = 1; L <= 14; L++) {
                uint64_t got[2][3];
                for (int j = 0; j < 2; j++) {
                    jit_on = j;
                    rig g = rig_new((model_id)md, bus, false);
                    const uint8_t code[] = { 0xA9, (uint8_t)L, 0x8D, 0x08, 0x30, 0xA9, 0x01, 0x8D, 0x00, 0x30,
                                             0xAD, 0x04, 0x30, 0xAE, 0x04, 0x30, 0xAC, 0x04, 0x30 };
                    put(g.m, 0x0400, code, sizeof(code));
                    uam_hart_reg_write(g.h, "p", PI);
                    uam_machine_run(g.m, 7);
                    got[j][0] = reg(g.h, "a") & 1;
                    got[j][1] = reg(g.h, "x") & 1;
                    got[j][2] = reg(g.h, "y") & 1;
                    CHECK(uam_hart_cycles(g.h) == 24, "timer read L=%u: 24 cycles (%llu)", L,
                          ULL(uam_hart_cycles(g.h)));
                    for (int r = 0; r < 3; r++) {
                        const uint64_t due = bus ? 11 + L : 12 + L;
                        const uint64_t at = bus ? 15 + 4 * (uint64_t)r : 12 + 4 * (uint64_t)r;
                        const bool seen = bus ? at >= due : due <= at;
                        CHECK(got[j][r] == seen, "%s%s, the timer due at %llu: the read %d (at %llu) sees %llu",
                              model_name[md], bus ? "" : " (no bus timing)", ULL(due), r,
                              ULL(bus ? at : at + 4), ULL(got[j][r]));
                    }
                    rig_free(&g);
                }
                jit_on = false;
                CHECK(!memcmp(got[0], got[1], sizeof(got[0])), "timer read L=%u: interpreter = JIT", L);
            }
}

/* ---- the sample point ---------------------------------------------------------------------- */

/* A run: `code` at 0x0400, then eight INX and a loop; the IRQ vector at 0x0600, where the
 * handler reads d (its time logged) and loops. What it ends with: X (how many INX ran
 * before the interrupt was entered, from x0 on), whether it was entered, the P it pushed
 * and the time of the handler's read. */
typedef struct sp_end { uint64_t x, cycles, icount, dread; bool entered; uint8_t pushed_p; } sp_end;

static sp_end sp_run(model_id md, bool bus, const uint8_t *code, size_t n, uint8_t p, uint8_t a, uint8_t x0)
{
    rig g = rig_new(md, bus, false);
    uint8_t prog[64];
    memcpy(prog, code, n);
    for (int i = 0; i < 8; i++)
        prog[n + (size_t)i] = 0xE8;   /* INX */
    const uint16_t loop = (uint16_t)(0x0400 + n + 8);
    prog[n + 8] = 0x4C;
    prog[n + 9] = (uint8_t)loop;
    prog[n + 10] = (uint8_t)(loop >> 8);
    put(g.m, 0x0400, prog, n + 11);
    const uint8_t handler[6] = { 0xAD, 0x00, 0x20, 0x4C, 0x03, 0x06 };   /* LDA $2000; JMP * */
    put(g.m, 0x0600, handler, sizeof(handler));
    const uint8_t pulled = 0x00;   /* a PLP's byte (I clear), at S0 + 1 */
    put(g.m, 0x0100 + S0 + 1, &pulled, 1);
    uam_hart_reg_write(g.h, "sp", S0);
    uam_hart_reg_write(g.h, "p", p);
    uam_hart_reg_write(g.h, "a", a);
    uam_hart_reg_write(g.h, "x", x0);
    uam_machine_run(g.m, 40);
    const uint64_t s = reg(g.h, "sp");
    sp_end e = { .x = reg(g.h, "x") - x0, .cycles = uam_hart_cycles(g.h), .icount = uam_hart_icount(g.h) };
    e.entered = uam_hart_pc(g.h) >= 0x0600 && uam_hart_pc(g.h) < 0x0606;
    e.pushed_p = peek8(g.m, (uint16_t)(0x0100 + ((s + 1) & 0xFF)));
    size_t k;
    const test_stamp_entry *l = test_stamp_log(g.dev[DV_D], &k, NULL);
    e.dread = UINT64_MAX;
    for (size_t i = 0; i < k; i++)
        if (!l[i].write && l[i].off == 0 && e.dread == UINT64_MAX)
            e.dread = l[i].time;
    rig_free(&g);
    return e;
}

static bool sp_same(const sp_end *a, const sp_end *b)
{
    return a->x == b->x && a->cycles == b->cycles && a->icount == b->icount && a->dread == b->dread
        && a->entered == b->entered && a->pushed_p == b->pushed_p;
}

static sp_end sp_both(const char *what, model_id md, bool bus, const uint8_t *code, size_t n, uint8_t p,
                      uint8_t a, uint8_t x0)
{
    sp_end e[2];
    for (int j = 0; j < 2; j++) {
        jit_on = j;
        e[j] = sp_run(md, bus, code, n, p, a, x0);
    }
    jit_on = false;
    CHECK(sp_same(&e[0], &e[1]), "%s on %s: interpreter = JIT (%llu and %llu INX)", what, model_name[md],
          ULL(e[0].x), ULL(e[1].x));
    return e[0];
}

/* The rule the documents give: the processor polls its interrupt in the cycle before an
 * instruction's last one, seeing a line raised in that cycle or before; the interrupt is
 * taken after the first instruction whose poll sees it (and whose I, as that poll sees
 * it, is clear). Instruction k (0 the one under test, then the INX, 2 cycles each) ends
 * at end0 + 2k; a line raised in cycle e is seen by the poll of the first k with
 * e <= end0 + 2k - 2. */
static unsigned seen_after(uint64_t e, uint64_t end0)
{
    unsigned k = 0;
    while (e + 2 > end0 + 2 * (uint64_t)k)
        k++;
    return k;
}
/* Without bus timing: a timer fires at the first boundary at or after its time, and the
 * interrupt is taken there. */
static unsigned boundary_after(uint64_t e, uint64_t end0)
{
    unsigned k = 0;
    while (e > end0 + 2 * (uint64_t)k)
        k++;
    return k;
}

static void test_sample_point(void)
{
    /* A timer: LDA #L; STA $3008; LDA #5; STA $3000 (EN | IE: its line, IRQ 1). On a
     * bus-timed hart the CTRL write is at 11 (T3 of the STA at 8), the timer due at
     * 11 + L, its line raised in that cycle; without bus timing at the STA's end, 12 + L.
     * The instruction under test starts at 12 and takes `cyc` cycles. */
    static const struct {
        const char *what;
        uint8_t     code[3];
        unsigned    len, cyc;
        uint8_t     p, x0;
        int         latency;   /* 0 none; 1 CLI or PLP clearing I (its own poll sees I set);
                                * 2 SEI (its own poll sees I clear, later ones set) */
    } ti[] = {
        { "NOP", { 0xEA }, 1, 2, 0x00, 0, 0 },
        { "INC abs (RAM)", { 0xEE, 0x00, 0x05 }, 3, 6, 0x00, 0, 0 },
        { "LDA abs,X (RAM, crossing)", { 0xBD, 0xFF, 0x04 }, 3, 5, 0x00, 1, 0 },
        { "JSR (to the INX after it)", { 0x20, 0x0D, 0x04 }, 3, 6, 0x00, 0, 0 },
        { "CLI (I set before)", { 0x58 }, 1, 2, 0x04, 0, 1 },
        { "PLP (I set before, clear after)", { 0x28 }, 1, 4, 0x04, 0, 1 },
        { "SEI (I clear before)", { 0x78 }, 1, 2, 0x00, 0, 2 },
    };
    for (unsigned md = 0; md < N_MODELS; md++)
        for (size_t i = 0; i < UAM_ARRAY_LEN(ti); i++)
            for (unsigned L = 1; L <= ti[i].cyc + 4; L++)
                for (int bus = 1; bus >= 0; bus--) {
                    uint8_t code[16] = { 0xA9, (uint8_t)L, 0x8D, 0x08, 0x30, 0xA9, 0x05, 0x8D, 0x00, 0x30 };
                    memcpy(code + 10, ti[i].code, ti[i].len);
                    const uint64_t e = bus ? 11 + L : 12 + L, end0 = 12 + ti[i].cyc;
                    char w[112];
                    snprintf(w, sizeof(w), "%s, the line raised at %llu%s", ti[i].what, ULL(e),
                             bus ? "" : " (no bus timing)");
                    unsigned k = bus ? seen_after(e, end0) : boundary_after(e, end0);
                    bool entered = true;
                    if (ti[i].latency == 1 && k < 1)
                        k = 1;
                    if (ti[i].latency == 2 && k > 0)
                        entered = false;   /* I set by then */
                    const sp_end r = sp_both(w, (model_id)md, bus, code, 10 + ti[i].len, ti[i].p, 0, ti[i].x0);
                    CHECK(r.entered == entered && (!entered ? r.x == 8 : r.x == k),
                          "%s on %s: %s after %llu INX, want %s after %u", w, model_name[md],
                          r.entered ? "entered" : "not entered", ULL(r.x), entered ? "entered" : "not entered", k);
                    if (ti[i].latency == 2 && entered)
                        CHECK(r.pushed_p & UAM_M6502_P_I, "%s on %s: taken after SEI, I set in the pushed P (%02x)",
                              w, model_name[md], r.pushed_p);
                }

    /* Device writes raising d's line (IRQ 2), I clear unless said, A = 1. */
    static const struct {
        const char *what;
        uint8_t     code[8];
        unsigned    len;
        uint8_t     p;
        unsigned    k_bus_nmos, k_bus_cmos, k_plain;
        int         i_pushed;   /* -1: not checked; else the I bit the entry pushed (bus) */
    } dw[] = {
        /* STA abs: the write at T3 of 4, the last cycle: held one instruction */
        { "STA abs (d's line)", { 0x8D, 0x3F, 0x20 }, 3, 0x00, 1, 1, 0, -1 },
        /* STA abs,X (X = 0): the write at T4 of 5 */
        { "STA abs,X (d's line)", { 0x9D, 0x3F, 0x20 }, 3, 0x00, 1, 1, 0, -1 },
        /* LSR abs: the read at T3 returns 3 (its time); the NMOS writes 3 back at T4 (bit 0
         * set: the line rises at T4 of 6, the cycle before the last) and 1 at T5, so it is
         * taken after the LSR; a 65C02 reads again at T4 and writes 1 at T5, the last cycle:
         * held. Without bus timing the read is at the end (6): the NMOS writes 6 back (low)
         * then 3 (high), a 65C02 writes 3: taken after the LSR. */
        { "LSR abs (d's line)", { 0x4E, 0x3F, 0x20 }, 3, 0x00, 0, 1, 0, -1 },
        /* the line high (I set) before CLI: CLI's poll sees I set, the INX's poll clear */
        { "STA abs (d's line), CLI (I set)", { 0x8D, 0x3F, 0x20, 0x58 }, 4, 0x04, 1, 1, 1, -1 },
        /* CLI before the store that raises it in its last cycle: CLI's latency is spent at a
         * boundary that sees no line; the store's poll misses the write, the INX's sees it */
        { "CLI (I set), STA abs (d's line)", { 0x58, 0x8D, 0x3F, 0x20 }, 4, 0x04, 1, 1, 0, -1 },
        /* the store's last-cycle write, then SEI: SEI's poll sees the line and I clear (the
         * old I): taken after SEI, with I set in the pushed P. Without bus timing taken
         * after the store, before SEI. */
        { "STA abs (d's line), SEI", { 0x8D, 0x3F, 0x20, 0x78 }, 4, 0x00, 0, 0, 0, 1 },
    };
    for (unsigned md = 0; md < N_MODELS; md++)
        for (size_t i = 0; i < UAM_ARRAY_LEN(dw); i++)
            for (int bus = 1; bus >= 0; bus--) {
                char w[112];
                snprintf(w, sizeof(w), "%s%s", dw[i].what, bus ? "" : " (no bus timing)");
                const unsigned k = !bus ? dw[i].k_plain : is_cmos((model_id)md) ? dw[i].k_bus_cmos
                                 : dw[i].k_bus_nmos;
                const sp_end r = sp_both(w, (model_id)md, bus, dw[i].code, dw[i].len, dw[i].p, 1, 0);
                CHECK(r.entered && r.x == k, "%s on %s: %s after %llu INX, want after %u", w, model_name[md],
                      r.entered ? "entered" : "not entered", ULL(r.x), k);
                if (dw[i].i_pushed >= 0)
                    CHECK(((r.pushed_p & UAM_M6502_P_I) != 0) == (bus ? dw[i].i_pushed : 0),
                          "%s on %s: the pushed P %02x", w, model_name[md], r.pushed_p);
            }

    /* WAI (W65C02S): a waiting hart samples all the time and is never held. The timer due
     * at 31 (L = 20) while the hart waits after WAI (12, 2 cycles): it wakes at 31 and
     * takes the interrupt at once, no INX before; the handler's read of d is its T3, at
     * 34 (taking an interrupt costs no cycles here, m6502.h); without bus timing the timer
     * is due at 32 and the read at its instruction's end, 36. With I set it wakes and goes on without taking it. Also the line already
     * high when WAI begins (L = 1): WAI does not wait. */
    for (int bus = 1; bus >= 0; bus--)
        for (int iset = 0; iset < 2; iset++)
            for (unsigned L = 1; L <= 20; L += 19) {
                const uint8_t code[] = { 0xA9, (uint8_t)L, 0x8D, 0x08, 0x30, 0xA9, 0x05, 0x8D, 0x00, 0x30, 0xCB };
                char w[96];
                snprintf(w, sizeof(w), "WAI, the timer due at %u, I %s%s", (bus ? 11 : 12) + L, iset ? "set" : "clear",
                         bus ? "" : " (no bus timing)");
                const sp_end r = sp_both(w, MD_W65, bus, code, sizeof(code), iset ? 0x04 : 0x00, 0, 0);
                if (iset) {
                    CHECK(!r.entered && r.x == 8, "%s: woken, not entered (%llu INX)", w, ULL(r.x));
                } else if (L == 20) {
                    CHECK(r.entered && r.x == 0 && r.dread == (bus ? 34u : 36u),
                          "%s: entered after %llu INX, the handler's read at %llu", w, ULL(r.x), ULL(r.dread));
                } else {
                    /* due at 12 (13): the line high by WAI's own boundary; with bus timing
                     * held there (a rise at 12, past the STA's end less 2), so WAI runs and
                     * the hart, waiting, takes it at once */
                    CHECK(r.entered && r.x == 0, "%s: entered after %llu INX", w, ULL(r.x));
                }
            }
}

/* ---- cuts ---------------------------------------------------------------------------- */

/* A loop of device accesses, page crossings and a periodic timer's interrupt (every 97
 * cycles): the main loop INC $2001 (a read-modify-write of d), LDA $20F0,X (crossing; the
 * NMOS read in d's page), STA $2002,X (the NMOS read before it, in d or e or RAM), INX;
 * the handler reads and clears the timer's flag, counts in RAM, reads d, RTI. */
static const uint8_t cut_main[] = {
    0xA9, 97, 0x8D, 0x08, 0x30, 0xA9, 0x07, 0x8D, 0x00, 0x30, 0x58,   /* timer: 97, EN|PERIODIC|IE; CLI */
    0xEE, 0x01, 0x20, 0xBD, 0xF0, 0x20, 0x9D, 0x02, 0x20, 0xE8, 0x4C, 0x0B, 0x04,
};
static const uint8_t cut_handler[] = {
    0x48, 0xAD, 0x04, 0x30, 0x8D, 0x04, 0x30, 0xE6, 0x40, 0xAD, 0x03, 0x20, 0x68, 0x40,
};
#define CUT_END 640u

typedef struct cut_end {
    uint64_t cycles, icount, pc, a, x, y, s, p, ram, logs, n;
} cut_end;

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * UINT64_C(0x100000001b3);
    return h;
}

static rig cut_rig(model_id md)
{
    rig g = rig_new(md, true, false);
    put(g.m, 0x0400, cut_main, sizeof(cut_main));
    put(g.m, 0x0600, cut_handler, sizeof(cut_handler));
    uam_hart_reg_write(g.h, "sp", S0);
    uam_hart_reg_write(g.h, "p", PI);
    return g;
}

static cut_end cut_of(const rig *g)
{
    cut_end e = { uam_hart_cycles(g->h), uam_hart_icount(g->h), uam_hart_pc(g->h), reg(g->h, "a"), reg(g->h, "x"),
                  reg(g->h, "y"), reg(g->h, "sp"), reg(g->h, "p"), UINT64_C(0xcbf29ce484222325),
                  UINT64_C(0xcbf29ce484222325), 0 };
    for (uint32_t a = 0; a < 0x0800; a++) {
        if (a >= 0x80 && a < 0xC0)
            continue;
        if (a >= 0x100 && a < 0x140)
            continue;
        const uint8_t b = peek8(g->m, (uint16_t)a);
        e.ram = fnv(e.ram, &b, 1);
    }
    acc l[TEST_STAMP_LOG];
    e.n = gather(g, l, TEST_STAMP_LOG);
    for (size_t i = 0; i < e.n; i++) {
        const uint64_t f[5] = { l[i].t, l[i].w, l[i].dev, l[i].off, l[i].val };
        e.logs = fnv(e.logs, f, sizeof(f));
    }
    return e;
}

static bool cut_same(const cut_end *a, const cut_end *b) { return !memcmp(a, b, sizeof(*a)); }

static void test_cuts(void)
{
    for (unsigned md = 0; md < N_MODELS; md++) {
        cut_end whole[2];
        for (int j = 0; j < 2; j++) {
            jit_on = j;
            rig g = cut_rig((model_id)md);
            uam_machine_set_max_time(g.m, CUT_END);
            uam_machine_run(g.m, 0);
            whole[j] = cut_of(&g);
            uint64_t interrupts = peek8(g.m, 0x40);
            CHECK(interrupts >= 6 && whole[j].n > 100, "%s: the whole run took %llu interrupts, %llu accesses",
                  model_name[md], ULL(interrupts), ULL(whole[j].n));
            rig_free(&g);
        }
        jit_on = false;
        CHECK(cut_same(&whole[0], &whole[1]), "%s: the whole run, interpreter = JIT", model_name[md]);
        for (int j = 0; j < 2; j++) {
            jit_on = j;
            unsigned bad_past = 0, bad_on = 0, bad_snap = 0, k_bad = 0;
            for (uint64_t k = 1; k < CUT_END; k++) {
                rig g = cut_rig((model_id)md);
                uam_machine_set_max_time(g.m, k);
                uam_machine_run(g.m, 0);
                /* never past the limit: the hart, and every access */
                acc l[TEST_STAMP_LOG];
                const size_t n = gather(&g, l, TEST_STAMP_LOG);
                if (uam_hart_cycles(g.h) > k || (n && l[n - 1].t > k)) {
                    bad_past++;
                    k_bad = (unsigned)k;
                }
                uam_snapshot *snap = NULL;
                CHECK(uam_snapshot_take(g.m, &snap) == UAM_OK, "%s: a snapshot at %llu", model_name[md], ULL(k));
                uam_machine_set_max_time(g.m, CUT_END);
                uam_machine_run(g.m, 0);
                cut_end e = cut_of(&g);
                if (!cut_same(&e, &whole[j])) {
                    bad_on++;
                    k_bad = (unsigned)k;
                }
                rig_free(&g);
                rig r = cut_rig((model_id)md);
                CHECK(snap && uam_snapshot_restore(r.m, snap) == UAM_OK, "%s: restored at %llu", model_name[md],
                      ULL(k));
                uam_machine_set_max_time(r.m, CUT_END);
                uam_machine_run(r.m, 0);
                e = cut_of(&r);
                if (!cut_same(&e, &whole[j])) {
                    bad_snap++;
                    k_bad = (unsigned)k;
                }
                uam_snapshot_free(snap);
                rig_free(&r);
            }
            CHECK(!bad_past, "%s: cut at the limit, %u ticks with the hart or an access past it (last %u)",
                  model_name[md], bad_past, k_bad);
            CHECK(!bad_on, "%s: cut at every tick and run on, %u ends not the whole run's (last at %u)",
                  model_name[md], bad_on, k_bad);
            CHECK(!bad_snap, "%s: cut at every tick, a snapshot restored on a fresh machine, %u ends not the "
                  "whole run's (last at %u)", model_name[md], bad_snap, k_bad);
        }
        jit_on = false;
    }
}

/* ---- the board ------------------------------------------------------------------------- */

static uam_world *board(const char *model, const char *clock, const char *bus, uam_status *seal)
{
    uam_board_option o[3];
    size_t n = 0;
    if (model)
        o[n++] = (uam_board_option){ "model", model };
    if (clock)
        o[n++] = (uam_board_option){ "clock", clock };
    if (bus)
        o[n++] = (uam_board_option){ "bus", bus };
    uam_world *w = uam_world_new();
    const uam_board_config cfg = { .options = o, .n_options = n };
    *seal = UAM_ERR_INVALID;
    if (test_board_m6502.build(w, &cfg) != UAM_OK) {
        uam_world_free(w);
        return NULL;
    }
    *seal = uam_world_seal(w);
    return w;
}

static void test_board(void)
{
    static const struct { const char *model, *clock, *bus; bool builds, seals, on; const uam_m6502_config *cfg; } c[] = {
        { NULL, "cycle", NULL, true, true, false, &uam_m6502_nmos },
        { NULL, "cycle", "0", true, true, false, &uam_m6502_nmos },
        { NULL, "cycle", "1", true, true, true, &uam_m6502_nmos },
        { "65c02", "cycle", "1", true, true, true, &uam_m6502_w65c02 },
        { "r65c02", "cycle", "1", true, true, true, &uam_m6502_r65c02 },
        { "2a03", NULL, NULL, true, true, false, &uam_m6502_2a03 },
        { NULL, NULL, "1", true, false, true, NULL },          /* the instruction clock: refused */
        { NULL, "unit", "1", true, false, true, NULL },        /* unit cost: refused */
        { NULL, "cycle", "2", false, false, false, NULL },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(c); i++) {
        uam_status seal;
        uam_world *w = board(c[i].model, c[i].clock, c[i].bus, &seal);
        CHECK(!!w == c[i].builds && (!w || (seal == UAM_OK) == c[i].seals),
              "6502-test model=%s clock=%s bus=%s: built %d, sealed %d", c[i].model, c[i].clock, c[i].bus, !!w,
              seal == UAM_OK);
        if (w && seal == UAM_OK) {
            uam_machine *m = uam_world_machine(w, 0);
            uam_hart *h = uam_machine_hart(m, 0);
            CHECK(uam_hart_bus_timing(h) == c[i].on && uam_m6502_config_of(h)->name == c[i].cfg->name
                  && uam_machine_find(m, "stamp"), "6502-test model=%s bus=%s: bus timing %d, model %s",
                  c[i].model, c[i].bus, uam_hart_bus_timing(h), uam_m6502_config_of(h)->name);
        }
        uam_world_free(w);
    }
}

int main(void)
{
    uam_log_set_threshold(UAM_LOG_ERROR);   /* (6502-test's refusals below are expected) */
    test_board();
    test_probes();
    test_timer_read();
    test_sample_point();
    test_cuts();
    printf("test_bus_probe_6502: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
