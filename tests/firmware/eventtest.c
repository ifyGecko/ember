/*
 * eventtest.c - A fuzz target driven by input events (rv32-test -o kbd=1, and a machine of
 * pair-test; tests/fuzz/events-check.sh): the route events:/input.
 *
 * After booting, main calls event_iteration() for ever: it polls the 8042 a fixed number of
 * times and acts on the key bytes (set 1) and mouse reports it reads. So an iteration ends
 * whatever comes in, and events that come later than its end are left over. Planted:
 *   u, a, m pressed in that order, no other key pressed between
 *                a store to an unmapped address (bus fault)
 *   the primary button pressed while left-shift is down
 *                event_panic(), the firmware's fatal-error routine (a crash pc)
 */
#include <stdint.h>

#define UART0    0x10000000u
#define KBD_DATA 0x10030000u
#define KBD_CMD  0x10030004u
#define BAD_ADDR 0x30000000u   /* nothing is mapped there */
#define REG8(a)  (*(volatile uint8_t *)(uintptr_t)(a))
#define REG32(a) (*(volatile uint32_t *)(uintptr_t)(a))

#define POLLS 400u

volatile uint32_t g_keys, g_reports;

uint32_t trap_handler(uint32_t *frame);
void event_panic(void) __attribute__((noinline, noreturn));
void event_iteration(void) __attribute__((noinline));
int main(void);

void event_panic(void)
{
    for (;;)
        g_keys++;
}

uint32_t trap_handler(uint32_t *frame)
{
    (void)frame;
    event_panic();
}

/* The word so far: a branch of its own for each letter, so that coverage sees each step. */
static __attribute__((noinline)) unsigned word_step(unsigned at, uint8_t make)
{
    if (at == 0)
        return make == 0x16 ? 1 : 0;           /* u */
    if (at == 1) {
        if (make == 0x1E)                      /* a */
            return 2;
        return make == 0x16 ? 1 : 0;
    }
    if (make == 0x32)                          /* m */
        *(volatile uint32_t *)(uintptr_t)BAD_ADDR = make;
    return make == 0x16 ? 1 : 0;
}

void event_iteration(void)
{
    unsigned word = 0, shift = 0, report = 0;
    for (unsigned i = 0; i < POLLS; i++) {
        const uint8_t st = REG8(KBD_CMD);
        if (!(st & 0x01))
            continue;
        const uint8_t b = REG8(KBD_DATA);
        if (st & 0x20) {                       /* a report is three bytes, the buttons first */
            if (report == 0 && (b & 0x01) && shift)
                event_panic();
            report = (report + 1) % 3;
            g_reports++;
            continue;
        }
        g_keys++;
        if ((b & 0x7F) == 0x2A)
            shift = !(b & 0x80);
        else if (!(b & 0x80))
            word = word_step(word, b);
    }
}

int main(void)
{
    REG8(KBD_CMD) = 0xA8;    /* the mouse's interface on */
    REG8(KBD_CMD) = 0xD4;    /* the next data byte to the mouse: */
    REG8(KBD_DATA) = 0xF4;   /* report */
    while (!(REG8(KBD_CMD) & 0x01))
        ;
    (void)REG8(KBD_DATA);    /* its acknowledgement */
    REG8(UART0) = '!';
    for (;;)
        event_iteration();
}
