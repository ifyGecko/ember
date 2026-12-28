/*
 * test_fprofile.c - The F profile (docs/uam-isa.md section 7.8): its ops as IR blocks
 * against the software float core's vectors, and the profile's place in the core.
 *
 *   test_fprofile VECTORS     (VECTORS: build/tests/fp_vectors.txt, from
 *                              tests/fp/gen_fp_vectors.py)
 *
 * Four parts:
 *   1. the IR: the verifier (an F op only where the ISA declared the profile; each op's
 *      operands, widths and aux; FENV paired with the FMA after it), the printer, the
 *      builder's emitters, the optimizer keeping every F op;
 *   2. every vector of the file whose operation is an F op on binary32 and binary64 values
 *      (add, sub, mul, div, sqrt, fma, cvt, widen, toi, fromi, cmp, class: every rounding
 *      mode, rule set, ftz, daz and wrap the file has), as a block of IMARK, the operands
 *      (each a GET of the register file or an immediate, by turns), the op, a PUT of its
 *      result and an EXIT, run on every backend below from a hart whose flag words hold
 *      something already: the result's bits, acc (what it held, ORed with the vector's
 *      flags), last (the vector's flags with UAM_FP_LAST_SET for a reporting op, ORed into
 *      what it held for an op with UAM_F_REPORT_OR, else what it held) and res (the result's
 *      class with UAM_F_RCLASS, the compare's outcome beside the class it held with
 *      UAM_F_RCMP, else what it held). Each vector runs as a plain op, as a reporting one and
 *      with the extended reports (UAM_F_REPORT or UAM_F_REPORT_OR by turns, RCLASS or RCMP,
 *      a binary32 result widened with UAM_F_WIDEN); FTOI also with its invalid-result
 *      constant and toward zero by aux; env with junk in its ignored bits by turns; FCMP
 *      without env where env is 0;
 *   3. the backends: the interpreter on the block as lifted and as optimized, and the JIT,
 *      where the host has one, on both: every block compiled natively (each F op a call of
 *      the core's entry point, REDESIGN 20.8, or on the x86-64 JIT a host instruction where
 *      the native path's rules allow) and equal to the interpreter in the result and the
 *      whole flag word; each plain case at env 0 runs once more from an accumulator holding
 *      INEXACT and ROUNDED_UP, so that the native path keeps what its checks let through;
 *   4. the core: the fit rule (sealing refuses a pass that does not know F on a hart whose
 *      ISA declares it, and so does placing one on a sealed world's hart), cpu->fp.arch set
 *      at sealing, the fold before a save, a register read and a register write (also when
 *      only the result word holds something), and a restore and a reset clearing the words.
 *
 * A digest of every vector's outcome is printed (and one of the extended reports' cases),
 * the same from both builds of this test
 * (`fprofile`, and `fprofile-portable` with the core compiled with UAM_FP_PORTABLE) on every
 * host.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/bus.h"
#include "uam/debug.h"
#include "uam/exec.h"
#include "uam/fp.h"
#include "uam/instrument.h"
#include "uam/ir.h"
#include "uam/isa.h"
#include "uam/isa/riscv.h"
#include "uam/machine.h"
#include "uam/rules.h"
#include "uam/space.h"
#include "uam/snapshot.h"
#include "uam/world.h"

#include "../../src/exec/jit.h"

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

#define NONE UAM_REF_NONE

/* ---- the test ISA and hart ------------------------------------------------------------ */

#define REGFILE 64u
#define OFF_A   0u
#define OFF_B   8u
#define OFF_C   16u
#define OFF_ENV 24u
#define OFF_R   32u
#define PC0     0x1000u

static const uam_isa f_isa = {
    .name = "fprofile", .addr_width = 64, .byte_order = UAM_ORDER_LITTLE,
    .regfile_size = REGFILE, .profiles = UAM_PROFILE_F, .fp_arch = &uam_fp_sse,
};

static uam_cpu  cpu;
static uint8_t  regfile[REGFILE];
static uint64_t temps[64];

static uam_verify_ctx vctx(uint32_t profiles)
{
    return (uam_verify_ctx){ .regfile_size = REGFILE, .profiles = profiles };
}

static bool verifies(const uam_block *blk, uint32_t profiles, char *err, size_t n)
{
    uam_verify_ctx vc = vctx(profiles);
    return uam_verify(blk, &vc, err, n);
}

/* ---- 1. the IR ---------------------------------------------------------------------- */

/* One block: imark, two 64-bit GETs and an env GET, then `emit`, then exit. */
typedef void (*emit_fn)(uam_builder *b, uam_ref x, uam_ref y, uam_ref env);

static uam_block *small_block(uam_builder *b, emit_fn emit)
{
    uam_builder_begin(b, PC0);
    uam_imark(b, PC0, 4);
    uam_ref x = uam_get(b, 64, OFF_A), y = uam_get(b, 64, OFF_B), env = uam_get(b, 32, OFF_ENV);
    emit(b, x, y, env);
    uam_exit(b, NONE, uam_imm(b, PC0 + 4), UAM_EXIT_JUMP);
    return uam_builder_finish(b);
}

static void e_add(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_put(b, 64, OFF_R, uam_fop(b, UAM_OP_FADD, 64, 0, x, y, env), NONE);
}
static void e_add_s(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_put(b, 32, OFF_R, uam_fop(b, UAM_OP_FADD, 64, UAM_F_RF32 | UAM_F_REPORT, x, y, env), NONE);
}
static void e_reports(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_put(b, 64, OFF_R, uam_fop(b, UAM_OP_FADD, 64,
                                  UAM_F_RF32 | UAM_F_WIDEN | UAM_F_REPORT_OR | UAM_F_RCLASS,
                                  x, y, env), NONE);
    uam_put(b, 64, OFF_C, uam_fop(b, UAM_OP_FCVT, 64, UAM_F_REPORT | UAM_F_RCLASS | UAM_F_WIDEN,
                                  y, NONE, env), NONE);
    uam_put(b, 8, OFF_C + 1, uam_fop(b, UAM_OP_FCMP, 64, UAM_F_RCMP, x, y, NONE), NONE);
    uam_put(b, 64, OFF_A, uam_fma(b, 64, UAM_F_RCLASS | UAM_F_FMA(UAM_FP_ORDER_ADB), x, y, x, env),
            NONE);
}
static void e_bad_both(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_fop(b, UAM_OP_FMUL, 64, UAM_F_REPORT | UAM_F_REPORT_OR, x, y, env);
}
static void e_bad_widen(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_fop(b, UAM_OP_FSUB, 64, UAM_F_WIDEN, x, y, env);   /* WIDEN needs RF32 */
}
static void e_bad_widen32(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    (void)y;
    uam_fop(b, UAM_OP_FCVT, 32, UAM_F_WIDEN, uam_unop(b, UAM_OP_TRUNC, 32, x), NONE, env);
}
static void e_bad_rcmp(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_fop(b, UAM_OP_FDIV, 64, UAM_F_RCMP, x, y, env);
}
static void e_bad_rclass(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_fop(b, UAM_OP_FCMP, 64, UAM_F_RCLASS, x, y, env);
}
static void e_add_dead(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_fop(b, UAM_OP_FADD, 64, 0, x, y, env);   /* the result unused: the op stays */
    uam_fop(b, UAM_OP_FADD, 64, 0, x, y, env);   /* the same again: not merged */
}
static void e_fma(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_put(b, 64, OFF_R, uam_fma(b, 64, UAM_F_FMA(UAM_FP_NEG_ADDEND), x, y, x, env), NONE);
}
static void e_fma_alone(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    (void)env;
    uam_emit(b, UAM_OP_FMA, 64, 0, 0, NONE, x, y, x, 64);
}
static void e_fenv_alone(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    (void)x; (void)y;
    uam_emit(b, UAM_OP_FENV, 32, 0, 0, NONE, env, NONE, NONE, 0);
}
static void e_bad_aux(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_fop(b, UAM_OP_FADD, 64, UAM_F_SIGNED, x, y, env);
}
static void e_bad_rf32(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    (void)y;
    uam_ref t = uam_unop(b, UAM_OP_TRUNC, 32, x);
    uam_fop(b, UAM_OP_FSQRT, 32, UAM_F_RF32, t, NONE, env);   /* RF32 needs width 64 */
}
static void e_bad_width(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_ref t = uam_unop(b, UAM_OP_TRUNC, 16, x), u = uam_unop(b, UAM_OP_TRUNC, 16, y);
    uam_fop(b, UAM_OP_FMUL, 16, 0, t, u, env);
}
static void e_guarded(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_ref g = uam_binop(b, UAM_OP_EQ, 64, x, y);
    uam_emit(b, UAM_OP_FADD, 64, 0, 0, g, x, y, env, 64);
}
static void e_no_env(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    (void)env;
    uam_fop(b, UAM_OP_FDIV, 64, 0, x, y, NONE);
}
static void e_conv(uam_builder *b, uam_ref x, uam_ref y, uam_ref env)
{
    uam_ref s = uam_unop(b, UAM_OP_TRUNC, 32, y);
    uam_ref i = uam_fop(b, UAM_OP_FTOI, 64, UAM_F_SIGNED | UAM_F_TRUNC | UAM_F_INVCONST,
                        x, uam_imm(b, 0x80000000u), env);
    uam_ref w = uam_fop(b, UAM_OP_FCVT, 32, UAM_F_EXACT, s, NONE, NONE);
    uam_ref f = uam_fop(b, UAM_OP_FFROMI, 32, UAM_F_I64 | UAM_F_SCALE(-3), x, NONE, env);
    uam_ref k = uam_fop(b, UAM_OP_FCMP, 64, UAM_F_SIGNALLING, x, w, NONE);
    uam_ref c = uam_fop(b, UAM_OP_FCLASS, 64, 0, x, NONE, NONE);
    uam_put(b, 32, OFF_R, i, NONE);
    uam_put(b, 32, OFF_R + 4, f, NONE);
    uam_put(b, 8, OFF_C, k, NONE);
    uam_put(b, 8, OFF_C + 1, c, NONE);
}

/* The printed form of a block, into buf. */
static const char *printed(const uam_block *blk)
{
    static char buf[4096];
    FILE *f = fmemopen(buf, sizeof(buf), "w");
    uam_print_block(f, blk, NULL);
    fclose(f);
    return buf;
}

static void check_ir(void)
{
    uam_builder b;
    uam_builder_init(&b, 64);
    char err[256];

    /* the profile bit and the opcodes' place: after COST, in the base set's order */
    CHECK(UAM_OP_FADD == UAM_OP_COST + 1 && UAM_OP_FENV == UAM_OP_FADD + 11,
          "F ops appended after COST");
    for (int op = 0; op < UAM_OP__COUNT; op++) {
        const bool f = op >= UAM_OP_FADD && op <= UAM_OP_FENV;
        CHECK(!!(uam_opinfo_table[op].props & UAM_P_PROF_F) == f, "%s: profile bit",
              uam_opinfo_table[op].mnemonic);
        if (f)
            CHECK((uam_opinfo_table[op].props & UAM_P_EFFECT)
                  && !(uam_opinfo_table[op].props & (UAM_P_GUARD | UAM_P_FAULT)),
                  "%s: an effect, unguarded, never faulting", uam_opinfo_table[op].mnemonic);
    }

    uam_block *blk = small_block(&b, e_add);
    CHECK(!verifies(blk, 0, err, sizeof(err)) && strstr(err, "declares no F profile"),
          "an F op without the profile: %s", err);
    CHECK(verifies(blk, UAM_PROFILE_F, err, sizeof(err)), "fadd: %s", err);
    CHECK(strstr(printed(blk), "= fadd.64 t0, t1, t2\n") != NULL, "printed:\n%s", printed(blk));
    uam_block_free(blk);

    blk = small_block(&b, e_add_s);
    CHECK(verifies(blk, UAM_PROFILE_F, err, sizeof(err)), "fadd rf32: %s", err);
    CHECK(strstr(printed(blk), "t3:32  = fadd.64 t0, t1, t2 {rf32,report}\n") != NULL,
          "printed:\n%s", printed(blk));
    uam_block_free(blk);

    blk = small_block(&b, e_fma);
    CHECK(verifies(blk, UAM_PROFILE_F, err, sizeof(err)), "fenv, fma: %s", err);
    CHECK(strstr(printed(blk), "fenv.32 t2\n") && strstr(printed(blk), "= fma.64 t0, t1, t0 {neg=2}\n"),
          "printed:\n%s", printed(blk));
    uam_block_free(blk);

    blk = small_block(&b, e_conv);
    CHECK(verifies(blk, UAM_PROFILE_F, err, sizeof(err)), "conversions: %s", err);
    const char *p = printed(blk);
    CHECK(strstr(p, "= ftoi.64 t0, 0x80000000, t2 {signed,trunc,invconst}\n")
          && strstr(p, "= fcvt.32 t3 {exact}\n")
          && strstr(p, "= ffromi.32 t0, _, t2 {i64,scale=-3}\n")
          && strstr(p, "t7:8   = fcmp.64 t0, t5 {signalling}\n")
          && strstr(p, "t8:8   = fclass.64 t0\n"), "printed:\n%s", p);
    uam_block_free(blk);

    blk = small_block(&b, e_reports);
    CHECK(verifies(blk, UAM_PROFILE_F, err, sizeof(err)), "reports: %s", err);
    p = printed(blk);
    CHECK(strstr(p, "t3:64  = fadd.64 t0, t1, t2 {rf32,report-or,rclass,widen}\n")
          && strstr(p, "t4:64  = fcvt.64 t1, _, t2 {report,rclass,widen}\n")
          && strstr(p, "t5:8   = fcmp.64 t0, t1 {rcmp}\n")
          && strstr(p, "= fma.64 t0, t1, t0 {rclass,neg=8}\n"), "printed:\n%s", p);
    uam_block_free(blk);

    static const struct { emit_fn fn; const char *what, *why; } bad[] = {
        { e_fma_alone,  "an fma alone",        "must directly follow an fenv" },
        { e_fenv_alone, "an fenv alone",       "must directly precede an fma" },
        { e_bad_aux,    "fadd signed",         "bits the op does not take" },
        { e_bad_rf32,   "fsqrt.32 rf32",       "bits the op does not take" },
        { e_bad_width,  "fmul.16",             "width must be 32 or 64" },
        { e_guarded,    "a guarded fadd",      "does not accept a guard" },
        { e_no_env,     "an fdiv with no env", "missing operand env" },
        { e_bad_both,   "report and report-or", "report and report-or together" },
        { e_bad_widen,  "fsub widen",          "widen without rf32" },
        { e_bad_widen32, "fcvt.32 widen",      "bits the op does not take" },
        { e_bad_rcmp,   "fdiv rcmp",           "bits the op does not take" },
        { e_bad_rclass, "fcmp rclass",         "bits the op does not take" },
    };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(bad); k++) {
        blk = small_block(&b, bad[k].fn);
        CHECK(!verifies(blk, UAM_PROFILE_F, err, sizeof(err)) && strstr(err, bad[k].why),
              "%s: rejected for '%s', said '%s'", bad[k].what, bad[k].why, err);
        uam_block_free(blk);
    }

    /* the optimizer keeps every F op, an unused result's and a repeated one's too */
    blk = small_block(&b, e_add_dead);
    CHECK(uam_optimize(blk) && verifies(blk, UAM_PROFILE_F, err, sizeof(err)), "optimized: %s", err);
    unsigned n_f = 0;
    for (uint32_t i = 0; i < blk->n_insn; i++)
        n_f += blk->insn[i].op == UAM_OP_FADD;
    CHECK(n_f == 2, "the optimizer kept %u of 2 fadds", n_f);
    uam_block_free(blk);
    uam_builder_free(&b);
}

/* ---- 2. the vectors ------------------------------------------------------------------- */

enum { OP_ADD, OP_SUB, OP_MUL, OP_DIV, OP_SQRT, OP_FMA, OP_CVT, OP_WIDEN, OP_TOI, OP_FROMI,
       OP_CMP, OP_CLASS, N_OPS };
static const char *const op_names[N_OPS] = {
    "add", "sub", "mul", "div", "sqrt", "fma", "cvt", "widen", "toi", "fromi", "cmp", "class",
};
static const uam_opcode op_codes[N_OPS] = {
    UAM_OP_FADD, UAM_OP_FSUB, UAM_OP_FMUL, UAM_OP_FDIV, UAM_OP_FSQRT, UAM_OP_FMA, UAM_OP_FCVT,
    UAM_OP_FCVT, UAM_OP_FTOI, UAM_OP_FFROMI, UAM_OP_FCMP, UAM_OP_FCLASS,
};
static const char *const fmt_names[3] = { "b32", "b64", "x80" };
static const char *const rm_names[5] = { "rne", "rtz", "rup", "rdn", "rmm" };
static const uam_fp_arch *const archs[5] = {
    &uam_fp_mips, &uam_fp_ppc, &uam_fp_xtensa, &uam_fp_sse, &uam_fp_x87,
};

static int lookup(const char *const *names, unsigned n, const char *s)
{
    for (unsigned k = 0; k < n; k++)
        if (!strcmp(names[k], s))
            return (int)k;
    return -1;
}

static bool parse_value(const char *s, uint16_t *se, uint64_t *m)
{
    if (strlen(s) != 20)
        return false;
    char a[5], b[17], *end;
    memcpy(a, s, 4);
    a[4] = 0;
    memcpy(b, s + 4, 16);
    b[16] = 0;
    *se = (uint16_t)strtoul(a, &end, 16);
    if (*end)
        return false;
    *m = strtoull(b, &end, 16);
    return !*end;
}

static void mix(uint64_t *h, uint64_t v)   /* FNV-1a over the eight bytes */
{
    for (unsigned k = 0; k < 8; k++) {
        *h ^= (v >> (8 * k)) & 0xFF;
        *h *= UINT64_C(0x100000001B3);
    }
}

/* One case: an F op, its operands, and what the hart's flag words hold before it. */
typedef struct fcase {
    uam_opcode op;
    unsigned   w;           /* the op's width */
    uint32_t   aux;
    uint32_t   env;
    bool       env_none;    /* FCMP: no env operand (env is 0) */
    const uam_fp_arch *arch;
    uint64_t   a, b, c;
    unsigned   form;        /* bit k: operand k (a, b, c, env) an immediate, else a GET */
    uint32_t   acc0, last0, res0; /* the flag words before */
} fcase;

typedef struct fout {
    uam_block_result r;
    uint64_t result;
    uint32_t acc, last, res;
} fout;

/* The case as a block: imark, the operands, the op, the result to the register file, exit. */
static uam_block *case_block(uam_builder *b, const fcase *k)
{
    const unsigned aw = k->op == UAM_OP_FFROMI ? ((k->aux & UAM_F_I64) ? 64 : 32) : k->w;
    const unsigned dw = uam_fop_dst_width(k->op, k->w, k->aux);
    const unsigned bw = k->op == UAM_OP_FTOI ? dw : k->w;
    const bool has_b = k->op == UAM_OP_FADD || k->op == UAM_OP_FSUB || k->op == UAM_OP_FMUL
                    || k->op == UAM_OP_FDIV || k->op == UAM_OP_FMA || k->op == UAM_OP_FCMP
                    || (k->op == UAM_OP_FTOI && (k->aux & UAM_F_INVCONST));
    const bool has_env = !k->env_none && k->op != UAM_OP_FCLASS
                      && !(k->op == UAM_OP_FCVT && (k->aux & UAM_F_EXACT));
    uam_builder_begin(b, PC0);
    uam_imark(b, PC0, 4);
    uam_ref a = (k->form & 1) ? uam_imm(b, k->a) : uam_get(b, aw, OFF_A);
    uam_ref bb = !has_b ? NONE : (k->form & 2) ? uam_imm(b, k->b) : uam_get(b, bw, OFF_B);
    uam_ref c = k->op != UAM_OP_FMA ? NONE : (k->form & 4) ? uam_imm(b, k->c) : uam_get(b, k->w, OFF_C);
    uam_ref env = !has_env ? NONE : (k->form & 8) ? uam_imm(b, k->env) : uam_get(b, 32, OFF_ENV);
    uam_ref r = k->op == UAM_OP_FMA ? uam_fma(b, k->w, k->aux, a, bb, c, env)
                                    : uam_fop(b, k->op, k->w, k->aux, a, bb, env);
    uam_put(b, dw, OFF_R, r, NONE);
    uam_exit(b, NONE, uam_imm(b, PC0 + 4), UAM_EXIT_JUMP);
    return uam_builder_finish(b);
}

static void put_le(unsigned off, uint64_t v, unsigned bytes)
{
    for (unsigned i = 0; i < bytes; i++)
        regfile[off + i] = (uint8_t)(v >> (8 * i));
}

static uint64_t get_le(unsigned off, unsigned bytes)
{
    uint64_t v = 0;
    for (unsigned i = 0; i < bytes; i++)
        v |= (uint64_t)regfile[off + i] << (8 * i);
    return v;
}

/* The backends a case runs on: the JIT's where the host has one (have_jit). */
enum { B_INTERP, B_INTERP_OPT, B_JIT, B_JIT_OPT, B__COUNT };
static const char *const bname[B__COUNT] = { "interp", "interp+opt", "jit", "jit+opt" };
static uam_exec ex;
static bool have_jit;

static void run_case(const fcase *k, const uam_block *blk, bool jit, fout *o)
{
    memset(regfile, 0xA5, sizeof(regfile));
    put_le(OFF_A, k->a, 8);
    put_le(OFF_B, k->b, 8);
    put_le(OFF_C, k->c, 8);
    put_le(OFF_ENV, k->env, 4);
    cpu.fp = (uam_cpu_fp){ k->arch, k->acc0, k->last0, k->res0 };
    if (jit) {
        uam_jit_chain ch = { .budget = 0, .link = false };
        for (unsigned i = 0; i < UAM_ARRAY_LEN(temps); i++)   /* nothing read from before */
            temps[i] = UINT64_C(0x5A5A5A5A5A5A5A5A) + i;
        uam_jit_run(ex.jit, blk, temps, &ch, &o->r);
    } else {
        o->r = uam_interp_block(&cpu, blk, &f_isa.helpers, temps);
    }
    o->result = get_le(OFF_R, uam_fop_dst_width(k->op, k->w, k->aux) / 8);
    o->acc = cpu.fp.acc;
    o->last = cpu.fp.last;
    o->res = cpu.fp.res;
}

static uint64_t digest = UINT64_C(0xCBF29CE484222325);
static uint64_t xdigest = UINT64_C(0xCBF29CE484222325);   /* of the extended reports' cases */
static unsigned long n_cases, n_vectors, per_op[N_OPS], per_arch[5], n_mismatch;
static bool jit_compiles = true;   /* every block was compiled by the JIT (part 3) */
static bool no_digest;             /* a case run again, kept out of the digests */

/* The format of an F op's float result (FCMP, FTOI: none, B64 given). */
static uam_fp_fmt result_fmt(const fcase *k)
{
    switch (k->op) {
    case UAM_OP_FCVT:   return k->w == 64 ? UAM_FP_B32 : UAM_FP_B64;
    case UAM_OP_FFROMI: return k->w == 64 ? UAM_FP_B64 : UAM_FP_B32;
    default:            return k->w == 32 || (k->aux & UAM_F_RF32) ? UAM_FP_B32 : UAM_FP_B64;
    }
}

/* The aux bits of case k's run with the extended reports: the flags replacing last or ORed
 * into it by turns (FTOI: ORed, its replacing run being the plain reporting one), the
 * result's class or a compare's outcome, a binary32 result widened. */
static uint32_t extend(const fcase *k, unsigned long seq)
{
    uint32_t aux = (seq >> 7 & 1) || k->op == UAM_OP_FTOI ? UAM_F_REPORT_OR : UAM_F_REPORT;
    switch (k->op) {
    case UAM_OP_FCMP:
        return aux | UAM_F_RCMP;
    case UAM_OP_FTOI:
        return aux;
    case UAM_OP_FCVT:
        return aux | UAM_F_RCLASS | (k->w == 64 ? UAM_F_WIDEN : 0);
    case UAM_OP_FFROMI:
        return aux | UAM_F_RCLASS;
    default:
        return aux | UAM_F_RCLASS | (k->aux & UAM_F_RF32 ? UAM_F_WIDEN : 0);
    }
}

/* Run case k, expecting `want` (the op's result in its format, before any widening) and
 * the vector's flags. */
static void check_case(uam_builder *b, const fcase *k, uint64_t want, uint32_t flags,
                       unsigned long lineno, int o)
{
    char err[256];
    uam_block *raw = case_block(b, k);
    if (!raw || !verifies(raw, UAM_PROFILE_F, err, sizeof(err))) {
        CHECK(0, "line %lu: the block does not verify: %s", lineno, raw ? err : "no memory");
        if (raw)
            uam_print_block(stderr, raw, NULL);
        uam_block_free(raw);
        return;
    }
    uam_block *opt = case_block(b, k);
    if (!opt || !uam_optimize(opt) || !verifies(opt, UAM_PROFILE_F, err, sizeof(err))) {
        CHECK(0, "line %lu: the optimized block does not verify: %s", lineno, err);
        uam_block_free(raw);
        uam_block_free(opt);
        return;
    }
    if (have_jit) {
        uam_jit_compile(ex.jit, raw);
        uam_jit_compile(ex.jit, opt);
        jit_compiles &= raw->backend != UAM_JIT_INTERP && opt->backend != UAM_JIT_INTERP;
    }
    const bool report = k->aux & UAM_F_REPORT, report_or = k->aux & UAM_F_REPORT_OR;
    const bool extended = k->aux & UAM_F_XBITS;
    const uint32_t want_acc = k->acc0 | flags;
    const uint32_t want_last = report    ? flags | UAM_FP_LAST_SET
                             : report_or ? k->last0 | flags | UAM_FP_LAST_SET : k->last0;
    uint32_t want_res = k->res0;
    if (k->aux & UAM_F_RCLASS)
        want_res = uam_fp_class(k->arch, result_fmt(k), (uam_fpv){ want, 0 })
                 | UAM_FP_RES_CLASS_SET;
    if (k->aux & UAM_F_RCMP)
        want_res = (k->res0 & (UAM_FP_RES_CLASS | UAM_FP_RES_CLASS_SET))
                 | (uint32_t)want << UAM_FP_RES_CMP_SHIFT | UAM_FP_RES_CMP_SET;
    if (k->aux & UAM_F_WIDEN)
        want = uam_fp_widen(UAM_FP_B64, UAM_FP_B32, uam_fp_b32((uint32_t)want)).m;
    for (int v = 0; v < B__COUNT; v++) {
        const bool jit = v == B_JIT || v == B_JIT_OPT;
        if (jit && !have_jit)
            continue;
        const uam_block *blk = v == B_INTERP || v == B_JIT ? raw : opt;
        if (jit && blk->backend == UAM_JIT_INTERP)
            continue;   /* counted by jit_compiles */
        fout got;
        run_case(k, blk, jit, &got);
        if (v == B_INTERP && !no_digest) {
            uint64_t *d = extended ? &xdigest : &digest;
            mix(d, got.result);
            mix(d, got.acc);
            mix(d, got.last);
            if (extended)
                mix(d, got.res);
        }
        const bool ok = got.r.kind == UAM_BR_NEXT && got.r.pc == PC0 + 4 && got.result == want
                     && got.acc == want_acc && got.last == want_last && got.res == want_res;
        n_checks++;
        if (!ok) {
            n_failed++;
            if (++n_mismatch <= 20) {
                fprintf(stderr, "MISMATCH line %lu (%s), %s: %s.%u aux 0x%x env 0x%x%s arch %s "
                        "form %u a %" PRIx64 " b %" PRIx64 " c %" PRIx64 "\n"
                        "  want %" PRIx64 " acc %08x last %08x res %08x\n"
                        "  got  %" PRIx64 " acc %08x last %08x res %08x (result kind %d pc 0x%"
                        PRIx64 ")\n",
                        lineno, op_names[o], bname[v], uam_opinfo_table[k->op].mnemonic, k->w,
                        k->aux, k->env, k->env_none ? " (none)" : "", k->arch->name, k->form,
                        k->a, k->b, k->c, want, want_acc, want_last, want_res, got.result,
                        got.acc, got.last, got.res, (int)got.r.kind, got.r.pc);
                uam_print_block(stderr, blk, NULL);
            }
        }
    }
    n_cases++;
    uam_block_free(raw);
    uam_block_free(opt);
}

static void check_vectors(const char *path)
{
    FILE *fp = fopen(path, "r");
    CHECK(fp != NULL, "open %s", path);
    if (!fp)
        return;
    uam_builder b;
    uam_builder_init(&b, 64);
    static char line[512];
    unsigned long declared = 0, lineno = 1, seq = 0;
    if (!fgets(line, sizeof line, fp) || sscanf(line, "# fp vectors 1 %lu", &declared) != 1) {
        CHECK(0, "%s: no count line", path);
        fclose(fp);
        return;
    }
    while (fgets(line, sizeof line, fp)) {
        lineno++;
        if (line[0] == '#' || line[0] == '\n')
            continue;
        char op[16], rfs[8], fs[8], as[16], rms[8], A[32], B[32], D[32], R[32];
        unsigned prec, ftz, daz, wrap, flags, x0, x1;
        unsigned long long arg0, arg1;
        if (sscanf(line, "%15s %7s %7s %15s %7s %u %u %u %u %llx %llx %31s %31s %31s -> %31s %x %x %x",
                   op, rfs, fs, as, rms, &prec, &ftz, &daz, &wrap, &arg0, &arg1, A, B, D, R,
                   &flags, &x0, &x1) != 18) {
            CHECK(0, "line %lu: malformed", lineno);
            continue;
        }
        const int o = lookup(op_names, N_OPS, op);
        const int rf = lookup(fmt_names, 3, rfs), f = lookup(fmt_names, 3, fs);
        const int rm = lookup(rm_names, 5, rms);
        int ai = -1;
        for (unsigned k = 0; k < 5; k++)
            if (!strcmp(archs[k]->name, as))
                ai = (int)k;
        /* binary32 and binary64 only, the format's own precision */
        if (o < 0 || rf < 0 || f < 0 || rf > 1 || f > 1 || rm < 0 || ai < 0 || prec)
            continue;
        uint16_t se[4];
        uint64_t a, bv, d, want;
        if (!parse_value(A, &se[0], &a) || !parse_value(B, &se[1], &bv)
            || !parse_value(D, &se[2], &d) || !parse_value(R, &se[3], &want)) {
            CHECK(0, "line %lu: unknown field", lineno);
            continue;
        }
        const unsigned F = f ? 64 : 32;
        fcase k = { .op = op_codes[o], .w = F, .arch = archs[ai], .a = a, .b = bv, .c = d,
                    .env = UAM_F_ENV(rm, ftz, daz, wrap) };
        switch (o) {
        case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_SQRT: case OP_FMA:
            if (rf > f)
                continue;
            k.aux = rf < f ? UAM_F_RF32 : 0;
            if (o == OP_FMA) {
                if (arg0 > 0xF)
                    continue;
                k.aux |= UAM_F_FMA(arg0);
            }
            break;
        case OP_CVT:
            if (rf == f)
                continue;
            break;
        case OP_WIDEN:
            if (rf != 1 || f != 0)
                continue;
            k.aux = UAM_F_EXACT;
            break;
        case OP_TOI: {
            const unsigned bits = (unsigned)(arg0 & 0xFF);
            const int64_t scale = (int64_t)arg1;
            if ((bits != 32 && bits != 64) || scale < -128 || scale > 127)
                continue;
            k.aux = (bits == 64 ? UAM_F_I64 : 0) | ((arg0 >> 8 & 1) ? UAM_F_SIGNED : 0)
                  | UAM_F_SCALE(scale);
            if (rm == UAM_FP_RTZ && (seq & 32)) {   /* toward zero by aux, whatever env says */
                k.aux |= UAM_F_TRUNC;
                k.env = UAM_F_ENV((seq >> 6) % 5, ftz, daz, wrap);
            }
            if (seq & 8) {   /* an invalid conversion gives operand b */
                k.aux |= UAM_F_INVCONST;
                k.b = (bits == 64 ? UINT64_C(0x8000000000000000) : 0x7FFFFFFFu) ^ (seq & 0xF0);
                if (flags & UAM_FP_INVALID)
                    want = k.b;
            }
            break;
        }
        case OP_FROMI: {
            const unsigned bits = (unsigned)(arg0 & 0xFF);
            const int64_t scale = (int64_t)arg1;
            if ((bits != 32 && bits != 64) || scale < -128 || scale > 127)
                continue;
            k.w = rf ? 64 : 32;
            k.aux = (bits == 64 ? UAM_F_I64 : 0) | ((arg0 >> 8 & 1) ? UAM_F_SIGNED : 0)
                  | UAM_F_SCALE(scale);
            if (bits == 32)
                k.a &= 0xFFFFFFFFu;   /* the op reads the low 32 bits: a 32-bit operand */
            break;
        }
        case OP_CMP:
            k.aux = arg0 ? UAM_F_SIGNALLING : 0;
            k.env_none = k.env == 0 && (seq & 16);
            break;
        case OP_CLASS:
            break;
        default:
            continue;
        }
        if (F == 32 && o != OP_FROMI)
            k.a &= 0xFFFFFFFFu;
        if (F == 32 && o != OP_TOI) {
            k.b &= 0xFFFFFFFFu;
            k.c &= 0xFFFFFFFFu;
        }
        if (o == OP_TOI && !(k.aux & UAM_F_I64))
            k.b &= 0xFFFFFFFFu;
        want &= uam_mask(uam_fop_dst_width(k.op, k.w, k.aux));
        if (seq & 64)
            k.env |= 0x5A5A0000u;   /* bits 8..31 are ignored */
        k.form = (unsigned)(seq % 16);
        k.acc0 = (seq & 1) ? UAM_FP_INV_DOMAIN | UAM_FP_INV_REM : 0;
        k.last0 = (seq & 4) ? UAM_FP_LAST_SET | UAM_FP_INV_REM : 0;
        k.res0 = (seq & 2) ? UAM_FP_RES_CLASS_SET | UAM_FP_C_INF | UAM_FP_RES_CMP_SET
                             | UAM_FP_UN << UAM_FP_RES_CMP_SHIFT : 0;
        n_vectors++;
        per_op[o]++;
        per_arch[ai]++;
        const bool reports = o != OP_CLASS && o != OP_WIDEN;
        for (unsigned r = 0; r < (reports ? 3u : 1u); r++) {
            fcase kr = k;
            if (r == 1)
                kr.aux |= UAM_F_REPORT;
            if (r == 2)   /* the extended reports (uam_fpj_*_x) */
                kr.aux |= extend(&kr, seq);
            check_case(&b, &kr, want, o == OP_CLASS || o == OP_WIDEN ? 0 : flags, lineno, o);
        }
        /* the plain op once more from an accumulator holding INEXACT and ROUNDED_UP: on the
         * x86-64 JIT one at env 0 then runs on the native path (jit_x86.c, its rule 5) and
         * goes cold only by the result and operand checks. Not in the digest. */
        if (have_jit && reports && (k.env & 0xFF) == 0) {
            fcase kn = k;
            kn.acc0 |= UAM_FP_INEXACT | UAM_FP_ROUNDED_UP;
            no_digest = true;
            check_case(&b, &kn, want, flags, lineno, o);
            no_digest = false;
        }
        seq++;
    }
    fclose(fp);
    uam_builder_free(&b);
    CHECK(n_vectors > 0, "no vector read");
}

/* ---- 4. the core: fit, sealing, folds, restore ----------------------------------------- */

static unsigned folds;
static uint32_t fold_acc, fold_last, fold_res;

static void test_fold(uam_cpu *c)
{
    folds++;
    fold_acc = c->fp.acc;
    fold_last = c->fp.last;
    fold_res = c->fp.res;
    c->fp.acc = c->fp.last = 0;   /* res: left to the core (uam_cpu_fp_fold) */
}

static uam_status pass_run(void *ctx, uam_block *blk)
{
    (void)ctx;
    (void)blk;
    return UAM_OK;
}

static void check_core(void)
{
    /* an ISA that declares F: RV32's module with the profile and a fold of the test's */
    static uam_isa rvf;
    rvf = uam_isa_rv32;
    rvf.name = "rv32-f";
    rvf.profiles = UAM_PROFILE_F;
    rvf.fp_arch = &uam_fp_mips;
    rvf.fp_fold = test_fold;
    static const uam_pass base = { .name = "base-only", .run = pass_run };
    static const uam_pass knows = { .name = "knows-f", .run = pass_run, .profiles = UAM_PROFILE_F };

    /* sealing refuses a pass that does not know F on a hart whose ISA declares it */
    uam_world *w = uam_world_new();
    uam_machine *m = uam_machine_new(w, "main");
    uam_hart *h = uam_machine_add_hart(m, "hart0", &rvf);
    CHECK(h && uam_hart_add_pass(h, &base) == UAM_OK, "a pass placed before sealing");
    fprintf(stderr, "(an expected refusal follows)\n");
    CHECK(uam_world_seal(w) == UAM_ERR_INVALID, "sealed with a pass that does not know F");
    const char *fe = uam_world_fit_error(w);
    CHECK(fe && strstr(fe, "hart0") && strstr(fe, "and pass base-only: profile F not known"),
          "fit error: %s", fe ? fe : "(none)");
    uam_world_free(w);

    /* the same pass on an ISA that declares nothing fits */
    w = uam_world_new();
    m = uam_machine_new(w, "main");
    h = uam_machine_add_hart(m, "hart0", &uam_isa_rv32);
    CHECK(h && uam_hart_add_pass(h, &base) == UAM_OK && uam_world_seal(w) == UAM_OK,
          "a base pass on a hart of no profile");
    CHECK(uam_hart_cpu(h)->fp.arch == NULL, "no profile: no float rules");
    uam_world_free(w);

    /* a pass that knows F fits; the rules are set at sealing; a later pass that does not
     * know F is refused */
    w = uam_world_new();
    m = uam_machine_new(w, "main");
    h = uam_machine_add_hart(m, "hart0", &rvf);
    CHECK(uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x1000) == UAM_OK, "map ram");
    CHECK(h && uam_hart_add_pass(h, &knows) == UAM_OK && uam_world_seal(w) == UAM_OK,
          "a pass that knows F");
    static const uint8_t spin[4] = { 0x6F, 0, 0, 0 };   /* 0: jal x0, 0 */
    CHECK(uam_space_load_bytes(uam_machine_space(m), 0, spin, sizeof(spin)) == UAM_OK,
          "load the loop");
    uam_cpu *c = uam_hart_cpu(h);
    CHECK(c->fp.arch == &uam_fp_mips && c->fp.acc == 0 && c->fp.last == 0 && c->fp.res == 0,
          "cpu->fp after sealing: arch %s", c->fp.arch ? c->fp.arch->name : "(none)");
    fprintf(stderr, "(an expected refusal follows)\n");
    CHECK(uam_hart_add_pass(h, &base) == UAM_ERR_INVALID, "a base pass placed after sealing");

    /* the folds: nothing while the words are 0; before a save, a register read and a
     * register write otherwise, each clearing them */
    uam_snapshot *s = NULL;
    folds = 0;
    CHECK(uam_snapshot_take(uam_world_machine(w, 0), &s) == UAM_OK && folds == 0,
          "a save with nothing accumulated folds nothing (%u)", folds);
    c->fp.acc = UAM_FP_INEXACT;
    c->fp.last = UAM_FP_LAST_SET | UAM_FP_UNDERFLOW;
    uam_snapshot *s2 = NULL;
    CHECK(uam_snapshot_take(uam_world_machine(w, 0), &s2) == UAM_OK && folds == 1
          && fold_acc == UAM_FP_INEXACT && fold_last == (UAM_FP_LAST_SET | UAM_FP_UNDERFLOW)
          && c->fp.acc == 0 && c->fp.last == 0, "a save folds first (%u)", folds);
    uint64_t v = 0;
    c->fp.acc = UAM_FP_OVERFLOW;
    CHECK(uam_debug_reg_read(c, 1, &v, NULL) && folds == 2 && fold_acc == UAM_FP_OVERFLOW
          && c->fp.acc == 0, "a register read folds first (%u)", folds);
    c->fp.last = UAM_FP_LAST_SET;
    CHECK(uam_debug_reg_write(c, 1, v, NULL) && folds == 3 && fold_last == UAM_FP_LAST_SET
          && c->fp.last == 0, "a register write folds first (%u)", folds);
    /* the result word alone is something to fold, and the core clears it after the fold */
    c->fp.res = UAM_FP_RES_CMP_SET | UAM_FP_GT << UAM_FP_RES_CMP_SHIFT;
    CHECK(uam_debug_reg_read(c, 1, &v, NULL) && folds == 4
          && fold_res == (UAM_FP_RES_CMP_SET | UAM_FP_GT << UAM_FP_RES_CMP_SHIFT)
          && c->fp.res == 0, "a register read folds a compare report first (%u)", folds);
    c->fp.res = UAM_FP_RES_CLASS_SET | UAM_FP_C_ZERO;
    CHECK(uam_debug_reg_write(c, 1, v, NULL) && folds == 5
          && fold_res == (UAM_FP_RES_CLASS_SET | UAM_FP_C_ZERO) && c->fp.res == 0,
          "a register write folds a result report first (%u)", folds);
    folds = 3;   /* the counts below as they were without the two above */
    /* a restore clears both words, unfolded */
    c->fp.acc = UAM_FP_DIVZERO;
    c->fp.last = UAM_FP_LAST_SET | UAM_FP_DIVZERO;
    c->fp.res = UAM_FP_RES_CLASS_SET | UAM_FP_C_NORMAL;
    CHECK(s && uam_snapshot_restore(uam_world_machine(w, 0), s) == UAM_OK && folds == 3
          && c->fp.acc == 0 && c->fp.last == 0 && c->fp.res == 0,
          "a restore clears the words (%u folds)", folds);

    /* the public register access by name folds first, as the debugger's does */
    c->fp.acc = UAM_FP_UNDERFLOW;
    CHECK(uam_hart_reg_read(h, "a0", &v) == UAM_OK && folds == 4 && fold_acc == UAM_FP_UNDERFLOW
          && c->fp.acc == 0, "a register read by name folds first (%u)", folds);
    c->fp.last = UAM_FP_LAST_SET | UAM_FP_INVALID;
    CHECK(uam_hart_reg_write(h, "a0", v) == UAM_OK && folds == 5
          && fold_last == (UAM_FP_LAST_SET | UAM_FP_INVALID) && c->fp.last == 0,
          "a register write by name folds first (%u)", folds);
    CHECK(uam_hart_reg_read(h, "a0", &v) == UAM_OK && uam_hart_reg_write(h, "a0", v) == UAM_OK
          && folds == 5, "nothing accumulated: no fold by name (%u)", folds);
    c->fp.acc = UAM_FP_INEXACT;
    CHECK(uam_hart_reg_read(h, "no-such", &v) == UAM_ERR_INVALID && folds == 5
          && c->fp.acc == UAM_FP_INEXACT, "no register by that name: no fold (%u)", folds);
    c->fp.acc = 0;

    /* the rules engine: a rule's register read (log) and its register write (set) */
    FILE *null = fopen("/dev/null", "w");
    CHECK(null != NULL, "open /dev/null");
    uam_instrument *rs = uam_rules_create(m, "fold", NULL);
    char err[128] = "";
    CHECK(rs && uam_rules_add(rs, "pc=0,log a1", err, sizeof(err)) >= 0, "log rule: %s", err);
    uam_rules_set_log(rs, null);
    c->fp.acc = UAM_FP_OVERFLOW;
    CHECK(uam_machine_run(m, 1) == UAM_STOP_INSN_LIMIT && folds == 6 && fold_acc == UAM_FP_OVERFLOW
          && c->fp.acc == 0, "a rule's register read folds first (%u)", folds);
    CHECK(uam_machine_run(m, 1) == UAM_STOP_INSN_LIMIT && folds == 6,
          "a rule with nothing accumulated folds nothing (%u)", folds);
    uam_instrument_remove(rs);
    rs = uam_rules_create(m, "fold", NULL);
    CHECK(rs && uam_rules_add(rs, "pc=0,set a1=7", err, sizeof(err)) >= 0, "set rule: %s", err);
    c->fp.last = UAM_FP_LAST_SET | UAM_FP_OVERFLOW;
    CHECK(uam_machine_run(m, 1) == UAM_STOP_INSN_LIMIT && folds == 7
          && fold_last == (UAM_FP_LAST_SET | UAM_FP_OVERFLOW) && c->fp.last == 0
          && uam_hart_reg_read(h, "a1", &v) == UAM_OK && v == 7,
          "a rule's register write folds first (%u)", folds);
    uam_instrument_remove(rs);
    fclose(null);

    /* a reset clears both words, unfolded: they belong to the state it replaces */
    c->fp.acc = UAM_FP_INEXACT;
    c->fp.last = UAM_FP_LAST_SET | UAM_FP_INEXACT;
    c->fp.res = UAM_FP_RES_CMP_SET;
    CHECK(uam_machine_reset(m, 0) == UAM_OK && folds == 7 && c->fp.acc == 0 && c->fp.last == 0
          && c->fp.res == 0, "a machine reset clears the words (%u folds)", folds);
    c->fp.acc = UAM_FP_DIVZERO;
    c->fp.last = UAM_FP_LAST_SET;
    c->fp.res = UAM_FP_RES_CLASS_SET | UAM_FP_C_SNAN;
    CHECK(uam_machine_perform_reset(m, UAM_RESET_CPU, NULL) == UAM_OK && folds == 7
          && c->fp.acc == 0 && c->fp.last == 0 && c->fp.res == 0,
          "a hart reset clears the words (%u folds)", folds);
    uam_snapshot_free(s);
    uam_snapshot_free(s2);
    uam_world_free(w);
}

int main(int argc, char **argv)
{
    if (argc != 2) {
        fprintf(stderr, "usage: %s VECTORS\n", argv[0]);
        return 2;
    }
    static uam_bus bus;
    uam_bus_init(&bus);
    cpu.regfile = regfile;
    cpu.regfile_size = REGFILE;
    cpu.isa = &f_isa;
    cpu.bus = &bus;
    static uam_sched sched;
    uam_sched_init(&sched, &cpu.icount);
    have_jit = uam_exec_init(&ex, &cpu, &sched) == UAM_OK && uam_exec_set_jit(&ex, true);

    check_ir();
    check_vectors(argv[1]);
    if (have_jit)
        CHECK(jit_compiles, "the JIT declined a block holding an F op");
    check_core();

    printf("test_fprofile: %lu vectors (", n_vectors);
    for (unsigned k = 0; k < N_OPS; k++)
        printf("%s%s %lu", k ? ", " : "", op_names[k], per_op[k]);
    printf("; rule sets");
    for (unsigned k = 0; k < 5; k++)
        printf(" %s %lu", archs[k]->name, per_arch[k]);
    printf("), %lu cases on %u backends%s, %d checks, %d failed, digest 0x%016llx, extended "
           "reports 0x%016llx\n", n_cases, have_jit ? 4u : 2u,
           have_jit ? " (two of them the JIT's, every block compiled)" : "", n_checks, n_failed,
           (unsigned long long)digest, (unsigned long long)xdigest);
    return n_failed ? 1 : 0;
}
