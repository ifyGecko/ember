/*
 * ppc64_mmu.c - 64-bit PowerPC address translation: the segment lookaside buffer and the
 * hashed page table (PowerPC Operating Environment Architecture, Book III, Version 2.01,
 * chapter 4; the 64-bit Programming Environments Manual, chapter 7).
 *
 * With MSR[IR] (fetch) or MSR[DR] (data) clear, the real address is the effective address
 * without its two high bits (bit 0 only says whether the hypervisor's offset, which is zero
 * here, applies; bit 1 is ignored). Otherwise the SLB entry of the address's 256 MiB segment
 * (ESID, bits 0:35) gives a virtual segment number and the segment's page size, and the page
 * is looked up in the hashed page table at SDR1: the primary group of eight 16-byte entries,
 * then the secondary one. No entry in the SLB is a segment interrupt, none in the table a
 * storage interrupt. Protection comes from the segment's key for the problem or the
 * supervisor state and the PTE's PP bits; a fetch is refused from a no-execute segment or
 * page and from guarded storage. A successful translation sets the PTE's referenced bit, and
 * its changed bit on a store, in memory.
 *
 * In 32-bit mode an effective address has 32 bits: the second half of an access that crosses
 * 4 GiB, which the executor asks for at 2^32, is at 0.
 *
 * Like a hardware TLB, successful translations are kept (the software TLB below) until
 * tlbie, tlbiel, tlbia, a write of SDR1 or the loss of a valid SLB entry. tlbie names a
 * virtual page: on every hart of the machine it drops that page's translations in each
 * segment that maps it. The others drop all of this hart's: tlbiel too, which software also
 * uses to empty a TLB class by class. A valid entry put where none was drops nothing, as
 * there was no translation through it; so whatever is kept came through an entry that is
 * still in the SLB.
 *
 * What the architecture leaves undefined: of two SLB entries for one segment the one with
 * the lower index counts; slbie ignores the class; slbmfev and slbmfee of an invalid entry
 * give 0; a segment whose large page size the model does not have (large_pages) has no
 * translations.
 *
 * Several large page sizes are later than Version 2.02, which has one and wants the bits
 * below 0: as in Power ISA Version 3.0 B (Book III, 5.7.8.1, 5.7.9.1, Figures 28, 32 and 48),
 * SLBE[LP], bits 58:59 of slbmte's RS, selects the segment's, and a PTE with L = 1 says its
 * own in the low bits of its LP field, bits 44:51 of the second doubleword, whose values are
 * the implementation's (large_pte_lp). A PTE of another size than the segment's is no match;
 * the later versions' pages larger than their segment's base size are not modelled. Of a page
 * above 1 MiB the RPN bits between the LP field and the page's size are ignored.
 */
#include <stdlib.h>

#include "uam/bus.h"

#include "ppc.h"

/* An SLB entry as slbmte's RB and RS give it, without the index and the reserved bits. */
#define SLB_ESID  (~UINT64_C(0) << 28)      /* bits 0:35 */
#define SLB_V     (UINT64_C(1) << 27)
#define SLB_VSID  (~UINT64_C(0) << 12)      /* bits 0:51 */
#define SLB_KS    (UINT64_C(1) << 11)
#define SLB_KP    (UINT64_C(1) << 10)
#define SLB_N     (UINT64_C(1) << 9)
#define SLB_L     (UINT64_C(1) << 8)
#define SLB_C     (UINT64_C(1) << 7)
#define SLB_LP(v) ((unsigned)((v) >> 4) & 3)
#define SLB_RS    (SLB_VSID | SLB_KS | SLB_KP | SLB_N | SLB_L | SLB_C | UINT64_C(0x30))

/* A PTE's doublewords. */
#define PTE0_AVPN (~UINT64_C(0) << 7)       /* bits 0:56 */
#define PTE0_L    UINT64_C(4)
#define PTE0_H    UINT64_C(2)
#define PTE0_V    UINT64_C(1)
#define PTE1_RPN  UINT64_C(0x3FFFFFFFFFFFF000)   /* bits 2:51 */
#define PTE1_LP(lp) ((uint64_t)(lp) << 12)        /* bits 44:51 */
#define PTE1_R    UINT64_C(0x100)
#define PTE1_C    UINT64_C(0x80)
#define PTE1_G    UINT64_C(0x8)
#define PTE1_N    UINT64_C(0x4)

/* The software TLB: recent translations (direct mapped by 4 KiB page). */
#define TLB_SETS 256u
#define TLB_NONE (~UINT64_C(0))
typedef struct tlb_entry {
    uint64_t vpage, ppage;      /* EA >> 12, or TLB_NONE; real address >> 12 */
    bool     write_ok;          /* a store may use it (permitted, C already set) */
    bool     pr;                /* made in problem state */
    uint8_t  shift;             /* the page's size */
} tlb_entry;

struct ppc64_mmu {
    ppc64_slbe slb[UAM_PPC_SLB_MAX];
    tlb_entry  itlb[TLB_SETS], dtlb[TLB_SETS];
};

ppc64_mmu *ppc64_mmu_new(void)
{
    ppc64_mmu *m = calloc(1, sizeof(*m));
    if (m)
        ppc64_tlb_flush(m);
    return m;
}

/* The bits of a PTE's LP field that say the size 2^shift: those below the real page number. */
static uint8_t lp_mask(unsigned shift) { return (uint8_t)uam_mask(shift < 20 ? shift - 12 : 8); }

bool ppc64_config_ok(const uam_ppc_config *c)
{
    for (unsigned k = 0; k < UAM_ARRAY_LEN(c->large_pages); k++) {
        const unsigned p = c->large_pages[k];
        if (p ? p < 13 || p > 28 || (c->large_pte_lp[k] & ~lp_mask(p)) : c->large_pte_lp[k] != 0)
            return false;
        for (unsigned j = 0; p && j < k; j++)     /* an entry says one size */
            if (c->large_pages[j]
                && !((c->large_pte_lp[j] ^ c->large_pte_lp[k]) & lp_mask(p) & lp_mask(c->large_pages[j])))
                return false;
    }
    return c->slb_entries == 32 || c->slb_entries == 64;
}

void ppc64_tlb_flush(ppc64_mmu *m)
{
    for (unsigned i = 0; i < TLB_SETS; i++)
        m->itlb[i].vpage = m->dtlb[i].vpage = TLB_NONE;
}

void ppc64_slb_clear(ppc64_mmu *m)
{
    for (unsigned i = 0; i < UAM_PPC_SLB_MAX; i++)
        m->slb[i] = (ppc64_slbe){ 0, 0 };
}

/* The valid entry of ea's segment, or NULL. */
static const ppc64_slbe *slb_find(const ppc_state *s, uint64_t ea)
{
    const uint64_t want = (ea & SLB_ESID) | SLB_V;
    for (unsigned i = 0; i < s->cfg.slb_entries; i++)
        if (s->m64->slb[i].esid == want)
            return &s->m64->slb[i];
    return NULL;
}

/* Protection by PP and key: 0 none, 1 read only, 2 read/write. */
static unsigned access_of(unsigned pp, bool key)
{
    if (!key)
        return pp == 3 ? 1 : 2;
    return pp == 0 ? 0 : pp == 2 ? 2 : 1;
}

static bool pa_read64(uam_cpu *cpu, uint64_t pa, uint64_t *v)
{
    return uam_bus_read(cpu->bus, pa, 8, UAM_ACC_BE | UAM_ACC_PHYS | UAM_ACC_DEBUG, v) == UAM_OK;
}

/* Search the hashed page table for ea's page of 2^shift bytes in the segment `e`, whose PTEs
 * have `lp` in the size's bits of LP: true with the PTE's address and second doubleword. */
static inline __attribute__((always_inline)) bool   /* (for the hart's misses and the view each) */
pte_find(uam_cpu *cpu, const ppc64_slbe *e, uint64_t ea, unsigned shift,
         uint8_t lp, uint64_t *pte_pa, uint64_t *dw1)
{
    const uint64_t sdr1 = ppc_st(cpu)->s.sdr1;
    const unsigned size = (unsigned)(sdr1 & 31) > 28 ? 28 : (unsigned)(sdr1 & 31);   /* HTABSIZE */
    /* The AVPN: the VSID and the top five bits of the page index, of which a page above
     * 8 MiB has fewer (the others are not compared). */
    const uint64_t vpn = (e->vsid & SLB_VSID) | ((ea >> 23 & 31) << 7);
    const uint64_t avpn = shift <= 23 ? PTE0_AVPN : PTE0_AVPN & ~uam_mask(7 + shift - 23);
    const uint64_t mask = avpn | PTE0_L | PTE0_H | PTE0_V;
    const uint64_t size_bits = shift > 12 ? PTE1_LP(lp_mask(shift)) : 0;
    uint64_t hash = (e->vsid >> 12 & uam_mask(39)) ^ ((ea & uam_mask(28)) >> shift);
    for (unsigned h = 0; h < 2; h++, hash = ~hash & uam_mask(39)) {
        const uint64_t pteg = (sdr1 & UINT64_C(0x3FFFFFFFFFFC0000))
                            | (hash >> 11 & uam_mask(size)) << 18 | (hash & 0x7FF) << 7;
        const uint64_t want = (vpn & avpn) | (e->vsid & SLB_L ? PTE0_L : 0) | (h ? PTE0_H : 0) | PTE0_V;
        for (unsigned k = 0; k < 8; k++) {
            uint64_t dw0;
            if (!pa_read64(cpu, pteg + 16 * k, &dw0) || (dw0 & mask) != want)
                continue;
            if (!pa_read64(cpu, pteg + 16 * k + 8, dw1) || (*dw1 & size_bits) != PTE1_LP(lp))
                continue;
            *pte_pa = pteg + 16 * k;
            return true;
        }
    }
    return false;
}

/* Translate for a fetch or data access; `debug` has no side effects (no R/C update, no
 * software TLB) and the supervisor's view of protection. */
uam_status ppc64_translate(uam_cpu *cpu, uint64_t ea, bool fetch, bool store, bool debug,
                           uam_xlate *out)
{
    ppc_state *s = ppc_st(cpu);
    const uint64_t msr = s->s.msr;
    const bool pr = msr & MSR_PR;

    out->fixed = false;
    out->regs_only = false;
    ea = ppc_ea_val(s, ea);
    if (!(msr & (fetch ? MSR_IR : MSR_DR))) {
        out->paddr = ea & uam_mask(62);
        out->regs_only = true;
        return UAM_OK;
    }

    const uint64_t vpage = ea >> 12;
    tlb_entry *te = NULL;
    if (!debug) {
        te = &(fetch ? s->m64->itlb : s->m64->dtlb)[(vpage ^ vpage >> 8 ^ vpage >> 16) & (TLB_SETS - 1)];
        if (te->vpage == vpage && te->pr == pr && (!store || te->write_ok)) {
            out->paddr = te->ppage << 12 | (ea & 0xFFF);
            out->page_shift = te->shift;
            return UAM_OK;
        }
        cpu->isa_walks++;   /* statistics: the software TLB missed */
    }

    const ppc64_slbe *e = slb_find(s, ea);
    if (!e) {
        out->fault = PPC_XF_SEGMENT;
        return UAM_ERR_XLATE;
    }
    if (fetch && (e->vsid & SLB_N)) {
        out->fault = PPC_XF_NOEXEC;
        return UAM_ERR_XLATE;
    }
    const bool large = e->vsid & SLB_L;
    const unsigned shift = large ? s->cfg.large_pages[SLB_LP(e->vsid)] : 12;
    const uint8_t lp = large ? s->cfg.large_pte_lp[SLB_LP(e->vsid)] : 0;
    uint64_t pte_pa, dw1;
    if (!shift || !pte_find(cpu, e, ea, shift, lp, &pte_pa, &dw1)) {
        out->fault = PPC_XF_NOPTE;
        return UAM_ERR_XLATE;
    }
    if (fetch && (dw1 & (PTE1_N | PTE1_G))) {
        out->fault = PPC_XF_NOEXEC;
        return UAM_ERR_XLATE;
    }
    const unsigned acc = access_of(dw1 & 3, !debug && (e->vsid & (pr ? SLB_KP : SLB_KS)));
    if (acc == 0 || (store && acc != 2)) {
        out->fault = PPC_XF_PROT;
        return UAM_ERR_XLATE;
    }
    out->paddr = (dw1 & PTE1_RPN & ~uam_mask(shift)) | (ea & uam_mask(shift));
    out->page_shift = (uint8_t)shift;
    if (debug)
        return UAM_OK;

    /* Referenced, and changed on a store: the walk's write (UAM_ACC_WALK, as ppc_mmu.c's) of
     * the word that holds them. */
    const uint64_t n1 = dw1 | PTE1_R | (store ? PTE1_C : 0);
    if (n1 != dw1)
        uam_bus_write(cpu->bus, pte_pa + 12, 4, UAM_ACC_BE | UAM_ACC_PHYS | UAM_ACC_WALK, (uint32_t)n1);
    *te = (tlb_entry){ .vpage = vpage, .ppage = out->paddr >> 12, .write_ok = acc == 2 && (n1 & PTE1_C),
                       .pr = pr, .shift = (uint8_t)shift };
    return UAM_OK;
}

/* ppc_view (ppc_mmu.c) on the 64-bit descriptor: as with MSR[DR] and MSR[SF] set. */
uam_status ppc64_view(uam_cpu *cpu, uint64_t ea, bool store, bool pr, uam_xlate *out)
{
    const ppc_state *s = ppc_st(cpu);
    const ppc64_slbe *e = slb_find(s, ea);
    if (!e) {
        out->fault = PPC_XF_SEGMENT;
        return UAM_ERR_XLATE;
    }
    const bool large = e->vsid & SLB_L;
    const unsigned shift = large ? s->cfg.large_pages[SLB_LP(e->vsid)] : 12;
    const uint8_t lp = large ? s->cfg.large_pte_lp[SLB_LP(e->vsid)] : 0;
    uint64_t pte_pa, dw1;
    if (!shift || !pte_find(cpu, e, ea, shift, lp, &pte_pa, &dw1)) {
        out->fault = PPC_XF_NOPTE;
        return UAM_ERR_XLATE;
    }
    const unsigned acc = access_of(dw1 & 3, e->vsid & (pr ? SLB_KP : SLB_KS));
    if (acc == 0 || (store && acc != 2)) {
        out->fault = PPC_XF_PROT;
        return UAM_ERR_XLATE;
    }
    out->paddr = (dw1 & PTE1_RPN & ~uam_mask(shift)) | (ea & uam_mask(shift));
    out->page_shift = (uint8_t)shift;
    return UAM_OK;
}

/* ---- the instructions -------------------------------------------------------------- */

/* This hart's translations are gone. */
static void changed(uam_cpu *cpu)
{
    ppc64_tlb_flush(ppc_st(cpu)->m64);
    uam_cpu_xlate_changed(cpu);
}

/* `t` goes if its page, of the size it was made with, holds the 4 KiB page `vpage`. */
static void tlb_drop(tlb_entry *t, uint64_t vpage)
{
    if (t->vpage != TLB_NONE && (t->vpage ^ vpage) >> (t->shift - 12) == 0)
        t->vpage = TLB_NONE;
}

/*
 * tlbie's page on this hart. RB has the low 64 bits of the virtual address: of the VSID its
 * low 36, compared alone (another segment they also name loses a translation it had, no
 * more). A page's low bits may hold its size instead; any address in the page will do. The
 * instruction's own page size is not trusted: the core drops by the size each translation
 * was made with.
 */
void ppc64_tlb_flush_va(uam_cpu *cpu, uint64_t rb)
{
    const ppc_state *s = ppc_st(cpu);
    ppc64_mmu *m = s->m64;
    for (unsigned i = 0; i < s->cfg.slb_entries; i++) {
        const ppc64_slbe *e = &m->slb[i];
        if (!(e->esid & SLB_V) || ((e->vsid >> 12 ^ rb >> 28) & uam_mask(36)))
            continue;
        const uint64_t ea = (e->esid & SLB_ESID) | (rb & uam_mask(28) & ~uam_mask(12));
        for (unsigned k = 0; k < TLB_SETS; k++) {
            tlb_drop(&m->itlb[k], ea >> 12);
            tlb_drop(&m->dtlb[k], ea >> 12);
        }
        uam_cpu_xlate_changed_page(cpu, ea);
    }
}

/* slbmte RS,RB: the entry RB's low twelve bits name (as many of them as the SLB needs). */
uint64_t ppc64_helper_slbmte(void *env, uint64_t rs, uint64_t rb, uint64_t c, uam_status *st)
{
    (void)c; (void)st;
    uam_cpu *cpu = env;
    ppc_state *s = ppc_st(cpu);
    ppc64_slbe *e = &s->m64->slb[rb & (s->cfg.slb_entries - 1)];
    const ppc64_slbe n = { rb & (SLB_ESID | SLB_V), rs & SLB_RS };
    if (e->esid == n.esid && e->vsid == n.vsid)
        return 0;
    /* a translation may be lost: the replaced entry's, or another entry's for the segment */
    const bool lost = (e->esid & SLB_V) || ((n.esid & SLB_V) && slb_find(s, n.esid));
    *e = n;
    if (lost) {
        cpu->xlate_switches++;
        changed(cpu);
    }
    return 0;
}

/* slbmfev (esid 0) and slbmfee (1) RT,RB. */
uint64_t ppc64_helper_slbmf(void *env, uint64_t rb, uint64_t esid, uint64_t c, uam_status *st)
{
    (void)c; (void)st;
    const ppc_state *s = ppc_st(env);
    const ppc64_slbe *e = &s->m64->slb[rb & (s->cfg.slb_entries - 1)];
    return !(e->esid & SLB_V) ? 0 : esid ? e->esid : e->vsid;
}

/* slbie RB, slbia (every entry but entry 0), and tlbiel and tlbia: this hart's. */
uint64_t ppc64_helper_slbie(void *env, uint64_t rb, uint64_t what, uint64_t c, uam_status *st)
{
    (void)c; (void)st;
    uam_cpu *cpu = env;
    ppc_state *s = ppc_st(cpu);
    bool lost = what == PPC64_TLBIEL;
    for (unsigned i = what == PPC64_SLBIA; what != PPC64_TLBIEL && i < s->cfg.slb_entries; i++) {
        ppc64_slbe *e = &s->m64->slb[i];
        if (!(e->esid & SLB_V) || (what == PPC64_SLBIE && (e->esid ^ rb) & SLB_ESID))
            continue;
        *e = (ppc64_slbe){ 0, 0 };
        lost = true;
    }
    if (what != PPC64_TLBIEL)
        cpu->xlate_switches += lost;
    if (lost)
        changed(cpu);
    return 0;
}

/* ---- the record and the dump --------------------------------------------------------- */

void ppc64_mmu_save(const ppc_state *s, uam_state_writer *w)
{
    for (unsigned i = 0; i < s->cfg.slb_entries; i++) {
        uam_state_put_u64(w, s->m64->slb[i].esid);
        uam_state_put_u64(w, s->m64->slb[i].vsid);
    }
}

void ppc64_mmu_restore(ppc_state *s, uam_state_reader *r)
{
    for (unsigned i = 0; i < s->cfg.slb_entries; i++) {
        s->m64->slb[i].esid = uam_state_get_u64(r) & (SLB_ESID | SLB_V);
        s->m64->slb[i].vsid = uam_state_get_u64(r) & SLB_RS;
    }
}

void ppc64_mmu_dump(const ppc_state *s, FILE *out)
{
    for (unsigned i = 0; i < s->cfg.slb_entries; i++)
        if (s->m64->slb[i].esid & SLB_V)
            fprintf(out, "slb%-2u=%016llx %016llx\n", i, (unsigned long long)s->m64->slb[i].esid,
                    (unsigned long long)s->m64->slb[i].vsid);
}
