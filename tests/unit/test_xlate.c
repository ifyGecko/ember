/*
 * test_xlate.c - Translated code against changes made while it runs: code writes seen by
 * every executor on a bus, a region mapped or a watch added from a device in the middle
 * of a block (with JIT links in place), translations discarded from inside the block that
 * is running, a hart placed too late (in the middle of a run, after a run, after a hook:
 * refused, the machine running on with the harts it has), and a mapping of one page
 * changed (uam_cpu_xlate_changed_page) under data, under code and beside them, and one
 * that gains a translation (uam_cpu_xlate_appeared_page). Then MIPS
 * TLB writes (REDESIGN 18.4.3): over an entry of the current ASID, of another ASID, a G
 * entry and an invalid half; a new entry over a page another entry maps and over a page
 * nothing mapped; a block that stopped at a page nothing mapped, the page then mapped; a
 * snapshot restore after a page appeared.
 *
 * The guest is RV32 on RAM at 0x80000000, hand-encoded (the MIPS tests: MIPS32
 * little-endian on RAM at physical 0). Every scenario runs on the interpreter and on the
 * JIT (with chaining) and must give the interpreter's answer.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../isa/mips32/mips.h"
#include "test_machine.h"
#include "uam/device.h"
#include "uam/frames.h"
#include "uam/isa/mips32.h"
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
    uam_run   run;
} hart;

static void hart_init(hart *h, uam_bus *bus, bool jit)
{
    memset(h, 0, sizeof(*h));
    h->cpu.isa = &uam_isa_rv32;
    h->cpu.bus = bus;
    h->cpu.regfile_size = uam_isa_rv32.regfile_size;
    h->cpu.regfile = calloc(1, uam_isa_rv32.regfile_size);
    CHECK(h->cpu.regfile && uam_isa_rv32.init(&h->cpu) == UAM_OK, "hart init");
    uam_sched_init(&h->sched, &h->cpu.icount);
    CHECK(uam_exec_init(&h->x, &h->cpu, &h->sched) == UAM_OK, "exec init");
    uam_run_init(&h->run, &h->sched);
    CHECK(uam_run_add(&h->run, &h->x) == UAM_OK, "run state");
    if (jit)
        CHECK(uam_exec_set_jit(&h->x, true), "JIT");
    uam_isa_rv32.reset(&h->cpu, X);
}

static void hart_fini(hart *h)
{
    uam_exec_fini(&h->x);
    uam_run_fini(&h->run);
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
    uam_run_harts(&a.run, 200);
    EQ64(reg(&a.cpu, A1), 5, "first loop");
    /* Y now counts a2 */
    CHECK(uam_bus_write(&bus, Y, 4, UAM_ACC_LE, ADDI(A2, A2, 1)) == UAM_OK, "rewrite Y");
    setreg(&a.cpu, T1, 10);
    a.cpu.pc = X;
    uam_run_harts(&a.run, 200);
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
    if (i >= 16 || !vmap[i]) {   /* vmap[i] 0: page i has no translation */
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
    int          add_cpu;        /* DEV_ADD_CPU: -1 not asked, else the uam_status */
} ctl;

static void count_watch(void *ctx, uint64_t addr, unsigned size, bool is_write, uint64_t val)
{
    (void)addr; (void)size; (void)is_write; (void)val;
    ((ctl *)ctx)->watch_hits++;
}

static uam_hook_action count_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)pc;
    ((ctl *)ctx)->hook_hits[cpu->index & 3]++;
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
    case DEV_ADD_CPU:   /* a hart, during the run: refused */
        c->add_cpu = uam_machine_add_hart(c->m, "hart1", &uam_isa_rv32) ? UAM_OK : UAM_ERR_INVALID;
        break;
    }
    return UAM_OK;
}

static const uam_device_ops ctl_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,ctl" }, .read = ctl_read, .write = ctl_write,
};

/* The machine before sealing: RAM and the control device. */
static uam_machine *build_open(ctl *c, const uam_isa *isa)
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
    return m;
}

/* The JIT if asked for, and the registers the programs use. */
static void build_ready(uam_machine *m, bool jit)
{
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    setreg(uam_machine_cpu(m, 0), S0, DEV);
    setreg(uam_machine_cpu(m, 0), S1, DATA);
}

static uam_machine *build_isa(ctl *c, bool jit, const uam_isa *isa)
{
    uam_machine *m = tm_seal_at(build_open(c, isa), X);
    build_ready(m, jit);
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
    uam_machine_run(m, 500);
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
    uam_machine_run(m, 20);
    EQ64(uam_machine_cpu(m, 0)->pc, END, "the first store ran");
    uam_machine_cpu(m, 0)->pc = Z;
    uam_machine_run(m, 20);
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
    uam_machine_run(m, 40);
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

/*
 * A hart is placed before the machine runs and before an instrument is on its harts:
 * placing one from a device during a run, between two runs, or after a hook was set is
 * refused, and the machine runs on with the harts it has.
 */
static void test_hart_late(bool jit, bool mid_run)
{
    ctl c;
    uam_machine *m = build(&c, jit);
    c.add_cpu = -1;
    PUT(uam_machine_bus(m), Z, SW(T0, DEV_ADD_CPU, S0), J(Z + 4, END));
    PUT(uam_machine_bus(m), END, J(END, END));
    if (mid_run) {
        uam_machine_cpu(m, 0)->pc = Z;
        uam_machine_run(m, 100);
        EQ64(c.add_cpu, UAM_ERR_INVALID, "a hart placed during a run is refused");
    } else {
        uam_machine_cpu(m, 0)->pc = END;
        uam_machine_run(m, 100);
        CHECK(!uam_machine_add_hart(m, "hart1", &uam_isa_rv32), "a hart placed after a run is refused");
    }
    EQ64(uam_machine_nharts(m), 1, "the machine keeps one hart");
    CHECK(uam_machine_find(m, "hart1") == NULL, "and no brick of the name");
    uam_machine_cpu(m, 0)->pc = END;
    CHECK(uam_machine_run(m, 100) == UAM_STOP_INSN_LIMIT, "it runs on");
    tm_free(m);

    /* An instrument first: the hart would not have it. Harts are placed before sealing. */
    m = build_open(&c, &uam_isa_rv32);
    build_ready(m, jit);
    CHECK(uam_machine_add_pc_hook(m, X, count_hook, &c) == UAM_OK, "hook");
    CHECK(uam_machine_add_harts(m, &uam_isa_rv32, 1) != UAM_OK, "a hart after a hook is refused");
    CHECK(uam_machine_remove_pc_hook(m, X, count_hook, &c), "the hook removed");
    CHECK(uam_machine_add_harts(m, &uam_isa_rv32, 1) == UAM_OK, "then the hart is placed");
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
    uam_machine_run(m, 20);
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

/* A page that had no translation gains one (uam_cpu_xlate_appeared_page): no data-TLB
 * entry goes and translated code keeps its links. A block whose translation stopped at a
 * fetch that failed goes, and then runs on into the page. */
static void test_page_appeared(bool jit)
{
    ctl c;
    uam_machine *m = build_paged(&c, jit);
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    CHECK(cpu->isa->sysreg_write(cpu, 0x305, END) == UAM_OK, "mtvec");   /* faults spin at END */
    const uint32_t frame4 = vmap[4], frame6 = vmap[6];
    vmap[4] = vmap[6] = 0;
    PUT(uam_machine_bus(m), X, LW(A0, 0, S1), LW(A1, 0, T0), J(X + 8, END));
    setreg(cpu, S1, VWIN);
    setreg(cpu, T0, VWIN + 0x1000u);
    run_at(m, X);
    run_at(m, X);
    const counts k = counts_of(m);
    const uint64_t drops = cpu->dtlb_page_drops, pages = cpu->xlate_pages;
    vmap[4] = frame4;
    uam_cpu_xlate_appeared_page(cpu, VWIN + 0x4000u);
    EQ64(cpu->xlate_pages, pages + 1, "the translation state moved (a restore drops it)");
    run_at(m, X);
    counts n = counts_of(m);
    EQ64(n.xgen, k.xgen, "no block stopped at a failed fetch: translated code kept");
    EQ64(n.epochs, k.epochs, "no epoch move");
    EQ64(n.flushes, k.flushes, "no data-TLB flush");
    EQ64(n.fills, k.fills, "no fill: both pages' entries kept");
    EQ64(cpu->dtlb_page_drops, drops, "no data-TLB entry dropped");
    setreg(cpu, T0, VWIN + 0x4000u);
    run_at(m, X);
    EQ64(reg(cpu, A1), 0x1004, "the page that appeared is read");

    /* code at the end of page 5 runs into page 6, which has no translation: the fetch
     * fails, the fault goes to END */
    PUT(uam_machine_bus(m), vmap[5] + 0xFF8u, ADDI(A2, A2, 1), ADDI(A2, A2, 1));
    PUT(uam_machine_bus(m), frame6, ADDI(A2, A2, 100), JALR(ZERO, A3, 0));
    setreg(cpu, A2, 0);
    run_at(m, VWIN + 0x5FF8u);
    EQ64(reg(cpu, A2), 2, "the code before the page boundary ran");
    CHECK(uam_machine_exec(m, 0)->tc.n_unbounded > 0, "a block stopped at the failed fetch");
    const uint32_t xgen = cpu->xlate_gen;
    vmap[6] = frame6;
    uam_cpu_xlate_appeared_page(cpu, VWIN + 0x6000u);
    EQ64(cpu->xlate_gen, xgen + 1, "that block goes");
    run_at(m, VWIN + 0x5FF8u);
    EQ64(reg(cpu, A2), 104, "and the code runs on into the page");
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

/* ---- several address spaces with their own code at one pc (REDESIGN 18.3) ------------ */

/* Space s maps the window's page 2 to a frame of its own (and page 6, for the block that
 * crosses into it); a switch is a full change of translation, as an address-space switch
 * is. In each frame of page 2: at 0, a2 += s + 1 and a jump to 0x400 (a constant EXIT, a
 * direct link once chained); at 0x400, a2 += 16 * (s + 1) and back through a3 (END). X
 * enters the window through t0 (a computed EXIT: the jump table). */
#define SP_FRAME(s)  (PHYS2 + 0x200000u + 0x2000u * (uint32_t)(s))   /* page 2's frame */
#define SP_FRAME6(s) (SP_FRAME(s) + 0x1000u)                          /* page 6's frame */
#define SP_N 20

static void sp_put(uam_machine *m, unsigned s)
{
    const uint32_t f = SP_FRAME(s), pc = VWIN + 0x2000u;
    PUT(uam_machine_bus(m), f, ADDI(A2, A2, (int32_t)s + 1), J(pc + 4, pc + 0x400u));
    PUT(uam_machine_bus(m), f + 0x400u, ADDI(A2, A2, 16 * ((int32_t)s + 1)), JALR(ZERO, A3, 0));
    PUT(uam_machine_bus(m), SP_FRAME6(s), ADDI(A2, A2, 100 * ((int32_t)s + 1)), JALR(ZERO, A3, 0));
}

static void sp_switch(uam_machine *m, unsigned s)
{
    vmap[2] = SP_FRAME(s);
    vmap[6] = SP_FRAME6(s);
    uam_cpu_xlate_changed(uam_machine_cpu(m, 0));
}

/* Run space s from X into the window; a2 must be its own code's sum (want, 0: as
 * sp_put wrote it). */
static void sp_run_want(uam_machine *m, unsigned s, uint32_t want, const char *what)
{
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    setreg(cpu, A2, 0);
    setreg(cpu, T0, VWIN + 0x2000u);
    run_at(m, X);
    if (!want)
        want = 17 * (s + 1);
    CHECK(reg(cpu, A2) == want, "%s: space %u ran a2=%u, want %u", what, s, reg(cpu, A2), want);
}
#define sp_run(m, s, what) sp_run_want((m), (s), 0, (what))

/* The block at the end of page 5 (shared) runs on into page 6 (each space's own). */
static void sp_run_cross(uam_machine *m, unsigned s, const char *what)
{
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    setreg(cpu, A2, 0);
    run_at(m, VWIN + 0x5FF8u);
    CHECK(reg(cpu, A2) == 100 * (s + 1), "%s: space %u crossed a2=%u, want %u", what, s,
          reg(cpu, A2), 100 * (s + 1));
}

static uam_machine *sp_machine(ctl *c, bool jit)
{
    uam_machine *m = build_paged(c, jit);
    PUT(uam_machine_bus(m), X, JALR(ZERO, T0, 0));
    PUT(uam_machine_bus(m), vmap[5] + 0xFF8u, ADDI(A1, A1, 1), ADDI(A1, A1, 1));
    for (unsigned s = 0; s < SP_N; s++)
        sp_put(m, s);
    return m;
}

/* Two spaces alternating, then SP_N round robin (more than any number of entries a pc
 * keeps), then a code write to one space's frame, then the block that crosses pages. */
static uint64_t sp_translated(uam_machine *m) { return uam_machine_exec(m, 0)->stats.blocks_translated; }

static void test_spaces_one_pc(bool jit)
{
    ctl c;
    uam_machine *m = sp_machine(&c, jit);
    uam_exec *x = uam_machine_exec(m, 0);
    uint64_t t = 0, held = 0;
    for (unsigned r = 0; r < 12; r++) {
        if (r == 2) {
            t = sp_translated(m);
            held = x->tc.remaps_held;
        }
        sp_switch(m, r & 1);
        sp_run(m, r & 1, "two spaces");
    }
    EQ64(sp_translated(m), t, "two spaces: each keeps its blocks, nothing translated again");
    CHECK(x->tc.remaps_held >= held + 2 * 10, "their entries revalidated at each switch");
    EQ64(x->tc.dropped, 0, "nothing dropped");
    EQ64(x->tc.replaced, 0, "nothing replaced");
    for (unsigned r = 0; r < 3 * SP_N; r++) {
        sp_switch(m, r % SP_N);
        sp_run(m, r % SP_N, "round robin");
    }
    CHECK(x->tc.replaced > 0, "more spaces than a pc keeps: the least recent go");
    CHECK(x->tc.n_blocks < 2 * SP_N, "a pc keeps a bounded number (%u blocks)", x->tc.n_blocks);
    EQ64(x->tc.dropped, 0, "none dropped for a mismatch");
    for (unsigned r = 0; r < 8; r++) {   /* back to two after the round robin */
        if (r == 2)
            t = sp_translated(m);
        sp_switch(m, r & 1);
        sp_run(m, r & 1, "two again");
    }
    EQ64(sp_translated(m), t, "two again: nothing translated after one round each");
    /* space 0's first instruction rewritten while space 1 runs: space 0 runs its new code,
     * space 1 its own */
    t = sp_translated(m);
    CHECK(uam_bus_write(uam_machine_bus(m), SP_FRAME(0), 4, UAM_ACC_LE,
                        ADDI(A2, A2, 50 - 16)) == UAM_OK, "rewrite space 0");
    for (unsigned r = 0; r < 6; r++) {
        sp_switch(m, r & 1);
        sp_run_want(m, r & 1, r & 1 ? 0 : 50, "after the write");
    }
    EQ64(sp_translated(m), t + 2, "only space 0's two blocks (its written page) again");
    EQ64(x->tc.dropped_code, 2, "and dropped for the write");
    CHECK(uam_bus_write(uam_machine_bus(m), SP_FRAME(0), 4, UAM_ACC_LE, ADDI(A2, A2, 1)) == UAM_OK,
          "space 0 back");
    for (unsigned r = 0; r < 6; r++) {
        sp_switch(m, r & 1);
        sp_run(m, r & 1, "after the write back");
    }
    /* the block that crosses: page 5 the same frame in every space, page 6 each one's */
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    setreg(cpu, A1, 0);
    for (unsigned r = 0; r < 3 * SP_N; r++) {
        unsigned s = r < 12 ? (r & 1) : r % SP_N;
        if (r == 2)
            t = sp_translated(m);
        if (r == 12)
            EQ64(sp_translated(m), t, "crossing, two spaces: each keeps its block");
        sp_switch(m, s);
        sp_run_cross(m, s, "crossing");
    }
    EQ64(reg(cpu, A1), 2 * 3 * SP_N, "the shared page's two instructions ran every time");

    /* one pc under two privilege levels and two code keys: each finds its own block, and a
     * lookup under the other leaves it */
    EQ64(x->tc.dropped_key, 0, "nothing dropped for another key");
    const uint32_t g = cpu->xlate_gen;
    CHECK(uam_tcache_lookup(&x->tc, X, cpu->priv, g) != NULL, "X under its level");
    CHECK(uam_tcache_lookup(&x->tc, X, cpu->priv ^ 1, g) == NULL, "X under another level: none");
    CHECK(uam_tcache_lookup(&x->tc, X, cpu->priv, g) != NULL, "X under its level: still there");
    cpu->code_key = 5;
    CHECK(uam_tcache_lookup(&x->tc, X, cpu->priv, g) == NULL, "X under another code key: none");
    cpu->code_key = 0;
    CHECK(uam_tcache_lookup(&x->tc, X, cpu->priv, g) != NULL, "X under its key: still there");
    EQ64(x->tc.dropped_key, 0, "still nothing dropped for another key");
    tm_free(m);
}

/* A snapshot taken in space 0; space 1 runs; the restore (with the test's own mapping put
 * back, as the restored guest's tables would be) runs space 0's code again. */
static void test_spaces_snapshot(bool jit)
{
    ctl c;
    uam_machine *m = sp_machine(&c, jit);
    for (unsigned r = 0; r < 4; r++) {
        sp_switch(m, r & 1);
        sp_run(m, r & 1, "before the snapshot");
    }
    sp_switch(m, 0);
    sp_run(m, 0, "at the snapshot");
    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "snapshot");
    sp_switch(m, 1);
    sp_run(m, 1, "after the snapshot");
    vmap[2] = SP_FRAME(0);
    vmap[6] = SP_FRAME6(0);
    CHECK(uam_snapshot_restore(m, snap) == UAM_OK, "restore");
    sp_run(m, 0, "restored");
    sp_switch(m, 1);
    sp_run(m, 1, "restored, then space 1");
    sp_switch(m, 0);
    sp_run(m, 0, "restored, then space 0");
    uam_snapshot_free(snap);
    tm_free(m);
}

/* ---- MIPS TLB writes (REDESIGN 18.4.3) ---------------------------------------------- */

/* A little-endian MIPS32 hart on RAM at physical 0 (kseg0 0x80000000), every exception
 * vector a branch to itself, Status 0 (kernel mode, BEV, EXL and ERL clear), EntryHi's ASID
 * 1 (the reset TLB's entries, all zero, belong to ASID 0). Mapped pages are in kuseg. */
#define M_CODE    0x80001000u
#define M_SCRATCH 0x80000F00u
#define M_REFILL  0x80000000u   /* the TLB refill vector (EXL clear) */
#define M_GENERAL 0x80000180u
#define M_LO_G    0x1u
#define M_LO_V    0x2u
#define M_LO_D    0x4u
#define M_PFN(pa) (((uint32_t)(pa) >> 12) << 6)
#define M_VD(pa)  (M_PFN(pa) | M_LO_V | M_LO_D)

enum { M_T0 = 8, M_T1 = 9, M_T2 = 10, M_T3 = 11 };

#define M_I(op, rs, rt, imm) ((uint32_t)(op) << 26 | (uint32_t)(rs) << 21 | (uint32_t)(rt) << 16 \
                              | ((uint32_t)(imm) & 0xFFFF))
#define M_ADDIU(rt, rs, imm) M_I(0x09, rs, rt, imm)
#define M_LW(rt, off, base)  M_I(0x23, base, rt, off)
#define M_BEQ(rs, rt, off)   M_I(0x04, rs, rt, off)   /* off: instructions from the slot */
#define M_NOP   0x00000000u
#define M_SPIN  0x1000FFFFu   /* b . */
#define M_TLBWI 0x42000002u
#define M_TLBWR 0x42000006u

/* Words at physical address pa, little-endian. */
static void m_put(uam_machine *m, uint32_t pa, const uint32_t *w, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        const uint8_t b[4] = { (uint8_t)w[i], (uint8_t)(w[i] >> 8), (uint8_t)(w[i] >> 16), (uint8_t)(w[i] >> 24) };
        CHECK(uam_bus_load_bytes(uam_machine_bus(m), (pa & 0x1FFFFFFFu) + 4 * i, b, 4) == UAM_OK, "load 0x%x", pa);
    }
}
#define M_PUT(m, pa, ...) m_put((m), (pa), (const uint32_t[]){ __VA_ARGS__ }, \
                                sizeof((const uint32_t[]){ __VA_ARGS__ }) / 4)

static uint32_t m_gpr(uam_machine *m, unsigned r)
{
    return (uint32_t)uam_cpu_reg_read(uam_machine_cpu(m, 0), MIPS_REG_OFF(r), 32);
}
static void m_setr(uam_machine *m, unsigned r, uint32_t v)
{
    uam_cpu_reg_write(uam_machine_cpu(m, 0), MIPS_REG_OFF(r), 32, v);
}
static void m_sysw(uam_machine *m, uint32_t id, uint32_t v)
{
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_write(uam_machine_cpu(m, 0), id, v) == UAM_OK, "write CP0 %u", (unsigned)id);
}
static uint32_t m_sysr(uam_machine *m, uint32_t id)
{
    uint64_t v = 0;
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_read(uam_machine_cpu(m, 0), id, &v) == UAM_OK, "read CP0 %u", (unsigned)id);
    return (uint32_t)v;
}

/* Run from pc for n instructions, in kernel mode with EXL clear. */
static void m_run(uam_machine *m, uint32_t pc, uint64_t n)
{
    m_sysw(m, CP0_STATUS, 0);
    uam_machine_cpu(m, 0)->pc = pc;
    uam_machine_run(m, n);
}

static uam_machine *m_machine(bool jit)
{
    uam_machine *m = tm_new_order(&uam_isa_mips32, false);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x100000) == UAM_OK, "map RAM");
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    tm_seal_at(m, M_CODE);
    for (uint32_t v = 0; v < 0x400; v += 0x80)
        M_PUT(m, M_REFILL + v, M_SPIN, M_NOP);
    /* written once: writing code drops the JIT's data TLB, which the tests look into */
    M_PUT(m, M_SCRATCH, M_TLBWI, M_SPIN, M_NOP);
    M_PUT(m, M_SCRATCH + 0x40, M_TLBWR, M_SPIN, M_NOP);
    m_sysw(m, CP0_STATUS, 0);
    m_sysw(m, CP0_ENTRYHI, 1);
    return m;
}

/* TLBWI (at M_SCRATCH) or TLBWR (at M_SCRATCH + 0x40, Random choosing an entry at or above
 * Wired) of entry idx, under ASID asid; EntryHi keeps the ASID afterwards. */
static void m_tlb_write(uam_machine *m, uint32_t at, unsigned idx, uint32_t va, unsigned asid,
                        uint32_t lo0, uint32_t lo1)
{
    m_sysw(m, CP0_INDEX, idx);
    m_sysw(m, CP0_ENTRYHI, va | asid);
    m_sysw(m, CP0_ENTRYLO0, lo0);
    m_sysw(m, CP0_ENTRYLO1, lo1);
    m_sysw(m, CP0_PAGEMASK, 0);
    m_run(m, at, 4);
    EQ64(uam_machine_cpu(m, 0)->pc, at + 4, "the TLB write ran");
}
#define m_tlbwi(m, idx, va, asid, lo0, lo1) m_tlb_write((m), M_SCRATCH, (idx), (va), (asid), (lo0), (lo1))

/* Two loads, of t0's and t3's addresses, into t1 and t2: true if both ran (no exception).
 * Run twice before a TLB write, so that the JIT's data TLB holds both pages. */
#define M_LOADS (M_CODE + 0x100)
static bool m_loads(uam_machine *m, uint32_t a, uint32_t b)
{
    m_setr(m, M_T0, a);
    m_setr(m, M_T3, b);
    m_setr(m, M_T1, 0xDEAD);
    m_setr(m, M_T2, 0xDEAD);
    m_run(m, M_LOADS, 8);
    return uam_machine_cpu(m, 0)->pc == M_LOADS + 8;
}

/* The hart took a TLB refill on a load or fetch at EPC epc. */
static void m_expect_refill(uam_machine *m, uint32_t epc, bool bd, const char *what)
{
    CHECK(uam_machine_cpu(m, 0)->pc == M_REFILL, "%s: at the refill vector (pc 0x%llx)", what,
          (unsigned long long)uam_machine_cpu(m, 0)->pc);
    EQ64((m_sysr(m, CP0_CAUSE) & CAUSE_EXC_MASK) >> CAUSE_EXC_SHIFT, EXC_TLBL, what);
    EQ64(m_sysr(m, CP0_EPC), epc, what);
    CHECK(!(m_sysr(m, CP0_CAUSE) & CAUSE_BD) == !bd, "%s: Cause.BD %s", what, bd ? "set" : "clear");
}

/* Page changes (uam_cpu_xlate_changed_page calls) so far. */
static uint64_t m_pages(uam_machine *m) { return uam_machine_cpu(m, 0)->xlate_page_calls; }

/* Data at the frames: word 0 of frame 0x20000 + 0x1000 * i is 0x100 + i. */
static void m_frames(uam_machine *m)
{
    for (uint32_t i = 0; i < 16; i++)
        M_PUT(m, 0x20000u + 0x1000u * i, 0x100u + i);
    M_PUT(m, M_LOADS, M_LW(M_T1, 0, M_T0), M_LW(M_T2, 0, M_T3), M_SPIN, M_NOP);
}
#define M_FRAME(i) (0x20000u + 0x1000u * (i))

/* A TLB write over an entry whose pages were read (their data-TLB entries made), the
 * entry's ASID the current one, another one, or G (the reads first ran under it): every
 * load of the old pages afterwards takes a refill, and a page the write leaves as it was
 * keeps its data. A page change for each valid page of an old entry that could answer
 * under the current ASID; none for another ASID's entry, an invalid half or a new page
 * nothing mapped. */
static void test_mips_old_entry(bool jit)
{
    uam_machine *m = m_machine(jit);
    m_frames(m);

    /* the current ASID: entry 1 at 0x400000, then rewritten to 0x600000 */
    m_tlbwi(m, 1, 0x00400000u, 1, M_VD(M_FRAME(0)), M_VD(M_FRAME(1)));
    for (int k = 0; k < 2; k++)
        CHECK(m_loads(m, 0x00400000u, 0x00401000u), "the old entry's pages read");
    EQ64(m_gpr(m, M_T1), 0x100, "even page");
    EQ64(m_gpr(m, M_T2), 0x101, "odd page");
    uint64_t pages = m_pages(m);
    m_tlbwi(m, 1, 0x00600000u, 1, M_VD(M_FRAME(2)), M_VD(M_FRAME(3)));
    EQ64(m_pages(m), pages + 2, "ASID: the old entry's two pages changed, the new ones appeared");
    CHECK(!m_loads(m, 0x00400000u, 0x00401000u), "the old even page: gone");
    m_expect_refill(m, M_LOADS, false, "ASID: the old even page");
    CHECK(!m_loads(m, 0x00401000u, 0x00401000u), "the old odd page: gone");
    m_expect_refill(m, M_LOADS, false, "ASID: the old odd page");
    CHECK(m_loads(m, 0x00600000u, 0x00601000u), "the new entry's pages");
    EQ64(m_gpr(m, M_T1), 0x102, "new even page");
    EQ64(m_gpr(m, M_T2), 0x103, "new odd page");

    /* G: entry 2 at 0x700000 global, written under ASID 3 and read under ASID 1, then
     * rewritten to an ASID entry elsewhere */
    m_tlbwi(m, 2, 0x00700000u, 3, M_VD(M_FRAME(4)) | M_LO_G, M_VD(M_FRAME(5)) | M_LO_G);
    m_sysw(m, CP0_ENTRYHI, 1);
    for (int k = 0; k < 2; k++)
        CHECK(m_loads(m, 0x00700000u, 0x00701000u), "the G entry's pages read");
    EQ64(m_gpr(m, M_T2), 0x105, "G odd page");
    pages = m_pages(m);
    m_tlbwi(m, 2, 0x00780000u, 1, M_VD(M_FRAME(6)), M_VD(M_FRAME(7)));
    EQ64(m_pages(m), pages + 2, "G: the old entry's two pages changed");
    CHECK(!m_loads(m, 0x00700000u, 0x00700000u), "the old G even page: gone");
    m_expect_refill(m, M_LOADS, false, "G: the old even page");
    CHECK(!m_loads(m, 0x00701000u, 0x00701000u), "the old G odd page: gone");
    m_expect_refill(m, M_LOADS, false, "G: the old odd page");

    /* another ASID: entry 3 at 0x500000 under ASID 2, read under it; back to ASID 1, the
     * entry rewritten (ASID 1, elsewhere); under ASID 2 again, its pages are gone */
    m_tlbwi(m, 3, 0x00500000u, 2, M_VD(M_FRAME(8)), M_VD(M_FRAME(9)));
    for (int k = 0; k < 2; k++)
        CHECK(m_loads(m, 0x00500000u, 0x00501000u), "ASID 2's pages read");
    EQ64(m_gpr(m, M_T1), 0x108, "ASID 2 even page");
    m_sysw(m, CP0_ENTRYHI, 1);
    CHECK(!m_loads(m, 0x00500000u, 0x00500000u), "under ASID 1: no mapping");
    m_expect_refill(m, M_LOADS, false, "ASID 1 at ASID 2's page");
    pages = m_pages(m);
    const uint64_t drops = uam_machine_cpu(m, 0)->dtlb_page_drops;
    m_tlbwi(m, 3, 0x00580000u, 1, M_VD(M_FRAME(10)), M_VD(M_FRAME(11)));
    EQ64(m_pages(m), pages, "another ASID's entry: no page changed");
    EQ64(uam_machine_cpu(m, 0)->dtlb_page_drops, drops, "another ASID's entry: no data-TLB entry dropped");
    CHECK(m_loads(m, 0x00580000u, 0x00581000u), "the rewritten entry's pages");
    EQ64(m_gpr(m, M_T2), 0x10B, "rewritten odd page");
    m_sysw(m, CP0_ENTRYHI, 2);
    CHECK(!m_loads(m, 0x00500000u, 0x00500000u), "ASID 2 again: its old page is gone");
    m_expect_refill(m, M_LOADS, false, "ASID 2: the old page");
    m_sysw(m, CP0_ENTRYHI, 1);

    /* an invalid half: entry 4's odd page not valid, the entry rewritten with it valid and
     * the even page unchanged */
    m_tlbwi(m, 4, 0x00800000u, 1, M_VD(M_FRAME(12)), M_PFN(M_FRAME(13)));
    for (int k = 0; k < 2; k++)
        CHECK(m_loads(m, 0x00800000u, 0x00800000u), "the valid half read");
    CHECK(!m_loads(m, 0x00801000u, 0x00801000u), "the invalid half faults");
    EQ64((m_sysr(m, CP0_CAUSE) & CAUSE_EXC_MASK) >> CAUSE_EXC_SHIFT, EXC_TLBL, "TLB invalid");
    EQ64(uam_machine_cpu(m, 0)->pc, M_GENERAL, "TLB invalid: the general vector");
    pages = m_pages(m);
    m_tlbwi(m, 4, 0x00800000u, 1, M_VD(M_FRAME(12)), M_VD(M_FRAME(13)));
    EQ64(m_pages(m), pages + 1, "the invalid half: one page change, for the new entry (the old one matched)");
    CHECK(m_loads(m, 0x00800000u, 0x00801000u), "both halves now");
    EQ64(m_gpr(m, M_T1), 0x10C, "the even half as it was");
    EQ64(m_gpr(m, M_T2), 0x10D, "the odd half, valid now");
    tm_free(m);
}

/* A new entry over a page another entry maps (a lower index, which tlb_match finds
 * first): the page's data-TLB entry goes and the new frame is read. And a new entry over a
 * page nothing mapped: its data is read at once. */
static void test_mips_new_entry(bool jit)
{
    uam_machine *m = m_machine(jit);
    m_frames(m);
    m_tlbwi(m, 5, 0x00900000u, 1, M_VD(M_FRAME(0)), M_VD(M_FRAME(1)));
    for (int k = 0; k < 2; k++)
        CHECK(m_loads(m, 0x00900000u, 0x00901000u), "entry 5's pages read");
    EQ64(m_gpr(m, M_T1), 0x100, "entry 5 even page");
    uint64_t pages = m_pages(m);
    m_tlbwi(m, 0, 0x00900000u, 1, M_VD(M_FRAME(2)), M_PFN(M_FRAME(3)));
    EQ64(m_pages(m), pages + 2, "entry 0 (ASID 0, not reachable) over entry 5: its two pages changed");
    CHECK(m_loads(m, 0x00900000u, 0x00900000u), "entry 0 over entry 5");
    EQ64(m_gpr(m, M_T1), 0x102, "entry 0's frame");
    CHECK(!m_loads(m, 0x00901000u, 0x00901000u), "entry 0's invalid half answers now");
    EQ64(uam_machine_cpu(m, 0)->pc, M_GENERAL, "TLB invalid over a valid page");
    /* a higher index under a lower one changes nothing */
    m_tlbwi(m, 6, 0x00900000u, 1, M_VD(M_FRAME(4)), M_VD(M_FRAME(5)));
    CHECK(m_loads(m, 0x00900000u, 0x00900000u), "entry 0 still answers");
    EQ64(m_gpr(m, M_T1), 0x102, "entry 0's frame still");

    /* a page nothing maps: a refill; then mapped, read */
    CHECK(!m_loads(m, 0x00A00000u, 0x00A00000u), "unmapped");
    m_expect_refill(m, M_LOADS, false, "an unmapped page");
    pages = m_pages(m);
    const uint64_t drops = uam_machine_cpu(m, 0)->dtlb_page_drops;
    const uint32_t xgen = uam_machine_cpu(m, 0)->xlate_gen;
    m_tlbwi(m, 7, 0x00A00000u, 1, M_VD(M_FRAME(6)), M_VD(M_FRAME(7)));
    EQ64(m_pages(m), pages, "a page nothing mapped: no page change");
    EQ64(uam_machine_cpu(m, 0)->dtlb_page_drops, drops, "no data-TLB entry dropped");
    EQ64(uam_machine_cpu(m, 0)->xlate_gen, xgen, "translated code kept");
    for (int k = 0; k < 2; k++)
        CHECK(m_loads(m, 0x00A00000u, 0x00A01000u), "mapped now");
    EQ64(m_gpr(m, M_T1), 0x106, "the new even page");
    EQ64(m_gpr(m, M_T2), 0x107, "the new odd page");
    /* TLBWR (Random above Wired) over it all: whatever it replaces, the results hold */
    m_tlb_write(m, M_SCRATCH + 0x40, 0, 0x00A00000u, 1, M_VD(M_FRAME(8)), M_VD(M_FRAME(9)));
    CHECK(m_loads(m, 0x00A00000u, 0x00A01000u), "after TLBWR");
    CHECK(m_gpr(m, M_T1) == 0x106 || m_gpr(m, M_T1) == 0x108, "even page: one of the two entries");
    tm_free(m);
}

/* A block that stopped at a page nothing maps: a branch at the end of a page whose delay
 * slot lies on it (the slot's fetch takes a refill, BD), and straight code running into it.
 * Another entry then maps the page: the branch and its slot run (the block must not keep
 * the end where it trapped), and so does the code after the page boundary. */
static void test_mips_fetch_appeared(bool jit)
{
    uam_machine *m = m_machine(jit);
    m_tlbwi(m, 1, 0x00B00000u, 1, M_VD(M_FRAME(0)), M_VD(M_FRAME(1)));
    M_PUT(m, M_FRAME(1) + 0xFF4u, M_ADDIU(M_T1, M_T1, 1), M_ADDIU(M_T1, M_T1, 1), M_BEQ(0, 0, 1));   /* to 0xB02004 */
    M_PUT(m, M_FRAME(2), M_ADDIU(M_T2, M_T2, 1), M_SPIN, M_NOP, M_SPIN, M_NOP);
    m_setr(m, M_T1, 0);
    m_setr(m, M_T2, 0);
    for (int k = 0; k < 2; k++) {
        m_run(m, 0x00B01FFCu, 8);
        m_expect_refill(m, 0x00B01FFCu, true, "the slot's page unmapped");
        m_run(m, 0x00B01FF4u, 8);
        m_expect_refill(m, 0x00B01FFCu, true, "the slot's page unmapped, from the block's start");
    }
    EQ64(m_gpr(m, M_T1), 4, "the instructions before the branch ran");
    EQ64(m_gpr(m, M_T2), 0, "the slot did not run");
    const uint64_t pages = m_pages(m);
    m_tlbwi(m, 2, 0x00B02000u, 1, M_VD(M_FRAME(2)), M_VD(M_FRAME(3)));
    EQ64(m_pages(m), pages, "the slot's page appeared: no page change");
    m_run(m, 0x00B01FFCu, 8);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x00B02004u, "the branch and its slot ran");
    EQ64(m_gpr(m, M_T2), 1, "the slot");
    m_run(m, 0x00B01FF4u, 8);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x00B02004u, "from the block's start too");
    EQ64(m_gpr(m, M_T1), 6, "the instructions before the branch");
    EQ64(m_gpr(m, M_T2), 2, "the slot again");

    /* straight code over the end of entry 3's odd page into a page nothing maps */
    m_tlbwi(m, 3, 0x00C00000u, 1, M_VD(M_FRAME(4)), M_VD(M_FRAME(5)));
    M_PUT(m, M_FRAME(5) + 0xFF8u, M_ADDIU(M_T1, M_T1, 1), M_ADDIU(M_T1, M_T1, 1));
    M_PUT(m, M_FRAME(6), M_ADDIU(M_T2, M_T2, 1), M_SPIN, M_NOP);
    m_setr(m, M_T1, 0);
    m_setr(m, M_T2, 0);
    for (int k = 0; k < 2; k++) {
        m_run(m, 0x00C01FF8u, 8);
        m_expect_refill(m, 0x00C02000u, false, "the next page unmapped");
    }
    EQ64(m_gpr(m, M_T1), 4, "the code before the page boundary ran");
    m_tlbwi(m, 4, 0x00C02000u, 1, M_VD(M_FRAME(6)), M_VD(M_FRAME(7)));
    m_run(m, 0x00C01FF8u, 7);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x00C02004u, "ran on into the mapped page");
    EQ64(m_gpr(m, M_T1), 6, "before the boundary");
    EQ64(m_gpr(m, M_T2), 1, "after it");
    tm_free(m);
}

/* A snapshot taken while a page has no translation; the page then mapped and read; the
 * restore takes the mapping away again, and a read of the page takes a refill (the data
 * TLB must not keep what it filled after the snapshot). */
static void test_mips_appeared_snapshot(bool jit)
{
    uam_machine *m = m_machine(jit);
    m_frames(m);
    m_tlbwi(m, 1, 0x00400000u, 1, M_VD(M_FRAME(0)), M_VD(M_FRAME(1)));
    for (int k = 0; k < 2; k++)
        CHECK(m_loads(m, 0x00400000u, 0x00401000u), "entry 1's pages");
    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "snapshot");
    m_tlbwi(m, 2, 0x00D00000u, 1, M_VD(M_FRAME(2)), M_VD(M_FRAME(3)));
    for (int k = 0; k < 2; k++)
        CHECK(m_loads(m, 0x00D00000u, 0x00D01000u), "the page that appeared");
    EQ64(m_gpr(m, M_T1), 0x102, "its data");
    CHECK(uam_snapshot_restore(m, snap) == UAM_OK, "restore");
    CHECK(!m_loads(m, 0x00D00000u, 0x00D00000u), "after the restore: not mapped");
    m_expect_refill(m, M_LOADS, false, "the restored TLB");
    CHECK(m_loads(m, 0x00400000u, 0x00401000u), "entry 1's pages still");
    EQ64(m_gpr(m, M_T2), 0x101, "entry 1's odd page");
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
        test_hart_late(jit, false);
        test_hart_late(jit, true);
        test_page_remap(jit);
        test_page_remap_big(jit);
        test_page_snapshot(jit);
        test_page_appeared(jit);
        test_spaces_one_pc(jit);
        test_spaces_snapshot(jit);
        test_mips_old_entry(jit);
        test_mips_new_entry(jit);
        test_mips_fetch_appeared(jit);
        test_mips_appeared_snapshot(jit);
    }
    printf("test_xlate: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
