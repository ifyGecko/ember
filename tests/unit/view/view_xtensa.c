/* view_xtensa.c - test_dma_view on Xtensa: the region protection option's attributes. */
#include "view.h"
#include "uam/isa/xtensa.h"

#include "../../../isa/xtensa/xtensa.h"

static void prepare(uam_machine *m)
{
    if (uam_xtensa_configure(uam_machine_hart(m, 0), &uam_xtensa_lx6) != UAM_OK
        || uam_space_map_ram(uam_machine_space(m), "ram2", 0x40000000u, VIEW_RAM) != UAM_OK)
        exit(1);
}
static void setup(uam_cpu *cpu, const view_isa *v)
{
    (void)v;
    for (uint32_t pa = 0x40000000u + VIEW_DATA; pa < 0x40000000u + VIEW_RAM; pa += 4)
        view_put(cpu, pa, 4, view_word(pa));
    view_put(cpu, VIEW_CODE + 2, 1, 0x86);   /* j back */
    view_put(cpu, VIEW_CODE + 3, 1, 0xFE);
    view_put(cpu, VIEW_CODE + 4, 1, 0xFF);
}
static void shuffle(uam_cpu *cpu)
{
    xt_state *s = xt_st(cpu);
    s->itlb[0] = 1;
    s->dtlb[0] = (uint8_t)view_rnd(16);
    s->dtlb[2] = (uint8_t)view_rnd(16);
    uam_cpu_xlate_changed(cpu);
}
static uint64_t pick(void) { return (view_chance(2) ? 0x40000000u : 0) + VIEW_DATA + view_rnd(0x100000) * 4; }
static void enter(uam_cpu *cpu, unsigned priv, bool store, uint64_t va, uint32_t value)
{
    (void)priv;
    view_put(cpu, VIEW_CODE, 1, store ? 0x29 : 0x28);   /* s32i.n, l32i.n a2,a3,0 */
    view_put(cpu, VIEW_CODE + 1, 1, 0x03);
    uam_hart_reg_write(uam_cpu_hart(cpu), "a2", value);
    uam_hart_reg_write(uam_cpu_hart(cpu), "a3", va);
}
static void elsewhere(uam_cpu *cpu, unsigned priv) { (void)cpu; (void)priv; }
static uint32_t loaded(uam_cpu *cpu)
{
    uint64_t v = 0;
    uam_hart_reg_read(uam_cpu_hart(cpu), "a2", &v);
    return (uint32_t)v;
}
const view_isa view_xtensa = {
    .name = "xtensa", .isa = &uam_isa_xtensa, .privs = { UAM_DMA_VIEW_SUPERVISOR }, .n_privs = 1, .prepare = prepare,
    .setup = setup, .shuffle = shuffle, .pick = pick, .enter = enter, .elsewhere = elsewhere, .loaded = loaded,
};
