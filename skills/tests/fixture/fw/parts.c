/*
 * parts.c - firmware for the fixture board's -o parts=1: talks to each part once, then watches
 * the slots and the drive for a while and says what changes. The console is uart1 (stride).
 */
#include <stdint.h>
volatile uint32_t g_ticks;
#define W(a) (*(volatile uint32_t *)(0xa0000000u | (a)))
#define B(a) (*(volatile uint8_t *)(0xa0000000u | (a)))
#define I2C  0x18080000u
#define SPI  0x18090000u
#define CARD 0x180a0000u
#define DISK 0x180b0000u
#define INTC 0x18050000u

static void putc_(char c) { while (!(B(0x18020017) & 0x20)); B(0x18020003) = c; }
static void puts_(const char *s) { for (; *s; s++) putc_(*s); }
static void hex(uint32_t v) { for (int i = 28; i >= 0; i -= 4) putc_("0123456789abcdef"[(v >> i) & 15]); }

/* one command of the I2C controller; 0: acknowledged */
static int i2c(uint32_t cmd, uint32_t data)
{
    W(I2C + 4) = data;
    W(I2C + 0) = cmd;
    while (!(W(I2C + 8) & 2));
    uint32_t st = W(I2C + 8);
    W(I2C + 8) = 2;
    return (st & 4) != 0;
}

/* n bytes from the start of the memory at addr; 0: nobody answered */
static int i2c_get(uint8_t addr, char *to, int n)
{
    if (i2c(1, addr << 1)) { i2c(2, 0); return 0; }
    i2c(16, 0);
    i2c(1, addr << 1 | 1);
    for (int i = 0; i < n; i++) {
        i2c(i == n - 1 ? 4 | 8 : 4, 0);
        to[i] = (char)W(I2C + 4);
    }
    i2c(2, 0);
    to[n] = 0;
    return 1;
}

static uint8_t spi(uint8_t out)
{
    W(SPI + 0) = out;
    while (!(W(SPI + 8) & 2));
    W(SPI + 8) = 2;
    return (uint8_t)W(SPI + 0);
}

static void spi_begin(uint8_t cmd, uint16_t at)
{
    W(SPI + 4) = 1;
    spi(cmd); spi((uint8_t)(at >> 8)); spi((uint8_t)at);
}

/* a sector between lba and phys; the status without BUSY */
static uint32_t disk(uint32_t cmd, uint32_t lba, uint32_t phys)
{
    W(DISK + 0) = lba;
    W(DISK + 4) = phys;
    W(DISK + 8) = cmd;
    uint32_t st;
    while ((st = W(DISK + 0xc)) & 1);
    W(DISK + 0xc) = 2 | 4;
    return st & (2 | 4);
}

static void card_line(uint32_t id)
{
    W(INTC) = 1u << 5;                              /* forget the edges: the level is left */
    puts_("card "); hex(id); puts_(W(INTC) & 1u << 5 ? " present\n" : " absent\n");
}

/* Watches the slots and the drive. The tests' --fuzz-begin. */
__attribute__((noinline)) void parts_watch(uint32_t id)
{
    char s[8];
    int module = 0;
    for (int n = 0; n < 60; n++) {                  /* a round is some 250 ticks and up */
        uint32_t now = W(CARD);                     /* an empty slot: the window under it, 0 */
        if (now != id) card_line(now);
        id = now;
        if (W(DISK + 0xc) & 8) {
            W(DISK + 0xc) = 8;
            puts_("disk "); hex(W(DISK + 0x10)); puts_("\n");
        }
        int got = i2c_get(0x51, s, 4);
        if (got != module) { puts_("module "); puts_(got ? s : "gone"); puts_("\n"); }
        module = got;
    }
}

void cmain(uint32_t a0)
{
    char s[8];
    (void)a0;
    puts_("parts\ni2c 50 ");
    puts_(i2c_get(0x50, s, 4) ? s : "none");
    puts_(" 51 ");
    puts_(i2c_get(0x51, s, 4) ? s : "none");
    spi_begin(3, 0);
    for (int i = 0; i < 4; i++) s[i] = (char)spi(0);
    W(SPI + 4) = 0;
    puts_("\nspi "); puts_(s);
    spi_begin(2, 0x123); spi('o'); spi('k'); W(SPI + 4) = 0;
    spi_begin(3, 0x123); s[0] = (char)spi(0); s[1] = (char)spi(0); s[2] = 0; W(SPI + 4) = 0;
    puts_(" "); puts_(s);
    volatile uint32_t *out = (uint32_t *)0xa0310000, *in = (uint32_t *)0xa0320000;
    for (int i = 0; i < 128; i++) out[i] = 0x51000000u + i;
    uint32_t st = disk(2, 7, 0x00310000) | disk(1, 7, 0x00320000);
    int same = 1;
    for (int i = 0; i < 128; i++) same &= in[i] == out[i];
    puts_("\ndisk "); hex(W(DISK + 0x10)); puts_(st == 2 && same ? " ok" : " BAD");
    puts_(disk(1, 0x1000, 0x00320000) & 4 ? " beyond refused\n" : " BAD\n");
    uint32_t id = W(CARD);
    card_line(id);
    W(CARD + 4) = 700;                              /* an event each 700 ticks */
    while (W(CARD + 8) < 3);
    puts_(W(INTC) & 1u << 4 ? "card irq\nwatching\n" : "card no irq\nwatching\n");
    parts_watch(id);
    puts_("end\n");
    W(0x1fd00010) = 0x5555;
    for (;;);
}
