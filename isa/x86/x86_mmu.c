/*
 * x86_mmu.c - x86 paging (isa->translate) and linear-address memory access
 * from C (descriptor tables, interrupt frames, helpers).
 *
 * Supported: 32-bit paging (4 KiB, and 4 MiB with CR4.PSE), PAE paging
 * (4 KiB, 2 MiB) and 4-level IA-32e paging (4 KiB, 2 MiB, 1 GiB), with the
 * R/W, U/S and XD permission bits and CR0.WP. Accessed and dirty bits are
 * not written back (firmware does not depend on them). Walks are cached in a
 * small direct-mapped TLB that is invalidated by every xlate_gen bump.
 *
 * In IA-32e mode an address must be canonical (x86_canonical). The walk says so, in front of
 * the first table: both TLBs hold whole page numbers, so an address that is not never hits
 * an entry, and one that hits needs no check. Its fault is UAM_X86_MISS_NOT_CANONICAL with no
 * access bits, which x86_take_exception turns into #GP(0) or #SS(0).
 *
 * On a hart whose caches are kept (hart.h; x86_state.xmode), each answer names the part of
 * the state it depends on (uam_xlate.scope, REDESIGN 18.2.3): 0 for every answer but a
 * global one (the leaf has G, CR4.PGE set), which belongs to its region, the 1 GiB of
 * va >> 30 under 4-level and PAE paging, the 4 MiB of va >> 22 under 32-bit paging: the
 * region's slot in x86_state.keep_region + 1, or 0 once the 64 slots are taken. A CR3 load
 * (x86_cr3_load) reads, for each region, the path above it under the old and the new root
 * (4-level: the PML4 entry's P, R/W, U/S and XD and the whole PDPT entry; PAE: the PDPT
 * entry; 32-bit: the page directory entry): a region whose path differs, or is not
 * present, changes; scope 0 always does. Equal paths reach the same table with the same
 * inherited permissions, so every answer below it holds. The walk cache keeps by the same
 * rule: its entries of the kept scopes are restamped with the new xlate_gen. Another hart
 * takes a translate that sets no scope and a CR3 load that drops everything.
 */
#include "uam/bus.h"
#include "uam/dma_map.h"
#include "x86.h"

enum { PERM_W = 1, PERM_U = 2, PERM_X = 4 };

#define PTE_P   (1ull << 0)
#define PTE_RW  (1ull << 1)
#define PTE_US  (1ull << 2)
#define PTE_PS  (1ull << 7)
#define PTE_G   (1ull << 8)
#define PTE_XD  (1ull << 63)
#define ADDR_MASK 0x000FFFFFFFFFF000ull

void x86_tlb_flush(uam_cpu *cpu)
{
    x86_state *s = x86_st(cpu);
    for (unsigned i = 0; i < X86_TLB_SIZE; i++)
        s->tlb[i].vpage = UINT64_MAX;
    s->n_keep_regions = 0;   /* every caller empties the data TLB too (or it holds nothing
                              * from tables): no entry of a region's scope is left */
}

void x86_tlb_flush_page(uam_cpu *cpu, uint64_t va)
{
    x86_state *s = x86_st(cpu);
    for (unsigned i = 0; i < X86_TLB_SIZE; i++) {
        x86_tlb_ent *t = &s->tlb[i];
        const unsigned sh = t->shift > 12 ? t->shift : 12;
        if (t->vpage != UINT64_MAX && t->vpage >> (sh - 12) == va >> sh)
            t->vpage = UINT64_MAX;
    }
}

/* A page-table read: a data access as the processor emits it (SMRAM decode included). */
static bool rd_phys(uam_cpu *cpu, uint64_t pa, unsigned size, uint64_t *v)
{
    return uam_bus_read(cpu->bus, x86_smram_filter(cpu, pa, false), size,
                        UAM_ACC_LE | UAM_ACC_PHYS | UAM_ACC_DEBUG, v) == UAM_OK;
}

/*
 * Walk the page tables for linear address `va`. On success returns true with
 * the page's physical base, size shift and accumulated permissions, and (global not NULL)
 * whether the leaf has G. On a non-present entry or reserved-bit violation returns false
 * with *fault set to PFEC_P/PFEC_RSVD (the access-type bits are added by the caller, miss_code),
 * on an address that is not canonical to UAM_X86_MISS_NOT_CANONICAL.
 * Inlined with global a constant, so the walk of a hart that does not keep reads no G.
 */
static inline __attribute__((always_inline)) bool walk_g(uam_cpu *cpu, uint64_t va, uint64_t *pbase,
                                                         unsigned *shift, unsigned *perm,
                                                         uint32_t *fault, bool *global)
{
    x86_state *s = x86_st(cpu);
    bool nxe = (s->efer & EFER_NXE) != 0;
    unsigned p = PERM_W | PERM_U | PERM_X;
    uint64_t e = 0;
    *fault = 0;

    if (s->efer & EFER_LMA) {   /* 4-level */
        if (!x86_canonical(va)) {
            *fault = UAM_X86_MISS_NOT_CANONICAL;
            return false;
        }
        uint64_t table = s->cr3 & ADDR_MASK;
        for (int level = 3; level >= 0; level--) {
            unsigned sh = 12 + 9 * (unsigned)level;
            uint64_t idx = (va >> sh) & 0x1FF;
            if (!rd_phys(cpu, table + idx * 8, 8, &e) || !(e & PTE_P))
                return false;
            if (!(e & PTE_RW)) p &= ~(unsigned)PERM_W;
            if (!(e & PTE_US)) p &= ~(unsigned)PERM_U;
            if (nxe && (e & PTE_XD)) p &= ~(unsigned)PERM_X;
            if (level > 0 && (e & PTE_PS)) {
                if (level == 3) { *fault = PFEC_P | PFEC_RSVD; return false; }
                *shift = sh;
                *pbase = e & ADDR_MASK & ~((1ull << sh) - 1);
                *perm = p;
                if (global)
                    *global = (e & PTE_G) != 0;
                return true;
            }
            table = e & ADDR_MASK;
        }
        *shift = 12;
        *pbase = table;
        *perm = p;
        if (global)
            *global = (e & PTE_G) != 0;
        return true;
    }

    if (s->cr4 & CR4_PAE) {     /* PAE: PDPT -> PD -> PT */
        uint64_t pdpt = s->cr3 & 0xFFFFFFE0u;
        if (!rd_phys(cpu, pdpt + ((va >> 30) & 3) * 8, 8, &e) || !(e & PTE_P))
            return false;
        uint64_t table = e & ADDR_MASK;
        for (int level = 1; level >= 0; level--) {
            unsigned sh = 12 + 9 * (unsigned)level;
            uint64_t idx = (va >> sh) & 0x1FF;
            if (!rd_phys(cpu, table + idx * 8, 8, &e) || !(e & PTE_P))
                return false;
            if (!(e & PTE_RW)) p &= ~(unsigned)PERM_W;
            if (!(e & PTE_US)) p &= ~(unsigned)PERM_U;
            if (nxe && (e & PTE_XD)) p &= ~(unsigned)PERM_X;
            if (level == 1 && (e & PTE_PS)) {
                *shift = 21;
                *pbase = e & ADDR_MASK & ~0x1FFFFFull;
                *perm = p;
                if (global)
                    *global = (e & PTE_G) != 0;
                return true;
            }
            table = e & ADDR_MASK;
        }
        *shift = 12;
        *pbase = table;
        *perm = p;
        if (global)
            *global = (e & PTE_G) != 0;
        return true;
    }

    /* 32-bit paging */
    uint64_t pd = s->cr3 & 0xFFFFF000u;
    if (!rd_phys(cpu, pd + ((va >> 22) & 0x3FF) * 4, 4, &e) || !(e & PTE_P))
        return false;
    if (!(e & PTE_RW)) p &= ~(unsigned)PERM_W;
    if (!(e & PTE_US)) p &= ~(unsigned)PERM_U;
    if ((e & PTE_PS) && (s->cr4 & CR4_PSE)) {
        *shift = 22;
        *pbase = (e & 0xFFC00000u) | ((e >> 13) & 0xFFull) << 32;   /* PSE-36 */
        *perm = p;
        if (global)
            *global = (e & PTE_G) != 0;
        return true;
    }
    uint64_t pt = e & 0xFFFFF000u;
    if (!rd_phys(cpu, pt + ((va >> 12) & 0x3FF) * 4, 4, &e) || !(e & PTE_P))
        return false;
    if (!(e & PTE_RW)) p &= ~(unsigned)PERM_W;
    if (!(e & PTE_US)) p &= ~(unsigned)PERM_U;
    *shift = 12;
    *pbase = e & 0xFFFFF000u;
    *perm = p;
    if (global)
        *global = (e & PTE_G) != 0;
    return true;
}

/* A failed walk's fault f with the bits of the access, which only a page fault has. */
static inline uint32_t miss_code(uint32_t f, uint32_t how)
{
    return f == UAM_X86_MISS_NOT_CANONICAL ? f : f | how;
}

/* The walk of a hart that does not keep: as it was before scopes (xlate's own). */
static bool walk(uam_cpu *cpu, uint64_t va, uint64_t *pbase, unsigned *shift, unsigned *perm,
                 uint32_t *fault)
{
    return walk_g(cpu, va, pbase, shift, perm, fault, NULL);
}

/* True if accumulated page permissions `perm` allow `kind` at this privilege. */
static inline __attribute__((always_inline)) bool perm_ok_g(unsigned perm, uam_xlate_kind kind, bool user,
                                                            const x86_state *s)
{
    if (user && !(perm & PERM_U))
        return false;
    if (kind == UAM_XLATE_STORE && !(perm & PERM_W) && (user || (s->cr0 & CR0_WP)))
        return false;
    if (kind == UAM_XLATE_FETCH && !(perm & PERM_X))
        return false;
    return true;
}

static bool x86_perm_ok(unsigned perm, uam_xlate_kind kind, bool user, const x86_state *s)
{
    return perm_ok_g(perm, kind, user, s);
}

/* Translate with an explicit privilege: user = a CPL-3 access. */
static uam_status xlate(uam_cpu *cpu, uint64_t va, uam_xlate_kind kind, bool user,
                        uint64_t *pa, uint32_t *fault, unsigned *page_shift)
{
    x86_state *s = x86_st(cpu);
    uint64_t vpage = va >> 12;
    x86_tlb_ent *t = &s->tlb[vpage & (X86_TLB_SIZE - 1)];
    unsigned perm = 0;
    uint64_t ppage = 0;
    bool cached = t->vpage == vpage && t->gen == cpu->xlate_gen;

    unsigned shift = 12;
    if (cached) {
        perm = t->perm;
        ppage = t->ppage;
        shift = t->shift;
    }

    for (;;) {
        if (!cached) {
            uint64_t base;
            uint32_t f;
            if (kind != UAM_XLATE_DEBUG)
                cpu->isa_walks++;   /* statistics: the walk cache missed */
            if (!walk(cpu, va, &base, &shift, &perm, &f)) {
                *fault = miss_code(f, (kind == UAM_XLATE_STORE ? PFEC_W : 0) | (user ? PFEC_U : 0) |
                                      (kind == UAM_XLATE_FETCH && (s->efer & EFER_NXE) ? PFEC_I : 0));
                return UAM_ERR_XLATE;
            }
            ppage = base + (va & ((1ull << shift) - 1) & ~0xFFFull);
            if (kind != UAM_XLATE_DEBUG) {
                t->vpage = vpage;
                t->ppage = ppage;
                t->perm = (uint8_t)perm;
                t->shift = (uint8_t)shift;
                t->gen = cpu->xlate_gen;
            }
        }

        if (kind == UAM_XLATE_DEBUG || x86_perm_ok(perm, kind, user, s))
            break;

        /* A cached translation denies the access. On x86 a PTE may be upgraded
         * (a copy-on-write page made writable, NX cleared, ...) without an
         * INVLPG: flush_tlb_fix_spurious_fault() is a no-op there, so the guest
         * relies on the CPU re-walking the page tables when the stale TLB entry
         * causes a spurious fault. Emulate that by walking once more from the
         * tables before faulting, so the upgrade is seen; a genuinely-denied
         * access still faults after that fresh walk. Without this a write to a
         * just-un-write-protected page (e.g. post-fork COW in Linux) re-faults
         * forever. */
        if (!cached) {
            *fault = PFEC_P | (kind == UAM_XLATE_STORE ? PFEC_W : 0) | (user ? PFEC_U : 0) |
                     (kind == UAM_XLATE_FETCH && (s->efer & EFER_NXE) ? PFEC_I : 0);
            return UAM_ERR_XLATE;
        }
        cached = false;
    }

    *pa = ppage | (va & 0xFFF);
    *page_shift = shift;
    return UAM_OK;
}

/* The region of linear address va under the current paging mode (x86_mmu.c's header). */
static uint64_t keep_region_of(const x86_state *s, uint64_t va)
{
    if (s->efer & EFER_LMA)
        return (va >> 30) & 0x3FFFF;
    return s->cr4 & CR4_PAE ? (va >> 30) & 3 : (va >> 22) & 0x3FF;
}

/* The scope of a global answer at va on a kept hart: its region's slot + 1, the region
 * given a slot if it has none; 0 once every slot is taken. */
static unsigned keep_scope(x86_state *s, uint64_t va)
{
    const uint64_t r = keep_region_of(s, va);
    for (unsigned i = 0; i < s->n_keep_regions; i++)
        if (s->keep_region[i] == r)
            return i + 1;
    if (s->n_keep_regions == X86_KEEP_REGIONS)
        return 0;
    s->keep_region[s->n_keep_regions] = r;
    return ++s->n_keep_regions;
}

/*
 * xlate on a hart whose caches are kept, and *scope the answer's (0 on a fault): a copy of
 * xlate whose walk reads G and whose walk cache keeps each entry's scope. Apart, so a hart
 * that does not keep takes xlate as it was before scopes.
 */
static inline __attribute__((always_inline)) uam_status
xlate_scoped(uam_cpu *cpu, uint64_t va, uam_xlate_kind kind, bool user, uint64_t *pa,
             uint32_t *fault, unsigned *page_shift, uint8_t *scope)
{
    x86_state *s = x86_st(cpu);
    uint64_t vpage = va >> 12;
    x86_tlb_ent *t = &s->tlb[vpage & (X86_TLB_SIZE - 1)];
    unsigned perm = 0;
    uint64_t ppage = 0;
    bool cached = t->vpage == vpage && t->gen == cpu->xlate_gen;

    unsigned shift = 12;
    *scope = 0;
    if (cached) {
        perm = t->perm;
        ppage = t->ppage;
        shift = t->shift;
        *scope = t->scope;
    }

    for (;;) {
        if (!cached) {
            uint64_t base;
            uint32_t f;
            bool global = false;
            if (kind != UAM_XLATE_DEBUG)
                cpu->isa_walks++;   /* statistics: the walk cache missed */
            if (!walk_g(cpu, va, &base, &shift, &perm, &f, &global)) {
                *fault = miss_code(f, (kind == UAM_XLATE_STORE ? PFEC_W : 0) | (user ? PFEC_U : 0) |
                                      (kind == UAM_XLATE_FETCH && (s->efer & EFER_NXE) ? PFEC_I : 0));
                *scope = 0;
                return UAM_ERR_XLATE;
            }
            ppage = base + (va & ((1ull << shift) - 1) & ~0xFFFull);
            /* a debugger's translation gives no region a slot */
            *scope = (uint8_t)(global && (s->cr4 & CR4_PGE) && kind != UAM_XLATE_DEBUG
                               ? keep_scope(s, va) : 0);
            if (kind != UAM_XLATE_DEBUG) {
                t->vpage = vpage;
                t->ppage = ppage;
                t->perm = (uint8_t)perm;
                t->shift = (uint8_t)shift;
                t->scope = *scope;
                t->gen = cpu->xlate_gen;
            }
        }

        if (kind == UAM_XLATE_DEBUG || perm_ok_g(perm, kind, user, s))
            break;

        if (!cached) {   /* denied by a fresh walk (xlate says why a cached one walks again) */
            *fault = PFEC_P | (kind == UAM_XLATE_STORE ? PFEC_W : 0) | (user ? PFEC_U : 0) |
                     (kind == UAM_XLATE_FETCH && (s->efer & EFER_NXE) ? PFEC_I : 0);
            *scope = 0;
            return UAM_ERR_XLATE;
        }
        cached = false;
    }

    *pa = ppage | (va & 0xFFF);
    *page_shift = shift;
    return UAM_OK;
}

/* xlate_scoped for the linear-address accesses from C (lin_access) of a kept hart. */
static __attribute__((noinline)) uam_status xlate_kept(uam_cpu *cpu, uint64_t va,
                                                       uam_xlate_kind kind, bool user,
                                                       uint64_t *pa, uint32_t *fault,
                                                       unsigned *page_shift)
{
    uint8_t scope;
    return xlate_scoped(cpu, va, kind, user, pa, fault, page_shift, &scope);
}

/*
 * Is the path above region r the same under root a as under root b (x86_mmu.c's header)?
 * Not if either is not present or cannot be read.
 */
static bool keep_path_same(uam_cpu *cpu, uint64_t r, uint64_t a, uint64_t b)
{
    const x86_state *s = x86_st(cpu);
    uint64_t ea = 0, eb = 0;
    if (s->efer & EFER_LMA) {
        const uint64_t i4 = (r >> 9) & 0x1FF, i3 = r & 0x1FF;
        const uint64_t keep = PTE_P | PTE_RW | PTE_US | PTE_XD;
        if (!rd_phys(cpu, (a & ADDR_MASK) + i4 * 8, 8, &ea) || !rd_phys(cpu, (b & ADDR_MASK) + i4 * 8, 8, &eb)
            || !(ea & PTE_P) || ((ea ^ eb) & keep))
            return false;
        a = ea & ADDR_MASK, b = eb & ADDR_MASK;
        if (!rd_phys(cpu, a + i3 * 8, 8, &ea) || !rd_phys(cpu, b + i3 * 8, 8, &eb))
            return false;
    } else if (s->cr4 & CR4_PAE) {
        if (!rd_phys(cpu, (a & 0xFFFFFFE0u) + (r & 3) * 8, 8, &ea)
            || !rd_phys(cpu, (b & 0xFFFFFFE0u) + (r & 3) * 8, 8, &eb))
            return false;
    } else if (!rd_phys(cpu, (a & 0xFFFFF000u) + (r & 0x3FF) * 4, 4, &ea)
               || !rd_phys(cpu, (b & 0xFFFFF000u) + (r & 0x3FF) * 4, 4, &eb)) {
        return false;
    }
    return (ea & PTE_P) && ea == eb;
}

void x86_cr3_load(uam_cpu *cpu, uint64_t v)
{
    x86_state *s = x86_st(cpu);
    const uint64_t old = s->cr3;
    s->cr3 = v;
    cpu->xlate_switches++;
    /* Scope 0 changes; so does each region whose path differs. With CR4.PGE clear there
     * is none (a PGE change is a full change, which empties the table). */
    uint64_t changed = 0;
    if (s->xmode)
        for (unsigned i = 0; i < s->n_keep_regions; i++)
            if (!keep_path_same(cpu, s->keep_region[i], old, v))
                changed |= UINT64_C(1) << i;
    /* A hart that does not keep, or a switch that changes every scope held (no region at
     * all, as under a kernel that maps nothing global): everything goes, at once. */
    const uint64_t held = s->n_keep_regions == 64 ? UINT64_MAX
                        : (UINT64_C(1) << s->n_keep_regions) - 1;
    if (!s->xmode || changed == held) {
        x86_tlb_flush(cpu);
        uam_cpu_xlate_changed(cpu);
        return;
    }
    const uint32_t gen = (uint32_t)cpu->xlate_gen;
    uam_cpu_xlate_changed_scopes(cpu, changed);
    /* The walk cache: what the old generation held in a kept scope holds in the new one. */
    const uint32_t now = (uint32_t)cpu->xlate_gen;
    for (unsigned i = 0; i < X86_TLB_SIZE; i++) {
        x86_tlb_ent *t = &s->tlb[i];
        if (t->gen == gen && t->scope && !(changed >> (t->scope - 1) & 1))
            t->gen = now;
    }
}

/* ---- SMRAM protection ----------------------------------------------------- */

/* The SMRR range (IA32_SMRR_PHYSMASK.V): *base is its base when pa is in it. */
static bool smrr_hit(const x86_state *s, uint64_t pa, uint64_t *base)
{
    if (s->smm_map == UAM_X86_SMM_MAP_AMD64 || !(s->smrr_mask & (1u << 11)))   /* SMRR is Intel's */
        return false;
    uint64_t mask = s->smrr_mask & 0x000FFFFFFFFFF000ull;
    *base = s->smrr_base & mask;
    return (pa & mask) == *base;
}

/* The AMD TSeg (SMM_MASK.TValid, with the AMD64 map): matched like an MTRR. */
static bool tseg_hit(const x86_state *s, uint64_t pa, uint64_t *base)
{
    if (s->smm_map != UAM_X86_SMM_MAP_AMD64 || !(s->smm_mask & SMMMASK_TVALID))
        return false;
    uint64_t mask = s->smm_mask & SMM_TSEG_FIELD;
    *base = s->smm_addr & mask;
    return (pa & mask) == *base;
}

/* The AMD ASeg (SMM_MASK.AValid): A0000-BFFFF. */
static bool aseg_hit(const x86_state *s, uint64_t pa)
{
    return s->smm_map == UAM_X86_SMM_MAP_AMD64 && (s->smm_mask & SMMMASK_AVALID) &&
           pa - SMM_ASEG_BASE < SMM_ASEG_SIZE;
}

/* An SMRAM window of the SMM view containing pa: the board's, or the AMD ASeg.
 * *closed: the window is closed for data accesses. */
static bool window_hit(const x86_state *s, uint64_t pa, bool *closed)
{
    for (unsigned i = 0; i < UAM_X86_SMRAM_WINDOWS; i++)
        if (s->smram_win[i].size && pa - s->smram_win[i].base < s->smram_win[i].size) {
            *closed = (s->smram_win[i].flags & UAM_X86_SMRAM_DATA_CLOSED) != 0;
            return true;
        }
    if (aseg_hit(s, pa)) {
        *closed = (s->smm_mask & SMMMASK_ACLOSE) != 0;
        return true;
    }
    return false;
}

uint64_t x86_smram_filter(uam_cpu *cpu, uint64_t pa, bool fetch)
{
    x86_state *s = x86_st(cpu);
    uint64_t base;
    bool closed;
    if (cpu->priv & X86_PRIV_A20M)
        pa &= ~(1ull << 20);
    if (s->in_smm) {
        /* SMIACT#: SMRAM windows are the SMM view's (data: unless closed for data) */
        if (window_hit(s, pa, &closed) && (fetch || !closed))
            return UAM_X86_SMM_VIEW + pa;
        /* TClose: SMM's data accesses to the TSeg go where non-SMM ones do */
        if (!fetch && (s->smm_mask & SMMMASK_TCLOSE) && tseg_hit(s, pa, &base))
            return UAM_X86_SMRR_SINK + (pa - base);
        return pa;
    }
    if (smrr_hit(s, pa, &base) || tseg_hit(s, pa, &base))
        return UAM_X86_SMRR_SINK + (pa - base);
    return pa;
}

bool x86_smm_fetch_checked(const x86_state *s)
{
    if (!s->in_smm)
        return false;
    if ((s->cpuid.features & UAM_X86_FEAT_SMM_CODE_CHK) && (s->smm_fc & SMM_FC_CODE_CHK_EN))
        return true;
    return s->smm_confine;
}

bool x86_smm_fetch_blocked(const x86_state *s, uint64_t pa)
{
    uint64_t base;
    if (!x86_smm_fetch_checked(s))
        return false;
    bool in_smrr = smrr_hit(s, pa, &base);
    /* Intel's check: an unrecoverable machine check outside the SMRR range */
    if ((s->cpuid.features & UAM_X86_FEAT_SMM_CODE_CHK) && (s->smm_fc & SMM_FC_CODE_CHK_EN) && !in_smrr)
        return true;
    if (!s->smm_confine)
        return false;
    /* the board's confinement: SMRAM is whatever SMRR, TSeg, ASeg and the SMRAM
     * windows define; with none of them defined yet there is nothing to check against */
    bool any = (s->smm_map != UAM_X86_SMM_MAP_AMD64 && (s->smrr_mask & (1u << 11))) ||
               (s->smm_map == UAM_X86_SMM_MAP_AMD64 && (s->smm_mask & (SMMMASK_TVALID | SMMMASK_AVALID)));
    for (unsigned i = 0; i < UAM_X86_SMRAM_WINDOWS; i++)
        any |= s->smram_win[i].size != 0;
    bool closed;
    return any && !in_smrr && !tseg_hit(s, pa, &base) && !window_hit(s, pa, &closed);
}

/* Code at pa is tracked as mapped (re-validated on every uam_cpu_xlate_changed)
 * when an SMRAM range covers it or SMM fetches are checked: a change of those
 * ranges then reaches code translated before it. */
static inline __attribute__((always_inline)) bool smram_sensitive_g(const x86_state *s, uint64_t pa)
{
    uint64_t base;
    bool closed;
    return x86_smm_fetch_checked(s) || smrr_hit(s, pa, &base) || tseg_hit(s, pa, &base) ||
           window_hit(s, pa, &closed);
}

static bool smram_sensitive(const x86_state *s, uint64_t pa)
{
    return smram_sensitive_g(s, pa);
}

/* x86_translate on a hart whose caches are kept (x86_state.xmode), with each answer's
 * scope: a copy of translate that takes xlate_scoped. */
static __attribute__((noinline)) uam_status translate_kept(uam_cpu *cpu, uint64_t vaddr,
                                                           uam_xlate_kind kind, uam_xlate *out)
{
    x86_state *s = x86_st(cpu);
    uam_status st = UAM_OK;
    out->fault = 0;
    if (!(s->cr0 & CR0_PG)) {
        out->paddr = (s->efer & EFER_LMA) ? vaddr : (vaddr & 0xFFFFFFFFull);
        /* paging and SMM changes re-key code through cpu->priv; SMRR and SMM
         * changes also bump xlate_gen, which drops cached data translations */
        out->fixed = true;
        out->scope = 0;
    } else {
        out->fixed = false;
        bool user = kind != UAM_XLATE_DEBUG && x86_priv_cpl(cpu->priv) == 3;
        unsigned shift = 12;
        st = xlate_scoped(cpu, vaddr, kind, user, &out->paddr, &out->fault, &shift, &out->scope);
        out->page_shift = shift > 12 ? (uint8_t)shift : 0;
    }
    if (st != UAM_OK || kind == UAM_XLATE_DEBUG)
        return st;
    if (kind == UAM_XLATE_FETCH) {
        if (out->fixed && smram_sensitive_g(s, out->paddr))
            out->fixed = false;
        if (x86_smm_fetch_blocked(s, out->paddr)) {
            out->fault = X86_XF_SMM_CODE;   /* a machine check (take_exception) */
            return UAM_ERR_FAULT;
        }
    }
    out->paddr = x86_smram_filter(cpu, out->paddr, kind == UAM_XLATE_FETCH);
    return UAM_OK;
}

/* x86_translate on a hart that does not keep, as it was before scopes. */
static uam_status translate(uam_cpu *cpu, uint64_t vaddr, uam_xlate_kind kind, uam_xlate *out)
{
    x86_state *s = x86_st(cpu);
    uam_status st = UAM_OK;
    out->fault = 0;
    if (!(s->cr0 & CR0_PG)) {
        out->paddr = (s->efer & EFER_LMA) ? vaddr : (vaddr & 0xFFFFFFFFull);
        /* paging and SMM changes re-key code through cpu->priv; SMRR and SMM
         * changes also bump xlate_gen, which drops cached data translations */
        out->fixed = true;
    } else {
        out->fixed = false;
        bool user = kind != UAM_XLATE_DEBUG && x86_priv_cpl(cpu->priv) == 3;
        unsigned shift = 12;
        st = xlate(cpu, vaddr, kind, user, &out->paddr, &out->fault, &shift);
        out->page_shift = shift > 12 ? (uint8_t)shift : 0;
    }
    if (st != UAM_OK || kind == UAM_XLATE_DEBUG)
        return st;
    if (kind == UAM_XLATE_FETCH) {
        if (out->fixed && smram_sensitive(s, out->paddr))
            out->fixed = false;
        if (x86_smm_fetch_blocked(s, out->paddr)) {
            out->fault = X86_XF_SMM_CODE;   /* a machine check (take_exception) */
            return UAM_ERR_FAULT;
        }
    }
    out->paddr = x86_smram_filter(cpu, out->paddr, kind == UAM_XLATE_FETCH);
    return UAM_OK;
}

/* One test of xmode: a hart that does not keep takes the translate it took before scopes. */
uam_status x86_translate(uam_cpu *cpu, uint64_t vaddr, uam_xlate_kind kind, uam_xlate *out)
{
    if (__builtin_expect(x86_st(cpu)->xmode != 0, 0))
        return translate_kept(cpu, vaddr, kind, out);
    return translate(cpu, vaddr, kind, out);
}

/*
 * uam_isa.view: a walk of its own at every ask, which leaves the walk cache alone. In SMM the
 * control registers are not those of the software it interrupted. The A20 mask and the SMRAM
 * ranges are looked up by page.
 */
uam_status x86_view(uam_cpu *cpu, uint64_t vaddr, bool store, unsigned priv, uam_xlate *out)
{
    const x86_state *s = x86_st(cpu);
    if (s->in_smm)
        return UAM_ERR_INVALID;
    if (!(s->cr0 & CR0_PG)) {
        out->paddr = (s->efer & EFER_LMA) ? vaddr : (vaddr & 0xFFFFFFFFull);
    } else {
        const uam_xlate_kind kind = store ? UAM_XLATE_STORE : UAM_XLATE_LOAD;
        const bool user = priv & UAM_DMA_VIEW_USER;
        const uint32_t how = (store ? PFEC_W : 0) | (user ? PFEC_U : 0);
        uint64_t base;
        uint32_t f;
        unsigned shift = 12, perm = 0;
        if (!walk_g(cpu, vaddr, &base, &shift, &perm, &f, NULL)) {
            out->fault = miss_code(f, how);
            return UAM_ERR_XLATE;
        }
        if (!perm_ok_g(perm, kind, user, s)) {
            out->fault = PFEC_P | how;
            return UAM_ERR_XLATE;
        }
        out->paddr = base + (vaddr & ((1ull << shift) - 1));
        if (!(cpu->priv & X86_PRIV_A20M) && !(s->smrr_mask & (1u << 11))
            && !(s->smm_mask & SMMMASK_TVALID))
            out->page_shift = (uint8_t)shift;
    }
    out->paddr = x86_smram_filter(cpu, out->paddr, false);
    return UAM_OK;
}

/* ---- linear-address access from C ---------------------------------------- */

static uam_status lin_access(uam_cpu *cpu, uint64_t lin, unsigned size, uint64_t *val,
                             bool write, bool sup)
{
    x86_state *s = x86_st(cpu);
    uint64_t v = write ? *val : 0;
    uint64_t r = 0;
    unsigned done = 0;
    if ((s->efer & EFER_LMA) && (!x86_canonical(lin) || !x86_canonical(lin + size - 1))) {
        const uam_status st = x86_raise(cpu, X86_EXC_GP, true, 0);
        s->pend_noncanon = true;
        return st;
    }
    while (done < size) {
        uint64_t va = lin + done;
        unsigned n = size - done;
        unsigned room = 4096u - (unsigned)(va & 0xFFF);
        if (n > room) n = room;
        uint64_t pa = va;
        if (s->cr0 & CR0_PG) {
            uint32_t fault = 0;
            bool user = !sup && x86_priv_cpl(cpu->priv) == 3;
            unsigned shift;
            const uam_xlate_kind kind = write ? UAM_XLATE_STORE : UAM_XLATE_LOAD;
            /* a kept hart's walk cache holds the scope of each entry */
            if ((s->xmode ? xlate_kept(cpu, va, kind, user, &pa, &fault, &shift)
                          : xlate(cpu, va, kind, user, &pa, &fault, &shift)) != UAM_OK) {
                s->cr2 = va;
                return x86_raise(cpu, X86_EXC_PF, true, fault);
            }
        } else if (!(s->efer & EFER_LMA)) {
            pa &= 0xFFFFFFFFull;
        }
        pa = x86_smram_filter(cpu, pa, false);
        /* bytes [done, done + n) in one physical piece; n is a power of two or split bytewise */
        for (unsigned i = 0; i < n;) {
            unsigned chunk = (n - i >= 8 && !((pa + i) & 7)) ? 8 : (n - i >= 4 && !((pa + i) & 3)) ? 4
                           : (n - i >= 2 && !((pa + i) & 1)) ? 2 : 1;
            uint64_t part;
            if (write) {
                part = (v >> (8 * (done + i))) & (chunk == 8 ? ~0ull : ((1ull << (8 * chunk)) - 1));
                if (uam_bus_write(cpu->bus, pa + i, chunk, UAM_ACC_LE | UAM_ACC_PHYS, part) != UAM_OK)
                    return x86_raise(cpu, X86_EXC_GP, true, 0);
            } else {
                part = 0;
                if (uam_bus_read(cpu->bus, pa + i, chunk, UAM_ACC_LE | UAM_ACC_PHYS, &part) != UAM_OK)
                    return x86_raise(cpu, X86_EXC_GP, true, 0);
                r |= part << (8 * (done + i));
            }
            i += chunk;
        }
        done += n;
    }
    if (!write)
        *val = r;
    return UAM_OK;
}

uam_status x86_lin_read(uam_cpu *cpu, uint64_t lin, unsigned size, uint64_t *val, bool sup)
{
    return lin_access(cpu, lin, size, val, false, sup);
}

uam_status x86_lin_write(uam_cpu *cpu, uint64_t lin, unsigned size, uint64_t val, bool sup)
{
    return lin_access(cpu, lin, size, &val, true, sup);
}
