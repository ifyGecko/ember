/*
 * test_spu_fp.c - The SPU's floating-point instructions (isa/spu/spu_fp.c on the core's
 * src/fp) on the interpreter and the JIT, with what they leave in the FPSCR.
 *
 * Single precision:
 *   - against spu_fp_model.h, which computes exactly on wide integers: the arithmetic and the
 *     compares on every pair (the fused ones: triple) of edge values, on random values, on
 *     near-cancelling ones and at both ends of the range; the conversions with every immediate;
 *     each of an instruction's four slices on operands of its own
 *   - values written out from the ISA's rules, worked by hand
 *   - the estimates: the code sequences on the pages of frest and frsqest, with the results and
 *     bounds these state, over the operands' fractions (`--all`: every one, else every 61st
 *     and those around the tables' steps); a digest of all the entries, which are ember's own
 *     definition and must not change unseen
 *   - the FPSCR: which bits exist, that flags stay, which slice sets which
 * Double precision, against the model too, the two slices on operands and in rounding modes of
 * their own:
 *   - every pair (the fused ones: triple) of edge values, zeros, denormals, infinities and
 *     NaNs of both kinds among them; random, near-cancelling and halfway values; results at
 *     both ends of the range; in all four modes
 *   - the conversions around single precision's halfway points and ends
 *   - the compares and dftsv, and that a model without them stops at them
 *   - values worked by hand, with their flags
 */
#include <stdio.h>
#include <string.h>

#include "spu_asm.h"
#include "spu_fp_model.h"
#include "test_machine.h"
#include "uam/isa/spu.h"

static unsigned long n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond) && n_failed++ < 100) {                                 \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

typedef struct four { uint32_t w[4]; } four;   /* word element 0 first */

static uam_machine *m;
static model_table table;

#define FPSCR 128

static void set_r(unsigned n, four v)
{
    for (unsigned k = 0; k < 4; k++)
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 16 * n + 12 - 4 * k, 32, v.w[k]);
}

static four get_r(unsigned n)
{
    four v;
    for (unsigned k = 0; k < 4; k++)
        v.w[k] = (uint32_t)uam_cpu_reg_read(uam_machine_cpu(m, 0), 16 * n + 12 - 4 * k, 32);
    return v;
}

static four all(uint32_t w) { return (four){ { w, w, w, w } }; }

/* The program at 0x1000, stored when it is another than the last one. */
static void run(const uint32_t *code, unsigned n)
{
    static uam_machine *in;
    static uint32_t last[16];
    static unsigned n_last;
    if (in != m || n_last != n || memcmp(last, code, 4 * n)) {
        uint8_t b[64];
        for (unsigned k = 0; k < 4 * n; k++)
            b[k] = (uint8_t)(code[k / 4] >> (24 - 8 * (k % 4)));
        CHECK(uam_bus_load_bytes(uam_machine_bus(m), 0x1000, b, 4 * n) == UAM_OK, "load");
        memcpy(last, code, 4 * n);
        n_last = n;
        in = m;
    }
    uam_hart_set_pc(uam_machine_hart(m, 0), 0x1000);
    CHECK(uam_machine_run(m, n) == UAM_STOP_INSN_LIMIT, "run");
}

static uint32_t rnd(void)
{
    static uint64_t x = 0x9E3779B97F4A7C15;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return (uint32_t)(x >> 16);
}

/* ---- against the model ---- */

/* RT, RA, RB, RC are registers 3 to 6. */
static void one(uint32_t w, four a, four b, four c)
{
    const spu_insn i = spu_decode(w);
    uint32_t rt[4] = { 0 }, fpscr[4] = { 0 };
    set_r(4, a);
    set_r(5, b);
    set_r(6, c);
    set_r(FPSCR, all(0));
    run(&w, 1);
    CHECK(m_float(&table, i, a.w, b.w, c.w, rt, fpscr), "the model has %s", spu_op_name(i.op));
    const four got = get_r(3), flags = get_r(FPSCR);
    for (unsigned k = 0; k < 4; k++)
        CHECK(got.w[k] == rt[k] && flags.w[k] == fpscr[k],
              "%s imm %d slice %u of %08x %08x %08x: %08x, FPSCR %08x; want %08x, %08x", spu_op_name(i.op), i.imm, k,
              a.w[k], b.w[k], c.w[k], got.w[k], flags.w[k], rt[k], fpscr[k]);
}

/* Cases gathered by fours, so that the slices differ. */
static struct { uint32_t w; four a, b, c; unsigned n; } batch;

static void flush(void)
{
    if (batch.n)
        one(batch.w, batch.a, batch.b, batch.c);
    batch.n = 0;
}

static void add_case(uint32_t w, uint32_t a, uint32_t b, uint32_t c)
{
    if (batch.w != w)
        flush();
    batch.w = w;
    batch.a.w[batch.n] = a;
    batch.b.w[batch.n] = b;
    batch.c.w[batch.n] = c;
    if (++batch.n == 4)
        flush();
}

static const uint32_t edge[] = {
    0x00000000, 0x00000001, 0x007FFFFF, 0x00400000,               /* zeros */
    0x00800000, 0x00800001, 0x00FFFFFF, 0x01000000, 0x01000001,   /* the least numbers */
    0x0C000000, 0x33800000, 0x34000000, 0x3F000000, 0x3F7FFFFF, 0x3F800000, 0x3F800001, 0x3FFFFFFF, 0x40000000,
    0x40490FDB, 0x4B000001, 0x4B800000, 0x4EFFFFFF, 0x4F000000, 0x4F7FFFFF, 0x4F800000, 0x5F800000, 0x7E800000,
    0x7F000000, 0x7F7FFFFF,                                       /* the greatest of IEEE 754 */
    0x7F800000, 0x7F800001, 0x7FBFFFFF, 0x7FC00000, 0x7FFFFFFE, 0x7FFFFFFF,
};
#define N_EDGE (sizeof(edge) / 4)

static uint32_t near(uint32_t v, unsigned bits)   /* v, a few units of its last places away */
{
    return v ^ (rnd() & ((1u << bits) - 1));
}

static void test_arithmetic(void)
{
    const uint32_t two[] = { spu_fa(3, 4, 5), spu_fs(3, 4, 5), spu_fm(3, 4, 5), spu_fi(3, 4, 5), spu_fceq(3, 4, 5),
                             spu_fcgt(3, 4, 5), spu_fcmeq(3, 4, 5), spu_fcmgt(3, 4, 5) };
    const uint32_t three[] = { spu_fma(3, 4, 5, 6), spu_fnms(3, 4, 5, 6), spu_fms(3, 4, 5, 6) };
    for (unsigned k = 0; k < sizeof(two) / 4; k++) {
        for (unsigned x = 0; x < 2 * N_EDGE; x++)
            for (unsigned y = 0; y < 2 * N_EDGE; y++)
                add_case(two[k], edge[x / 2] | x << 31, edge[y / 2] | y << 31, 0);
        for (unsigned n = 0; n < 6000; n++) {
            const uint32_t a = rnd() ^ rnd() << 16;
            add_case(two[k], a, rnd() ^ rnd() << 16, 0);
            add_case(two[k], a, near(a, 4) ^ (n & 1) << 31, 0);                  /* cancels, or is equal */
            add_case(two[k], a, near(a, 24) ^ (rnd() & 0x81800000), 0);          /* exponents close by */
            add_case(two[k], a, (rnd() & 0x807FFFFF) | ((a >> 23) + rnd() % 60 - 30) % 256 << 23, 0);
            /* at the top of the range, and at the bottom */
            const uint32_t f = rnd() & 0x807FFFFF, e = m_exp(a);
            add_case(two[k], a, f | (k == 2 ? 382 + n % 3 - e : 253 + n % 3) % 256 << 23, 0);
            add_case(two[k], a, f | (k == 2 ? 126 + 256 + n % 3 - e : 1 + n % 25) % 256 << 23, 0);
        }
    }
    for (unsigned k = 0; k < sizeof(three) / 4; k++) {
        for (unsigned x = 0; x < N_EDGE; x++)
            for (unsigned y = 0; y < N_EDGE; y++)
                for (unsigned z = 0; z < 2 * N_EDGE; z++)
                    add_case(three[k], edge[x] | (y & 1) << 31, edge[y], edge[z / 2] | z << 31);
        for (unsigned n = 0; n < 8000; n++) {
            uint32_t a = rnd() ^ rnd() << 16, b = rnd() ^ rnd() << 16;
            add_case(three[k], a, b, rnd() ^ rnd() << 16);
            /* a third operand near the product, of either sign: what is left is far below both */
            b = (b & 0x807FFFFF) | (127 + rnd() % 40 - 20) << 23;
            a = (a & 0x807FFFFF) | (64 + rnd() % 128) << 23;
            uint32_t ignored = 0;
            const uint32_t p = fx_result(m_product(a, b), &ignored);
            add_case(three[k], a, b, near(p, n % 8));
            add_case(three[k], a, b, near(p, n % 8) ^ 0x80000000);
            add_case(three[k], a, b, (rnd() & 0x807FFFFF) | (m_exp(p) + rnd() % 80 - 40) % 256 << 23);
        }
    }
    flush();
}

static void test_conversions(void)
{
    static const uint32_t integers[] = { 0, 1, 2, 3, 0xFFFFFF, 0x1000000, 0x1000001, 0x1FFFFFF, 0x7FFFFF80, 0x7FFFFFBF,
                                         0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFF00, 0xFFFFFF7F, 0xFFFFFFFE,
                                         0xFFFFFFFF, 0x12345678 };
    for (int imm = 0; imm < 256; imm++) {   /* beyond 28 to 155 and 46 to 173: ember's definition */
        const uint32_t from[] = { spu_csflt(3, 4, imm), spu_cuflt(3, 4, imm) };
        const uint32_t to[] = { spu_cflts(3, 4, imm), spu_cfltu(3, 4, imm) };
        for (unsigned k = 0; k < 2; k++) {
            for (unsigned n = 0; n < sizeof(integers) / 4; n++)
                add_case(from[k], integers[n], 0, 0);
            for (unsigned n = 0; n < 2 * N_EDGE; n++)
                add_case(to[k], edge[n / 2] | n << 31, 0, 0);
            for (unsigned n = 0; n < 40; n++) {
                add_case(from[k], rnd() >> rnd() % 17 ^ rnd() << 16, 0, 0);
                /* a product near 2^31 and 2^32, and near 1 */
                const uint32_t f = rnd() & 0x807FFFFF, unit_at = (uint32_t)(imm - 173 + 127 + 256);
                add_case(to[k], f | (unit_at + 30 + n % 4) % 256 << 23, 0, 0);
                add_case(to[k], f | (unit_at - 1 + n % 4) % 256 << 23, 0, 0);
                add_case(to[k], near(((unit_at + 31) % 256 << 23) - 1, 1) | (n & 1) << 31, 0, 0);
            }
        }
    }
    flush();
}

/* ---- written out ---- */

static void test_written_out(void)
{
    const uint32_t one_ = 0x3F800000;
    const struct { const char *name; uint32_t insn, a, b, c, r, flags; } t[] = {
        { "1 + 1", spu_fa(3, 4, 5), one_, one_, 0, 0x40000000, 0 },
        { "1 - 1 is +0", spu_fs(3, 4, 5), one_, one_, 0, 0, 0 },
        { "-1 + 1 is +0", spu_fa(3, 4, 5), 0xBF800000, one_, 0, 0, 0 },
        { "-0 + -0 is +0", spu_fa(3, 4, 5), 0x80000000, 0x80000000, 0, 0, 0 },
        { "-0 * 1 is +0", spu_fm(3, 4, 5), 0x80000000, one_, 0, 0, 0 },
        { "a fraction without an exponent is 0, but not to IEEE", spu_fa(3, 4, 5), 0x807FFFFF, one_, 0, one_, M_DIFF },
        { "1 + a unit below its last", spu_fa(3, 4, 5), one_, 0x33FFFFFF, 0, one_, 0 },
        { "1 - the least number is cut to below 1", spu_fs(3, 4, 5), one_, 0x00800000, 0, 0x3F7FFFFF, 0 },
        { "-1 + the least number", spu_fa(3, 4, 5), 0xBF800000, 0x00800000, 0, 0xBF7FFFFF, 0 },
        { "2^127 + 2^127 = 2^128", spu_fa(3, 4, 5), 0x7F000000, 0x7F000000, 0, 0x7F800000, M_DIFF },
        { "2^128 is a number", spu_fs(3, 4, 5), 0x7F800000, 0x7F000000, 0, 0x7F000000, M_DIFF },
        { "Smax + Smax", spu_fa(3, 4, 5), 0x7FFFFFFF, 0x7FFFFFFF, 0, 0x7FFFFFFF, M_OVF | M_DIFF },
        { "-Smax - Smax", spu_fs(3, 4, 5), 0xFFFFFFFF, 0x7FFFFFFF, 0, 0xFFFFFFFF, M_OVF | M_DIFF },
        { "Smax + 1 is above Smax before it is cut", spu_fa(3, 4, 5), 0x7FFFFFFF, one_, 0, 0x7FFFFFFF, M_OVF | M_DIFF },
        { "Smax - 1", spu_fs(3, 4, 5), 0x7FFFFFFF, one_, 0, 0x7FFFFFFE, M_DIFF },
        { "Smax + 0 is Smax", spu_fa(3, 4, 5), 0x7FFFFFFF, 0, 0, 0x7FFFFFFF, M_DIFF },
        { "2^128 * 2", spu_fm(3, 4, 5), 0xFF800000, 0x40000000, 0, 0xFFFFFFFF, M_OVF | M_DIFF },
        { "Smin / 2 is +0", spu_fm(3, 4, 5), 0x80800000, 0x3F000000, 0, 0, M_UNF | M_DIFF },
        { "Smin * 1", spu_fm(3, 4, 5), 0x80800000, one_, 0, 0x80800000, 0 },
        { "two least numbers' difference", spu_fs(3, 4, 5), 0x00800001, 0x00800000, 0, 0, M_UNF | M_DIFF },
        { "(1 + 2^-23)^2 is cut", spu_fm(3, 4, 5), 0x3F800001, 0x3F800001, 0, 0x3F800002, 0 },
        { "but whole in a sum", spu_fms(3, 4, 5, 6), 0x3F800001, 0x3F800001, 0x3F800002, 0x28800000, 0 },
        { "1 - x * y", spu_fnms(3, 4, 5, 6), 0x3F800001, one_, one_, 0xB4000000, 0 },
        { "a product beyond the range, less itself", spu_fma(3, 4, 5, 6), 0x7F800000, 0x7F800000, 0, 0x7FFFFFFF,
          M_OVF | M_DIFF },
        { "2^64 * 2^65 - Smax = 2^105", spu_fms(3, 4, 5, 6), 0x5F800000, 0x60000000, 0x7FFFFFFF, 0x74000000, M_DIFF },
        { "a product below the range counts", spu_fnms(3, 4, 5, 6), 0x00800000, 0x00800000, one_, 0x3F7FFFFF, 0 },
        { "0 * Smax + 1", spu_fma(3, 4, 5, 6), 0, 0x7FFFFFFF, one_, one_, M_DIFF },
        { "csflt 1", spu_csflt(3, 4, 155), 1, 0, 0, one_, 0 },
        { "csflt -1 / 2^127", spu_csflt(3, 4, 28), 0xFFFFFFFF, 0, 0, 0, M_UNF | M_DIFF },
        { "csflt -2 / 2^127", spu_csflt(3, 4, 28), 0xFFFFFFFE, 0, 0, 0x80800000, 0 },
        { "csflt -2^31", spu_csflt(3, 4, 155), 0x80000000, 0, 0, 0xCF000000, 0 },
        { "csflt 2^31 - 1 is cut", spu_csflt(3, 4, 155), 0x7FFFFFFF, 0, 0, 0x4EFFFFFF, 0 },
        { "csflt -(2^31 - 1) toward 0", spu_csflt(3, 4, 155), 0x80000001, 0, 0, 0xCEFFFFFF, 0 },
        { "cuflt 2^31 / 2^31", spu_cuflt(3, 4, 124), 0x80000000, 0, 0, one_, 0 },
        { "cuflt 2^32 - 1", spu_cuflt(3, 4, 155), 0xFFFFFFFF, 0, 0, 0x4F7FFFFF, 0 },
        { "cflts -1.99", spu_cflts(3, 4, 173), 0xBFFFFFFF, 0, 0, 0xFFFFFFFF, 0 },
        { "cflts 2^31", spu_cflts(3, 4, 173), 0x4F000000, 0, 0, 0x7FFFFFFF, 0 },
        { "cflts -2^31", spu_cflts(3, 4, 173), 0xCF000000, 0, 0, 0x80000000, 0 },
        { "cflts -2^128", spu_cflts(3, 4, 173), 0xFF800000, 0, 0, 0x80000000, 0 },
        { "cflts 2^128, which is no NaN", spu_cflts(3, 4, 173), 0x7FC00000, 0, 0, 0x7FFFFFFF, 0 },
        { "cflts 1 * 2^30", spu_cflts(3, 4, 143), one_, 0, 0, 0x40000000, 0 },
        { "cfltu -1", spu_cfltu(3, 4, 173), 0xBF800000, 0, 0, 0, 0 },
        { "cfltu 2^32", spu_cfltu(3, 4, 173), 0x4F800000, 0, 0, 0xFFFFFFFF, 0 },
        { "cfltu 2^32 - 2^8", spu_cfltu(3, 4, 173), 0x4F7FFFFF, 0, 0, 0xFFFFFF00, 0 },
        { "0 = -0", spu_fceq(3, 4, 5), 0, 0x80000000, 0, 0xFFFFFFFF, 0 },
        { "0 = any fraction without an exponent", spu_fceq(3, 4, 5), 0x007FFFFF, 0x80000001, 0, 0xFFFFFFFF, 0 },
        { "a NaN's bits equal themselves", spu_fceq(3, 4, 5), 0x7FC00000, 0x7FC00000, 0, 0xFFFFFFFF, 0 },
        { "and are above 2^128", spu_fcgt(3, 4, 5), 0x7FC00000, 0x7F800000, 0, 0xFFFFFFFF, 0 },
        { "-1 > -2", spu_fcgt(3, 4, 5), 0xBF800000, 0xC0000000, 0, 0xFFFFFFFF, 0 },
        { "|-1| > |-2|", spu_fcmgt(3, 4, 5), 0xBF800000, 0xC0000000, 0, 0, 0 },
        { "|-2| > |1|", spu_fcmgt(3, 4, 5), 0xC0000000, one_, 0, 0xFFFFFFFF, 0 },
        { "|-1| = |1|", spu_fcmeq(3, 4, 5), 0xBF800000, one_, 0, 0xFFFFFFFF, 0 },
        { "0 > -0", spu_fcgt(3, 4, 5), 0, 0x80000001, 0, 0, 0 },
        /* fi: base 1.5 (0x1000 / 2^13), step 0x200 / 2^13; Y = 1/2 */
        { "fi", spu_fi(3, 4, 5), 0x00040000, 0x3FC00200, 0, 0x3FBC0000, M_DIFF },
        { "fi, RA's bits before 13 do not count", spu_fi(3, 4, 5), 0xC5F40000, 0xBFC00200, 0, 0xBFBC0000, 0 },
        { "fi below 1", spu_fi(3, 4, 5), one_ | 0x40000, 0x3F800200, 0, 0x3F780000, 0 },
        { "fi, too small", spu_fi(3, 4, 5), one_, 0, 0, 0, M_UNF | M_DIFF },
    };
    for (unsigned k = 0; k < sizeof(t) / sizeof(t[0]); k++) {
        set_r(4, all(t[k].a));
        set_r(5, all(t[k].b));
        set_r(6, all(t[k].c));
        set_r(FPSCR, all(0));
        run(&t[k].insn, 1);
        for (unsigned s = 0; s < 4; s++)
            CHECK(get_r(3).w[s] == t[k].r && get_r(FPSCR).w[s] == t[k].flags, "%s: %08x, flags %x; want %08x, %x",
                  t[k].name, get_r(3).w[s], get_r(FPSCR).w[s], t[k].r, t[k].flags);
    }
}

/* ---- the estimates ---- */

static void read_tables(void)
{
    uint64_t h = 0xCBF29CE484222325;
    const uint32_t code[] = { spu_frest(3, 4), spu_frsqest(5, 4) };
    for (uint32_t k = 0; k < 32; k++) {
        set_r(4, (four){ { 0x3F800000 | k << 18, 0x40000000 | k << 18, 0x3F83FFFF | k << 18, 0x4003FFFF | k << 18 } });
        run(code, 2);
        const four r = get_r(3), s = get_r(5);
        CHECK(((r.w[0] ^ r.w[2]) & 0x7FFFFF) == 0 && s.w[0] == s.w[2] && s.w[1] == s.w[3], "one entry for 1/32");
        table.reciprocal[k] = r.w[0] & 0x7FFFFF;
        table.root[0][k] = s.w[1] & 0x7FFFFF;   /* exponent 1 */
        table.root[1][k] = s.w[0] & 0x7FFFFF;   /* exponent 0 */
        const uint32_t e[3] = { table.reciprocal[k], table.root[0][k], table.root[1][k] };
        for (unsigned n = 0; n < 12; n++)
            h = (h ^ (e[n / 4] >> 8 * (n % 4) & 0xFF)) * 0x100000001B3;
    }
    CHECK(h == UINT64_C(0xFDF39C311727F428), "the estimates' tables: digest %016llx", (unsigned long long)h);
}

/* Of the four elements in register 4, by the sequences on the pages: r20 the reciprocal, r30
 * that of the root of the magnitude, r31 this with the correction for zeros. */
static const uint32_t half = 0x3F000000, unit = 0x3F800000;
static void sequences(four x)
{
    const uint32_t code[] = {
        spu_frest(10, 4), spu_fi(11, 4, 10), spu_fnms(12, 4, 11, 42), spu_fma(20, 12, 11, 11),
        spu_frsqest(10, 4), spu_and(13, 4, 40), spu_fi(11, 13, 10), spu_fm(12, 13, 11), spu_fm(14, 11, 41),
        spu_fnms(12, 12, 11, 42), spu_fma(30, 12, 14, 11),
        spu_fcmeq(15, 4, 43), spu_and(15, 15, 40), spu_or(31, 15, 30),
    };
    set_r(4, x);
    set_r(40, all(0x7FFFFFFF));
    set_r(41, all(half));
    set_r(42, all(unit));
    set_r(43, all(0));
    run(code, sizeof(code) / 4);
}

/* Normal operands: with Y the number next to the result from below, |x| * Y < 1 and
 * |x| * INC(Y) >= 1 for the reciprocal, whose result is Y or INC(y2) = Y; for the root
 * |x| * Y^2 < 1, and the result is Y, one unit above or one below. In integers: a magnitude is
 * sig * 2^(exp - 150). */
static bool below_reciprocal(uint32_t x, uint32_t y)       /* x * y < 1 */
{
    const uint64_t p = m_sig(x) * m_sig(y);                /* times 2^(both exponents - 300) */
    const int e = 300 - (int)m_exp(x) - (int)m_exp(y);
    return e >= 64 || (e >= 0 && p < UINT64_C(1) << e);
}

static bool below_root(uint32_t x, uint32_t y)             /* x * y^2 < 1 */
{
    const uint64_t s = m_sig(y) * m_sig(y);
    /* the product's bits from 24 up; those below cannot lift it over a power of two */
    const uint64_t p1 = (s >> 24) * m_sig(x) + ((s & 0xFFFFFF) * m_sig(x) >> 24);
    const int e = 450 - (int)m_exp(x) - 2 * (int)m_exp(y) - 24;
    return e >= 64 || (e >= 0 && p1 < UINT64_C(1) << e);
}

static void judge(uint32_t x)
{
    static four in;
    static unsigned n;
    in.w[n++] = x;
    if (n < 4)
        return;
    n = 0;
    sequences(in);
    const four rec = get_r(20), root = get_r(30);
    for (unsigned k = 0; k < 4; k++) {
        const uint32_t v = in.w[k] & 0x7FFFFFFF, r = rec.w[k], s = root.w[k];
        if (v >= 0x7E800000) {
            CHECK(r == 0, "1 / %08x is 0: %08x", in.w[k], r);
        } else {
            const uint32_t y = r & 0x7FFFFFFF;
            const bool exact = below_reciprocal(v, y) && !below_reciprocal(v, y + 1);
            const bool less = below_reciprocal(v, y + 1) && !below_reciprocal(v, y + 2);
            CHECK((exact || less) && (r ^ in.w[k]) >> 31 == 0, "1 / %08x: %08x", in.w[k], r);
        }
        CHECK(below_root(v, s - 1) && !below_root(v, s + 2), "1 / sqrt %08x: %08x", in.w[k], s);
    }
}

static void test_estimates(bool every)
{
    const uint32_t step = every ? 1 : 61;
    for (uint32_t f = 0; f < 0x800000; f += step)
        for (uint32_t e = 0; e < 2; e++)
            judge((0x3F800000 + (e << 23)) | f | (f & 1) << 31);
    for (uint32_t e = 1; e < 256; e++)              /* every exponent, at the tables' steps */
        for (uint32_t k = 0; k < 32; k++)
            for (int d = -2; d <= 2; d += k % 8 ? 2 : 1)
                judge(e << 23 | (((k << 18) + (uint32_t)d) & 0x7FFFFF) | (k & 1) << 31);
    /* zeros: the reciprocal ends at the greatest number; the root, too, for a fraction up to
     * 0x0FF53C, and from 0x7FC00000 on for the others, until it is corrected */
    for (uint32_t f = 0; f < 0x800000; f += f < 0x0FF000 || f > 0x100000 ? 4 * step + 4 : 4) {
        const four x = { { f, f + 1, (f + 2) | 0x80000000, f + 3 } };
        sequences(x);
        for (unsigned k = 0; k < 4; k++) {
            const uint32_t s = get_r(30).w[k];
            CHECK(get_r(20).w[k] == 0x7FFFFFFF, "1 / 0 (%08x): %08x", x.w[k], get_r(20).w[k]);
            CHECK((s == 0x7FFFFFFF) == ((x.w[k] & 0x7FFFFF) <= 0x0FF53C) && s >= 0x7FC00000 && s <= 0x7FFFFFFF,
                  "1 / sqrt 0 (%08x): %08x", x.w[k], s);
            CHECK(get_r(31).w[k] == 0x7FFFFFFF, "corrected: %08x", get_r(31).w[k]);
        }
    }
    /* the instructions alone, against the model: the exponents, the signs, no flag but DBZ */
    for (uint32_t e = 0; e < 512; e++)
        for (uint32_t f = 0; f < 0x800000; f += 0x3FFFF) {
            add_case(spu_frest(3, 4), e << 23 | f, 0, 0);
        }
    for (uint32_t e = 0; e < 512; e++)
        for (uint32_t f = 0; f < 0x800000; f += 0x3FFFF)
            add_case(spu_frsqest(3, 4), e << 23 | f, 0, 0);
    flush();
}

/* ---- the FPSCR ---- */

static void test_fpscr(void)
{
    const uint32_t write = spu_fscrwr(7, 4), read = spu_fscrrd(3);
    set_r(7, all(0x77777777));
    set_r(4, all(0xFFFFFFFF));
    run(&write, 1);
    run(&read, 1);
    const four bits = { { 0x00000F07, 0x00003F07, 0x00003F07, 0x00000F07 } };   /* ISA 9.3 */
    const four got = get_r(3), false_target = get_r(7), kept = all(0x77777777);
    CHECK(!memcmp(&got, &bits, 16), "the bits there are: %08x %08x %08x %08x", got.w[0], got.w[1], got.w[2], got.w[3]);
    CHECK(!memcmp(&false_target, &kept, 16), "fscrwr's RT is not written");
    /* they stay through operations that raise nothing, and are added to */
    set_r(4, all(0));
    run(&write, 1);
    const uint32_t code[] = {
        spu_fa(8, 10, 10), spu_fscrrd(20),      /* overflow in slice 0, a zero operand's fraction in 2 */
        spu_fm(8, 11, 11), spu_fscrrd(21),      /* underflow in slice 3 */
        spu_frest(8, 12), spu_fscrrd(22),       /* zeros in slices 1 and 2 */
        spu_frsqest(8, 13), spu_fscrrd(23),     /* and in 0 and 3 */
        spu_fceq(8, 10, 10), spu_cflts(8, 10, 0), spu_fa(8, 14, 14), spu_fscrrd(24),
    };
    set_r(10, (four){ { 0x7FFFFFFF, unit, 1, unit } });
    set_r(11, (four){ { unit, unit, unit, 0x00800000 } });
    set_r(12, (four){ { unit, 0, 0x80000001, 0x7FFFFFFF } });
    set_r(13, (four){ { 0x007FFFFF, unit, unit, 0 } });
    set_r(14, all(unit));
    run(code, sizeof(code) / 4);
    const four want[] = { { { 5, 0, 1, 0 } }, { { 5, 0, 1, 3 } }, { { 5, 0, 1, 0x603 } }, { { 5, 0, 1, 0xF03 } },
                          { { 5, 0, 1, 0xF03 } } };
    for (unsigned k = 0; k < 5; k++) {
        const four f = get_r(20 + k);
        CHECK(!memcmp(&f, &want[k], 16), "FPSCR %u: %08x %08x %08x %08x", k, f.w[0], f.w[1], f.w[2], f.w[3]);
    }
}

/* RT the same register as each source. */
static void test_overlap(void)
{
    const four a = { { 0x3FC00000, 0x40490FDB, 0xC1200000, 0x7F800000 } }, b = { { 0x40000000, unit, half, unit } };
    const four c = { { half, 0xBF800000, unit, 0x00800000 } };
    for (int rt = 4; rt < 7; rt++) {
        const uint32_t w[] = { spu_fma(rt, 4, 5, 6), spu_fma(3, 4, 5, 6) };
        set_r(4, a);
        set_r(5, b);
        set_r(6, c);
        run(&w[1], 1);
        run(&w[0], 1);
        const four x = get_r(3), y = get_r((unsigned)rt);
        CHECK(!memcmp(&x, &y, 16), "fma into its register %d", rt);
    }
}

/* ---- double precision ---- */

typedef struct two { uint64_t d[2]; } two;     /* slice 0 first */

static four four_of(two v)
{
    return (four){ { (uint32_t)(v.d[0] >> 32), (uint32_t)v.d[0], (uint32_t)(v.d[1] >> 32), (uint32_t)v.d[1] } };
}
static two two_of(four v)
{
    return (two){ { (uint64_t)v.w[0] << 32 | v.w[1], (uint64_t)v.w[2] << 32 | v.w[3] } };
}
static two both(uint64_t v) { return (two){ { v, v } }; }

static uint64_t rnd64(void) { return (uint64_t)rnd() << 40 ^ (uint64_t)rnd() << 20 ^ rnd(); }

/* RT, RA, RB are registers 3 to 5; RT's value t is the fused ones' third operand. */
static void pair(uint32_t w, unsigned mode0, unsigned mode1, two a, two b, two t)
{
    const spu_insn i = spu_decode(w);
    uint32_t fpscr[4] = { mode0 << 10 | mode1 << 8, 0, 0, 0 };
    four rt = four_of(t);
    const four x = four_of(a), y = four_of(b);
    set_r(3, rt);
    set_r(4, x);
    set_r(5, y);
    set_r(FPSCR, (four){ { fpscr[0], 0, 0, 0 } });
    run(&w, 1);
    CHECK(m_float(&table, i, x.w, y.w, x.w, rt.w, fpscr), "the model has %s", spu_op_name(i.op));
    const two got = two_of(get_r(3)), want = two_of(rt);
    const four f = get_r(FPSCR);
    for (unsigned k = 0; k < 2; k++)
        CHECK(got.d[k] == want.d[k] && f.w[1 + k] == fpscr[1 + k] && f.w[3 * k] == fpscr[3 * k],
              "%s mode %u slice %u of %016llx %016llx %016llx: %016llx, FPSCR %08x; want %016llx, %08x",
              spu_op_name(i.op), k ? mode1 : mode0, k, (unsigned long long)a.d[k], (unsigned long long)b.d[k],
              (unsigned long long)t.d[k], (unsigned long long)got.d[k], f.w[1 + k], (unsigned long long)want.d[k],
              fpscr[1 + k]);
}

static struct { uint32_t w; two a, b, t; unsigned mode, n; } couple;

static void add_double(uint32_t w, uint64_t a, uint64_t b, uint64_t t)
{
    if (couple.w != w)
        couple.n = 0;                          /* at most one case is left out, of an edge's many */
    couple.w = w;
    couple.a.d[couple.n] = a;
    couple.b.d[couple.n] = b;
    couple.t.d[couple.n] = t;
    if (++couple.n == 2) {
        couple.n = 0;
        couple.mode = (couple.mode + 1) % 16;
        pair(w, couple.mode / 4, couple.mode % 4, couple.a, couple.b, couple.t);
    }
}

#define F64_ONE UINT64_C(0x3FF0000000000000)
#define F64_INF UINT64_C(0x7FF0000000000000)
#define F64_NAN UINT64_C(0x7FF8000000000000)
#define F64_MAX UINT64_C(0x7FEFFFFFFFFFFFFF)
#define F64_MIN UINT64_C(0x0010000000000000)
#define SIGN64  UINT64_C(0x8000000000000000)

static const uint64_t edge64[] = {
    0, 1, F64_MIN - 1, F64_MIN, F64_MIN + 1, 2 * F64_MIN - 1, 2 * F64_MIN,
    UINT64_C(0x0360000000000000), UINT64_C(0x1FF0000000000000), UINT64_C(0x1FF8000000000001),
    UINT64_C(0x3CA0000000000000), UINT64_C(0x3CA0000000000001), UINT64_C(0x3CB0000000000000), UINT64_C(0x3FE0000000000000),
    F64_ONE - 1, F64_ONE, F64_ONE + 1, 2 * F64_ONE - SIGN64 / 2 - 1, UINT64_C(0x4000000000000000),
    UINT64_C(0x4330000000000001), UINT64_C(0x5FF0000000000000), UINT64_C(0x7FE0000000000000), F64_MAX,
    F64_INF, F64_INF + 1, F64_NAN - 1, F64_NAN, F64_NAN + 5, UINT64_MAX >> 1,
};
#define N_EDGE64 (sizeof(edge64) / 8)

static uint64_t near64(uint64_t v, unsigned bits) { return v ^ (rnd64() & ((UINT64_C(1) << bits) - 1)); }
static uint64_t with_exponent(uint64_t v, uint32_t e) { return (v & ~F64_INF) | (uint64_t)(e & 0x7FF) << 52; }

static void test_double_arithmetic(void)
{
    const uint32_t ops[] = { spu_dfa(3, 4, 5), spu_dfs(3, 4, 5), spu_dfm(3, 4, 5), spu_dfceq(3, 4, 5),
                             spu_dfcgt(3, 4, 5), spu_dfcmeq(3, 4, 5), spu_dfcmgt(3, 4, 5) };
    const uint32_t fused[] = { spu_dfma(3, 4, 5), spu_dfms(3, 4, 5), spu_dfnma(3, 4, 5), spu_dfnms(3, 4, 5) };
    for (unsigned k = 0; k < sizeof(ops) / 4; k++) {
        for (unsigned x = 0; x < 2 * N_EDGE64; x++)
            for (unsigned y = 0; y < 2 * N_EDGE64; y++)
                for (unsigned mode = 0; mode < (k < 3 ? 4 : 1); mode++)
                    pair(ops[k], mode, 3 - mode, both(edge64[x / 2] | (uint64_t)x << 63),
                         both(edge64[y / 2] | (uint64_t)y << 63), both(0));
        for (unsigned n = 0; n < 4000; n++) {
            const uint64_t a = rnd64();
            const uint32_t e = (uint32_t)(a >> 52) & 0x7FF;
            add_double(ops[k], a, rnd64(), 0);
            add_double(ops[k], a, near64(a, 4) ^ (uint64_t)n << 63, 0);
            add_double(ops[k], a, with_exponent(rnd64(), e + rnd() % 120 - 60), 0);
            /* a few bits only: halfway cases */
            add_double(ops[k], a & ~UINT64_C(0xFFFFFFF), with_exponent(rnd64() << 50 | (rnd64() & SIGN64), e + rnd() % 110 - 55), 0);
            /* the top and the bottom of the range, of a product where it is one */
            const uint32_t top = k == 2 ? 3068 - e : 2044, bottom = k == 2 ? 1023 - e : 0;
            add_double(ops[k], a, with_exponent(rnd64(), top + n % 4), 0);
            add_double(ops[k], with_exponent(a, k == 2 ? e : 1 + n % 60), with_exponent(rnd64(), bottom + 1 - n % 56 * (k == 2)), 0);
        }
    }
    for (unsigned k = 0; k < sizeof(fused) / 4; k++) {
        for (unsigned x = 0; x < N_EDGE64; x++)
            for (unsigned y = 0; y < N_EDGE64; y++)
                for (unsigned z = 0; z < 2 * N_EDGE64; z++)
                    add_double(fused[k], edge64[x] | (uint64_t)(y & 1) << 63, edge64[y], edge64[z / 2] | (uint64_t)z << 63);
        for (unsigned n = 0; n < 6000; n++) {
            const uint64_t a = with_exponent(rnd64(), 700 + rnd() % 600), b = with_exponent(rnd64(), 700 + rnd() % 600);
            uint32_t ignored = 0;
            uint64_t p;
            m_slice64(spu_decode(spu_dfm(3, 4, 5)), 0, a, b, 0, &p, &ignored);
            add_double(fused[k], rnd64(), rnd64(), rnd64());
            add_double(fused[k], a, b, near64(p, n % 8) ^ (uint64_t)n << 63);        /* cancels */
            add_double(fused[k], a, b, with_exponent(rnd64(), (uint32_t)(p >> 52) + rnd() % 220 - 110));
            /* results at the bottom and the top, a third operand there or near */
            const uint32_t e = 1 + rnd() % 1000;
            add_double(fused[k], with_exponent(a, e), with_exponent(b, 1023 + rnd() % 60 - 50 - e), with_exponent(rnd64(), rnd() % 4));
            add_double(fused[k], with_exponent(a, 1100 + e % 900), with_exponent(b, 3069 - 1100 - e % 900 + n % 3 - 1),
                       with_exponent(rnd64(), 2046 - rnd() % 60));
        }
    }
}

static void test_double_conversions(void)
{
    const uint32_t down = spu_frds(3, 4), up = spu_fesd(3, 4);
    for (unsigned mode = 0; mode < 4; mode++) {
        for (unsigned x = 0; x < 2 * N_EDGE64; x++)
            pair(down, mode, 3 - mode, both(edge64[x / 2] | (uint64_t)x << 63), both(0), both(UINT64_MAX));
        for (unsigned x = 0; x < 2 * N_EDGE; x++)   /* the right word is not looked at */
            pair(up, mode, 3 - mode, both((uint64_t)(edge[x / 2] | x << 31) << 32 | rnd()), both(0), both(UINT64_MAX));
    }
    for (uint32_t e = 1023 - 160; e < 1023 + 135; e++)   /* below its least denormal to above its greatest */
        for (unsigned n = 0; n < 24; n++) {
            /* near a number of few bits, and near one halfway between two of them */
            const uint64_t f = with_exponent(rnd64() >> 28 << (28 + n % 24), e) | (uint64_t)rnd() << 63;
            add_double(down, f, 0, 0);
            add_double(down, f + 1, 0, 0);
            add_double(down, f - 1, 0, 0);
            add_double(down, rnd64() % F64_MIN | f, 0, 0);
        }
    for (unsigned n = 0; n < 4000; n++) {
        add_double(up, (uint64_t)rnd() << 32 | rnd(), 0, 0);
        add_double(down, rnd64(), 0, 0);
    }
}

static void test_special_values(void)
{
    for (unsigned x = 0; x < 2 * N_EDGE64; x++)
        for (int kinds = 0; kinds < 128; kinds++)
            pair(spu_dftsv(3, 4, kinds), 0, 0, both(edge64[x / 2] | (uint64_t)x << 63), both(0), both(1));
}

static void test_double_written_out(void)
{
    const uint64_t two_ = UINT64_C(0x4000000000000000), tiny = UINT64_C(0x3CA0000000000000);   /* 2^-53 */
    const uint32_t A = spu_dfa(3, 4, 5), S = spu_dfs(3, 4, 5), M = spu_dfm(3, 4, 5);
    enum { DEN = 1, NOT = 2, INV = 4, INX = 8, UNF = 16, OVF = 32 };
    const struct { const char *name; uint32_t insn; unsigned mode; uint64_t a, b, t, r; uint32_t flags; } v[] = {
        { "1 + 1", A, 0, F64_ONE, F64_ONE, 0, two_, 0 },
        { "1 - 1", S, 0, F64_ONE, F64_ONE, 0, 0, 0 },
        { "1 - 1 toward -inf", S, 3, F64_ONE, F64_ONE, 0, SIGN64, 0 },
        { "-0 + -0", A, 0, SIGN64, SIGN64, 0, SIGN64, 0 },
        { "1 + 2^-53, a tie to even", A, 0, F64_ONE, tiny, 0, F64_ONE, INX },
        { "1 + 2^-53 toward 0", A, 1, F64_ONE, tiny, 0, F64_ONE, INX },
        { "1 + 2^-53 toward +inf", A, 2, F64_ONE, tiny, 0, F64_ONE + 1, INX },
        { "-1 - 2^-53 toward -inf", S, 3, F64_ONE | SIGN64, tiny, 0, (F64_ONE + 1) | SIGN64, INX },
        { "a tie up to even", A, 0, F64_ONE + 1, tiny, 0, F64_ONE + 2, INX },
        { "Dmax + Dmax", A, 0, F64_MAX, F64_MAX, 0, F64_INF, OVF | INX },
        { "Dmax + Dmax toward 0", A, 1, F64_MAX, F64_MAX, 0, F64_MAX, OVF | INX },
        { "-Dmax - Dmax toward +inf", S, 2, F64_MAX | SIGN64, F64_MAX, 0, F64_MAX | SIGN64, OVF | INX },
        { "inf - inf", S, 0, F64_INF, F64_INF, 0, F64_NAN, INV },
        { "inf + 1", A, 0, F64_INF, F64_ONE, 0, F64_INF, 0 },
        { "inf * 0", M, 0, F64_INF, SIGN64, 0, F64_NAN, INV },
        { "inf * a denormal, a zero", M, 0, F64_INF, 1, 0, F64_NAN, INV | DEN },
        { "a quiet NaN is not handed on", A, 0, F64_NAN + 5, F64_ONE, 0, F64_NAN, NOT },
        { "nor its sign", M, 0, F64_ONE, UINT64_MAX, 0, F64_NAN, NOT },
        { "a signaling one", M, 0, F64_ONE, F64_INF + 1, 0, F64_NAN, INV | NOT },
        { "a denormal operand is a zero", A, 0, F64_MIN - 1, F64_ONE, 0, F64_ONE, DEN },
        { "with its sign", A, 0, SIGN64 | 1, SIGN64, 0, SIGN64, DEN },
        { "two denormals", A, 0, 1, 1, 0, 0, DEN },
        { "a denormal and a NaN", A, 0, 1, F64_NAN, 0, F64_NAN, NOT | DEN },
        { "a denormal difference is delivered, exact", S, 0, F64_MIN + 1, F64_MIN, 0, 1, 0 },
        { "Dmin's half", M, 0, F64_MIN, UINT64_C(0x3FE0000000000000), 0, F64_MIN / 2, 0 },
        { "a denormal product, rounded", M, 0, F64_MIN + 1, UINT64_C(0x3FE0000000000000), 0, F64_MIN / 2, UNF | INX },
        { "tiny before it is rounded, not after", M, 2, F64_ONE - 1, F64_MIN, 0, F64_MIN, UNF | INX },
        { "far too small", M, 0, F64_MIN, F64_MIN, 0, 0, UNF | INX },
        { "far too small, toward -inf", M, 3, F64_MIN | SIGN64, F64_MIN, 0, SIGN64 | 1, UNF | INX },
        { "dfma: (1 + u)^2 - (1 + 2u)", spu_dfma(3, 4, 5), 0, F64_ONE + 1, F64_ONE + 1, (F64_ONE + 2) | SIGN64,
          UINT64_C(0x3970000000000000), 0 },
        { "dfms: 2 * 1 - 1", spu_dfms(3, 4, 5), 0, two_, F64_ONE, F64_ONE, F64_ONE, 0 },
        { "dfnms: -(2 * 1 - 1)", spu_dfnms(3, 4, 5), 0, two_, F64_ONE, F64_ONE, F64_ONE | SIGN64, 0 },
        { "dfnma: -(1 * 1 + 1)", spu_dfnma(3, 4, 5), 0, F64_ONE, F64_ONE, F64_ONE, two_ | SIGN64, 0 },
        { "dfnms: a zero is negated", spu_dfnms(3, 4, 5), 0, F64_ONE, F64_ONE, F64_ONE, SIGN64, 0 },
        { "dfnma rounds first, toward +inf", spu_dfnma(3, 4, 5), 2, F64_ONE, tiny, F64_ONE, (F64_ONE + 1) | SIGN64, INX },
        { "dfnma: a NaN is not", spu_dfnma(3, 4, 5), 0, F64_ONE, F64_NAN, F64_ONE, F64_NAN, NOT },
        { "dfma: inf * 0 + NaN", spu_dfma(3, 4, 5), 0, F64_INF, 0, F64_NAN, F64_NAN, INV | NOT },
        { "dfma: Dmax * 2 - Dmax", spu_dfma(3, 4, 5), 0, F64_MAX, two_, F64_MAX | SIGN64, F64_MAX, 0 },
        { "frds 1", spu_frds(3, 4), 0, F64_ONE, 0, 9, UINT64_C(0x3F80000000000000), 0 },
        { "frds rounds", spu_frds(3, 4), 0, F64_ONE + 1, 0, 9, UINT64_C(0x3F80000000000000), INX },
        { "frds, too large", spu_frds(3, 4), 0, F64_MAX, 0, 9, UINT64_C(0x7F80000000000000), OVF | INX },
        { "frds, too large, toward 0", spu_frds(3, 4), 1, F64_MAX, 0, 9, UINT64_C(0x7F7FFFFF00000000), OVF | INX },
        { "frds 2^-149, a denormal", spu_frds(3, 4), 0, UINT64_C(0x36A0000000000000), 0, 9, UINT64_C(0x0000000100000000), 0 },
        { "frds of a denormal", spu_frds(3, 4), 2, SIGN64 | 1, 0, 9, SIGN64, DEN },
        { "frds of a NaN", spu_frds(3, 4), 0, UINT64_MAX, 0, 9, UINT64_C(0x7FC0000000000000), NOT },
        { "fesd 1", spu_fesd(3, 4), 0, UINT64_C(0x3F8000007FFFFFFF), 0, 9, F64_ONE, 0 },
        { "fesd of 2^128's bits: an infinity here", spu_fesd(3, 4), 0, UINT64_C(0xFF80000000000000), 0, 9, F64_INF | SIGN64, 0 },
        { "fesd of a denormal", spu_fesd(3, 4), 0, UINT64_C(0x807FFFFF00000000), 0, 9, SIGN64, DEN },
        { "fesd of a signaling NaN", spu_fesd(3, 4), 0, UINT64_C(0x7F80000100000000), 0, 9, F64_NAN, INV | NOT },
        { "dfceq 0, -0", spu_dfceq(3, 4, 5), 0, 0, SIGN64, 9, UINT64_MAX, 0 },
        { "dfceq of a NaN", spu_dfceq(3, 4, 5), 0, F64_NAN, F64_NAN, 9, 0, INV },
        { "dfceq of two denormals", spu_dfceq(3, 4, 5), 0, 1, 2, 9, 0, 0 },
        { "dfcgt -1, -2", spu_dfcgt(3, 4, 5), 0, F64_ONE | SIGN64, two_ | SIGN64, 9, UINT64_MAX, 0 },
        { "dfcmgt -1, -2", spu_dfcmgt(3, 4, 5), 0, F64_ONE | SIGN64, two_ | SIGN64, 9, 0, 0 },
        { "dfcmeq -1, 1", spu_dfcmeq(3, 4, 5), 0, F64_ONE | SIGN64, F64_ONE, 9, UINT64_MAX, 0 },
        { "dfcgt inf, Dmax", spu_dfcgt(3, 4, 5), 0, F64_INF, F64_MAX, 9, UINT64_MAX, 0 },
        { "dftsv: a NaN", spu_dftsv(3, 4, 0x40), 0, UINT64_MAX, 0, 9, UINT64_MAX, 0 },
        { "dftsv: -inf is not +inf", spu_dftsv(3, 4, 0x20), 0, F64_INF | SIGN64, 0, 9, 0, 0 },
        { "dftsv: -0", spu_dftsv(3, 4, 0x04), 0, SIGN64, 0, 9, UINT64_MAX, 0 },
        { "dftsv: a negative denormal", spu_dftsv(3, 4, 0x01), 0, SIGN64 | 1, 0, 9, UINT64_MAX, 0 },
        { "dftsv: Dmin is none", spu_dftsv(3, 4, 0x7F), 0, F64_MIN, 0, 9, 0, 0 },
    };
    for (unsigned k = 0; k < sizeof(v) / sizeof(v[0]); k++)
        for (unsigned s = 0; s < 2; s++) {   /* in one slice; the other adds zeros, in another mode */
            two a = both(0), b = both(0), t = both(0);
            a.d[s] = v[k].a;
            b.d[s] = v[k].b;
            t.d[s] = v[k].t;
            const unsigned other = (v[k].mode + 1) % 4;
            set_r(3, four_of(t));
            set_r(4, four_of(a));
            set_r(5, four_of(b));
            set_r(FPSCR, (four){ { (s ? other : v[k].mode) << 10 | (s ? v[k].mode : other) << 8, 0, 0, 0 } });
            run(&v[k].insn, 1);
            const uint64_t r = two_of(get_r(3)).d[s];
            const four f = get_r(FPSCR);
            CHECK(r == v[k].r && f.w[1 + s] == v[k].flags << 8 && f.w[2 - s] == 0 && f.w[3] == 0,
                  "%s, slice %u: %016llx, flags %08x %08x; want %016llx, %x", v[k].name, s, (unsigned long long)r,
                  f.w[1], f.w[2], (unsigned long long)v[k].r, v[k].flags << 8);
        }
    /* the flags stay, beside single precision's, and a write of the register clears them */
    const uint32_t code[] = {
        spu_fscrwr(0, 10), spu_dfa(8, 11, 11), spu_fa(8, 12, 12), spu_dfa(8, 13, 13), spu_fscrrd(20),
        spu_fscrwr(0, 14), spu_fscrrd(21),
    };
    set_r(10, (four){ { 0x00000600, 0, 0, 0 } });            /* RN0 01, RN1 10 */
    set_r(11, four_of((two){ { F64_MAX, F64_NAN } }));
    set_r(12, all(0x7FFFFFFF));
    set_r(13, four_of(both(F64_ONE)));
    set_r(14, all(0));
    run(code, sizeof(code) / 4);
    const four want = { { 0x00000605, 0x00002805, 0x00000205, 0x00000005 } }, none = all(0), got = get_r(20), after = get_r(21);
    CHECK(!memcmp(&got, &want, 16), "FPSCR: %08x %08x %08x %08x", got.w[0], got.w[1], got.w[2], got.w[3]);
    CHECK(!memcmp(&after, &none, 16), "cleared");
}

/* The compares and dftsv are the model's to have. */
static void test_without_option(bool jit)
{
    uam_machine *o = tm_new(&uam_isa_spu);
    CHECK(uam_bus_map_ram(uam_machine_bus(o), "ls", 0, 0x40000) == UAM_OK, "map");
    static const uam_spu_config bad = { .name = "bad", .ls_size = 0x40000, .options = 2 };
    CHECK(uam_spu_configure(uam_machine_hart(o, 0), &bad) == UAM_ERR_INVALID, "an option there is not");
    if (jit)
        CHECK(uam_machine_set_jit(o, true), "JIT");
    tm_seal_at(o, 0);
    const uint32_t w[] = { spu_dfceq(3, 4, 5), spu_dfcgt(3, 4, 5), spu_dfcmeq(3, 4, 5), spu_dfcmgt(3, 4, 5),
                           spu_dftsv(3, 4, 1) };
    for (unsigned k = 0; k < 5; k++) {
        const uint8_t b[4] = { (uint8_t)(w[k] >> 24), (uint8_t)(w[k] >> 16), (uint8_t)(w[k] >> 8), (uint8_t)w[k] };
        CHECK(uam_bus_load_bytes(uam_machine_bus(o), 0x100 * k, b, 4) == UAM_OK, "load");
        uam_hart_set_pc(uam_machine_hart(o, 0), 0x100 * k);
        CHECK(uam_machine_run(o, 10) == UAM_STOP_DEADLOCK, "run");
        CHECK(uam_spu_status(uam_machine_hart(o, 0)) == UAM_SPU_STATUS_INVALID, "%s without the option",
              spu_op_name(spu_decode(w[k]).op));
        CHECK(uam_spu_run(uam_machine_hart(o, 0), 0) == UAM_OK, "on");
    }
    tm_free(o);
}

int main(int argc, char **argv)
{
    const bool every = argc > 1 && !strcmp(argv[1], "--all");
    for (unsigned b = 0; b < 2; b++) {
        m = tm_new(&uam_isa_spu);
        if (!m)
            return 1;
        if (b)
            CHECK(uam_machine_set_jit(m, true), "JIT");
        CHECK(uam_bus_map_ram(uam_machine_bus(m), "ls", 0, 0x40000) == UAM_OK, "map the local store");
        static const uam_spu_config cfg = { .name = "fp", .ls_size = 0x40000, .options = UAM_SPU_OPT_DFCMP };
        CHECK(uam_spu_configure(uam_machine_hart(m, 0), &cfg) == UAM_OK, "configure");
        tm_seal_at(m, 0);
        read_tables();
        test_written_out();
        test_arithmetic();
        test_conversions();
        test_estimates(every);
        test_fpscr();
        test_overlap();
        test_double_written_out();
        test_double_arithmetic();
        test_double_conversions();
        test_special_values();
        test_without_option(b);
        tm_free(m);
        printf("test_spu_fp: %s done, %lu checks, %lu failed\n", b ? "jit" : "interpreter", n_checks, n_failed);
    }
    return n_failed != 0;
}
