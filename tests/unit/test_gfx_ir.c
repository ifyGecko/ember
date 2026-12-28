/*
 * test_gfx_ir.c - The shader programs of the 3D library (uam/gfx_ir.h; docs/gfx.md, "Shader
 * programs"): the checker, every operation, flow, vertex streams, and programs in a draw.
 *
 * Exact checks: what the checker refuses, with its words; each operation against bits worked
 * out by hand, edge inputs included; the functions against the host's binary64 libm, within
 * the bounds docs/gfx.md states; flow against what the instructions must leave; every stream
 * type and byte order; random programs on a 2 x 2 block, whose pixels go different ways,
 * against each pixel run on its own; programs that do what the fixed stages do against the
 * fixed stages, byte for byte. Random words, and good programs with words changed, go through
 * the checker, and what it takes is run: in a sanitizer build this looks for an access out of
 * bounds, and in any build for a run that does not end.
 *
 *   test_gfx_ir GOLDEN          check
 *   test_gfx_ir --write FILE    write the hashes (a new golden file; by hand only)
 *   test_gfx_ir --ppm DIR       write the scene's colours to DIR/lit.ppm, to be looked at
 *
 * The golden file (tests/unit/gfx_ir_golden.txt) has a frame's hashes and the hash of what
 * the random programs computed. One file serves every host: how to read a mismatch is at the top
 * of test_gfx.c.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/gfx_ir.h"

static int n_checks, n_failed;
static const char *where = "";

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond) && ++n_failed <= 50) {                                 \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__, where); \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

static uint64_t rng = 0x9E3779B97F4A7C15u;
static uint32_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}
static unsigned below(unsigned n) { return rnd() % n; }

static uint32_t bits(float v)
{
    uint32_t b;
    memcpy(&b, &v, sizeof b);
    return b;
}
static float flt(uint32_t b)
{
    float v;
    memcpy(&v, &b, sizeof v);
    return v;
}
static uint64_t hash(uint64_t h, const void *p, size_t n)       /* FNV-1a */
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * UINT64_C(0x100000001B3);
    return h;
}
#define HASH0 UINT64_C(0xCBF29CE484222325)

/* ---- memory ------------------------------------------------------------------------------ */

#define BASE  UINT64_C(0x1234500000)
#define DEPTH (BASE + 0x100000)
#define VERTS (BASE + 0x180000)
static uint8_t  ram[0x200000];
static uint64_t bad_lo, bad_hi;        /* addresses that fail */

static bool reach(uint64_t addr, size_t n)
{
    if (addr < BASE || addr - BASE > sizeof ram || n > sizeof ram - (addr - BASE)) {
        CHECK(0, "access outside memory: %llx + %zu", (unsigned long long)addr, n);
        return false;
    }
    return addr + n <= bad_lo || addr >= bad_hi;
}
static bool mem_read(void *ctx, uint64_t addr, void *buf, size_t n)
{
    (void)ctx;
    if (!reach(addr, n))
        return false;
    memcpy(buf, ram + (addr - BASE), n);
    return true;
}
static bool mem_write(void *ctx, uint64_t addr, const void *buf, size_t n)
{
    (void)ctx;
    if (!reach(addr, n))
        return false;
    memcpy(ram + (addr - BASE), buf, n);
    return true;
}
static uam_gfx *G;

/* ---- writing programs ---------------------------------------------------------------------- */

#define T(i)  { .file = UAM_GFX_FILE_TEMP, .index = (i), .swz = UAM_GFX_XYZW }
#define I(i)  { .file = UAM_GFX_FILE_INPUT, .index = (i), .swz = UAM_GFX_XYZW }
#define C(i)  { .file = UAM_GFX_FILE_CONST, .index = (i), .swz = UAM_GFX_XYZW }
#define L(i)  { .file = UAM_GFX_FILE_LITERAL, .index = (i), .swz = UAM_GFX_XYZW }
#define A(i)  { .file = UAM_GFX_FILE_ADDR, .index = (i), .swz = UAM_GFX_XYZW }
#define ALL4(f, i, c) { .file = (f), .index = (i), .swz = UAM_GFX_SWZ(c, c, c, c) }
#define TX(i, c) ALL4(UAM_GFX_FILE_TEMP, i, c)
#define IX(i, c) ALL4(UAM_GFX_FILE_INPUT, i, c)
#define CX(i, c) ALL4(UAM_GFX_FILE_CONST, i, c)
#define LX(i, c) ALL4(UAM_GFX_FILE_LITERAL, i, c)
#define TO_T(i)  .file = UAM_GFX_FILE_TEMP, .dst = (i), .mask = 15
#define TO_O(i)  .file = UAM_GFX_FILE_OUTPUT, .dst = (i), .mask = 15
#define TO_A(i)  .file = UAM_GFX_FILE_ADDR, .dst = (i), .mask = 15
#define OP(name, ...) { .op = UAM_GFX_OP_##name, __VA_ARGS__ }
#define SRC(...) .src = { __VA_ARGS__ }

static uam_gfx_program *make(unsigned stage, const uam_gfx_ins *ins, unsigned n,
                             const float *lits, unsigned nlits)
{
    char why[128];
    uam_gfx_program *p = uam_gfx_program_create(&(uam_gfx_code){ .stage = (uint8_t)stage, .ins = ins,
        .nins = n, .lits = lits, .nlits = nlits }, why, sizeof why);
    CHECK(p != NULL && !why[0], "refused: %s", why);
    if (!p)
        exit(1);
    return p;
}
#define VP(ins, lits, nlits) make(UAM_GFX_STAGE_VERTEX, ins, UAM_ARRAY_LEN(ins), lits, nlits)
#define FP(ins, lits, nlits) make(UAM_GFX_STAGE_FRAGMENT, ins, UAM_ARRAY_LEN(ins), lits, nlits)

static float out[UAM_GFX_MAX_OUTPUTS][4];
static unsigned run_once(unsigned stage, const uam_gfx_ins *ins, unsigned n, const float *lits,
                         unsigned nlits, const float *in, unsigned nin)
{
    uam_gfx_program *p = make(stage, ins, n, lits, nlits);
    const unsigned r = uam_gfx_program_run(p, NULL, in, nin, out);
    uam_gfx_program_destroy(p);
    return r;
}
#define RUN(stage, ins, lits, nlits, in, nin) \
    run_once(stage, ins, UAM_ARRAY_LEN(ins), lits, nlits, in, nin)
#define VERTEX   UAM_GFX_STAGE_VERTEX
#define FRAGMENT UAM_GFX_STAGE_FRAGMENT

#define OUT_IS(o, x, y, z, w) CHECK(out[o][0] == (x) && out[o][1] == (y) && out[o][2] == (z) && \
        out[o][3] == (w), "output %d: %.9g %.9g %.9g %.9g", (int)(o), (double)out[o][0],        \
        (double)out[o][1], (double)out[o][2], (double)out[o][3])

/* ---- the checker ------------------------------------------------------------------------------ */

static void refused(unsigned stage, const uam_gfx_ins *ins, unsigned n, unsigned nlits,
                    const char *want)
{
    static const float lits[8];
    const uam_gfx_code c = { .stage = (uint8_t)stage, .ins = ins, .nins = n, .lits = lits, .nlits = nlits };
    char why[128], again[128], cut[9];
    memset(why, 'x', sizeof why);
    CHECK(uam_gfx_program_check(&c, why, sizeof why) == UAM_ERR_INVALID, "taken; want: %s", want);
    why[sizeof why - 1] = 0;
    CHECK(strstr(why, want) != NULL, "\"%s\", want \"%s\"", why, want);
    CHECK(!uam_gfx_program_create(&c, again, sizeof again) && !strcmp(why, again), "create: %s", again);
    /* cut to fit, and no place for a message */
    CHECK(uam_gfx_program_check(&c, cut, sizeof cut) == UAM_ERR_INVALID && strlen(cut) == 8 &&
          !strncmp(cut, why, 8), "cut");
    CHECK(uam_gfx_program_check(&c, NULL, 0) == UAM_ERR_INVALID &&
          uam_gfx_program_check(&c, why, 0) == UAM_ERR_INVALID, "no message");
}

static void test_checker(void)
{
    where = "checker";
#define NO(stage, want, ...) do {                                           \
        const uam_gfx_ins ins[] = { __VA_ARGS__ };                          \
        refused(stage, ins, UAM_ARRAY_LEN(ins), 1, want);                   \
    } while (0)
#define ADD_GOOD .op = UAM_GFX_OP_ADD, TO_T(0), SRC(T(0), I(0))
    const uam_gfx_ins good[] = { { ADD_GOOD } };
    CHECK(uam_gfx_program_check(&(uam_gfx_code){ .ins = good, .nins = 1 }, NULL, 0) == UAM_OK, "good");

    NO(VERTEX, "instruction 0: not an operation", { .op = UAM_GFX_OP_COUNT });
    NO(VERTEX, "instruction 0: not an operation", { .op = 255 });
    NO(VERTEX, "instruction 1 (DDX): not an operation of this stage", { ADD_GOOD },
       OP(DDX, TO_T(0), SRC(T(0))));
    NO(VERTEX, "(DDY): not an operation of this", OP(DDY, TO_T(0), SRC(T(0))));
    NO(VERTEX, "(TXB): not an operation of this", OP(TXB, TO_T(0), SRC(T(0))));
    NO(VERTEX, "(KIL): not an operation of this", OP(KIL));
    NO(FRAGMENT, "(BRA): not an operation of this", OP(BRA));
    /* sources */
    NO(VERTEX, "(ADD): source 2: missing", OP(ADD, TO_T(0), SRC(T(0))));
    NO(VERTEX, "source 1: no such register", OP(MOV, TO_T(0), SRC(T(64))));
    NO(VERTEX, "source 1: no such register", OP(MOV, TO_T(0), SRC(I(16))));
    NO(FRAGMENT, "source 1: no such register", OP(MOV, TO_T(0), SRC(I(18))));
    NO(VERTEX, "source 1: no such register", OP(MOV, TO_T(0), SRC(C(1024))));
    NO(VERTEX, "source 1: no such register", OP(MOV, TO_T(0), SRC(L(1))));
    NO(VERTEX, "source 1: no such register", OP(MOV, TO_T(0), SRC(A(2))));
    NO(VERTEX, "source 1: not a file that can be read",
       OP(MOV, TO_T(0), SRC({ .file = UAM_GFX_FILE_OUTPUT })));
    NO(VERTEX, "source 1: not a file that can be read", OP(MOV, TO_T(0), SRC({ .file = 99 })));
    NO(VERTEX, "source 3: not used by the operation and not zero", OP(ADD, TO_T(0), SRC(T(0), T(0), T(0))));
    NO(VERTEX, "source 2: not used", OP(MOV, TO_T(0), SRC(T(0), { .swz = 1 })));
    NO(VERTEX, "neg and abs are", OP(MOV, TO_T(0), SRC({ .file = UAM_GFX_FILE_TEMP, .neg = 2 })));
    NO(VERTEX, "neg and abs are", OP(MOV, TO_T(0), SRC({ .file = UAM_GFX_FILE_TEMP, .abs = 2 })));
    NO(VERTEX, "only constants and inputs", OP(MOV, TO_T(0), SRC({ .file = UAM_GFX_FILE_TEMP, .rel = 1 })));
    NO(VERTEX, "no such address register", OP(MOV, TO_T(0), SRC({ .file = UAM_GFX_FILE_CONST, .rel = 9 })));
    /* results */
    NO(VERTEX, "to a file that cannot be written", OP(MOV, .file = UAM_GFX_FILE_CONST, SRC(T(0))));
    NO(VERTEX, "to a file that cannot be written", OP(MOV, .file = 7, SRC(T(0))));
    NO(VERTEX, "to a register that does not exist", OP(MOV, TO_T(64), SRC(T(0))));
    NO(VERTEX, "to a register that does not exist", OP(MOV, TO_O(17), SRC(T(0))));
    NO(FRAGMENT, "to a register that does not exist", OP(MOV, TO_O(5), SRC(T(0))));
    NO(VERTEX, "to a register that does not exist", OP(MOV, TO_A(2), SRC(T(0))));
    NO(VERTEX, "to a register that does not exist", OP(MOV, .dst = 1, SRC(T(0))));
    NO(VERTEX, "more than four components", OP(MOV, .mask = 16, SRC(T(0))));
    NO(VERTEX, "no such condition register", OP(MOV, .cc_write = 3, SRC(T(0))));
    NO(VERTEX, "scale, sat or prec", OP(MOV, .scale = 4, SRC(T(0))));
    NO(VERTEX, "scale, sat or prec", OP(MOV, .scale = -4, SRC(T(0))));
    NO(VERTEX, "scale, sat or prec", OP(MOV, .sat = 2, SRC(T(0))));
    NO(VERTEX, "scale, sat or prec", OP(MOV, .prec = 3, SRC(T(0))));
    NO(VERTEX, "the result is bits", OP(PK2H, .sat = 1, SRC(T(0))));
    NO(VERTEX, "it has no result", OP(END, .file = UAM_GFX_FILE_TEMP));
    NO(VERTEX, "it has no result", OP(END, .cc_write = 1));
    /* conditions, textures, jumps */
    NO(VERTEX, "no such condition", OP(MOV, .cc_test = 8, SRC(T(0))));
    NO(VERTEX, "no such condition", OP(MOV, .cc_reg = 2, SRC(T(0))));
    NO(VERTEX, "takes no condition", OP(END, .cc_test = 1));
    NO(VERTEX, "no such texture unit", OP(TEX, .unit = 16, SRC(T(0))));
    NO(VERTEX, "no such texture unit", OP(TEX, .target = 4, SRC(T(0))));
    NO(VERTEX, "it reads no texture", OP(MOV, .unit = 1, SRC(T(0))));
    NO(VERTEX, "an instruction that does not exist", OP(BRA, .jump = 1));
    NO(VERTEX, "it goes nowhere", OP(MOV, .jump = 1, SRC(T(0))));
    /* blocks */
    NO(VERTEX, "instruction 0 (IF): the block is not closed", OP(IF));
    NO(VERTEX, "instruction 1 (ELSE): the block is not closed", OP(IF), OP(ELSE));
    NO(VERTEX, "(ELSE): no IF is open", OP(ELSE));
    NO(VERTEX, "instruction 2 (ELSE): no IF is open", OP(IF), OP(ELSE), OP(ELSE), OP(ENDIF));
    NO(VERTEX, "(ENDIF): no IF is open", OP(ENDIF));
    NO(VERTEX, "(ENDIF): no IF is open", OP(IF), OP(LOOP, SRC(L(0))), OP(ENDIF), OP(ENDLOOP));
    NO(VERTEX, "(ENDLOOP): no LOOP is open", OP(ENDLOOP));
    NO(VERTEX, "(BRK): no LOOP is open", OP(IF), OP(BRK), OP(ENDIF));
    NO(VERTEX, "(LOOP): source 1: a loop's count is", OP(LOOP, SRC(T(0))), OP(ENDLOOP));
    NO(VERTEX, "(LOOP): source 1: a loop's count is",
       OP(LOOP, SRC({ .file = UAM_GFX_FILE_CONST, .rel = 1 })), OP(ENDLOOP));
    NO(VERTEX, "the counter goes to", OP(LOOP, TO_T(0), SRC(L(0))), OP(ENDLOOP));
    NO(VERTEX, "the counter goes to", OP(LOOP, TO_A(2), SRC(L(0))), OP(ENDLOOP));
    NO(VERTEX, "(BRA): it goes into or out of a block", OP(BRA, .jump = 2), OP(IF), OP(END), OP(ENDIF));
    NO(VERTEX, "(BRA): it goes into or out of a block", OP(IF), OP(BRA, .jump = 0), OP(ENDIF));
    NO(VERTEX, "(BRA): it goes into or out of a block", OP(IF), OP(BRA, .jump = 3), OP(ELSE), OP(END), OP(ENDIF));
    NO(VERTEX, "(CALL): it calls into a block", OP(CALL, .jump = 2), OP(IF), OP(END), OP(ENDIF));
    /* an ELSE or an end stands between blocks, and is reached only through its own */
    NO(VERTEX, "(BRA): it goes into or out of a block", OP(BRA, .jump = 2), OP(IF), OP(ENDIF));
    NO(VERTEX, "(BRA): it goes into or out of a block", OP(BRA, .jump = 2), OP(IF), OP(ELSE), OP(ENDIF));
    NO(VERTEX, "(BRA): it goes into or out of a block", OP(BRA, .jump = 2), OP(LOOP, SRC(L(0))), OP(ENDLOOP));
    NO(FRAGMENT, "(CALL): it calls into a block", OP(CALL, .jump = 2), OP(IF), OP(ENDIF));
    NO(FRAGMENT, "(CALL): it calls into a block", OP(CALL, .jump = 2), OP(LOOP, SRC(L(0))), OP(ENDLOOP));
#undef NO
    static uam_gfx_ins deep[2 * 17];
    for (unsigned i = 0; i < 34; i++)
        deep[i].op = i < 17 ? UAM_GFX_OP_IF : UAM_GFX_OP_ENDIF;
    refused(VERTEX, deep, 34, 0, "instruction 16 (IF): too many blocks");
    CHECK(uam_gfx_program_check(&(uam_gfx_code){ .ins = deep + 1, .nins = 32 }, NULL, 0) == UAM_OK, "16 deep");

    static uam_gfx_ins many[4097];
    refused(VERTEX, many, 4097, 0, "too many instructions");
    refused(VERTEX, many, 0, 0, "no instructions");
    refused(VERTEX, NULL, 1, 0, "no instructions");
    refused(VERTEX, many, 1, 4097, "too many literals");
    refused(2, many, 1, 0, "no such stage");
    char why[64];
    CHECK(uam_gfx_program_check(NULL, why, sizeof why) == UAM_ERR_INVALID && !strcmp(why, "no code"), "%s", why);
    CHECK(uam_gfx_program_check(&(uam_gfx_code){ .ins = many, .nins = 1, .nlits = 1 }, why, sizeof why)
          == UAM_ERR_INVALID, "literals that are not there");
    uam_gfx_program *p = make(FRAGMENT, many, 4096, NULL, 0);
    CHECK(uam_gfx_program_run(p, NULL, NULL, 0, out) == 0, "the longest program");
    uam_gfx_program_destroy(p);
    uam_gfx_program_destroy(NULL);
}

/* ---- each operation ------------------------------------------------------------------------------- */

#define NAN_ 0x7FC00000u
#define INF_ 0x7F800000u
#define NINF 0xFF800000u
#define NEG0 0x80000000u
#define ONE  0x3F800000u
#define DEN  0x00000001u     /* the smallest value above 0 */
#define SNAN 0x7F800001u     /* a NaN with bits of its own */
#define QNAN 0xFFC12345u

/* Bits in, bits out; a source of an operation that takes less is not looked at. */
static const struct op_case {
    uint8_t  op, nsrc;
    uint32_t a[4], b[4], c[4], want[4];
} op_cases[] = {
#define F1(n, A_, W) { UAM_GFX_OP_##n, 1, A_, { 0 }, { 0 }, W }
#define F2(n, A_, B_, W) { UAM_GFX_OP_##n, 2, A_, B_, { 0 }, W }
#define F3(n, A_, B_, C_, W) { UAM_GFX_OP_##n, 3, A_, B_, C_, W }
#define V(x, y, z, w) { x, y, z, w }
#define S(x) { x, x, x, x }
    /* moves keep every bit */
    F1(MOV, V(SNAN, QNAN, NEG0, DEN), V(SNAN, QNAN, NEG0, DEN)),
    /* 1 + 2^-24 is a tie, to even; 1 + 3 * 2^-24 rounds up; inf - inf */
    F2(ADD, V(ONE, ONE, INF_, NEG0), V(0x33800000, 0x34400000, NINF, NEG0), V(ONE, 0x3F800002, NAN_, NEG0)),
    F2(ADD, V(ONE, DEN, QNAN, 0), V(0xBF800000, DEN, ONE, NEG0), V(0, 2, NAN_, 0)),
    /* 0 * inf; a product below the least subnormal's half; -3 * 0.5 */
    F2(MUL, V(0, DEN, 0xC0400000, 0x7F7FFFFF), V(INF_, 0x3F000000, 0x3F000000, 0x40000000),
       V(NAN_, 0, 0xBFC00000, INF_)),
    F2(MUL, V(DEN, 0x00800000, SNAN, NEG0), V(0x40400000, 0x3F000000, 0, ONE), V(3, 0x00400000, NAN_, NEG0)),
    /* (1 + 2^-12)^2 - (1 + 2^-11): 0 with the product rounded, 2^-24 if it were fused */
    F3(MAD, V(0x3F800800, 0x40000000, 0, INF_), V(0x3F800800, 0x40400000, INF_, ONE),
       V(0xBF801000, ONE, ONE, NINF), V(0, 0x40E00000, NAN_, NAN_)),
    F2(MIN, V(ONE, QNAN, 0x40000000, QNAN), V(0x40000000, ONE, SNAN, SNAN), V(ONE, ONE, 0x40000000, NAN_)),
    F2(MAX, V(ONE, QNAN, 0x40000000, QNAN), V(0x40000000, ONE, SNAN, SNAN), V(0x40000000, ONE, 0x40000000, NAN_)),
    /* zeros are equal: b */
    F2(MIN, V(0, NEG0, NINF, INF_), V(NEG0, 0, ONE, ONE), V(NEG0, 0, NINF, ONE)),
    F2(MAX, V(0, NEG0, NINF, INF_), V(NEG0, 0, ONE, ONE), V(NEG0, 0, ONE, INF_)),
    F1(FLR, V(0x3FC00000, 0xBFC00000, 0x80000001, NEG0), V(ONE, 0xC0000000, 0xBF800000, NEG0)),
    F1(FLR, V(0x4B000001, NINF, QNAN, 0x4AFFFFFF), V(0x4B000001, NINF, NAN_, 0x4AFFFFFE)),
    F1(FLR, V(0xCAFFFFFF, 0x3F7FFFFF, 0xC0400000, DEN), V(0xCB000000, 0, 0xC0400000, 0)),
    F1(FRC, V(0x3FC00000, 0xBFA00000, 0x80000001, INF_), V(0x3F000000, 0x3F400000, 0x3F7FFFFF, NAN_)),
    F1(FRC, V(NEG0, 0x4B800000, QNAN, 0xC0000000), V(0, 0, NAN_, 0)),
    F2(DIV, V(ONE, ONE, 0, 0xC0C00000), V(0x40400000, NEG0, 0, 0x40000000), V(0x3EAAAAAB, NINF, NAN_, 0xC0400000)),
    /* 0.25 * 8 + 0.75 * 4; ends exact */
    F3(LRP, V(0x3E800000, ONE, 0, 0x3F000000), V(0x41000000, 0x40A00000, 0x40A00000, ONE),
       V(0x40800000, 0x40E00000, 0x40E00000, ONE), V(0x40A00000, 0x40A00000, 0x40E00000, ONE)),
    /* (1 2 3 4) . (5 6 7 8) = 17, 38, 70; with b.w alone 46 */
#define V1234 V(ONE, 0x40000000, 0x40400000, 0x40800000)
#define V5678 V(0x40A00000, 0x40C00000, 0x40E00000, 0x41000000)
    F2(DP2, V1234, V5678, S(0x41880000)),
    F2(DP3, V1234, V5678, S(0x42180000)),
    F2(DP4, V1234, V5678, S(0x428C0000)),
    F2(DPH, V1234, V5678, S(0x42380000)),
    /* from the left: (2^24 + 1) + 1 stays 2^24, which the other order would not give */
    F2(DP3, V(0x4B800000, ONE, ONE, 0), S(ONE), S(0x4B800000)),
    F2(DP3, V(ONE, ONE, 0x4B800000, 0), S(ONE), S(0x4B800001)),
    F2(DP4, V(INF_, ONE, ONE, 0), S(0), S(NAN_)),
    /* (3 4 0) / 5: 1 / 5 is 0x3E4CCCCD; w goes along */
    F1(NRM, V(0x40400000, 0x40800000, 0, 0x40A00000), V(0x3F19999A, 0x3F4CCCCD, 0, ONE)),
    F1(NRM, V(0, NEG0, 0, ONE), V(0, NEG0, 0, 0)),
    F1(LIT, V(0x3F000000, 0x40000000, QNAN, 0x40400000), V(ONE, 0x3F000000, 0x41000000, ONE)),
    F1(LIT, V(0xBF800000, 0x40000000, 0, 0x40400000), V(ONE, 0, 0, ONE)),
    F1(LIT, V(ONE, 0xC0000000, 0, 0), V(ONE, ONE, ONE, ONE)),
    F1(LIT, V(ONE, 0, 0, 0x40000000), V(ONE, ONE, 0, ONE)),
    F1(RCP, V(0x40000000, 0, 0, 0), S(0x3F000000)),
    F1(RCP, V(0x40400000, 0, 0, 0), S(0x3EAAAAAB)),
    F1(RCP, V(NEG0, 0, 0, 0), S(NINF)),
    F1(RCP, V(INF_, 0, 0, 0), S(0)),
    F1(RCP, V(DEN, 0, 0, 0), S(INF_)),
    F1(RCP, V(0x7F000000, 0, 0, 0), S(0x00400000)),
    F1(RCP, V(SNAN, 0, 0, 0), S(NAN_)),
    F1(RSQ, V(0x40800000, 0, 0, 0), S(0x3F000000)),
    F1(RSQ, V(0x40000000, 0, 0, 0), S(0x3F3504F3)),
    F1(RSQ, V(0, 0, 0, 0), S(INF_)),
    F1(RSQ, V(NEG0, 0, 0, 0), S(INF_)),
    F1(RSQ, V(INF_, 0, 0, 0), S(0)),
    F1(RSQ, V(0xBF800000, 0, 0, 0), S(NAN_)),
    F1(RSQ, V(0x00000002, 0, 0, 0), S(0x64800000)),         /* 2^-148: 2^74 */
    F1(EX2, V(0, 0, 0, 0), S(ONE)),
    F1(EX2, V(0x40400000, 0, 0, 0), S(0x41000000)),
    F1(EX2, V(0xC3000000, 0, 0, 0), S(0x00200000)),         /* 2^-128 */
    F1(EX2, V(0xC3150000, 0, 0, 0), S(DEN)),                /* 2^-149 */
    F1(EX2, V(0xC3160000, 0, 0, 0), S(0)),                  /* 2^-150, a tie */
    F1(EX2, V(0x42FE0000, 0, 0, 0), S(0x7F000000)),         /* 2^127 */
    F1(EX2, V(0x43000000, 0, 0, 0), S(INF_)),
    F1(EX2, V(NINF, 0, 0, 0), S(0)),
    F1(EX2, V(QNAN, 0, 0, 0), S(NAN_)),
    F1(LG2, V(ONE, 0, 0, 0), S(0)),
    F1(LG2, V(0x41000000, 0, 0, 0), S(0x40400000)),
    F1(LG2, V(DEN, 0, 0, 0), S(0xC3150000)),
    F1(LG2, V(0, 0, 0, 0), S(NINF)),
    F1(LG2, V(NEG0, 0, 0, 0), S(NINF)),
    F1(LG2, V(0xBF800000, 0, 0, 0), S(NAN_)),
    F1(LG2, V(INF_, 0, 0, 0), S(INF_)),
    F2(POW, V(0x40000000, 0, 0, 0), V(0x41200000, 0, 0, 0), S(0x44800000)),
    F2(POW, V(0x40800000, 0, 0, 0), V(0xBF000000, 0, 0, 0), S(0x3F000000)),
    F2(POW, V(QNAN, 0, 0, 0), V(NEG0, 0, 0, 0), S(ONE)),
    F2(POW, V(0, 0, 0, 0), V(ONE, 0, 0, 0), S(0)),
    F2(POW, V(0, 0, 0, 0), V(0xBF800000, 0, 0, 0), S(INF_)),
    F2(POW, V(0xC0000000, 0, 0, 0), V(0x40000000, 0, 0, 0), S(NAN_)),
    F1(SIN, V(NEG0, 0, 0, 0), S(NEG0)),
    F1(SIN, V(DEN, 0, 0, 0), S(DEN)),
    F1(SIN, V(0x3FC90FDB, 0, 0, 0), S(ONE)),                /* pi/2 as binary32 */
    F1(SIN, V(0x40490FDB, 0, 0, 0), S(0xB3BBBD2F)),         /* pi as binary32: -8.7e-8, one unit off */
    F1(SIN, V(INF_, 0, 0, 0), S(NAN_)),
    F1(COS, V(NEG0, 0, 0, 0), S(ONE)),
    F1(COS, V(0x40490FDB, 0, 0, 0), S(0xBF800000)),
    F1(COS, V(0x3FC90FDB, 0, 0, 0), S(0xB33BBD2F)),
    F1(COS, V(QNAN, 0, 0, 0), S(NAN_)),
#define CMP_A V(ONE, 0x40000000, QNAN, 0)
#define CMP_B V(0x40000000, ONE, ONE, NEG0)
    F2(SLT, CMP_A, CMP_B, V(ONE, 0, 0, 0)),
    F2(SGE, CMP_A, CMP_B, V(0, ONE, 0, ONE)),
    F2(SEQ, CMP_A, CMP_B, V(0, 0, 0, ONE)),
    F2(SNE, CMP_A, CMP_B, V(ONE, ONE, ONE, 0)),
    F2(SGT, CMP_A, CMP_B, V(0, ONE, 0, 0)),
    F2(SLE, CMP_A, CMP_B, V(ONE, 0, 0, ONE)),
    F3(SEL, V(DEN, NEG0, QNAN, 0), V(SNAN, 1, 2, 3), V(4, QNAN, 5, 6), V(SNAN, QNAN, 2, 6)),
    /* the same pixel four times has no differences; no unit has a texture */
    F1(DDX, V(ONE, INF_, QNAN, 0), V(0, NAN_, NAN_, 0)),
    F1(DDY, V(ONE, INF_, QNAN, 0), V(0, NAN_, NAN_, 0)),
    F1(TEX, V1234, V(0, 0, 0, ONE)),
    F1(TXB, V1234, V(0, 0, 0, ONE)),
    F1(TXL, V1234, V(0, 0, 0, ONE)),
    F1(TXP, V1234, V(0, 0, 0, ONE)),
    F3(TXD, V1234, V1234, V1234, V(0, 0, 0, ONE)),
    /* binary16: 1 and -2; 65519.996 and 65520; 2^-25 is a tie to 0, just above it 2^-24 */
    F1(PK2H, V(ONE, 0xC0000000, 0, 0), S(0xC0003C00)),
    F1(PK2H, V(0x477FEFFF, 0x477FF000, 0, 0), S(0x7C007BFF)),
    F1(PK2H, V(0x33000000, 0xB3000001, 0, 0), S(0x80010000)),
    F1(PK2H, V(QNAN, NINF, 0, 0), S(0xFC007E00)),
    F1(PK2H, V(0x3F801000, 0x3F803000, 0, 0), S(0x3C023C00)),   /* ties to even */
    F1(PK2H, V(0x387FE000, 0x387FC000, 0, 0), S(0x03FF0400)),   /* the largest subnormals */
    F1(UP2H, V(0xC0003C00, 0, 0, 0), V(ONE, 0xC0000000, ONE, 0xC0000000)),
    F1(UP2H, V(0x7C018001, 0, 0, 0), V(0xB3800000, NAN_, 0xB3800000, NAN_)),
    F1(UP2H, V(0x03FFFC00, 0, 0, 0), V(NINF, 0x387FC000, NINF, 0x387FC000)),
    F1(PK2US, V(0x3F000000, 0x40000000, 0, 0), S(0xFFFF8000)),
    F1(PK2US, V(QNAN, 0xBF800000, 0, 0), S(0)),
    F1(UP2US, V(0xFFFF8000, 0, 0, 0), V(0x3F000080, ONE, 0x3F000080, ONE)),
    F1(PK4UB, V(0, ONE, 0x3F000000, 0x3B808081), S(0x0180FF00)),
    F1(UP4UB, V(0x0180FF00, 0, 0, 0), V(0, ONE, 0x3F008081, 0x3B808081)),
    F1(PK4B, V(0, ONE, 0xBF800000, NINF), S(0x0001FF80)),
    F1(PK4B, V(QNAN, INF_, 0xBF000000, 0x3F000000), S(0xC041FF80)),
    F1(UP4B, V(0x0001FF80, 0, 0, 0), V(0, ONE, 0xBF800000, 0xBF810204)),
};

static void test_ops(void)
{
    where = "operations";
    bool seen[UAM_GFX_OP_COUNT] = { false };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(op_cases); i++) {
        const struct op_case *t = &op_cases[i];
        seen[t->op] = true;
        const bool both = t->op != UAM_GFX_OP_DDX && t->op != UAM_GFX_OP_DDY && t->op != UAM_GFX_OP_TXB;
        for (unsigned stage = both ? VERTEX : FRAGMENT; stage <= FRAGMENT; stage++) {
            float in[12];
            memcpy(in, t->a, 48);
            uam_gfx_ins ins = { .op = t->op, TO_O(0), SRC(I(0), I(1), I(2)) };
            for (unsigned k = t->nsrc; k < 3; k++)
                ins.src[k] = (uam_gfx_src){ 0 };
            run_once(stage, &ins, 1, NULL, 0, in, 3);
            for (unsigned c = 0; c < 4; c++)
                CHECK(bits(out[0][c]) == t->want[c], "case %u (operation %u), stage %u, component %u: "
                      "%08x, want %08x", i, t->op, stage, c, bits(out[0][c]), t->want[c]);
        }
    }
    for (unsigned op = UAM_GFX_OP_MOV; op < UAM_GFX_OP_IF; op++)
        CHECK(seen[op], "operation %u has no case", op);
}

/* Swizzles, abs, neg, masks, scale, clamp, rounding, conditions, address registers. */
static void test_operands(void)
{
    where = "operands";
    const float in[8] = { 1, -2, 3, -4, 0.3f, -5, 100, 0 };
    const uam_gfx_ins a[] = {
        OP(MOV, TO_O(0), SRC({ .file = UAM_GFX_FILE_INPUT, .swz = UAM_GFX_SWZ(3, 2, 1, 0) })),
        OP(MOV, TO_O(1), SRC({ .file = UAM_GFX_FILE_INPUT, .swz = UAM_GFX_XYZW, .abs = 1, .neg = 1 })),
        OP(MOV, .file = UAM_GFX_FILE_OUTPUT, .dst = 2, .mask = 5, SRC(I(0))),
        OP(MOV, TO_O(3), .scale = 2, SRC(I(0))),
        OP(MOV, TO_O(4), .scale = -3, .sat = 1, SRC(I(0))),
        OP(MOV, TO_O(5), .prec = UAM_GFX_PREC_FX12, SRC(I(1))),
        OP(MOV, TO_O(6), .prec = UAM_GFX_PREC_F16, SRC(I(1))),
        /* read before written */
        OP(MOV, TO_T(0), SRC(I(0))),
        OP(MOV, TO_T(0), SRC({ .file = UAM_GFX_FILE_TEMP, .swz = UAM_GFX_SWZ(1, 0, 3, 2) })),
        OP(MOV, TO_O(7), SRC(T(0))),
        OP(MOV, TO_O(8), SRC(T(63))),
    };
    RUN(VERTEX, a, NULL, 0, in, 2);
    OUT_IS(0, -4, 3, -2, 1);
    OUT_IS(1, -1, -2, -3, -4);
    OUT_IS(2, 1, 0, 3, 1);
    OUT_IS(3, 4, -8, 12, -16);
    OUT_IS(4, 0.125f, 0, 0.375f, 0);
    OUT_IS(5, 307 / 1024.0f, -2, 2047 / 1024.0f, 0);
    OUT_IS(6, 0x1.334p-2f, -5, 100, 0);
    OUT_IS(7, -2, 1, -4, 3);
    OUT_IS(8, 0, 0, 0, 0);
    OUT_IS(9, 0, 0, 0, 1);

    /* a NaN turned keeps its bits; clamped it is 0; scaled it is the one pattern */
    const float nan[4] = { flt(QNAN), flt(QNAN), flt(QNAN), flt(QNAN) };
    const uam_gfx_ins b[] = {
        OP(MOV, TO_O(0), SRC({ .file = UAM_GFX_FILE_INPUT, .neg = 1 })),
        OP(MOV, TO_O(1), .sat = 1, SRC(I(0))),
        OP(MOV, TO_O(2), .scale = 1, SRC(I(0))),
        OP(MOV, TO_O(3), .prec = UAM_GFX_PREC_F16, SRC(I(0))),
        OP(MOV, TO_O(4), .prec = UAM_GFX_PREC_FX12, SRC(I(0))),
    };
    RUN(VERTEX, b, NULL, 0, nan, 1);
    CHECK(bits(out[0][0]) == (QNAN ^ NEG0) && bits(out[1][0]) == 0 && bits(out[2][0]) == NAN_ &&
          bits(out[3][0]) == NAN_ && bits(out[4][0]) == 0, "NaNs");

    /* every test of a condition against below, zero, above, a NaN */
    static const uint8_t want[8] = { 15, 1, 2, 3, 4, 13, 6, 0 };
    const float four[8] = { -1, 0, 1, flt(QNAN), 7, 7, 7, 7 };
    for (uint8_t cc = 0; cc < 8; cc++)
        for (uint8_t reg = 0; reg < 2; reg++) {
            const uam_gfx_ins p[] = {
                OP(MOV, .mask = 15, .cc_write = (uint8_t)(1 + reg), SRC(I(0))),
                OP(MOV, TO_O(0), .cc_test = cc, .cc_reg = reg, .cc_swz = UAM_GFX_XYZW, SRC(I(1))),
                OP(MOV, TO_O(1), .cc_test = cc, .cc_reg = reg, .cc_swz = UAM_GFX_SWZ(3, 3, 0, 0), SRC(I(1))),
                OP(MOV, TO_O(2), .cc_test = cc, .cc_reg = !reg, SRC(I(1))),
            };
            RUN(FRAGMENT, p, NULL, 0, four, 2);
            const unsigned m = want[cc];
#define WAS(o, c, on) CHECK(out[o][c] == ((on) ? 7.0f : (c) == 3 ? 1.0f : 0.0f), "test %u, output %d.%d", \
                            cc, o, c)
            WAS(0, 0, m & 1); WAS(0, 1, m & 2); WAS(0, 2, m & 4); WAS(0, 3, m & 8);
            WAS(1, 0, m & 8); WAS(1, 1, m & 8); WAS(1, 2, m & 1); WAS(1, 3, m & 1);
            WAS(2, 0, m & 2);       /* the other register was never written: zero */
        }

    /* constants through an address register, in and out of the file; inputs too */
    float k[5 * 4];
    for (unsigned i = 0; i < 20; i++)
        k[i] = (float)(100 + i);
    const float at[8] = { 1.9f, -1.5f, 4, 1e30f, flt(QNAN), -1e30f, 0, 0 };
#define REL(f, i, r) { .file = (f), .index = (i), .swz = UAM_GFX_XYZW, .rel = (r) }
    const uam_gfx_ins r[] = {
        OP(MOV, TO_A(1), SRC(I(0))),
        OP(MOV, TO_A(0), SRC(I(1))),
        OP(MOV, TO_O(0), SRC(REL(UAM_GFX_FILE_CONST, 1, UAM_GFX_REL(1, 0)))),
        OP(MOV, TO_O(1), SRC(REL(UAM_GFX_FILE_CONST, 2, UAM_GFX_REL(1, 1)))),
        OP(MOV, TO_O(2), SRC(REL(UAM_GFX_FILE_CONST, 1, UAM_GFX_REL(1, 2)))),   /* 5: past the end */
        OP(MOV, TO_O(3), SRC(REL(UAM_GFX_FILE_CONST, 1, UAM_GFX_REL(1, 1)))),   /* -1 */
        OP(MOV, TO_O(4), SRC(REL(UAM_GFX_FILE_CONST, 1, UAM_GFX_REL(1, 3)))),
        OP(MOV, TO_O(5), SRC(A(1))),
        OP(MOV, TO_O(6), SRC(A(0))),
        OP(MOV, TO_O(7), SRC(REL(UAM_GFX_FILE_INPUT, 0, UAM_GFX_REL(1, 0)))),
        OP(MOV, TO_O(8), SRC(REL(UAM_GFX_FILE_INPUT, 15, UAM_GFX_REL(1, 0)))),
        OP(MOV, TO_O(9), SRC(C(5))),
        OP(MOV, TO_O(10), SRC(C(4))),
    };
    uam_gfx_program *p = VP(r, NULL, 0);
    uam_gfx_program_run(p, &(uam_gfx_consts){ .vertex = k, .nvertex = 5 }, at, 2, out);
    OUT_IS(0, 108, 109, 110, 111);
    OUT_IS(1, 100, 101, 102, 103);
    OUT_IS(2, 0, 0, 0, 0);
    OUT_IS(3, 0, 0, 0, 0);
    OUT_IS(4, 0, 0, 0, 0);
    OUT_IS(5, 1, -2, 4, 32767);
    OUT_IS(6, 0, -32768, 0, 0);
    CHECK(bits(out[7][0]) == QNAN, "an input by an address");
    OUT_IS(8, 0, 0, 0, 0);
    OUT_IS(9, 0, 0, 0, 0);
    OUT_IS(10, 116, 117, 118, 119);
    /* the fragment's constants are others, and none at all are zeros */
    uam_gfx_program_run(p, &(uam_gfx_consts){ .fragment = k, .nfragment = 5 }, at, 2, out);
    OUT_IS(10, 0, 0, 0, 0);
    uam_gfx_program_run(p, NULL, at, 2, out);
    OUT_IS(0, 0, 0, 0, 0);
    uam_gfx_program_destroy(p);
}

/* ---- the functions against binary64 ------------------------------------------------------------------- */

/* |got - want| in units of the last place of want as a binary32. */
static double ulps(float got, double want)
{
    int e;
    frexp(want, &e);
    e = e < -125 ? -125 : e;
    return fabs((double)got - want) / ldexp(1, e - 24);
}
static float one(uam_gfx_program *p, float a, float b)
{
    const float in[8] = { a, 0, 0, 0, b, 0, 0, 0 };
    uam_gfx_program_run(p, NULL, in, 2, out);
    return out[0][0];
}
static uam_gfx_program *one_op(uint8_t op, unsigned nsrc)
{
    uam_gfx_ins ins = { .op = op, TO_O(0), SRC(I(0)) };
    if (nsrc > 1)
        ins.src[1] = (uam_gfx_src)I(1);
    return make(VERTEX, &ins, 1, NULL, 0);
}

static void test_functions(void)
{
    where = "functions";
    uam_gfx_program *rsq = one_op(UAM_GFX_OP_RSQ, 1), *ex2 = one_op(UAM_GFX_OP_EX2, 1),
                    *lg2 = one_op(UAM_GFX_OP_LG2, 1), *pw = one_op(UAM_GFX_OP_POW, 2),
                    *sine = one_op(UAM_GFX_OP_SIN, 1), *cosine = one_op(UAM_GFX_OP_COS, 1);
    double worst[6] = { 0 };
#define WORST(i, v) (worst[i] = fmax(worst[i], (v)))
    rng = 0x13198A2E03707344u;
    for (unsigned i = 0; i < 300000; i++) {
        /* any positive value: the root is the rounded one, so its reciprocal is known exactly */
        const float v = flt(rnd() % INF_);
        if (v > 0) {
            const volatile float root = sqrtf(v);
            const float want = 1.0f / root;
            CHECK(bits(one(rsq, v, 0)) == bits(want), "RSQ of %a", (double)v);
            WORST(0, ulps(want, 1 / sqrt((double)v)));
            WORST(2, ulps(one(lg2, v, 0), log2((double)v)));
        }
        const float near = 1 + (float)((int)(rnd() % 2000001) - 1000000) * 4e-7f;
        WORST(2, ulps(one(lg2, near, 0), log2((double)near)));
        const float x = (float)((double)rnd() / 4294967296.0 * 277 - 149);
        WORST(1, ulps(one(ex2, x, 0), exp2((double)x)));
        /* angles: small, a few turns, and any size at all */
        const float t = i % 3 == 0 ? flt(rnd() % INF_) : ((float)rnd() / 4294967296.0f - 0.5f) * (i % 3 == 1 ? 7 : 1000);
        WORST(3, ulps(one(sine, t, 0), sin((double)t)));
        WORST(4, ulps(one(cosine, t, 0), cos((double)t)));
        CHECK(bits(one(sine, -t, 0)) == (bits(one(sine, t, 0)) ^ NEG0) &&
              bits(one(cosine, -t, 0)) == bits(one(cosine, t, 0)), "signs at %a", (double)t);
        /* POW as lighting uses it: a base within 0..1, an exponent to 128; relative */
        const float base = (float)(1 + rnd() % 65535) / 65536, e = (float)(rnd() % 1281) / 10;
        const double want = pow((double)base, (double)e);
        if (want > 1e-30)
            WORST(5, fabs((double)one(pw, base, e) - want) / want);
    }
    printf("functions, worst seen: RSQ %.3f EX2 %.3f LG2 %.3f SIN %.3f COS %.3f ulp, POW %.3g\n",
           worst[0], worst[1], worst[2], worst[3], worst[4], worst[5]);
    CHECK(worst[0] < 1.5 && worst[1] < 1.5 && worst[2] < 3.0 && worst[3] < 3.0 && worst[4] < 3.0 &&
          worst[5] < 1e-5, "a function is worse than docs/gfx.md says");
    uam_gfx_program_destroy(rsq);
    uam_gfx_program_destroy(ex2);
    uam_gfx_program_destroy(lg2);
    uam_gfx_program_destroy(pw);
    uam_gfx_program_destroy(sine);
    uam_gfx_program_destroy(cosine);
}

/* ---- flow ------------------------------------------------------------------------------------------------ */

/* T0 = T0 + literal i. */
#define COUNT_UP(i) OP(ADD, TO_T(0), SRC(T(0), L(i)))
#define SHOW        OP(MOV, TO_O(0), SRC(T(0)))
#define SET_CC(s)   OP(MOV, .mask = 15, .cc_write = 1, SRC(s))
#define WHEN(t)     .cc_test = UAM_GFX_CC_##t, .cc_swz = 0

static void test_flow(void)
{
    where = "flow";
    /* literals 0 to 3: 1, 10, 100, 1000 in every component; 4: 3 rounds from 5 by 2; 5: 0
     * rounds; 6: 1000 rounds from 32766; 7: 0 */
    static const float lit[8 * 4] = { 1, 1, 1, 1, 10, 10, 10, 10, 100, 100, 100, 100, 1000, 1000, 1000, 1000,
                                      3, 5, 2, 0, 0.9f, 0, 0, 0, 1000, 32766, 1, 0, 0, 0, 0, 0 };
    for (unsigned stage = 0; stage < 2; stage++)
        for (int side = -1; side <= 1; side += 2) {
            const float in[4] = { (float)side, 0, 0, 0 };
            const uam_gfx_ins ifs[] = {
                SET_CC(I(0)),
                OP(IF, WHEN(LT)), COUNT_UP(0), OP(IF, WHEN(GT)), COUNT_UP(3), OP(ENDIF),
                OP(ELSE), COUNT_UP(1), OP(IF, WHEN(FALSE)), COUNT_UP(3), OP(ELSE), COUNT_UP(2), OP(ENDIF),
                OP(ENDIF), SHOW,
            };
            RUN(stage, ifs, lit, 8, in, 1);
            OUT_IS(0, side < 0 ? 1 : 110, out[0][0], out[0][0], out[0][0]);
            /* END in an arm; what was written before it stays */
            const uam_gfx_ins ends[] = { SET_CC(I(0)), COUNT_UP(0), SHOW, OP(IF, WHEN(LT)), OP(END), OP(ENDIF),
                                         COUNT_UP(1), SHOW };
            RUN(stage, ends, lit, 8, in, 1);
            OUT_IS(0, side < 0 ? 1 : 11, out[0][0], out[0][0], out[0][0]);
            /* a call from an arm, and a RET in an arm of the callee */
            const uam_gfx_ins call[] = {
                SET_CC(I(0)), OP(IF, WHEN(GT)), OP(CALL, .jump = 7), COUNT_UP(0), OP(ENDIF), SHOW, OP(END),
                COUNT_UP(1), OP(IF), OP(RET, WHEN(GT)), COUNT_UP(3), OP(ENDIF), COUNT_UP(3), OP(RET) };
            RUN(stage, call, lit, 8, in, 1);
            OUT_IS(0, side < 0 ? 0 : 11, out[0][0], out[0][0], out[0][0]);
        }
    /* any of the four components is enough */
    const float in[4] = { 0, 0, 0, 5 };
    const uam_gfx_ins any[] = { SET_CC(I(0)), OP(IF, .cc_test = UAM_GFX_CC_GT, .cc_swz = UAM_GFX_XYZW),
                                COUNT_UP(0), OP(ENDIF), OP(IF, WHEN(GT)), COUNT_UP(1), OP(ENDIF), SHOW };
    RUN(FRAGMENT, any, lit, 8, in, 1);
    OUT_IS(0, 1, 1, 1, 1);

    /* loops: counts, the counter, none, a cut at 255 and at the address's end, two inside each other */
    const uam_gfx_ins loops[] = {
        OP(LOOP, .file = UAM_GFX_FILE_ADDR, .mask = 2, SRC(L(4))),
        OP(ADD, TO_T(1), SRC(T(1), A(0))), COUNT_UP(0),
        OP(LOOP, SRC(L(4))), COUNT_UP(1), OP(ENDLOOP),
        OP(ENDLOOP),
        OP(LOOP, SRC(L(5))), COUNT_UP(3), OP(ENDLOOP),
        OP(LOOP, TO_A(1), SRC(L(6))), COUNT_UP(2), OP(ENDLOOP),
        SHOW, OP(MOV, TO_O(1), SRC(T(1))), OP(MOV, TO_O(2), SRC(A(1))),
    };
    RUN(FRAGMENT, loops, lit, 8, NULL, 0);
    OUT_IS(0, 25593, 25593, 25593, 25593);       /* 3 + 9 * 10 + 255 * 100 */
    OUT_IS(1, 0, 21, 0, 0);                     /* 5 + 7 + 9, in y only */
    OUT_IS(2, 32767, 32767, 32767, 32767);
    /* BRK out of an IF, of the inner loop only */
    const uam_gfx_ins brk[] = {
        OP(LOOP, SRC(L(4))),
            OP(MOV, TO_T(1), SRC(L(7))),
            OP(LOOP, SRC(L(6))),
                OP(ADD, TO_T(1), SRC(T(1), L(0))),
                OP(SGE, .mask = 15, .cc_write = 1, SRC(T(1), L(1))),
                OP(IF, WHEN(GT)), OP(BRK), OP(ENDIF),
                COUNT_UP(0),
            OP(ENDLOOP),
            COUNT_UP(2),
        OP(ENDLOOP), SHOW };
    RUN(VERTEX, brk, lit, 8, NULL, 0);
    OUT_IS(0, 327, 327, 327, 327);
    CHECK(RUN(FRAGMENT, brk, lit, 8, NULL, 0) == 0, "no flags");
    OUT_IS(0, 327, 327, 327, 327);

    /* a BRA backwards, ten rounds; one past the end */
    const uam_gfx_ins bra[] = { COUNT_UP(0), OP(SLT, .mask = 15, .cc_write = 1, SRC(T(0), L(1))),
                                OP(BRA, .jump = 0, WHEN(NE)), SHOW, OP(BRA, .jump = 6), COUNT_UP(3), OP(END) };
    CHECK(RUN(VERTEX, bra, lit, 8, NULL, 0) == 0, "no flags");
    OUT_IS(0, 10, 10, 10, 10);

    /* a program that never ends is stopped, and what it wrote is there: 65536 steps are 32768
     * rounds of two */
    const uam_gfx_ins forever[] = { OP(ADD, TO_O(0), SRC(L(0), L(0))), OP(BRA, .jump = 1) };
    CHECK(RUN(VERTEX, forever, lit, 8, NULL, 0) == UAM_GFX_RUN_STOPPED, "stopped");
    OUT_IS(0, 2, 2, 2, 2);
    const uam_gfx_ins steps[] = { COUNT_UP(0), OP(MOV, TO_O(0), SRC(T(0))), OP(BRA, .jump = 0) };
    CHECK(RUN(VERTEX, steps, lit, 8, NULL, 0) == UAM_GFX_RUN_STOPPED, "stopped");
    OUT_IS(0, 21845, 21845, 21845, 21845);      /* 65536 = 3 * 21845 + 1 */
    const uam_gfx_ins nest[] = { OP(LOOP, SRC(L(6))), OP(LOOP, SRC(L(6))), OP(LOOP, SRC(L(6))),
                                 OP(ENDLOOP), OP(ENDLOOP), OP(ENDLOOP) };
    CHECK(RUN(FRAGMENT, nest, lit, 8, NULL, 0) == UAM_GFX_RUN_STOPPED, "loops stopped");

    /* calls: eight inside each other, the ninth ends the program */
    const uam_gfx_ins deep[] = { COUNT_UP(0), SHOW, OP(CALL, .jump = 0), OP(MOV, TO_O(0), SRC(L(3))) };
    CHECK(RUN(FRAGMENT, deep, lit, 8, NULL, 0) == 0, "no flags");
    OUT_IS(0, 9, 9, 9, 9);
    /* RET outside a call, and a call to the last instruction */
    const uam_gfx_ins ret[] = { COUNT_UP(0), OP(CALL, .jump = 5), SHOW, OP(RET), COUNT_UP(3), COUNT_UP(1) };
    RUN(VERTEX, ret, lit, 8, NULL, 0);
    OUT_IS(0, 0, 0, 0, 1);      /* running past the last instruction is END, not RET */
    /* KIL flags, and only where its condition holds */
    const uam_gfx_ins kil[] = { SET_CC(I(0)), OP(KIL, WHEN(LT)) };
    CHECK(RUN(FRAGMENT, kil, lit, 8, (const float[4]){ -1 }, 1) == UAM_GFX_RUN_KILLED &&
          RUN(FRAGMENT, kil, lit, 8, (const float[4]){ 1 }, 1) == 0, "KIL");
    /* the depth starts as the window's */
    float in18[17 * 4] = { 0 };
    in18[16 * 4 + 2] = 0.25f;
    RUN(FRAGMENT, kil, lit, 8, in18, 17);
    OUT_IS(UAM_GFX_OUT_DEPTH, 0.25f, 0, 0, 1);
}

/* ---- draws -------------------------------------------------------------------------------------------------- */

static uam_gfx_state target(unsigned w, unsigned h, unsigned color, unsigned depth)
{
    uam_gfx_state s;
    memset(&s, 0, sizeof s);
    memset(ram, 0, sizeof ram);
    if (color) {
        s.ncolor = 1;
        s.color[0] = (uam_gfx_surface){ .addr = BASE, .w = (uint16_t)w, .h = (uint16_t)h,
            .pitch = (uint32_t)(w * uam_gfx_format_size(color)), .format = (uint8_t)color,
            .endian = UAM_ACC_LE };
    }
    if (depth)
        s.depth = (uam_gfx_surface){ .addr = DEPTH, .w = (uint16_t)w, .h = (uint16_t)h,
            .pitch = (uint32_t)(w * uam_gfx_format_size(depth)), .format = (uint8_t)depth,
            .endian = UAM_ACC_BE };
    s.viewport = (uam_gfx_viewport){ 0, 0, (float)w, (float)h, 0, 1 };
    return s;
}
static uint32_t word_at(const uam_gfx_state *s, unsigned x, unsigned y, unsigned k)
{
    const uint8_t *p = ram + (size_t)y * s->color[0].pitch + x * uam_gfx_format_size(s->color[0].format) + 4 * k;
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint64_t surface_hash(const uam_gfx_surface *s)
{
    return hash(HASH0, ram + (s->addr - BASE), (size_t)s->h * s->pitch);
}

/* A triangle over the whole target, z 0, w 1; attribute 0 is x and y of the clip volume, 0.5, 2. */
static const float full[3][2][4] = { { { -1, -1, 0, 1 }, { -1, -1, 0.5f, 2 } }, { { 3, -1, 0, 1 }, { 3, -1, 0.5f, 2 } },
                                     { { -1, 3, 0, 1 }, { -1, 3, 0.5f, 2 } } };
static const uam_gfx_draw_info full_draw = { .count = 3, .ninputs = 2, .inputs = &full[0][0][0] };

static uam_gfx_counts draw(const uam_gfx_state *s, const uam_gfx_program *vp, const uam_gfx_program *fp,
                           const uam_gfx_consts *k, const uam_gfx_draw_info *d)
{
    uam_gfx_counts c;
    CHECK(uam_gfx_draw(G, s, vp, fp, k, d, &c) == UAM_OK, "draw");
    return c;
}

/* Programs that do what the fixed stages do give the same bytes, for triangles of every size,
 * clipped, in every primitive, flat attributes and not. */
static void test_as_fixed(void)
{
    where = "as the fixed stages";
    const uam_gfx_ins vs[] = { OP(MOV, TO_O(0), SRC(I(0))), OP(MOV, TO_O(1), SRC(I(1))) };
    const uam_gfx_ins fs[] = { OP(MOV, TO_O(0), SRC(I(0))) };
    uam_gfx_program *vp = VP(vs, NULL, 0), *fp = FP(fs, NULL, 0);
    static float v[600][2][4];
    for (unsigned mode = 0; mode < 12; mode++) {
        rng = 0xA4093822299F31D0u + mode;
        for (unsigned i = 0; i < 600; i++)
            for (unsigned k = 0; k < 4; k++) {
                v[i][0][k] = (float)((int)below(3000) - 1500) / 1000;
                v[i][1][k] = (float)below(1000) / 999;
            }
        for (unsigned i = 0; i < 600; i++)
            v[i][0][3] = (float)((int)below(1100) - 100) / 500;
        uint64_t want[2] = { 0, 0 }, samples = 0;
        for (unsigned way = 0; way < 4; way++) {
            uam_gfx_state s = target(150, 130, mode & 1 ? UAM_GFX_RGBA32F : UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
            s.flat = mode >> 1 & 1;
            s.provoking = mode >> 1 & 1;
            s.scissor_on = 1;       /* odd edges: blocks cut by the scissor */
            s.scissor = (uam_gfx_rect){ 3, 5, 141, 120 };
            s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_GREATER };
            const uam_gfx_draw_info d = { .prim = (uint8_t)(mode / 4), .count = 600, .ninputs = 2,
                                          .inputs = &v[0][0][0] };
            const uam_gfx_counts c = draw(&s, way & 1 ? vp : NULL, way & 2 ? fp : NULL, NULL, &d);
            const uint64_t got[2] = { surface_hash(&s.color[0]), surface_hash(&s.depth) };
            if (!way) {
                memcpy(want, got, sizeof want);
                samples = c.samples;
                CHECK(samples > 5000, "only %llu pixels", (unsigned long long)samples);
            }
            CHECK(got[0] == want[0] && got[1] == want[1] && c.samples == samples && !c.stopped,
                  "mode %u, way %u", mode, way);
        }
    }
    /* what a stage does not give: attributes are 0, 0, 0, 1 for a program, white for the fixed stage */
    const uam_gfx_ins only_pos[] = { OP(MOV, TO_O(0), SRC(I(0))) };
    uam_gfx_program *bare = VP(only_pos, NULL, 0);
    uam_gfx_state s = target(4, 4, UAM_GFX_A8R8G8B8, 0);
    draw(&s, bare, NULL, NULL, &full_draw);
    CHECK(word_at(&s, 1, 1, 0) == 0xFFFFFFFF, "white: %08x", word_at(&s, 1, 1, 0));
    draw(&s, bare, fp, NULL, &full_draw);
    CHECK(word_at(&s, 1, 1, 0) == 0xFF000000, "0, 0, 0, 1: %08x", word_at(&s, 1, 1, 0));
    const uam_gfx_draw_info pos = { .count = 3, .ninputs = 1, .fixed = &full[0][0][0],
        .inputs = (const float[12]){ -1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1 } };
    draw(&s, NULL, fp, NULL, &pos);
    CHECK(word_at(&s, 1, 1, 0) == 0xFF000080, "`fixed` gives attribute 0: %08x", word_at(&s, 1, 1, 0));
    /* a vertex program without a position draws nothing: every corner is 0, 0, 0, 1 */
    const uam_gfx_ins nothing[] = { OP(END) };
    uam_gfx_program *empty = VP(nothing, NULL, 0);
    CHECK(draw(&s, empty, NULL, NULL, &full_draw).samples == 0, "no position");
    CHECK(draw(&s, empty, NULL, NULL, &(uam_gfx_draw_info){ .count = 3 }).samples == 0, "no inputs");
    uam_gfx_program_destroy(empty);
    uam_gfx_program_destroy(bare);
    uam_gfx_program_destroy(vp);
    uam_gfx_program_destroy(fp);
}

/* All sixteen attributes, each its own, one of them flat; window position, facing, differences. */
static void test_pixels(void)
{
    where = "pixels";
    uam_gfx_state s = target(16, 16, UAM_GFX_RGBA32F, 0);
    uam_gfx_ins vs[1 + 16] = { OP(MOV, TO_O(0), SRC(I(0))) };
    float lit[16 * 4];
    for (unsigned i = 0; i < 16; i++) {
        vs[1 + i] = (uam_gfx_ins)OP(ADD, .file = UAM_GFX_FILE_OUTPUT, .dst = (uint16_t)(1 + i), .mask = 15,
                                    SRC(I(1), L((uint16_t)i)));
        for (unsigned c = 0; c < 4; c++)
            lit[4 * i + c] = (float)(i * 4 + c);
    }
    uam_gfx_program *vp = VP(vs, lit, 16);
    s.flat = 1u << 15;
    for (unsigned i = 0; i < 16; i++) {
        const uam_gfx_ins fs[] = { OP(MOV, TO_O(0), SRC(I((uint16_t)i))) };
        uam_gfx_program *fp = FP(fs, NULL, 0);
        draw(&s, vp, fp, NULL, &full_draw);
        const float x = i == 15 ? -1 : (5 + 0.5f) / 8 - 1, y = i == 15 ? 3 : (9 + 0.5f) / 8 - 1;
        const float want[4] = { x + lit[4 * i], y + lit[4 * i + 1], 0.5f + lit[4 * i + 2], 2 + lit[4 * i + 3] };
        for (unsigned c = 0; c < 4; c++)
            CHECK(fabsf(flt(word_at(&s, 5, 9, c)) - want[c]) < 1e-5f, "attribute %u.%u: %.9g, want %.9g", i, c,
                  (double)flt(word_at(&s, 5, 9, c)), (double)want[c]);
        uam_gfx_program_destroy(fp);
    }
    uam_gfx_program_destroy(vp);

    /* the window input at each pixel: with w 2 everywhere, 1 / w is 0.5; z 1 of 2 is 0.75 */
    const float half[3][4] = { { -2, -2, 1, 2 }, { 6, -2, 1, 2 }, { -2, 6, 1, 2 } };
    const uam_gfx_draw_info d = { .count = 3, .ninputs = 1, .inputs = &half[0][0] };
    const uam_gfx_ins win[] = { OP(MOV, TO_O(0), SRC(I(UAM_GFX_IN_WINDOW))) };
    uam_gfx_program *fp = FP(win, NULL, 0);
    draw(&s, NULL, fp, NULL, &d);
    for (unsigned y = 0; y < 16; y++)
        for (unsigned x = 0; x < 16; x++)
            CHECK(flt(word_at(&s, x, y, 0)) == (float)x + 0.5f && flt(word_at(&s, x, y, 1)) == (float)y + 0.5f &&
                  flt(word_at(&s, x, y, 2)) == 0.75f && fabsf(flt(word_at(&s, x, y, 3)) - 0.5f) < 1e-6f,
                  "window at %u, %u", x, y);
    uam_gfx_program_destroy(fp);

    const uam_gfx_ins face[] = { OP(MOV, TO_O(0), SRC(I(UAM_GFX_IN_FACE))) };
    fp = FP(face, NULL, 0);
    for (uint8_t front = 0; front < 2; front++) {
        s.front = front;        /* `full` runs clockwise with y down */
        draw(&s, NULL, fp, NULL, &d);
        CHECK(flt(word_at(&s, 3, 3, 0)) == (front == UAM_GFX_FRONT_CW ? 1 : -1), "facing, front %u", front);
    }
    uam_gfx_program_destroy(fp);

    /* differences: of x * x and x * y (window), whose difference depends on the block; a
     * triangle that covers one pixel of a block has them too */
    const uam_gfx_ins diff[] = { OP(FLR, TO_T(0), SRC(I(UAM_GFX_IN_WINDOW))),
        OP(MUL, TO_T(0), SRC(T(0), TX(0, 0))),
        OP(DDX, .file = UAM_GFX_FILE_OUTPUT, .mask = 3, SRC(T(0))),
        OP(DDY, .file = UAM_GFX_FILE_OUTPUT, .mask = 12, SRC({ .file = UAM_GFX_FILE_TEMP, .swz = UAM_GFX_SWZ(0, 0, 0, 1) })) };
    fp = FP(diff, NULL, 0);
    for (unsigned small = 0; small < 2; small++) {
        s = target(16, 16, UAM_GFX_RGBA32F, 0);
        /* pixels (6, 4) and, small, no other */
        const float a = small ? -0.25f + 0.03f : -1, b = small ? -0.5f + 0.03f : -1, l = small ? 0.09f : 8;
        const float t[3][4] = { { a, b, 0, 1 }, { a + l, b, 0, 1 }, { a, b + l, 0, 1 } };
        const uam_gfx_counts c = draw(&s, NULL, fp, NULL, &(uam_gfx_draw_info){ .count = 3, .ninputs = 1, .inputs = &t[0][0] });
        CHECK(c.samples == (small ? 1 : 256), "%llu pixels", (unsigned long long)c.samples);
        for (unsigned y = 4; y < 6; y++)
            for (unsigned x = 6; x < 8; x++)
                if (!small || (x == 6 && y == 4))
                    CHECK(flt(word_at(&s, x, y, 0)) == 49 - 36 && flt(word_at(&s, x, y, 1)) == (float)y &&
                          flt(word_at(&s, x, y, 2)) == 0 && flt(word_at(&s, x, y, 3)) == (float)x,
                          "differences at %u, %u: %g %g %g %g", x, y, (double)flt(word_at(&s, x, y, 0)),
                          (double)flt(word_at(&s, x, y, 1)), (double)flt(word_at(&s, x, y, 2)),
                          (double)flt(word_at(&s, x, y, 3)));
    }
    uam_gfx_program_destroy(fp);
}

/* KIL and a depth of the program's own, against the depth test and the counts. */
static void test_depth_and_kil(void)
{
    where = "depth and KIL";
    /* attribute 0's x is below 0 in the left half */
    const float lit[8] = { 0.5f, 0, 0, 0, 2, 0, 0, 0 };
    const uam_gfx_ins kil[] = { SET_CC(I(0)), OP(KIL, WHEN(LT)), OP(MOV, TO_O(0), SRC(L(0))) };
    const uam_gfx_ins own[] = { SET_CC(I(0)), OP(MOV, .file = UAM_GFX_FILE_OUTPUT, .dst = UAM_GFX_OUT_DEPTH, .mask = 1,
                                                 WHEN(LT), SRC(L(1))) };
    uam_gfx_program *k = FP(kil, lit, 2), *o = FP(own, lit, 2);
    uam_gfx_state s = target(8, 8, UAM_GFX_A8R8G8B8, UAM_GFX_D16);
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_GREATER };
    s.clip_z = UAM_GFX_CLIP_Z_SYMMETRIC;        /* z 0 is the depth 0.5: 0x8000 */
    CHECK(draw(&s, NULL, k, NULL, &full_draw).samples == 32, "32 pixels are left");
    CHECK(word_at(&s, 3, 2, 0) == 0 && word_at(&s, 4, 2, 0) == 0x00800000, "colours: %08x %08x",
          word_at(&s, 3, 2, 0), word_at(&s, 4, 2, 0));
    const uint8_t *z = ram + (DEPTH - BASE) + 2 * s.depth.pitch;
    CHECK(!z[6] && !z[7] && z[8] == 0x80 && z[9] == 0, "a killed pixel leaves its depth");
    /* the depth 2 is 1: left passes against 0, right 0x8000 is not above 0x8000 */
    CHECK(draw(&s, NULL, o, NULL, &full_draw).samples == 32, "the program's depth is tested");
    CHECK(z[6] == 0xFF && z[7] == 0xFF && z[8] == 0x80, "and written: %02x%02x", z[6], z[7]);
    /* without a colour target only the depth and the count */
    s = target(8, 8, 0, UAM_GFX_D16);
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_GREATER };
    CHECK(draw(&s, NULL, k, NULL, &full_draw).samples == 32 && !z[7] && z[8] == 0x80, "depth alone");
    uam_gfx_program_destroy(k);
    uam_gfx_program_destroy(o);
    /* a run that does not end is counted: 4 blocks, 3 vertices */
    static const float thousand[4] = { 1000, 0, 0, 0 };
    const uam_gfx_ins nest[] = { OP(LOOP, SRC(L(0))), OP(LOOP, SRC(L(0))), OP(LOOP, SRC(L(0))),
                                 OP(ENDLOOP), OP(ENDLOOP), OP(ENDLOOP) };
    const uam_gfx_ins forever[] = { OP(MOV, TO_O(0), SRC(I(0))), OP(BRA, .jump = 1) };
    uam_gfx_program *fp = FP(nest, thousand, 1), *vp = VP(forever, NULL, 0);
    s = target(4, 4, UAM_GFX_A8R8G8B8, 0);
    CHECK(draw(&s, vp, fp, NULL, &full_draw).stopped == 7, "stopped runs");
    uam_gfx_program_destroy(fp);
    uam_gfx_program_destroy(vp);
}

/* ---- vertex streams ---------------------------------------------------------------------------------------------- */

static void put_word(uint64_t addr, uint32_t v, unsigned size, unsigned endian)
{
    for (unsigned i = 0; i < size; i++)
        ram[addr - BASE + i] = (uint8_t)(v >> 8 * (endian == UAM_ACC_BE ? size - 1 - i : i));
}

/* What input 1 is for the draw's vertices, seen through a flat attribute. */
static void stream_value(const uam_gfx_stream *t, const uam_gfx_draw_info *extra, float got[4])
{
    static uam_gfx_state s;
    s = (uam_gfx_state){ .ncolor = 1, .flat = 1, .viewport = { 0, 0, 4, 4, 0, 1 },
        .color[0] = { .addr = BASE, .w = 4, .h = 4, .pitch = 64, .format = UAM_GFX_RGBA32F, .endian = UAM_ACC_LE } };
    s.stream[1] = *t;
    const float pos[12] = { -1, -1, 0, 1, 3, -1, 0, 1, -1, 3, 0, 1 };
    uam_gfx_draw_info d = { .count = 3, .ninputs = 1, .inputs = pos };
    if (extra) {
        d.first = extra->first;
        d.instance = extra->instance;
    }
    draw(&s, NULL, NULL, NULL, &d);
    for (unsigned c = 0; c < 4; c++)
        got[c] = flt(word_at(&s, 1, 1, c));
}

static void test_streams(void)
{
    where = "streams";
    memset(ram, 0, sizeof ram);
    static const struct { uint8_t type, size; uint32_t w[4]; float want[4]; } types[] = {
        { UAM_GFX_V_F32, 4, { ONE, 0xC0000000, 0x3F000000, 0x42C80000 }, { 1, -2, 0.5f, 100 } },
        { UAM_GFX_V_F16, 2, { 0x3C00, 0xC000, 0x3800, 0x0001 }, { 1, -2, 0.5f, 0x1p-24f } },
        { UAM_GFX_V_SNORM16, 2, { 0x7FFF, 0x8000, 0x8001, 0x4000 }, { 1, -1, -1, 0x1.0002p-1f } },
        { UAM_GFX_V_SINT16, 2, { 0x7FFF, 0x8000, 0xFFFF, 3 }, { 32767, -32768, -1, 3 } },
        { UAM_GFX_V_UNORM8, 1, { 0, 255, 128, 1 }, { 0, 1, 0x1.010102p-1f, 0x1.010102p-8f } },
        { UAM_GFX_V_UINT8, 1, { 0, 255, 128, 1 }, { 0, 255, 128, 1 } },
    };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(types); i++)
        for (uint8_t n = 1; n <= 4; n++)
            for (unsigned be = 0; be < 2; be++) {
                /* vertex 2, the provoking one, of a stream with a gap between elements */
                uam_gfx_stream t = { .addr = VERTS + 3, .stride = 20, .type = types[i].type, .ncomp = n,
                                     .endian = be ? UAM_ACC_BE : UAM_ACC_LE };
                for (unsigned c = 0; c < 4; c++)
                    put_word(t.addr + 40 + c * types[i].size, types[i].w[c], types[i].size, t.endian);
                float got[4];
                stream_value(&t, NULL, got);
                for (unsigned c = 0; c < 4; c++) {
                    const float want = c < n ? types[i].want[c] : c == 3 ? 1.0f : 0.0f;
                    CHECK(bits(got[c]) == bits(want), "type %u, %u components, %s: %u is %.9g, want %.9g", types[i].type,
                          n, be ? "BE" : "LE", c, (double)got[c], (double)want);
                }
            }
    float got[4];
    /* x 1023, y -1024 (not below -1), z -511: a word 100 0000 001 | 100 0000 0000 | 011 1111 1111 */
    uam_gfx_stream t = { .addr = VERTS, .stride = 0, .type = UAM_GFX_V_SNORM_10_11_11, .ncomp = 3, .endian = UAM_ACC_BE };
    put_word(VERTS, 0x201u << 22 | 0x400u << 11 | 0x3FF, 4, UAM_ACC_BE);
    stream_value(&t, NULL, got);
    CHECK(got[0] == 1 && got[1] == -1 && got[2] == -1 && got[3] == 1, "packed: %g %g %g %g", (double)got[0],
          (double)got[1], (double)got[2], (double)got[3]);
    /* the first vertex; an element for so many instances */
    for (uint32_t i = 0; i < 64; i++)
        put_word(VERTS + 4 * i, i, 2, UAM_ACC_LE);
    t = (uam_gfx_stream){ .addr = VERTS, .stride = 4, .type = UAM_GFX_V_SINT16, .ncomp = 1, .endian = UAM_ACC_LE };
    stream_value(&t, &(uam_gfx_draw_info){ .first = 30 }, got);
    CHECK(got[0] == 32, "first: %g", (double)got[0]);
    t.divisor = 3;
    stream_value(&t, &(uam_gfx_draw_info){ .first = 30, .instance = 17 }, got);
    CHECK(got[0] == 5, "divisor: %g", (double)got[0]);
    /* an address goes round at 2^64 */
    t.divisor = 0;
    t.stride = 0x80000000u;
    t.addr = VERTS + 8 - 2 * UINT64_C(0x80000000);
    stream_value(&(uam_gfx_stream){ .addr = VERTS + 8 - 7 * UINT64_C(0xFFFFFFFF), .stride = 0xFFFFFFFF, .divisor = 1,
                                    .type = UAM_GFX_V_SINT16, .ncomp = 1, .endian = UAM_ACC_LE },
                 &(uam_gfx_draw_info){ .instance = 7 }, got);
    CHECK(got[0] == 2, "modulo 2^64: %g", (double)got[0]);

    /* a strip reads each vertex once, a failed one gives zeros */
    uam_gfx_state s = target(4, 4, UAM_GFX_RGBA32F, 0);
    s.flat = 1;
    s.stream[1] = (uam_gfx_stream){ .addr = VERTS, .stride = 4, .type = UAM_GFX_V_UINT8, .ncomp = 4, .endian = UAM_ACC_LE };
    memset(ram + (VERTS - BASE), 9, 64);
    bad_lo = VERTS + 8;
    bad_hi = VERTS + 12;
    uam_gfx_counts c;
    CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &full_draw, &c) == UAM_ERR_FAULT && c.faults == 1 &&
          c.fault_addr == VERTS + 8 && c.samples == 16, "a stream's fault");
    CHECK(word_at(&s, 0, 0, 0) == 0 && word_at(&s, 0, 0, 3) == 0, "zeros");
    bad_lo = bad_hi = 0;

    /* refused, with nothing touched */
#define BAD(what) do {                                                                              \
        s = target(4, 4, UAM_GFX_RGBA32F, 0);                                                       \
        s.stream[15] = (uam_gfx_stream){ .addr = VERTS, .type = UAM_GFX_V_F32, .ncomp = 4,          \
                                         .endian = UAM_ACC_LE };                                    \
        uam_gfx_stream *q = &s.stream[15];                                                          \
        what;                                                                                       \
        CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &full_draw, NULL) == UAM_ERR_INVALID &&         \
              word_at(&s, 0, 0, 3) == 0, "stream: " #what);                                         \
    } while (0)
    BAD(q->type = 8);
    BAD(q->type = 255);
    BAD(q->ncomp = 0);
    BAD(q->ncomp = 5);
    BAD(q->endian = 0);
    BAD(q->type = UAM_GFX_V_SNORM_10_11_11);
    CHECK(uam_gfx_draw(G, &s, NULL, NULL, NULL, &(uam_gfx_draw_info){ .count = 3 }, NULL) == UAM_ERR_INVALID,
          "nothing gives the position");
}

/* ---- random programs -------------------------------------------------------------------------------------------------- */

typedef struct gen {
    unsigned stage;
    bool     diffs;                 /* DDX, DDY may be used */
    uam_gfx_ins ins[200];
    unsigned n;
    unsigned calls[8], ncalls;      /* CALLs, their targets not known yet */
} gen;
#define GEN_LITS 8

static uam_gfx_src gen_src(const gen *g)
{
    uam_gfx_src s = { .swz = (uint8_t)(below(3) ? UAM_GFX_XYZW : rnd()), .abs = !below(8), .neg = !below(5) };
    switch (below(10)) {
    case 0: s.file = UAM_GFX_FILE_LITERAL; s.index = (uint16_t)below(GEN_LITS); break;
    case 1: s.file = UAM_GFX_FILE_CONST; s.index = (uint16_t)below(10); break;
    case 2: s.file = UAM_GFX_FILE_ADDR; s.index = (uint16_t)below(2); break;
    case 3: s.file = UAM_GFX_FILE_CONST; s.index = (uint16_t)below(8); s.rel = (uint8_t)(1 + below(8)); break;
    case 4: case 5: s.file = UAM_GFX_FILE_INPUT;
        s.index = (uint16_t)(g->stage == VERTEX ? below(2) : below(2) * 16); break;
    default: s.file = UAM_GFX_FILE_TEMP; s.index = (uint16_t)below(4); break;
    }
    return s;
}
static uam_gfx_ins *gen_add(gen *g, uint8_t op)
{
    g->ins[g->n] = (uam_gfx_ins){ .op = op };
    return &g->ins[g->n++];
}
static void gen_cond(uam_gfx_ins *in)
{
    in->cc_test = (uint8_t)(1 + below(6));
    in->cc_reg = (uint8_t)below(2);
    in->cc_swz = (uint8_t)rnd();
}
static void gen_block(gen *g, unsigned depth, unsigned loops, unsigned len)
{
    static const uint8_t nsrc[] = {     /* from MOV to PK, UP */
        1, 2, 2, 3, 2, 2, 1, 1, 2, 3, 2, 2, 2, 2, 1, 1, 1, 1, 1, 1, 2, 1, 1, 2, 2, 2, 2, 2, 2, 3, 1, 1,
        1, 1, 1, 1, 3, 1, 1, 1, 1, 1, 1, 1, 1 };
    for (unsigned i = 0; i < len && g->n < 150; i++) {
        const unsigned pick = below(40);
        if (pick < 5 && depth < 4) {
            gen_cond(gen_add(g, UAM_GFX_OP_IF));
            gen_block(g, depth + 1, loops, 1 + below(5));
            if (below(2)) {
                gen_add(g, UAM_GFX_OP_ELSE);
                gen_block(g, depth + 1, loops, 1 + below(5));
            }
            gen_add(g, UAM_GFX_OP_ENDIF);
        } else if (pick < 8 && depth < 4 && loops < 2) {
            uam_gfx_ins *in = gen_add(g, UAM_GFX_OP_LOOP);
            in->src[0] = (uam_gfx_src){ .file = UAM_GFX_FILE_LITERAL, .index = 0, .swz = (uint8_t)rnd() };
            if (below(2)) {
                in->file = UAM_GFX_FILE_ADDR;
                in->dst = (uint16_t)below(2);
                in->mask = (uint8_t)below(16);
            }
            gen_block(g, depth + 1, loops + 1, 1 + below(6));
            gen_add(g, UAM_GFX_OP_ENDLOOP);
        } else if (pick == 8 && loops) {
            gen_cond(gen_add(g, UAM_GFX_OP_BRK));
        } else if (pick == 9) {
            gen_cond(gen_add(g, UAM_GFX_OP_RET));
        } else if (pick == 10 && g->stage == FRAGMENT) {
            if (!below(3))
                gen_cond(gen_add(g, UAM_GFX_OP_KIL));
        } else if (pick == 11 && g->ncalls < 8) {
            g->calls[g->ncalls++] = g->n;
            gen_cond(gen_add(g, UAM_GFX_OP_CALL));
        } else if (pick == 12 && depth && !below(3)) {
            gen_add(g, UAM_GFX_OP_END);
        } else {
            uint8_t op;
            do
                op = (uint8_t)(UAM_GFX_OP_MOV + below(UAM_GFX_OP_IF - UAM_GFX_OP_MOV));
            while ((!g->diffs && (op == UAM_GFX_OP_DDX || op == UAM_GFX_OP_DDY)) ||
                   (g->stage == VERTEX && op == UAM_GFX_OP_TXB));
            uam_gfx_ins *in = gen_add(g, op);
            for (unsigned k = 0; k < nsrc[op - 1]; k++)
                in->src[k] = gen_src(g);
            const bool pk = op >= UAM_GFX_OP_PK2H && !((op - UAM_GFX_OP_PK2H) & 1);
            if (!pk && !below(4)) {
                in->scale = (int8_t)((int)below(7) - 3);
                in->sat = !below(3);
                in->prec = (uint8_t)below(3);
            }
            in->mask = (uint8_t)(below(3) ? 15 : below(16));
            const unsigned to = below(12);
            in->file = to == 0 ? UAM_GFX_FILE_NONE : to == 1 ? UAM_GFX_FILE_ADDR
                     : to < 4 ? UAM_GFX_FILE_OUTPUT : UAM_GFX_FILE_TEMP;
            in->dst = (uint16_t)(to == 0 || (to > 1 && to < 4) ? 0 : to == 1 ? below(2) : below(4));
            in->cc_write = (uint8_t)(!to || !below(4) ? 1 + below(2) : 0);
            if (!below(4))
                gen_cond(in);
        }
    }
}
static float gen_value(void)
{
    static const uint32_t edge[] = { 0, NEG0, INF_, NINF, QNAN, SNAN, DEN, 0x7F7FFFFF, ONE, 0xBF800000 };
    switch (below(6)) {
    case 0:  return flt(rnd());
    case 1:  return flt(edge[below(UAM_ARRAY_LEN(edge))]);
    default: return (float)((int)below(4001) - 2000) / 256;
    }
}

/* A program of the generator, its constants and literals; every one is accepted. */
static float gen_k[10 * 4];
static uam_gfx_program *gen_program(unsigned stage, bool diffs)
{
    static gen g;
    memset(&g, 0, sizeof g);
    g.stage = stage;
    g.diffs = diffs;
    gen_block(&g, 0, 0, 4 + below(20));
    *gen_add(&g, UAM_GFX_OP_MOV) = (uam_gfx_ins)OP(MOV, TO_O(0), .cc_test = (uint8_t)below(7), SRC(T(0)));
    gen_add(&g, UAM_GFX_OP_END);
    const unsigned main_calls = g.ncalls;
    unsigned subs[2];
    for (unsigned i = 0; i < 2; i++) {
        subs[i] = g.n;
        gen_block(&g, 0, 0, 1 + below(5));
        gen_add(&g, UAM_GFX_OP_RET);
    }
    /* main calls either; the first calls the second, and the second itself */
    for (unsigned i = 0; i < g.ncalls; i++)
        g.ins[g.calls[i]].jump = (uint16_t)subs[i < main_calls ? below(2) : 1];
    float lits[GEN_LITS * 4];
    for (unsigned i = 0; i < GEN_LITS * 4; i++)
        lits[i] = i < 4 ? (float)below(5) : gen_value();
    for (unsigned i = 0; i < UAM_ARRAY_LEN(gen_k); i++)
        gen_k[i] = gen_value();
    return make(stage, g.ins, g.n, lits, GEN_LITS);
}

/* Each pixel of a draw is what its program computes for its inputs alone: the pixels of a block
 * go different ways and do not see each other. Returns a hash of all that was computed. */
static uint64_t test_random(bool check)
{
    where = "random programs";
    uint64_t h = HASH0;
    unsigned stopped = 0, killed = 0, plain = 0;
    static float in[8][8][17][4];
    memset(in, 0, sizeof in);
    uam_gfx_state s = target(8, 8, UAM_GFX_RGBA32F, 0);
    for (unsigned k = 0; k < 17; k += 16) {     /* what each pixel's inputs are */
        const uam_gfx_ins see[] = { OP(MOV, TO_O(0), SRC(I((uint16_t)k))) };
        uam_gfx_program *p = FP(see, NULL, 0);
        draw(&s, NULL, p, NULL, &full_draw);
        for (unsigned i = 0; i < 256; i++)
            in[i / 32][i / 4 % 8][k][i % 4] = flt(word_at(&s, i / 4 % 8, i / 32, i % 4));
        uam_gfx_program_destroy(p);
    }
    /* inputs an address register may reach */
    for (unsigned i = 0; i < 64; i++)
        for (unsigned k = 1; k < 16; k++)
            in[i / 8][i % 8][k][3] = 1;
    rng = 0x452821E638D01377u;
    for (unsigned round = 0; round < 6000; round++) {
        const bool diffs = round % 3 == 2;
        uam_gfx_program *p = gen_program(FRAGMENT, diffs);
        const uam_gfx_consts k = { .fragment = gen_k, .nfragment = 10 };
        memset(ram, 0xEE, 8 * 8 * 16);
        const uam_gfx_counts c = draw(&s, NULL, p, &k, &full_draw);
        h = hash(h, ram, 8 * 8 * 16);
        stopped += c.stopped != 0;
        for (unsigned i = 0; check && !diffs && !c.stopped && i < 64; i++) {
            const unsigned flags = uam_gfx_program_run(p, &k, &in[i / 8][i % 8][0][0], 17, out);
            const bool gone = flags & UAM_GFX_RUN_KILLED;
            killed += gone;
            plain += !gone;
            for (unsigned e = 0; e < 4; e++) {
                const uint32_t got = word_at(&s, i % 8, i / 8, e);
                const uint32_t want = gone ? 0xEEEEEEEE : out[0][e] != out[0][e] ? NAN_ : bits(out[0][e]);
                CHECK(got == want, "round %u, pixel %u, component %u: %08x in the draw, %08x alone", round, i, e, got, want);
            }
        }
        uam_gfx_program_destroy(p);

        p = gen_program(VERTEX, false);
        float v[8];
        for (unsigned i = 0; i < 8; i++)
            v[i] = gen_value();
        const unsigned flags = uam_gfx_program_run(p, &(uam_gfx_consts){ .vertex = gen_k, .nvertex = 10 }, v, 2, out);
        h = hash(h, &flags, sizeof flags);
        h = hash(h, out, sizeof out);
        uam_gfx_program_destroy(p);
    }
    if (check) {
        CHECK(stopped < 3000 && killed > 1000 && plain > 100000, "the programs test little: %u stopped, %u killed, %u not",
              stopped, killed, plain);
        printf("random programs: %u of 6000 stopped, %u pixels killed, %u compared\n", stopped, killed, plain);
    }
    return h;
}

/* Words with no meaning, and good programs with some changed: the checker answers, and what
 * it takes runs to an end inside its registers. */
static void test_hostile(void)
{
    where = "hostile programs";
    rng = 0xBE5466CF34E90C6Cu;
    unsigned taken = 0, stopped = 0;
    static uam_gfx_ins ins[64];
    static float lits[16];
    uam_gfx_state s = target(4, 4, UAM_GFX_A8R8G8B8, UAM_GFX_D16);
    for (unsigned round = 0; round < 400000; round++) {
        const uint8_t stage = (uint8_t)(round & 1);
        unsigned n = 1 + below(12);
        if (round % 4 < 2) {        /* bytes, most of them small so that some pass */
            const unsigned small = below(3);
            uint8_t *b = (uint8_t *)ins;
            for (unsigned i = 0; i < n * sizeof ins[0]; i++)
                b[i] = (uint8_t)(small == 0 ? rnd() : below(8) ? 0 : below(small == 1 ? 64 : 8));
        } else {                    /* flow of any kind and moves, then some fields of any value */
            for (unsigned i = 0; i < n; i++) {
                ins[i] = below(3) ? (uam_gfx_ins)OP(ADD, TO_T(1), .cc_write = 1, SRC(T(1), I(0)))
                                  : (uam_gfx_ins){ .op = (uint8_t)(UAM_GFX_OP_IF + below(10)) };
                if (ins[i].op == UAM_GFX_OP_LOOP)
                    ins[i].src[0] = (uam_gfx_src)L(0);
                if (ins[i].op == UAM_GFX_OP_BRA || ins[i].op == UAM_GFX_OP_CALL)
                    ins[i].jump = (uint16_t)below(n + 1);
                if (ins[i].op >= UAM_GFX_OP_BRK || ins[i].op == UAM_GFX_OP_IF)
                    gen_cond(&ins[i]);
                if (!below(12))
                    ((uint8_t *)&ins[i])[below(sizeof ins[0])] = (uint8_t)rnd();
            }
        }
        for (unsigned i = 0; i < 16; i++)
            lits[i] = gen_value();
        const uam_gfx_code c = { .stage = stage, .nins = n, .nlits = below(5), .ins = ins, .lits = lits };
        char why[80];
        memset(why, 'x', sizeof why);
        const uam_status st = uam_gfx_program_check(&c, why, sizeof why);
        uam_gfx_program *p = uam_gfx_program_create(&c, NULL, 0);
        CHECK((st == UAM_OK) == (p != NULL) && memchr(why, 0, sizeof why) && (st == UAM_OK) == !why[0], "round %u: %d", round, st);
        if (!p)
            continue;
        taken++;
        float in[8];
        for (unsigned i = 0; i < 8; i++)
            in[i] = gen_value();
        const uam_gfx_consts k = { .vertex = lits, .fragment = lits, .nvertex = 4, .nfragment = 4 };
        stopped += uam_gfx_program_run(p, &k, in, 2, out) >> 1;
        if (taken % 8 == 0)
            draw(&s, stage ? NULL : p, stage ? p : NULL, &k, &full_draw);
        uam_gfx_program_destroy(p);
    }
    printf("hostile programs: %u of 400000 taken, %u stopped\n", taken, stopped);
    CHECK(taken > 20000 && stopped > 10, "the programs test little");
}

/* ---- the scene --------------------------------------------------------------------------------------------------------------- */

/* A torus whose vertices are two angles as 16-bit integers: the vertex program places them,
 * turns, projects and lights them; the fragment program paints bands, cuts holes and darkens
 * steep places by the differences. */
#define RINGS 48
#define SIDES 24
static uam_gfx_state scene_lit(void)
{
    uam_gfx_state s = target(256, 192, UAM_GFX_A8R8G8B8, UAM_GFX_D24S8);
    s.viewport.y = 192;
    s.viewport.h = -192;
    s.clip_z = UAM_GFX_CLIP_Z_ZERO;
    s.depth_test = (uam_gfx_depth){ 1, 1, UAM_GFX_LESS };
    const float back[4] = { 0.1f, 0.12f, 0.2f, 1 };
    CHECK(uam_gfx_clear(G, &s, UAM_GFX_CLEAR_COLOR(0) | UAM_GFX_CLEAR_DEPTH, back, 0xFFFFFFFF) == UAM_OK, "clear");

    uint64_t a = VERTS;
    unsigned n = 0;
    for (unsigned r = 0; r < RINGS; r++)
        for (unsigned d = 0; d < SIDES; d++) {
            static const uint8_t q[6][2] = { { 0, 0 }, { 1, 0 }, { 1, 1 }, { 0, 0 }, { 1, 1 }, { 0, 1 } };
            for (unsigned i = 0; i < 6; i++, n++, a += 4) {
                put_word(a, r + q[i][0], 2, UAM_ACC_BE);
                put_word(a + 2, d + q[i][1], 2, UAM_ACC_BE);
            }
        }
    s.stream[3] = (uam_gfx_stream){ .addr = VERTS, .stride = 4, .type = UAM_GFX_V_SINT16, .ncomp = 2, .endian = UAM_ACC_BE };

    /* c0: angle steps, radii; c1..c3: a rotation; c4: projection; c5: light, shininess */
    static const float vk[6 * 4] = {
        0x1.0c1524p-3f, 0x1.0c1524p-2f, 1.0f, 0.42f,
        0.8f, 0.0f, 0.6f, 0.0f,
        0.36f, 0.8f, -0.48f, 0.0f,
        -0.48f, 0.6f, 0.64f, 3.2f,
        1.5f, 2.0f, 1.1f, -1.1f,
        0.36f, 0.48f, -0.8f, 20.0f };
    const uam_gfx_ins vs[] = {
        OP(MUL, .file = UAM_GFX_FILE_TEMP, .dst = 0, .mask = 3, SRC(I(3), C(0))),
        OP(COS, .file = UAM_GFX_FILE_TEMP, .dst = 1, .mask = 1, SRC(TX(0, 0))),
        OP(SIN, .file = UAM_GFX_FILE_TEMP, .dst = 1, .mask = 2, SRC(TX(0, 0))),
        OP(COS, .file = UAM_GFX_FILE_TEMP, .dst = 2, .mask = 3, SRC(TX(0, 1))),
        OP(SIN, .file = UAM_GFX_FILE_TEMP, .dst = 2, .mask = 4, SRC(TX(0, 1))),
        OP(MOV, .file = UAM_GFX_FILE_TEMP, .dst = 1, .mask = 4, SRC(LX(0, 0))),
        OP(MUL, .file = UAM_GFX_FILE_TEMP, .dst = 2, .mask = 7, SRC(T(2), T(1))),       /* the normal */
        OP(MAD, .file = UAM_GFX_FILE_TEMP, .dst = 3, .mask = 3, SRC(T(2), CX(0, 3), T(1))),
        OP(MUL, .file = UAM_GFX_FILE_TEMP, .dst = 3, .mask = 4, SRC(T(2), CX(0, 3))),
        OP(MOV, .file = UAM_GFX_FILE_TEMP, .dst = 3, .mask = 8, SRC(LX(0, 0))),
        /* the normal turned, the place turned and moved */
        OP(DP3, .file = UAM_GFX_FILE_TEMP, .dst = 4, .mask = 1, SRC(T(2), C(1))),
        OP(DP3, .file = UAM_GFX_FILE_TEMP, .dst = 4, .mask = 2, SRC(T(2), C(2))),
        OP(DP3, .file = UAM_GFX_FILE_TEMP, .dst = 4, .mask = 4, SRC(T(2), C(3))),
        OP(DP4, .file = UAM_GFX_FILE_TEMP, .dst = 5, .mask = 1, SRC(T(3), C(1))),
        OP(DP4, .file = UAM_GFX_FILE_TEMP, .dst = 5, .mask = 2, SRC(T(3), C(2))),
        OP(DP4, .file = UAM_GFX_FILE_TEMP, .dst = 5, .mask = 4, SRC(T(3), C(3))),
        OP(MOV, .file = UAM_GFX_FILE_TEMP, .dst = 5, .mask = 8, SRC(LX(0, 0))),
        OP(MUL, .file = UAM_GFX_FILE_OUTPUT, .dst = 0, .mask = 3, SRC(T(5), C(4))),
        OP(MAD, .file = UAM_GFX_FILE_OUTPUT, .dst = 0, .mask = 4, SRC(T(5), C(4), CX(4, 3))),
        OP(MOV, .file = UAM_GFX_FILE_OUTPUT, .dst = 0, .mask = 8, SRC(TX(5, 2))),
        OP(NRM, .file = UAM_GFX_FILE_TEMP, .dst = 4, .mask = 7, SRC(T(4))),
        OP(DP3, .file = UAM_GFX_FILE_TEMP, .dst = 6, .mask = 3, SRC(T(4), C(5))),
        OP(MOV, .file = UAM_GFX_FILE_TEMP, .dst = 6, .mask = 8, SRC(CX(5, 3))),
        OP(LIT, TO_O(1), SRC(T(6))),
        OP(MOV, .file = UAM_GFX_FILE_OUTPUT, .dst = 2, .mask = 3, SRC(I(3))),
    };
    const float fk[3 * 4] = { 0.85f, 0.5f, 0.2f, 1.0f, 0.15f, 0.45f, 0.75f, 1.0f, 0.25f, 0.5f, 0.35f, 2.0f };
    const float unit[4] = { 1, 0, 0, 0 };
    const float lit[2 * 4] = { 0, 0, 0.12f, 0, 0.5f, 0.2f, 0.8f, 0.25f };
    const uam_gfx_ins fs[] = {
        OP(MUL, .file = UAM_GFX_FILE_TEMP, .dst = 0, .mask = 3, SRC(I(1), CX(2, 0))),
        OP(FRC, .file = UAM_GFX_FILE_TEMP, .dst = 1, .mask = 3, SRC(T(0))),
        /* holes: a corner of each patch */
        OP(ADD, .file = UAM_GFX_FILE_TEMP, .dst = 2, .mask = 3, SRC(T(1), { .file = UAM_GFX_FILE_CONST, .index = 2,
                                                                     .swz = UAM_GFX_SWZ(1, 1, 1, 1), .neg = 1 })),
        OP(DP2, .mask = 1, .file = UAM_GFX_FILE_TEMP, .dst = 2, SRC(T(2), T(2))),
        OP(SLT, .mask = 1, .cc_write = 1, SRC(T(2), LX(0, 2))),
        OP(IF, .cc_test = UAM_GFX_CC_NE), OP(SLT, .mask = 1, .cc_write = 2, SRC(TX(0, 1), LX(1, 1))),
        OP(KIL, .cc_test = UAM_GFX_CC_EQ, .cc_reg = 1), OP(ENDIF),
        /* bands */
        OP(SGE, .file = UAM_GFX_FILE_TEMP, .dst = 3, .mask = 15, SRC(TX(1, 0), LX(1, 0))),
        OP(LRP, TO_T(3), SRC(T(3), C(0), C(1))),
        OP(MAD, TO_T(4), SRC(IX(0, 1), LX(1, 2), LX(1, 3))),
        OP(MUL, TO_T(3), SRC(T(3), T(4))),
        OP(ADD, TO_T(3), SRC(T(3), IX(0, 2))),
        OP(DDX, .file = UAM_GFX_FILE_TEMP, .dst = 5, .mask = 1, SRC(IX(1, 1))),
        OP(DDY, .file = UAM_GFX_FILE_TEMP, .dst = 5, .mask = 2, SRC(IX(1, 1))),
        OP(DP2, .file = UAM_GFX_FILE_TEMP, .dst = 5, .mask = 15, .sat = 1, SRC(T(5), T(5))),
        OP(MAD, .file = UAM_GFX_FILE_OUTPUT, .dst = 0, .mask = 7, .sat = 1, .prec = UAM_GFX_PREC_F16,
           SRC(T(3), { .file = UAM_GFX_FILE_TEMP, .index = 5, .swz = 0, .neg = 1 }, T(3))),
    };
    uam_gfx_program *vp = VP(vs, unit, 1), *fp = FP(fs, lit, 2);
    const uam_gfx_consts k = { .vertex = vk, .nvertex = 6, .fragment = fk, .nfragment = 3 };
    const uam_gfx_counts c = draw(&s, vp, fp, &k, &(uam_gfx_draw_info){ .count = n });
    CHECK(c.samples > 10000 && !c.stopped, "%llu pixels", (unsigned long long)c.samples);
    uam_gfx_program_destroy(vp);
    uam_gfx_program_destroy(fp);
    return s;
}

/* ---- the golden file --------------------------------------------------------------------------------------------------------- */

static void golden_text(char *buf, size_t n)
{
    const uint64_t random = test_random(false);
    const uam_gfx_state s = scene_lit();
    snprintf(buf, n, "lit %016llx %016llx\nrandom %016llx\n", (unsigned long long)surface_hash(&s.color[0]),
             (unsigned long long)surface_hash(&s.depth), (unsigned long long)random);
}

static void check_golden(const char *path)
{
    where = "golden";
    char got[256], want[256] = "", line[256];
    golden_text(got, sizeof got);
    FILE *fp = fopen(path, "r");
    CHECK(fp != NULL, "open %s", path);
    if (!fp)
        return;
    while (fgets(line, sizeof line, fp))
        if (line[0] != '#')
            snprintf(want + strlen(want), sizeof want - strlen(want), "%s", line);
    fclose(fp);
    CHECK(!strcmp(got, want), "got\n%sgolden\n%s(how to read this: top of tests/unit/test_gfx.c)", got, want);
}

static int write_golden(const char *path)
{
    char text[256];
    golden_text(text, sizeof text);
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        return 1;
    }
    fprintf(fp, "# test_gfx_ir: the scene's colour and depth surfaces; what the random programs computed\n%s", text);
    return fclose(fp) ? 1 : 0;
}

static int write_ppm(const char *dir)
{
    static uint32_t px[256 * 192];
    const uam_gfx_state s = scene_lit();
    char path[4096];
    snprintf(path, sizeof path, "%s/lit.ppm", dir);
    FILE *fp = fopen(path, "wb");
    if (!fp || uam_gfx_read(G, &s.color[0], NULL, px, 256 * 4) != UAM_OK) {
        perror(path);
        return 1;
    }
    fprintf(fp, "P6\n256 192\n255\n");
    for (unsigned k = 0; k < 256 * 192; k++) {
        const uint8_t b[3] = { (uint8_t)(px[k] >> 16), (uint8_t)(px[k] >> 8), (uint8_t)px[k] };
        fwrite(b, 1, 3, fp);
    }
    return fclose(fp) ? 1 : 0;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc < 2 || argc > 3 || (argc == 3) != (argv[1][0] == '-')) {
        fprintf(stderr, "usage: test_gfx_ir GOLDEN | --write FILE | --ppm DIR\n");
        return 2;
    }
    G = uam_gfx_create(&(uam_gfx_mem){ mem_read, mem_write, NULL });
    if (!G)
        return 1;
    if (argc == 3) {
        const int rc = !strcmp(argv[1], "--write") ? write_golden(argv[2])
                     : !strcmp(argv[1], "--ppm") ? write_ppm(argv[2]) : 2;
        uam_gfx_destroy(G);
        return rc || n_failed;
    }
    test_checker();
    test_ops();
    test_operands();
    test_functions();
    test_flow();
    test_as_fixed();
    test_pixels();
    test_depth_and_kil();
    test_streams();
    test_random(true);
    test_hostile();
    check_golden(argv[1]);
    uam_gfx_destroy(G);
    printf("test_gfx_ir: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
