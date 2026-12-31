/* view_mips.c - test_dma_view on MIPS32: the joint TLB (pages of 4 KiB to 1 MiB, address space
 * numbers, invalid and clean pages) and the segments, and a core with the fixed map. */
#include "view.h"
#include "uam/isa/mips32.h"

#include "../../../isa/mips32/mips.h"

/* The code runs in kuseg, in either mode: at VIEW_CODE, whose page the TLB's entry 0 maps to
 * itself, or which the fixed map has at + 0x40000000. */
static void prepare_fixed(uam_machine *m)
{
    if (uam_mips_configure(uam_machine_hart(m, 0), &uam_mips_m16_ref) != UAM_OK
        || uam_space_map_ram(uam_machine_space(m), "ram-kuseg", 0x40000000u, VIEW_RAM) != UAM_OK)
        exit(1);
}
static bool fixed(uam_cpu *cpu) { return !mips_st(cpu)->cfg.tlb_entries; }

static void setup(uam_cpu *cpu, const view_isa *v)
{
    (void)v;
    mips_state *s = mips_st(cpu);
    if (fixed(cpu)) {
        for (uint32_t pa = VIEW_DATA; pa < VIEW_RAM; pa += 4)
            view_put(cpu, 0x40000000u + pa, 4, view_word(0x40000000u + pa));
    } else {
        s->c.tlb[0] = (mips_tlb_entry){ .vpn2 = 0, .g = true, .lo = { 0x7, 1u << 6 | 0x7 } };
    }
    const uint64_t code = VIEW_CODE + (fixed(cpu) ? 0x40000000u : 0);
    view_put(cpu, code + 4, 4, 0x1000FFFEu);   /* b back; nop */
    view_put(cpu, code + 8, 4, 0);
}

static void shuffle(uam_cpu *cpu)
{
    mips_state *s = mips_st(cpu);
    if (fixed(cpu))
        return;
    s->c.entryhi = view_rnd(3);
    for (unsigned i = 1; i < s->cfg.tlb_entries; i++) {
        const unsigned shift = 12 + 2 * view_rnd(5);
        const uint32_t pair = 2u << shift;
        const uint32_t seg = view_chance(3) ? 0xC0000000u : view_chance(3) ? 0xE0000000u : 0x00400000u;
        mips_tlb_entry *e = &s->c.tlb[i];
        *e = (mips_tlb_entry){ .vpn2 = (seg + view_rnd(0x400000u)) & ~(pair - 1), .mask = (pair - 1) & ~0x1FFFu,
                               .asid = (uint8_t)view_rnd(3), .g = view_chance(3) };
        for (unsigned k = 0; k < 2; k++)
            e->lo[k] = view_frame(shift) >> 6 | (view_chance(4) ? 0 : 2) | (view_chance(3) ? 0 : 4);
    }
    uam_cpu_xlate_changed(cpu);
}

static uint64_t pick(void)
{
    switch (view_rnd(8)) {
    case 0:  return 0x80000000u + VIEW_DATA + view_rnd(0x100000) * 4;
    case 1:  return 0xA0000000u + VIEW_DATA + view_rnd(0x100000) * 4;
    case 2:  return 0xE0000000u + view_rnd(0x100000) * 4;
    case 3:
    case 4:  return 0xC0000000u + view_rnd(0x100000) * 4;
    default: return VIEW_DATA + view_rnd(0x100000) * 4;
    }
}

static void to_status(uam_cpu *cpu, uint32_t set)
{
    mips_state *s = mips_st(cpu);
    s->c.status = (s->c.status & ~(ST_ERL | ST_EXL | ST_IE | ST_KSU_MASK)) | set;
    cpu->isa->regs_written(cpu);
}
static void enter(uam_cpu *cpu, unsigned priv, bool store, uint64_t va, uint32_t value)
{
    to_status(cpu, priv & UAM_DMA_VIEW_USER ? 2u << ST_KSU_SHIFT : 0);
    view_put(cpu, VIEW_CODE + (fixed(cpu) ? 0x40000000u : 0), 4, store ? 0xAD490000u : 0x8D490000u);   /* sw, lw t1,0(t2) */
    uam_cpu_reg_write(cpu, MIPS_REG_OFF(9), 32, value);
    uam_cpu_reg_write(cpu, MIPS_REG_OFF(10), 32, va);
}
static void elsewhere(uam_cpu *cpu, unsigned priv)
{
    static const uint32_t in[] = { ST_ERL, ST_EXL, ST_ERL | 2u << ST_KSU_SHIFT };
    to_status(cpu, view_chance(3) ? (priv & UAM_DMA_VIEW_USER ? 0 : 2u << ST_KSU_SHIFT) : in[view_rnd(3)]);
}
static uint32_t loaded(uam_cpu *cpu) { return (uint32_t)uam_cpu_reg_read(cpu, MIPS_REG_OFF(9), 32); }

#define MIPS(n) .name = n, .isa = &uam_isa_mips32, .privs = { UAM_DMA_VIEW_SUPERVISOR, UAM_DMA_VIEW_USER },   \
    .n_privs = 2, .setup = setup, .shuffle = shuffle, .pick = pick, .enter = enter, .elsewhere = elsewhere,    \
    .loaded = loaded
const view_isa view_mips = { MIPS("mips32") };
const view_isa view_mips_kept = { MIPS("mips32, kept"), .kept = true };
const view_isa view_mips_fixed = { MIPS("mips32, fixed map"), .prepare = prepare_fixed };
