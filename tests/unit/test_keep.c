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
 * Entry by entry, on a kept hart's JIT: every scope at once (1024 entries in each array of
 * a set, scopes 0 .. 64); slots retaken by pages of other scopes, a page change and a
 * refill; a full change, and a set handed to a fifth privilege class, between fills and a
 * scoped change: each change drops exactly the held entries of the scopes it names and of
 * scope 0, and counts the ones it keeps.
 *
 * PowerPC classic: a guest with segments mapped by the hashed page table and a BAT over a
 * segment, through every PowerPC action of 18.2.4 (a segment register written with a new
 * value and with the same one, by mtsr and mtsrin; a PTE edited and tlbie; a BAT, SDR1,
 * tlbia), on the interpreter and on the JIT, flushed and kept: the reads after each and
 * the state digests equal on all four; the scope translate gives each answer on a kept
 * hart (segment n: n + 1; a BAT, translation off: 17; none on a flushed one); what each action keeps on a kept hart (data-TLB
 * entries, and software-TLB entries by the ISA walks a rerun makes) and drops on a
 * flushed one; Book E refused at sealing; tlbie on four kept harts. With the rule broken
 * (a PTE edited without tlbie, another segment's register rewritten) a kept hart reads the
 * old page on either backend, a flushed one the new.
 *
 * x86-64: a 64-bit guest under three roots (regions whose path is the same in each, one
 * whose page table differs, one whose PML4 entry is read-only under one root), through
 * every x86 action of 18.2.4 (CR3 loads of another root and of the same one, INVLPG of a
 * global page, a non-global PTE edited then CR3, CR4.PGE cleared and set, a store under the
 * read-only root, CR0.WP, EFER.NXE, A20M#, SMM entry and RSM), on the interpreter and on
 * the JIT, flushed (and, once x86 keeps, kept): the reads after each and the state
 * digests equal; what each action keeps (data-TLB entries, walks); with the rule broken (a
 * global PTE edited without INVLPG, then CR3) a kept hart reads the old page, a flushed one
 * the new. Without running code: each answer's scope; 32-bit paging with 4 MiB pages and
 * PAE paging (regions and their paths); 65 regions (the table full); a walk-cache entry a
 * full change left stale not brought back by a switch; a task switch that loads CR3;
 * CR4.PCIDE cleared.
 *
 * MIPS32: a TLB of global entries and entries of three ASIDs, some of which come before a
 * global entry over the same page in tlb_match's order (one of them invalid, one inside a
 * 16 KiB global entry, one of 16 KiB itself), through every action that changes or might
 * change a translation (EntryHi written with another ASID and with the same one, TLBR
 * bringing another ASID, Wired, TLBP, TLBWR, TLBWI over a global entry, Status.ERL set and
 * cleared, a snapshot restore), with kseg0, kseg1 and kseg2 reads across each, on the
 * interpreter and on the JIT, flushed and kept: the reads after each and the state digests
 * equal (a kept MIPS hart keeps by the TLB, which is registers: no guest can tell it from a
 * flushed one); what each switch keeps (kseg0, kseg1 and the global pages no entry of the
 * new ASID comes before) and drops, with its page changes and full changes; an odd page
 * shadowed with no larger page held; each answer's scope (kseg0, kseg1, ERL and the fixed
 * mapping 1, a global entry 2, an ASID entry 0; none on a flushed hart), in user mode too;
 * kept accepted at sealing on a TLB model and a fixed-mapping one.
 *
 * Translated code, on each of the three: blocks over two pages of two scopes, one branching
 * to the other (a link on the JIT) and one running across both, with two frames of code per
 * page; a switch of another scope, of each page's scope, of the same value, a page change, a
 * full change (alone, before a switch with nothing run between, and twice with the code run
 * between), a guest store into a code frame, and a page of data that becomes code then moves:
 * every configuration runs the code each page maps now, with equal state digests. With the
 * rule broken (a PTE edited without its invalidation, then a switch) a flushed hart runs the
 * new code; a kept hart may run the old (decision 1). On a kept hart, a switch of a scope no
 * block's page is in revalidates no block (kept blocks need no new translation) and, on the
 * JIT, unlinks no jump between two kept blocks; one of B's scope unlinks A's jump to B; a
 * store into B, which A jumps to, is run at once.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../isa/x86/x86.h"
#include "test_machine.h"
#include "uam/isa/mips32.h"
#include "uam/isa/ppc.h"
#include "uam/isa/riscv.h"
#include "uam/isa/x86.h"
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

enum { ZERO = 0, T0 = 5, T1 = 6, T2 = 7, A0 = 10, A1 = 11, A2 = 12, A3 = 13, S2 = 18 };   /* s2..s6: bases */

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
static inline uint32_t SW(unsigned rs2, int32_t off, unsigned rs1)
{
    return ((uint32_t)off >> 5 & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | 2u << 12
         | ((uint32_t)off & 0x1F) << 7 | 0x23;
}
static inline uint32_t ADD(unsigned rd, unsigned rs1, unsigned rs2)
{
    return rs2 << 20 | rs1 << 15 | rd << 7 | 0x33;
}
static inline uint32_t ADDI(unsigned rd, unsigned rs1, int32_t imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | rd << 7 | 0x13;
}
static inline uint32_t BNE(unsigned rs1, unsigned rs2, uint32_t at, uint32_t to)
{
    uint32_t o = to - at;
    return ((o >> 12) & 1) << 31 | ((o >> 5) & 0x3F) << 25 | rs2 << 20 | rs1 << 15 | 1u << 12
         | ((o >> 1) & 0xF) << 8 | ((o >> 11) & 1) << 7 | 0x63;
}

#define RAM      0x80000000u
#define RAM_SIZE 0x00010000u
#define X        0x80001000u
#define END      0x80002000u
#define VWIN     0x40000000u
#define PHYS2    0x90000000u   /* 2 MiB the window maps to */
#define VBIG     0x50000000u   /* NBIG pages: page i of scope bscope[i], frame i % 512 of PHYS2 */
#define NBIG     2048u
#define LOOP     0x80003000u   /* a0 = VBIG page, a2 = pages: a word of each loaded, stored */
#define XE       0x80004000u   /* + 0x100 * e: X's loads, for class epoch e (test_lists_handoff) */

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
static uint8_t  bscope[NBIG];
static bool     keeps = true;

static uam_status kp_translate(uam_cpu *cpu, uint64_t va, uam_xlate_kind kind, uam_xlate *out)
{
    (void)cpu; (void)kind;
    out->regs_only = true;
    if (va >= VBIG && va < VBIG + NBIG * 0x1000u) {
        const uint32_t i = (uint32_t)(va - VBIG) >> 12;
        out->paddr = PHYS2 + ((i & 0x1FFu) << 12) + (va & 0xFFFu);
        out->scope = bscope[i];
        return UAM_OK;
    }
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
    kp_isa.xlate_class = NULL;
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
    PUT(bus, LOOP, LW(T1, 0, A0), SW(T1, 0, A0), ADD(A0, A0, T2), ADDI(A2, A2, -1),
        BNE(A2, ZERO, LOOP + 16, LOOP), J(LOOP + 20, END));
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

/* ---- many entries: what a scoped change drops, entry by entry ------------------------- */

/* LOOP over pages first .. first + n - 1 of VBIG: a read and a write entry for each. */
static void run_loop(uam_machine *m, uint32_t first, uint32_t n)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    setreg(c, A0, VBIG + 0x1000u * first);
    setreg(c, A2, n);
    setreg(c, T2, 0x1000u);
    c->pc = LOOP;
    uam_machine_run(m, 5u * n + 20u);
    EQ64(c->pc, END, "the loop ran to the end");
}

/* Does an entry of array a (UAM_DTLB_RT or _WT) of any set hold VBIG's page i? */
static bool held_big(uam_machine *m, uint32_t i, unsigned a)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    const uint64_t vpage = (VBIG >> 12) + i;
    for (unsigned s = 0; s < UAM_DTLB_SETS; s++)
        if ((*uam_cpu_dtlb_ent(c, s, a, (unsigned)vpage & (UAM_DTLB_SIZE - 1)) & ~UAM_DTLB_CODE) == vpage)
            return true;
    return false;
}

/* Pages first .. first + n - 1 whose read or write entry is not as want[i] says. */
static unsigned held_wrong(uam_machine *m, uint32_t first, uint32_t n, const bool *want)
{
    unsigned wrong = 0;
    for (uint32_t i = first; i < first + n; i++)
        wrong += (held_big(m, i, UAM_DTLB_RT) != want[i]) + (held_big(m, i, UAM_DTLB_WT) != want[i]);
    return wrong;
}

/*
 * The 1024 entries of each array of a set, of every scope (scope 0 and 1..64): changes of
 * a few scopes at once, then of one scope at a time with a refill halfway, drop exactly
 * the entries of the scopes they name and of scope 0; the kept ones are counted; at the
 * end nothing is held and every set is clean.
 */
static void test_lists_many(void)
{
    kp_init();
    static bool want[NBIG];
    for (uint32_t i = 0; i < NBIG; i++)
        bscope[i] = (uint8_t)(i % 65u);
    uam_machine *m = build(true, UAM_CACHES_KEPT);
    uam_cpu *c = uam_machine_cpu(m, 0);
    run_loop(m, 0, UAM_DTLB_SIZE);
    run_loop(m, 0, UAM_DTLB_SIZE);
    for (uint32_t i = 0; i < UAM_DTLB_SIZE; i++)
        want[i] = true;
    EQ64(held_wrong(m, 0, UAM_DTLB_SIZE, want), 0, "every page filled, read and write");
    EQ64(c->dtlb_scopes, UINT64_MAX, "scope 0 held: every bit");

    uint64_t kept0 = c->dtlb_kept;
    unsigned left = 0;
    uam_cpu_xlate_changed_scopes(c, BIT(3) | BIT(17) | BIT(64));
    for (uint32_t i = 0; i < UAM_DTLB_SIZE; i++) {
        const unsigned sc = bscope[i];
        want[i] = sc != 0 && sc != 3 && sc != 17 && sc != 64;
        left += want[i];
    }
    EQ64(held_wrong(m, 0, UAM_DTLB_SIZE, want), 0, "scopes 3, 17, 64 and 0 dropped, the rest kept");
    EQ64(c->dtlb_kept - kept0, 2u * left, "the kept entries counted");
    EQ64(c->dtlb_scopes, ~(BIT(3) | BIT(17) | BIT(64)), "the scopes held");

    for (unsigned n = 1; n <= 64; n++) {
        if (n == 33) {   /* refill: every page again, scope 0 too */
            run_loop(m, 0, UAM_DTLB_SIZE);
            uam_cpu_xlate_changed_scopes(c, 0);
            for (uint32_t i = 0; i < UAM_DTLB_SIZE; i++)
                want[i] = bscope[i] != 0;
            EQ64(held_wrong(m, 0, UAM_DTLB_SIZE, want), 0, "refilled, scope 0 alone dropped");
        }
        kept0 = c->dtlb_kept;
        left = 0;
        bool had = false;   /* a change of a scope nothing holds keeps all, uncounted */
        for (uint32_t i = 0; i < UAM_DTLB_SIZE; i++)
            had |= bscope[i] == n && want[i];
        uam_cpu_xlate_changed_scopes(c, BIT(n));
        for (uint32_t i = 0; i < UAM_DTLB_SIZE; i++) {
            if (bscope[i] == n)
                want[i] = false;
            left += want[i];
        }
        unsigned wrong = held_wrong(m, 0, UAM_DTLB_SIZE, want);
        CHECK(wrong == 0, "scope %u changed: %u entries wrong", n, wrong);
        CHECK(c->dtlb_kept - kept0 == (had ? 2u * left : 0u), "scope %u changed: kept %llu, "
              "want %u", n, (unsigned long long)(c->dtlb_kept - kept0), had ? 2u * left : 0u);
    }
    EQ64(c->dtlb_scopes, ~(UINT64_C(0xFFFFFFFF) << 32), "scopes 1 .. 32, refilled, held");
    uam_cpu_xlate_changed_scopes(c, UINT64_MAX);
    for (uint32_t i = 0; i < UAM_DTLB_SIZE; i++)
        want[i] = false;
    EQ64(held_wrong(m, 0, UAM_DTLB_SIZE, want), 0, "every scope changed: nothing held");
    EQ64(c->dtlb_scopes, 0, "no scope held");
    EQ64(c->dtlb_clean, (1u << UAM_DTLB_SETS) - 1u, "every set clean");
    tm_free(m);
}

/*
 * Entries whose slot a page of another scope takes (pages i and i + 1024 share an index),
 * taken from the head, the middle and the tail of their scope's list and next to entries
 * taken before; one a page change dropped and the guest refilled, of its scope and of
 * another: each change of one scope drops exactly the entries of that scope held now.
 */
static uint32_t resident[UAM_DTLB_SIZE];   /* the page each slot holds (VBIG's index is 0) */

static void loop_resident(uam_machine *m, uint32_t first, uint32_t n)
{
    run_loop(m, first, n);
    for (uint32_t i = first; i < first + n; i++)
        resident[i & (UAM_DTLB_SIZE - 1)] = i;
}

static void test_lists_refill(void)
{
    kp_init();
    static bool want[NBIG];
    for (uint32_t i = 0; i < UAM_DTLB_SIZE; i++) {
        bscope[i] = (uint8_t)(1u + i % 7u);
        bscope[UAM_DTLB_SIZE + i] = (uint8_t)(1u + (i + 3u) % 7u);
    }
    uam_machine *m = build(true, UAM_CACHES_KEPT);
    uam_cpu *c = uam_machine_cpu(m, 0);
    loop_resident(m, 0, UAM_DTLB_SIZE);
    loop_resident(m, 0, UAM_DTLB_SIZE);
    /* each scope's list holds its pages newest first: 1016 .. 1023 are at the heads,
     * 490 .. 511 in the middle (500 .. 511 taken before 490 .. 499, their neighbours),
     * 0 .. 11 at the tails */
    loop_resident(m, UAM_DTLB_SIZE + 1016u, 8);
    loop_resident(m, UAM_DTLB_SIZE + 500u, 12);
    loop_resident(m, UAM_DTLB_SIZE + 490u, 10);
    loop_resident(m, UAM_DTLB_SIZE, 12);
    loop_resident(m, 600, 8);   /* already held: no fill */
    /* page 700 dropped and refilled as it was; page 701 dropped and refilled of scope 7 */
    uam_cpu_xlate_changed_page(c, VBIG + 700u * 0x1000u);
    uam_cpu_xlate_changed_page(c, VBIG + 701u * 0x1000u);
    bscope[701] = 7;
    loop_resident(m, 700, 2);
    /* and slot 3 taken back by page 3 */
    loop_resident(m, 3, 1);
    for (uint32_t i = 0; i < NBIG; i++)
        want[i] = resident[i & (UAM_DTLB_SIZE - 1)] == i;
    EQ64(held_wrong(m, 0, NBIG, want), 0, "the pages each slot took last held");
    for (unsigned n = 1; n <= 7; n++) {
        const uint64_t kept0 = c->dtlb_kept;
        unsigned left = 0;
        uam_cpu_xlate_changed_scopes(c, BIT(n));
        for (uint32_t i = 0; i < NBIG; i++) {
            if (bscope[i] == n)
                want[i] = false;
            left += want[i];
        }
        unsigned wrong = held_wrong(m, 0, NBIG, want);
        CHECK(wrong == 0, "scope %u changed: %u entries wrong", n, wrong);
        EQ64(c->dtlb_kept - kept0, 2u * left, "the kept entries counted");
    }
    EQ64(c->dtlb_scopes, 0, "nothing held");
    tm_free(m);
}

/* A full change between fills and a scoped change: what was filled before it is gone and
 * not counted; what was filled after it is dropped and kept by scope. */
static void test_lists_flush(void)
{
    kp_init();
    static bool want[NBIG];
    for (uint32_t i = 0; i < NBIG; i++)
        bscope[i] = (uint8_t)(1u + i % 8u);
    uam_machine *m = build(true, UAM_CACHES_KEPT);
    uam_cpu *c = uam_machine_cpu(m, 0);
    run_loop(m, 0, UAM_DTLB_SIZE);
    run_loop(m, 0, UAM_DTLB_SIZE);
    uam_cpu_xlate_changed(c);
    for (uint32_t i = 0; i < UAM_DTLB_SIZE; i++)
        want[i] = false;
    EQ64(held_wrong(m, 0, UAM_DTLB_SIZE, want), 0, "a full change: nothing held");
    EQ64(c->dtlb_scopes, 0, "and no scope");
    run_loop(m, 16, 16);   /* scopes 1 .. 8, two pages each */
    for (uint32_t i = 16; i < 32; i++)
        want[i] = bscope[i] != 1;
    const uint64_t kept0 = c->dtlb_kept;
    uam_cpu_xlate_changed_scopes(c, BIT(1));
    EQ64(held_wrong(m, 0, UAM_DTLB_SIZE, want), 0, "scope 1 of the refill dropped");
    EQ64(c->dtlb_kept - kept0, 2u * 14u, "the 14 pages of other scopes kept, counted");
    EQ64(c->dtlb_scopes, BIT(2) | BIT(3) | BIT(4) | BIT(5) | BIT(6) | BIT(7) | BIT(8),
         "the scopes held");
    tm_free(m);
}

/*
 * Scope 0 alone after a full change (a hart that keeps nothing, as under a kernel mapped
 * non-global): any scoped change drops every entry. Scope 0 and then other scopes: the
 * scope-0 entries are dropped with the scope named, the others kept and counted; so after.
 */
static void test_lists_loose(void)
{
    kp_init();
    static bool want[NBIG];
    for (uint32_t i = 0; i < NBIG; i++)
        bscope[i] = i < 64u ? 0u : (uint8_t)(1u + i % 2u);   /* 0 .. 63: scope 0; then 1, 2 */
    uam_machine *m = build(true, UAM_CACHES_KEPT);
    uam_cpu *c = uam_machine_cpu(m, 0);
    run_loop(m, 0, UAM_DTLB_SIZE);
    uam_cpu_xlate_changed(c);
    run_loop(m, 0, 64);
    for (uint32_t i = 0; i < UAM_DTLB_SIZE; i++)
        want[i] = i < 64u;
    EQ64(held_wrong(m, 0, UAM_DTLB_SIZE, want), 0, "scope 0 alone filled");
    EQ64(c->dtlb_scopes, 0, "on no list: no bit");
    uint64_t kept0 = c->dtlb_kept;
    uam_cpu_xlate_changed_scopes(c, BIT(5));
    for (uint32_t i = 0; i < UAM_DTLB_SIZE; i++)
        want[i] = false;
    EQ64(held_wrong(m, 0, UAM_DTLB_SIZE, want), 0, "a scope nothing holds named: scope 0 goes");
    EQ64(c->dtlb_kept, kept0, "nothing kept");
    EQ64(c->dtlb_scopes, 0, "no scope held");
    EQ64(c->dtlb_clean, (1u << UAM_DTLB_SETS) - 1u, "every set clean");

    run_loop(m, 0, 64);
    run_loop(m, 64, 16);   /* scopes 1 and 2, eight pages each */
    EQ64(c->dtlb_scopes, UINT64_MAX, "scope 0 listed: every bit");
    kept0 = c->dtlb_kept;
    uam_cpu_xlate_changed_scopes(c, BIT(1));
    for (uint32_t i = 0; i < UAM_DTLB_SIZE; i++)
        want[i] = i >= 64u && i < 80u && bscope[i] == 2u;
    EQ64(held_wrong(m, 0, UAM_DTLB_SIZE, want), 0, "scope 0 and scope 1 dropped, scope 2 kept");
    EQ64(c->dtlb_kept - kept0, 2u * 8u, "scope 2's pages kept, counted");
    EQ64(c->dtlb_scopes, BIT(2), "scope 2 held");

    run_loop(m, 0, 64);   /* scope 0 beside scope 2 */
    kept0 = c->dtlb_kept;
    uam_cpu_xlate_changed_scopes(c, BIT(3));
    EQ64(held_wrong(m, 0, UAM_DTLB_SIZE, want), 0, "scope 0 dropped again, scope 2 kept");
    EQ64(c->dtlb_kept - kept0, 2u * 8u, "counted");
    tm_free(m);
}

/* Classes by epoch: a test ISA whose privilege class is the epoch, so a fifth epoch takes
 * the set of the least recently entered class from it. */
static unsigned kp_epoch;
static unsigned kp_class(unsigned priv)
{
    return priv + 4u * kp_epoch;
}

/*
 * A data-TLB set handed to another class: the entries the old class filled go with it and
 * are not counted after; the new class's entries are dropped and kept by scope.
 */
static void test_lists_handoff(void)
{
    kp_init();
    kp_isa.xlate_class = kp_class;
    for (unsigned i = 6; i <= 10; i++)
        scope_of[i] = (uint8_t)i;   /* pages 6 .. 10: scopes 6 .. 10 */
    uam_machine *m = build(true, UAM_CACHES_KEPT);
    uam_cpu *c = uam_machine_cpu(m, 0);
    uam_bus *bus = uam_machine_bus(m);
    for (uint32_t e = 0; e < 5; e++) {
        const uint32_t x = XE + 0x100u * e;
        PUT(bus, x, LW(A0, 0, S2), LW(A1, 0, S2 + 1), LW(A2, 0, S2 + 2), LW(A3, 0, S2 + 3),
            LW(T0, 0, S2 + 4), J(x + 20, END));
    }
    uam_exec_stats st;
    for (uint32_t e = 0; e < 5; e++) {
        kp_epoch = e;
        for (unsigned i = 0; i < 5; i++)   /* epochs 0 .. 3: pages 1 .. 5; epoch 4: 6 .. 10 */
            setreg(c, S2 + i, VWIN + 0x1000u * (i + (e == 4 ? 6u : 1u)));
        for (unsigned r = 0; r < 2; r++) {
            c->pc = XE + 0x100u * e;
            uam_machine_run(m, 20);
            EQ64(c->pc, END, "ran to the end");
        }
        uam_hart_get_stats(uam_machine_hart(m, 0), &st);
        EQ64(st.jit_dtlb_handoffs, e == 4 ? 1u : 0u, "a set handed over at the fifth class");
    }
    for (unsigned i = 1; i <= 10; i++)
        CHECK(held(m, i), "page %u held", i);
    const uint64_t kept0 = c->dtlb_kept;
    uam_cpu_xlate_changed_scopes(c, BIT(2) | BIT(7));
    CHECK(!held(m, 2) && !held(m, 4) && !held(m, 7), "pages 2, 4 (scope 0) and 7 dropped");
    CHECK(held(m, 1) && held(m, 3) && held(m, 5) && held(m, 6) && held(m, 8) && held(m, 9)
          && held(m, 10), "the others kept");
    EQ64(c->dtlb_kept - kept0, 3u * 3u + 4u, "pages 1, 3, 5 in three sets, 6, 8, 9, 10 in one");
    kp_epoch = 0;
    tm_free(m);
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

/* The scope of each answer on a kept hart: segment n's n + 1, a BAT's (over segment 4) and
 * translation off's 17, from the walk and from the software TLB alike. A flushed hart's
 * translate leaves the scope as it was (its default path sets none). */
static void test_ppc_scopes(void)
{
    for (unsigned k = 0; k < 2; k++) {
        const bool kept = k == 1;
        uam_machine *m = p_build(false, kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED, 1);
        uam_cpu *c = uam_machine_cpu(m, 0);
        static const unsigned want[5] = { 2, 2, 3, 4, 17 };
        for (unsigned pass = 0; pass < 2; pass++)   /* a walk, then the software TLB's entry */
            for (unsigned i = 0; i < 5; i++) {
                uam_xlate x = { 0 };
                CHECK(c->isa->translate(c, p_ea[i], UAM_XLATE_LOAD, &x) == UAM_OK, "ppc: translate");
                EQ64(x.scope, kept ? want[i] : 0, pass ? "ppc: scope, software TLB" : "ppc: scope, walk");
            }
        uam_xlate x = { 0 };
        CHECK(c->isa->translate(c, P_X, UAM_XLATE_FETCH, &x) == UAM_OK, "ppc: fetch, IR off");
        EQ64(x.scope, kept ? 17 : 0, "ppc: scope, translation off");
        x = (uam_xlate){ 0 };
        CHECK(c->isa->translate(c, 0x10000000u + 0x10000u, UAM_XLATE_LOAD, &x) != UAM_OK,
              "ppc: an unmapped page faults");
        tm_free(m);
    }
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
    /* 64-bit: a segment table entry's loss drops everything, on every model */
    m = tm_new(&uam_isa_ppc64);
    CHECK(uam_hart_set_caches(uam_machine_hart(m, 0), UAM_CACHES_KEPT) == UAM_OK, "kept");
    CHECK(!tm_seal(m), "ppc64: sealing refuses kept");
    e = uam_world_fit_error(uam_machine_world(m));
    CHECK(e && strstr(e, "main/hart0 (ppc64): its caches are kept"), "fit: %s", e ? e : "(none)");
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

/* ---- x86-64 --------------------------------------------------------------------------- */

/*
 * A 64-bit guest at CPL 0, RAM over the first 4 MiB, under three roots A, B and C with 4-level
 * paging, CR4.PGE set. Region 0 (the first GiB) is the same table in every root: a global
 * 2 MiB page over the first 2 MiB (code, stack, tables) and a page table with a global page
 * (page 0) and a non-global one (page 1). Region 1 has a table of each root's own: a
 * "global" page (2) mapped to other frames under A and B, and a non-global one (3). Region 2
 * is one table under every root: a global page (4). Region 512 (PML4 entry 1) is one table
 * under every root, read-only under C: a global page (5). X reads one word of each page into
 * eax, ebx, ecx, edx, edi and ebp; each snippet does one guest action and jumps to END;
 * every vector's handler spins at XH.
 */
#define XC_X      0x1000u
#define XC_END    0x1100u
#define XC_SNIP   0x1200u   /* + 0x20 * k */
#define XC_H      0x1F00u   /* every vector's handler: jmp $ */
#define XC_GDT    0x5000u
#define XC_IDT    0x6000u
#define XC_STACK  0x9000u
#define XC_TSS    0x7000u   /* the 32-bit guest's two TSSes, 0x100 apart */
enum { XT_PML4A = 0x10000, XT_PML4B = 0x11000, XT_PML4C = 0x12000, XT_PDPTA = 0x13000,
       XT_PDPTB = 0x14000, XT_PDPTC = 0x15000, XT_PDK = 0x16000, XT_PTK = 0x17000,
       XT_PDA1 = 0x18000, XT_PDB1 = 0x19000, XT_PTA1 = 0x1A000, XT_PTB1 = 0x1B000,
       XT_PDS = 0x1C000, XT_PTS = 0x1D000, XT_PDPTD = 0x20000, XT_PDD = 0x21000,
       XT_PTD = 0x22000 };
/* The six pages X reads, and their frames under A (word 0: 0x1000 + i) and B (0x2000 + i
 * where B's differ). */
static const uint64_t x_va[6] = { 0x210000u, 0x211000u, 0x40012000u, 0x40013000u, 0x80014000u,
                                  0x8000015000ull };
static const uint32_t x_fa[6] = { 0x300000u, 0x301000u, 0x302000u, 0x303000u, 0x304000u, 0x305000u };
static const uint32_t x_fb[6] = { 0x300000u, 0x301000u, 0x312000u, 0x313000u, 0x304000u, 0x305000u };
#define XF_ALT0 0x310000u   /* other frames of pages 0 and 1: 0x2000, 0x2001 */
#define XF_ALT1 0x311000u
#define XF_ALT2 0x320000u   /* 0x3000 */
#define XG      0x100u      /* G */
#define XPS     0x80u       /* PS */
enum { XS_CR3, XS_CR4, XS_CR0, XS_INVLPG, XS_STORE, XS_N };
#define XSNIP(k) (XC_SNIP + 0x20u * (k))
static const unsigned x_dst[6] = { X86_RAX, X86_RBX, X86_RCX, X86_RDX, X86_RDI, X86_RBP };

static void xw(uam_machine *m, uint64_t a, unsigned size, uint64_t v)
{
    CHECK(uam_bus_write(uam_machine_bus(m), a, size, UAM_ACC_LE, v) == UAM_OK, "x86: write 0x%llx",
          (unsigned long long)a);
}

static void xput(uam_machine *m, uint64_t a, const uint8_t *b, size_t n)
{
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, n) == UAM_OK, "x86: code at 0x%llx",
          (unsigned long long)a);
}
#define XPUT(m, a, ...) xput((m), (a), (const uint8_t[]){ __VA_ARGS__ }, \
                             sizeof((const uint8_t[]){ __VA_ARGS__ }))

static void xsysw(uam_cpu *c, uint32_t id, uint64_t v)
{
    CHECK(c->isa->sysreg_write(c, id, v) == UAM_OK, "x86: sysreg %u", (unsigned)id);
}

/* jmp from `at` (5 bytes) to `to`. */
static void xjmp(uam_machine *m, uint32_t at, uint32_t to)
{
    const uint32_t d = to - (at + 5);
    XPUT(m, at, 0xE9, (uint8_t)d, (uint8_t)(d >> 8), (uint8_t)(d >> 16), (uint8_t)(d >> 24));
}

/* The page tables of the three roots (see above). */
static void x_tables(uam_machine *m)
{
    const uint64_t pml4[3] = { XT_PML4A, XT_PML4B, XT_PML4C };
    const uint64_t pdpt[3] = { XT_PDPTA, XT_PDPTB, XT_PDPTC };
    for (unsigned r = 0; r < 3; r++) {
        xw(m, pml4[r], 8, pdpt[r] | 7);
        xw(m, pml4[r] + 8, 8, XT_PDPTD | (r == 2 ? 1u : 3u));   /* C: read-only */
        xw(m, pdpt[r], 8, XT_PDK | 3);
        xw(m, pdpt[r] + 8, 8, (r == 1 ? XT_PDB1 : XT_PDA1) | 7);
        xw(m, pdpt[r] + 16, 8, XT_PDS | 3);
    }
    xw(m, XT_PDK, 8, 0 | XPS | XG | 3);                 /* 0-2 MiB: global, large */
    xw(m, XT_PDK + 8, 8, XT_PTK | 3);
    xw(m, XT_PTK + 8 * 0x10, 8, x_fa[0] | XG | 3);      /* page 0: global */
    xw(m, XT_PTK + 8 * 0x11, 8, x_fa[1] | 3);           /* page 1: not global */
    xw(m, XT_PDA1, 8, XT_PTA1 | 7);
    xw(m, XT_PDB1, 8, XT_PTB1 | 7);
    xw(m, XT_PTA1 + 8 * 0x12, 8, x_fa[2] | XG | 3);     /* page 2: "global" in each root */
    xw(m, XT_PTB1 + 8 * 0x12, 8, x_fb[2] | XG | 3);
    xw(m, XT_PTA1 + 8 * 0x13, 8, x_fa[3] | 3);          /* page 3 */
    xw(m, XT_PTB1 + 8 * 0x13, 8, x_fb[3] | 3);
    xw(m, XT_PDS, 8, XT_PTS | 3);
    xw(m, XT_PTS + 8 * 0x14, 8, x_fa[4] | XG | 3);      /* page 4 */
    xw(m, XT_PDPTD, 8, XT_PDD | 3);
    xw(m, XT_PDD, 8, XT_PTD | 3);
    xw(m, XT_PTD + 8 * 0x15, 8, x_fa[5] | XG | 3);      /* page 5 */
}

/* A sealed machine in 64-bit mode under root A: the tables, the frames, X, END, the
 * snippets and the handlers. */
static uam_machine *x_build(bool jit, uam_hart_caches caches)
{
    uam_machine *m = tm_new(&uam_isa_x86_64);
    if (!m)
        exit(1);
    CHECK(uam_hart_set_caches(uam_machine_hart(m, 0), caches) == UAM_OK, "x86: caches");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x400000u) == UAM_OK, "x86: RAM");
    tm_seal_at(m, XC_X);
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "x86: JIT");
    uam_cpu *c = uam_machine_cpu(m, 0);
    x_tables(m);
    for (unsigned i = 0; i < 6; i++) {
        xw(m, x_fa[i], 4, 0x1000u + i);
        if (x_fb[i] != x_fa[i])
            xw(m, x_fb[i], 4, 0x2000u + i);
    }
    xw(m, XF_ALT0, 4, 0x2000);
    xw(m, XF_ALT1, 4, 0x2001);
    xw(m, XF_ALT2, 4, 0x3000);
    /* X: mov eax,[r8]; mov ebx,[r9]; mov ecx,[r10]; mov edx,[r11]; mov edi,[r14];
     * mov ebp,[r15]; jmp END */
    XPUT(m, XC_X, 0x41, 0x8B, 0x00, 0x41, 0x8B, 0x19, 0x41, 0x8B, 0x0A, 0x41, 0x8B, 0x13,
         0x41, 0x8B, 0x3E, 0x41, 0x8B, 0x2F);
    xjmp(m, XC_X + 18, XC_END);
    XPUT(m, XC_END, 0xEB, 0xFE);
    XPUT(m, XC_H, 0xEB, 0xFE);
    XPUT(m, XSNIP(XS_CR3), 0x0F, 0x22, 0xD8, 0x90);    /* mov cr3, rax */
    XPUT(m, XSNIP(XS_CR4), 0x0F, 0x22, 0xE0, 0x90);    /* mov cr4, rax */
    XPUT(m, XSNIP(XS_CR0), 0x0F, 0x22, 0xC0, 0x90);    /* mov cr0, rax */
    XPUT(m, XSNIP(XS_INVLPG), 0x0F, 0x01, 0x38, 0x90); /* invlpg [rax] */
    XPUT(m, XSNIP(XS_STORE), 0x41, 0x89, 0x1C, 0x24);    /* mov [r12], ebx */
    for (unsigned k = 0; k < XS_N; k++)
        xjmp(m, XSNIP(k) + 4, XC_END);
    /* GDT: null, 64-bit code 0x08, data 0x10; every vector an interrupt gate to XH */
    xw(m, XC_GDT, 8, 0);
    xw(m, XC_GDT + 8, 8, 0x00AF9A000000FFFFull);
    xw(m, XC_GDT + 16, 8, 0x00CF92000000FFFFull);
    for (unsigned v = 0; v < 32; v++) {
        xw(m, XC_IDT + 16 * v, 8, (XC_H & 0xFFFF) | (uint64_t)0x08 << 16 | (uint64_t)0x8E << 40);
        xw(m, XC_IDT + 16 * v + 8, 8, 0);
    }
    xsysw(c, X86_SR_GDTR_BASE, XC_GDT);
    xsysw(c, X86_SR_GDTR_LIMIT, 23);
    xsysw(c, X86_SR_IDTR_BASE, XC_IDT);
    xsysw(c, X86_SR_IDTR_LIMIT, 32 * 16 - 1);
    xsysw(c, X86_SR_CR4, CR4_PAE | CR4_PGE);
    xsysw(c, X86_SR_CR3, XT_PML4A);
    CHECK(x86_wrmsr(c, MSR_EFER, EFER_LME | EFER_NXE) == UAM_OK, "x86: EFER");
    xsysw(c, X86_SR_CR0, CR0_ET | CR0_PE | CR0_PG | CR0_WP);
    CHECK(x86_st(c)->efer & EFER_LMA, "x86: long mode");
    CHECK(x86_load_seg_nocheck(c, X86_SEG_CS, 0x08) == UAM_OK
          && x86_load_seg_nocheck(c, X86_SEG_SS, 0x10) == UAM_OK
          && x86_load_seg_nocheck(c, X86_SEG_DS, 0x10) == UAM_OK, "x86: segments");
    const unsigned base[6] = { X86_R8, X86_R9, X86_R10, X86_R11, X86_R14, X86_R15 };
    for (unsigned i = 0; i < 6; i++)
        x86_set_gpr(c, base[i], x_va[i]);
    x86_set_gpr(c, X86_R12, x_va[5]);
    return m;
}

/* From pc until END (or a handler); the stack reset first. */
static void x_run(uam_machine *m, uint32_t pc)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    x86_set_gpr(c, X86_RSP, XC_STACK);
    c->pc = pc;
    uam_machine_run(m, 400);
}

static void x_run_x(uam_machine *m)
{
    x_run(m, XC_X);
    EQ64(uam_machine_cpu(m, 0)->pc, XC_END, "x86: X ran to the end");
}

/* Snippet k with rax = a (rbx = page 5's word, for the store); to END. */
static void x_act(uam_machine *m, unsigned k, uint64_t a)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    x86_set_gpr(c, X86_RAX, a);
    x86_set_gpr(c, X86_RBX, 0x1005);
    x_run(m, XSNIP(k));
    EQ64(c->pc, XC_END, "x86: a snippet ran to the end");
}

typedef struct xreads { uint32_t p[6]; } xreads;
static xreads x_reads(uam_machine *m)
{
    xreads r;
    for (unsigned i = 0; i < 6; i++)
        r.p[i] = (uint32_t)x86_gpr(uam_machine_cpu(m, 0), x_dst[i]);
    return r;
}
#define CHECK_XREADS(m, a, b, c, d, e, f, what) do {                                   \
        const xreads r_ = x_reads(m);                                                  \
        CHECK(r_.p[0] == (a) && r_.p[1] == (b) && r_.p[2] == (c) && r_.p[3] == (d)     \
              && r_.p[4] == (e) && r_.p[5] == (f), "%s: %x %x %x %x %x %x", (what),    \
              r_.p[0], r_.p[1], r_.p[2], r_.p[3], r_.p[4], r_.p[5]);                   \
    } while (0)

/* Which of X's six pages the hart's data TLB holds in a read entry, as bits 0..5. */
static unsigned x_held_set(uam_cpu *c)
{
    unsigned b = 0;
    for (unsigned i = 0; i < 6; i++) {
        const uint64_t vpage = x_va[i] >> UAM_PAGE_SHIFT;
        for (unsigned s = 0; s < UAM_DTLB_SETS; s++)
            if (*uam_cpu_dtlb_ent(c, s, UAM_DTLB_RT, (unsigned)vpage & (UAM_DTLB_SIZE - 1)) == vpage)
                b |= 1u << i;
    }
    return b;
}

/*
 * One guest on a configuration: every x86 action of 18.2.4 for a guest that keeps the
 * rules, the reads checked after each; the state digest at the end. Then the rule broken (a
 * global PTE edited without INVLPG, CR3 loaded): its read returned in *stale.
 */
static uint64_t x_guest(bool jit, uam_hart_caches caches, uint32_t *stale)
{
    uam_machine *m = x_build(jit, caches);
    uam_cpu *c = uam_machine_cpu(m, 0);
    x_run_x(m);
    x_run_x(m);
    CHECK_XREADS(m, 0x1000, 0x1001, 0x1002, 0x1003, 0x1004, 0x1005, "x86: under A");
    x_act(m, XS_CR3, XT_PML4B);                                   /* a switch to B */
    x_run_x(m);
    CHECK_XREADS(m, 0x1000, 0x1001, 0x2002, 0x2003, 0x1004, 0x1005, "x86: under B");
    x_act(m, XS_CR3, XT_PML4B);                                   /* the same value */
    x_run_x(m);
    CHECK_XREADS(m, 0x1000, 0x1001, 0x2002, 0x2003, 0x1004, 0x1005, "x86: B again");
    x_act(m, XS_CR3, XT_PML4A);
    x_run_x(m);
    CHECK_XREADS(m, 0x1000, 0x1001, 0x1002, 0x1003, 0x1004, 0x1005, "x86: back to A");
    xw(m, XT_PTK + 8 * 0x10, 8, XF_ALT0 | XG | 3);                /* a global PTE, INVLPG */
    x_act(m, XS_INVLPG, x_va[0]);
    x_run_x(m);
    CHECK_XREADS(m, 0x2000, 0x1001, 0x1002, 0x1003, 0x1004, 0x1005, "x86: INVLPG of a global page");
    xw(m, XT_PTK + 8 * 0x11, 8, XF_ALT1 | 3);                     /* a PTE, then CR3 */
    x_act(m, XS_CR3, XT_PML4A);
    x_run_x(m);
    CHECK_XREADS(m, 0x2000, 0x2001, 0x1002, 0x1003, 0x1004, 0x1005, "x86: a non-global PTE, CR3");
    x_act(m, XS_CR4, CR4_PAE);                                    /* PGE clear */
    x_run_x(m);
    CHECK_XREADS(m, 0x2000, 0x2001, 0x1002, 0x1003, 0x1004, 0x1005, "x86: PGE clear");
    xw(m, XT_PTK + 8 * 0x10, 8, x_fa[0] | XG | 3);                /* G without PGE, CR3 */
    x_act(m, XS_CR3, XT_PML4B);
    x_run_x(m);
    CHECK_XREADS(m, 0x1000, 0x2001, 0x2002, 0x2003, 0x1004, 0x1005, "x86: G without PGE");
    x_act(m, XS_CR4, CR4_PAE | CR4_PGE);                          /* PGE set again */
    x_act(m, XS_CR3, XT_PML4A);
    x_run_x(m);
    CHECK_XREADS(m, 0x1000, 0x2001, 0x1002, 0x1003, 0x1004, 0x1005, "x86: PGE set");
    x_act(m, XS_STORE, 0);                                        /* a store to page 5 */
    x_act(m, XS_CR3, XT_PML4C);                                   /* C: page 5 read-only */
    x_run(m, XSNIP(XS_STORE));
    EQ64(c->pc, XC_H, "x86: a store to page 5 under C faults");
    EQ64(x86_st(c)->cr2, x_va[5], "x86: CR2");
    x_run_x(m);
    CHECK_XREADS(m, 0x1000, 0x2001, 0x1002, 0x1003, 0x1004, 0x1005, "x86: under C");
    x_act(m, XS_CR0, CR0_ET | CR0_PE | CR0_PG);                   /* CR0.WP clear: a full change */
    x_run(m, XSNIP(XS_STORE));
    EQ64(c->pc, XC_END, "x86: a supervisor store to a read-only page, WP clear");
    x_act(m, XS_CR0, CR0_ET | CR0_PE | CR0_PG | CR0_WP);
    x_act(m, XS_CR3, XT_PML4A);
    x_run_x(m);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "x86: snapshot");
    const uint64_t dig = s ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    /* the rule broken: page 0's global PTE edited, no INVLPG; a switch to B */
    xw(m, XT_PTK + 8 * 0x10, 8, XF_ALT2 | XG | 3);
    x_act(m, XS_CR3, XT_PML4B);
    x_run_x(m);
    *stale = x_reads(m).p[0];
    EQ64(x_reads(m).p[2], 0x2002, "x86: page 2 read through B");
    tm_free(m);
    return dig;
}

/* Four configurations (interpreter or JIT, flushed or kept); kept ones only when `kept`. */
static void test_x86_four(bool kept)
{
    uint32_t stale[4];
    uint64_t dig[4];
    const unsigned n = kept ? 4 : 2;
    for (unsigned k = 0; k < n; k++)
        dig[k] = x_guest(k & 1, k & 2 ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED, &stale[k]);
    for (unsigned k = 1; k < n; k++)
        EQ64(dig[k], dig[0], "x86: state digest = the flushed interpreter's");
    for (unsigned k = 0; k < n; k++)
        EQ64(stale[k], k & 2 ? 0x1000 : 0x3000,
             k & 2 ? "x86: kept: the global PTE edit without INVLPG unseen (decision 1)"
                   : "x86: flushed: the edit seen at any CR3 load");
}

/*
 * What each action keeps on a kept hart: the JIT's data-TLB entries, and the walk cache's
 * (ISA walks when X runs again: on the interpreter every access goes through it). The same
 * on a flushed hart: every action but INVLPG drops everything.
 */
static void x_entries(bool jit, bool kept)
{
    uam_machine *m = x_build(jit, kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED);
    uam_cpu *c = uam_machine_cpu(m, 0);
    char what[64];
    snprintf(what, sizeof(what), "x86 %s %s", jit ? "JIT" : "interpreter", kept ? "kept" : "flushed");
    x_run_x(m);
    x_run_x(m);
    if (jit)
        EQ64(x_held_set(c), 0x3F, what);
    uint64_t walks, sw = c->xlate_switches, full = c->xlate_full;
    uint32_t gen = c->xlate_gen;

    /* A to B: the global pages of regions 0, 2 and 512 stay; region 1's path differs */
    x_act(m, XS_CR3, XT_PML4B);
    EQ64(c->xlate_switches, sw + 1, what);
    CHECK(c->xlate_gen != gen, "%s: CR3: xlate_gen moved", what);
    EQ64(c->xlate_full, full + (kept ? 0 : 1), what);
    if (jit)
        EQ64(x_held_set(c), kept ? 0x31u : 0u, what);
    if (jit && kept)
        EQ64(c->dtlb_kept, 3, what);
    walks = c->isa_walks;
    x_run_x(m);
    EQ64(c->isa_walks - walks, kept ? 3 : 6, what);   /* pages 1, 2 and 3 */

    /* B again: the non-global pages go, the global ones stay (page 2's region included) */
    full = c->xlate_full;
    x_act(m, XS_CR3, XT_PML4B);
    EQ64(c->xlate_full, full + (kept ? 0 : 1), what);
    if (jit)
        EQ64(x_held_set(c), kept ? 0x35u : 0u, what);
    walks = c->isa_walks;
    x_run_x(m);
    EQ64(c->isa_walks - walks, kept ? 2 : 6, what);

    /* B to C: region 1's table differs, and region 512's PML4 entry is read-only */
    x_act(m, XS_CR3, XT_PML4C);
    if (jit)
        EQ64(x_held_set(c), kept ? 0x11u : 0u, what);
    walks = c->isa_walks;
    x_run_x(m);
    EQ64(c->isa_walks - walks, kept ? 4 : 6, what);
    CHECK_XREADS(m, 0x1000, 0x1001, 0x1002, 0x1003, 0x1004, 0x1005, what);

    /* INVLPG of a global page: that page alone, on either */
    x_act(m, XS_INVLPG, x_va[0]);
    if (jit)
        EQ64(x_held_set(c), 0x3Eu, what);
    walks = c->isa_walks;
    x_run_x(m);
    EQ64(c->isa_walks - walks, 1, what);

    /* full changes: CR4.PGE, CR0.WP, EFER.NXE, A20M#, SMM entry and RSM */
    for (unsigned a = 0; a < 5; a++) {
        x_run_x(m);
        full = c->xlate_full;
        switch (a) {
        case 0: x_act(m, XS_CR4, CR4_PAE); x_act(m, XS_CR4, CR4_PAE | CR4_PGE); break;
        case 1: x_act(m, XS_CR0, CR0_ET | CR0_PE | CR0_PG); break;
        case 2: CHECK(x86_wrmsr(c, MSR_EFER, EFER_LME | EFER_LMA) == UAM_OK, "%s: EFER", what); break;
        case 3:
            uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_X86_IRQ_A20M, 1);
            uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_X86_IRQ_A20M, 0);
            break;
        case 4: {
            uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_X86_IRQ_SMI, 1);
            uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_X86_IRQ_SMI, 0);
            CHECK(c->isa->irq_take(c) && x86_st(c)->in_smm, "%s: SMM entered", what);
            uint64_t pc = 0;
            CHECK(x86_smm_rsm(c, 0, &pc) == UAM_OK && !x86_st(c)->in_smm, "%s: RSM", what);
            break;
        }
        }
        CHECK(c->xlate_full > full, "%s: action %u a full change", what, a);
        if (jit)
            EQ64(x_held_set(c), 0, what);
        walks = c->isa_walks;
        x_run_x(m);
        CHECK(c->isa_walks - walks >= 6, "%s: action %u: %llu walks", what, a,
              (unsigned long long)(c->isa_walks - walks));
        CHECK_XREADS(m, 0x1000, 0x1001, 0x1002, 0x1003, 0x1004, 0x1005, what);
    }
    tm_free(m);
}

/*
 * A machine for the tests that translate without running code: RAM over the first 4 MiB,
 * sealed, the processor in protected mode with paging off. pcid: CPUID reports PCID (the
 * board's CPUID port), so CR4.PCIDE can be set.
 */
static void xm_cpuid(void *ctx, uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    (void)ctx;
    if (leaf == 1 && sub == 0)
        r[2] |= 1u << 17;
}
static const uam_x86_port_cpuid_ops xm_cpuid_ops = { .cpuid = xm_cpuid };

static uam_machine *xm_build(bool kept, bool pcid)
{
    uam_machine *m = tm_new(&uam_isa_x86_64);
    if (!m)
        exit(1);
    CHECK(uam_hart_set_caches(uam_machine_hart(m, 0), kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED)
          == UAM_OK, "x86: caches");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x400000u) == UAM_OK, "x86: RAM");
    if (pcid) {
        uam_brick *pb = tm_receiver(m, "plat", NULL, NULL, 0);
        uam_x86_offer_cpuid(pb, "cpuid", &xm_cpuid_ops, NULL);
        CHECK(uam_port_join_named(m, "hart0:cpuid", "plat:cpuid") == UAM_OK, "x86: CPUID port");
    }
    tm_seal_at(m, XC_X);
    return m;
}

/* Translate va for a load: its physical address (0 on a fault), its scope in *scope and
 * the walks it made in *walks. */
static uint64_t xm_tr(uam_cpu *c, uint64_t va, unsigned *scope, unsigned *walks)
{
    uam_xlate x = { 0 };
    const uint64_t w = c->isa_walks;
    const uam_status st = c->isa->translate(c, va, UAM_XLATE_LOAD, &x);
    if (scope)
        *scope = x.scope;
    if (walks)
        *walks = (unsigned)(c->isa_walks - w);
    return st == UAM_OK ? x.paddr : 0;
}

/* Paging on: cr4 (PAE and PGE or PSE and PGE), root, and long mode if lm. */
static void xm_paging(uam_cpu *c, uint64_t cr4, uint64_t root, bool lm)
{
    xsysw(c, X86_SR_CR4, cr4);
    xsysw(c, X86_SR_CR3, root);
    if (lm)
        CHECK(x86_wrmsr(c, MSR_EFER, EFER_LME) == UAM_OK, "x86: EFER");
    xsysw(c, X86_SR_CR0, CR0_ET | CR0_PE | CR0_PG | CR0_WP);
}

/* Expect: translate va gives pa with `walks` walks (and, on a kept hart, scope `scope`;
 * on a flushed one none). */
#define XM_EXPECT(c, kept, va, pa, sc, w, what) do {                                    \
        unsigned s_, w_;                                                               \
        const uint64_t p_ = xm_tr((c), (va), &s_, &w_);                                \
        CHECK(p_ == (pa) && s_ == ((kept) ? (unsigned)(sc) : 0u) && w_ == (unsigned)(w),\
              "%s: va 0x%llx: pa 0x%llx scope %u walks %u (want 0x%llx %u %u)", (what), \
              (unsigned long long)(va), (unsigned long long)p_, s_, w_,                \
              (unsigned long long)(pa), (kept) ? (unsigned)(sc) : 0u, (unsigned)(w));   \
    } while (0)

/*
 * 32-bit paging with 4 MiB pages: regions of 4 MiB (va >> 22). Region 0 a global 4 MiB
 * page under both roots, region 1 a page table of each root's own, region 2 one page table
 * under both. A switch keeps regions 0 and 2; region 1 is walked again and reads the new
 * root's page. Then a global PTE of region 2 edited without INVLPG and a switch: a kept
 * hart may still give the old frame (decision 1), a flushed one gives the new.
 */
static void test_x86_paging32(bool kept)
{
    char what[48];
    snprintf(what, sizeof(what), "x86 32-bit paging %s", kept ? "kept" : "flushed");
    uam_machine *m = xm_build(kept, false);
    uam_cpu *c = uam_machine_cpu(m, 0);
    const uint32_t pda = 0x10000, pdb = 0x11000, pta = 0x12000, ptb = 0x13000, pts = 0x14000;
    for (unsigned r = 0; r < 2; r++) {
        const uint32_t pd = r ? pdb : pda;
        xw(m, pd, 4, 0 | XPS | XG | 3);
        xw(m, pd + 4, 4, (r ? ptb : pta) | 3);
        xw(m, pd + 8, 4, pts | 3);
    }
    xw(m, pta + 4, 4, 0x300000u | XG | 3);
    xw(m, ptb + 4, 4, 0x310000u | XG | 3);
    xw(m, pts + 8, 4, 0x320000u | XG | 3);
    xm_paging(c, CR4_PSE | CR4_PGE, pda, false);
    XM_EXPECT(c, kept, 0x123000u, 0x123000u, 1, 1, what);
    XM_EXPECT(c, kept, 0x401000u, 0x300000u, 2, 1, what);
    XM_EXPECT(c, kept, 0x802000u, 0x320000u, 3, 1, what);
    xsysw(c, X86_SR_CR3, pdb);
    XM_EXPECT(c, kept, 0x123000u, 0x123000u, 1, kept ? 0 : 1, what);
    XM_EXPECT(c, kept, 0x401000u, 0x310000u, 2, 1, what);
    XM_EXPECT(c, kept, 0x802000u, 0x320000u, 3, kept ? 0 : 1, what);
    xw(m, pts + 8, 4, 0x330000u | XG | 3);   /* the rule broken */
    xsysw(c, X86_SR_CR3, pda);
    XM_EXPECT(c, kept, 0x802000u, kept ? 0x320000u : 0x330000u, 3, kept ? 0 : 1, what);
    XM_EXPECT(c, kept, 0x401000u, 0x300000u, 2, 1, what);
    tm_free(m);
}

/* PAE paging: regions of 1 GiB (va >> 30), the path a PDPTE. PDPTE 0 the same under both
 * roots, PDPTE 1 each root's own. */
static void test_x86_pae(bool kept)
{
    char what[48];
    snprintf(what, sizeof(what), "x86 PAE %s", kept ? "kept" : "flushed");
    uam_machine *m = xm_build(kept, false);
    uam_cpu *c = uam_machine_cpu(m, 0);
    const uint32_t pdpta = 0x10000, pdptb = 0x10020, pd0 = 0x11000, pda = 0x12000, pdb = 0x13000,
                   pt0 = 0x14000, pta = 0x15000, ptb = 0x16000;
    xw(m, pdpta, 8, pd0 | 1);
    xw(m, pdptb, 8, pd0 | 1);
    xw(m, pdpta + 8, 8, pda | 1);
    xw(m, pdptb + 8, 8, pdb | 1);
    xw(m, pd0, 8, 0 | XPS | XG | 3);
    xw(m, pd0 + 8, 8, pt0 | 3);
    xw(m, pt0 + 8 * 0x10, 8, 0x300000u | XG | 3);
    xw(m, pt0 + 8 * 0x11, 8, 0x301000u | 3);
    xw(m, pda, 8, pta | 3);
    xw(m, pdb, 8, ptb | 3);
    xw(m, pta + 8 * 0x12, 8, 0x310000u | XG | 3);
    xw(m, ptb + 8 * 0x12, 8, 0x320000u | XG | 3);
    xm_paging(c, CR4_PAE | CR4_PGE, pdpta, false);
    XM_EXPECT(c, kept, 0x210000u, 0x300000u, 1, 1, what);
    XM_EXPECT(c, kept, 0x211000u, 0x301000u, 0, 1, what);
    XM_EXPECT(c, kept, 0x40012000u, 0x310000u, 2, 1, what);
    XM_EXPECT(c, kept, 0x3000u, 0x3000u, 1, 1, what);
    xsysw(c, X86_SR_CR3, pdptb);
    XM_EXPECT(c, kept, 0x210000u, 0x300000u, 1, kept ? 0 : 1, what);
    XM_EXPECT(c, kept, 0x211000u, 0x301000u, 0, 1, what);
    XM_EXPECT(c, kept, 0x40012000u, 0x320000u, 2, 1, what);
    XM_EXPECT(c, kept, 0x3000u, 0x3000u, 1, kept ? 0 : 1, what);
    tm_free(m);
}

/* 4-level tables with one global page in each of the first n regions: region k's page at
 * (k << 30) + (k << 12), frame 0x300000 + (k << 12); every PDPTE the same table. */
static void xm_regions(uam_machine *m, unsigned n)
{
    const uint32_t pml4 = 0x10000, pdpt = 0x11000, pd = 0x12000, pt = 0x13000;
    xw(m, pml4, 8, pdpt | 3);
    for (unsigned k = 0; k < n; k++) {
        xw(m, pdpt + 8 * k, 8, pd | 3);
        xw(m, pt + 8 * k, 8, (0x300000u + (k << 12)) | XG | 3);
    }
    xw(m, pd, 8, pt | 3);
}
#define XM_RVA(k) (((uint64_t)(k) << 30) + ((uint64_t)(k) << 12))

/* 65 regions: the first 64 take the table's slots (scopes 1..64), the 65th has none (scope
 * 0: every switch drops it). A switch keeps the 64. A full change empties the table. */
static void test_x86_regions(bool kept)
{
    char what[48];
    snprintf(what, sizeof(what), "x86 65 regions %s", kept ? "kept" : "flushed");
    uam_machine *m = xm_build(kept, false);
    uam_cpu *c = uam_machine_cpu(m, 0);
    xm_regions(m, 65);
    xm_paging(c, CR4_PAE | CR4_PGE, 0x10000, true);
    for (unsigned k = 0; k < 65; k++)
        XM_EXPECT(c, kept, XM_RVA(k), 0x300000u + (k << 12), k < 64 ? k + 1 : 0, 1, what);
    xsysw(c, X86_SR_CR3, 0x10000);
    for (unsigned k = 0; k < 65; k++)
        XM_EXPECT(c, kept, XM_RVA(k), 0x300000u + (k << 12), k < 64 ? k + 1 : 0,
                  kept && k < 64 ? 0 : 1, what);
    xsysw(c, X86_SR_CR4, CR4_PAE);                 /* PGE: a full change */
    xsysw(c, X86_SR_CR4, CR4_PAE | CR4_PGE);
    XM_EXPECT(c, kept, XM_RVA(64), 0x300000u + (64u << 12), 1, 1, what);
    XM_EXPECT(c, kept, XM_RVA(0), 0x300000u, 2, 1, what);
    tm_free(m);
}

/*
 * The walk cache keeps only what the switch kept: an entry a full change made stale (A20M#
 * asserted: the walk now reads another page table) is not brought back by a later switch.
 * Region 0's page table for 0x400000 is at 0x11E000; with bit 20 forced to 0 the walk reads
 * the one at 0x01E000, which maps another frame.
 */
static void test_x86_stale_gen(bool kept)
{
    char what[48];
    snprintf(what, sizeof(what), "x86 walk cache generation %s", kept ? "kept" : "flushed");
    uam_machine *m = xm_build(kept, false);
    uam_cpu *c = uam_machine_cpu(m, 0);
    xm_regions(m, 1);
    xw(m, 0x12000 + 16, 8, 0x11E000u | 3);
    xw(m, 0x11E000u, 8, 0x230000u | XG | 3);
    xw(m, 0x01E000u, 8, 0x231000u | XG | 3);
    xm_paging(c, CR4_PAE | CR4_PGE, 0x10000, true);
    XM_EXPECT(c, kept, 0x400000u, 0x230000u, 1, 1, what);
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_X86_IRQ_A20M, 1);
    xsysw(c, X86_SR_CR3, 0x10000);
    XM_EXPECT(c, kept, 0x400000u, 0x231000u, 1, 1, what);
    XM_EXPECT(c, kept, 0x400000u, 0x231000u, 1, 0, what);
    tm_free(m);
}

/*
 * A task switch that loads CR3 (32-bit protected mode, 32-bit paging, from the TSS at
 * 0x7000 to the one at 0x7100 whose CR3 is the other root): as a CR3 load.
 */
static void test_x86_task(bool kept)
{
    char what[48];
    snprintf(what, sizeof(what), "x86 task switch %s", kept ? "kept" : "flushed");
    uam_machine *m = xm_build(kept, false);
    uam_cpu *c = uam_machine_cpu(m, 0);
    const uint32_t pda = 0x10000, pdb = 0x11000, pta = 0x12000, ptb = 0x13000;
    for (unsigned r = 0; r < 2; r++) {
        const uint32_t pd = r ? pdb : pda;
        xw(m, pd, 4, 0 | XPS | XG | 3);
        xw(m, pd + 4, 4, (r ? ptb : pta) | 3);
    }
    xw(m, pta + 4, 4, 0x300000u | XG | 3);
    xw(m, ptb + 4, 4, 0x310000u | XG | 3);
    const uint64_t tss_desc = 0x0000890000000067ull;   /* 32-bit TSS, available, limit 0x67 */
    xw(m, XC_GDT, 8, 0);
    xw(m, XC_GDT + 8, 8, 0x00CF9A000000FFFFull);
    xw(m, XC_GDT + 16, 8, 0x00CF92000000FFFFull);
    xw(m, XC_GDT + 24, 8, tss_desc | (uint64_t)XC_TSS << 16);
    xw(m, XC_GDT + 32, 8, tss_desc | (uint64_t)(XC_TSS + 0x100) << 16);
    const uint32_t t2 = XC_TSS + 0x100;
    xw(m, t2 + 0x1C, 4, pdb);                 /* CR3 */
    xw(m, t2 + 0x20, 4, XC_X);                /* EIP */
    xw(m, t2 + 0x24, 4, 2);                   /* EFLAGS */
    const uint16_t sel[6] = { 0x10, 0x08, 0x10, 0x10, 0x10, 0x10 };   /* ES CS SS DS FS GS */
    for (unsigned i = 0; i < 6; i++)
        xw(m, t2 + 0x48 + 4 * i, 2, sel[i]);
    xsysw(c, X86_SR_GDTR_BASE, XC_GDT);
    xsysw(c, X86_SR_GDTR_LIMIT, 39);
    xm_paging(c, CR4_PSE | CR4_PGE, pda, false);
    CHECK(x86_load_seg_nocheck(c, X86_SEG_CS, 0x08) == UAM_OK
          && x86_load_seg_nocheck(c, X86_SEG_SS, 0x10) == UAM_OK
          && x86_load_seg_nocheck(c, X86_SEG_DS, 0x10) == UAM_OK
          && x86_ltr(c, 0x18) == UAM_OK, "%s: protected mode", what);
    XM_EXPECT(c, kept, 0x123000u, 0x123000u, 1, 1, what);
    XM_EXPECT(c, kept, 0x401000u, 0x300000u, 2, 1, what);
    const uint64_t sw = c->xlate_switches, full = c->xlate_full;
    uint64_t pc = 0;
    CHECK(x86_task_switch(c, 0x20, X86_TASK_JMP, XC_X, false, 0, &pc) == UAM_OK, "%s: switch", what);
    EQ64(x86_st(c)->cr3, pdb, what);
    EQ64(c->xlate_switches, sw + 1, what);
    EQ64(c->xlate_full, full + (kept ? 0 : 1), what);
    XM_EXPECT(c, kept, 0x123000u, 0x123000u, 1, kept ? 0 : 1, what);
    XM_EXPECT(c, kept, 0x401000u, 0x310000u, 2, 1, what);
    tm_free(m);
}

/*
 * 4-level, two roots of their own PML4 and PDPT. Region 0's PDPT entry names the same page
 * directory under both, writable under A and read-only under B: its path differs, so a
 * store there faults after the switch. Region 1's is the same writable entry: kept.
 */
static void test_x86_path_bits(bool kept)
{
    char what[48];
    snprintf(what, sizeof(what), "x86 path bits %s", kept ? "kept" : "flushed");
    uam_machine *m = xm_build(kept, false);
    uam_cpu *c = uam_machine_cpu(m, 0);
    const uint32_t pml4a = 0x10000, pml4b = 0x11000, pdpta = 0x12000, pdptb = 0x13000,
                   pd = 0x14000, pt = 0x15000;
    xw(m, pml4a, 8, pdpta | 3);
    xw(m, pml4b, 8, pdptb | 3);
    xw(m, pdpta, 8, pd | 3);
    xw(m, pdptb, 8, pd | 1);
    xw(m, pdpta + 8, 8, pd | 3);
    xw(m, pdptb + 8, 8, pd | 3);
    xw(m, pd, 8, pt | 3);
    xw(m, pt + 8 * 0x10, 8, 0x300000u | XG | 3);
    xw(m, pt + 8 * 0x11, 8, 0x301000u | XG | 3);
    xm_paging(c, CR4_PAE | CR4_PGE, pml4a, true);
    const uint64_t va0 = 0x10000u, va1 = 0x40011000u;
    for (unsigned r = 0; r < 2; r++) {
        if (r)
            xsysw(c, X86_SR_CR3, pml4b);
        for (unsigned k = 0; k < 2; k++) {
            uam_xlate x = { 0 };
            const uint64_t w = c->isa_walks;
            const uam_status st = c->isa->translate(c, k ? va1 : va0, UAM_XLATE_STORE, &x);
            const bool ok = !(r == 1 && k == 0);
            CHECK((st == UAM_OK) == ok && (!ok || x.paddr == (k ? 0x301000u : 0x300000u)),
                  "%s: root %c, region %u: a store %s", what, r ? 'B' : 'A', k,
                  ok ? "goes through" : "faults");
            if (r == 1 && k == 1)
                EQ64(c->isa_walks - w, kept ? 0u : 1u, "region 1 kept: no walk");
        }
    }
    tm_free(m);
}

/*
 * A linear access from C (x86_lin_read) on a kept hart fills the walk cache with a scope:
 * a global page of region 0 at 0x10000 takes walk-cache entry 0x10; a read of 0x40010000
 * (region 1, not global, each root's own page table) takes the entry over. A switch keeps
 * region 0 and not region 1: the read after it reads the new root's frame.
 */
static void test_x86_lin(bool kept)
{
    char what[48];
    snprintf(what, sizeof(what), "x86 linear access %s", kept ? "kept" : "flushed");
    uam_machine *m = xm_build(kept, false);
    uam_cpu *c = uam_machine_cpu(m, 0);
    const uint32_t pml4a = 0x10000, pml4b = 0x11000, pdpta = 0x12000, pdptb = 0x13000,
                   pd = 0x14000, pt = 0x15000, pda = 0x16000, pdb = 0x17000, pta = 0x18000,
                   ptb = 0x19000;
    xw(m, pml4a, 8, pdpta | 3);
    xw(m, pml4b, 8, pdptb | 3);
    xw(m, pdpta, 8, pd | 3);
    xw(m, pdptb, 8, pd | 3);
    xw(m, pdpta + 8, 8, pda | 3);
    xw(m, pdptb + 8, 8, pdb | 3);
    xw(m, pd, 8, pt | 3);
    xw(m, pt + 8 * 0x10, 8, 0x300000u | XG | 3);
    xw(m, pda, 8, pta | 3);
    xw(m, pdb, 8, ptb | 3);
    xw(m, pta + 8 * 0x10, 8, 0x320000u | 3);
    xw(m, ptb + 8 * 0x10, 8, 0x330000u | 3);
    xw(m, 0x320000u, 4, 0xAAAA);
    xw(m, 0x330000u, 4, 0xBBBB);
    xm_paging(c, CR4_PAE | CR4_PGE, pml4a, true);
    XM_EXPECT(c, kept, 0x10000u, 0x300000u, 1, 1, what);
    uint64_t v = 0;
    CHECK(x86_lin_read(c, 0x40010000u, 4, &v, true) == UAM_OK && v == 0xAAAA,
          "%s: root A reads 0x%llx", what, (unsigned long long)v);
    xsysw(c, X86_SR_CR3, pml4b);
    v = 0;
    CHECK(x86_lin_read(c, 0x40010000u, 4, &v, true) == UAM_OK && v == 0xBBBB,
          "%s: root B reads 0x%llx (want 0xbbbb)", what, (unsigned long long)v);
    tm_free(m);
}

/* CR4.PCIDE cleared: every TLB entry goes, global ones included (a full change on a kept
 * hart; a flushed hart keeps nothing across a switch, and its path is as it was). */
static void test_x86_pcide(bool kept)
{
    char what[48];
    snprintf(what, sizeof(what), "x86 PCIDE %s", kept ? "kept" : "flushed");
    uam_machine *m = xm_build(kept, true);
    uam_cpu *c = uam_machine_cpu(m, 0);
    xm_regions(m, 1);
    xm_paging(c, CR4_PAE | CR4_PGE, 0x10000, true);
    xsysw(c, X86_SR_CR4, CR4_PAE | CR4_PGE | CR4_PCIDE);
    XM_EXPECT(c, kept, XM_RVA(0), 0x300000u, 1, 1, what);
    xsysw(c, X86_SR_CR3, 0x10000);
    XM_EXPECT(c, kept, XM_RVA(0), 0x300000u, 1, kept ? 0 : 1, what);
    const uint64_t full = c->xlate_full;
    xsysw(c, X86_SR_CR4, CR4_PAE | CR4_PGE);
    EQ64(c->xlate_full, full + (kept ? 1 : 0), what);
    XM_EXPECT(c, kept, XM_RVA(0), 0x300000u, 1, kept ? 1 : 0, what);
    tm_free(m);
}

/* The scope of each answer on a kept hart: a global page's region's slot + 1 in the order
 * regions first appear, 0 for a page that is not global; from the walk and from the walk
 * cache alike. A flushed hart's translate leaves it as it was. */
static void test_x86_scopes(bool kept)
{
    char what[48];
    snprintf(what, sizeof(what), "x86 scopes %s", kept ? "kept" : "flushed");
    uam_machine *m = x_build(false, kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED);
    uam_cpu *c = uam_machine_cpu(m, 0);
    static const unsigned want[6] = { 1, 0, 2, 0, 3, 4 };
    for (unsigned pass = 0; pass < 2; pass++)
        for (unsigned i = 0; i < 6; i++)
            XM_EXPECT(c, kept, x_va[i], x_fa[i], want[i], pass ? 0 : 1, what);
    uam_xlate x = { 0 };
    CHECK(c->isa->translate(c, XC_X, UAM_XLATE_FETCH, &x) == UAM_OK, "%s: fetch", what);
    EQ64(x.scope, kept ? 1 : 0, what);
    x = (uam_xlate){ 0 };
    CHECK(c->isa->translate(c, 0xC0000000u, UAM_XLATE_LOAD, &x) != UAM_OK, "%s: unmapped", what);
    EQ64(x.scope, 0, what);
    tm_free(m);
}

/* Sealing: kept accepted on x86-64, the scope state allocated. */
static void test_x86_fit(void)
{
    uam_machine *m = x_build(false, UAM_CACHES_KEPT);
    CHECK(uam_machine_cpu(m, 0)->dtlb_scope != NULL, "x86: a kept hart sealed");
    tm_free(m);
}

/* ---- MIPS32 ----------------------------------------------------------------------------- */

/*
 * A little-endian mips32r2 hart (16-entry TLB), RAM at physical 0 (32 MiB), code in kseg0
 * in kernel mode, every exception vector a branch to itself (EBase 0x80000000: refill at
 * +0, the general vector at +0x180). The TLB (set up under ASIDs 1, 2 and 3; then ASID 1):
 *
 *   idx  ASID  pair at      the page read          what it shows
 *    0    2    0x00806000   H (odd, invalid)       an invalid entry of ASID 2 over G entry 11
 *    1    2    0x00600000   C -> F(5)              ASID 2 over G entry 8 (comes first)
 *    2    1    0x00500000   B -> F(2)              ASID 1's B
 *    3    G    0x00700000   D -> F(6)              G before ASID 2's entry 9
 *    4    2    0x0100A000   L2 -> F(11)            a 4 KiB ASID 2 pair inside G entry 12 (16 KiB)
 *    5    3    0x00400000   A -> 0x140000 (16 KiB) a large ASID 3 entry over G entry 6
 *    6    G    0x00400000   A -> F(0)
 *    7    2    0x00500000   B -> F(3)              ASID 2's B
 *    8    G    0x00600000   C -> F(4)
 *    9    2    0x00700000   D -> F(7)              never answers: entry 3 comes first
 *   10    G    0xC0004000   E (odd) -> F(8)        kseg2 through a G entry
 *   11    G    0x00806000   H -> F(9)
 *   12    G    0x01008000   L, L2 (16 KiB) -> 0x180000
 *   13-15                   free (Wired 13: TLBWR writes here)
 *
 * X loads nine pages into t0..t7 and t9 (bases in s0..s7, t8): kseg0, kseg1, A, B, C, D, E,
 * L, L2. Under ASID 1 they read 0xA0 0xA1 F0 F2 F4 F6 F8 0x5180 0x5182; under ASID 2 B, C and
 * L2 read F3, F5, F11. M_L1 loads one word at a0 into v0. Snippets do one guest action
 * (a1 its operand) and spin.
 */
#define MP_X       0x80001000u
#define MP_XEND    (MP_X + 9 * 4)
#define MP_L1      0x80001100u
#define MP_SNIP    0x80001200u      /* + 0x20 * k */
#define MP_FRAME(i) (0x100000u + 0x1000u * (i))
#define MP_LO_G    0x1u
#define MP_VD(pa)  (((uint32_t)(pa) >> 12) << 6 | 0x6u)   /* valid, dirty */
#define MP_PFN(pa) (((uint32_t)(pa) >> 12) << 6)
#define MP_CP0(r, s) ((r) << 3 | (s))
#define MP_INDEX    MP_CP0(0, 0)
#define MP_LO0      MP_CP0(2, 0)
#define MP_LO1      MP_CP0(3, 0)
#define MP_PAGEMASK MP_CP0(5, 0)
#define MP_WIRED    MP_CP0(6, 0)
#define MP_ENTRYHI  MP_CP0(10, 0)
#define MP_STATUS   MP_CP0(12, 0)
#define MP_CAUSE    MP_CP0(13, 0)
#define MP_ERL      0x4u
#define MP_KSU_USER 0x10u
#define MP_SPIN     0x1000FFFFu      /* b . */
#define MP_EHB      0x000000C0u
#define MP_LW(rt, base) (0x23u << 26 | (uint32_t)(base) << 21 | (uint32_t)(rt) << 16)
#define MP_MTC0(rt, rd) (0x40800000u | (uint32_t)(rt) << 16 | (uint32_t)(rd) << 11)

enum { SM_ENTRYHI, SM_WIRED, SM_TLBR, SM_TLBWR, SM_TLBWI, SM_TLBP, SM_N };
#define SM(k) (MP_SNIP + 0x20u * (k))

static const uint32_t mp_va[9] = { 0x80020000u, 0xA0021000u, 0x00400000u, 0x00500000u,
                                   0x00600000u, 0x00700000u, 0xC0005000u, 0x01008000u,
                                   0x0100A000u };
#define MP_H 0x00807000u
#define MP_J 0x00907000u   /* TLBWR's odd page */

static void mp_put(uam_machine *m, uint32_t va, uint32_t w)
{
    const uint8_t b[4] = { (uint8_t)w, (uint8_t)(w >> 8), (uint8_t)(w >> 16), (uint8_t)(w >> 24) };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), va & 0x1FFFFFFFu, b, 4) == UAM_OK, "mips: load 0x%x", va);
}

static void mp_sysw(uam_cpu *c, uint32_t id, uint32_t v)
{
    CHECK(c->isa->sysreg_write(c, id, v) == UAM_OK, "mips: CP0 0x%x", id);
}

static uint32_t mp_sysr(uam_cpu *c, uint32_t id)
{
    uint64_t v = 0;
    CHECK(c->isa->sysreg_read(c, id, &v) == UAM_OK, "mips: read CP0 0x%x", id);
    return (uint32_t)v;
}

static uint32_t mp_reg(uam_cpu *c, unsigned r) { return (uint32_t)uam_cpu_reg_read(c, 4 * r, 32); }
static void mp_setr(uam_cpu *c, unsigned r, uint32_t v) { uam_cpu_reg_write(c, 4 * r, 32, v); }

/* Run from pc for n instructions with Status `status` (kernel mode unless it says user). */
static void mp_run(uam_machine *m, uint32_t pc, uint32_t status, uint64_t n)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    mp_sysw(c, MP_STATUS, status);
    c->pc = pc;
    uam_machine_run(m, n);
}

/* A guest action: snippet k with a1 = a. */
static void mp_act(uam_machine *m, unsigned k, uint32_t a)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    mp_setr(c, 5, a);
    mp_run(m, SM(k), 0, 16);
    uint32_t end = SM(k);
    while (end < SM(k) + 0x20u) {   /* the snippet's spin */
        uint64_t w = 0;
        uam_bus_read(uam_machine_bus(m), end & 0x1FFFFFFFu, 4, UAM_ACC_LE | UAM_ACC_PHYS, &w);
        if (w == MP_SPIN)
            break;
        end += 4;
    }
    EQ64(c->pc, end, "mips: the action ran");
}

/* A TLB entry written by TLBWI, under ASID asid (EntryHi left with it). */
static void mp_tlbwi(uam_machine *m, unsigned idx, uint32_t va, unsigned asid, uint32_t lo0,
                     uint32_t lo1, uint32_t mask)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    mp_sysw(c, MP_INDEX, idx);
    mp_sysw(c, MP_ENTRYHI, va | asid);
    mp_sysw(c, MP_LO0, lo0);
    mp_sysw(c, MP_LO1, lo1);
    mp_sysw(c, MP_PAGEMASK, mask);
    mp_act(m, SM_TLBWI, 0);
}

static uam_machine *mp_build(bool jit, uam_hart_caches caches)
{
    uam_machine *m = tm_new_order(&uam_isa_mips32, false);
    if (!m)
        exit(1);
    CHECK(uam_hart_set_caches(uam_machine_hart(m, 0), caches) == UAM_OK, "mips: caches");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x2000000u) == UAM_OK, "mips: RAM");
    tm_seal_at(m, MP_X);
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "mips: JIT");
    uam_cpu *c = uam_machine_cpu(m, 0);
    for (uint32_t v = 0; v < 0x400; v += 0x80) {
        mp_put(m, 0x80000000u + v, MP_SPIN);
        mp_put(m, 0x80000004u + v, 0);
    }
    for (unsigned i = 0; i < 16; i++)
        mp_put(m, MP_FRAME(i), 0x1000u + i);
    mp_put(m, 0x80020000u, 0xA0);
    mp_put(m, 0x80021000u, 0xA1);
    mp_put(m, 0x80140000u, 0x5140);
    mp_put(m, 0x80180000u, 0x5180);
    mp_put(m, 0x80182000u, 0x5182);
    for (unsigned i = 2; i < 9; i++)   /* kuseg with ERL set: va itself */
        if (mp_va[i] < 0x80000000u)
            mp_put(m, mp_va[i] | 0x80000000u, 0xE0 + i);
    for (unsigned i = 0; i < 9; i++) {
        mp_put(m, MP_X + 4 * i, MP_LW(i < 8 ? 8 + i : 25, i < 8 ? 16 + i : 24));
        mp_setr(c, i < 8 ? 16 + i : 24, mp_va[i]);
    }
    mp_put(m, MP_XEND, MP_SPIN);
    mp_put(m, MP_L1, MP_LW(2, 4));
    mp_put(m, MP_L1 + 4, MP_SPIN);
    static const uint32_t snip[SM_N][3] = {
        [SM_ENTRYHI] = { MP_MTC0(5, 10), MP_EHB, 0 },
        [SM_WIRED]   = { MP_MTC0(5, 6), MP_EHB, 0 },
        [SM_TLBR]    = { MP_MTC0(5, 0), MP_EHB, 0x42000001u },
        [SM_TLBWR]   = { 0x42000006u, MP_EHB, 0 },
        [SM_TLBWI]   = { 0x42000002u, MP_EHB, 0 },
        [SM_TLBP]    = { 0x42000008u, MP_EHB, 0 },
    };
    for (unsigned k = 0; k < SM_N; k++) {
        unsigned at = 0;
        for (unsigned i = 0; i < 3; i++)
            if (snip[k][i])
                mp_put(m, SM(k) + 4 * at++, snip[k][i]);
        mp_put(m, SM(k) + 4 * at, MP_EHB);
        mp_put(m, SM(k) + 4 * at + 4, MP_SPIN);
        mp_put(m, SM(k) + 4 * at + 8, 0);
    }
    mp_sysw(c, MP_STATUS, 0);
    const uint32_t g = MP_LO_G;
    mp_tlbwi(m, 0, MP_H & ~0x1FFFu, 2, MP_PFN(MP_FRAME(10)), MP_PFN(MP_FRAME(10)), 0);
    mp_tlbwi(m, 1, 0x00600000u, 2, MP_VD(MP_FRAME(5)), MP_VD(MP_FRAME(5)), 0);
    mp_tlbwi(m, 2, 0x00500000u, 1, MP_VD(MP_FRAME(2)), MP_VD(MP_FRAME(2)), 0);
    mp_tlbwi(m, 3, 0x00700000u, 1, MP_VD(MP_FRAME(6)) | g, MP_VD(MP_FRAME(6)) | g, 0);
    mp_tlbwi(m, 4, 0x0100A000u, 2, MP_VD(MP_FRAME(11)), MP_VD(MP_FRAME(11)), 0);
    mp_tlbwi(m, 5, 0x00400000u, 3, MP_VD(0x140000u), MP_VD(0x144000u), 0x6000u);
    mp_tlbwi(m, 6, 0x00400000u, 1, MP_VD(MP_FRAME(0)) | g, MP_VD(MP_FRAME(1)) | g, 0);
    mp_tlbwi(m, 7, 0x00500000u, 2, MP_VD(MP_FRAME(3)), MP_VD(MP_FRAME(3)), 0);
    mp_tlbwi(m, 8, 0x00600000u, 1, MP_VD(MP_FRAME(4)) | g, MP_VD(MP_FRAME(4)) | g, 0);
    mp_tlbwi(m, 9, 0x00700000u, 2, MP_VD(MP_FRAME(7)), MP_VD(MP_FRAME(7)), 0);
    mp_tlbwi(m, 10, 0xC0004000u, 1, MP_VD(MP_FRAME(12)) | g, MP_VD(MP_FRAME(8)) | g, 0);
    mp_tlbwi(m, 11, MP_H & ~0x1FFFu, 1, MP_VD(MP_FRAME(9)) | g, MP_VD(MP_FRAME(9)) | g, 0);
    mp_tlbwi(m, 12, 0x01008000u, 1, MP_VD(0x180000u) | g, MP_VD(0x184000u) | g, 0x6000u);
    mp_sysw(c, MP_WIRED, 0);
    mp_sysw(c, MP_ENTRYHI, 1);
    return m;
}

typedef struct mreads { uint32_t p[9]; } mreads;

/* X from its start to its spin. */
static mreads mp_x(uam_machine *m, uint32_t status)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    for (unsigned i = 0; i < 9; i++)
        mp_setr(c, i < 8 ? 8 + i : 25, 0xDEAD);
    mp_run(m, MP_X, status, 12);
    EQ64(c->pc, MP_XEND, "mips: X ran to its end");
    mreads r;
    for (unsigned i = 0; i < 9; i++)
        r.p[i] = mp_reg(c, i < 8 ? 8 + i : 25);
    return r;
}

static bool mreads_are(mreads r, const uint32_t *w)
{
    for (unsigned i = 0; i < 9; i++)
        if (r.p[i] != w[i])
            return false;
    return true;
}
#define CHECK_MREADS(r, what, ...) do {                                                    \
        const uint32_t w_[9] = { __VA_ARGS__ };                                            \
        CHECK(mreads_are((r), w_), "%s: %x %x %x %x %x %x %x %x %x", (what), (r).p[0],     \
              (r).p[1], (r).p[2], (r).p[3], (r).p[4], (r).p[5], (r).p[6], (r).p[7], (r).p[8]); \
    } while (0)
#define MR_ASID1 0xA0, 0xA1, 0x1000, 0x1002, 0x1004, 0x1006, 0x1008, 0x5180, 0x5182
#define MR_ASID2 0xA0, 0xA1, 0x1000, 0x1003, 0x1005, 0x1006, 0x1008, 0x5180, 0x100B

/* One load at va (M_L1): true and *v if it ran, false at an exception (*v: the vector). */
static bool mp_l1(uam_machine *m, uint32_t va, uint32_t *v)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    mp_setr(c, 4, va);
    mp_setr(c, 2, 0xDEAD);
    mp_run(m, MP_L1, 0, 3);
    const bool ok = c->pc == MP_L1 + 4;
    *v = ok ? mp_reg(c, 2) : (uint32_t)c->pc;
    return ok;
}

/* Which of X's nine pages hart c's data TLB holds, as bits 0..8. */
static unsigned mp_held_set(uam_cpu *c)
{
    unsigned b = 0;
    for (unsigned i = 0; i < 9; i++) {
        const uint64_t vpage = mp_va[i] >> UAM_PAGE_SHIFT;
        for (unsigned s = 0; s < UAM_DTLB_SETS; s++)
            if (*uam_cpu_dtlb_ent(c, s, UAM_DTLB_RT, (unsigned)vpage & (UAM_DTLB_SIZE - 1)) == vpage)
                b |= 1u << i;
    }
    return b;
}

/*
 * One guest on a configuration: every MIPS action that changes or might change a
 * translation, the reads checked after each; the state digest at the end. A kept hart
 * keeps by the TLB, which is registers: no guest can tell it from a flushed one.
 */
static uint64_t mp_guest(bool jit, uam_hart_caches caches)
{
    uam_machine *m = mp_build(jit, caches);
    uam_cpu *c = uam_machine_cpu(m, 0);
    uint32_t v;
    for (unsigned k = 0; k < 2; k++) {
        CHECK_MREADS(mp_x(m, 0), "mips: ASID 1", MR_ASID1);
        CHECK(mp_l1(m, MP_H, &v) && v == 0x1009, "mips: H under ASID 1 (G): %x", v);
    }
    /* ASID 2: B, C (G entry 8 shadowed by entry 1) and L2 (inside 16 KiB G entry 12,
     * shadowed by entry 4) change; H's G entry is shadowed by an invalid entry: TLB invalid */
    mp_act(m, SM_ENTRYHI, 2);
    CHECK_MREADS(mp_x(m, 0), "mips: ASID 2", MR_ASID2);
    CHECK(!mp_l1(m, MP_H, &v) && v == 0x80000180u, "mips: H under ASID 2: TLB invalid (pc %x)", v);
    EQ64(mp_sysr(c, MP_CAUSE) >> 2 & 31, 2, "mips: H: TLBL");
    CHECK_MREADS(mp_x(m, 0), "mips: ASID 2 again", MR_ASID2);
    /* EntryHi's VPN2 rewritten, the ASID as it was: nothing */
    mp_act(m, SM_ENTRYHI, 0x12345000u | 2);
    CHECK_MREADS(mp_x(m, 0), "mips: EntryHi VPN2", MR_ASID2);
    /* back to ASID 1 */
    mp_act(m, SM_ENTRYHI, 1);
    CHECK_MREADS(mp_x(m, 0), "mips: ASID 1 back", MR_ASID1);
    CHECK(mp_l1(m, MP_H, &v) && v == 0x1009, "mips: H under ASID 1 again: %x", v);
    /* TLBR of entry 7 brings ASID 2 into EntryHi */
    mp_act(m, SM_TLBR, 7);
    EQ64(mp_sysr(c, MP_ENTRYHI), 0x00500000u | 2, "mips: TLBR's EntryHi");
    CHECK_MREADS(mp_x(m, 0), "mips: TLBR to ASID 2", MR_ASID2);
    mp_act(m, SM_TLBR, 2);   /* entry 2: ASID 1 */
    CHECK_MREADS(mp_x(m, 0), "mips: TLBR to ASID 1", MR_ASID1);
    /* Wired, TLBP: nothing; TLBWR (Random at or above Wired 13) maps J */
    mp_act(m, SM_WIRED, 13);
    mp_sysw(c, MP_ENTRYHI, (MP_J & ~0x1FFFu) | 1);
    mp_act(m, SM_TLBP, 0);
    CHECK(mp_sysr(c, MP_INDEX) & 0x80000000u, "mips: TLBP finds no J");
    CHECK(!mp_l1(m, MP_J, &v) && v == 0x80000000u, "mips: J unmapped: a refill (pc %x)", v);
    mp_sysw(c, MP_LO0, MP_VD(MP_FRAME(13)));
    mp_sysw(c, MP_LO1, MP_VD(MP_FRAME(14)));
    mp_sysw(c, MP_PAGEMASK, 0);
    mp_act(m, SM_TLBWR, 0);
    CHECK(mp_l1(m, MP_J, &v) && v == 0x100E, "mips: J after TLBWR: %x", v);
    CHECK_MREADS(mp_x(m, 0), "mips: after TLBWR", MR_ASID1);
    mp_act(m, SM_TLBP, 0);
    CHECK(mp_sysr(c, MP_INDEX) >= 13 && mp_sysr(c, MP_INDEX) < 16, "mips: TLBP finds J above Wired");
    /* ASID 3: entry 5 (16 KiB) over A's G entry 6: a full change */
    mp_act(m, SM_ENTRYHI, 3);
    CHECK(mp_l1(m, mp_va[2], &v) && v == 0x5140, "mips: A under ASID 3: %x", v);
    CHECK(mp_l1(m, mp_va[5], &v) && v == 0x1006, "mips: D under ASID 3: %x", v);
    CHECK(mp_l1(m, mp_va[0], &v) && v == 0xA0, "mips: kseg0 under ASID 3: %x", v);
    mp_act(m, SM_ENTRYHI, 1);
    CHECK_MREADS(mp_x(m, 0), "mips: ASID 1 after 3", MR_ASID1);
    /* ERL: kuseg unmapped, and mapped again */
    CHECK_MREADS(mp_x(m, MP_ERL), "mips: ERL", 0xA0, 0xA1, 0xE2, 0xE3, 0xE4, 0xE5, 0x1008, 0xE7, 0xE8);
    CHECK_MREADS(mp_x(m, 0), "mips: ERL clear", MR_ASID1);
    mp_act(m, SM_ENTRYHI, 2);
    CHECK_MREADS(mp_x(m, MP_ERL), "mips: ERL under ASID 2", 0xA0, 0xA1, 0xE2, 0xE3, 0xE4, 0xE5, 0x1008, 0xE7, 0xE8);
    CHECK_MREADS(mp_x(m, 0), "mips: ERL clear under ASID 2", MR_ASID2);
    /* a TLBWI over G entry 8 (C) under ASID 2: entry 1 still comes first */
    mp_tlbwi(m, 8, 0x00600000u, 2, MP_VD(MP_FRAME(15)), MP_VD(MP_FRAME(15)), 0);
    CHECK_MREADS(mp_x(m, 0), "mips: entry 8 rewritten", MR_ASID2);
    mp_act(m, SM_ENTRYHI, 1);
    CHECK(!mp_l1(m, mp_va[4], &v) && v == 0x80000000u, "mips: C under ASID 1 now: a refill (pc %x)", v);
    mp_tlbwi(m, 8, 0x00600000u, 1, MP_VD(MP_FRAME(4)) | MP_LO_G, MP_VD(MP_FRAME(4)) | MP_LO_G, 0);
    CHECK_MREADS(mp_x(m, 0), "mips: entry 8 G again", MR_ASID1);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "mips: snapshot");
    const uint64_t dig = s ? uam_snapshot_digest(s) : 0;
    /* a restore to ASID 1's state from under ASID 2 */
    mp_act(m, SM_ENTRYHI, 2);
    CHECK_MREADS(mp_x(m, 0), "mips: ASID 2 before the restore", MR_ASID2);
    CHECK(s && uam_snapshot_restore(m, s) == UAM_OK, "mips: restore");
    CHECK_MREADS(mp_x(m, 0), "mips: restored ASID 1", MR_ASID1);
    uam_snapshot_free(s);
    tm_free(m);
    return dig;
}

/* Four configurations (interpreter or JIT, flushed or kept): equal reads and digests. */
static void test_mips_four(unsigned configs)
{
    uint64_t dig[4];
    for (unsigned k = 0; k < configs; k++)
        dig[k] = mp_guest(k & 1, k & 2 ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED);
    for (unsigned k = 1; k < configs; k++)
        EQ64(dig[k], dig[0], "mips: state digest = the flushed interpreter's");
}

/*
 * What each switch keeps: the JIT's data-TLB entries of X's pages, the switch's full
 * changes and page changes; on the interpreter, the same counts (it has no data TLB).
 */
static void mp_entries(bool jit, bool kept)
{
    uam_machine *m = mp_build(jit, kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED);
    uam_cpu *c = uam_machine_cpu(m, 0);
    char what[64];
    snprintf(what, sizeof(what), "mips %s %s", jit ? "JIT" : "interpreter", kept ? "kept" : "flushed");
    mp_x(m, 0);
    mp_x(m, 0);
    if (jit)
        EQ64(mp_held_set(c), 0x1FF, what);
    uint64_t full = c->xlate_full, pages = c->xlate_page_calls, sw = c->xlate_switches;
    uint32_t gen = c->xlate_gen;

    /* 1 -> 2: kseg0, kseg1 and the G pages no entry of ASID 2 comes before stay (A, D, E);
     * B (ASID 1), C and L2 (shadowed) go, and L with L2 (one 16 KiB unit) */
    mp_act(m, SM_ENTRYHI, 2);
    EQ64(c->xlate_switches, sw + 1, what);
    CHECK(c->xlate_gen != gen, "%s: 1 -> 2: xlate_gen moved", what);
    EQ64(c->xlate_full, full + (kept ? 0 : 1), what);
    EQ64(c->xlate_page_calls, pages + (kept ? 6 : 0), what);   /* H, C and L2's pairs */
    if (jit)
        EQ64(mp_held_set(c), kept ? 0x67u : 0u, what);
    if (jit && kept)
        CHECK(c->dtlb_kept >= 5, "%s: kept entries counted (%llu)", what, (unsigned long long)c->dtlb_kept);
    mp_x(m, 0);
    if (jit)
        EQ64(mp_held_set(c), 0x1FF, what);

    /* EntryHi's VPN2, the same ASID: nothing */
    gen = c->xlate_gen, full = c->xlate_full, sw = c->xlate_switches;
    mp_act(m, SM_ENTRYHI, 0x12345000u | 2);
    EQ64(c->xlate_gen, gen, what);
    EQ64(c->xlate_full, full, what);
    EQ64(c->xlate_switches, sw, what);
    if (jit)
        EQ64(mp_held_set(c), 0x1FF, what);

    /* 2 -> 1: no entry of ASID 1 comes before a G entry over its pages: no page change;
     * the G pages stay (L now too), B, C, L2 go */
    full = c->xlate_full, pages = c->xlate_page_calls;
    mp_act(m, SM_ENTRYHI, 1);
    EQ64(c->xlate_full, full + (kept ? 0 : 1), what);
    EQ64(c->xlate_page_calls, pages, what);
    if (jit)
        EQ64(mp_held_set(c), kept ? 0xE7u : 0u, what);
    mp_x(m, 0);

    /* TLBR to ASID 2: as an EntryHi write, but counted as no switch */
    full = c->xlate_full, pages = c->xlate_page_calls, sw = c->xlate_switches;
    mp_act(m, SM_TLBR, 7);
    EQ64(c->xlate_switches, sw, what);
    EQ64(c->xlate_full, full + (kept ? 0 : 1), what);
    EQ64(c->xlate_page_calls, pages + (kept ? 6 : 0), what);
    if (jit)
        EQ64(mp_held_set(c), kept ? 0x67u : 0u, what);
    mp_act(m, SM_TLBR, 2);
    mp_x(m, 0);

    /* Wired, TLBP: nothing */
    gen = c->xlate_gen, full = c->xlate_full;
    mp_act(m, SM_WIRED, 13);
    mp_act(m, SM_TLBP, 0);
    EQ64(c->xlate_gen, gen, what);
    EQ64(c->xlate_full, full, what);
    if (jit)
        EQ64(mp_held_set(c), 0x1FF, what);

    /* 1 -> 3: entry 5 (16 KiB, ASID 3) comes before G entry 6: a full change */
    full = c->xlate_full;
    mp_act(m, SM_ENTRYHI, 3);
    EQ64(c->xlate_full, full + 1, what);
    if (jit)
        EQ64(mp_held_set(c), 0, what);
    mp_act(m, SM_ENTRYHI, 1);
    mp_x(m, 0);

    /* ERL set and cleared: full changes */
    full = c->xlate_full;
    mp_x(m, MP_ERL);
    EQ64(c->xlate_full, full + 1, what);
    mp_x(m, 0);
    EQ64(c->xlate_full, full + 2, what);
    tm_free(m);
}

/* The scope of each answer: on a kept hart kseg0, kseg1, kuseg with ERL set and the fixed
 * mapping 1, a G entry's 2, an ASID entry's 0; on a flushed hart none. */
static void test_mips_scopes(bool kept)
{
    char what[48];
    snprintf(what, sizeof(what), "mips scopes %s", kept ? "kept" : "flushed");
    uam_machine *m = mp_build(false, kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED);
    uam_cpu *c = uam_machine_cpu(m, 0);
    static const unsigned want[9] = { 1, 1, 2, 0, 2, 2, 2, 2, 2 };
    for (unsigned i = 0; i < 9; i++) {
        uam_xlate x = { 0 };
        CHECK(c->isa->translate(c, mp_va[i], UAM_XLATE_LOAD, &x) == UAM_OK, "%s: translate", what);
        EQ64(x.scope, kept ? want[i] : 0, what);
    }
    uam_xlate x = { 0 };
    CHECK(c->isa->translate(c, MP_X, UAM_XLATE_FETCH, &x) == UAM_OK, "%s: fetch", what);
    EQ64(x.scope, kept ? 1 : 0, what);
    mp_sysw(c, MP_STATUS, MP_ERL);
    x = (uam_xlate){ 0 };
    CHECK(c->isa->translate(c, mp_va[3], UAM_XLATE_LOAD, &x) == UAM_OK, "%s: ERL", what);
    EQ64(x.scope, kept ? 1 : 0, what);
    mp_sysw(c, MP_STATUS, MP_KSU_USER);   /* user mode: kuseg alone */
    for (unsigned i = 2; i < 6; i++) {
        x = (uam_xlate){ 0 };
        CHECK(c->isa->translate(c, mp_va[i], UAM_XLATE_LOAD, &x) == UAM_OK, "%s: user", what);
        EQ64(x.scope, kept ? want[i] : 0, what);
    }
    x = (uam_xlate){ 0 };
    CHECK(c->isa->translate(c, mp_va[0], UAM_XLATE_LOAD, &x) != UAM_OK, "%s: user kseg0", what);
    tm_free(m);

    /* the fixed mapping (no TLB) */
    m = tm_new_order(&uam_isa_mips32, false);
    CHECK(uam_mips_configure(uam_machine_hart(m, 0), &uam_mips_m16_ref) == UAM_OK, "mips: FMT model");
    CHECK(uam_hart_set_caches(uam_machine_hart(m, 0), kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED)
          == UAM_OK, "mips: caches");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x10000u) == UAM_OK, "mips: RAM");
    tm_seal_at(m, 0x80000000u);
    c = uam_machine_cpu(m, 0);
    mp_sysw(c, MP_STATUS, 0);
    static const uint32_t fva[3] = { 0x00001000u, 0x80001000u, 0xC0001000u };
    for (unsigned i = 0; i < 3; i++) {
        x = (uam_xlate){ 0 };
        CHECK(c->isa->translate(c, fva[i], UAM_XLATE_LOAD, &x) == UAM_OK, "%s: FMT", what);
        EQ64(x.scope, kept ? 1 : 0, what);
    }
    tm_free(m);
}

/* An entry of the new ASID over a G entry's odd page, with no larger page in the data TLB
 * (whose unit would drop both halves at once): the odd page's G answer goes. */
static void test_mips_odd(bool jit, bool kept)
{
    char what[48];
    snprintf(what, sizeof(what), "mips odd page %s %s", jit ? "JIT" : "interpreter", kept ? "kept" : "flushed");
    uam_machine *m = mp_build(jit, kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED);
    mp_tlbwi(m, 5, 0x80000000u, 1, 0, 0, 0);   /* the 16 KiB entries out: they never match */
    mp_tlbwi(m, 12, 0x80002000u, 1, 0, 0, 0);
    mp_tlbwi(m, 13, 0x00A00000u, 1, MP_VD(MP_FRAME(12)) | MP_LO_G, MP_VD(MP_FRAME(13)) | MP_LO_G, 0);
    mp_tlbwi(m, 4, 0x00A00000u, 2, MP_PFN(MP_FRAME(12)), MP_VD(MP_FRAME(14)), 0);
    mp_sysw(uam_machine_cpu(m, 0), MP_ENTRYHI, 1);
    uint32_t v;
    for (unsigned k = 0; k < 2; k++)
        CHECK(mp_l1(m, 0x00A01000u, &v) && v == 0x100D, "%s: ASID 1: %x", what, v);
    mp_act(m, SM_ENTRYHI, 2);
    CHECK(mp_l1(m, 0x00A01000u, &v) && v == 0x100E, "%s: ASID 2: %x", what, v);
    mp_act(m, SM_ENTRYHI, 1);
    CHECK(mp_l1(m, 0x00A01000u, &v) && v == 0x100D, "%s: ASID 1 again: %x", what, v);
    tm_free(m);
}

/* Sealing: kept accepted on a TLB model and on a fixed-mapping one. */
static void test_mips_fit(void)
{
    uam_machine *m = mp_build(false, UAM_CACHES_KEPT);
    CHECK(uam_machine_cpu(m, 0)->dtlb_scope != NULL, "mips: a kept hart sealed");
    tm_free(m);
    m = tm_new_order(&uam_isa_mips32, false);
    CHECK(uam_mips_configure(uam_machine_hart(m, 0), &uam_mips_m16_ref) == UAM_OK, "mips: FMT model");
    CHECK(uam_hart_set_caches(uam_machine_hart(m, 0), UAM_CACHES_KEPT) == UAM_OK, "mips: kept");
    CHECK(tm_seal(m) != NULL, "mips: a kept fixed-mapping hart sealed");
    tm_free(m);
}

/* ---- translated code ------------------------------------------------------------------ */

/*
 * Code fetched through translations that change. Each ISA's guest has three blocks over two
 * pages of two scopes (PowerPC segments 5 and 6, x86 regions 1 and 2, MIPS a G entry and,
 * for its second page, an entry of the current ASID): A at the end of the first page sets
 * one register and branches to B at the start of the second, which sets another and
 * branches to END (a link A -> B when the JIT chains); C, at the first page's last bytes,
 * sets two registers and runs on into the second page through B's code (one block over
 * both pages). Each page has two frames of code, version 1 and version 2: A sets 0xA0 + v,
 * B 0xB0 + v, C 0xC0 + v and 0xD0 + v. A switch of each kind, a page change, a full change,
 * a store into a code frame, and a page that becomes code, then A and C run again: every
 * configuration (interpreter or JIT, flushed or kept) runs the code each page maps now.
 */
#define CODE_A(v) (0xA0u + (v))
#define CODE_B(v) (0xB0u + (v))
#define CODE_C(v) (0xC0u + (v))
#define CODE_D(v) (0xD0u + (v))
typedef struct code_seen { uint32_t a, b, c, d, cb; } code_seen;   /* cb: B's from C's run */
#define CHECK_SEEN(s, va, vb, vc, what) \
    CHECK((s).a == CODE_A(va) && (s).b == CODE_B(vb) && (s).c == CODE_C(vc) && (s).d == CODE_D(vc) \
          && (s).cb == CODE_B(vb), "%s: A %x B %x C %x %x B %x", (what), (s).a, (s).b, (s).c, \
          (s).d, (s).cb)

/* Lookups' revalidations and unlinked jumps so far: what a kept block saves. */
static uint64_t code_remaps(uam_machine *m)
{
    const uam_exec *x = uam_machine_exec(m, 0);
    return x->tc.remaps_held + x->tc.remaps_failed;
}
static uint64_t code_unlinks(uam_machine *m)
{
    return uam_machine_exec(m, 0)->stats.jit_unlinks;
}

/* PowerPC: instruction translation on, data translation off (a store reaches the frame);
 * IBAT0 over the first 128 KiB (END, the snippets); A at 0x5FFFF000, C at 0x5FFFFFF8
 * (segment 5), B at 0x60000000 (segment 6); E at 0x70000000 (segment 7), code later. */
#define PC_A      0x5FFFF000u
#define PC_C      0x5FFFFFF8u
#define PC_B      0x60000000u
#define PC_E      0x70000000u
#define PC_FA(v)  (0x140000u + ((v) == 2 ? P_ALT : 0u))
#define PC_FB(v)  (0x141000u + ((v) == 2 ? P_ALT : 0u))
#define PC_FE(v)  (0x142000u + ((v) == 2 ? P_ALT : 0u))
#define PC_STORE  SNIP(SN_TLBIA + 1)
#define MSR_IR    0x0020u
static uint32_t P_LI(unsigned rd, uint32_t v) { return 0x38000000u | rd << 21 | (v & 0xFFFFu); }
static uint32_t P_BA(uint32_t to) { return 0x48000002u | (to & 0x03FFFFFCu); }

/* Version v of A and C (frame of the first page) and of B (the second's). */
static void pc_code(uam_machine *m, unsigned v)
{
    p_put(m, PC_FA(v), P_LI(3, CODE_A(v)));
    p_put(m, PC_FA(v) + 4, P_B(PC_A + 4, PC_B));
    p_put(m, PC_FA(v) + 0xFF8, P_LI(5, CODE_C(v)));
    p_put(m, PC_FA(v) + 0xFFC, P_LI(6, CODE_D(v)));
    p_put(m, PC_FB(v), P_LI(4, CODE_B(v)));
    p_put(m, PC_FB(v) + 4, P_BA(P_END));
}

static uam_machine *pc_build(bool jit, uam_hart_caches caches)
{
    uam_machine *m = p_build(jit, caches, 1);
    uam_cpu *c = uam_machine_cpu(m, 0);
    for (unsigned v = 1; v <= 2; v++) {
        pc_code(m, v);
        p_put(m, PC_FE(v), 0xE0u + v);   /* data at first */
        p_pte(m, v == 1 ? VS(5) : VS2(5), PC_A, PC_FA(v));
        p_pte(m, v == 1 ? VS(6) : VS2(6), PC_B, PC_FB(v));
        p_pte(m, v == 1 ? VS(7) : VS2(7), PC_E, PC_FE(v));
    }
    p_put(m, PC_STORE, 0x92950000u);                /* stw r20, 0(r21) */
    p_put(m, PC_STORE + 4, 0x7C0004ACu);            /* sync */
    p_put(m, PC_STORE + 8, P_B(PC_STORE + 8, P_END));
    p_sysw(c, 528, 0x00000002u);                    /* IBAT0U: EA 0, 128 KiB, Vs */
    p_sysw(c, 529, 0x00000002u);                    /* IBAT0L: PA 0 */
    p_sysw(c, SR_MSR, MSR_ME | MSR_IR);
    return m;
}

/* A, then C, from the start: what each set. */
static code_seen pc_seen(uam_machine *m)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    code_seen s;
    for (unsigned r = 3; r <= 6; r++)
        uam_cpu_reg_write(c, 4 * r, 32, 0);
    p_run(m, 0, PC_A);
    s.a = (uint32_t)uam_cpu_reg_read(c, 4 * 3, 32);
    s.b = (uint32_t)uam_cpu_reg_read(c, 4 * 4, 32);
    p_run(m, 0, PC_C);
    s.c = (uint32_t)uam_cpu_reg_read(c, 4 * 5, 32);
    s.d = (uint32_t)uam_cpu_reg_read(c, 4 * 6, 32);
    s.cb = (uint32_t)uam_cpu_reg_read(c, 4 * 4, 32);
    return s;
}

/* Segment register n written with value vs (mtsrin). */
static void pc_sr(uam_machine *m, unsigned n, uint32_t vs)
{
    p_act(m, 0, SN_MTSRIN, vs, n << 28);
}

/* A guest store of word w at physical pa (data translation off). */
static void pc_store(uam_machine *m, uint32_t pa, uint32_t w)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    uam_cpu_reg_write(c, 4 * 20, 32, w);
    uam_cpu_reg_write(c, 4 * 21, 32, pa);
    p_run(m, 0, PC_STORE);
}

/*
 * One PowerPC guest on a configuration: the code seen after each action (a guest that keeps
 * the rules); the state digest at the end. Then the rule broken (A's PTE edited, no tlbie,
 * another segment's register rewritten): A's register returned in *stale.
 */
static uint64_t pc_guest(bool jit, uam_hart_caches caches, uint32_t *stale)
{
    uam_machine *m = pc_build(jit, caches);
    uam_cpu *c = uam_machine_cpu(m, 0);
    for (unsigned k = 0; k < 2; k++)
        CHECK_SEEN(pc_seen(m), 1, 1, 1, "ppc code: first");
    /* before any switch: a full change, the code run, A's PTE edited, a full change, then
     * the first switch (of another segment) */
    p_act(m, 0, SN_TLBIA, 0, 0);
    CHECK_SEEN(pc_seen(m), 1, 1, 1, "ppc code: tlbia first");
    p_pte(m, VS(5), PC_A, PC_FA(2));
    p_act(m, 0, SN_TLBIA, 0, 0);
    pc_sr(m, 7, VS2(7));
    CHECK_SEEN(pc_seen(m), 2, 1, 2, "ppc code: tlbia, the first switch");
    p_pte(m, VS(5), PC_A, PC_FA(1));
    p_act(m, 0, SN_TLBIA, 0, 0);
    pc_sr(m, 7, VS(7));
    CHECK_SEEN(pc_seen(m), 1, 1, 1, "ppc code: back to the first");
    pc_sr(m, 7, VS2(7));                                    /* another scope */
    CHECK_SEEN(pc_seen(m), 1, 1, 1, "ppc code: segment 7");
    pc_sr(m, 7, VS(7));
    CHECK_SEEN(pc_seen(m), 1, 1, 1, "ppc code: segment 7 back");
    pc_sr(m, 6, VS2(6));                                    /* B's scope (C's second page) */
    CHECK_SEEN(pc_seen(m), 1, 2, 1, "ppc code: segment 6");
    pc_sr(m, 5, VS2(5));                                    /* A's and C's */
    CHECK_SEEN(pc_seen(m), 2, 2, 2, "ppc code: segment 5");
    pc_sr(m, 5, VS2(5));                                    /* the same value */
    CHECK_SEEN(pc_seen(m), 2, 2, 2, "ppc code: segment 5 same");
    pc_sr(m, 6, VS(6));
    CHECK_SEEN(pc_seen(m), 2, 1, 2, "ppc code: segment 6 back");
    p_pte(m, VS2(5), PC_A, PC_FA(1));                       /* a page change: tlbie */
    p_act(m, 0, SN_TLBIE, 0, PC_A);
    CHECK_SEEN(pc_seen(m), 1, 1, 1, "ppc code: tlbie");
    p_pte(m, VS(6), PC_B, PC_FB(2));                        /* a full change: tlbia */
    p_act(m, 0, SN_TLBIA, 0, 0);
    CHECK_SEEN(pc_seen(m), 1, 2, 1, "ppc code: tlbia");
    /* a full change, then a scoped one of another segment, nothing run in between */
    p_pte(m, VS2(5), PC_A, PC_FA(2));
    p_act(m, 0, SN_TLBIA, 0, 0);
    pc_sr(m, 7, VS2(7));
    CHECK_SEEN(pc_seen(m), 2, 2, 2, "ppc code: tlbia, segment 7");
    /* two full changes, the code run between them; then a scoped one of another segment */
    p_act(m, 0, SN_TLBIA, 0, 0);
    CHECK_SEEN(pc_seen(m), 2, 2, 2, "ppc code: tlbia again");
    p_pte(m, VS2(5), PC_A, PC_FA(1));
    p_act(m, 0, SN_TLBIA, 0, 0);
    pc_sr(m, 7, VS(7));
    CHECK_SEEN(pc_seen(m), 1, 2, 1, "ppc code: tlbia twice, segment 7");
    pc_sr(m, 7, VS2(7));
    pc_store(m, PC_FB(2), P_LI(4, 0xB7));                   /* B's code written (A jumps to it) */
    code_seen s = pc_seen(m);
    CHECK(s.a == CODE_A(1) && s.b == 0xB7 && s.cb == 0xB7, "ppc code: a store into B: %x %x %x",
          s.a, s.b, s.cb);
    pc_store(m, PC_FB(2), P_LI(4, CODE_B(2)));
    CHECK_SEEN(pc_seen(m), 1, 2, 1, "ppc code: B written back");
    pc_store(m, PC_FA(1), P_LI(3, 0xA7));                   /* A's code written */
    s = pc_seen(m);
    CHECK(s.a == 0xA7 && s.b == CODE_B(2) && s.c == CODE_C(1), "ppc code: a store into A: %x %x %x",
          s.a, s.b, s.c);
    pc_store(m, PC_FA(1), P_LI(3, CODE_A(1)));
    CHECK_SEEN(pc_seen(m), 1, 2, 1, "ppc code: A written back");
    /* E: a page of data under segment 7 (VS2: frame 2) becomes code, then the segment moves */
    pc_store(m, PC_FE(2), P_LI(7, 0xE2));
    pc_store(m, PC_FE(2) + 4, P_BA(P_END));
    pc_store(m, PC_FE(1), P_LI(7, 0xE1));
    pc_store(m, PC_FE(1) + 4, P_BA(P_END));
    for (unsigned k = 0; k < 2; k++) {
        p_run(m, 0, PC_E);
        EQ64(uam_cpu_reg_read(c, 4 * 7, 32), 0xE2, "ppc code: E became code");
    }
    pc_sr(m, 7, VS(7));
    p_run(m, 0, PC_E);
    EQ64(uam_cpu_reg_read(c, 4 * 7, 32), 0xE1, "ppc code: E's segment moved");
    CHECK_SEEN(pc_seen(m), 1, 2, 1, "ppc code: last");
    uam_snapshot *sn = NULL;
    CHECK(uam_snapshot_take(m, &sn) == UAM_OK, "ppc code: snapshot");
    const uint64_t dig = sn ? uam_snapshot_digest(sn) : 0;
    uam_snapshot_free(sn);
    /* the rule broken: A's PTE edited, no tlbie; segment 7 rewritten */
    p_pte(m, VS2(5), PC_A, PC_FA(2));
    p_pte(m, VS(5), PC_A, PC_FA(2));
    pc_sr(m, 7, VS2(7));
    *stale = pc_seen(m).a;
    tm_free(m);
    return dig;
}

/* Four configurations: equal code seen and state digests; with the rule broken, a kept hart
 * may run the old code (decision 1), a flushed one runs the new. */
static void test_ppc_code(void)
{
    uint32_t stale[4];
    uint64_t dig[4];
    for (unsigned k = 0; k < 4; k++)
        dig[k] = pc_guest(k & 1, k & 2 ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED, &stale[k]);
    for (unsigned k = 1; k < 4; k++)
        EQ64(dig[k], dig[0], "ppc code: state digest = the flushed interpreter's");
    for (unsigned k = 0; k < 4; k++)
        EQ64(stale[k], k & 2 ? CODE_A(1) : CODE_A(2),
             k & 2 ? "ppc code: kept: the unflushed PTE edit unseen (decision 1)"
                   : "ppc code: flushed: the edit seen at any segment write");
}

/* x86-64 (x_build's guest under roots A, B, C, CR4.PGE set): A at 0x7FFFF000 and C at
 * 0x7FFFFFF4 in region 1 (a global page whose page table differs under root B: frame 2
 * there), B at 0x80000000 in region 2 (a global page, one table under every root); E at
 * 0x80001000, a page not global. Frames in the first 2 MiB, where a store reaches them. */
#define XK_A      0x7FFFF000u
#define XK_C      0x7FFFFFF4u
#define XK_B      0x80000000u
#define XK_E      0x80001000u
#define XK_FA(v)  (0x180000u + 0x1000u * ((v) - 1))
#define XK_FB(v)  (0x182000u + 0x1000u * ((v) - 1))
#define XK_FE(v)  (0x184000u + 0x1000u * ((v) - 1))
#define XK_PTA    0x23000u   /* region 1's last page table under A and C, and under B */
#define XK_PTB    0x24000u
#define XK_STORE  XSNIP(XS_N)
#define XK_PTE(pt, va) ((pt) + 8u * (((va) >> 12) & 511u))

/* mov r32, imm32 (r < 8) or of r8d..r15d (r >= 8) at `at`: its length */
static unsigned xk_mov(uam_machine *m, uint64_t at, unsigned r, uint32_t v)
{
    if (r < 8) {
        XPUT(m, at, (uint8_t)(0xB8 + r), (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
             (uint8_t)(v >> 24));
        return 5;
    }
    XPUT(m, at, 0x41, (uint8_t)(0xB8 + r - 8), (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16),
         (uint8_t)(v >> 24));
    return 6;
}

/* jmp rel32 placed at frame address `at`, the instruction being at va */
static void xk_jmp(uam_machine *m, uint32_t at, uint64_t va, uint64_t to)
{
    const uint32_t d = (uint32_t)(to - (va + 5));
    XPUT(m, at, 0xE9, (uint8_t)d, (uint8_t)(d >> 8), (uint8_t)(d >> 16), (uint8_t)(d >> 24));
}

static void xk_code(uam_machine *m, unsigned v)
{
    xk_mov(m, XK_FA(v), X86_RSI, CODE_A(v));
    xk_jmp(m, XK_FA(v) + 5, XK_A + 5, XK_B);
    xk_mov(m, XK_FA(v) + 0xFF4, X86_R12, CODE_C(v));
    xk_mov(m, XK_FA(v) + 0xFFA, X86_R13, CODE_D(v));
    xk_mov(m, XK_FB(v), X86_RDI, CODE_B(v));
    xk_jmp(m, XK_FB(v) + 5, XK_B + 5, XC_END);
}

static uam_machine *xk_build(bool jit, uam_hart_caches caches)
{
    uam_machine *m = x_build(jit, caches);
    for (unsigned v = 1; v <= 2; v++) {
        xk_code(m, v);
        xw(m, XK_FE(v), 4, 0xE0u + v);   /* data at first */
    }
    xw(m, XT_PDA1 + 8 * 511, 8, XK_PTA | 7);
    xw(m, XT_PDB1 + 8 * 511, 8, XK_PTB | 7);
    xw(m, XK_PTE(XK_PTA, XK_A), 8, XK_FA(1) | XG | 3);
    xw(m, XK_PTE(XK_PTB, XK_A), 8, XK_FA(2) | XG | 3);
    xw(m, XK_PTE(XT_PTS, XK_B), 8, XK_FB(1) | XG | 3);
    xw(m, XK_PTE(XT_PTS, XK_E), 8, XK_FE(1) | 3);
    XPUT(m, XK_STORE, 0x89, 0x18, 0x90, 0x90);   /* mov [rax], ebx */
    xjmp(m, XK_STORE + 4, XC_END);
    return m;
}

static code_seen xk_seen(uam_machine *m)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    static const unsigned r[4] = { X86_RSI, X86_RDI, X86_R12, X86_R13 };
    for (unsigned i = 0; i < 4; i++)
        x86_set_gpr(c, r[i], 0);
    code_seen s;
    x_run(m, XK_A);
    EQ64(c->pc, XC_END, "x86 code: A ran to the end");
    s.a = (uint32_t)x86_gpr(c, X86_RSI);
    s.b = (uint32_t)x86_gpr(c, X86_RDI);
    x_run(m, XK_C);
    EQ64(c->pc, XC_END, "x86 code: C ran to the end");
    s.c = (uint32_t)x86_gpr(c, X86_R12);
    s.d = (uint32_t)x86_gpr(c, X86_R13);
    s.cb = (uint32_t)x86_gpr(c, X86_RDI);
    return s;
}

/* A guest store of the 32-bit w at physical (= virtual, region 0) pa. */
static void xk_store(uam_machine *m, uint32_t pa, uint32_t w)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    x86_set_gpr(c, X86_RAX, pa);
    x86_set_gpr(c, X86_RBX, w);
    x_run(m, XK_STORE);
    EQ64(c->pc, XC_END, "x86 code: the store ran");
}

/* CR4.PGE cleared and set again: two full changes */
static void xk_pge(uam_machine *m)
{
    x_act(m, XS_CR4, CR4_PAE);
    x_act(m, XS_CR4, CR4_PAE | CR4_PGE);
}

/* One x86 guest on a configuration, as pc_guest; the rule broken: B's global PTE edited, no
 * INVLPG, a switch to another root. */
static uint64_t xk_guest(bool jit, uam_hart_caches caches, uint32_t *stale)
{
    uam_machine *m = xk_build(jit, caches);
    uam_cpu *c = uam_machine_cpu(m, 0);
    for (unsigned k = 0; k < 2; k++)
        CHECK_SEEN(xk_seen(m), 1, 1, 1, "x86 code: first");
    /* before any switch: full changes, the code run, A's PTE edited, full changes, then the
     * first switch (one that keeps region 1) */
    xk_pge(m);
    CHECK_SEEN(xk_seen(m), 1, 1, 1, "x86 code: PGE first");
    xw(m, XK_PTE(XK_PTA, XK_A), 8, XK_FA(2) | XG | 3);
    xk_pge(m);
    x_act(m, XS_CR3, XT_PML4C);
    CHECK_SEEN(xk_seen(m), 2, 1, 2, "x86 code: PGE, the first switch");
    xw(m, XK_PTE(XK_PTA, XK_A), 8, XK_FA(1) | XG | 3);
    xk_pge(m);
    x_act(m, XS_CR3, XT_PML4A);
    CHECK_SEEN(xk_seen(m), 1, 1, 1, "x86 code: back to the first");
    x_act(m, XS_CR3, XT_PML4C);                          /* region 1 and 2's paths as A's */
    CHECK_SEEN(xk_seen(m), 1, 1, 1, "x86 code: root C");
    x_act(m, XS_CR3, XT_PML4B);                          /* region 1's differs */
    CHECK_SEEN(xk_seen(m), 2, 1, 2, "x86 code: root B");
    x_act(m, XS_CR3, XT_PML4B);                          /* the same root */
    CHECK_SEEN(xk_seen(m), 2, 1, 2, "x86 code: root B again");
    x_act(m, XS_CR3, XT_PML4A);
    CHECK_SEEN(xk_seen(m), 1, 1, 1, "x86 code: root A");
    xw(m, XK_PTE(XT_PTS, XK_B), 8, XK_FB(2) | XG | 3);   /* a page change: INVLPG */
    x_act(m, XS_INVLPG, XK_B);
    CHECK_SEEN(xk_seen(m), 1, 2, 1, "x86 code: INVLPG");
    xw(m, XK_PTE(XT_PTS, XK_B), 8, XK_FB(1) | XG | 3);   /* full changes: PGE cleared, set */
    xk_pge(m);
    CHECK_SEEN(xk_seen(m), 1, 1, 1, "x86 code: PGE");
    /* full changes, then a switch that keeps region 1, nothing run in between */
    xw(m, XK_PTE(XK_PTA, XK_A), 8, XK_FA(2) | XG | 3);
    xk_pge(m);
    x_act(m, XS_CR3, XT_PML4C);
    CHECK_SEEN(xk_seen(m), 2, 1, 2, "x86 code: PGE, root C");
    /* full changes, the code run, full changes again, then that switch */
    xk_pge(m);
    CHECK_SEEN(xk_seen(m), 2, 1, 2, "x86 code: PGE again");
    xw(m, XK_PTE(XK_PTA, XK_A), 8, XK_FA(1) | XG | 3);
    xk_pge(m);
    x_act(m, XS_CR3, XT_PML4A);
    CHECK_SEEN(xk_seen(m), 1, 1, 1, "x86 code: PGE twice, root A");
    xk_store(m, XK_FB(1) + 1, 0xB7);                     /* B's immediate (A jumps to B) */
    code_seen s = xk_seen(m);
    CHECK(s.a == CODE_A(1) && s.b == 0xB7 && s.cb == 0xB7, "x86 code: a store into B: %x %x %x",
          s.a, s.b, s.cb);
    xk_store(m, XK_FB(1) + 1, CODE_B(1));
    CHECK_SEEN(xk_seen(m), 1, 1, 1, "x86 code: B written back");
    xk_store(m, XK_FA(1) + 1, 0xA7);                     /* A's immediate written */
    s = xk_seen(m);
    CHECK(s.a == 0xA7 && s.b == CODE_B(1) && s.c == CODE_C(1), "x86 code: a store into A: %x %x %x",
          s.a, s.b, s.c);
    xk_store(m, XK_FA(1) + 1, CODE_A(1));
    CHECK_SEEN(xk_seen(m), 1, 1, 1, "x86 code: A written back");
    /* E: a page of data (not global) becomes code, then its PTE moves and CR3 is loaded */
    for (unsigned v = 1; v <= 2; v++) {   /* mov ebx, 0xE0 + v; jmp END; two nops */
        uint8_t b[12] = { 0xBB, (uint8_t)(0xE0 + v), 0, 0, 0, 0xE9, 0, 0, 0, 0, 0x90, 0x90 };
        const uint32_t d = (uint32_t)(XC_END - (XK_E + 10));
        memcpy(b + 6, &d, 4);
        for (unsigned i = 0; i < 12; i += 4) {
            uint32_t w;
            memcpy(&w, b + i, 4);
            xk_store(m, XK_FE(v) + i, w);
        }
    }
    for (unsigned k = 0; k < 2; k++) {
        x_run(m, XK_E);
        EQ64(x86_gpr(c, X86_RBX) & 0xFFFFFFFFu, 0xE1, "x86 code: E became code");
    }
    xw(m, XK_PTE(XT_PTS, XK_E), 8, XK_FE(2) | 3);
    x_act(m, XS_CR3, XT_PML4A);
    x_run(m, XK_E);
    EQ64(x86_gpr(c, X86_RBX) & 0xFFFFFFFFu, 0xE2, "x86 code: E's PTE moved");
    CHECK_SEEN(xk_seen(m), 1, 1, 1, "x86 code: last");
    uam_snapshot *sn = NULL;
    CHECK(uam_snapshot_take(m, &sn) == UAM_OK, "x86 code: snapshot");
    const uint64_t dig = sn ? uam_snapshot_digest(sn) : 0;
    uam_snapshot_free(sn);
    /* the rule broken: B's global PTE edited, no INVLPG; a switch to C */
    xw(m, XK_PTE(XT_PTS, XK_B), 8, XK_FB(2) | XG | 3);
    x_act(m, XS_CR3, XT_PML4C);
    *stale = xk_seen(m).b;
    tm_free(m);
    return dig;
}

static void test_x86_code(void)
{
    uint32_t stale[4];
    uint64_t dig[4];
    for (unsigned k = 0; k < 4; k++)
        dig[k] = xk_guest(k & 1, k & 2 ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED, &stale[k]);
    for (unsigned k = 1; k < 4; k++)
        EQ64(dig[k], dig[0], "x86 code: state digest = the flushed interpreter's");
    for (unsigned k = 0; k < 4; k++)
        EQ64(stale[k], k & 2 ? CODE_B(1) : CODE_B(2),
             k & 2 ? "x86 code: kept: the global PTE edit without INVLPG unseen (decision 1)"
                   : "x86 code: flushed: the edit seen at any CR3 load");
}

/* MIPS (mp_build's hart, its TLB rewritten): A at 0x00C01F00 and C at 0x00C01FF8 in the odd
 * page of a G entry (scope 2), B at 0x00C02000 in the even page of an entry of the current
 * ASID: under ASID 1 frames FA1 and FB1, under ASID 2 B's is FB2, under ASID 3 an entry
 * before the G one maps A's page to FA2 (a page change at the switch). E at 0x00C05000, a
 * G page of data at first. B ends in a spin at 0x00C02004. */
#define MK_A      0x00C01F00u
#define MK_C      0x00C01FF8u
#define MK_B      0x00C02000u
#define MK_SPIN   (MK_B + 4)
#define MK_E      0x00C05000u
#define MK_FA(v)  (0x300000u + 0x1000u * ((v) - 1))
#define MK_FB(v)  (0x302000u + 0x1000u * ((v) - 1))
#define MK_FE(v)  (0x304000u + 0x1000u * ((v) - 1))
#define MK_FX     0x306000u
#define MK_STORE  SM(SM_N)
#define MK_K0(pa) (0x80000000u | (pa))
static uint32_t MP_LI(unsigned rt, uint32_t v) { return 0x24000000u | rt << 16 | (v & 0xFFFFu); }
static uint32_t MP_JUMP(uint32_t to) { return 0x08000000u | (to >> 2 & 0x03FFFFFFu); }

static void mk_code(uam_machine *m, unsigned v)
{
    const uint32_t a = MK_K0(MK_FA(v)) + (MK_A & 0xFFFu), cc = MK_K0(MK_FA(v)) + (MK_C & 0xFFFu);
    mp_put(m, a, MP_LI(2, CODE_A(v)));
    mp_put(m, a + 4, MP_JUMP(MK_B));
    mp_put(m, a + 8, 0);
    mp_put(m, cc, MP_LI(6, CODE_C(v)));
    mp_put(m, cc + 4, MP_LI(7, CODE_D(v)));
    mp_put(m, MK_K0(MK_FB(v)), MP_LI(3, CODE_B(v)));
    mp_put(m, MK_K0(MK_FB(v)) + 4, MP_SPIN);
    mp_put(m, MK_K0(MK_FB(v)) + 8, 0);
}

static uam_machine *mk_build(bool jit, uam_hart_caches caches)
{
    uam_machine *m = mp_build(jit, caches);
    const uint32_t g = MP_LO_G;
    for (unsigned v = 1; v <= 2; v++) {
        mk_code(m, v);
        mp_put(m, MK_K0(MK_FE(v)), 0xE0u + v);   /* data at first */
    }
    mp_put(m, MK_STORE, 0xAC850000u);            /* sw a1, 0(a0) */
    mp_put(m, MK_STORE + 4, MP_EHB);
    mp_put(m, MK_STORE + 8, MP_SPIN);
    mp_put(m, MK_STORE + 12, 0);
    for (unsigned i = 0; i < 13; i++)            /* mp_build's entries out: never matched */
        mp_tlbwi(m, i, 0x7F000000u + 0x2000u * i, 0xFF, 0, 0, 0);
    mp_tlbwi(m, 0, 0x00C00000u, 3, MP_VD(MK_FX), MP_VD(MK_FA(2)), 0);
    mp_tlbwi(m, 1, 0x00C02000u, 1, MP_VD(MK_FB(1)), MP_VD(MK_FX), 0);
    mp_tlbwi(m, 2, 0x00C00000u, 1, MP_VD(MK_FX) | g, MP_VD(MK_FA(1)) | g, 0);
    mp_tlbwi(m, 3, 0x00C02000u, 2, MP_VD(MK_FB(2)), MP_VD(MK_FX), 0);
    mp_tlbwi(m, 4, 0x00C02000u, 3, MP_VD(MK_FB(1)), MP_VD(MK_FX), 0);
    mp_tlbwi(m, 5, 0x00C04000u, 1, MP_VD(MK_FX) | g, MP_VD(MK_FE(1)) | g, 0);
    mp_sysw(uam_machine_cpu(m, 0), MP_ENTRYHI, 1);
    return m;
}

static code_seen mk_seen(uam_machine *m)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    static const unsigned r[4] = { 2, 3, 6, 7 };
    for (unsigned i = 0; i < 4; i++)
        mp_setr(c, r[i], 0);
    code_seen s;
    mp_run(m, MK_A, 0, 8);
    EQ64(c->pc, MK_SPIN, "mips code: A ran to B's spin");
    s.a = mp_reg(c, 2);
    s.b = mp_reg(c, 3);
    mp_run(m, MK_C, 0, 8);
    EQ64(c->pc, MK_SPIN, "mips code: C ran to B's spin");
    s.c = mp_reg(c, 6);
    s.d = mp_reg(c, 7);
    s.cb = mp_reg(c, 3);
    return s;
}

/* A guest store of w at kseg0 address a. */
static void mk_store(uam_machine *m, uint32_t a, uint32_t w)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    mp_setr(c, 4, a);
    mp_setr(c, 5, w);
    mp_run(m, MK_STORE, 0, 6);
    EQ64(c->pc, MK_STORE + 8, "mips code: the store ran");
}

/* One MIPS guest on a configuration, as pc_guest (a MIPS TLB is registers: no rule to
 * break). */
static uint64_t mk_guest(bool jit, uam_hart_caches caches)
{
    uam_machine *m = mk_build(jit, caches);
    uam_cpu *c = uam_machine_cpu(m, 0);
    for (unsigned k = 0; k < 2; k++)
        CHECK_SEEN(mk_seen(m), 1, 1, 1, "mips code: ASID 1");
    mp_act(m, SM_ENTRYHI, 2);                                  /* B's page moves */
    CHECK_SEEN(mk_seen(m), 1, 2, 1, "mips code: ASID 2");
    mp_act(m, SM_ENTRYHI, 1);
    CHECK_SEEN(mk_seen(m), 1, 1, 1, "mips code: ASID 1 again");
    mp_act(m, SM_ENTRYHI, 3);                                  /* A's page shadowed */
    CHECK_SEEN(mk_seen(m), 2, 1, 2, "mips code: ASID 3");
    mp_act(m, SM_ENTRYHI, 1);
    CHECK_SEEN(mk_seen(m), 1, 1, 1, "mips code: ASID 1 after 3");
    mp_tlbwi(m, 2, 0x00C00000u, 1, MP_VD(MK_FX) | MP_LO_G, MP_VD(MK_FA(2)) | MP_LO_G, 0);
    CHECK_SEEN(mk_seen(m), 2, 1, 2, "mips code: the G entry rewritten");
    mp_act(m, SM_ENTRYHI, 2);
    CHECK_SEEN(mk_seen(m), 2, 2, 2, "mips code: ASID 2, G rewritten");
    mp_tlbwi(m, 2, 0x00C00000u, 1, MP_VD(MK_FX) | MP_LO_G, MP_VD(MK_FA(1)) | MP_LO_G, 0);
    mp_act(m, SM_ENTRYHI, 1);
    CHECK_SEEN(mk_seen(m), 1, 1, 1, "mips code: G back");
    mp_run(m, MK_STORE + 8, MP_ERL, 2);                       /* ERL set and cleared: full */
    CHECK_SEEN(mk_seen(m), 1, 1, 1, "mips code: ERL");
    mp_act(m, SM_ENTRYHI, 2);
    mk_store(m, MK_K0(MK_FB(2)), MP_LI(3, 0xB7));                     /* B's code written */
    code_seen s = mk_seen(m);
    CHECK(s.a == CODE_A(1) && s.b == 0xB7 && s.cb == 0xB7, "mips code: a store into B: %x %x %x",
          s.a, s.b, s.cb);
    mk_store(m, MK_K0(MK_FB(2)), MP_LI(3, CODE_B(2)));
    CHECK_SEEN(mk_seen(m), 1, 2, 1, "mips code: B written back");
    mk_store(m, MK_K0(MK_FA(1)) + (MK_A & 0xFFFu), MP_LI(2, 0xA7));   /* A's code written */
    s = mk_seen(m);
    CHECK(s.a == 0xA7 && s.b == CODE_B(2) && s.c == CODE_C(1), "mips code: a store into A: %x %x %x",
          s.a, s.b, s.c);
    mk_store(m, MK_K0(MK_FA(1)) + (MK_A & 0xFFFu), MP_LI(2, CODE_A(1)));
    mp_act(m, SM_ENTRYHI, 1);
    CHECK_SEEN(mk_seen(m), 1, 1, 1, "mips code: A written back");
    /* E: a G page of data becomes code; then its entry moves */
    for (unsigned v = 1; v <= 2; v++) {
        const uint32_t e = MK_K0(MK_FE(v)) + (MK_E & 0xFFFu);
        mk_store(m, e, MP_LI(8, 0xE0u + v));
        mk_store(m, e + 4, MP_SPIN);
        mk_store(m, e + 8, 0);
    }
    for (unsigned k = 0; k < 2; k++) {
        mp_run(m, MK_E, 0, 4);
        EQ64(mp_reg(c, 8), 0xE1, "mips code: E became code");
    }
    mp_tlbwi(m, 5, 0x00C04000u, 1, MP_VD(MK_FX) | MP_LO_G, MP_VD(MK_FE(2)) | MP_LO_G, 0);
    mp_act(m, SM_ENTRYHI, 2);
    mp_run(m, MK_E, 0, 4);
    EQ64(mp_reg(c, 8), 0xE2, "mips code: E's entry moved");
    mp_act(m, SM_ENTRYHI, 1);
    CHECK_SEEN(mk_seen(m), 1, 1, 1, "mips code: last");
    uam_snapshot *sn = NULL;
    CHECK(uam_snapshot_take(m, &sn) == UAM_OK, "mips code: snapshot");
    const uint64_t dig = sn ? uam_snapshot_digest(sn) : 0;
    uam_snapshot_free(sn);
    tm_free(m);
    return dig;
}

static void test_mips_code(void)
{
    uint64_t dig[4];
    for (unsigned k = 0; k < 4; k++)
        dig[k] = mk_guest(k & 1, k & 2 ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED);
    for (unsigned k = 1; k < 4; k++)
        EQ64(dig[k], dig[0], "mips code: state digest = the flushed interpreter's");
}

/* What a kept block saves (JIT and interpreter, kept and flushed): after a switch of a scope
 * no code is in, running the code revalidates nothing on a kept hart, every block on a
 * flushed one; after a switch of A's scope, A and C are revalidated on either. On the JIT,
 * the switch of another scope (the switch's own snippet run twice before, so that every
 * block is found through its scopes) unlinks nothing on a kept hart, every link on a flushed
 * one; a switch of B's scope unlinks A's jump to B on either. PowerPC: segments 7, 6 and 5;
 * x86: roots C and A (region 512's path differs), then B (region 1's). */
static void test_code_kept(void)
{
    for (unsigned k = 0; k < 4; k++) {
        const bool jit = k & 1, kept = k & 2;
        const uam_hart_caches caches = kept ? UAM_CACHES_KEPT : UAM_CACHES_FLUSHED;
        char what[64];
        snprintf(what, sizeof(what), "code kept, %s %s", jit ? "JIT" : "interpreter",
                 kept ? "kept" : "flushed");
        uam_machine *m = pc_build(jit, caches);
        pc_seen(m);
        for (unsigned i = 0; i < 2; i++) {
            pc_sr(m, 7, VS2(7));
            pc_seen(m);
            pc_sr(m, 7, VS(7));
            pc_seen(m);
        }
        uint64_t u = code_unlinks(m);
        pc_sr(m, 7, VS2(7));
        uint64_t r = code_remaps(m);
        CHECK_SEEN(pc_seen(m), 1, 1, 1, what);
        CHECK(kept ? code_remaps(m) == r : code_remaps(m) > r, "%s: ppc, another segment: %llu",
              what, (unsigned long long)(code_remaps(m) - r));
        if (jit)
            CHECK(kept ? code_unlinks(m) == u : code_unlinks(m) > u,
                  "%s: ppc, another segment unlinked %llu", what,
                  (unsigned long long)(code_unlinks(m) - u));
        u = code_unlinks(m);
        pc_sr(m, 6, VS2(6));
        CHECK_SEEN(pc_seen(m), 1, 2, 1, what);
        if (jit)
            CHECK(code_unlinks(m) > u, "%s: ppc, B's segment", what);
        pc_sr(m, 5, VS2(5));
        r = code_remaps(m);
        CHECK_SEEN(pc_seen(m), 2, 2, 2, what);
        CHECK(code_remaps(m) > r, "%s: ppc, A's segment", what);
        tm_free(m);

        m = xk_build(jit, caches);
        xk_seen(m);
        for (unsigned i = 0; i < 2; i++) {
            x_act(m, XS_CR3, XT_PML4C);
            xk_seen(m);
            x_act(m, XS_CR3, XT_PML4A);
            xk_seen(m);
        }
        u = code_unlinks(m);
        x_act(m, XS_CR3, XT_PML4C);
        r = code_remaps(m);
        CHECK_SEEN(xk_seen(m), 1, 1, 1, what);
        CHECK(kept ? code_remaps(m) == r : code_remaps(m) > r, "%s: x86, root C: %llu", what,
              (unsigned long long)(code_remaps(m) - r));
        if (jit)
            CHECK(kept ? code_unlinks(m) == u : code_unlinks(m) > u,
                  "%s: x86, root C unlinked %llu", what, (unsigned long long)(code_unlinks(m) - u));
        x_act(m, XS_CR3, XT_PML4B);
        r = code_remaps(m);
        CHECK_SEEN(xk_seen(m), 2, 1, 2, what);
        CHECK(code_remaps(m) > r, "%s: x86, root B", what);
        tm_free(m);
    }
}

int main(void)
{
    test_param();
    test_kept_entries();
    test_flushed();
    test_four();
    test_lists_many();
    test_lists_refill();
    test_lists_flush();
    test_lists_loose();
    test_lists_handoff();
    test_ppc_scopes();
    test_ppc_fit();
    test_ppc_kept_entries();
    test_ppc_four();
    test_ppc_tlbie_harts();
    test_x86_fit();
    for (unsigned k = 0; k < 2; k++) {
        const bool kept = k == 1;
        test_x86_scopes(kept);
        x_entries(false, kept);
        x_entries(true, kept);
        test_x86_paging32(kept);
        test_x86_pae(kept);
        test_x86_regions(kept);
        test_x86_stale_gen(kept);
        test_x86_task(kept);
        test_x86_pcide(kept);
        test_x86_path_bits(kept);
        test_x86_lin(kept);
    }
    test_x86_four(true);
    test_mips_fit();
    for (unsigned k = 0; k < 2; k++) {
        test_mips_scopes(k == 1);
        mp_entries(false, k == 1);
        mp_entries(true, k == 1);
        test_mips_odd(false, k == 1);
        test_mips_odd(true, k == 1);
    }
    test_mips_four(4);
    test_ppc_code();
    test_x86_code();
    test_mips_code();
    test_code_kept();
    printf("test_keep: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
