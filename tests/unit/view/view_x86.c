/* view_x86.c - test_dma_view on x86-64: 32-bit, PAE and 4-level paging, pages of every size,
 * the permissions of every level, CR0.WP, addresses that are not canonical. */
#include "view.h"
#include "uam/isa/x86.h"

#include "../../../isa/x86/x86.h"

#define ROOT VIEW_TABLES
#define PDPT (ROOT + 0x1000)
#define PD   (ROOT + 0x2000)
#define PT   (ROOT + 0x4000)
#define FIRST 0x10000000u    /* 16 MiB tried from here, in eight tables' reach */

static enum { P32, PAE, LONG } paging;

static void setup(uam_cpu *cpu, const view_isa *v)
{
    x86_state *s = x86_st(cpu);
    paging = v == &view_x86_32 ? P32 : v == &view_x86_pae ? PAE : LONG;
    view_put(cpu, VIEW_CODE + 2, 2, 0xFCEB);   /* jmp back */
    if (paging == P32) {
        view_put(cpu, ROOT, 4, PT | 7);
        view_put(cpu, PT + 4, 4, VIEW_CODE | 7);
    } else {
        view_put(cpu, ROOT, 8, PDPT | 7);
        view_put(cpu, paging == LONG ? PDPT : ROOT, 8, PD | (paging == LONG ? 7 : 1));
        view_put(cpu, PD, 8, PT | 7);
        view_put(cpu, PT + 8, 8, VIEW_CODE | 7);
    }
    s->cr3 = ROOT;
    s->cr4 = paging == P32 ? CR4_PSE : CR4_PAE | CR4_PGE;
    s->efer = EFER_NXE | (paging == LONG ? EFER_LME | EFER_LMA : 0);
    s->cr0 = CR0_PE | CR0_PG;
}

static uint64_t flags(bool xd)
{
    return (view_chance(8) ? 0 : 1) | (view_chance(4) ? 0 : 2) | (view_chance(4) ? 0 : 4)
         | (view_chance(3) ? 0x100 : 0) | (xd && view_chance(4) ? UINT64_C(1) << 63 : 0);
}

static void tables(uam_cpu *cpu)
{
    const unsigned big = paging == P32 ? 22 : 21, size = paging == P32 ? 4 : 8, n = paging == P32 ? 1024 : 512;
    for (unsigned k = 0; k < 8; k++) {
        const uint64_t pt = PT + 0x1000 * (k + 1), dir = (paging == P32 ? ROOT : PD) + (FIRST >> big) * size;
        const bool xd = paging != P32;
        view_put(cpu, dir + k * size, size, view_chance(3) ? view_frame(big) | flags(xd) | 0x80 : pt | flags(xd));
        for (unsigned i = 0; i < n; i++)
            view_put(cpu, pt + i * size, size, view_frame(12) | flags(xd));
    }
    if (paging == LONG)   /* and 1 GiB, of which the RAM is the start */
        view_put(cpu, PDPT + 8, 8, flags(true) | 0x80);
}

static void shuffle(uam_cpu *cpu)
{
    x86_state *s = x86_st(cpu);
    tables(cpu);
    s->cr0 = CR0_PE | CR0_PG | (view_chance(2) ? CR0_WP : 0);
    x86_tlb_flush(cpu);
    uam_cpu_xlate_changed(cpu);
}

/* (with 4 levels one in six is an address that would be mapped, were it canonical) */
static uint64_t pick_low(void)
{
    if (paging == LONG && view_chance(8))
        return 0x40000000u + VIEW_DATA + view_rnd(0x100000) * 4;
    return FIRST + view_rnd(0x400000) * 4;
}
static uint64_t pick(void)
{
    const uint64_t va = pick_low();
    return paging == LONG && view_chance(6) ? va | (uint64_t)(1 + view_rnd(0xFFFF)) << 48 : va;
}

static void to_level(uam_cpu *cpu, unsigned cpl)
{
    const uint16_t dpl = (uint16_t)(cpl << 5 | SEGA_P | SEGA_S | SEGA_G);
    for (unsigned sg = 0; sg < 6; sg++)
        x86_seg_set(cpu, sg, (uint16_t)(8 * (sg + 1) | cpl), 0, 0xFFFFFFFFu,
                    sg == X86_SEG_CS ? dpl | 0xB | (paging == LONG ? SEGA_L : SEGA_DB) : dpl | 0x3 | SEGA_DB);
    x86_update_priv(cpu);
}
static void enter(uam_cpu *cpu, unsigned priv, bool store, uint64_t va, uint32_t value)
{
    to_level(cpu, priv & UAM_DMA_VIEW_USER ? 3 : 0);
    view_put(cpu, VIEW_CODE, 2, store ? 0x0789 : 0x078B);   /* mov [rdi],eax and eax,[rdi] */
    x86_set_gpr(cpu, 0, value);
    x86_set_gpr(cpu, 7, va);
}
static void elsewhere(uam_cpu *cpu, unsigned priv) { to_level(cpu, priv & UAM_DMA_VIEW_USER ? 0 : 3); }
static uint32_t loaded(uam_cpu *cpu) { return (uint32_t)x86_gpr(cpu, 0); }

#define X86(n) .name = n, .isa = &uam_isa_x86_64, .privs = { UAM_DMA_VIEW_SUPERVISOR, UAM_DMA_VIEW_USER },     \
    .n_privs = 2, .setup = setup, .shuffle = shuffle, .edit = tables, .pick = pick, .enter = enter,             \
    .elsewhere = elsewhere, .loaded = loaded
const view_isa view_x86_32 = { X86("x86, 32-bit paging") };
const view_isa view_x86_pae = { X86("x86, PAE") };
const view_isa view_x86_64 = { X86("x86, 4 levels") };
const view_isa view_x86_64_kept = { X86("x86, 4 levels, kept"), .kept = true };
