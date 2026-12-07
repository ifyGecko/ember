/*
 * test_xlate.c - Translated code against changes made while it runs: code writes seen by
 * every executor on a bus, a region mapped or a watch added from a device in the middle
 * of a block (with JIT links in place), translations discarded from inside the block that
 * is running, the harts a machine adds after it has run (hooks, coverage and the JIT
 * carried over, also when the hart is added in the middle of a run), and a mapping of
 * one page changed (uam_cpu_xlate_changed_page) under data, under code and beside them.
 *
 * The guest is RV32 on RAM at 0x80000000, hand-encoded. Every scenario runs on the
 * interpreter and on the JIT (with chaining) and must give the interpreter's answer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/device.h"
#include "uam/frames.h"
#include "uam/isa/riscv.h"
#include "uam/snapshot.h"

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

/* ---- a machine, and a device that changes things from inside a block ----------------- */

enum { DEV_MAP = 0, DEV_WATCH = 4, DEV_HOOK = 8, DEV_ADD_CPU = 12, DEV_REMAP = 16 };

/* ---- a guest with paging: RV32 with a translate of the test's own ----------------- */

/* VWIN: 16 pages, each mapped through vmap[] (page_shift 0); or, with big_base set, one
 * 2 MiB mapping to it (page_shift 21). The rest of the address space is identity, fixed. */
#define VWIN  0x40000000u
#define PHYS2 0x90000000u   /* 4 MiB of RAM the window maps to */
static uint32_t vmap[16];
static uint32_t big_base;

static uam_status pg_translate(uam_cpu *cpu, uint64_t va, uam_xlate_kind kind, uam_xlate *out)
{
    (void)cpu; (void)kind;
    out->regs_only = true;
    if (va < VWIN || va >= VWIN + 0x200000u) {
        out->paddr = va;
        out->fixed = true;
        return UAM_OK;
    }
    if (big_base) {
        out->paddr = big_base + (va - VWIN);
        out->page_shift = 21;
        return UAM_OK;
    }
    const uint32_t i = (uint32_t)(va - VWIN) >> 12;
    if (i >= 16) {
        out->fault = 1;
        return UAM_ERR_XLATE;
    }
    out->paddr = vmap[i] | (va & 0xFFFu);
    return UAM_OK;
}

static uam_isa pg_isa;

typedef struct ctl {
    uam_device   dev;
    uam_machine *m;
    unsigned     watch_hits;
    unsigned     hook_hits[4];   /* by hart */
} ctl;

static void count_watch(void *ctx, uint64_t addr, unsigned size, bool is_write, uint64_t val)
{
    (void)addr; (void)size; (void)is_write; (void)val;
    ((ctl *)ctx)->watch_hits++;
}

static uam_hook_action count_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)pc;
    ((ctl *)ctx)->hook_hits[cpu->hartid & 3]++;
    return UAM_HOOK_CONTINUE;
}

static uam_status ctl_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size;
    *val = 0;
    return UAM_OK;
}

static uam_status ctl_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    ctl *c = UAM_CONTAINER_OF(d, ctl, dev);
    uam_bus *bus = uam_machine_bus(c->m);
    switch (off) {
    case DEV_MAP:   /* RAM over Y's page, where Y counts a2 instead of a1 */
        CHECK(uam_bus_map_ram_ex(bus, "overlay", Y, 0x1000, &(uam_map_attrs){ .prio = 1 },
                                 NULL) == UAM_OK, "map the overlay");
        PUT(bus, Y, ADDI(A2, A2, 1), J(Y + 4, Z));
        break;
    case DEV_WATCH:
        CHECK(uam_bus_add_watch(bus, DATA, 0x100, UAM_WATCH_WRITE, count_watch, c) > 0, "watch");
        break;
    case DEV_HOOK:   /* discards the running hart's translations */
        CHECK(uam_exec_add_pc_hook(uam_machine_exec(c->m, 0), (uint32_t)val, count_hook, c) == UAM_OK, "hook");
        break;
    case DEV_REMAP:   /* page 0 of the window to its other frame, as a TLB write would */
        vmap[0] ^= 0x100000u;
        uam_cpu_xlate_changed_page(uam_machine_cpu(c->m, 0), VWIN);
        break;
    case DEV_ADD_CPU:   /* a hart that starts at val */
        CHECK(uam_machine_add_cpus(c->m, 1) == UAM_OK, "add a hart");
        uam_machine_cpu(c->m, uam_machine_ncpus(c->m) - 1)->pc = (uint32_t)val;
        break;
    }
    return UAM_OK;
}

static const uam_device_ops ctl_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,ctl" }, .read = ctl_read, .write = ctl_write,
};

static uam_machine *build_isa(ctl *c, bool jit, const uam_isa *isa)
{
    uam_machine *m = tm_new(isa);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", RAM, RAM_SIZE) == UAM_OK, "map RAM");
    memset(c, 0, sizeof(*c));
    c->m = m;
    uam_device_init(&c->dev, &ctl_ops, "ctl");
    CHECK(uam_bus_map_mmio(uam_machine_bus(m), "ctl", DEV, 0x100, &c->dev) == UAM_OK, "map ctl");
    uam_machine_reset(m, X);
    if (jit)
        CHECK(uam_exec_enable_jit(uam_machine_exec(m, 0)), "JIT");
    setreg(uam_machine_cpu(m, 0), S0, DEV);
    setreg(uam_machine_cpu(m, 0), S1, DATA);
    return m;
}

static uam_machine *build(ctl *c, bool jit)
{
    return build_isa(c, jit, &uam_isa_rv32);
}

#define MAP 0x80001D00u
#define END 0x80001E00u

/* A region mapped while the machine runs (from a device, in the middle of a block) over
 * code that other blocks link into: the next arrival there runs the new code. */
static void test_map_mid_run(bool jit)
{
    ctl c;
    uam_machine *m = build(&c, jit);
    PUT(uam_machine_bus(m), X, ADDI(A0, A0, 1), J(X + 4, Y));
    PUT(uam_machine_bus(m), Y, ADDI(A1, A1, 1), J(Y + 4, Z));
    /* Z: after 5 rounds map the overlay, after 10 stop */
    PUT(uam_machine_bus(m), Z, BEQ(A0, T1, Z, MAP), BEQ(A0, T2, Z + 4, END), J(Z + 8, X));
    PUT(uam_machine_bus(m), MAP, SW(ZERO, DEV_MAP, S0), J(MAP + 4, X));
    PUT(uam_machine_bus(m), END, J(END, END));
    setreg(uam_machine_cpu(m, 0), T1, 5);
    setreg(uam_machine_cpu(m, 0), T2, 10);
    uam_exec_run(uam_machine_exec(m, 0), 500);
    EQ64(uam_machine_cpu(m, 0)->pc, END, "the loop ended");
    EQ64(reg(uam_machine_cpu(m, 0), A1), 5, "the old Y ran until the overlay was mapped");
    EQ64(reg(uam_machine_cpu(m, 0), A2), 5, "then the overlay's Y");
    tm_free(m);
}

/* A watch added in the middle of a block (by a device the block writes) sees the block's
 * own later stores to the page, also when the JIT's data TLB held that page. */
static void test_watch_mid_block(bool jit)
{
    ctl c;
    uam_machine *m = build(&c, jit);
    PUT(uam_machine_bus(m), X, SW(A0, 0x10, S1), J(X + 4, END));   /* a store to DATA's page */
    PUT(uam_machine_bus(m), Z, SW(A0, 0x20, S1), SW(ZERO, DEV_WATCH, S0), SW(A0, 0x24, S1), J(Z + 12, END));
    PUT(uam_machine_bus(m), END, J(END, END));
    setreg(uam_machine_cpu(m, 0), A0, 7);
    uam_exec_run(uam_machine_exec(m, 0), 20);
    EQ64(uam_machine_cpu(m, 0)->pc, END, "the first store ran");
    uam_machine_cpu(m, 0)->pc = Z;
    uam_exec_run(uam_machine_exec(m, 0), 20);
    EQ64(uam_machine_cpu(m, 0)->pc, END, "the block ran");
    EQ64(c.watch_hits, 1, "the store after the watch was added is seen");
    tm_free(m);
}

/* A device the running block writes adds a pc hook, which discards every translation
 * (the running block's too) while the block has more to do: the rest of it runs from
 * what it was translated to (under AddressSanitizer, a read of freed IR would stop it). */
static void test_flush_mid_block(bool jit)
{
    ctl c;
    uam_machine *m = build(&c, jit);
    PUT(uam_machine_bus(m), END, J(END, END));
    /* the hook's pc goes to the device through t0 */
    PUT(uam_machine_bus(m), X, ADDI(A0, A0, 4), SW(T0, DEV_HOOK, S0), ADDI(A0, A0, 8), ADDI(A0, A0, 16),
        SW(A0, 0x48, S1), ADDI(A0, A0, 32), J(X + 24, END));
    setreg(uam_machine_cpu(m, 0), T0, END);
    uam_exec_run(uam_machine_exec(m, 0), 40);
    EQ64(uam_machine_cpu(m, 0)->pc, END, "ran to the end");
    EQ64(reg(uam_machine_cpu(m, 0), A0), 60, "every instruction after the discard ran once");
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(m), DATA + 0x48, 4, UAM_ACC_LE, &v);
    EQ64(v, 28, "the store after the discard");
    CHECK(c.hook_hits[0] >= 1, "the hook it added fired");
    CHECK(!uam_machine_exec(m, 0)->tc.retired, "nothing retired is kept after the run");   /* BASE-SKIP */
    /* outside a run, a discard frees at once */
    uam_exec_remove_pc_hook(uam_machine_exec(m, 0), END, count_hook, &c);
    CHECK(!uam_machine_exec(m, 0)->tc.retired, "nothing retired is kept outside a run");   /* BASE-SKIP */
    tm_free(m);
}

#define MAP_SIZE 0x10000u

static unsigned buckets(const uint8_t *map)
{
    unsigned n = 0;
    for (uint32_t i = 0; i < MAP_SIZE; i++)
        n += map[i] != 0;
    return n;
}

/*
 * Processor 0 spins at END (after an optional store to the device), the added one counts
 * through X and Y: a0 += 1 at X, a1 += 1 at Y. The machine has a pc hook at X and block
 * coverage, both set while it had one processor; with `mid_run` the processor is added
 * from inside processor 0's first block, else between two runs. The new hart must run
 * with the hook, the coverage and the backend processor 0 has.
 */
static void test_hart_added(bool jit, bool mid_run)
{
    ctl c;
    uam_machine *m = build(&c, jit);
    static uint8_t map[MAP_SIZE];
    memset(map, 0, sizeof(map));
    uam_cov_state cov;
    uam_cov_state_init(&cov, map, MAP_SIZE, NULL);
    CHECK(uam_machine_set_block_coverage(m, &cov) == UAM_OK, "coverage");
    CHECK(uam_machine_add_pc_hook(m, X, count_hook, &c) == UAM_OK, "hook");
    uam_machine_set_quantum(m, 100);   /* slices short enough for both to run */
    CHECK(uam_machine_track_calls(m, true) == UAM_OK, "call tracking");
    PUT(uam_machine_bus(m), X, ADDI(A0, A0, 1), J(X + 4, Y));
    PUT(uam_machine_bus(m), Y, ADDI(A1, A1, 1), J(Y + 4, X));
    PUT(uam_machine_bus(m), Z, SW(T0, DEV_ADD_CPU, S0), J(Z + 4, END));
    PUT(uam_machine_bus(m), END, J(END, END));
    setreg(uam_machine_cpu(m, 0), T0, X);
    if (mid_run) {
        uam_machine_cpu(m, 0)->pc = Z;
    } else {
        uam_machine_cpu(m, 0)->pc = END;
        uam_exec_run(uam_machine_exec(m, 0), 100);
        CHECK(uam_machine_add_cpus(m, 1) == UAM_OK, "add a hart");
        uam_machine_cpu(m, 1)->pc = X;
    }
    const unsigned before = buckets(map);
    uam_exec_run(uam_machine_exec(m, 0), 3000);
    CHECK(uam_machine_ncpus(m) == 2, "two harts");
    uam_cpu *cpu1 = uam_machine_cpu(m, 1);
    uam_exec *x1 = uam_machine_exec(m, 1);
    CHECK(cpu1 && reg(cpu1, A0) > 10 && reg(cpu1, A1) > 10, "the new hart ran (a0 %u)",
          cpu1 ? reg(cpu1, A0) : 0);
    CHECK(c.hook_hits[1] > 10, "the hook fired on it (%u times)", c.hook_hits[1]);
    EQ64(c.hook_hits[1], reg(cpu1, A0), "at every arrival");
    CHECK(uam_machine_cov_state(m, 1) != NULL, "it has coverage");
    CHECK(buckets(map) > before + 1, "its blocks counted (%u buckets, %u before)", buckets(map),
          before);
    CHECK(uam_machine_frames(m, 1) && cpu1->frames == uam_machine_frames(m, 1),
          "its calls are tracked");
    EQ64(x1->use_jit, jit, "it runs on processor 0's backend");
    if (jit)
        CHECK(x1->stats.blocks_native > 0, "natively");
    tm_free(m);
}

/* ---- one page's mapping changed ---------------------------------------------------- */

static inline uint32_t JALR(unsigned rd, unsigned rs1, int32_t imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | rd << 7 | 0x67;
}

/* The machine with the paged guest: the window's pages 0..15 at PHYS2 + 4 KiB each, word
 * 0 of page i 0x1000 + i there and 0x2000 + i in its other frame (1 MiB up). */
static uam_machine *build_paged(ctl *c, bool jit)
{
    pg_isa = uam_isa_rv32;
    pg_isa.translate = pg_translate;
    big_base = 0;
    for (uint32_t i = 0; i < 16; i++)
        vmap[i] = PHYS2 + 0x1000u * i;
    uam_machine *m = build_isa(c, jit, &pg_isa);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram2", PHYS2, 0x400000) == UAM_OK, "map RAM 2");
    for (uint32_t i = 0; i < 16; i++) {
        PUT(uam_machine_bus(m), vmap[i], 0x1000u + i);
        PUT(uam_machine_bus(m), vmap[i] + 0x100000u, 0x2000u + i);
    }
    PUT(uam_machine_bus(m), END, J(END, END));
    setreg(uam_machine_cpu(m, 0), A3, END);
    return m;
}

static void run_at(uam_machine *m, uint32_t pc)
{
    uam_machine_cpu(m, 0)->pc = pc;
    uam_exec_run(uam_machine_exec(m, 0), 20);
    EQ64(uam_machine_cpu(m, 0)->pc, END, "ran to the end");
}

typedef struct counts { uint64_t flushes, fills, epochs; uint32_t xgen; } counts;
static counts counts_of(uam_machine *m)
{
    const uam_cpu *c = uam_machine_cpu(m, 0);
    const uam_exec *x = uam_machine_exec(m, 0);
    return (counts){ c->dtlb_flushes, x->stats.jit_dtlb_fills, x->stats.jit_epochs, c->xlate_gen };
}

/* Data on page 0 remapped, page 1 beside it untouched: the new frame is read, page 1's
 * data-TLB entry stays (one fill, the remapped page's), nothing is flushed, no epoch
 * moves. A code page remapped: its new code runs (translations discarded). A page beside
 * the code remapped: translated code keeps its links. */
static void test_page_remap(bool jit)
{
    ctl c;
    uam_machine *m = build_paged(&c, jit);
    PUT(uam_machine_bus(m), X, LW(A0, 0, S1), LW(A1, 0, T0), J(X + 8, END));
    setreg(uam_machine_cpu(m, 0), S1, VWIN);
    setreg(uam_machine_cpu(m, 0), T0, VWIN + 0x1000u);
    run_at(m, X);
    run_at(m, X);
    EQ64(reg(uam_machine_cpu(m, 0), A0), 0x1000, "page 0");
    EQ64(reg(uam_machine_cpu(m, 0), A1), 0x1001, "page 1");
    counts k = counts_of(m);
    vmap[0] += 0x100000u;
    uam_cpu_xlate_changed_page(uam_machine_cpu(m, 0), VWIN);
    run_at(m, X);
    EQ64(reg(uam_machine_cpu(m, 0), A0), 0x2000, "page 0 remapped: its new frame");
    EQ64(reg(uam_machine_cpu(m, 0), A1), 0x1001, "page 1 as it was");
    counts n = counts_of(m);
    EQ64(n.flushes, k.flushes, "no data-TLB flush");
    EQ64(n.xgen, k.xgen, "no code behind page 0: translated code kept");
    EQ64(n.epochs, k.epochs, "no epoch move");
    EQ64(n.fills, k.fills + (jit ? 1 : 0), "one fill: page 0's");

    /* code on page 2: a2 += 1, then its other frame: a2 += 100 */
    PUT(uam_machine_bus(m), vmap[2], ADDI(A2, A2, 1), JALR(ZERO, A3, 0));
    PUT(uam_machine_bus(m), vmap[2] + 0x100000u, ADDI(A2, A2, 100), JALR(ZERO, A3, 0));
    run_at(m, VWIN + 0x2000u);
    run_at(m, VWIN + 0x2000u);
    EQ64(reg(uam_machine_cpu(m, 0), A2), 2, "page 2's code");
    k = counts_of(m);
    vmap[3] += 0x100000u;
    uam_cpu_xlate_changed_page(uam_machine_cpu(m, 0), VWIN + 0x3000u);
    EQ64(uam_machine_cpu(m, 0)->xlate_gen, k.xgen, "page 3 beside the code: translated code kept");
    vmap[2] += 0x100000u;
    uam_cpu_xlate_changed_page(uam_machine_cpu(m, 0), VWIN + 0x2000u);
    EQ64(uam_machine_cpu(m, 0)->xlate_gen, k.xgen + 1, "page 2 remapped: its code goes");
    EQ64(uam_machine_cpu(m, 0)->dtlb_flushes, k.flushes, "still no data-TLB flush");
    run_at(m, VWIN + 0x2000u);   /* (its new frame becomes a code page: that flushes) */
    EQ64(reg(uam_machine_cpu(m, 0), A2), 102, "page 2's new code ran");

    /* from inside a block: a load, the remap (a device write), the same load again */
    PUT(uam_machine_bus(m), Z, LW(A0, 0, S1), SW(ZERO, DEV_REMAP, S0), LW(A1, 0, S1), J(Z + 12, END));
    run_at(m, Z);
    EQ64(reg(uam_machine_cpu(m, 0), A0), 0x2000, "before the remap in the block");
    EQ64(reg(uam_machine_cpu(m, 0), A1), 0x1000, "after it, in the same block");
    run_at(m, Z);
    EQ64(reg(uam_machine_cpu(m, 0), A0), 0x1000, "again: before");
    EQ64(reg(uam_machine_cpu(m, 0), A1), 0x2000, "again: after");
    tm_free(m);
}

/* A 2 MiB mapping changed, its invalidation naming one address: the data-TLB entries of
 * every page of it go (page 1's included), as the whole mapping changed. */
static void test_page_remap_big(bool jit)
{
    ctl c;
    uam_machine *m = build_paged(&c, jit);
    big_base = PHYS2;
    PUT(uam_machine_bus(m), PHYS2 + 0x200000u, 0x3000u);
    PUT(uam_machine_bus(m), PHYS2 + 0x201000u, 0x3001u);
    PUT(uam_machine_bus(m), X, LW(A0, 0, S1), LW(A1, 0, T0), J(X + 8, END));
    setreg(uam_machine_cpu(m, 0), S1, VWIN);
    setreg(uam_machine_cpu(m, 0), T0, VWIN + 0x1000u);
    run_at(m, X);
    run_at(m, X);
    EQ64(reg(uam_machine_cpu(m, 0), A1), 0x1001, "page 1 of the 2 MiB mapping");
    const counts k = counts_of(m);
    big_base = PHYS2 + 0x200000u;
    uam_cpu_xlate_changed_page(uam_machine_cpu(m, 0), VWIN);
    run_at(m, X);
    EQ64(reg(uam_machine_cpu(m, 0), A0), 0x3000, "page 0: the new mapping");
    EQ64(reg(uam_machine_cpu(m, 0), A1), 0x3001, "page 1: the new mapping too");
    EQ64(uam_machine_cpu(m, 0)->dtlb_flushes, k.flushes, "no data-TLB flush");
    big_base = 0;
    tm_free(m);
}

/* A restore to the machine's own snapshot keeps translations while nothing changed them;
 * after a page invalidation (which moves no xlate_gen without code under it) it drops
 * them all, as the mapping goes back to what it was at the snapshot. */
static void test_page_snapshot(bool jit)
{
    ctl c;
    uam_machine *m = build_paged(&c, jit);
    PUT(uam_machine_bus(m), X, LW(A0, 0, S1), J(X + 4, END));
    setreg(uam_machine_cpu(m, 0), S1, VWIN);
    run_at(m, X);
    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "snapshot");
    CHECK(uam_snapshot_restore(m, snap) == UAM_OK, "restore");
    const uint32_t xgen = uam_machine_cpu(m, 0)->xlate_gen;
    run_at(m, X);
    CHECK(uam_snapshot_restore(m, snap) == UAM_OK, "restore again");
    EQ64(uam_machine_cpu(m, 0)->xlate_gen, xgen, "nothing changed: translations kept");
    vmap[0] += 0x100000u;
    uam_cpu_xlate_changed_page(uam_machine_cpu(m, 0), VWIN);
    EQ64(uam_machine_cpu(m, 0)->xlate_gen, xgen, "no code under page 0");
    CHECK(uam_snapshot_restore(m, snap) == UAM_OK, "restore after the page changed");
    CHECK(uam_machine_cpu(m, 0)->xlate_gen != xgen, "a page was invalidated: translations dropped");
    uam_snapshot_free(snap);
    tm_free(m);
}

int main(void)
{
    for (int jit = 0; jit < 2; jit++) {
        test_two_executors(jit);
        test_map_mid_run(jit);
        test_watch_mid_block(jit);
        test_flush_mid_block(jit);
        test_hart_added(jit, false);
        test_hart_added(jit, true);
        test_page_remap(jit);
        test_page_remap_big(jit);
        test_page_snapshot(jit);
    }
    printf("test_xlate: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
