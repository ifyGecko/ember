/*
 * pairtest.c - The RV32 machines of pair-test and rv32-mips-pair-test (pair.h): built as
 * pairtest-a.elf (the first machine: owns the window, waits for the bell's interrupt) and,
 * with -DPAIR_SECOND, as pairtest-b.elf (the second: reads and writes the first's memory
 * through the window at 0x40000000).
 */
#include <stddef.h>
#include <stdint.h>

#define P_UART     0x10000000u
#define P_FINISHER 0x00100000u
#define P_MSG      0x10010000u
#define P_BELL     0x10020000u
#define PLIC       0x0C000000u
#define BELL_IRQ   20u
#define WINDOW     0x80F00000u     /* the first machine's RAM the window shows */
#define P_WIN      0x40000000u     /* the window, in the second machine */
#define P_SWAP(v)  (v)
#ifdef PAIR_SECOND
#define P_NAME     "pair b"
#endif

#include "pair.h"

#define REG32(a) (*(volatile uint32_t *)(uintptr_t)(a))

uint32_t trap_handler(uint32_t *frame);
int main(void);

#ifdef PAIR_SECOND

uint32_t trap_handler(uint32_t *frame)
{
    (void)frame;
    uint32_t cause;
    __asm__ volatile("csrr %0, mcause" : "=r"(cause));
    pair_end(FAIL_TRAP + (cause & 0x1F));
    return 0;
}

int main(void)
{
    pair_second();
    for (;;)
        __asm__ volatile("wfi");   /* nothing is enabled: it waits for ever */
}

#else

static volatile uint32_t bells, edges;

static void putc_(char c)
{
    while (!(*(volatile uint8_t *)(uintptr_t)(P_UART + 5) & 0x20))
        ;
    *(volatile uint8_t *)(uintptr_t)P_UART = (uint8_t)c;
}

static void puts_(const char *s)
{
    while (*s)
        putc_(*s++);
}

static void putdec(unsigned v)
{
    char b[12];
    int i = 0;
    do
        b[i++] = (char)('0' + v % 10);
    while (v /= 10);
    while (i)
        putc_(b[--i]);
}

static uint32_t end(uint32_t code)
{
    return code == 0 ? 0x5555u : ((code << 16) | 0x3333u);
}

/* The bell's interrupt: claimed, counted, acknowledged at the bell, completed. */
uint32_t trap_handler(uint32_t *frame)
{
    (void)frame;
    uint32_t cause, epc;
    __asm__ volatile("csrr %0, mcause" : "=r"(cause));
    __asm__ volatile("csrr %0, mepc" : "=r"(epc));
    if (!(cause & 0x80000000u)) {
        REG32(P_FINISHER) = end(FAIL_TRAP + (cause & 0x1F));
        for (;;)
            ;
    }
    uint32_t src = REG32(PLIC + 0x200004);
    if (src == BELL_IRQ) {
        bells++;
        edges = REG32(P_BELL + 4);
        REG32(P_BELL + 8) = 1;
    }
    REG32(PLIC + 0x200004) = src;
    return epc;
}

static uint32_t recv(void)
{
    while (!REG32(P_MSG + 4))
        ;
    return REG32(P_MSG + 8);
}

int main(void)
{
    volatile uint32_t *win = (volatile uint32_t *)(uintptr_t)WINDOW;
    puts_("pair a: start\r\n");
    REG32(PLIC + 4u * BELL_IRQ) = 1;          /* priority */
    REG32(PLIC + 0x2000) = 1u << BELL_IRQ;    /* context 0's enable */
    REG32(PLIC + 0x200000) = 0;               /* threshold */
    __asm__ volatile("csrs mie, %0" :: "r"(1u << 11));
    __asm__ volatile("csrs mstatus, %0" :: "r"(1u << 3));
    for (uint32_t r = 1; r <= ROUNDS; r++) {
        win[WIN_ROUND / 4] = r;
        win[WIN_DATA / 4] = pattern(r);
        REG32(P_MSG + 0) = r;
        while (bells < r)
            __asm__ volatile("wfi");
        if (win[WIN_REPLY / 4] != ~pattern(r))
            return (int)end(FAIL_REPLY);
        if (recv() != (r | 0x100u))
            return (int)end(FAIL_ORDER);
    }
    if (recv() != BYE)
        return (int)end(FAIL_ORDER);
    if (bells != ROUNDS || edges != ROUNDS)
        return (int)end(FAIL_BELL);
    puts_("pair a: ");
    putdec(ROUNDS);
    puts_(" rounds, ");
    putdec(bells);
    puts_(" bells, window ok\r\n");
    return (int)end(0);
}

#endif
