/*
 * viewtest.c - Copiers behind the processor's page tables (tests/view/view_test.h), ARMv7-A,
 * for arm-view-test: the image, the devices and the frames in sections that map themselves, the
 * slots at 0x40000000 in small pages.
 */
#include <stdint.h>

#define VBASE     0x40000000u
#define WINDOW(p) ((volatile uint8_t *)(uintptr_t)(p))
#define COPIER    ((volatile uint32_t *)0x1C002000u)
#define UART0     ((volatile uint8_t *)0x1C000000u)
#define FINISHER  ((volatile uint32_t *)0x1C001000u)
#define DEV32(v)  __builtin_bswap32(v)

#include "../view/view_test.h"

static uint32_t l1[4096] __attribute__((aligned(16384))), l2[256] __attribute__((aligned(1024)));

uint32_t trap_handler(uint32_t kind, uint32_t *f);
uint32_t trap_handler(uint32_t kind, uint32_t *f)
{
    hold(kind == 2, "an exception", kind, f[14]);
    for (volatile unsigned i = 0; i < 5; i++) {}
    return f[14];
}

static void arch_trap(void) { __asm__ volatile("svc #0" ::: "lr", "memory"); }

static void arch_map(unsigned slot, uint32_t pa, unsigned h)
{
    static const uint32_t ap[4] = { 0, 1u << 9 | 2u << 4, 1u << 4, 3u << 4 };   /* AP[2:0] 6, 1, 3 */
    *(volatile uint32_t *)&l2[slot] = h == CLOSED ? 0 : pa | ap[h] | 2u;
    __asm__ volatile("dsb; mcr p15, 0, %0, c8, c7, 0; dsb; isb" :: "r"(0) : "memory");
}

static int arch_allows(unsigned h, int user, int write)
{
    return h == ANYONE || (h == READ_ONLY && !write) || (h == SUPERVISOR && !user);
}

static void arch_init(void)
{
    for (uint32_t i = 0; i < 0x200; i++)
        l1[i] = i << 20 | 3u << 10 | 2u;
    l1[VBASE >> 20] = (uint32_t)(uintptr_t)l2 | 1u;
    __asm__ volatile("mcr p15, 0, %0, c2, c0, 0; mcr p15, 0, %1, c2, c0, 2; mcr p15, 0, %2, c3, c0, 0;"
                     "mcr p15, 0, %1, c8, c7, 0; dsb; isb" :: "r"(l1), "r"(0), "r"(1) : "memory");
    uint32_t sctlr;
    __asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(sctlr));
    __asm__ volatile("mcr p15, 0, %0, c1, c0, 0; isb" :: "r"(sctlr | 1u) : "memory");
}

int main(void);
int main(void) { view_test(); }
