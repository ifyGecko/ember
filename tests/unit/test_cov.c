/*
 * test_cov.c - IR passes (pass.h), UAM_OP_COV, the coverage pass (cov.h) and the
 * exception observer (exec.h).
 *
 *   - COV in the IR: verifier rules, printer, optimizer, interpreter semantics
 *     (saturation at 255, prev chaining, no effect without coverage state);
 *   - passes: a no-op pass changes nothing, a counting pass sees every IMARK, a
 *     failing or invalid pass stops the run with an error;
 *   - coverage on a small program with a known loop, on RV32, MIPS32 BE and LE,
 *     ARMv7 (ARM and Thumb-2, Thumb-2 BE8 too) and 32-bit PowerPC, under the interpreter, the JIT and the JIT without
 *     chaining: the expected
 *     hit counts and edge buckets, byte-identical maps across backends, saturation,
 *     block mode, delay-slot and duplicate-site rejection, and runs with coverage
 *     off (or on) indistinguishable from runs without it;
 *   - the exception observer seeing an illegal instruction on each ISA.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/isa/arm.h"
#include "uam/isa/avr.h"
#include "uam/isa/pic.h"
#include "uam/isa/avr32.h"
#include "uam/isa/mcs51.h"
#include "uam/isa/m6502.h"
#include "uam/isa/xtensa.h"
#include "uam/isa/z80.h"
#include "uam/isa/mips32.h"
#include "uam/isa/ppc.h"
#include "uam/isa/riscv.h"
#include "uam/isa/spu.h"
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

#define EQ64(a, b, what) do {                                              \
        uint64_t a_ = (uint64_t)(a), b_ = (uint64_t)(b);                   \
        CHECK(a_ == b_, "%s: got 0x%llx, expected 0x%llx", what,           \
              (unsigned long long)a_, (unsigned long long)b_);             \
    } while (0)

#define MAP_SIZE 4096u

/* The COV rule (docs/uam-isa.md section 7.5), as a reference model. */
static void model_cov(uint8_t *map, uint32_t mask, uint32_t *prev, uint32_t a, uint32_t b)
{
    uint32_t idx = (a ^ *prev) & mask;
    if (map[idx] != 0xff)
        map[idx]++;
    *prev = b;
}

/* ======================================================================== */
/* COV in the IR                                                             */
/* ======================================================================== */

/* imark pc; [cov a, b]; exit pc+4. */
static uam_block *cov_block(uint64_t pc, bool with_cov, uint32_t a, uint32_t b)
{
    uam_builder bd;
    uam_builder_init(&bd, 32);
    uam_builder_begin(&bd, pc);
    uam_imark(&bd, pc, 4);
    if (with_cov)
        uam_emit(&bd, UAM_OP_COV, 32, 0, 0, UAM_REF_NONE, uam_imm(&bd, a), uam_imm(&bd, b),
                 UAM_REF_NONE, 0);
    uam_exit(&bd, UAM_REF_NONE, uam_imm(&bd, pc + 4), UAM_EXIT_JUMP);
    uam_block *blk = uam_builder_finish(&bd);
    uam_builder_free(&bd);
    return blk;
}

static bool verifies(const uam_block *blk, char *err, size_t n)
{
    uam_verify_ctx vc = { .regfile_size = 256 };
    return uam_verify(blk, &vc, err, n);
}

static void test_ir_rules(void)
{
    char err[256];
    uam_block *blk = cov_block(0x100, true, 7, 3);
    CHECK(verifies(blk, err, sizeof(err)), "cov after an imark verifies: %s", err);

    /* Printer. */
    char buf[512] = "";
    FILE *f = fmemopen(buf, sizeof(buf), "w");
    uam_print_block(f, blk, NULL);
    fclose(f);
    CHECK(strstr(buf, "cov.32 7, 3") != NULL, "printer shows cov: %s", buf);

    /* Optimizer: kept, directly after its IMARK. */
    CHECK(uam_optimize(blk), "optimize");
    CHECK(blk->n_insn == 3 && blk->insn[1].op == UAM_OP_COV, "optimizer keeps cov in place");
    CHECK(verifies(blk, err, sizeof(err)), "optimized block verifies: %s", err);

    /* Width, operands, guard. */
    blk->insn[1].width = 64;
    CHECK(!verifies(blk, err, sizeof(err)) && strstr(err, "width"), "cov width must be 32: %s", err);
    blk->insn[1].width = 32;
    blk->insn[1].guard = blk->insn[1].a;
    CHECK(!verifies(blk, err, sizeof(err)), "cov takes no guard");
    blk->insn[1].guard = UAM_REF_NONE;
    uam_block_free(blk);

    /* Not directly after an IMARK. */
    uam_builder bd;
    uam_builder_init(&bd, 32);
    uam_builder_begin(&bd, 0x200);
    uam_imark(&bd, 0x200, 4);
    uam_ref t = uam_get(&bd, 32, 0);
    uam_put(&bd, 32, 4, t, UAM_REF_NONE);
    uam_emit(&bd, UAM_OP_COV, 32, 0, 0, UAM_REF_NONE, uam_imm(&bd, 1), uam_imm(&bd, 2),
             UAM_REF_NONE, 0);
    uam_exit(&bd, UAM_REF_NONE, uam_imm(&bd, 0x204), UAM_EXIT_JUMP);
    blk = uam_builder_finish(&bd);
    CHECK(!verifies(blk, err, sizeof(err)) && strstr(err, "directly follow"),
          "cov away from its imark rejected: %s", err);
    uam_block_free(blk);

    /* After a continuation IMARK (a delay slot). */
    uam_builder_begin(&bd, 0x300);
    uam_imark(&bd, 0x300, 4);
    uam_imark_cont(&bd, 0x304, 4);
    uam_emit(&bd, UAM_OP_COV, 32, 0, 0, UAM_REF_NONE, uam_imm(&bd, 1), uam_imm(&bd, 2),
             UAM_REF_NONE, 0);
    uam_exit(&bd, UAM_REF_NONE, uam_imm(&bd, 0x308), UAM_EXIT_JUMP);
    blk = uam_builder_finish(&bd);
    CHECK(!verifies(blk, err, sizeof(err)) && strstr(err, "non-continuation"),
          "cov after a continuation imark rejected: %s", err);
    uam_block_free(blk);

    /* Temp operands. */
    uam_builder_begin(&bd, 0x400);
    uam_imark(&bd, 0x400, 4);
    blk = NULL;
    uam_ref g = uam_builder_new_temp(&bd, 32);
    uam_emit(&bd, UAM_OP_COV, 32, 0, 0, UAM_REF_NONE, g, uam_imm(&bd, 2), UAM_REF_NONE, 0);
    uam_exit(&bd, UAM_REF_NONE, uam_imm(&bd, 0x404), UAM_EXIT_JUMP);
    blk = uam_builder_finish(&bd);
    CHECK(!verifies(blk, err, sizeof(err)) && strstr(err, "immediates"),
          "cov with a temp operand rejected: %s", err);
    uam_block_free(blk);
    uam_builder_free(&bd);
}

static void test_ir_semantics(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m, "machine init");
    tm_sealed(m);
    uint8_t map[MAP_SIZE] = { 0 };
    uam_cov_state cs = { .map = map, .mask = MAP_SIZE - 1 };
    uint64_t temps[8];

    uam_block *b1 = cov_block(0x100, true, 0x10, 0x5);
    uam_block *b2 = cov_block(0x104, true, 0x20, 0x9);

    /* No coverage state: nothing happens, icount counts the instruction. */
    uam_machine_cpu(m, 0)->cov = NULL;
    uam_machine_cpu(m, 0)->icount_deadline = UINT64_MAX;
    uint64_t ic = uam_machine_cpu(m, 0)->icount;
    uam_block_result r = uam_interp_block(uam_machine_cpu(m, 0), b1, NULL, temps);
    CHECK(r.kind == UAM_BR_NEXT && r.pc == 0x104, "block result");
    EQ64(uam_machine_cpu(m, 0)->icount, ic + 1, "cov does not count as an instruction");

    /* Chaining through prev, then saturation. */
    uam_machine_cpu(m, 0)->cov = &cs;
    uam_interp_block(uam_machine_cpu(m, 0), b1, NULL, temps);
    EQ64(map[0x10], 1, "first hit at a ^ 0");
    EQ64(cs.prev, 5, "prev = b");
    uam_interp_block(uam_machine_cpu(m, 0), b2, NULL, temps);
    EQ64(map[0x20 ^ 5], 1, "second hit at a ^ prev");
    EQ64(cs.prev, 9, "prev = b again");
    for (int i = 0; i < 300; i++) {
        uam_cov_reset_prev(&cs);
        uam_interp_block(uam_machine_cpu(m, 0), b1, NULL, temps);
    }
    EQ64(map[0x10], 255, "counter saturates at 255");
    unsigned nz = 0;
    for (unsigned i = 0; i < MAP_SIZE; i++)
        nz += map[i] != 0;
    EQ64(nz, 2, "nothing else touched");

    /* The mask applies to the index. */
    memset(map, 0, sizeof(map));
    uam_cov_reset_prev(&cs);
    uam_block *b3 = cov_block(0x108, true, 0xABCDE123u, 0);
    uam_interp_block(uam_machine_cpu(m, 0), b3, NULL, temps);
    EQ64(map[0x123], 1, "index masked to the map");

    uam_machine_cpu(m, 0)->cov = NULL;
    uam_block_free(b1);
    uam_block_free(b2);
    uam_block_free(b3);
    tm_free(m);
}

/* ======================================================================== */
/* A small guest program on three ISAs                                       */
/* ======================================================================== */

/*
 * s0:   x = 0                 site 0
 *       n = N
 * loop: x = x + 1             site 1
 * br:   if (x != n) goto loop site 2        (MIPS: + a delay-slot nop)
 * s3:   y = 7                 site 3
 * done: spin                  a PC hook stops the run here
 */
typedef struct prog {
    const char   *name;
    const uam_isa *isa;
    bool          big;        /* the hart big-endian (its ISA's order chosen or switchable) */
    uint64_t      base;       /* virtual address of the first instruction */
    uint64_t      phys;       /* where it is loaded */
    bool          be;
    uint32_t      w[8];
    unsigned      n;
    uint64_t      site[4];
    uint64_t      delay;      /* a delay-slot pc (MIPS), else 0 */
    uint64_t      done;
    uint64_t      illegal;    /* an illegal instruction word for this ISA */
    uint32_t      xreg;       /* register offset of x */
    bool          no_exc;     /* the ISA has no exceptions (AVR): no exception-observer test */
    const uam_mips_config *mips_cfg; /* a MIPS core other than uam_mips_ref */
} prog;

/* RV32 encodings */
static uint32_t RV_ADDI(unsigned rd, unsigned rs1, int32_t imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | rd << 7 | 0x13;
}
static uint32_t RV_BNE(unsigned rs1, unsigned rs2, int32_t off)
{
    uint32_t o = (uint32_t)off;
    return ((o >> 12) & 1) << 31 | ((o >> 5) & 0x3F) << 25 | rs2 << 20 | rs1 << 15 | 1u << 12
         | ((o >> 1) & 0xF) << 8 | ((o >> 11) & 1) << 7 | 0x63;
}
#define RV_JAL_SELF 0x0000006Fu   /* jal x0, 0 */

/* MIPS32 encodings */
static uint32_t MIPS_ADDIU(unsigned rt, unsigned rs, int16_t v)
{
    return 0x09u << 26 | rs << 21 | rt << 16 | (uint16_t)v;
}
static uint32_t MIPS_BNE(unsigned rs, unsigned rt, int32_t words)
{
    return 0x05u << 26 | rs << 21 | rt << 16 | ((uint32_t)words & 0xFFFF);
}
#define MIPS_B_SELF 0x1000FFFFu   /* beq zero, zero, . */

static prog rv_prog(int n)
{
    enum { T0 = 5, T1 = 6, T2 = 7 };
    prog p = { .name = "rv32", .isa = &uam_isa_rv32, .base = 0x1000, .phys = 0x1000, .be = false,
               .xreg = T0 * 4, .illegal = 0x00000000u };
    p.w[0] = RV_ADDI(T0, 0, 0);
    p.w[1] = RV_ADDI(T1, 0, n);
    p.w[2] = RV_ADDI(T0, T0, 1);
    p.w[3] = RV_BNE(T0, T1, -4);
    p.w[4] = RV_ADDI(T2, 0, 7);
    p.w[5] = RV_JAL_SELF;
    p.n = 6;
    p.site[0] = p.base;
    p.site[1] = p.base + 8;
    p.site[2] = p.base + 12;
    p.site[3] = p.base + 16;
    p.done = p.base + 20;
    return p;
}

static prog mips_prog(int n, bool be)
{
    enum { T0 = 8, T1 = 9, T2 = 10 };
    prog p = { .name = be ? "mips32be" : "mips32le", .isa = &uam_isa_mips32, .big = be,
               .base = 0x80001000u, .phys = 0x1000, .be = be, .xreg = T0 * 4,
               .illegal = 0x70000010u /* SPECIAL2 funct 0x10: reserved */ };
    p.w[0] = MIPS_ADDIU(T0, 0, 0);
    p.w[1] = MIPS_ADDIU(T1, 0, (int16_t)n);
    p.w[2] = MIPS_ADDIU(T0, T0, 1);
    p.w[3] = MIPS_BNE(T0, T1, -2);   /* to base+8 */
    p.w[4] = 0;                      /* delay slot: nop */
    p.w[5] = MIPS_ADDIU(T2, 0, 7);
    p.w[6] = MIPS_B_SELF;
    p.w[7] = 0;
    p.n = 8;
    p.site[0] = p.base;
    p.site[1] = p.base + 8;
    p.site[2] = p.base + 12;
    p.site[3] = p.base + 20;
    p.delay = p.base + 16;
    p.done = p.base + 24;
    return p;
}

/* Two 16-bit instructions per little-endian word, the first lowest. */
#define HW2(a, b) ((uint32_t)(a) | (uint32_t)(b) << 16)

/* MIPS16e (pc bit 0 set): x = a0, n = a1, y = a2; CMP sets T, BTNEZ branches on it. */
static prog mips16_prog(int n)
{
    enum { A0 = 4 };
    const uint16_t ext = (uint16_t)(0xF000 | (((unsigned)n >> 5) & 0x3F) << 5 | (((unsigned)n >> 11) & 0x1F));
    prog p = { .name = "mips16e", .isa = &uam_isa_mips32, .base = 0x80001001u, .phys = 0x1000,
               .be = false, .xreg = A0 * 4, .mips_cfg = &uam_mips_m16_ref,
               .illegal = HW2(0xF800, 0x17FF) /* op 0x1F: reserved; then the B to itself */ };
    p.w[0] = HW2(0x6C00, ext);                         /* li a0,0 ; extend */
    p.w[1] = HW2(0x6D00 | (n & 0x1F), 0x4C01);         /* li a1,n ; addiu a0,1 */
    p.w[2] = HW2(0xECAA, 0x61FD);                      /* cmp a0,a1 ; btnez loop */
    p.w[3] = HW2(0x6E07, 0x17FF);                      /* li a2,7 ; b . */
    p.n = 4;
    p.site[0] = p.base;
    p.site[1] = p.base + 6;
    p.site[2] = p.base + 10;
    p.site[3] = p.base + 12;
    p.done = p.base + 14;
    return p;
}

/* microMIPS (pc bit 0 set): BNE has a delay slot (a 16-bit nop); so has B16. */
static prog umips_prog(int n)
{
    enum { A0 = 4 };
    prog p = { .name = "micromips", .isa = &uam_isa_mips32, .base = 0x80001001u, .phys = 0x1000,
               .be = false, .xreg = A0 * 4, .mips_cfg = &uam_mips_umips_ref,
               .illegal = HW2(0xA400, 0xCFFF) /* 16-bit major 0x29: reserved; then b16 . */ };
    p.w[0] = HW2(0xEE00, 0x30A0);                      /* li16 a0,0 ; addiu a1,zero,... */
    p.w[1] = HW2((uint16_t)n, 0x4C82);                 /* ...n ; addiu a0,a0,1 */
    p.w[2] = HW2(0xB4A4, 0xFFFD);                      /* bne a0,a1,loop */
    p.w[3] = HW2(0x0C00, 0xEF07);                      /* (slot: nop16) ; li16 a2,7 */
    p.w[4] = HW2(0xCFFF, 0x0C00);                      /* b16 . ; (slot) */
    p.n = 5;
    p.site[0] = p.base;
    p.site[1] = p.base + 6;
    p.site[2] = p.base + 8;
    p.site[3] = p.base + 14;
    p.delay = p.base + 12;
    p.done = p.base + 16;
    return p;
}

/* ARMv7: ARM state, or Thumb-2 state (32-bit encodings only, so the program is a list of
 * words; its pcs carry bit 0, as Thumb code addresses do in ember). */
#define T32(hw1, hw2) ((uint32_t)(hw1) | (uint32_t)(hw2) << 16)   /* first halfword lowest */

static prog arm_prog(int n, bool thumb, bool be8)
{
    enum { R4 = 4 };
    const uint32_t t = thumb ? 1 : 0;
    /* BE8 code is little-endian like the rest (.be is the order the words are stored in) */
    prog p = { .name = be8 ? (thumb ? "thumb2-be8" : "armv7-be8") : (thumb ? "thumb2" : "armv7"),
               .isa = &uam_isa_arm, .big = be8, .base = 0x1000 | t,
               .phys = 0x1000, .be = false, .xreg = R4 * 4 };
    if (thumb) {
        p.illegal = T32(0xF7F0, 0xA000);                                   /* udf.w #0 */
        p.w[0] = T32(0xF04F, 0x0400);                                      /* mov.w r4, #0 */
        p.w[1] = T32(0xF240 | ((n >> 12) & 0xF), ((n >> 8) & 7) << 12 | 0x500 | (n & 0xFF));
        p.w[2] = T32(0xF104, 0x0401);                                      /* add.w r4, r4, #1 */
        p.w[3] = T32(0xEBB4, 0x0F05);                                      /* cmp.w r4, r5 */
        p.w[4] = T32(0xF47F, 0xAFFA);                                      /* bne.w base+8 */
        p.w[5] = T32(0xF04F, 0x0607);                                      /* mov.w r6, #7 */
        p.w[6] = T32(0xF7FF, 0xBFFE);                                      /* b.w . */
    } else {
        p.illegal = 0xE7F000F0u;                                           /* udf #0 */
        p.w[0] = 0xE3A04000u;                                              /* mov r4, #0 */
        p.w[1] = 0xE3005000u | ((uint32_t)n >> 12) << 16 | ((uint32_t)n & 0xFFF); /* movw r5, #n */
        p.w[2] = 0xE2844001u;                                              /* add r4, r4, #1 */
        p.w[3] = 0xE1540005u;                                              /* cmp r4, r5 */
        p.w[4] = 0x1AFFFFFCu;                                              /* bne base+8 */
        p.w[5] = 0xE3A06007u;                                              /* mov r6, #7 */
        p.w[6] = 0xEAFFFFFEu;                                              /* b . */
    }
    p.n = 7;
    p.site[0] = p.base;
    p.site[1] = p.base + 8;
    p.site[2] = p.base + 12;
    p.site[3] = p.base + 20;
    p.done = p.base + 24;
    return p;
}

/* 32-bit PowerPC (big-endian; translation is off after reset, so addresses are real). */
static prog ppc_prog(int n)
{
    enum { R4 = 4 };
    prog p = { .name = "ppc32", .isa = &uam_isa_ppc32, .base = 0x1000, .phys = 0x1000, .be = true,
               .xreg = R4 * 4, .illegal = 0x00000000u };
    p.w[0] = 0x38800000u;                         /* li r4,0 */
    p.w[1] = 0x38A00000u | ((uint32_t)n & 0xFFFF); /* li r5,n */
    p.w[2] = 0x38840001u;                         /* addi r4,r4,1 */
    p.w[3] = 0x7C042800u;                         /* cmpw r4,r5 */
    p.w[4] = 0x4082FFF8u;                         /* bne base+8 */
    p.w[5] = 0x38C00007u;                         /* li r6,7 */
    p.w[6] = 0x48000000u;                         /* b . */
    p.n = 7;
    p.site[0] = p.base;
    p.site[1] = p.base + 8;
    p.site[2] = p.base + 12;
    p.site[3] = p.base + 20;
    p.done = p.base + 24;
    return p;
}

/* The same words on 64-bit PowerPC, whose registers are eight bytes, above 4 GiB: no pc of
 * it fits 32 bits. */
static prog ppc64_prog(int n)
{
    prog p = ppc_prog(n);
    const uint64_t up = UINT64_C(1) << 32;
    p.base += up;
    p.phys += up;
    p.done += up;
    for (unsigned i = 0; i < 4; i++)
        p.site[i] += up;
    p.name = "ppc64";
    p.isa = &uam_isa_ppc64;
    p.xreg *= 2;
    return p;
}

/* The SPU: x is r4, whose preferred slot is the last word of the pair that keeps it. */
static prog spu_prog(int n)
{
    prog p = { .name = "spu", .isa = &uam_isa_spu, .base = 0x1000, .phys = 0x1000, .be = true,
               .xreg = 4 * 16 + 12, .illegal = 0x00800000u };
    p.w[0] = spu_il(4, 0);
    p.w[1] = spu_il(5, n);
    p.w[2] = spu_ai(4, 4, 1);
    p.w[3] = spu_ceq(6, 4, 5);
    p.w[4] = spu_brz(6, -2);                      /* to base+8 */
    p.w[5] = spu_il(7, 7);
    p.w[6] = spu_br(0);
    p.n = 7;
    p.site[0] = p.base;
    p.site[1] = p.base + 8;
    p.site[2] = p.base + 12;
    p.site[3] = p.base + 20;
    p.done = p.base + 24;
    return p;
}

/* 8-bit AVR (the default model, AVRe+): two instructions per little-endian word; x is
 * r25:r24 (with r27:r26 zero, so a 32-bit read of it is x), n is r23:r22. */
static prog avr_prog(int n)
{
    prog p = { .name = "avr", .isa = &uam_isa_avr, .base = 0x1000, .phys = 0x1000, .be = false,
               .xreg = 24, .no_exc = true };
    const uint32_t lo = (uint32_t)n & 0xFF, hi = ((uint32_t)n >> 8) & 0xFF;
#define AVR_LDI(d, k) (0xE000u | ((k) & 0xF0) << 4 | ((d) - 16) << 4 | ((k) & 0xF))
    p.w[0] = AVR_LDI(24, 0) | AVR_LDI(25, 0) << 16;                /* x = 0 */
    p.w[1] = AVR_LDI(22, lo) | AVR_LDI(23, hi) << 16;              /* n */
    p.w[2] = 0x9601u | 0x1786u << 16;                              /* adiw r24,1; cp r24,r22 */
    p.w[3] = 0x0797u | 0xF7E1u << 16;                              /* cpc r25,r23; brne loop */
    p.w[4] = AVR_LDI(18, 7) | 0xCFFFu << 16;                       /* y = 7; rjmp . */
#undef AVR_LDI
    p.n = 5;
    p.site[0] = p.base;
    p.site[1] = p.base + 8;
    p.site[2] = p.base + 14;
    p.site[3] = p.base + 16;
    p.done = p.base + 18;
    return p;
}

/* AVR32 (big-endian; AVR32A after reset, no MPU enabled: addresses are physical). The
 * extended (32-bit) forms keep one instruction per word. */
static prog avr32_prog(int n)
{
    enum { R4 = 4 };
    prog p = { .name = "avr32", .isa = &uam_isa_avr32, .base = 0x1000, .phys = 0x1000, .be = true,
               .xreg = R4 * 4, .illegal = 0xE000E000u };
    p.w[0] = 0xE0640000u;                         /* mov r4,0 */
    p.w[1] = 0xE0650000u | ((uint32_t)n & 0xFFFF); /* mov r5,n */
    p.w[2] = 0xE8C4FFFFu;                         /* sub r4,r4,-1 */
    p.w[3] = 0xE0440000u | ((uint32_t)n & 0xFFFF); /* cp.w r4,n */
    p.w[4] = 0xFE91FFFCu;                         /* brne base+8 */
    p.w[5] = 0xE0660007u;                         /* mov r6,7 */
    p.w[6] = 0xE08F0000u;                         /* bral . */
    p.n = 7;
    p.site[0] = p.base;
    p.site[1] = p.base + 8;
    p.site[2] = p.base + 12;
    p.site[3] = p.base + 20;
    p.done = p.base + 24;
    return p;
}

/* 8-bit PIC (the default model, PIC18): two instructions per little-endian word; x is FSR0
 * (with FSR1 zero, so a 32-bit read of it is x), counted with INCF on FSR0L/FSR0H. */
static prog pic_prog(int n)
{
    prog p = { .name = "pic18", .isa = &uam_isa_pic, .base = 0x1000, .phys = 0x1000, .be = false,
               .xreg = 12, .no_exc = true };
    const uint32_t lo = (uint32_t)n & 0xFF, hi = ((uint32_t)n >> 8) & 0xFF;
    p.w[0] = 0xEE00u | 0xF000u << 16;                  /* lfsr 0,0 */
    p.w[1] = 0x2AE9u | 0xB4D8u << 16;                  /* loop: incf FSR0L; btfsc STATUS,Z */
    p.w[2] = 0x2AEAu | (0x0E00u | lo) << 16;           /* incf FSR0H; movlw lo */
    p.w[3] = 0x62E9u | 0xD7FAu << 16;                  /* cpfseq FSR0L; bra loop */
    p.w[4] = (0x0E00u | hi) | 0x62EAu << 16;           /* movlw hi; cpfseq FSR0H */
    p.w[5] = 0xD7F7u | 0x0E07u << 16;                  /* bra loop; movlw 7 */
    p.w[6] = 0xD7FFu;                                  /* bra . */
    p.n = 7;
    p.site[0] = p.base;
    p.site[1] = p.base + 4;
    p.site[2] = p.base + 10;
    p.site[3] = p.base + 22;
    p.done = p.base + 24;
    return p;
}

/* 8051 (the default model): bytes packed little-endian into the words; x is R1:R0 of
 * bank 0 (internal RAM 0-1, with R3:R2 zero, so a 32-bit read of it is x). */
static prog mcs51_prog(int n)
{
    prog p = { .name = "mcs51", .isa = &uam_isa_mcs51, .base = 0x1000, .phys = 0x1000, .be = false,
               .xreg = 0, .illegal = 0xA5, .no_exc = true };
    const uint32_t lo = (uint32_t)n & 0xFF, hi = ((uint32_t)n >> 8) & 0xFF;
    p.w[0] = 0x00790078u;                         /* mov r0,#0; mov r1,#0 */
    p.w[1] = 0x0100B808u;                         /* loop: inc r0; cjne r0,#0,+1 */
    p.w[2] = 0xF800B809u | lo << 16;              /* inc r1; cjne r0,#lo,loop */
    p.w[3] = 0x7CF500B9u | hi << 8;               /* cjne r1,#hi,loop; mov r4,... */
    p.w[4] = 0x00FE8007u;                         /* ...#7; sjmp . */
    p.n = 5;
    p.site[0] = p.base;
    p.site[1] = p.base + 4;
    p.site[2] = p.base + 9;
    p.site[3] = p.base + 15;
    p.done = p.base + 17;
    return p;
}

/* 6502 (the default model, NMOS): x is X (low byte) and Y (high byte), with S and C,
 * which a 32-bit read of x also covers, cleared. The code is at 0, where the reset
 * vector of the zeroed RAM points. */
static prog m6502_prog(int n)
{
    prog p = { .name = "6502", .isa = &uam_isa_m6502, .base = 0, .phys = 0, .be = false,
               .xreg = 1, .illegal = 0x02, .no_exc = true };
    const uint32_t lo = (uint32_t)n & 0xFF, hi = ((uint32_t)n >> 8) & 0xFF;
    p.w[0] = 0xA09A00A2u;                         /* ldx #0; txs; ldy ... */
    p.w[1] = 0x01D0E800u;                         /* ...#0; loop: inx; bne +1 */
    p.w[2] = 0xD000E0C8u | lo << 16;              /* iny; cpx #lo; bne ... */
    p.w[3] = 0xD000C0F8u | hi << 16;              /* ...loop; cpy #hi; bne ... */
    p.w[4] = 0x1807A9F4u;                         /* ...loop; lda #7; clc */
    p.w[5] = 0x0000144Cu;                         /* jmp . */
    p.n = 6;
    p.site[0] = p.base;
    p.site[1] = p.base + 5;
    p.site[2] = p.base + 9;
    p.site[3] = p.base + 17;
    p.done = p.base + 20;
    return p;
}

/* Z80: bytes packed little-endian into the words; x is BC (with DE zero, so a 32-bit read
 * of it is x). */
static prog z80_prog(int n)
{
    prog p = { .name = "z80", .isa = &uam_isa_z80, .base = 0x1000, .phys = 0x1000, .be = false,
               .xreg = 0, .no_exc = true };
    const uint8_t lo = (uint8_t)n, hi = (uint8_t)(n >> 8);
    const uint8_t b[24] = {
        0x01, 0x00, 0x00,       /* ld bc,#0 */
        0x11, 0x00, 0x00,       /* ld de,#0 */
        0x03,                   /* loop: inc bc */
        0x79, 0xFE, lo,         /* ld a,c; cp #lo */
        0x20, 0xFA,             /* jr nz,loop */
        0x78, 0xFE, hi,         /* ld a,b; cp #hi */
        0x20, 0xF5,             /* jr nz,loop */
        0x3E, 0x07,             /* ld a,#7 */
        0x18, 0xFE,             /* jr . */
    };
    for (unsigned i = 0; i < 6; i++)
        p.w[i] = (uint32_t)b[4 * i] | (uint32_t)b[4 * i + 1] << 8 | (uint32_t)b[4 * i + 2] << 16
                 | (uint32_t)b[4 * i + 3] << 24;
    p.n = 6;
    p.site[0] = p.base;
    p.site[1] = p.base + 6;
    p.site[2] = p.base + 8;
    p.site[3] = p.base + 17;
    p.done = p.base + 19;
    return p;
}

/* Xtensa (the default model, LX6): 24-bit instructions packed little-endian into the words;
 * x is a2. */
static prog xtensa_prog(int n)
{
    prog p = { .name = "xtensa", .isa = &uam_isa_xtensa, .base = 0x1000, .phys = 0x1000, .be = false,
               .xreg = 2 * 4, .illegal = 0x00000000u /* ill */ };
    const uint32_t movi_a3 = ((uint32_t)n & 0xFF) << 16 | 0xA000u | (((uint32_t)n >> 8) & 0xF) << 8 | 0x32u;
    const uint32_t insn[6] = {
        0x00A022u,      /* movi a2, 0 */
        movi_a3,        /* movi a3, n */
        0x01C222u,      /* loop: addi a2, a2, 1 */
        0xF99237u,      /* bne a2, a3, loop */
        0x07A042u,      /* movi a4, 7 */
        0xFFFF06u,      /* j . */
    };
    uint8_t b[24] = { 0 };
    for (unsigned i = 0; i < 6; i++)
        for (unsigned k = 0; k < 3; k++)
            b[3 * i + k] = (uint8_t)(insn[i] >> (8 * k));
    for (unsigned i = 0; i < 5; i++)
        p.w[i] = (uint32_t)b[4 * i] | (uint32_t)b[4 * i + 1] << 8 | (uint32_t)b[4 * i + 2] << 16
                 | (uint32_t)b[4 * i + 3] << 24;
    p.n = 5;
    p.site[0] = p.base;
    p.site[1] = p.base + 6;
    p.site[2] = p.base + 9;
    p.site[3] = p.base + 12;
    p.done = p.base + 15;
    return p;
}

typedef enum { BK_INTERP, BK_JIT, BK_JIT_NOCHAIN } backend;
static const char *const bk_name[] = { "interp", "jit", "jit-nochain" };

typedef enum { COV_NONE, COV_OFF, COV_SITES, COV_BLOCKS, COV_BLOCKS_EX } cov_mode;

typedef struct run_cfg {
    cov_mode            mode;
    const uam_cov_site *sites;
    size_t              n_sites;
    const uam_pass     *pass;       /* an extra pass, or NULL */
    uam_exc_hook_fn     exc_hook;
    void               *exc_ctx;
    bool                illegal_at_s3;  /* replace site 3's instruction by an illegal one */
    bool                skip_repeat;    /* uam_cov_state.skip_repeat */
    unsigned            cmp;            /* compare instrumentation: CMP_* */
    /* COV_BLOCKS_EX: block options, a history shape, a touched list (cap; 0: none) */
    uam_cov_block_opts  bo;
    uam_cov_history     hist;
    uint32_t            touched_cap;
    unsigned            block_insns;    /* 0: the default */
} run_cfg;

enum { CMP_ON = 1, CMP_LOG = 2 };   /* CMP_ON alone: attached, not logging */
#define LOG_MAX 64u

typedef struct run_out {
    uam_stop_reason why;
    uint64_t        pc, icount;
    uint8_t         regs[256];
    uint8_t         map[MAP_SIZE];
    uam_exec_stats  stats;
    uam_cmp_entry   log[LOG_MAX];
    size_t          n_log;
    uint64_t        dropped;
    uint32_t        touched[MAP_SIZE];
    uint32_t        n_touched;
    bool            overflow;
} run_out;

static uam_hook_action stop_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx; (void)cpu; (void)pc;
    return UAM_HOOK_STOP;
}

static void put_word(uam_machine *m, const prog *p, uint64_t pa, uint32_t w)
{
    uint8_t b[4];
    for (int i = 0; i < 4; i++)
        b[i] = (uint8_t)(p->be ? w >> (24 - 8 * i) : w >> (8 * i));
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, b, 4) == UAM_OK, "load word");
}

static void run_prog(const prog *p, backend bk, const run_cfg *cfg, run_out *out)
{
    memset(out, 0, sizeof(*out));
    uam_machine *m = (p->big ? tm_new_order(p->isa, true) : tm_new(p->isa));
    CHECK(m, "%s: machine init", p->name);
    if (p->mips_cfg)
        CHECK(uam_mips_configure(uam_machine_hart(m, 0), p->mips_cfg) == UAM_OK, "%s: configure", p->name);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", p->phys & ~UINT64_C(0xFFFFF), 1 << 20) == UAM_OK,
          "map ram");
    for (unsigned i = 0; i < p->n; i++)
        put_word(m, p, p->phys + 4 * i, p->w[i]);
    if (cfg->illegal_at_s3)
        put_word(m, p, p->phys + (p->site[3] - p->base), (uint32_t)p->illegal);
    tm_seal_at(m, p->base);
    if (bk != BK_INTERP)
        CHECK(uam_machine_set_jit(m, true), "jit available");
    uam_machine_set_chain(m, bk == BK_JIT);
    CHECK(uam_exec_add_pc_hook(uam_machine_exec(m, 0), p->done, stop_hook, NULL) == UAM_OK, "hook");

    uam_cov_state cs = { .map = out->map, .mask = MAP_SIZE - 1, .skip_repeat = cfg->skip_repeat,
                         .last_pc = UAM_COV_NO_PC };
    uam_cov_touched touched = { .idx = out->touched, .cap = cfg->touched_cap };
    if (cfg->mode == COV_BLOCKS_EX) {
        uam_cov_state_init(&cs, out->map, MAP_SIZE, &cfg->hist);
        cs.skip_repeat = cfg->skip_repeat;
        if (cfg->touched_cap)
            cs.touched = &touched;
    }
    if (cfg->block_insns)
        uam_machine_set_max_block(m, cfg->block_insns);
    char err[128];
    switch (cfg->mode) {
    case COV_NONE:
        break;
    case COV_OFF:   /* on, then off again */
        CHECK(uam_exec_set_block_coverage(uam_machine_exec(m, 0), &cs) == UAM_OK, "blocks on");
        CHECK(uam_exec_set_coverage(uam_machine_exec(m, 0), NULL, 0, NULL, err, sizeof(err)) == UAM_OK,
              "off");
        CHECK(uam_machine_cpu(m, 0)->cov == NULL && uam_machine_exec(m, 0)->n_passes == 0,
              "coverage off detaches the state");
        break;
    case COV_SITES:
        CHECK(uam_exec_set_coverage(uam_machine_exec(m, 0), cfg->sites, cfg->n_sites, &cs, err, sizeof(err)) == UAM_OK,
              "set coverage: %s", err);
        break;
    case COV_BLOCKS:
        CHECK(uam_exec_set_block_coverage(uam_machine_exec(m, 0), &cs) == UAM_OK, "block coverage");
        break;
    case COV_BLOCKS_EX:
        CHECK(uam_exec_set_block_coverage_ex(uam_machine_exec(m, 0), &cs, &cfg->bo) == UAM_OK,
              "block coverage ex");
        break;
    }
    if (cfg->pass)
        CHECK(uam_exec_add_pass(uam_machine_exec(m, 0), cfg->pass) == UAM_OK, "add pass");
    if (cfg->exc_hook)
        uam_exec_add_exc_hook(uam_machine_exec(m, 0), cfg->exc_hook, cfg->exc_ctx);
    uam_cmp_state *cmp = NULL;
    if (cfg->cmp) {
        cmp = uam_cmp_state_create(LOG_MAX);
        CHECK(cmp != NULL, "cmp state");
        uam_cmp_set_logging(cmp, cfg->cmp & CMP_LOG);
        CHECK(uam_exec_set_cmp(uam_machine_exec(m, 0), cmp) == UAM_OK && uam_machine_cpu(m, 0)->cmp == cmp,
              "set cmp");
    }

    out->why = uam_machine_run(m, 200000);
    if (cmp) {
        size_t n;
        const uam_cmp_entry *e = uam_cmp_log(cmp, &n, &out->dropped);
        out->n_log = n;
        memcpy(out->log, e, n * sizeof(*e));
    }
    out->n_touched = touched.n;
    out->overflow = touched.overflow;
    const uam_cpu *c = uam_machine_cpu(m, 0);
    out->pc = c->pc;
    out->icount = c->icount;
    memcpy(out->regs, c->regfile, c->regfile_size < 256 ? c->regfile_size : 256);
    out->stats = uam_machine_exec(m, 0)->stats;
    tm_free(m);
    uam_cmp_state_destroy(cmp);
}

static bool same_state(const run_out *a, const run_out *b)
{
    return a->why == b->why && a->pc == b->pc && a->icount == b->icount
        && !memcmp(a->regs, b->regs, sizeof(a->regs));
}

static unsigned map_nonzero(const uint8_t *map)
{
    unsigned n = 0;
    for (unsigned i = 0; i < MAP_SIZE; i++)
        n += map[i] != 0;
    return n;
}

/* The site sequence the program executes for loop count n: 0, (1, 2) x n, 3. */
static void model_run(const uam_cov_site *s, int n, uint8_t *map)
{
    uint32_t prev = 0;
    memset(map, 0, MAP_SIZE);
    model_cov(map, MAP_SIZE - 1, &prev, s[0].a, s[0].b);
    for (int i = 0; i < n; i++) {
        model_cov(map, MAP_SIZE - 1, &prev, s[1].a, s[1].b);
        model_cov(map, MAP_SIZE - 1, &prev, s[2].a, s[2].b);
    }
    model_cov(map, MAP_SIZE - 1, &prev, s[3].a, s[3].b);
}

static uint32_t spread(uint32_t id)
{
    uint64_t v = id;
    v ^= v >> 33;
    v *= UINT64_C(0xff51afd7ed558ccd);
    v ^= v >> 33;
    return (uint32_t)v & (MAP_SIZE - 1);
}

static void test_coverage_on(const prog *p3, const prog *p300)
{
    /* Block counts: B = 0, one bucket per site. */
    uam_cov_site counts[4], edges[4];
    for (unsigned i = 0; i < 4; i++) {
        counts[i] = (uam_cov_site){ .pc = p3->site[i], .a = 100 + i, .b = 0 };
        edges[i]  = (uam_cov_site){ .pc = p3->site[i], .a = i, .b = spread(i) };
    }
    run_out base, out[3], ref;
    run_cfg none = { .mode = COV_NONE };
    run_prog(p3, BK_INTERP, &none, &base);
    CHECK(base.why == UAM_STOP_HOOK && base.pc == p3->done, "%s: runs to done (%s at 0x%llx)",
          p3->name, uam_stop_reason_str(base.why), (unsigned long long)base.pc);
    EQ64(uam_cpu_reg_read(&(uam_cpu){ .regfile = base.regs }, p3->xreg, 32), 3, "loop ran 3 times");

    uint8_t want[MAP_SIZE];
    for (int bk = 0; bk < 3; bk++) {
        run_cfg c = { .mode = COV_SITES, .sites = counts, .n_sites = 4 };
        run_prog(p3, (backend)bk, &c, &out[bk]);
        CHECK(same_state(&out[bk], &base), "%s/%s: coverage changes nothing in the guest",
              p3->name, bk_name[bk]);
        EQ64(out[bk].map[100], 1, "site 0 once");
        EQ64(out[bk].map[101], 3, "site 1 three times");
        EQ64(out[bk].map[102], 3, "site 2 three times");
        EQ64(out[bk].map[103], 1, "site 3 once");
        EQ64(map_nonzero(out[bk].map), 4, "only the sites");
        if (bk)
            CHECK(!memcmp(out[bk].map, out[0].map, MAP_SIZE), "%s/%s: map identical to the interpreter",
                  p3->name, bk_name[bk]);
    }

    /* Edges: the whole map equals the reference model. */
    model_run(edges, 3, want);
    for (int bk = 0; bk < 3; bk++) {
        run_cfg c = { .mode = COV_SITES, .sites = edges, .n_sites = 4 };
        run_prog(p3, (backend)bk, &c, &out[bk]);
        CHECK(!memcmp(out[bk].map, want, MAP_SIZE), "%s/%s: edge buckets match the model",
              p3->name, bk_name[bk]);
    }

    /* Saturation through real execution (300 iterations). */
    for (unsigned i = 0; i < 4; i++)
        counts[i].pc = p300->site[i];
    for (int bk = 0; bk < 3; bk++) {
        run_cfg c = { .mode = COV_SITES, .sites = counts, .n_sites = 4 };
        run_prog(p300, (backend)bk, &c, &out[bk]);
        EQ64(out[bk].map[101], 255, "site 1 saturates");
        EQ64(out[bk].map[103], 1, "site 3 once");
        if (bk)
            CHECK(!memcmp(out[bk].map, out[0].map, MAP_SIZE), "%s/%s: saturated map identical",
                  p300->name, bk_name[bk]);
    }
    /* The loop block links to itself, so COV runs in chained native code too. */
    CHECK(out[BK_JIT].stats.blocks_chained > 0, "%s: the jit run chained (%llu hops)", p300->name,
          (unsigned long long)out[BK_JIT].stats.blocks_chained);

    /* Block mode: backends agree byte for byte; the guest is unaffected. */
    for (int bk = 0; bk < 3; bk++) {
        run_cfg c = { .mode = COV_BLOCKS };
        run_prog(p3, (backend)bk, &c, &out[bk]);
        CHECK(same_state(&out[bk], &base), "%s/%s: block coverage changes nothing", p3->name, bk_name[bk]);
        CHECK(map_nonzero(out[bk].map) > 0, "block mode records something");
        if (bk)
            CHECK(!memcmp(out[bk].map, out[0].map, MAP_SIZE), "%s/%s: block map identical",
                  p3->name, bk_name[bk]);
    }

    /* Coverage turned on and off again: exactly a run without it, every backend. */
    for (int bk = 0; bk < 3; bk++) {
        run_cfg c = { .mode = COV_OFF };
        run_prog(p3, (backend)bk, &c, &ref);
        CHECK(same_state(&ref, &base), "%s/%s: coverage off = no coverage", p3->name, bk_name[bk]);
        EQ64(map_nonzero(ref.map), 0, "nothing counted while off");
        EQ64(ref.stats.blocks_translated, base.stats.blocks_translated, "same blocks");
    }
}

/*
 * skip_repeat: with only site 1 in the loop (site 2 left out), the loop runs site 1
 * back to back. Every execution counts without skip_repeat; with it the repeats
 * collapse into one count and the edge from site 1 to itself never appears. The
 * interpreter and the JIT (chained or not) agree.
 */
static void test_skip_repeat(const prog *p3)
{
    const uam_cov_site counts[3] = { { p3->site[0], 100, 0 }, { p3->site[1], 101, 0 },
                                     { p3->site[3], 103, 0 } };
    uam_cov_site edges[3];
    for (unsigned i = 0; i < 3; i++)
        edges[i] = (uam_cov_site){ .pc = counts[i].pc, .a = i + 1, .b = spread(i + 1) };
    run_out out[3];
    for (int bk = 0; bk < 3; bk++) {
        run_cfg every = { .mode = COV_SITES, .sites = counts, .n_sites = 3 };
        run_prog(p3, (backend)bk, &every, &out[bk]);
        EQ64(out[bk].map[101], 3, "without skip_repeat the self-loop counts every time");
        run_cfg skip = every;
        skip.skip_repeat = true;
        run_prog(p3, (backend)bk, &skip, &out[bk]);
        EQ64(out[bk].map[100], 1, "skip_repeat: site 0 once");
        EQ64(out[bk].map[101], 1, "skip_repeat: back-to-back runs of site 1 count once");
        EQ64(out[bk].map[103], 1, "skip_repeat: site 3 once");
        if (bk)
            CHECK(!memcmp(out[bk].map, out[0].map, MAP_SIZE), "%s/%s: skip_repeat map identical",
                  p3->name, bk_name[bk]);
    }
    /* Edges: the stream is 0, 1, 3 - no 1 -> 1 edge. */
    uint8_t want[MAP_SIZE] = { 0 };
    uint32_t prev = 0;
    for (unsigned i = 0; i < 3; i++)
        model_cov(want, MAP_SIZE - 1, &prev, edges[i].a, edges[i].b);
    for (int bk = 0; bk < 3; bk++) {
        run_cfg c = { .mode = COV_SITES, .sites = edges, .n_sites = 3, .skip_repeat = true };
        run_prog(p3, (backend)bk, &c, &out[bk]);
        CHECK(!memcmp(out[bk].map, want, MAP_SIZE), "%s/%s: skip_repeat edges match the model",
              p3->name, bk_name[bk]);
    }
    /* The reference itself. */
    uint8_t m[16] = { 0 };
    uam_cov_state r;
    uam_cov_state_init(&r, m, 16, NULL);
    r.skip_repeat = true;
    uam_cov_count(&r, 0x10, 1, 0);
    uam_cov_count(&r, 0x10, 1, 0);
    uam_cov_count(&r, 0x20, 2, 0);
    uam_cov_count(&r, 0x10, 1, 0);
    EQ64(m[1], 2, "reference: a repeat is skipped, a return after another site is not");
    EQ64(r.last_pc, 0x10, "reference: last_pc is the last site counted");
    uam_cov_reset_prev(&r);
    EQ64(r.last_pc, 0x10, "uam_cov_reset_prev keeps last_pc");
}

static void test_site_errors(const prog *p)
{
    uam_machine *m = (p->big ? tm_new_order(p->isa, true) : tm_new(p->isa));
    CHECK(m, "machine init");
    uint8_t map[MAP_SIZE];
    uam_cov_state cs = { .map = map, .mask = MAP_SIZE - 1 };
    char err[128] = "";
    uam_cov_site dup[2] = { { .pc = 0x40, .a = 1 }, { .pc = 0x40, .a = 2 } };
    CHECK(uam_exec_set_coverage(uam_machine_exec(m, 0), dup, 2, &cs, err, sizeof(err)) == UAM_ERR_INVALID
          && strstr(err, "0x40"), "duplicate sites rejected: %s", err);
    CHECK(uam_machine_cpu(m, 0)->cov == NULL, "a rejected table leaves coverage off");
    uam_cov_state bad = { .map = map, .mask = 1000 };
    CHECK(uam_exec_set_coverage(uam_machine_exec(m, 0), dup, 1, &bad, err, sizeof(err)) == UAM_ERR_INVALID,
          "map size must be a power of two");

    /* The history shape is checked too. */
    uam_cov_history deep = { .depth = UAM_COV_HIST_MAX + 1 };
    uam_cov_state_init(&bad, map, MAP_SIZE, &deep);
    CHECK(uam_exec_set_coverage(uam_machine_exec(m, 0), dup, 1, &bad, err, sizeof(err)) == UAM_ERR_INVALID
          && strstr(err, "deeper"), "history deeper than UAM_COV_HIST_MAX rejected: %s", err);
    unsigned bits = 0;
    while ((1u << bits) < MAP_SIZE)
        bits++;
    uam_cov_history wide = { .depth = 2, .rot = { 1, (uint8_t)bits } };
    uam_cov_state_init(&bad, map, MAP_SIZE, &wide);
    CHECK(uam_exec_set_coverage(uam_machine_exec(m, 0), dup, 1, &bad, err, sizeof(err)) == UAM_ERR_INVALID
          && strstr(err, "below"), "rotation by the full map width rejected: %s", err);
    uam_cov_history ok = { .depth = 2, .rot = { 1, (uint8_t)(bits - 1) } };
    uam_cov_state nobits = { .map = map, .mask = MAP_SIZE - 1, .depth = 2, .rot = { 1, 2 } };
    CHECK(uam_exec_set_coverage(uam_machine_exec(m, 0), dup, 1, &nobits, err, sizeof(err)) == UAM_ERR_INVALID
          && strstr(err, "bits"), "rotation without bits (no uam_cov_state_init) rejected: %s", err);
    uam_cov_state good;
    uam_cov_state_init(&good, map, MAP_SIZE, &ok);
    CHECK(uam_exec_set_coverage(uam_machine_exec(m, 0), dup, 1, &good, err, sizeof(err)) == UAM_OK,
          "a valid history shape is accepted: %s", err);

    /* Reset forgets the whole history, not just the newest value. */
    for (unsigned j = 0; j < UAM_COV_HIST_MAX; j++)
        good.hist[j] = 0x100 + j;
    uam_cov_reset_prev(&good);
    unsigned left = 0;
    for (unsigned j = 0; j < UAM_COV_HIST_MAX; j++)
        left += good.hist[j] != 0;
    CHECK(left == 0 && good.prev == 0, "uam_cov_reset_prev clears all %u history values",
          UAM_COV_HIST_MAX);

    /* uam_cov_count, the reference: depth 2, no rotation is N=3 XOR folding. */
    uint8_t m2[16] = { 0 };
    uam_cov_history d2 = { .depth = 2 };
    uam_cov_state r;
    uam_cov_state_init(&r, m2, 16, &d2);
    uam_cov_count(&r, 0, 1, 3);       /* idx 1 ^ 0 ^ 0           */
    uam_cov_count(&r, 0, 2, 5);       /* idx 2 ^ 3 ^ 0 = 1       */
    uam_cov_count(&r, 0, 4, 9);       /* idx 4 ^ 5 ^ 3 = 2       */
    CHECK(m2[1] == 2 && m2[2] == 1 && r.hist[0] == 9 && r.hist[1] == 5,
          "depth-2 history folds the last two B values");
    uam_exec_set_coverage(uam_machine_exec(m, 0), NULL, 0, NULL, NULL, 0);
    tm_free(m);

    if (!p->delay)
        return;
    /* A delay-slot site cannot be instrumented: the run stops with an error. */
    uam_cov_site ds = { .pc = p->delay, .a = 1 };
    run_cfg c = { .mode = COV_SITES, .sites = &ds, .n_sites = 1 };
    run_out out;
    fprintf(stderr, "(expected delay-slot error follows)\n");
    run_prog(p, BK_INTERP, &c, &out);
    CHECK(out.why == UAM_STOP_ERROR, "%s: delay-slot site stops the run (%s)", p->name,
          uam_stop_reason_str(out.why));
}

/* ======================================================================== */
/* Passes                                                                    */
/* ======================================================================== */

static uam_status noop_run(void *ctx, uam_block *blk) { (void)ctx; (void)blk; return UAM_OK; }

static uam_status count_run(void *ctx, uam_block *blk)
{
    uint64_t *n = ctx;
    for (uint32_t i = 0; i < blk->n_insn; i++)
        *n += blk->insn[i].op == UAM_OP_IMARK;
    return UAM_OK;
}

static uam_status fail_run(void *ctx, uam_block *blk) { (void)ctx; (void)blk; return UAM_ERR_INVALID; }

/* Breaks the IR: moves the block's terminator to the front. */
static uam_status break_run(void *ctx, uam_block *blk)
{
    (void)ctx;
    uam_insn t = blk->insn[blk->n_insn - 1];
    uint32_t at = 0;
    return uam_block_insert(blk, &at, &t, 1);
}

/* The passes here ignore every op they do not look for, F ops too (a hart of an ISA that
 * declares the F profile refuses a pass that does not know it). */
static void test_passes(const prog *p)
{
    run_out base, out;
    run_cfg none = { .mode = COV_NONE };
    run_prog(p, BK_INTERP, &none, &base);

    for (int bk = 0; bk < 3; bk++) {
        uam_pass noop = { .name = "noop", .run = noop_run, .profiles = UAM_PROFILE_F | UAM_PROFILE_V };
        run_cfg c = { .mode = COV_NONE, .pass = &noop };
        run_prog(p, (backend)bk, &c, &out);
        CHECK(same_state(&out, &base), "%s/%s: a no-op pass changes nothing", p->name, bk_name[bk]);

        uint64_t n_imark = 0;
        uam_pass count = { .name = "count", .run = count_run, .ctx = &n_imark,
                          .profiles = UAM_PROFILE_F | UAM_PROFILE_V };
        c.pass = &count;
        run_prog(p, (backend)bk, &c, &out);
        CHECK(same_state(&out, &base), "%s/%s: a counting pass changes nothing", p->name, bk_name[bk]);
        CHECK(n_imark > 0 && n_imark >= p->n - 1, "%s/%s: the pass saw %llu imarks", p->name,
              bk_name[bk], (unsigned long long)n_imark);
    }
    uam_pass fail = { .name = "failing", .run = fail_run, .profiles = UAM_PROFILE_F | UAM_PROFILE_V };
    run_cfg c = { .mode = COV_NONE, .pass = &fail };
    fprintf(stderr, "(expected pass errors follow)\n");
    run_prog(p, BK_INTERP, &c, &out);
    EQ64(out.why, UAM_STOP_ERROR, "a failing pass stops the run");
    uam_pass brk = { .name = "breaking", .run = break_run, .profiles = UAM_PROFILE_F | UAM_PROFILE_V };
    c.pass = &brk;
    run_prog(p, BK_INTERP, &c, &out);
    EQ64(out.why, UAM_STOP_ERROR, "a pass producing invalid IR stops the run");

    /* Registration. */
    uam_machine *m = (p->big ? tm_new_order(p->isa, true) : tm_new(p->isa));
    CHECK(m, "machine init");
    uam_pass a = { .name = "a", .run = noop_run, .profiles = UAM_PROFILE_F | UAM_PROFILE_V },
             b = { .name = "b", .run = noop_run, .profiles = UAM_PROFILE_F | UAM_PROFILE_V };
    CHECK(uam_exec_add_pass(uam_machine_exec(m, 0), &a) == UAM_OK, "add a");
    CHECK(uam_exec_add_pass(uam_machine_exec(m, 0), &a) == UAM_ERR_INVALID, "adding twice is rejected");
    CHECK(uam_exec_add_pass(uam_machine_exec(m, 0), &b) == UAM_OK, "add b");
    CHECK(uam_machine_exec(m, 0)->passes[0] == &a && uam_machine_exec(m, 0)->passes[1] == &b,
          "registration order");
    CHECK(uam_exec_remove_pass(uam_machine_exec(m, 0), &a), "remove a");
    CHECK(!uam_exec_remove_pass(uam_machine_exec(m, 0), &a), "remove a again");
    CHECK(uam_machine_exec(m, 0)->n_passes == 1 && uam_machine_exec(m, 0)->passes[0] == &b, "b remains");
    tm_free(m);
}

/* ======================================================================== */
/* Exception observer                                                        */
/* ======================================================================== */

typedef struct exc_seen {
    unsigned        n;
    uam_exception   e;
    uint64_t        cpu_pc;
    uam_hook_action act;
} exc_seen;

static uam_hook_action exc_obs(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    exc_seen *s = ctx;
    if (!s->n++) {
        s->e = *e;
        s->cpu_pc = cpu->pc;
    }
    return s->act;
}

static void test_exc_hook(const prog *p)
{
    if (p->no_exc)
        return;
    for (int bk = 0; bk < 3; bk++) {
        exc_seen s = { .act = UAM_HOOK_STOP };
        run_cfg c = { .mode = COV_NONE, .exc_hook = exc_obs, .exc_ctx = &s, .illegal_at_s3 = true };
        run_out out;
        run_prog(p, (backend)bk, &c, &out);
        EQ64(out.why, UAM_STOP_EXC_HOOK, "the observer stops the run");
        EQ64(s.n, 1, "seen once");
        EQ64(s.e.kind, UAM_EXC_TRAP, "an illegal instruction is a TRAP exception");
        EQ64(s.e.pc, p->site[3], "at the illegal instruction");
        EQ64(s.cpu_pc, p->site[3], "cpu->pc is precise");
        EQ64(out.pc, p->site[3], "the run stops there");
        EQ64(out.stats.exceptions, 0, "not delivered");

        /* CONTINUE: delivered as usual (the handler at the vector is not ours, so the
         * run goes on until the instruction budget or a fault loop; only the first
         * report matters here). */
        s = (exc_seen){ .act = UAM_HOOK_CONTINUE };
        run_prog(p, (backend)bk, &c, &out);
        CHECK(s.n >= 1 && s.e.pc == p->site[3], "%s/%s: continue: the exception is reported",
              p->name, bk_name[bk]);
        CHECK(out.stats.exceptions >= 1, "and delivered");
    }
}

/* ======================================================================== */
/* Compare instrumentation (cmp.h): CMPLOG, the pass, the state              */
/* ======================================================================== */

static unsigned count_op(const uam_block *blk, uam_opcode op)
{
    unsigned n = 0;
    for (uint32_t i = 0; i < blk->n_insn; i++)
        n += blk->insn[i].op == op;
    return n;
}

static const uam_insn *nth_op(const uam_block *blk, uam_opcode op, unsigned k, uint32_t *at)
{
    for (uint32_t i = 0; i < blk->n_insn; i++)
        if (blk->insn[i].op == op && !k--) {
            if (at)
                *at = i;
            return &blk->insn[i];
        }
    return NULL;
}

static void test_cmplog_ir(void)
{
    char err[160];
    /* the verifier */
    uam_builder bd;
    uam_builder_init(&bd, 32);
    uam_builder_begin(&bd, 0x100);
    uam_imark(&bd, 0x100, 4);
    uam_ref x = uam_get(&bd, 32, 0);
    uam_emit(&bd, UAM_OP_CMPLOG, 32, UAM_CMP_EQ | UAM_CMP_IMM, 7, UAM_REF_NONE, x,
             uam_imm(&bd, 0x1234), UAM_REF_NONE, 0);
    uam_exit(&bd, UAM_REF_NONE, uam_imm(&bd, 0x104), UAM_EXIT_JUMP);
    uam_block *blk = uam_builder_finish(&bd);
    CHECK(verifies(blk, err, sizeof(err)), "cmplog verifies: %s", err);
    blk->insn[2].flags = 0x10;
    CHECK(!verifies(blk, err, sizeof(err)), "cmplog: unknown kind flags rejected");
    blk->insn[2].flags = UAM_CMP_EQ;
    blk->insn[2].width = 1;
    CHECK(!verifies(blk, err, sizeof(err)), "cmplog: width 1 rejected");
    blk->insn[2].width = 32;
    blk->insn[2].c = blk->insn[2].a;
    CHECK(!verifies(blk, err, sizeof(err)), "cmplog: a third operand rejected");
    uam_block_free(blk);
    uam_builder_free(&bd);

    /* the pass, on the shapes it recognises */
    uam_builder_init(&bd, 32);
    uam_builder_begin(&bd, 0x100);
    uam_imark(&bd, 0x100, 4);
    uam_ref a = uam_get(&bd, 32, 0), b = uam_get(&bd, 32, 4);
    uam_ref d = uam_binop(&bd, UAM_OP_SUB, 32, a, b);               /* a flags ISA's cmp a, b */
    uam_ref z = uam_binop(&bd, UAM_OP_EQ, 32, d, uam_imm(&bd, 0));
    uam_ref sg = uam_binop(&bd, UAM_OP_SLT, 32, d, uam_imm(&bd, 0));
    uam_ref v = uam_binop(&bd, UAM_OP_SBORROW, 32, a, b);
    uam_put(&bd, 8, 8, uam_unop(&bd, UAM_OP_ZEXT, 8, z), UAM_REF_NONE);
    uam_put(&bd, 8, 9, uam_unop(&bd, UAM_OP_ZEXT, 8, sg), UAM_REF_NONE);
    uam_put(&bd, 8, 10, uam_unop(&bd, UAM_OP_ZEXT, 8, v), UAM_REF_NONE);
    uam_imark(&bd, 0x104, 4);
    uam_ref e1 = uam_binop(&bd, UAM_OP_EQ, 32, a, uam_imm(&bd, 0x1234));  /* a == magic */
    uam_ref e2 = uam_binop(&bd, UAM_OP_ULT, 32, uam_imm(&bd, 5), b);      /* 5 < b: swapped */
    uam_ref xo = uam_binop(&bd, UAM_OP_XOR, 32, b, uam_imm(&bd, 0xE5910000u));
    uam_ref e7 = uam_binop(&bd, UAM_OP_EQ, 32, xo, uam_imm(&bd, 0x3C6A));   /* xoris + cmplwi */
    uam_ref sb = uam_binop(&bd, UAM_OP_SUB, 32, a, uam_imm(&bd, 0x30));
    uam_ref e8 = uam_binop(&bd, UAM_OP_ULE, 32, sb, uam_imm(&bd, 9));      /* '0' <= a <= '9' */
    uam_ref s1 = uam_binop(&bd, UAM_OP_ADD, 32, a, uam_imm(&bd, 1));
    uam_ref e3 = uam_binop(&bd, UAM_OP_EQ, 32, s1, uam_imm(&bd, 0));     /* zero flag of an add */
    uam_ref e4 = uam_binop(&bd, UAM_OP_EQ, 32, a, uam_imm(&bd, 0));      /* a == 0 */
    uam_ref e5 = uam_binop(&bd, UAM_OP_EQ, 32, a, a);                    /* a == a */
    uam_ref e6 = uam_binop(&bd, UAM_OP_EQ, 1, uam_unop(&bd, UAM_OP_TRUNC, 1, a), z); /* booleans */
    uam_ref any = uam_binop(&bd, UAM_OP_OR, 1, uam_binop(&bd, UAM_OP_OR, 1, e1, e2),
                            uam_binop(&bd, UAM_OP_OR, 1, uam_binop(&bd, UAM_OP_OR, 1, e3, e4),
                                      uam_binop(&bd, UAM_OP_OR, 1, e5,
                                                uam_binop(&bd, UAM_OP_OR, 1, e6,
                                                          uam_binop(&bd, UAM_OP_OR, 1, e7, e8)))));
    uam_exit(&bd, any, uam_imm(&bd, 0x200), UAM_EXIT_JUMP);
    uam_exit(&bd, UAM_REF_NONE, uam_imm(&bd, 0x108), UAM_EXIT_JUMP);
    blk = uam_builder_finish(&bd);
    CHECK(verifies(blk, err, sizeof(err)), "pass input verifies: %s", err);
    uint32_t sub_at = 0;
    nth_op(blk, UAM_OP_SUB, 0, &sub_at);
    uam_cmp_pass *cp;
    CHECK(uam_cmp_pass_create(&cp) == UAM_OK, "cmp pass");
    const uam_pass *pass = uam_cmp_pass_get(cp);
    CHECK(pass->run(pass->ctx, blk) == UAM_OK, "cmp pass runs");
    CHECK(verifies(blk, err, sizeof(err)), "pass output verifies: %s", err);
    CHECK(count_op(blk, UAM_OP_CMPLOG) == 5, "five records, not %u", count_op(blk, UAM_OP_CMPLOG));
    uint32_t at;
    const uam_insn *r0 = nth_op(blk, UAM_OP_CMPLOG, 0, &at);
    CHECK(r0 && at == sub_at && r0->a == a && r0->b == b
          && r0->flags == (UAM_CMP_EQ | UAM_CMP_ORDER | UAM_CMP_SIGNED)
          && r0->aux == uam_cmp_site(0x100, 0) && r0->width == 32,
          "the flags of cmp a, b: one record before the sub, kinds or-ed");
    const uam_insn *r1 = nth_op(blk, UAM_OP_CMPLOG, 1, NULL);
    CHECK(r1 && r1->a == a && uam_ref_is_imm(r1->b) && blk->imm[uam_ref_index(r1->b)] == 0x1234
          && r1->flags == (UAM_CMP_EQ | UAM_CMP_IMM) && r1->aux == uam_cmp_site(0x104, 0),
          "a == magic: the constant is b");
    const uam_insn *r2 = nth_op(blk, UAM_OP_CMPLOG, 2, NULL);
    CHECK(r2 && r2->a == b && uam_ref_is_imm(r2->b) && blk->imm[uam_ref_index(r2->b)] == 5
          && r2->flags == (UAM_CMP_ORDER | UAM_CMP_IMM) && r2->aux == uam_cmp_site(0x104, 1),
          "5 < b: swapped so that the constant is b");
    const uam_insn *r3 = nth_op(blk, UAM_OP_CMPLOG, 3, NULL);
    CHECK(r3 && r3->a == b && uam_ref_is_imm(r3->b) && blk->imm[uam_ref_index(r3->b)] == 0xE5913C6Au
          && r3->flags == (UAM_CMP_EQ | UAM_CMP_IMM), "b ^ 0xE5910000 == 0x3C6A is b == 0xE5913C6A");
    const uam_insn *r4 = nth_op(blk, UAM_OP_CMPLOG, 4, NULL);
    CHECK(r4 && r4->a == a && uam_ref_is_imm(r4->b) && blk->imm[uam_ref_index(r4->b)] == 0x39
          && r4->flags == (UAM_CMP_ORDER | UAM_CMP_IMM), "a - 0x30 <= 9 is a against 0x39");
    CHECK(uam_cmp_site(0x100, 0) != uam_cmp_site(0x100, 1)
          && uam_cmp_site(0x100, 0) != uam_cmp_site(0x104, 0), "site ids differ");
    FILE *f = tmpfile();
    if (f) {
        uam_print_block(f, blk, NULL);
        rewind(f);
        char buf[8192];
        size_t nr = fread(buf, 1, sizeof(buf) - 1, f);
        buf[nr] = 0;
        CHECK(strstr(buf, "cmplog") != NULL, "the printer names cmplog");
        fclose(f);
    }
    uam_block_free(blk);
    uam_builder_free(&bd);
    uam_cmp_pass_destroy(cp);
}

static void test_cmp_state(void)
{
    uam_cmp_state *s = uam_cmp_state_create(12);
    CHECK(s && !uam_cmp_logging(s), "a new state does nothing");
    size_t n;
    uint64_t dropped;
    const uint32_t eq32 = 32 | UAM_CMP_EQ << 8;
    uam_cmp_note(s, 1, eq32, 5, 6);
    uam_cmp_log(s, &n, &dropped);
    CHECK(n == 0, "not logging: nothing logged");
    uam_cmp_set_logging(s, true);
    uam_cmp_note(s, 1, eq32, 5, 6);
    uam_cmp_note(s, 1, eq32, 5, 6);
    uam_cmp_note(s, 2, eq32, 5, 6);
    const uam_cmp_entry *e = uam_cmp_log(s, &n, &dropped);
    CHECK(n == 2 && dropped == 0 && e[0].site == 1 && e[1].site == 2 && e[0].a == 5 && e[0].b == 6
          && e[0].width == 32 && e[0].kind == UAM_CMP_EQ, "distinct (site, a, b) once, in order");
    for (uint64_t i = 0; i < 20; i++)
        uam_cmp_note(s, 3, eq32, i, 100);
    e = uam_cmp_log(s, &n, &dropped);
    CHECK(n == 2 + UAM_CMP_SITE_MAX && dropped == 20 - UAM_CMP_SITE_MAX,
          "at most UAM_CMP_SITE_MAX pairs a site (n %zu, dropped %llu)", n, (unsigned long long)dropped);
    uam_cmp_note(s, 4, eq32, 1, 2);
    uam_cmp_note(s, 5, eq32, 1, 2);
    uam_cmp_note(s, 6, eq32, 1, 2);
    e = uam_cmp_log(s, &n, &dropped);
    CHECK(n == 12 && dropped == 20 - UAM_CMP_SITE_MAX + 1, "the log's capacity holds");
    uam_cmp_reset(s);
    e = uam_cmp_log(s, &n, &dropped);
    CHECK(n == 0 && dropped == 0, "reset empties the log");
    uam_cmp_note(s, 1, eq32, 5, 6);
    uam_cmp_note(s, 3, eq32, 50, 100);
    e = uam_cmp_log(s, &n, &dropped);
    CHECK(n == 2 && e[0].site == 1 && e[1].a == 50, "after a reset, the same pairs log again");

    uam_cmp_set_logging(s, false);
    uam_cmp_note(s, 9, eq32, 1, 2);
    uam_cmp_log(s, &n, &dropped);
    CHECK(n == 2, "logging off again: nothing more logged");
    uam_cmp_state_destroy(s);
    CHECK(uam_cmp_state_create(1u << 25) == NULL, "an absurd capacity is refused");
}

/* The pairs (k, n) the loop's compare sees, k = 2..n (the first pass runs in the block that
 * set both registers, where the optimizer folds the compare away): does the log hold all
 * of them, as equality tests? */
static bool log_has_loop(const run_out *o, uint64_t n)
{
    for (uint64_t k = 2; k <= n; k++) {
        bool found = false;
        for (size_t i = 0; i < o->n_log && !found; i++)
            found = ((o->log[i].a == k && o->log[i].b == n) || (o->log[i].a == n && o->log[i].b == k))
                    && (o->log[i].kind & UAM_CMP_EQ);
        if (!found)
            return false;
    }
    return true;
}

static void test_cmp_on(const prog *p)
{
    const run_cfg base_cfg = { .mode = COV_BLOCKS };
    run_out base, o, first;
    run_prog(p, BK_INTERP, &base_cfg, &base);
    CHECK(base.why == UAM_STOP_HOOK, "%s: cmp baseline runs", p->name);
    for (int bk = 0; bk < 3; bk++) {
        /* attached with both uses off: nothing changes */
        run_cfg c = base_cfg;
        c.cmp = CMP_ON;
        run_prog(p, (backend)bk, &c, &o);
        CHECK(same_state(&o, &base) && !memcmp(o.map, base.map, MAP_SIZE) && o.n_log == 0,
              "%s/%s: compare pass, nothing attached to do: the same run", p->name, bk_name[bk]);
        /* logging: the same run, the same log on every backend */
        c.cmp = CMP_ON | CMP_LOG;
        run_prog(p, (backend)bk, &c, &o);
        CHECK(same_state(&o, &base) && !memcmp(o.map, base.map, MAP_SIZE),
              "%s/%s: logging changes nothing else", p->name, bk_name[bk]);
        if (bk == 0)
            first = o;
        else
            CHECK(o.n_log == first.n_log && !memcmp(o.log, first.log, o.n_log * sizeof(o.log[0])),
                  "%s/%s: the same log as the interpreter (%zu vs %zu entries)", p->name,
                  bk_name[bk], o.n_log, first.n_log);
    }
    CHECK(first.dropped == 0, "%s: nothing dropped", p->name);
    if (getenv("UAM_TEST_CMP_DUMP"))
        for (size_t i = 0; i < first.n_log; i++)
            fprintf(stderr, "%s: site %08x w%u kind %x a 0x%llx b 0x%llx\n", p->name,
                    first.log[i].site, first.log[i].width, first.log[i].kind,
                    (unsigned long long)first.log[i].a, (unsigned long long)first.log[i].b);
    /* every ISA whose loop compares two registers: the log holds each (x, n) */
    static const char *const two_reg[] = { "rv32", "mips32be", "mips32le", "armv7", "thumb2",
                                           "thumb2-be8", "ppc32", "spu", NULL };
    for (unsigned i = 0; two_reg[i]; i++)
        if (!strcmp(p->name, two_reg[i]))
            CHECK(log_has_loop(&first, 3), "%s: the log holds the loop's compares", p->name);

    /* off again: no pass, nothing attached */
    uam_machine *m = (p->big ? tm_new_order(p->isa, true) : tm_new(p->isa));
    CHECK(m, "machine");
    uam_cmp_state *s = uam_cmp_state_create(0);
    CHECK(uam_exec_set_cmp(uam_machine_exec(m, 0), s) == UAM_OK && uam_machine_exec(m, 0)->n_passes == 1,
          "%s: cmp on", p->name);
    uam_exec_cmp_attach(uam_machine_exec(m, 0), false);
    CHECK(uam_machine_cpu(m, 0)->cmp == NULL, "detached");
    uam_exec_cmp_attach(uam_machine_exec(m, 0), true);
    CHECK(uam_machine_cpu(m, 0)->cmp == s, "attached again");
    CHECK(uam_exec_set_cmp(uam_machine_exec(m, 0), NULL) == UAM_OK && uam_machine_exec(m, 0)->n_passes == 0
          && uam_machine_cpu(m, 0)->cmp == NULL,
          "%s: cmp off removes the pass", p->name);
    tm_free(m);
    uam_cmp_state_destroy(s);
}

/* Block coverage with options on every ISA and backend: maps agree; the touched list holds
 * each set bucket once, in first-hit order, and overflows cleanly; with splits, the map
 * does not depend on where ember cuts blocks; ranges select blocks. */
static void test_blocks_ex(const prog *p)
{
    run_cfg c = { .mode = COV_BLOCKS_EX, .touched_cap = MAP_SIZE, .skip_repeat = true,
                  .bo = { .mask = MAP_SIZE - 1, .splits = true, .contexts = true },
                  .hist = { .depth = 2, .rot = { 1, 3 } } };
    static run_out out[3], one, small;
    for (int bk = BK_INTERP; bk <= BK_JIT_NOCHAIN; bk++)
        run_prog(p, (backend)bk, &c, &out[bk]);
    for (int bk = BK_JIT; bk <= BK_JIT_NOCHAIN; bk++) {
        CHECK(!memcmp(out[bk].map, out[BK_INTERP].map, MAP_SIZE) && same_state(&out[bk], &out[BK_INTERP]),
              "%s: block coverage ex: %s agrees with the interpreter", p->name, bk_name[bk]);
        CHECK(out[bk].n_touched == out[BK_INTERP].n_touched
              && !memcmp(out[bk].touched, out[BK_INTERP].touched, 4 * out[bk].n_touched),
              "%s: %s records the same buckets in the same order", p->name, bk_name[bk]);
    }
    const run_out *o = &out[BK_INTERP];
    unsigned nz = map_nonzero(o->map);
    bool once = !o->overflow && o->n_touched == nz && nz > 0;
    for (uint32_t i = 0; once && i < o->n_touched; i++) {
        once &= o->map[o->touched[i]] != 0;
        for (uint32_t k = 0; once && k < i; k++)
            once &= o->touched[k] != o->touched[i];
    }
    CHECK(once, "%s: the touched list is the set buckets, once each (%u of %u)", p->name,
          o->n_touched, nz);
    /* A full list: the first entries, then overflow (inline JIT code included). */
    run_cfg full = c;
    full.touched_cap = 2;
    for (int bk = BK_INTERP; bk <= BK_JIT_NOCHAIN; bk++) {
        run_prog(p, (backend)bk, &full, &small);
        CHECK(small.n_touched == (nz < 2 ? nz : 2) && small.overflow == (nz > 2)
              && !memcmp(small.touched, o->touched, 4 * small.n_touched)
              && !memcmp(small.map, o->map, MAP_SIZE),
              "%s: %s: a full touched list overflows (n %u, overflow %d)", p->name, bk_name[bk],
              small.n_touched, small.overflow);
    }
    /* One instruction per block (two where a branch has a delay slot: they cannot be
     * apart): with splits, the same map. */
    run_cfg cut = c;
    cut.block_insns = strstr(p->name, "mips") ? 2 : 1;
    for (int bk = BK_INTERP; bk <= BK_JIT_NOCHAIN; bk++) {
        run_prog(p, (backend)bk, &cut, &one);
        CHECK(!memcmp(one.map, o->map, MAP_SIZE) && same_state(&one, o),
              "%s: %s: one instruction per block, the same map (%u vs %u buckets)", p->name,
              bk_name[bk], map_nonzero(one.map), nz);
    }
    /* Ranges: none matching, nothing counts; one holding the program, all of it. */
    uam_cov_range none = { 0x7f000000, 0x7f001000 }, all = { p->base & ~1ull, p->done + 64 };
    run_cfg r = c;
    r.bo.ranges = &none;
    r.bo.n_ranges = 1;
    run_prog(p, BK_JIT, &r, &one);
    CHECK(map_nonzero(one.map) == 0 && same_state(&one, o), "%s: a range elsewhere: no count", p->name);
    r.bo.ranges = &all;
    run_prog(p, BK_JIT, &r, &one);
    CHECK(!memcmp(one.map, o->map, MAP_SIZE), "%s: a range around the program: every count", p->name);
}

/* The contexts' semantics on a state alone (uam_cov_count_slow, cpu.h's uam_cov_irq_ctx). */
static void cov_at(uam_cov_state *s, uint64_t pc, uint32_t a, uint32_t b)
{
    if (s->pending)
        uam_cov_count_slow(s, pc, a, b);
    else
        uam_cov_count(s, pc, a, b);
}

static void test_contexts(void)
{
    static uint8_t map[MAP_SIZE], ref[MAP_SIZE];
    uam_cov_history h = { .depth = 2 };
    uam_cov_state s, r;
    uam_cov_state_init(&s, map, MAP_SIZE, &h);
    uam_cov_state_init(&r, ref, MAP_SIZE, &h);
    s.contexts = true;
    /* A, B, [interrupt before C: handler H1 H2, exception return], C: C counts with A,B's
     * history, H with none. The handler runs on the fast path (nothing pending). */
    cov_at(&s, 0x10, 1, 11);
    cov_at(&s, 0x20, 2, 22);
    uam_cov_irq_enter(&s, 0x30);
    CHECK(!s.pending && s.hist[0] == 0 && s.hist[1] == 0 && s.n_irq == 1,
          "irq enter: an empty history, nothing pending");
    cov_at(&s, 0x900, 9, 99);
    cov_at(&s, 0x910, 8, 88);
    uam_cov_eret(&s);
    CHECK(s.pending, "an exception return is pending for the next COV");
    cov_at(&s, 0x30, 3, 33);
    CHECK(!s.pending && s.n_irq == 0, "back at the resume pc: the context is gone");
    /* the same without the interrupt, plus the handler alone */
    uam_cov_count(&r, 0x10, 1, 11);
    uam_cov_count(&r, 0x20, 2, 22);
    uam_cov_count(&r, 0x30, 3, 33);
    uam_cov_reset_prev(&r);
    uam_cov_count(&r, 0x900, 9, 99);
    uam_cov_count(&r, 0x910, 8, 88);
    CHECK(!memcmp(map, ref, MAP_SIZE), "an interrupt neither adds to nor changes the "
          "interrupted code's buckets");

    /* Only an exception return restores: reaching the saved pc another way (the handler
     * switched tasks) leaves the context alone, and an exception return to another pc too. */
    memset(map, 0, sizeof(map));
    uam_cov_reset_prev(&s);
    cov_at(&s, 0x10, 1, 11);
    uam_cov_irq_enter(&s, 0x30);
    cov_at(&s, 0x900, 9, 99);
    uint32_t h0 = s.hist[0];
    cov_at(&s, 0x30, 3, 33);
    CHECK(s.n_irq == 1 && h0 == 99, "no exception return: the context stays saved");
    uam_cov_eret(&s);
    cov_at(&s, 0x50, 5, 55);
    CHECK(s.n_irq == 1 && !s.pending && s.hist[1] == 33, "a return elsewhere restores nothing");
    uam_cov_eret(&s);
    cov_at(&s, 0x30, 3, 33);
    CHECK(s.n_irq == 0 && s.hist[1] == 11, "a later exception return to the saved pc restores "
          "the suspended code's history");

    /* Interrupted again right after the return, before the code ran a block. */
    memset(map, 0, sizeof(map));
    memset(ref, 0, sizeof(ref));
    uam_cov_reset_prev(&s);
    uam_cov_reset_prev(&r);
    cov_at(&s, 0x10, 1, 11);
    cov_at(&s, 0x20, 2, 22);
    uam_cov_irq_enter(&s, 0x30);
    uam_cov_eret(&s);
    uam_cov_irq_enter(&s, 0x30);
    CHECK(s.n_irq == 1 && s.irq[0].hist[0] == 22, "re-interrupted: the code's own history is saved again");
    uam_cov_eret(&s);
    cov_at(&s, 0x30, 3, 33);
    uam_cov_count(&r, 0x10, 1, 11);
    uam_cov_count(&r, 0x20, 2, 22);
    uam_cov_count(&r, 0x30, 3, 33);
    CHECK(!memcmp(map, ref, MAP_SIZE) && s.n_irq == 0, "two interrupts at one pc change nothing");

    /* A resume skipped; a skip abandoned when the hart goes elsewhere. */
    memset(map, 0, sizeof(map));
    uam_cov_reset_prev(&s);
    uam_cov_skip_at(&s, 0x40);
    cov_at(&s, 0x40, 4, 44);
    CHECK(map_nonzero(map) == 0 && !s.pending, "the resumed block does not count");
    uam_cov_skip_at(&s, 0x50);
    cov_at(&s, 0x60, 6, 66);
    CHECK(map_nonzero(map) == 1 && !s.pending && s.skip_pc == UAM_COV_NO_PC,
          "a skip for another pc is dropped, and that block counts");
    /* A resume interrupted before it ran: the skip comes back with the context. */
    memset(map, 0, sizeof(map));
    uam_cov_skip_at(&s, 0x70);
    uam_cov_irq_enter(&s, 0x70);
    cov_at(&s, 0x900, 9, 99);
    uam_cov_eret(&s);
    cov_at(&s, 0x70, 7, 77);
    CHECK(map_nonzero(map) == 1 && !s.pending, "an interrupted resume still does not count");
    /* More contexts than room: the oldest go. */
    uam_cov_reset_prev(&s);
    for (unsigned i = 0; i < UAM_COV_IRQ_MAX + 3; i++)
        uam_cov_irq_enter(&s, 0x1000 + i);
    CHECK(s.n_irq == UAM_COV_IRQ_MAX && s.irq[0].resume_pc == 0x1003, "the oldest contexts dropped");
    uam_cov_eret(&s);
    uam_cov_reset_prev(&s);
    CHECK(!s.n_irq && !s.pending && !s.eret && s.skip_pc == UAM_COV_NO_PC,
          "reset_prev clears the contexts");
}

int main(void)
{
    test_ir_rules();
    test_ir_semantics();
    test_cmplog_ir();
    test_cmp_state();

    const prog progs3[] = { rv_prog(3), mips_prog(3, true), mips_prog(3, false),
                            arm_prog(3, false, false), arm_prog(3, true, false),
                            arm_prog(3, true, true), ppc_prog(3), ppc64_prog(3), spu_prog(3), avr_prog(3), avr32_prog(3),
                            pic_prog(3), mcs51_prog(3), mips16_prog(3), umips_prog(3),
                            m6502_prog(3), z80_prog(3), xtensa_prog(3) };
    const prog progs300[] = { rv_prog(300), mips_prog(300, true), mips_prog(300, false),
                              arm_prog(300, false, false), arm_prog(300, true, false),
                              arm_prog(300, true, true), ppc_prog(300), ppc64_prog(300), spu_prog(300), avr_prog(300), avr32_prog(300),
                              pic_prog(300), mcs51_prog(300), mips16_prog(300), umips_prog(300),
                              m6502_prog(300), z80_prog(300), xtensa_prog(300) };
    for (size_t i = 0; i < UAM_ARRAY_LEN(progs3); i++) {
        test_coverage_on(&progs3[i], &progs300[i]);
        test_site_errors(&progs3[i]);
        test_skip_repeat(&progs3[i]);
        test_passes(&progs3[i]);
        test_exc_hook(&progs3[i]);
        test_cmp_on(&progs3[i]);
        test_blocks_ex(&progs300[i]);
    }
    test_contexts();

    printf("test_cov: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
