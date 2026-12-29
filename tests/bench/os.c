/*
 * os.c - The operating-system workload: a small kernel and two user processes, to time
 * what an operating-system guest makes the emulator do and a bare-metal kernel does not
 * (docs/jit-perf.md). Built for mips-ref (os-mips.S: a software-refilled TLB, ASIDs),
 * x86_64-ref (os-x86.S: 4-level page tables, SYSCALL/SYSRET, an interrupt gate, INVLPG,
 * CR3 reloads) and ppc-ref (os-ppc.S: BATs and a hashed page table, MSR[IR/DR/PR]
 * switched on every exception entry and rfi, tlbie), and natively for the host, whose
 * output is the reference.
 *
 * Each process runs user_main in user mode at the same virtual addresses, in its own
 * address space: it reads and writes a word in each of UPAGES data pages, then makes a
 * system call, OS_WORK, in which the kernel reads and writes a word in each of KPAGES
 * pages of its own data for that process. Every 8th round it asks the kernel to move one
 * of its pages to another physical frame (OS_REMAP: the kernel copies the page, fills
 * the old frame with a pattern, changes the page table entry and invalidates that one
 * page), and every 64th round it yields to the other process (an address-space switch).
 * A periodic timer interrupts it; the handler counts and touches pages of its own. At
 * the end each process hands its sum to the kernel (OS_EXIT), which adds a sum of the
 * process's pages read through its page table, and prints both processes' results.
 *
 * The result depends on neither the timer nor the order in which the processes run:
 * each process's kernel data is its own and the timer's pages feed nothing. A stale
 * translation (a page reached through its old frame after OS_REMAP, or another
 * process's page after a switch) changes it.
 *
 * Parameters (REDESIGN 18.5; tests/bench/meson.build builds the variants, tools/xbench.sh
 * --os runs them), each defaulting to the workload above:
 *   OS_ROUNDS     rounds per process (10000)
 *   NPROC         processes (2; at most 32)
 *   YIELD_EVERY   a process yields every YIELD_EVERY rounds (64; 1: every round)
 *   UPAGES        user data pages per process (192)
 *   KPAGES        kernel data pages per process (128)
 *   PRIVATE_CODE  1: each process's two code pages are a physical copy of its own, at the
 *                 same virtual address (0: every process runs the same frames)
 *   KPTI          (x86-64, os-x86.S) defined: the kernel reloads CR3 with a root of its
 *                 own at every entry and the process's at every exit, and maps itself
 *                 without global pages (otherwise it maps itself global, CR4.PGE set)
 *   OS_EXPECT     the host build's results, { r0, r1, ... }: the guest compares its own
 *                 with them and ends with the failure code on a difference (the firmware
 *                 tests' self-checking images)
 */
#include <stddef.h>
#include <stdint.h>

#ifndef OS_ROUNDS
#define OS_ROUNDS 10000u    /* rounds per process */
#endif
#ifndef NPROC
#define NPROC   2u
#endif
#ifndef UPAGES
#define UPAGES  192u        /* user data pages per process */
#endif
#ifndef KPAGES
#define KPAGES  128u        /* kernel data pages per process */
#endif
#ifndef YIELD_EVERY
#define YIELD_EVERY 64u
#endif
#ifndef PRIVATE_CODE
#define PRIVATE_CODE 0
#endif
#define TPAGES  16u         /* the timer's pages */
#define PAGE    4096u

enum { OS_WORK = 1, OS_REMAP, OS_YIELD, OS_EXIT };

/* ---- the board ---------------------------------------------------------------- */

#if defined(BENCH_HOST)
#include <stdio.h>
#include <string.h>
static void putc_(char c) { putchar(c); }
#elif defined(__x86_64__)
#define COM1 0x3F8
static void putc_(char c)
{
    uint8_t lsr;
    do
        __asm__ volatile("inb %1, %0" : "=a"(lsr) : "Nd"((uint16_t)(COM1 + 5)));
    while (!(lsr & 0x20));
    __asm__ volatile("outb %0, %1" : : "a"((uint8_t)c), "Nd"((uint16_t)COM1));
}
#else
#if defined(__mips__)
#define UART0 0xbfd003f8u
#elif defined(__powerpc__)
#define UART0 0xf0000000u
#endif
#define REG8(a) (*(volatile uint8_t *)(uintptr_t)(a))
static void putc_(char c)
{
    while (!(REG8(UART0 + 5) & 0x20))
        ;
    REG8(UART0) = (uint8_t)c;
}
#endif

static void puts_(const char *s)
{
    while (*s)
        putc_(*s++);
}

static void puthex(uint32_t v)
{
    for (int i = 28; i >= 0; i -= 4)
        putc_("0123456789abcdef"[(v >> i) & 15]);
}

#if !defined(BENCH_HOST)
void *memcpy(void *d, const void *s, size_t n);
void *memcpy(void *d, const void *s, size_t n)
{
    uint8_t *dp = d;
    const uint8_t *sp = s;
    while (n--)
        *dp++ = *sp++;
    return d;
}
void *memset(void *d, int c, size_t n);
void *memset(void *d, int c, size_t n)
{
    uint8_t *dp = d;
    while (n--)
        *dp++ = (uint8_t)c;
    return d;
}
#endif

/* ---- the user program ----------------------------------------------------------- */

/*
 * The user address space, the same in every process: two pages of code at U_BASE, a
 * stack page after them, a page left unmapped, then the data pages.
 */
#if defined(__mips__)
#define U_BASE 0x00400000u
#elif defined(__x86_64__)
#define U_BASE 0x40000000u
#elif defined(__powerpc__)
#define U_BASE 0x10000000u
#endif
#define U_CODE_PAGES 2u
#define U_STACK_PAGE 2u     /* page index from U_BASE */
#define U_DATA_PAGE  4u

#if defined(BENCH_HOST)
#define USER
static uint32_t *host_page(uint32_t pg);
#define UWORD(pg, off) (host_page(pg) + (off) / 4)
static uint32_t usys(uint32_t no, uint32_t arg);
#else
#define USER __attribute__((section(".utext"), noinline, used))
#define UWORD(pg, off) ((volatile uint32_t *)(uintptr_t)(U_BASE + (U_DATA_PAGE + (pg)) * PAGE + (off)))
static inline __attribute__((always_inline)) uint32_t usys(uint32_t no, uint32_t arg)
{
#if defined(__mips__)
    register uint32_t v0 __asm__("$2") = no;
    register uint32_t a0 __asm__("$4") = arg;
    __asm__ volatile("syscall" : "+r"(v0) : "r"(a0) : "memory");
    return v0;
#elif defined(__x86_64__)
    uint64_t r = no;
    __asm__ volatile("syscall" : "+a"(r) : "D"((uint64_t)arg) : "rcx", "r11", "memory");
    return (uint32_t)r;
#elif defined(__powerpc__)
    register uint32_t r0 __asm__("r0") = no;
    register uint32_t r3 __asm__("r3") = arg;
    __asm__ volatile("sc" : "+r"(r3), "+r"(r0) : : "memory", "cr0");
    return r3;
#endif
}
#endif

/* Runs in user mode: everything it touches is its own address space. */
USER void user_main(uint32_t pid)
{
    uint32_t sum = 0x12345678u + pid;
    for (uint32_t it = 0; it < OS_ROUNDS; it++) {
        for (uint32_t pg = 0; pg < UPAGES; pg++) {
            volatile uint32_t *w = UWORD(pg, ((it + pg) * 4) & (PAGE - 4));
            uint32_t v = *w;
            *w = v + sum;
            sum = (sum ^ v) + pg;
        }
        sum += usys(OS_WORK, sum);
        if ((it & 7) == 7)
            usys(OS_REMAP, sum);
        if (it % YIELD_EVERY == YIELD_EVERY - 1)
            usys(OS_YIELD, 0);
    }
    usys(OS_EXIT, sum);
#if !defined(BENCH_HOST)
    for (;;)   /* never reached: the kernel does not come back */
        ;
#endif
}

/* ---- the kernel ----------------------------------------------------------------- */

#define ALIGNED_PAGE __attribute__((aligned(4096)))

static uint32_t kdata[NPROC][KPAGES][PAGE / 4] ALIGNED_PAGE;
static uint32_t tdata[TPAGES][PAGE / 4] ALIGNED_PAGE;
static uint32_t frame_of[NPROC][UPAGES];   /* physical frame of each data page */
static uint32_t spare[NPROC];              /* a free frame per process, for OS_REMAP */
static uint32_t result[NPROC];
static uint32_t cur;                       /* the running process */
static uint32_t ticks;

/* Physical frames for user pages, given out once at start. */
#define FRAMES_BASE 0x01000000u

static uint32_t os_work(uint32_t p, uint32_t arg)
{
    uint32_t h = arg;
    for (uint32_t k = 0; k < KPAGES; k++) {
        uint32_t *w = &kdata[p][k][(arg + k) & (PAGE / 4 - 1)];
        uint32_t v = *w;
        *w = v ^ h;
        h = (h + v) * 3u + k;
    }
    return h;
}

void kernel_tick(void);
void kernel_tick(void)
{
    ticks++;
    for (uint32_t k = 0; k < TPAGES; k++)
        tdata[k][ticks & (PAGE / 4 - 1)]++;
}

#if defined(BENCH_HOST)

/* ---- the host: the same work without a processor's help ------------------------- */

static uint8_t host_mem[NPROC * (UPAGES + 1)][PAGE];
static uint32_t *kptr(uint32_t frame) { return (uint32_t *)host_mem[(frame - FRAMES_BASE) / PAGE]; }
static uint32_t *host_page(uint32_t pg) { return kptr(frame_of[cur][pg]); }
static void arch_map(uint32_t p, uint32_t pg) { (void)p; (void)pg; }
static void arch_unmap_page(uint32_t p, uint32_t pg) { (void)p; (void)pg; }

#else

typedef unsigned long ureg;                /* a register of the guest */
#define FRAME_WORDS 40u
ureg g_frame[FRAME_WORDS] __attribute__((aligned(16)));   /* the trap glue's */
static ureg pframe[NPROC][FRAME_WORDS];
static uint32_t alive;                     /* bit per process */

void kernel_fatal(uint32_t why) __attribute__((noreturn));
void kernel_syscall(void);
void arch_user_enter(void) __attribute__((noreturn));   /* into g_frame (the glue) */
extern char __utext_lma[];
#define U_PAGE_VA(i) (U_BASE + (i) * PAGE)
/* The physical frame of process p's first code page: the image's own (`shared`), or
 * with PRIVATE_CODE a copy of its own (main makes them). */
#if PRIVATE_CODE
static uint32_t code_frame[NPROC];
#define CODE_FRAME(p, shared) ((void)(shared), code_frame[p])
#else
#define CODE_FRAME(p, shared) (shared)
#endif

#if defined(__mips__)

/* ---- mips-ref: a software-refilled TLB, an ASID per process -------------------- */

#define KPHYS(pa)   (0x80000000u | (pa))
#define FRAME_NO    2u       /* v0 */
#define FRAME_ARG   4u       /* a0 */
#define FRAME_RET   2u
#define FRAME_SP    29u
#define FRAME_PC    34u      /* EPC */
#define NPAIRS      ((U_DATA_PAGE + UPAGES) / 2u)
#define TIMER_PERIOD 20000u
#define ELO(pa)     (((pa) >> 12) << 6 | 3u << 3 | 2u)   /* cacheable, valid */
#define ELO_D       4u

static uint32_t ptbl[NPROC][NPAIRS][2];
uint32_t *cur_ptbl;          /* the refill handler's table */

static void __attribute__((noreturn)) board_finish(uint32_t v)
{
    *(volatile uint32_t *)0xbfd00010u = v;
    for (;;)
        ;
}

#define MTC0(reg, sel, v) __asm__ volatile("mtc0 %0, $" #reg ", " #sel "\n\tehb" : : "r"(v))
#define MFC0(reg, sel) ({ uint32_t v_; __asm__ volatile("mfc0 %0, $" #reg ", " #sel : "=r"(v_)); v_; })

static void set_page(uint32_t p, uint32_t i, uint32_t lo) { ptbl[p][i >> 1][i & 1] = lo; }

static void arch_init(void)
{
    const uint32_t code = (uint32_t)(uintptr_t)__utext_lma & 0x1FFFFFFFu;
    for (uint32_t p = 0; p < NPROC; p++)
        for (uint32_t i = 0; i < U_CODE_PAGES; i++)
            set_page(p, i, ELO(CODE_FRAME(p, code) + i * PAGE));
    MTC0(11, 0, MFC0(9, 0) + TIMER_PERIOD);   /* Compare */
}

static void arch_map(uint32_t p, uint32_t pg) { set_page(p, U_DATA_PAGE + pg, ELO(frame_of[p][pg]) | ELO_D); }
static void arch_map_stack(uint32_t p, uint32_t frame) { set_page(p, U_STACK_PAGE, ELO(frame) | ELO_D); }

/* Drop the page's pair from the TLB: probe for it, and write an entry that can never
 * match (a kseg0 address) over it. */
static void arch_unmap_page(uint32_t p, uint32_t pg)
{
    const uint32_t asid = p + 1;
    MTC0(10, 0, (U_PAGE_VA(U_DATA_PAGE + pg) & ~0x1FFFu) | asid);   /* EntryHi */
    __asm__ volatile("tlbp\n\tehb");
    uint32_t idx = MFC0(0, 0);
    if (!(idx & 0x80000000u)) {
        MTC0(2, 0, 0);
        MTC0(3, 0, 0);
        MTC0(10, 0, (0x80000000u + (idx & 0x3Fu) * 0x2000u) | asid);
        __asm__ volatile("tlbwi\n\tehb");
    }
    MTC0(10, 0, asid);
}

static void arch_switch(uint32_t p)
{
    cur_ptbl = &ptbl[p][0][0];
    MTC0(10, 0, p + 1);      /* EntryHi: the process's ASID */
}

static void arch_frame_init(uint32_t p, ureg *f, uint32_t entry, uint32_t sp)
{
    f[FRAME_SP] = sp;
    f[4] = p;
    f[FRAME_PC] = entry;
}

void kernel_trap(uint32_t cause);
void kernel_trap(uint32_t cause)
{
    const uint32_t code = (cause >> 2) & 31;
    if (code == 0) {                                      /* interrupt: the timer */
        if (cause & 0x8000u) {
            kernel_tick();
            MTC0(11, 0, MFC0(9, 0) + TIMER_PERIOD);
        }
        return;
    }
    if (code == 8) {                                      /* syscall */
        g_frame[FRAME_PC] += 4;
        kernel_syscall();
        return;
    }
    kernel_fatal(0x10000u | code << 8 | (g_frame[FRAME_PC] & 0xFFu));
}

#elif defined(__x86_64__)

/* ---- x86_64-ref: 4-level page tables, SYSCALL/SYSRET, the local APIC timer ------ */

#define KPHYS(pa)   (pa)
#define FRAME_NO    0u       /* rax */
#define FRAME_ARG   5u       /* rdi */
#define FRAME_RET   0u
#define FRAME_SP    15u
#define FRAME_PC    16u
#define FRAME_FLAGS 17u
#define TIMER_PERIOD 50000u
#define LAPIC(off)  (*(volatile uint32_t *)(uintptr_t)(0xFEE00000u + (off)))

extern uint64_t kpd[512], hipd[512], gdt[];
extern char __istack_top[];
void syscall_entry(void);
void timer_isr(void);
void fatal_isr(void);

static uint64_t pml4[NPROC][512] ALIGNED_PAGE;
static uint64_t pdpt[NPROC][512] ALIGNED_PAGE;
static uint64_t updir[NPROC][512] ALIGNED_PAGE;
static uint64_t upt[NPROC][512] ALIGNED_PAGE;
static uint64_t idt[256][2] __attribute__((aligned(16)));
static uint32_t tss[26] __attribute__((aligned(16)));

static void __attribute__((noreturn)) board_finish(uint32_t v)
{
    __asm__ volatile("outl %0, %1" : : "a"(v), "Nd"((uint16_t)0x700));
    for (;;)
        __asm__ volatile("hlt");
}

static void wrmsr(uint32_t msr, uint64_t v)
{
    __asm__ volatile("wrmsr" : : "c"(msr), "a"((uint32_t)v), "d"((uint32_t)(v >> 32)));
}

static void gate(unsigned v, void (*fn)(void))
{
    const uint64_t a = (uint64_t)(uintptr_t)fn;
    idt[v][0] = (a & 0xFFFF) | 0x08u << 16 | UINT64_C(0x8E00) << 32 | (a >> 16 & 0xFFFF) << 48;
    idt[v][1] = a >> 32;
}

static void arch_init(void)
{
    /* The task state segment (the interrupt stack for user mode) at GDT 0x38. */
    const uint64_t t = (uint64_t)(uintptr_t)tss;
    const uint64_t sp0 = (uint64_t)(uintptr_t)__istack_top;
    tss[1] = (uint32_t)sp0;
    tss[2] = (uint32_t)(sp0 >> 32);
    tss[25] = sizeof(tss) << 16;   /* the I/O map base: none */
    gdt[7] = (sizeof(tss) - 1) | (t & 0xFFFFFF) << 16 | UINT64_C(0x89) << 40 | (t >> 24 & 0xFF) << 56;
    gdt[8] = t >> 32;
    __asm__ volatile("ltr %w0" : : "r"(0x38));
    for (unsigned v = 0; v < 256; v++)
        gate(v, fatal_isr);
    gate(0x40, timer_isr);
    struct __attribute__((packed)) { uint16_t lim; uint64_t base; } d = { sizeof(idt) - 1, (uint64_t)(uintptr_t)idt };
    __asm__ volatile("lidt %0" : : "m"(d));
    /* SYSCALL: kernel CS 0x08 (SS 0x10); SYSRET: user CS 0x2B, SS 0x23. */
    wrmsr(0xC0000081u, UINT64_C(0x18) << 48 | UINT64_C(0x08) << 32);
    wrmsr(0xC0000082u, (uint64_t)(uintptr_t)syscall_entry);
    wrmsr(0xC0000084u, 0x700);     /* SFMASK: IF, DF, TF */
    const uint64_t code = (uint64_t)(uintptr_t)__utext_lma;
    for (uint32_t p = 0; p < NPROC; p++) {
        pml4[p][0] = (uint64_t)(uintptr_t)pdpt[p] | 7;
        pdpt[p][0] = (uint64_t)(uintptr_t)kpd | 3;
        pdpt[p][1] = (uint64_t)(uintptr_t)updir[p] | 7;
        pdpt[p][3] = (uint64_t)(uintptr_t)hipd | 3;
        updir[p][0] = (uint64_t)(uintptr_t)upt[p] | 7;
        for (uint32_t i = 0; i < U_CODE_PAGES; i++)
            upt[p][i] = (CODE_FRAME(p, code) + i * PAGE) | 5;   /* present, user, read only */
    }
    LAPIC(0xF0) = 0x1FF;                         /* enabled, spurious vector 0xFF */
    LAPIC(0x3E0) = 0xB;                          /* divide by 1 */
    LAPIC(0x320) = 0x40 | 1u << 17;              /* periodic, vector 0x40 */
    LAPIC(0x380) = TIMER_PERIOD;
}

static void arch_map(uint32_t p, uint32_t pg) { upt[p][U_DATA_PAGE + pg] = frame_of[p][pg] | 7; }
static void arch_map_stack(uint32_t p, uint32_t frame) { upt[p][U_STACK_PAGE] = frame | 7; }

static void arch_unmap_page(uint32_t p, uint32_t pg)
{
    (void)p;
    __asm__ volatile("invlpg (%0)" : : "r"((uint64_t)U_PAGE_VA(U_DATA_PAGE + pg)) : "memory");
}

#ifdef KPTI
extern uint64_t kpml4[512];
uint64_t kpti_kcr3, kpti_ucr3;   /* the roots the glue loads at entry and at exit */
#endif

static void arch_switch(uint32_t p)
{
#ifdef KPTI
    kpti_kcr3 = (uint64_t)(uintptr_t)kpml4;
    kpti_ucr3 = (uint64_t)(uintptr_t)pml4[p];
#else
    __asm__ volatile("mov %0, %%cr3" : : "r"((uint64_t)(uintptr_t)pml4[p]) : "memory");
#endif
}

static void arch_frame_init(uint32_t p, ureg *f, uint32_t entry, uint32_t sp)
{
    f[FRAME_SP] = sp;
    f[FRAME_ARG] = p;
    f[FRAME_PC] = entry;
    f[FRAME_FLAGS] = 0x202;   /* IF */
}

#elif defined(__powerpc64__)

/* ---- ppc64-ref: a segment for the kernel and one per process, a hashed page table - */

#include "../firmware-ppc64/mmu.h"

#define KPHYS(pa)   (pa)
#define FRAME_NO    0u       /* r0 */
#define FRAME_ARG   3u       /* r3 */
#define FRAME_RET   3u
#define FRAME_SP    1u
#define FRAME_PC    36u      /* SRR0 */
#define FRAME_MSR   37u      /* SRR1 */
#define TIMER_PERIOD 20000u
#define VSID(p)     (0x100ul + (p))

static ureg msr_kernel;      /* as at the start, and IR and DR */
static volatile uint64_t *upte[NPROC][UPAGES];   /* each data page's table entry */

static void __attribute__((noreturn)) board_finish(uint32_t v)
{
    *(volatile uint32_t *)0xf0000100u = v;
    for (;;)
        ;
}

static void set_dec(void) { __asm__ volatile("mtdec %0" : : "r"(TIMER_PERIOD)); }

static void arch_init(void)
{
    /* The kernel: 64 MiB of RAM at 0 in 16 MiB pages and the UART's page, supervisor only. */
    for (volatile uint64_t *p = (volatile uint64_t *)HTAB; p < (volatile uint64_t *)(HTAB + 0x40000); p++)
        *p = 0;
    for (uint64_t a = 0; a < 0x4000000u; a += 0x1000000u)
        mmu_map(0, a, a, 24, PTE_R | PTE_C);
    mmu_map(15, 0xF0000000ul, 0xF0000000ul, 12, PTE_R | PTE_C | PTE_IG);
    const uint32_t code = (uint32_t)(uintptr_t)__utext_lma;
    for (uint32_t p = 0; p < NPROC; p++)
        for (uint32_t i = 0; i < U_CODE_PAGES; i++)
            mmu_map(VSID(p), U_PAGE_VA(i), CODE_FRAME(p, code) + i * PAGE, 12, PTE_R | PTE_RO);
    __asm__ volatile("ptesync; mtsdr1 %0; isync; slbia; isync" :: "r"(HTAB) : "memory");
    slbmte(0, 0, 0, SLB_KP | SLB_L);
    slbmte(1, 0xF0000000ul, 15, SLB_KP);
    __asm__ volatile("mfmsr %0" : "=r"(msr_kernel));
    msr_kernel |= 0x30;
    __asm__ volatile("mtmsrd %0; isync" : : "r"(msr_kernel) : "memory");
    set_dec();
}

static void arch_map(uint32_t p, uint32_t pg)
{
    if (!upte[p][pg])
        upte[p][pg] = mmu_map(VSID(p), U_PAGE_VA(U_DATA_PAGE + pg), frame_of[p][pg], 12, PTE_R | PTE_C | PTE_RW);
    else
        upte[p][pg][1] = frame_of[p][pg] | PTE_R | PTE_C | PTE_RW;
    if (!upte[p][pg])
        kernel_fatal(0xF00);
}
static void arch_map_stack(uint32_t p, uint32_t frame)
{
    mmu_map(VSID(p), U_PAGE_VA(U_STACK_PAGE), frame, 12, PTE_R | PTE_C | PTE_RW);
}

static void arch_unmap_page(uint32_t p, uint32_t pg)
{
    __asm__ volatile("ptesync; tlbie %0; eieio; tlbsync; ptesync"
                     : : "r"(VSID(p) << 28 | (U_PAGE_VA(U_DATA_PAGE + pg) & 0xFFFFFFFu)) : "memory");
}

static void arch_switch(uint32_t p)
{
    slbie(U_BASE);
    slbmte(2, U_BASE, VSID(p), SLB_KP);
}

static void arch_frame_init(uint32_t p, ureg *f, uint32_t entry, uint32_t sp)
{
    f[FRAME_SP] = sp;
    f[FRAME_ARG] = p;
    f[FRAME_PC] = entry;
    f[FRAME_MSR] = msr_kernel | 0xC000;   /* and EE and PR */
}

void kernel_trap(ureg vec);
void kernel_trap(ureg vec)
{
    if (vec == 0xC00) {
        kernel_syscall();
        return;
    }
    if (vec == 0x900) {
        kernel_tick();
        set_dec();
        return;
    }
    kernel_fatal((uint32_t)vec << 16 | (g_frame[FRAME_PC] & 0xFFFFu));
}

#elif defined(__powerpc__)

/* ---- ppc-ref: BATs for the kernel, a hashed page table for the processes -------- */

#define KPHYS(pa)   (pa)
#define FRAME_NO    0u       /* r0 */
#define FRAME_ARG   3u       /* r3 */
#define FRAME_RET   3u
#define FRAME_SP    1u
#define FRAME_PC    36u      /* SRR0 */
#define FRAME_MSR   37u      /* SRR1 */
#define TIMER_PERIOD 20000u
#define MSR_KERNEL  0x1030u  /* ME, IR, DR */
#define MSR_USER    0xD030u  /* EE, PR, ME, IR, DR */
#define SR_USER(p)  (0x20000000u | (0x100u + (p)))   /* Kp = 1, a VSID per process */

extern uint32_t htab[];      /* 64 KiB, 64 KiB aligned (os-ppc.ld) */

static void __attribute__((noreturn)) board_finish(uint32_t v)
{
    *(volatile uint32_t *)0xf0000100u = v;
    for (;;)
        ;
}

#define MTSPR(n, v) __asm__ volatile("mtspr " #n ", %0" : : "r"(v))

static void pte_set(uint32_t vsid, uint32_t ea, uint32_t w1)
{
    const uint32_t api = (ea >> 22) & 0x3F;
    uint32_t hash = (vsid & 0x7FFFF) ^ ((ea >> 12) & 0xFFFF);
    for (uint32_t h = 0; h < 2; h++, hash = ~hash & 0x7FFFF) {
        uint32_t *g = htab + (hash & 0x3FF) * 16;
        const uint32_t want = 0x80000000u | vsid << 7 | h << 6 | api;
        for (unsigned k = 0; k < 8; k++)
            if (g[2 * k] == want) {
                g[2 * k + 1] = w1;
                return;
            }
        for (unsigned k = 0; k < 8; k++)
            if (!(g[2 * k] & 0x80000000u)) {
                g[2 * k + 1] = w1;
                __asm__ volatile("eieio" ::: "memory");
                g[2 * k] = want;
                return;
            }
    }
    kernel_fatal(0xF00);
}

static void arch_init(void)
{
    /* The kernel: 256 MiB of RAM at 0 and the UART's 128 KiB, supervisor only. */
    MTSPR(528, 0x00001FFEu);   /* IBAT0U: 0, 256 MiB, Vs */
    MTSPR(529, 0x00000002u);   /* IBAT0L: 0, read/write */
    MTSPR(536, 0x00001FFEu);   /* DBAT0U */
    MTSPR(537, 0x00000002u);   /* DBAT0L */
    MTSPR(538, 0xF0000002u);   /* DBAT1U: 0xF0000000, 128 KiB, Vs */
    MTSPR(539, 0xF000002Au);   /* DBAT1L: cache inhibited, guarded, read/write */
    MTSPR(25, (uint32_t)(uintptr_t)htab);   /* SDR1: the table, 64 KiB */
    for (uint32_t i = 0; i < 16; i++)
        __asm__ volatile("mtsrin %0, %1" : : "r"(0x20000000u), "r"(i << 28));
    const uint32_t code = (uint32_t)(uintptr_t)__utext_lma;
    for (uint32_t p = 0; p < NPROC; p++)
        for (uint32_t i = 0; i < U_CODE_PAGES; i++)
            pte_set(0x100u + p, U_PAGE_VA(i), (CODE_FRAME(p, code) + i * PAGE) | 3u);   /* read only */
    __asm__ volatile("mtmsr %0\n\tisync" : : "r"(MSR_KERNEL));
    MTSPR(22, TIMER_PERIOD);   /* DEC */
}

static void arch_map(uint32_t p, uint32_t pg)
{
    pte_set(0x100u + p, U_PAGE_VA(U_DATA_PAGE + pg), frame_of[p][pg] | 2u);
    __asm__ volatile("sync" ::: "memory");
}
static void arch_map_stack(uint32_t p, uint32_t frame) { pte_set(0x100u + p, U_PAGE_VA(U_STACK_PAGE), frame | 2u); }

static void arch_unmap_page(uint32_t p, uint32_t pg)
{
    (void)p;
    __asm__ volatile("tlbie %0\n\tsync" : : "r"(U_PAGE_VA(U_DATA_PAGE + pg)) : "memory");
}

static void arch_switch(uint32_t p)
{
    __asm__ volatile("mtsr 1, %0\n\tisync" : : "r"(SR_USER(p)) : "memory");
}

static void arch_frame_init(uint32_t p, ureg *f, uint32_t entry, uint32_t sp)
{
    f[FRAME_SP] = sp;
    f[FRAME_ARG] = p;
    f[FRAME_PC] = entry;
    f[FRAME_MSR] = MSR_USER;
}

void kernel_trap(uint32_t vec);
void kernel_trap(uint32_t vec)
{
    if (vec == 0xC00) {
        kernel_syscall();
        return;
    }
    if (vec == 0x900) {
        kernel_tick();
        MTSPR(22, TIMER_PERIOD);
        return;
    }
    kernel_fatal(vec << 16 | (g_frame[FRAME_PC] & 0xFFFFu));
}

#endif

#define kptr(frame) ((uint32_t *)(uintptr_t)KPHYS(frame))

#endif /* BENCH_HOST */

static uint32_t os_exit(uint32_t p, uint32_t sum)
{
    uint32_t h = sum;
    for (uint32_t pg = 0; pg < UPAGES; pg++) {
        const uint32_t *w = kptr(frame_of[p][pg]);
        for (uint32_t i = 0; i < PAGE / 4; i += 16)
            h = (h ^ w[i]) * 0x01000193u;
    }
    for (uint32_t k = 0; k < KPAGES; k++)
        h = (h ^ kdata[p][k][k]) * 0x01000193u;
    return h;
}

static void os_remap(uint32_t p, uint32_t arg)
{
    const uint32_t pg = (arg >> 3) % UPAGES;
    const uint32_t old = frame_of[p][pg], nf = spare[p];
    memcpy(kptr(nf), kptr(old), PAGE);
    uint32_t *o = kptr(old);
    for (uint32_t i = 0; i < PAGE / 4; i++)
        o[i] = 0xDEAD0000u | i;   /* read through a stale mapping, this shows */
    frame_of[p][pg] = nf;
    spare[p] = old;
    arch_map(p, pg);
    arch_unmap_page(p, pg);
}

#if defined(OS_EXPECT) && !defined(BENCH_HOST)
/* The host build's results (OS_EXPECT): equal to the guest's? */
static int expected(void)
{
    static const uint32_t want[NPROC] = OS_EXPECT;
    for (uint32_t p = 0; p < NPROC; p++)
        if (result[p] != want[p])
            return 0;
    return 1;
}
#endif

static void finish(void)
{
    puts_("os:");
    for (uint32_t p = 0; p < NPROC; p++) {
        putc_(' ');
        puthex(result[p]);
    }
    putc_('\n');
}

static void give_frames(void)
{
    uint32_t f = FRAMES_BASE;
    for (uint32_t p = 0; p < NPROC; p++) {
        for (uint32_t pg = 0; pg < UPAGES; pg++, f += PAGE)
            frame_of[p][pg] = f;
        spare[p] = f;
        f += PAGE;
    }
}

#if defined(BENCH_HOST)

static uint32_t usys(uint32_t no, uint32_t arg)
{
    if (no == OS_WORK)
        return os_work(cur, arg);
    if (no == OS_REMAP)
        os_remap(cur, arg);
    else if (no == OS_EXIT)
        result[cur] = os_exit(cur, arg);
    return 0;
}

int main(void)
{
    give_frames();
    /* The processes do not depend on each other: run them one after the other. */
    for (cur = 0; cur < NPROC; cur++)
        user_main(cur);
    finish();
    return 0;
}

#else

/* ---- the kernel proper -------------------------------------------------------- */

static void switch_to(uint32_t p)
{
    memcpy(pframe[cur], g_frame, sizeof(g_frame));
    cur = p;
    memcpy(g_frame, pframe[p], sizeof(g_frame));
    arch_switch(p);
}

static void next_process(void)
{
    for (uint32_t k = 1; k <= NPROC; k++) {
        const uint32_t p = (cur + k) % NPROC;
        if (alive & (1u << p)) {
            if (p != cur)
                switch_to(p);
            return;
        }
    }
    finish();
#ifdef OS_EXPECT
    if (!expected()) {
        puts_("os: not the host's results\n");
        board_finish(0x3333);
    }
#endif
    board_finish(0x5555);
}

/* The system call in the glue's frame. */
void kernel_syscall(void)
{
    const uint32_t no = (uint32_t)g_frame[FRAME_NO], arg = (uint32_t)g_frame[FRAME_ARG];
    switch (no) {
    case OS_WORK:
        g_frame[FRAME_RET] = os_work(cur, arg);
        break;
    case OS_REMAP:
        os_remap(cur, arg);
        g_frame[FRAME_RET] = 0;
        break;
    case OS_YIELD:
        g_frame[FRAME_RET] = 0;
        next_process();
        break;
    case OS_EXIT:
        result[cur] = os_exit(cur, arg);
        alive &= ~(1u << cur);
        next_process();
        break;
    default:
        kernel_fatal(no);
    }
}

void kernel_fatal(uint32_t why)
{
    puts_("os: fatal ");
    puthex(why);
    putc_('\n');
    board_finish(0x3333);
}

int main(void);
int main(void)
{
    give_frames();
#if PRIVATE_CODE
    {   /* a copy of the code per process, in the frames after the stacks */
        const uint32_t image = (uint32_t)(uintptr_t)__utext_lma & 0x1FFFFFFFu;
        uint32_t cf = FRAMES_BASE + NPROC * (UPAGES + 1) * PAGE + NPROC * PAGE;
        for (uint32_t p = 0; p < NPROC; p++, cf += U_CODE_PAGES * PAGE) {
            code_frame[p] = cf;
            memcpy(kptr(cf), kptr(image), U_CODE_PAGES * PAGE);
        }
    }
#endif
    arch_init();
    uint32_t f = FRAMES_BASE + NPROC * (UPAGES + 1) * PAGE;
    for (uint32_t p = 0; p < NPROC; p++) {
        const uint32_t stack = f;   /* a frame each, after the data frames */
        f += PAGE;
        memset(kptr(stack), 0, PAGE);
        for (uint32_t pg = 0; pg < UPAGES; pg++) {
            memset(kptr(frame_of[p][pg]), 0, PAGE);
            arch_map(p, pg);
        }
        arch_map_stack(p, stack);
        arch_frame_init(p, pframe[p], (uint32_t)(uintptr_t)user_main,
                        U_PAGE_VA(U_STACK_PAGE + 1) - 16);
        alive |= 1u << p;
    }
    cur = 0;
    memcpy(g_frame, pframe[0], sizeof(g_frame));
    arch_switch(0);
    arch_user_enter();
}

#endif
