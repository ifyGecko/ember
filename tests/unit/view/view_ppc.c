/* view_ppc.c - test_dma_view on PowerPC: the classic BATs, segments and hashed table, Book E's
 * TLB in both address spaces, and the 64-bit descriptor's SLB and table. */
#include "view.h"
#include "uam/isa/ppc.h"

#include "../../../isa/ppc32/ppc.h"

#define HTAB VIEW_TABLES                  /* 64 KiB, the 64-bit one 256 KiB at 0x200000 */
#define HTAB64 0x200000u

static void setup(uam_cpu *cpu, const view_isa *v)
{
    (void)v;
    view_put(cpu, VIEW_CODE + 4, 4, 0x4BFFFFFCu);   /* b back */
}

/* The hart's own translations dropped, as the invalidations software owes would. */
static void told(uam_cpu *cpu)
{
    ppc_tlb_flush(ppc_st(cpu));
    uam_cpu_xlate_changed(cpu);
}

/* ---- classic: 0x40000000 (segment 4, pages), 0x50000000 (pages and BATs), 0x60000000 */

static uint32_t vsid[16];

static void pages32(uam_cpu *cpu)
{
    for (uint32_t pa = HTAB; pa < HTAB + 0x10000; pa += 8)
        view_put(cpu, pa, 8, 0);
    for (unsigned sg = 4; sg < 7; sg++)
        for (uint32_t pi = 0; pi < 32; pi++) {
            if (view_chance(4))
                continue;
            const uint32_t hash = (vsid[sg] & 0x7FFFF) ^ pi, h = view_rnd(2);
            const uint32_t pteg = HTAB + (((h ? ~hash : hash) & 0x3FF) << 6);
            for (unsigned k = view_rnd(4); k < 8; k++) {
                if (view_get(cpu, pteg + 8 * k, 4))
                    continue;
                view_put(cpu, pteg + 8 * k, 4, 0x80000000u | vsid[sg] << 7 | h << 6 | pi >> 10);
                view_put(cpu, pteg + 8 * k + 4, 4, view_frame(12) | view_rnd(4) | view_rnd(4) << 7);
                break;
            }
        }
}

static void shuffle32(uam_cpu *cpu)
{
    ppc_state *s = ppc_st(cpu);
    s->s.sdr1 = HTAB;
    for (unsigned sg = 4; sg < 7; sg++) {
        vsid[sg] = view_rnd(1u << 24);
        s->s.sr[sg] = view_chance(12) ? 0x80000000u : vsid[sg] | view_rnd(4) << 29;
    }
    for (unsigned n = 0; n < 4; n++) {   /* 128 KiB or 256 KiB, for either state or both */
        const uint32_t bl = view_rnd(2);
        s->s.dbat[n][0] = (view_chance(2) ? 0x50000000u : 0x60000000u) + (n * 2 << 17) + (bl << 2) + view_rnd(4);
        s->s.dbat[n][1] = view_frame(18) | view_rnd(4);
    }
    pages32(cpu);
    told(cpu);
}

static uint64_t pick32(void)
{
    const uint32_t sg = 4 + view_rnd(3);
    return sg << 28 | (view_chance(2) ? view_rnd(33u << 10) : view_rnd(0x48000)) * 4;
}

/* ---- Book E: both address spaces, three processes, 4 KiB to 1 MiB ---- */

static void prepare_booke(uam_machine *m)
{
    if (uam_ppc_configure(uam_machine_hart(m, 0), &uam_ppc_booke_ref) != UAM_OK)
        exit(1);
}
static void setup_booke(uam_cpu *cpu, const view_isa *v)
{
    setup(cpu, v);
    const uam_ppc_tlbe code = { .valid = true, .size_log2 = 12, .epn = VIEW_CODE, .rpn = VIEW_CODE, .perm = 0x3F };
    if (uam_ppc_tlb_write(uam_cpu_hart(cpu), 1, 1, &code) != UAM_OK)
        exit(1);
}
static void shuffle_booke(uam_cpu *cpu)
{
    uam_hart *h = uam_cpu_hart(cpu);
    ppc_st(cpu)->bk.pid[0] = view_rnd(3);
    for (unsigned k = 2; k < 16; k++) {
        const unsigned shift = 12 + 2 * view_rnd(5);
        const uam_ppc_tlbe e = { .valid = !view_chance(8), .ts = (uint8_t)view_rnd(2), .size_log2 = (uint8_t)shift,
                                 .tid = view_chance(2) ? 0 : view_rnd(3), .epn = 0x40000000u | view_rnd(4) << 20 >> shift << shift,
                                 .rpn = view_frame(shift), .perm = view_chance(2) ? 0x3F : (uint8_t)view_rnd(64) };
        uam_ppc_tlb_write(h, 1, k, &e);
    }
    for (unsigned k = 0; k < 64; k++) {
        const unsigned set = view_rnd(128);
        const uam_ppc_tlbe e = { .valid = !view_chance(8), .ts = (uint8_t)view_rnd(2), .size_log2 = 12,
                                 .tid = view_chance(2) ? 0 : view_rnd(3), .epn = 0x40000000u | set << 12, .rpn = view_frame(12),
                                 .perm = view_chance(2) ? 0x3F : (uint8_t)view_rnd(64) };
        uam_ppc_tlb_write(h, 0, set * 4 + view_rnd(4), &e);
    }
}
static uint64_t pick_booke(void) { return 0x40000000u + (view_chance(4) ? view_rnd(0x400000) : view_rnd(0x20000)) * 4; }

/* ---- 64-bit: segments of 4 KiB and 16 MiB pages at four high addresses ---- */

static const uint64_t segs[4] = { UINT64_C(0x40000000), UINT64_C(0x123450000000), UINT64_C(0xC000000000000000),
                                  UINT64_C(0xFEDCBA9870000000) };
static uint64_t vsid64[4];
static bool large[4];

static void pages64(uam_cpu *cpu)
{
    for (uint32_t pa = HTAB64; pa < HTAB64 + 0x40000; pa += 8)
        view_put(cpu, pa, 8, 0);
    for (unsigned g = 0; g < 4; g++)
        for (uint32_t pi = 0; pi < (large[g] ? 2 : 32); pi++) {
            if (view_chance(4))
                continue;
            const uint64_t hash = (vsid64[g] & uam_mask(39)) ^ pi, h = view_rnd(2);
            const uint64_t pteg = HTAB64 + (((h ? ~hash : hash) & 0x7FF) << 7);
            const uint64_t ea = (uint64_t)pi << (large[g] ? 24 : 12);
            for (unsigned k = view_rnd(4); k < 8; k++) {
                if (view_get(cpu, pteg + 16 * k, 8))
                    continue;
                view_put(cpu, pteg + 16 * k, 8,
                         (vsid64[g] << 12 | (ea >> 23 & 31) << 7) | (large[g] ? 4 : 0) | h << 1 | 1);
                view_put(cpu, pteg + 16 * k + 8, 8, view_frame(large[g] ? 24 : 12) | view_rnd(4) | view_rnd(4) << 7);
                break;
            }
        }
}
static void shuffle64(uam_cpu *cpu)
{
    uam_status st = UAM_OK;
    ppc_st(cpu)->s.sdr1 = HTAB64;
    for (unsigned g = 0; g < 4; g++) {
        vsid64[g] = (uint64_t)view_rnd(1u << 31) << 21 | view_rnd(1u << 21);
        large[g] = view_chance(3);
        ppc64_helper_slbmte(cpu, vsid64[g] << 12 | view_rnd(4) << 10 | (large[g] ? 0x100 : 0),
                            segs[g] | (view_chance(8) ? 0 : 1u << 27) | g, 0, &st);
    }
    pages64(cpu);
    told(cpu);
}
static uint64_t pick64(void)
{
    const unsigned g = view_rnd(4);
    return segs[g] | (large[g] ? view_rnd(0x900000) : view_rnd(33u << 10)) * 4;
}

/* ---- the hart ---- */

static void to_msr(uam_cpu *cpu, uint64_t v) { ppc_msr_write(cpu, v | MSR_ME | (ppc_is64(ppc_st(cpu)) ? MSR_SF : 0)); }
static void enter(uam_cpu *cpu, unsigned priv, bool store, uint64_t va, uint32_t value)
{
    const bool booke = ppc_booke(ppc_st(cpu)), wide = ppc_is64(ppc_st(cpu));
    to_msr(cpu, (priv & UAM_DMA_VIEW_USER ? MSR_PR : 0) | (!booke ? MSR_DR : priv & UAM_PPC_VIEW_DS ? MSR_DS : 0));
    view_put(cpu, VIEW_CODE, 4, store ? 0x90640000u : 0x80640000u);   /* stw, lwz r3,0(r4) */
    uam_cpu_reg_write(cpu, wide ? PPC64_GPR_OFF(3) : PPC_GPR_OFF(3), wide ? 64 : 32, value);
    uam_cpu_reg_write(cpu, wide ? PPC64_GPR_OFF(4) : PPC_GPR_OFF(4), wide ? 64 : 32, va);
}
static void elsewhere(uam_cpu *cpu, unsigned priv)
{
    const uint64_t other = priv & UAM_DMA_VIEW_USER ? 0 : MSR_PR;
    ppc_msr_write(cpu, MSR_ME | (view_chance(2) ? other : other ^ MSR_PR) | (view_chance(2) ? MSR_DR : 0)
                       | (ppc_is64(ppc_st(cpu)) && view_chance(2) ? MSR_SF : 0));
}
static uint32_t loaded(uam_cpu *cpu)
{
    return (uint32_t)(ppc_is64(ppc_st(cpu)) ? uam_cpu_reg_read(cpu, PPC64_GPR_OFF(3), 64)
                                            : uam_cpu_reg_read(cpu, PPC_GPR_OFF(3), 32));
}

#define HART .enter = enter, .elsewhere = elsewhere, .loaded = loaded
#define BOTH .privs = { UAM_DMA_VIEW_SUPERVISOR, UAM_DMA_VIEW_USER }, .n_privs = 2
#define CLASSIC .isa = &uam_isa_ppc32, BOTH, .setup = setup, .shuffle = shuffle32, .edit = pages32, .pick = pick32, HART
const view_isa view_ppc = { .name = "ppc32", CLASSIC };
const view_isa view_ppc_kept = { .name = "ppc32, kept", CLASSIC, .kept = true };
const view_isa view_ppc_booke = {
    .name = "ppc32, Book E", .isa = &uam_isa_ppc32,
    .privs = { UAM_DMA_VIEW_SUPERVISOR, UAM_DMA_VIEW_USER, UAM_PPC_VIEW_DS, UAM_PPC_VIEW_DS | UAM_DMA_VIEW_USER },
    .n_privs = 4, .prepare = prepare_booke, .setup = setup_booke, .shuffle = shuffle_booke, .pick = pick_booke, HART,
};
const view_isa view_ppc64 = {
    .name = "ppc64", .isa = &uam_isa_ppc64, BOTH, .setup = setup, .shuffle = shuffle64, .edit = pages64,
    .pick = pick64, HART,
};
