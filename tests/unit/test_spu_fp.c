/*
 * test_spu_fp.c - The SPU's single-precision instructions (isa/spu/spu_fp.c on the core's
 * src/fp/fp_xr.c) on the interpreter and the JIT, with what they leave in the FPSCR.
 *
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
        tm_seal_at(m, 0);
        read_tables();
        test_written_out();
        test_arithmetic();
        test_conversions();
        test_estimates(every);
        test_fpscr();
        test_overlap();
        tm_free(m);
        printf("test_spu_fp: %s done, %lu checks, %lu failed\n", b ? "jit" : "interpreter", n_checks, n_failed);
    }
    return n_failed != 0;
}
