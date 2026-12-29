/*
 * test_spu_decode.c - The SPU's instruction table and decoder (isa/spu/spu_opc.h,
 * spu_decode.c) and the tests' assembler (spu_asm.h).
 *
 *   - every instruction's word as the ISA's encoding diagrams give it, transcribed apart
 *     from the table (spu_opcodes_manual.inc): the decoder and the assembler agree with it
 *   - all 2^11 patterns of an opcode's bits: at most one row of the table begins the word,
 *     the decoder finds that one and nothing where there is none
 *   - every row assembled and decoded again, each field at its ends and with each bit alone,
 *     the reserved bits set or not
 */
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "spu_asm.h"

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

static bool same(spu_insn a, spu_insn b)
{
    return a.op == b.op && a.rt == b.rt && a.ra == b.ra && a.rb == b.rb && a.rc == b.rc
        && a.feature == b.feature && a.imm == b.imm && a.ro == b.ro;
}

static void check_insn(uint32_t w, spu_insn want)
{
    const spu_insn got = spu_decode(w);
    CHECK(same(got, want),
          "%08x: %s rt %u ra %u rb %u rc %u feature %u imm %d ro %d, want %s rt %u ra %u rb %u rc %u feature %u imm %d ro %d",
          w, spu_op_name(got.op), got.rt, got.ra, got.rb, got.rc, got.feature, got.imm, got.ro,
          spu_op_name(want.op), want.rt, want.ra, want.rb, want.rc, want.feature, want.imm, want.ro);
}

/* An instruction's operands, of which each format uses its own. */
typedef struct operands {
    int rt, ra, rb, rc;
    int i7, i8, i10, i16, i18, type, ro;
    unsigned f;
} operands;

/* The word of each instruction and what decoding it has to give, by format. */
#define ASM_RR(n)    w = spu_##n(o->rt, o->ra, o->rb); d = (spu_insn){ .rt = RT, .ra = RA, .rb = RB }
#define ASM_RR2(n)   w = spu_##n(o->rt, o->ra); d = (spu_insn){ .rt = RT, .ra = RA }
#define ASM_RT(n)    w = spu_##n(o->rt); d = (spu_insn){ .rt = RT }
#define ASM_NONE(n)  w = spu_##n(); d = (spu_insn){ .rt = 0 }
#define ASM_RRR(n)   w = spu_##n(o->rt, o->ra, o->rb, o->rc); \
                     d = (spu_insn){ .rt = RT, .ra = RA, .rb = RB, .rc = (uint8_t)o->rc }
#define ASM_RI7(n)   w = spu_##n(o->rt, o->ra, o->i7); d = (spu_insn){ .rt = RT, .ra = RA, .imm = o->i7 }
#define ASM_RI8(n)   w = spu_##n(o->rt, o->ra, o->i8); d = (spu_insn){ .rt = RT, .ra = RA, .imm = o->i8 }
#define ASM_RI10(n)  w = spu_##n(o->rt, o->ra, o->i10); d = (spu_insn){ .rt = RT, .ra = RA, .imm = o->i10 }
#define ASM_RI16(n)  w = spu_##n(o->rt, o->i16); d = (spu_insn){ .rt = RT, .imm = o->i16 }
#define ASM_RI16N(n) w = spu_##n(o->i16); d = (spu_insn){ .imm = o->i16 }
#define ASM_RI18(n)  w = spu_##n(o->rt, o->i18); d = (spu_insn){ .rt = RT, .imm = o->i18 }
#define ASM_BI(n)    w = spu_##n(o->rt, o->ra, o->f); \
                     d = (spu_insn){ .rt = RT, .ra = RA, .feature = o->f & (SPU_F_D | SPU_F_E) }
#define ASM_BI1(n)   w = spu_##n(o->ra, o->f); d = (spu_insn){ .ra = RA, .feature = o->f & (SPU_F_D | SPU_F_E) }
#define ASM_HBR(n)   w = spu_##n(o->ro, o->ra, o->f); \
                     d = (spu_insn){ .ra = RA, .ro = (int16_t)o->ro, .feature = o->f & SPU_F_P }
#define ASM_HBI(n)   w = spu_##n(o->ro, o->i16); d = (spu_insn){ .ro = (int16_t)o->ro, .imm = o->i16 }
#define ASM_STOP(n)  w = spu_##n(o->type); d = (spu_insn){ .imm = o->type }
#define ASM_SYNC(n)  w = spu_##n(o->f); d = (spu_insn){ .feature = o->f & SPU_F_C }

#define RT ((uint8_t)o->rt)
#define RA ((uint8_t)o->ra)
#define RB ((uint8_t)o->rb)
static uint32_t assemble(spu_op op, const operands *o, spu_insn *want)
{
    uint32_t w = 0;
    spu_insn d = { .rt = 0 };
    switch (op) {
#define X(name, fmt, bits) case SPU_OP_##name: ASM_##fmt(name); break;
    SPU_OPS(X)
#undef X
    default: break;
    }
    d.op = op;
    *want = d;
    return w;
}
#undef RT
#undef RA
#undef RB

/* The bits a format does not name (spu_opc.h). */
static uint32_t reserved(spu_op op)
{
#define F(first, last) ((UINT32_C(0xFFFFFFFF) >> (first)) & (UINT32_C(0xFFFFFFFF) << (31 - (last))))
    switch (spu_op_format(op)) {
    case SPU_FMT_RR2:   return F(11, 17);
    case SPU_FMT_RT:    return F(11, 24);
    case SPU_FMT_NONE:  return F(11, 31);
    case SPU_FMT_RI16N: return F(25, 31);
    case SPU_FMT_BI:    return F(11, 11) | F(14, 17);
    case SPU_FMT_BI1:   return F(11, 11) | F(14, 17) | F(25, 31);
    case SPU_FMT_HBR:   return F(12, 15);
    case SPU_FMT_STOP:  return F(11, 17);
    case SPU_FMT_SYNC:  return F(12, 31);
    default:            return 0;
    }
#undef F
}

static void test_manual(void)
{
    static const struct { unsigned page; const char *name; uint32_t word; } rows[] = {
#define W(page, name, word) { page, #name, word },
#include "spu_opcodes_manual.inc"
#undef W
    };
    static const operands o = { .rt = 85, .ra = 42, .rb = 99, .rc = 27, .i7 = 0x35, .i8 = 0x9C,
                                .i10 = 0x1A5, .i16 = 0x1234, .i18 = 0x2ABCD, .type = 0x2A5B,
                                .ro = 1 << 7 | 0x49, .f = SPU_F_D | SPU_F_E | SPU_F_P | SPU_F_C };
    const unsigned n = sizeof(rows) / sizeof(rows[0]);
    CHECK(n == SPU_OP__COUNT - 1, "%u instructions in the ISA's pages, %d in the table", n, SPU_OP__COUNT - 1);
    for (unsigned k = 0; k < n && k < SPU_OP__COUNT - 1; k++) {   /* both in the pages' order */
        const spu_op op = (spu_op)(k + 1);
        spu_insn want;
        const uint32_t w = assemble(op, &o, &want);
        CHECK(!strcmp(rows[k].name, spu_op_name(op)), "page %u: %s, the table has %s", rows[k].page,
              rows[k].name, spu_op_name(op));
        CHECK(w == rows[k].word, "page %u: %s: %08x, the assembler gives %08x", rows[k].page, rows[k].name,
              rows[k].word, w);
        check_insn(rows[k].word, want);
    }
}

static void test_patterns(void)
{
    static const struct { const char *name; unsigned bits, op; } rows[] = {
#define X(name, fmt, op) { #name, SPU_OPBITS_##fmt, SPU_BIN(op) },
        SPU_OPS(X)
#undef X
    };
    unsigned invalid = 0;
    for (unsigned p = 0; p < 1u << 11; p++) {
        unsigned found = 0, match = 0;
        for (unsigned k = 0; k < sizeof(rows) / sizeof(rows[0]); k++)
            if (p >> (11 - rows[k].bits) == rows[k].op) {
                match++;
                found = k + 1;
            }
        CHECK(match <= 1, "pattern %03x begins %u instructions, %s among them", p, match, rows[found - 1].name);
        invalid += !match;
        static const uint32_t rest[] = { 0, 0x1FFFFF, 0x155555, 0x0AAAAA };
        for (unsigned k = 0; k < 4; k++) {
            const spu_insn i = spu_decode(p << 21 | rest[k]);
            CHECK((unsigned)i.op == found, "pattern %03x: %s", p, spu_op_name(i.op));
            if (!found)
                CHECK(same(i, (spu_insn){ .op = SPU_OP_INVALID }), "pattern %03x: fields of no instruction", p);
        }
    }
    /* In the ISA's pages, 6 instructions have opcodes of 4 bits, 3 of 7, 29 of 8, 17 of 9, 4 of
     * 10 and 140 of 11: 6 * 128 + 3 * 16 + 29 * 8 + 17 * 4 + 4 * 2 + 140 patterns. */
    CHECK(invalid == 2048 - 1264, "%u patterns begin no instruction, not 784", invalid);
}

static void test_round_trip(void)
{
    static const int reg[] = { 0, 1, 2, 4, 8, 16, 32, 64, 127, 85 };
    static const int ro[] = { 0, 1, 64, 128, -1, -256, 255, -128, -129, 73 };
    static const unsigned f[] = { 0, SPU_F_D, SPU_F_E, SPU_F_P, SPU_F_C, 15, 0, 5, 10, 3 };
    for (unsigned op = 1; op < SPU_OP__COUNT; op++) {
        for (unsigned k = 0; k < 200; k++) {
            const unsigned a = k % 10, b = (k + k / 10) % 10, c = (k + 3 * (k / 10)) % 10;
            /* k bits up in the field, or its complement: each bit alone, and the ends */
            const int32_t v = k < 20 ? (int32_t)(UINT32_C(1) << k) : k < 40 ? ~(int32_t)(UINT32_C(1) << (k - 20))
                              : k == 40 ? 0 : k == 41 ? -1 : (int32_t)(k * UINT32_C(2654435761));
#define SIGNED(bits) ((int32_t)((uint32_t)v << (32 - (bits))) >> (32 - (bits)))
#define LOW(bits)    ((int32_t)((uint32_t)v & ((1u << (bits)) - 1)))
            const operands o = { .rt = reg[a], .ra = reg[b], .rb = reg[c], .rc = reg[(a + 1) % 10],
                                 .i7 = SIGNED(7), .i8 = LOW(8), .i10 = SIGNED(10), .i16 = SIGNED(16),
                                 .i18 = LOW(18), .type = LOW(14), .ro = ro[a], .f = f[b] };
            spu_insn want;
            const uint32_t w = assemble((spu_op)op, &o, &want);
            CHECK(!(w & reserved((spu_op)op)), "%s: %08x has reserved bits", spu_op_name((spu_op)op), w);
            check_insn(w, want);
            check_insn(w | reserved((spu_op)op), want);
        }
    }
}

int main(void)
{
    test_manual();
    test_patterns();
    test_round_trip();
    CHECK(!strcmp(spu_op_name(SPU_OP_INVALID), "invalid"), "the name of no instruction");
    /* words an SPU program is full of, by hand */
    check_insn(0x35000000, (spu_insn){ .op = SPU_OP_bi });                                  /* bi $0 */
    check_insn(0x24004080, (spu_insn){ .op = SPU_OP_stqd, .imm = 1, .ra = 1 });             /* stqd $0,16($1) */
    check_insn(0x00000000, (spu_insn){ .op = SPU_OP_stop });                                /* data run as code */
    printf("test_spu_decode: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed != 0;
}
