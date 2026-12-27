/*
 * windowtest.c - A guest that moves two windows at run time (rv32-test -o window=1;
 * tests/meson.build's window rows: snapshot-check, test_cut, restore-repeat).
 *
 * The board's control register places "win" (the 16 registers of a device) and "winram" (a
 * page of RAM) at one of 16 slots each, on or off (tests/boards/test_boards.c). main places
 * both, then work() runs rounds that use each window where it is and move it, sometimes
 * leaving the device's window off for a round. Every access goes to where the window is now:
 * a restore that left a window where a later run put it makes an access fault (the trap
 * handler ends the machine with status 0x40 + cause) or read other bytes. The guest keeps a
 * model of both windows and checks every word it reads against it; it prints the sum and
 * "window: PASS" and ends with status 0.
 */
#include <stdint.h>

#define UART0    0x10000000u
#define FINISHER 0x00100000u
#define WINCTL   0x10050000u
#define WIN(s)   (0x20000000u + 0x1000u * (s))
#define WRAM(s)  (0x21000000u + 0x1000u * (s))
#define REG8(a)  (*(volatile uint8_t *)(uintptr_t)(a))
#define REG32(a) (*(volatile uint32_t *)(uintptr_t)(a))

#define ROUNDS 400u

static uint32_t model_regs[16], model_ram[256];

static void putc_(char c)
{
    while (!(REG8(UART0 + 5) & 0x20))
        ;
    REG8(UART0) = (uint8_t)c;
}

static void puts_(const char *s)
{
    while (*s)
        putc_(*s++);
}

static void puthex32(uint32_t v)
{
    static const char hex[] = "0123456789abcdef";
    for (int i = 28; i >= 0; i -= 4)
        putc_(hex[(v >> i) & 15]);
}

static void finish(uint32_t code)
{
    REG32(FINISHER) = code == 0 ? 0x5555u : ((code << 16) | 0x3333u);
    for (;;)
        ;
}

uint32_t trap_handler(uint32_t *frame);
uint32_t trap_handler(uint32_t *frame)
{
    (void)frame;
    uint32_t cause;
    __asm__ volatile("csrr %0, mcause" : "=r"(cause));
    finish(0x40u + (cause & 0x1F));
    return 0;
}

static unsigned win_slot = 3, ram_slot = 5, bad;

uint32_t work(void);
__attribute__((noinline)) uint32_t work(void)
{
    uint32_t sum = 0;
    for (uint32_t i = 0; i < ROUNDS; i++) {
        const unsigned a = i & 15, b = (i * 7 + 3) & 15, c = i & 255, d = (i * 3 + 1) & 255;
        if (i % 5 != 4) {   /* the device's window is on */
            const uint32_t v = i * 0x9E3779B9u ^ sum;
            REG32(WIN(win_slot) + 4 * a) = v;
            model_regs[a] = v;
            const uint32_t got = REG32(WIN(win_slot) + 4 * b);
            bad += got != model_regs[b];
            sum = sum * 31u + got;
        }
        REG32(WRAM(ram_slot) + 4 * c) = sum ^ i;
        model_ram[c] = sum ^ i;
        const uint32_t got = REG32(WRAM(ram_slot) + 4 * d);
        bad += got != model_ram[d];
        sum += got;
        /* move both; the device's window is left off in the rounds where i % 5 == 3 */
        win_slot = (win_slot * 5u + 3u + i) & 15u;
        ram_slot = (ram_slot + 7u) & 15u;
        REG32(WINCTL) = win_slot << 4 | (i % 5 != 3);
        REG32(WINCTL + 4) = ram_slot << 4 | 1u;
    }
    return sum;
}

int main(void);
int main(void)
{
    REG32(WINCTL) = win_slot << 4 | 1u;
    REG32(WINCTL + 4) = ram_slot << 4 | 1u;
    const uint32_t sum = work();
    puts_("window: sum ");
    puthex32(sum);
    puts_(bad ? "\r\nwindow: FAIL\r\n" : "\r\nwindow: PASS\r\n");
    finish(bad ? 1 : 0);
    return 0;
}
