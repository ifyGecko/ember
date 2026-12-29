/*
 * mmutest.c - Bare-metal self-test of 64-bit PowerPC translation for ppc64-ref: the segment
 * lookaside buffer and the hashed page table as a small system uses them. The image turns
 * translation on, takes segment interrupts for more segments than there are SLB entries and
 * page faults for pages it maps when they come, checks the referenced and changed bits and
 * what protection and no-execute refuse, runs problem-state code, moves a page, and switches
 * between two processes that have their own data at the same addresses.
 *
 * With SWITCH_ROUNDS defined it does the last alone, that many times: the image `switch`,
 * for timing.
 */
#include <stdint.h>

#include "mmu.h"

#define UART0 0xf0000000ul
#define UART_THR (*(volatile uint8_t *)(UART0 + 0))
#define UART_LSR (*(volatile uint8_t *)(UART0 + 5))

static void putc_(char c) { while (!(UART_LSR & 0x20)) {} UART_THR = (uint8_t)c; }
static void puts_(const char *s) { for (; *s; s++) { if (*s == '\n') putc_('\r'); putc_(*s); } }
static void puthex(uint64_t v)
{
    puts_("0x");
    for (int i = 60; i >= 0; i -= 4)
        putc_("0123456789abcdef"[(v >> i) & 0xF]);
}

static unsigned n_pass, n_fail;
static const char *current;

static void eq(uint64_t got, uint64_t want, const char *what)
{
    if (got == want)
        return;
    n_fail++;
    puts_("  FAIL "); puts_(current); puts_(": "); puts_(what);
    puts_(" got "); puthex(got); puts_(" want "); puthex(want); puts_("\n");
}

static void run(const char *name, void (*fn)(void))
{
    const unsigned before = n_fail;
    current = name;
    fn();
    puts_(n_fail == before ? "[ ok ] " : "[FAIL] ");
    puts_(name);
    puts_("\n");
    if (n_fail == before)
        n_pass++;
}

#define MSR_PR 0x4000ul
#define MSR_IR 0x20ul
#define MSR_DR 0x10ul
static inline uint64_t mfmsr(void) { uint64_t v; __asm__ volatile("mfmsr %0" : "=r"(v)); return v; }
static inline void mtmsr(uint64_t v) { __asm__ volatile("mtmsr %0; isync" :: "r"(v) : "memory"); }

/* ---- the system ----------------------------------------------------------------- */

/* Segments from HEAP on get their SLB entry, and their pages in the first MiB of each their
 * page, when they are first used. */
#define HEAP      0x0000700000000000ul
#define HEAP_VSID(ea) (0x5000000ul + ((ea) >> 28 & 0xFFFF))
#define HEAP_PA   0xA00000ul       /* the pages given out, one after the other */
#define FIXED     3u               /* SLB entries the heap does not take */

typedef struct frame { uint64_t r[32], cr, lr, ctr, xer, srr0, srr1, dar, dsisr; } frame;
static volatile uint64_t n_dseg, n_iseg, n_page, n_refused, n_other, last_vec, last_dar, last_dsisr, last_srr0, last_srr1;
static volatile uint64_t skip_to;       /* where a refused fetch goes on */
static uint64_t next_slot, next_page;
static volatile uint64_t *volatile last_pte;

void user_resume(void);
void enter_user(uint64_t pc, uint64_t arg);

/* The processes. */
#define PROC      0x0000200000000000ul  /* a process's segment: two pages of data, two of stack */
#define PROC_VSID(p) (0x6000ul + (p))
#define PROC_PA(p) (0x980000ul + 0x4000 * (p))
static frame procs[2];
static volatile unsigned proc, switches, switch_limit;
static uint64_t kernel_msr;

static void copy(frame *to, const frame *from)
{
    volatile uint64_t *t = (volatile uint64_t *)to;     /* not a call of memcpy */
    for (unsigned i = 0; i < sizeof(frame) / 8; i++)
        t[i] = ((const uint64_t *)from)[i];
}

static uint64_t next_process(frame *f)
{
    copy(&procs[proc], f);
    if (++switches == switch_limit) {
        f->srr1 &= ~MSR_PR;
        return (uint64_t)user_resume;
    }
    proc ^= 1;
    slbie(PROC);
    slbmte(FIXED - 1, PROC, PROC_VSID(proc), SLB_KS | SLB_C);
    copy(f, &procs[proc]);
    return f->srr0;
}

uint64_t trap_handler(frame *f, uint64_t vec);
uint64_t trap_handler(frame *f, uint64_t vec)
{
    if (vec == 0xC00 && f->r[0] == 2)
        return next_process(f);
    last_vec = vec;
    last_srr0 = f->srr0;
    last_srr1 = f->srr1;
    last_dar = f->dar;
    last_dsisr = f->dsisr;
    const uint64_t ea = vec == 0x480 || vec == 0x400 ? f->srr0 : f->dar;
    const int heap = ea >> 44 == HEAP >> 44;
    if ((vec == 0x380 || vec == 0x480) && heap) {
        if (vec == 0x380)
            n_dseg++;
        else
            n_iseg++;
        slbmte(FIXED + next_slot++ % (64 - FIXED), ea, HEAP_VSID(ea), SLB_KP);
        return f->srr0;
    }
    if ((vec == 0x300 || vec == 0x400) && heap && (ea & 0xFF00000) == 0
        && ((vec == 0x300 ? f->dsisr : f->srr1) & 0x40000000)) {
        n_page++;
        last_pte = mmu_map(HEAP_VSID(ea), ea, HEAP_PA + 0x1000 * next_page++, 12, PTE_RW);
        return f->srr0;
    }
    if (vec == 0x300 || vec == 0x380) {
        n_refused++;
        return f->srr0 + 4;
    }
    if (vec == 0x400 || vec == 0x480) {
        n_refused++;
        return skip_to;
    }
    if (vec == 0xC00) {
        if (f->r[0] == 1) {             /* the end of enter_user's excursion */
            f->srr1 &= ~MSR_PR;
            return (uint64_t)user_resume;
        }
        return f->srr0;
    }
    n_other++;
    return f->srr0 + 4;
}

static inline void sys(uint64_t what)
{
    register uint64_t r0 __asm__("r0") = what;
    __asm__ volatile("sc" : "+r"(r0) :: "memory");
}

/* ---- the tests ------------------------------------------------------------------- */

#ifndef SWITCH_ROUNDS
static void t_slb(void)
{
    uint64_t v, e;
    for (unsigned i = 3; i < 64; i++)
        slbmte(i, 0x123400000000000ul + ((uint64_t)i << 28), 0x9876543210ul + i, SLB_KS | SLB_N);
    for (unsigned i = 3; i < 64; i++) {
        __asm__ volatile("slbmfev %0,%2; slbmfee %1,%2" : "=&r"(v), "=r"(e) : "r"((uint64_t)i));
        eq(v, (0x9876543210ul + i) << 12 | SLB_KS | SLB_N, "slbmfev");
        eq(e, 0x123400000000000ul + ((uint64_t)i << 28) + 0x8000000, "slbmfee");
    }
    slbie(0x123400000000000ul + (9ul << 28));
    __asm__ volatile("slbmfee %0,%1" : "=r"(e) : "r"(9ul));
    eq(e, 0, "slbie");
    mmu_identity();                     /* slbia, and the segments of the image */
    __asm__ volatile("slbmfee %0,%1" : "=r"(e) : "r"(10ul));
    eq(e, 0, "slbia");
}

static void t_on(void)
{
    static volatile uint64_t cell;
    const uint64_t msr = mfmsr();
    eq(msr & (MSR_IR | MSR_DR), 0, "off");
    mtmsr(msr | MSR_IR | MSR_DR);
    eq(mfmsr(), msr | MSR_IR | MSR_DR, "on");
    cell = 0x1234;
    mtmsr(msr);
    eq(cell, 0x1234, "the same memory");
    mtmsr(msr | MSR_IR | MSR_DR);       /* and it stays on */
    eq(n_other + n_refused, 0, "nothing went wrong");
}

static uint64_t cell_of(unsigned seg, unsigned page) { return HEAP + ((uint64_t)seg << 28) + page * 0x1000ul + 8 * seg; }

static void t_paging(void)
{
    /* 100 segments, two pages each: more than the SLB has entries */
    n_dseg = n_page = 0;
    for (unsigned s = 0; s < 100; s++)
        for (unsigned p = 0; p < 2; p++)
            *(volatile uint64_t *)cell_of(s, p) = s * 1000ul + p;
    eq(n_dseg, 100, "segment interrupts"); eq(n_page, 200, "page faults");
    eq(last_vec, 0x300, "the last"); eq(last_dar, cell_of(99, 1), "its DAR"); eq(last_dsisr, 0x42000000, "its DSISR");
    uint64_t bad = 0;
    for (unsigned s = 0; s < 100; s++)
        for (unsigned p = 0; p < 2; p++)
            bad += *(volatile uint64_t *)cell_of(s, p) != s * 1000ul + p;
    eq(bad, 0, "what was stored"); eq(n_dseg, 200, "each segment once more"); eq(n_page, 200, "no page");
}

static void t_bits(void)
{
    volatile uint64_t *cell = (volatile uint64_t *)(HEAP + (200ul << 28));
    (void)cell[1];
    eq(last_pte[1] & (PTE_R | PTE_C), PTE_R, "a load: referenced");
    cell[1] = 5;
    eq(last_pte[1] & (PTE_R | PTE_C), PTE_R | PTE_C, "a store: changed");
    last_pte[1] &= ~(uint64_t)(PTE_R | PTE_C);
    __asm__ volatile("ptesync; tlbie %0; eieio; tlbsync; ptesync" :: "r"(HEAP_VSID((uint64_t)cell) << 28) : "memory");
    eq(cell[1], 5, "a load"); eq(last_pte[1] & (PTE_R | PTE_C), PTE_R, "after tlbie");
}

/* li r3,N; blr */
static void put_fn(uint64_t pa, unsigned n)
{
    volatile uint32_t *p = (volatile uint32_t *)pa;
    p[0] = 0x38600000 | n;
    p[1] = 0x4E800020;
    __asm__ volatile("dcbst 0,%0; sync; icbi 0,%0; sync; isync" :: "r"(p) : "memory");
}

static uint64_t call(uint64_t ea)
{
    register uint64_t r3 __asm__("r3") = 0;
    __asm__ volatile("lis 9,1f@ha; addi 9,9,1f@l; std 9,0(%2); mtctr %1; bctrl; 1:"
                     : "+r"(r3) : "r"(ea), "b"(&skip_to) : "r9", "r0", "r11", "r12", "ctr", "lr", "cr0", "memory");
    return r3;
}

static void t_protection(void)
{
    const uint64_t ea = 0x0000300000000000ul, pa = 0x9F0000;
    volatile uint64_t *cell = (volatile uint64_t *)ea;
    *(volatile uint64_t *)pa = 77;
    slbmte(2, ea, 0x7777, 0);           /* the high RAM's, which nothing here uses */
    volatile uint64_t *pte = mmu_map(0x7777, ea, pa, 12, PTE_RO);
    n_refused = 0;
    eq(*cell, 77, "a load"); eq(n_refused, 0, "is allowed");
    *cell = 78;
    eq(n_refused, 1, "a store is not"); eq(last_vec, 0x300, "its vector"); eq(last_dsisr, 0x0A000000, "DSISR");
    eq(last_dar, ea, "DAR"); eq(*cell, 77, "nothing stored"); eq(pte[1] & PTE_C, 0, "not changed");
    /* code there; the page moved; then no-execute */
    put_fn(pa + 0x100, 11);
    put_fn(pa + 0x1100, 12);
    eq(call(ea + 0x100), 11, "a call");
    mmu_unmap(pte, 0x7777, ea);
    pte = mmu_map(0x7777, ea, pa + 0x1000, 12, PTE_RW);
    eq(call(ea + 0x100), 12, "after the page moved");
    mmu_unmap(pte, 0x7777, ea);
    pte = mmu_map(0x7777, ea, pa + 0x1000, 12, PTE_RW | PTE_N);
    n_refused = 0;
    eq(call(ea + 0x100), 0, "a no-execute page");
    eq(n_refused, 1, "refused"); eq(last_vec, 0x400, "its vector"); eq(last_srr0, ea + 0x100, "SRR0");
    eq(last_srr1 & 0x78000000, 0x10000000, "SRR1");
    slbie(ea);
    slbmte(2, ea, 0x7777, SLB_N);
    mmu_unmap(pte, 0x7777, ea);
    pte = mmu_map(0x7777, ea, pa + 0x1000, 12, PTE_RW);
    eq(call(ea + 0x100), 0, "a no-execute segment"); eq(n_refused, 2, "refused");
    slbie(ea);
    eq(call(ea + 0x100), 0, "no segment"); eq(last_vec, 0x480, "its vector");
    mmu_unmap(pte, 0x7777, ea);
}

static volatile uint64_t user_sum, user_msr;
static void user_code(uint64_t arg)
{
    uint64_t v = 0;
    __asm__ volatile("mfmsr %0" : "=r"(v));             /* privileged: skipped */
    user_msr = v;
    volatile uint64_t *p = (volatile uint64_t *)arg;    /* faults its pages in */
    for (unsigned i = 0; i < 64; i++)
        p[i * 128] = i;
    uint64_t s = 0;
    for (unsigned i = 0; i < 64; i++)
        s += p[i * 128];
    user_sum = s;
    sys(1);
    for (;;) {}
}

static void t_user(void)
{
    n_other = n_page = n_dseg = 0;
    const uint64_t msr = mfmsr();
    enter_user((uint64_t)user_code, HEAP + (300ul << 28));
    eq(mfmsr(), msr, "back"); eq(last_vec, 0xC00, "by sc");
    eq(last_srr1 & 0xC030, 0xC030, "problem state is translated, with interrupts on");
    eq(n_other, 1, "mfmsr is privileged"); eq(user_msr, 0, "and gave nothing");
    eq(n_dseg, 1, "a segment interrupt"); eq(n_page, 16, "page faults"); eq(user_sum, 2016, "the sum");
    /* Kp = 1: pages of PP 0 are the supervisor's */
    const uint64_t ea = HEAP + (300ul << 28) + 0x800000ul;
    volatile uint64_t *pte = mmu_map(HEAP_VSID(ea), ea, 0x9F0000, 12, 0);
    *(volatile uint64_t *)ea = 9;
    n_refused = 0;
    enter_user((uint64_t)user_code, ea - 63 * 1024);    /* its last cell's page */
    eq(n_refused > 0, 1, "refused to problem state"); eq(*(volatile uint64_t *)ea, 9, "and not written");
    mmu_unmap(pte, HEAP_VSID(ea), ea);
}
#endif

/* A process: its own count, sum and stack, at the addresses the other one's have. */
static void process(uint64_t id)
{
    volatile uint64_t *d = (volatile uint64_t *)PROC;
    d[0] = id;
    for (uint64_t n = 1;; n++) {
        for (unsigned i = 0; i < 32; i++)
            d[16 + i] += d[0] + i;
        d[1] = n;
        d[512] += d[0] != id || d[1] != n;              /* the second page: errors */
        sys(2);
    }
}

static void t_processes(void)
{
#ifdef SWITCH_ROUNDS
    const unsigned rounds = SWITCH_ROUNDS;
#else
    const unsigned rounds = 300;
#endif
    const uint64_t msr = mfmsr();
    for (unsigned p = 0; p < 2; p++) {
        /* data and stack at the same addresses for both */
        volatile uint64_t *pa = (volatile uint64_t *)PROC_PA(p);
        for (unsigned i = 0; i < 0x4000 / 8; i++)
            pa[i] = 0;
        for (unsigned k = 0; k < 4; k++)
            mmu_map(PROC_VSID(p), PROC + 0x1000 * k, PROC_PA(p) + 0x1000 * k, 12, PTE_RW);
    }
    /* the second process as an interrupt before its first instruction would have left it; the
     * first one is what enter_user starts, on this stack */
    frame *f = &procs[1];
    __asm__ volatile("mr %0,2" : "=r"(f->r[2]));
    f->srr0 = f->r[12] = (uint64_t)process;
    f->srr1 = kernel_msr | MSR_PR | 0x8000 | MSR_IR | MSR_DR;
    f->r[1] = PROC + 0x4000 - 64;
    f->r[3] = 2;
    proc = 0;
    switches = 0;
    switch_limit = 2 * rounds + 1;
    slbmte(FIXED - 1, PROC, PROC_VSID(0), SLB_KS | SLB_C);
    enter_user((uint64_t)process, 1);
    eq(switches, 2 * rounds + 1, "switches"); eq(mfmsr(), msr, "back");
    for (unsigned p = 0; p < 2; p++) {
        const volatile uint64_t *d = (const volatile uint64_t *)PROC_PA(p);
        const uint64_t n = rounds + (p == 0);
        eq(d[0], p + 1, "its number"); eq(d[1], n, "its count"); eq(d[512], 0, "its errors");
        for (unsigned i = 0; i < 32; i++)
            eq(d[16 + i], n * (p + 1 + i), "its sums");
    }
    slbie(PROC);
}

uint32_t main(void);
uint32_t main(void)
{
    kernel_msr = mfmsr();
    mmu_table();
    mmu_identity();
#ifdef SWITCH_ROUNDS
    mtmsr(kernel_msr | MSR_IR | MSR_DR);
    puts_("ppc64 address-space switches\n");
#else
    puts_("ppc64 translation self-test\n");
    run("slb", t_slb);
    run("on", t_on);
    run("paging", t_paging);
    run("bits", t_bits);
    run("protection", t_protection);
    run("user", t_user);
#endif
    run("processes", t_processes);
    puts_("result: ");
    puthex(n_pass);
    puts_(" passed, ");
    puthex(n_fail);
    puts_(" failed\n");
    puts_(n_fail ? "SELFTEST FAIL\n" : "SELFTEST PASS\n");
    return n_fail ? (n_fail << 16) | 0x3333 : 0x5555;
}
