/*
 * test_cycles_pic.c - The 8-bit PIC's instruction timing on a cycle clock (REDESIGN 19.12, C7).
 *
 * Every first instruction word of each family (12 bits on baseline, 14 on the mid-range
 * and enhanced cores, 16 on PIC18, and PIC18 again with the extended instruction set),
 * run alone on a one-hart machine whose hart counts instruction cycles on a cycle clock at
 * the root's rate, on the interpreter and on the JIT: its time is what the family's
 * instruction set table says, the timeline moves as much, and the instruction count moves
 * by one. Each runs from four machine states between which every skip skips and does not,
 * every PIC18 branch goes both ways, the instruction after a PIC18 slot is one word or two
 * (every other slot), an indirect access reaches PCL and does not, and an enhanced FSR
 * points into program memory, at its first address, and below it; what happened is read
 * from the pc it left. The same runs on the instruction clock and on a unit-cost cycle
 * clock cost one per instruction. A timer in the middle of a loop (with spin skipping
 * allowed and not), and pic-ref's clock options.
 *
 * The figures are this test's own transcription of the families' instruction set tables
 * (cycles_pic_manual.inc, written apart from the lifter's rules in isa/pic8/pic_lift.c),
 * read by the tables' own text: "1(2)" and "1 (2)" are 1, and 2 when a skip skips or a
 * branch is taken; PIC18's "1 (2 or 3)" is 1, 2 when it skips a one-word instruction and
 * 3 when it skips a two-word one (the skip passes the first word; the second, 1111 in its
 * top bits, runs as a NOP of one cycle: two instructions); an instruction that writes PCL
 * changes the PC and takes 2 (a skip that writes PCL jumps); on the enhanced core an
 * instruction that reaches an indirect register (INDFn, MOVIW, MOVWI) through an FSR at
 * 0x8000 or above, program memory, takes one cycle more. The mid-range table has no
 * OPTION or TRIS row (the data sheet says not to use them), and the enhanced table no row
 * for 0x0040 (the mid-range form of NOP, which the core runs as one): they are given 1.
 * An encoding the model does not have stops into the debugger and costs 1.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/boards.h"
#include "uam/isa/pic.h"
#include "uam/world.h"

static int n_checks, n_failed;
static bool jit_on;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            if (n_failed < 100000) {                                          \
                fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__,   \
                        jit_on ? "jit" : "interpreter");                   \
                fprintf(stderr, __VA_ARGS__);                              \
                fputc('\n', stderr);                                       \
            }                                                              \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

#include "cycles_pic_manual.inc"

enum { F_BASE, F_MID, F_ENH, F_P18 };
typedef struct model {
    const char *name;
    uam_pic_config cfg;
    unsigned fam;
    bool xinst;
    uint32_t encodings, prog_bytes;
} model;
#define N_MODELS 5
static model models[N_MODELS];

typedef struct table { const pic_manual_row *rows; size_t n; } table;

static table family_table(unsigned fam)
{
    switch (fam) {
    case F_BASE: return (table){ pic_baseline_manual, UAM_ARRAY_LEN(pic_baseline_manual) };
    case F_MID:  return (table){ pic_mid_manual, UAM_ARRAY_LEN(pic_mid_manual) };
    case F_ENH:  return (table){ pic_enhanced_manual, UAM_ARRAY_LEN(pic_enhanced_manual) };
    default:     return (table){ pic18_manual, UAM_ARRAY_LEN(pic18_manual) };
    }
}

/* The row for word w on model md: of the rows that match (the extended table's too on an
 * XINST model), the one with the most fixed bits. */
static const pic_manual_row *row_of(const model *md, uint32_t w)
{
    const pic_manual_row *best = NULL;
    int best_bits = -1;
    for (int t = 0; t < 2; t++) {
        table tb = family_table(md->fam);
        if (t) {
            if (!md->xinst)
                break;
            tb = (table){ pic18_xinst_manual, UAM_ARRAY_LEN(pic18_xinst_manual) };
        }
        for (size_t i = 0; i < tb.n; i++) {
            const int bits = __builtin_popcount(tb.rows[i].mask);
            if ((w & tb.rows[i].mask) == tb.rows[i].match && bits > best_bits) {
                best = &tb.rows[i];
                best_bits = bits;
            }
        }
    }
    return best;
}

static bool starts(const char *s, const char *p) { return strncmp(s, p, strlen(p)) == 0; }

static bool is_skip(const char *n)
{
    static const char *const s[] = { "DECFSZ", "INCFSZ", "DCFSNZ", "INFSNZ", "BTFSC", "BTFSS", "CPFS", "TSTFSZ" };
    for (size_t i = 0; i < UAM_ARRAY_LEN(s); i++)
        if (starts(n, s[i]))
            return true;
    return false;
}

static bool is_bcc(const char *n)
{
    static const char *const s[] = { "BC ", "BN ", "BNC ", "BNN ", "BNOV ", "BNZ ", "BOV ", "BZ " };
    for (size_t i = 0; i < UAM_ARRAY_LEN(s); i++)
        if (starts(n, s[i]))
            return true;
    return false;
}

/* ---- machine states ---------------------------------------------------------------------- */

/* A state: W, every data byte, the flags all 0 or all 1, BSR, and the FSRs by family. */
typedef struct state { uint8_t w, fill, flags, bsr; uint16_t fsr[4][3]; } state;
static const state states[4] = {
    /*                         baseline      mid           enhanced                 PIC18 */
    { 0x00, 0x01, 0, 0x00, { { 0x18 }, { 0x30 }, { 0x8000, 0x7FFF }, { 0x080, 0x090, 0x100 } } },
    { 0xFF, 0xFF, 1, 0x0F, { { 0x3A }, { 0xA0 }, { 0x2010, 0x0130 }, { 0x0F0, 0x090, 0x100 } } },
    { 0x80, 0x00, 0, 0x01, { { 0x1C }, { 0x40 }, { 0x8010, 0x8000 }, { 0x080, 0x0A0, 0x100 } } },
    { 0x01, 0x01, 1, 0x00, { { 0x22 }, { 0x82 }, { 0x0002, 0x8001 }, { 0xFF9, 0x090, 0x100 } } },
};

typedef enum { CLOCK_INSN, CLOCK_UNIT, CLOCK_CYCLE } clock_kind;
static const char *const kind[] = { "instruction clock", "unit cost", "cycle clock" };

#define CODE 0x0000u   /* slot k at CODE + 8 k */
#define W2   0xF080u   /* a two-word instruction's second word: data address 0x080 */

static uam_machine *rig(const model *md, clock_kind k)
{
    uam_machine *m = tm_new(&uam_isa_pic);
    if (!m)
        exit(1);
    uam_hart *h = uam_machine_hart(m, 0);
    CHECK(uam_pic_configure(h, &md->cfg) == UAM_OK, "%s: configure", md->name);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "flash", 0, 0x20000) == UAM_OK, "map program memory");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "data", UAM_PIC_DATA_BASE, 0x1000) == UAM_OK, "map data");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "special", UAM_PIC_DATA_BASE + UAM_PIC_SPECIAL, 0x20) == UAM_OK,
          "map OPTION and TRIS");
    if (k != CLOCK_INSN) {
        uam_clock *root = uam_machine_clock(m);
        CHECK(uam_clock_set_hz(root, 1000000) == UAM_OK, "the clock");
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

/* Words of the instruction whose first word is w (the PIC18 table's two-word rows). */
static unsigned words_of(const model *md, uint32_t w)
{
    const pic_manual_row *r = row_of(md, w);
    return r ? r->words : 1;
}

/* Whether the instruction after slot k is two words (PIC18, odd slots). */
static bool next2_of(const model *md, uint32_t k) { return md->fam == F_P18 && (k & 1); }

static void load(uam_machine *m, const model *md, uint32_t base)
{
    const uint32_t slots = md->prog_bytes / 8;
    for (uint32_t k = 0; k < slots; k++) {
        const uint32_t a = CODE + 8 * k, w = base + k;
        put16(m, a, (uint16_t)w);
        const unsigned nw = words_of(md, w);
        if (nw == 2)
            put16(m, a + 2, W2);
        const uint32_t nx = a + 2 * nw;
        if (next2_of(md, k)) {
            put16(m, nx, 0xC080);   /* MOVFF 0x080, 0x080 */
            put16(m, nx + 2, W2);
        } else {
            put16(m, nx, 0x0000);   /* NOP */
        }
    }
}

static void set_state(uam_machine *m, const model *md, const state *s)
{
    uam_hart *h = uam_machine_hart(m, 0);
    uint8_t data[0x1000];
    memset(data, s->fill, sizeof(data));
    uam_bus_load_bytes(uam_machine_bus(m), UAM_PIC_DATA_BASE, data, sizeof(data));
    CHECK(uam_hart_reg_write(h, "status", s->flags ? 0x1F : 0) == UAM_OK, "STATUS");   /* C DC Z OV N */
    uam_hart_reg_write(h, "w", s->w);
    uam_hart_reg_write(h, "bsr", md->fam == F_P18 ? s->bsr : 0);
    uam_hart_reg_write(h, "pclath", 0);
    uam_hart_reg_write(h, "pclatu", 0);
    uam_hart_reg_write(h, "intcon", 0);
    uam_hart_reg_write(h, "tblptr", 0x100);
    static const char *const fsr[] = { "fsr0", "fsr1", "fsr2" };
    for (unsigned i = 0; i < 3; i++)
        uam_hart_reg_write(h, fsr[i], s->fsr[md->fam][i]);
}

/* ---- what the tables' text says ---------------------------------------------------------- */

/* The data address an indirect register at data address a reaches (PIC18's INDFn,
 * POSTINCn, POSTDECn, PREINCn, PLUSWn), or a itself. */
static uint32_t p18_indirect(const state *s, uint32_t a)
{
    static const uint32_t base[3] = { 0xFEB, 0xFE3, 0xFDB };   /* PLUSWn */
    for (unsigned n = 0; n < 3; n++) {
        if (a < base[n] || a > base[n] + 4)
            continue;
        const uint32_t f = s->fsr[F_P18][n];
        switch (a - base[n]) {
        case 0: return (f + (uint32_t)(int32_t)(int8_t)s->w) & 0xFFF;   /* PLUSW */
        case 1: return (f + 1) & 0xFFF;                                 /* PREINC */
        default: return f;                                              /* POSTDEC, POSTINC, INDF */
        }
    }
    return a;
}

/* Whether an instruction of row r, word w, writes its file register operand. */
static bool writes_f(const model *md, const pic_manual_row *r, uint32_t w)
{
    const char *n = r->name;
    if (starts(n, "MOVWF") || starts(n, "CLRF") || starts(n, "SETF") || starts(n, "NEGF") || starts(n, "BCF")
        || starts(n, "BSF") || starts(n, "BTG"))
        return true;
    if (!strstr(n, "f, d"))
        return false;
    const unsigned dbit = md->fam == F_BASE ? 5 : md->fam == F_P18 ? 9 : 7;
    return (w >> dbit) & 1;
}

/* Whether the instruction writes PCL in state s. */
static bool writes_pcl(const model *md, const pic_manual_row *r, uint32_t w, const state *s)
{
    const uint16_t *fsr = s->fsr[md->fam];
    if (md->fam == F_ENH && starts(r->name, "MOVWI")) {
        uint32_t a;
        if (strstr(r->name, "k[n]")) {
            const unsigned n = (w >> 6) & 1;
            a = (fsr[n] + (uint32_t)(int32_t)((int8_t)((w & 0x3F) << 2) >> 2)) & 0xFFFF;
        } else {
            const unsigned n = (w >> 2) & 1, mm = w & 3;
            a = mm == 0 ? (fsr[n] + 1u) & 0xFFFF : mm == 1 ? (fsr[n] - 1u) & 0xFFFF : fsr[n];
        }
        return a < 0x1000 && (a & 0x7F) == 0x02;
    }
    if (!writes_f(md, r, w))
        return false;
    switch (md->fam) {
    case F_BASE: {
        const uint32_t f = w & 0x1F, a = f == 0 ? fsr[0] : f;
        return (a & 0x1F) == 0x02;
    }
    case F_MID: {
        const uint32_t f = w & 0x7F, a = f == 0 ? fsr[0] : f;
        return (a & 0x7F) == 0x02;
    }
    case F_ENH: {
        const uint32_t f = w & 0x7F, a = f <= 1 ? fsr[f] : f;
        return a < 0x1000 && (a & 0x7F) == 0x02;
    }
    default: {
        const uint32_t f = w & 0xFF;
        uint32_t a;
        if ((w >> 8) & 1)
            a = (uint32_t)s->bsr << 8 | f;
        else if (f >= 0x60)
            a = 0xF00 | f;
        else
            a = md->xinst ? (fsr[2] + f) & 0xFFF : f;
        return p18_indirect(s, a) == 0xFF9;
    }
    }
}

/* Whether an enhanced-core instruction reaches program memory through an FSR. */
static bool enh_prog(const pic_manual_row *r, uint32_t w, const state *s)
{
    const uint16_t *fsr = s->fsr[F_ENH];
    uint32_t a;
    if (starts(r->name, "MOVIW") || starts(r->name, "MOVWI")) {
        if (strstr(r->name, "k[n]")) {
            a = (fsr[(w >> 6) & 1] + (uint32_t)(int32_t)((int8_t)((w & 0x3F) << 2) >> 2)) & 0xFFFF;
        } else {
            const unsigned n = (w >> 2) & 1, mm = w & 3;
            a = mm == 0 ? (fsr[n] + 1u) & 0xFFFF : mm == 1 ? (fsr[n] - 1u) & 0xFFFF : fsr[n];
        }
    } else if (strstr(r->name, " f") && (w & 0x7F) <= 1 && !starts(r->name, "TRIS")) {
        a = fsr[w & 1];
    } else {
        return false;
    }
    return a >= 0x8000;
}

/* The figures of a cycles entry: n (1, 2 or 3) into f. */
static unsigned figures(const char *e, unsigned f[3])
{
    unsigned n = 0;
    for (const char *p = e; *p && n < 3; p++)
        if (*p >= '1' && *p <= '9')
            f[n++] = (unsigned)(*p - '0');
    return n;
}

/* per row and model: 1 no skip / not taken, 2 skip (one word) / taken, 4 skip over two words */
static uint8_t seen_row[N_MODELS][128];
static unsigned seen_pcl[N_MODELS][4], seen_prog[2];

static size_t row_index(const model *md, const pic_manual_row *r)
{
    const table t = family_table(md->fam);
    if (r >= t.rows && r < t.rows + t.n)
        return (size_t)(r - t.rows);
    return 100 + (size_t)(r - pic18_xinst_manual);
}

static void run_all(unsigned mi, clock_kind k, unsigned stride)
{
    const model *md = &models[mi];
    const char *mn = md->name;
    const uint32_t slots = md->prog_bytes / 8;
    for (unsigned si = 0; si < 4; si++) {
        const state *s = &states[si];
        for (uint32_t base = 0; base < md->encodings; base += slots) {
            uam_machine *m = rig(md, k);
            uam_hart *h = uam_machine_hart(m, 0);
            uam_clock *root = uam_machine_clock(m);
            load(m, md, base);
            for (uint32_t i = (si * 7 + mi) % stride; i < slots && base + i < md->encodings; i += stride) {
                const uint32_t w = base + i, at = CODE + 8 * i;
                set_state(m, md, s);
                uam_hart_set_pc(h, at);
                const uint64_t c0 = uam_hart_cycles(h), i0 = uam_hart_icount(h), t0 = uam_clock_now(root);
                const uam_stop_reason why = uam_machine_run(m, 1);
                const uint64_t di = uam_hart_icount(h) - i0;
                uint64_t dc = uam_hart_cycles(h) - c0;
                const uint64_t dt = uam_clock_now(root) - t0;
                const uint32_t pc = (uint32_t)uam_hart_pc(h);
                uam_machine_cpu(m, 0)->waiting = false;
                CHECK(di == 1, "%s %04X on the %s: %llu instructions (%s)", mn, w, kind[k], ULL(di),
                      uam_stop_reason_str(why));
                if (k == CLOCK_INSN) {
                    CHECK(dc == 0 && dt == 1, "%s %04X on the instruction clock: %llu cycles, %llu ticks", mn, w,
                          ULL(dc), ULL(dt));
                    continue;
                }
                CHECK(dt == dc, "%s %04X: %llu root ticks for %llu cycles", mn, w, ULL(dt), ULL(dc));
                if (k == CLOCK_UNIT) {
                    CHECK(dc == 1, "%s %04X on unit cost: %llu", mn, w, ULL(dc));
                    continue;
                }
                const pic_manual_row *r = row_of(md, w);
                const bool mid_extra = (md->fam == F_MID && (w == 0x0062 || (w >= 0x0065 && w <= 0x0067)))
                                       || (md->fam == F_ENH && w == 0x0040);
                if (why == UAM_STOP_DEBUG) {   /* not on this model */
                    CHECK(dc == 1, "%s %04X (%s), a debug stop: %llu cycles", mn, w, r ? r->name : "no row", ULL(dc));
                    continue;
                }
                if (!r && !mid_extra) {
                    CHECK(0, "%s %04X runs where the table has no row", mn, w);
                    continue;
                }
                if (mid_extra) {
                    CHECK(dc == 1, "%s %04X (OPTION, TRIS, NOP): %llu cycles", mn, w, ULL(dc));
                    continue;
                }
                unsigned fig[3] = { 0, 0, 0 };
                const unsigned nf = figures(r->cycles, fig);
                const size_t ri = row_index(md, r);
                const uint32_t next = at + 2u * r->words;
                uint64_t want = fig[0];
                if (writes_pcl(md, r, w, s)) {
                    want = fig[0] < 2 ? 2 : fig[0];   /* the PC changed */
                    seen_pcl[mi][si]++;
                } else if (is_bcc(r->name)) {
                    const unsigned t = s->flags ^ ((w >> 8) & 1);
                    const uint32_t target = (next + 2u * (uint32_t)(int32_t)(int8_t)(w & 0xFF)) & 0xFFFF;
                    CHECK(pc == (t ? target : next), "%s %04X %s: pc %X, taken %u", mn, w, r->name, pc, t);
                    seen_row[mi][ri] |= (uint8_t)(1u << t);
                    want = fig[t];
                } else if (is_skip(r->name)) {
                    unsigned sk = pc == next ? 0 : pc == next + 2 ? 1 : 9;
                    CHECK(sk <= 1 && nf >= 2, "%s %04X %s: pc %X after %X", mn, w, r->name, pc, next);
                    if (sk == 1 && next2_of(md, i)) {   /* the second word runs as a NOP */
                        const uint64_t i1 = uam_hart_icount(h);
                        uam_machine_run(m, 1);
                        CHECK(uam_hart_icount(h) - i1 == 1 && uam_hart_pc(h) == next + 4,
                              "%s %04X %s: over the two-word instruction to %llX", mn, w, r->name,
                              ULL(uam_hart_pc(h)));
                        dc = uam_hart_cycles(h) - c0;
                        sk = 2;
                    }
                    if (sk <= 2 && sk < nf) {
                        seen_row[mi][ri] |= (uint8_t)(1u << sk);
                        want = fig[sk];
                    }
                }
                if (md->fam == F_ENH && enh_prog(r, w, s)) {
                    want += 1;
                    seen_prog[1]++;
                } else if (md->fam == F_ENH && (starts(r->name, "MOVIW") || starts(r->name, "MOVWI"))) {
                    seen_prog[0]++;
                }
                CHECK(dc == want, "%s %04X %s on the cycle clock (state %u): %llu cycles, the table %llu (%s)", mn,
                      w, r->name, si, ULL(dc), ULL(want), r->cycles);
            }
            uam_exec_stats st;
            uam_hart_get_stats(h, &st);
            CHECK(jit_on ? st.blocks_native > 0 : !st.blocks_native, "%s on the %s: %llu blocks native", mn,
                  kind[k], ULL(st.blocks_native));
            tm_free(m);
        }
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

/* `L: DECFSZ cnt, F; GOTO L; GOTO L` (PIC18: BRA for GOTO), cnt = 0: 255 passes of 1 + 2,
 * the last 2 + 2, over and over: a timer at T fires at the first instruction boundary at or
 * past T. */
static void test_loop(unsigned mi)
{
    static const uint64_t Ts[] = { 1, 2, 3, 4, 100, 768, 769, 770, 771, 4095, 100003 };
    const model *md = &models[mi];
    uint16_t code[3];
    switch (md->fam) {
    case F_BASE: code[0] = 0x2F0; code[1] = code[2] = 0xB00; break;                 /* 0x10; GOTO 0x100 */
    case F_P18:  code[0] = 0x2E20; code[1] = 0xD7FE; code[2] = 0xD7FD; break;        /* 0x020; BRA 0x200 */
    default:     code[0] = 0x0BA0; code[1] = code[2] = 0x2900; break;                /* 0x20; GOTO 0x100 */
    }
    for (int sk = 0; sk < 2; sk++) {
        setenv("UAM_SPIN_SKIP", sk ? "0" : "1", 1);
        for (size_t i = 0; i < UAM_ARRAY_LEN(Ts); i++) {
            uam_machine *m = rig(md, CLOCK_CYCLE);
            uam_hart *h = uam_machine_hart(m, 0);
            set_state(m, md, &states[2]);   /* every data byte 0 */
            for (unsigned j = 0; j < 3; j++)
                put16(m, 0x200 + 2 * j, code[j]);
            uam_hart_set_pc(h, 0x200);
            fire f = { .m = m };
            uam_timer_init(&f.t, fired, &f);
            uam_clock_arm(uam_machine_clock(m), &f.t, Ts[i]);
            uam_machine_set_max_time(m, Ts[i] + 1000);
            uam_machine_run(m, 0);
            uint64_t want = 0;
            for (unsigned cnt = 0, j = 0; want < Ts[i]; j++) {   /* instruction by instruction */
                if (j % 2 == 0) {                                 /* DECFSZ */
                    cnt = (cnt + 255) & 0xFF;
                    want += cnt ? 1 : 2;
                } else {
                    want += 2;                                    /* GOTO (or BRA) */
                }
            }
            CHECK(f.n == 1 && f.at == want, "%s loop, T %llu: fired %u at %llu, want %llu", md->name, ULL(Ts[i]),
                  f.n, ULL(f.at), ULL(want));
            tm_free(m);
        }
    }
    unsetenv("UAM_SPIN_SKIP");
}

/* ---- pic-ref's options --------------------------------------------------------------------- */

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
    if (uam_board_pic_ref.build(w, &cfg) != UAM_OK || uam_world_seal(w) != UAM_OK) {
        uam_world_free(w);
        return NULL;
    }
    return w;
}

static void test_board(void)
{
    static const struct { const char *model, *clock, *osc; uint64_t hz; bool cyc, timer; } cases[] = {
        { NULL, NULL, NULL, UAM_CLOCK_DEFAULT_HZ, false, true },
        { "mid", "insn", NULL, UAM_CLOCK_DEFAULT_HZ, false, true },
        { NULL, "cycle", NULL, 4000000, true, true },
        { "enhanced", "cycle", "32000000", 32000000, true, true },
        { "baseline", "cycle", NULL, 4000000, true, false },
        { "mid", "insn", "20000000", 20000000, false, true },
        { "pic18", "unit", "8000000", 8000000, false, true },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(cases); i++) {
        uam_world *w = board(cases[i].model, cases[i].clock, cases[i].osc);
        CHECK(w, "pic-ref model=%s clock=%s osc=%s builds", cases[i].model, cases[i].clock, cases[i].osc);
        if (!w)
            continue;
        uam_machine *m = uam_world_machine(w, 0);
        uam_clock *root = uam_machine_clock(m), *hc = uam_hart_clock(uam_machine_hart(m, 0));
        CHECK(uam_clock_hz(root) == cases[i].hz, "clock=%s osc=%s: the root at %llu Hz", cases[i].clock,
              cases[i].osc, ULL(uam_clock_hz(root)));
        uam_brick *tb = uam_machine_find(m, "timer0");
        CHECK(!tb == !cases[i].timer, "model=%s: a timer %d", cases[i].model, tb != NULL);
        uam_clock *tc = tb ? uam_device_clock(uam_device_of(tb)) : NULL;
        if (cases[i].cyc) {
            uint64_t num, den;
            uam_clock_rate(hc, &num, &den);
            CHECK(hc != root && num * 4 == cases[i].hz * den, "the hart's clock at osc / 4: %llu / %llu",
                  ULL(num), ULL(den));
            CHECK(!tb || tc == hc, "the timer counts on the hart's clock");
        } else {
            CHECK(!tb || tc == root, "clock=%s: the timer on the root", cases[i].clock);
        }
        uam_world_free(w);
    }
    CHECK(!board(NULL, "cycle", "0"), "osc=0 refused");
    CHECK(!board(NULL, "cycle", "4MHz"), "osc=4MHz refused");
    CHECK(!board(NULL, "cycles", NULL), "clock=cycles refused");
}

int main(int argc, char **argv)
{
    /* every third word by default, a different third in each state; an argument of 1 runs
     * every word in every state */
    const unsigned stride = argc > 1 ? (unsigned)strtoul(argv[1], NULL, 0) : 3;
    models[0] = (model){ "baseline", uam_pic_baseline_ref, F_BASE, false, 0x1000, 4096 };
    models[1] = (model){ "mid", uam_pic_mid_ref, F_MID, false, 0x4000, 16384 };
    models[2] = (model){ "enhanced", uam_pic_enhanced_ref, F_ENH, false, 0x4000, 65536 };
    models[3] = (model){ "pic18", uam_pic18_ref, F_P18, false, 0x10000, 65536 };
    models[4] = (model){ "pic18-xinst", uam_pic18_ref, F_P18, true, 0x10000, 65536 };
    models[4].cfg.features |= UAM_PIC_F_XINST;
    test_board();
    for (int j = 0; j < 2; j++) {
        jit_on = j;
        memset(seen_row, 0, sizeof(seen_row));
        memset(seen_pcl, 0, sizeof(seen_pcl));
        memset(seen_prog, 0, sizeof(seen_prog));
        for (unsigned mi = 0; mi < N_MODELS; mi++) {
            run_all(mi, CLOCK_CYCLE, stride);
            run_all(mi, CLOCK_UNIT, stride * 16);
            run_all(mi, CLOCK_INSN, stride * 16);
            test_loop(mi);
        }
        /* every skip skipped and did not (PIC18: over two words too), every branch went both
         * ways, PCL was written directly and through an FSR (state 3), and an enhanced FSR
         * reached program memory and did not */
        for (unsigned mi = 0; mi < N_MODELS; mi++) {
            const model *md = &models[mi];
            for (int t = 0; t < 2; t++) {
                table tb = family_table(md->fam);
                if (t) {
                    if (!md->xinst)
                        break;
                    tb = (table){ pic18_xinst_manual, UAM_ARRAY_LEN(pic18_xinst_manual) };
                }
                for (size_t i = 0; i < tb.n; i++) {
                    const pic_manual_row *r = &tb.rows[i];
                    unsigned want = is_bcc(r->name) ? 3 : is_skip(r->name) ? (md->fam == F_P18 ? 7 : 3) : 0;
                    const uint8_t got = seen_row[mi][row_index(md, r)];
                    CHECK((got & want) == want, "%s on %s: ways seen %#x of %#x", r->name, md->name, got, want);
                }
            }
            for (unsigned si = 0; si < 4; si++)
                CHECK(si == 2 || seen_pcl[mi][si], "%s, state %u: a PCL write seen", md->name, si);
        }
        CHECK(seen_prog[0] && seen_prog[1], "enhanced: program memory reached %u times, not %u", seen_prog[1],
              seen_prog[0]);
    }
    printf("test_cycles_pic: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
