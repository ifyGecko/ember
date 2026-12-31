/*
 * view_test.h - Two copiers behind a processor's own translation (tests/boards/view_test.c),
 * for firmware-arm/viewtest.c, whose tables the processor walks, and firmware-mips/viewtest.c,
 * whose TLB it writes.
 *
 * SLOTS virtual pages at VBASE map frames in no order, each closed, read only, the supervisor's
 * alone or anyone's, and noted here. Every round changes some, starts a copy between two
 * places in them on one of the copiers, and, where a copy takes a while, changes one more before
 * it is due: what counts is the mapping as it is when the data moves. The outcome is held to the
 * notes: the frames written, or the page and the kind of access that missed. While it waits the
 * processor goes in and out of a trap handler, so copies end in both. A page the processor
 * itself may read is then read at its virtual address too.
 *
 * The including file provides VBASE, WINDOW(pa) (where a real address is seen), COPIER,
 * UART0, FINISHER, DEV32, and:
 *   void arch_init(void);                        translation on, every slot closed
 *   void arch_map(unsigned slot, uint32_t pa, unsigned how);
 *   int  arch_allows(unsigned how, int user, int write);
 *   void arch_trap(void);                        in and out of the handler
 */
#include <stdint.h>

enum { CLOSED, READ_ONLY, SUPERVISOR, ANYONE };

#define SLOTS  16u
#define FRAMES 32u
#define PAGE   4096u
#ifndef ROUNDS
#define ROUNDS 150u
#endif
#define STEP   251u
#define FRAME(f) (0x00800000u + (f) * PAGE)

static void     arch_init(void);
static void     arch_map(unsigned slot, uint32_t pa, unsigned how);
static int      arch_allows(unsigned how, int user, int write);
static void     arch_trap(void);

static uint32_t frame[SLOTS], how[SLOTS], seed = 12345, hash;
static uint8_t  expected[3 * PAGE / STEP + 1];   /* every STEP-th byte */
static unsigned n_done, n_missed, n_user, n_late;

static uint32_t rnd(uint32_t n)
{
    seed = seed * 1103515245u + 12345u;
    return (seed >> 16 & 0x7FFF) % n;
}

static void vputc(char c) { while (!(UART0[5] & 0x20)) {} UART0[0] = (uint8_t)c; }
static void vputs(const char *s) { for (; *s; s++) { if (*s == '\n') vputc('\r'); vputc(*s); } }
static void vputx(uint32_t v) { for (int i = 28; i >= 0; i -= 4) vputc("0123456789abcdef"[v >> i & 15]); }

static __attribute__((noreturn)) void finish(uint32_t v) { *FINISHER = v; for (;;) {} }

static void hold(int ok, const char *what, uint32_t a, uint32_t b)
{
    if (ok)
        return;
    vputs("viewtest: ");
    vputs(what);
    vputs(": ");
    vputx(a);
    vputs(" ");
    vputx(b);
    vputs("\n");
    finish(0x13333);
}

static void remap(unsigned slot)
{
    frame[slot] = FRAME(rnd(FRAMES));
    how[slot] = rnd(8) ? 1 + rnd(3) : CLOSED;
    if (how[slot] != CLOSED && rnd(2))
        how[slot] = ANYONE;
    arch_map(slot, frame[slot], how[slot]);
}

static uint32_t reg(unsigned c, uint32_t r) { return DEV32(COPIER[c * 64 + r / 4]); }
static void set(unsigned c, uint32_t r, uint32_t v) { COPIER[c * 64 + r / 4] = DEV32(v); }

/* The first byte of the range a copier may not touch, or its end. */
static uint32_t reach(uint32_t at, uint32_t len, int user, int write)
{
    for (uint32_t a = at; a < at + len; a = (a | (PAGE - 1)) + 1)
        if (!arch_allows(how[a / PAGE], user, write))
            return a;
    return at + len;
}

static void copy_round(uint32_t delay)
{
    const unsigned c = rnd(2);
    const uint32_t len = 1 + rnd(3 * PAGE), src = rnd(SLOTS * PAGE - len), dst = rnd(SLOTS * PAGE - len);
    for (unsigned k = rnd(4); k; k--)
        remap(rnd(SLOTS));
    set(c, 0x00, VBASE + src);
    set(c, 0x04, VBASE + dst);
    set(c, 0x08, len);
    const uint32_t before = reg(c, 0x20);
    if (delay) {
        set(c, 0x10, 1);
        remap((rnd(2) ? src : dst) / PAGE);
        hold(reg(c, 0x14) == 1, "over before the change", delay, 0);
    }
    const uint32_t s_end = reach(src, len, c, 0), d_end = reach(dst, len, c, 1);
    const uint32_t miss = s_end != src + len ? s_end : d_end;
    const int ok = s_end == src + len && d_end == dst + len;
    /* (the frames are read before a copy is over: nothing else writes them) */
    for (uint32_t i = 0; ok && i < len; i += STEP)
        expected[i / STEP] = *WINDOW(frame[(src + i) / PAGE] + (src + i) % PAGE);
    const uint8_t last = ok ? *WINDOW(frame[(src + len - 1) / PAGE] + (src + len - 1) % PAGE) : 0;
    if (delay)
        hold(reg(c, 0x14) == 1, "over before it was looked at", delay, len);
    else
        set(c, 0x10, 1);
    while (reg(c, 0x14) == 1) {
        arch_trap();
        n_late++;
    }
    const uint32_t status = reg(c, 0x14);
    if (!ok) {
        hold(status == 3 && reg(c, 0x18) == VBASE + miss, "a miss", reg(c, 0x18), VBASE + miss);
        hold(reg(c, 0x20) == before, "a miss counted", before, 0);
        hash = hash * 31 + reg(c, 0x1C) + miss;
        n_missed++;
        return;
    }
    hold(status == 2 && reg(c, 0x20) == before + 1, "a copy", status, reg(c, 0x18));
    n_done++;
    n_user += c;
    /* Two pages of DST may share a frame, whose later bytes stand: looked at from the end. */
    for (uint32_t i = 0; i < len; i += STEP) {
        const uint32_t p = (dst + i) / PAGE;
        int over = 0;
        for (uint32_t q = p + 1; q <= (dst + len - 1) / PAGE; q++)
            over |= frame[q] == frame[p] && (q < (dst + len - 1) / PAGE || (dst + i) % PAGE <= (dst + len - 1) % PAGE);
        const uint8_t got = *WINDOW(frame[p] + (dst + i) % PAGE);
        hold(over || got == expected[i / STEP], "a byte", VBASE + dst + i, (uint32_t)got << 8 | expected[i / STEP]);
        hash = hash * 31 + got;
        hold(*(volatile uint8_t *)(VBASE + dst + i) == got, "the processor's own", VBASE + dst + i, got);
    }
    hold(*WINDOW(frame[(dst + len - 1) / PAGE] + (dst + len - 1) % PAGE) == last, "the last byte", dst + len, last);
}

void view_test(void);
void view_test(void)
{
    const uint32_t delay = reg(0, 0x0C);
    for (uint32_t i = 0; i < FRAMES * PAGE / 4; i++)
        ((volatile uint32_t *)WINDOW(FRAME(0)))[i] = i * 2654435761u;
    arch_init();
    for (unsigned s = 0; s < SLOTS; s++)
        remap(s);
    for (unsigned r = 0; r < ROUNDS; r++)
        copy_round(delay);
    hold(n_done > ROUNDS / 6 && n_missed > ROUNDS / 6 && n_user && (!delay || n_late), "too few", n_done, n_missed);
    vputs("viewtest: ");
    vputx(n_done);
    vputs(" copies, ");
    vputx(n_missed);
    vputs(" misses, ");
    vputx(hash);
    vputs("\nVIEWTEST PASS\n");
    finish(0x5555);
}
