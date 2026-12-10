/*
 * domaintest.c - Reset domains on rv32-domain-test (tests/boards/test_boards.c), -o cpus=2.
 *
 * Domain "blk" holds hart1 and latch1, domain "sub" inside it latch2; hart0 and latch0
 * are under none. hart1 counts its starts in RAM (which a reset keeps) and then counts
 * on. hart0 writes every latch, pulses "sub" (latch2 alone resets), then "blk" (latch1,
 * latch2 and hart1 reset: hart1 starts again), checking after each that what is outside
 * kept its state, and finishes with the result.
 */
#include <stdint.h>

#define UART0     0x10000000u
#define FINISHER  0x00100000u
#define LATCH(i)  (0x10020000u + 0x100u * (i))
#define RSTCTL    0x10020400u

static inline void w32(uint32_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline uint32_t r32(uint32_t a) { return *(volatile uint32_t *)a; }

static volatile uint32_t starts1;   /* hart1's starts */
static volatile uint32_t count1;    /* hart1's work, counted on */

static void puts_(const char *s)
{
    while (*s)
        w32(UART0, (uint8_t)*s++);
}

static void put_hex(uint32_t v)
{
    for (int i = 28; i >= 0; i -= 4)
        w32(UART0, (uint8_t)"0123456789abcdef"[(v >> i) & 15]);
}

static unsigned failures;

static void check(const char *what, uint32_t got, uint32_t want)
{
    puts_(what);
    puts_(" = ");
    put_hex(got);
    if (got != want) {
        puts_(" FAIL, want ");
        put_hex(want);
        failures++;
    }
    puts_("\n");
}

/* hart0 waits for hart1 to have started n times and to have counted on past `past`. */
static int wait_hart1(uint32_t n, uint32_t past)
{
    for (uint32_t spin = 0; spin < 1000000u; spin++)
        if (starts1 == n && count1 > past)
            return 1;
    return 0;
}

void smp_main(unsigned id);
void smp_main(unsigned id)
{
    if (id == 1) {
        starts1 = starts1 + 1;
        count1 = 0;
        for (;;)
            count1 = count1 + 1;
    }
    if (id != 0)
        for (;;)
            __asm__ volatile("wfi");

    check("hart1 started", (uint32_t)wait_hart1(1, 100), 1);
    w32(LATCH(0), 0xA0);
    w32(LATCH(1), 0xA1);
    w32(LATCH(2), 0xA2);

    puts_("pulse sub\n");
    w32(RSTCTL + 4, 1);
    check("latch0", r32(LATCH(0)), 0xA0);
    check("latch1", r32(LATCH(1)), 0xA1);
    check("latch2", r32(LATCH(2)), 0);
    check("latch2 domain resets", r32(LATCH(2) + 4), 1);
    uint32_t before = count1;
    check("hart1 ran on", (uint32_t)wait_hart1(1, before + 100), 1);

    puts_("pulse blk\n");
    w32(LATCH(2), 0xB2);
    w32(RSTCTL, 1);
    check("latch0", r32(LATCH(0)), 0xA0);
    check("latch1", r32(LATCH(1)), 0);
    check("latch2", r32(LATCH(2)), 0);
    check("latch0 domain resets", r32(LATCH(0) + 4), 0);
    check("latch1 domain resets", r32(LATCH(1) + 4), 1);
    check("latch2 domain resets", r32(LATCH(2) + 4), 2);
    check("latch1 system resets", r32(LATCH(1) + 8), r32(LATCH(0) + 8));
    check("hart1 started again", (uint32_t)wait_hart1(2, 100), 1);

    puts_(failures ? "domain test: FAIL\n" : "domain test: pass\n");
    w32(FINISHER, failures ? ((failures << 16) | 0x3333u) : 0x5555u);
    for (;;)
        __asm__ volatile("wfi");
}

/* No interrupt is enabled: a trap is a failure. */
void smp_trap(void);
void smp_trap(void)
{
    puts_("domain test: unexpected trap\n");
    w32(FINISHER, (0xEEu << 16) | 0x3333u);
    for (;;)
        __asm__ volatile("wfi");
}
