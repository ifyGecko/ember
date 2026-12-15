/*
 * test_keep.c - The kept brick of a hart's memory caches (REDESIGN 18.2): the core's part.
 *
 * The hart parameter (uam_hart_set_caches: before sealing only; sealing refuses KEPT on an
 * ISA that cannot keep, naming the hart and its ISA), and uam_cpu_xlate_changed_scopes on
 * a kept hart and on a flushed one: the data-TLB entries of the changed scopes and of
 * scope 0 go, the others stay; a change of scopes nothing holds keeps every entry; a full
 * change empties everything; a flushed hart takes a full change. The guest is RV32 with a
 * translate of the test's own that gives each page of a window a scope, and an ISA that
 * says it keeps (no ISA of the tree keeps yet). Every sequence that keeps the rules (a
 * remapped page's scope named) runs on the interpreter and on the JIT, kept and flushed,
 * with equal results and equal state digests; the one that breaks them (a page remapped,
 * its scope not named) reads the old page on a kept hart's JIT, as decision 1 allows.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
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

/* ---- RV32 ------------------------------------------------------------------------ */

enum { ZERO = 0, T0 = 5, A0 = 10, A1 = 11, A2 = 12, A3 = 13, S2 = 18 };   /* s2..s6: bases */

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
#define J(at, to) JAL(ZERO, (at), (to))

#define RAM      0x80000000u
#define RAM_SIZE 0x00010000u
#define X        0x80001000u
#define END      0x80002000u
#define VWIN     0x40000000u
#define PHYS2    0x90000000u   /* 2 MiB the window maps to */

static void put(uam_bus *bus, uint32_t at, const uint32_t *w, size_t n)
{
    for (size_t i = 0; i < n; i++)
        CHECK(uam_bus_load_bytes(bus, at + 4 * i, &w[i], 4) == UAM_OK, "load 0x%x", at);
}
#define PUT(bus, at, ...) put((bus), (at), (const uint32_t[]){ __VA_ARGS__ }, \
                              sizeof((const uint32_t[]){ __VA_ARGS__ }) / 4)

static uint32_t reg(uam_cpu *c, unsigned r) { return (uint32_t)uam_cpu_reg_read(c, 4 * r, 32); }
static void setreg(uam_cpu *c, unsigned r, uint32_t v) { uam_cpu_reg_write(c, 4 * r, 32, v); }

/* ---- an ISA that keeps: the window's page i through vmap[i], of scope scope_of[i] ---- */

static uint32_t vmap[16];
static uint8_t  scope_of[16];
static bool     keeps = true;

static uam_status kp_translate(uam_cpu *cpu, uint64_t va, uam_xlate_kind kind, uam_xlate *out)
{
    (void)cpu; (void)kind;
    out->regs_only = true;
    if (va < VWIN || va >= VWIN + 0x10000u) {
        out->paddr = va;
        out->fixed = true;
        return UAM_OK;
    }
    const uint32_t i = (uint32_t)(va - VWIN) >> 12;
    out->paddr = vmap[i] | (va & 0xFFFu);
    out->scope = scope_of[i];
    return UAM_OK;
}

static bool kp_keeps(const uam_cpu *cpu)
{
    (void)cpu;
    return keeps;
}

static uam_isa kp_isa;

static void kp_init(void)
{
    kp_isa = uam_isa_rv32;
    kp_isa.name = "rv32-keep";
    kp_isa.translate = kp_translate;
    kp_isa.keeps_scopes = kp_keeps;
    keeps = true;
    /* pages 1, 2, 3 of scopes 1, 2, 3; page 4 of scope 0; page 5 of scope 64 */
    memset(scope_of, 0, sizeof(scope_of));
    scope_of[1] = 1, scope_of[2] = 2, scope_of[3] = 3, scope_of[5] = 64;
    for (uint32_t i = 0; i < 16; i++)
        vmap[i] = PHYS2 + 0x1000u * i;
}

/* The machine, sealed: word 0 of page i is 0x1000 + i in its frame and 0x2000 + i in its
 * other one (1 MiB up). X loads pages 1, 2, 3, 4 and 5 into a0, a1, a2, a3 and t0. */
static uam_machine *build(bool jit, uam_hart_caches caches)
{
    uam_machine *m = tm_new(&kp_isa);
    if (!m)
        exit(1);
    CHECK(uam_hart_set_caches(uam_machine_hart(m, 0), caches) == UAM_OK, "set caches");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", RAM, RAM_SIZE) == UAM_OK, "map RAM");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram2", PHYS2, 0x200000) == UAM_OK, "map RAM 2");
    tm_seal_at(m, X);
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    uam_bus *bus = uam_machine_bus(m);
    for (uint32_t i = 0; i < 16; i++) {
        PUT(bus, vmap[i], 0x1000u + i);
        PUT(bus, vmap[i] + 0x100000u, 0x2000u + i);
    }
    PUT(bus, X, LW(A0, 0, S2), LW(A1, 0, S2 + 1), LW(A2, 0, S2 + 2), LW(A3, 0, S2 + 3),
        LW(T0, 0, S2 + 4), J(X + 20, END));
    PUT(bus, END, J(END, END));
    for (unsigned i = 0; i < 5; i++)
        setreg(uam_machine_cpu(m, 0), S2 + i, VWIN + 0x1000u * (i + 1));
    return m;
}

static void run_x(uam_machine *m)
{
    uam_machine_cpu(m, 0)->pc = X;
    uam_machine_run(m, 20);
    EQ64(uam_machine_cpu(m, 0)->pc, END, "ran to the end");
}

/* What the loads read: page 1..5's word 0 (0x100i: the frame, 0x200i: the other). */
typedef struct reads { uint32_t p[5]; } reads;
static reads reads_of(uam_machine *m)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    return (reads){ { reg(c, A0), reg(c, A1), reg(c, A2), reg(c, A3), reg(c, T0) } };
}

/* Does a read entry of any data-TLB set hold the window's page i? */
static bool held(uam_machine *m, unsigned i)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    const uint64_t vpage = (VWIN >> 12) + i;
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++)
        if (*uam_cpu_dtlb_ent(c, s, UAM_DTLB_RT, (unsigned)vpage & (UAM_DTLB_SIZE - 1)) == vpage)
            return true;
    return false;
}

static void remap(uam_machine *m, unsigned i)
{
    (void)m;
    vmap[i] ^= 0x100000u;
}

#define BIT(n) (UINT64_C(1) << ((n) - 1))

/* ---- the parameter and the fit check ------------------------------------------------ */

static void test_param(void)
{
    kp_init();
    /* an ISA without keeps_scopes: refused, naming the hart and the ISA */
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_hart *h = uam_machine_hart(m, 0);
    EQ64(uam_hart_caches_of(h), UAM_CACHES_FLUSHED, "flushed by default");
    CHECK(uam_hart_set_caches(h, (uam_hart_caches)7) == UAM_ERR_INVALID, "no such mode");
    CHECK(uam_hart_set_caches(h, UAM_CACHES_KEPT) == UAM_OK, "kept, before sealing");
    EQ64(uam_hart_caches_of(h), UAM_CACHES_KEPT, "kept, it says");
    CHECK(!tm_seal(m), "sealing refuses kept on an ISA that keeps nothing");
    const char *e = uam_world_fit_error(uam_machine_world(m));
    char want[160];
    snprintf(want, sizeof(want), "main/hart0 (%s): its caches are kept", uam_isa_rv32.name);
    CHECK(e && strstr(e, want) && strstr(e, "keeps none (isa.h, keeps_scopes)"), "fit: %s",
          e ? e : "(none)");
    tm_free(m);

    /* an ISA that says no for its model */
    keeps = false;
    m = tm_new(&kp_isa);
    CHECK(uam_hart_set_caches(uam_machine_hart(m, 0), UAM_CACHES_KEPT) == UAM_OK, "kept");
    CHECK(!tm_seal(m), "sealing refuses kept on a model that keeps nothing");
    e = uam_world_fit_error(uam_machine_world(m));
    CHECK(e && strstr(e, "main/hart0 (rv32-keep): its caches are kept")
          && strstr(e, "keeps none on this model"), "fit: %s", e ? e : "(none)");
    tm_free(m);

    /* one that keeps: sealed, the scope bytes there; the parameter fixed after */
    keeps = true;
    m = build(false, UAM_CACHES_KEPT);
    h = uam_machine_hart(m, 0);
    CHECK(uam_machine_cpu(m, 0)->dtlb_scope != NULL, "a kept hart has its scope bytes");
    CHECK(uam_hart_set_caches(h, UAM_CACHES_FLUSHED) == UAM_ERR_SEALED, "refused after sealing");
    EQ64(uam_hart_caches_of(h), UAM_CACHES_KEPT, "and still kept");
    tm_free(m);
    m = build(false, UAM_CACHES_FLUSHED);
    CHECK(uam_machine_cpu(m, 0)->dtlb_scope == NULL, "a flushed hart has none");
    EQ64(uam_machine_cpu(m, 0)->dtlb_scopes, 0, "and holds no scope");
    tm_free(m);
}

/* ---- scoped changes ---------------------------------------------------------------- */

/* The JIT on a kept hart: which entries a scoped change keeps. */
static void test_kept_entries(void)
{
    kp_init();
    uam_machine *m = build(true, UAM_CACHES_KEPT);
    uam_cpu *c = uam_machine_cpu(m, 0);
    run_x(m);
    run_x(m);
    for (unsigned i = 1; i <= 5; i++)
        CHECK(held(m, i), "page %u filled", i);
    EQ64(c->dtlb_scopes, UINT64_MAX, "scope 0 held: every bit");
    const uint32_t gen = c->xlate_gen;
    const uint64_t full = c->xlate_full, flushes = c->dtlb_flushes;

    /* scope 2: page 2 goes, and page 4 (scope 0) */
    uam_cpu_xlate_changed_scopes(c, BIT(2));
    CHECK(held(m, 1) && !held(m, 2) && held(m, 3) && !held(m, 4), "scopes 1 and 3 kept, 2 and 0 not");
    CHECK(held(m, 5), "scope 64 kept");
    EQ64(c->dtlb_kept, 3, "three entries kept, counted");
    EQ64(c->dtlb_scopes, BIT(1) | BIT(3) | BIT(64), "the scopes held");
    EQ64(c->xlate_gen, gen + 1u, "xlate_gen moved");
    CHECK(c->exit_request, "an exit requested");
    EQ64(c->xlate_full, full, "not a full change");
    EQ64(c->dtlb_flushes, flushes, "no flush");

    /* scopes nothing holds: every entry kept, unread */
    uam_cpu_xlate_changed_scopes(c, BIT(2) | BIT(40));
    CHECK(held(m, 1) && held(m, 3) && held(m, 5), "nothing held in them: all kept");
    EQ64(c->dtlb_kept, 3, "uncounted");
    EQ64(c->xlate_gen, gen + 2u, "xlate_gen moved");

    /* scope 64 */
    uam_cpu_xlate_changed_scopes(c, BIT(64));
    CHECK(held(m, 1) && held(m, 3) && !held(m, 5), "scope 64 goes");
    EQ64(c->dtlb_scopes, BIT(1) | BIT(3), "the scopes held");

    /* refilled: scopes = 0 drops scope 0 alone */
    run_x(m);
    CHECK(held(m, 2) && held(m, 4) && held(m, 5), "refilled");
    uam_cpu_xlate_changed_scopes(c, 0);
    CHECK(held(m, 1) && held(m, 2) && held(m, 3) && !held(m, 4) && held(m, 5),
          "scope 0 alone goes");

    /* every scope but 0's: the set is left empty and clean */
    uam_cpu_xlate_changed_scopes(c, UINT64_MAX);
    for (unsigned i = 1; i <= 5; i++)
        CHECK(!held(m, i), "page %u gone", i);
    EQ64(c->dtlb_scopes, 0, "no scope held");
    EQ64(c->dtlb_clean, (1u << UAM_DTLB_SETS) - 1u, "every set clean");

    /* a full change empties the scope state with the entries */
    run_x(m);
    CHECK(c->dtlb_scopes != 0, "refilled");
    uam_cpu_xlate_changed(c);
    EQ64(c->dtlb_scopes, 0, "a full change: no scope held");
    for (unsigned i = 1; i <= 5; i++)
        CHECK(!held(m, i), "page %u gone", i);
    tm_free(m);
}

/* A flushed hart: the scoped call is a full change. */
static void test_flushed(void)
{
    kp_init();
    uam_machine *m = build(true, UAM_CACHES_FLUSHED);
    uam_cpu *c = uam_machine_cpu(m, 0);
    run_x(m);
    run_x(m);
    CHECK(held(m, 1) && held(m, 3), "filled");
    EQ64(c->dtlb_scopes, 0, "no scope noted");
    const uint64_t full = c->xlate_full;
    uam_cpu_xlate_changed_scopes(c, BIT(2));
    for (unsigned i = 1; i <= 5; i++)
        CHECK(!held(m, i), "page %u gone", i);
    EQ64(c->xlate_full, full + 1u, "a full change");
    EQ64(c->dtlb_kept, 0, "nothing kept");
    tm_free(m);
}

/*
 * One guest on four configurations (interpreter or JIT, kept or flushed): pages remapped
 * with their scope named read new everywhere, and the state digests agree. Then a page
 * remapped and its scope not named (another scope changed): a kept hart's JIT still reads
 * the old page; every other configuration the new.
 */
static void test_four(void)
{
    reads r[4];
    uint64_t dig[4];
    reads stale[4];
    for (unsigned k = 0; k < 4; k++) {
        kp_init();
        const bool jit = k & 1, kept = k & 2;
        uam_machine *m = build(jit, kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED);
        uam_cpu *c = uam_machine_cpu(m, 0);
        run_x(m);
        run_x(m);
        remap(m, 2);
        uam_cpu_xlate_changed_scopes(c, BIT(2));
        run_x(m);
        remap(m, 4);   /* scope 0: every scoped change drops it */
        uam_cpu_xlate_changed_scopes(c, BIT(3));
        run_x(m);
        remap(m, 1);
        remap(m, 3);
        uam_cpu_xlate_changed_scopes(c, BIT(1) | BIT(3));
        run_x(m);
        r[k] = reads_of(m);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(m, &s) == UAM_OK, "snapshot");
        dig[k] = s ? uam_snapshot_digest(s) : 0;
        uam_snapshot_free(s);
        /* the rule broken: page 5 remapped, scope 1 named */
        remap(m, 5);
        uam_cpu_xlate_changed_scopes(c, BIT(1));
        run_x(m);
        stale[k] = reads_of(m);
        tm_free(m);
    }
    const reads want = { { 0x2001, 0x2002, 0x2003, 0x2004, 0x1005 } };
    for (unsigned k = 0; k < 4; k++) {
        CHECK(!memcmp(&r[k], &want, sizeof(want)), "config %u: every remapped page read new "
              "(%x %x %x %x %x)", k, r[k].p[0], r[k].p[1], r[k].p[2], r[k].p[3], r[k].p[4]);
        EQ64(dig[k], dig[0], "state digest equal to the interpreter's, flushed");
        EQ64(stale[k].p[4], k == 3 ? 0x1005 : 0x2005,
             k == 3 ? "kept JIT: page 5's old entry stays (decision 1)" : "page 5 read new");
    }
}

int main(void)
{
    test_param();
    test_kept_entries();
    test_flushed();
    test_four();
    printf("test_keep: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
