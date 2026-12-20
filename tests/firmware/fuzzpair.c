/*
 * fuzzpair.c - A fuzz target and the machine beside it, for the fuzz harness on a board of
 * several machines (pair-test: tests/boards/test_boards.c; tests/world/world-fuzz.sh).
 * Built as fuzzpair-a.elf (machine a, under test) and, with -DPAIR_SECOND, fuzzpair-b.elf
 * (machine b, beside it).
 *
 * a: after booting, main calls fuzz_iteration() for ever: it drains the UART receive FIFO
 * (the input, route uart0) and acts on it. Some inputs ask b a question: a writes the
 * request into its RAM that b's remote window shows (0x80F00000), rings b's bell (a cross
 * wire), and waits in WFI until b rings back, then reads b's answer there.
 *   "Q" b        asks b about byte b; b answers (b * 7 + 3) & 0xFF. An answer 0x4X is
 *                news (a branch of its own), and 0x42 a store to an unmapped address: the
 *                planted bug, which only the two machines together reach ("Q\x09")
 *   "P!"         asks b the poison question: b ends its run with status FAIL_POISON
 *   "W"          waits for a bell that never comes: every machine waits (a hang)
 *   "L"          a loop that never ends (a timeout)
 *   "FUZ?"       fuzz_panic(), the firmware's fatal-error routine (a crash pc)
 * b: waits in WFI for a's bell, answers, rings back, and waits again. It never runs while a
 * does not ask: beside an input that asks nothing it is an idle machine.
 */
#include <stdint.h>

#define UART0      0x10000000u
#define FINISHER   0x00100000u
#define BELL       0x10020000u
#define PLIC       0x0C000000u
#define BELL_IRQ   20u
#define BAD_ADDR   0x30000000u     /* nothing is mapped there, in either machine */
#ifdef PAIR_SECOND
#define SHARED     0x40000000u     /* b's window onto a's RAM */
#else
#define SHARED     0x80F00000u     /* a's RAM the window shows */
#endif
#define SH_SEQ     0u              /* word offsets in it */
#define SH_REQ     1u
#define SH_ANS     2u
#define POISON     0xDEADu
#define FAIL_POISON 0x51u
#define FAIL_TRAP  0x40u

#define REG8(a)  (*(volatile uint8_t *)(uintptr_t)(a))
#define REG32(a) (*(volatile uint32_t *)(uintptr_t)(a))

uint32_t trap_handler(uint32_t *frame);
int main(void);

static volatile uint32_t bells;
volatile uint32_t g_sink;

static uint32_t end(uint32_t code)
{
    return code == 0 ? 0x5555u : ((code << 16) | 0x3333u);
}

/* The bell's interrupt: claimed, counted, acknowledged at the bell, completed; any other
 * trap ends the machine with FAIL_TRAP + its cause. */
uint32_t trap_handler(uint32_t *frame)
{
    (void)frame;
    uint32_t cause, epc;
    __asm__ volatile("csrr %0, mcause" : "=r"(cause));
    __asm__ volatile("csrr %0, mepc" : "=r"(epc));
    if (!(cause & 0x80000000u)) {
        REG32(FINISHER) = end(FAIL_TRAP + (cause & 0x1F));
        for (;;)
            ;
    }
    uint32_t src = REG32(PLIC + 0x200004);
    if (src == BELL_IRQ) {
        bells++;
        REG32(BELL + 8) = 1;
    }
    REG32(PLIC + 0x200004) = src;
    return epc;
}

static void bell_on(void)
{
    REG32(PLIC + 4u * BELL_IRQ) = 1;          /* priority */
    REG32(PLIC + 0x2000) = 1u << BELL_IRQ;    /* context 0's enable */
    REG32(PLIC + 0x200000) = 0;               /* threshold */
    __asm__ volatile("csrs mie, %0" :: "r"(1u << 11));
    __asm__ volatile("csrs mstatus, %0" :: "r"(1u << 3));
}

static void ring(void)
{
    REG32(BELL + 0) = 1;   /* a rising edge at the other machine, a latency later */
    REG32(BELL + 0) = 0;
}

static volatile uint32_t *const sh = (volatile uint32_t *)(uintptr_t)SHARED;

#ifdef PAIR_SECOND

int main(void)
{
    bell_on();
    uint32_t seen = 0;
    for (;;) {
        while (bells == seen)
            __asm__ volatile("wfi");
        seen = bells;
        const uint32_t req = sh[SH_REQ];
        if (req == POISON)
            REG32(FINISHER) = end(FAIL_POISON);
        sh[SH_ANS] = (req * 7u + 3u) & 0xFFu;
        sh[SH_SEQ] = sh[SH_SEQ] + 0x10000u;   /* answered */
        ring();
    }
}

#else

#define BUF_SIZE 64
static uint8_t g_buf[BUF_SIZE];
static uint32_t asked;

static void puts_(const char *s)
{
    while (*s) {
        while (!(REG8(UART0 + 5) & 0x20))
            ;
        REG8(UART0) = (uint8_t)*s++;
    }
}

/* The firmware's fatal-error routine: a fuzz harness treats reaching it as a crash. */
void fuzz_panic(void) __attribute__((noinline, noreturn));
void fuzz_panic(void)
{
    for (;;)
        g_sink++;
}

/* Ask b about v: its answer. */
static __attribute__((noinline)) uint32_t ask(uint32_t v)
{
    const uint32_t before = bells;
    sh[SH_REQ] = v;
    sh[SH_SEQ] = ++asked;
    ring();
    while (bells == before)
        __asm__ volatile("wfi");
    return sh[SH_ANS];
}

static __attribute__((noinline)) void answer_fault(uint32_t ans)
{
    *(volatile uint32_t *)(uintptr_t)BAD_ADDR = ans;   /* planted bug: bad store */
}

/* One iteration: everything the UART holds is one input. */
void fuzz_iteration(void) __attribute__((noinline));
void fuzz_iteration(void)
{
    unsigned n = 0;
    while ((REG8(UART0 + 5) & 0x01) && n < BUF_SIZE)
        g_buf[n++] = REG8(UART0);
    uint32_t sum = 0;
    for (unsigned i = 0; i < n; i++)
        sum = sum * 31 + g_buf[i];
    if (n >= 2 && g_buf[0] == 'Q') {
        const uint32_t ans = ask(g_buf[1]);
        if ((ans & 0xF0u) == 0x40u) {
            sum ^= 0x4000;
            if ((ans & 0x0Fu) == 0x2u)
                answer_fault(ans);
        }
    }
    if (n >= 2 && g_buf[0] == 'P' && g_buf[1] == '!')
        sum ^= ask(POISON);
    if (n >= 1 && g_buf[0] == 'W') {
        const uint32_t before = bells;
        while (bells == before)
            __asm__ volatile("wfi");   /* nothing rings: every machine waits */
    }
    if (n >= 1 && g_buf[0] == 'L')
        for (;;)
            g_sink++;                  /* planted bug: endless loop */
    if (n >= 4 && g_buf[0] == 'F' && g_buf[1] == 'U' && g_buf[2] == 'Z' && g_buf[3] == '?')
        fuzz_panic();
    g_sink = sum;
}

int main(void)
{
    bell_on();
    puts_("fuzzpair: ready\n");
    for (;;)
        fuzz_iteration();
}

#endif
