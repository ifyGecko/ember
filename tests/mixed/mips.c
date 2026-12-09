/*
 * mips.c - The MIPS32 (big-endian) hart of rv32-mips-test (mixed.h): answers the RISC-V
 * hart through the mailbox, then keeps busy until the run ends.
 */
#include "mixed.h"

#define MBOX ((volatile struct mailbox *)(0xA0000000u + MAILBOX_PHYS))   /* kseg1 */

int main(void)
{
    uint32_t ebase;
    __asm__ volatile("mfc0 %0, $15, 1" : "=r"(ebase));
    spin(1000);
    while (!MBOX->rv)
        spin(10);
    const uint32_t v = MBOX->rv;
    MBOX->answer = MIPS_WORD;
    MBOX->seen = v;
    MBOX->id = ebase & 0x3FFu;
    MBOX->done = 1;
    for (;;)
        spin(100);
}
