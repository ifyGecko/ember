/*
 * spitest.c - A guest driver of an SPI bus whose target is changed under it (rv32-test
 * -o spi=1, uam/spi.h; tests/meson.build's SPI rows: the run, snapshot-check, test_cut,
 * restore-repeat, spi-run.sh).
 *
 * work() runs rounds of frames through the controller (tests/boards/spi_dev.h): a select goes
 * up, a command and an address go out, then data goes both ways, in words of 8, 16 and 32
 * bits, each taking some ticks, waited for by polling or asleep for its interrupt; then the
 * select goes down. A frame may go to several memories at once: the one at position 0, whatever
 * sits in the slot at position 1, the one at position 2, which is selected by a pin of another
 * device (the output "hold" of the slot's control), and position 3, which is open. The guest
 * asks the slot's control for changes (the other memory, none, the first) some ticks ahead, so
 * that they fall between frames and in the middle of them, between any two words, the select
 * staying up over them. uam-run --plug spislot=... changes the slot beside it.
 *
 * What it checks: a frame no change fell in reads the AND of what is stored in the memories it
 * selects, ones where there is none, and stores what it sends in each of them and in no
 * other; a write brings back what stood there; a memory not selected, or sent words it does
 * not take (another mode, 12 bits), keeps what it has; what comes into the slot in the middle
 * of a frame stores nothing of the frame's rest: that is no command. It prints what it counted
 * and "spi: PASS" and ends with status 0. The counts are a function of the run alone.
 */
#include <stdint.h>

#define UART0     0x10000000u
#define FINISHER  0x00100000u
#define PLIC      0x0C000000u
#define SPICTL    0x10080000u
#define SLOTCTL   0x10081000u
#define SPI_IRQ   25u
#define SLOT_IRQ  26u
#define REG8(a)   (*(volatile uint8_t *)(uintptr_t)(a))
#define REG32(a)  (*(volatile uint32_t *)(uintptr_t)(a))

#define ROUNDS 90u

/* What a frame selects. */
enum { MEM0 = 1, SLOT = 2, MEM3 = 4, OPEN = 8 };
enum { READ = 0x90, WRITE = 0xA0 };

#define csr_read(csr) ({ uint32_t v_; __asm__ volatile("csrr %0, " #csr : "=r"(v_)); v_; })

static volatile uint32_t done, spi_irqs, slot_irqs;
static uint32_t bad, cut, empty, asleep, mode;
/* What the memories hold: [0] and [3] those of their own positions, [1] and [2] the slot's;
 * known: 0 where a change came in the middle of a write. */
static uint8_t model[4][256], known[4][256];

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

static void putnum(const char *name, uint32_t v)
{
    char b[12];
    int i = 0;
    puts_(name);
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
    const uint32_t cause = csr_read(mcause), epc = csr_read(mepc);
    if (cause != 0x8000000Bu)
        finish(0x40u + (cause & 0x1F));
    const uint32_t src = REG32(PLIC + 0x200004);
    if (src == SPI_IRQ) {
        REG32(SPICTL + 0x0C) = 2;
        spi_irqs++;
        done = 1;
    } else if (src == SLOT_IRQ) {
        slot_irqs++;
        REG32(SLOTCTL + 0x0C) = 0;
    }
    if (src)
        REG32(PLIC + 0x200004) = src;
    return epc;
}

static uint32_t changes(void) { return REG32(SLOTCTL + 0x0C); }

/* `who` selected, the others not. */
static void select(uint32_t who)
{
    REG32(SPICTL + 0x08) = who & (MEM0 | SLOT | OPEN);
    REG32(SLOTCTL + 0x14) = who >> 2 & 1;
}

/* One word, to its end: what came back. */
static uint32_t word(uint32_t v, uint32_t bits)
{
    done = 0;
    REG32(SPICTL + 0x04) = bits | mode << 8 | asleep << 16;
    REG32(SPICTL + 0x00) = v;
    if (asleep) {
        __asm__ volatile("csrci mstatus, 8");
        while (!done)
            __asm__ volatile("wfi\ncsrsi mstatus, 8\nnop\ncsrci mstatus, 8");
        __asm__ volatile("csrsi mstatus, 8");
    } else {
        while (!(REG32(SPICTL + 0x0C) & 2))
            ;
        REG32(SPICTL + 0x0C) = 2;
    }
    return REG32(SPICTL + 0x00);
}

/* The memories a frame to `who` reaches: bit k for model[k]. */
static uint32_t reached(uint32_t who)
{
    const uint32_t in = who & SLOT ? REG32(SLOTCTL) : 0;
    return (who & MEM0 ? 1u : 0) | (in ? 1u << in : 0) | (who & MEM3 ? 8u : 0);
}

/* Between the address and the data of every frame that writes: where a fuzz run begins
 * inside one (--fuzz-begin sym:midway). */
void midway(void);
__attribute__((noinline)) void midway(void) { __asm__ volatile(""); }

/* Whether v is what the memories `in` send at p: the AND; ones if there are none. */
static uint32_t right(uint32_t in, uint32_t p, uint32_t v)
{
    uint32_t want = 0xFF;
    for (uint32_t k = 0; k < 4; k++)
        if (in >> k & 1) {
            if (!known[k][p])
                return 1;
            want &= model[k][p];
        }
    return v == want;
}

/* A frame to `who`: `bytes` bytes from p on in words of `bits`, read, or written (v on, each
 * below 0x80: no command to a memory that comes in now). The bytes that came back go into the
 * sum. */
static uint32_t frame(uint32_t who, uint32_t cmd, uint32_t p, uint32_t bytes, uint32_t bits,
                      uint32_t v)
{
    uint8_t sent[8], got[8];
    if (p == READ || p == WRITE)   /* nor is the address one */
        p++;
    const uint32_t c = changes(), in = reached(who);
    uint32_t sum = 0;
    select(who);
    if (p & 1) {
        word(cmd << 8 | p, 16);
    } else {
        word(cmd, 8);
        word(p, 8);
    }
    if (cmd == WRITE)
        midway();
    for (uint32_t j = 0; j < bytes; j += bits / 8) {
        uint32_t w = 0;
        for (uint32_t b = 0; b < bits / 8; b++) {
            sent[j + b] = (v + 29 * (j + b)) & 0x7F;
            w = w << 8 | sent[j + b];
        }
        w = word(w, bits);
        for (uint32_t b = bits / 8; b--; w >>= 8)
            got[j + b] = (uint8_t)w;
    }
    select(0);
    const uint32_t moved = who & SLOT && changes() != c;
    cut += moved;
    empty += !moved && who & SLOT && !(in & 6);
    for (uint32_t j = 0; j < bytes; j++) {
        if (!moved && !right(in, p + j, got[j]))
            bad++;
        for (uint32_t k = 0; k < 4 && cmd == WRITE; k++) {
            const uint32_t slots = k == 1 || k == 2;
            if (moved && slots) {
                known[k][p + j] = 0;
            } else if (in >> k & 1) {
                model[k][p + j] = sent[j];
                known[k][p + j] = 1;
            }
        }
        sum = sum * 31u + got[j];
    }
    return sum;
}

uint32_t work(void);
__attribute__((noinline)) uint32_t work(void)
{
    static const uint8_t next[8] = { 2, 0, 1, 2, 1, 0, 2, 1 };
    static const uint8_t both[4] = { SLOT, MEM0 | MEM3, SLOT | MEM3, MEM0 | SLOT | MEM3 | OPEN };
    static const uint8_t alone[4] = { MEM0, MEM3, OPEN, 0 };
    uint32_t sum = 0;
    for (uint32_t i = 0; i < ROUNDS; i++) {
        asleep = i >> 1 & 1;
        REG32(SPICTL + 0x10) = i % 9 ? i * 13 % 160 : 0;   /* 0: at once, in the write */
        if (i % 3 == 1) {
            REG32(SLOTCTL + 0x04) = i * 97 % 1500;
            REG32(SLOTCTL) = next[i / 3 % 8];
        }
        const uint32_t p = i * 37 % 240, bits = 8u << i % 3, n = i & 4 ? 8 : 4;
        sum = sum * 31u + frame(SLOT, WRITE, p, n, bits, sum + i);
        sum = sum * 31u + frame(SLOT, READ, i % 5 ? p : i * 53 % 240, n, 8u << i / 3 % 3, 0);
        sum = sum * 31u + frame(both[i % 4], i & 8 ? READ : WRITE, i * 41 % 240, 4, bits, i);
        sum = sum * 31u + frame(alone[i / 2 % 4], i & 1 ? READ : WRITE, i * 59 % 240, 4, bits,
                                sum ^ i);
        if (i % 8 == 7) {   /* words the memories do not take: ones, and nothing stored */
            mode = 1 + (i >> 3 & 1);
            select(MEM0 | MEM3);
            if (word(WRITE << 8 | p, 16) != 0xFFFF || word(0, 8) != 0xFF)
                bad++;
            select(0);
            mode = 3;
            select(MEM0 | MEM3);
            word(WRITE << 8 | p, 16);
            if (word(0, 12) != 0xFFF || word(0, 8) != 0xFF)
                bad++;
            select(0);
            sum = sum * 31u + frame(MEM0 | MEM3, READ, p, 4, 32, 0);
            mode = 0;
        }
    }
    return sum;
}

int main(void);
int main(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        model[0][i] = (uint8_t)(0x80 + 7 * i);
        model[1][i] = (uint8_t)(0x11 + 7 * i);
        model[2][i] = (uint8_t)(0x22 + 7 * i);
        model[3][i] = (uint8_t)(0x80 + 7 * i) & 0x7F;
        known[0][i] = known[1][i] = known[2][i] = known[3][i] = 1;
    }
    REG32(PLIC + 4 * SPI_IRQ) = 1;
    REG32(PLIC + 4 * SLOT_IRQ) = 1;
    REG32(PLIC + 0x2000) = 1u << SPI_IRQ | 1u << SLOT_IRQ;
    REG32(PLIC + 0x200000) = 0;
    __asm__ volatile("csrw mie, %0" :: "r"(1u << 11));
    __asm__ volatile("csrsi mstatus, 8");
    uint32_t sum = work();
    for (uint32_t i = 0; i < 256 - 8; i += 8)   /* what is left in each, but a slot's address */
        sum = sum * 31u + frame(MEM0, READ, i, 8, 32, 0) + frame(MEM3, READ, i, 8, 32, 0)
              + frame(SLOT, READ, i, 8, 32, 0);
    __asm__ volatile("csrci mstatus, 8");
    putnum("spi: sum ", sum);
    putnum(" changes ", changes());
    putnum(" cut ", cut);
    putnum(" empty ", empty);
    putnum(" spi irqs ", spi_irqs);
    putnum(" slot irqs ", slot_irqs);
    putnum(" bad ", bad);
    if (!spi_irqs || !slot_irqs || !cut || !empty)
        bad++;
    puts_(bad ? "\r\nspi: FAIL\r\n" : "\r\nspi: PASS\r\n");
    finish(bad ? 1 : 0);
    return 0;
}
