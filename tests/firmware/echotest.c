/*
 * echotest.c - A machine that waits for console input asleep (tests/world/world-input.sh).
 *
 * An RV32 machine of rv32-test's layout (a machine of pair-test): it prints "echo: ready",
 * enables its UART's receive interrupt (PLIC source 10, machine context 0) and sleeps in
 * WFI. Each byte that arrives wakes it: printed back as "<c>" with the count so far, so
 * that what reached which machine, and in what order, is in its console. 'q' ends the
 * machine (test finisher, status 0) after "echo: N bytes"; 'x' ends it with status 3.
 * Nothing else runs: with no input the machine waits for ever, with no timer armed.
 */
#include <stdint.h>

#define UART0    0x10000000u
#define FINISHER 0x00100000u
#define PLIC     0x0C000000u
#define UART_IRQ 10u
#define REG8(a)  (*(volatile uint8_t *)(uintptr_t)(a))
#define REG32(a) (*(volatile uint32_t *)(uintptr_t)(a))

static unsigned count;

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
    uint32_t cause, epc;
    __asm__ volatile("csrr %0, mcause" : "=r"(cause));
    __asm__ volatile("csrr %0, mepc" : "=r"(epc));
    if (!(cause & 0x80000000u))
        finish(0x40u + (cause & 0x1F));
    uint32_t src = REG32(PLIC + 0x200004);   /* claim */
    while (src == UART_IRQ && (REG8(UART0 + 5) & 1)) {
        char c = (char)REG8(UART0);
        count++;
        if (c == 'q') {
            puts_("echo: ");
            putdec(count);
            puts_(" bytes\r\n");
            finish(0);
        }
        if (c == 'x')
            finish(3);
        if (c == '\r' || c == '\n')
            continue;
        putc_('<');
        putc_(c);
        putc_('>');
        putdec(count);
        puts_("\r\n");
    }
    REG32(PLIC + 0x200004) = src;            /* complete */
    return epc;
}

int main(void);
int main(void)
{
    puts_("echo: ready\r\n");
    REG8(UART0 + 1) = 0x01;                  /* IER: received data available */
    REG32(PLIC + 4u * UART_IRQ) = 1;         /* priority */
    REG32(PLIC + 0x2000) = 1u << UART_IRQ;   /* context 0's enable */
    REG32(PLIC + 0x200000) = 0;              /* threshold */
    __asm__ volatile("csrs mie, %0" :: "r"(1u << 11));
    __asm__ volatile("csrs mstatus, %0" :: "r"(1u << 3));
    for (;;)
        __asm__ volatile("wfi");
}
