/*
 * test_fuzz.c - The fuzz harness (uam/fuzz.h) and the replay frontend.
 *
 * A small target with planted bugs, hand-assembled for RV32, MIPS32 BE and LE, ARMv7
 * (little-endian and BE8) and 32-bit PowerPC:
 * after a short boot loop it reaches BEGIN, reads the input from guest memory (the
 * "mem:" route) and dispatches on its first byte:
 *   'B' a load from an unmapped address (bus fault)   'H' a tight loop (timeout)
 *   'O' a jump to a crash pc (oracle)                 'I' an illegal instruction
 *   'W' WFI/WAIT with no interrupt source (hang)      else: count, then END
 * END jumps back to BEGIN (begin-only mode ends the iteration there; paired mode
 * ends it at END). Every scenario runs on the interpreter, the JIT and the JIT
 * without chaining, and must give the same verdicts, details and maps.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/boards.h"
#include "uam/dev/ahci.h"
#include "uam/frames.h"
#include "uam/fuzz.h"
#include "uam/fuzz_campaign.h"
#include "uam/guard.h"
#include "uam/isa/arm.h"
#include "uam/isa/avr.h"
#include "uam/isa/mips32.h"
#include "uam/isa/ppc.h"
#include "uam/isa/riscv.h"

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

/* ---- the target ---------------------------------------------------------- */

typedef struct target {
    const char    *name;
    const uam_isa *isa;
    bool           big;             /* the hart big-endian (its ISA's order chosen or switchable) */
    bool           be;
    uint64_t       base, phys;      /* first instruction: virtual, physical */
    uint32_t       w[64];
    unsigned       n;
    uint64_t       begin, end, fault_pc, oracle, illegal;
    const char    *route;           /* mem:BUF,len=BUF-4,max=64 */
    uint32_t       s0;              /* register offset of the iteration counter */
} target;

/* RV32 */
static uint32_t rv_i(unsigned f3, unsigned op, unsigned rd, unsigned rs1, int32_t imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}
static uint32_t rv_b(unsigned f3, unsigned rs1, unsigned rs2, int32_t off)
{
    uint32_t o = (uint32_t)off;
    return ((o >> 12) & 1) << 31 | ((o >> 5) & 0x3F) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12
         | ((o >> 1) & 0xF) << 8 | ((o >> 11) & 1) << 7 | 0x63;
}
static uint32_t rv_jal(unsigned rd, int32_t off)
{
    uint32_t o = (uint32_t)off;
    return ((o >> 20) & 1) << 31 | ((o >> 1) & 0x3FF) << 21 | ((o >> 11) & 1) << 20
         | ((o >> 12) & 0xFF) << 12 | rd << 7 | 0x6F;
}
#define RV_ADDI(rd, rs, imm) rv_i(0, 0x13, rd, rs, imm)
#define RV_LW(rd, off, rs)   rv_i(2, 0x03, rd, rs, off)
#define RV_LBU(rd, off, rs)  rv_i(4, 0x03, rd, rs, off)
#define RV_LUI(rd, imm20)    ((uint32_t)(imm20) << 12 | (rd) << 7 | 0x37)

static target rv_target(void)
{
    enum { T0 = 5, T1 = 6, S0 = 8, S1 = 9, T3 = 28, T4 = 29, T5 = 30, T6 = 31 };
    target t = { .name = "rv32", .isa = &uam_isa_rv32, .be = false, .base = 0x1000, .phys = 0x1000,
                 .route = "mem:0x8000,len=0x7ffc,max=64", .s0 = S0 * 4 };
    uint32_t *w = t.w;
    unsigned i = 0;
    w[i++] = RV_ADDI(S0, 0, 0);
    w[i++] = RV_ADDI(S1, 0, 5);
    w[i++] = RV_ADDI(S1, S1, -1);                 /* boot loop */
    w[i++] = rv_b(1, S1, 0, -4);                  /* bne s1, x0 */
    unsigned b = i;
    t.begin = t.base + 4 * b;
    /* Branch targets, fixed below. */
    enum { L_CRASH = 15, L_HANG = 18, L_ORACLE = 19, L_ILL = 20, L_WAIT = 21 };
    w[i++] = RV_LUI(T3, 0x8);                     /* b+0  t3 = 0x8000 */
    w[i++] = RV_LW(T4, -4, T3);                   /* b+1  len */
    w[i++] = RV_LBU(T5, 0, T3);                   /* b+2  c */
    static const char keys[5] = { 'B', 'H', 'O', 'I', 'W' };
    static const unsigned dest[5] = { L_CRASH, L_HANG, L_ORACLE, L_ILL, L_WAIT };
    for (unsigned k = 0; k < 5; k++) {            /* b+3 .. b+12 */
        w[i++] = RV_ADDI(T6, 0, keys[k]);
        w[i] = rv_b(0, T5, T6, (int32_t)(4 * ((int)(b + dest[k]) - (int)i)));
        i++;
    }
    w[i++] = RV_ADDI(S0, S0, 1);                  /* b+13 */
    t.end = t.base + 4 * i;
    w[i] = rv_jal(0, (int32_t)(4 * ((int)b - (int)i)));  /* b+14 END: back to BEGIN */
    i++;
    w[i++] = RV_LUI(T0, 0x40000);                 /* b+15 CRASH */
    t.fault_pc = t.base + 4 * i;
    w[i++] = RV_LW(T1, 0, T0);                    /* b+16 bus fault */
    w[i++] = rv_jal(0, 0);                        /* b+17 */
    w[i++] = rv_jal(0, 0);                        /* b+18 HANG: spin */
    t.oracle = t.base + 4 * i;
    w[i++] = rv_jal(0, 0);                        /* b+19 ORACLE */
    t.illegal = t.base + 4 * i;
    w[i++] = 0;                                   /* b+20 ILL */
    w[i++] = 0x10500073u;                         /* b+21 WAIT: wfi */
    w[i++] = rv_jal(0, -4);
    t.n = i;
    return t;
}

/* MIPS32 */
static uint32_t mi(unsigned op, unsigned rs, unsigned rt, uint32_t imm)
{
    return op << 26 | rs << 21 | rt << 16 | (imm & 0xFFFF);
}
#define BR(i, to) ((uint32_t)((int)(to) - (int)(i) - 1))   /* branch offset in words */

static target mips_target(bool be)
{
    enum { T0 = 8, T1 = 9, T3 = 11, T4 = 12, T5 = 13, T6 = 14, S0 = 16, S1 = 17 };
    target t = { .name = be ? "mips32be" : "mips32le", .isa = &uam_isa_mips32, .big = be,
                 .be = be, .base = 0x80001000u, .phys = 0x1000,
                 .route = "mem:0x80008000,len=0x80007ffc,max=64", .s0 = S0 * 4 };
    uint32_t *w = t.w;
    unsigned i = 0;
    w[i++] = mi(0x09, 0, S0, 0);                  /* addiu s0, zero, 0 */
    w[i++] = mi(0x09, 0, S1, 5);
    w[i++] = mi(0x09, S1, S1, 0xFFFF);            /* boot loop: addiu s1, s1, -1 */
    w[i] = mi(0x05, S1, 0, BR(i, 2)); i++;        /* bne s1, zero */
    w[i++] = 0;
    unsigned b = i;
    t.begin = t.base + 4 * b;
    enum { L_CRASH = 22, L_HANG = 26, L_ORACLE = 28, L_ILL = 30, L_WAIT = 31 };
    w[i++] = mi(0x0F, 0, T3, 0x8000);             /* b+0 lui t3, 0x8000 */
    w[i++] = mi(0x0D, T3, T3, 0x8000);            /* b+1 ori: t3 = 0x80008000 */
    w[i++] = mi(0x23, T3, T4, 0xFFFC);            /* b+2 lw t4, -4(t3) */
    w[i++] = mi(0x24, T3, T5, 0);                 /* b+3 lbu t5, 0(t3) */
    static const char keys[5] = { 'B', 'H', 'O', 'I', 'W' };
    static const unsigned dest[5] = { L_CRASH, L_HANG, L_ORACLE, L_ILL, L_WAIT };
    for (unsigned k = 0; k < 5; k++) {            /* b+4 .. b+18 */
        w[i++] = mi(0x09, 0, T6, (uint32_t)keys[k]);
        w[i] = mi(0x04, T5, T6, BR(i, b + dest[k])); i++;
        w[i++] = 0;
    }
    w[i++] = mi(0x09, S0, S0, 1);                 /* b+19 */
    t.end = t.base + 4 * i;
    w[i] = mi(0x04, 0, 0, BR(i, b)); i++;         /* b+20 END: b BEGIN */
    w[i++] = 0;                                   /* b+21 */
    w[i++] = mi(0x0F, 0, T0, 0x8040);             /* b+22 CRASH: t0 = 0x80400000 */
    t.fault_pc = t.base + 4 * i;
    w[i++] = mi(0x23, T0, T1, 0);                 /* b+23 bus fault */
    w[i++] = 0x1000FFFFu; w[i++] = 0;             /* b+24 */
    w[i++] = 0x1000FFFFu; w[i++] = 0;             /* b+26 HANG */
    t.oracle = t.base + 4 * i;
    w[i++] = 0x1000FFFFu; w[i++] = 0;             /* b+28 ORACLE */
    t.illegal = t.base + 4 * i;
    w[i++] = 0x70000010u;                         /* b+30 ILL */
    w[i++] = 0x42000020u;                         /* b+31 WAIT */
    w[i++] = 0x1000FFFEu; w[i++] = 0;
    t.n = i;
    return t;
}

/* ARMv7 (ARM state) */
#define ARM_B(op, i, to) ((uint32_t)(op) | ((uint32_t)((int)(to) - (int)(i) - 2) & 0xFFFFFFu))

/* be8: the big-endian (BE8) hart: little-endian code, so .be stays false, but the
 * route's length word and the loads that read it are big-endian. */
static target arm_target(bool be8)
{
    target t = { .name = be8 ? "armv7-be8" : "armv7", .isa = &uam_isa_arm, .big = be8,
                 .be = false, .base = 0x1000, .phys = 0x1000,
                 .route = "mem:0x8000,len=0x7ffc,max=64", .s0 = 4 * 4 };
    uint32_t *w = t.w;
    unsigned i = 0;
    w[i++] = 0xE3A04000u;                         /* mov r4, #0 (iterations) */
    w[i++] = 0xE3A05005u;                         /* mov r5, #5 */
    w[i++] = 0xE2555001u;                         /* boot loop: subs r5, r5, #1 */
    w[i] = ARM_B(0x1A000000u, i, 2); i++;         /* bne */
    unsigned b = i;
    t.begin = t.base + 4 * b;
    enum { L_CRASH = 15, L_HANG = 18, L_ORACLE = 19, L_ILL = 20, L_WAIT = 21 };
    w[i++] = 0xE3A03902u;                         /* b+0  mov r3, #0x8000 */
    w[i++] = 0xE5136004u;                         /* b+1  ldr r6, [r3, #-4] (len) */
    w[i++] = 0xE5D37000u;                         /* b+2  ldrb r7, [r3] */
    static const char keys[5] = { 'B', 'H', 'O', 'I', 'W' };
    static const unsigned dest[5] = { L_CRASH, L_HANG, L_ORACLE, L_ILL, L_WAIT };
    for (unsigned k = 0; k < 5; k++) {            /* b+3 .. b+12 */
        w[i++] = 0xE3570000u | (uint32_t)keys[k];  /* cmp r7, #key */
        w[i] = ARM_B(0x0A000000u, i, b + dest[k]); i++;   /* beq */
    }
    w[i++] = 0xE2844001u;                         /* b+13 add r4, r4, #1 */
    t.end = t.base + 4 * i;
    w[i] = ARM_B(0xEA000000u, i, b); i++;         /* b+14 END: b BEGIN */
    w[i++] = 0xE3A00101u;                         /* b+15 CRASH: mov r0, #0x40000000 */
    t.fault_pc = t.base + 4 * i;
    w[i++] = 0xE5901000u;                         /* b+16 ldr r1, [r0]: bus fault */
    w[i++] = 0xEAFFFFFEu;                         /* b+17 b . */
    w[i++] = 0xEAFFFFFEu;                         /* b+18 HANG */
    t.oracle = t.base + 4 * i;
    w[i++] = 0xEAFFFFFEu;                         /* b+19 ORACLE */
    t.illegal = t.base + 4 * i;
    w[i++] = 0xE7F000F0u;                         /* b+20 ILL: udf #0 */
    w[i++] = 0xE320F003u;                         /* b+21 WAIT: wfi */
    w[i] = ARM_B(0xEA000000u, i, i - 1); i++;
    t.n = i;
    return t;
}

/* 32-bit PowerPC (big-endian, real addressing after reset) */
#define PPC_D(op, rt, ra, imm) ((uint32_t)(op) << 26 | (uint32_t)(rt) << 21 | (uint32_t)(ra) << 16 \
                                | ((uint32_t)(imm) & 0xFFFF))
#define PPC_BC(bo, bi, i, to) (0x40000000u | (bo) << 21 | (bi) << 16 \
                               | ((uint32_t)(4 * ((int)(to) - (int)(i))) & 0xFFFC))
#define PPC_B(i, to) (0x48000000u | ((uint32_t)(4 * ((int)(to) - (int)(i))) & 0x03FFFFFCu))

static target ppc_target(void)
{
    enum { R3 = 3, R6 = 6, R7 = 7, R9 = 9, R10 = 10, R11 = 11, R14 = 14, R15 = 15 };
    target t = { .name = "ppc32", .isa = &uam_isa_ppc32, .be = true, .base = 0x1000, .phys = 0x1000,
                 .route = "mem:0x8000,len=0x7ffc,max=64", .s0 = R14 * 4 };
    uint32_t *w = t.w;
    unsigned i = 0;
    w[i++] = PPC_D(14, R14, 0, 0);                /* li r14,0 (iterations) */
    w[i++] = PPC_D(14, R15, 0, 5);                /* li r15,5 */
    w[i++] = PPC_D(13, R15, R15, -1);             /* boot loop: addic. r15,r15,-1 */
    w[i] = PPC_BC(4, 2, i, 2); i++;               /* bne */
    unsigned b = i;
    t.begin = t.base + 4 * b;
    w[i++] = PPC_D(14, R3, 0, 0x4000);            /* li r3,0x4000 */
    w[i++] = PPC_D(14, R3, R3, 0x4000);           /* addi r3,r3,0x4000: 0x8000 */
    w[i++] = PPC_D(32, R6, R3, -4);               /* lwz r6,-4(r3) (len) */
    w[i++] = PPC_D(34, R7, R3, 0);                /* lbz r7,0(r3) */
    static const char keys[5] = { 'B', 'H', 'O', 'I', 'W' };
    unsigned br[5];
    for (unsigned k = 0; k < 5; k++) {
        w[i++] = PPC_D(11, 0, R7, keys[k]);       /* cmpwi r7,key */
        br[k] = i++;                              /* beq (patched below) */
    }
    w[i++] = PPC_D(14, R14, R14, 1);              /* addi r14,r14,1 */
    t.end = t.base + 4 * i;
    w[i] = PPC_B(i, b); i++;                      /* END: b BEGIN */
    unsigned crash = i;
    w[i++] = PPC_D(15, R9, 0, 0x4000);            /* CRASH: lis r9,0x4000 */
    t.fault_pc = t.base + 4 * i;
    w[i++] = PPC_D(32, R10, R9, 0);               /* lwz r10,0(r9): bus error */
    w[i] = PPC_B(i, i); i++;
    unsigned hang = i;
    w[i] = PPC_B(i, i); i++;                      /* HANG: b . */
    unsigned oracle = i;
    t.oracle = t.base + 4 * i;
    w[i] = PPC_B(i, i); i++;                      /* ORACLE */
    unsigned ill = i;
    t.illegal = t.base + 4 * i;
    w[i++] = 0;                                   /* ILL */
    unsigned wait = i;
    w[i++] = PPC_D(15, R11, 0, 4);                /* WAIT: lis r11,4 (MSR[POW]) */
    w[i++] = 0x7C000124u | R11 << 21;             /* mtmsr r11: sleep */
    w[i] = PPC_B(i, i - 1); i++;
    const unsigned dest[5] = { crash, hang, oracle, ill, wait };
    for (unsigned k = 0; k < 5; k++)
        w[br[k]] = PPC_BC(12, 2, br[k], dest[k]);
    t.n = i;
    return t;
}

/* The same words on 64-bit PowerPC, whose registers are eight bytes. */
static target ppc64_target(void)
{
    target t = ppc_target();
    t.name = "ppc64";
    t.isa = &uam_isa_ppc64;
    t.s0 *= 2;
    return t;
}

typedef enum { BK_INTERP, BK_JIT, BK_JIT_NOCHAIN } backend;
static const char *const bk_name[] = { "interp", "jit", "jit-nochain" };

/* The target's program in RAM, before sealing. */
static uam_machine *machine_open_for(const target *t)
{
    uam_machine *m = (t->big ? tm_new_order(t->isa, true) : tm_new(t->isa));
    CHECK(m, "machine init");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 20) == UAM_OK, "map ram");
    for (unsigned i = 0; i < t->n; i++) {
        uint8_t b[4];
        for (int k = 0; k < 4; k++)
            b[k] = (uint8_t)(t->be ? t->w[i] >> (24 - 8 * k) : t->w[i] >> (8 * k));
        uam_bus_load_bytes(uam_machine_bus(m), t->phys + 4 * i, b, 4);
    }
    return m;
}

/* m sealed, reset at the target's base, on backend bk. */
static uam_machine *machine_ready(uam_machine *m, const target *t, backend bk)
{
    tm_seal_at(m, t->base);
    if (bk != BK_INTERP)
        CHECK(uam_machine_set_jit(m, true), "jit");
    uam_machine_set_chain(m, bk == BK_JIT);
    return m;
}

static uam_machine *machine_for(const target *t, backend bk)
{
    return machine_ready(machine_open_for(t), t, bk);
}

static uam_fuzz *harness_for(uam_machine *m, const target *t, const uint64_t *ends, size_t n_ends,
                             unsigned exc)
{
    uam_fuzz_config cfg = { .begin_pc = t->begin, .end_pcs = ends, .n_end_pcs = n_ends,
                            .iter_insns = 20000, .boot_insns = 100000, .crash_exc = exc,
                            .crash_pcs = &t->oracle, .n_crash_pcs = 1, .map_size = MAP_SIZE };
    char err[256];
    uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
    CHECK(f != NULL, "create: %s", err);
    if (!f)
        return NULL;
    CHECK(uam_fuzz_set_block_coverage(f) == UAM_OK, "coverage");
    CHECK(uam_fuzz_select_route(f, t->route, err, sizeof(err)) == UAM_OK, "route: %s", err);
    return f;
}

static unsigned nonzero(const uint8_t *map)
{
    unsigned n = 0;
    for (unsigned i = 0; i < MAP_SIZE; i++)
        n += map[i] != 0;
    return n;
}

/* ---- verdicts, determinism, backends ------------------------------------ */

#define N_INPUTS 8
static const char *const inputs[N_INPUTS] = { "AA", "B", "H", "O", "I", "W", "AA", "" };

typedef struct outcome {
    uam_fuzz_result r[N_INPUTS];
    uint8_t         map[N_INPUTS][MAP_SIZE];
    uint8_t         init[MAP_SIZE];
} outcome;

static void run_inputs(const target *t, backend bk, outcome *o)
{
    uam_machine *m = machine_for(t, bk);
    uam_fuzz *f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT | UAM_FUZZ_EXC_TRAP);
    uam_fuzz_result br;
    CHECK(uam_fuzz_boot(f, &br) == UAM_OK, "%s/%s: boot", t->name, bk_name[bk]);
    EQ64(br.pc, t->begin, "boot stops at begin");
    size_t sz;
    memcpy(o->init, uam_fuzz_map(f, &sz), MAP_SIZE);
    EQ64(sz, MAP_SIZE, "map size");
    CHECK(nonzero(o->init) > 0, "%s/%s: the INIT map holds the boot's coverage", t->name, bk_name[bk]);
    uint32_t s0_boot = (uint32_t)uam_cpu_reg_read(uam_machine_cpu(m, 0), t->s0, 32);

    for (int i = 0; i < N_INPUTS; i++) {
        CHECK(uam_fuzz_run_one(f, (const uint8_t *)inputs[i], strlen(inputs[i]), &o->r[i]) == UAM_OK,
              "run '%s'", inputs[i]);
        memcpy(o->map[i], uam_fuzz_map(f, NULL), MAP_SIZE);
        if (o->r[i].verdict == UAM_FUZZ_OK)
            EQ64(uam_cpu_reg_read(uam_machine_cpu(m, 0), t->s0, 32), s0_boot + 1,
                 "every iteration starts from the snapshot");
    }
    const uam_fuzz_stats *st = uam_fuzz_get_stats(f);
    EQ64(st->iterations, N_INPUTS, "iterations counted");
    uam_fuzz_destroy(f);
    CHECK(!uam_machine_exec(m, 0)->exc_hooks.live && uam_machine_cpu(m, 0)->cov == NULL,
          "destroy detaches the harness");
    tm_free(m);
}

static void test_verdicts(const target *t)
{
    static outcome o[3];
    for (int bk = 0; bk < 3; bk++) {
        run_inputs(t, (backend)bk, &o[bk]);
        const uam_fuzz_result *r = o[bk].r;
        EQ64(r[0].verdict, UAM_FUZZ_OK, "'AA' is fine");
        EQ64(r[0].pc, t->begin, "begin-only: ends back at begin");
        EQ64(r[1].verdict, UAM_FUZZ_CRASH_FAULT, "'B' faults");
        EQ64(r[1].detail, t->fault_pc, "at the load");
        CHECK(r[1].exc_valid && r[1].exc.kind == UAM_EXC_LOAD_FAULT, "a load bus fault");
        EQ64(r[2].verdict, UAM_FUZZ_TIMEOUT, "'H' times out");
        EQ64(r[3].verdict, UAM_FUZZ_CRASH_ORACLE, "'O' reaches the crash pc");
        EQ64(r[3].detail, t->oracle, "the crash pc");
        EQ64(r[4].verdict, UAM_FUZZ_CRASH_FAULT, "'I' is an illegal instruction");
        EQ64(r[4].detail, t->illegal, "at the illegal instruction");
        CHECK(r[4].exc_valid && r[4].exc.kind == UAM_EXC_TRAP, "reported as a trap");
        EQ64(r[5].verdict, UAM_FUZZ_HANG, "'W' hangs");
        EQ64(r[5].detail, UAM_STOP_DEADLOCK, "deadlock");
        EQ64(r[6].verdict, UAM_FUZZ_OK, "a crash does not end the campaign");
        CHECK(!memcmp(o[bk].map[0], o[bk].map[6], MAP_SIZE) && r[0].insns == r[6].insns,
              "%s/%s: the same input gives the same map and result", t->name, bk_name[bk]);
        EQ64(r[7].verdict, UAM_FUZZ_OK, "an empty input");
        CHECK(memcmp(o[bk].map[0], o[bk].map[1], MAP_SIZE), "different paths, different maps");
        if (bk) {
            bool same = !memcmp(o[bk].init, o[0].init, MAP_SIZE);
            for (int i = 0; i < N_INPUTS; i++)
                same = same && !memcmp(o[bk].map[i], o[0].map[i], MAP_SIZE)
                    && o[bk].r[i].verdict == o[0].r[i].verdict && o[bk].r[i].detail == o[0].r[i].detail
                    && o[bk].r[i].insns == o[0].r[i].insns && o[bk].r[i].pc == o[0].r[i].pc;
            CHECK(same, "%s/%s: identical to the interpreter", t->name, bk_name[bk]);
        }
    }
}

/* uam_fuzz_map_hits: the set buckets, ascending, exactly the non-zero ones; NULL when
 * there are more than asked for. Asking for them lets the next iteration clear only those
 * buckets: maps must stay exactly what a whole-map clear gives, whatever the order of
 * inputs and whether or not the list was taken (or refused) in between. */
static void test_hits(const target *t)
{
    static outcome ref;
    run_inputs(t, BK_INTERP, &ref);
    uam_machine *m = machine_for(t, BK_INTERP);
    uam_fuzz *f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT | UAM_FUZZ_EXC_TRAP);
    uam_fuzz_result r;
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "%s: hits: boot", t->name);
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < N_INPUTS; i++) {
            const uint8_t *map;
            size_t n = 0;
            if (round == 1 && (i & 1)) {
                /* too few allowed: refused, and the next clear is a whole-map one */
                CHECK(uam_fuzz_map_hits(f, 1, &n) == NULL || nonzero(uam_fuzz_map(f, NULL)) <= 1,
                      "%s: hits: a list longer than max is refused", t->name);
            } else if (round != 2 || (i & 1)) {
                const uint32_t *h = uam_fuzz_map_hits(f, MAP_SIZE, &n);
                map = uam_fuzz_map(f, NULL);
                bool ok = h && n == nonzero(map);
                for (size_t k = 0; ok && k < n; k++)
                    ok = map[h[k]] && (k == 0 || h[k] > h[k - 1]);
                CHECK(ok, "%s: hits: round %d before '%s': the set buckets, ascending", t->name,
                      round, inputs[i]);
            }
            CHECK(uam_fuzz_run_one(f, (const uint8_t *)inputs[i], strlen(inputs[i]), &r) == UAM_OK,
                  "run");
            map = uam_fuzz_map(f, NULL);
            CHECK(!memcmp(map, ref.map[i], MAP_SIZE), "%s: hits: round %d: '%s' gives the map a "
                  "whole-map clear gives", t->name, round, inputs[i]);
        }
    }
    uam_fuzz_destroy(f);
    tm_free(m);
}

/* Compare logging (uam_fuzz_set_cmp): only armed iterations log, each its own compares; the
 * maps and verdicts stay those of runs without it; the logs agree across backends. */
static void test_cmp(const target *t)
{
    static outcome ref;
    run_inputs(t, BK_INTERP, &ref);
    uam_cmp_entry first[N_INPUTS][64];
    size_t first_n[N_INPUTS] = { 0 };
    for (int bk = BK_INTERP; bk <= BK_JIT_NOCHAIN; bk++) {
        uam_machine *m = machine_for(t, (backend)bk);
        uam_fuzz *f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT | UAM_FUZZ_EXC_TRAP);
        const uint32_t passes0 = uam_machine_exec(m, 0)->n_passes;
        CHECK(uam_fuzz_set_cmp(f, 0x80) == UAM_ERR_INVALID, "%s: cmp: unknown mode refused", t->name);
        CHECK(!uam_fuzz_cmp_arm(f), "%s: cmp: arming without logging fails", t->name);
        CHECK(uam_fuzz_set_cmp(f, UAM_FUZZ_CMP_LOG) == UAM_OK && uam_fuzz_cmp_modes(f) == UAM_FUZZ_CMP_LOG
              && uam_machine_exec(m, 0)->n_passes == passes0 + 1 && uam_machine_cpu(m, 0)->cmp == NULL,
              "%s: cmp: the pass on, the state detached", t->name);
        uam_fuzz_result r;
        CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "%s: cmp: boot", t->name);
        for (int i = 0; i < N_INPUTS; i++) {
            const size_t len = strlen(inputs[i]);
            size_t n;
            uint64_t dropped;
            CHECK(uam_fuzz_run_one(f, (const uint8_t *)inputs[i], len, &r) == UAM_OK, "run");
            CHECK(uam_fuzz_cmp_log(f, &n, &dropped) == NULL && n == 0,
                  "%s: cmp: an unarmed iteration has no log", t->name);
            CHECK(!memcmp(uam_fuzz_map(f, NULL), ref.map[i], MAP_SIZE) && r.verdict == ref.r[i].verdict,
                  "%s/%d: cmp: '%s' runs as without it", t->name, bk, inputs[i]);
            CHECK(uam_fuzz_cmp_arm(f), "arm");
            CHECK(uam_fuzz_run_one(f, (const uint8_t *)inputs[i], len, &r) == UAM_OK, "run");
            const uam_cmp_entry *e = uam_fuzz_cmp_log(f, &n, &dropped);
            CHECK(e && dropped == 0 && n <= 64, "%s: cmp: an armed iteration has its log", t->name);
            CHECK(!memcmp(uam_fuzz_map(f, NULL), ref.map[i], MAP_SIZE) && r.verdict == ref.r[i].verdict
                  && uam_machine_cpu(m, 0)->cmp == NULL,
                  "%s/%d: cmp: '%s' logged: the same run, detached after", t->name, bk, inputs[i]);
            if (e && n <= 64) {
                if (bk == BK_INTERP) {
                    memcpy(first[i], e, n * sizeof(*e));
                    first_n[i] = n;
                } else {
                    CHECK(n == first_n[i] && !memcmp(first[i], e, n * sizeof(*e)),
                          "%s/%d: cmp: '%s': the interpreter's log", t->name, bk, inputs[i]);
                }
            }
            if (len && bk == BK_INTERP) {
                bool seen = false;
                for (size_t k = 0; e && k < n; k++)
                    seen |= e[k].a == (uint8_t)inputs[i][0] || e[k].b == (uint8_t)inputs[i][0];
                CHECK(seen, "%s: cmp: '%s': its first byte is in a compare", t->name, inputs[i]);
            }
            CHECK(uam_fuzz_run_one(f, (const uint8_t *)inputs[i], len, &r) == UAM_OK, "run");
            CHECK(uam_fuzz_cmp_log(f, &n, NULL) == NULL, "%s: cmp: armed for one iteration only",
                  t->name);
        }
        CHECK(uam_fuzz_set_cmp(f, 0) == UAM_OK && uam_machine_exec(m, 0)->n_passes == passes0,
              "%s: cmp: off removes the pass", t->name);
        uam_fuzz_destroy(f);
        tm_free(m);
    }
}

static void test_modes(const target *t)
{
    /* Paired: the iteration ends at END, before the jump back. */
    uam_machine *m = machine_for(t, BK_INTERP);
    uam_fuzz *f = harness_for(m, t, &t->end, 1, UAM_FUZZ_EXC_DEFAULT);
    uam_fuzz_result r, bo;
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "boot");
    uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r);
    EQ64(r.verdict, UAM_FUZZ_OK, "paired: ok");
    EQ64(r.pc, t->end, "paired: ends at end");
    /* Without the trap class, an illegal instruction is delivered to the guest. */
    uam_fuzz_run_one(f, (const uint8_t *)"I", 1, &r);
    CHECK(!(r.verdict == UAM_FUZZ_CRASH_FAULT && r.exc.kind == UAM_EXC_TRAP),
          "%s: trap class off: not a trap crash (%s)", t->name, uam_fuzz_verdict_str(r.verdict));
    uam_fuzz_destroy(f);
    tm_free(m);

    /* Several end pcs: whichever is reached first ends the iteration. With the bus
     * fault's pc as a second end, 'B' ends cleanly there instead of crashing. */
    const uint64_t ends[3] = { t->end, t->fault_pc, t->end /* a duplicate: one hook */ };
    m = machine_for(t, BK_INTERP);
    f = harness_for(m, t, ends, 3, UAM_FUZZ_EXC_DEFAULT);
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "boot");
    uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r);
    CHECK(r.verdict == UAM_FUZZ_OK && r.pc == t->end, "%s: two ends: 'AA' ends at END", t->name);
    uam_fuzz_run_one(f, (const uint8_t *)"B", 1, &r);
    CHECK(r.verdict == UAM_FUZZ_OK && r.pc == t->fault_pc, "%s: two ends: 'B' ends at the second (%s)",
          t->name, uam_fuzz_verdict_str(r.verdict));
    uam_fuzz_destroy(f);
    tm_free(m);

    m = machine_for(t, BK_INTERP);
    f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT);
    uam_fuzz_boot(f, &bo);
    uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &bo);
    CHECK(bo.insns > 0 && bo.verdict == UAM_FUZZ_OK, "begin-only: ok");
    uam_fuzz_destroy(f);
    tm_free(m);

    /* Boot that never reaches begin. */
    m = machine_for(t, BK_INTERP);
    uam_fuzz_config cfg = { .begin_pc = 0x12340, .boot_insns = 1000 };
    f = uam_fuzz_create(m, &cfg, NULL, 0);
    fprintf(stderr, "(expected boot error follows)\n");
    CHECK(uam_fuzz_boot(f, &r) != UAM_OK && r.stop == UAM_STOP_INSN_LIMIT, "boot failure reported");
    uam_fuzz_destroy(f);
    tm_free(m);
}

/* ---- routes ------------------------------------------------------------- */

typedef struct route_log {
    unsigned calls;
    size_t   len;
    bool     reset, abort;
    uam_status status;   /* returned after logging the call */
    uam_fuzz *f;
} route_log;

static uam_status log_route(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    route_log *l = ctx;
    l->calls++;
    l->len = len;
    if (l->reset)
        uam_run_request_reset(uam_machine_run_state(m), UAM_RESET_SYSTEM);
    if (l->abort)
        uam_fuzz_abort(l->f);
    (void)data;
    return l->status;
}

static void test_routes(const target *t)
{
    uam_machine *m = machine_for(t, BK_INTERP);
    route_log mine = { 0 }, board = { 0 };
    CHECK(uam_machine_add_input(m, "board0", log_route, &board) == UAM_OK, "machine input");
    CHECK(uam_machine_add_input(m, "board0", log_route, &board) == UAM_ERR_INVALID, "unique names");
    uam_fuzz *f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT);
    CHECK(uam_fuzz_add_route(f, "mine", log_route, &mine) == UAM_OK, "route");
    char err[256];
    CHECK(uam_fuzz_select_route(f, "nope", err, sizeof(err)) == UAM_ERR_INVALID
          && strstr(err, "mine") && strstr(err, "board0"), "unknown route lists the known: %s", err);
    CHECK(uam_fuzz_select_route(f, "mem:zz", err, sizeof(err)) == UAM_ERR_INVALID, "bad mem spec");
    CHECK(uam_fuzz_select_route(f, "mem:0x8000,len=0x7ffc,max=8,bogus=1", err, sizeof(err))
          == UAM_ERR_INVALID, "unknown mem option");
    uam_fuzz_result r;
    uam_fuzz_boot(f, &r);

    CHECK(uam_fuzz_select_route(f, "mine", err, sizeof(err)) == UAM_OK, "select mine");
    uam_fuzz_run_one(f, (const uint8_t *)"xyz", 3, &r);
    CHECK(mine.calls == 1 && mine.len == 3, "own route delivers");
    CHECK(uam_fuzz_select_route(f, "board0", err, sizeof(err)) == UAM_OK, "select board0");
    uam_fuzz_run_one(f, (const uint8_t *)"xy", 2, &r);
    CHECK(board.calls == 1 && board.len == 2, "machine input delivers");

    /* A reset during an iteration is a crash. */
    board.reset = true;
    uam_fuzz_run_one(f, (const uint8_t *)"x", 1, &r);
    CHECK(r.verdict == UAM_FUZZ_CRASH_ORACLE && r.reset, "reset is reported (%s)",
          uam_fuzz_verdict_str(r.verdict));
    board.reset = false;
    uam_fuzz_run_one(f, (const uint8_t *)"x", 1, &r);
    EQ64(r.verdict, UAM_FUZZ_OK, "and the next input runs normally");

    /* mem: truncates to max. */
    CHECK(uam_fuzz_select_route(f, t->route, err, sizeof(err)) == UAM_OK, "select mem");
    uint8_t big[200];
    memset(big, 'A', sizeof(big));
    uam_fuzz_run_one(f, big, sizeof(big), &r);
    uint64_t len = 0;
    /* physical 0x7ffc on every target, in the CPU's (data) byte order */
    uam_bus_read(uam_machine_bus(m), 0x7ffc, 4, (uam_hart_big_endian(uam_machine_hart(m, 0)) ? UAM_ACC_BE : UAM_ACC_LE) | UAM_ACC_DEBUG, &len);
    EQ64(len, 64, "the length word is the truncated length");

    /* mem:...,reject refuses an input over max: nothing runs, the campaign goes on. */
    char spec[128];
    snprintf(spec, sizeof(spec), "%s,reject", t->route);
    CHECK(uam_fuzz_select_route(f, spec, err, sizeof(err)) == UAM_OK, "select mem reject: %s", err);
    const uam_fuzz_stats *st = uam_fuzz_get_stats(f);
    uint64_t rejected = st->by_verdict[UAM_FUZZ_REJECTED];
    CHECK(uam_fuzz_run_one(f, big, sizeof(big), &r) == UAM_OK, "a rejection is no harness error");
    CHECK(r.verdict == UAM_FUZZ_REJECTED && r.insns == 0, "over max: rejected, nothing ran (%s, %llu)",
          uam_fuzz_verdict_str(r.verdict), (unsigned long long)r.insns);
    EQ64(st->by_verdict[UAM_FUZZ_REJECTED], rejected + 1, "counted");
    CHECK(uam_fuzz_run_one(f, big, 64, &r) == UAM_OK && r.verdict == UAM_FUZZ_OK, "at max: runs");
    EQ64(uam_fuzz_exit_status(UAM_FUZZ_REJECTED), UAM_FUZZ_EXIT_REJECTED, "exit code");

    /* A route of its own says the same with UAM_ERR_REJECTED; other errors stay errors. */
    mine.status = UAM_ERR_REJECTED;
    CHECK(uam_fuzz_select_route(f, "mine", err, sizeof(err)) == UAM_OK, "select mine");
    CHECK(uam_fuzz_run_one(f, (const uint8_t *)"x", 1, &r) == UAM_OK && r.verdict == UAM_FUZZ_REJECTED,
          "a route's rejection");
    mine.status = UAM_ERR_INVALID;
    fprintf(stderr, "(expected delivery error follows)\n");
    CHECK(uam_fuzz_run_one(f, (const uint8_t *)"x", 1, &r) == UAM_ERR_INVALID,
          "any other delivery error stops the run");
    mine.status = UAM_OK;
    CHECK(uam_fuzz_run_one(f, (const uint8_t *)"x", 1, &r) == UAM_OK && r.verdict == UAM_FUZZ_OK,
          "and an accepted input runs");
    uam_fuzz_destroy(f);
    tm_free(m);
}

/* ---- redzones (mem: before/after/extent) and guards ----------------------- */

static uam_fuzz_verdict one(uam_fuzz *f, const char *spec, const char *in, size_t n, uam_fuzz_result *r)
{
    char err[256];
    CHECK(uam_fuzz_select_route(f, spec, err, sizeof(err)) == UAM_OK, "route %s: %s", spec, err);
    CHECK(uam_fuzz_run_one(f, (const uint8_t *)in, n, r) == UAM_OK, "run %s", spec);
    return r->verdict;
}

/* The STOP guard watches the harness has armed whose range starts at physical `pa`. */
static unsigned zones_at(uam_machine *m, uint64_t pa, uint64_t size)
{
    const uam_bus *bus = uam_machine_bus(m);
    unsigned n = 0;
    for (uint32_t i = 0; i < bus->n_watches; i++)
        n += (bus->watches[i].kinds & UAM_WATCH_FAULT) && bus->watches[i].base == pa
             && bus->watches[i].size == size;
    return n;
}

/* The target reads the length word at BUF-4 and the first input byte at BUF (physical
 * 0x7ffc and 0x8000 on every target); nothing else of the buffer. */
/* The machine's guard set "guards" on its first space, placed when first asked for. */
static uam_instrument *gset(uam_machine *m)
{
    uam_instrument *s = uam_machine_find_instrument(m, "guards");
    return s ? s : uam_guard_set_create(m, "guards", NULL);
}

static void test_redzones(const target *t, backend bk)
{
    const char *tn = t->name, *bn = bk_name[bk];
    const uint64_t buf = strtoull(t->route + 4, NULL, 0);
    uam_machine *m = machine_for(t, bk);
    uam_fuzz *f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT);
    uam_fuzz_result r;
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "boot");
    char spec[256], err[256];

    /* before: the length word is an under-read of the buffer; reads pass a write zone. */
    snprintf(spec, sizeof(spec), "%s,before=4:r", t->route);
    EQ64(one(f, spec, "AA", 2, &r), UAM_FUZZ_CRASH_GUARD, "under-read");
    CHECK(r.guard_valid && !strcmp(r.guard.name, "mem-before") && !r.guard.is_write
          && r.guard.size == 4 && r.guard.start == buf - 4 && r.guard.addr == buf - 4
          && r.guard.paddr == 0x7ffc && r.detail == r.guard.pc && r.pc == r.guard.pc,
          "%s %s: the before hit (pc 0x%llx)", tn, bn, (unsigned long long)r.detail);
    uint64_t pc_len = r.detail;
    EQ64(one(f, spec, "AA", 2, &r), UAM_FUZZ_CRASH_GUARD, "again after the restore");
    EQ64(r.detail, pc_len, "deterministic");
    snprintf(spec, sizeof(spec), "%s,before=4:w", t->route);
    EQ64(one(f, spec, "AA", 2, &r), UAM_FUZZ_OK, "reads pass a write zone");

    /* after: an empty input makes reading BUF[0] an over-read; any byte makes it fine. */
    snprintf(spec, sizeof(spec), "%s,after", t->route);
    EQ64(one(f, spec, "", 0, &r), UAM_FUZZ_CRASH_GUARD, "over-read of an empty input");
    CHECK(r.guard_valid && !strcmp(r.guard.name, "mem-after") && r.guard.size == 1
          && r.guard.addr == buf && r.guard.start == buf && r.guard.len == 64, "%s %s: the after hit",
          tn, bn);
    EQ64(one(f, spec, "A", 1, &r), UAM_FUZZ_OK, "one byte: fine");
    EQ64(zones_at(m, 0x8001, 63), 1, "the zone is the unused rest of the buffer");
    snprintf(spec, sizeof(spec), "%s,after=16:w", t->route);
    EQ64(one(f, spec, "", 0, &r), UAM_FUZZ_OK, "reads pass a write zone");
    EQ64(zones_at(m, 0x8000, 64 + 16), 1, "after=16 reaches 16 past the buffer");
    EQ64(one(f, spec, "ABCD", 4, &r), UAM_FUZZ_OK, "re-armed for each input");
    EQ64(zones_at(m, 0x8004, 60 + 16), 1, "behind the input");
    EQ64(zones_at(m, 0x8000, 64 + 16), 0, "the previous zone is gone");

    /* extent: the length field places the after zone (never before the field's end). */
    snprintf(spec, sizeof(spec), "%s,after,extent=@1:2:be", t->route);
    EQ64(one(f, spec, "A\x00\x05", 3, &r), UAM_FUZZ_OK, "field 5 (be)");
    EQ64(zones_at(m, 0x8005, 59), 1, "from the field's extent");
    snprintf(spec, sizeof(spec), "%s,after,extent=@1:2:le", t->route);
    EQ64(one(f, spec, "A\x00\x05", 3, &r), UAM_FUZZ_OK, "field 0x500 (le)");
    EQ64(zones_at(m, 0x8005, 59) + zones_at(m, 0x8003, 61), 0, "past the buffer: no zone");
    snprintf(spec, sizeof(spec), "%s,after,extent=@1:2:be-5", t->route);
    EQ64(one(f, spec, "A\x00\x05", 3, &r), UAM_FUZZ_OK, "field 5 - 5");
    EQ64(zones_at(m, 0x8003, 61), 1, "not before the end of the field");
    EQ64(one(f, spec, "A", 1, &r), UAM_FUZZ_OK, "no field: no zone");
    EQ64(zones_at(m, 0x8003, 61), 0, "removed");

    /* The older forms. */
    snprintf(spec, sizeof(spec), "%s,guard", t->route);
    EQ64(one(f, spec, "", 0, &r), UAM_FUZZ_CRASH_GUARD, "guard = after:r");
    snprintf(spec, sizeof(spec), "%s,guardabs=0x%llx:4", t->route, (unsigned long long)(buf - 4));
    EQ64(one(f, spec, "AA", 2, &r), UAM_FUZZ_CRASH_GUARD, "guardabs");
    CHECK(!strcmp(r.guard.name, "mem-abs"), "%s %s: named", tn, bn);

    /* Bad forms. */
    static const char *const bad[] = { ",extent=@0:1", ",before=0", ",after:x", ",after=:r",
                                       ",before=4:rwx", ",after,extent=@0:3", ",after,extent=0:1" };
    for (size_t i = 0; i < UAM_ARRAY_LEN(bad); i++) {
        snprintf(spec, sizeof(spec), "%s%s", t->route, bad[i]);
        CHECK(uam_fuzz_select_route(f, spec, err, sizeof(err)) == UAM_ERR_INVALID, "%s refused", bad[i]);
    }

    /* Another route takes the zones away. */
    snprintf(spec, sizeof(spec), "%s,before=4,after", t->route);
    one(f, spec, "AA", 2, &r);
    CHECK(uam_machine_bus(m)->n_watches == 2,
          "%s %s: both zones armed (%u)", tn, bn, uam_machine_bus(m)->n_watches);
    route_log mine = { 0 };
    CHECK(uam_fuzz_add_route(f, "mine", log_route, &mine) == UAM_OK, "route");
    CHECK(uam_fuzz_select_route(f, "mine", err, sizeof(err)) == UAM_OK, "select mine");
    EQ64(uam_machine_bus(m)->n_watches, 0, "gone with the mem: route");

    /* A machine guard: STOP is crash-guard, FAULT a crash-fault that names it. */
    CHECK(uam_fuzz_select_route(f, t->route, err, sizeof(err)) == UAM_OK, "plain mem");
    int id = uam_guard_add_text(gset(m), "p:0x7ffc+4:r,fault,name=lenword", UAM_GUARD_STOP, err,
                                        sizeof(err));
    CHECK(id > 0, "machine guard: %s", err);
    EQ64(one(f, t->route, "AA", 2, &r), UAM_FUZZ_CRASH_FAULT, "fault guard: crash-fault");
    CHECK(r.exc_valid && r.exc.kind == UAM_EXC_LOAD_FAULT && r.guard_valid
          && !strcmp(r.guard.name, "lenword") && r.detail == pc_len, "%s %s: names the guard", tn, bn);
    uam_guard_remove(gset(m), id);
    EQ64(one(f, t->route, "AA", 2, &r), UAM_FUZZ_OK, "and without it");
    CHECK(!r.guard_valid, "no guard on an ok iteration");

    const uam_fuzz_stats *st = uam_fuzz_get_stats(f);
    CHECK(st->by_verdict[UAM_FUZZ_CRASH_GUARD] == 6, "%s %s: counted (%llu)", tn, bn,
          (unsigned long long)st->by_verdict[UAM_FUZZ_CRASH_GUARD]);
    EQ64(uam_fuzz_exit_status(UAM_FUZZ_CRASH_GUARD), UAM_FUZZ_EXIT_CRASH_GUARD, "exit code");
    CHECK(!strcmp(uam_fuzz_verdict_str(UAM_FUZZ_CRASH_GUARD), "crash-guard"), "name");
    uam_fuzz_destroy(f);
    EQ64(uam_machine_bus(m)->n_watches, 0, "destroy leaves no zone");
    tm_free(m);
}

/* ---- begin_skip: snapshot at a later arrival ----------------------------- */

static uint32_t reg32(uam_machine *m, uint32_t off)
{
    uint32_t v;
    memcpy(&v, uam_machine_cpu(m, 0)->regfile + off, 4);
    return v;
}

static uam_fuzz *skip_harness(uam_machine *m, const target *t, uint32_t skip, uint64_t boot_insns)
{
    uam_fuzz_config cfg = { .begin_pc = t->begin, .iter_insns = 20000, .boot_insns = boot_insns,
                            .begin_skip = skip, .crash_pcs = &t->oracle, .n_crash_pcs = 1,
                            .map_size = MAP_SIZE, .crash_exc = UAM_FUZZ_EXC_DEFAULT };
    char err[256];
    uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
    CHECK(f != NULL, "create: %s", err);
    if (f) {
        CHECK(uam_fuzz_set_block_coverage(f) == UAM_OK, "coverage");
        CHECK(uam_fuzz_select_route(f, t->route, err, sizeof(err)) == UAM_OK, "route: %s", err);
    }
    return f;
}

/* ---- several begins ------------------------------------------------------ */

static uam_fuzz *begins_harness(uam_machine *m, const target *t, const uint64_t *more, size_t n_more,
                                const uint64_t *ends, size_t n_ends, bool nested, uint32_t skip)
{
    uam_fuzz_config cfg = { .begin_pc = t->begin, .more_begin_pcs = more, .n_more_begin_pcs = n_more,
                            .end_pcs = ends, .n_end_pcs = n_ends, .nested = nested,
                            .iter_insns = 20000, .boot_insns = 100000, .begin_skip = skip,
                            .crash_pcs = &t->oracle, .n_crash_pcs = 1, .map_size = MAP_SIZE,
                            .crash_exc = UAM_FUZZ_EXC_DEFAULT };
    char err[256];
    uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
    CHECK(f != NULL, "create: %s", err);
    if (f) {
        CHECK(uam_fuzz_set_block_coverage(f) == UAM_OK, "coverage");
        CHECK(uam_fuzz_select_route(f, t->route, err, sizeof(err)) == UAM_OK, "route: %s", err);
    }
    return f;
}

/* "count" is the instruction right before END (s0++): a second begin there ends a
 * begin-only iteration before the count; the boot loop is a begin the boot reaches
 * before BEGIN. */
static void test_begins(const target *t)
{
    const uint64_t count = t->end - 4, boot_loop = t->begin - (t->isa == &uam_isa_rv32 ? 8 : 12);
    for (int bk = BK_INTERP; bk <= BK_JIT; bk++) {
        uam_fuzz_result r;
        /* The boot stops at the first begin it reaches, wherever that is. */
        uam_machine *m = machine_for(t, (backend)bk);
        uam_fuzz *f = begins_harness(m, t, &boot_loop, 1, NULL, 0, false, 0);
        CHECK(uam_fuzz_boot(f, &r) == UAM_OK && uam_machine_cpu(m, 0)->pc == boot_loop,
              "%s: snapshot at the first begin reached (pc 0x%llx)", t->name,
              (unsigned long long)uam_machine_cpu(m, 0)->pc);
        uam_fuzz_destroy(f);
        tm_free(m);

        /* Begin-only: reaching another begin ends the iteration (before the count). */
        m = machine_for(t, (backend)bk);
        f = begins_harness(m, t, &count, 1, NULL, 0, false, 0);
        CHECK(uam_fuzz_boot(f, &r) == UAM_OK && uam_machine_cpu(m, 0)->pc == t->begin,
              "%s: snapshot at BEGIN", t->name);
        CHECK(uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r) == UAM_OK && r.verdict == UAM_FUZZ_OK
              && r.pc == count, "%s: the second begin ends the iteration (pc 0x%llx)", t->name,
              (unsigned long long)r.pc);
        EQ64(reg32(m, t->s0), 0, "stopped before the count");
        uam_fuzz_destroy(f);
        tm_free(m);

        /* begin_skip counts arrivals at every begin: the boot loop's 5 passes, then BEGIN. */
        m = machine_for(t, (backend)bk);
        f = begins_harness(m, t, &boot_loop, 1, NULL, 0, false, 5);
        CHECK(uam_fuzz_boot(f, &r) == UAM_OK && uam_machine_cpu(m, 0)->pc == t->begin,
              "%s: five arrivals in the boot loop, the sixth at BEGIN (pc 0x%llx)", t->name,
              (unsigned long long)uam_machine_cpu(m, 0)->pc);
        uam_fuzz_destroy(f);
        tm_free(m);

        /* Paired and nested: another begin opens a level, so END no longer closes the
         * iteration and it runs out of budget; not nested, END ends it. */
        for (int nested = 0; nested <= 1; nested++) {
            m = machine_for(t, (backend)bk);
            f = begins_harness(m, t, &count, 1, &t->end, 1, nested, 0);
            uam_fuzz_boot(f, &r);
            CHECK(uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r) == UAM_OK, "run");
            EQ64(r.verdict, nested ? UAM_FUZZ_TIMEOUT : UAM_FUZZ_OK,
                 nested ? "nested: a begin inside the iteration opens a level"
                        : "not nested: END ends the iteration");
            uam_fuzz_destroy(f);
            tm_free(m);
        }
    }
    /* An end may not be any begin. */
    uam_machine *m = machine_for(t, BK_INTERP);
    uam_fuzz_config cfg = { .begin_pc = t->begin, .more_begin_pcs = &count, .n_more_begin_pcs = 1,
                            .end_pcs = &count, .n_end_pcs = 1 };
    char err[128] = "";
    CHECK(uam_fuzz_create(m, &cfg, err, sizeof(err)) == NULL && strstr(err, "begin"),
          "an end equal to another begin is refused (%s)", err);
    tm_free(m);
}

/* The target's boot finds an empty input (count, END, back to BEGIN), so each skipped
 * arrival is one pass through the handler, counted in s0. */
static void test_begin_skip(const target *t)
{
    uint8_t init0[MAP_SIZE];
    for (uint32_t skip = 0; skip <= 3; skip++) {
        for (int bk = BK_INTERP; bk <= BK_JIT; bk++) {
            uam_machine *m = machine_for(t, (backend)bk);
            uam_fuzz *f = skip_harness(m, t, skip, 100000);
            uam_fuzz_result r;
            CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "%s: boot with begin_skip %u", t->name, skip);
            EQ64(reg32(m, t->s0), skip, "the handler ran once per skipped arrival");
            EQ64(uam_machine_cpu(m, 0)->pc, t->begin, "snapshot at begin");
            size_t n;
            const uint8_t *map = uam_fuzz_map(f, &n);
            if (skip == 0)
                memcpy(init0, map, MAP_SIZE);
            else
                CHECK(nonzero(map) > nonzero(init0), "the skipped passes are in INIT");
            CHECK(uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r) == UAM_OK && r.verdict == UAM_FUZZ_OK,
                  "inputs run from the later snapshot");
            EQ64(reg32(m, t->s0), skip + 1, "from the state at that arrival");
            uam_fuzz_destroy(f);
            tm_free(m);
        }
    }
    /* Not reached often enough within the boot budget: the boot fails. */
    uam_machine *m = machine_for(t, BK_INTERP);
    uam_fuzz *f = skip_harness(m, t, 1000000, 5000);
    uam_fuzz_result r;
    fprintf(stderr, "(expected boot error follows)\n");
    CHECK(uam_fuzz_boot(f, &r) != UAM_OK, "too few arrivals fail the boot");
    uam_fuzz_destroy(f);
    tm_free(m);

    /* Starting at the begin pc is one arrival, counted once (its hook does not fire again
     * when the hart starts). */
    m = machine_for(t, BK_INTERP);
    f = skip_harness(m, t, 0, 100000);
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "first boot");
    uam_fuzz_destroy(f);
    f = skip_harness(m, t, 1, 100000);
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "boot from begin with begin_skip 1");
    EQ64(reg32(m, t->s0), 1, "one more pass, not none");
    uam_fuzz_destroy(f);
    tm_free(m);
}

/* ---- the frontend loop and replay ------------------------------------- */

typedef struct array_fe {
    const char *const *in;
    unsigned n, next, hellos, byes;
    uam_fuzz_info info;
    uint64_t ids[16];
    int kinds[16];
    uam_fuzz_verdict v[16];
    unsigned reports;
    route_log *abort_on;
} array_fe;

static uam_status fe_hello(void *ctx, const uam_fuzz_info *info)
{
    array_fe *a = ctx;
    a->hellos++;
    a->info = *info;
    return UAM_OK;
}
static int fe_next(void *ctx, uint8_t **data, size_t *len, uint64_t *id)
{
    array_fe *a = ctx;
    if (a->next >= a->n)
        return 0;
    *data = (uint8_t *)(uintptr_t)a->in[a->next];
    *len = strlen(a->in[a->next]);
    *id = 100 + a->next++;
    return 1;
}
static uam_status fe_report(void *ctx, uint64_t id, uam_fuzz_verdict v, uint64_t detail,
                            const uint8_t *map, size_t map_size, int kind)
{
    (void)detail; (void)map; (void)map_size;
    array_fe *a = ctx;
    if (a->reports < 16) {
        a->ids[a->reports] = id;
        a->kinds[a->reports] = kind;
        a->v[a->reports] = v;
    }
    a->reports++;
    return UAM_OK;
}
static void fe_bye(void *ctx) { ((array_fe *)ctx)->byes++; }

static const uam_fuzz_frontend array_frontend = { fe_hello, fe_next, fe_report, fe_bye };

static void test_frontend(const target *t)
{
    uam_machine *m = machine_for(t, BK_JIT);
    uam_fuzz *f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT);
    static const char *const in[3] = { "AA", "B", "AA" };
    array_fe a = { .in = in, .n = 3 };
    CHECK(uam_fuzz_run(f, &array_frontend, &a) == UAM_OK, "run");
    EQ64(a.hellos, 1, "hello once");
    EQ64(a.info.map_size, MAP_SIZE, "hello map size");
    CHECK(!strcmp(a.info.scheme, "blocks") && !strcmp(a.info.arch, t->isa->name), "hello scheme/arch");
    EQ64(a.reports, 4, "INIT + one per input");
    CHECK(a.ids[0] == 0 && a.kinds[0] == UAM_FUZZ_KIND_INIT, "INIT first, id 0");
    CHECK(a.ids[1] == 100 && a.ids[2] == 101 && a.ids[3] == 102 && a.kinds[3] == UAM_FUZZ_KIND_ITER,
          "ids echoed in order");
    CHECK(a.v[1] == UAM_FUZZ_OK && a.v[2] == UAM_FUZZ_CRASH_FAULT && a.v[3] == UAM_FUZZ_OK, "verdicts");
    EQ64(a.byes, 1, "bye once");
    uam_fuzz_destroy(f);
    tm_free(m);

    /* Abort: a route that aborts stops the loop after that input. */
    m = machine_for(t, BK_INTERP);
    f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT);
    route_log ab = { .abort = true, .f = f };
    uam_fuzz_add_route(f, "abort", log_route, &ab);
    uam_fuzz_select_route(f, "abort", NULL, 0);
    a = (array_fe){ .in = in, .n = 3 };
    CHECK(uam_fuzz_run(f, &array_frontend, &a) == UAM_OK && uam_fuzz_aborted(f), "aborted run");
    EQ64(a.reports, 1, "only INIT reported");
    EQ64(a.byes, 1, "bye still called");
    uam_fuzz_destroy(f);
    tm_free(m);
}

static void write_file(const char *dir, const char *name, const char *data)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE *fp = fopen(p, "wb");
    CHECK(fp != NULL, "create %s", p);
    if (fp) {
        fwrite(data, 1, strlen(data), fp);
        fclose(fp);
    }
}

static void test_replay(const target *t)
{
    char dir[] = "/tmp/uam-replay-XXXXXX";
    CHECK(mkdtemp(dir) != NULL, "mkdtemp");
    write_file(dir, "1-ok", "AA");
    write_file(dir, "2-oracle", "O");
    write_file(dir, "3-crash", "B");

    char buf[2048] = "";
    for (int pass = 0; pass < 2; pass++) {
        uam_machine *m = machine_for(t, pass ? BK_JIT : BK_INTERP);
        uam_fuzz *f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT);
        FILE *out = fmemopen(buf, sizeof(buf), "w");
        uam_fuzz_replay *r = uam_fuzz_replay_create(dir, f, out);
        CHECK(r && uam_fuzz_replay_count(r) == 3, "three files");
        CHECK(uam_fuzz_run(f, &uam_fuzz_replay_frontend, r) == UAM_OK, "replay");
        fclose(out);
        EQ64(uam_fuzz_replay_exit_status(r), UAM_FUZZ_EXIT_CRASH_ORACLE,
             "exit status: the first crash (an ok input after it does not clear it)");
        char want[64];
        snprintf(want, sizeof(want), "3-crash: crash-fault pc=0x%llx", (unsigned long long)t->fault_pc);
        CHECK(strstr(buf, "1-ok: ok") && strstr(buf, "2-oracle: crash-oracle") && strstr(buf, want),
              "%s: replay output:\n%s", t->name, buf);
        size_t sz;
        CHECK(uam_fuzz_replay_last_map(r, &sz) && sz == MAP_SIZE, "last map kept");
        uam_fuzz_replay_destroy(r);

        uam_fuzz_destroy(f);
        tm_free(m);

        /* One file. */
        char p[512];
        snprintf(p, sizeof(p), "%s/2-oracle", dir);
        m = machine_for(t, BK_INTERP);
        f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT);
        out = fmemopen(buf, sizeof(buf), "w");
        r = uam_fuzz_replay_create(p, f, out);
        CHECK(uam_fuzz_run(f, &uam_fuzz_replay_frontend, r) == UAM_OK, "replay one");
        fclose(out);
        EQ64(uam_fuzz_replay_exit_status(r), UAM_FUZZ_EXIT_CRASH_ORACLE, "single file status");
        uam_fuzz_replay_destroy(r);
        uam_fuzz_destroy(f);
        tm_free(m);
    }
    fprintf(stderr, "(expected replay error follows)\n");
    CHECK(uam_fuzz_replay_create("/nonexistent/x", NULL, stdout) == NULL, "missing path");
    char p[512];
    const char *names[3] = { "1-ok", "2-oracle", "3-crash" };
    for (int i = 0; i < 3; i++) {
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        unlink(p);
    }
    rmdir(dir);
}

/* A fuzzer's notes beside its inputs (X.info next to crash X) are skipped when their
 * suffix is named, and only when X is there too. */
static void test_replay_sidecars(void)
{
    char dir[] = "/tmp/uam-replay-XXXXXX";
    CHECK(mkdtemp(dir) != NULL, "mkdtemp");
    const char *names[] = { "crash_1", "crash_1.info", "lone.info", "x.notes", "x" };
    for (size_t i = 0; i < UAM_ARRAY_LEN(names); i++)
        write_file(dir, names[i], "A");
    uam_fuzz_replay *r = uam_fuzz_replay_create(dir, NULL, stdout);
    CHECK(r && uam_fuzz_replay_count(r) == 5, "no suffixes: every file runs");
    uam_fuzz_replay_destroy(r);
    static const char *const one[] = { ".info" };
    r = uam_fuzz_replay_create_ex(dir, NULL, stdout, one, 1);
    CHECK(r && uam_fuzz_replay_count(r) == 4, "crash_1.info skipped, lone.info (no lone) kept");
    uam_fuzz_replay_destroy(r);
    static const char *const two[] = { ".info", ".notes" };
    r = uam_fuzz_replay_create_ex(dir, NULL, stdout, two, 2);
    CHECK(r && uam_fuzz_replay_count(r) == 3, "both kinds of sidecar skipped");
    uam_fuzz_replay_destroy(r);
    char p[512];
    snprintf(p, sizeof(p), "%s/crash_1.info", dir);
    r = uam_fuzz_replay_create_ex(p, NULL, stdout, one, 1);
    CHECK(r && uam_fuzz_replay_count(r) == 1, "a FILE path always runs");
    uam_fuzz_replay_destroy(r);
    for (size_t i = 0; i < UAM_ARRAY_LEN(names); i++) {
        snprintf(p, sizeof(p), "%s/%s", dir, names[i]);
        unlink(p);
    }
    rmdir(dir);
}

static void test_misc(void)
{
    unsigned c;
    CHECK(uam_fuzz_parse_exc_classes("fetch,trap", &c) && c == (UAM_FUZZ_EXC_FETCH | UAM_FUZZ_EXC_TRAP),
          "parse classes");
    CHECK(uam_fuzz_parse_exc_classes("all", &c) && c == UAM_FUZZ_EXC_ALL, "all");
    CHECK(uam_fuzz_parse_exc_classes("none", &c) && c == 0, "none");
    CHECK(!uam_fuzz_parse_exc_classes("fetch,bogus", &c), "unknown class");
    EQ64(uam_fuzz_exit_status(UAM_FUZZ_HANG), UAM_FUZZ_EXIT_HANG, "exit codes");
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m, "init");
    uam_fuzz_config cfg = { .begin_pc = 0x100, .map_size = 1000 };
    CHECK(uam_fuzz_create(m, &cfg, NULL, 0) == NULL, "map size must be a power of two");
    const uint64_t ends[2] = { 0x200, 0x100 };
    cfg = (uam_fuzz_config){ .begin_pc = 0x100, .end_pcs = ends, .n_end_pcs = 2 };
    CHECK(uam_fuzz_create(m, &cfg, NULL, 0) == NULL, "no end may equal the begin");
    tm_free(m);
}

/* ---- crashing interrupts ------------------------------------------------- */

typedef struct irq_route {
    unsigned line;
    unsigned count;   /* interrupts the plain observer saw */
} irq_route;

/* Delivering the input asserts an interrupt line, so it is taken as the iteration starts. */
static uam_status raise_irq(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)data; (void)len;
    uam_cpu_irq_sink(uam_machine_hart(m, 0), ((irq_route *)ctx)->line, 1);
    return UAM_OK;
}

static uam_hook_action count_irq(void *ctx, uam_cpu *cpu, const uam_interrupt *irq)
{
    (void)cpu; (void)irq;
    ((irq_route *)ctx)->count++;
    return UAM_HOOK_CONTINUE;
}

/* Interrupts on, a handler for them (its first word is a spin, so it is visible as the
 * handler pc). Returns the wired line and the handler address. */
static void enable_irqs(uam_machine *m, const target *t, unsigned *line, uint64_t *handler)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    uam_bus *bus = uam_machine_bus(m);
    if (t->isa == &uam_isa_rv32) {
        *line = UAM_RV_IRQ_MEI;
        *handler = 0x1800;
        c->isa->sysreg_write(c, 0x305, *handler);                        /* mtvec */
        c->isa->sysreg_write(c, 0x304, 1u << UAM_RV_IRQ_MEI);            /* mie.MEIE */
        c->isa->sysreg_write(c, 0x300, 1u << 3);                         /* mstatus.MIE */
        const uint8_t spin[4] = { 0x6f, 0, 0, 0 };                       /* jal x0, 0 */
        uam_bus_load_bytes(bus, 0x1800, spin, 4);
    } else if (t->isa == &uam_isa_arm) {
        *line = UAM_ARM_IRQ;
        *handler = 0x18;                                                 /* the IRQ vector */
        c->isa->sysreg_write(c, 0x00200001u, 0x13);                      /* CPSR_c: SVC, I = F = 0 */
        /* the vector's code is little-endian on both harts (BE8) */
        const uint8_t spin[4] = { 0xfe, 0xff, 0xff, 0xea };              /* b . */
        uam_bus_load_bytes(bus, 0x18, spin, 4);
    } else if (uam_ppc_is(t->isa)) {
        *line = UAM_PPC_IRQ_INT(0);
        *handler = 0x500;                                                /* MSR[IP] = 0 */
        c->isa->sysreg_write(c, 0x1000, 0x8000);                         /* MSR: EE only */
        const uint8_t spin[4] = { 0x48, 0, 0, 0 };                       /* b . */
        uam_bus_load_bytes(bus, 0x500, spin, 4);
    } else {
        *line = UAM_MIPS_IRQ_HW0;
        *handler = 0x80000180u;                                          /* BEV=0, EBase 0x80000000 */
        c->isa->sysreg_write(c, 12 * 8, 1u | (1u << (8 + UAM_MIPS_IRQ_HW0))); /* Status: IE, IM2 */
        const uint8_t spin[8] = { 0x10, 0x00, 0xff, 0xff, 0, 0, 0, 0 };   /* b . ; nop (big-endian) */
        uint8_t w[8];
        for (int i = 0; i < 8; i++)
            w[i] = t->be ? spin[i] : spin[(i & ~3) + 3 - (i & 3)];
        uam_bus_load_bytes(bus, 0x180, w, 8);
    }
}

static void test_irq(const target *t)
{
    for (int bk = 0; bk < 3; bk++) {
        uam_machine *m = machine_for(t, (backend)bk);
        unsigned line;
        uint64_t handler;
        enable_irqs(m, t, &line, &handler);
        irq_route ir;
        /* A crashing line. */
        uam_fuzz_config cfg = { .begin_pc = t->begin, .iter_insns = 2000, .boot_insns = 100000,
                                .crash_irq_lines = UINT64_C(1) << line };
        uam_fuzz *f = uam_fuzz_create(m, &cfg, NULL, 0);
        ir = (irq_route){ .line = line };
        uam_fuzz_add_route(f, "irq", raise_irq, &ir);
        uam_fuzz_select_route(f, "irq", NULL, 0);
        uam_fuzz_result r;
        CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "irq: boot");
        uam_fuzz_run_one(f, NULL, 0, &r);
        CHECK(r.verdict == UAM_FUZZ_CRASH_ORACLE && r.irq_valid && r.detail == (UINT64_C(1) << line),
              "%s/%s: an interrupt from a crash line is a crash (%s, detail 0x%llx)", t->name,
              bk_name[bk], uam_fuzz_verdict_str(r.verdict), (unsigned long long)r.detail);
        CHECK(r.irq.from_pc == t->begin && r.irq.handler_pc == handler && (r.irq.lines >> line & 1),
              "%s/%s: interrupted at begin, handler 0x%llx, lines 0x%llx", t->name, bk_name[bk],
              (unsigned long long)r.irq.handler_pc, (unsigned long long)r.irq.lines);
        uam_fuzz_destroy(f);
        CHECK(!uam_machine_exec(m, 0)->irq_hooks.live, "destroy removes the interrupt observer");
        tm_free(m);   /* it stopped in the handler: boot a fresh one */

        /* Another line is not: the interrupt is delivered and the handler spins. */
        m = machine_for(t, (backend)bk);
        enable_irqs(m, t, &line, &handler);
        cfg.crash_irq_lines = UINT64_C(1) << (line + 1);
        f = uam_fuzz_create(m, &cfg, NULL, 0);
        uam_fuzz_add_route(f, "irq", raise_irq, &ir);
        uam_fuzz_select_route(f, "irq", NULL, 0);
        uam_fuzz_boot(f, &r);
        uam_fuzz_run_one(f, NULL, 0, &r);
        CHECK(r.verdict == UAM_FUZZ_TIMEOUT && !r.irq_valid && r.pc == handler,
              "%s/%s: another line's interrupt is delivered (%s at 0x%llx)", t->name, bk_name[bk],
              uam_fuzz_verdict_str(r.verdict), (unsigned long long)r.pc);
        uam_fuzz_destroy(f);
        tm_free(m);

        /* The executor's observer on its own, continuing. */
        m = machine_for(t, (backend)bk);
        enable_irqs(m, t, &line, &handler);
        ir.count = 0;
        const int irq_id = uam_exec_add_irq_hook(uam_machine_exec(m, 0), count_irq, &ir);
        uam_cpu_irq_sink(uam_machine_hart(m, 0), line, 1);
        uam_machine_run(m, 100);
        CHECK(ir.count >= 1 && uam_machine_exec(m, 0)->stats.interrupts >= 1,
              "%s/%s: the observer sees interrupts",
              t->name, bk_name[bk]);
        uam_exec_remove_irq_hook(uam_machine_exec(m, 0), irq_id);
        tm_free(m);
    }
}

/* ---- nested boundaries (recursion) ------------------------------------- */

static uam_status no_input(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)ctx; (void)m; (void)data; (void)len;
    return UAM_OK;
}

/*
 * RV32: BEGIN is arrived at three times before END (as a function recursing three
 * deep would), then END three times:
 *   0x1000  addi t0, x0, 3
 *   0x1004  BEGIN: addi s0, s0, 1
 *   0x1008  blt  s0, t0, BEGIN
 *   0x100c  END:   addi s1, s1, 1
 *   0x1010  blt  s1, t0, END
 *   0x1014  jal  x0, 0
 */
static void run_nested(bool nested, const uint64_t *ends, size_t n_ends, uam_fuzz_result *r,
                       uint32_t *s1)
{
    enum { T0 = 5, S0 = 8, S1 = 9 };
    static const uint32_t code[6] = {
        0x00300293u,                    /* addi t0, x0, 3 */
        0x00140413u,                    /* addi s0, s0, 1 */
        0xfe544ee3u,                    /* blt  s0, t0, -4 */
        0x00148493u,                    /* addi s1, s1, 1 */
        0xfe54cee3u,                    /* blt  s1, t0, -4 */
        0x0000006fu,                    /* jal  x0, 0 */
    };
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m, "machine");
    uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 16);
    for (unsigned i = 0; i < 6; i++) {
        uint8_t b[4] = { (uint8_t)code[i], (uint8_t)(code[i] >> 8), (uint8_t)(code[i] >> 16),
                         (uint8_t)(code[i] >> 24) };
        uam_bus_load_bytes(uam_machine_bus(m), 0x1000 + 4 * i, b, 4);
    }
    tm_seal_at(m, 0x1000);
    uam_fuzz_config cfg = { .begin_pc = 0x1004, .end_pcs = ends, .n_end_pcs = n_ends,
                            .nested = nested, .iter_insns = 1000 };
    uam_fuzz *f = uam_fuzz_create(m, &cfg, NULL, 0);
    uam_fuzz_add_route(f, "none", no_input, NULL);
    uam_fuzz_select_route(f, "none", NULL, 0);
    CHECK(uam_fuzz_boot(f, r) == UAM_OK, "nested: boot");
    CHECK(uam_fuzz_run_one(f, NULL, 0, r) == UAM_OK, "nested: run");
    *s1 = (uint32_t)uam_cpu_reg_read(uam_machine_cpu(m, 0), S1 * 4, 32);
    (void)S0;
    uam_fuzz_destroy(f);
    tm_free(m);
}

static void test_nested(void)
{
    const uint64_t end = 0x100c, ends_dup[2] = { 0x100c, 0x100c };
    uam_fuzz_result r;
    uint32_t s1;
    /* Nested: three BEGIN arrivals open three levels; the third END closes the last. */
    run_nested(true, &end, 1, &r, &s1);
    CHECK(r.verdict == UAM_FUZZ_OK && r.pc == 0x100c && s1 == 2,
          "nested: ends at the END that balances every BEGIN (pc 0x%llx, %u ENDs passed)",
          (unsigned long long)r.pc, s1);
    /* A duplicated end pc still closes one level per arrival. */
    run_nested(true, ends_dup, 2, &r, &s1);
    CHECK(r.verdict == UAM_FUZZ_OK && s1 == 2, "nested: a duplicate end pc closes one level");
    /* Not nested: the first END ends the iteration. */
    run_nested(false, &end, 1, &r, &s1);
    CHECK(r.verdict == UAM_FUZZ_OK && r.pc == 0x100c && s1 == 0, "not nested: the first END ends it");
}

/*
 * Coverage sites at the boundaries are counted by the hooks, in the map they close
 * (docs/fuzz-formats.md "Which executions count"): the begin's hit goes to INIT (and, in begin-only mode,
 * to the iteration that ends back at begin), an end's to the iteration it ends, and an
 * iteration's first count is the site after the begin with an empty history. B values
 * are non-zero so that a begin counted inside the iteration would move the next bucket.
 */
static void test_markers(const target *t)
{
    const uam_cov_site sites[4] = {
        { t->base, 4, 0x40 },        /* boot */
        { t->begin, 1, 0x50 },       /* BEGIN */
        { t->begin + 4, 2, 0x60 },   /* the first site of an iteration */
        { t->end, 3, 0x70 },         /* END (paired), or an ordinary site (begin-only) */
    };
    for (int bk = 0; bk < 3; bk++) {
        for (int paired = 0; paired < 2; paired++) {
            for (int skip = 0; skip < 2; skip++) {
                uam_machine *m = machine_for(t, (backend)bk);
                uam_fuzz_config cfg = { .begin_pc = t->begin, .end_pcs = &t->end,
                                        .n_end_pcs = paired ? 1 : 0, .iter_insns = 20000,
                                        .boot_insns = 100000, .map_size = MAP_SIZE,
                                        .skip_repeats = skip };
                char err[256];
                uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
                CHECK(f != NULL, "create: %s", err);
                CHECK(uam_fuzz_set_sites(f, sites, 4, "test", err, sizeof(err)) == UAM_OK,
                      "sites: %s", err);
                CHECK(uam_fuzz_select_route(f, t->route, err, sizeof(err)) == UAM_OK, "route");
                uam_fuzz_result r;
                CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "boot");
                const uint8_t *map = uam_fuzz_map(f, NULL);
                const char *what = paired ? "paired" : "begin-only";
                EQ64(map[4], 1, "INIT: the boot site");
                EQ64(map[1 ^ 0x40], 1, "INIT: the begin's hit, after the boot site");
                EQ64(nonzero(map), 2, "INIT: nothing else");
                for (int it = 0; it < 2; it++) {
                    CHECK(uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r) == UAM_OK, "run");
                    EQ64(r.verdict, UAM_FUZZ_OK, "ok");
                    CHECK(map[2] == 1, "%s/%s/%s: the iteration's first count has an empty "
                          "history (map[2] = %u)", t->name, bk_name[bk], what, map[2]);
                    EQ64(map[3 ^ 0x60], 1, "the end site follows it");
                    if (paired) {
                        EQ64(nonzero(map), 2, "paired: the begin is not counted in the iteration");
                    } else {
                        EQ64(map[1 ^ 0x70], 1, "begin-only: the begin's hit closes the iteration");
                        EQ64(nonzero(map), 3, "begin-only: nothing else");
                    }
                }
                uam_fuzz_destroy(f);
                tm_free(m);
            }
        }
    }
}

/* An internal error (here a site the pass cannot instrument, a MIPS delay slot) is the
 * harness's error, not a verdict: it would recur on every input. */
static void test_internal_error(const target *t)
{
    const uam_cov_site site = { t->begin + 24, 1, 0 };   /* b+6: the first beq's delay slot */
    uam_machine *m = machine_for(t, BK_INTERP);
    uam_fuzz_config cfg = { .begin_pc = t->begin, .end_pcs = &t->end, .n_end_pcs = 1,
                            .iter_insns = 20000, .boot_insns = 100000, .map_size = MAP_SIZE };
    char err[256];
    uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
    CHECK(f && uam_fuzz_set_sites(f, &site, 1, "test", err, sizeof(err)) == UAM_OK, "sites: %s", err);
    CHECK(uam_fuzz_select_route(f, t->route, err, sizeof(err)) == UAM_OK, "route");
    uam_fuzz_result r;
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "boot");
    fprintf(stderr, "(expected coverage errors follow)\n");
    CHECK(uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r) != UAM_OK,
          "%s: an internal error fails the iteration instead of being a crash", t->name);
    EQ64(r.stop, UAM_STOP_ERROR, "the stop reason says so");
    EQ64(uam_fuzz_get_stats(f)->iterations, 0, "and it is not counted as a result");
    uam_fuzz_destroy(f);
    tm_free(m);
}

/* ---- the campaign engine (uam/fuzz_campaign.h) ---------------------------- */

typedef struct fix_log {
    unsigned calls;
    uint8_t  first;     /* the byte every input is made to start with */
} fix_log;

static size_t force_first(void *ctx, uint8_t *data, size_t len, size_t cap)
{
    fix_log *l = ctx;
    l->calls++;
    if (!len && cap)
        len = 1;
    if (len)
        data[0] = l->first;
    return len;
}

static void run_batch(uam_fuzz *f, uam_fuzz_campaign *c, uint32_t n, uint64_t seed, unsigned flags,
                      uint32_t *reports)
{
    CHECK(uam_fuzz_campaign_batch_begin(c, 1, n, seed, flags) == UAM_OK, "batch begin");
    const uint8_t *d;
    size_t len;
    while (uam_fuzz_campaign_batch_next(c, &d, &len)) {
        uam_fuzz_result r;
        uam_fuzz_judgement j;
        CHECK(uam_fuzz_run_one(f, d, len, &r) == UAM_OK, "batch run");
        CHECK(uam_fuzz_campaign_batch_judge(c, r.verdict, r.detail, r.group, &j) == UAM_OK, "batch judge");
    }
    *reports = uam_fuzz_campaign_batch(c)->reports;
}

static void test_campaign(const target *t, backend bk)
{
    uam_machine *m = machine_for(t, bk);
    uam_fuzz *f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT);
    uam_fuzz_campaign *c = uam_fuzz_campaign_create(f);
    CHECK(c != NULL, "campaign");
    uam_fuzz_result r;
    uam_fuzz_boot(f, &r);

    /* Single runs: what is new once is not new twice; the path is the run's name. */
    uam_fuzz_judgement j1, j2;
    uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r);
    uam_fuzz_campaign_judge(c, r.verdict, r.detail, 0, &j1);
    CHECK(r.verdict == UAM_FUZZ_OK && j1.new_buckets > 0 && j1.new_classes >= j1.new_buckets
          && uam_fuzz_campaign_edges(c) == j1.new_buckets, "%s %s: a first run is all new",
          t->name, bk_name[bk]);
    uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r);
    uam_fuzz_campaign_judge(c, r.verdict, r.detail, 0, &j2);
    CHECK(j2.new_buckets == 0 && j2.new_classes == 0 && j2.path == j1.path,
          "%s %s: the same run again: nothing new, the same path", t->name, bk_name[bk]);
    /* the path's name from the sorted list equals the one from the unsorted record */
    size_t n;
    const uint32_t *hits = uam_fuzz_map_hits(f, MAP_SIZE, &n);
    const uint8_t *map = uam_fuzz_map(f, NULL);
    uint64_t sum = 0;
    for (size_t i = 0; hits && i < n; i++)
        sum += uam_fuzz_path_term(hits[i], map[hits[i]]);
    CHECK(hits && uam_fuzz_path_end(sum) == j1.path, "%s: the path name is order-independent", t->name);
    uam_fuzz_run_one(f, (const uint8_t *)"B", 1, &r);
    uam_fuzz_campaign_judge(c, r.verdict, r.detail, 0, &j1);
    uam_fuzz_run_one(f, (const uint8_t *)"B", 1, &r);
    uam_fuzz_campaign_judge(c, r.verdict, r.detail, 0, &j2);
    CHECK(r.verdict == UAM_FUZZ_CRASH_FAULT && j1.novel_crash && !j2.novel_crash
          && j1.new_classes == 0, "%s %s: a crash is novel once", t->name, bk_name[bk]);
    CHECK(j1.new_buckets > 0 && j1.new_buckets <= n && j2.new_buckets == 0,
          "%s %s: a crash's new_buckets are the buckets no earlier crash hit (%u, then %u)",
          t->name, bk_name[bk], j1.new_buckets, j2.new_buckets);
    uam_fuzz_run_one(f, (const uint8_t *)"O", 1, &r);
    uam_fuzz_campaign_judge(c, r.verdict, r.detail, 0, &j1);
    CHECK(j1.novel_crash, "%s: another crash is novel", t->name);
    uam_fuzz_run_one(f, (const uint8_t *)"H", 1, &r);
    uam_fuzz_campaign_judge(c, r.verdict, r.detail, 0, &j1);
    CHECK(r.verdict == UAM_FUZZ_TIMEOUT && !j1.novel_crash && !j1.new_classes && !j1.new_buckets,
          "a timeout adds nothing");

    /* Identities keep buckets of their own. The judgement takes the identity from its
     * caller and the buckets from the run just made, so one identity can be given two
     * routes: 'B's, then 'O's. Every bucket of 'O' was hit by a crash already (its own
     * run above), none by a crash of this identity: a new way in, and novel. */
    const uint64_t id_a = UINT64_C(0x1234567800000010);
    uam_fuzz_run_one(f, (const uint8_t *)"B", 1, &r);
    uam_fuzz_campaign_judge(c, UAM_FUZZ_CRASH_FAULT, id_a, 0, &j1);
    uam_fuzz_run_one(f, (const uint8_t *)"O", 1, &r);
    uam_fuzz_campaign_judge(c, UAM_FUZZ_CRASH_FAULT, id_a, 0, &j2);
    CHECK(j1.novel_crash && j2.novel_crash && j2.new_buckets == 0,
          "%s %s: another identity's buckets do not hide a new way into this one (%d %d, %u)",
          t->name, bk_name[bk], j1.novel_crash, j2.novel_crash, j2.new_buckets);
    uam_fuzz_run_one(f, (const uint8_t *)"O", 1, &r);
    uam_fuzz_campaign_judge(c, UAM_FUZZ_CRASH_FAULT, id_a, 0, &j2);
    CHECK(!j2.novel_crash, "%s: the same way in again is not novel", t->name);
    /* All 64 bits of the detail are the identity, and the verdict is apart from it: the
     * identities differ from id_a in the upper half, or in the verdict alone. */
    uam_fuzz_campaign_judge(c, UAM_FUZZ_CRASH_FAULT, id_a & UINT32_MAX, 0, &j1);
    uam_fuzz_campaign_judge(c, UAM_FUZZ_CRASH_ORACLE, id_a, 0, &j2);
    CHECK(j1.novel_crash && j2.novel_crash, "%s: 64-bit identities, apart by verdict", t->name);
    uam_fuzz_campaign_judge(c, UAM_FUZZ_CRASH_GUARD,
                            id_a ^ ((uint64_t)(UAM_FUZZ_CRASH_GUARD ^ UAM_FUZZ_CRASH_FAULT) << 56), 0,
                            &j1);
    CHECK(j1.novel_crash, "%s: no identity aliases another through its top byte", t->name);
    /* the group is the identity's third part: apart by it, one within it */
    uam_fuzz_campaign_judge(c, UAM_FUZZ_CRASH_FAULT, id_a, 1, &j1);
    uam_fuzz_campaign_judge(c, UAM_FUZZ_CRASH_FAULT, id_a, 1, &j2);
    CHECK(j1.novel_crash && !j2.novel_crash && j1.group == 1,
          "%s: the same fault in another group: novel, once", t->name);
    uam_fuzz_campaign_probe(c, UAM_FUZZ_CRASH_FAULT, id_a, 2, &j1);
    uam_fuzz_campaign_judge(c, UAM_FUZZ_CRASH_FAULT, id_a, 0, &j2);
    CHECK(j1.novel_crash && !j2.novel_crash, "%s: a third group; the first is known", t->name);

    /* A probe is judged as a run would be and changes nothing: the same crash judged next
     * is novel still, and so is the same probe again. */
    const uint64_t id_b = UINT64_C(0xfeedf00d00000020);
    uam_fuzz_run_one(f, (const uint8_t *)"B", 1, &r);
    CHECK(uam_fuzz_campaign_probe(c, UAM_FUZZ_CRASH_FAULT, id_b, 0, &j1) == UAM_OK
          && uam_fuzz_campaign_probe(c, UAM_FUZZ_CRASH_FAULT, id_b, 0, &j2) == UAM_OK, "probe");
    CHECK(j1.novel_crash && j2.novel_crash && j1.new_buckets == j2.new_buckets,
          "%s %s: a probe records nothing", t->name, bk_name[bk]);
    uam_fuzz_campaign_judge(c, UAM_FUZZ_CRASH_FAULT, id_b, 0, &j1);
    uam_fuzz_campaign_judge(c, UAM_FUZZ_CRASH_FAULT, id_b, 0, &j2);
    CHECK(j1.novel_crash && !j2.novel_crash, "%s: judged after the probe: novel once", t->name);
    uam_fuzz_campaign_probe(c, UAM_FUZZ_CRASH_FAULT, id_b, 0, &j1);
    CHECK(!j1.novel_crash, "%s: a probe sees the record", t->name);
    {
        const uint64_t edges = uam_fuzz_campaign_edges(c);
        uam_fuzz_campaign *c2 = uam_fuzz_campaign_create(f);
        CHECK(c2 != NULL, "a second campaign");
        uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r);
        uam_fuzz_campaign_probe(c2, r.verdict, r.detail, 0, &j1);
        uam_fuzz_campaign_judge(c2, r.verdict, r.detail, 0, &j2);
        CHECK(j1.new_buckets > 0 && j2.new_buckets == j1.new_buckets
              && j2.new_classes == j1.new_classes && j2.path == j1.path
              && uam_fuzz_campaign_edges(c2) == j2.new_buckets
              && uam_fuzz_campaign_edges(c) == edges,
              "%s %s: a probe of a normal run is judged in full and leaves coverage new",
              t->name, bk_name[bk]);
        uam_fuzz_campaign_destroy(c2);
    }

    /* Batches: counted, reproducible, fixed up. */
    uam_mutator *mut = uam_fuzz_campaign_mutator(c);
    uam_mutator_set_max_size(mut, 64);
    CHECK(uam_mutator_corpus_put(mut, 1, (const uint8_t *)"AAAA", 4) == UAM_OK, "corpus");
    CHECK(uam_fuzz_campaign_batch_begin(c, 9, 10, 1, 0) == UAM_ERR_INVALID
          && uam_fuzz_campaign_batch_begin(c, 1, 0, 1, 0) == UAM_ERR_INVALID, "bad batches refused");
    fix_log fx = { .first = 'A' };
    uam_fuzz_set_fixup(f, force_first, &fx);
    uint32_t rep1;
    run_batch(f, c, 200, 7, UAM_FUZZ_BATCH_EDGES, &rep1);
    const uam_fuzz_batch *b = uam_fuzz_campaign_batch(c);
    uint32_t total = 0, used = 0;
    for (unsigned v = 0; v < UAM_FUZZ_N_VERDICTS; v++)
        total += b->by_verdict[v];
    for (unsigned op = 0; op < UAM_MUT_OP_LIMIT; op++)
        used += b->op_used[op];
    CHECK(b->execs == 200 && total == 200 && b->left == 0 && fx.calls == 200 && used >= 200,
          "%s %s: a batch of 200 is counted (execs %u, fix-ups %u)", t->name, bk_name[bk],
          b->execs, fx.calls);
    CHECK(b->by_verdict[UAM_FUZZ_OK] == 200,
          "%s: the fix-up made every mutation start with 'A' (%u ok)", t->name, b->by_verdict[UAM_FUZZ_OK]);
    size_t np, ne;
    const uam_fuzz_count *paths = uam_fuzz_campaign_batch_paths(c, &np);
    uint32_t runs = 0;
    for (size_t i = 0; i < np; i++)
        runs += paths[i].n;
    const uam_fuzz_count *edges = uam_fuzz_campaign_batch_edges(c, &ne);
    CHECK(np >= 1 && runs == 200 && ne >= 1 && edges[0].n >= 1 && edges[0].key < MAP_SIZE,
          "%s: runs per path (%zu paths) and per bucket (%zu)", t->name, np, ne);
    /* Every mutation an oracle crash: counted each time, reported only while novel. */
    fx.first = 'O';
    uint32_t rep2;
    run_batch(f, c, 100, 7, 0, &rep2);
    b = uam_fuzz_campaign_batch(c);
    CHECK(b->by_verdict[UAM_FUZZ_CRASH_ORACLE] == 100 && rep2 == 0,
          "%s: a crash seen before is counted (%u), not reported (%u)", t->name,
          b->by_verdict[UAM_FUZZ_CRASH_ORACLE], rep2);
    /* Timeouts: reported up to the cap. */
    fx.first = 'H';
    uam_fuzz_campaign_set_hang_cap(c, 3);
    run_batch(f, c, 10, 7, 0, &rep2);
    CHECK(uam_fuzz_campaign_batch(c)->by_verdict[UAM_FUZZ_TIMEOUT] == 10 && rep2 == 3,
          "%s: 10 timeouts, 3 reported (%u)", t->name, rep2);
    uam_fuzz_campaign_destroy(c);
    uam_fuzz_destroy(f);
    tm_free(m);

    /* The same seed in a fresh campaign: the same batch. */
    uint32_t again[2];
    for (int k = 0; k < 2; k++) {
        m = machine_for(t, bk);
        f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT);
        c = uam_fuzz_campaign_create(f);
        uam_fuzz_boot(f, &r);
        uam_mutator_set_max_size(uam_fuzz_campaign_mutator(c), 64);
        uam_mutator_corpus_put(uam_fuzz_campaign_mutator(c), 1, (const uint8_t *)"AAAA", 4);
        run_batch(f, c, 200, 99, 0, &again[k]);
        uam_fuzz_campaign_destroy(c);
        uam_fuzz_destroy(f);
        tm_free(m);
    }
    CHECK(again[0] == again[1] && again[0] > 0, "%s %s: a batch is reproducible (%u, %u reports)",
          t->name, bk_name[bk], again[0], again[1]);
}

/* ---- stages: input-to-state and trimming in the campaign engine -------------- */

/* Run the stage that was begun to its end: its runs, and the inputs worth reporting. */
static uint32_t run_stage(uam_fuzz *f, uam_fuzz_campaign *c, unsigned *crashes)
{
    const uint8_t *d;
    size_t len;
    uint32_t runs = 0;
    *crashes = 0;
    while (uam_fuzz_campaign_batch_next(c, &d, &len)) {
        uam_fuzz_result r;
        uam_fuzz_judgement j;
        CHECK(uam_fuzz_run_one(f, d, len, &r) == UAM_OK, "stage run");
        CHECK(uam_fuzz_campaign_batch_judge(c, r.verdict, r.detail, r.group, &j) == UAM_OK, "stage judge");
        *crashes += j.report && j.novel_crash;
        runs++;
        if (runs > 100000)
            break;
    }
    return runs;
}

static size_t cut_tail(void *ctx, uint8_t *data, size_t len, size_t cap)
{
    (void)cap;
    unsigned *calls = ctx;
    ++*calls;
    data[len - 1] = '$';   /* a fix-up that marks what it saw */
    return len;
}

static void test_stages(const target *t, backend bk)
{
    uam_machine *m = machine_for(t, bk);
    uam_fuzz *f = harness_for(m, t, NULL, 0, UAM_FUZZ_EXC_DEFAULT);
    uam_fuzz_campaign *c = uam_fuzz_campaign_create(f);
    uam_fuzz_result r;
    uam_fuzz_boot(f, &r);
    uam_mutator *mut = uam_fuzz_campaign_mutator(c);
    uam_mutator_set_max_size(mut, 64);
    uam_mutator_corpus_put(mut, 1, (const uint8_t *)"AAAA", 4);
    uam_mutator_corpus_put(mut, 2, (const uint8_t *)"AAAAAAAAAAAAAAAA", 16);
    uam_mutator_corpus_put(mut, 3, (const uint8_t *)"AAA", 3);
    uam_mutator_corpus_put(mut, 4, (const uint8_t *)"B", 1);
    unsigned crashes;

    /* Input-to-state needs compare logging; bad requests are refused. */
    CHECK(uam_fuzz_campaign_i2s_begin(c, 1, 64, 0) == UAM_ERR_INVALID
          && !uam_fuzz_campaign_batch_next(c, &(const uint8_t *){ 0 }, &(size_t){ 0 }),
          "%s: i2s without compare logging is refused", t->name);
    CHECK(uam_fuzz_set_cmp(f, UAM_FUZZ_CMP_LOG) == UAM_OK, "compare logging on");
    CHECK(uam_fuzz_campaign_i2s_begin(c, 9, 64, 0) == UAM_ERR_INVALID
          && uam_fuzz_campaign_i2s_begin(c, 1, 0, 0) == UAM_ERR_INVALID
          && uam_fuzz_campaign_i2s_begin(c, 1, UAM_FUZZ_I2S_MAX + 1, 0) == UAM_ERR_INVALID
          && uam_fuzz_campaign_trim_begin(c, 9, 64, 0) == UAM_ERR_INVALID
          && uam_fuzz_campaign_trim_begin(c, 1, 0, 0) == UAM_ERR_INVALID, "bad stages refused");

    /* "AAAA": the target compares its first byte with five keys; each key written over
     * each 'A' is a candidate, and the ones at offset 0 are the planted bugs. */
    CHECK(uam_fuzz_campaign_i2s_begin(c, 1, 256, 0) == UAM_OK, "i2s begin");
    uint32_t runs = run_stage(f, c, &crashes);
    const uam_fuzz_i2s *is = uam_fuzz_campaign_i2s(c);
    const uam_fuzz_batch *b = uam_fuzz_campaign_batch(c);
    CHECK(is->compares >= 5 && is->candidates >= 20 && is->candidates <= 60
          && runs == is->candidates + 1 && b->execs == runs && b->left == 0,
          "%s %s: i2s: 5 keys at 4 places, and their neighbours where the compare orders "
          "(%u compares, %u candidates, %u runs)", t->name, bk_name[bk], is->compares,
          is->candidates, runs);
    CHECK(b->by_verdict[UAM_FUZZ_CRASH_FAULT] >= 1 && b->by_verdict[UAM_FUZZ_CRASH_ORACLE] == 1
          && b->by_verdict[UAM_FUZZ_TIMEOUT] >= 1 && crashes >= 2,
          "%s %s: i2s reaches the planted bugs (%u fault, %u oracle, %u timeout, %u novel)",
          t->name, bk_name[bk], b->by_verdict[UAM_FUZZ_CRASH_FAULT],
          b->by_verdict[UAM_FUZZ_CRASH_ORACLE], b->by_verdict[UAM_FUZZ_TIMEOUT], crashes);
    /* the same stage again: the same runs, nothing novel */
    CHECK(uam_fuzz_campaign_i2s_begin(c, 1, 256, 0) == UAM_OK, "i2s again");
    CHECK(run_stage(f, c, &crashes) == runs && crashes == 0, "%s: i2s again: nothing novel", t->name);
    /* the limit; a stage's inputs go through the fix-up, the entry's own run does not */
    unsigned calls = 0;
    uam_fuzz_set_fixup(f, cut_tail, &calls);
    CHECK(uam_fuzz_campaign_i2s_begin(c, 1, 3, 0) == UAM_OK, "i2s with a limit");
    CHECK(run_stage(f, c, &crashes) == 4 && calls == 3 && uam_fuzz_campaign_i2s(c)->candidates == 3
          && uam_fuzz_campaign_batch(c)->data[3] == '$', "%s: the limit, and the fix-up on "
          "candidates only (%u calls)", t->name, calls);
    uam_fuzz_set_fixup(f, NULL, NULL);
    /* an entry that crashes still has its compares */
    CHECK(uam_fuzz_campaign_i2s_begin(c, 4, 256, 0) == UAM_OK, "i2s of a crashing entry");
    runs = run_stage(f, c, &crashes);
    CHECK(runs >= 1 && uam_fuzz_campaign_batch(c)->by_verdict[UAM_FUZZ_CRASH_FAULT] >= 1,
          "%s: a crashing entry runs (%u runs)", t->name, runs);

    /* Trimming: only the first byte matters to the target, so every 4-byte chunk after
     * the first goes: 16 -> 4 bytes in three cuts. */
    CHECK(uam_fuzz_campaign_trim_begin(c, 2, 64, 0) == UAM_OK, "trim begin");
    runs = run_stage(f, c, &crashes);
    const uam_fuzz_trim *tr = uam_fuzz_campaign_trim(c);
    CHECK(tr->ran && tr->len == 4 && tr->removed == 12 && !memcmp(tr->data, "AAAA", 4) && runs == 4
          && tr->insns > 0, "%s %s: trim: 16 -> 4 bytes in 3 cuts (len %zu, %u runs)", t->name,
          bk_name[bk], tr->len, runs);
    uam_fuzz_judgement j;
    uam_fuzz_run_one(f, tr->data, tr->len, &r);
    uam_fuzz_campaign_judge(c, r.verdict, r.detail, 0, &j);
    CHECK(j.path == tr->path && r.insns == tr->insns, "%s: the trimmed entry runs on the entry's "
          "path, in the instructions said", t->name);
    CHECK(uam_fuzz_campaign_trim_begin(c, 2, 1, 0) == UAM_OK, "trim with one probe");
    CHECK(run_stage(f, c, &crashes) == 2 && uam_fuzz_campaign_trim(c)->len == 12,
          "%s: one probe, one cut", t->name);
    CHECK(uam_fuzz_campaign_trim_begin(c, 3, 64, 0) == UAM_OK, "trim of a short entry");
    CHECK(run_stage(f, c, &crashes) == 1 && uam_fuzz_campaign_trim(c)->len == 3
          && uam_fuzz_campaign_trim(c)->removed == 0, "%s: under 5 bytes nothing is cut", t->name);
    CHECK(uam_fuzz_campaign_trim_begin(c, 4, 64, 0) == UAM_OK, "trim of a crashing entry");
    CHECK(run_stage(f, c, &crashes) == 1 && !uam_fuzz_campaign_trim(c)->ran
          && uam_fuzz_campaign_trim(c)->len == 1, "%s: a crashing entry is not trimmed", t->name);
    /* a cut that changes the path does not stay: a fix-up that makes cut inputs crash */
    fix_log fx = { .first = 'O' };
    uam_fuzz_set_fixup(f, force_first, &fx);
    CHECK(uam_fuzz_campaign_trim_begin(c, 2, 64, 0) == UAM_OK, "trim against a changing path");
    runs = run_stage(f, c, &crashes);
    CHECK(runs == 4 && uam_fuzz_campaign_trim(c)->len == 16 && uam_fuzz_campaign_trim(c)->removed == 0
          && !memcmp(uam_fuzz_campaign_trim(c)->data, "AAAAAAAAAAAAAAAA", 16),
          "%s: cuts that change the path are dropped (%u runs, len %zu)", t->name, runs,
          uam_fuzz_campaign_trim(c)->len);
    /* a batch of mutations after a stage is a batch of mutations */
    uam_fuzz_set_fixup(f, NULL, NULL);
    uint32_t rep;
    run_batch(f, c, 50, 3, 0, &rep);
    CHECK(uam_fuzz_campaign_batch(c)->execs == 50, "%s: havoc after a stage", t->name);

    uam_fuzz_campaign_destroy(c);
    uam_fuzz_destroy(f);
    tm_free(m);
}

/* ---- what a restore keeps of translations ---------------------------------- */

/* A restore before every input keeps the processor's translations (translated code's
 * links, the data-TLB) when nothing can have changed them: xlate_gen stays where it was,
 * and the runs are what they were. */
static void test_restore_keeps(const target *t)
{
    uam_machine *m = machine_for(t, BK_JIT);
    uam_fuzz *f = harness_for(m, t, &t->end, 1, UAM_FUZZ_EXC_ALL);
    uam_fuzz_result r, first;
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "%s: keeps: boot", t->name);
    CHECK(uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &first) == UAM_OK, "run");
    const uint32_t gen = uam_machine_cpu(m, 0)->xlate_gen;
    CHECK(!uam_machine_cpu(m, 0)->xlate_tables, "%s: nothing translated through tables in memory", t->name);
    uint64_t chained = 0;
    for (int k = 0; k < 4; k++) {
        const uint64_t c0 = uam_machine_exec(m, 0)->stats.blocks_chained;
        CHECK(uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r) == UAM_OK, "run");
        CHECK(r.verdict == first.verdict && r.insns == first.insns && r.pc == first.pc,
              "%s: run %d is the first run again", t->name, k);
        if (k && t->end != t->begin)
            CHECK(uam_machine_exec(m, 0)->stats.blocks_chained - c0 >= chained,
                  "%s: links survive the restore "
                  "(%llu blocks chained, %llu the run before)", t->name,
                  (unsigned long long)(uam_machine_exec(m, 0)->stats.blocks_chained - c0),
                  (unsigned long long)chained);
        chained = uam_machine_exec(m, 0)->stats.blocks_chained - c0;
    }
    EQ64(uam_machine_cpu(m, 0)->xlate_gen, gen, "xlate_gen unmoved by restores");
    /* a crash in between (an exception: the privilege and the registers move) and the
     * same input again */
    CHECK(uam_fuzz_run_one(f, (const uint8_t *)"B", 1, &r) == UAM_OK
          && r.verdict == UAM_FUZZ_CRASH_FAULT, "%s: keeps: the fault", t->name);
    CHECK(uam_fuzz_run_one(f, (const uint8_t *)"AA", 2, &r) == UAM_OK
          && r.verdict == first.verdict && r.insns == first.insns, "%s: the same after a crash",
          t->name);
    uam_fuzz_destroy(f);
    tm_free(m);
}

/*
 * Page tables in guest memory: ARMv7 with the MMU on, one section table. Virtual
 * 0x00100000 maps to physical 0x00100000 (which holds 0xAA); an input 'R' rewrites that
 * entry to physical 0x00200000 (0xBB) with no TLB operation and reads through it. The
 * restore puts the table back, so the next input must read 0xAA again: a translation
 * cached from the rewritten table (the data-TLB's, a linked block's) must not survive it.
 * Reading 0xBB ends at the crash pc.
 */
static void test_restore_tables(backend bk)
{
    uint32_t w[64];
    unsigned i = 0;
    w[i++] = 0xE3A00801u;                         /* mov r0, #0x10000 (the table) */
    w[i++] = 0xE3A01B03u;                         /* mov r1, #0xC00 (AP = 3) */
    w[i++] = 0xE3811002u;                         /* orr r1, r1, #2 (a section) */
    w[i++] = 0xE5801000u;                         /* str r1, [r0]: 0x000xxxxx -> 0 */
    w[i++] = 0xE3812601u;                         /* orr r2, r1, #0x100000 */
    w[i++] = 0xE5802004u;                         /* str r2, [r0, #4]: 0x001xxxxx -> 0x00100000 */
    w[i++] = 0xE3A03601u;                         /* mov r3, #0x100000 */
    w[i++] = 0xE3A020AAu;                         /* mov r2, #0xAA */
    w[i++] = 0xE5C32000u;                         /* strb r2, [r3] */
    w[i++] = 0xE3A03602u;                         /* mov r3, #0x200000 */
    w[i++] = 0xE3A020BBu;                         /* mov r2, #0xBB */
    w[i++] = 0xE5C32000u;                         /* strb r2, [r3] */
    w[i++] = 0xE3E02000u;                         /* mvn r2, #0 */
    w[i++] = 0xEE032F10u;                         /* mcr p15, 0, r2, c3, c0, 0 (DACR: managers) */
    w[i++] = 0xE3A02000u;                         /* mov r2, #0 */
    w[i++] = 0xEE022F50u;                         /* mcr p15, 0, r2, c2, c0, 2 (TTBCR) */
    w[i++] = 0xEE020F10u;                         /* mcr p15, 0, r0, c2, c0, 0 (TTBR0) */
    w[i++] = 0xEE112F10u;                         /* mrc p15, 0, r2, c1, c0, 0 */
    w[i++] = 0xE3822001u;                         /* orr r2, r2, #1 */
    w[i++] = 0xEE012F10u;                         /* mcr p15, 0, r2, c1, c0, 0 (SCTLR.M) */
    const unsigned b = i;
    w[i++] = 0xE3A03902u;                         /* BEGIN: mov r3, #0x8000 */
    w[i++] = 0xE5D37000u;                         /* ldrb r7, [r3] */
    w[i++] = 0xE3570052u;                         /* cmp r7, #'R' */
    w[i] = ARM_B(0x1A000000u, i, i + 6); i++;     /* bne read */
    w[i++] = 0xE3A00801u;                         /* mov r0, #0x10000 */
    w[i++] = 0xE3A01B03u;                         /* mov r1, #0xC00 */
    w[i++] = 0xE3811002u;                         /* orr r1, r1, #2 */
    w[i++] = 0xE3811602u;                         /* orr r1, r1, #0x200000 */
    w[i++] = 0xE5801004u;                         /* str r1, [r0, #4]: 0x001xxxxx -> 0x00200000 */
    w[i++] = 0xE3A03601u;                         /* read: mov r3, #0x100000 */
    w[i++] = 0xE5D30000u;                         /* ldrb r0, [r3] */
    w[i++] = 0xE35000AAu;                         /* cmp r0, #0xAA */
    w[i] = ARM_B(0x1A000000u, i, i + 2); i++;     /* bne crash */
    const unsigned end = i;
    w[i] = ARM_B(0xEA000000u, i, b); i++;         /* END: b BEGIN */
    const uint64_t crash = 0x1000 + 4 * i;
    w[i++] = 0xEAFFFFFEu;                         /* crash: b . */

    uam_machine *m = tm_new(&uam_isa_arm);
    CHECK(m, "machine init");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 4 << 20) == UAM_OK, "map ram");
    for (unsigned k = 0; k < i; k++) {
        const uint8_t bytes[4] = { (uint8_t)w[k], (uint8_t)(w[k] >> 8), (uint8_t)(w[k] >> 16),
                                   (uint8_t)(w[k] >> 24) };
        uam_bus_load_bytes(uam_machine_bus(m), 0x1000 + 4 * k, bytes, 4);
    }
    tm_seal_at(m, 0x1000);
    if (bk != BK_INTERP)
        CHECK(uam_machine_set_jit(m, true), "jit");
    uam_machine_set_chain(m, bk == BK_JIT);
    const uint64_t end_pc = 0x1000 + 4 * end;
    uam_fuzz_config cfg = { .begin_pc = 0x1000 + 4 * b, .end_pcs = &end_pc, .n_end_pcs = 1,
                            .iter_insns = 20000, .boot_insns = 100000, .crash_exc = UAM_FUZZ_EXC_ALL,
                            .crash_pcs = &crash, .n_crash_pcs = 1, .map_size = MAP_SIZE };
    char err[256];
    uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
    CHECK(f != NULL, "tables: create: %s", err);
    CHECK(uam_fuzz_set_block_coverage(f) == UAM_OK, "coverage");
    CHECK(uam_fuzz_select_route(f, "mem:0x8000,len=0x7ffc,max=64", err, sizeof(err)) == UAM_OK,
          "route: %s", err);
    uam_fuzz_result r;
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "tables/%s: boot (stop %d at 0x%llx)", bk_name[bk],
          (int)r.stop, (unsigned long long)uam_machine_cpu(m, 0)->pc);
    static const char seq[] = "xRxxRRx";
    for (unsigned k = 0; seq[k]; k++) {
        CHECK(uam_fuzz_run_one(f, (const uint8_t *)&seq[k], 1, &r) == UAM_OK, "run");
        const uam_fuzz_verdict want = seq[k] == 'R' ? UAM_FUZZ_CRASH_ORACLE : UAM_FUZZ_OK;
        CHECK(r.verdict == want, "tables/%s: input %u ('%c') reads through the %s table "
              "(verdict %d)", bk_name[bk], k, seq[k], seq[k] == 'R' ? "rewritten" : "snapshot's",
              (int)r.verdict);
    }
    uam_fuzz_destroy(f);
    tm_free(m);
}

/* ------------------------------------------------------------------------ */
/* Disks and other host state                                                */
/* ------------------------------------------------------------------------ */

/* A 64 KiB image whose every byte is its sector number. */
static void disk_file(char *path)
{
    static uint8_t img[65536];
    for (size_t k = 0; k < sizeof(img); k++)
        img[k] = (uint8_t)(k / 512);
    int fd = mkstemp(path);
    CHECK(fd >= 0 && write(fd, img, sizeof(img)) == (ssize_t)sizeof(img), "disk image");
    if (fd >= 0)
        close(fd);
}

typedef struct disk_route {
    uam_blockdev *bd;
    uint8_t       seen[8];   /* sector 5's first byte, as each iteration found it */
    unsigned      n;
} disk_route;

/* Look at the disk, then write the input over sector 5: the next iteration must find
 * it as the first one did. */
static uam_status disk_deliver(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)m;
    disk_route *d = ctx;
    uint8_t sec[512] = { 0 };
    CHECK(uam_blockdev_read(d->bd, 5, sec, 1) == UAM_OK, "route: read the disk");
    if (d->n < sizeof(d->seen))
        d->seen[d->n++] = sec[0];
    memcpy(sec, data, len < sizeof(sec) ? len : sizeof(sec));
    CHECK(uam_blockdev_write(d->bd, 5, sec, 1) == UAM_OK, "route: write the disk");
    return UAM_OK;
}

static void test_disks(const target *t)
{
    /* A disk written through to its file: the harness will not start. */
    char path[] = "/tmp/uam-test-fuzz-disk-XXXXXX";
    disk_file(path);
    uam_machine *m = machine_open_for(t);
    uam_board_option rw[] = { { "disk", path }, { "disk-mode", "rw" } };
    uam_board_config bc = { .options = rw, .n_options = 2 };
    uam_blockdev *bd = NULL;
    CHECK(uam_board_open_disk(m, &bc, "disk", 512, &bd) == UAM_OK && bd, "open the disk rw");
    CHECK(bd && uam_backend_store_mode(&bd->backend) == UAM_STORE_PERSISTENT, "a persistent store");
    EQ64(uam_machine_n_unrestorable(m), 0, "opened, the store notes nothing yet");
    uam_device *ahci = uam_ahci_create(m, "ahci", 1, 0xFFFE, 1, 0);
    CHECK(ahci && uam_ahci_attach(ahci, 0, bd, false) == UAM_OK, "attach the rw disk");
    EQ64(uam_machine_n_unrestorable(m), 1, "taken by a device, it notes the machine itself");
    CHECK(bd && uam_backend_taker(&bd->backend) == &ahci->brick, "the controller took it");
    machine_ready(m, t, BK_INTERP);
    uam_fuzz_config cfg = { .begin_pc = t->begin, .iter_insns = 20000, .boot_insns = 100000,
                            .map_size = MAP_SIZE };
    char err[512];
    CHECK(uam_fuzz_create(m, &cfg, err, sizeof(err)) == NULL, "a write-through disk is refused");
    CHECK(strstr(err, "/disk (blockdev-file)") && strstr(err, "main/ahci")
          && strstr(err, "open it volatile") && !strchr(err, '\n'),
          "one line naming the store, its taker and the remedy: %s", err);
    tm_free(m);   /* the disk with it */

    /* The same disk opened volatile, the default: in the snapshot, so every input sees the disk the
     * boot left. */
    m = machine_open_for(t);
    uam_board_option vol[] = { { "disk", path } };
    bc = (uam_board_config){ .options = vol, .n_options = 1 };
    bd = NULL;
    CHECK(uam_board_open_disk(m, &bc, "disk", 512, &bd) == UAM_OK && bd, "open the disk volatile");
    EQ64(uam_machine_n_unrestorable(m), 0, "a volatile disk is not noted");
    ahci = uam_ahci_create(m, "ahci", 1, 0xFFFE, 1, 0);
    CHECK(ahci != NULL, "create the device");
    CHECK(uam_ahci_attach(ahci, 0, bd, false) == UAM_OK, "attach");
    machine_ready(m, t, BK_INTERP);
    uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));

    CHECK(f != NULL, "volatile disk accepted: %s", err);
    disk_route d = { .bd = bd };
    if (f) {
        CHECK(uam_fuzz_add_route(f, "disk", disk_deliver, &d) == UAM_OK, "route");
        CHECK(uam_fuzz_select_route(f, "disk", err, sizeof(err)) == UAM_OK, "select: %s", err);
        uam_fuzz_result r;
        CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "%s: disks: boot", t->name);
        static const char *const in[] = { "P", "Q", "R", "S" };
        for (unsigned i = 0; i < UAM_ARRAY_LEN(in); i++)
            CHECK(uam_fuzz_run_one(f, (const uint8_t *)in[i], 1, &r) == UAM_OK, "run %u", i);
        EQ64(d.n, UAM_ARRAY_LEN(in), "every input was delivered");
        for (unsigned i = 0; i < d.n; i++)
            CHECK(d.seen[i] == 5, "%s: input %u saw the disk as the first did (0x%02x)", t->name, i,
                  d.seen[i]);
        uam_fuzz_destroy(f);
    }
    tm_free(m);   /* the disk with it */
    unlink(path);
}

/* ---- which hart ended it (REDESIGN 26.1) --------------------------------- */

/*
 * Two RV32 harts. Hart 0, the harness's, is past BEGIN in a loop of its own; hart 1 waits
 * for the input, whose first word is where it goes: a stub that ends the run in one way. The
 * verdict's detail is the crash's identity, so it has to be hart 1's pc however the run
 * ended, not where hart 0 happened to stand. The input's second word sends hart 0 to sleep
 * (the deadlock, which no one hart ends).
 */
enum {
    WH_HART0 = 0x1000, WH_HART1 = 0x2000, WH_DEV = 0x40000000, WH_NOWHERE = 0x50000000,
    WH_LOOP = 0x3000,    /* a fetch fault whose handler cannot be fetched */
    WH_EXIT = 0x3100,    /* a store to the exit register: the status is the detail */
    WH_UNMAPPED = 0x3200, /* an access the machine refuses (uam_machine_stop_at_fault) */
    WH_HOOK = 0x3300,    /* a pc hook that is not the harness's */
    WH_EXC = 0x3400,     /* an exception observer that is not the harness's */
    WH_GUARD = 0x3500,   /* a guarded access */
    WH_RETURN = 0x3600,  /* a return to where no call returns */
    WH_CRASH = 0x3700,   /* a crash pc */
    WH_LOAD = 0x3800,    /* a crashing exception */
    WH_IRQ = 0x3900,     /* an interrupt */
    WH_VECTOR = 0x3A00,  /* ... whose handler is here */
    WH_SPIN = 0x3B00,    /* the budget runs out */
    WH_SLEEP = 0x3C00,   /* a wait, hart 0 running on or (second word) asleep too */
    WH_BLOCK = 0x9000,   /* the guarded word */
};

typedef struct wh_dev {
    uam_device   dev;
    uam_machine *m;
} wh_dev;

static uam_status wh_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size;
    *val = 0;
    return UAM_OK;
}

/* 0: exit with the value; 4: the access is refused, the run stops at it; 8: hart 1's
 * external interrupt. */
static uam_status wh_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    wh_dev *w = UAM_CONTAINER_OF(d, wh_dev, dev);
    (void)size;
    if (off == 0)
        uam_machine_stop(w->m, (int64_t)val);
    if (off == 4) {
        uam_machine_stop_at_fault(w->m, UAM_STOP_UNMAPPED);
        return UAM_ERR_FAULT;
    }
    if (off == 8)
        uam_cpu_irq_sink(uam_machine_hart(w->m, 1), UAM_RV_IRQ_MEI, 1);
    return UAM_OK;
}

static const uam_device_ops wh_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-ends", .flags = UAM_BRICK_STATELESS },
    .read = wh_read, .write = wh_write,
};

static uam_hook_action wh_pc_stop(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx; (void)cpu; (void)pc;
    return UAM_HOOK_STOP;
}
static uam_hook_action wh_exc_stop(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    (void)ctx; (void)cpu;
    return e->kind == UAM_EXC_TRAP ? UAM_HOOK_STOP : UAM_HOOK_CONTINUE;
}
static uam_hook_action wh_irq_stop(void *ctx, uam_cpu *cpu, const uam_interrupt *irq)
{
    (void)ctx; (void)cpu; (void)irq;
    return UAM_HOOK_STOP;
}

static void wh_code(uam_machine *m, uint64_t at, const uint32_t *w, unsigned n)
{
    for (unsigned i = 0; i < n; i++) {
        const uint8_t b[4] = { (uint8_t)w[i], (uint8_t)(w[i] >> 8), (uint8_t)(w[i] >> 16),
                               (uint8_t)(w[i] >> 24) };
        uam_bus_load_bytes(uam_machine_bus(m), at + 4 * i, b, 4);
    }
}

/* The two harts' program, hart 1's stubs with it, in machine m. */
static void wh_program(uam_machine *m)
{
    enum { T0 = 5, T1 = 6, T2 = 7, S0 = 8, T3 = 28 };
#define WH_SW(rs2, off, rs1) ((uint32_t)(rs2) << 20 | (rs1) << 15 | 2u << 12 | (uint32_t)(off) << 7 | 0x23)
#define WH_JR(rs1)           ((uint32_t)(rs1) << 15 | 0x67)
#define WH_CSRW(csr, rs1)    ((uint32_t)(csr) << 20 | (rs1) << 15 | 1u << 12 | 0x73)
#define WH_CODE(at, ...) do {                                              \
        const uint32_t c_[] = { __VA_ARGS__ };                             \
        wh_code(m, at, c_, UAM_ARRAY_LEN(c_));                             \
    } while (0)
    WH_CODE(WH_HART0, RV_LUI(T1, 0x8), RV_ADDI(S0, S0, 1), RV_LW(T0, 4, T1), rv_b(0, T0, 0, -8),
            0x10500073u /* wfi */, rv_jal(0, -4));
    WH_CODE(WH_HART1, RV_LUI(T1, 0x8), RV_LUI(T2, WH_DEV >> 12), RV_LW(T3, 0, T1),
            rv_b(0, T3, 0, -4), WH_JR(T3) /* no return: t0 would be a link register */);
    WH_CODE(WH_LOOP, RV_LUI(T0, WH_NOWHERE >> 12), WH_CSRW(0x305, T0), WH_JR(T0));
    WH_CODE(WH_EXIT, RV_ADDI(T0, 0, 3), WH_SW(T0, 0, T2), rv_jal(0, 0));
    WH_CODE(WH_UNMAPPED, WH_SW(T0, 4, T2), rv_jal(0, 0));
    WH_CODE(WH_HOOK, rv_jal(0, 0));
    WH_CODE(WH_EXC, 0x00000073u /* ecall */, rv_jal(0, 0));
    WH_CODE(WH_GUARD, RV_LUI(T0, WH_BLOCK >> 12), RV_LW(T0, 0, T0), rv_jal(0, 0));
    WH_CODE(WH_RETURN, RV_LUI(1, 0x4), WH_JR(1));
    WH_CODE(0x4000, rv_jal(0, 0));
    WH_CODE(WH_CRASH, rv_jal(0, 0));
    WH_CODE(WH_LOAD, RV_LUI(T0, WH_NOWHERE >> 12), RV_LW(T0, 0, T0), rv_jal(0, 0));
    WH_CODE(WH_IRQ, RV_LUI(T0, 0x4), RV_ADDI(T0, T0, WH_VECTOR - 0x4000), WH_CSRW(0x305, T0),
            RV_LUI(T0, 0x1), RV_ADDI(T0, T0, -0x800), WH_CSRW(0x304, T0) /* mie.MEIE */,
            RV_ADDI(T0, 0, 8), WH_CSRW(0x300, T0) /* mstatus.MIE */, WH_SW(T0, 8, T2),
            rv_jal(0, 0));
    WH_CODE(WH_VECTOR, rv_jal(0, 0));
    WH_CODE(WH_SPIN, rv_jal(0, 0));
    WH_CODE(WH_SLEEP, 0x10500073u, rv_jal(0, -4));
}

typedef struct wh_case {
    const char      *what;
    uint32_t         to, sleep;
    unsigned         exc;        /* the harness's crash classes */
    uint64_t         irqs;       /* ... and lines */
    uam_fuzz_verdict verdict;
    uam_stop_reason  stop;
    uint64_t         detail, pc;
} wh_case;

#define WH_H0 1   /* .pc: somewhere in hart 0's loop */

static const wh_case wh_cases[] = {
    { "a fault loop", WH_LOOP, 0, 0, 0, UAM_FUZZ_CRASH_FAULT, UAM_STOP_FAULT_LOOP,
      WH_NOWHERE, WH_NOWHERE },
    { "an exit from a device", WH_EXIT, 0, 0, 0, UAM_FUZZ_CRASH_ORACLE, UAM_STOP_REQUEST,
      3, WH_EXIT + 8 },
    { "a refused access", WH_UNMAPPED, 0, 0, 0, UAM_FUZZ_CRASH_ORACLE, UAM_STOP_UNMAPPED,
      WH_UNMAPPED, WH_UNMAPPED },
    { "another's pc hook", WH_HOOK, 0, 0, 0, UAM_FUZZ_CRASH_ORACLE, UAM_STOP_HOOK,
      WH_HOOK, WH_HOOK },
    { "another's exception observer", WH_EXC, 0, 0, 0, UAM_FUZZ_CRASH_ORACLE,
      UAM_STOP_EXC_HOOK, WH_EXC, WH_EXC },
    { "another's interrupt observer", WH_IRQ, 0, 0, 0, UAM_FUZZ_CRASH_ORACLE,
      UAM_STOP_IRQ_HOOK, WH_VECTOR, WH_VECTOR },
    { "a guard", WH_GUARD, 0, 0, 0, UAM_FUZZ_CRASH_GUARD, UAM_STOP_GUARD,
      WH_GUARD + 4, WH_GUARD + 4 },
    { "the return guard", WH_RETURN, 0, 0, 0, UAM_FUZZ_CRASH_GUARD, UAM_STOP_GUARD,
      WH_RETURN + 4, 0x4000 },
    { "a crash pc", WH_CRASH, 0, 0, 0, UAM_FUZZ_CRASH_ORACLE, UAM_STOP_HOOK,
      WH_CRASH, WH_CRASH },
    { "a crashing exception", WH_LOAD, 0, UAM_FUZZ_EXC_DEFAULT, 0, UAM_FUZZ_CRASH_FAULT,
      UAM_STOP_EXC_HOOK, WH_LOAD + 4, WH_LOAD + 4 },
    { "a crashing interrupt", WH_IRQ, 0, 0, 1u << UAM_RV_IRQ_MEI, UAM_FUZZ_CRASH_ORACLE,
      UAM_STOP_IRQ_HOOK, 1u << UAM_RV_IRQ_MEI, WH_VECTOR },
    /* no one hart's: the harness's hart, as ever */
    { "the budget", WH_SPIN, 0, 0, 0, UAM_FUZZ_TIMEOUT, UAM_STOP_INSN_LIMIT, 0, WH_H0 },
    { "a hart asleep", WH_SLEEP, 0, 0, 0, UAM_FUZZ_TIMEOUT, UAM_STOP_INSN_LIMIT, 0, WH_H0 },
    { "a deadlock", WH_SLEEP, 1, 0, 0, UAM_FUZZ_HANG, UAM_STOP_DEADLOCK, UAM_STOP_DEADLOCK,
      WH_H0 },
};

static void test_which_hart(backend bk, bool cycles)
{
    for (size_t i = 0; i < UAM_ARRAY_LEN(wh_cases); i++) {
        const wh_case *c = &wh_cases[i];
        const char *on = cycles ? "cycles" : "instructions";
        uam_machine *m = tm_new(&uam_isa_rv32);
        CHECK(m && uam_machine_add_harts(m, &uam_isa_rv32, 1) == UAM_OK, "two harts");
        uam_hart *h1 = uam_machine_hart(m, 1);
        if (cycles)
            for (unsigned k = 0; k < 2; k++) {
                uam_clock *hc = uam_cycle_clock(m, k ? "hart1.clock" : "hart0.clock",
                                                uam_machine_clock(m), 1, 1);
                CHECK(hc && uam_hart_set_clock(uam_machine_hart(m, k), hc) == UAM_OK, "clock");
            }
        uam_hart_set_reset_pc(h1, WH_HART1);
        CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 16) == UAM_OK, "map ram");
        wh_dev *dev = (wh_dev *)uam_device_new(m, "ends", sizeof(*dev), &wh_ops);
        CHECK(dev && uam_space_map_device(uam_machine_space(m), &dev->dev, WH_DEV, 0x1000,
                                          NULL) == UAM_OK, "device");
        dev->m = m;
        wh_program(m);
        uam_machine_set_quantum(m, 100);
        machine_ready(m, &(target){ .base = WH_HART0 }, bk);

        /* what is not the harness's stands on hart 1 alone */
        if (c->to == WH_HOOK)
            uam_hart_add_pc_hook(h1, WH_HOOK, wh_pc_stop, NULL);
        if (c->to == WH_EXC)
            uam_hart_add_exc_hook(h1, wh_exc_stop, NULL);
        if (c->to == WH_IRQ && !c->irqs)
            uam_hart_add_irq_hook(h1, wh_irq_stop, NULL);
        char err[256] = "";
        if (c->to == WH_GUARD) {
            const uam_guard_spec g = { .addr = WH_BLOCK, .len = 4, .dir = UAM_GUARD_RW,
                                       .action = UAM_GUARD_STOP };
            uam_instrument *set = uam_guard_set_create(m, "guards", NULL);
            CHECK(set && uam_guard_add(set, &g, err, sizeof(err)) > 0, "guard: %s", err);
        }
        if (c->to == WH_RETURN) {
            uam_instrument *fr = uam_frames_create(m, "frames", NULL);
            CHECK(fr && uam_frames_guard(fr, true, UAM_GUARD_STOP) == UAM_OK, "return guard");
        }
        const uint64_t never = 0xFFF0, crash = WH_CRASH;
        uam_fuzz_config cfg = { .begin_pc = WH_HART0 + 4, .end_pcs = &never, .n_end_pcs = 1,
                                .crash_pcs = &crash, .n_crash_pcs = 1, .crash_exc = c->exc,
                                .crash_irq_lines = c->irqs, .iter_insns = 5000,
                                .boot_insns = 1000, .map_size = MAP_SIZE };
        uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
        CHECK(f, "create: %s", err);
        uam_fuzz_result r;
        CHECK(uam_fuzz_select_route(f, "mem:0x8000,max=8", err, sizeof(err)) == UAM_OK, "route: %s", err);
        CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "boot");
        const uint8_t in[8] = { (uint8_t)c->to, (uint8_t)(c->to >> 8), 0, 0, (uint8_t)c->sleep };
        for (int k = 0; k < 2; k++) {
            CHECK(uam_fuzz_run_one(f, in, sizeof(in), &r) == UAM_OK, "%s: run", c->what);
            CHECK(r.verdict == c->verdict && r.stop == c->stop && r.detail == c->detail,
                  "%s/%s: %s on hart 1: %s (%s), detail 0x%llx, expected %s, 0x%llx", bk_name[bk],
                  on, c->what, uam_fuzz_verdict_str(r.verdict), uam_stop_reason_str(r.stop),
                  (unsigned long long)r.detail, uam_fuzz_verdict_str(c->verdict),
                  (unsigned long long)c->detail);
            CHECK(r.hart == (c->pc == WH_H0 ? NULL : h1) && r.group == 0,
                  "%s/%s: %s on hart 1: its hart %s, group %u", bk_name[bk], on, c->what,
                  r.hart ? uam_brick_name(uam_hart_brick(r.hart)) : "none", r.group);
            CHECK(c->pc == WH_H0 ? r.pc >= WH_HART0 && r.pc < WH_HART0 + 0x18 : r.pc == c->pc,
                  "%s/%s: %s on hart 1: pc 0x%llx, expected 0x%llx", bk_name[bk], on, c->what,
                  (unsigned long long)r.pc, (unsigned long long)c->pc);
        }
        uam_fuzz_destroy(f);
        tm_free(m);
    }
}

/* A debug trap, which the AVR's BREAK raises: hart 1 of two. */
static void test_which_hart_debug(backend bk)
{
    static const uint8_t code0[] = { 0x00, 0x00, 0xFF, 0xCF };   /* nop; rjmp . */
    static const uint8_t code1[] = { 0x00, 0x00, 0x98, 0x95 };   /* nop; break */
    uam_machine *m = tm_new(&uam_isa_avr);
    CHECK(m && uam_machine_add_harts(m, &uam_isa_avr, 1) == UAM_OK, "two harts");
    for (unsigned k = 0; k < 2; k++)
        CHECK(uam_avr_configure(uam_machine_hart(m, k), &uam_avr_eplus_ref) == UAM_OK, "configure");
    uam_hart_set_reset_pc(uam_machine_hart(m, 1), 0x200);
    uam_bus *bus = uam_machine_bus(m);
    CHECK(uam_bus_map_ram(bus, "flash", 0, 0x10000) == UAM_OK
          && uam_bus_map_ram(bus, "data", UAM_AVR_DATA_BASE, 0x10000) == UAM_OK, "map");
    uam_bus_load_bytes(bus, 0x100, code0, sizeof(code0));
    uam_bus_load_bytes(bus, 0x200, code1, sizeof(code1));
    machine_ready(m, &(target){ .base = 0x100 }, bk);
    const uint64_t never = 0x800;
    uam_fuzz_config cfg = { .begin_pc = 0x102, .end_pcs = &never, .n_end_pcs = 1,
                            .iter_insns = 20000, .boot_insns = 1000, .map_size = MAP_SIZE };
    char err[256] = "";
    uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
    CHECK(f, "create: %s", err);
    uam_fuzz_add_route(f, "none", no_input, NULL);
    uam_fuzz_select_route(f, "none", NULL, 0);
    uam_fuzz_result r;
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK && r.pc == 0x102, "boot");
    CHECK(uam_fuzz_run_one(f, NULL, 0, &r) == UAM_OK, "run");
    CHECK(r.verdict == UAM_FUZZ_CRASH_ORACLE && r.stop == UAM_STOP_DEBUG && r.detail == 0x202
          && r.pc == 0x202 && r.hart == uam_machine_hart(m, 1), "%s: a debug trap on hart 1: %s (%s), detail 0x%llx, pc 0x%llx",
          bk_name[bk], uam_fuzz_verdict_str(r.verdict), uam_stop_reason_str(r.stop),
          (unsigned long long)r.detail, (unsigned long long)r.pc);
    uam_fuzz_destroy(f);
    tm_free(m);
}

/* Beside the machine under test a machine of two harts, the second in a fault loop: the
 * peer's pc, in its verdict's detail too, is that hart's. */
static void test_which_hart_peer(backend bk)
{
    uam_world *w = uam_world_new();
    uam_machine *a = uam_machine_new(w, "a"), *b = uam_machine_new(w, "b");
    CHECK(a && b && uam_machine_add_harts(a, &uam_isa_rv32, 1) == UAM_OK
          && uam_machine_add_harts(b, &uam_isa_rv32, 2) == UAM_OK, "two machines");
    uam_machine *ms[2] = { a, b };
    for (int k = 0; k < 2; k++) {
        CHECK(uam_bus_map_ram(uam_machine_bus(ms[k]), "ram", 0, 1 << 16) == UAM_OK, "map ram");
        wh_program(ms[k]);
        uam_machine_set_reset_pc(ms[k], WH_HART0);
    }
    uam_hart_set_reset_pc(uam_machine_hart(b, 1), WH_LOOP);
    CHECK(uam_world_seal(w) == UAM_OK, "seal");
    for (int k = 0; k < 2; k++) {
        if (bk != BK_INTERP)
            CHECK(uam_machine_set_jit(ms[k], true), "jit");
        uam_machine_set_chain(ms[k], bk == BK_JIT);
    }
    const uint64_t never = 0xFFF0;
    /* bounded in time, so that b, which nothing joins to a, has its turn */
    uam_fuzz_config cfg = { .begin_pc = WH_HART0 + 4, .end_pcs = &never, .n_end_pcs = 1,
                            .iter_insns = 1000000, .iter_time = uam_machine_world_span(a, 20000),
                            .boot_insns = 1000, .map_size = MAP_SIZE };
    char err[256] = "";
    uam_fuzz *f = uam_fuzz_create(a, &cfg, err, sizeof(err));
    CHECK(f, "create: %s", err);
    uam_fuzz_add_route(f, "none", no_input, NULL);
    uam_fuzz_select_route(f, "none", NULL, 0);
    uam_fuzz_result r;
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "boot");
    CHECK(uam_fuzz_run_one(f, NULL, 0, &r) == UAM_OK, "run");
    CHECK(r.verdict == UAM_FUZZ_CRASH_PEER && r.peer == 1 && r.peer_stop == UAM_STOP_FAULT_LOOP
          && r.peer_pc == WH_NOWHERE && !r.hart && r.group == 0
          && r.detail == UAM_FUZZ_PEER_DETAIL(1, UAM_STOP_FAULT_LOOP, WH_NOWHERE),
          "%s: a peer's fault loop on its hart 1: %s (%s), pc 0x%llx, detail 0x%llx", bk_name[bk],
          uam_fuzz_verdict_str(r.verdict), uam_stop_reason_str(r.peer_stop),
          (unsigned long long)r.peer_pc, (unsigned long long)r.detail);
    uam_fuzz_destroy(f);
    uam_world_free(w);
}

/* A FAULT guard hit on hart 0 (its fault no crash class: the guest's to handle) and then a
 * crash on hart 1: the verdict is hart 1's, and says nothing of hart 0's guard. On one hart
 * the guard stays with whatever crash follows. */
static void test_guard_text(backend bk)
{
    for (int second = 0; second < 2; second++) {
        uam_machine *m = tm_new(&uam_isa_rv32);
        CHECK(m && (!second || uam_machine_add_harts(m, &uam_isa_rv32, 1) == UAM_OK), "harts");
        CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 16) == UAM_OK, "map ram");
        /* hart 0: nop; the guarded load; its handler: a store tells hart 1, then a spin, or,
         * alone, an ecall. hart 1 waits for the word, and makes the call. */
        enum { T0 = 5, T1 = 6 };
        WH_CODE(0x100, RV_LUI(T0, 0x1), WH_CSRW(0x305, T0), RV_LUI(T1, WH_BLOCK >> 12),
                RV_LW(T1, 0, T1), rv_jal(0, 0));
        WH_CODE(0x1000, RV_LUI(T0, 0x8), WH_SW(T0, 0x10, T0),
                second ? rv_jal(0, 0) : 0x00000073u, rv_jal(0, 0));
        WH_CODE(0x200, RV_LUI(T0, 0x8), RV_LW(T1, 0x10, T0), rv_b(0, T1, 0, -4), 0x00000073u,
                rv_jal(0, 0));
        if (second)
            uam_hart_set_reset_pc(uam_machine_hart(m, 1), 0x200);
        machine_ready(m, &(target){ .base = 0x100 }, bk);
        const uam_guard_spec g = { .addr = WH_BLOCK, .len = 4, .dir = UAM_GUARD_RW,
                                   .action = UAM_GUARD_FAULT };
        char err[256] = "";
        uam_instrument *set = uam_guard_set_create(m, "guards", NULL);
        CHECK(set && uam_guard_add(set, &g, err, sizeof(err)) > 0, "guard: %s", err);
        const uint64_t never = 0xFFF0;
        uam_fuzz_config cfg = { .begin_pc = 0x108, .end_pcs = &never, .n_end_pcs = 1,
                                .crash_exc = UAM_FUZZ_EXC_TRAP, .iter_insns = 5000,
                                .boot_insns = 1000, .map_size = MAP_SIZE };
        uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
        CHECK(f, "create: %s", err);
        uam_fuzz_add_route(f, "none", no_input, NULL);
        uam_fuzz_select_route(f, "none", NULL, 0);
        uam_fuzz_result r;
        CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "boot");
        CHECK(uam_fuzz_run_one(f, NULL, 0, &r) == UAM_OK, "run");
        CHECK(r.verdict == UAM_FUZZ_CRASH_FAULT && r.hart == uam_machine_hart(m, (unsigned)second)
              && r.pc == (second ? 0x20Cu : 0x1008u) && r.guard_valid == !second,
              "%s: a guard on hart 0, a crash on hart %d: %s, pc 0x%llx, guard %d", bk_name[bk], second,
              uam_fuzz_verdict_str(r.verdict), (unsigned long long)r.pc, r.guard_valid);
        uam_fuzz_destroy(f);
        tm_free(m);
    }
}

/* The groups of a machine's harts: by ISA, the fuzz target's first, the others in the order
 * of their first harts. */
static void test_groups(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m && uam_machine_add_harts(m, &uam_isa_mips32, 2) == UAM_OK
          && uam_machine_add_harts(m, &uam_isa_rv32, 1) == UAM_OK
          && uam_machine_add_harts(m, &uam_isa_avr, 1) == UAM_OK, "five harts");
    CHECK(uam_avr_configure(uam_machine_hart(m, 4), &uam_avr_eplus_ref) == UAM_OK, "configure");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 16) == UAM_OK, "map ram");
    machine_ready(m, &(target){ .base = 0x100 }, BK_INTERP);
    static const unsigned want[2][5] = { { 0, 1, 1, 0, 2 }, { 1, 0, 0, 1, 2 } };
    for (int of = 0; of < 2; of++) {
        const uint64_t never = 0xFFF0;
        uam_fuzz_config cfg = { .begin_pc = 0x100, .end_pcs = &never, .n_end_pcs = 1,
                                .iter_insns = 100, .boot_insns = 1000, .map_size = MAP_SIZE,
                                .hart = uam_machine_hart(m, of ? 2 : 0) };
        char err[256] = "";
        uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
        CHECK(f, "create: %s", err);
        CHECK(uam_fuzz_ngroups(f) == 3, "three ISAs: %u groups", uam_fuzz_ngroups(f));
        for (unsigned i = 0; i < 5; i++)
            CHECK(uam_fuzz_group(f, uam_machine_hart(m, i)) == want[of][i],
                  "the target hart %d: hart %u in group %u, expected %u", of ? 2 : 0, i,
                  uam_fuzz_group(f, uam_machine_hart(m, i)), want[of][i]);
        uam_fuzz_destroy(f);
    }
    tm_free(m);
}

/* Two harts that reach one crash pc, as the input says which: of one ISA they are one group,
 * and the crash one identity; of two ISAs it is two crashes. By hart it is two either way,
 * shared one. (No coverage: the identity alone makes a crash novel.) */
static void test_one_pc(backend bk)
{
    enum { T0 = 5, T1 = 6, M0 = 8, M1 = 9, X = 0x300 };
    for (int k6 = 0; k6 < 6; k6++) {
        const int unlike = k6 & 1;
        const uam_group_by by = (uam_group_by)(k6 / 2);
        const bool two = by == UAM_GROUP_BY_HART || (by == UAM_GROUP_BY_ISA && unlike);
        uam_machine *m = tm_new(&uam_isa_rv32);
        CHECK(m && uam_machine_add_harts(m, unlike ? &uam_isa_mips32 : &uam_isa_rv32, 1) == UAM_OK,
              "harts");
        uam_hart *h1 = uam_machine_hart(m, 1);
        if (unlike)
            CHECK(uam_hart_set_big_endian(h1, false) == UAM_OK, "little-endian");
        CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 16) == UAM_OK, "map ram");
        WH_CODE(0x100, RV_LUI(T1, 0x8), RV_LW(T0, 0, T1), rv_b(0, T0, 0, -4), WH_JR(T0));
        if (unlike)   /* kuseg is physical memory from a reset on (ERL) */
            WH_CODE(0x200, mi(0x0D, 0, M1, 0x8000), mi(0x23, M1, M0, 4), 0, mi(0x04, M0, 0, 0xFFFD), 0,
                    (uint32_t)M0 << 21 | 8 /* jr */, 0);
        else
            WH_CODE(0x200, RV_LUI(T1, 0x8), RV_LW(T0, 4, T1), rv_b(0, T0, 0, -4), WH_JR(T0));
        WH_CODE(X, 0x00000013u /* an instruction of either, nothing of consequence */, 0x00000013u);
        uam_hart_set_reset_pc(h1, 0x200);
        uam_machine_set_quantum(m, 100);
        machine_ready(m, &(target){ .base = 0x100 }, bk);
        const uint64_t never = 0xFFF0, crash = X;
        uam_fuzz_config cfg = { .begin_pc = 0x104, .end_pcs = &never, .n_end_pcs = 1,
                                .crash_pcs = &crash, .n_crash_pcs = 1, .iter_insns = 5000,
                                .boot_insns = 1000, .map_size = MAP_SIZE, .group_by = by };
        char err[256] = "";
        uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
        CHECK(f, "create: %s", err);
        uam_fuzz_result r;
        CHECK(uam_fuzz_select_route(f, "mem:0x8000,max=8", err, sizeof(err)) == UAM_OK, "route: %s", err);
        CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "boot");
        uam_fuzz_campaign *c = uam_fuzz_campaign_create(f);
        CHECK(c, "a campaign");
        static const uint8_t in[2][8] = { { 0, 3 }, { 0, 0, 0, 0, 0, 3 } };   /* hart 0, hart 1 */
        for (unsigned k = 0; k < 4; k++) {
            uam_fuzz_judgement j;
            CHECK(uam_fuzz_run_one(f, in[k & 1], 8, &r) == UAM_OK, "run");
            CHECK(r.verdict == UAM_FUZZ_CRASH_ORACLE && r.detail == X && r.pc == X
                  && r.hart == uam_machine_hart(m, k & 1) && r.group == (two ? k & 1 : 0u),
                  "%s: hart %u at the crash pc: %s, pc 0x%llx, group %u", bk_name[bk], k & 1,
                  uam_fuzz_verdict_str(r.verdict), (unsigned long long)r.pc, r.group);
            uam_fuzz_campaign_judge(c, r.verdict, r.detail, r.group, &j);
            CHECK(j.novel_crash == (k == 0 || (two && k == 1)) && j.group == r.group,
                  "%s: %s ISAs, run %u: novel %d", bk_name[bk], unlike ? "two" : "one", k,
                  j.novel_crash);
        }
        uam_fuzz_campaign_destroy(c);
        uam_fuzz_destroy(f);
        tm_free(m);
    }
}

int main(void)
{
    test_misc();
    test_groups();
    test_nested();
    for (int bk = BK_INTERP; bk <= BK_JIT_NOCHAIN; bk++) {
        test_which_hart((backend)bk, false);
        test_which_hart((backend)bk, true);
        test_which_hart_debug((backend)bk);
        test_which_hart_peer((backend)bk);
        test_guard_text((backend)bk);
        test_one_pc((backend)bk);
    }
    const target ts[] = { rv_target(), mips_target(true), mips_target(false), arm_target(false),
                          arm_target(true), ppc_target(), ppc64_target() };
    for (size_t i = 0; i < UAM_ARRAY_LEN(ts); i++) {
        test_verdicts(&ts[i]);
        test_hits(&ts[i]);
        test_cmp(&ts[i]);
        test_modes(&ts[i]);
        test_routes(&ts[i]);
        test_frontend(&ts[i]);
        test_replay(&ts[i]);
        test_irq(&ts[i]);
        test_markers(&ts[i]);
        for (int bk = BK_INTERP; bk <= BK_JIT_NOCHAIN; bk++)
            test_redzones(&ts[i], (backend)bk);
    }
    for (size_t i = 0; i < UAM_ARRAY_LEN(ts); i++)
        for (int bk = BK_INTERP; bk <= BK_JIT; bk++)
            test_campaign(&ts[i], (backend)bk);
    for (size_t i = 0; i < UAM_ARRAY_LEN(ts); i++)
        for (int bk = BK_INTERP; bk <= BK_JIT; bk++)
            test_stages(&ts[i], (backend)bk);
    test_internal_error(&ts[1]);
    test_replay_sidecars();
    for (size_t i = 0; i < UAM_ARRAY_LEN(ts); i++) {
        test_begin_skip(&ts[i]);
        test_begins(&ts[i]);
    }
    for (size_t i = 0; i < UAM_ARRAY_LEN(ts); i++)
        test_restore_keeps(&ts[i]);
    for (int bk = BK_INTERP; bk <= BK_JIT_NOCHAIN; bk++)
        test_restore_tables((backend)bk);
    test_disks(&ts[1]);
    printf("test_fuzz: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
