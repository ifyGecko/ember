/*
 * test_space_tools.c - The tools that take an address space, on a machine of two harts of
 * one ISA, each executing in a space of its own with the same map (RAM and a device at
 * the same addresses): a guard and a watch on a space see the accesses of the hart that
 * executes there and none of the other's, a virtual range is translated through a hart of
 * the space (refused on a space no hart executes in, and for a space of another machine);
 * a guarded heap on the second space; uam_debug_read and _write through each hart reach
 * that hart's memory; the uninitialised-read check fills the unwritten RAM of both spaces;
 * the runner's device trace names the space of each access; uam_space_hart and
 * uam_space_reg_hart; access rules on a space by space= (and hart=, which takes its hart's
 * space), and the runner's selectors resolved there. And a device that serves each hart its own registers at one address
 * (the local APIC window) picks them by the master of the access, not by which hart runs.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/debug.h"
#include "uam/dev/apic.h"
#include "uam/guard.h"
#include "uam/heap.h"
#include "uam/isa/riscv.h"
#include "uam/name.h"
#include "uam/rules.h"
#include "uam/snapshot.h"
#include "uam/uninit.h"

#include "trace.h"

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

/* ---- RV32 ---------------------------------------------------------------------------- */

enum { RZ = 0, T1 = 6, T2 = 7, S0 = 8, S1 = 9, S2 = 18, T3 = 28 };

static uint32_t rv_i(unsigned op, unsigned f3, unsigned rd, unsigned rs1, int32_t imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}
static uint32_t rv_s(unsigned f3, unsigned rs2, unsigned rs1, int32_t off)
{
    return ((uint32_t)off >> 5 & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12
         | ((uint32_t)off & 0x1F) << 7 | 0x23;
}
static uint32_t ADDI(unsigned rd, unsigned rs, int32_t v)   { return rv_i(0x13, 0, rd, rs, v); }
static uint32_t LUI(unsigned rd, uint32_t imm20)            { return imm20 << 12 | rd << 7 | 0x37; }
static uint32_t SW(unsigned rs2, int32_t off, unsigned rs1) { return rv_s(2, rs2, rs1, off); }
static uint32_t LW(unsigned rd, int32_t off, unsigned rs1)  { return rv_i(0x03, 2, rd, rs1, off); }
static uint32_t JAL(unsigned rd, int32_t o)
{
    uint32_t u = (uint32_t)o;
    return (u >> 20 & 1) << 31 | (u >> 1 & 0x3FF) << 21 | (u >> 11 & 1) << 20
         | (u >> 12 & 0xFF) << 12 | rd << 7 | 0x6F;
}

/* ---- the machine ---------------------------------------------------------------------- */

#define PROG  0x80000000u   /* RAM "ram" of each space: the program, then DATA */
#define DATA  0x80001000u
#define FRESH 0x80100000u   /* RAM "fresh" of each space: never written */
#define DEV   0x10000000u   /* a device of each space: "deva" in the first, "devb" in b */

typedef struct reg_dev {
    uam_device dev;
    uint64_t   last;
    int        writes;
} reg_dev;

static uam_status reg_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    *val = (((reg_dev *)d)->last >> (8 * (off & 3))) & uam_mask(8 * size);
    return UAM_OK;
}

static uam_status reg_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)off; (void)size;
    ((reg_dev *)d)->last = val;
    ((reg_dev *)d)->writes++;
    return UAM_OK;
}

static const uam_device_ops reg_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-reg", .flags = UAM_BRICK_STATELESS },
    .read = reg_read, .write = reg_write, .peek = reg_read,
};

typedef struct two {
    uam_world   *w;
    uam_machine *m;
    uam_space   *a, *b, *c;   /* c: RAM only, no hart executes there */
    uam_hart    *h0, *h1;
    reg_dev     *da, *db;
} two;

/*
 * Each hart, in its own space, with its own value v (hart0 0x11, hart1 0x22):
 *     lui s0, DATA ; lui s1, DEV ; lui s2, FRESH ; t1 = v
 *     loop: sw t1, 0(s0) ; lw t2, 4(s0) ; sw t1, 0(s1) ; lw t3, 0(s2) ; jal loop
 */
static void build(two *t)
{
    memset(t, 0, sizeof(*t));
    t->w = uam_world_new();
    t->m = uam_machine_new(t->w, "main");
    uam_machine_add_harts(t->m, &uam_isa_rv32, 2);
    t->a = uam_machine_space(t->m);
    t->b = uam_space_new(t->m, "b");
    t->c = uam_space_new(t->m, "c");
    t->h0 = uam_machine_hart(t->m, 0);
    t->h1 = uam_machine_hart(t->m, 1);
    uam_hart_set_space(t->h1, t->b);
    uam_space *sp[2] = { t->a, t->b };
    for (int i = 0; i < 2; i++) {
        uam_space_map_ram(sp[i], "ram", PROG, 0x2000);
        uam_space_map_ram(sp[i], "fresh", FRESH, 0x1000);
        const uint32_t p[] = {
            LUI(S0, DATA >> 12), LUI(S1, DEV >> 12), LUI(S2, FRESH >> 12),
            ADDI(T1, RZ, i ? 0x22 : 0x11),
            /* loop */ SW(T1, 0, S0), LW(T2, 4, S0), SW(T1, 0, S1), LW(T3, 0, S2), JAL(RZ, -16),
        };
        CHECK(uam_space_load_bytes(sp[i], PROG, p, sizeof(p)) == UAM_OK, "program loaded");
    }
    uam_space_map_ram(t->c, "ram", PROG, 0x1000);
    t->da = uam_device_new(t->m, "deva", sizeof(reg_dev), &reg_ops);
    t->db = uam_device_new(t->m, "devb", sizeof(reg_dev), &reg_ops);
    uam_space_map_device(t->a, &t->da->dev, DEV, 0x1000, NULL);
    uam_space_map_device(t->b, &t->db->dev, DEV, 0x1000, NULL);
    uam_machine_set_reset_pc(t->m, PROG);
    CHECK(uam_world_seal(t->w) == UAM_OK, "sealed");
    uam_machine_set_quantum(t->m, 16);
}

/* ---- guards and watches ---------------------------------------------------------------- */

typedef struct hits {
    int by_cpu[2];      /* hits of the watch, by the hart that made the access */
    int heap_by_cpu[2];
} hits;

static void on_hit(void *ctx, uam_machine *m, const uam_guard_hit *h)
{
    (void)m;
    hits *s = ctx;
    if (h->cpu > 1)
        return;
    if (h->kind == UAM_GUARD_ACCESS && h->action == UAM_GUARD_LOG)
        s->by_cpu[h->cpu]++;
    else if (h->kind != UAM_GUARD_ACCESS)
        s->heap_by_cpu[h->cpu]++;
}

static void test_guards(void)
{
    two t;
    build(&t);
    char err[256];
    hits hs = { { 0 }, { 0 } };
    CHECK(uam_machine_add_guard_observer(t.m, on_hit, &hs) >= 0, "an observer of the hits");
    uam_machine_set_guard_log(t.m, NULL);

    /* A watch (LOG) on b's DATA, virtual: translated through hart1, b's hart. */
    uam_instrument *on_b = uam_guard_set_create(t.m, "guards-b", uam_space_brick(t.b));
    CHECK(on_b && uam_instrument_target(on_b) == uam_space_brick(t.b), "a guard set on b");
    uam_guard_spec watch = { .addr = DATA, .len = 4, .dir = UAM_GUARD_WRITE,
                             .action = UAM_GUARD_LOG, .name = "watch-b" };
    CHECK(uam_guard_add(on_b, &watch, err, sizeof(err)) > 0, "a watch on b: %s", err);
    /* A STOP guard on b's DATA + 4 (read). */
    uam_guard_spec stop = { .addr = DATA + 4, .len = 4, .phys = true, .dir = UAM_GUARD_READ,
                            .action = UAM_GUARD_STOP, .name = "stop-b" };
    int stop_id = uam_guard_add(on_b, &stop, err, sizeof(err));
    CHECK(stop_id > 0, "a guard on b: %s", err);

    /* Refusals: a virtual range on a space no hart executes in, a set on a space of
     * another machine. A physical range on c is fine. */
    uam_instrument *on_c = uam_guard_set_create(t.m, "guards-c", uam_space_brick(t.c));
    uam_guard_spec onc = { .addr = PROG, .len = 4, .dir = UAM_GUARD_RW, .action = UAM_GUARD_LOG };
    CHECK(uam_guard_add(on_c, &onc, err, sizeof(err)) < 0 && strstr(err, "space c"),
          "a virtual guard on a space no hart executes in is refused: %s", err);
    onc.phys = true;
    int onc_id = uam_guard_add(on_c, &onc, err, sizeof(err));
    CHECK(onc_id > 0, "a physical guard on c: %s", err);
    CHECK(uam_guard_remove(on_c, onc_id) && !uam_guard_remove(on_b, onc_id), "removed, once");
    uam_instrument_remove(on_c);
    uam_machine *other = tm_new(&uam_isa_rv32);
    CHECK(!uam_guard_set_create(t.m, "guards-x", uam_space_brick(uam_machine_space(other))),
          "a guard set on another machine's space is refused (an error line)");
    tm_free(other);
    uam_instrument *on_a = uam_guard_set_create(t.m, "guards", NULL);

    uam_stop_reason why = uam_machine_run(t.m, 100000);
    const uam_guard_hit *last = uam_machine_guard_last_hit(t.m);
    CHECK(why == UAM_STOP_GUARD && last && last->id == stop_id && last->cpu == 1,
          "the guard on b stops hart1 (stop %d, cpu %u)", (int)why, last ? last->cpu : 99);
    CHECK(hs.by_cpu[1] >= 1 && hs.by_cpu[0] == 0, "the watch on b sees hart1 only (%d, %d)",
          hs.by_cpu[0], hs.by_cpu[1]);

    /* Without the guard, a watch on the first space (a set on NULL) sees hart0 only. */
    CHECK(uam_guard_remove(on_b, stop_id), "the stop guard removed");
    uam_guard_spec wa = { .addr = DATA, .len = 4, .dir = UAM_GUARD_WRITE,
                          .action = UAM_GUARD_LOG, .name = "watch-a" };
    CHECK(uam_guard_add(on_a, &wa, err, sizeof(err)) > 0, "a watch on the first: %s", err);
    hs = (hits){ { 0 }, { 0 } };
    uam_machine_run(t.m, 20000);
    CHECK(hs.by_cpu[0] > 0 && hs.by_cpu[1] > 0, "each watch sees its hart (%d, %d)",
          hs.by_cpu[0], hs.by_cpu[1]);
    uam_guard_remove_all(on_a);
    uam_instrument_remove(on_b);
    hs = (hits){ { 0 }, { 0 } };
    uam_machine_run(t.m, 20000);
    CHECK(hs.by_cpu[0] == 0 && hs.by_cpu[1] == 0, "no guard, no hit");

    /* A guarded heap on b: its arena is b's DATA page; the accesses there are hart1's. */
    uam_heap_opts o = UAM_HEAP_OPTS_INIT;
    o.base = DATA;
    o.size = 0x100;
    o.phys = true;
    o.action = UAM_GUARD_LOG;
    uam_instrument *heap = uam_heap_create(t.m, "heap", uam_space_brick(t.b), &o, err,
                                           sizeof(err));
    CHECK(heap != NULL && uam_instrument_target(heap) == uam_space_brick(t.b),
          "a heap on b: %s", err);
    if (heap)
        uam_heap_arm(heap, true);
    uam_heap_opts bad = o;
    bad.phys = false;
    CHECK(!uam_heap_create(t.m, "regs", uam_space_brick(t.c), &bad, err, sizeof(err))
          && !uam_machine_find_instrument(t.m, "regs"), "a virtual heap on c is refused");
    uam_machine_run(t.m, 20000);
    CHECK(hs.heap_by_cpu[1] > 0 && hs.heap_by_cpu[0] == 0,
          "the heap on b sees hart1's accesses only (%d, %d)", hs.heap_by_cpu[0],
          hs.heap_by_cpu[1]);
    uam_instrument_remove(heap);
    uam_world_free(t.w);
}

/* ---- the debugger's memory ------------------------------------------------------------- */

static void test_debug(void)
{
    two t;
    build(&t);
    uam_machine_run(t.m, 20000);
    uint32_t va = 0, vb = 0;
    CHECK(uam_debug_read(t.h0, DATA, false, &va, 4, NULL, 0) == 4 && va == 0x11,
          "hart0 reads its own DATA (%#x)", va);
    CHECK(uam_debug_read(t.h1, DATA, true, &vb, 4, NULL, 0) == 4 && vb == 0x22,
          "hart1 reads its own DATA (%#x)", vb);
    const uint32_t x = 0x5a5a5a5a;
    CHECK(uam_debug_write(t.h1, DATA + 8, false, &x, 4, NULL, 0) == 4, "a write through hart1");
    va = vb = 0;
    uam_debug_read(t.h0, DATA + 8, true, &va, 4, NULL, 0);
    uam_debug_read(t.h1, DATA + 8, true, &vb, 4, NULL, 0);
    CHECK(va == 0 && vb == x, "it reached b's memory only (%#x, %#x)", va, vb);
    uint64_t v = 0;
    CHECK(uam_debug_read(t.h1, DEV, true, &v, 4, NULL, 0) == 4 && v == 0x22,
          "hart1's device, through its peek (%#llx)", (unsigned long long)v);

    CHECK(uam_space_hart(t.a) == t.h0 && uam_space_hart(t.b) == t.h1 && !uam_space_hart(t.c),
          "uam_space_hart: the hart that executes there, none for c");
    CHECK(!uam_space_reg_hart(t.a) && !uam_space_reg_hart(t.b), "no register space");
    uam_world_free(t.w);
}

/* ---- the uninitialised-read check ------------------------------------------------------ */

static void test_uninit(void)
{
    two t;
    build(&t);
    uam_instrument *u = uam_uninit_create(t.m, "uninit", NULL, UAM_UNINIT_DEFAULT_PATTERN);
    CHECK(u && !uam_instrument_altering(u) && !strcmp(uam_brick_type_name(&u->brick), "uninit"),
          "uninit on every space, observing");
    CHECK(!uam_uninit_create(t.m, "uninit-2", NULL, 0), "a second one is refused");
    uam_uninit_boot_done(u);
    CHECK(uam_uninit_arm(u) == UAM_OK && uam_instrument_altering(u), "armed: altering");
    uam_machine_run(t.m, 20000);
    const uint64_t t3a = uam_cpu_reg_read(uam_hart_cpu(t.h0), T3 * 4, 32);
    const uint64_t t3b = uam_cpu_reg_read(uam_hart_cpu(t.h1), T3 * 4, 32);
    CHECK(t3a == UAM_UNINIT_DEFAULT_PATTERN && t3b == UAM_UNINIT_DEFAULT_PATTERN,
          "the unwritten RAM of both spaces reads the fill (%#llx, %#llx)",
          (unsigned long long)t3a, (unsigned long long)t3b);
    size_t n = 0;
    const uam_uninit_touch *tc = uam_uninit_touches(u, &n, NULL);
    bool cpu0 = false, cpu1 = false;
    for (size_t i = 0; i < n; i++) {
        cpu0 |= tc[i].cpu == 0 && tc[i].paddr == FRESH;
        cpu1 |= tc[i].cpu == 1 && tc[i].paddr == FRESH;
    }
    CHECK(cpu0 && cpu1, "a touch in each space (%zu touches)", n);
    uam_uninit_disarm(u);
    CHECK(!uam_instrument_altering(u), "disarmed: observing");
    uam_world_free(t.w);

    /* On space b alone: only hart1's reads see the fill. */
    build(&t);
    CHECK(!uam_uninit_create(t.m, "uninit", uam_hart_brick(t.h0), 0), "a hart is no target");
    u = uam_uninit_create(t.m, "uninit", uam_space_brick(t.b), UAM_UNINIT_DEFAULT_PATTERN);
    CHECK(u && uam_instrument_target(u) == uam_space_brick(t.b), "uninit on b");
    uam_uninit_boot_done(u);
    /* The snapshot rule: one taken disarmed lacks it, one taken armed has it. */
    uam_snapshot *plain = NULL, *armed = NULL;
    CHECK(uam_snapshot_take(t.m, &plain) == UAM_OK, "a snapshot, disarmed");
    CHECK(uam_snapshot_restore(t.m, plain) == UAM_OK, "restored (now cached)");
    CHECK(uam_uninit_arm(u) == UAM_OK, "armed on b");
    CHECK(uam_snapshot_restore(t.m, plain) != UAM_OK && uam_snapshot_error()
          && strstr(uam_snapshot_error(), "uninit \"uninit\""),
          "armed, the cached disarmed snapshot is refused: %s",
          uam_snapshot_error() ? uam_snapshot_error() : "");
    uam_machine_run(t.m, 20000);
    const uint64_t t3a2 = uam_cpu_reg_read(uam_hart_cpu(t.h0), T3 * 4, 32);
    const uint64_t t3b2 = uam_cpu_reg_read(uam_hart_cpu(t.h1), T3 * 4, 32);
    CHECK(t3a2 == 0 && t3b2 == UAM_UNINIT_DEFAULT_PATTERN, "only b reads the fill (%#llx, %#llx)",
          (unsigned long long)t3a2, (unsigned long long)t3b2);
    CHECK(uam_snapshot_take(t.m, &armed) == UAM_OK, "a snapshot, armed");
    uam_uninit_disarm(u);
    CHECK(uam_snapshot_restore(t.m, armed) != UAM_OK, "disarmed, the armed snapshot is refused");
    CHECK(uam_snapshot_restore(t.m, plain) == UAM_OK, "the disarmed one fits again");
    uam_snapshot_free(plain);
    uam_snapshot_free(armed);
    uam_instrument_remove(u);
    CHECK(!uam_machine_find_instrument_type(t.m, "uninit"), "removed");
    uam_world_free(t.w);
}

/* ---- the device trace ------------------------------------------------------------------ */

static void test_trace(void)
{
    two t;
    build(&t);
    FILE *out = tmpfile();
    static rtrace rt;
    memset(&rt, 0, sizeof(rt));
    rt.flags = RT_MMIO | RT_MMIO_SUM;
    CHECK(rtrace_place(&rt, t.m, NULL, out) && rt.inst
          && uam_machine_find_instrument(t.m, "run-trace") == rt.inst
          && !uam_instrument_target(rt.inst) && !uam_instrument_altering(rt.inst),
          "the runner's trace, an observing instrument on the machine");
    uam_machine_run(t.m, 2000);
    rtrace_finish(&rt);
    rtrace_remove(&rt);
    CHECK(!rt.inst && !uam_machine_ninstruments(t.m), "removed");
    fflush(out);
    rewind(out);
    char line[512];
    bool in_a = false, in_b = false, wrong = false, sum_b = false;
    while (fgets(line, sizeof(line), out)) {
        if (strstr(line, "mmio: w 4 0x10000000 deva+0x0 = 0x00000011"))
            in_a |= strstr(line, " space=bus") != NULL, wrong |= !strstr(line, " space=bus");
        if (strstr(line, "mmio: w 4 0x10000000 devb+0x0 = 0x00000022"))
            in_b |= strstr(line, " space=b") != NULL, wrong |= !strstr(line, " space=b ");
        if (strstr(line, "mmio:   0x10000000 devb+0x0") && strstr(line, " space=b"))
            sum_b = true;
    }
    fclose(out);
    CHECK(in_a && in_b && !wrong, "each trace line names its space (bus %d, b %d, wrong %d)",
          in_a, in_b, wrong);
    CHECK(sum_b, "the summary names the space of a register");
    uam_world_free(t.w);
}

/* ---- a device that tells the harts apart ------------------------------------------------ */

/* Two harts in one space each read the APIC ID register through the window: each gets its
 * own APIC's. Each hart's run is its own quantum, so the hart running is the reader; the
 * window asks the record. */
static void test_lapic_window(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = uam_machine_new(w, "main");
    uam_machine_add_harts(m, &uam_isa_rv32, 2);
    uam_space *s = uam_machine_space(m);
    uam_space_map_ram(s, "ram", PROG, 0x1000);
    uam_device *l[2] = { uam_lapic_create(m, "lapic0", 100000000, 5),
                         uam_lapic_create(m, "lapic1", 100000000, 7) };
    uam_device *win = uam_lapic_window_create(m, "lapic-window", l, 2);
    CHECK(l[0] && l[1] && win, "the APICs and the window placed");
    uam_space_map_device(s, win, 0xFEE00000u, UAM_LAPIC_SIZE, NULL);
    const uint32_t p[] = { LUI(S1, 0xFEE00), LW(T3, 0x20, S1), JAL(RZ, 0) };
    CHECK(uam_space_load_bytes(s, PROG, p, sizeof(p)) == UAM_OK, "program loaded");
    uam_machine_set_reset_pc(m, PROG);
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    uam_machine_set_quantum(m, 16);
    uam_machine_run(m, 2000);
    const uint64_t id0 = uam_cpu_reg_read(uam_hart_cpu(uam_machine_hart(m, 0)), T3 * 4, 32);
    const uint64_t id1 = uam_cpu_reg_read(uam_hart_cpu(uam_machine_hart(m, 1)), T3 * 4, 32);
    CHECK(id0 >> 24 == 5 && id1 >> 24 == 7, "each hart reads its own APIC's ID (%#llx, %#llx)",
          (unsigned long long)id0, (unsigned long long)id1);
    uam_world_free(w);
}

/* ---- rules and selectors on a space ----------------------------------------------------- */

static void test_rules_space(void)
{
    two t;
    build(&t);
    char err[300];
    uam_instrument *rs = uam_rules_create(t.m, "rules", NULL);
    CHECK(rs != NULL, "a rule set");
    /* t1 stored to DATA: in b by hart1 (0x22), in the first space by hart0 (0x11). */
    const int on_b = uam_rules_add(rs, "write=0x80001000,len=4,space=b,if value!=0x22,stop", err,
                                   sizeof(err));
    CHECK(on_b >= 0, "an access rule on b, virtual through hart1: %s", err);
    const int by_h1 = uam_rules_add(rs, "write=p:0x80001000,len=4,hart=hart1,name=h1,log value",
                                    err, sizeof(err));
    CHECK(by_h1 >= 0, "hart=hart1: in hart1's space: %s", err);
    const int first = uam_rules_add(rs, "write=p:0x80001000,len=4,name=first,log value", err,
                                    sizeof(err));
    CHECK(first >= 0, "no selector: the first space: %s", err);
    CHECK(uam_rules_add(rs, "write=0x80000000,space=c,stop", err, sizeof(err)) < 0
          && strstr(err, "no processor executes in space c"),
          "a virtual range on a space no hart executes in: %s", err);
    CHECK(uam_rules_add(rs, "write=p:0x80000000,space=c,hart=hart1,stop", err, sizeof(err)) < 0
          && strstr(err, "hart1 executes in b"), "hart= and space= that do not go together: %s",
          err);
    FILE *out = tmpfile();
    uam_rules_set_log(rs, out);
    uam_stop_reason why = uam_machine_run(t.m, 4000);
    uam_rule_info a, b, c;
    CHECK(uam_rules_get(rs, (size_t)on_b, &a) && uam_rules_get(rs, (size_t)by_h1, &b)
          && uam_rules_get(rs, (size_t)first, &c), "infos");
    CHECK(why != UAM_STOP_HOOK && a.arrivals > 0 && b.fired > 0 && c.fired > 0,
          "each sees its space's stores (%s; %llu %llu %llu)", uam_stop_reason_str(why),
          (unsigned long long)a.arrivals, (unsigned long long)b.fired,
          (unsigned long long)c.fired);
    char text[4096] = "";
    rewind(out);
    text[fread(text, 1, sizeof(text) - 1, out)] = '\0';
    fclose(out);
    CHECK(strstr(text, "rule h1: cpu 1 ") && strstr(text, "value=0x22")
          && !strstr(text, "rule h1: cpu 0 ") && strstr(text, "rule first: cpu 0 ")
          && !strstr(text, "rule first: cpu 1 "), "each rule logs its hart's stores:\n%.400s", text);

    /* The selectors as a tool resolves them on this machine. */
    uam_name_sel sel = { 0 };
    uam_name_where wh;
    strcpy(sel.space, "c");
    CHECK(uam_name_select(t.m, &sel, &wh, err, sizeof(err)) && wh.space == t.c && !wh.xlate,
          "space=c: no hart to translate through");
    strcpy(sel.space, "b");
    CHECK(uam_name_select(t.m, &sel, &wh, err, sizeof(err)) && wh.space == t.b && wh.xlate == t.h1,
          "space=b: through hart1");
    uam_world_free(t.w);
}

int main(void)
{
    test_guards();
    test_debug();
    test_uninit();
    test_trace();
    test_lapic_window();
    test_rules_space();
    printf("test_space_tools: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
