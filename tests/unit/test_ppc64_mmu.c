/*
 * test_ppc64_mmu.c - The 64-bit PowerPC's segment lookaside buffer and hashed page table
 * (isa/ppc32/ppc64_mmu.c), on the interpreter and the JIT with hand-assembled programs.
 *
 * Page tables are built here from the books' definitions (PowerPC Operating Environment
 * Architecture, Book III, Version 2.01, 4.4 and 4.5), on the 80-bit virtual address and
 * sharing nothing with the module: every slot of the primary and the secondary group,
 * several table sizes and places, entries that differ in one field; the protection of each
 * PP and key in both states for loads, stores and fetches; no-execute segments and pages,
 * guarded pages; the referenced and changed bits; large pages; the segment and storage
 * interrupts' SRR0, SRR1, DAR and DSISR, also of string instructions and dcbz; the SLB
 * instructions; what each invalidation does to translations and to translated code, on this
 * hart and on another; 32-bit mode; snapshots taken with translation on.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/isa/ppc.h"
#include "uam/snapshot.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond) && n_failed++ < 40) {                                  \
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

__extension__ typedef unsigned __int128 u128;

#define SR_MSR 0x1000u
#define MSR_SF (UINT64_C(1) << 63)
#define MSR_HV (UINT64_C(1) << 60)
#define MSR_EE 0x8000u
#define MSR_PR 0x4000u
#define MSR_ME 0x1000u
#define MSR_IR 0x20u
#define MSR_DR 0x10u
#define ON (MSR_SF | MSR_ME | MSR_IR | MSR_DR)
#define USER (ON | MSR_PR | MSR_EE)
enum { DSISR = 18, DAR = 19, SDR1 = 25, SRR0 = 26, SRR1 = 27 };
#define SPIN 0x48000000u

/* The storage interrupts' status bits (SRR1 and DSISR alike). */
#define NOPTE  0x40000000u
#define NOEXEC 0x10000000u
#define PROT   0x08000000u
#define STORE  0x02000000u

#define RAM_SIZE UINT64_C(0x4000000)    /* 64 MiB */
#define HTAB     UINT64_C(0x400000)     /* where the page table is, unless a test moves it */

static uam_cpu *cpu_of(uam_machine *m, unsigned n) { return uam_machine_cpu(m, n); }
#define C0(m) cpu_of(m, 0)
static uint64_t gpr(uam_machine *m, unsigned r) { return uam_ppc_gpr(uam_machine_hart(m, 0), r); }
static void set(uam_machine *m, unsigned r, uint64_t v) { uam_ppc_set_gpr(uam_machine_hart(m, 0), r, v); }
static void sysw(uam_cpu *c, uint32_t id, uint64_t v) { c->isa->sysreg_write(c, id, v); }
static uint64_t sysr(uam_cpu *c, uint32_t id)
{
    uint64_t v = 0;
    c->isa->sysreg_read(c, id, &v);
    return v;
}
static void put(uam_machine *m, uint64_t pa, unsigned n, uint64_t v)
{
    uint8_t b[8];
    for (unsigned k = 0; k < n; k++)
        b[k] = (uint8_t)(v >> (8 * (n - 1 - k)));
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, b, n) == UAM_OK, "load");
}
static uint64_t get(uam_machine *m, uint64_t pa)
{
    uint64_t v = 0;
    CHECK(uam_bus_read(uam_machine_bus(m), pa, 8, UAM_ACC_BE | UAM_ACC_PHYS | UAM_ACC_DEBUG, &v) == UAM_OK, "peek");
    return v;
}

/* Instructions. */
static uint32_t X(unsigned xo, unsigned d, unsigned a, unsigned b) { return 31u << 26 | d << 21 | a << 16 | b << 11 | xo << 1; }
#define SLBMTE(s, b)  X(402, s, 0, b)
#define SLBMFEV(t, b) X(851, t, 0, b)
#define SLBMFEE(t, b) X(915, t, 0, b)
#define SLBIE(b)      X(434, 0, 0, b)
#define SLBIA         X(498, 0, 0, 0)
#define TLBIE(b)      X(306, 0, 0, b)
#define TLBIEL(b)     X(274, 0, 0, b)
#define TLBIA         X(370, 0, 0, 0)
#define LD(t, a, d)   (58u << 26 | (unsigned)(t) << 21 | (unsigned)(a) << 16 | (unsigned)(d))
#define STD(s, a, d)  (62u << 26 | (unsigned)(s) << 21 | (unsigned)(a) << 16 | (unsigned)(d))
#define LI(t, v)      (14u << 26 | (unsigned)(t) << 21 | (unsigned)(v))
#define BLR 0x4E800020u

/* ---- the tables -------------------------------------------------------------------- */

enum { KS = 0x800, KP = 0x400, N = 0x200, L = 0x100, C = 0x80 };    /* slbmte's RS */

/* The 80-bit virtual address: VSID, then the address in the segment. */
static u128 va_of(uint64_t vsid, uint64_t ea) { return (u128)vsid << 28 | (ea & 0xFFFFFFF); }
#define VA(vsid, ea) (UINT64_C(vsid) << 28 | ((ea) & 0xFFFF000))    /* tlbie's RB */

/* The hash (h = 0) or its complement (1), 39 bits; pages of 2^p bytes. */
static uint64_t hash_of(uint64_t vsid, uint64_t ea, unsigned p, unsigned h)
{
    const uint64_t in_segment = (ea & 0xFFFFFFF) / (UINT64_C(1) << p);
    const uint64_t x = (vsid % (UINT64_C(1) << 39)) ^ in_segment;
    return h ? (UINT64_C(1) << 39) - 1 - x : x;
}

typedef struct pte {
    uint64_t vsid, ea, pa;
    unsigned p;                 /* log2 of the page's size */
    unsigned lp;                /* a large page's size in the LP field */
    unsigned low;               /* the second doubleword's low 12 bits: AC R C WIMG N PP */
    unsigned h, slot;           /* secondary group; the entry in it */
} pte;

static uint64_t sdr1_now;
/* The real address of an entry, the table at SDR1's place with 2^(11 + HTABSIZE) groups. */
static uint64_t pte_at(const pte *e)
{
    const uint64_t groups = UINT64_C(2048) << (sdr1_now & 31);
    return (sdr1_now & ~UINT64_C(0x3FFFF)) + (hash_of(e->vsid, e->ea, e->p, e->h) % groups) * 128 + e->slot * 16;
}
static uint64_t put_pte(uam_machine *m, pte e)
{
    const uint64_t at = pte_at(&e);
    /* AVPN: the virtual address without its low 23 bits, of a large page also without the
     * others that are in the page */
    const u128 vpn = va_of(e.vsid, e.ea) >> 23 << 23 >> e.p << e.p;
    put(m, at, 8, (uint64_t)(vpn >> 23) << 7 | (e.p > 12 ? 4 : 0) | e.h << 1 | 1);
    put(m, at + 8, 8, e.pa >> e.p << e.p | (uint64_t)e.lp << 12 | e.low);
    return at;
}

/* One instruction at a real address, translation off. */
static void real1(uam_machine *m, unsigned hart, uint32_t insn)
{
    uam_cpu *c = cpu_of(m, hart);
    const uint64_t msr = sysr(c, SR_MSR);
    put(m, 0x2000 + 0x100 * hart, 4, insn);
    put(m, 0x2004 + 0x100 * hart, 4, SPIN);
    uam_hart_flush(uam_machine_hart(m, hart));
    sysw(c, SR_MSR, MSR_SF | MSR_ME);
    c->pc = 0x2000 + 0x100 * hart;
    uam_machine_run(m, hart ? 4 * 4096 : 2);         /* each hart two turns, or this one's */
    EQ64(c->pc, 0x2004 + 0x100 * hart, "an SLB instruction");
    sysw(c, SR_MSR, msr);
}
static void slb_on(uam_machine *m, unsigned hart, unsigned index, uint64_t ea, uint64_t vsid, unsigned bits)
{
    uam_hart *h = uam_machine_hart(m, hart);
    uam_ppc_set_gpr(h, 30, vsid << 12 | bits);
    uam_ppc_set_gpr(h, 31, ea >> 28 << 28 | 1u << 27 | index);
    real1(m, hart, SLBMTE(30, 31));
}
static void slb(uam_machine *m, unsigned index, uint64_t ea, uint64_t vsid, unsigned bits) { slb_on(m, 0, index, ea, vsid, bits); }

/* Code runs in a segment of its own (SLB entry 0), one page of it from 0x10000. */
#define CODE_EA   UINT64_C(0xC000000000010000)
#define CODE_PA   UINT64_C(0x10000)
#define CODE_VSID UINT64_C(0x123)

static uam_machine *machine_n(const uam_ppc_config *cfg, bool jit, unsigned harts)
{
    uam_machine *m = tm_new(&uam_isa_ppc64);
    if (!m || (harts > 1 && uam_machine_add_harts(m, &uam_isa_ppc64, harts - 1) != UAM_OK)
        || uam_bus_map_ram(uam_machine_bus(m), "ram", 0, RAM_SIZE) != UAM_OK
        || (cfg && uam_ppc_configure(uam_machine_hart(m, 0), cfg) != UAM_OK)
        || (jit && !uam_machine_set_jit(m, true))) {
        fprintf(stderr, "machine init failed\n");
        exit(1);
    }
    for (uint32_t v = 0x100; v <= 0xF00; v += 0x80)
        put(m, v, 4, SPIN);
    put(m, 0x1000, 4, SPIN);
    tm_seal_at(m, 0x1000);
    sdr1_now = HTAB;
    for (unsigned n = 0; n < harts; n++) {
        sysw(cpu_of(m, n), SDR1, sdr1_now);
        slb_on(m, n, 0, CODE_EA, CODE_VSID, 0);
    }
    put_pte(m, (pte){ .vsid = CODE_VSID, .ea = CODE_EA, .pa = CODE_PA, .p = 12, .low = 2, .slot = 7 });
    return m;
}
static uam_machine *machine(bool jit) { return machine_n(NULL, jit, 1); }

/* Run `insn` translated, with `msr`; returns where it ended. DAR and DSISR are known before. */
static uint64_t run1(uam_machine *m, uint64_t msr, uint32_t insn)
{
    static unsigned next;
    uam_cpu *c = C0(m);
    next = (next + 8) % 0x1000;
    put(m, CODE_PA + next, 4, insn);
    put(m, CODE_PA + next + 4, 4, SPIN);
    sysw(c, DAR, 0x1111);
    sysw(c, DSISR, 0x2222);
    sysw(c, SR_MSR, msr);
    c->pc = CODE_EA + next;
    uam_machine_run(m, 3);
    EQ64(sysr(c, SR_MSR), (c->pc == CODE_EA + next + 4 ? msr : MSR_SF | MSR_ME) | MSR_HV, "the MSR after it");
    if (c->pc == CODE_EA + next + 4)
        return 0;
    EQ64(sysr(c, SRR0), CODE_EA + next, "SRR0");
    EQ64(sysr(c, SRR1), msr | MSR_HV, "SRR1");
    return c->pc;
}

/* A fetch from `ea` (where a blr is expected to return from); the interrupt, or 0. */
static uint64_t call(uam_machine *m, uint64_t msr, uint64_t ea, uint32_t bits)
{
    uam_cpu *c = C0(m);
    put(m, CODE_PA + 0xFF8, 4, SPIN);
    uam_cpu_reg_write(c, 256, 64, CODE_EA + 0xFF8);   /* LR */
    sysw(c, SR_MSR, msr);
    c->pc = ea;
    uam_machine_run(m, 4);
    if (c->pc == CODE_EA + 0xFF8)
        return 0;
    EQ64(sysr(c, SRR0), ea, "a fetch's SRR0");
    EQ64(sysr(c, SRR1), msr | MSR_HV | bits, "a fetch's SRR1");
    return c->pc;
}

/* ---- the SLB's instructions ----------------------------------------------------------- */

static void test_slb(bool jit)
{
    for (unsigned size = 32; size <= 64; size *= 2) {
        uam_ppc_config cfg = uam_ppc64_ref;
        cfg.slb_entries = size;
        uam_machine *m = machine_n(&cfg, jit, 1);
        for (unsigned i = 0; i < size; i++) {
            set(m, 3, ~UINT64_C(0) - i * UINT64_C(0x123456789000));        /* every bit there is */
            set(m, 4, (UINT64_C(0x123456789) + i) << 28 | 0x0FFFF000u | i);
            real1(m, 0, SLBMTE(3, 4));
        }
        for (unsigned i = 0; i < 64; i++) {      /* a smaller SLB ignores the index's high bits */
            const unsigned k = i % size;
            set(m, 4, UINT64_C(0xFFFFFFFFFFFFF000) | i);
            real1(m, 0, SLBMFEV(5, 4));
            real1(m, 0, SLBMFEE(6, 4));
            EQ64(gpr(m, 5), (~UINT64_C(0) - k * UINT64_C(0x123456789000)) & ~UINT64_C(0x4F), "slbmfev");
            EQ64(gpr(m, 6), (UINT64_C(0x123456789) + k) << 28 | 1u << 27, "slbmfee");
        }
        set(m, 4, (UINT64_C(0x123456789) + 7) << 28 | 0x0FFFFFFFu);        /* any address of it */
        real1(m, 0, SLBIE(4));
        for (unsigned i = 0; i < size; i++) {
            set(m, 4, i);
            real1(m, 0, SLBMFEE(6, 4));
            EQ64(gpr(m, 6) != 0, i != 7, "slbie: that segment's entry alone");
        }
        set(m, 4, 7);
        real1(m, 0, SLBMFEV(5, 4));
        EQ64(gpr(m, 5), 0, "an invalid entry's VSID");
        real1(m, 0, SLBIA);
        for (unsigned i = 0; i < size; i++) {
            set(m, 4, i);
            real1(m, 0, SLBMFEE(6, 4));
            EQ64(gpr(m, 6) != 0, i == 0, "slbia: all but entry 0");
        }
        uam_machine_reset(m, 0x1000);
        set(m, 4, 0);
        real1(m, 0, SLBMFEE(6, 4));
        EQ64(gpr(m, 6), 0, "none after a reset");
        tm_free(m);
    }
}

/* ---- the search ------------------------------------------------------------------------ */

#define DATA UINT64_C(0x0000123450000000)       /* a segment for data, SLB entry 1 */

static void test_search(bool jit)
{
    uam_machine *m = machine(jit);
    static const uint64_t vsids[] = { 1, 0x7FFFFFFFFF, 0xFEDCBA9876543, 0x8000000000001 };
    static const uint64_t offs[] = { 0, 0x1000, 0x7FF000, 0x800000, 0xABCD000, 0xFFFF000 };
    unsigned n = 0;
    for (unsigned v = 0; v < UAM_ARRAY_LEN(vsids); v++)
        for (unsigned o = 0; o < UAM_ARRAY_LEN(offs); o++)
            for (unsigned h = 0; h < 2; h++, n++) {
                /* tables of 256 KiB, 1 and 8 MiB at different places */
                static const uint64_t where[] = { HTAB, 0x1000000 | 2, 0x2000000 | 5, 0x1FC0000 };
                sdr1_now = where[n % 4];
                sysw(C0(m), SDR1, sdr1_now);
                put_pte(m, (pte){ .vsid = CODE_VSID, .ea = CODE_EA, .pa = CODE_PA, .p = 12, .low = 2, .slot = 7 });
                const uint64_t ea = DATA + offs[o] + 0x238, pa = 0x700000 + 0x1000 * n;
                slb(m, 1, ea, vsids[v], 0);
                put(m, pa + 0x238, 8, 0xA0A0000000000000 + n);
                set(m, 4, ea);
                EQ64(run1(m, ON, LD(3, 4, 0)), 0x300, "no entry");
                EQ64(sysr(C0(m), DAR), ea, "DAR"); EQ64(sysr(C0(m), DSISR), NOPTE, "DSISR");
                pte e = { .vsid = vsids[v], .ea = ea, .pa = pa, .p = 12, .low = 2, .h = h };
                for (e.slot = 0; e.slot < 8; e.slot++) {
                    const uint64_t at = put_pte(m, e), good = get(m, at);
                    set(m, 3, 0);
                    EQ64(run1(m, ON, LD(3, 4, 0)), 0, "translated");
                    EQ64(gpr(m, 3), 0xA0A0000000000000 + n, h ? "secondary group" : "primary group");
                    /* one field wrong: V, H, L, the AVPN's ends */
                    static const uint64_t wrong[] = { 1, 2, 4, 1u << 7, 1u << 11, 1u << 12, UINT64_C(1) << 63 };
                    for (unsigned k = 0; k < UAM_ARRAY_LEN(wrong); k++) {
                        put(m, at, 8, good ^ wrong[k]);
                        real1(m, 0, TLBIEL(4));
                        EQ64(run1(m, ON, LD(3, 4, 0)), 0x300, "another page's entry");
                    }
                    put(m, at, 8, good | 0x78);         /* software's bits do not count */
                    EQ64(run1(m, ON, LD(3, 4, 0)), 0, "with software's bits");
                    put(m, at, 8, 0);
                    real1(m, 0, TLBIEL(4));
                }
            }
    /* the largest table, 2^46 bytes: every bit of the hash; RAM only where these entries are */
    static const uint64_t full[2][2] = { { 0x5555555555, 0x3333333333 }, { 0x0F0F0F0F0F, 0x1234567890 } };
    for (unsigned h = 0; h < 2; h++) for (unsigned k = 0; k < 2; k++) {
        const uint64_t home = sdr1_now;
        pte e = { .vsid = full[h][k], .ea = DATA, .pa = 0x700000, .p = 12, .low = 2, .h = h };
        sdr1_now = 28;
        const uint64_t at = pte_at(&e);
        pte c = { .vsid = CODE_VSID, .ea = CODE_EA, .pa = CODE_PA, .p = 12, .low = 2, .slot = 7 };
        CHECK(uam_bus_map_ram(uam_machine_bus(m), h ? k ? "h1k1" : "h1k0" : k ? "h0k1" : "h0k0",
                              at & ~UINT64_C(0xFFF), 0x1000) == UAM_OK, "RAM at 0x%llx", (unsigned long long)at);
        put_pte(m, e);
        put_pte(m, c);                              /* its group is in the low RAM */
        sysw(C0(m), SDR1, sdr1_now);
        slb(m, 1, DATA, e.vsid, 0);
        set(m, 4, DATA);
        EQ64(run1(m, ON, LD(3, 4, 0)), 0, "HTABSIZE 28");
        sdr1_now = home;
        sysw(C0(m), SDR1, sdr1_now);
    }
    /* a store that finds none; a segment that is not there; its real address's high bits */
    set(m, 4, DATA + 0x5008);
    EQ64(run1(m, ON, STD(3, 4, 0)), 0x300, "a store");
    EQ64(sysr(C0(m), DSISR), NOPTE | STORE, "a store's DSISR");
    set(m, 4, DATA + 0x10000000);
    EQ64(run1(m, ON, STD(3, 4, 0)), 0x380, "no SLB entry: a store");
    EQ64(sysr(C0(m), DAR), DATA + 0x10000000, "DAR"); EQ64(sysr(C0(m), DSISR), 0x2222, "DSISR is as it was");
    EQ64(run1(m, USER, LD(3, 4, 0)), 0x380, "no SLB entry: a load in problem state");
    EQ64(call(m, ON, DATA + 0x10000000, 0), 0x480, "no SLB entry: a fetch");
    tm_free(m);
}

/* ---- protection ------------------------------------------------------------------------ */

static void test_protection(bool jit)
{
    uam_machine *m = machine(jit);
    put(m, 0x700000, 4, BLR);
    for (unsigned pp = 0; pp < 4; pp++) for (unsigned keys = 0; keys < 4; keys++) for (unsigned pr = 0; pr < 2; pr++) {
        const uint64_t msr = pr ? USER : ON;
        const bool key = pr ? keys & 1 : keys & 2;
        /* the book's table: key 0: read/write but for PP 11; key 1: none, read, read/write, read */
        const bool r = !key || pp != 0, w = key ? pp == 2 : pp != 3;
        const pte e = { .vsid = 0x55, .ea = DATA, .pa = 0x700000, .p = 12, .low = pp };
        slb(m, 1, DATA, 0x55, (keys & 2 ? KS : 0) | (keys & 1 ? KP : 0));
        set(m, 4, DATA); set(m, 3, 0x77);
        for (unsigned seen = 0; seen < 2; seen++) {   /* 1: after a read has been translated */
            const uint64_t at = put_pte(m, e);
            real1(m, 0, TLBIEL(4));
            if (seen)
                run1(m, msr, LD(3, 4, 0));
            EQ64(run1(m, msr, STD(3, 4, 8)), w ? 0 : 0x300, "a store");
            if (!w) {
                EQ64(sysr(C0(m), DSISR), PROT | STORE, "a refused store's DSISR");
                EQ64(sysr(C0(m), DAR), DATA + 8, "and DAR");
            }
            EQ64(get(m, at + 8) & 0x180, w ? 0x180 : seen && r ? 0x100 : 0, "R and C");
        }
        const uint64_t at = put_pte(m, e);
        real1(m, 0, TLBIEL(4));
        EQ64(run1(m, msr, LD(3, 4, 8)), r ? 0 : 0x300, "a load");
        EQ64(sysr(C0(m), DSISR), r ? 0x2222 : PROT, "its DSISR");
        EQ64(get(m, at + 8) & 0x180, r ? 0x100 : 0, "R alone");
        put_pte(m, e);
        real1(m, 0, TLBIEL(4));
        EQ64(call(m, msr, DATA, r ? 0 : PROT), r ? 0 : 0x400, "a fetch");
        EQ64(get(m, at + 8) & 0x180, r ? 0x100 : 0, "R of a fetch");
        /* what one state may do says nothing about the other */
        const bool okey = pr ? keys & 2 : keys & 1, ow = okey ? pp == 2 : pp != 3;
        if (w)
            EQ64(run1(m, msr, STD(3, 4, 8)), 0, "a store ...");
        EQ64(run1(m, pr ? ON : USER, STD(3, 4, 8)), ow ? 0 : 0x300, "... and one in the other state");
        /* no-execute: of the segment, of the page; guarded storage */
        for (unsigned k = 0; k < 3; k++) {
            pte x = e;
            x.low |= k == 1 ? 4 : k == 2 ? 8 : 0;
            slb(m, 1, DATA, 0x55, (keys & 2 ? KS : 0) | (keys & 1 ? KP : 0) | (k == 0 ? N : 0));
            put_pte(m, x);
            real1(m, 0, TLBIEL(4));
            EQ64(call(m, msr, DATA, NOEXEC), 0x400, k == 2 ? "guarded" : "no-execute");
            EQ64(run1(m, msr, LD(3, 4, 0)), r ? 0 : 0x300, "but data");
        }
        slb(m, 1, DATA, 0x55, 0);
    }
    /* a debugger's look: the supervisor's view, and no trace of it in the table */
    slb(m, 1, DATA, 0x55, KS | KP);
    const uint64_t at = put_pte(m, (pte){ .vsid = 0x55, .ea = DATA, .pa = 0x700000, .p = 12, .low = 0 });
    sysw(C0(m), SR_MSR, USER);
    uam_xlate xl = { 0 };
    CHECK(C0(m)->isa->translate(C0(m), DATA + 0x10, UAM_XLATE_DEBUG, &xl) == UAM_OK, "a debugger's access");
    EQ64(xl.paddr, 0x700010, "its address"); EQ64(get(m, at + 8) & 0x180, 0, "R stays clear");
    tm_free(m);
}

/* ---- large pages ------------------------------------------------------------------------ */

static void test_large(bool jit)
{
    uam_ppc_config cfg = uam_ppc64_ref;
    /* 1 says 64 KiB in four bits, 0x82 1 MiB and 0 16 MiB in all eight */
    static const uint8_t sizes[4] = { 24, 16, 20, 0 }, lps[4] = { 0, 1, 0x82, 0 };
    memcpy(cfg.large_pages, sizes, 4);
    memcpy(cfg.large_pte_lp, lps, 4);
    uam_machine *m = machine_n(&cfg, jit, 1);
    for (unsigned lp = 0; lp < 4; lp++) for (unsigned h = 0; h < 2; h++) {
        const unsigned p = sizes[lp] ? sizes[lp] : 24;
        const uint64_t size = UINT64_C(1) << p, ea = DATA + (0xB000000 & ~(size - 1)) + (p < 24 ? 3 * size : 0);
        const uint64_t pa = 0x2000000;
        slb(m, 1, DATA, 0x99, L | lp << 4);
        pte e = { .vsid = 0x99, .ea = ea, .pa = pa, .p = p, .lp = lps[lp], .low = 2, .h = h, .slot = 3 };
        const uint64_t at = put_pte(m, e);
        set(m, 3, 0x1234567800000000 + p);
        for (uint64_t off = 0; off < size; off += size / 8) {
            put(m, pa + off + 0x10, 8, off + 1);
            set(m, 4, ea + off);
            const uint64_t v = run1(m, ON, LD(5, 4, 0x10));
            EQ64(v, sizes[lp] ? 0 : 0x300, "a large page");
            if (v)
                continue;
            EQ64(gpr(m, 5), off + 1, "each part of it");
            uam_xlate xl = { 0 };
            CHECK(C0(m)->isa->translate(C0(m), ea + off, UAM_XLATE_LOAD, &xl) == UAM_OK, "translated");
            EQ64(xl.page_shift, p, "its size reported");
        }
        if (sizes[lp]) {
            set(m, 4, ea + size - 8);
            EQ64(run1(m, ON, STD(3, 4, 0)), 0, "a store at its end");
            EQ64(get(m, pa + size - 8), 0x1234567800000000 + p, "stored"); EQ64(get(m, at + 8) & 0x180, 0x180, "R and C");
            set(m, 4, ea + size);
            EQ64(run1(m, ON, LD(5, 4, 0)), 0x300, "past its end");
            set(m, 4, ea);
            put(m, at, 8, get(m, at) & ~UINT64_C(4));
            real1(m, 0, TLBIEL(4));
            EQ64(run1(m, ON, LD(5, 4, 0)), 0x300, "an entry for a 4 KiB page");
            /* the entry says another size than the segment: no match, nor R set in it */
            for (unsigned k = 0; k < 3; k++) {
                pte o = e;
                o.lp = lps[k];
                put_pte(m, o);
                real1(m, 0, TLBIEL(4));
                EQ64(run1(m, ON, LD(5, 4, 0)), k == lp ? 0 : 0x300, "an entry's own size");
                EQ64(get(m, at + 8) & 0x100, k == lp ? 0x100 : 0, "R of an entry that matches only");
            }
            if (p == 16) {      /* bits of the real page number above the size's four */
                pte o = e;
                o.pa = 0x20F0000;
                put_pte(m, o);
                put(m, o.pa, 8, 0xF0F0);
                real1(m, 0, TLBIEL(4));
                EQ64(run1(m, ON, LD(5, 4, 0)), 0, "a 64 KiB page"); EQ64(gpr(m, 5), 0xF0F0, "its real address");
            }
        }
        put(m, at, 8, 0);
        real1(m, 0, TLBIEL(4));
    }
    tm_free(m);
}

/* ---- what drops a translation -------------------------------------------------------------- */

static void test_invalidation(bool jit)
{
    uam_machine *m = machine_n(NULL, jit, 2);
    uam_hart_flush(uam_machine_hart(m, 1));
    cpu_of(m, 1)->pc = 0x1000;                      /* spins */
    /* two processes' pages at one address: data and code */
    for (unsigned k = 0; k < 2; k++) {
        put_pte(m, (pte){ .vsid = 0x100 + k, .ea = DATA, .pa = 0x700000 + 0x1000 * k, .p = 12, .low = 2 });
        put(m, 0x700800 + 0x1000 * k, 8, 0xD0 + k);
        put(m, 0x700000 + 0x1000 * k, 4, LI(7, 0xC0 + k));
        put(m, 0x700004 + 0x1000 * k, 4, BLR);
    }
    set(m, 4, DATA);
    for (unsigned n = 0; n < 6; n++) {              /* the segment switched, by each way there is */
        const unsigned k = n & 1;
        if (n >= 4)
            real1(m, 0, SLBIA);
        else if (n >= 2)
            real1(m, 0, SLBIE(4));
        if (n >= 2) {
            EQ64(run1(m, ON, LD(3, 4, 0)), 0x380, "the segment is gone");
            EQ64(call(m, USER, DATA, 0), 0x480, "for fetches too");
        }
        slb(m, 1, DATA, 0x100 + k, 0);
        EQ64(run1(m, ON, LD(3, 4, 0x800)), 0, "a load"); EQ64(gpr(m, 3), 0xD0 + k, "of this process's page");
        EQ64(call(m, USER, DATA, 0), 0, "a call"); EQ64(gpr(m, 7), 0xC0 + k, "of this process's code");
        slb(m, 1, DATA, 0x100 + k, 0);              /* the same again */
        EQ64(run1(m, ON, LD(3, 4, 0x800)), 0, "and again");
    }
    /* an entry in another slot for a segment that has one with a higher index: it counts */
    slb(m, 2, DATA, 0x100, 0);
    EQ64(call(m, ON, DATA, 0), 0, "a call"); EQ64(gpr(m, 7), 0xC1, "entry 1's");
    set(m, 9, DATA >> 28 << 28 | 1);
    set(m, 8, 0);
    real1(m, 0, SLBMTE(8, 9));                      /* V = 0 */
    EQ64(call(m, ON, DATA, 0), 0, "a call"); EQ64(gpr(m, 7), 0xC0, "entry 2's");
    slb(m, 1, DATA, 0x101, 0);
    EQ64(call(m, ON, DATA, 0), 0, "a call"); EQ64(gpr(m, 7), 0xC1, "entry 1's again");
    set(m, 9, DATA >> 28 << 28 | 1);
    set(m, 8, 0);
    real1(m, 0, SLBMTE(8, 9));                      /* V = 0 */
    EQ64(call(m, ON, DATA, 0), 0, "a call"); EQ64(gpr(m, 7), 0xC0, "entry 2's");

    /* the page moved: seen after tlbie, tlbiel, tlbia, SDR1 */
    static const char *const how[] = { "tlbie", "tlbiel", "tlbia", "SDR1", "tlbie of the other hart" };
    for (unsigned n = 0; n < 5; n++) {
        const unsigned k = !(n & 1);
        put_pte(m, (pte){ .vsid = 0x100, .ea = DATA, .pa = 0x700000 + 0x1000 * k, .p = 12, .low = 2 });
        set(m, 10, VA(0x100, DATA));
        uam_ppc_set_gpr(uam_machine_hart(m, 1), 4, VA(0x100, DATA));
        if (n == 3)
            sysw(C0(m), SDR1, sdr1_now);
        else if (n == 4) {
            sysw(C0(m), SR_MSR, MSR_SF | MSR_ME);
            C0(m)->pc = 0x1000;
            real1(m, 1, TLBIE(4));
            cpu_of(m, 1)->pc = 0x1000;
        } else
            real1(m, 0, n == 0 ? TLBIE(10) : n == 1 ? TLBIEL(4) : TLBIA);
        EQ64(run1(m, ON, LD(3, 4, 0x800)), 0, how[n]); EQ64(gpr(m, 3), 0xD0 + k, how[n]);
        EQ64(call(m, ON, DATA, 0), 0, how[n]); EQ64(gpr(m, 7), 0xC0 + k, how[n]);
    }
    /* the changed bit cleared by software and the page invalidated: the next store sets it */
    const pte e = { .vsid = 0x100, .ea = DATA, .pa = 0x700000, .p = 12, .low = 2 | 0x100 };
    const uint64_t at = put_pte(m, e);
    real1(m, 0, TLBIE(10));
    for (unsigned k = 0; k < 2; k++) {
        EQ64(run1(m, ON, STD(3, 4, 0x900)), 0, "a store");
        EQ64(get(m, at + 8) & 0x180, 0x180, "C set");
        put_pte(m, e);
        real1(m, 0, TLBIE(10));
        EQ64(run1(m, ON, LD(3, 4, 0x900)), 0, "a load");
        EQ64(get(m, at + 8) & 0x180, 0x100, "C clear");
    }
    tm_free(m);
}

/* tlbie's page, in every segment that maps it, and only it. The instructions run translated, so
 * that nothing but tlbie drops a translation. */
static void test_page(bool jit)
{
    uam_ppc_config cfg = uam_ppc64_ref;
    cfg.large_pages[0] = 24;
    uam_machine *m = machine_n(&cfg, jit, 1);
    /* one page seen in two segments, the next page of theirs, the same page of another
     * segment, and a 16 MiB page at two places 8 MiB apart */
    enum { ALIAS = 0x20000000, OTHER = 0x40000000, BIG = 0x60000000 };
    const struct { uint64_t ea, pa; } at[] = {
        { DATA, 0x700000 }, { DATA + ALIAS, 0x700000 }, { DATA + 0x1000, 0x702000 },
        { DATA + OTHER, 0x704000 }, { DATA + BIG, 0x2000000 }, { DATA + BIG + 0x800000, 0x2800000 },
    };
    slb(m, 1, DATA, 0x100, 0);
    slb(m, 2, DATA + ALIAS, 0x100, 0);
    slb(m, 3, DATA + OTHER, 0x140, 0);
    slb(m, 4, DATA + BIG, 0x102, L);
    const pte small[] = { { .vsid = 0x100, .ea = DATA, .pa = 0x700000, .p = 12, .low = 2 },
                          { .vsid = 0x100, .ea = DATA + 0x1000, .pa = 0x702000, .p = 12, .low = 2 },
                          { .vsid = 0x140, .ea = DATA, .pa = 0x704000, .p = 12, .low = 2 } };
    for (unsigned k = 0; k < 3; k++)
        put_pte(m, small[k]);
    put_pte(m, (pte){ .vsid = 0x102, .ea = DATA & ~UINT64_C(0xFFFFFF), .pa = 0x2000000, .p = 24, .low = 2 });
    const uint64_t in_big = DATA & 0xFFFFFF;
    for (unsigned k = 0; k < 6; k++) {
        const uint64_t pa = k < 4 ? at[k].pa : at[k].pa + in_big;
        for (unsigned j = 0; j < 2; j++)            /* and where each is moved to */
            put(m, pa + (j ? k < 4 ? 0x10000 : 0x1000000 : 0), 8, 0x100 * (j + 1) + (k == 1 ? 0 : k));
    }
    /* which pages each tlbie makes seen anew: bits by at[] */
    static const struct { uint64_t va; unsigned moved; const char *what; } inv[] = {
        { VA(0x100, DATA + 0x5000), 0, "a page nobody uses" },
        { VA(0x777, DATA), 0, "a segment nobody has" },
        { VA(0x100, DATA), 3, "both segments" },
        { VA(0x100, DATA + 0x1000), 4, "the next page" },
        { VA(0x140, DATA), 8, "the other segment" },
        { VA(0x102, DATA + 0x400000), 0x30, "a large page, by an address between" },
    };
    for (unsigned k = 0; k < 6; k++) {
        set(m, 4, at[k].ea);
        EQ64(run1(m, ON, LD(3, 4, 0)), 0, "a load"); EQ64(gpr(m, 3), 0x100 + (k == 1 ? 0 : k), "its page");
    }
    /* everything moves in the table; a load goes on seeing what it saw until its tlbie */
    for (unsigned k = 0; k < 3; k++) {
        pte e = small[k];
        e.pa += 0x10000;
        put_pte(m, e);
    }
    put_pte(m, (pte){ .vsid = 0x102, .ea = DATA & ~UINT64_C(0xFFFFFF), .pa = 0x3000000, .p = 24, .low = 2 });
    unsigned seen = 0;
    for (unsigned i = 0; i < UAM_ARRAY_LEN(inv); i++) {
        set(m, 10, inv[i].va);
        EQ64(run1(m, ON, TLBIE(10)), 0, "tlbie");
        seen |= inv[i].moved;
        for (unsigned k = 0; k < 6; k++) {
            set(m, 4, at[k].ea);
            EQ64(run1(m, ON, LD(3, 4, 0)), 0, "a load");
            EQ64(gpr(m, 3), (seen & 1u << k ? 0x200 : 0x100) + (k == 1 ? 0 : k), inv[i].what);
        }
    }
    /* 32-bit mode: page 0 as the second half of an access across 4 GiB */
    slb(m, 5, 0xFFFFF000, 0x200, 0);
    slb(m, 6, 0, 0x201, 0);
    put_pte(m, (pte){ .vsid = 0x200, .ea = 0xFFFFF000, .pa = 0x710000, .p = 12, .low = 2 });
    const uint32_t code[] = { LD(3, 4, 0), TLBIE(10), LD(5, 4, 0), SPIN };
    for (unsigned j = 0; j < 2; j++) {
        put(m, 0x711000 + 0x1000 * j, 8, 0x3333333333333333 * (j + 1));
        for (unsigned k = 0; k < 4; k++)
            put(m, 0x711100 + 0x1000 * j + 4 * k, 4, code[k]);
    }
    put(m, 0x710FF8, 8, 0x1111111111111111);
    put_pte(m, (pte){ .vsid = 0x201, .ea = 0, .pa = 0x711000, .p = 12, .low = 2 });
    set(m, 4, 0xFFFFFFFC);
    set(m, 10, VA(0x201, 0));
    sysw(C0(m), SR_MSR, ON & ~MSR_SF);
    C0(m)->pc = 0x100;
    uam_machine_run(m, 1);
    EQ64(gpr(m, 3), 0x1111111133333333, "across 4 GiB");
    put_pte(m, (pte){ .vsid = 0x201, .ea = 0, .pa = 0x712000, .p = 12, .low = 2 });
    uam_machine_run(m, 3);
    EQ64(C0(m)->pc, 0x10C, "the low code");
    EQ64(gpr(m, 5), 0x1111111166666666, "page 0 anew");
    /* and as what code runs on into across 4 GiB */
    put(m, 0x710FFC, 4, 0x38A00007);                    /* li r5,7 */
    for (unsigned j = 0; j < 2; j++) {
        put(m, 0x711000 + 0x1000 * j, 4, 0x38C00001 + j); /* li r6,1 + j */
        put(m, 0x711004 + 0x1000 * j, 4, SPIN);
    }
    for (unsigned j = 0; j < 2; j++) {
        put_pte(m, (pte){ .vsid = 0x201, .ea = 0, .pa = 0x711000 + 0x1000 * j, .p = 12, .low = 2 });
        EQ64(run1(m, ON, TLBIE(10)), 0, "tlbie");
        sysw(C0(m), SR_MSR, ON & ~MSR_SF);
        C0(m)->pc = 0xFFFFFFFC;
        uam_machine_run(m, 3);
        EQ64(gpr(m, 5), 7, "the last word below 4 GiB");
        EQ64(gpr(m, 6), 1 + j, "page 0's code anew");
    }
    tm_free(m);
}

/* ---- 32-bit mode, accesses that cross ------------------------------------------------------- */

static void test_modes(bool jit)
{
    uam_machine *m = machine(jit);
    /* the last page below 4 GiB, the first one, the one above */
    static const struct { uint64_t ea, vsid, pa; } p[] = {
        { 0xFFFFF000, 0x200, 0x700000 }, { 0, 0x201, 0x701000 }, { 0x100000000, 0x202, 0x702000 },
    };
    for (unsigned k = 0; k < 3; k++) {
        slb(m, 1 + k, p[k].ea, p[k].vsid, 0);
        put_pte(m, (pte){ .vsid = p[k].vsid, .ea = p[k].ea, .pa = p[k].pa, .p = 12, .low = 2 });
        put(m, p[k].pa, 8, 0x1111111111111111 * (k + 1));
        put(m, p[k].pa + 0xFF8, 8, 0x1111111111111111 * (k + 5));
    }
    /* 32-bit code: in the low page, at its real address too */
    const uint32_t code[] = { LD(3, 4, 0), LD(5, 6, 0), STD(3, 4, 0), SPIN };
    for (unsigned k = 0; k < 4; k++)
        put(m, 0x701100 + 4 * k, 4, code[k]);
    for (unsigned sf = 0; sf < 2; sf++) {
        set(m, 4, UINT64_C(0xFFFFFFFC) | (sf ? 0 : UINT64_C(0x7777777700000000)));
        set(m, 6, sf ? 0x100000000 : 0x7777777700000000);
        sysw(C0(m), SR_MSR, sf ? ON : ON & ~MSR_SF);
        C0(m)->pc = 0x100;                          /* the spin at 0x100 is not what is there now */
        uam_machine_run(m, 6);
        EQ64(C0(m)->pc, 0x10C, "translated low code");
        EQ64(gpr(m, 3), sf ? 0x5555555533333333 : 0x5555555522222222, "across 4 GiB");
        EQ64(gpr(m, 5), sf ? 0x3333333333333333 : 0x2222222222222222, "at 4 GiB");
    }
    /* the second page of an access missing: the address is that page's; nothing is stored */
    set(m, 9, p[1].ea);
    real1(m, 0, SLBIE(9));
    set(m, 4, 0xFFFFFFFC | UINT64_C(0x100000000000000));
    sysw(C0(m), SR_MSR, ON & ~MSR_SF);
    C0(m)->pc = CODE_EA;
    uam_machine_run(m, 2);
    EQ64(C0(m)->pc, 0x480, "32-bit mode has no high code: segment 0 is asked");
    EQ64(sysr(C0(m), SRR0), (uint32_t)CODE_EA, "its SRR0");
    set(m, 9, p[2].ea);
    real1(m, 0, SLBIE(9));
    set(m, 4, 0xFFFFFFFC); set(m, 3, 0);
    EQ64(run1(m, ON, STD(3, 4, 0)), 0x380, "a store into a missing segment");
    EQ64(sysr(C0(m), DAR), 0x100000000, "DAR: in that segment");
    EQ64(get(m, 0x700FF8), 0x5555555555555555, "nothing stored");
    /* dcbz and a string load */
    set(m, 4, 0x123456780000000);
    EQ64(run1(m, ON, X(1014, 0, 0, 4)), 0x380, "dcbz");
    EQ64(sysr(C0(m), DAR), 0x123456780000000, "its DAR");
    uam_cpu_reg_write(C0(m), 279, 8, 8);            /* XER's byte count */
    EQ64(run1(m, ON, X(533, 6, 0, 4)), 0x380, "lswx");
    EQ64(sysr(C0(m), DAR), 0x123456780000000, "its DAR"); EQ64(sysr(C0(m), DSISR), 0x2222, "DSISR is as it was");
    slb(m, 4, 0x123456780000000, 0x300, 0);
    EQ64(run1(m, ON, X(661, 6, 0, 4)), 0x300, "stswx");
    EQ64(sysr(C0(m), DSISR), NOPTE | STORE, "its DSISR");
    tm_free(m);
}

/* ---- snapshots ------------------------------------------------------------------------------- */

static void test_snapshot(bool jit)
{
    uam_machine *m = machine(jit), *n = machine(!jit);
    /* a loop that sums a page of data in problem state */
    static const uint32_t loop[] = { 0xE8A40008u /* ld r5,8(r4) */, 0x7C632A14u /* add r3,r3,r5 */,
                                     0x38C60001u /* addi r6,r6,1 */, 0x4BFFFFF4u };
    for (unsigned k = 0; k < 4; k++)
        put(m, CODE_PA + 4 * k, 4, loop[k]);
    slb(m, 5, DATA, 0x333, KP | C);
    const uint64_t at = put_pte(m, (pte){ .vsid = 0x333, .ea = DATA, .pa = 0x700000, .p = 12, .low = 2, .h = 1 });
    put(m, 0x700008, 8, 3);
    set(m, 3, 0); set(m, 4, DATA); set(m, 6, 0);
    sysw(C0(m), SR_MSR, USER);
    C0(m)->pc = CODE_EA;
    uam_machine_run(m, 400);
    uam_snapshot *s = NULL, *t = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take");
    char path[] = "test_ppc64_mmu_XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0 && close(fd) == 0 && uam_snapshot_save(s, path) == UAM_OK, "save");
    CHECK(uam_snapshot_load(path, &t) == UAM_OK, "load");
    remove(path);
    uam_machine_run(m, 400);
    const uint64_t sum = gpr(m, 3);
    EQ64(sum, 600, "the sum");
    /* the SLB and the table made something else of, then back */
    for (unsigned k = 0; k < 2; k++) {
        uam_machine *x = k ? n : m;
        slb(x, 5, DATA, 0x444, 0);
        slb(x, 6, DATA + 0x10000000, 0x444, 0);
        CHECK(uam_snapshot_restore(x, k ? t : s) == UAM_OK, "restore");
        EQ64(gpr(x, 6), 100, "the count");
        uam_machine_run(x, 400);
        EQ64(gpr(x, 3), sum, "it runs on, translated");
        EQ64(get(x, at + 8) & 0x100, 0x100, "R");
        set(x, 8, 6);
        real1(x, 0, SLBMFEE(9, 8));
        EQ64(gpr(x, 9), 0, "no entry the snapshot did not have");
        set(x, 8, 5);
        real1(x, 0, SLBMFEV(9, 8));
        EQ64(gpr(x, 9), 0x333000 | KP | C, "the one it had");
    }
    for (unsigned k = 0; k < 3; k++) {
        uam_ppc_config c = uam_ppc64_ref;
        if (k == 2) {
            c.large_pte_lp[0] = 0x10;
        } else if (k) {
            c.large_pages[1] = 16;
            c.large_pte_lp[1] = 1;
        } else {
            c.slb_entries = 32;
        }
        uam_machine *o = machine_n(&c, jit, 1);
        fprintf(stderr, "test_ppc64_mmu: a refused restore follows\n");
        CHECK(uam_snapshot_restore(o, t) != UAM_OK, "not into a hart with another SLB or other pages");
        tm_free(o);
    }
    uam_snapshot_free(s);
    uam_snapshot_free(t);
    tm_free(m);
    tm_free(n);
}

static void test_config(void)
{
    uam_machine *m = tm_new(&uam_isa_ppc64), *n = tm_new(&uam_isa_ppc32);
    static const struct { unsigned slb; uint8_t size[4]; uam_status st; uint8_t lp[4]; } T[] = {
        { 64, { 24 }, UAM_OK, { 0 } }, { 32, { 0 }, UAM_OK, { 0 } }, { 64, { 13, 16, 20, 28 }, UAM_OK, { 1, 2, 4, 8 } },
        { 0, { 24 }, UAM_ERR_INVALID, { 0 } }, { 48, { 24 }, UAM_ERR_INVALID, { 0 } }, { 128, { 24 }, UAM_ERR_INVALID, { 0 } },
        { 64, { 12 }, UAM_ERR_INVALID, { 0 } }, { 64, { 24, 0, 0, 29 }, UAM_ERR_INVALID, { 0, 0, 0, 1 } },
        /* the entry's size encoding: distinct in the bits two sizes share, within the size's
         * own bits, and none for no size */
        { 64, { 24, 16 }, UAM_ERR_INVALID, { 0 } }, { 64, { 24, 16 }, UAM_OK, { 0, 1 } },
        { 64, { 24, 16 }, UAM_OK, { 1, 0 } }, { 64, { 24, 16 }, UAM_ERR_INVALID, { 0x10, 0 } },
        { 64, { 24, 16 }, UAM_ERR_INVALID, { 0, 0x11 } }, { 64, { 24 }, UAM_ERR_INVALID, { 0, 1 } },
        { 64, { 24 }, UAM_OK, { 0x80 } }, { 64, { 24, 24 }, UAM_ERR_INVALID, { 0 } },
    };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(T); k++) {
        uam_ppc_config c = uam_ppc64_ref;
        c.slb_entries = T[k].slb;
        memcpy(c.large_pages, T[k].size, 4);
        memcpy(c.large_pte_lp, T[k].lp, 4);
        EQ64(uam_ppc_configure(uam_machine_hart(m, 0), &c), T[k].st, "uam_ppc_configure");
    }
    uam_ppc_config c = uam_ppc_ref;
    c.slb_entries = 64;
    EQ64(uam_ppc_configure(uam_machine_hart(n, 0), &c), UAM_ERR_INVALID, "a 32-bit hart has no SLB");
    c.slb_entries = 0;
    c.large_pages[2] = 24;
    EQ64(uam_ppc_configure(uam_machine_hart(n, 0), &c), UAM_ERR_INVALID, "nor large pages");
    c.large_pages[2] = 0;
    c.large_pte_lp[0] = 1;
    EQ64(uam_ppc_configure(uam_machine_hart(n, 0), &c), UAM_ERR_INVALID, "nor their encodings");
    tm_free(m);
    tm_free(n);
}

int main(void)
{
    for (unsigned jit = 0; jit < 2; jit++) {
        test_slb(jit);
        test_search(jit);
        test_protection(jit);
        test_large(jit);
        test_invalidation(jit);
        test_page(jit);
        test_modes(jit);
        test_snapshot(jit);
    }
    test_config();
    printf("test_ppc64_mmu: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
