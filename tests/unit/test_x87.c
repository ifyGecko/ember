/*
 * test_x87.c - The x87 floating-point unit (isa/x86/x86_x87.c, through the X86_H_X87 helper)
 * pinned per instruction form, rounding control, precision control and environment: the
 * same registers, control, status and tag words, pointers, RFLAGS, RAX, memory, status and
 * pending exception on every host and in every build.
 *
 * Every form the helper has runs: the arithmetic (FADD FMUL FSUB FSUBR FDIV FDIVR) with
 * ST(0) and ST(i) either way, popping, and with m32fp, m64fp, m32int and m16int operands;
 * the compares (FCOM FCOMP FCOMPP FUCOM FUCOMP FUCOMPP FICOM FICOMP, FCOMI FUCOMI and their
 * popping forms, FTST, FXAM); FSQRT FRNDINT FSCALE FXTRACT FPREM FPREM1 FABS FCHS; the loads
 * and stores of every memory format (FLD FST FSTP of m32fp, m64fp, m80fp; FILD FIST FISTP
 * FISTTP of m16int, m32int, m64int); the seven constants; FLD/FST/FSTP ST(i), FXCH, FFREE,
 * FFREEP, FINCSTP, FDECSTP, FNOP, FCMOVcc; FNSTSW, FNSTCW, FLDCW, FNCLEX, FNINIT,
 * FENI/FDISI/FSETPM, FNSTENV, FLDENV, FNSAVE, FRSTOR; the encodings it refuses (FBLD and
 * FBSTP among them); and CR0.TS/EM (#NM). The transcendentals (F2XM1 FYL2X FPTAN FPATAN
 * FYL2XP1 FSIN FCOS FSINCOS) are pinned in groups of their own, under the "tr-" names:
 * they compute on the host's long double, so their groups are checked only where that is
 * the x87 format (x86-64) and skipped elsewhere.
 *
 * Operands: the edges of the 80-bit format (zeros, denormals, pseudo-denormals, unnormals,
 * pseudo-NaNs, pseudo-infinities, infinities, quiet and signalling NaNs with payloads, both
 * signs, the boundaries of the binary32 and binary64 ranges and of the integer formats), in
 * every ordered pair, binary32, binary64 and integer edges for the memory forms, a
 * fixed-seed random set, and cases built where results are hardest to get right (sums and
 * products that tie at 24, 53 and 64 bits, cancellation, overflow and underflow at each
 * precision and for each store, FPREM exponent gaps around 63, FSCALE counts at the ends of
 * the range). Environments:
 *
 *   clear     every exception masked, no flag set, the operands valid, ST(7) empty
 *   sticky    the same with random flags and condition codes already set
 *   unmasked  a nonzero subset of the six masks clear, random flags half the time
 *   empty     ST(0) empty, the other registers' tags random (stack underflow)
 *   full      every register valid (stack overflow)
 *
 * The forms that round (arithmetic, FSQRT, FRNDINT, FSCALE, the m32fp/m64fp and integer
 * stores, the constants, the transcendentals) have a group per FCW.RC (rn rd ru rz) and
 * FCW.PC (s r d e: single, reserved, double, extended); the others one group per
 * environment, each case taking RC and PC at random ("any"). The cases of one group hash
 * to one line of tests/unit/x87_golden.txt; the operands, registers and environment bits of
 * a case do not depend on RC and PC, so two groups' dumps line up case by case. The empty
 * and full environments run every eighth case. Every case also checks that the helper
 * changes nothing in the register file but FCW, FSW, FTW, RAX (FNSTSW AX) and RFLAGS (the
 * FCOMI forms), and nothing in the hart's state but the x87 registers and pointers and the
 * pending exception.
 *
 *   test_x87 GOLDEN              check against the golden file
 *   test_x87 --write FILE        write the hashes (a new golden file; by hand only)
 *   test_x87 --dump FILE [FORM]  write every case, one per line (or only FORM's)
 *   test_x87 --time [FORM]       ns per helper call over each group's cases
 *
 * Integer arithmetic only: the test uses no floating point of the host, so nothing in it
 * depends on the host's rounding or flags. Every random draw is a statement of its own.
 */
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "../../isa/x86/x86.h"
#include "test_machine.h"
#include "uam/isa/x86.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            if (n_failed <= 40) {                                          \
                fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);       \
                fprintf(stderr, __VA_ARGS__);                              \
                fputc('\n', stderr);                                       \
            }                                                              \
        }                                                                  \
    } while (0)

#define J UINT64_C(0x8000000000000000)
#define Q UINT64_C(0x4000000000000000)

/* The transcendentals compute on the host's long double: their groups are checked where
 * that is the x87 format. */
#if defined(__x86_64__) || defined(__i386__)
#define HOST_LD_X87 1
#else
#define HOST_LD_X87 0
#endif

/* ---- the forms --------------------------------------------------------------------- */

/* What the second operand is. */
enum opnd {
    O_NONE,     /* ST(0) only, or nothing */
    O_ST1,      /* ST(1) */
    O_STI,      /* ST(i), i from the ModRM (random per case) */
    O_M32, O_M64, O_M80, O_I16, O_I32, O_I64,   /* a memory operand of that format */
    O_OUT,      /* memory written (a store) */
    O_ENV,      /* FLDENV's 28 bytes */
    O_SAVE,     /* FRSTOR's 108 bytes */
    O_CW,       /* FLDCW's word */
};

/* How the cases are built. */
enum shape {
    P_BIN,      /* ST(0) and a second x80 operand: pairs */
    P_UN,       /* ST(0) alone */
    P_REM,      /* FPREM/FPREM1: ST(0) by ST(1), exponent gaps */
    P_SCALE,    /* FSCALE: ST(0) by ST(1), counts */
    P_ST32, P_ST64, P_STI,   /* a store of ST(0) */
    P_LOAD,     /* a memory operand alone */
    P_MISC,     /* a few hundred random cases */
};

typedef struct form {
    const char *name;
    uint8_t op;        /* D8..DF */
    uint8_t modrm;     /* register forms: the ModRM (i = 0 when it varies); memory: r << 3 */
    uint8_t mem;
    uint8_t opnd;      /* enum opnd */
    uint8_t shape;     /* enum shape */
    uint8_t round;     /* groups per RC and PC */
    uint8_t thin;      /* 1: every third edge pair only */
    uint8_t trans;     /* a transcendental */
} form;

#define REG(nm, op, mr, on, sh, rd, th) { nm, op, mr, 0, on, sh, rd, th, 0 }
#define MEM(nm, op, r, on, sh, rd)      { nm, op, (r) << 3, 1, on, sh, rd, 0, 0 }
#define TR(nm, mr, on)                  { nm, 0xD9, mr, 0, on, P_BIN, 1, 1, 1 }

#define ARITH_REG(pfx, op, th)                                          \
    REG(pfx "add", op, 0xC0, O_STI, P_BIN, 1, th),                      \
    REG(pfx "mul", op, 0xC8, O_STI, P_BIN, 1, th),                      \
    REG(pfx "sub", op, 0xE0, O_STI, P_BIN, 1, th),                      \
    REG(pfx "subr", op, 0xE8, O_STI, P_BIN, 1, th),                     \
    REG(pfx "div", op, 0xF0, O_STI, P_BIN, 1, th),                      \
    REG(pfx "divr", op, 0xF8, O_STI, P_BIN, 1, th)

#define ARITH_MEM(sfx, op, on)                                          \
    MEM("fadd" sfx, op, 0, on, P_BIN, 1),                               \
    MEM("fmul" sfx, op, 1, on, P_BIN, 1),                               \
    MEM("fcom" sfx, op, 2, on, P_BIN, 0),                               \
    MEM("fcomp" sfx, op, 3, on, P_BIN, 0),                              \
    MEM("fsub" sfx, op, 4, on, P_BIN, 1),                               \
    MEM("fsubr" sfx, op, 5, on, P_BIN, 1),                              \
    MEM("fdiv" sfx, op, 6, on, P_BIN, 1),                               \
    MEM("fdivr" sfx, op, 7, on, P_BIN, 1)

/* In this order in the golden file. Register forms: "st" is ST(0) op= ST(i), "sti" ST(i)
 * op= ST(0), "p" the popping forms. */
static const form forms[] = {
    ARITH_REG("st-f", 0xD8, 0),
    REG("st-fcom", 0xD8, 0xD0, O_STI, P_BIN, 0, 0),
    REG("st-fcomp", 0xD8, 0xD8, O_STI, P_BIN, 0, 0),
    ARITH_REG("sti-f", 0xDC, 1),
    REG("sti-fcom2", 0xDC, 0xD0, O_STI, P_BIN, 0, 1),
    REG("sti-fcomp3", 0xDC, 0xD8, O_STI, P_BIN, 0, 1),
    ARITH_REG("p-f", 0xDE, 1),
    REG("p-fcomp5", 0xDE, 0xD0, O_STI, P_BIN, 0, 1),
    REG("fcompp", 0xDE, 0xD9, O_ST1, P_BIN, 0, 1),
    REG("fucompp", 0xDA, 0xE9, O_ST1, P_BIN, 0, 1),
    REG("fucom", 0xDD, 0xE0, O_STI, P_BIN, 0, 0),
    REG("fucomp", 0xDD, 0xE8, O_STI, P_BIN, 0, 1),
    REG("fucomi", 0xDB, 0xE8, O_STI, P_BIN, 0, 0),
    REG("fcomi", 0xDB, 0xF0, O_STI, P_BIN, 0, 0),
    REG("fucomip", 0xDF, 0xE8, O_STI, P_BIN, 0, 1),
    REG("fcomip", 0xDF, 0xF0, O_STI, P_BIN, 0, 1),
    ARITH_MEM("-m32", 0xD8, O_M32),
    ARITH_MEM("-m64", 0xDC, O_M64),
    ARITH_MEM("-i32", 0xDA, O_I32),
    ARITH_MEM("-i16", 0xDE, O_I16),
    REG("fchs", 0xD9, 0xE0, O_NONE, P_UN, 0, 0),
    REG("fabs", 0xD9, 0xE1, O_NONE, P_UN, 0, 0),
    REG("ftst", 0xD9, 0xE4, O_NONE, P_UN, 0, 0),
    REG("fxam", 0xD9, 0xE5, O_NONE, P_UN, 0, 0),
    REG("fsqrt", 0xD9, 0xFA, O_NONE, P_UN, 1, 0),
    REG("frndint", 0xD9, 0xFC, O_NONE, P_UN, 1, 0),
    REG("fxtract", 0xD9, 0xF4, O_NONE, P_UN, 0, 0),
    REG("fprem", 0xD9, 0xF8, O_ST1, P_REM, 0, 0),
    REG("fprem1", 0xD9, 0xF5, O_ST1, P_REM, 0, 0),
    REG("fscale", 0xD9, 0xFD, O_ST1, P_SCALE, 1, 0),
    REG("fld1", 0xD9, 0xE8, O_NONE, P_MISC, 1, 0),
    REG("fldl2t", 0xD9, 0xE9, O_NONE, P_MISC, 1, 0),
    REG("fldl2e", 0xD9, 0xEA, O_NONE, P_MISC, 1, 0),
    REG("fldpi", 0xD9, 0xEB, O_NONE, P_MISC, 1, 0),
    REG("fldlg2", 0xD9, 0xEC, O_NONE, P_MISC, 1, 0),
    REG("fldln2", 0xD9, 0xED, O_NONE, P_MISC, 1, 0),
    REG("fldz", 0xD9, 0xEE, O_NONE, P_MISC, 1, 0),
    REG("fld-sti", 0xD9, 0xC0, O_STI, P_MISC, 0, 0),
    REG("fxch", 0xD9, 0xC8, O_STI, P_MISC, 0, 0),
    REG("fnop", 0xD9, 0xD0, O_NONE, P_MISC, 0, 0),
    REG("fstp1", 0xD9, 0xD8, O_STI, P_MISC, 0, 0),
    REG("fdecstp", 0xD9, 0xF6, O_NONE, P_MISC, 0, 0),
    REG("fincstp", 0xD9, 0xF7, O_NONE, P_MISC, 0, 0),
    REG("fcmovb", 0xDA, 0xC0, O_STI, P_MISC, 0, 0),
    REG("fcmove", 0xDA, 0xC8, O_STI, P_MISC, 0, 0),
    REG("fcmovbe", 0xDA, 0xD0, O_STI, P_MISC, 0, 0),
    REG("fcmovu", 0xDA, 0xD8, O_STI, P_MISC, 0, 0),
    REG("fcmovnb", 0xDB, 0xC0, O_STI, P_MISC, 0, 0),
    REG("fcmovne", 0xDB, 0xC8, O_STI, P_MISC, 0, 0),
    REG("fcmovnbe", 0xDB, 0xD0, O_STI, P_MISC, 0, 0),
    REG("fcmovnu", 0xDB, 0xD8, O_STI, P_MISC, 0, 0),
    REG("fnclex", 0xDB, 0xE2, O_NONE, P_MISC, 0, 0),
    REG("fninit", 0xDB, 0xE3, O_NONE, P_MISC, 0, 0),
    REG("feni", 0xDB, 0xE0, O_NONE, P_MISC, 0, 0),
    REG("fdisi", 0xDB, 0xE1, O_NONE, P_MISC, 0, 0),
    REG("fsetpm", 0xDB, 0xE4, O_NONE, P_MISC, 0, 0),
    REG("ffree", 0xDD, 0xC0, O_STI, P_MISC, 0, 0),
    REG("fst-sti", 0xDD, 0xD0, O_STI, P_MISC, 0, 0),
    REG("fstp-sti", 0xDD, 0xD8, O_STI, P_MISC, 0, 0),
    REG("fnstsw-ax", 0xDF, 0xE0, O_NONE, P_MISC, 0, 0),
    REG("ffreep", 0xDF, 0xC0, O_STI, P_MISC, 0, 0),
    MEM("fld-m32", 0xD9, 0, O_M32, P_LOAD, 0),
    MEM("fst-m32", 0xD9, 2, O_OUT, P_ST32, 1),
    MEM("fstp-m32", 0xD9, 3, O_OUT, P_ST32, 1),
    MEM("fldenv", 0xD9, 4, O_ENV, P_MISC, 0),
    MEM("fldcw", 0xD9, 5, O_CW, P_MISC, 0),
    MEM("fnstenv", 0xD9, 6, O_OUT, P_MISC, 0),
    MEM("fnstcw", 0xD9, 7, O_OUT, P_MISC, 0),
    MEM("fild-i32", 0xDB, 0, O_I32, P_LOAD, 0),
    MEM("fisttp-i32", 0xDB, 1, O_OUT, P_STI, 0),
    MEM("fist-i32", 0xDB, 2, O_OUT, P_STI, 1),
    MEM("fistp-i32", 0xDB, 3, O_OUT, P_STI, 1),
    MEM("fld-m80", 0xDB, 5, O_M80, P_LOAD, 0),
    MEM("fstp-m80", 0xDB, 7, O_OUT, P_UN, 0),
    MEM("fld-m64", 0xDD, 0, O_M64, P_LOAD, 0),
    MEM("fisttp-i64", 0xDD, 1, O_OUT, P_STI, 0),
    MEM("fst-m64", 0xDD, 2, O_OUT, P_ST64, 1),
    MEM("fstp-m64", 0xDD, 3, O_OUT, P_ST64, 1),
    MEM("frstor", 0xDD, 4, O_SAVE, P_MISC, 0),
    MEM("fnsave", 0xDD, 6, O_OUT, P_MISC, 0),
    MEM("fnstsw-m16", 0xDD, 7, O_OUT, P_MISC, 0),
    MEM("fild-i16", 0xDF, 0, O_I16, P_LOAD, 0),
    MEM("fisttp-i16", 0xDF, 1, O_OUT, P_STI, 0),
    MEM("fist-i16", 0xDF, 2, O_OUT, P_STI, 1),
    MEM("fistp-i16", 0xDF, 3, O_OUT, P_STI, 1),
    MEM("fild-i64", 0xDF, 5, O_I64, P_LOAD, 0),
    MEM("fistp-i64", 0xDF, 7, O_OUT, P_STI, 1),
    /* refused encodings: picked per case from ud_forms */
    { "ud", 0, 0, 0, O_NONE, P_MISC, 0, 0, 0 },
    /* CR0.TS or CR0.EM set: a form picked per case */
    { "nm", 0, 0, 0, O_NONE, P_MISC, 0, 0, 0 },
    TR("tr-f2xm1", 0xF0, O_NONE),
    TR("tr-fyl2x", 0xF1, O_ST1),
    TR("tr-fptan", 0xF2, O_NONE),
    TR("tr-fpatan", 0xF3, O_ST1),
    TR("tr-fyl2xp1", 0xF9, O_ST1),
    TR("tr-fsincos", 0xFB, O_NONE),
    TR("tr-fsin", 0xFE, O_NONE),
    TR("tr-fcos", 0xFF, O_NONE),
};
#define N_FORMS (sizeof forms / sizeof forms[0])

/* The encodings the helper refuses: register forms (op, ModRM) and memory forms (op, r). */
static const struct { uint8_t op, modrm, mem; } ud_forms[] = {
    { 0xD9, 0xD1, 0 }, { 0xD9, 0xD7, 0 }, { 0xD9, 0xE2, 0 }, { 0xD9, 0xE3, 0 },
    { 0xD9, 0xE6, 0 }, { 0xD9, 0xE7, 0 }, { 0xD9, 0xEF, 0 }, { 0xDA, 0xE0, 0 },
    { 0xDA, 0xE8, 0 }, { 0xDA, 0xEA, 0 }, { 0xDA, 0xF7, 0 }, { 0xDB, 0xE5, 0 },
    { 0xDB, 0xE7, 0 }, { 0xDB, 0xF8, 0 }, { 0xDB, 0xFF, 0 }, { 0xDD, 0xC8, 0 },
    { 0xDD, 0xF0, 0 }, { 0xDD, 0xFF, 0 }, { 0xDE, 0xD8, 0 }, { 0xDE, 0xDA, 0 },
    { 0xDF, 0xC8, 0 }, { 0xDF, 0xD0, 0 }, { 0xDF, 0xD8, 0 }, { 0xDF, 0xE1, 0 },
    { 0xDF, 0xF8, 0 }, { 0xD9, 1 << 3, 1 }, { 0xDB, 4 << 3, 1 }, { 0xDB, 6 << 3, 1 },
    { 0xDD, 5 << 3, 1 }, { 0xDF, 4 << 3, 1 }, { 0xDF, 6 << 3, 1 },
};
#define N_UD (sizeof ud_forms / sizeof ud_forms[0])

enum { E_CLEAR, E_STICKY, E_UNMASKED, E_EMPTY, E_FULL, N_ENVS };
static const char *const envname[N_ENVS] = { "clear", "sticky", "unmasked", "empty", "full" };
static const char *const rcname[5] = { "rn", "rd", "ru", "rz", "any" };   /* FCW.RC 0..3 */
static const char *const pcname[5] = { "s", "r", "d", "e", "any" };       /* FCW.PC 0..3 */
#define ANY 4

/* ---- the values ------------------------------------------------------------------- */

typedef struct x80 { uint16_t se; uint64_t m; } x80;

/* x80 edges. The first N_PAIRED take part in every ordered pair. */
static const x80 E80[] = {
    { 0x0000, 0 }, { 0x8000, 0 },                                   /* zeros */
    { 0x7FFF, J }, { 0xFFFF, J },                                   /* infinities */
    { 0x7FFF, J | Q }, { 0xFFFF, J | Q },                           /* quiet NaN, the indefinite */
    { 0x7FFF, UINT64_C(0xC000000012340000) }, { 0xFFFF, UINT64_C(0xC000000000000001) },
    { 0x7FFF, UINT64_C(0x8000000000000001) }, { 0xFFFF, UINT64_C(0x80000000DEAD0000) },
    { 0x7FFF, UINT64_C(0xBFFFFFFFFFFFFFFF) },                       /* signalling NaNs */
    { 0x7FFF, UINT64_C(0x4000000000000000) }, { 0xFFFF, 1 },        /* pseudo-NaNs */
    { 0x7FFF, 0 },                                                  /* pseudo-infinity */
    { 0x3FFF, UINT64_C(0x4000000000000000) }, { 0x0001, 0 },        /* unnormals */
    { 0x0000, J }, { 0x8000, J | 1 },                               /* pseudo-denormals */
    { 0x0000, 1 }, { 0x8000, UINT64_C(0x7FFFFFFFFFFFFFFF) },        /* denormals */
    { 0x0000, UINT64_C(0x4000000000000000) },
    { 0x0001, J }, { 0x8001, J | 1 },                               /* smallest normals */
    { 0x7FFE, ~UINT64_C(0) }, { 0xFFFE, ~UINT64_C(0) },             /* largest */
    { 0x3FFF, J }, { 0xBFFF, J },                                   /* 1, -1 */
    { 0x3FFF, J | Q }, { 0xC000, J },                               /* 1.5, -2 */
    { 0x4000, J | Q }, { 0x3FFE, J },                               /* 3, 0.5 */
    { 0x3FFB, UINT64_C(0xCCCCCCCCCCCCCCCD) }, { 0xBFFB, UINT64_C(0xCCCCCCCCCCCCCCCD) },   /* 0.1 */
    { 0x3FFF, J | 1 }, { 0x3FFE, ~UINT64_C(0) },                    /* 1 + ulp, 1 - ulp/2 */
    { 0x3FE7, J }, { 0x3FCA, J }, { 0x3FBF, J },                    /* 2^-24, 2^-53, 2^-64 */
    { 0x407E, UINT64_C(0xFFFFFF0000000000) }, { 0x43FE, UINT64_C(0xFFFFFFFFFFFFF800) },   /* FLT_MAX, DBL_MAX */
    { 0x3F81, J }, { 0x3C01, J },                                   /* FLT_MIN, DBL_MIN */
    { 0x403E, J }, { 0xC03E, J },                                   /* 2^63, -2^63 */
    { 0x4000, UINT64_C(0xC90FDAA22168C235) }, { 0x4A3B, UINT64_C(0x9D2F5C83E1A2B4F7) },
#define N_PAIRED 48
    /* below: paired with PARTNERS only */
    { 0xFFFF, ~UINT64_C(0) }, { 0x7FFF, ~UINT64_C(0) },             /* largest quiet NaNs */
    { 0x7FFF, UINT64_C(0xA000000000000000) }, { 0xFFFF, 0 },        /* sNaN, pseudo-infinity */
    { 0xC000, UINT64_C(0x7FFFFFFFFFFFFFFF) }, { 0x8001, 0 },        /* unnormals */
    { 0x0000, UINT64_C(0xC000000000000000) }, { 0x8000, 1 },
    { 0x7FFE, J }, { 0x4000, J }, { 0xBFFE, J },                    /* 2^16383, 2, -0.5 */
    { 0x3FFF, UINT64_C(0x8000008000000000) }, { 0x3FFF, UINT64_C(0x8000000000000800) },
    { 0x407E, UINT64_C(0xFFFFFF8000000000) }, { 0x407E, UINT64_C(0xFFFFFF7FFFFFFFFF) },
    { 0x43FE, UINT64_C(0xFFFFFFFFFFFFFC00) }, { 0x43FE, UINT64_C(0xFFFFFFFFFFFFFBFF) },
    { 0x3F80, UINT64_C(0xFFFFFF8000000000) }, { 0x3F80, UINT64_C(0xFFFFFF0000000000) },
    { 0x3F6A, J }, { 0x3F69, J }, { 0x3F69, J | 1 },                /* single subnormal limits */
    { 0x3C00, UINT64_C(0xFFFFFFFFFFFFFC00) }, { 0x3C00, UINT64_C(0xFFFFFFFFFFFFF800) },
    { 0x3BCD, J }, { 0x3BCC, J }, { 0x3BCC, J | 1 },                /* double subnormal limits */
    { 0x400E, J }, { 0x400D, UINT64_C(0xFFFF000000000000) },        /* 2^15, 32767.5 */
    { 0xC00E, J }, { 0xC00E, UINT64_C(0x8000800000000000) },        /* -2^15, -32768.5 */
    { 0xC00E, UINT64_C(0x8001000000000000) },                       /* -32769 */
    { 0x401E, J }, { 0x401D, UINT64_C(0xFFFFFFFF00000000) },        /* 2^31, 2^31 - 0.5 */
    { 0xC01E, J }, { 0xC01E, UINT64_C(0x8000000080000000) },        /* -2^31, -2^31 - 0.5 */
    { 0xC01E, UINT64_C(0x8000000100000000) },                       /* -2^31 - 1 */
    { 0x403D, ~UINT64_C(0) }, { 0xC03E, J | 1 }, { 0x403F, J },     /* 2^63 - 1, -(2^63 + 1), 2^64 */
    { 0x403C, UINT64_C(0xFFFFFFFFFFFFFFFF) }, { 0x403D, UINT64_C(0xFFFFFFFFFFFFFFFE) },
    { 0x4000, UINT64_C(0xA000000000000000) }, { 0xC000, UINT64_C(0xA000000000000000) },   /* +-2.5 */
    { 0x3FFD, J }, { 0xBFFE, UINT64_C(0xC000000000000000) },        /* 0.25, -0.75 */
    { 0x7FFE, UINT64_C(0xFFFFFFFFFFFFFFFE) }, { 0x0000, 2 },
};
#define N_E80 (sizeof E80 / sizeof E80[0])

/* The partners of the unpaired edges, both orders. */
static const unsigned PARTNERS[] = { 0, 1, 2, 4, 8, 18, 21, 23, 25, 26, 27, 32 };
#define N_PARTNERS (sizeof PARTNERS / sizeof PARTNERS[0])

/* binary32 and binary64 edges (the memory operands). */
static const uint32_t E32[] = {
    0x00000000, 0x80000000, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00000, 0x7FC00123,
    0xFFE00000, 0x7FFFFFFF, 0x7F800001, 0xFF812345, 0x7FA00000, 0x7FBFFFFF, 0x3F800000,
    0xBF800000, 0x3FC00000, 0xBFC00000, 0x40000000, 0x40400000, 0x3DCCCCCD, 0xBDCCCCCD,
    0x3F800001, 0x3F7FFFFF, 0x3F000000, 0x40200000, 0x00800000, 0x807FFFFF, 0x00000001,
    0x80000001, 0x00400000, 0x7F7FFFFF, 0xFF7FFFFF, 0x7F000000, 0x33800000, 0x4F000000,
    0xCF000000, 0x5F000000, 0xDF000000, 0x00FFFFFF, 0x4B000001,
};
#define N_E32 (sizeof E32 / sizeof E32[0])

static const uint64_t E64[] = {
    0x0000000000000000, 0x8000000000000000, 0x7FF0000000000000, 0xFFF0000000000000,
    0x7FF8000000000000, 0xFFF8000000000000, 0x7FFC000012340000, 0xFFF8000000000001,
    0x7FFFFFFFFFFFFFFF, 0x7FF0000000000001, 0xFFF00000DEAD0000, 0x7FF4000000000000,
    0x7FF7FFFFFFFFFFFF, 0x3FF0000000000000, 0xBFF0000000000000, 0x3FF8000000000000,
    0x4000000000000000, 0x4008000000000000, 0x3FB999999999999A, 0x3FF0000000000001,
    0x3FEFFFFFFFFFFFFF, 0x3FE0000000000000, 0x0010000000000000, 0x800FFFFFFFFFFFFF,
    0x0000000000000001, 0x8000000000000001, 0x0008000000000000, 0x7FEFFFFFFFFFFFFF,
    0xFFEFFFFFFFFFFFFF, 0x7FE0000000000000, 0x3CA0000000000000, 0x3810000000000000,
    0x36A0000000000000, 0x43E0000000000000, 0xC3E0000000000000, 0x41E0000000000000,
    0x7E37E43C8800759C, 0x01A56E1FC2F8F359, 0x3BF0000000000000, 0x3C00000000000000,
};
#define N_E64 (sizeof E64 / sizeof E64[0])

static const uint64_t EI[] = {
    0, 1, UINT64_C(0xFFFFFFFFFFFFFFFF), 2, 3, 7, 10, 255, 0x7FFF, 0x8000, 0x8001, 0xFFFF,
    0x7FFFFFFF, 0x80000000, 0x80000001, 0xFFFFFFFE, 12345, UINT64_C(0x7FFFFFFFFFFFFFFF),
    UINT64_C(0x8000000000000000), UINT64_C(0x8000000000000001), UINT64_C(0x0020000000000001),
    UINT64_C(0xFFE0000000000001), UINT64_C(0x0000000100000001), 0x00FFFFFF, 0x01000001,
};
#define N_EI (sizeof EI / sizeof EI[0])

static uint64_t rng_state;

static uint64_t rng(void)   /* splitmix64 */
{
    uint64_t z = (rng_state += UINT64_C(0x9E3779B97F4A7C15));
    z = (z ^ (z >> 30)) * UINT64_C(0xBF58476D1CE4E5B9);
    z = (z ^ (z >> 27)) * UINT64_C(0x94D049BB133111EB);
    return z ^ (z >> 31);
}

static unsigned below(unsigned n) { return (unsigned)(rng() % n); }

static x80 mk(unsigned se, uint64_t m)
{
    x80 v = { (uint16_t)se, m };
    return v;
}

/* An x80 of one of several classes. */
static x80 rnd80(void)
{
    uint64_t r = rng();
    uint64_t m = rng();
    uint64_t k = rng();
    unsigned s = (unsigned)(k >> 8), sign = (unsigned)(k >> 40 & 1) << 15;
    switch (k & 15) {
    case 0:  return mk((unsigned)r, m);                                       /* any bits */
    case 1:  return mk(sign | (0x3FFF - 40 + s % 80), m | J);                 /* around 1 */
    case 2:  return mk(sign, m >> (s % 64));                                  /* denormals */
    case 3:  return mk(sign | (1 + s % 70), m | J);                           /* near the bottom */
    case 4:  return mk(sign | (0x7FFE - s % 70), m | J);                      /* near the top */
    case 5:  return mk(sign | 0x7FFF, (m | J) >> (s % 2 ? 0 : 1) | J);         /* NaNs */
    case 6:  return mk(sign | (s % 0x7FFF), m & ~J);                          /* unnormals */
    case 7:  return mk(sign | (0x3FFF + s % 70), m | J);                      /* the integer range */
    case 8:  return mk(sign | (0x3FFF - 30 + s % 60), (m | J) & ~(~UINT64_C(0) >> (24 + s % 40)));
    case 9:  return E80[s % N_E80];
    case 10: return mk(sign | (0x3F81 - 40 + s % 80), m | J);                 /* binary32 bottom */
    case 11: return mk(sign | (0x407E - 8 + s % 16), m | J);                  /* binary32 top */
    case 12: return mk(sign | (0x3C01 - 70 + s % 140), m | J);                /* binary64 bottom */
    case 13: return mk(sign | (0x43FE - 8 + s % 16), m | J);                  /* binary64 top */
    case 14: return mk(sign | (0x3FFF - 2000 + s % 4000), m | J);             /* wide */
    default: return mk(sign | (1 + s % 0x7FFE), m | J);                       /* any normal */
    }
}

static uint32_t rnd32(void)
{
    uint32_t r = (uint32_t)rng();
    uint64_t k = rng();
    unsigned s = (unsigned)(k >> 8);
    switch (k & 7) {
    case 0: case 1: return r;
    case 2: return (r & 0x807FFFFFu) | (uint32_t)(127 - 20 + s % 40) << 23;
    case 3: return (r & 0x807FFFFFu) | (uint32_t)(s % 3) << 23;
    case 4: return (r & 0x807FFFFFu) | (uint32_t)(254 + s % 2) << 23;
    case 5: return E32[s % N_E32];
    default: return (r & 0x807FFFFFu) | (uint32_t)(1 + s % 254) << 23;
    }
}

static uint64_t rnd64(void)
{
    uint64_t r = rng();
    uint64_t k = rng();
    unsigned s = (unsigned)(k >> 8);
    const uint64_t fr = UINT64_C(0x800FFFFFFFFFFFFF);
    switch (k & 7) {
    case 0: case 1: return r;
    case 2: return (r & fr) | (uint64_t)(1023 - 40 + s % 80) << 52;
    case 3: return (r & fr) | (uint64_t)(s % 3) << 52;
    case 4: return (r & fr) | (uint64_t)(2046 + s % 2) << 52;
    case 5: return E64[s % N_E64];
    default: return (r & fr) | (uint64_t)(1 + s % 2046) << 52;
    }
}

static uint64_t rndint(void)
{
    uint64_t r = rng();
    uint64_t k = rng();
    switch (k & 3) {
    case 0: return r;
    case 1: return EI[(k >> 8) % N_EI];
    case 2: return r >> (k >> 8) % 64;
    default: return (uint64_t)0 - (r >> (k >> 8) % 64);
    }
}

/* ---- the operand pairs ------------------------------------------------------------- */

/* a: ST(0) (or the value stored); b: the second operand, raw (x80, or the memory bits). */
typedef struct pair { x80 a; x80 b; } pair;

static pair *pairs;
static unsigned n_pairs, cap_pairs;

static void add_pair(x80 a, x80 b)
{
    if (n_pairs == cap_pairs) {
        cap_pairs = cap_pairs ? 2 * cap_pairs : 4096;
        pairs = realloc(pairs, cap_pairs * sizeof *pairs);
        if (!pairs) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
    }
    pairs[n_pairs].a = a;
    pairs[n_pairs].b = b;
    n_pairs++;
}

static x80 raw(uint64_t bits) { return mk(0, bits); }

/* A random second operand of the form's format. */
static x80 rnd_b(unsigned opnd)
{
    switch (opnd) {
    case O_M32: return raw(rnd32());
    case O_M64: return raw(rnd64());
    case O_I16: case O_I32: case O_I64: return raw(rndint());
    default: return rnd80();
    }
}

static unsigned n_b_edges(unsigned opnd)
{
    switch (opnd) {
    case O_M32: return N_E32;
    case O_M64: return N_E64;
    case O_I16: case O_I32: case O_I64: return N_EI;
    default: return N_PAIRED;
    }
}

static x80 b_edge(unsigned opnd, unsigned k)
{
    switch (opnd) {
    case O_M32: return raw(E32[k]);
    case O_M64: return raw(E64[k]);
    case O_I16: case O_I32: case O_I64: return raw(EI[k]);
    default: return E80[k];
    }
}

/* Built pairs for the arithmetic: ties at 24, 53 and 64 bits, cancellation, the ends. */
static void gen_built_bin(void)
{
    static const unsigned tie_exp[3] = { 0x3FFF - 24, 0x3FFF - 53, 0x3FFF - 64 };
    for (unsigned k = 0; k < 600; k++) {
        /* 1 <= |A| < 2 with its low bits clear, B = ulp/2 or 3 ulp/2 at some precision */
        unsigned p = k % 3, sh = below(2000);
        uint64_t m = rng() | J;
        m &= ~(~UINT64_C(0) >> (p == 0 ? 24 : p == 1 ? 53 : 63));
        x80 A = mk((k & 4 ? 0x8000u : 0) | (0x3FFF - 1000 + sh), m);
        x80 B = mk((k & 8 ? 0x8000u : 0) | (tie_exp[p] - 1000 + sh), k & 16 ? J | Q : J);
        add_pair(A, B);
    }
    for (unsigned k = 0; k < 300; k++) {
        /* products that tie: (1 + 2^-u)(1 + 2^-v) */
        static const unsigned uv[3][2] = { { 12, 12 }, { 26, 27 }, { 32, 32 } };
        unsigned p = k % 3, e = below(4000);
        x80 A = mk((k & 4 ? 0x8000u : 0) | (0x3FFF - 2000 + e), J | J >> uv[p][0]);
        x80 B = mk((k & 8 ? 0x8000u : 0) | (0x3FFF + 2000 - e - below(3)), J | J >> uv[p][1]);
        add_pair(A, B);
    }
    for (unsigned k = 0; k < 600; k++) {
        /* B near A or -A: cancellation */
        x80 A = rnd80();
        x80 B = A;
        B.m += (uint64_t)(int64_t)((int)below(9) - 4);
        if (k & 1)
            B.se ^= 0x8000;
        if (k & 2)
            B.se = (uint16_t)(B.se + (k & 4 ? 1 : -1));
        add_pair(A, B);
    }
    for (unsigned k = 0; k < 600; k++) {
        /* exponents adding or subtracting to near the ends of the range */
        x80 A = rnd80(), B = rnd80();
        unsigned ea = A.se & 0x7FFF;
        if (ea == 0 || ea == 0x7FFF)
            ea = 0x3FFF;
        int want = k & 1 ? 0x7FFF : -(int)below(70);
        want += (int)below(5) - 2;
        int eb = (k & 2 ? want - (int)ea + 0x3FFF : (int)ea - want + 0x3FFF);
        if (eb < 1)
            eb = 1;
        if (eb > 0x7FFE)
            eb = 0x7FFE;
        B.se = (uint16_t)((B.se & 0x8000) | (unsigned)eb);
        B.m |= J;
        A.m |= J;
        add_pair(A, B);
    }
    for (unsigned k = 0; k < 200; k++) {
        /* near the smallest normal: A = MIN + j ulp, B = -(n ulp) */
        uint64_t j = below(4);
        uint64_t n = below(4) + 1;
        add_pair(mk(0x0001, J + j), mk(0x8000, n));
    }
}

/* Built operands for a store to m32 (single) or m64: around the rounding, overflow and
 * underflow points of the format. */
static void gen_built_store(bool single)
{
    const unsigned top = single ? 0x407E : 0x43FE, bot = single ? 0x3F81 : 0x3C01;
    const unsigned keep = single ? 24 : 53, subn = single ? 23 : 52;
    for (unsigned k = 0; k < 1500; k++) {
        unsigned which = k % 5, sign = k & 8 ? 0x8000u : 0;
        uint64_t m = rng() | J;
        uint64_t low = ~UINT64_C(0) >> keep;            /* the bits under the last place */
        switch (below(4)) {
        case 0: m = (m & ~low) | (J >> keep); break;    /* a tie */
        case 1: m = (m & ~low) | (J >> keep) | 1; break;
        case 2: m = (m & ~low) | ((J >> keep) - 1); break;
        default: break;
        }
        unsigned e;
        switch (which) {
        case 0: e = top - below(3); m |= ~low & ~UINT64_C(0) << (64 - keep + 2); break;
        case 1: e = top + 1 + below(2); break;
        case 2: e = bot - below(subn + 3); break;
        case 3: e = bot - below(2); break;
        default: e = 0x3FFF - 100 + below(200); break;
        }
        add_pair(mk(sign | e, m), mk(0, 0));
    }
}

/* Built operands for the integer stores: around the limits and the halves. */
static void gen_built_int(void)
{
    for (unsigned k = 0; k < 1500; k++) {
        static const unsigned lim[3] = { 0x400E, 0x401E, 0x403E };
        unsigned e = lim[k % 3] - below(3);
        e += below(4) == 0;
        unsigned sh = 1 + below(63);
        uint64_t m = J | rng() >> sh;
        if (k & 16)
            m = J | (uint64_t)below(4);
        if (k & 32)
            m = ~UINT64_C(0) << below(4);
        add_pair(mk((k & 8 ? 0x8000u : 0) | e, m), mk(0, 0));
    }
    for (unsigned k = 0; k < 300; k++) {
        /* n + 1/2 and nearby */
        unsigned e = 0x3FFE + below(10);
        uint64_t m = (rng() | J) & ~(~UINT64_C(0) >> (e - 0x3FFF + 2));
        m |= J >> (e - 0x3FFF + 1);
        if (k & 1)
            m += k & 2 ? 1 : (uint64_t)0 - 1;
        add_pair(mk((k & 4 ? 0x8000u : 0) | e, m), mk(0, 0));
    }
}

#define N_RANDOM 600

static void gen_pairs(const form *f)
{
    n_pairs = 0;
    const x80 none = mk(0, 0);
    switch (f->shape) {
    case P_BIN: {
        const unsigned nb = n_b_edges(f->opnd);
        unsigned k = 0;
        for (unsigned i = 0; i < N_PAIRED; i++)
            for (unsigned j = 0; j < nb; j++, k++)
                if (!f->thin || k % 3 == 0)
                    add_pair(E80[i], b_edge(f->opnd, j));
        if (f->opnd == O_STI || f->opnd == O_ST1) {
            for (unsigned i = N_PAIRED; i < N_E80; i++)
                for (unsigned j = 0; j < N_PARTNERS; j++) {
                    add_pair(E80[i], E80[PARTNERS[j]]);
                    add_pair(E80[PARTNERS[j]], E80[i]);
                }
            if (!f->trans)
                gen_built_bin();
        } else {
            for (unsigned i = N_PAIRED; i < N_E80; i++)
                for (unsigned j = 0; j < nb; j += 3)
                    add_pair(E80[i], b_edge(f->opnd, j));
        }
        for (unsigned r = 0; r < N_RANDOM * (f->thin ? 1 : 2); r++) {
            x80 a = rnd80();
            x80 b = rnd_b(f->opnd);
            add_pair(a, b);
        }
        break;
    }
    case P_UN:
        for (unsigned i = 0; i < N_E80; i++)
            add_pair(E80[i], none);
        for (unsigned r = 0; r < 4 * N_RANDOM; r++) {
            x80 a = rnd80();
            add_pair(a, none);
        }
        for (unsigned r = 0; r < 400; r++) {
            /* perfect squares and integers and halves */
            unsigned sh = 33 + below(31);
            uint64_t n = rng() >> sh | 1;
            unsigned lz = (unsigned)__builtin_clzll(n * n | 1);
            uint64_t sq = n * n;
            add_pair(mk((r & 1 ? 0x8000u : 0) | (0x3FFF + 63 - lz - 2 * below(1000) + 1000),
                        sq << lz), none);
        }
        gen_built_int();
        break;
    case P_REM:
        for (unsigned i = 0; i < N_PAIRED; i++)
            for (unsigned j = 0; j < N_PAIRED; j++)
                add_pair(E80[i], E80[j]);
        for (unsigned r = 0; r < 2000; r++) {
            /* exponent gaps around 63 and far beyond */
            x80 a = rnd80(), b = rnd80();
            a.m |= J;
            b.m |= J;
            unsigned eb = 0x3FFF - 200 + below(400);
            unsigned gap = r % 4 == 0 ? below(140) : r % 4 == 1 ? 60 + below(8) : below(3000);
            if (r & 8)
                gap = (unsigned)(0 - below(3));
            b.se = (uint16_t)((b.se & 0x8000) | eb);
            a.se = (uint16_t)((a.se & 0x8000) | ((eb + gap) & 0x7FFF));
            if ((a.se & 0x7FFF) == 0x7FFF || (a.se & 0x7FFF) == 0)
                a.se = (uint16_t)((a.se & 0x8000) | 0x3FFF);
            add_pair(a, b);
        }
        for (unsigned r = 0; r < N_RANDOM; r++) {
            x80 a = rnd80(), b = rnd80();
            add_pair(a, b);
        }
        break;
    case P_SCALE: {
        static const struct { uint16_t se; uint64_t m; } cnt[] = {
            { 0x3FFF, J }, { 0xBFFF, J }, { 0x3FFE, J }, { 0xBFFE, J }, { 0x4005, UINT64_C(0xC800000000000000) },
            { 0xC005, UINT64_C(0xC800000000000000) }, { 0x400C, UINT64_C(0xFFFC000000000000) },
            { 0x400D, J }, { 0xC00C, UINT64_C(0xFFF8000000000000) }, { 0xC00C, UINT64_C(0x807F000000000000) },
            { 0xC00C, UINT64_C(0x807E000000000000) }, { 0x403E, J }, { 0xC03E, J }, { 0x400F, UINT64_C(0x88B8000000000000) },
            { 0x4020, UINT64_C(0x9502F90000000000) }, { 0x3FFF, UINT64_C(0xC000000000000000) },
            { 0x0000, 0 }, { 0x8000, 0 }, { 0x7FFF, J }, { 0xFFFF, J }, { 0x0000, 1 },
            { 0x4100, J }, { 0xC100, J },
        };
        for (unsigned i = 0; i < N_PAIRED; i++)
            for (unsigned j = 0; j < N_PAIRED; j++)
                add_pair(E80[i], E80[j]);
        for (unsigned i = 0; i < N_E80; i++)
            for (unsigned j = 0; j < sizeof cnt / sizeof cnt[0]; j++)
                add_pair(E80[i], mk(cnt[j].se, cnt[j].m));
        for (unsigned r = 0; r < 2 * N_RANDOM; r++) {
            x80 a = rnd80();
            unsigned c = below(sizeof cnt / sizeof cnt[0]);
            x80 b = mk(cnt[c].se, cnt[c].m);
            if (r & 1) {
                unsigned sh = 63 - below(16);
                uint64_t n = rng() >> sh;
                unsigned lz = n ? (unsigned)__builtin_clzll(n) : 0;
                b = n ? mk((r & 2 ? 0x8000u : 0) | (0x3FFF + 63 - lz), n << lz) : mk(0, 0);
            }
            add_pair(a, b);
        }
        for (unsigned r = 0; r < N_RANDOM; r++) {
            x80 a = rnd80(), b = rnd80();
            add_pair(a, b);
        }
        break;
    }
    case P_ST32:
    case P_ST64:
        for (unsigned i = 0; i < N_E80; i++)
            add_pair(E80[i], none);
        gen_built_store(f->shape == P_ST32);
        for (unsigned r = 0; r < 3 * N_RANDOM; r++) {
            x80 a = rnd80();
            add_pair(a, none);
        }
        break;
    case P_STI:
        for (unsigned i = 0; i < N_E80; i++)
            add_pair(E80[i], none);
        gen_built_int();
        for (unsigned r = 0; r < 2 * N_RANDOM; r++) {
            x80 a = rnd80();
            add_pair(a, none);
        }
        break;
    case P_LOAD: {
        const unsigned nb = f->opnd == O_M80 ? N_E80 : n_b_edges(f->opnd);
        for (unsigned j = 0; j < nb; j++) {
            x80 a = rnd80();
            add_pair(a, f->opnd == O_M80 ? E80[j] : b_edge(f->opnd, j));
        }
        for (unsigned r = 0; r < 2 * N_RANDOM; r++) {
            x80 a = rnd80();
            x80 b = rnd_b(f->opnd);
            add_pair(a, b);
        }
        break;
    }
    default:
        for (unsigned r = 0; r < 400; r++) {
            x80 a = rnd80();
            x80 b = rnd80();
            add_pair(a, b);
        }
        break;
    }
}

/* ---- the cases --------------------------------------------------------------------- */

#define WIN 128u            /* the memory window */

typedef struct pcase {
    uint64_t desc;
    x80 a, b;               /* ST(0) and the second operand */
    x80 regs[8];            /* ST(0..7) before the operands are placed */
    uint64_t r0, r1, r2;    /* randomness: stack, words, flags, pointers */
    uint64_t lin;
    uint8_t win[WIN];
} pcase;

static pcase *cases;
static unsigned n_cases, cap_cases;

static void gen_cases(unsigned g)
{
    const form *f = &forms[g];
    rng_state = UINT64_C(0x87F6) + g * UINT64_C(1000003);
    gen_pairs(f);
    n_cases = 0;
    for (unsigned p = 0; p < n_pairs; p++) {
        if (n_cases == cap_cases) {
            cap_cases = cap_cases ? 2 * cap_cases : 4096;
            cases = realloc(cases, cap_cases * sizeof *cases);
            if (!cases) {
                fprintf(stderr, "out of memory\n");
                exit(1);
            }
        }
        pcase *c = &cases[n_cases++];
        c->a = pairs[p].a;
        c->b = pairs[p].b;
        for (unsigned i = 0; i < 8; i++)
            c->regs[i] = rnd80();
        c->r0 = rng();
        c->r1 = rng();
        c->r2 = rng();
        for (unsigned i = 0; i < WIN; i += 8) {
            uint64_t w = rng();
            for (unsigned k = 0; k < 8; k++)
                c->win[i + k] = (uint8_t)(w >> (8 * k));
        }
        c->lin = 0x2000 + (c->r1 >> 56 & 15);
        uint8_t op = f->op, modrm = f->modrm, mem = f->mem;
        if (!strcmp(f->name, "ud") || !strcmp(f->name, "nm")) {
            unsigned u = below(N_UD);
            op = ud_forms[u].op;
            modrm = ud_forms[u].modrm;
            mem = ud_forms[u].mem;
            if (!strcmp(f->name, "nm")) {
                unsigned k = below(N_FORMS - 10);
                op = forms[k].op;
                modrm = forms[k].modrm;
                mem = forms[k].mem;
            }
        }
        if (mem) {
            unsigned mod = below(3);                            /* mod 0-2, any rm */
            unsigned rm = below(8);
            modrm = (uint8_t)((modrm & 0x38) | mod << 6 | rm);
        } else if (f->opnd == O_STI) {
            unsigned i = below(8);
            modrm = (uint8_t)(modrm | i);
        }
        c->desc = X86_X87_DESC(op, modrm, mem);
        /* the memory operand, little-endian at lin */
        unsigned off = (unsigned)(c->lin - 0x2000);
        uint64_t bits = c->b.m;
        unsigned size = 0;
        switch (f->opnd) {
        case O_M32: case O_I32: size = 4; break;
        case O_M64: case O_I64: size = 8; break;
        case O_I16: case O_CW: size = 2; break;
        case O_M80: size = 10; break;
        default: break;
        }
        if (f->opnd == O_CW)
            bits = rng();
        for (unsigned k = 0; k < size && k < 8; k++)
            c->win[off + k] = (uint8_t)(bits >> (8 * k));
        if (size == 10) {
            c->win[off + 8] = (uint8_t)c->b.se;
            c->win[off + 9] = (uint8_t)(c->b.se >> 8);
        }
        if (f->opnd == O_SAVE) {
            for (unsigned i = 0; i < 8; i++) {
                x80 v = rnd80();
                for (unsigned k = 0; k < 8; k++)
                    c->win[off + 28 + 10 * i + k] = (uint8_t)(v.m >> (8 * k));
                c->win[off + 28 + 10 * i + 8] = (uint8_t)v.se;
                c->win[off + 28 + 10 * i + 9] = (uint8_t)(v.se >> 8);
            }
        }
    }
}

/* ---- running and recording --------------------------------------------------------- */

static uam_machine *m;
static uam_cpu *cpu;

#define MEM_BASE 0x2000u
#define RAM_SIZE 0x00100000u
#define ARITH_FLAGS (RFLAGS_CF | RFLAGS_PF | RFLAGS_AF | RFLAGS_ZF | RFLAGS_SF | RFLAGS_OF)

static uint64_t rd(uint32_t off, unsigned w) { return uam_cpu_reg_read(cpu, off, w); }
static void wr(uint32_t off, unsigned w, uint64_t v) { uam_cpu_reg_write(cpu, off, w, v); }

typedef struct group {
    uint64_t hash;
    unsigned count;
} group;

static group (*groups)[5][5][N_ENVS];
static FILE *dump;
static const char *dump_only;

static void mix(uint64_t *h, uint64_t v)   /* FNV-1a over the eight bytes */
{
    for (unsigned k = 0; k < 8; k++) {
        *h ^= (v >> (8 * k)) & 0xFF;
        *h *= UINT64_C(0x100000001B3);
    }
}

/* The second operand's ST(i) for a register form. */
static unsigned second(const form *f, uint64_t desc)
{
    if (f->opnd == O_ST1)
        return 1;
    if (f->opnd == O_STI)
        return (unsigned)(desc >> 8) & 7;
    return 8;
}

/* The words a case starts from in environment env, FCW.RC rc and FCW.PC pc. */
static void case_words(const form *f, const pcase *p, unsigned env, unsigned rc, unsigned pc,
                       uint16_t *fcw, uint16_t *fsw, uint8_t *ftw, unsigned *top)
{
    const uint64_t r = p->r0;
    *top = (unsigned)(r & 7);
    const unsigned si = second(f, p->desc);
    uint16_t sticky = (uint16_t)((r >> 8) & 0xC7FF);    /* every bit but TOP */
    bool half = (r >> 24) & 1;
    uint16_t masks = 0x3F;
    if (env == E_UNMASKED) {
        unsigned un = (unsigned)(r >> 25) & 0x3F;
        if (!un)
            un = 1u << ((r >> 31) % 6);
        masks = (uint16_t)(0x3F & ~un);
    }
    *fcw = (uint16_t)(masks | 0x40 | pc << 8 | rc << 10 | ((r >> 32) & 1) << 12);
    switch (env) {
    case E_CLEAR:    *fsw = 0; break;
    case E_STICKY:   *fsw = sticky; break;
    case E_UNMASKED: *fsw = half ? sticky : 0; break;
    default:         *fsw = (r >> 33) & 1 ? sticky : 0; break;
    }
    *fsw = (uint16_t)(*fsw | *top << 11);
    /* tags, by physical register; ST(i) is physical (top + i) & 7 */
    uint8_t t = (uint8_t)(r >> 40);
    const uint8_t st0 = (uint8_t)(1u << *top), st7 = (uint8_t)(1u << ((*top + 7) & 7));
    uint8_t sti = si < 8 ? (uint8_t)(1u << ((*top + si) & 7)) : 0;
    switch (env) {
    case E_EMPTY: t = (uint8_t)(t & ~st0); break;
    case E_FULL:  t = 0xFF; break;
    default:      t = (uint8_t)((t | st0 | sti) & ~(st7 & ~sti)); break;
    }
    *ftw = t;
}

#define N_IN  25
#define N_OUT 32

static void record(unsigned g, unsigned rc, unsigned pc, unsigned env, const uint64_t *in,
                   const uint64_t *out)
{
    group *gr = &groups[g][rc][pc][env];
    if (!gr->count)
        gr->hash = UINT64_C(0xCBF29CE484222325);
    for (unsigned k = 0; k < N_IN; k++)
        mix(&gr->hash, in[k]);
    for (unsigned k = 0; k < N_OUT; k++)
        mix(&gr->hash, out[k]);
    gr->count++;
    if (dump && (!dump_only || !strcmp(dump_only, forms[g].name))) {
        /* in: desc fcw fsw ftw ST0 b; out: fsw ftw ST0 ST1 (by the new TOP) RAX RFLAGS mem
         * status */
        fprintf(dump, "%s %s %s %s %06llx %04llx %04llx %02llx %04llx:%016llx %04llx:%016llx"
                " -> %04llx %02llx %04llx:%016llx %04llx:%016llx %04llx %03llx %016llx %04llx %llx\n",
                forms[g].name, rcname[rc], pcname[pc], envname[env],
                (unsigned long long)in[0], (unsigned long long)in[1], (unsigned long long)in[2],
                (unsigned long long)in[3], (unsigned long long)in[5], (unsigned long long)in[4],
                (unsigned long long)in[7], (unsigned long long)in[6],
                (unsigned long long)out[1], (unsigned long long)out[2],
                (unsigned long long)out[25], (unsigned long long)out[24],
                (unsigned long long)out[27], (unsigned long long)out[26],
                (unsigned long long)out[3], (unsigned long long)out[4],
                (unsigned long long)out[5], (unsigned long long)out[28],
                (unsigned long long)out[6]);
    }
}

static void put_mem(const pcase *p)
{
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), MEM_BASE, p->win, WIN) == UAM_OK, "memory");
}

static uint64_t mem_word(uint64_t addr)
{
    uint64_t v = 0;
    x86_lin_read(cpu, addr, 8, &v, false);
    return v;
}

/* x86_state with the fields the helper may change cleared. */
static void state_masked(x86_state *out)
{
    memcpy(out, x86_st(cpu), sizeof *out);
    memset(out->fpr, 0, sizeof out->fpr);
    out->fpu_ip = out->fpu_dp = 0;
    out->fpu_op = 0;
    out->pend_valid = false;
    out->pend_vec = 0;
    out->pend_has_err = false;
    out->pend_err = 0;
}

static x86_state st_before, st_after;

static void run_form(unsigned g, unsigned rc, unsigned pc, unsigned env)
{
    const form *f = &forms[g];
    const bool nm = !strcmp(f->name, "nm");
    const unsigned stride = env == E_EMPTY || env == E_FULL ? 8 : 1;
    x86_state *xs = x86_st(cpu);
    for (unsigned k = 0; k < n_cases; k += stride) {
        const pcase *p = &cases[k];
        uint16_t fcw, fsw;
        uint8_t ftw;
        unsigned top;
        unsigned crc = rc, cpc = pc;
        if (rc == ANY) {
            crc = (unsigned)(p->r2 >> 60) & 3;
            cpc = (unsigned)(p->r2 >> 62) & 3;
        }
        case_words(f, p, env, crc, cpc, &fcw, &fsw, &ftw, &top);
        const unsigned si = second(f, p->desc);
        for (unsigned i = 0; i < 8; i++) {
            x80 v = p->regs[i];
            if (i == si)
                v = p->b;
            if (i == 0)
                v = p->a;
            xs->fpr[(top + i) & 7].m = v.m;
            xs->fpr[(top + i) & 7].se = v.se;
        }
        put_mem(p);
        wr(X86_OFF_FCW, 16, fcw);
        wr(X86_OFF_FSW, 16, fsw);
        wr(X86_OFF_FTW, 8, ftw);
        wr(X86_OFF_GPR(X86_RAX), 64, p->r1);
        x86_set_rflags(cpu, RFLAGS_ALWAYS_1 | ((uint32_t)p->r2 & (ARITH_FLAGS | RFLAGS_DF | RFLAGS_IF)));
        xs->fpu_ip = p->r2 >> 8 & 0xFFFFFFFF;
        xs->fpu_dp = p->r1 >> 8 & 0xFFFFFFFF;
        xs->fpu_op = (uint16_t)(p->r2 >> 40 & 0x7FF);
        xs->pend_valid = false;
        xs->pend_vec = 0;
        const uint64_t cr0 = xs->cr0;
        if (nm)
            xs->cr0 |= (p->r2 >> 59) & 1 ? CR0_EM : CR0_TS;
        uint8_t before[X86_REGFILE_SIZE];
        memcpy(before, cpu->regfile, sizeof before);
        state_masked(&st_before);
        uint64_t in[N_IN] = { p->desc, fcw, fsw, ftw, p->a.m, p->a.se, p->b.m, p->b.se,
                              rd(X86_OFF_GPR(X86_RAX), 64), x86_get_rflags(cpu), p->lin };
        for (unsigned i = 0; i < 8; i++) {
            in[11 + i] = xs->fpr[i].m ^ (uint64_t)xs->fpr[i].se << 48;
        }
        for (unsigned i = 0; i < 6; i++)
            in[19 + i] = mem_word(MEM_BASE + 16 * i + 8);

        uam_status st = UAM_OK;
        x86_h_x87(cpu, p->desc, p->lin, 0, &st);

        state_masked(&st_after);
        xs->cr0 = cr0;
        const unsigned op = p->desc & 0xFF, modrm = (p->desc >> 8) & 0xFF;
        const bool fnstsw_ax = op == 0xDF && modrm == 0xE0 && !(p->desc >> 16 & 1);
        const bool comi = !(p->desc >> 16 & 1) && (op == 0xDB || op == 0xDF)
                       && ((modrm >> 3 & 7) == 5 || (modrm >> 3 & 7) == 6);
        bool others = true;
        for (unsigned b = 0; b < X86_REGFILE_SIZE; b++) {
            bool allowed = (b >= X86_OFF_FCW && b < X86_OFF_FTW + 1)
                        || (fnstsw_ax && b - X86_OFF_GPR(X86_RAX) < 2)
                        || (comi && b >= X86_OFF_FLAG(0) && b < X86_OFF_RFLAGS_HI + 4);
            if (!allowed && cpu->regfile[b] != before[b])
                others = false;
        }
        CHECK(others, "%s %s %s %s case %u: another register written", f->name, rcname[rc],
              pcname[pc], envname[env], k);
        CHECK(!memcmp(&st_before, &st_after, sizeof st_before),
              "%s %s %s %s case %u: other hart state written", f->name, rcname[rc], pcname[pc],
              envname[env], k);
        const unsigned ntop = (unsigned)(rd(X86_OFF_FSW, 16) >> 11) & 7;
        uint64_t out[N_OUT] = { rd(X86_OFF_FCW, 16), rd(X86_OFF_FSW, 16), rd(X86_OFF_FTW, 8),
                                rd(X86_OFF_GPR(X86_RAX), 64), x86_get_rflags(cpu),
                                mem_word(p->lin), (uint64_t)st << 16
                                    | (uint64_t)xs->pend_valid << 8
                                    | (xs->pend_valid ? xs->pend_vec : 0),
                                xs->fpu_ip, xs->fpu_dp, xs->fpu_op };
        for (unsigned i = 0; i < 14; i++)
            out[10 + i] = mem_word(MEM_BASE + 8 * i);
        out[28] = mem_word(p->lin + 8) & 0xFFFF;
        for (unsigned i = 0; i < 2; i++) {
            out[24 + 2 * i] = xs->fpr[(ntop + i) & 7].m;
            out[25 + 2 * i] = xs->fpr[(ntop + i) & 7].se;
        }
        uint64_t regs = UINT64_C(0xCBF29CE484222325);
        for (unsigned i = 0; i < 8; i++) {
            mix(&regs, xs->fpr[i].m);
            mix(&regs, xs->fpr[i].se);
        }
        out[29] = regs;
        out[30] = mem_word(MEM_BASE + 112);
        out[31] = mem_word(MEM_BASE + 120);
        record(g, rc, pc, env, in, out);
    }
}

static unsigned long total_cases;

static bool use_rc(const form *f, unsigned rc) { return f->round ? rc < 4 : rc == ANY; }

static void run_all(void)
{
    for (unsigned g = 0; g < N_FORMS; g++) {
        gen_cases(g);
        const form *f = &forms[g];
        for (unsigned rc = 0; rc < 5; rc++)
            for (unsigned pc = 0; pc < 5; pc++) {
                if (!use_rc(f, rc) || !use_rc(f, pc))
                    continue;
                for (unsigned env = 0; env < N_ENVS; env++) {
                    run_form(g, rc, pc, env);
                    total_cases += (n_cases + (env >= E_EMPTY ? 7 : 0)) / (env >= E_EMPTY ? 8 : 1);
                }
            }
    }
}

/* ---- the golden file ------------------------------------------------------------- */

static bool used(unsigned g, unsigned rc, unsigned pc, unsigned env)
{
    return groups[g][rc][pc][env].count != 0;
}

static int write_golden(const char *path)
{
    FILE *fp = fopen(path, "w");
    if (!fp) {
        perror(path);
        return 1;
    }
    fprintf(fp, "# test_x87: form, rounding control, precision control, environment, cases, hash\n");
    for (unsigned g = 0; g < N_FORMS; g++)
        for (unsigned rc = 0; rc < 5; rc++)
            for (unsigned pc = 0; pc < 5; pc++)
                for (unsigned env = 0; env < N_ENVS; env++)
                    if (used(g, rc, pc, env))
                        fprintf(fp, "%s %s %s %s %u %016llx\n", forms[g].name, rcname[rc],
                                pcname[pc], envname[env], groups[g][rc][pc][env].count,
                                (unsigned long long)groups[g][rc][pc][env].hash);
    fclose(fp);
    return 0;
}

static int find(const char *const *names, unsigned n, const char *s)
{
    for (unsigned k = 0; k < n; k++)
        if (!strcmp(names[k], s))
            return (int)k;
    return -1;
}

static unsigned n_groups, n_skipped;

static void check_golden(const char *path)
{
    FILE *fp = fopen(path, "r");
    CHECK(fp != NULL, "open %s", path);
    if (!fp)
        return;
    static bool seen[N_FORMS][5][5][N_ENVS];
    char line[256];
    while (fgets(line, sizeof line, fp)) {
        if (line[0] == '#' || line[0] == '\n')
            continue;
        char name[32], rcs[8], pcs[8], envs[16];
        unsigned count;
        unsigned long long hash;
        if (sscanf(line, "%31s %7s %7s %15s %u %llx", name, rcs, pcs, envs, &count, &hash) != 6) {
            CHECK(0, "golden line: %s", line);
            continue;
        }
        int g = -1;
        for (unsigned k = 0; k < N_FORMS; k++)
            if (!strcmp(forms[k].name, name))
                g = (int)k;
        int rc = find(rcname, 5, rcs), pc = find(pcname, 5, pcs), env = find(envname, N_ENVS, envs);
        if (g < 0 || rc < 0 || pc < 0 || env < 0
            || !used((unsigned)g, (unsigned)rc, (unsigned)pc, (unsigned)env)) {
            CHECK(0, "golden line names no group: %s", line);
            continue;
        }
        seen[g][rc][pc][env] = true;
        if (forms[g].trans && !HOST_LD_X87) {
            n_skipped++;
            continue;
        }
        const group *gr = &groups[g][rc][pc][env];
        CHECK(gr->count == count && gr->hash == hash,
              "%s %s %s %s: got %u cases hash %016llx, golden %u %016llx", name, rcs, pcs, envs,
              gr->count, (unsigned long long)gr->hash, count, hash);
    }
    fclose(fp);
    for (unsigned g = 0; g < N_FORMS; g++)
        for (unsigned rc = 0; rc < 5; rc++)
            for (unsigned pc = 0; pc < 5; pc++)
                for (unsigned env = 0; env < N_ENVS; env++)
                    if (used(g, rc, pc, env)) {
                        n_groups++;
                        CHECK(seen[g][rc][pc][env], "%s %s %s %s missing from the golden file",
                              forms[g].name, rcname[rc], pcname[pc], envname[env]);
                    }
}

/* ---- timing ------------------------------------------------------------------------- */

static uint64_t no_exec(void *env, uint64_t a, uint64_t b, uint64_t c, uam_status *st)
{
    (void)env;
    (void)a;
    (void)b;
    (void)c;
    (void)st;
    return 0;
}

static uint64_t (*volatile exec_fn)(void *, uint64_t, uint64_t, uint64_t, uam_status *) =
    x86_h_x87;

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

typedef struct tcase {
    uint64_t desc, lin;
    uint16_t fcw, fsw;
    uint8_t ftw, top, si;
    x80 a, b;
} tcase;

#define T_PASSES 16u
#define T_RUNS   5u

/* Best of five: 16 passes over the cases, each placing ST(0), the second register operand,
 * FCW, FSW and FTW, then the call through exec_fn. Memory operands stay as the last case
 * placed them (in RAM, so a load costs what it costs). */
static uint64_t time_form(const tcase *tc, unsigned n)
{
    x86_state *xs = x86_st(cpu);
    uint64_t best = UINT64_MAX;
    for (unsigned run = 0; run < T_RUNS; run++) {
        uint64_t t0 = now_ns();
        for (unsigned pass = 0; pass < T_PASSES; pass++)
            for (unsigned k = 0; k < n; k++) {
                uam_status st = UAM_OK;
                const tcase *t = &tc[k];
                xs->fpr[(t->top + t->si) & 7].m = t->b.m;
                xs->fpr[(t->top + t->si) & 7].se = t->b.se;
                xs->fpr[t->top].m = t->a.m;
                xs->fpr[t->top].se = t->a.se;
                wr(X86_OFF_FCW, 16, t->fcw);
                wr(X86_OFF_FSW, 16, t->fsw);
                wr(X86_OFF_FTW, 8, t->ftw);
                exec_fn(cpu, t->desc, t->lin, 0, &st);
            }
        uint64_t dt = now_ns() - t0;
        if (dt < best)
            best = dt;
    }
    return best;
}

/* The clear environment; RC nearest with PC extended, and RC down with PC double. */
static void time_all(const char *only)
{
    printf("# form\trc\tpc\tcases\tns per helper call (best of %u, %u passes)\n", T_RUNS,
           T_PASSES);
    for (unsigned g = 0; g < N_FORMS; g++) {
        const form *f = &forms[g];
        if ((only && strcmp(only, f->name)) || !strcmp(f->name, "ud") || !strcmp(f->name, "nm"))
            continue;
        gen_cases(g);
        tcase *tc = malloc(n_cases * sizeof *tc);
        if (!tc) {
            fprintf(stderr, "out of memory\n");
            exit(1);
        }
        for (unsigned v = 0; v < 2; v++) {
            const unsigned rc = v ? 1 : 0, pc = v ? 2 : 3;
            if (!f->round && v)
                break;
            for (unsigned k = 0; k < n_cases; k++) {
                const pcase *p = &cases[k];
                unsigned top;
                case_words(f, p, E_CLEAR, rc, pc, &tc[k].fcw, &tc[k].fsw, &tc[k].ftw, &top);
                tc[k].desc = p->desc;
                tc[k].lin = p->lin;
                tc[k].top = (uint8_t)top;
                unsigned si = second(f, p->desc);
                tc[k].si = (uint8_t)(si < 8 ? si : 1);
                tc[k].a = p->a;
                tc[k].b = si < 8 ? p->b : p->regs[1];
            }
            if (f->mem)
                put_mem(&cases[0]);
            exec_fn = x86_h_x87;
            uint64_t with = time_form(tc, n_cases);
            exec_fn = no_exec;
            uint64_t without = time_form(tc, n_cases);
            exec_fn = x86_h_x87;
            uint64_t calls = (uint64_t)n_cases * T_PASSES;
            uint64_t net = with > without ? with - without : 0;
            uint64_t c100 = net * 100 / calls;
            printf("%s\t%s\t%s\t%u\t%llu.%02llu\n", f->name, rcname[rc], pcname[pc], n_cases,
                   (unsigned long long)(c100 / 100), (unsigned long long)(c100 % 100));
            fflush(stdout);
        }
        free(tc);
    }
}

int main(int argc, char **argv)
{
    const char *golden = NULL, *out = NULL;
    bool timing = false;
    if (argc >= 3 && !strcmp(argv[1], "--write")) {
        out = argv[2];
    } else if (argc >= 3 && !strcmp(argv[1], "--dump")) {
        dump = fopen(argv[2], "w");
        if (!dump) {
            perror(argv[2]);
            return 1;
        }
        dump_only = argc >= 4 ? argv[3] : NULL;
    } else if (argc >= 2 && !strcmp(argv[1], "--time")) {
        timing = true;
    } else if (argc == 2) {
        golden = argv[1];
    } else {
        fprintf(stderr, "usage: %s GOLDEN | --write FILE | --dump FILE [FORM] | --time [FORM]\n",
                argv[0]);
        return 2;
    }

    groups = calloc(N_FORMS, sizeof *groups);
    m = tm_new(&uam_isa_x86_64);
    if (!groups || !m || uam_bus_map_ram(uam_machine_bus(m), "ram", 0, RAM_SIZE) != UAM_OK) {
        fprintf(stderr, "machine init failed\n");
        return 1;
    }
    tm_seal_at(m, 0x1000);
    cpu = uam_machine_cpu(m, 0);

    if (timing) {
        time_all(argc >= 3 ? argv[2] : NULL);
    } else {
        run_all();
        if (dump) {
            fclose(dump);
        } else if (out) {
            int rc = write_golden(out);
            free(cases);
            free(pairs);
            free(groups);
            tm_free(m);
            return rc;
        } else {
            check_golden(golden);
            printf("test_x87: %u groups (%u transcendental groups skipped on this host), %lu cases, "
                   "%d checks, %d failed\n", n_groups, n_skipped, total_cases, n_checks, n_failed);
        }
    }
    free(cases);
    free(pairs);
    free(groups);
    tm_free(m);
    return n_failed ? 1 : 0;
}
