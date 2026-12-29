/*
 * test_vprofile.c - The V profile (docs/uam-isa.md section 7.9): operations on 128-bit slots
 * of the register file.
 *
 *   1. the IR: the opcode, the operation table, what the verifier takes and refuses, the
 *      printed form;
 *   2. every operation at every lane width against a model of this file's own that takes a
 *      slot as sixteen bytes, the most significant first, and computes each lane from its
 *      bits: edge and random lanes, every immediate, a destination that is a source,
 *      sources that are one slot, with and without the summary;
 *   3. every operation among reads and writes of the slots they name, whole and in part, in
 *      the shapes in which the optimizer and the JIT move or drop register accesses and keep
 *      slots in host registers, also where a run stops between them: an op they took for one
 *      that leaves the register file alone would show here;
 *   4. sealing: a pass that does not know the profile is refused.
 *
 * Every block runs on the interpreter and on the JIT, as built and optimized, and the whole
 * register file is compared. Which operations the JIT must run as host instructions at the level it
 * has (jit.h, UAM_JIT_V_*; UAM_JIT_VNATIVE and UAM_JIT_BASELINE lower it) is checked too.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/bus.h"
#include "uam/exec.h"
#include "uam/instrument.h"
#include "uam/ir.h"
#include "uam/isa.h"
#include "uam/isa/riscv.h"
#include "uam/machine.h"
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
#define PC0  0x1000u

/* The register file: slots 0 to 15, words the blocks use beside them, and as the last slot one
 * at the end of what a slot number reaches. */
#define REGFILE 4096u
#define SLOT(n) (16u * (n))
#define N_SLOTS 16u
#define OFF_T   256u     /* eight 64-bit results of section 3 */
#define OFF_SUM 320u     /* and its summaries */
#define LAST    255u

static const uam_isa v_isa = {
    .name = "vprofile", .addr_width = 64, .byte_order = UAM_ORDER_LITTLE,
    .regfile_size = REGFILE, .profiles = UAM_PROFILE_V,
};

static uam_cpu   cpu;
static uint8_t   regfile[REGFILE];
static uint64_t  temps[256];
static uam_sched sched;
static uam_exec  ex;
static bool      have_jit;

static uint64_t rng = 0x9E3779B97F4A7C15u;
static uint64_t rnd(void)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng * 0x2545F4914F6CDD1Du;
}

static bool verifies(const uam_block *blk, uint32_t profiles, char *err, size_t n)
{
    uam_verify_ctx vc = { .regfile_size = REGFILE, .profiles = profiles };
    return uam_verify(blk, &vc, err, n);
}

/* ---- running a block ------------------------------------------------------------------ */

enum { INTERP, INTERP_OPT, JIT, JIT_OPT, N_WAYS };
static const char *const way_name[N_WAYS] = { "interp", "interp+opt", "jit", "jit+opt" };

/* One block, compiled both ways. */
typedef struct code { uam_block *raw, *opt; } code;

static bool code_make(uam_builder *b, code *c, const char *what)
{
    char err[256] = "no memory";
    c->raw = uam_builder_finish(b);
    if (!c->raw || !verifies(c->raw, UAM_PROFILE_V, err, sizeof(err))) {
        CHECK(0, "%s: the block does not verify: %s", what, err);
        uam_block_free(c->raw);
        return false;
    }
    /* the same block again, for the optimizer: finish left the builder's content */
    c->opt = uam_builder_finish(b);
    if (!c->opt || !uam_optimize(c->opt) || !verifies(c->opt, UAM_PROFILE_V, err, sizeof(err))) {
        CHECK(0, "%s: the optimized block does not verify: %s", what, err);
        uam_block_free(c->raw);
        uam_block_free(c->opt);
        return false;
    }
    if (have_jit) {
        uam_jit_compile(ex.jit, c->raw);
        uam_jit_compile(ex.jit, c->opt);
        CHECK(c->raw->backend != UAM_JIT_INTERP && c->opt->backend != UAM_JIT_INTERP,
              "%s: the JIT declined the block", what);
    }
    return true;
}
static void code_free(code *c)
{
    uam_block_free(c->raw);
    uam_block_free(c->opt);
}

static bool code_run(const code *c, unsigned way, const uint8_t *start, uint64_t deadline, uam_block_result *r)
{
    const uam_block *blk = way == INTERP || way == JIT ? c->raw : c->opt;
    const bool jit = way == JIT || way == JIT_OPT;
    if (jit && (!have_jit || blk->backend == UAM_JIT_INTERP))
        return false;
    memcpy(regfile, start, REGFILE);
    cpu.pc = PC0;
    cpu.icount = 0;
    cpu.icount_deadline = deadline;
    cpu.exit_request = false;
    memset(temps, 0xA5, sizeof(temps));
    if (jit) {
        uam_jit_chain ch = { .budget = 0, .link = false };
        uam_jit_run(ex.jit, blk, temps, &ch, r);
    } else {
        *r = uam_interp_block(&cpu, blk, &v_isa.helpers, temps);
    }
    return true;
}

/* ---- 1. the IR ------------------------------------------------------------------------ */

static const char *printed(const uam_block *blk)
{
    static char buf[4096];
    FILE *f = fmemopen(buf, sizeof(buf), "w");
    uam_print_block(f, blk, NULL);
    fclose(f);
    return buf;
}

/* A block of the one instruction `in`, whose dst is a new temp if summary is set. */
static uam_block *one(uam_builder *b, uam_insn in, bool summary, unsigned dst_w)
{
    uam_builder_begin(b, PC0);
    uam_imark(b, PC0, 4);
    uam_ref r = uam_emit(b, (uam_opcode)in.op, in.width, in.flags, in.aux, in.guard, in.a, in.b, in.c,
                         summary ? dst_w : 0);
    if (summary)
        uam_put(b, dst_w, OFF_SUM, r, NONE);
    uam_exit(b, NONE, uam_imm(b, PC0 + 4), UAM_EXIT_JUMP);
    return uam_builder_finish(b);
}

static void check_ir(void)
{
    char err[256];
    uam_builder b;
    uam_builder_init(&b, 64);

    for (int op = 0; op < UAM_OP__COUNT; op++)
        CHECK(!!(uam_opinfo_table[op].props & UAM_P_PROF_V) == (op == UAM_OP_VOP), "%s: profile bit",
              uam_opinfo_table[op].mnemonic);
    CHECK((uam_opinfo_table[UAM_OP_VOP].props & UAM_P_EFFECT)
          && !(uam_opinfo_table[UAM_OP_VOP].props & (UAM_P_GUARD | UAM_P_FAULT)),
          "vop: an effect, unguarded, never faulting");

#define VOP(sub, w, imm, d, x, y, z) (uam_insn){ .op = UAM_OP_VOP, .width = (w),                \
        .flags = (uint16_t)((sub) | (imm) << 8), .guard = NONE, .dst = NONE, .a = NONE,         \
        .b = NONE, .c = NONE, .aux = (uint32_t)(d) | (uint32_t)(x) << 8 | (uint32_t)(y) << 16   \
                                   | (uint32_t)(z) << 24 }

    uam_block *blk = one(&b, VOP(UAM_V_ADD, 16, 0, 1, 2, 3, 0), false, 0);
    CHECK(!verifies(blk, UAM_PROFILE_F, err, sizeof(err)) && strstr(err, "declares no V profile"),
          "without the profile: %s", err);
    CHECK(verifies(blk, UAM_PROFILE_V, err, sizeof(err)), "add.16: %s", err);
    CHECK(strstr(printed(blk), "vop.16 add v[16] = v[32], v[48]\n") != NULL, "printed:\n%s", printed(blk));
    uam_block_free(blk);
    blk = one(&b, VOP(UAM_V_MSUM, 8, UAM_V_A_SIGNED | UAM_V_SATURATE, 1, 2, 3, 4), true, 32);
    CHECK(verifies(blk, UAM_PROFILE_V, err, sizeof(err)), "msum.8: %s", err);
    CHECK(strstr(printed(blk), "t0:32  = vop.8 msum v[16] = v[32], v[48], v[64] {imm=5}\n") != NULL,
          "printed:\n%s", printed(blk));
    uam_block_free(blk);

    /* every operation and width: the table is the verifier's word */
    for (unsigned op = 0; op < UAM_V__COUNT; op++)
        for (unsigned w = 1; w <= 64; w = w == 1 ? 8 : 2 * w)
            for (unsigned sum = 0; sum < 2; sum++) {
                const uam_vopinfo *v = &uam_vopinfo_table[op];
                blk = one(&b, VOP(op, w, 0, 0, 0, 0, 0), sum, 32);
                const bool want = w >= 8 && (v->widths & w / 8) && (!sum || v->summary);
                CHECK(verifies(blk, UAM_PROFILE_V, err, sizeof(err)) == want, "%s.%u summary %u: %s", v->name,
                      w, sum, want ? err : "taken");
                uam_block_free(blk);
            }

    uam_builder_begin(&b, PC0);
    const uam_ref one_bit = uam_imm(&b, 1);
    uam_insn guarded = VOP(UAM_V_ADD, 8, 0, 0, 0, 0, 0), operand = guarded;
    guarded.guard = one_bit;
    operand.a = one_bit;
    const struct { uam_insn in; bool summary; unsigned dst_w; const char *why; } bad[] = {
        { VOP(UAM_V__COUNT, 8, 0, 0, 0, 0, 0), false, 0, "no such V operation" },
        { VOP(0xFF, 8, 0, 0, 0, 0, 0),         false, 0, "no such V operation" },
        { VOP(UAM_V_AND, 32, 0, 0, 0, 0, 0),   false, 0, "no 32-bit lanes" },
        { VOP(UAM_V_ADD, 8, 1, 0, 0, 0, 0),    false, 0, "immediate 1 out of range" },
        { VOP(UAM_V_SHLI, 8, 8, 0, 0, 0, 0),   false, 0, "immediate 8 out of range" },
        { VOP(UAM_V_SHL, 8, 4, 0, 0, 0, 0),    false, 0, "immediate 4 out of range" },
        { VOP(UAM_V_PERM, 8, 2, 0, 0, 0, 0),   false, 0, "immediate 2 out of range" },
        { VOP(UAM_V_SPLAT, 32, 4, 0, 0, 0, 0), false, 0, "immediate 4 out of range" },
        { VOP(UAM_V_CONCAT, 8, 16, 0, 0, 0, 0), false, 0, "immediate 16 out of range" },
        { VOP(UAM_V_MSUM, 16, 8, 0, 0, 0, 0),  false, 0, "immediate 8 out of range" },
        { VOP(UAM_V_SPLAT, 32, 0, 0, 0, 1, 0), false, 0, "a slot the operation does not read" },
        { VOP(UAM_V_ADD, 32, 0, 0, 0, 0, 1),   false, 0, "a slot the operation does not read" },
        { VOP(UAM_V_ADDUS, 8, 0, 0, 0, 0, 0),  true, 8,  "has width 8, expected 32" },
        { guarded,                             false, 0, "does not accept a guard" },
        { operand,                             false, 0, "operand a must be empty" },
    };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(bad); k++) {
        blk = one(&b, bad[k].in, bad[k].summary, bad[k].dst_w);
        CHECK(!verifies(blk, UAM_PROFILE_V, err, sizeof(err)) && strstr(err, bad[k].why),
              "rejected for '%s', said '%s'", bad[k].why, err);
        uam_block_free(blk);
    }
    /* a slot beyond the register file; and offsets a slot number cannot hold */
    blk = one(&b, VOP(UAM_V_ADD, 8, 0, 0, 0, LAST, 0), false, 0);
    uam_verify_ctx small = { .regfile_size = REGFILE - 1, .profiles = UAM_PROFILE_V };
    CHECK(!uam_verify(blk, &small, err, sizeof(err)) && strstr(err, "out of range"), "beyond the file: %s", err);
    uam_block_free(blk);
    static const uint32_t off[] = { 8, 4096, 65536 };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(off); k++) {
        uam_builder_begin(&b, PC0);
        uam_imark(&b, PC0, 4);
        uam_vop(&b, UAM_V_ADD, 8, 0, 16, 32, off[k], 0, false);
        uam_exit(&b, NONE, uam_imm(&b, PC0 + 4), UAM_EXIT_JUMP);
        blk = uam_builder_finish(&b);
        CHECK(!verifies(blk, UAM_PROFILE_V, err, sizeof(err)) && strstr(err, "no such V operation"),
              "offset %u: %s", off[k], err);
        uam_block_free(blk);
    }
    /* the 128-bit accesses are two of 64 bits, the first at the address, on the half of the
     * slot that the byte order says; a load writes the slot after both */
    static const char *const shape[4] = {
        "t1:64  = ld.le.64 t0\n#t2:64  = add.64 t0, 8\n#t3:64  = ld.le.64 t2\n#put.64 t1 {reg+32}\n#put.64 t3 {reg+40}\n",
        "t1:64  = ld.be.64 t0\n#t2:64  = add.64 t0, 8\n#t3:64  = ld.be.64 t2\n#put.64 t1 {reg+40}\n#put.64 t3 {reg+32}\n",
        "t1:64  = get.64  {reg+32}\n#t2:64  = get.64  {reg+40}\n#st.le.64 t0, t1\n#t3:64  = add.64 t0, 8\n#st.le.64 t3, t2\n",
        "t1:64  = get.64  {reg+40}\n#t2:64  = get.64  {reg+32}\n#st.be.64 t0, t1\n#t3:64  = add.64 t0, 8\n#st.be.64 t3, t2\n",
    };
    for (unsigned k = 0; k < 4; k++) {
        const unsigned flags = k & 1 ? UAM_ACC_BE : UAM_ACC_LE;
        uam_builder_begin(&b, PC0);
        uam_imark(&b, PC0, 4);
        uam_ref addr = uam_get(&b, 64, 0);
        if (k < 2)
            uam_vld(&b, flags, SLOT(2), addr);
        else
            uam_vst(&b, flags, addr, SLOT(2));
        uam_exit(&b, NONE, uam_imm(&b, PC0 + 4), UAM_EXIT_JUMP);
        blk = uam_builder_finish(&b);
        CHECK(verifies(blk, 0, err, sizeof(err)), "a 128-bit access: %s", err);
        const char *at = printed(blk);
        char want[96];
        for (const char *w = shape[k]; *w && at; ) {   /* each line, in this order */
            const size_t n = strcspn(w, "#");
            snprintf(want, sizeof(want), "%.*s", (int)n, w);
            at = strstr(at, want);
            CHECK(at != NULL, "access %u: no '%s' in its place in\n%s", k, want, printed(blk));
            w += n + (w[n] == '#');
        }
        uam_block_free(blk);
    }
    /* an op writes the register file: nothing that may fault can follow it */
    uam_builder_begin(&b, PC0);
    uam_imark(&b, PC0, 4);
    uam_vop(&b, UAM_V_ADD, 8, 0, 0, 0, 0, 0, false);
    uam_ld(&b, 64, UAM_ACC_LE, uam_imm(&b, 0), NONE);
    uam_exit(&b, NONE, uam_imm(&b, PC0 + 4), UAM_EXIT_JUMP);
    blk = uam_builder_finish(&b);
    CHECK(!verifies(blk, UAM_PROFILE_V, err, sizeof(err)), "a load after a vop in one instruction was taken");
    uam_block_free(blk);
    uam_builder_free(&b);
}

/* ---- 2. every operation against a model ------------------------------------------------ */

/* Sixteen bytes, the most significant first, and numbers as the architectures write them. */
typedef struct vec { uint8_t b[16]; } vec;
__extension__ typedef __int128 wide;
__extension__ typedef unsigned __int128 uwide;

static wide lane(const vec *v, unsigned w, unsigned k, bool sgn)
{
    wide x = 0;
    for (unsigned i = 0; i < w / 8; i++)
        x = x * 256 + v->b[k * w / 8 + i];
    return sgn && x >= (wide)1 << (w - 1) ? x - ((wide)1 << w) : x;
}
static void set_lane(vec *v, unsigned w, unsigned k, wide x)
{
    for (unsigned i = w / 8; i-- > 0; x >>= 8)
        v->b[k * w / 8 + i] = (uint8_t)(x & 255);
}
static wide limit(wide x, unsigned w, bool sgn, bool *sat)
{
    const wide lo = sgn ? -((wide)1 << (w - 1)) : 0, hi = ((wide)1 << (sgn ? w - 1 : w)) - 1;
    *sat |= x < lo || x > hi;
    return x < lo ? lo : x > hi ? hi : x;
}

static wide two(unsigned n) { return (wide)1 << n; }
/* floor(x / 2^n) */
static wide down(wide x, unsigned n) { wide q = x / two(n); return q * two(n) > x ? q - 1 : q; }

static vec model(unsigned op, unsigned w, unsigned imm, vec a, vec b, vec c, uint32_t *summary)
{
    vec r = { { 0 } };
    const unsigned n = 128 / w, half = n / 2;
    bool sat = false;
    for (unsigned k = 0; k < 16; k++) {   /* what works on bits or bytes, whatever the lane */
        const uint8_t x = a.b[k], y = b.b[k], z = c.b[k];
        switch (op) {
        case UAM_V_AND:  r.b[k] = x & y; break;
        case UAM_V_ANDC: r.b[k] = (uint8_t)(x & ~y); break;
        case UAM_V_OR:   r.b[k] = x | y; break;
        case UAM_V_XOR:  r.b[k] = x ^ y; break;
        case UAM_V_NOR:  r.b[k] = (uint8_t)~(x | y); break;
        case UAM_V_SEL:
            for (unsigned i = 0; i < 8; i++)
                r.b[k] |= (uint8_t)((z >> i & 1 ? y : x) & 1u << i);
            break;
        case UAM_V_BSHL:   r.b[k] = k + imm < 16 ? a.b[k + imm] : 0; break;
        case UAM_V_BSHR:   r.b[k] = k >= imm ? a.b[k - imm] : 0; break;
        case UAM_V_CONCAT: r.b[k] = k + imm < 16 ? a.b[k + imm] : b.b[k + imm - 16]; break;
        case UAM_V_PERM:
            r.b[k] = z % 32 < 16 ? a.b[z % 32] : b.b[z % 32 - 16];
            if (imm == UAM_V_CONSTANTS && z >= 128)   /* 10......, 110....., 111..... */
                r.b[k] = z < 192 ? 0 : z < 224 ? 255 : 128;
            break;
        default: break;
        }
    }
    for (unsigned k = 0; k < n; k++) {   /* a lane from the same lanes */
        const wide x = lane(&a, w, k, false), y = lane(&b, w, k, false), z = lane(&c, w, k, false);
        const wide sx = lane(&a, w, k, true), sy = lane(&b, w, k, true);
        /* the count: y, y mod w, y mod 2w, -y mod 2w */
        const wide count = imm == UAM_V_MODULO ? y % w : imm == UAM_V_MODULO_2W ? y % (2 * w)
                         : imm == UAM_V_NEGATED_2W ? (two(w) - y) % (2 * w) : y;
        const bool rot = op == UAM_V_ROTL;
        const unsigned cnt = (unsigned)((rot ? y : count) % w);
        const bool whole = count >= w;
        const wide yes = two(w) - 1;
        wide v;
        switch (op) {
        case UAM_V_ADD:    v = x + y; break;
        case UAM_V_SUB:    v = x - y; break;
        case UAM_V_ADDUS:  v = limit(x + y, w, false, &sat); break;
        case UAM_V_ADDSS:  v = limit(sx + sy, w, true, &sat); break;
        case UAM_V_SUBUS:  v = limit(x - y, w, false, &sat); break;
        case UAM_V_SUBSS:  v = limit(sx - sy, w, true, &sat); break;
        case UAM_V_ADDC:   v = x + y >= two(w); break;
        case UAM_V_SUBC:   v = x - y >= 0; break;
        case UAM_V_AVGU:   v = down(x + y + 1, 1); break;
        case UAM_V_AVGS:   v = down(sx + sy + 1, 1); break;
        case UAM_V_MINU:   v = x < y ? x : y; break;
        case UAM_V_MINS:   v = sx < sy ? sx : sy; break;
        case UAM_V_MAXU:   v = x > y ? x : y; break;
        case UAM_V_MAXS:   v = sx > sy ? sx : sy; break;
        case UAM_V_CMPEQ:  v = x == y ? yes : 0; break;
        case UAM_V_CMPGTU: v = x > y ? yes : 0; break;
        case UAM_V_CMPGTS: v = sx > sy ? yes : 0; break;
        case UAM_V_SHL:    v = whole ? 0 : (x % two(w - cnt)) * two(cnt); break;
        case UAM_V_SHR:    v = whole ? 0 : x / two(cnt); break;
        case UAM_V_SAR:    v = whole ? (sx < 0 ? -1 : 0) : down(sx, cnt); break;
        case UAM_V_ROTL:   v = (x % two(w - cnt)) * two(cnt) + x / two(w - cnt); break;
        case UAM_V_SHLI:   v = (x % two(w - imm)) * two(imm); break;
        case UAM_V_SHRI:   v = x / two(imm); break;
        case UAM_V_SARI:   v = down(sx, imm); break;
        case UAM_V_ROTLI:  v = (x % two(w - imm)) * two(imm) + x / two(w - imm); break;
        case UAM_V_SPLAT:  v = lane(&a, w, imm, false); break;
        case UAM_V_ABSDU:  v = x > y ? x - y : y - x; break;
        case UAM_V_MUL:    v = (wide)((uwide)x * (uwide)y % (uwide)two(w)); break;
        case UAM_V_MULADD: v = (wide)((uwide)x * (uwide)y % (uwide)two(w)) + z; break;
        default: continue;
        }
        set_lane(&r, w, k, v);
    }
    switch (op) {   /* lanes that move, narrow, widen */
    case UAM_V_MERGEH: case UAM_V_MERGEL:
        for (unsigned k = 0; k < half; k++) {
            const unsigned from = (op == UAM_V_MERGEH ? 0 : half) + k;
            set_lane(&r, w, 2 * k, lane(&a, w, from, false));
            set_lane(&r, w, 2 * k + 1, lane(&b, w, from, false));
        }
        break;
    case UAM_V_PACK: case UAM_V_PACKUU: case UAM_V_PACKSU: case UAM_V_PACKSS:
        for (unsigned k = 0; k < 2 * n; k++) {
            const wide x = lane(k < n ? &a : &b, w, k % n, op == UAM_V_PACKSU || op == UAM_V_PACKSS);
            set_lane(&r, w / 2, k, op == UAM_V_PACK ? x : limit(x, w / 2, op == UAM_V_PACKSS, &sat));
        }
        break;
    case UAM_V_UNPACKH: case UAM_V_UNPACKL:
        for (unsigned k = 0; k < half; k++)
            set_lane(&r, 2 * w, k, lane(&a, w, (op == UAM_V_UNPACKH ? 0 : half) + k, true));
        break;
    case UAM_V_MULEU: case UAM_V_MULES: case UAM_V_MULOU: case UAM_V_MULOS: {
        const bool sgn = op == UAM_V_MULES || op == UAM_V_MULOS, odd = op == UAM_V_MULOU || op == UAM_V_MULOS;
        for (unsigned k = 0; k < half; k++)
            set_lane(&r, 2 * w, k, lane(&a, w, 2 * k + odd, sgn) * lane(&b, w, 2 * k + odd, sgn));
        break;
    }
    case UAM_V_MULAEU: case UAM_V_MULAES: case UAM_V_MULAOU: case UAM_V_MULAOS: {
        const bool sgn = op == UAM_V_MULAES || op == UAM_V_MULAOS, odd = op == UAM_V_MULAOU || op == UAM_V_MULAOS;
        for (unsigned k = 0; k < half; k++)
            set_lane(&r, 2 * w, k, lane(&a, w, 2 * k + odd, sgn) * lane(&b, w, 2 * k + odd, sgn)
                                   + lane(&c, 2 * w, k, false));
        break;
    }
    case UAM_V_MSUM: {
        const bool sa = imm & UAM_V_A_SIGNED, sb = imm & UAM_V_B_SIGNED;
        for (unsigned g = 0; g < 4; g++) {
            wide v = lane(&c, 32, g, sa);
            for (unsigned k = 0; k < 32 / w; k++)
                v += lane(&a, w, g * 32 / w + k, sa) * lane(&b, w, g * 32 / w + k, sb);
            set_lane(&r, 32, g, imm & UAM_V_SATURATE ? limit(v, 32, sa, &sat) : v);
        }
        break;
    }
    default:
        break;
    }
    unsigned ones = 0, zeros = 0;
    for (unsigned k = 0; k < 16; k++) {
        ones += r.b[k] == 0xFF;
        zeros += r.b[k] == 0;
    }
    *summary = op == UAM_V_CMPEQ || op == UAM_V_CMPGTU || op == UAM_V_CMPGTS
             ? (ones == 16 ? UAM_V_ALL : 0) | (zeros == 16 ? UAM_V_NONE : 0)
             : sat ? UAM_V_SATURATED : 0;
    return r;
}

static vec slot_of(const uint8_t *rf, unsigned n)
{
    vec v;
    for (unsigned k = 0; k < 16; k++)
        v.b[k] = rf[SLOT(n) + 15 - k];
    return v;
}
static void set_slot(uint8_t *rf, unsigned n, vec v)
{
    for (unsigned k = 0; k < 16; k++)
        rf[SLOT(n) + 15 - k] = v.b[k];
}

/* every byte value there is, in turn, as an operand of PERM */
static vec bytes_from(unsigned first)
{
    vec v;
    for (unsigned k = 0; k < 16; k++)
        v.b[k] = (uint8_t)(first + k);
    return v;
}

#define N_EDGES 12u
static uint64_t edge(unsigned w, unsigned n)
{
    const uint64_t top = UINT64_C(1) << (w - 1), all = top | (top - 1);
    const uint64_t e[N_EDGES] = { 0, 1, 2, top - 1, top, top + 1, all - 1, all, w - 1, w, w + 1, top >> (w / 2) };
    return e[n];
}
static vec every(unsigned w, uint64_t x)
{
    vec v;
    for (unsigned k = 0; k < 128 / w; k++)
        set_lane(&v, w, k, (wide)x);
    return v;
}

/* Operand kinds: lanes of edge values, of small counts, of random bits; every lane alike. */
static vec operand(unsigned w, unsigned kind)
{
    vec v;
    for (unsigned k = 0; k < 128 / w; k++) {
        uint64_t x = rnd();
        if (kind == 0 || (kind == 2 && x & 0x100000))
            x = edge(w, (x >> 32) % N_EDGES);
        else if (kind == 1)
            x = (x >> 40) % (2 * w);
        if (kind == 3 && k)
            x = (uint64_t)lane(&v, w, 0, false);
        set_lane(&v, w, k, (wide)x);
    }
    return v;
}

static unsigned long n_runs;

/* Has the JIT host instructions for this operation at its level (docs/uam-isa.md 7.9)? */
static bool native_here(unsigned op, unsigned w, unsigned imm)
{
    const unsigned level = uam_jit_vlevel(ex.jit);
    unsigned from = 1;   /* SSE2, NEON */
#if defined(__x86_64__)
    if (op == UAM_V_SHL || op == UAM_V_SHR || op == UAM_V_SAR || op == UAM_V_ROTL)
        from = w <= 16 ? UAM_JIT_V_SSSE3 : UAM_JIT_V_AVX2;
    else if (op == UAM_V_PERM)
        from = UAM_JIT_V_SSSE3;
    else if (op == UAM_V_MSUM && (w == 8 ? imm == 6 : (imm & 3) == 1 || (imm & 3) == 2))
        from = UAM_JIT_V_NEVER;
#else
    (void)op;
    (void)w;
    (void)imm;
#endif
    return level >= from;
}

/* `rounds` operand sets through one operation, width and immediate; with two sources, then
 * every pair of edge values in all lanes at once (a multiply-sum's with every edge c: all its
 * products at their extreme is a case of its own). */
static void check_op(uam_builder *b, unsigned op, unsigned w, unsigned imm, unsigned rounds)
{
    const uam_vopinfo *info = &uam_vopinfo_table[op];
    /* d, a, b, c: apart; d each source; sources alike; at the far end */
    static const uint8_t shapes[][4] = {
        { 0, 1, 2, 3 }, { 1, 1, 2, 3 }, { 2, 1, 2, 3 }, { 3, 1, 2, 3 }, { 4, 1, 1, 1 }, { 1, 1, 1, 1 },
        { LAST, 5, 6, 7 }, { 7, LAST, 6, LAST },
        { 4, 1, 1, 3 }, { 4, 1, 2, 1 }, { 4, 1, 2, 2 }, { 1, 1, 1, 3 }, { 2, 1, 2, 2 }, { 3, 1, 1, 3 },
    };
    char what[96];
    snprintf(what, sizeof(what), "%s.%u imm %u", info->name, w, imm);
    for (unsigned s = 0; s < UAM_ARRAY_LEN(shapes); s++) {
        const uint8_t *q = shapes[s];
        const unsigned qa = q[1], qb = info->n_src > 1 ? q[2] : 0, qc = info->n_src > 2 ? q[3] : 0;
        const bool summary = info->summary && s % 3 != 1;
        uam_builder_begin(b, PC0);
        uam_imark(b, PC0, 4);
        uam_ref sum = uam_vop(b, (uam_vop_op)op, w, imm, SLOT(q[0]), SLOT(qa), SLOT(qb), SLOT(qc), summary);
        CHECK(uam_ref_is_none(sum) == !summary, "%s: a summary", what);
        if (summary)
            uam_put(b, 32, OFF_SUM, sum, NONE);
        uam_exit(b, NONE, uam_imm(b, PC0 + 4), UAM_EXIT_JUMP);
        code c;
        unsigned long nat0, call0, nat, call;
        uam_jit_vops(ex.jit, &nat0, &call0);
        if (!code_make(b, &c, what))
            return;
        uam_jit_vops(ex.jit, &nat, &call);
        if (have_jit)
            CHECK(native_here(op, w, imm) ? nat == nat0 + 2 && call == call0 : nat == nat0 && call == call0 + 2,
                  "%s: %lu native, %lu called", what, nat - nat0, call - call0);
        const unsigned pairs = s || info->n_src < 2 ? 0 : N_EDGES * N_EDGES * (op == UAM_V_MSUM ? N_EDGES : 1);
        for (unsigned r = 0; r < rounds + pairs; r++) {
            static uint8_t start[REGFILE], want[REGFILE];
            for (unsigned k = 0; k < REGFILE; k += 8) {
                const uint64_t x = rnd();
                memcpy(start + k, &x, 8);
            }
            const unsigned kind = r % 8;
            set_slot(start, qa, operand(w, kind & 1 ? 2 : kind & 2 ? 0 : 3));
            if (info->n_src > 1 && qb != qa)
                set_slot(start, qb, r % 5 == 4 ? slot_of(start, qa) : operand(w, kind >> 1));
            if (info->n_src > 2 && qc != qa && qc != qb)
                set_slot(start, qc, op == UAM_V_PERM && r % 3 == 0 ? bytes_from(16 * (r / 3))
                                                                   : operand(op == UAM_V_MSUM ? 32 : w, kind & 4 ? 0 : 2));
            if (r >= rounds) {
                const unsigned e = r - rounds;
                set_slot(start, qa, every(w, edge(w, e % N_EDGES)));
                set_slot(start, qb, every(w, edge(w, e / N_EDGES % N_EDGES)));
                if (op == UAM_V_MSUM)
                    set_slot(start, qc, every(32, edge(32, e / N_EDGES / N_EDGES)));
            }
            uint32_t ws = 0;
            const vec v = model(op, w, imm, slot_of(start, qa), slot_of(start, qb), slot_of(start, qc), &ws);
            memcpy(want, start, REGFILE);
            set_slot(want, q[0], v);
            if (summary)
                for (unsigned k = 0; k < 4; k++)
                    want[OFF_SUM + k] = (uint8_t)(ws >> 8 * k);
            for (unsigned way = 0; way < N_WAYS; way++) {
                uam_block_result res;
                if (!code_run(&c, way, start, UINT64_MAX, &res))
                    continue;
                n_runs++;
                if (res.kind == UAM_BR_NEXT && res.pc == PC0 + 4 && cpu.icount == 1
                    && memcmp(regfile, want, REGFILE) == 0)
                    continue;
                CHECK(0, "%s, %s, shape %u, round %u", what, way_name[way], s, r);
                if (n_failed <= 5)
                    for (unsigned n = 0; n < 5; n++) {
                        const vec x = n == 0 ? slot_of(start, qa) : n == 1 ? slot_of(start, qb)
                                    : n == 2 ? slot_of(start, qc) : n == 3 ? v : slot_of(regfile, q[0]);
                        fprintf(stderr, "  %s", (const char *[]){ "a   ", "b   ", "c   ", "want", "got " }[n]);
                        for (unsigned k = 0; k < 16; k++)
                            fprintf(stderr, " %02x", x.b[k]);
                        fputc('\n', stderr);
                    }
            }
        }
        code_free(&c);
    }
}

static unsigned imm_count(unsigned op, unsigned w)
{
    unsigned n = 1;
    while (n < 256 && uam_vop_imm_ok((uam_vop_op)op, w, n))
        n++;
    return n;
}

static void check_ops(void)
{
    static const uint8_t n_imm[4] = { 8, 16, 32, 64 };
    uam_builder b;
    uam_builder_init(&b, 64);
    unsigned forms = 0;
    for (unsigned op = 0; op < UAM_V__COUNT; op++)
        for (unsigned l = 0, w = 8; w <= 64; w *= 2, l++) {
            if (!(uam_vopinfo_table[op].widths & w / 8))
                continue;
            const unsigned n = imm_count(op, w);
            /* the ranges written out, not taken from the table under test */
            const unsigned want = op == UAM_V_SHLI || op == UAM_V_SHRI || op == UAM_V_SARI || op == UAM_V_ROTLI ? n_imm[l]
                                : op == UAM_V_BSHL || op == UAM_V_BSHR || op == UAM_V_CONCAT ? 16
                                : op == UAM_V_SPLAT ? 128 / w : op == UAM_V_MSUM ? 8
                                : op == UAM_V_SHL || op == UAM_V_SHR || op == UAM_V_SAR ? 4
                                : op == UAM_V_PERM ? 2 : 1;
            CHECK(n == want, "%s.%u takes %u immediates, not %u", uam_vopinfo_table[op].name, w, n, want);
            for (unsigned imm = 0; imm < n; imm++)
                check_op(&b, op, w, imm, n > 8 ? 24 : 120);
            forms++;
        }
    printf("test_vprofile: %u operations, %u with their lane widths\n", (unsigned)UAM_V__COUNT, forms);
    uam_builder_free(&b);
}

/* ---- 3. among reads and writes of the same bytes ---------------------------------------- */

static uint64_t rd64(const uint8_t *p) { uint64_t v = 0; for (unsigned k = 8; k-- > 0;) v = v << 8 | p[k]; return v; }
static void wr(uint8_t *p, unsigned n, uint64_t v) { for (unsigned k = 0; k < n; k++) p[k] = (uint8_t)(v >> 8 * k); }

/*
 * Programs of a few instructions, each step a PUT of 1 to 8 bytes, a GET (its value kept to
 * the end and PUT in OFF_T then), or an operation (any, half of the time one of five; its
 * summary PUT too, now and then), all on slots 0 to 2, so that most touch bytes another did,
 * or in every fourth on slots 0 to 15, more than a JIT keeps in host registers. They run
 * whole and with every deadline, on every backend, against the steps carried out one by one
 * here: the values each GET saw and the file at the stop.
 */
static void check_among(void)
{
    enum { MAX = 40 };
    struct step { uint8_t kind, w; uint32_t off, a, b, c; uint8_t op, imm; uint64_t v; bool begins, sum; } p[MAX];
    uam_builder b;
    uam_builder_init(&b, 64);
    unsigned stops = 0;
    for (unsigned round = 0; round < 3000; round++) {
        const bool many = round % 4 == 3;
        const unsigned slots = many ? N_SLOTS : 3;
        const unsigned n = many ? MAX : 4 + (unsigned)(rnd() >> 40) % 20;
        unsigned gets = 0, insns = 0;
        uam_ref got[8];
        static uint8_t start[REGFILE], want[REGFILE];
        for (unsigned k = 0; k < OFF_SUM + 8; k += 8)
            wr(start + k, 8, rnd());
        uam_builder_begin(&b, PC0);
        for (unsigned i = 0; i < n; i++) {
            const uint64_t r = rnd();
            struct step *s = &p[i];
            *s = (struct step){ .begins = i == 0 || r % 3 == 0 };
            if (s->begins) {
                uam_imark(&b, PC0 + 4 * insns, 4);
                insns++;
            }
            s->w = (uint8_t)(8u << (r >> 8) % 4);
            s->off = (uint32_t)(r >> 16) % (16 * slots) / (s->w / 8) * (s->w / 8);
            s->v = rnd();
            s->kind = (uint8_t)((r >> 32) % 10 < (many ? 1 : 5) ? 0 : (r >> 32) % 10 < (many ? 2 : 7) && gets < 8 ? 1 : 2);
            if (s->kind == 0) {
                uam_put(&b, s->w, s->off, uam_imm(&b, s->v & uam_mask(s->w)), NONE);
            } else if (s->kind == 1) {
                s->w = 64;
                s->off = s->off / 8 * 8;
                got[gets++] = uam_get(&b, 64, s->off);
            } else {
                static const uint8_t ops[] = { UAM_V_ADD, UAM_V_XOR, UAM_V_SPLAT, UAM_V_SEL, UAM_V_PERM };
                const uint64_t q = rnd();
                if (q & 1) {
                    s->op = ops[(r >> 40) % UAM_ARRAY_LEN(ops)];
                    s->w = s->op == UAM_V_ADD || s->op == UAM_V_SPLAT ? 32 : s->op == UAM_V_PERM ? 8 : 64;
                } else {
                    do {
                        s->op = (uint8_t)((rnd() >> 24) % UAM_V__COUNT);
                        s->w = (uint8_t)(8u << (rnd() >> 24) % 4);
                    } while (!(uam_vopinfo_table[s->op].widths & s->w / 8));
                    do
                        s->imm = (uint8_t)((rnd() >> 24) % 64);
                    while (!uam_vop_imm_ok((uam_vop_op)s->op, s->w, s->imm));
                }
                s->sum = uam_vopinfo_table[s->op].summary && q & 2;
                s->off = SLOT((q >> 8 & 0xFF) % slots);
                s->a = SLOT((q >> 16 & 0xFF) % slots);
                s->b = uam_vopinfo_table[s->op].n_src > 1 ? SLOT((q >> 24 & 0xFF) % slots) : 0;
                s->c = uam_vopinfo_table[s->op].n_src > 2 ? SLOT((q >> 32 & 0xFF) % slots) : 0;
                uam_ref sum = uam_vop(&b, (uam_vop_op)s->op, s->w, s->imm, s->off, s->a, s->b, s->c, s->sum);
                if (s->sum)
                    uam_put(&b, 32, OFF_SUM, sum, NONE);
            }
        }
        uam_imark(&b, PC0 + 4 * insns, 4);
        for (unsigned g = 0; g < gets; g++)
            uam_put(&b, 64, OFF_T + 8 * g, got[g], NONE);
        uam_exit(&b, NONE, uam_imm(&b, PC0 + 4 * insns + 4), UAM_EXIT_JUMP);
        code c;
        if (!code_make(&b, &c, "a program"))
            break;
        for (unsigned stop = 1; stop <= insns + 1; stop++) {
            memcpy(want, start, REGFILE);
            uint64_t seen[8];
            unsigned at = 0, g = 0;
            for (unsigned i = 0; i < n; i++) {
                const struct step *s = &p[i];
                if (s->begins && at++ == stop)
                    break;
                if (s->kind == 0) {
                    wr(want + s->off, s->w / 8, s->v);
                } else if (s->kind == 1) {
                    seen[g++] = rd64(want + s->off);
                } else {
                    uint32_t sum;
                    set_slot(want, s->off / 16, model(s->op, s->w, s->imm, slot_of(want, s->a / 16),
                                                      slot_of(want, s->b / 16), slot_of(want, s->c / 16), &sum));
                    if (s->sum)
                        wr(want + OFF_SUM, 4, sum);
                }
            }
            if (stop > insns)
                for (unsigned k = 0; k < gets; k++)
                    wr(want + OFF_T + 8 * k, 8, seen[k]);
            stops++;
            for (unsigned way = 0; way < N_WAYS; way++) {
                uam_block_result res;
                if (!code_run(&c, way, start, stop > insns ? UINT64_MAX : stop, &res))
                    continue;
                const bool ok = res.kind == (stop > insns ? UAM_BR_NEXT : UAM_BR_INTERRUPTED)
                             && res.pc == PC0 + 4 * (stop > insns ? insns + 1 : stop)
                             && memcmp(regfile, want, REGFILE) == 0;
                CHECK(ok, "round %u, %s, stopped after %u of %u instructions", round, way_name[way], stop, insns + 1);
                if (!ok && n_failed <= 3)
                    uam_print_block(stderr, way == INTERP || way == JIT ? c.raw : c.opt, NULL);
            }
        }
        code_free(&c);
    }
    printf("test_vprofile: %u runs of programs over shared slots\n", stops);
    uam_builder_free(&b);
}

/* ---- 4. sealing ------------------------------------------------------------------------- */

static uam_status pass_run(void *ctx, uam_block *blk)
{
    (void)ctx;
    (void)blk;
    return UAM_OK;
}

static void check_seal(void)
{
    static uam_isa rvv;
    rvv = uam_isa_rv32;
    rvv.name = "rv32-v";
    rvv.profiles = UAM_PROFILE_V;
    static const uam_pass base = { .name = "knows-f", .run = pass_run, .profiles = UAM_PROFILE_F };
    static const uam_pass knows = { .name = "knows-v", .run = pass_run, .profiles = UAM_PROFILE_V };
    for (unsigned k = 0; k < 2; k++) {
        uam_world *w = uam_world_new();
        uam_machine *m = uam_machine_new(w, "main");
        uam_hart *h = uam_machine_add_hart(m, "hart0", &rvv);
        CHECK(h && uam_hart_add_pass(h, k ? &knows : &base) == UAM_OK, "a pass placed");
        if (!k)
            fprintf(stderr, "(an expected refusal follows)\n");
        const uam_status st = uam_world_seal(w);
        const char *fe = uam_world_fit_error(w);
        if (k)
            CHECK(st == UAM_OK, "a pass that knows V refused: %s", fe ? fe : "(none)");
        else
            CHECK(st == UAM_ERR_INVALID && fe && strstr(fe, "pass knows-f: profile V not known"),
                  "fit error: %s", fe ? fe : "(none)");
        uam_world_free(w);
    }
}

int main(void)
{
    static uam_bus bus;
    uam_bus_init(&bus);
    cpu.regfile = regfile;
    cpu.regfile_size = REGFILE;
    cpu.isa = &v_isa;
    cpu.bus = &bus;
    uam_sched_init(&sched, &cpu.icount);
    have_jit = uam_exec_init(&ex, &cpu, &sched) == UAM_OK && uam_exec_set_jit(&ex, true);

    check_ir();
    check_ops();
    check_among();
    check_seal();
    unsigned long nat, call;
    uam_jit_vops(ex.jit, &nat, &call);
    printf("test_vprofile: %lu runs%s, %d checks, %d failed\n", n_runs, have_jit ? " with the JIT" : "",
           n_checks, n_failed);
    printf("test_vprofile: native level %u: %lu V ops compiled to host instructions, %lu to calls\n",
           uam_jit_vlevel(ex.jit), nat, call);
    return n_failed ? 1 : 0;
}
