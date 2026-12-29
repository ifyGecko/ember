/*
 * disktest.c - A guest driver of a disk whose medium is changed under it (rv32-test -o disk=1,
 * uam/media.h; tests/meson.build's disk rows: the run, snapshot-check, test_cut,
 * restore-repeat, disk-run.sh).
 *
 * work() runs rounds of requests on the disk (tests/boards/disk.h): reads and writes of one to
 * four sectors, one at a time or two in line, each taking some ticks, waited for by polling or
 * asleep for the interrupt. The guest asks for changes of the medium (the other one, none, the
 * first) some ticks ahead, so that they fall between requests and while some wait. uam-run
 * --medium disk0.a=... changes it beside it.
 *
 * What it checks: a request that ended well read what was last written to the medium that was
 * in, or 0 where nothing was, and wrote its sectors and no other; one whose medium was taken
 * out ended so, brought nothing and stored nothing; one beyond the medium was refused; what was
 * written to a medium is there when it is put in again. It prints what it counted and "disk:
 * PASS" and ends with status 0. The counts are a function of the run alone.
 */
#include <stdint.h>

#define UART0     0x10000000u
#define FINISHER  0x00100000u
#define PLIC      0x0C000000u
#define DISK      0x10090000u
#define DISK_IRQ  27u
#define REG8(a)   (*(volatile uint8_t *)(uintptr_t)(a))
#define REG32(a)  (*(volatile uint32_t *)(uintptr_t)(a))

#define SECTOR   REG32(DISK + 0x00)
#define COUNT    REG32(DISK + 0x04)
#define CMD      REG32(DISK + 0x08)
#define STATUS   REG32(DISK + 0x0C)
#define CTRL     REG32(DISK + 0x10)
#define MEDIUM   REG32(DISK + 0x14)
#define DELAY    REG32(DISK + 0x18)
#define CHANGES  REG32(DISK + 0x1C)
#define SIZE     REG32(DISK + 0x20)
#define RESULT(w)  REG32(DISK + 0x30 + 4 * (w))
#define WORD(w, i) REG32(DISK + 0x800 + 512 * (w) + 4 * (i))

#define ROUNDS  110u
#define SECTORS 64u

enum { READ = 1, WRITE = 2, CANCEL = 3 };
enum { NONE, WELL, OUT, REFUSED };

#define csr_read(csr) ({ uint32_t v_; __asm__ volatile("csrr %0, " #csr : "=r"(v_)); v_; })

static volatile uint32_t irqs, asleep;
static uint32_t bad, failed, refused, empty, moved, dropped;
/* What each medium's sectors hold: the seed they were written with; 0: never, so zeros.
 * unsure: a request whose medium the guest cannot tell. */
static uint32_t model[3][SECTORS];
static uint8_t unsure[3][SECTORS];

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
    if (src == DISK_IRQ) {
        STATUS = 3;
        irqs++;
    }
    if (src)
        REG32(PLIC + 0x200004) = src;
    return epc;
}

/* The words of a sector written with seed s that are written and checked: its first, one in
 * the middle, its last. */
static const uint8_t spot[3] = { 0, 61, 127 };
static uint32_t word_of(uint32_t s, uint32_t k) { return s ? s * 0x9E3779B1u + k * 0x1234567u : 0; }

/* A request: op of n sectors from `lba` on, at window sector w. */
typedef struct req { uint32_t op, lba, n, w, seed, in, changes, done; } req;

/* Between the two requests of every pair, the first of them waiting: where a fuzz run begins
 * with one in flight (--fuzz-begin sym:midway). */
void midway(void);
__attribute__((noinline)) void midway(void) { __asm__ volatile(""); }

static void ask(req *r)
{
    for (uint32_t i = 0; i < r->n && r->w + i < 4; i++)
        for (uint32_t k = 0; k < 3; k++)   /* (a read's window: something it must replace) */
            WORD(r->w + i, spot[k]) = r->op == WRITE ? word_of(r->seed + i, k) : 0xDEAD0000u + k;
    r->changes = CHANGES;
    r->in = MEDIUM;
    SECTOR = r->lba;
    COUNT = r->n;
    CMD = r->op | r->w << 4;
    if (CHANGES != r->changes)   /* one fell in between: which medium was asked? */
        r->in = 3;
}

/* Until r ended. */
static void await(const req *r)
{
    if (!asleep) {
        while (!RESULT(r->w))
            ;
        return;
    }
    __asm__ volatile("csrci mstatus, 8");
    while (!RESULT(r->w))
        __asm__ volatile("wfi\ncsrsi mstatus, 8\nnop\ncsrci mstatus, 8");
    __asm__ volatile("csrsi mstatus, 8");
}

/* r ended: whether as it should have, and what it brought into the sum. */
static uint32_t check(const req *r)
{
    static const uint8_t size[4] = { 0, 64, 40, 0 };
    const uint32_t how = RESULT(r->w);
    uint32_t sum = how, ok = 1;
    if (r->in == 3) {   /* (not known: neither are the sectors it may have written) */
        moved++;
        for (uint32_t m = 1; m < 3 && r->op == WRITE; m++)
            for (uint32_t i = 0; i < r->n; i++)
                if (r->lba + i < SECTORS)
                    unsure[m][r->lba + i] = 1;
        return sum;
    }
    if (!r->in) {
        empty++;
        ok = how == OUT;
    } else if (r->lba + r->n > size[r->in]) {
        refused++;
        ok = how == REFUSED;
    } else if (how == OUT) {
        failed++;
        ok = CHANGES != r->changes;
    } else {
        ok = how == WELL;
    }
    for (uint32_t i = 0; i < r->n; i++)
        for (uint32_t k = 0; k < 3; k++) {
            const uint32_t v = WORD(r->w + i, spot[k]);
            if (r->op == READ && how != WELL)
                ok &= v == 0xDEAD0000u + k;   /* nothing came */
            else if (r->op == READ && ok && !unsure[r->in][r->lba + i])
                ok &= v == word_of(model[r->in][r->lba + i], k);
            sum = sum * 31u + v;
        }
    for (uint32_t i = 0; i < r->n && ok && r->op == WRITE && how == WELL; i++) {
        model[r->in][r->lba + i] = r->seed + i;
        unsure[r->in][r->lba + i] = 0;
    }
    bad += !ok;
    return sum;
}

uint32_t work(void);
__attribute__((noinline)) uint32_t work(void)
{
    static const uint8_t next[8] = { 2, 0, 1, 2, 1, 0, 2, 1 };
    uint32_t sum = 0;
    for (uint32_t i = 0; i < ROUNDS; i++) {
        asleep = i >> 1 & 1;
        CTRL = asleep;
        if (i % 3 == 1) {
            DELAY = i * 97 % 900;
            MEDIUM = next[i / 3 % 8];
        }
        const uint32_t p = i * 37 % 41, n = 1 + i % 4;
        if (i % 5 == 4) {   /* one alone, up to the window's four sectors */
            req r = { .op = WRITE, .lba = p, .n = n, .seed = 0x100 * (i + 1) };
            ask(&r);
            await(&r);
            sum = sum * 31u + check(&r);
            r.op = READ;
            ask(&r);
            await(&r);
            sum = sum * 31u + check(&r);
            continue;
        }
        /* two in line: a write, and a read of the same sectors; or two reads */
        req a = { .op = i & 1 ? WRITE : READ, .lba = p, .n = 1 + (i >> 2 & 1), .w = 0,
                  .seed = 0x100 * (i + 1) };
        req b = { .op = READ, .lba = i % 7 ? p : i * 53 % 66, .n = a.n, .w = 2 };
        ask(&a);
        midway();
        ask(&b);
        await(&b);
        if (RESULT(2) == WELL && !RESULT(0))   /* in the order asked for (one refused: at once) */
            bad++;
        await(&a);
        sum = sum * 31u + check(&a);
        sum = sum * 31u + check(&b);
        if (i % 16 == 15 && MEDIUM) {   /* dropped: it never ends */
            req c = { .op = WRITE, .lba = 0, .n = 1, .w = 1, .seed = 0xBAD };
            ask(&c);
            CMD = CANCEL;
            dropped += !RESULT(1) && !(STATUS >> 8);
        }
    }
    return sum;
}

int main(void);
int main(void)
{
    REG32(PLIC + 4 * DISK_IRQ) = 1;
    REG32(PLIC + 0x2000) = 1u << DISK_IRQ;
    REG32(PLIC + 0x200000) = 0;
    __asm__ volatile("csrw mie, %0" :: "r"(1u << 11));
    __asm__ volatile("csrsi mstatus, 8");
    uint32_t sum = work();
    asleep = 0;
    CTRL = 0;
    for (uint32_t m = 1; m < 3; m++) {   /* what is left on each */
        DELAY = 0;
        MEDIUM = m;
        while (MEDIUM != m)
            ;
        for (uint32_t p = 0; p < 40; p += 4) {
            req r = { .op = READ, .lba = p, .n = 4 };
            ask(&r);
            await(&r);
            sum = sum * 31u + check(&r);
        }
    }
    __asm__ volatile("csrci mstatus, 8");
    putnum("disk: sum ", sum);
    putnum(" changes ", CHANGES);
    putnum(" out ", failed);
    putnum(" empty ", empty);
    putnum(" refused ", refused);
    putnum(" dropped ", dropped);
    putnum(" moved ", moved);
    putnum(" irqs ", irqs);
    putnum(" bad ", bad);
    if (!irqs || !failed || !empty || !refused || !dropped)
        bad++;
    puts_(bad ? "\r\ndisk: FAIL\r\n" : "\r\ndisk: PASS\r\n");
    finish(bad ? 1 : 0);
    return 0;
}
