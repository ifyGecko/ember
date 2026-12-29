/*
 * test_spu.c - The SPU ISA module (isa/spu) on the interpreter and the JIT, its programs
 * assembled by spu_asm.h.
 *
 * What is expected is written out from the SPU ISA, Version 1.2, and the CBEA, Version 1.02,
 * or comes from a model of its own (`model` below, with spu_fp_model.h for the floating point,
 * which test_spu_fp.c tests) that keeps registers as sixteen bytes, byte 0 first, computes an
 * element at a time from the ISA's formulas and shares only the decoder (test_spu_decode.c's
 * subject) with the module:
 *
 *   - every instruction that computes a register from registers and immediates on written-out
 *     values, and on edges and random values against the model, with RT each of the sources;
 *     every count of the shifts and rotates, every control byte of a shuffle, every pair of
 *     bytes of the byte instructions, every bit pattern of the masks
 *   - loads and stores: the four address forms, the 4 ignored bits, addresses beyond the
 *     local store at either end, two sizes of it, the byte order
 *   - branches: every condition on values that differ in one half of the preferred slot,
 *     taken and not, the link register's four words, a target in the register the link is
 *     written to, targets modulo the local store, the last word's successor, the D and E bits
 *   - stop, stopd, the halts at their edges, invalid instructions, what an exception hook
 *     sees of them; run control: status, the next pc, starting, stopping, continuing
 *   - random programs of all of these, with registers and memory that overlap and code that
 *     is stored to, run in pieces: every register, the pc, the status and the local store
 *   - snapshots cut at every instruction, into the other backend; what a restore refuses
 *   - the debugger's view, the model's refusals, two harts with a local store each
 */
#include <stdio.h>
#include <string.h>

#include "spu_asm.h"
#include "spu_fp_model.h"
#include "test_machine.h"
#include "uam/debug.h"
#include "uam/isa/spu.h"
#include "uam/snapshot.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

#define EQ(got, want, what) do {                                           \
        uint64_t g_ = (got), w_ = (want);                                  \
        CHECK(g_ == w_, "%s: got 0x%llx want 0x%llx", what,                \
              (unsigned long long)g_, (unsigned long long)w_);             \
    } while (0)

#define LS_SIZE 0x40000u

static bool jit;   /* the backend under test */

typedef struct quad { uint8_t b[16]; } quad;   /* a register: byte element 0 first */

static quad words(uint32_t a, uint32_t b, uint32_t c, uint32_t d)
{
    const uint32_t w[4] = { a, b, c, d };
    quad q;
    for (unsigned k = 0; k < 16; k++)
        q.b[k] = (uint8_t)(w[k / 4] >> (24 - 8 * (k % 4)));
    return q;
}

static quad splat(uint32_t w) { return words(w, w, w, w); }

static uint32_t word_of(quad q, unsigned k)
{
    return (uint32_t)q.b[4 * k] << 24 | (uint32_t)q.b[4 * k + 1] << 16 | (uint32_t)q.b[4 * k + 2] << 8
         | q.b[4 * k + 3];
}

/* ---- a machine ---- */

static uam_hart *hart(uam_machine *m) { return uam_machine_hart(m, 0); }
static uam_cpu *cpu0(uam_machine *m) { return uam_machine_cpu(m, 0); }

static uam_machine *machine_on(bool on_jit, const uam_spu_config *cfg, uint32_t ram)
{
    uam_machine *m = tm_new(&uam_isa_spu);
    if (!m)
        exit(1);
    if (on_jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ls", 0, ram) == UAM_OK, "map the local store");
    if (cfg)
        CHECK(uam_spu_configure(hart(m), cfg) == UAM_OK, "configure");
    return tm_seal_at(m, 0);
}

/* with the optional instructions */
static const uam_spu_config whole = { .name = "whole", .ls_size = LS_SIZE, .options = UAM_SPU_OPT_DFCMP };

static uam_machine *machine(void) { return machine_on(jit, &whole, LS_SIZE); }

static void put32(uam_machine *m, uint32_t a, uint32_t w)
{
    const uint8_t b[4] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, 4) == UAM_OK, "load a word at 0x%x", a);
}

static void put_quad(uam_machine *m, uint32_t a, quad q)
{
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, q.b, 16) == UAM_OK, "load a quadword at 0x%x", a);
}

static quad mem_quad(uam_machine *m, uint32_t a)
{
    quad q;
    CHECK(uam_debug_read(hart(m), a, true, q.b, 16, NULL, 0) == 16, "read a quadword at 0x%x", a);
    return q;
}

/* isa/spu/spu.h's layout: byte element k of register n at 16 * n + 15 - k */
static quad get_r(uam_machine *m, unsigned n)
{
    quad q;
    for (unsigned k = 0; k < 16; k++)
        q.b[k] = (uint8_t)uam_cpu_reg_read(cpu0(m), 16 * n + 15 - k, 8);
    return q;
}

static void set_r(uam_machine *m, unsigned n, quad q)
{
    for (unsigned k = 0; k < 16; k++)
        uam_cpu_reg_write(cpu0(m), 16 * n + 15 - k, 8, q.b[k]);
}

static void check_quad(quad got, quad want, const char *what)
{
    CHECK(!memcmp(&got, &want, 16), "%s: %08x %08x %08x %08x want %08x %08x %08x %08x", what, word_of(got, 0),
          word_of(got, 1), word_of(got, 2), word_of(got, 3), word_of(want, 0), word_of(want, 1), word_of(want, 2),
          word_of(want, 3));
}

static void check_r(uam_machine *m, unsigned n, quad want, const char *what) { check_quad(get_r(m, n), want, what); }

/* Run n instructions from pc on. */
static void run_at(uam_machine *m, uint32_t pc, unsigned n)
{
    uam_hart_set_pc(hart(m), pc);
    const uam_stop_reason r = uam_machine_run(m, n);
    CHECK(r == UAM_STOP_INSN_LIMIT, "ran %u instructions from 0x%x: %s", n, pc, uam_stop_reason_str(r));
}

static uint32_t rnd(void)
{
    static uint64_t x = 0x9E3779B97F4A7C15;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return (uint32_t)(x >> 16);
}

/* ---- the model ---- */

typedef struct model {
    quad     r[128];
    uint32_t pc, mask;    /* mask: LSLR */
    uint32_t status;      /* as uam_spu_status */
    uint32_t fpscr[4];
    bool     ie;
    uint8_t  ls[LS_SIZE];
} model;

static uint32_t ls32(const model *M, uint32_t a)
{
    return (uint32_t)M->ls[a] << 24 | (uint32_t)M->ls[a + 1] << 16 | (uint32_t)M->ls[a + 2] << 8 | M->ls[a + 3];
}

static uint32_t halfword_of(quad q, unsigned k) { return (uint32_t)q.b[2 * k] << 8 | q.b[2 * k + 1]; }

static quad halfwords(const uint32_t h[8])
{
    return words(h[0] << 16 | (h[1] & 0xFFFF), h[2] << 16 | (h[3] & 0xFFFF), h[4] << 16 | (h[5] & 0xFFFF),
                 h[6] << 16 | (h[7] & 0xFFFF));
}

/* The carry out of the 32-bit sum x + y + c. */
static uint32_t carry(uint32_t x, uint32_t y, uint32_t c) { return (uint32_t)(((uint64_t)x + y + c) >> 32); }

static int32_t s16(uint32_t v) { return (int32_t)(v & 0xFFFF) - ((v & 0x8000) ? 0x10000 : 0); }
static int32_t s8(uint32_t v) { return (int32_t)(v & 0xFF) - ((v & 0x80) ? 0x100 : 0); }

/* The ISA's loops over the bits of an element of w bits, bit 0 its first (section 6). `s` is
 * the count that the instruction's page computes. */
typedef enum { SHL, ROT, ROTM, ROTMA } shift_op;
static uint32_t shifted(shift_op op, unsigned w, uint32_t t, uint32_t s)
{
    uint32_t r = 0;
    for (unsigned b = 0; b < w; b++) {
        bool from;
#define BIT(n) (t >> (w - 1 - (n)) & 1)
        if (op == SHL)
            from = b + s < w && BIT(b + s);
        else if (op == ROT)
            from = b + s < w ? BIT(b + s) : BIT(b + s - w);
        else
            from = b >= s ? BIT(b - s) : op == ROTMA && BIT(0);
#undef BIT
        r = r << 1 | from;
    }
    return r;
}

/* and over the quadword's: s counts bits */
static quad quad_shifted(shift_op op, quad a, uint32_t s)
{
    quad r = { { 0 } };
    for (unsigned b = 0; b < 128; b++) {
        int from = op == ROTM ? (int)b - (int)s : (int)(b + s);
        if (op == ROT)
            from %= 128;
        if (from >= 0 && from < 128 && (a.b[from / 8] >> (7 - from % 8) & 1))
            r.b[b / 8] |= (uint8_t)(0x80 >> b % 8);
    }
    return r;
}

/* ISA 3: the control for shufb that inserts `size` bytes at `address`; its Appendix B */
static quad insertion(unsigned size, uint32_t address)
{
    quad q;
    const unsigned t = address & 15 & ~(size - 1);
    for (unsigned k = 0; k < 16; k++)
        q.b[k] = (uint8_t)(0x10 + k);
    for (unsigned k = 0; k < size; k++)
        q.b[t + k] = (uint8_t)(size >= 4 ? k : 4 - size + k);
    return q;
}

/* fsm, fsmh, fsmb: n elements by the last n bits of v; gb, gbh, gbb: the opposite */
static quad form(unsigned n, uint32_t v)
{
    quad q;
    for (unsigned k = 0; k < 16; k++)
        q.b[k] = v >> (n - 1 - k * n / 16) & 1 ? 0xFF : 0;
    return q;
}
static quad gather(unsigned n, quad a)
{
    uint32_t v = 0;
    for (unsigned k = 1; k <= n; k++)
        v = v << 1 | (a.b[k * 16 / n - 1] & 1);
    return words(v, 0, 0, 0);
}

static unsigned ones(uint32_t v) { return v ? (v & 1) + ones(v >> 1) : 0; }
static unsigned leading_zeros(uint32_t v) { return v >> 31 ? 0 : v ? 1 + leading_zeros(v << 1) : 32; }

static uint8_t shuffled(quad a, quad b, uint8_t c)   /* ISA Table 5-1 */
{
    if ((c & 0xC0) == 0x80)
        return 0;
    if ((c & 0xE0) == 0xC0)
        return 0xFF;
    if ((c & 0xE0) == 0xE0)
        return 0x80;
    return (c & 0x1F) < 16 ? a.b[c & 0x1F] : b.b[(c & 0x1F) - 16];
}

/* An instruction on registers alone: its RT. False if it is no such instruction. */
static bool model_data(spu_insn i, quad a, quad b, quad c, quad t, quad *out)
{
    const uint32_t s = (uint32_t)i.imm, a0 = word_of(a, 0), b0 = word_of(b, 0);
    uint32_t w[4], h[8];
    quad q = t;
/* x, y, z: the element of RA, RB and RC */
#define EACH_WORD(e) for (unsigned k = 0; k < 4; k++) { const uint32_t x = word_of(a, k), y = word_of(b, k); \
                         (void)x; (void)y; w[k] = (e); } q = words(w[0], w[1], w[2], w[3]); break
#define EACH_HALF(e) for (unsigned k = 0; k < 8; k++) { const uint32_t x = halfword_of(a, k), y = halfword_of(b, k); \
                         (void)x; (void)y; h[k] = (e); } q = halfwords(h); break
#define EACH_BYTE(e) for (unsigned k = 0; k < 16; k++) { const uint8_t x = a.b[k], y = b.b[k], z = c.b[k]; \
                         (void)x; (void)y; (void)z; q.b[k] = (uint8_t)(e); } break
    switch (i.op) {
    case SPU_OP_ilh:   EACH_HALF(s);
    case SPU_OP_ilhu:  EACH_WORD(s << 16);
    case SPU_OP_il:    EACH_WORD(s);
    case SPU_OP_ila:   EACH_WORD(s);
    case SPU_OP_iohl:  EACH_WORD(word_of(t, k) | (s & 0xFFFF));
    case SPU_OP_fsmbi: EACH_BYTE(s >> (15 - k) & 1 ? 0xFF : 0);
    case SPU_OP_a:     EACH_WORD(x + y);
    case SPU_OP_ai:    EACH_WORD(x + s);
    case SPU_OP_ah:    EACH_HALF(x + y);
    case SPU_OP_ahi:   EACH_HALF(x + s);
    case SPU_OP_sf:    EACH_WORD(y + ~x + 1);
    case SPU_OP_sfi:   EACH_WORD(s + ~x + 1);
    case SPU_OP_sfh:   EACH_HALF(y + ~x + 1);
    case SPU_OP_sfhi:  EACH_HALF(s + ~x + 1);
    case SPU_OP_and:   EACH_BYTE(x & y);
    case SPU_OP_andc:  EACH_BYTE(x & ~y);
    case SPU_OP_or:    EACH_BYTE(x | y);
    case SPU_OP_orc:   EACH_BYTE(x | ~y);
    case SPU_OP_xor:   EACH_BYTE(x ^ y);
    case SPU_OP_nand:  EACH_BYTE(~(x & y));
    case SPU_OP_nor:   EACH_BYTE(~(x | y));
    case SPU_OP_eqv:   EACH_BYTE(x ^ ~y);
    case SPU_OP_selb:  EACH_BYTE((z & y) | (~z & x));
    case SPU_OP_andbi: EACH_BYTE(x & s);
    case SPU_OP_orbi:  EACH_BYTE(x | s);
    case SPU_OP_xorbi: EACH_BYTE(x ^ s);
    case SPU_OP_andhi: EACH_HALF(x & s);
    case SPU_OP_orhi:  EACH_HALF(x | s);
    case SPU_OP_xorhi: EACH_HALF(x ^ s);
    case SPU_OP_andi:  EACH_WORD(x & s);
    case SPU_OP_ori:   EACH_WORD(x | s);
    case SPU_OP_xori:  EACH_WORD(x ^ s);
    case SPU_OP_orx:   q = words(a0 | word_of(a, 1) | word_of(a, 2) | word_of(a, 3), 0, 0, 0); break;
    case SPU_OP_cbd: q = insertion(1, a0 + s); break;
    case SPU_OP_cbx: q = insertion(1, a0 + b0); break;
    case SPU_OP_chd: q = insertion(2, a0 + s); break;
    case SPU_OP_chx: q = insertion(2, a0 + b0); break;
    case SPU_OP_cwd: q = insertion(4, a0 + s); break;
    case SPU_OP_cwx: q = insertion(4, a0 + b0); break;
    case SPU_OP_cdd: q = insertion(8, a0 + s); break;
    case SPU_OP_cdx: q = insertion(8, a0 + b0); break;
#define CARRY_IN (word_of(t, k) & 1)
#define RT_WORD  word_of(t, k)
    case SPU_OP_addx: EACH_WORD(x + y + CARRY_IN);
    case SPU_OP_sfx: EACH_WORD(y + ~x + CARRY_IN);
    case SPU_OP_cg: EACH_WORD(carry(x, y, 0));
    case SPU_OP_cgx: EACH_WORD(carry(x, y, CARRY_IN));
    case SPU_OP_bg: EACH_WORD(y >= x);
    case SPU_OP_bgx: EACH_WORD(CARRY_IN ? y >= x : y > x);
    case SPU_OP_mpy: EACH_WORD((uint32_t)(s16(x) * s16(y)));
    case SPU_OP_mpyu: EACH_WORD((x & 0xFFFF) * (y & 0xFFFF));
    case SPU_OP_mpyi: EACH_WORD((uint32_t)(s16(x) * i.imm));
    case SPU_OP_mpyui: EACH_WORD((x & 0xFFFF) * (s & 0xFFFF));
    case SPU_OP_mpya: EACH_WORD((uint32_t)(s16(x) * s16(y)) + word_of(c, k));
    case SPU_OP_mpyh: EACH_WORD((uint32_t)(s16(x >> 16) * s16(y)) << 16);
    case SPU_OP_mpys: EACH_WORD((uint32_t)s16((uint32_t)(s16(x) * s16(y)) >> 16));
    case SPU_OP_mpyhh: EACH_WORD((uint32_t)(s16(x >> 16) * s16(y >> 16)));
    case SPU_OP_mpyhhu: EACH_WORD((x >> 16) * (y >> 16));
    case SPU_OP_mpyhha: EACH_WORD((uint32_t)(s16(x >> 16) * s16(y >> 16)) + RT_WORD);
    case SPU_OP_mpyhhau: EACH_WORD((x >> 16) * (y >> 16) + RT_WORD);
#undef CARRY_IN
#undef RT_WORD
    case SPU_OP_clz: EACH_WORD(leading_zeros(x));
    case SPU_OP_cntb: EACH_BYTE(ones(x));
    case SPU_OP_fsmb: q = form(16, a0); break;
    case SPU_OP_fsmh: q = form(8, a0); break;
    case SPU_OP_fsm: q = form(4, a0); break;
    case SPU_OP_gbb: q = gather(16, a); break;
    case SPU_OP_gbh: q = gather(8, a); break;
    case SPU_OP_gb: q = gather(4, a); break;
    case SPU_OP_avgb: EACH_BYTE((x + y + 1) / 2);
    case SPU_OP_absdb: EACH_BYTE(y > x ? y - x : x - y);
    case SPU_OP_sumb:
        for (unsigned k = 0; k < 8; k++) {   /* RB's sums on the left */
            const uint8_t *from = (k & 1 ? a.b : b.b) + k / 2 * 4;
            h[k] = (uint32_t)from[0] + from[1] + from[2] + from[3];
        }
        q = halfwords(h);
        break;
    case SPU_OP_xsbh: EACH_HALF((uint32_t)s8(x));
    case SPU_OP_xshw: EACH_WORD((uint32_t)s16(x));
    case SPU_OP_xswd: EACH_WORD(k & 1 ? x : word_of(a, k + 1) >> 31 ? 0xFFFFFFFF : 0);
    case SPU_OP_shufb: EACH_BYTE(shuffled(a, b, z));
    case SPU_OP_shlh: EACH_HALF(shifted(SHL, 16, x, y & 31));
    case SPU_OP_shlhi: EACH_HALF(shifted(SHL, 16, x, s & 31));
    case SPU_OP_roth: EACH_HALF(shifted(ROT, 16, x, y & 15));
    case SPU_OP_rothi: EACH_HALF(shifted(ROT, 16, x, s & 15));
    case SPU_OP_rothm: EACH_HALF(shifted(ROTM, 16, x, (0 - y) & 31));
    case SPU_OP_rothmi: EACH_HALF(shifted(ROTM, 16, x, (0 - s) & 31));
    case SPU_OP_rotmah: EACH_HALF(shifted(ROTMA, 16, x, (0 - y) & 31));
    case SPU_OP_rotmahi: EACH_HALF(shifted(ROTMA, 16, x, (0 - s) & 31));
    case SPU_OP_shl: EACH_WORD(shifted(SHL, 32, x, y & 63));
    case SPU_OP_shli: EACH_WORD(shifted(SHL, 32, x, s & 63));
    case SPU_OP_rot: EACH_WORD(shifted(ROT, 32, x, y & 31));
    case SPU_OP_roti: EACH_WORD(shifted(ROT, 32, x, s & 31));
    case SPU_OP_rotm: EACH_WORD(shifted(ROTM, 32, x, (0 - y) & 63));
    case SPU_OP_rotmi: EACH_WORD(shifted(ROTM, 32, x, (0 - s) & 63));
    case SPU_OP_rotma: EACH_WORD(shifted(ROTMA, 32, x, (0 - y) & 63));
    case SPU_OP_rotmai: EACH_WORD(shifted(ROTMA, 32, x, (0 - s) & 63));
    case SPU_OP_shlqbi: q = quad_shifted(SHL, a, (b0 & 7)); break;
    case SPU_OP_shlqbii: q = quad_shifted(SHL, a, (s & 7)); break;
    case SPU_OP_shlqby: q = quad_shifted(SHL, a, (b0 & 31) * 8); break;
    case SPU_OP_shlqbyi: q = quad_shifted(SHL, a, (s & 31) * 8); break;
    case SPU_OP_shlqbybi: q = quad_shifted(SHL, a, ((b0 >> 3) & 31) * 8); break;
    case SPU_OP_rotqbi: q = quad_shifted(ROT, a, (b0 & 7)); break;
    case SPU_OP_rotqbii: q = quad_shifted(ROT, a, (s & 7)); break;
    case SPU_OP_rotqby: q = quad_shifted(ROT, a, (b0 & 15) * 8); break;
    case SPU_OP_rotqbyi: q = quad_shifted(ROT, a, (s & 15) * 8); break;
    case SPU_OP_rotqbybi: q = quad_shifted(ROT, a, ((b0 >> 3) & 15) * 8); break;
    case SPU_OP_rotqmbi: q = quad_shifted(ROTM, a, ((0 - b0) & 7)); break;
    case SPU_OP_rotqmbii: q = quad_shifted(ROTM, a, ((0 - s) & 7)); break;
    case SPU_OP_rotqmby: q = quad_shifted(ROTM, a, ((0 - b0) & 31) * 8); break;
    case SPU_OP_rotqmbyi: q = quad_shifted(ROTM, a, ((0 - s) & 31) * 8); break;
    case SPU_OP_rotqmbybi: q = quad_shifted(ROTM, a, ((0 - (b0 >> 3)) & 31) * 8); break;
    case SPU_OP_ceqb: EACH_BYTE(x == y ? 0xFF : 0);
    case SPU_OP_cgtb: EACH_BYTE(s8(y) < s8(x) ? 0xFF : 0);
    case SPU_OP_clgtb: EACH_BYTE(x > y ? 0xFF : 0);
    case SPU_OP_ceqbi: EACH_BYTE(x == (uint8_t)s ? 0xFF : 0);
    case SPU_OP_cgtbi: EACH_BYTE(s8((uint8_t)s) < s8(x) ? 0xFF : 0);
    case SPU_OP_clgtbi: EACH_BYTE(x > (uint8_t)s ? 0xFF : 0);
    case SPU_OP_ceqh: EACH_HALF(x == y ? 0xFFFF : 0);
    case SPU_OP_cgth: EACH_HALF(s16(y) < s16(x) ? 0xFFFF : 0);
    case SPU_OP_clgth: EACH_HALF(x > y ? 0xFFFF : 0);
    case SPU_OP_ceqhi: EACH_HALF(x == (s & 0xFFFF) ? 0xFFFF : 0);
    case SPU_OP_cgthi: EACH_HALF(s16((s & 0xFFFF)) < s16(x) ? 0xFFFF : 0);
    case SPU_OP_clgthi: EACH_HALF(x > (s & 0xFFFF) ? 0xFFFF : 0);
    case SPU_OP_ceq: EACH_WORD(x == y ? 0xFFFFFFFF : 0);
    case SPU_OP_cgt: EACH_WORD((int32_t)x > (int32_t)y ? 0xFFFFFFFF : 0);
    case SPU_OP_clgt: EACH_WORD(x > y ? 0xFFFFFFFF : 0);
    case SPU_OP_ceqi: EACH_WORD(x == s ? 0xFFFFFFFF : 0);
    case SPU_OP_cgti: EACH_WORD((int32_t)x > (int32_t)s ? 0xFFFFFFFF : 0);
    case SPU_OP_clgti: EACH_WORD(x > s ? 0xFFFFFFFF : 0);
    case SPU_OP_mfspr: q = splat(0); break;
    default:           return false;
    }
#undef EACH_WORD
#undef EACH_HALF
#undef EACH_BYTE
    *out = q;
    return true;
}

static model_table estimates;   /* spu_fp_model.h */

/* A floating-point instruction, on words. */
static bool model_floats(model *M, spu_insn i, quad a, quad b, quad c)
{
    uint32_t w[4][4];
    for (unsigned k = 0; k < 4; k++) {
        w[0][k] = word_of(a, k);
        w[1][k] = word_of(b, k);
        w[2][k] = word_of(c, k);
        w[3][k] = word_of(M->r[i.rt], k);
    }
    if (!m_float(&estimates, i, w[0], w[1], w[2], w[3], M->fpscr))
        return false;
    M->r[i.rt] = words(w[3][0], w[3][1], w[3][2], w[3][3]);
    return true;
}

/* One instruction. */
static void model_step(model *M)
{
    const uint32_t pc = M->pc, next = (pc + 4) & M->mask;
    const spu_insn i = spu_decode(ls32(M, pc));
    const quad a = M->r[i.ra], b = M->r[i.rb], c = M->r[i.rc], t = M->r[i.rt];
    const uint32_t a0 = word_of(a, 0), b0 = word_of(b, 0), t0 = word_of(t, 0), s = (uint32_t)i.imm;
    const uint32_t code = M->mask & ~3u;
    uint32_t ea = 0;
    bool taken = false;
    M->pc = next;
    if (model_data(i, a, b, c, t, &M->r[i.rt]) || model_floats(M, i, a, b, c))
        return;
    switch (i.op) {
    case SPU_OP_lqd: case SPU_OP_stqd: ea = s * 16 + a0; break;
    case SPU_OP_lqx: case SPU_OP_stqx: ea = a0 + b0; break;
    case SPU_OP_lqa: case SPU_OP_stqa: ea = s * 4; break;
    case SPU_OP_lqr: case SPU_OP_stqr: ea = s * 4 + pc; break;
    case SPU_OP_br:    M->pc = (pc + s * 4) & code; return;
    case SPU_OP_bra:   M->pc = (s * 4) & code; return;
    case SPU_OP_brsl:  M->pc = (pc + s * 4) & code; M->r[i.rt] = words(next, 0, 0, 0); return;
    case SPU_OP_brasl: M->pc = (s * 4) & code; M->r[i.rt] = words(next, 0, 0, 0); return;
    case SPU_OP_brnz:  if (t0 != 0) M->pc = (pc + s * 4) & code; return;
    case SPU_OP_brz:   if (t0 == 0) M->pc = (pc + s * 4) & code; return;
    case SPU_OP_brhnz: if ((t0 & 0xFFFF) != 0) M->pc = (pc + s * 4) & code; return;
    case SPU_OP_brhz:  if ((t0 & 0xFFFF) == 0) M->pc = (pc + s * 4) & code; return;
    case SPU_OP_bi:    taken = true; break;
    case SPU_OP_bisl:  taken = true; M->r[i.rt] = words(next, 0, 0, 0); break;
    case SPU_OP_biz:   taken = t0 == 0; break;
    case SPU_OP_binz:  taken = t0 != 0; break;
    case SPU_OP_bihz:  taken = (t0 & 0xFFFF) == 0; break;
    case SPU_OP_bihnz: taken = (t0 & 0xFFFF) != 0; break;
    case SPU_OP_heq:   if (a0 == b0) M->status = UAM_SPU_STATUS_HALTED; return;
    case SPU_OP_heqi:  if (a0 == s) M->status = UAM_SPU_STATUS_HALTED; return;
    case SPU_OP_hgt:   if ((int32_t)a0 > (int32_t)b0) M->status = UAM_SPU_STATUS_HALTED; return;
    case SPU_OP_hgti:  if ((int32_t)a0 > i.imm) M->status = UAM_SPU_STATUS_HALTED; return;
    case SPU_OP_hlgt:  if (a0 > b0) M->status = UAM_SPU_STATUS_HALTED; return;
    case SPU_OP_hlgti: if (a0 > s) M->status = UAM_SPU_STATUS_HALTED; return;
    case SPU_OP_stop:  M->status = UAM_SPU_STATUS_STOPPED | s << 16; return;
    case SPU_OP_stopd: M->status = UAM_SPU_STATUS_STOPPED | 0x3FFF0000u; return;
    case SPU_OP_nop: case SPU_OP_lnop: case SPU_OP_sync: case SPU_OP_dsync: case SPU_OP_mtspr:
    case SPU_OP_hbr: case SPU_OP_hbra: case SPU_OP_hbrr:
        return;
    default:
        M->status = UAM_SPU_STATUS_INVALID;
        M->pc = pc;
        return;
    }
    if (taken) {   /* an indirect branch */
        M->pc = a0 & code;
        if (i.feature == SPU_F_D || i.feature == SPU_F_E)
            M->ie = i.feature == SPU_F_E;
    }
    ea &= M->mask & ~15u;
    if (i.op == SPU_OP_lqd || i.op == SPU_OP_lqx || i.op == SPU_OP_lqa || i.op == SPU_OP_lqr)
        memcpy(M->r[i.rt].b, M->ls + ea, 16);
    else if (i.op == SPU_OP_stqd || i.op == SPU_OP_stqx || i.op == SPU_OP_stqa || i.op == SPU_OP_stqr)
        memcpy(M->ls + ea, t.b, 16);
}

/* ---- data instructions ---- */

static void test_written_out(uam_machine *m)
{
    const quad A = words(0x80000000, 0x7FFFFFFF, 0x00018000, 0xFFFF0001);
    const quad B = words(0x80000000, 0x00000001, 0xFFFF8000, 0x0001FFFF);
    const quad C = words(0xFFFF0000, 0x00FF00FF, 0x00000000, 0xFFFFFFFF);
    const quad T = words(0x12340000, 0x00005678, 0xFFFFFFFF, 0x80000001);
    const struct { const char *name; uint32_t insn; quad want; } t[] = {
        /* ISA 4 */
        { "ilh", spu_ilh(3, 0x8001), splat(0x80018001) },
        { "ilhu", spu_ilhu(3, 0x8001), splat(0x80010000) },
        { "il -32767", spu_il(3, 0x8001), splat(0xFFFF8001) },
        { "il 32767", spu_il(3, 0x7FFF), splat(0x00007FFF) },
        { "ila", spu_ila(3, 0x3FFFF), splat(0x0003FFFF) },
        { "iohl", spu_iohl(3, 0x8001), words(0x12348001, 0x0000D679, 0xFFFFFFFF, 0x80008001) },
        { "fsmbi", spu_fsmbi(3, 0x8005), words(0xFF000000, 0, 0, 0x00FF00FF) },
        { "fsmbi middle", spu_fsmbi(3, 0x0180), words(0, 0x000000FF, 0xFF000000, 0) },
        /* ISA 5; RA is register 4, RB 5, RC 6 */
        { "a", spu_a(3, 4, 5), words(0, 0x80000000, 0x00010000, 0x00010000) },
        { "ai", spu_ai(3, 4, -1), words(0x7FFFFFFF, 0x7FFFFFFE, 0x00017FFF, 0xFFFF0000) },
        { "ai 511", spu_ai(3, 4, 511), words(0x800001FF, 0x800001FE, 0x000181FF, 0xFFFF0200) },
        { "ah", spu_ah(3, 4, 5), words(0, 0x7FFF0000, 0, 0) },
        { "ahi", spu_ahi(3, 4, -512), words(0x7E00FE00, 0x7DFFFDFF, 0xFE017E00, 0xFDFFFE01) },
        { "sf", spu_sf(3, 4, 5), words(0, 0x80000002, 0xFFFE0000, 0x0002FFFE) },
        { "sfi", spu_sfi(3, 4, 1), words(0x80000001, 0x80000002, 0xFFFE8001, 0x00010000) },
        { "sfh", spu_sfh(3, 4, 5), words(0, 0x80010002, 0xFFFE0000, 0x0002FFFE) },
        { "sfhi", spu_sfhi(3, 4, 0), words(0x80000000, 0x80010001, 0xFFFF8000, 0x0001FFFF) },
        { "and", spu_and(3, 4, 5), words(0x80000000, 0x00000001, 0x00018000, 0x00010001) },
        { "andc", spu_andc(3, 4, 5), words(0, 0x7FFFFFFE, 0, 0xFFFE0000) },
        { "andbi", spu_andbi(3, 4, 0x1FE), words(0x80000000, 0x7EFEFEFE, 0x00008000, 0xFEFE0000) },
        { "andhi", spu_andhi(3, 4, -2), words(0x80000000, 0x7FFEFFFE, 0x00008000, 0xFFFE0000) },
        { "andi", spu_andi(3, 4, -2), words(0x80000000, 0x7FFFFFFE, 0x00018000, 0xFFFF0000) },
        { "or", spu_or(3, 4, 5), words(0x80000000, 0x7FFFFFFF, 0xFFFF8000, 0xFFFFFFFF) },
        { "orc", spu_orc(3, 4, 5), words(0xFFFFFFFF, 0xFFFFFFFF, 0x0001FFFF, 0xFFFF0001) },
        { "orbi", spu_orbi(3, 4, 0x301), words(0x81010101, 0x7FFFFFFF, 0x01018101, 0xFFFF0101) },
        { "orhi", spu_orhi(3, 4, 0x100), words(0x81000100, 0x7FFFFFFF, 0x01018100, 0xFFFF0101) },
        { "ori", spu_ori(3, 4, 0x100), words(0x80000100, 0x7FFFFFFF, 0x00018100, 0xFFFF0101) },
        { "orx", spu_orx(3, 6), words(0xFFFFFFFF, 0, 0, 0) },
        { "orx one bit", spu_orx(3, 7), words(0x00010001, 0, 0, 0) },
        { "xor", spu_xor(3, 4, 5), words(0, 0x7FFFFFFE, 0xFFFE0000, 0xFFFEFFFE) },
        { "xorbi", spu_xorbi(3, 4, 0x0FF), words(0x7FFFFFFF, 0x80000000, 0xFFFE7FFF, 0x0000FFFE) },
        { "xorhi", spu_xorhi(3, 4, -1), words(0x7FFFFFFF, 0x80000000, 0xFFFE7FFF, 0x0000FFFE) },
        { "xori", spu_xori(3, 4, 1), words(0x80000001, 0x7FFFFFFE, 0x00018001, 0xFFFF0000) },
        { "nand", spu_nand(3, 4, 5), words(0x7FFFFFFF, 0xFFFFFFFE, 0xFFFE7FFF, 0xFFFEFFFE) },
        { "nor", spu_nor(3, 4, 5), words(0x7FFFFFFF, 0x80000000, 0x00007FFF, 0) },
        { "eqv", spu_eqv(3, 4, 5), words(0xFFFFFFFF, 0x80000001, 0x0001FFFF, 0x00010001) },
        { "selb", spu_selb(3, 4, 5, 6), words(0x80000000, 0x7F00FF01, 0x00018000, 0x0001FFFF) },
        /* the rest of ISA 3 and 5 to 7, computed apart from the model: also of register 8, a
         * count in each element, 9, a shuffle's control, 10 and 11, and 12, a count and address */
        { "addx", spu_addx(3, 4, 5), words(0x00000000, 0x80000000, 0x00010001, 0x00010001) },
        { "sfx", spu_sfx(3, 4, 5), words(0xFFFFFFFF, 0x80000001, 0xFFFE0000, 0x0002FFFE) },
        { "cg", spu_cg(3, 4, 5), words(0x00000001, 0x00000000, 0x00000001, 0x00000001) },
        { "cgx", spu_cgx(3, 4, 5), words(0x00000001, 0x00000000, 0x00000001, 0x00000001) },
        { "bg", spu_bg(3, 4, 5), words(0x00000001, 0x00000000, 0x00000001, 0x00000000) },
        { "bgx", spu_bgx(3, 4, 5), words(0x00000000, 0x00000000, 0x00000001, 0x00000000) },
        { "mpy", spu_mpy(3, 10, 11), words(0xFFBA9900, 0x18EF456F, 0x08268680, 0xEB5FC670) },
        { "mpyu", spu_mpyu(3, 10, 11), words(0x45219900, 0x675F456F, 0xA4AE8680, 0x1D6FC670) },
        { "mpyi", spu_mpyi(3, 10, -2), words(0xFFFF7532, 0x00006422, 0x00008AD0, 0xFFFF9BE0) },
        { "mpyui", spu_mpyui(3, 10, -2), words(0x45667532, 0xCDED6422, 0xBA968AD0, 0x320F9BE0) },
        { "mpya", spu_mpya(3, 10, 11, 5), words(0x7FBA9900, 0x18EF4570, 0x08260680, 0xEB61C66F) },
        { "mpyh", spu_mpyh(3, 10, 11), words(0xDD000000, 0xDF2B0000, 0x4A400000, 0x9E4C0000) },
        { "mpys", spu_mpys(3, 10, 11), words(0xFFFFFFBA, 0x000018EF, 0x00000826, 0xFFFFEB5F) },
        { "mpyhh", spu_mpyhh(3, 10, 11), words(0x0090EE80, 0xFF1442AA, 0x0044A478, 0xD6435710) },
        { "mpyhhu", spu_mpyhhu(3, 10, 11), words(0x0090EE80, 0x011242AA, 0xC2F2A478, 0x4C975710) },
        { "mpyhha", spu_mpyhha(3, 10, 11), words(0x12C4EE80, 0xFF149922, 0x0044A477, 0x56435711) },
        { "mpyhhau", spu_mpyhhau(3, 10, 11), words(0x12C4EE80, 0x01129922, 0xC2F2A477, 0xCC975711) },
        { "clz", spu_clz(3, 4), words(0x00000000, 0x00000001, 0x0000000F, 0x00000000) },
        { "cntb", spu_cntb(3, 11), words(0x07010800, 0x01070102, 0x04040404, 0x04040404) },
        { "fsmb", spu_fsmb(3, 9), words(0x000000FF, 0x00000000, 0xFF000000, 0x00000000) },
        { "fsmh", spu_fsmh(3, 9), words(0xFFFF0000, 0x00000000, 0x00000000, 0x00000000) },
        { "fsm", spu_fsm(3, 10), words(0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF) },
        { "gbb", spu_gbb(3, 9), words(0x000042FA, 0x00000000, 0x00000000, 0x00000000) },
        { "gbh", spu_gbh(3, 9), words(0x0000008C, 0x00000000, 0x00000000, 0x00000000) },
        { "gb", spu_gb(3, 4), words(0x00000005, 0x00000000, 0x00000000, 0x00000000) },
        { "avgb", spu_avgb(3, 10, 11), words(0x4052A234, 0x45D5A7B8, 0xE1D7CEC4, 0x8E84644C) },
        { "absdb", spu_absdb(3, 10, 11), words(0x7E5DBA67, 0x88534D6E, 0x3B0A2758, 0x2F606477) },
        { "sumb", spu_sumb(3, 10, 11), words(0x01FE00D0, 0x020002F0, 0x0366032C, 0x0276010C) },
        { "xsbh", spu_xsbh(3, 11), words(0xFF800000, 0xFFFEFF81, 0xFFD2FFF0, 0xFFB4FF87) },
        { "xshw", spu_xshw(3, 11), words(0xFFFFFF00, 0xFFFF8081, 0xFFFFE1F0, 0xFFFF9687) },
        { "xswd", spu_xswd(3, 5), words(0x00000000, 0x00000001, 0x00000000, 0x0001FFFF) },
        { "shufb", spu_shufb(3, 10, 11, 9), words(0x01877F00, 0xFF808701, 0x00FF8010, 0xAB0100E1) },
        { "shlh", spu_shlh(3, 10, 8), words(0x01238ACE, 0x00000000, 0x00000000, 0x00003210) },
        { "roth", spu_roth(3, 10, 8), words(0x01238ACE, 0xC4D5E6F7, 0xFEDCA98B, 0x3B2A3210) },
        { "rothm", spu_rothm(3, 10, 8), words(0x01230000, 0x44D566F7, 0x0000000B, 0x3B2A3210) },
        { "rotmah", spu_rotmah(3, 10, 8), words(0x01230000, 0xC4D5E6F7, 0xFFFFFFFB, 0x3B2A3210) },
        { "shlhi", spu_shlhi(3, 10, 4), words(0x12305670, 0x9AB0DEF0, 0xEDC0A980, 0x65402100) },
        { "rothi", spu_rothi(3, 10, 4), words(0x12305674, 0x9AB8DEFC, 0xEDCFA98B, 0x65472103) },
        { "rothmi", spu_rothmi(3, 10, -4), words(0x00120456, 0x089A0CDE, 0x0FED0BA9, 0x07650321) },
        { "rotmahi", spu_rotmahi(3, 10, -4), words(0x00120456, 0xF89AFCDE, 0xFFEDFBA9, 0x07650321) },
        { "shlhi", spu_shlhi(3, 10, 16), words(0x00000000, 0x00000000, 0x00000000, 0x00000000) },
        { "rothi", spu_rothi(3, 10, 16), words(0x01234567, 0x89ABCDEF, 0xFEDCBA98, 0x76543210) },
        { "rothmi", spu_rothmi(3, 10, -16), words(0x00000000, 0x00000000, 0x00000000, 0x00000000) },
        { "rotmahi", spu_rotmahi(3, 10, -16), words(0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0x00000000) },
        { "shl", spu_shl(3, 10, 8), words(0x00000000, 0x00000000, 0x00000000, 0x76543210) },
        { "rot", spu_rot(3, 10, 8), words(0x02468ACE, 0xC4D5E6F7, 0xA98FEDCB, 0x76543210) },
        { "rotm", spu_rotm(3, 10, 8), words(0x00000000, 0x44D5E6F7, 0x000FEDCB, 0x76543210) },
        { "rotma", spu_rotma(3, 10, 8), words(0x00000000, 0xC4D5E6F7, 0xFFFFEDCB, 0x76543210) },
        { "shli", spu_shli(3, 10, 4), words(0x12345670, 0x9ABCDEF0, 0xEDCBA980, 0x65432100) },
        { "roti", spu_roti(3, 10, 4), words(0x12345670, 0x9ABCDEF8, 0xEDCBA98F, 0x65432107) },
        { "rotmi", spu_rotmi(3, 10, -4), words(0x00123456, 0x089ABCDE, 0x0FEDCBA9, 0x07654321) },
        { "rotmai", spu_rotmai(3, 10, -4), words(0x00123456, 0xF89ABCDE, 0xFFEDCBA9, 0x07654321) },
        { "shli", spu_shli(3, 10, 32), words(0x00000000, 0x00000000, 0x00000000, 0x00000000) },
        { "roti", spu_roti(3, 10, 32), words(0x01234567, 0x89ABCDEF, 0xFEDCBA98, 0x76543210) },
        { "rotmi", spu_rotmi(3, 10, -32), words(0x00000000, 0x00000000, 0x00000000, 0x00000000) },
        { "rotmai", spu_rotmai(3, 10, -32), words(0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0x00000000) },
        { "shlqbi", spu_shlqbi(3, 10, 12), words(0x12345678, 0x9ABCDEFF, 0xEDCBA987, 0x65432100) },
        { "shlqbii", spu_shlqbii(3, 10, 7), words(0x91A2B3C4, 0xD5E6F7FF, 0x6E5D4C3B, 0x2A190800) },
        { "shlqby", spu_shlqby(3, 10, 12), words(0x00000000, 0x00000000, 0x00000000, 0x00000000) },
        { "shlqbyi", spu_shlqbyi(3, 10, 3), words(0x6789ABCD, 0xEFFEDCBA, 0x98765432, 0x10000000) },
        { "shlqbyi", spu_shlqbyi(3, 10, 16), words(0x00000000, 0x00000000, 0x00000000, 0x00000000) },
        { "shlqbybi", spu_shlqbybi(3, 10, 12), words(0x00000000, 0x00000000, 0x00000000, 0x00000000) },
        { "rotqbi", spu_rotqbi(3, 10, 12), words(0x12345678, 0x9ABCDEFF, 0xEDCBA987, 0x65432100) },
        { "rotqbii", spu_rotqbii(3, 10, 7), words(0x91A2B3C4, 0xD5E6F7FF, 0x6E5D4C3B, 0x2A190800) },
        { "rotqby", spu_rotqby(3, 10, 12), words(0x89ABCDEF, 0xFEDCBA98, 0x76543210, 0x01234567) },
        { "rotqbyi", spu_rotqbyi(3, 10, 19), words(0x6789ABCD, 0xEFFEDCBA, 0x98765432, 0x10012345) },
        { "rotqbybi", spu_rotqbybi(3, 10, 12), words(0x32100123, 0x456789AB, 0xCDEFFEDC, 0xBA987654) },
        { "rotqmbi", spu_rotqmbi(3, 10, 12), words(0x00123456, 0x789ABCDE, 0xFFEDCBA9, 0x87654321) },
        { "rotqmbii", spu_rotqmbii(3, 10, -1), words(0x0091A2B3, 0xC4D5E6F7, 0xFF6E5D4C, 0x3B2A1908) },
        { "rotqmby", spu_rotqmby(3, 10, 12), words(0x00000000, 0x00000000, 0x00000000, 0x01234567) },
        { "rotqmbyi", spu_rotqmbyi(3, 10, -15), words(0x00000000, 0x00000000, 0x00000000, 0x00000001) },
        { "rotqmbyi", spu_rotqmbyi(3, 10, 16), words(0x00000000, 0x00000000, 0x00000000, 0x00000000) },
        { "rotqmbybi", spu_rotqmbybi(3, 10, 12), words(0x00000123, 0x456789AB, 0xCDEFFEDC, 0xBA987654) },
        { "ceqb", spu_ceqb(3, 4, 5), words(0xFFFFFFFF, 0x00000000, 0x0000FFFF, 0x00000000) },
        { "cgtb", spu_cgtb(3, 10, 11), words(0x00FFFFFF, 0x0000FFFF, 0xFFFF0000, 0xFFFFFFFF) },
        { "clgtb", spu_clgtb(3, 10, 11), words(0x000000FF, 0xFF00FFFF, 0xFFFF0000, 0x00000000) },
        { "ceqbi", spu_ceqbi(3, 4, -1), words(0x00000000, 0x00FFFFFF, 0x00000000, 0xFFFF0000) },
        { "cgtbi", spu_cgtbi(3, 4, -1), words(0x00FFFFFF, 0xFF000000, 0xFFFF00FF, 0x0000FFFF) },
        { "clgtbi", spu_clgtbi(3, 4, -2), words(0x00000000, 0x00FFFFFF, 0x00000000, 0xFFFF0000) },
        { "ceqh", spu_ceqh(3, 4, 5), words(0xFFFFFFFF, 0x00000000, 0x0000FFFF, 0x00000000) },
        { "cgth", spu_cgth(3, 10, 11), words(0x0000FFFF, 0x0000FFFF, 0xFFFF0000, 0xFFFFFFFF) },
        { "clgth", spu_clgth(3, 10, 11), words(0x00000000, 0xFFFFFFFF, 0xFFFF0000, 0x00000000) },
        { "ceqhi", spu_ceqhi(3, 4, -1), words(0x00000000, 0x0000FFFF, 0x00000000, 0xFFFF0000) },
        { "cgthi", spu_cgthi(3, 4, -1), words(0x0000FFFF, 0xFFFF0000, 0xFFFF0000, 0x0000FFFF) },
        { "clgthi", spu_clgthi(3, 4, -2), words(0x00000000, 0x0000FFFF, 0x00000000, 0xFFFF0000) },
        { "ceq", spu_ceq(3, 4, 5), words(0xFFFFFFFF, 0x00000000, 0x00000000, 0x00000000) },
        { "cgt", spu_cgt(3, 10, 11), words(0x00000000, 0x00000000, 0xFFFFFFFF, 0xFFFFFFFF) },
        { "clgt", spu_clgt(3, 10, 11), words(0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0x00000000) },
        { "ceqi", spu_ceqi(3, 4, -1), words(0x00000000, 0x00000000, 0x00000000, 0x00000000) },
        { "cgti", spu_cgti(3, 4, -1), words(0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0x00000000) },
        { "clgti", spu_clgti(3, 4, -2), words(0x00000000, 0x00000000, 0x00000000, 0x00000000) },
        { "cbd", spu_cbd(3, 12, 7), words(0x10111213, 0x14151617, 0x18191A03, 0x1C1D1E1F) },
        { "cbd", spu_cbd(3, 12, -1), words(0x10111203, 0x14151617, 0x18191A1B, 0x1C1D1E1F) },
        { "cbx", spu_cbx(3, 12, 5), words(0x10111213, 0x03151617, 0x18191A1B, 0x1C1D1E1F) },
        { "chd", spu_chd(3, 12, 7), words(0x10111213, 0x14151617, 0x18190203, 0x1C1D1E1F) },
        { "chd", spu_chd(3, 12, -1), words(0x10110203, 0x14151617, 0x18191A1B, 0x1C1D1E1F) },
        { "chx", spu_chx(3, 12, 5), words(0x10111213, 0x02031617, 0x18191A1B, 0x1C1D1E1F) },
        { "cwd", spu_cwd(3, 12, 7), words(0x10111213, 0x14151617, 0x00010203, 0x1C1D1E1F) },
        { "cwd", spu_cwd(3, 12, -1), words(0x00010203, 0x14151617, 0x18191A1B, 0x1C1D1E1F) },
        { "cwx", spu_cwx(3, 12, 5), words(0x10111213, 0x00010203, 0x18191A1B, 0x1C1D1E1F) },
        { "cdd", spu_cdd(3, 12, 7), words(0x10111213, 0x14151617, 0x00010203, 0x04050607) },
        { "cdd", spu_cdd(3, 12, -1), words(0x00010203, 0x04050607, 0x18191A1B, 0x1C1D1E1F) },
        { "cdx", spu_cdx(3, 12, 5), words(0x00010203, 0x04050607, 0x18191A1B, 0x1C1D1E1F) },
        { "mfspr", spu_mfspr(3, 5), splat(0) },
        { "mtspr", spu_mtspr(3, 5), T },
        { "nop", spu_nop(3), T },
        { "lnop", spu_lnop(), T },
        { "hbr", spu_hbr(3, 3, 0), T },
        { "hbra", spu_hbra(3, 3), T },
        { "hbrr", spu_hbrr(3, 3), T },
        { "dsync", spu_dsync(), T },
        { "sync", spu_sync(0), T },
        { "sync.c", spu_sync(SPU_F_C), T },
    };
    for (unsigned k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
        put32(m, 0x1000, t[k].insn);
        set_r(m, 3, T);
        set_r(m, 4, A);
        set_r(m, 5, B);
        set_r(m, 6, C);
        set_r(m, 7, words(0x00010000, 0, 0, 0x00000001));
        set_r(m, 8, words(0x00000021, 0xFFFFFFFF, 0xFFF0FFF4, 0x001F0040));
        set_r(m, 9, words(0x001F1080, 0xC0E07F20, 0xBFDFFF0F, 0x05608F1A));
        set_r(m, 10, words(0x01234567, 0x89ABCDEF, 0xFEDCBA98, 0x76543210));
        set_r(m, 11, words(0x7F80FF00, 0x01FE8081, 0xC3D2E1F0, 0xA5B49687));
        set_r(m, 12, words(0xFFF0FFF4, 1, 2, 3));
        run_at(m, 0x1000, 1);
        check_r(m, 3, t[k].want, t[k].name);
        check_r(m, 4, A, "RA is left");
        EQ(uam_hart_pc(hart(m)), 0x1004, "the next pc");
    }
}

/* Every instruction of ISA 3 to 7 that only computes a register. */
static const spu_op data_ops[] = {
    SPU_OP_cbd, SPU_OP_cbx, SPU_OP_chd, SPU_OP_chx, SPU_OP_cwd, SPU_OP_cwx, SPU_OP_cdd, SPU_OP_cdx,
    SPU_OP_ceqb, SPU_OP_ceqbi, SPU_OP_ceqh, SPU_OP_ceqhi, SPU_OP_ceq, SPU_OP_ceqi, SPU_OP_cgtb, SPU_OP_cgtbi,
    SPU_OP_cgth, SPU_OP_cgthi, SPU_OP_cgt, SPU_OP_cgti, SPU_OP_clgtb, SPU_OP_clgtbi, SPU_OP_clgth, SPU_OP_clgthi,
    SPU_OP_clgt, SPU_OP_clgti, SPU_OP_mfspr,
#define X(name, fmt, op) SPU_OP_##name,
    SPU_OPS_CONST(X) SPU_OPS_INTEGER(X) SPU_OPS_SHIFT(X)
#undef X
};
#define N_DATA (sizeof(data_ops) / sizeof(data_ops[0]))

/* Instruction `op` with these registers and random other fields. */
static uint32_t assemble(spu_op op, int rt, int ra, int rb, int rc)
{
    const int v = (int)rnd();
#define A_RR(n)    spu_##n(rt, ra, rb)
#define A_RR2(n)   spu_##n(rt, ra)
#define A_RT(n)    spu_##n(rt)
#define A_NONE(n)  spu_##n()
#define A_RRR(n)   spu_##n(rt, ra, rb, rc)
#define A_RI7(n)   spu_##n(rt, ra, v)
#define A_RI8(n)   spu_##n(rt, ra, v)
#define A_RI10(n)  spu_##n(rt, ra, v)
#define A_RI16(n)  spu_##n(rt, v)
#define A_RI16N(n) spu_##n(v)
#define A_RI18(n)  spu_##n(rt, v)
#define A_BI(n)    spu_##n(rt, ra, (unsigned)v & 3)
#define A_BI1(n)   spu_##n(ra, (unsigned)v & 3)
#define A_HBR(n)   spu_##n(v, ra, (unsigned)v & 4)
#define A_HBI(n)   spu_##n(v, (int)rnd())
#define A_STOP(n)  spu_##n(v)
#define A_SYNC(n)  spu_##n((unsigned)v & 8)
    switch (op) {
#define X(name, fmt, bits) case SPU_OP_##name: return A_##fmt(name);
    SPU_OPS(X)
#undef X
    default: return 0;
    }
}

static quad random_quad(void)
{
    static const uint32_t edge[] = { 0, 1, 0xFFFF, 0x7FFF, 0x8000, 0x10000, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF,
                                     0x80008000, 0x7FFF7FFF, 0xFFFF0000, 0x00010001, 0x0003FFF0, 0x00040000 };
    uint32_t w[4];
    for (unsigned k = 0; k < 4; k++)
        w[k] = rnd() & 1 ? edge[rnd() % (sizeof(edge) / 4)] : rnd() ^ rnd() << 16;
    return words(w[0], w[1], w[2], w[3]);
}

static void test_data(uam_machine *m)
{
    for (unsigned k = 0; k < N_DATA; k++)
        for (unsigned n = 0; n < 200; n++) {
            /* RT apart, then RA, RB, RC, and all of them one register */
            const int rt = n % 5 == 0 ? 90 : n % 5 == 4 ? 4 : 3 + (int)(n % 5);
            const int rb = n % 5 == 4 ? 4 : 5, rc = n % 5 == 4 ? 4 : 6;
            const uint32_t w = assemble(data_ops[k], rt, 4, rb, rc);
            const spu_insn i = spu_decode(w);
            quad r[128] = { { { 0 } } }, want;
            r[4] = random_quad();
            r[5] = random_quad();
            r[6] = random_quad();
            r[90] = random_quad();
            CHECK(model_data(i, r[i.ra], r[i.rb], r[i.rc], r[i.rt], &want), "the model has %s", spu_op_name(i.op));
            put32(m, 0xFFC, spu_rotqbyi(4, 4, 0));
            put32(m, 0x1000, w);
            /* alone, and behind a V op that leaves RA as it is, which some instructions follow
             * (spu_lift.c) */
            for (unsigned behind = 0; behind < 2; behind++) {
                set_r(m, 4, r[4]);
                set_r(m, 5, r[5]);
                set_r(m, 6, r[6]);
                set_r(m, 90, r[90]);
                run_at(m, 0x1000 - 4 * behind, 1 + behind);
                check_r(m, (unsigned)rt, want, spu_op_name(i.op));
            }
        }
}

/* One instruction on these operands (RT, RA, RB, RC in registers 3 to 6) against the model. */
static void data_case(uam_machine *m, uint32_t w, quad t, quad a, quad b, quad c)
{
    const spu_insn i = spu_decode(w);
    static uam_machine *in;
    static uint32_t at_1000;
    quad want;
    if (in != m || at_1000 != w)   /* else it is there, and translated */
        put32(m, 0x1000, at_1000 = w);
    in = m;
    set_r(m, 3, t);
    set_r(m, 4, a);
    set_r(m, 5, b);
    set_r(m, 6, c);
    run_at(m, 0x1000, 1);
    CHECK(model_data(i, a, b, c, t, &want), "the model has %s", spu_op_name(i.op));
    char what[32];
    snprintf(what, sizeof(what), "%s, word %08x", spu_op_name(i.op), w);
    check_r(m, 3, want, what);
}

/* Operands taken through all their values where these are few. */
static void test_sweeps(uam_machine *m)
{
    const quad P = words(0x8123C567, 0x7654BA98, 0xFFFF0001, 0x80010000);
    const quad Q = words(0x7F80FF00, 0x01FE8081, 0xC3D2E1F0, 0xA5B49687), O = splat(0);
    /* every count, in every element, below garbage that is no part of it */
    static const spu_op by_register[] = {
#define X(name, fmt, op) X_##fmt(SPU_OP_##name)
#define X_RR(o) o,
#define X_RI7(o)
        SPU_OPS_SHIFT(X)
#undef X_RR
#undef X_RI7
    };
    static const spu_op by_immediate[] = {
#define X_RR(o)
#define X_RI7(o) o,
        SPU_OPS_SHIFT(X) SPU_OP_cbd, SPU_OP_chd, SPU_OP_cwd, SPU_OP_cdd,
#undef X_RR
#undef X_RI7
#undef X
    };
    for (unsigned k = 0; k < sizeof(by_register) / sizeof(by_register[0]); k++) {
        const uint32_t w = assemble(by_register[k], 3, 4, 5, 6);
        for (uint32_t n = 0; n < 512; n++) {
            uint32_t h[8];
            for (unsigned e = 0; e < 8; e++)
                h[e] = (n * (e == 1 ? 1 : 2 * e + 1)) & 0xFFFF;   /* element 1: the preferred slot's */
            data_case(m, w, O, n & 1 ? P : Q, halfwords(h), O);
        }
    }
    for (unsigned k = 0; k < sizeof(by_immediate) / sizeof(by_immediate[0]); k++)
        for (uint32_t n = 0; n < 128; n++) {
            const uint32_t w = (assemble(by_immediate[k], 3, 4, 0, 0) & ~(0x7Fu << 14)) | n << 14;
            data_case(m, w, O, P, O, O);
            data_case(m, w, O, Q, O, O);
        }
    for (uint32_t n = 0; n < 256; n += 16) {   /* every control byte of a shuffle, twice over */
        quad c, r;
        for (unsigned k = 0; k < 16; k++) {
            c.b[k] = (uint8_t)(n + k);
            r.b[15 - k] = c.b[k];
        }
        data_case(m, spu_shufb(3, 4, 5, 6), O, P, Q, c);
        data_case(m, spu_shufb(3, 4, 5, 6), O, P, Q, r);
    }
    /* every pair of bytes */
    const uint32_t bytes[] = { spu_ceqb(3, 4, 5), spu_cgtb(3, 4, 5), spu_clgtb(3, 4, 5), spu_avgb(3, 4, 5),
                               spu_absdb(3, 4, 5), spu_sumb(3, 4, 5) };
    for (unsigned k = 0; k < sizeof(bytes) / 4; k++)
        for (uint32_t n = 0; n < 0x10000; n += 16) {
            quad a, b;
            for (unsigned e = 0; e < 16; e++) {   /* neighbours that differ, for a carry between them */
                a.b[e] = (uint8_t)((n + e) >> 8 ^ (e & 3) * 0x55);
                b.b[e] = (uint8_t)(n + e);
            }
            data_case(m, bytes[k], O, a, b, O);
        }
    /* every mask */
    for (uint32_t n = 0; n < 0x10000; n += n < 0x400 ? 1 : 0x11) {
        data_case(m, spu_fsmb(3, 4), O, words(n | 0xFFFF0000, n, 0, 0), O, O);
        data_case(m, spu_fsmh(3, 4), O, words(n, 0, 0, 0), O, O);
        data_case(m, spu_fsm(3, 4), O, words(n, 0, 0, 0), O, O);
        const quad g = form(16, n);
        data_case(m, spu_gbb(3, 4), O, g, O, O);
        data_case(m, spu_gbh(3, 4), O, g, O, O);
        data_case(m, spu_gb(3, 4), O, g, O, O);
    }
    /* words and halfwords at their edges, each with each, with both carries in and words
     * around them that carry and that do not */
    static const uint32_t edge[] = { 0, 1, 2, 0x7FFF, 0x8000, 0x8001, 0xFFFF, 0x10000, 0x7FFF8000, 0x7FFFFFFF, 0x80000000,
                                     0x80000001, 0x80008000, 0xFFFE0001, 0xFFFF0000, 0xFFFF7FFF, 0xFFFFFFFE, 0xFFFFFFFF };
#define N_EDGE (sizeof(edge) / 4)
    static const spu_op pairs[] = {
        SPU_OP_addx, SPU_OP_cg, SPU_OP_cgx, SPU_OP_sfx, SPU_OP_bg, SPU_OP_bgx, SPU_OP_mpy, SPU_OP_mpyu, SPU_OP_mpya,
        SPU_OP_mpyh, SPU_OP_mpys, SPU_OP_mpyhh, SPU_OP_mpyhha, SPU_OP_mpyhhu, SPU_OP_mpyhhau, SPU_OP_ceqh, SPU_OP_ceq,
        SPU_OP_cgth, SPU_OP_cgt, SPU_OP_clgth, SPU_OP_clgt, SPU_OP_a, SPU_OP_ah, SPU_OP_sf, SPU_OP_sfh, SPU_OP_clz,
        SPU_OP_xsbh, SPU_OP_xshw, SPU_OP_xswd, SPU_OP_cntb,
    };
    for (unsigned k = 0; k < sizeof(pairs) / sizeof(pairs[0]); k++) {
        const uint32_t w = assemble(pairs[k], 3, 4, 5, 6);
        for (unsigned x = 0; x < N_EDGE; x++)
            for (unsigned y = 0; y < N_EDGE; y++)
                for (uint32_t c = 0; c < 4; c++) {
                    const uint32_t f = 0 - (c >> 1);
                    const quad a = words(edge[x], f, f, edge[x]), b = words(edge[y], f, f, edge[y]);
                    data_case(m, w, splat((c & 1) | 0xFFFFFFFE), a, b, words(edge[y], c, ~c, edge[x]));
                }
    }
}

/* ---- memory ---- */

static void test_memory(uam_machine *m)
{
    const quad Q = words(0x00010203, 0x04050607, 0x08090A0B, 0x0C0D0E0F);
    const quad Z = words(0xF0F1F2F3, 0xF4F5F6F7, 0xF8F9FAFB, 0xFCFDFEFF);
    /* RA (register 4), RB (5); the other words of either are not part of an address */
    const struct { const char *name; uint32_t load, store, ra, rb, at; } t[] = {
        { "d-form", spu_lqd(3, 4, 2), spu_stqd(3, 4, 2), 0x2000, 0, 0x2020 },
        { "d-form, low bits of RA", spu_lqd(3, 4, 0), spu_stqd(3, 4, 0), 0x200F, 0, 0x2000 },
        { "d-form, negative", spu_lqd(3, 4, -512), spu_stqd(3, 4, -512), 0x4010, 0, 0x2010 },
        { "d-form, below 0", spu_lqd(3, 4, -1), spu_stqd(3, 4, -1), 0, 0, 0x3FFF0 },
        { "d-form, past the end", spu_lqd(3, 4, 1), spu_stqd(3, 4, 1), 0x3FFF4, 0, 0 },
        { "d-form, RA beyond the local store", spu_lqd(3, 4, 0), spu_stqd(3, 4, 0), 0xABCC2340, 0, 0x2340 },
        { "x-form", spu_lqx(3, 4, 5), spu_stqx(3, 4, 5), 0x2000, 0x130, 0x2130 },
        { "x-form, the low bits' sum carries", spu_lqx(3, 4, 5), spu_stqx(3, 4, 5), 0x2008, 0x138, 0x2140 },
        { "x-form, the sum wraps at 2^32", spu_lqx(3, 4, 5), spu_stqx(3, 4, 5), 0xFFFFFFF0, 0x2010, 0x2000 },
        { "x-form, past the end", spu_lqx(3, 4, 5), spu_stqx(3, 4, 5), 0x3FFF0, 0x2010, 0x2000 },
        { "a-form", spu_lqa(3, 0x2040 / 4), spu_stqa(3, 0x2040 / 4), 0, 0, 0x2040 },
        { "a-form, low bits", spu_lqa(3, 0x204C / 4), spu_stqa(3, 0x204C / 4), 0, 0, 0x2040 },
        { "a-form, negative", spu_lqa(3, -4), spu_stqa(3, -4), 0, 0, 0x3FFF0 },
        { "relative", spu_lqr(3, 0x1000 / 4), spu_stqr(3, 0x1000 / 4), 0, 0, 0x2000 },
        { "relative, low bits", spu_lqr(3, 0x1008 / 4 + 1), spu_stqr(3, 0x1008 / 4 + 1), 0, 0, 0x2000 },
        { "relative, below 0", spu_lqr(3, -0x1010 / 4), spu_stqr(3, -0x1010 / 4), 0, 0, 0x3FFF0 },
    };
    for (unsigned k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
        const uint32_t before = (t[k].at - 16) & (LS_SIZE - 1), after = (t[k].at + 16) & (LS_SIZE - 1);
        put_quad(m, before, splat(0x11111111));
        put_quad(m, after, splat(0x22222222));
        put_quad(m, t[k].at, Q);
        set_r(m, 4, words(t[k].ra, 0x55555555, 0x55555555, 0x55555555));
        set_r(m, 5, words(t[k].rb, 0x55555555, 0x55555555, 0x55555555));
        set_r(m, 3, splat(0));
        put32(m, 0x1000, t[k].load);
        run_at(m, 0x1000, 1);
        check_r(m, 3, Q, t[k].name);
        set_r(m, 3, Z);
        put32(m, 0x1000, t[k].store);
        run_at(m, 0x1000, 1);
        check_quad(mem_quad(m, t[k].at), Z, t[k].name);
        check_quad(mem_quad(m, before), splat(0x11111111), "the quadword before a store");
        check_quad(mem_quad(m, after), splat(0x22222222), "the quadword after a store");
    }
    /* RT the address, and the data both */
    put_quad(m, 0x2000, Q);
    set_r(m, 4, words(0x2000, 1, 2, 3));
    put32(m, 0x1000, spu_lqd(4, 4, 0));
    run_at(m, 0x1000, 1);
    check_r(m, 4, Q, "a load into its address register");
    set_r(m, 4, words(0x2000, 1, 2, 3));
    put32(m, 0x1000, spu_stqd(4, 4, 0));
    run_at(m, 0x1000, 1);
    check_quad(mem_quad(m, 0x2000), words(0x2000, 1, 2, 3), "a store of its address register");
}

/* A local store of 32 KiB (ISA Table 3-1), with more memory behind it that no access reaches. */
static void test_small_store(void)
{
    static const uam_spu_config small = { .name = "small", .ls_size = 0x8000, .options = UAM_SPU_OPT_DFCMP };
    uam_machine *m = machine_on(jit, &small, LS_SIZE);
    CHECK(uam_spu_config_of(hart(m))->ls_size == 0x8000, "the model in effect");
    put_quad(m, 0x100, splat(0x01234567));
    put_quad(m, 0x8100, splat(0xBAD));
    set_r(m, 4, splat(0x8100));
    put32(m, 0x7FFC, spu_lqd(3, 4, 0));
    put32(m, 0, spu_brasl(6, 0xFFFF));      /* address 0xFFFFFFFC */
    run_at(m, 0x7FFC, 2);
    check_r(m, 3, splat(0x01234567), "a load modulo 32 KiB");
    check_r(m, 6, words(4, 0, 0, 0), "the instruction after the last word is at 0");
    EQ(uam_hart_pc(hart(m)), 0x7FFC, "a branch modulo 32 KiB");
    tm_free(m);
}

/* ---- branches ---- */

static void test_branches(uam_machine *m)
{
    const struct { const char *name; uint32_t insn, at, to; bool link; } t[] = {
        { "br", spu_br(0x40), 0x1000, 0x1100, false },
        { "br back", spu_br(-0x40), 0x1000, 0x0F00, false },
        { "br below 0", spu_br(-0x401), 0x1000, 0x3FFFC, false },
        { "br past the end", spu_br(2), 0x3FFFC, 0x4, false },
        { "bra", spu_bra(0x40), 0x1000, 0x100, false },
        { "bra negative", spu_bra(-1), 0x1000, 0x3FFFC, false },
        { "brsl", spu_brsl(3, 0x40), 0x1000, 0x1100, true },
        { "brsl to the next instruction", spu_brsl(3, 1), 0x1000, 0x1004, true },
        { "brsl at the last word", spu_brsl(3, 1), 0x3FFFC, 0, true },
        { "brasl", spu_brasl(3, 0x40), 0x1000, 0x100, true },
        { "bi", spu_bi(4, 0), 0x1000, 0x2340, false },
        { "bisl", spu_bisl(3, 4, 0), 0x1000, 0x2340, true },
    };
    set_r(m, 4, words(0xABCC2343, 1, 2, 3));   /* its low bits and those above the store ignored */
    for (unsigned k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
        set_r(m, 3, splat(0x77777777));
        put32(m, t[k].at, t[k].insn);
        run_at(m, t[k].at, 1);
        EQ(uam_hart_pc(hart(m)), t[k].to, t[k].name);
        check_r(m, 3, t[k].link ? words((t[k].at + 4) & 0x3FFFF, 0, 0, 0) : splat(0x77777777), t[k].name);
    }
    set_r(m, 4, words(0x2340, 1, 2, 3));
    put32(m, 0x1000, spu_bisl(4, 4, 0));
    run_at(m, 0x1000, 1);
    EQ(uam_hart_pc(hart(m)), 0x2340, "bisl's target is read before its link is written");
    check_r(m, 4, words(0x1004, 0, 0, 0), "bisl into its target register");

    /* The conditions: on all of the preferred slot, or its right halfword; the rest of RT is
     * not looked at. */
    static const uint32_t rt[] = { 0, 1, 0x00010000, 0x00018000, 0x80000000, 0xFFFF0000, 0xFFFFFFFF };
    for (unsigned k = 0; k < sizeof(rt) / sizeof(rt[0]); k++) {
        const bool z = rt[k] == 0, hz = (rt[k] & 0xFFFF) == 0;
        const struct { const char *name; uint32_t insn, to; bool taken; } c[] = {
            { "brz", spu_brz(3, -4), 0x0FF0, z },     { "brnz", spu_brnz(3, -4), 0x0FF0, !z },
            { "brhz", spu_brhz(3, 4), 0x1010, hz },   { "brhnz", spu_brhnz(3, 4), 0x1010, !hz },
            { "biz", spu_biz(3, 5, 0), 0x2340, z },   { "binz", spu_binz(3, 5, 0), 0x2340, !z },
            { "bihz", spu_bihz(3, 5, 0), 0x2340, hz }, { "bihnz", spu_bihnz(3, 5, 0), 0x2340, !hz },
        };
        set_r(m, 3, words(rt[k], ~rt[k], ~rt[k], ~rt[k]));
        set_r(m, 5, words(0xFFFC2342, 0, 0, 0));
        for (unsigned n = 0; n < sizeof(c) / sizeof(c[0]); n++) {
            put32(m, 0x1000, c[n].insn);
            run_at(m, 0x1000, 1);
            CHECK(uam_hart_pc(hart(m)) == (c[n].taken ? c[n].to : 0x1004), "%s with %08x: pc 0x%llx", c[n].name,
                  rt[k], (unsigned long long)uam_hart_pc(hart(m)));
        }
    }
    put32(m, 0x3FFFC, spu_brz(3, 1));   /* not taken and taken, the next instruction is at 0 */
    set_r(m, 3, splat(1));
    run_at(m, 0x3FFFC, 1);
    EQ(uam_hart_pc(hart(m)), 0, "an untaken branch at the last word");

    /* Straight-line code over the end of the local store. */
    put32(m, 0x3FFF8, spu_ila(10, 1));
    put32(m, 0x3FFFC, spu_ai(10, 10, 2));
    put32(m, 0, spu_ai(10, 10, 4));
    put32(m, 4, spu_br(0));
    run_at(m, 0x3FFF8, 4);
    check_r(m, 10, splat(7), "code that runs over the end");
    EQ(uam_hart_pc(hart(m)), 4, "the pc after it");
    /* and a guest's store to its part behind the end is seen by the next pass */
    set_r(m, 11, words(spu_ai(10, 10, 8), spu_br(0), 0, 0));
    put32(m, 0x1000, spu_stqa(11, 0));
    run_at(m, 0x1000, 1);
    run_at(m, 0x3FFF8, 4);
    check_r(m, 10, splat(11), "code that runs over the end, stored to at 0");
}

/* D and E: seen in bit 0 of the next pc (CBEA 8.5.3). */
static void test_interrupt_enable(uam_machine *m)
{
    set_r(m, 5, words(0x2000, 0, 0, 0));
    set_r(m, 3, splat(0));
    const struct { const char *name; uint32_t insn; unsigned from, to; } t[] = {
        { "bi with E", spu_bi(5, SPU_F_E), 0, 1 },
        { "bi with neither", spu_bi(5, 0), 1, 1 },
        { "bi with both", spu_bi(5, SPU_F_D | SPU_F_E), 1, 1 },
        { "bi with D", spu_bi(5, SPU_F_D), 1, 0 },
        { "bisl with E", spu_bisl(6, 5, SPU_F_E), 0, 1 },
        { "biz taken with D", spu_biz(3, 5, SPU_F_D), 1, 0 },
        { "bihz taken with E", spu_bihz(3, 5, SPU_F_E), 0, 1 },
        { "iret with D", spu_iret(5, SPU_F_D), 1, 0 },
    };
    EQ(uam_spu_next_pc(hart(m)) & 1, 0, "interrupts are disabled after reset");
    for (unsigned k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
        EQ(uam_spu_next_pc(hart(m)) & 1, t[k].from, "before");
        put32(m, 0x1000, t[k].insn);
        run_at(m, 0x1000, 1);
        EQ(uam_spu_next_pc(hart(m)), (t[k].insn >> 21 == 0x1AA ? 0x3450 : 0x2000) | t[k].to, t[k].name);
        CHECK(uam_hart_reg_write(hart(m), "srr0", 0x3453) == UAM_OK, "SRR0, for iret");
    }
    put32(m, 0x1000, spu_binz(3, 5, SPU_F_E));
    run_at(m, 0x1000, 1);
    EQ(uam_spu_next_pc(hart(m)), 0x1004, "binz not taken leaves them disabled");
}

/* ---- stops ---- */

typedef struct seen { unsigned n; uam_exception e; } seen;

static uam_hook_action on_exception(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    seen *s = ctx;
    (void)cpu;
    s->n++;
    s->e = *e;
    return UAM_HOOK_CONTINUE;
}

static void test_stops(void)
{
    uam_machine *m = machine();
    seen s = { 0 };
    CHECK(uam_hart_add_exc_hook(hart(m), on_exception, &s) >= 0, "exception hook");
    EQ(uam_spu_status(hart(m)), UAM_SPU_STATUS_RUNNING, "a hart runs from reset");

    put32(m, 0x1000, spu_stop(0x2ABC));
    put32(m, 0x1004, spu_ila(3, 0x111));
    put32(m, 0x1008, spu_stopd(1, 2, 3));
    put32(m, 0x100C, spu_br(0));
    uam_hart_set_pc(hart(m), 0x1000);
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "a stop ends the run");
    EQ(uam_spu_status(hart(m)), 0x2ABC0002, "stop's code");
    EQ(uam_hart_pc(hart(m)), 0x1004, "the pc behind it");
    EQ(uam_hart_icount(hart(m)), 1, "one instruction");
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "and nothing runs");
    EQ(uam_hart_icount(hart(m)), 1, "no more instructions");
    EQ(uam_spu_run(hart(m), uam_spu_next_pc(hart(m))), UAM_OK, "continue");
    EQ(uam_spu_status(hart(m)), UAM_SPU_STATUS_RUNNING, "the code is gone");
    EQ(uam_spu_run(hart(m), 0), UAM_ERR_INVALID, "a running hart is not started");
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "to the stopd");
    EQ(uam_spu_status(hart(m)), 0x3FFF0002, "stopd's code");
    check_r(m, 3, splat(0x111), "what ran in between");
    EQ(s.n, 0, "a stop is no exception");

    EQ(uam_spu_run(hart(m), 0x4100F), UAM_OK, "continue elsewhere, interrupts enabled");
    EQ(uam_spu_next_pc(hart(m)), 0x100D, "the next pc: modulo the local store, bit 1 dropped");
    EQ(uam_machine_run(m, 5), UAM_STOP_INSN_LIMIT, "in the loop");
    uam_spu_request_stop(hart(m));
    EQ(uam_spu_status(hart(m)), 0, "stopped from outside, with no reason");
    EQ(uam_machine_run(m, 5), UAM_STOP_DEADLOCK, "it stays stopped");
    EQ(uam_spu_next_pc(hart(m)), 0x100D, "where it was");
    uam_spu_request_stop(hart(m));
    EQ(uam_spu_run(hart(m), 0x1000), UAM_OK, "start again");

    /* Halts: RA is register 4, RB 5; RT is not written. */
    const struct { const char *name; uint32_t insn, ra, rb; bool halts; } h[] = {
        { "heq", spu_heq(3, 4, 5), 7, 7, true },
        { "heq", spu_heq(3, 4, 5), 7, 0x80000007, false },
        { "heqi", spu_heqi(3, 4, -512), 0xFFFFFE00, 0, true },
        { "heqi", spu_heqi(3, 4, -512), 0x00000200, 0, false },
        { "hgt", spu_hgt(3, 4, 5), 0, 0xFFFFFFFF, true },
        { "hgt", spu_hgt(3, 4, 5), 0xFFFFFFFF, 0, false },
        { "hgt equal", spu_hgt(3, 4, 5), 9, 9, false },
        { "hgti", spu_hgti(3, 4, -1), 0, 0, true },
        { "hgti equal", spu_hgti(3, 4, -1), 0xFFFFFFFF, 0, false },
        { "hgti less", spu_hgti(3, 4, -1), 0x80000000, 0, false },
        { "hlgt", spu_hlgt(3, 4, 5), 0xFFFFFFFF, 0, true },
        { "hlgt", spu_hlgt(3, 4, 5), 0, 0xFFFFFFFF, false },
        { "hlgt equal", spu_hlgt(3, 4, 5), 9, 9, false },
        { "hlgti", spu_hlgti(3, 4, -2), 0xFFFFFFFF, 0, true },
        { "hlgti", spu_hlgti(3, 4, -2), 0x7FFFFFFF, 0, false },
        { "hlgti equal", spu_hlgti(3, 4, -2), 0xFFFFFFFE, 0, false },
    };
    for (unsigned k = 0; k < sizeof(h) / sizeof(h[0]); k++) {
        const unsigned before = s.n;
        set_r(m, 3, splat(0x3333));
        set_r(m, 4, words(h[k].ra, h[k].rb, h[k].rb, h[k].rb));
        set_r(m, 5, words(h[k].rb, h[k].ra, h[k].ra, h[k].ra));
        put32(m, 0x1100, h[k].insn);
        put32(m, 0x1104, spu_stop(1));
        uam_hart_set_pc(hart(m), 0x1100);
        EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, h[k].name);
        EQ(uam_spu_status(hart(m)), h[k].halts ? UAM_SPU_STATUS_HALTED : 0x00010002, h[k].name);
        EQ(uam_hart_pc(hart(m)), h[k].halts ? 0x1104 : 0x1108, h[k].name);
        EQ(s.n - before, h[k].halts, "a halt is an exception");
        if (h[k].halts) {
            EQ(s.e.cause, UAM_SPU_EXC_HALT, "its cause");
            EQ(s.e.pc, 0x1100, "its pc");
        }
        check_r(m, 3, splat(0x3333), "a halt's RT");
        EQ(uam_spu_run(hart(m), 0x1100), UAM_OK, "again");
    }

    /* Invalid: no instruction. */
    const uint32_t bad[] = { 0x00800000u, 0xFFE00000u & ~0xE0000000u };
    for (unsigned k = 0; k < 2; k++) {
        put32(m, 0x1200, spu_nop(0));
        put32(m, 0x1204, bad[k]);
        uam_hart_set_pc(hart(m), 0x1200);
        EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "an invalid instruction stops the hart");
        EQ(uam_spu_status(hart(m)), UAM_SPU_STATUS_INVALID, "its status");
        EQ(uam_hart_pc(hart(m)), 0x1204, "its pc");
        EQ(s.e.cause, UAM_SPU_EXC_INVALID, "its cause");
        EQ(s.e.tval, bad[k], "its word");
        EQ(uam_spu_run(hart(m), 0), UAM_OK, "started again");
    }
    CHECK(uam_machine_reset(m, 0x40) == UAM_OK, "reset");
    EQ(uam_spu_status(hart(m)), UAM_SPU_STATUS_RUNNING, "running after a reset");
    EQ(uam_spu_next_pc(hart(m)), 0x40, "at its entry");
    tm_free(m);
}

static uam_hook_action stop_it(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)cpu;
    (void)pc;
    uam_spu_request_stop(ctx);
    return UAM_HOOK_STOP;   /* uam/isa/spu.h: for a stop before this instruction */
}

static void test_start_stopped(void)
{
    static const uam_spu_config cfg = { .name = "stopped", .ls_size = LS_SIZE, .start_stopped = true };
    uam_machine *m = machine_on(jit, &cfg, LS_SIZE);
    put32(m, 0, spu_ila(3, 1));
    put32(m, 4, spu_br(0));
    put32(m, 0x100, spu_ai(3, 3, 1));
    put32(m, 0x104, spu_br(-1));
    EQ(uam_spu_status(hart(m)), 0, "stopped from reset");
    EQ(uam_machine_run(m, 10), UAM_STOP_DEADLOCK, "nothing runs");
    EQ(uam_hart_icount(hart(m)), 0, "no instruction");
    CHECK(uam_hart_add_pc_hook(hart(m), 0x104, stop_it, hart(m)) == UAM_OK, "hook");
    EQ(uam_spu_run(hart(m), 0x100), UAM_OK, "start");
    EQ(uam_machine_run(m, 100), UAM_STOP_HOOK, "stopped from inside the run");
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "and it stays stopped");
    check_r(m, 3, splat(1), "one pass");
    EQ(uam_spu_next_pc(hart(m)) & ~3u, 0x104, "before the instruction");
    tm_free(m);
}

/* ---- code that is stored to ---- */

static void test_self_modified(uam_machine *m)
{
    /* loop: r10 += (patched immediate); the store writes the next pass's instruction */
    put32(m, 0x1000, spu_stqa(20, 0x1010 / 4));
    put32(m, 0x1004, spu_sync(0));
    put32(m, 0x1008, spu_lnop());
    put32(m, 0x100C, spu_br(1));
    put32(m, 0x1010, spu_stop(1));
    put32(m, 0x1014, spu_stop(2));
    put32(m, 0x1018, spu_stop(3));
    put32(m, 0x101C, spu_stop(4));
    set_r(m, 20, words(spu_ai(10, 10, 5), spu_or(20, 21, 21), spu_nop(0), spu_br(-7)));
    set_r(m, 21, words(spu_ai(10, 10, 7), spu_nop(0), spu_nop(0), spu_br(0)));
    set_r(m, 10, splat(0));
    run_at(m, 0x1000, 40);
    check_r(m, 10, splat(12), "each pass ran what was stored last");
    EQ(uam_hart_pc(hart(m)), 0x101C, "at the last pass's end");
}

/* ---- random programs ---- */

static const spu_op any_ops[] = {
    SPU_OP_lqd, SPU_OP_lqx, SPU_OP_lqa, SPU_OP_lqr, SPU_OP_stqd, SPU_OP_stqx, SPU_OP_stqa, SPU_OP_stqr,
    SPU_OP_br, SPU_OP_bra, SPU_OP_brsl, SPU_OP_brasl, SPU_OP_brnz, SPU_OP_brz, SPU_OP_brhnz, SPU_OP_brhz,
    SPU_OP_bi, SPU_OP_bisl, SPU_OP_biz, SPU_OP_binz, SPU_OP_bihz, SPU_OP_bihnz,
    SPU_OP_heq, SPU_OP_heqi, SPU_OP_hgt, SPU_OP_hgti, SPU_OP_hlgt, SPU_OP_hlgti, SPU_OP_stop, SPU_OP_stopd,
    SPU_OP_nop, SPU_OP_lnop, SPU_OP_sync, SPU_OP_dsync, SPU_OP_mtspr, SPU_OP_hbr, SPU_OP_hbra, SPU_OP_hbrr,
};
#define N_ANY (sizeof(any_ops) / sizeof(any_ops[0]))

static const spu_op float_ops[] = {
    SPU_OP_fa, SPU_OP_fs, SPU_OP_fm, SPU_OP_fma, SPU_OP_fnms, SPU_OP_fms, SPU_OP_frest, SPU_OP_frsqest, SPU_OP_fi,
    SPU_OP_csflt, SPU_OP_cflts, SPU_OP_cuflt, SPU_OP_cfltu, SPU_OP_fceq, SPU_OP_fcmeq, SPU_OP_fcgt, SPU_OP_fcmgt,
    SPU_OP_fscrrd, SPU_OP_fscrwr, SPU_OP_dfa, SPU_OP_dfs, SPU_OP_dfm, SPU_OP_dfma, SPU_OP_dfms, SPU_OP_dfnma,
    SPU_OP_dfnms, SPU_OP_frds, SPU_OP_fesd, SPU_OP_dfceq, SPU_OP_dfcmeq, SPU_OP_dfcgt, SPU_OP_dfcmgt, SPU_OP_dftsv,
};
#define N_FLOAT (sizeof(float_ops) / sizeof(float_ops[0]))

static uint32_t random_insn(void)
{
    const int rt = (int)(rnd() % 12), ra = (int)(rnd() % 12), rb = (int)(rnd() % 12), rc = (int)(rnd() % 12);
    if (rnd() % 200 == 0)
        return rnd() ^ rnd() << 16;   /* anything */
    const uint32_t kind = rnd() % 8;
    const spu_op op = kind < 4 ? data_ops[rnd() % N_DATA]
                    : kind < 6 ? float_ops[rnd() % N_FLOAT] : any_ops[rnd() % N_ANY];
    return assemble(op, rt, ra, rb, rc);
}

static void compare(uam_machine *m, const model *M, unsigned round, bool memory)
{
    static uint8_t ls[LS_SIZE];
    for (unsigned n = 0; n < 128; n++) {
        const quad got = get_r(m, n);
        if (memcmp(&got, &M->r[n], 16)) {
            char what[48];
            snprintf(what, sizeof(what), "round %u: r%u", round, n);
            check_quad(got, M->r[n], what);
        }
    }
    for (unsigned k = 0; k < 4; k++)
        CHECK(word_of(get_r(m, 128), k) == M->fpscr[k], "round %u: FPSCR word %u %08x want %08x", round, k,
              word_of(get_r(m, 128), k), M->fpscr[k]);
    CHECK(uam_hart_pc(hart(m)) == M->pc, "round %u: pc 0x%llx want 0x%x", round,
          (unsigned long long)uam_hart_pc(hart(m)), M->pc);
    CHECK(uam_spu_status(hart(m)) == M->status, "round %u: status %08x want %08x", round, uam_spu_status(hart(m)),
          M->status);
    CHECK((uam_spu_next_pc(hart(m)) & 1) == M->ie, "round %u: interrupt enable", round);
    if (memory) {
        CHECK(uam_debug_read(hart(m), 0, true, ls, LS_SIZE, NULL, 0) == LS_SIZE, "read the local store");
        CHECK(!memcmp(ls, M->ls, LS_SIZE), "round %u: the local store", round);
    }
}

/* The estimates' tables, of which test_spu_fp.c is the judge. */
static void read_estimates(void)
{
    uam_machine *m = machine();
    const uint32_t w[2] = { spu_frest(3, 4), spu_frsqest(3, 4) };
    for (uint32_t k = 0; k < 32; k++) {
        const quad x = words(0x3F800000 | k << 18, 0x40000000 | k << 18, 0, 0);
        for (unsigned n = 0; n < 2; n++) {
            set_r(m, 4, x);
            put32(m, 0x1000, w[n]);
            run_at(m, 0x1000, 1);
            if (n == 0)
                estimates.reciprocal[k] = word_of(get_r(m, 3), 0) & 0x7FFFFF;
            for (unsigned e = 0; n == 1 && e < 2; e++)
                estimates.root[!e][k] = word_of(get_r(m, 3), e) & 0x7FFFFF;
        }
    }
    tm_free(m);
}

static void test_random(void)
{
    static model M;
    unsigned done = 0, stops = 0;
    const int failed = n_failed;
    read_estimates();
    for (unsigned program = 0; program < 12; program++) {
        uam_machine *m = machine();
        memset(&M, 0, sizeof(M));
        M.mask = LS_SIZE - 1;
        M.status = UAM_SPU_STATUS_RUNNING;
        for (uint32_t a = 0; a < LS_SIZE; a += 4) {
            const uint32_t w = random_insn();
            M.ls[a] = (uint8_t)(w >> 24);
            M.ls[a + 1] = (uint8_t)(w >> 16);
            M.ls[a + 2] = (uint8_t)(w >> 8);
            M.ls[a + 3] = (uint8_t)w;
        }
        CHECK(uam_bus_load_bytes(uam_machine_bus(m), 0, M.ls, LS_SIZE) == UAM_OK, "load");
        for (unsigned n = 0; n < 128; n++)
            set_r(m, n, M.r[n] = random_quad());
        for (unsigned round = 0; round < 400 && n_failed == failed; round++) {
            const unsigned limit = 1 + rnd() % 60;
            unsigned n = 0;
            while (n < limit && M.status == UAM_SPU_STATUS_RUNNING) {
                model_step(&M);
                n++;
            }
            const uint64_t before = uam_hart_icount(hart(m));
            const uam_stop_reason r = uam_machine_run(m, limit);
            CHECK(r == UAM_STOP_INSN_LIMIT || (r == UAM_STOP_DEADLOCK && M.status != UAM_SPU_STATUS_RUNNING),
                  "round %u: %s", round, uam_stop_reason_str(r));
            EQ(uam_hart_icount(hart(m)) - before, n, "instructions");
            compare(m, &M, round, round % 100 == 99);
            done += n;
            if (M.status != UAM_SPU_STATUS_RUNNING) {   /* go on somewhere else */
                const uint32_t npc = rnd();
                stops++;
                EQ(uam_spu_run(hart(m), npc), UAM_OK, "continue");
                M.pc = npc & (LS_SIZE - 1) & ~3u;
                M.ie = npc & 1;
                M.status = UAM_SPU_STATUS_RUNNING;
                for (unsigned k = 0; k < 12; k++)   /* the constants would win over time */
                    set_r(m, k, M.r[k] = random_quad());
            }
        }
        compare(m, &M, 400, true);
        tm_free(m);
    }
    CHECK(done > 20000 && stops > 200, "%u instructions, %u stops", done, stops);
}

/* ---- snapshots ---- */

/* A loop that stores a changing register over 16 quadwords, enables interrupts on the way
 * and stops in the end. */
static void load_loop(uam_machine *m)
{
    const uint32_t code[] = {
        spu_ila(3, 0x2000), spu_ila(4, 16), spu_ilhu(5, 0x1234), spu_iohl(5, 0x5678), spu_ila(9, 0x118),
        spu_bi(9, SPU_F_E),
        /* 0x118 */ spu_a(5, 5, 3), spu_stqd(5, 3, 0), spu_lqd(6, 3, 0), spu_xor(7, 7, 6), spu_ai(3, 3, 16),
        spu_ai(4, 4, -1), spu_brnz(4, -6), spu_stop(0x55),
    };
    for (unsigned k = 0; k < sizeof(code) / 4; k++)
        put32(m, 0x100 + 4 * k, code[k]);
    uam_hart_set_pc(hart(m), 0x100);
}
#define LOOP_INSNS (6 + 16 * 7 + 1)

static uint64_t digest(uam_machine *m)
{
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "take");
    const uint64_t d = s ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    return d;
}

static void test_snapshot(void)
{
    uam_machine *m = machine();
    load_loop(m);
    EQ(uam_machine_run(m, 1000), UAM_STOP_DEADLOCK, "the loop stops");
    EQ(uam_hart_icount(hart(m)), LOOP_INSNS, "its instructions");
    EQ(uam_spu_status(hart(m)), 0x00550002, "its code");
    const uint64_t want = digest(m);
    tm_free(m);

    uam_machine *o = machine_on(!jit, &whole, LS_SIZE);   /* where each cut goes on: the other backend */
    for (unsigned cut = 0; cut <= LOOP_INSNS; cut++) {
        m = machine();
        load_loop(m);
        if (cut)
            uam_machine_run(m, cut);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "take");
        tm_free(m);
        CHECK(uam_snapshot_restore(o, s) == UAM_OK, "restore at %u", cut);
        EQ(uam_hart_icount(hart(o)), cut, "the instructions");
        EQ(uam_spu_status(hart(o)), cut == LOOP_INSNS ? 0x00550002 : UAM_SPU_STATUS_RUNNING, "the status");
        EQ(uam_spu_next_pc(hart(o)) & 1, cut >= 6, "the interrupt enable");
        EQ(uam_machine_run(o, 1000), UAM_STOP_DEADLOCK, "to the end");
        CHECK(digest(o) == want, "cut at %u: another end", cut);
        uam_snapshot_free(s);
    }
    /* and a stopped hart restored into a running machine continues as one */
    CHECK(uam_hart_reg_write(hart(o), "srr0", 0x1234) == UAM_OK, "SRR0");
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(o, &s) == UAM_OK, "take");
    m = machine();
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore");
    uint64_t v = 0;
    CHECK(uam_hart_reg_read(hart(m), "srr0", &v) == UAM_OK, "read SRR0");
    EQ(v, 0x1234, "SRR0");
    EQ(uam_machine_run(m, 10), UAM_STOP_DEADLOCK, "still stopped");
    EQ(uam_spu_run(hart(m), 0x100), UAM_OK, "and started");
    EQ(uam_machine_run(m, 1000), UAM_STOP_DEADLOCK, "a second time through");
    EQ(uam_hart_icount(hart(m)), 2 * LOOP_INSNS, "its instructions");
    tm_free(m);
    static const uam_spu_config small = { .name = "small", .ls_size = 0x8000, .options = UAM_SPU_OPT_DFCMP };
    m = machine_on(jit, &small, LS_SIZE);
    fprintf(stderr, "test_spu: two refused restores follow\n");
    CHECK(uam_snapshot_restore(m, s) != UAM_OK, "a local store of another size refuses it");
    tm_free(m);
    m = machine_on(jit, NULL, LS_SIZE);
    CHECK(uam_snapshot_restore(m, s) != UAM_OK, "a model without the optional instructions refuses it");
    tm_free(m);
    uam_snapshot_free(s);
    tm_free(o);
}

/* ---- the debugger's view and the model ---- */

static void test_view(void)
{
    uam_machine *m = machine();
    const quad Q = words(0x00010203, 0x04050607, 0x08090A0B, 0x0C0D0E0F);
    unsigned no = 999;
    uint8_t buf[UAM_DEBUG_REG_MAX];
    uint64_t v = 0;
    EQ(uam_debug_reg_count(cpu0(m)), 128 + 3 + 128, "registers");
    CHECK(uam_isa_reg_by_name(&uam_isa_spu, "r127", &no) && no == 127, "r127 is %u", no);
    EQ(uam_debug_reg_size(cpu0(m), no), 16, "its size");
    set_r(m, 127, Q);
    CHECK(uam_debug_reg_read(cpu0(m), no, &v, buf) && !memcmp(buf, Q.b, 16), "r127 in target order");
    CHECK(uam_hart_reg_read(hart(m), "s127", &v) == UAM_OK, "s127");
    EQ(v, 0x00010203, "the preferred slot");
    CHECK(uam_hart_reg_write(hart(m), "s127", 0xAABBCCDD) == UAM_OK, "write s127");
    check_r(m, 127, words(0xAABBCCDD, 0x04050607, 0x08090A0B, 0x0C0D0E0F), "only the preferred slot is written");
    CHECK(uam_isa_reg_by_name(&uam_isa_spu, "r9", &no) && uam_debug_reg_write(cpu0(m), no, 0, Q.b), "write r9");
    check_r(m, 9, Q, "r9 written whole");
    CHECK(uam_isa_reg_by_name(&uam_isa_spu, "fpscr", &no) && no == 130 && uam_debug_reg_size(cpu0(m), no) == 16
          && uam_debug_reg_write(cpu0(m), no, 0, Q.b) && uam_debug_reg_read(cpu0(m), no, &v, buf)
          && !memcmp(buf, Q.b, 16), "fpscr");
    CHECK(uam_isa_reg_by_name(&uam_isa_spu, "s0", &no) && no == 131, "s0 is %u", no);
    CHECK(uam_hart_reg_write(hart(m), "pc", 0x41236) == UAM_OK && uam_hart_reg_read(hart(m), "pc", &v) == UAM_OK, "pc");
    EQ(v, 0x1234, "a pc is a word's address in the local store");
    /* the layout in the register file: r0's preferred slot at 12 */
    set_r(m, 0, words(0x11223344, 0, 0, 0));
    EQ(uam_cpu_reg_read(cpu0(m), 12, 32), 0x11223344, "a 128-bit little-endian integer");
    fprintf(stderr, "test_spu: a refused configuration follows\n");
    EQ(uam_spu_configure(hart(m), &uam_spu_base), UAM_ERR_SEALED, "configured after sealing");
    tm_free(m);

    m = tm_new(&uam_isa_spu);
    static const uint32_t sizes[] = { 0, 1, 2048, 0x3FFFF, 0x30000, 0x80000001 };
    for (unsigned k = 0; k < sizeof(sizes) / 4; k++) {
        const uam_spu_config bad = { .ls_size = sizes[k] };
        EQ(uam_spu_configure(hart(m), &bad), UAM_ERR_INVALID, "a local store of no power of two");
    }
    EQ(uam_spu_configure(hart(m), NULL), UAM_ERR_INVALID, "no model");
    CHECK(uam_spu_config_of(hart(m))->ls_size == LS_SIZE, "256 KiB without a model");
    CHECK(!uam_spu_config_of(NULL) && !uam_spu_status(NULL) && uam_spu_run(NULL, 0) == UAM_ERR_INVALID, "no hart");
    tm_free(m);
}

/* ---- two harts, a space each ---- */

static uam_hook_action start_other(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)cpu;
    (void)pc;
    CHECK(uam_spu_run(ctx, 0x200) == UAM_OK, "one hart starts another");
    return UAM_HOOK_CONTINUE;
}

static void test_two(void)
{
    static const uam_spu_config stopped = { .name = "second", .ls_size = LS_SIZE, .start_stopped = true };
    uam_machine *m = tm_new(&uam_isa_spu);
    uam_hart *h1 = m ? uam_machine_add_hart(m, "hart1", &uam_isa_spu) : NULL;
    uam_space *s1 = m ? uam_space_new(m, "ls1") : NULL;
    CHECK(h1 && s1, "a second hart and its space");
    if (!h1 || !s1)
        return;
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ls", 0, LS_SIZE) == UAM_OK, "map");
    CHECK(uam_space_map_ram(s1, "ls", 0, LS_SIZE) == UAM_OK, "map the second");
    CHECK(uam_hart_set_space(h1, s1) == UAM_OK && uam_spu_configure(h1, &stopped) == UAM_OK, "the second hart");
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    tm_seal_at(m, 0x100);
    /* 100 passes, then a stop; the other hart begins when this one is at 0x10C */
    put32(m, 0x100, spu_ila(3, 100));
    put32(m, 0x104, spu_ai(3, 3, -1));
    put32(m, 0x108, spu_brnz(3, -1));
    put32(m, 0x10C, spu_stop(7));
    static const uint8_t other[8] = { 0x42, 0x00, 0x21, 0x03,      /* ila $3,66 */
                                      0x00, 0x00, 0x00, 0x09 };    /* stop 9 */
    CHECK(uam_space_load_bytes(s1, 0x200, other, 8) == UAM_OK, "the second hart's code");
    CHECK(uam_hart_add_pc_hook(hart(m), 0x10C, start_other, h1) == UAM_OK, "hook");
    EQ(uam_machine_run(m, 100000), UAM_STOP_DEADLOCK, "both stop");
    EQ(uam_spu_status(hart(m)), 0x00070002, "the first");
    EQ(uam_spu_status(h1), 0x00090002, "the second");
    EQ(uam_hart_icount(h1), 2, "the second's instructions");
    uint64_t v = 0;
    CHECK(uam_hart_reg_read(h1, "s3", &v) == UAM_OK, "read");
    EQ(v, 66, "from its own local store");
    tm_free(m);
}

int main(void)
{
    for (unsigned b = 0; b < 2; b++) {
        jit = b;
        uam_machine *m = machine();
        test_written_out(m);
        test_data(m);
        test_sweeps(m);
        test_memory(m);
        test_branches(m);
        test_self_modified(m);
        tm_free(m);
        m = machine();
        test_interrupt_enable(m);
        tm_free(m);
        test_small_store();
        test_stops();
        test_start_stopped();
        test_random();
        test_snapshot();
        test_view();
        test_two();
        printf("test_spu: %s done, %d checks, %d failed\n", b ? "jit" : "interpreter", n_checks, n_failed);
    }
    return n_failed != 0;
}
