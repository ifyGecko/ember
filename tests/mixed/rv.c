/*
 * rv.c - The RV32 (little-endian) hart of rv32-mips-test (mixed.h): writes its word,
 * waits for the MIPS hart's answer, prints what it found and ends the run through the
 * test finisher (pass: all as expected).
 */
#include "mixed.h"

#define MBOX   ((volatile struct mailbox *)MAILBOX_PHYS)
#define UART   ((volatile uint8_t *)0x10000000u)
#define FINISH ((volatile uint32_t *)0x00100000u)

static void put(char c)
{
    while (!(UART[5] & 0x20))
        ;
    UART[0] = (uint8_t)c;
}

static void puts_(const char *s)
{
    while (*s)
        put(*s++);
}

static void hex(uint32_t v)
{
    for (int sh = 28; sh >= 0; sh -= 4)
        put("0123456789abcdef"[(v >> sh) & 15]);
}

static uint32_t swap(uint32_t v)
{
    return v >> 24 | (v >> 8 & 0xFF00u) | (v << 8 & 0xFF0000u) | v << 24;
}

int main(void)
{
    uint32_t id;
    __asm__ volatile("csrr %0, mhartid" : "=r"(id));
    spin(3000);
    MBOX->rv = RV_WORD;
    while (!MBOX->done)
        spin(10);
    const uint32_t answer = MBOX->answer, seen = MBOX->seen, mid = swap(MBOX->id);
    puts_("rv32: id ");
    hex(id);
    puts_(", mips wrote ");
    hex(answer);
    puts_(", mips read back ");
    hex(seen);
    puts_(", mips id ");
    hex(mid);
    put('\n');
    const int ok = id == 0 && answer == swap(MIPS_WORD) && seen == RV_WORD && mid == 0;
    puts_(ok ? "PASS\n" : "FAIL\n");
    *FINISH = ok ? 0x5555u : (1u << 16 | 0x3333u);
    for (;;)
        ;
}
