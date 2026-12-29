/*
 * slottest.c - A guest whose card is changed under it (rv32-test -o slot=1, uam/slot.h;
 * tests/meson.build's slot rows: the run, snapshot-check, test_cut, restore-repeat, --plug).
 *
 * work() runs rounds that use whatever is in the slot: read its id, start its timer, store to
 * its memory and read back, read its total through the slot's control; and it asks the
 * control for changes (the other card, none, the first) some ticks ahead, so that they fall
 * inside the rounds. In some rounds it sleeps until the slot changes or a time runs out. The
 * runner's --plug changes the slot beside it, at any tick: every check holds whoever asked.
 *
 * What it checks: an access to the slot either faults (load or store access fault: it is
 * empty) or is served by one of the two cards; a word of a card's memory reads as last
 * written to that card, whatever was in between; a card's registers are at their reset
 * values when it comes in; the control's "total" reads as nothing exactly while nothing is
 * in; interrupts come from what is in. It prints what it counted and "slot: PASS" and ends
 * with status 0. The counts are a function of the run alone: two runs, or a run and its
 * pieces, print the same line.
 */
#include <stdint.h>

#define UART0     0x10000000u
#define FINISHER  0x00100000u
#define CLINT     0x02000000u
#define PLIC      0x0C000000u
#define SLOTCTL   0x10060000u
#define CARD      0x22000000u
#define CARD_RAM  0x22001000u
#define CARD_IRQ  21u
#define SLOT_IRQ  22u
#define REG8(a)   (*(volatile uint8_t *)(uintptr_t)(a))
#define REG32(a)  (*(volatile uint32_t *)(uintptr_t)(a))

#define ROUNDS 240u
#define WORDS  64u

#define csr_read(csr) ({ uint32_t v_; __asm__ volatile("csrr %0, " #csr : "=r"(v_)); v_; })

static volatile uint32_t serving, faulted, card_irqs, slot_irqs, timed_out;
static uint32_t faults, bad, moved, model[2][WORDS], known[2][WORDS];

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

static void timer_off(void) { REG32(CLINT + 0x4004) = 0xFFFFFFFFu; }

static void timer_in(uint32_t delta)
{
    const uint32_t lo = REG32(CLINT + 0xBFF8);
    timer_off();
    REG32(CLINT + 0x4000) = lo + delta;
    REG32(CLINT + 0x4004) = lo + delta < lo;
}

static uint32_t get(uint32_t a)
{
    uint32_t v = 0xFFFFFFFFu;
    __asm__ volatile(".option push\n.option norvc\nlw %0, 0(%1)\n.option pop" : "+r"(v) : "r"(a));
    return v;
}

static void put(uint32_t a, uint32_t v)
{
    __asm__ volatile(".option push\n.option norvc\nsw %0, 0(%1)\n.option pop" :: "r"(v), "r"(a));
}

/* An access fault is the slot empty: noted, and the access (one of the 4-byte instructions
 * below) stepped over. An interrupt: the timer, the card's or the slot's. The card may be
 * gone when its interrupt is served, and the handler's own access faults: that trap comes
 * back here, is not counted, and leaves the outer one its return address, read first. */
uint32_t trap_handler(uint32_t *frame);
uint32_t trap_handler(uint32_t *frame)
{
    (void)frame;
    const uint32_t cause = csr_read(mcause), epc = csr_read(mepc);
    if (cause == 0x80000007u) {
        timer_off();
        timed_out = 1;
        return epc;
    }
    if (cause == 0x8000000Bu) {
        const uint32_t src = REG32(PLIC + 0x200004);
        if (src == CARD_IRQ) {
            card_irqs++;
            serving = 1;
            put(CARD + 0x10, 1);
            serving = 0;
        } else if (src == SLOT_IRQ) {
            slot_irqs++;
            REG32(SLOTCTL + 0x0C) = 0;
        }
        if (src)
            REG32(PLIC + 0x200004) = src;
        return epc;
    }
    if ((cause != 5 && cause != 7) || (csr_read(mtval) & 0xFFFFE000u) != CARD)
        finish(0x40u + (cause & 0x1F));
    if (!serving)
        faulted++;
    return epc + 4;
}

/* Which card is in: 0 or 1; 2: none. Anything else is wrong. */
static uint32_t which(void)
{
    const uint32_t before = faulted, id = get(CARD);
    if (faulted != before) {
        faults++;
        return 2;
    }
    if (id - 0xCA2D0001u > 1) {
        bad++;
        return 2;
    }
    return id - 0xCA2D0001u;
}

/* The changes of the slot so far: two equal readings around an access say that it was one
 * card's. */
static uint32_t changes(void) { return REG32(SLOTCTL + 0x0C); }

static uint32_t memory(uint32_t i, uint32_t sum)
{
    const uint32_t w = i * 7 % WORDS, r = (i * 5 + 3) % WORDS;
    uint32_t n = changes();
    uint32_t k = which();
    const uint32_t v = i * 0x9E3779B9u ^ sum;
    put(CARD_RAM + 4 * w, v);
    if (changes() != n) {   /* whose store it was is not known: either's word may differ */
        known[0][w] = known[1][w] = 0;
        moved++;
    } else if (k < 2) {
        model[k][w] = v;
        known[k][w] = 1;
    }
    n = changes();
    k = which();
    const uint32_t got = get(CARD_RAM + 4 * r);
    if (changes() == n && k < 2) {
        if (known[k][r] && got != model[k][r])
            bad++;
        sum = sum * 31u + got;
    }
    return sum;
}

static uint32_t timer(uint32_t i, uint32_t sum)
{
    const uint32_t n = changes();
    const uint32_t k = which(), ctrl = get(CARD + 0x04);
    if (k == 2 || changes() != n)
        return sum;
    if (!(ctrl & 1)) {   /* it came in: as a reset leaves it */
        const uint32_t period = get(CARD + 0x08), count = get(CARD + 0x0C);
        if (changes() == n && (period != 1000 || count))
            bad++;
        put(CARD + 0x08, 300 + i * 7 % 201);   /* well over what serving one takes */
        put(CARD + 0x04, 3);
    }
    return sum + get(CARD + 0x0C);
}

static uint32_t total(uint32_t sum)
{
    const uint32_t n = changes();
    const uint32_t in = REG32(SLOTCTL), t = REG32(SLOTCTL + 0x10), p = REG32(SLOTCTL + 0x08);
    if (changes() == n && ((in == 0) != (t == 0xFFFFFFFFu) || (in != 0) != p))
        bad++;
    return sum + t;
}

/* Asleep until the slot changes, or 3000 ticks. */
static void wait_change(void)
{
    const uint32_t n = slot_irqs;
    timed_out = 0;
    timer_in(3000);
    __asm__ volatile("csrci mstatus, 8");
    while (slot_irqs == n && !timed_out)
        __asm__ volatile("wfi\ncsrsi mstatus, 8\nnop\ncsrci mstatus, 8");
    __asm__ volatile("csrsi mstatus, 8");
    timer_off();
}

uint32_t work(void);
__attribute__((noinline)) uint32_t work(void)
{
    uint32_t sum = 0;
    static const uint8_t next[8] = { 2, 0, 1, 2, 1, 0, 2, 1 };
    for (uint32_t i = 0; i < ROUNDS; i++) {
        if (i % 6 == 2) {
            REG32(SLOTCTL + 0x04) = i * 53 % 700;
            REG32(SLOTCTL) = next[i / 6 % 8];
            if (i % 12 == 2)
                wait_change();
        }
        if (i % 40 == 17)
            REG32(SLOTCTL + 0x14) = i / 40 & 1;   /* the card's counting held, or let go */
        sum = memory(i, sum);
        sum = timer(i, sum);
        sum = total(sum);
    }
    return sum;
}

int main(void);
int main(void)
{
    timer_off();
    REG32(PLIC + 4 * CARD_IRQ) = 1;
    REG32(PLIC + 4 * SLOT_IRQ) = 1;
    REG32(PLIC + 0x2000) = 1u << CARD_IRQ | 1u << SLOT_IRQ;
    REG32(PLIC + 0x200000) = 0;
    __asm__ volatile("csrw mie, %0" :: "r"(1u << 7 | 1u << 11));
    __asm__ volatile("csrsi mstatus, 8");
    const uint32_t sum = work();
    __asm__ volatile("csrci mstatus, 8");
    putnum("slot: sum ", sum);
    putnum(" changes ", changes());
    putnum(" faults ", faults);
    putnum(" moved ", moved);
    putnum(" card irqs ", card_irqs);
    putnum(" slot irqs ", slot_irqs);
    putnum(" ticks ", REG32(SLOTCTL + 0x18));
    if (!card_irqs || !slot_irqs || !faults)
        bad++;
    puts_(bad ? "\r\nslot: FAIL\r\n" : "\r\nslot: PASS\r\n");
    finish(bad ? 1 : 0);
    return 0;
}
