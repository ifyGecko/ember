/*
 * callstest.c - A guest that asks the host for most of what it does (rv32-test -o calls=1,
 * uam/calls.h; tests/meson.build's calls rows: the run, snapshot-check, test_cut,
 * restore-repeat, calls-run.py).
 *
 * The board answers the calls of tests/boards/test_boards.c's list: a character printed, a sum
 * it keeps from call to call, the machine's time, and an interrupt some ticks ahead; and it
 * answers ebreak. A number it does not know it declines, and the call is the guest's own: its
 * trap handler counts it and goes on behind it. work() makes them in turn, from compressed
 * and full instructions, awake and asleep for the interrupt.
 *
 * What it checks: every answered call went on at the next instruction with its result and no
 * trap taken, every declined one took exactly one, the sum is the one it keeps itself, time does
 * not go back. It prints what it counted, through calls, and "calls: PASS", and ends with
 * status 0.
 */
#include <stdint.h>

#define FINISHER  0x00100000u
#define PLIC      0x0C000000u
#define CALL_IRQ  28u
#define REG32(a)  (*(volatile uint32_t *)(uintptr_t)(a))

#define ROUNDS 400u

enum { PUTC = 0x100, SUM, TIME, ALARM, QUIET, NOBODY = 0x7FF };

#define csr_read(csr) ({ uint32_t v_; __asm__ volatile("csrr %0, " #csr : "=r"(v_)); v_; })

static volatile uint32_t irqs, traps, breaks;
static uint32_t bad;

static inline uint32_t call(uint32_t number, uint32_t a)
{
    register uint32_t a0 __asm__("a0") = a;
    register uint32_t a7 __asm__("a7") = number;
    __asm__ volatile("ecall" : "+r"(a0) : "r"(a7) : "memory");
    return a0;
}

static void puts_(const char *s)
{
    while (*s)
        call(PUTC, (uint8_t)*s++);
}

static void putnum(const char *name, uint32_t v)
{
    char b[12];
    int i = 0;
    puts_(name);
    do
        b[i++] = (char)('0' + v % 10);
    while (v /= 10);
    while (i)
        call(PUTC, (uint8_t)b[--i]);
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
    const uint32_t cause = csr_read(mcause), epc = csr_read(mepc);
    if (cause == 0x8000000Bu) {
        const uint32_t src = REG32(PLIC + 0x200004);
        if (src == CALL_IRQ) {
            call(QUIET, 0);
            irqs++;
        }
        if (src)
            REG32(PLIC + 0x200004) = src;
        return epc;
    }
    if (cause != 11 || frame[17] < NOBODY)   /* a call the board should have answered */
        finish(0x40u + (cause & 0x1F));
    traps++;
    frame[10] = ~frame[10];
    return epc + 4;
}

uint32_t work(void);
__attribute__((noinline)) uint32_t work(void)
{
    uint32_t mine = 0, sum = 0, last = 0;
    for (uint32_t i = 0; i < ROUNDS; i++) {
        const uint32_t v = i * 0x9E3779B1u >> (i & 7);
        const uint32_t before = traps;
        sum = call(SUM, v);
        mine = mine * 31u + v;
        bad += sum != mine;
        if (i % 3 == 0) {
            uint32_t n = 5;
            __asm__ volatile("li a0, 0\nc.ebreak\nadd %0, %0, a0\nli a0, 0\n"
                             ".option push\n.option norvc\nebreak\n.option pop\nadd %0, %0, a0"
                             : "+r"(n) : : "a0");
            breaks += 2;
            bad += n != 5 + 2 * breaks - 1;
        }
        bad += traps != before;
        if (i % 5 == 0) {
            bad += call(NOBODY + i, v) != ~v;
            bad += traps != before + 1;
        }
        if (i % 16 == 0) {
            const uint32_t t = call(TIME, 0), had = irqs;
            bad += t <= last;
            last = t;
            call(ALARM, 1 + i * 37 % 300);
            if (i & 16) {   /* asleep */
                __asm__ volatile("csrci mstatus, 8");
                while (irqs == had)
                    __asm__ volatile("wfi\ncsrsi mstatus, 8\nnop\ncsrci mstatus, 8");
                __asm__ volatile("csrsi mstatus, 8");
            } else {
                while (irqs == had)
                    ;
            }
        }
    }
    return sum;
}

int main(void);
int main(void)
{
    REG32(PLIC + 4 * CALL_IRQ) = 1;
    REG32(PLIC + 0x2000) = 1u << CALL_IRQ;
    REG32(PLIC + 0x200000) = 0;
    __asm__ volatile("csrs mie, %0\ncsrsi mstatus, 8" : : "r"(1u << 11));
    const uint32_t sum = work();
    putnum("calls: sum ", sum);
    putnum(", breaks ", breaks);
    putnum(", declined ", traps);
    putnum(", interrupts ", irqs);
    putnum(", bad ", bad);
    puts_(bad ? "\ncalls: FAIL\n" : "\ncalls: PASS\n");
    finish(bad != 0);
    return 0;
}
