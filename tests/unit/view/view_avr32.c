/* view_avr32.c - test_dma_view on AVR32: B's segments and TLB (pages from 1 KiB), A's memory
 * protection unit, whose rights change inside a page. */
#include "view.h"
#include "uam/isa/avr32.h"

#include "../../../isa/avr32/avr32.h"

static void prepare_a(uam_machine *m)
{
    if (uam_avr32_configure(uam_machine_hart(m, 0), &uam_avr32a_ref) != UAM_OK)
        exit(1);
}
static void prepare_b(uam_machine *m)
{
    if (uam_avr32_configure(uam_machine_hart(m, 0), &uam_avr32b_ref) != UAM_OK)
        exit(1);
}

static void setup(uam_cpu *cpu, const view_isa *v)
{
    (void)v;
    view_put(cpu, VIEW_CODE + 2, 2, 0xCFFB);   /* rjmp back */
}

static void shuffle_b(uam_cpu *cpu)
{
    avr32_state *s = a32_st(cpu);
    s->mmucr = view_chance(8) ? 1u << 4 : 1u << 4 | 1;      /* S, E */
    s->tlbehi = view_rnd(3);
    s->itlb[0] = (avr32_tlb_entry){ .hi = VIEW_CODE | 1u << 9, .lo = VIEW_CODE | 1u << 8 | 7u << 4 | 1u << 2 };
    for (unsigned i = 0; i < s->cfg.mmu_entries; i++) {     /* an entry each 1 MiB, or some KiB */
        static const unsigned shifts[4] = { 10, 12, 16, 20 };
        const unsigned sz = i < 24 ? view_rnd(2) : view_rnd(4);
        const uint32_t va = i < 24 ? 0x00400000u + i * 0x1000 + (sz ? 0 : view_rnd(4) << 10) : (i & 1 ? 0xC0000000u : 0x01000000u) + (i << 20);
        s->dtlb[i] = (avr32_tlb_entry){
            .hi = va | (view_chance(8) ? 0 : 1u << 9) | view_rnd(3),
            .lo = view_frame(shifts[sz]) | (view_chance(2) ? 1u << 8 : 0) | view_rnd(8) << 4 | sz << 2 | view_rnd(2) << 1 };
        if (i < 24 && !sz && view_chance(2))                /* two pages of 1 KiB in one of 4 */
            s->dtlb[i].hi ^= 0x400;
    }
    uam_cpu_xlate_changed(cpu);
}
static uint64_t pick_b(void)
{
    switch (view_rnd(6)) {
    case 0:  return 0x80000000u + VIEW_DATA + view_rnd(0x100000) * 4;
    case 1:  return 0x01000000u + (24 + view_rnd(8)) * UINT64_C(0x100000) + view_rnd(0x40000) * 4;
    case 2:  return 0xC0000000u + (24 + view_rnd(8)) * UINT64_C(0x100000) + view_rnd(0x40000) * 4;
    default: return 0x00400000u + view_rnd(0x6000) * 4;
    }
}

static void shuffle_a(uam_cpu *cpu)
{
    avr32_state *s = a32_st(cpu);
    s->mpucr = view_chance(8) ? 0 : 1;
    s->mpuapra = (view_rnd(1u << 31) & ~0xFu) | (view_chance(2) ? 0x03030300u : 0);
    s->mpuaprb = view_rnd(1u << 31) & ~0xFu;
    s->mpuapra |= 7;                                        /* region 0, the code: anything goes */
    s->mpuaprb |= 7;
    s->mpuar[0] = 0 | 19u << 1 | 1;                         /* 1 MiB */
    for (unsigned i = 1; i < 8; i++) {
        const unsigned log = view_chance(3) ? 12 + view_rnd(6) : 17;
        s->mpuar[i] = VIEW_DATA + (i << 18) + (view_rnd(1u << (18 - log)) << log) + ((log - 1) << 1) + !view_chance(8);
        s->mpupsr[i] = view_rnd(0x10000);
    }
    uam_cpu_xlate_changed(cpu);
}
static uint64_t pick_a(void) { return VIEW_DATA + ((1 + view_rnd(7)) << 18) + view_rnd(0x10000) * 4; }

static void to_mode(uam_cpu *cpu, unsigned mode)
{
    avr32_sr_write(cpu, (avr32_sr_read(cpu) & ~(7u << 22)) | mode << 22);
}
static void enter(uam_cpu *cpu, unsigned priv, bool store, uint64_t va, uint32_t value)
{
    to_mode(cpu, priv & UAM_DMA_VIEW_USER ? A32_MODE_APP : 1);
    view_put(cpu, VIEW_CODE, 2, store ? 0x9308 : 0x7208);   /* st.w r9[0],r8; ld.w r8,r9[0] */
    uam_cpu_reg_write(cpu, A32_REG_OFF(8), 32, value);
    uam_cpu_reg_write(cpu, A32_REG_OFF(9), 32, va);
}
static void elsewhere(uam_cpu *cpu, unsigned priv)
{
    to_mode(cpu, priv & UAM_DMA_VIEW_USER ? A32_MODE_EX : A32_MODE_APP);
}
static uint32_t loaded(uam_cpu *cpu) { return (uint32_t)uam_cpu_reg_read(cpu, A32_REG_OFF(8), 32); }

#define HART .isa = &uam_isa_avr32, .privs = { UAM_DMA_VIEW_SUPERVISOR, UAM_DMA_VIEW_USER }, .n_privs = 2,      \
    .setup = setup, .enter = enter, .elsewhere = elsewhere, .loaded = loaded
const view_isa view_avr32a = { .name = "avr32a", HART, .prepare = prepare_a, .shuffle = shuffle_a, .pick = pick_a };
const view_isa view_avr32b = { .name = "avr32b", HART, .prepare = prepare_b, .shuffle = shuffle_b, .pick = pick_b };
