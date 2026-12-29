/*
 * i2ctest.c - A guest driver of an I2C bus whose target is changed under it (rv32-test
 * -o i2c=1, uam/i2c.h; tests/meson.build's I2C rows: the run, snapshot-check, test_cut,
 * restore-repeat, i2c-run.sh).
 *
 * work() runs rounds of transactions through the controller (tests/boards/i2c_dev.h), each
 * step a command that takes some ticks, waited for by polling or asleep for its interrupt:
 * bytes written behind a pointer and read back after a repeated start, at the two memories
 * that share address 0x50 and at whatever sits in the slot at 0x51; an address nobody has;
 * a read-only byte. It asks the slot's control for changes (the other memory, none, the
 * first) some ticks ahead, so that they fall between transactions and in the middle of them,
 * between any two bytes. uam-run --plug i2cslot=... changes the slot beside it.
 *
 * What it checks: a start is acknowledged at 0x51 exactly while the slot holds something, at
 * 0x50 always, elsewhere never; a transaction the slot did not change under stores what it
 * was given in the memory that was in and reads what was stored there, whatever was in
 * between; once a byte of a transaction was not acknowledged none after it is; the
 * read-only byte is not acknowledged and does not change. (That whatever comes into the slot
 * in the middle hears nothing more of the transaction is i2c-run.sh's to check, in the
 * trace, and test_i2c's.) It prints what it counted and "i2c: PASS" and ends with status 0.
 * The counts are a function of the run alone.
 */
#include <stdint.h>

#define UART0     0x10000000u
#define FINISHER  0x00100000u
#define PLIC      0x0C000000u
#define I2CCTL    0x10070000u
#define SLOTCTL   0x10071000u
#define I2C_IRQ   23u
#define SLOT_IRQ  24u
#define REG8(a)   (*(volatile uint8_t *)(uintptr_t)(a))
#define REG32(a)  (*(volatile uint32_t *)(uintptr_t)(a))

#define ROUNDS 90u
#define SHARED 0x50u
#define SLOT   0x51u
#define NOBODY 0x23u
#define RO     0xF0u

enum { START = 1, WRITE = 2, READ = 4, STOP = 8, LAST = 16 };

#define csr_read(csr) ({ uint32_t v_; __asm__ volatile("csrr %0, " #csr : "=r"(v_)); v_; })

static volatile uint32_t done, status, i2c_irqs, slot_irqs;
static uint32_t bad, cut, nacks, asleep;
/* What the memories hold: [0] the pair at 0x50 (the AND of the two), [1] and [2] the
 * slot's; known: 0 where a change came in the middle of a write. */
static uint8_t model[3][256], known[3][256];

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
    if (src == I2C_IRQ) {
        status = REG32(I2CCTL + 0x0C);
        REG32(I2CCTL + 0x0C) = 2;
        i2c_irqs++;
        done = 1;
    } else if (src == SLOT_IRQ) {
        slot_irqs++;
        REG32(SLOTCTL + 0x0C) = 0;
    }
    if (src)
        REG32(PLIC + 0x200004) = src;
    return epc;
}

/* One command, to its end; whether it was acknowledged. */
static uint32_t run(uint32_t cmd)
{
    done = 0;
    REG32(I2CCTL + 0x08) = cmd;
    if (asleep) {
        __asm__ volatile("csrci mstatus, 8");
        while (!done)
            __asm__ volatile("wfi\ncsrsi mstatus, 8\nnop\ncsrci mstatus, 8");
        __asm__ volatile("csrsi mstatus, 8");
    } else {
        while (!((status = REG32(I2CCTL + 0x0C)) & 2))
            ;
        REG32(I2CCTL + 0x0C) = 2;
    }
    return !(status & 4);
}

static uint32_t start(uint32_t addr, uint32_t read)
{
    REG32(I2CCTL + 0x00) = addr | read << 7;
    return run(START);
}

static uint32_t put(uint32_t v)
{
    REG32(I2CCTL + 0x04) = v;
    return run(WRITE);
}

static uint32_t get(uint32_t last)
{
    run(READ | (last ? LAST | STOP : 0));
    return REG32(I2CCTL + 0x04);
}

static uint32_t changes(void) { return REG32(SLOTCTL + 0x0C); }

/* The memory behind addr: 0 the pair, 1 or 2 what is in the slot; 3: nothing. */
static uint32_t which(uint32_t addr)
{
    const uint32_t in = REG32(SLOTCTL);
    return addr == SHARED ? 0 : in ? in : 3;
}

/* Between the pointer and the first byte of every transaction that writes: where a fuzz run
 * begins inside one (--fuzz-begin sym:midway). */
void midway(void);
__attribute__((noinline)) void midway(void) { __asm__ volatile(""); }

/* n bytes written from pointer p on. Of a transaction a change fell in, bytes that were
 * acknowledged come before those that were not, and which memory has them is not known. */
static uint32_t store(uint32_t addr, uint32_t p, uint32_t n, uint32_t v)
{
    const uint32_t c = changes(), k = which(addr);
    uint32_t acks = start(addr, 0), all = acks, over = !acks;
    if (put(p) && over)
        bad++;
    midway();
    for (uint32_t j = 0; j < n; j++) {
        const uint32_t ack = put((v + 29 * j) & 0xFF);
        if (ack && over)
            bad++;
        over |= !ack;
        all &= ack;
        acks += ack;
    }
    run(STOP);
    if (addr == SHARED || changes() == c) {
        if (all != (k < 3))
            bad++;
        for (uint32_t j = 0; j < n && k < 3; j++) {
            model[k][p + j] = (uint8_t)(v + 29 * j);
            known[k][p + j] = 1;
        }
        nacks += !all;
    } else {
        for (uint32_t j = 0; j < n; j++)
            known[1][p + j] = known[2][p + j] = 0;
        cut++;
    }
    return acks;
}

static uint32_t load(uint32_t addr, uint32_t p, uint32_t n, uint32_t sum)
{
    uint8_t got[8];
    const uint32_t c = changes(), k = which(addr);
    start(addr, 0);
    put(p);
    const uint32_t ack = start(addr, 1);   /* a repeated start */
    for (uint32_t j = 0; j < n; j++)
        got[j] = (uint8_t)get(j == n - 1);
    if (addr != SHARED && changes() != c) {
        cut++;
        return sum;
    }
    if (ack != (k < 3))
        bad++;
    for (uint32_t j = 0; j < n; j++) {
        if (k == 3 ? got[j] != 0xFF : known[k][p + j] && got[j] != model[k][p + j])
            bad++;
        sum = sum * 31u + got[j];
    }
    return sum;
}

uint32_t work(void);
__attribute__((noinline)) uint32_t work(void)
{
    static const uint8_t next[8] = { 2, 0, 1, 2, 1, 0, 2, 1 };
    uint32_t sum = 0;
    for (uint32_t i = 0; i < ROUNDS; i++) {
        asleep = i >> 1 & 1;
        REG32(I2CCTL + 0x10) = asleep;
        REG32(I2CCTL + 0x14) = i % 9 ? i * 13 % 160 : 0;   /* 0: at once, in the write */
        if (i % 3 == 1) {
            REG32(SLOTCTL + 0x04) = i * 97 % 1500;
            REG32(SLOTCTL) = next[i / 3 % 8];
        }
        const uint32_t p = i * 37 % 200, n = 1 + i % 4;
        sum += store(SLOT, p, n, sum + i);
        sum = load(SLOT, i * 53 % 220, 1 + i % 3, sum);
        if (i % 4 == 0)
            sum += store(SHARED, p, n, sum ^ i);
        if (i % 4 == 1)
            sum = load(SHARED, i * 41 % 230, n, sum);
        if (i % 8 == 3 && (start(NOBODY, i >> 3 & 1) || get(1) != 0xFF))
            bad++;
        if (i % 8 == 7) {   /* a read-only byte: not acknowledged, and as it was */
            if (!start(SHARED, 0) || !put(RO + i % 16) || put(i) || run(WRITE | STOP))
                bad++;
            sum = load(SHARED, RO + i % 16, 1, sum);
        }
    }
    return sum;
}

int main(void);
int main(void)
{
    for (uint32_t i = 0; i < 256; i++) {
        model[0][i] = (uint8_t)(0x80 + 7 * i) & 0x7F;
        model[1][i] = (uint8_t)(0x11 + 7 * i);
        model[2][i] = (uint8_t)(0x22 + 7 * i);
        known[0][i] = known[1][i] = known[2][i] = 1;
    }
    REG32(PLIC + 4 * I2C_IRQ) = 1;
    REG32(PLIC + 4 * SLOT_IRQ) = 1;
    REG32(PLIC + 0x2000) = 1u << I2C_IRQ | 1u << SLOT_IRQ;
    REG32(PLIC + 0x200000) = 0;
    __asm__ volatile("csrw mie, %0" :: "r"(1u << 11));
    __asm__ volatile("csrsi mstatus, 8");
    const uint32_t sum = work();
    __asm__ volatile("csrci mstatus, 8");
    putnum("i2c: sum ", sum);
    putnum(" changes ", changes());
    putnum(" cut ", cut);
    putnum(" nacks ", nacks);
    putnum(" i2c irqs ", i2c_irqs);
    putnum(" slot irqs ", slot_irqs);
    putnum(" bad ", bad);
    if (!i2c_irqs || !slot_irqs || !cut || !nacks)
        bad++;
    puts_(bad ? "\r\ni2c: FAIL\r\n" : "\r\ni2c: PASS\r\n");
    finish(bad ? 1 : 0);
    return 0;
}
