/*
 * smptest.c - The multiprocessor self-test (tests/smp/smp_test.h) on ppc64-ref
 * with -o cpus=4: each processor's decrementer (vector 0x900), the IPI doorbells on the
 * external interrupt (vector 0x500), the console UART and the test finisher. The atomic
 * index and the counter are doublewords: ldarx and stdcx. contend.
 *
 * With SMP_TRANSLATED defined (the image smptest-mmu) every processor runs translated, all
 * through one page table, which processor 0 builds and whose referenced and changed bits they
 * all set; interrupts are taken untranslated.
 */
#include <stdint.h>

#define UART0    0xf0000000ul
#define FINISHER 0xf0000100ul
#define IPI(n)   (0xf0001000ul + 4ul * (n))

static inline void w32(uint64_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

static unsigned cpunum(void)
{
    unsigned v;
    __asm__ volatile("mfspr %0, 1023" : "=r"(v));
    return v;
}

static uint64_t msr(void)
{
    uint64_t v;
    __asm__ volatile("mfmsr %0" : "=r"(v));
    return v;
}

#ifdef SMP_TRANSLATED
#include "mmu.h"
static void arch_init_cpu(unsigned id)
{
    static volatile unsigned ready;
    if (id == 0) {
        mmu_table();
        __asm__ volatile("sync" ::: "memory");
        ready = 1;
    }
    while (!ready) {}
    __asm__ volatile("isync" ::: "memory");
    mmu_identity();
    __asm__ volatile("mtmsr %0; isync" :: "r"(msr() | 0x8030ul) : "memory");   /* EE, IR, DR */
}
#else
static void arch_init_cpu(unsigned id)
{
    (void)id;
    __asm__ volatile("mtmsr %0; isync" :: "r"(msr() | 0x8000ul) : "memory");   /* EE */
}
#endif

/* MSR[POW]: sleep until an interrupt, which returns past the mtmsr. */
static void arch_wait(void) { __asm__ volatile("mtmsr %0; isync" :: "r"(msr() | 0x40000ul) : "memory"); }

static void arch_arm_timer(unsigned id, unsigned ticks)
{
    (void)id;
    __asm__ volatile("mtdec %0" :: "r"(ticks));
}

static void arch_send_ipi(unsigned target) { w32(IPI(target), 1); }

static void arch_putc(char c) { *(volatile uint8_t *)UART0 = (uint8_t)c; }

static void arch_finish(int pass, unsigned code)
{
    w32(FINISHER, pass ? 0x5555u : ((code << 16) | 0x3333u));
    for (;;)
        arch_wait();
}

#define smp_word uint64_t
#include "../smp/smp_test.h"

void smp_trap(unsigned vec);
void smp_trap(unsigned vec)
{
    unsigned id = cpunum();
    if (vec == 0x900) {             /* decrementer: push it far out */
        __asm__ volatile("mtdec %0" :: "r"(0x7FFFFFFFu));
        smp_on_timer(id);
    } else {                        /* IPI doorbell */
        w32(IPI(id), 0);
        smp_on_ipi(id);
    }
}
