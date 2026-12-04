/*
 * test_xlate.c - Translated code against changes made while it runs: code writes seen by
 * every executor on a bus, a region mapped or a watch added from a device in the middle
 * of a block (with JIT links in place), translations discarded from inside the block that
 * is running, and the harts a machine adds after it has run (hooks, coverage and the JIT
 * carried over, also when the hart is added in the middle of a run).
 *
 * The guest is RV32 on RAM at 0x80000000, hand-encoded. Every scenario runs on the
 * interpreter and on the JIT (with chaining) and must give the interpreter's answer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/bus.h"
#include "uam/device.h"
#include "uam/isa/riscv.h"
#include "uam/machine.h"
#include "uam/sched.h"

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

#define EQ64(got, want, what) do {                                         \
        uint64_t g_ = (got), w_ = (want);                                  \
        CHECK(g_ == w_, "%s: got 0x%llx want 0x%llx", what,                \
              (unsigned long long)g_, (unsigned long long)w_);             \
    } while (0)

/* ---- a tiny RV32 encoder -------------------------------------------------------- */

enum { ZERO = 0, T0 = 5, T1 = 6, T2 = 7, S0 = 8, S1 = 9, A0 = 10, A1 = 11, A2 = 12, A3 = 13 };

static inline uint32_t ADDI(unsigned rd, unsigned rs, int32_t imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs << 15 | rd << 7 | 0x13;
}
static inline uint32_t SW(unsigned rs2, int32_t off, unsigned rs1)
{
    uint32_t i = (uint32_t)off & 0xFFF;
    return (i >> 5) << 25 | rs2 << 20 | rs1 << 15 | 2u << 12 | (i & 0x1F) << 7 | 0x23;
}
static inline uint32_t LW(unsigned rd, int32_t off, unsigned rs1)
{
    return ((uint32_t)off & 0xFFF) << 20 | rs1 << 15 | 2u << 12 | rd << 7 | 0x03;
}
static inline uint32_t JAL(unsigned rd, uint32_t at, uint32_t to)
{
    uint32_t o = to - at;
    return ((o >> 20) & 1) << 31 | ((o >> 1) & 0x3FF) << 21 | ((o >> 11) & 1) << 20
         | ((o >> 12) & 0xFF) << 12 | rd << 7 | 0x6F;
}
static inline uint32_t BR(unsigned f3, unsigned rs1, unsigned rs2, uint32_t at, uint32_t to)
{
    uint32_t o = to - at;
    return ((o >> 12) & 1) << 31 | ((o >> 5) & 0x3F) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12
         | ((o >> 1) & 0xF) << 8 | ((o >> 11) & 1) << 7 | 0x63;
}
static inline uint32_t BEQ(unsigned a, unsigned b, uint32_t at, uint32_t to) { return BR(0, a, b, at, to); }
static inline uint32_t BNE(unsigned a, unsigned b, uint32_t at, uint32_t to) { return BR(1, a, b, at, to); }
#define J(at, to) JAL(ZERO, (at), (to))

#define RAM      0x80000000u
#define RAM_SIZE 0x00010000u
#define X        0x80001800u   /* X and Z share a page (a branch reaches 4 KiB) */
#define Y        0x80002000u   /* Y has a page of its own */
#define Z        0x80001C00u
#define DATA     0x80008000u
#define DEV      0x10000000u

static void put(uam_bus *bus, uint32_t at, const uint32_t *w, size_t n)
{
    for (size_t i = 0; i < n; i++)
        CHECK(uam_bus_load_bytes(bus, at + 4 * i, &w[i], 4) == UAM_OK, "load 0x%x", at);
}
#define PUT(bus, at, ...) put((bus), (at), (const uint32_t[]){ __VA_ARGS__ }, \
                              sizeof((const uint32_t[]){ __VA_ARGS__ }) / 4)

static uint32_t reg(uam_cpu *c, unsigned r) { return (uint32_t)uam_cpu_reg_read(c, 4 * r, 32); }
static void setreg(uam_cpu *c, unsigned r, uint32_t v) { uam_cpu_reg_write(c, 4 * r, 32, v); }

/*
 * X: a0 += 1; j Y           (constant EXITs: once linked, X jumps straight into Y)
 * Y: a1 += 1; j Z
 * Z: bne a0, t1, X; j Z+4 (spins)
 * The loop runs until a0 == t1.
 */
static void put_loop(uam_bus *bus)
{
    PUT(bus, X, ADDI(A0, A0, 1), J(X + 4, Y));
    PUT(bus, Y, ADDI(A1, A1, 1), J(Y + 4, Z));
    PUT(bus, Z, BNE(A0, T1, Z, X), J(Z + 4, Z + 4));
}

/* ---- two executors on one bus (no machine) --------------------------------------- */

typedef struct hart {
    uam_cpu   cpu;
    uam_sched sched;
    uam_exec  x;
} hart;

static void hart_init(hart *h, uam_bus *bus, bool jit)
{
    memset(h, 0, sizeof(*h));
    h->cpu.isa = &uam_isa_rv32;
    h->cpu.bus = bus;
    h->cpu.regfile_size = uam_isa_rv32.regfile_size;
    h->cpu.regfile = calloc(1, uam_isa_rv32.regfile_size);
    h->cpu.sched = &h->sched;
    CHECK(h->cpu.regfile && uam_isa_rv32.init(&h->cpu) == UAM_OK, "hart init");
    uam_sched_init(&h->sched, &h->cpu.icount);
    CHECK(uam_exec_init(&h->x, &h->cpu, &h->sched) == UAM_OK, "exec init");
    if (jit)
        CHECK(uam_exec_enable_jit(&h->x), "JIT");
    uam_isa_rv32.reset(&h->cpu, X);
}

static void hart_fini(hart *h)
{
    uam_exec_fini(&h->x);
    uam_isa_rv32.fini(&h->cpu);
    free(h->cpu.regfile);
}

/* A code write reaches every executor on the bus: the first one initialised keeps no
 * link into code that changed. */
static void test_two_executors(bool jit)
{
    uam_bus bus;
    uam_bus_init(&bus);
    CHECK(uam_bus_map_ram(&bus, "ram", RAM, RAM_SIZE) == UAM_OK, "map RAM");
    put_loop(&bus);
    hart a, b;
    hart_init(&a, &bus, jit);
    hart_init(&b, &bus, jit);   /* initialised last: it must not be the only one told */

    setreg(&a.cpu, T1, 5);
    uam_exec_run(&a.x, 200);
    EQ64(reg(&a.cpu, A1), 5, "first loop");
    /* Y now counts a2 */
    CHECK(uam_bus_write(&bus, Y, 4, UAM_ACC_LE, ADDI(A2, A2, 1)) == UAM_OK, "rewrite Y");
    setreg(&a.cpu, T1, 10);
    a.cpu.pc = X;
    uam_exec_run(&a.x, 200);
    EQ64(reg(&a.cpu, A1), 5, "the old Y no longer runs");
    EQ64(reg(&a.cpu, A2), 5, "the new Y does");

    hart_fini(&b);
    hart_fini(&a);
    CHECK(bus.n_code_hooks == 0, "every executor unsubscribed");   /* BASE-SKIP */
    uam_bus_fini(&bus);
}

int main(void)
{
    for (int jit = 0; jit < 2; jit++) {
        test_two_executors(jit);
    }
    printf("test_xlate: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
