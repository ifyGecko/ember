/*
 * test_cycles_6502.c - The 6502's instruction timing on a cycle clock (REDESIGN 19.12, C7).
 *
 * Every opcode on each of the four models (NMOS 6502, 2A03, WDC W65C02S, Rockwell
 * R65C02), run alone on a one-hart machine whose hart counts cycles on a cycle clock at
 * the root's rate, on the interpreter and on the JIT: its time in cycles is what the
 * model's data sheet says, the timeline moves as much, the instruction count by one, and
 * the pc moves by the instruction's length. Each runs from six machine states between
 * which every conditional branch is not taken, taken within its page and taken to
 * another page, every indexed read crosses a page and does not, and decimal mode is on
 * and off; what happened is read from the pc it left (a branch) or worked out from the
 * state (a page crossing). The same runs on the instruction clock and on a unit-cost
 * cycle clock cost one per instruction. Loops with a timer due in the middle of them,
 * with spin skipping allowed and not, and 6502-ref's clock options.
 *
 * The figures are this test's own transcription of the data sheets (cycles_6502_manual.inc,
 * written apart from the lifter): the MOS 6500 table for the NMOS models, the Rockwell
 * matrix for the R65C02, the W65C02S data sheet for the WDC part; its header gives the
 * rules for what the documents do not time (the NMOS undocumented opcodes, the 65C02's
 * unused ones). A cycle string's letters: p a page crossed by indexing, t a branch taken,
 * x taken to another page than the next instruction's, d decimal mode (D set, on a model
 * with decimal arithmetic).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/boards.h"
#include "uam/isa/m6502.h"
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

#include "cycles_6502_manual.inc"

typedef enum { COL_NMOS, COL_R65C02, COL_W65C02S } column;
typedef struct model { const uam_m6502_config *cfg; column col; } model;
static const model models[] = {
    { &uam_m6502_nmos, COL_NMOS }, { &uam_m6502_2a03, COL_NMOS },
    { &uam_m6502_w65c02, COL_W65C02S }, { &uam_m6502_r65c02, COL_R65C02 },
};
#define N_MODELS UAM_ARRAY_LEN(models)

static const char *entry(const m6502_manual_row *r, column c)
{
    return c == COL_NMOS ? r->nmos : c == COL_R65C02 ? r->r65c02 : r->w65c02s;
}
static const char *name_of(const m6502_manual_row *r, column c) { return c == COL_NMOS ? r->nmos_name : r->cmos_name; }
static unsigned bytes_of(const m6502_manual_row *r, column c) { return c == COL_NMOS ? r->nmos_bytes : r->cmos_bytes; }

/* A cycle string: its base, and its letters. */
typedef struct cost { unsigned base; bool p, t, x, d; } cost;
static cost parse(const char *s)
{
    cost c = { 0 };
    c.base = (unsigned)strtoul(s, (char **)&s, 10);
    for (; *s; s++) {
        c.p |= *s == 'p';
        c.t |= *s == 't';
        c.x |= *s == 'x';
        c.d |= *s == 'd';
    }
    return c;
}

/* A state: where the instruction is, its operand bytes, X and Y, P, and the zero-page
 * pointer at the first operand byte. */
typedef struct state { uint16_t at; uint8_t b1, b2, xy, p; uint16_t ptr; } state;
static const state states[] = {
    { 0x0400, 0x20, 0x30, 0x10, 0x00, 0x3000 },   /* no crossing; flags clear, near */
    { 0x04F0, 0x20, 0x30, 0xF0, 0xFF, 0x30FF },   /* crossing; flags set, decimal, far */
    { 0x0400, 0xF8, 0x30, 0x10, 0xFF, 0x30F0 },   /* crossing; flags set, back across */
    { 0x04E0, 0x08, 0x30, 0xF0, 0x00, 0x300F },   /* no crossing; flags clear, far */
    { 0x04F0, 0x20, 0x30, 0xF0, 0x00, 0x30FF },   /* crossing; flags clear, far */
    { 0x0400, 0x20, 0x30, 0x10, 0xFF, 0x30FF },   /* (zp),Y crossing; flags set, near */
};
#define N_STATES UAM_ARRAY_LEN(states)

typedef enum { CLOCK_INSN, CLOCK_UNIT, CLOCK_CYCLE } clock_kind;
static const char *const kind[] = { "instruction clock", "unit cost", "cycle clock" };

static uam_machine *rig(const model *md, clock_kind k)
{
    uam_machine *m = tm_new(&uam_isa_m6502);
    if (!m)
        exit(1);
    uam_hart *h = uam_machine_hart(m, 0);
    CHECK(uam_m6502_configure(h, md->cfg) == UAM_OK, "%s: configure", md->cfg->name);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x10000) == UAM_OK, "map RAM");
    if (k != CLOCK_INSN) {
        uam_clock *root = uam_machine_clock(m);
        CHECK(uam_clock_set_hz(root, 1000000) == UAM_OK, "the clock");
        uam_clock *hc = uam_cycle_clock(m, "hart0.clock", root, 1, 1);
        CHECK(hc && uam_hart_set_clock(h, hc) == UAM_OK, "the hart on a cycle clock");
        CHECK(uam_hart_set_unit_cost(h, k == CLOCK_UNIT) == UAM_OK, "unit cost");
    }
    tm_seal_at(m, 0x0400);
    if (jit_on)
        CHECK(uam_machine_set_jit(m, true), "the JIT");
    return m;
}

static void put(uam_machine *m, uint16_t a, const uint8_t *b, size_t n)
{
    uam_bus_load_bytes(uam_machine_bus(m), a, b, n);
}

static void set_state(uam_machine *m, const state *s, uint8_t op)
{
    uam_hart *h = uam_machine_hart(m, 0);
    const uint8_t code[3] = { op, s->b1, s->b2 };
    put(m, s->at, code, 3);
    const uint8_t ptr[2] = { (uint8_t)s->ptr, (uint8_t)(s->ptr >> 8) };
    put(m, s->b1, ptr, 2);
    uam_hart_reg_write(h, "a", 0x5A);
    uam_hart_reg_write(h, "x", s->xy);
    uam_hart_reg_write(h, "y", s->xy);
    uam_hart_reg_write(h, "sp", 0xF0);
    uam_hart_reg_write(h, "p", s->p);
    uam_hart_set_pc(h, s->at);
}

/* Whether the instruction named n, from state s, crosses a page when it indexes. */
static bool crosses(const char *n, const state *s)
{
    if (strstr(n, "(zp),Y"))
        return (s->ptr & 0xFF) + s->xy > 0xFF;
    if (strstr(n, "abs,X") || strstr(n, "abs,Y"))
        return s->b1 + s->xy > 0xFF;
    return false;
}

static bool stops(const char *n) { return !strncmp(n, "JAM", 3) || !strncmp(n, "STP", 3) || !strncmp(n, "WAI", 3); }
static bool moves_pc(const char *n)
{
    static const char *const flow[] = { "B", "JMP", "JSR", "RTS", "RTI" };
    for (size_t i = 0; i < UAM_ARRAY_LEN(flow); i++)
        if (!strncmp(n, flow[i], strlen(flow[i])) && strncmp(n, "BIT", 3))
            return true;
    return stops(n);
}

/* per row and model: 1 not taken, 2 taken near, 4 taken far; 8 crossed, 16 not crossed;
 * 32 decimal, 64 binary */
static uint8_t seen[256][N_MODELS];

static void run_all(unsigned mi, clock_kind k)
{
    const model *md = &models[mi];
    const char *mn = md->cfg->name;
    for (size_t si = 0; si < N_STATES; si++) {
        const state *s = &states[si];
        uam_machine *m = rig(md, k);
        uam_hart *h = uam_machine_hart(m, 0);
        uam_clock *root = uam_machine_clock(m);
        for (unsigned op = 0; op < 256; op++) {
            const m6502_manual_row *r = &m6502_manual[op];
            const char *n = name_of(r, md->col);
            set_state(m, s, (uint8_t)op);
            const uint64_t c0 = uam_hart_cycles(h), i0 = uam_hart_icount(h), t0 = uam_clock_now(root);
            const uam_stop_reason why = uam_machine_run(m, 1);
            const uint64_t dc = uam_hart_cycles(h) - c0, di = uam_hart_icount(h) - i0;
            const uint64_t dt = uam_clock_now(root) - t0;
            const uint16_t pc = (uint16_t)uam_hart_pc(h);
            if (stops(n)) {
                uam_machine_reset(m, s->at);   /* on from a stop or a wait */
                uam_machine_cpu(m, 0)->waiting = false;
            }
            CHECK(di == 1, "%s %02X %s on the %s: %llu instructions (%s)", mn, op, n, kind[k],
                  ULL(di), uam_stop_reason_str(why));
            if (k == CLOCK_INSN) {
                CHECK(dc == 0 && dt == 1, "%s %02X on the instruction clock: %llu cycles, %llu ticks", mn, op,
                      ULL(dc), ULL(dt));
                continue;
            }
            CHECK(dt == dc, "%s %02X: %llu root ticks for %llu cycles", mn, op, ULL(dt), ULL(dc));
            if (k == CLOCK_UNIT) {
                CHECK(dc == 1, "%s %02X on unit cost: %llu", mn, op, ULL(dc));
                continue;
            }
            const uint16_t next = (uint16_t)(s->at + bytes_of(r, md->col));
            if (!moves_pc(n))
                CHECK(pc == next, "%s %02X %s: pc %04X, the document's %u bytes", mn, op, n, pc,
                      bytes_of(r, md->col));
            const cost c = parse(entry(r, md->col));
            uint64_t want = c.base;
            if (c.t || c.x) {
                const uint8_t off = bytes_of(r, md->col) == 3 ? s->b2 : s->b1;
                const uint16_t target = (uint16_t)(next + (int8_t)off);
                const bool taken = c.t ? pc != next : true;
                const bool far = ((target ^ next) & 0xFF00) != 0;
                CHECK(pc == (taken ? target : next), "%s %02X %s: pc %04X", mn, op, n, pc);
                seen[op][mi] |= (uint8_t)(!taken ? 1 : far ? 4 : 2);
                want += (c.t && taken) + (c.x && taken && far);
            }
            if (c.p) {
                const bool x = crosses(n, s);
                seen[op][mi] |= x ? 8 : 16;
                want += x;
            }
            if (c.d) {
                const bool dec = md->cfg->decimal && (s->p & UAM_M6502_P_D);
                seen[op][mi] |= dec ? 32 : 64;
                want += dec;
            }
            CHECK(dc == want, "%s %02X %s on the cycle clock (state %zu): %llu cycles, the data sheet %llu (%s)",
                  mn, op, n, si, ULL(dc), ULL(want), entry(r, md->col));
        }
        uam_exec_stats st;
        uam_hart_get_stats(h, &st);
        CHECK(jit_on ? st.blocks_native > 0 : !st.blocks_native, "%s on the %s: %llu blocks native", mn, kind[k],
              ULL(st.blocks_native));
        tm_free(m);
    }
}

/* ---- loops in time ------------------------------------------------------------------------ */

typedef struct fire { uam_machine *m; uam_timer t; uint64_t at; unsigned n; } fire;

static void fired(void *ctx)
{
    fire *f = ctx;
    f->n++;
    f->at = uam_hart_cycles(uam_machine_hart(f->m, 0));
    uam_machine_stop(f->m, 7);
}

/* A loop: its code at 0x0200 and the cycles of its instructions, in the order they run
 * (cyc repeats from `again`). */
typedef struct loop {
    const char *name;
    uint8_t code[8];
    unsigned len, n, again;
    uint8_t cyc[600];
    bool cmos;
} loop;

static void test_loops(unsigned mi)
{
    static loop loops[3] = {
        { "JMP $", { 0x4C, 0x00, 0x02 }, 3, 1, 0, { 3 }, false },
        { "BRA $", { 0x80, 0xFE }, 2, 1, 0, { 3 }, true },
        /* LDX #0; DEX; BNE -3 (255 taken near, the last not); JMP 0x0200 */
        { "LDX/DEX/BNE/JMP", { 0xA2, 0x00, 0xCA, 0xD0, 0xFD, 0x4C, 0x00, 0x02 }, 8, 0, 0, { 0 }, false },
    };
    if (!loops[2].n) {
        unsigned n = 0;
        loops[2].cyc[n++] = 2;   /* LDX */
        for (unsigned i = 0; i < 256; i++) {
            loops[2].cyc[n++] = 2;              /* DEX */
            loops[2].cyc[n++] = i < 255 ? 3 : 2;   /* BNE */
        }
        loops[2].cyc[n++] = 3;   /* JMP */
        loops[2].n = n;
    }
    static const uint64_t Ts[] = { 1, 2, 3, 4, 100, 766, 767, 768, 1300, 4095, 100003 };
    const model *md = &models[mi];
    for (size_t li = 0; li < UAM_ARRAY_LEN(loops); li++) {
        const loop *lp = &loops[li];
        if (lp->cmos && !md->cfg->cmos)
            continue;
        for (int sk = 0; sk < 2; sk++) {
            setenv("UAM_SPIN_SKIP", sk ? "0" : "1", 1);
            for (size_t i = 0; i < UAM_ARRAY_LEN(Ts); i++) {
                uam_machine *m = rig(md, CLOCK_CYCLE);
                uam_hart *h = uam_machine_hart(m, 0);
                put(m, 0x0200, lp->code, lp->len);
                uam_hart_reg_write(h, "p", 0x04);
                uam_hart_set_pc(h, 0x0200);
                fire f = { .m = m };
                uam_timer_init(&f.t, fired, &f);
                uam_clock_arm(uam_machine_clock(m), &f.t, Ts[i]);
                uam_machine_set_max_time(m, Ts[i] + 1000);
                uam_machine_run(m, 0);
                uint64_t want = 0;
                for (unsigned j = 0; want < Ts[i]; j = j + 1 < lp->n ? j + 1 : lp->again)
                    want += lp->cyc[j];
                CHECK(f.n == 1 && f.at == want, "%s %s (skipping %s), T %llu: fired %u at %llu, want %llu",
                      md->cfg->name, lp->name, sk ? "off" : "on", ULL(Ts[i]), f.n, ULL(f.at), ULL(want));
                tm_free(m);
            }
        }
    }
    unsetenv("UAM_SPIN_SKIP");
}

/* ---- 6502-ref's options -------------------------------------------------------------------- */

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
    if (uam_board_m6502_ref.build(w, &cfg) != UAM_OK || uam_world_seal(w) != UAM_OK) {
        uam_world_free(w);
        return NULL;
    }
    return w;
}

static void test_board(void)
{
    static const struct { const char *model, *clock, *osc; uint64_t hz; bool cyc; } cases[] = {
        { NULL, NULL, NULL, UAM_CLOCK_DEFAULT_HZ, false },
        { "65c02", "insn", NULL, UAM_CLOCK_DEFAULT_HZ, false },
        { NULL, "cycle", NULL, 1000000, true },
        { "65c02", "cycle", "4000000", 4000000, true },
        { "2a03", "cycle", "1789773", 1789773, true },
        { "nmos", "insn", "2000000", 2000000, false },
        { "65c02", "unit", "8000000", 8000000, false },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(cases); i++) {
        uam_world *w = board(cases[i].model, cases[i].clock, cases[i].osc);
        CHECK(w, "6502-ref model=%s clock=%s osc=%s builds", cases[i].model, cases[i].clock, cases[i].osc);
        if (!w)
            continue;
        uam_machine *m = uam_world_machine(w, 0);
        uam_clock *root = uam_machine_clock(m), *hc = uam_hart_clock(uam_machine_hart(m, 0));
        CHECK(uam_clock_hz(root) == cases[i].hz, "clock=%s osc=%s: the root at %llu Hz", cases[i].clock,
              cases[i].osc, ULL(uam_clock_hz(root)));
        for (int t = 0; t < 2; t++) {
            uam_clock *tc = uam_device_clock(uam_device_of(uam_machine_find(m, t ? "timer1" : "timer0")));
            CHECK(tc == (cases[i].cyc ? hc : root), "clock=%s: timer%d on the %s", cases[i].clock, t,
                  cases[i].cyc ? "hart's clock" : "root");
        }
        if (cases[i].cyc) {
            uint64_t num, den;
            uam_clock_rate(hc, &num, &den);
            CHECK(hc != root && num == cases[i].hz * den, "the hart's clock at osc: %llu / %llu", ULL(num),
                  ULL(den));
        }
        uam_world_free(w);
    }
    CHECK(!board(NULL, "cycle", "0"), "osc=0 refused");
    CHECK(!board(NULL, "cycle", "1MHz"), "osc=1MHz refused");
    CHECK(!board(NULL, "cycles", NULL), "clock=cycles refused");
}

int main(void)
{
    uam_log_set_threshold(UAM_LOG_ERROR);   /* the JAM warnings are expected */
    test_board();
    {
        uam_m6502_config bad = uam_m6502_nmos;
        bad.timing = UAM_M6502_TIMING_W65C02S;
        uam_machine *m = tm_new(&uam_isa_m6502);
        CHECK(uam_m6502_configure(uam_machine_hart(m, 0), &bad) == UAM_ERR_INVALID, "W65C02S timing on NMOS refused");
        bad = uam_m6502_w65c02;
        bad.timing = UAM_M6502_TIMING_W65C02S + 1;
        CHECK(uam_m6502_configure(uam_machine_hart(m, 0), &bad) == UAM_ERR_INVALID, "an unknown timing refused");
        tm_free(m);
    }
    for (int j = 0; j < 2; j++) {
        jit_on = j;
        memset(seen, 0, sizeof(seen));
        for (unsigned mi = 0; mi < N_MODELS; mi++) {
            run_all(mi, CLOCK_CYCLE);
            run_all(mi, CLOCK_UNIT);
            run_all(mi, CLOCK_INSN);
            test_loops(mi);
        }
        /* every branch went every way, every indexed read crossed and did not, decimal on and off */
        for (unsigned op = 0; op < 256; op++)
            for (unsigned mi = 0; mi < N_MODELS; mi++) {
                const m6502_manual_row *r = &m6502_manual[op];
                const cost c = parse(entry(r, models[mi].col));
                unsigned want = (c.p ? 24 : 0) | (c.d && models[mi].cfg->decimal ? 96 : 0);
                if (c.t)
                    want |= 1 | 2 | (c.x ? 4 : 0);
                else if (c.x)
                    want |= 2 | 4;
                if (!strncmp(name_of(r, models[mi].col), "BB", 2))
                    want &= ~4u;   /* BBR/BBS: taken far is seen over the family (below) */
                CHECK((seen[op][mi] & want) == want, "%02X %s on %s: ways seen %#x of %#x", op,
                      name_of(r, models[mi].col), models[mi].cfg->name, seen[op][mi], want);
            }
        for (unsigned mi = 0; mi < N_MODELS; mi++) {
            unsigned far = 0;
            for (unsigned op = 0x0F; op < 256; op += 0x10)
                far |= seen[op][mi];
            CHECK(!models[mi].cfg->bitops || (far & 4), "BBR/BBS on %s taken to another page", models[mi].cfg->name);
        }
    }
    printf("test_cycles_6502: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
