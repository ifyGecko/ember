/* view_arm.c - test_dma_view on ARMv7-A: sections, supersections, large and small pages in two
 * tables, every AP, the domains, TEX remap's access flag. */
#include "view.h"
#include "uam/isa/arm.h"

#include "../../../isa/arm/arm.h"

#define L1  VIEW_TABLES                  /* TTBR0 and, at + 0x4000, TTBR1 */
#define L2  (VIEW_TABLES + 0x10000u)     /* 1 KiB each */
#define FIRST 0x400u                     /* the megabytes tried: 0x40000000, 0xC0000000 */

static void setup(uam_cpu *cpu, const view_isa *v)
{
    (void)v;
    view_put(cpu, VIEW_CODE + 4, 4, 0xEAFFFFFDu);   /* b back */
    for (unsigned t = 0; t < 2; t++)                /* the code: domain 15, a manager's */
        view_put(cpu, L1 + t * 0x4000, 4, 15u << 5 | 3u << 10 | 2);
}

static void write_tables(uam_cpu *cpu)
{
    for (unsigned k = 0; k < 32; k++) {
        const uint32_t mb = k < 16 ? FIRST + k : 0xC00u + k - 16, l2 = L2 + k * 0x400;
        const uint32_t ap = view_rnd(4) << 10 | view_rnd(2) << 15, dom = view_rnd(4) << 5;
        uint32_t d;
        switch (view_rnd(6)) {
        case 0: d = 0; break;
        case 1: d = view_frame(20) | ap | dom | 2; break;
        case 2: d = 0x01000000u | ap | 1u << 18 | 2; break;   /* (its 16 are not made alike) */
        default: d = l2 | dom | 1; break;
        }
        view_put(cpu, L1 + (k < 16 ? 0 : 0x4000) + mb * 4, 4, d);
        if (k >= 16)   /* the first table has it too, where TTBCR.N is 0 */
            view_put(cpu, L1 + mb * 4, 4, view_chance(2) ? d : 0);
        for (unsigned i = 0; i < 256; ) {
            const uint32_t pap = view_rnd(4) << 4 | view_rnd(2) << 9;
            const uint32_t large = view_frame(16) | pap | 1, small = view_frame(12) | pap | 2;
            const unsigned what = view_rnd(4), n = what == 1 ? 16 : 1;
            if (i % n)
                continue;
            for (unsigned j = 0; j < n; j++, i++)
                view_put(cpu, l2 + i * 4, 4, !what ? 0 : what == 1 ? large : small);
        }
    }
}

static void shuffle(uam_cpu *cpu)
{
    arm_sys *s = &arm_st(cpu)->s;
    write_tables(cpu);
    s->sctlr = (s->sctlr & ~(SCTLR_M | SCTLR_AFE)) | (view_chance(12) ? 0 : SCTLR_M) | (view_chance(3) ? SCTLR_AFE : 0);
    s->ttbr0 = L1;
    s->ttbr1 = L1 + 0x4000;
    s->ttbcr = view_rnd(2) | (view_chance(6) ? 1u << 5 : 0);   /* N = 1: TTBR1 from 0x80000000 */
    s->dacr = 3u << 30 | view_rnd(256);
    uam_cpu_xlate_changed(cpu);
}

static uint64_t pick(void)
{
    return (view_chance(2) ? FIRST : 0xC00u) * UINT64_C(0x100000) + view_rnd(16u << 18) * 4;
}

static void to_mode(uam_cpu *cpu, bool user, uint32_t more)
{
    cpu->isa->gdb->write_reg(cpu, 16, (user ? 0x10u : more ? 0x12u : 0x13u) | more | 0xC0);
}
static void enter(uam_cpu *cpu, unsigned priv, bool store, uint64_t va, uint32_t value)
{
    to_mode(cpu, priv & UAM_DMA_VIEW_USER, 0);
    view_put(cpu, VIEW_CODE, 4, store ? 0xE5821000u : 0xE5921000u);   /* str, ldr r1,[r2] */
    uam_cpu_reg_write(cpu, ARM_REG_OFF(1), 32, value);
    uam_cpu_reg_write(cpu, ARM_REG_OFF(2), 32, va);
}
static void elsewhere(uam_cpu *cpu, unsigned priv) { to_mode(cpu, !(priv & UAM_DMA_VIEW_USER), 0); }
static uint32_t loaded(uam_cpu *cpu) { return (uint32_t)uam_cpu_reg_read(cpu, ARM_REG_OFF(1), 32); }

const view_isa view_arm = {
    .name = "arm", .isa = &uam_isa_arm, .privs = { UAM_DMA_VIEW_SUPERVISOR, UAM_DMA_VIEW_USER }, .n_privs = 2,
    .setup = setup, .shuffle = shuffle, .pick = pick, .enter = enter, .elsewhere = elsewhere, .loaded = loaded,
};
