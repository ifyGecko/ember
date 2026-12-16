/*
 * test_cycles_z80.c - The Z80's instruction timing on a cycle clock (REDESIGN 19.12, C6).
 *
 * Every instruction the core decodes (the main page, CB, ED, DD and FD, DD CB and FD CB,
 * and a prefix that another prefix follows), on both reference models, run alone on a
 * one-hart machine whose hart counts T-states on a cycle clock at the root's rate, on the
 * interpreter and on the JIT: its time in T-states is what the table below says, the
 * timeline moves as much, and the instruction count moves by one. Each runs from three
 * machine states between which every conditional JR, DJNZ, JP, CALL and RET goes both
 * ways and every repeating block instruction both repeats and ends; whether it went is
 * read from the pc it left, and the taken time is checked on the taken runs. The same
 * runs on the instruction clock and on a unit-cost cycle clock cost one per instruction.
 * Loops of JR in time: a timer due in the middle of a pass fires at the first instruction
 * boundary at or past it, on both backends, with spin skipping allowed and not. And
 * z80-ref's clock options build what its comment says.
 *
 * The table is this test's own transcription of the Z80 CPU user manual's T-state counts
 * of the documented instructions (cycles_z80_manual.inc, written apart from the lifter's
 * maps in isa/z80/z80_lift.c), with the undocumented forms filled by the rules below:
 * an ED opcode the manual does not list takes its two opcode fetches (8), or is the
 * documented form of its column (IN r,(C), OUT (C),r, NEG, RETN, IM); a DD or FD
 * instruction that does not use (IX+d) takes the prefix's fetch more than without it; a
 * DD CB form that also copies its result to a register takes what the (IX+d) form does;
 * SLL takes what SLA does.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/boards.h"
#include "uam/isa/z80.h"
#include "uam/world.h"

static int n_checks, n_failed;
static bool jit_on;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__,       \
                    jit_on ? "jit" : "interpreter");                       \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

#include "cycles_z80_manual.inc"

/* The table by page, filled from the manual and the rules above. */
enum { P_MAIN, P_CB, P_ED, P_DD, P_DDCB, P_FD, P_FDCB, P_N };
static uint8_t TS[P_N][256], TK[P_N][256];   /* T-states; taken (0: no such case) */
static const char *const page_name[P_N] = { "", "CB ", "ED ", "DD ", "DD CB d ", "FD ", "FD CB d " };

static void fill_table(void)
{
    uint8_t main[256], main_tk[256], cb[256], ed[256], ed_tk[256], ix[256], ixcb[256];
    z80_manual(main, main_tk, cb, ed, ed_tk, ix, ixcb);
    for (unsigned op = 0; op < 256; op++) {
        const unsigned x = op >> 6, z = op & 7;
        TS[P_MAIN][op] = main[op];
        TK[P_MAIN][op] = main_tk[op];
        TS[P_CB][op] = cb[op] ? cb[op] : cb[op & ~0x10u];                   /* SLL as SLA */
        TS[P_ED][op] = ed[op];
        TK[P_ED][op] = ed_tk[op];
        if (!ed[op]) {
            static const uint8_t col[8] = { 0x40, 0x41, 0, 0, 0x44, 0x45, 0x46, 0 };
            TS[P_ED][op] = x == 1 && col[z] ? ed[col[z]] : 8;
        }
        TS[P_DD][op] = ix[op] ? ix[op] : (uint8_t)(main[op] + 4);
        TK[P_DD][op] = main_tk[op] ? (uint8_t)(main_tk[op] + 4) : 0;
        TS[P_DDCB][op] = ixcb[op] ? ixcb[op] : ixcb[(op & ~7u) | 6] ? ixcb[(op & ~7u) | 6]
                                                                   : ixcb[(op & ~0x17u) | 0x26];
        TS[P_FD][op] = TS[P_DD][op];
        TK[P_FD][op] = TK[P_DD][op];
        TS[P_FDCB][op] = TS[P_DDCB][op];
    }
}

/* The register file (isa/z80/z80.h): pairs little-endian, F below A. */
enum { R_BC = 0, R_DE = 2, R_HL = 4, R_F = 6, R_A = 7, R_IX = 8, R_IY = 10, R_SP = 12 };

#define DATA 0x90u          /* every operand byte: nn = 0x9090, n and d = 0x90 */
#define CODE 0x0100u        /* page p, opcode i at CODE + (p * 256 + i) * 8 */
#define HLV  0x8000u
#define SPV  0xA000u

static uint16_t slot(unsigned p, unsigned op) { return (uint16_t)(CODE + (p * 256 + op) * 8); }

/* The bytes of page p's opcode op: its prefixes, the opcode and operand bytes. */
static unsigned encode(unsigned p, unsigned op, uint8_t *b)
{
    unsigned n = 0;
    switch (p) {
    case P_CB: b[n++] = 0xCB; break;
    case P_ED: b[n++] = 0xED; break;
    case P_DD: b[n++] = 0xDD; break;
    case P_FD: b[n++] = 0xFD; break;
    case P_DDCB: b[n++] = 0xDD; b[n++] = 0xCB; b[n++] = DATA; break;
    case P_FDCB: b[n++] = 0xFD; b[n++] = 0xCB; b[n++] = DATA; break;
    default: break;
    }
    b[n++] = (uint8_t)op;
    for (unsigned k = 0; k < 3; k++)
        b[n++] = DATA;
    return n;
}

/* Whether page p's opcode op runs alone here: not a prefix of the page (those are runs of
 * their own below), and not EI, whose next instruction runs with it. */
static bool alone(unsigned p, unsigned op)
{
    if (p == P_MAIN || p == P_DD || p == P_FD)
        return op != 0xCB && op != 0xDD && op != 0xED && op != 0xFD && op != 0xFB;
    return true;
}

typedef enum { CLOCK_INSN, CLOCK_UNIT, CLOCK_CYCLE } clock_kind;

static uam_machine *rig(const uam_z80_config *cfg, clock_kind k)
{
    uam_machine *m = tm_new(&uam_isa_z80);
    if (!m)
        exit(1);
    uam_hart *h = uam_machine_hart(m, 0);
    CHECK(uam_z80_configure(h, cfg) == UAM_OK, "%s: configure", cfg->name);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x10000) == UAM_OK, "map memory");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "io", UAM_Z80_IO_BASE, 0x10000) == UAM_OK, "map ports");
    if (k != CLOCK_INSN) {
        uam_clock *root = uam_machine_clock(m);
        CHECK(uam_clock_set_hz(root, 4000000) == UAM_OK, "the clock");
        uam_clock *hc = uam_cycle_clock(m, "hart0.clock", root, 1, 1);
        CHECK(hc && uam_hart_set_clock(h, hc) == UAM_OK, "the hart on a cycle clock");
        CHECK(uam_hart_set_unit_cost(h, k == CLOCK_UNIT) == UAM_OK, "unit cost");
    }
    tm_seal_at(m, CODE);
    for (unsigned p = 0; p < P_N; p++)
        for (unsigned op = 0; op < 256; op++) {
            uint8_t b[8];
            const unsigned n = encode(p, op, b);
            CHECK(uam_bus_load_bytes(uam_machine_bus(m), slot(p, op), b, n) == UAM_OK, "load");
        }
    if (jit_on)
        CHECK(uam_machine_set_jit(m, true), "the JIT");
    return m;
}

/* The three states. F 0x00 or 0xFF (every condition one way, then the other); BC 0x0101
 * (DJNZ and INIR end, LDIR and CPIR repeat), 0x0201 (all repeat), 0x0001 (DJNZ and INIR
 * repeat, LDIR and CPIR end); A 0, never the 0x55 at (HL), so CPIR does not stop on a
 * match. */
static void state(uam_machine *m, unsigned way)
{
    static const uint16_t bc[3] = { 0x0101, 0x0201, 0x0001 };
    uam_cpu *c = uam_machine_cpu(m, 0);
    memset(c->regfile, 0, 14);
    c->regfile[R_BC] = (uint8_t)bc[way];
    c->regfile[R_BC + 1] = (uint8_t)(bc[way] >> 8);
    c->regfile[R_F] = way == 1 ? 0xFF : 0x00;
    c->regfile[R_DE + 1] = 0x81;
    c->regfile[R_HL + 1] = HLV >> 8;
    c->regfile[R_IX + 1] = HLV >> 8;
    c->regfile[R_IY + 1] = HLV >> 8;
    c->regfile[R_SP + 1] = SPV >> 8;
    const uint8_t data[2] = { 0x55, 0x55 }, stack[2] = { DATA, DATA };
    uam_bus_load_bytes(uam_machine_bus(m), HLV, data, 2);
    uam_bus_load_bytes(uam_machine_bus(m), HLV - 0x70, data, 2);   /* IX + d */
    uam_bus_load_bytes(uam_machine_bus(m), SPV, stack, 2);
}

/* The bytes before the opcode, and the instruction's length, for the branches below. */
static unsigned prefix_len(unsigned p) { return p == P_MAIN ? 0 : p == P_DDCB || p == P_FDCB ? 3 : 1; }

/* For a conditional instruction: was it taken, from the pc it left (-1: not one). */
static int taken(unsigned p, unsigned op, uint16_t pc)
{
    const uint16_t at = slot(p, op), pre = (uint16_t)prefix_len(p);
    const bool main = p == P_MAIN || p == P_DD || p == P_FD;
    if (main && (op == 0x10 || (op & 0xE7) == 0x20)) {             /* DJNZ, JR cc */
        const uint16_t next = (uint16_t)(at + pre + 2);
        CHECK(pc == next || pc == (uint16_t)(next + (int8_t)DATA), "%s%02X: pc %04X", page_name[p], op, pc);
        return pc != next;
    }
    if (main && ((op & 0xC7) == 0xC2 || (op & 0xC7) == 0xC4)) {    /* JP cc, CALL cc */
        const uint16_t next = (uint16_t)(at + pre + 3);
        CHECK(pc == next || pc == 0x9090, "%s%02X: pc %04X", page_name[p], op, pc);
        return pc != next;
    }
    if (main && (op & 0xC7) == 0xC0) {                              /* RET cc */
        const uint16_t next = (uint16_t)(at + pre + 1);
        CHECK(pc == next || pc == 0x9090, "%s%02X: pc %04X", page_name[p], op, pc);
        return pc != next;
    }
    if (p == P_ED && (op & 0xF4) == 0xB0) {                         /* LDIR ... OTDR */
        CHECK(pc == at || pc == (uint16_t)(at + 2), "ED %02X: pc %04X", op, pc);
        return pc == at;
    }
    return -1;
}

static const char *const kind[] = { "instruction clock", "unit cost", "cycle clock" };

/* Run every instruction alone, from each state, on a fresh machine whose hart is on clock
 * k; with `table`, its T-states are the table's, else one per instruction. */
static void run_all(const uam_z80_config *cfg, clock_kind k, bool table)
{
    static uint8_t seen[P_N][256];   /* bit 0: not taken seen, bit 1: taken seen */
    memset(seen, 0, sizeof(seen));
    for (unsigned way = 0; way < 3; way++) {
        uam_machine *m = rig(cfg, k);
        uam_hart *h = uam_machine_hart(m, 0);
        uam_clock *root = uam_machine_clock(m);
        for (unsigned p = 0; p < P_N; p++) {
            for (unsigned op = 0; op < 256; op++) {
                if (!alone(p, op))
                    continue;
                state(m, way);
                uam_hart_set_pc(h, slot(p, op));
                const uint64_t c0 = uam_hart_cycles(h), i0 = uam_hart_icount(h), t0 = uam_clock_now(root);
                const uam_stop_reason why = uam_machine_run(m, 1);
                const uint64_t dc = uam_hart_cycles(h) - c0, di = uam_hart_icount(h) - i0;
                const uint64_t dt = uam_clock_now(root) - t0;
                uam_machine_cpu(m, 0)->waiting = false;   /* after HALT: on with the next */
                const char *n = cfg->name;
                CHECK(why == UAM_STOP_INSN_LIMIT || (p != P_CB && p != P_DDCB && p != P_FDCB && op == 0x76),
                      "%s %s%02X: one instruction (%s)", n, page_name[p], op, uam_stop_reason_str(why));
                CHECK(di == 1, "%s %s%02X on the %s: %llu instructions", n, page_name[p], op, kind[k], ULL(di));
                const int tk = taken(p, op, (uint16_t)uam_hart_pc(h));
                if (tk >= 0)
                    seen[p][op] |= (uint8_t)(1u << tk);
                if (k == CLOCK_INSN) {
                    CHECK(dc == 0 && dt == 1, "%s %s%02X on the instruction clock: %llu cycles, %llu ticks",
                          n, page_name[p], op, ULL(dc), ULL(dt));
                    continue;
                }
                const uint64_t w = !table ? 1 : tk == 1 ? TK[p][op] : TS[p][op];
                CHECK(dc == w, "%s %s%02X on the %s (state %u%s): %llu T-states, the manual %llu", n,
                      page_name[p], op, kind[k], way, tk == 1 ? ", taken" : tk == 0 ? ", not taken" : "",
                      ULL(dc), ULL(w));
                CHECK(dt == dc, "%s %s%02X: %llu root ticks for %llu T-states", n, page_name[p], op,
                      ULL(dt), ULL(dc));
            }
        }
        uam_exec_stats st;
        uam_hart_get_stats(h, &st);
        CHECK(jit_on ? st.blocks_native > 1500 && !st.blocks_interp : !st.blocks_native,
              "%s on the %s: %llu blocks native, %llu interpreted", cfg->name, kind[k],
              ULL(st.blocks_native), ULL(st.blocks_interp));
        tm_free(m);
    }
    for (unsigned p = 0; p < P_N; p++)
        for (unsigned op = 0; op < 256; op++)
            if (seen[p][op])
                CHECK(seen[p][op] == 3, "%s%02X: taken and not taken both run (%u)", page_name[p], op,
                      seen[p][op]);
}

/* Instructions that run with the next: a prefix another follows (DD DD, DD ED, FD DD ...),
 * which is a NOP of its own, and EI. Each pair from a fresh state, -n 2. */
static void run_pairs(const uam_z80_config *cfg)
{
    static const struct { uint8_t b[6]; uint64_t t; const char *name; } pairs[] = {
        { { 0xDD, 0xDD, 0x21, 1, 2 }, 4 + 14, "DD; LD IX,nn" },
        { { 0xDD, 0xFD, 0x21, 1, 2 }, 4 + 14, "DD; LD IY,nn" },
        { { 0xFD, 0xDD, 0xE5 }, 4 + 15, "FD; PUSH IX" },
        { { 0xFD, 0xFD, 0x09 }, 4 + 15, "FD; ADD IY,BC" },
        { { 0xDD, 0xED, 0x44 }, 4 + 8, "DD; NEG" },
        { { 0xFD, 0xED, 0xB0 }, 4 + 21, "FD; LDIR (repeats)" },
        { { 0xFB, 0x00 }, 4 + 4, "EI; NOP" },
        { { 0xFB, 0x23 }, 4 + 6, "EI; INC HL" },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(pairs); i++) {
        uam_machine *m = rig(cfg, CLOCK_CYCLE);
        uam_hart *h = uam_machine_hart(m, 0);
        state(m, 0);
        CHECK(uam_bus_load_bytes(uam_machine_bus(m), 0xC000, pairs[i].b, 6) == UAM_OK, "load");
        uam_hart_set_pc(h, 0xC000);
        const uint64_t c0 = uam_hart_cycles(h), i0 = uam_hart_icount(h);
        uam_machine_run(m, 2);
        CHECK(uam_hart_icount(h) - i0 == 2 && uam_hart_cycles(h) - c0 == pairs[i].t,
              "%s %s: %llu T-states over %llu instructions, the manual %llu", cfg->name, pairs[i].name,
              ULL(uam_hart_cycles(h) - c0), ULL(uam_hart_icount(h) - i0), ULL(pairs[i].t));
        tm_free(m);
    }
}

/* ---- JR loops in time ------------------------------------------------------------------- */

typedef struct fire { uam_machine *m; uam_timer t; uint64_t at, now; unsigned n; } fire;

static void fired(void *ctx)
{
    fire *f = ctx;
    f->n++;
    f->at = uam_hart_cycles(uam_machine_hart(f->m, 0));
    f->now = uam_clock_now(uam_machine_clock(f->m));
    uam_machine_stop(f->m, 7);
}

/* A loop at 0xC000 whose passes cost `pass` (instruction by instruction, `n` of them,
 * after `pre` T-states of set-up): a timer at T fires at the first instruction boundary at
 * or past T. */
static void loop_case(const char *name, const uint8_t *code, unsigned len, uint64_t pre,
                      const unsigned *pass, unsigned n, uint64_t T)
{
    uam_machine *m = rig(&uam_z80_nmos_ref, CLOCK_CYCLE);
    uam_hart *h = uam_machine_hart(m, 0);
    state(m, 0);
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), 0xC000, code, len) == UAM_OK, "load");
    uam_hart_set_pc(h, 0xC000);
    fire f = { .m = m };
    uam_timer_init(&f.t, fired, &f);
    uam_clock_arm(uam_machine_clock(m), &f.t, T);
    uam_machine_set_max_time(m, T + 1000);
    const uam_stop_reason why = uam_machine_run(m, 0);
    uint64_t want = pre;
    for (unsigned i = 0; want < T; i = (i + 1) % n)
        want += pass[i];
    CHECK(why == UAM_STOP_REQUEST && f.n == 1 && f.at == want && f.now == want,
          "%s, T %llu: %s, fired %u at %llu (now %llu), want %llu", name, ULL(T), uam_stop_reason_str(why),
          f.n, ULL(f.at), ULL(f.now), ULL(want));
    tm_free(m);
}

static void test_loops(void)
{
    static const uint8_t jr[] = { 0x18, 0xFE };                    /* JR $ */
    static const uint8_t jrnz[] = { 0x20, 0xFE };                  /* JR NZ,$ (F = 0: taken) */
    static const uint8_t dec[] = { 0x3D, 0x20, 0xFD };             /* DEC A; JR NZ,$-1 (A 0: 256 passes) */
    static const uint8_t djnz[] = { 0x06, 0x00, 0x10, 0xFE, 0x18, 0xFC };   /* LD B,0; DJNZ $; JR -4 */
    static const unsigned p12[] = { 12 }, p16[] = { 4, 12 };
    unsigned pdj[257];
    for (unsigned i = 0; i < 255; i++)
        pdj[i] = 13;
    pdj[255] = 8;    /* the 256th DJNZ ends */
    pdj[256] = 12;   /* JR back to it (LD B,n is not run again: B is 0, as it was) */
    static const uint64_t Ts[] = { 1, 11, 12, 13, 100, 4095, 4096, 4097, 100003, 10000019 };
    for (int s = 0; s < 2; s++) {
        setenv("UAM_SPIN_SKIP", s ? "0" : "1", 1);
        for (size_t i = 0; i < UAM_ARRAY_LEN(Ts); i++) {
            loop_case("JR $", jr, sizeof(jr), 0, p12, 1, Ts[i]);
            loop_case("JR NZ,$", jrnz, sizeof(jrnz), 0, p12, 1, Ts[i]);
            if (Ts[i] < 4000)
                loop_case("DEC A; JR NZ", dec, sizeof(dec), 0, p16, 2, Ts[i]);
            loop_case("DJNZ $", djnz, sizeof(djnz), 7, pdj, 257, Ts[i]);
        }
    }
    unsetenv("UAM_SPIN_SKIP");
}

/* ---- z80-ref's options ------------------------------------------------------------------- */

static uam_world *board(const char *clock, const char *osc)
{
    uam_board_option o[2];
    size_t n = 0;
    if (clock)
        o[n++] = (uam_board_option){ "clock", clock };
    if (osc)
        o[n++] = (uam_board_option){ "osc", osc };
    uam_world *w = uam_world_new();
    const uam_board_config cfg = { .options = o, .n_options = n };
    if (uam_board_z80_ref.build(w, &cfg) != UAM_OK || uam_world_seal(w) != UAM_OK) {
        uam_world_free(w);
        return NULL;
    }
    return w;
}

static void test_board(void)
{
    static const struct { const char *clock, *osc; uint64_t hz; bool cyc; } cases[] = {
        { NULL, NULL, UAM_CLOCK_DEFAULT_HZ, false },
        { "insn", NULL, UAM_CLOCK_DEFAULT_HZ, false },
        { "cycle", NULL, 4000000, true },
        { "cycle", "6000000", 6000000, true },
        { "insn", "8000000", 8000000, false },
        { "unit", "8000000", 8000000, false },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(cases); i++) {
        uam_world *w = board(cases[i].clock, cases[i].osc);
        CHECK(w, "z80-ref clock=%s osc=%s builds", cases[i].clock, cases[i].osc);
        if (!w)
            continue;
        uam_machine *m = uam_world_machine(w, 0);
        uam_clock *root = uam_machine_clock(m), *hc = uam_hart_clock(uam_machine_hart(m, 0));
        CHECK(uam_clock_hz(root) == cases[i].hz, "clock=%s osc=%s: the root at %llu Hz", cases[i].clock,
              cases[i].osc, ULL(uam_clock_hz(root)));
        uam_clock *cc = uam_device_clock(uam_device_of(uam_machine_find(m, "ctc")));
        if (cases[i].cyc) {
            uint64_t num, den;
            uam_clock_rate(hc, &num, &den);
            CHECK(hc != root && num == cases[i].hz * den, "the hart's clock at osc: %llu / %llu", ULL(num),
                  ULL(den));
            CHECK(cc == hc, "the CTC counts on the hart's clock");
        } else {
            CHECK(cc == root, "clock=%s: the CTC on the root", cases[i].clock);
        }
        uam_world_free(w);
    }
    CHECK(!board("cycle", "0"), "osc=0 refused");
    CHECK(!board("cycle", "4MHz"), "osc=4MHz refused");
    CHECK(!board("cycles", NULL), "clock=cycles refused");
}

int main(void)
{
    fill_table();
    /* the table covers every opcode of every page but the prefixes themselves */
    for (unsigned p = 0; p < P_N; p++)
        for (unsigned op = 0; op < 256; op++)
            CHECK(!alone(p, op) || op == 0xFB || (TS[p][op] >= 4 && TS[p][op] <= 23),
                  "%s%02X: %u T-states", page_name[p], op, TS[p][op]);
    test_board();
    static const uam_z80_config *const models[] = { &uam_z80_nmos_ref, &uam_z80_cmos_ref };
    for (int j = 0; j < 2; j++) {
        jit_on = j;
        for (size_t mi = 0; mi < UAM_ARRAY_LEN(models); mi++) {
            run_all(models[mi], CLOCK_CYCLE, true);
            run_all(models[mi], CLOCK_UNIT, false);
            run_all(models[mi], CLOCK_INSN, false);
            run_pairs(models[mi]);
        }
        test_loops();
    }
    printf("test_cycles_z80: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
