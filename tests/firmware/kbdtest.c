/*
 * kbdtest.c - A guest reading an 8042 keyboard controller (rv32-test -o kbd=1;
 * tests/unit/test_input.c, tests/runner/input-run.sh).
 *
 * It turns the mouse's interface on and the mouse's reports on (its acknowledgement is the
 * first byte it reads), prints "kbd: ready", then polls the controller's status and prints
 * every byte of its output buffer on a line of its own: "k:XX" a keyboard byte (set 1, the
 * controller translating), "a:XX" a mouse byte. After the enter key's make code (0x1c) it
 * prints "kbd: prompt> ", a pattern a script can wait for in the middle of a run. The
 * escape key's make code (0x01) ends the machine (test finisher, status 0) after "kbd: N
 * bytes".
 */
#include <stdint.h>

#define UART0    0x10000000u
#define FINISHER 0x00100000u
#define KBD_DATA 0x10030000u
#define KBD_CMD  0x10030004u
#define REG8(a)  (*(volatile uint8_t *)(uintptr_t)(a))
#define REG32(a) (*(volatile uint32_t *)(uintptr_t)(a))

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

static void puthex(uint8_t v)
{
    static const char hex[] = "0123456789abcdef";
    putc_(hex[v >> 4]);
    putc_(hex[v & 15]);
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

int main(void);
int main(void)
{
    REG8(KBD_CMD) = 0xA8;    /* the mouse's interface on */
    REG8(KBD_CMD) = 0xD4;    /* the next data byte to the mouse: */
    REG8(KBD_DATA) = 0xF4;   /* report */
    puts_("kbd: ready\r\n");
    unsigned count = 0;
    for (;;) {
        const uint8_t st = REG8(KBD_CMD);
        if (!(st & 0x01))
            continue;
        const uint8_t b = REG8(KBD_DATA);
        count++;
        puts_(st & 0x20 ? "a:" : "k:");
        puthex(b);
        puts_("\r\n");
        if (!(st & 0x20) && b == 0x1c)
            puts_("kbd: prompt> ");
        if (!(st & 0x20) && b == 0x01) {
            puts_("kbd: ");
            putdec(count);
            puts_(" bytes\r\n");
            finish(0);
        }
    }
}
