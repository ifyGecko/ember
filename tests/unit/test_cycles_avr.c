/*
 * test_cycles_avr.c - The 8-bit AVR's instruction timing on a cycle clock (REDESIGN 19.12, C7).
 *
 * Every first instruction word, 0x0000 to 0xFFFF, on each of the five reference models
 * (AVRe, AVRe+, AVRxm, AVRxt, AVRrc), run alone on a one-hart machine whose hart counts
 * clocks on a cycle clock at the root's rate, on the interpreter and on the JIT: its time
 * in clocks is what the manual says for that core and PC width, the timeline moves as
 * much, and the instruction count moves by one. Each runs from four machine states
 * between which every branch goes both ways, every skip skips and does not, over a
 * one-word and a two-word instruction, and every pointer points into the I/O space and
 * past it; what happened is read from the pc it left (or the pointer it used). The same
 * runs on the instruction clock and on a unit-cost cycle clock cost one per instruction.
 * DES after DES, SEI with the instruction after it, a timer in the middle of a loop (with
 * spin skipping allowed and not), and avr-ref's clock options. An interrupt's entry and the
 * time limit (REDESIGN 23.18, irq-entry-past): with the stack in a device that stalls every
 * access a clock (tests/boards/busram.h), an interrupt whose pushes would not fit before
 * the limit is held at the boundary, pending, and taken there when the run goes on; cut
 * at every clock, the run ends as the run not cut, on every model, both executors, a
 * running hart and one woken from SLEEP.
 *
 * The figures are this test's own transcription of the AVR Instruction Set Manual's
 * per-core cycle tables (cycles_avr_manual.inc, written apart from the lifter's table in
 * isa/avr8/avr_lift.c), read by these rules: a branch's "1/2" and a skip's "1/2/3" are not
 * taken / taken (skipping one word) / skipping two words; DES's "1/2" is after a DES /
 * after another instruction; on AVRxm a load (LD, LDD, LDS) costs the figure less one in
 * the I/O space (data addresses below 0x1000, the manual's note that one cycle can be
 * deducted for I/O registers); on AVRrc a load's "a/b" is a in the I/O space (below 0x40)
 * and b past it (the manual gives no condition: read as AVRxm's note); SPM's "-" (the
 * device's programming time) is 1; an encoding the model does not have stops into the
 * debugger and costs 1.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "busram.h"
#include "test_machine.h"
#include "uam/boards.h"
#include "uam/isa/avr.h"
#include "uam/snapshot.h"
#include "uam/wire.h"

#include "../../isa/avr8/avr.h"
#include "uam/world.h"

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

#include "cycles_avr_manual.inc"

enum { COL_E, COL_XM, COL_XT, COL_RC };
typedef struct model { const uam_avr_config *cfg; unsigned col; bool pc22; } model;
static model models[5];

/* The manual's row for word w on a column: of the rows that match, the one with the most
 * fixed bits that has a figure for the column, else the most fixed bits (N/A). */
static const avr_manual_form *form_of(uint16_t w, unsigned col, bool pc22)
{
    const avr_manual_form *best = NULL;
    int best_bits = -1;
    bool best_has = false;
    for (size_t i = 0; i < UAM_ARRAY_LEN(avr_manual); i++) {
        const avr_manual_form *f = &avr_manual[i];
        if ((w & f->mask) != f->match)
            continue;
        const bool has = f->clk[col][pc22] != NULL;
        const int bits = __builtin_popcount(f->mask);
        if ((has && !best_has) || (has == best_has && bits > best_bits)) {
            best = f;
            best_bits = bits;
            best_has = has;
        }
    }
    return best;
}

/* The figures of an entry ("2", "1/2/3", "-"): how many, into f. */
static unsigned figures(const char *s, unsigned f[3])
{
    if (!strcmp(s, "-")) {
        f[0] = 1;
        return 1;
    }
    unsigned n = 0;
    while (*s && n < 3) {
        f[n++] = (unsigned)strtoul(s, (char **)&s, 10);
        if (*s == '/')
            s++;
    }
    return n;
}

static bool starts(const char *s, const char *p) { return strncmp(s, p, strlen(p)) == 0; }

#define CODE   0x0000u      /* slot k at CODE + 8 k */
#define SLOTS  16384u       /* per machine: 128 KiB of program memory */
#define SPV    0x3000u

/* A state: SREG's flags all 0 or all 1, the registers r0-r25 (their number, 0x00 or
 * 0xFF), the I/O registers 0-31 0x00 or 0xFF, the instruction after each slot one word
 * (NOP) or two (LDS), and the pointers X, Y, Z (and LDS's address) at 0x0010 and 0x2100,
 * and at the first address past each I/O space, AVRrc's 0x0040 and AVRxm's 0x1000 (a
 * pre-decrement there reads the last address in it). */
typedef struct state { uint8_t sreg, regs, io; bool next2; uint16_t ptr; } state;
static const state states[4] = {
    { 0x00, 1, 0x00, false, 0x0010 },
    { 0xFF, 0xFF, 0xFF, true, 0x2100 },
    { 0xFF, 0x00, 0x00, true, 0x0040 },
    { 0x00, 0xFF, 0xFF, false, 0x1000 },
};

typedef enum { CLOCK_INSN, CLOCK_UNIT, CLOCK_CYCLE } clock_kind;
static const char *const kind[] = { "instruction clock", "unit cost", "cycle clock" };

static uam_machine *rig(const model *md, clock_kind k)
{
    uam_machine *m = tm_new(&uam_isa_avr);
    if (!m)
        exit(1);
    uam_hart *h = uam_machine_hart(m, 0);
    CHECK(uam_avr_configure(h, md->cfg) == UAM_OK, "%s: configure", md->cfg->name);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "flash", 0, 0x20000) == UAM_OK, "map program memory");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "data", UAM_AVR_DATA_BASE, 0x10000) == UAM_OK, "map data");
    if (k != CLOCK_INSN) {
        uam_clock *root = uam_machine_clock(m);
        CHECK(uam_clock_set_hz(root, 16000000) == UAM_OK, "the clock");
        uam_clock *hc = uam_cycle_clock(m, "hart0.clock", root, 1, 1);
        CHECK(hc && uam_hart_set_clock(h, hc) == UAM_OK, "the hart on a cycle clock");
        CHECK(uam_hart_set_unit_cost(h, k == CLOCK_UNIT) == UAM_OK, "unit cost");
    }
    tm_seal_at(m, CODE);
    if (jit_on)
        CHECK(uam_machine_set_jit(m, true), "the JIT");
    return m;
}

static void put16(uam_machine *m, uint32_t a, uint16_t v)
{
    const uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
    uam_bus_load_bytes(uam_machine_bus(m), a, b, 2);
}

/* Load words base .. base + SLOTS - 1, one per slot, with operand word ptr and the next
 * instruction. */
static void load(uam_machine *m, uint32_t base, const state *s)
{
    for (uint32_t k = 0; k < SLOTS; k++) {
        const uint32_t a = CODE + 8 * k;
        const uint16_t w = (uint16_t)(base + k);
        put16(m, a, w);
        put16(m, a + 2, s->ptr);
        const uint32_t nx = a + 2 * ((w & 0xFC0F) == 0x9000 || (w & 0xFE0C) == 0x940C ? 2 : 1);
        put16(m, nx, s->next2 ? 0x9000 : 0x0000);   /* LDS r0,k or NOP */
        if (s->next2)
            put16(m, nx + 2, s->ptr);
    }
}

static void set_state(uam_machine *m, const state *s)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    for (unsigned r = 0; r < 26; r++)
        c->regfile[r] = s->regs == 1 ? (uint8_t)r : s->regs;
    for (unsigned p = 26; p < 32; p += 2) {
        c->regfile[p] = (uint8_t)s->ptr;
        c->regfile[p + 1] = (uint8_t)(s->ptr >> 8);
    }
    for (unsigned f = 0; f < 8; f++)
        c->regfile[32 + f] = (s->sreg >> f) & 1;
    c->regfile[40] = (uint8_t)SPV;
    c->regfile[41] = (uint8_t)(SPV >> 8);
    for (unsigned i = 42; i < 48; i++)
        c->regfile[i] = 0;
    uint8_t io[32];
    memset(io, s->io, sizeof(io));
    uam_bus_load_bytes(uam_machine_bus(m), UAM_AVR_DATA_BASE + 0x20, io, sizeof(io));   /* AVRe/e+ */
    uam_bus_load_bytes(uam_machine_bus(m), UAM_AVR_DATA_BASE + 0x00, io, sizeof(io));   /* others */
}

/* Whether a load form's address is in the core's I/O space. */
static bool in_io(const model *md, uint32_t a) { return md->col == COL_XM ? a < 0x1000 : a < 0x40; }

/* The address a load form reads from, in state s. */
static uint32_t load_addr(uint16_t w, const avr_manual_form *f, const state *s)
{
    if (starts(f->name, "LDS"))
        return s->ptr;
    if (strstr(f->name, "-"))
        return (uint16_t)(s->ptr - 1);
    if (starts(f->name, "LDD")) {
        const unsigned q = ((w >> 8) & 0x20) | ((w >> 7) & 0x18) | (w & 7);
        return (uint16_t)(s->ptr + q);
    }
    return s->ptr;
}

static uint8_t seen[UAM_ARRAY_LEN(avr_manual)][5];   /* bit k: outcome k seen (per model) */

/* Every first word on model md, on clock k, from each state (stride: every n-th word,
 * starting at `first`). */
static void run_all(unsigned mi, clock_kind k, unsigned stride)
{
    const model *md = &models[mi];
    const char *n = md->cfg->name;
    for (unsigned si = 0; si < 4; si++) {
        const state *s = &states[si];
        for (uint32_t base = 0; base < 0x10000; base += SLOTS) {
            uam_machine *m = rig(md, k);
            uam_hart *h = uam_machine_hart(m, 0);
            uam_clock *root = uam_machine_clock(m);
            load(m, base, s);
            for (uint32_t i = (si * 7 + mi) % stride; i < SLOTS; i += stride) {
                const uint16_t w = (uint16_t)(base + i);
                if (w == 0x9478)
                    continue;   /* SEI runs with the next instruction: run_pairs */
                const uint32_t at = CODE + 8 * i;
                set_state(m, s);
                uam_hart_set_pc(h, at);
                const uint64_t c0 = uam_hart_cycles(h), i0 = uam_hart_icount(h), t0 = uam_clock_now(root);
                const uam_stop_reason why = uam_machine_run(m, 1);
                const uint64_t dc = uam_hart_cycles(h) - c0, di = uam_hart_icount(h) - i0;
                const uint64_t dt = uam_clock_now(root) - t0;
                uam_machine_cpu(m, 0)->waiting = false;
                CHECK(di == 1, "%s %04X on the %s: %llu instructions (%s)", n, w, kind[k], ULL(di),
                      uam_stop_reason_str(why));
                if (k == CLOCK_INSN) {
                    CHECK(dc == 0 && dt == 1, "%s %04X on the instruction clock: %llu cycles, %llu ticks", n,
                          w, ULL(dc), ULL(dt));
                    continue;
                }
                CHECK(dt == dc, "%s %04X: %llu root ticks for %llu clocks", n, w, ULL(dt), ULL(dc));
                if (k == CLOCK_UNIT) {
                    CHECK(dc == 1, "%s %04X on unit cost: %llu", n, w, ULL(dc));
                    continue;
                }
                const avr_manual_form *f = form_of(w, md->col, md->pc22);
                const char *e = f ? f->clk[md->col][md->pc22] : NULL;
                if (why == UAM_STOP_DEBUG && (w != 0x9598 || !e)) {   /* not on this model */
                    CHECK(dc == 1, "%s %04X (%s), a debug stop: %llu clocks", n, w, f ? f->name : "none",
                          ULL(dc));
                    continue;
                }
                if (!e) {
                    CHECK(0, "%s %04X (%s) runs where the manual says N/A", n, w, f ? f->name : "no form");
                    continue;
                }
                unsigned fig[3] = { 0, 0, 0 };
                const unsigned nf = figures(e, fig);
                const size_t fi = (size_t)(f - avr_manual);
                const uint32_t pc = (uint32_t)uam_hart_pc(h), next = at + 2u * f->words;
                uint64_t want = fig[0];
                if (starts(f->name, "BRB")) {
                    const int16_t kk = (int16_t)(((w >> 3) & 0x7F) << 9) >> 9;
                    const uint32_t target = (uint32_t)(next + 2 * kk) & (md->pc22 ? 0x7FFFFFu : 0x1FFFFu);
                    const unsigned t = ((s->sreg >> (w & 7)) & 1) == !(w & 0x400);
                    CHECK(pc == (t ? target : next), "%s %04X: pc %X, taken %u", n, w, pc, t);
                    seen[fi][mi] |= (uint8_t)(1u << t);
                    want = fig[t];
                } else if (starts(f->name, "CPSE") || starts(f->name, "SBR") || starts(f->name, "SBIC")
                           || starts(f->name, "SBIS")) {
                    const unsigned sk = (pc - next) / 2;
                    CHECK(pc >= next && sk <= 2 && sk < nf, "%s %04X: pc %X after %X", n, w, pc, next);
                    if (sk <= 2 && sk < nf) {
                        seen[fi][mi] |= (uint8_t)(1u << sk);
                        want = fig[sk];
                    }
                } else if (starts(f->name, "DES")) {
                    want = fig[1];   /* after another instruction */
                } else if ((md->col == COL_XM || md->col == COL_RC)
                           && (starts(f->name, "LD ") || starts(f->name, "LDD") || starts(f->name, "LDS"))) {
                    const bool io = in_io(md, load_addr(w, f, s));
                    seen[fi][mi] |= (uint8_t)(1u << !io);
                    if (md->col == COL_XM)
                        want = fig[0] - io;
                    else
                        want = nf == 2 ? fig[!io] : fig[0];
                }
                CHECK(dc == want, "%s %04X %s on the cycle clock (state %u): %llu clocks, the manual %llu (%s)",
                      n, w, f->name, si, ULL(dc), ULL(want), e);
            }
            uam_exec_stats st;
            uam_hart_get_stats(h, &st);
            CHECK(jit_on ? st.blocks_native > 0 : !st.blocks_native, "%s on the %s: %llu blocks native", n,
                  kind[k], ULL(st.blocks_native));
            tm_free(m);
        }
    }
}

/* Pairs: DES after DES, and SEI, whose next instruction runs before any interrupt. */
static void run_pairs(unsigned mi)
{
    const model *md = &models[mi];
    static const struct { uint16_t w[3]; unsigned n; uint64_t t[5]; const char *name; } pairs[] = {
        { { 0x940B, 0x941B }, 2, { 0, 2 + 1, 0, 0, 0 }, "DES 0; DES 1" },
        { { 0x9478, 0x0000 }, 2, { 1 + 1, 1 + 1, 1 + 1, 1 + 1, 1 + 1 }, "SEI; NOP" },
        { { 0x9478, 0x9600 }, 2, { 1 + 2, 1 + 2, 1 + 2, 1 + 2, 0 }, "SEI; ADIW r24,0" },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(pairs); i++) {
        const uint64_t t = pairs[i].t[mi == 0 ? 0 : mi == 1 ? 0 : mi == 2 ? 1 : mi == 3 ? 2 : 4];
        if (!t)
            continue;
        uam_machine *m = rig(md, CLOCK_CYCLE);
        uam_hart *h = uam_machine_hart(m, 0);
        set_state(m, &states[0]);
        put16(m, 0x100, 0x0000);   /* not a DES before them */
        for (unsigned j = 0; j < 3; j++)
            put16(m, 0x102 + 2 * j, pairs[i].w[j]);
        uam_hart_set_pc(h, 0x102);
        const uint64_t c0 = uam_hart_cycles(h), i0 = uam_hart_icount(h);
        uam_machine_run(m, pairs[i].n);
        CHECK(uam_hart_icount(h) - i0 == pairs[i].n && uam_hart_cycles(h) - c0 == t,
              "%s %s: %llu clocks over %llu instructions, the manual %llu", md->cfg->name, pairs[i].name,
              ULL(uam_hart_cycles(h) - c0), ULL(uam_hart_icount(h) - i0), ULL(t));
        tm_free(m);
    }
}

/* ---- a loop in time ------------------------------------------------------------------------ */

typedef struct fire { uam_machine *m; uam_timer t; uint64_t at; unsigned n; } fire;

static void fired(void *ctx)
{
    fire *f = ctx;
    f->n++;
    f->at = uam_hart_cycles(uam_machine_hart(f->m, 0));
    uam_machine_stop(f->m, 7);
}

/* `DEC r16; BRNE .-4` (r16 = 0: 256 passes of 1 + 2, the last 1 + 1) then `RJMP .-6`,
 * over and over: a timer at T fires at the first instruction boundary at or past T. */
static void test_loop(unsigned mi)
{
    static const uint64_t Ts[] = { 1, 2, 3, 4, 100, 767, 768, 769, 770, 4095, 100003 };
    for (int sk = 0; sk < 2; sk++) {
        setenv("UAM_SPIN_SKIP", sk ? "0" : "1", 1);
        for (size_t i = 0; i < UAM_ARRAY_LEN(Ts); i++) {
            uam_machine *m = rig(&models[mi], CLOCK_CYCLE);
            uam_hart *h = uam_machine_hart(m, 0);
            set_state(m, &states[2]);
            uam_machine_cpu(m, 0)->regfile[16] = 0;
            put16(m, 0x200, 0x950A);   /* DEC r16 */
            put16(m, 0x202, 0xF7F1);   /* BRNE .-4 */
            put16(m, 0x204, 0xCFFD);   /* RJMP .-6 */
            uam_hart_set_pc(h, 0x200);
            fire f = { .m = m };
            uam_timer_init(&f.t, fired, &f);
            uam_clock_arm(uam_machine_clock(m), &f.t, Ts[i]);
            uam_machine_set_max_time(m, Ts[i] + 1000);
            uam_machine_run(m, 0);
            uint64_t want = 0;
            for (unsigned r = 0, j = 0; want < Ts[i]; j++) {   /* instruction by instruction */
                if (j % 3 == 0)
                    want += 1;                                  /* DEC */
                else if (j % 3 == 1)
                    want += r == 255 ? 1 : 2, j += r != 255, r = (r + 1) % 256;   /* BRNE */
                else
                    want += 2;                                  /* RJMP */
            }
            CHECK(f.n == 1 && f.at == want, "%s loop, T %llu: fired %u at %llu, want %llu", models[mi].cfg->name,
                  ULL(Ts[i]), f.n, ULL(f.at), ULL(want));
            tm_free(m);
        }
    }
    unsetenv("UAM_SPIN_SKIP");
}

/* ---- an interrupt's entry and the time limit ----------------------------------------- */

/* A hart on its model's cost table, its data RAM below 0x2000 and above it a device that
 * stalls every access a clock (the stack at 0x3000), its line on irq1; NOPs from 0x200 (or
 * SLEEP there), the line raised at clock `raise`; cut at c0 + k (0: not), then on to c0 + w.
 * What it ends with, and at the cut the clock, the count and the interrupts taken. */
typedef struct entry_end { uint64_t at, ic, irqs, cycles, icount, pc, digest, logs, n, irq_at; } entry_end;
static uint64_t e_irqs, e_irq_at;
static uam_hook_action e_irq(void *ctx, uam_cpu *cpu, const uam_interrupt *irq)
{
    (void)irq;
    if (!e_irqs++)
        e_irq_at = cpu->icount - (uint64_t)(uintptr_t)ctx;
    return UAM_HOOK_CONTINUE;
}

static void entry_run(const model *md, bool sleep, uint64_t raise, uint64_t k, uint64_t w, entry_end *o)
{
    uam_machine *m = tm_new(&uam_isa_avr);
    if (!m)
        exit(1);
    uam_hart *h = uam_machine_hart(m, 0);
    CHECK(uam_avr_configure(h, md->cfg) == UAM_OK, "%s: configure", md->cfg->name);
    uam_clock *root = uam_machine_clock(m);
    uam_clock *hc = uam_cycle_clock(m, "hart0.clock", root, 1, 1);
    uam_device *st = test_busram_create(m, "stack", (uint32_t)UAM_AVR_DATA_BASE + 0x2000, 0xE000);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "flash", 0, 0x20000) == UAM_OK
              && uam_bus_map_ram(uam_machine_bus(m), "data", UAM_AVR_DATA_BASE, 0x2000) == UAM_OK
              && st && uam_space_map_device(uam_machine_space(m), st, UAM_AVR_DATA_BASE + 0x2000, 0xE000, NULL)
                           == UAM_OK
              && uam_clock_set_hz(root, 16000000) == UAM_OK && hc && uam_hart_set_clock(h, hc) == UAM_OK
              && uam_hart_set_unit_cost(h, false) == UAM_OK && uam_device_set_clock(st, hc) == UAM_OK
              && test_busram_set_stall(st, 1) == UAM_OK && uam_wire_named(m, "stack:irq", "hart0:irq1") == UAM_OK,
          "%s: the rig", md->cfg->name);
    tm_seal_at(m, CODE);
    if (jit_on)
        CHECK(uam_machine_set_jit(m, true), "the JIT");
    uam_cpu *c = uam_machine_cpu(m, 0);
    c->regfile[40] = (uint8_t)SPV;
    c->regfile[41] = (uint8_t)(SPV >> 8);
    c->regfile[32 + 7] = 1;   /* I */
    if (md->cfg->core == UAM_AVR_XM)
        avr_st(c)->ctrl = 1;   /* PMIC.CTRL: the low level enabled */
    if (sleep)
        put16(m, 0x200, 0x9588);   /* SLEEP */
    uam_hart_set_pc(h, 0x200);
    const uint64_t c0 = uam_hart_cycles(h), i0 = uam_hart_icount(h);
    e_irqs = 0;
    e_irq_at = UINT64_MAX;
    uam_hart_add_irq_hook(h, e_irq, (void *)(uintptr_t)i0);
    test_busram_raise_at(st, c0 + raise);
    *o = (entry_end){ 0 };
    if (k) {
        uam_machine_set_max_time(m, c0 + k);
        uam_machine_run(m, 0);
        o->at = uam_hart_cycles(h) - c0;
        o->ic = uam_hart_icount(h) - i0;
        o->irqs = e_irqs;
    }
    uam_machine_set_max_time(m, c0 + w);
    uam_machine_run(m, 0);
    o->cycles = uam_hart_cycles(h) - c0;
    o->icount = uam_hart_icount(h) - i0;
    o->pc = uam_hart_pc(h);
    o->irq_at = e_irq_at;
    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "a snapshot");
    o->digest = snap ? uam_snapshot_digest(snap) : 0;
    uam_snapshot_free(snap);
    size_t n;
    const test_busram_entry *l = test_busram_log(st, &n, &o->n);
    uint64_t hsh = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < n; i++)
        hsh = (hsh ^ (l[i].time * 31 + l[i].addr * 7 + l[i].value * 3 + l[i].write)) * UINT64_C(0x100000001b3);
    o->logs = hsh;
    o->irqs = k ? o->irqs : e_irqs;
    tm_free(m);
}

static uint64_t n_entry_cuts, n_entry_held;

static void test_entry_held(unsigned mi)
{
    const model *md = &models[mi];
    const uint64_t W = 30;
    for (int sl = 0; sl < 2; sl++) {
        const uint64_t raise = sl ? 6 : 0;
        entry_end whole;
        entry_run(md, sl, raise, 0, W, &whole);
        CHECK(whole.irqs >= 1, "%s%s: the run not cut takes the interrupt", md->cfg->name, sl ? " (SLEEP)" : "");
        for (uint64_t k = 1; k < W; k++) {
            entry_end r;
            entry_run(md, sl, raise, k, W, &r);
            CHECK(r.at <= k, "%s%s: cut at %llu: the hart not past it (%llu)", md->cfg->name, sl ? " (SLEEP)" : "",
                  ULL(k), ULL(r.at));
            n_entry_held += !r.irqs && r.ic == whole.irq_at && r.at < k;
            CHECK(r.cycles == whole.cycles && r.icount == whole.icount && r.pc == whole.pc && r.digest == whole.digest
                      && r.logs == whole.logs && r.n == whole.n && r.irq_at == whole.irq_at,
                  "%s%s: cut at %llu and run on: the whole run's end (cycles %llu/%llu, the interrupt at %llu/%llu)",
                  md->cfg->name, sl ? " (SLEEP)" : "", ULL(k), ULL(r.cycles), ULL(whole.cycles), ULL(r.irq_at),
                  ULL(whole.irq_at));
            n_entry_cuts++;
        }
    }
}

/* ---- avr-ref's options ------------------------------------------------------------------- */

static uam_world *board(const char *model_name, const char *clock, const char *osc)
{
    uam_board_option o[3];
    size_t n = 0;
    if (model_name)
        o[n++] = (uam_board_option){ "model", model_name };
    if (clock)
        o[n++] = (uam_board_option){ "clock", clock };
    if (osc)
        o[n++] = (uam_board_option){ "osc", osc };
    uam_world *w = uam_world_new();
    const uam_board_config cfg = { .options = o, .n_options = n };
    if (uam_board_avr_ref.build(w, &cfg) != UAM_OK || uam_world_seal(w) != UAM_OK) {
        uam_world_free(w);
        return NULL;
    }
    return w;
}

static void test_board(void)
{
    static const struct { const char *model, *clock, *osc; uint64_t hz; bool cyc; } cases[] = {
        { NULL, NULL, NULL, UAM_CLOCK_DEFAULT_HZ, false },
        { "e", "insn", NULL, UAM_CLOCK_DEFAULT_HZ, false },
        { NULL, "cycle", NULL, 16000000, true },
        { "xm", "cycle", "32000000", 32000000, true },
        { "rc", "cycle", NULL, 16000000, true },
        { "xt", "insn", "20000000", 20000000, false },
        { "e", "unit", "8000000", 8000000, false },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(cases); i++) {
        uam_world *w = board(cases[i].model, cases[i].clock, cases[i].osc);
        CHECK(w, "avr-ref model=%s clock=%s osc=%s builds", cases[i].model, cases[i].clock, cases[i].osc);
        if (!w)
            continue;
        uam_machine *m = uam_world_machine(w, 0);
        uam_clock *root = uam_machine_clock(m), *hc = uam_hart_clock(uam_machine_hart(m, 0));
        CHECK(uam_clock_hz(root) == cases[i].hz, "clock=%s osc=%s: the root at %llu Hz", cases[i].clock,
              cases[i].osc, ULL(uam_clock_hz(root)));
        uam_clock *tc = uam_device_clock(uam_device_of(uam_machine_find(m, "timer0")));
        if (cases[i].cyc) {
            uint64_t num, den;
            uam_clock_rate(hc, &num, &den);
            CHECK(hc != root && num == cases[i].hz * den, "the hart's clock at osc: %llu / %llu", ULL(num),
                  ULL(den));
            CHECK(tc == hc, "the timer counts on the hart's clock");
        } else {
            CHECK(tc == root, "clock=%s: the timer on the root", cases[i].clock);
        }
        uam_world_free(w);
    }
    CHECK(!board(NULL, "cycle", "0"), "osc=0 refused");
    CHECK(!board(NULL, "cycle", "16MHz"), "osc=16MHz refused");
    CHECK(!board(NULL, "cycles", NULL), "clock=cycles refused");
}

int main(int argc, char **argv)
{
    /* every third word by default, a different third in each state (every word in one of
     * them); an argument of 1 runs every word in every state */
    const unsigned stride = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 3;
    const uam_avr_config *cfgs[5] = { &uam_avr_e_ref, &uam_avr_eplus_ref, &uam_avr_xm_ref, &uam_avr_xt_ref,
                                      &uam_avr_rc_ref };
    static const unsigned cols[5] = { COL_E, COL_E, COL_XM, COL_XT, COL_RC };
    for (unsigned i = 0; i < 5; i++)
        models[i] = (model){ cfgs[i], cols[i], cfgs[i]->flash_size > 0x20000 };
    test_board();
    for (int j = 0; j < 2; j++) {
        jit_on = j;
        memset(seen, 0, sizeof(seen));
        for (unsigned mi = 0; mi < 5; mi++) {
            run_all(mi, CLOCK_CYCLE, stride);
            run_all(mi, CLOCK_UNIT, stride * 16);
            run_all(mi, CLOCK_INSN, stride * 16);
            run_pairs(mi);
            test_loop(mi);
            test_entry_held(mi);
        }
        /* every branch, skip and load form went every way it can on every model */
        for (size_t fi = 0; fi < UAM_ARRAY_LEN(avr_manual); fi++) {
            const avr_manual_form *f = &avr_manual[fi];
            for (unsigned mi = 0; mi < 5; mi++) {
                if (!f->clk[models[mi].col][models[mi].pc22])
                    continue;
                unsigned want = 0;
                if (starts(f->name, "BRB"))
                    want = 3;
                else if (starts(f->name, "CPSE") || starts(f->name, "SBR") || starts(f->name, "SBIC") || starts(f->name, "SBIS"))
                    want = models[mi].col == COL_RC ? 3 : 7;
                else if ((models[mi].col == COL_XM || models[mi].col == COL_RC)
                         && (starts(f->name, "LD ") || starts(f->name, "LDD") || starts(f->name, "LDS"))
                         && !strstr(f->name, "(AVRrc)"))
                    want = 3;
                CHECK((seen[fi][mi] & want) == want, "%s on %s: ways seen %#x of %#x", f->name,
                      models[mi].cfg->name, seen[fi][mi], want);
            }
        }
    }
    CHECK(n_entry_held >= 20, "interrupts held at a limit: %llu of %llu cuts", ULL(n_entry_held), ULL(n_entry_cuts));
    printf("test_cycles_avr: %llu cuts of an interrupt's entry (%llu holding it at the limit)\n", ULL(n_entry_cuts),
           ULL(n_entry_held));
    printf("test_cycles_avr: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
