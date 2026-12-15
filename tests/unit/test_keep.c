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
 *
 * PowerPC classic: a guest with segments mapped by the hashed page table and a BAT over a
 * segment, through every PowerPC action of 18.2.4 (a segment register written with a new
 * value and with the same one, by mtsr and mtsrin; a PTE edited and tlbie; a BAT, SDR1,
 * tlbia), on the interpreter and on the JIT, flushed and kept: the reads after each and
 * the state digests equal on all four; the scope translate gives each answer (segment n:
 * n + 1; a BAT, translation off: 17); what each action keeps on a kept hart (data-TLB
 * entries, and software-TLB entries by the ISA walks a rerun makes) and drops on a
 * flushed one; Book E refused at sealing; tlbie on four kept harts. With the rule broken
 * (a PTE edited without tlbie, another segment's register rewritten) a kept hart reads the
 * old page on either backend, a flushed one the new.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/isa/ppc.h"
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

/* ---- PowerPC classic ------------------------------------------------------------------ */

/*
 * A classic ppc32 machine, RAM at 0. Code runs with instruction translation off and data
 * translation on, in supervisor state. The hashed page table is at 0x10000 (SDR1
 * 0x00010000, 64 KiB); segments 1, 2 and 3 map their first pages by it, and DBAT0 covers
 * the first 128 KiB of segment 4, over a page segment 4's PTE maps elsewhere. X loads one
 * word from each of five pages into r3..r7; each snippet does one guest action and
 * branches to END.
 */
#define P_X      0x1000u
#define P_END    0x1080u
#define P_SNIP   0x1100u          /* + 0x10 * k: snippet k (all code in one page) */
#define P_HTAB   0x10000u
#define P_FRAME  0x100000u        /* + 0x1000 * i: frame of page i; + P_ALT: its other */
#define P_ALT    0x80000u
#define P_BAT    0x200000u        /* DBAT0's frame; + P_ALT its other */

#define SR_MSR   0x1000u
#define SR_SR0   0x1100u
#define SPR_SDR1 25u
#define SPR_DBAT0U 536u
#define SPR_DBAT0L 537u
#define MSR_ME   0x1000u
#define MSR_DR   0x0010u

enum { SN_MTSR1, SN_MTSR2, SN_MTSR3, SN_MTSR4, SN_MTSRIN, SN_TLBIE, SN_DBAT0L, SN_SDR1, SN_TLBIA };
#define SNIP(k) (P_SNIP + 0x10u * (k))

/* The five effective addresses X reads (each in a data-TLB entry and a software-TLB set
 * of its own). */
static const uint32_t p_ea[5] = { 0x10000000u, 0x10001000u, 0x20002000u, 0x30003000u, 0x40004000u };

static uint32_t P_LWZ(unsigned rd, unsigned ra) { return 32u << 26 | rd << 21 | ra << 16; }
static uint32_t P_B(uint32_t at, uint32_t to) { return 0x48000000u | ((to - at) & 0x03FFFFFCu); }
static uint32_t P_MTSR(unsigned sr, unsigned rs) { return 0x7C0001A4u | rs << 21 | sr << 16; }
static uint32_t P_MTSPR(unsigned spr, unsigned rs)
{
    return 0x7C0003A6u | rs << 21 | (spr & 0x1F) << 16 | (spr >> 5) << 11;
}

static void p_put(uam_machine *m, uint32_t pa, uint32_t w)
{
    uint8_t b[4] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, b, 4) == UAM_OK, "ppc: load 0x%x", pa);
}

static void p_sysw(uam_cpu *c, uint32_t id, uint32_t v)
{
    CHECK(c->isa->sysreg_write(c, id, v) == UAM_OK, "ppc: sysreg 0x%x", id);
}

/* The PTE of (vsid, ea), in its primary group: the slot that holds it, or the first free. */
static void p_pte(uam_machine *m, uint32_t vsid, uint32_t ea, uint32_t pa)
{
    const uint32_t pidx = (ea >> 12) & 0xFFFF, hash = (vsid & 0x7FFFF) ^ pidx;
    const uint32_t pteg = P_HTAB | (hash & 0x3FF) << 6;
    const uint32_t want = 0x80000000u | vsid << 7 | (pidx >> 10);
    uint32_t at = 0;
    for (unsigned k = 8; k-- > 0;) {
        uint64_t w0 = 0;
        CHECK(uam_bus_read(uam_machine_bus(m), pteg + 8 * k, 4, UAM_ACC_BE | UAM_ACC_PHYS, &w0)
              == UAM_OK, "ppc: PTE read");
        if (w0 == want) {
            at = pteg + 8 * k;
            break;
        }
        if (!(w0 & 0x80000000u))
            at = pteg + 8 * k;
    }
    CHECK(at, "ppc: a free PTE slot");
    p_put(m, at, want);
    p_put(m, at + 4, (pa & 0xFFFFF000u) | 0x180u | 2u);   /* R, C set; PP read/write */
}

/* Segment n's VSIDs: 0x100 + n at first, 0x200 + n the other. */
#define VS(n)  (0x100u + (n))
#define VS2(n) (0x200u + (n))

/* One hart's registers: segments, SDR1, DBAT0, MSR and X's bases. */
static void p_hart_setup(uam_cpu *c)
{
    for (unsigned n = 0; n < 16; n++)
        p_sysw(c, SR_SR0 + n, VS(n));
    p_sysw(c, SPR_SDR1, P_HTAB);
    p_sysw(c, SPR_DBAT0U, 0x40000002u);          /* EA 0x40000000, 128 KiB, Vs */
    p_sysw(c, SPR_DBAT0L, P_BAT | 2u);           /* read/write */
    p_sysw(c, SR_MSR, MSR_ME | MSR_DR);
    for (unsigned i = 0; i < 5; i++)
        uam_cpu_reg_write(c, 4 * (14 + i), 32, p_ea[i]);
}

/* A machine of `harts` classic harts, sealed; page i's frame holds 0x1000 + i, its other
 * 0x2000 + i; segment 4's PTE frame (under the BAT) 0x1005 / 0x2005. */
static uam_machine *p_build(bool jit, uam_hart_caches caches, unsigned harts)
{
    uam_machine *m = tm_new(&uam_isa_ppc32);
    if (!m)
        exit(1);
    if (harts > 1)
        CHECK(uam_machine_add_harts(m, &uam_isa_ppc32, harts - 1) == UAM_OK, "ppc: harts");
    for (unsigned h = 0; h < harts; h++)
        CHECK(uam_hart_set_caches(uam_machine_hart(m, h), caches) == UAM_OK, "ppc: caches");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x400000u) == UAM_OK, "ppc: RAM");
    tm_seal_at(m, P_END);
    uam_machine_set_quantum(m, 50);   /* several harts: each gets a turn within a run */
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "ppc: JIT");
    for (unsigned i = 0; i < 6; i++) {
        p_put(m, P_FRAME + 0x1000u * i, 0x1000u + i);
        p_put(m, P_FRAME + 0x1000u * i + P_ALT, 0x2000u + i);
    }
    p_put(m, P_BAT + (p_ea[4] & 0x1FFFFu), 0x1004u);
    p_put(m, P_BAT + P_ALT + (p_ea[4] & 0x1FFFFu), 0x2004u);
    for (unsigned n = 1; n <= 3; n++) {
        p_pte(m, VS(n), p_ea[n == 1 ? 0 : n], P_FRAME + 0x1000u * (n == 1 ? 0 : n));
        p_pte(m, VS2(n), p_ea[n == 1 ? 0 : n], P_FRAME + 0x1000u * (n == 1 ? 0 : n) + P_ALT);
    }
    p_pte(m, VS(1), p_ea[1], P_FRAME + 0x1000u);
    p_pte(m, VS2(1), p_ea[1], P_FRAME + 0x1000u + P_ALT);
    p_pte(m, VS(4), p_ea[4], P_FRAME + 0x5000u);
    p_pte(m, VS2(4), p_ea[4], P_FRAME + 0x5000u + P_ALT);
    for (unsigned i = 0; i < 5; i++)
        p_put(m, P_X + 4 * i, P_LWZ(3 + i, 14 + i));
    p_put(m, P_X + 20, P_B(P_X + 20, P_END));
    p_put(m, P_END, P_B(P_END, P_END));
    for (unsigned k = 0; k <= SN_TLBIA; k++) {
        uint32_t a = k <= SN_MTSR4 ? P_MTSR(k + 1, 20)
                   : k == SN_MTSRIN ? 0x7C0001E4u | 20u << 21 | 21u << 11   /* mtsrin r20,r21 */
                   : k == SN_TLBIE ? 0x7C000264u | 21u << 11                /* tlbie r21 */
                   : k == SN_DBAT0L ? P_MTSPR(SPR_DBAT0L, 20)
                   : k == SN_SDR1 ? P_MTSPR(SPR_SDR1, 20)
                   : 0x7C0002E4u;                                          /* tlbia */
        p_put(m, SNIP(k), a);
        p_put(m, SNIP(k) + 4, 0x7C0004ACu);                     /* sync */
        p_put(m, SNIP(k) + 8, P_B(SNIP(k) + 8, P_END));
    }
    for (unsigned h = 0; h < harts; h++)
        p_hart_setup(uam_machine_cpu(m, h));
    return m;
}

/* Every hart from pc to END (the others at END wait there). */
static void p_run(uam_machine *m, unsigned h, uint32_t pc)
{
    uam_machine_cpu(m, h)->pc = pc;
    uam_machine_run(m, 4000);
    EQ64(uam_machine_cpu(m, h)->pc, P_END, "ppc: ran to the end");
}

/* A guest action on hart h: snippet k with r20 = a, r21 = b. */
static void p_act(uam_machine *m, unsigned h, unsigned k, uint32_t a, uint32_t b)
{
    uam_cpu *c = uam_machine_cpu(m, h);
    uam_cpu_reg_write(c, 4 * 20, 32, a);
    uam_cpu_reg_write(c, 4 * 21, 32, b);
    p_run(m, h, SNIP(k));
}

static reads p_reads(uam_machine *m, unsigned h)
{
    uam_cpu *c = uam_machine_cpu(m, h);
    reads r;
    for (unsigned i = 0; i < 5; i++)
        r.p[i] = (uint32_t)uam_cpu_reg_read(c, 4 * (3 + i), 32);
    return r;
}

static bool reads_are(reads r, uint32_t a, uint32_t b, uint32_t c, uint32_t d, uint32_t e)
{
    return r.p[0] == a && r.p[1] == b && r.p[2] == c && r.p[3] == d && r.p[4] == e;
}
#define CHECK_READS(r, a, b, c, d, e, what) \
    CHECK(reads_are((r), a, b, c, d, e), "%s: %x %x %x %x %x", (what), \
          (r).p[0], (r).p[1], (r).p[2], (r).p[3], (r).p[4])

/*
 * One guest on each configuration given: every action of 18.2.4's PowerPC rows for a
 * guest that keeps the rules, the reads checked after each; the state digest at the end.
 * Then the rule broken (a PTE edited without tlbie, another segment's register rewritten):
 * its read returned in *stale.
 */
static uint64_t p_guest(bool jit, uam_hart_caches caches, uint32_t *stale)
{
    uam_machine *m = p_build(jit, caches, 1);
    p_run(m, 0, P_X);
    p_run(m, 0, P_X);
    CHECK_READS(p_reads(m, 0), 0x1000, 0x1001, 0x1002, 0x1003, 0x1004, "ppc: first reads");
    p_act(m, 0, SN_MTSR2, VS2(2), 0);                       /* segment 2, a new value */
    p_run(m, 0, P_X);
    CHECK_READS(p_reads(m, 0), 0x1000, 0x1001, 0x2002, 0x1003, 0x1004, "ppc: mtsr 2");
    p_act(m, 0, SN_MTSR1, VS(1), 0);                        /* segment 1, the same value */
    p_run(m, 0, P_X);
    CHECK_READS(p_reads(m, 0), 0x1000, 0x1001, 0x2002, 0x1003, 0x1004, "ppc: mtsr 1 same");
    p_act(m, 0, SN_MTSRIN, VS2(3), p_ea[3]);                /* segment 3 by mtsrin */
    p_run(m, 0, P_X);
    CHECK_READS(p_reads(m, 0), 0x1000, 0x1001, 0x2002, 0x2003, 0x1004, "ppc: mtsrin 3");
    p_act(m, 0, SN_MTSR4, VS2(4), 0);                       /* the BAT's segment */
    p_run(m, 0, P_X);
    CHECK_READS(p_reads(m, 0), 0x1000, 0x1001, 0x2002, 0x2003, 0x1004, "ppc: mtsr 4 under the BAT");
    p_pte(m, VS(1), p_ea[1], P_FRAME + 0x1000u + P_ALT);    /* a PTE edited, then tlbie */
    p_act(m, 0, SN_TLBIE, 0, p_ea[1]);
    p_run(m, 0, P_X);
    CHECK_READS(p_reads(m, 0), 0x1000, 0x2001, 0x2002, 0x2003, 0x1004, "ppc: tlbie");
    p_act(m, 0, SN_DBAT0L, P_BAT + P_ALT + 2u, 0);          /* a BAT rewritten */
    p_run(m, 0, P_X);
    CHECK_READS(p_reads(m, 0), 0x1000, 0x2001, 0x2002, 0x2003, 0x2004, "ppc: DBAT0L");
    p_act(m, 0, SN_MTSR1, VS2(1), 0);                       /* segment 1, a new value */
    p_run(m, 0, P_X);
    CHECK_READS(p_reads(m, 0), 0x2000, 0x2001, 0x2002, 0x2003, 0x2004, "ppc: mtsr 1");
    p_act(m, 0, SN_SDR1, P_HTAB, 0);                        /* SDR1, tlbia: full changes */
    p_act(m, 0, SN_TLBIA, 0, 0);
    p_run(m, 0, P_X);
    CHECK_READS(p_reads(m, 0), 0x2000, 0x2001, 0x2002, 0x2003, 0x2004, "ppc: SDR1, tlbia");
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "ppc: snapshot");
    const uint64_t dig = s ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    /* the rule broken: page 0's PTE edited, no tlbie; segment 3 rewritten */
    p_pte(m, VS2(1), p_ea[0], P_FRAME);
    p_act(m, 0, SN_MTSR3, VS(3), 0);
    p_run(m, 0, P_X);
    *stale = p_reads(m, 0).p[0];
    EQ64(p_reads(m, 0).p[3], 0x1003, "ppc: segment 3 read new");
    tm_free(m);
    return dig;
}

/* The scope of each answer: segment n's n + 1, a BAT's (over segment 4) and translation
 * off's 17, from the walk and from the software TLB alike. */
static void test_ppc_scopes(void)
{
    uam_machine *m = p_build(false, UAM_CACHES_FLUSHED, 1);
    uam_cpu *c = uam_machine_cpu(m, 0);
    static const unsigned want[5] = { 2, 2, 3, 4, 17 };
    for (unsigned pass = 0; pass < 2; pass++)   /* a walk, then the software TLB's entry */
        for (unsigned i = 0; i < 5; i++) {
            uam_xlate x = { 0 };
            CHECK(c->isa->translate(c, p_ea[i], UAM_XLATE_LOAD, &x) == UAM_OK, "ppc: translate");
            EQ64(x.scope, want[i], pass ? "ppc: scope, software TLB" : "ppc: scope, walk");
        }
    uam_xlate x = { 0 };
    CHECK(c->isa->translate(c, P_X, UAM_XLATE_FETCH, &x) == UAM_OK, "ppc: fetch, IR off");
    EQ64(x.scope, 17, "ppc: scope, translation off");
    x = (uam_xlate){ 0 };
    CHECK(c->isa->translate(c, 0x10000000u + 0x10000u, UAM_XLATE_LOAD, &x) != UAM_OK,
          "ppc: an unmapped page faults");
    tm_free(m);
}

/*
 * Four configurations (interpreter or JIT, flushed or kept): equal reads and state digests
 * for the guest that keeps the rules; with the rule broken, a kept hart (either backend:
 * the software TLB keeps by the same rule) may read the old page, a flushed one the new.
 */
static void test_ppc_four(void)
{
    uint32_t stale[4];
    uint64_t dig[4];
    for (unsigned k = 0; k < 4; k++)
        dig[k] = p_guest(k & 1, k & 2 ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED, &stale[k]);
    for (unsigned k = 1; k < 4; k++)
        EQ64(dig[k], dig[0], "ppc: state digest = the flushed interpreter's");
    for (unsigned k = 0; k < 4; k++)
        EQ64(stale[k], k & 2 ? 0x2000 : 0x1000,
             k & 2 ? "ppc: kept: the unflushed PTE edit unseen (decision 1)"
                   : "ppc: flushed: the edit seen at any segment write");
}

/* Is the effective address ea's page in a read entry of hart c's data TLB? */
static bool p_held(uam_cpu *c, uint32_t ea)
{
    const uint64_t vpage = ea >> UAM_PAGE_SHIFT;
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++)
        if (*uam_cpu_dtlb_ent(c, s, UAM_DTLB_RT, (unsigned)vpage & (UAM_DTLB_SIZE - 1)) == vpage)
            return true;
    return false;
}

/* Which of X's five pages hart c's data TLB holds, as bits 0..4. */
static unsigned p_held_set(uam_cpu *c)
{
    unsigned b = 0;
    for (unsigned i = 0; i < 5; i++)
        b |= p_held(c, p_ea[i]) ? 1u << i : 0u;
    return b;
}

/* Sealing: kept accepted on a classic model, refused on Book E naming the hart and the
 * ISA. */
static void test_ppc_fit(void)
{
    uam_machine *m = tm_new(&uam_isa_ppc32);
    CHECK(uam_ppc_configure(uam_machine_hart(m, 0), &uam_ppc_booke_ref) == UAM_OK, "Book E");
    CHECK(uam_hart_set_caches(uam_machine_hart(m, 0), UAM_CACHES_KEPT) == UAM_OK, "kept");
    CHECK(!tm_seal(m), "ppc: sealing refuses kept on Book E");
    const char *e = uam_world_fit_error(uam_machine_world(m));
    CHECK(e && strstr(e, "main/hart0 (ppc32): its caches are kept")
          && strstr(e, "ppc32 keeps none on this model"), "fit: %s", e ? e : "(none)");
    tm_free(m);
    m = p_build(false, UAM_CACHES_KEPT, 1);
    CHECK(uam_machine_cpu(m, 0)->dtlb_scope != NULL, "ppc: a kept classic hart sealed");
    tm_free(m);
}

/*
 * What each action keeps, on a kept hart: the JIT's data-TLB entries, and the software
 * TLB's (ISA walks when X runs again: on the interpreter every access goes through it).
 * The same on a flushed hart: every action but tlbie drops everything.
 */
static void test_ppc_kept_entries(void)
{
    for (unsigned k = 0; k < 4; k++) {
        const bool jit = k & 1, kept = k & 2;
        uam_machine *m = p_build(jit, kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED, 1);
        uam_cpu *c = uam_machine_cpu(m, 0);
        char what[64];
        snprintf(what, sizeof(what), "ppc %s %s", jit ? "JIT" : "interpreter", kept ? "kept" : "flushed");
        p_run(m, 0, P_X);
        p_run(m, 0, P_X);
        if (jit)
            EQ64(p_held_set(c), 0x1F, what);
        uint64_t walks = c->isa_walks, sw = c->xlate_switches, full = c->xlate_full;
        uint32_t gen = c->xlate_gen;

        /* segment 2, a new value: only its page goes */
        p_act(m, 0, SN_MTSR2, VS2(2), 0);
        EQ64(c->xlate_switches, sw + 1, what);
        CHECK(c->xlate_gen != gen, "%s: mtsr 2: xlate_gen moved", what);
        EQ64(c->xlate_full, full + (kept ? 0 : 1), what);
        if (jit)
            EQ64(p_held_set(c), kept ? 0x1Bu : 0u, what);
        if (jit && kept)
            EQ64(c->dtlb_kept, 4, what);
        walks = c->isa_walks;
        p_run(m, 0, P_X);
        EQ64(c->isa_walks - walks, kept ? 1 : 5, what);   /* segment 2's page alone */

        /* segment 1, the value it holds: nothing on a kept hart */
        gen = c->xlate_gen, full = c->xlate_full, sw = c->xlate_switches;
        p_act(m, 0, SN_MTSR1, VS(1), 0);
        EQ64(c->xlate_switches, sw + 1, what);
        EQ64(c->xlate_full, full + (kept ? 0 : 1), what);
        CHECK(kept ? c->xlate_gen == gen : c->xlate_gen != gen, "%s: mtsr 1 same: xlate_gen", what);
        if (jit)
            EQ64(p_held_set(c), kept ? 0x1Fu : 0u, what);
        walks = c->isa_walks;
        p_run(m, 0, P_X);
        EQ64(c->isa_walks - walks, kept ? 0 : 5, what);

        /* mtsrin of segment 3 */
        p_act(m, 0, SN_MTSRIN, VS2(3), p_ea[3]);
        if (jit)
            EQ64(p_held_set(c), kept ? 0x17u : 0u, what);
        walks = c->isa_walks;
        p_run(m, 0, P_X);
        EQ64(c->isa_walks - walks, kept ? 1 : 5, what);
        CHECK_READS(p_reads(m, 0), 0x1000, 0x1001, 0x2002, 0x2003, 0x1004, what);

        /* segment 4, under the BAT: the BAT's entry stays */
        p_act(m, 0, SN_MTSR4, VS2(4), 0);
        if (jit)
            EQ64(p_held_set(c), kept ? 0x1Fu : 0u, what);
        walks = c->isa_walks;
        p_run(m, 0, P_X);
        EQ64(c->isa_walks - walks, kept ? 0 : 5, what);
        EQ64(p_reads(m, 0).p[4], 0x1004, what);

        /* tlbie: the page (and its software-TLB set) on either kind of hart */
        p_act(m, 0, SN_TLBIE, 0, p_ea[1]);
        if (jit)
            EQ64(p_held_set(c), kept ? 0x1Du : 0x1Du, what);

        /* a BAT, SDR1, tlbia: full changes */
        const unsigned full_acts[3] = { SN_DBAT0L, SN_SDR1, SN_TLBIA };
        const uint32_t full_arg[3] = { P_BAT | 2u, P_HTAB, 0 };
        for (unsigned a = 0; a < 3; a++) {
            p_run(m, 0, P_X);
            full = c->xlate_full;
            p_act(m, 0, full_acts[a], full_arg[a], 0);
            CHECK(c->xlate_full > full, "%s: action %u a full change", what, full_acts[a]);
            if (jit)
                EQ64(p_held_set(c), 0, what);
            walks = c->isa_walks;
            p_run(m, 0, P_X);
            EQ64(c->isa_walks - walks, 5, what);
        }
        tm_free(m);
    }
}

/*
 * tlbie on four harts, each kept with its own entries: the page goes on every hart, and
 * only that page (with its software-TLB set); each then reads the edited PTE. The same on
 * the interpreter and on flushed harts.
 */
static void test_ppc_tlbie_harts(void)
{
    for (unsigned k = 0; k < 4; k++) {
        const bool jit = k & 1, kept = k & 2;
        uam_machine *m = p_build(jit, kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED, 4);
        char what[64];
        snprintf(what, sizeof(what), "ppc 4 harts %s %s", jit ? "JIT" : "interpreter",
                 kept ? "kept" : "flushed");
        for (unsigned pass = 0; pass < 2; pass++) {
            for (unsigned h = 0; h < 4; h++)
                uam_machine_cpu(m, h)->pc = P_X;
            uam_machine_run(m, 4000);
            for (unsigned h = 0; h < 4; h++)
                EQ64(uam_machine_cpu(m, h)->pc, P_END, what);
        }
        uint64_t walks[4];
        for (unsigned h = 0; h < 4; h++) {
            if (jit)
                EQ64(p_held_set(uam_machine_cpu(m, h)), 0x1F, what);
            walks[h] = uam_machine_cpu(m, h)->isa_walks;
        }
        p_pte(m, VS(1), p_ea[1], P_FRAME + 0x1000u + P_ALT);
        p_act(m, 2, SN_TLBIE, 0, p_ea[1]);
        for (unsigned h = 0; h < 4; h++) {
            uam_cpu *c = uam_machine_cpu(m, h);
            if (jit)
                EQ64(p_held_set(c), 0x1D, what);
            c->pc = P_X;
        }
        uam_machine_run(m, 4000);
        for (unsigned h = 0; h < 4; h++) {
            uam_cpu *c = uam_machine_cpu(m, h);
            EQ64(c->pc, P_END, what);
            CHECK_READS(p_reads(m, h), 0x1000, 0x2001, 0x1002, 0x1003, 0x1004, what);
            EQ64(c->isa_walks - walks[h], 1, what);   /* page 1 alone */
        }
        tm_free(m);
    }
}

int main(void)
{
    test_param();
    test_kept_entries();
    test_flushed();
    test_four();
    test_ppc_scopes();
    test_ppc_fit();
    test_ppc_kept_entries();
    test_ppc_four();
    test_ppc_tlbie_harts();
    printf("test_keep: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
