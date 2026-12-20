/*
 * pairtest.c - The MIPS32 (big-endian) machine of rv32-mips-pair-test, the second machine
 * of tests/firmware/pair.h: its devices and the window onto the RV32 machine's RAM through
 * kseg1. It polls: the bell's interrupt is the RV32 side's.
 */
#include <stdint.h>

#define P_UART     0xB0000000u
#define P_FINISHER 0xA0100000u
#define P_MSG      0xB0010000u
#define P_BELL     0xB0020000u
#define P_WIN      0xB0100000u
#define P_SWAP(v)  __builtin_bswap32(v)
#define P_NAME     "pair mips"
#define PAIR_SECOND

#include "../firmware/pair.h"

int main(void);

int main(void)
{
    pair_second();
    for (;;)
        __asm__ volatile("wait");   /* no interrupt is enabled: it waits for ever */
}
