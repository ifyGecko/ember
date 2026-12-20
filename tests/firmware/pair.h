/*
 * pair.h - What the two machines of the test boards of several machines (pair-test,
 * rv32-mips-pair-test: tests/boards/test_boards.c) do together, the first machine's side
 * in pairtest.c (built as pairtest-a.elf) and the second's here, in pair_second, for both
 * ISAs (pairtest-b.elf; tests/firmware-mips/pairtest.c).
 *
 * The first machine owns the window: the second maps 64 KiB of its RAM. Each of ROUNDS
 * rounds goes:
 *
 *   first   writes WIN_ROUND = r and WIN_DATA = pattern(r) in its RAM, then sends r
 *   second  receives r (its message port, polled), reads WIN_ROUND and WIN_DATA through
 *           the window and checks them, writes WIN_REPLY = ~pattern(r) through it, rings
 *           the first machine's bell (a cross wire) and sends r | 0x100
 *   first   takes the bell's interrupt (it waits in WFI), checks WIN_REPLY, receives r | 0x100
 *
 * Then the second prints its line, sends BYE and waits for ever (nothing wakes it), and the
 * first prints its line and ends the run: status 0. A check that fails ends the machine
 * that made it with the status FAIL_* (the finisher's code).
 *
 * Words cross the window in memory order: a big-endian reader sees a word the first
 * machine (little-endian) wrote byte-swapped, and writes one swapped for it to read.
 */
#ifndef PAIR_H
#define PAIR_H

#include <stdint.h>

#define ROUNDS      8u
#define BYE         0xB7Eu
#define WIN_ROUND   0x0u       /* offsets in the window */
#define WIN_DATA    0x4u
#define WIN_REPLY   0x8u

#define FAIL_ORDER  0x21u      /* a message out of order */
#define FAIL_WINDOW 0x22u      /* the window showed the wrong word */
#define FAIL_REPLY  0x23u      /* the first machine read the wrong reply */
#define FAIL_BELL   0x24u      /* a bell missing or one too many */
#define FAIL_TRAP   0x40u      /* an exception: 0x40 + its cause */

static inline uint32_t pattern(uint32_t r) { return 0xA5000000u | (r * 0x010101u); }

/* The second machine's side, given its devices (MMIO through volatile pointers) and how to
 * print, to swap a word for the window, and to end with a status. */
#ifdef PAIR_SECOND
#define PREG32(a) (*(volatile uint32_t *)(uintptr_t)(a))

static void pair_puts(const char *s)
{
    while (*s) {
        while (!(*(volatile uint8_t *)(uintptr_t)(P_UART + 5) & 0x20))
            ;
        *(volatile uint8_t *)(uintptr_t)P_UART = (uint8_t)*s++;
    }
}

static void pair_putdec(unsigned v)
{
    char b[12];
    int i = 0;
    do
        b[i++] = (char)('0' + v % 10);
    while (v /= 10);
    char s[2] = { 0, 0 };
    while (i) {
        s[0] = b[--i];
        pair_puts(s);
    }
}

static void pair_end(uint32_t code)
{
    PREG32(P_FINISHER) = code == 0 ? 0x5555u : ((code << 16) | 0x3333u);
    for (;;)
        ;
}

static uint32_t pair_recv(void)
{
    while (!PREG32(P_MSG + 4))
        ;
    return PREG32(P_MSG + 8);
}

static void pair_second(void)
{
    pair_puts(P_NAME ": start\r\n");
    for (uint32_t r = 1; r <= ROUNDS; r++) {
        if (pair_recv() != r)
            pair_end(FAIL_ORDER);
        if (P_SWAP(PREG32(P_WIN + WIN_ROUND)) != r || P_SWAP(PREG32(P_WIN + WIN_DATA)) != pattern(r))
            pair_end(FAIL_WINDOW);
        PREG32(P_WIN + WIN_REPLY) = P_SWAP(~pattern(r));
        PREG32(P_BELL + 0) = 1;     /* a rising edge at the first machine, a latency later */
        PREG32(P_BELL + 0) = 0;
        PREG32(P_MSG + 0) = r | 0x100u;
    }
    pair_puts(P_NAME ": ");
    pair_putdec(ROUNDS);
    pair_puts(" rounds, window ok\r\n");
    PREG32(P_MSG + 0) = BYE;
}
#endif

#endif /* PAIR_H */
