/*
 * test_mips_fpu.c - The MIPS FPU helper (isa/mips32/mips_fpu.c) against the PIC32
 * self-test's vectors (tests/firmware-pic32/gen_fpvectors.py: exact rational arithmetic,
 * legacy NaNs, tininess before rounding, the default NaN), run through the helper
 * directly, so that MIPS float is checked without the PIC32 cross compiler. Each vector
 * runs as the self-test runs it (fptest.c): the operands in $f2, $f4, $f6 as 64-bit
 * registers, FCSR = the rounding mode, the instruction, then $f0 (or FCC3 for a compare)
 * and FCSR.Cause; with Status.FR = 1 and again with FR = 0, where a double is the even/odd
 * pair and a single the even register's word, which the 64-bit slots of fptest.c's
 * MTC1/MTHC1 also give.
 *
 * Integer arithmetic only: the test uses no floating point of the host.
 */
#include <stdio.h>
#include <string.h>

#include "test_machine.h"
#include "uam/isa/mips32.h"
#include "mips.h"
#include "mips_fpvectors.h"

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

enum { F_S = 16, F_D = 17, F_W = 20, F_L = 21 };

static uint32_t cop1(unsigned fmt, unsigned fn, unsigned ft, unsigned fs, unsigned fd)
{
    return 0x11u << 26 | fmt << 21 | ft << 16 | fs << 11 | fd << 6 | fn;
}

/* fd = fs * ft +- fr (kind 4 MADD .. 7 NMSUB), fmt3 0 single, 1 double */
static uint32_t cop1x(unsigned kind, unsigned fmt3, unsigned fr, unsigned ft, unsigned fs,
                      unsigned fd)
{
    return 0x13u << 26 | fr << 21 | ft << 16 | fs << 11 | fd << 6 | kind << 3 | fmt3;
}

/* The instruction of a vector's op, as fptest.c writes it ($f0 = op $f2, $f4; madd: $f6
 * the addend; compares into FCC3); *single: the result is 32 bits wide; *cmp: a compare. */
static uint32_t insn_of(unsigned op, bool *single, bool *cmp)
{
    *single = false;
    *cmp = false;
    switch (op) {
    case FP_ADD_S:     *single = true; return cop1(F_S, 0, 4, 2, 0);
    case FP_SUB_S:     *single = true; return cop1(F_S, 1, 4, 2, 0);
    case FP_MUL_S:     *single = true; return cop1(F_S, 2, 4, 2, 0);
    case FP_DIV_S:     *single = true; return cop1(F_S, 3, 4, 2, 0);
    case FP_SQRT_S:    *single = true; return cop1(F_S, 4, 0, 2, 0);
    case FP_ADD_D:     return cop1(F_D, 0, 4, 2, 0);
    case FP_SUB_D:     return cop1(F_D, 1, 4, 2, 0);
    case FP_MUL_D:     return cop1(F_D, 2, 4, 2, 0);
    case FP_DIV_D:     return cop1(F_D, 3, 4, 2, 0);
    case FP_SQRT_D:    return cop1(F_D, 4, 0, 2, 0);
    case FP_CVT_S_D:   *single = true; return cop1(F_D, 32, 0, 2, 0);
    case FP_CVT_D_S:   return cop1(F_S, 33, 0, 2, 0);
    case FP_CVT_W_D:   *single = true; return cop1(F_D, 36, 0, 2, 0);
    case FP_ROUND_W_D: *single = true; return cop1(F_D, 12, 0, 2, 0);
    case FP_TRUNC_W_D: *single = true; return cop1(F_D, 13, 0, 2, 0);
    case FP_CEIL_W_D:  *single = true; return cop1(F_D, 14, 0, 2, 0);
    case FP_FLOOR_W_D: *single = true; return cop1(F_D, 15, 0, 2, 0);
    case FP_CVT_W_S:   *single = true; return cop1(F_S, 36, 0, 2, 0);
    case FP_CVT_L_D:   return cop1(F_D, 37, 0, 2, 0);
    case FP_CVT_D_W:   return cop1(F_W, 33, 0, 2, 0);
    case FP_CVT_S_W:   *single = true; return cop1(F_W, 32, 0, 2, 0);
    case FP_CVT_D_L:   return cop1(F_L, 33, 0, 2, 0);
    case FP_CVT_S_L:   *single = true; return cop1(F_L, 32, 0, 2, 0);
    case FP_C_OLT_D:   *cmp = true; return cop1(F_D, 48 + 4, 4, 2, 3 << 2);
    case FP_C_UEQ_D:   *cmp = true; return cop1(F_D, 48 + 3, 4, 2, 3 << 2);
    case FP_C_LT_D:    *cmp = true; return cop1(F_D, 48 + 12, 4, 2, 3 << 2);
    case FP_C_NGLE_S:  *cmp = true; return cop1(F_S, 48 + 9, 4, 2, 3 << 2);
    case FP_MADD_D:    return cop1x(4, 1, 6, 4, 2, 0);
    case FP_NMSUB_S:   *single = true; return cop1x(7, 0, 6, 4, 2, 0);
    case FP_ABS_D:     return cop1(F_D, 5, 0, 2, 0);
    case FP_NEG_S:     *single = true; return cop1(F_S, 7, 0, 2, 0);
    default:           return 0;
    }
}

static unsigned run(uam_cpu *cpu, bool fr)
{
    unsigned bad = 0;
    for (unsigned k = 0; k < sizeof FPV / sizeof FPV[0]; k++) {
        const struct fpvec *v = &FPV[k];
        bool single, cmp;
        uint32_t insn = insn_of(v->op, &single, &cmp);
        uam_cpu_reg_write(cpu, MIPS_FPR_OFF(0), 64, UINT64_C(0x5A5A5A5A5A5A5A5A));
        uam_cpu_reg_write(cpu, MIPS_FPR_OFF(2), 64, v->a);
        uam_cpu_reg_write(cpu, MIPS_FPR_OFF(4), 64, v->b);
        uam_cpu_reg_write(cpu, MIPS_FPR_OFF(6), 64, v->c);
        uam_cpu_reg_write(cpu, MIPS_FCSR_OFF, 32, v->rm);
        uam_status st = UAM_OK;
        mips_fpu_op(cpu, insn, 0, 0, &st);
        uint32_t fcsr = (uint32_t)uam_cpu_reg_read(cpu, MIPS_FCSR_OFF, 32);
        uint64_t r = cmp ? (fcsr >> 27) & 1 : uam_cpu_reg_read(cpu, MIPS_FPR_OFF(0), 64);
        uint64_t want = v->r;
        if (single) {
            r &= 0xFFFFFFFFu;
            want &= 0xFFFFFFFFu;
        }
        unsigned cause = (fcsr >> 12) & 0x1F;
        if (r != want || cause != v->cause || st != UAM_OK) {
            bad++;
            CHECK(0, "FR=%d vector %u (op %u, rm %u, a %016llx b %016llx c %016llx): "
                  "result %016llx cause %02x status %d, want %016llx cause %02x",
                  fr, k, v->op, v->rm, (unsigned long long)v->a, (unsigned long long)v->b,
                  (unsigned long long)v->c, (unsigned long long)r, cause, (int)st,
                  (unsigned long long)want, v->cause);
        } else {
            CHECK(1, "vector");
        }
    }
    return bad;
}

int main(void)
{
    uam_machine *m = tm_new(&uam_isa_mips32);
    if (!m || uam_mips_configure(uam_machine_hart(m, 0), &uam_mips_mz_ref) != UAM_OK) {
        fprintf(stderr, "machine init failed\n");
        return 1;
    }
    tm_seal_at(m, 0);
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    unsigned bad = 0;
    for (int fr = 1; fr >= 0; fr--) {
        uint32_t status = ST_CU1 | (fr ? ST_FR : 0);
        CHECK(cpu->isa->sysreg_write(cpu, CP0_STATUS, status) == UAM_OK, "Status");
        CHECK((cpu->priv & (MIPS_PRIV_CU1 | MIPS_PRIV_FR)) == (MIPS_PRIV_CU1 | (fr ? MIPS_PRIV_FR : 0)),
              "CU1 and FR in the translation tag");
        bad += run(cpu, fr);
    }
    tm_free(m);
    printf("test_mips_fpu: %u vectors x 2 register models, %d checks, %d failed\n",
           (unsigned)(sizeof FPV / sizeof FPV[0]), n_checks, n_failed);
    return n_failed || bad ? 1 : 0;
}
