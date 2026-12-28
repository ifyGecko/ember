/*
 * selftest.c - Bare-metal 64-bit PowerPC self-test for the UAM ppc64-ref board, real mode.
 *
 * Compiled 64-bit code and the instructions behind it: carry chains of 128 and 256 bits,
 * the record and OE forms, multiplies and divides, rotates and shifts, compares of both
 * widths, every load and store form at effective addresses above 4 GiB, ldarx/stdcx.,
 * code run above 4 GiB with a 64-bit LR and CTR, interrupts (trap, system call, illegal
 * instruction, alignment, translation asked for where there is none) with SRR0, SRR1 and
 * DAR in full, the time base, the decrementer, MSR[POW] sleep and the UART's external
 * interrupt.
 *
 * Results that a C expression gives are computed twice, by the instruction and by 32-bit
 * halves or bit loops the compiler cannot turn into it. The result is reported through
 * the board's test finisher.
 */
#include <stdint.h>

#define UART0 0xf0000000ul
#define UART_THR (*(volatile uint8_t *)(UART0 + 0))
#define UART_IER (*(volatile uint8_t *)(UART0 + 1))
#define UART_IIR (*(volatile uint8_t *)(UART0 + 2))
#define UART_LSR (*(volatile uint8_t *)(UART0 + 5))
#define HIGH 0x100000000ul                  /* the board's RAM above 4 GiB */
#define HIGH_DATA (HIGH + 0x80000)

static void putc_(char c) { while (!(UART_LSR & 0x20)) {} UART_THR = (uint8_t)c; }
static void puts_(const char *s) { for (; *s; s++) { if (*s == '\n') putc_('\r'); putc_(*s); } }
static void puthex(uint64_t v)
{
    puts_("0x");
    for (int i = 60; i >= 0; i -= 4)
        putc_("0123456789abcdef"[(v >> i) & 0xF]);
}

static unsigned n_pass, n_fail;
static const char *current;

static void eq(uint64_t got, uint64_t want, const char *what)
{
    if (got == want)
        return;
    n_fail++;
    puts_("  FAIL ");
    puts_(current);
    puts_(": ");
    puts_(what);
    puts_(" got ");
    puthex(got);
    puts_(" want ");
    puthex(want);
    puts_("\n");
}

static void run(const char *name, void (*fn)(void))
{
    unsigned before = n_fail;
    current = name;
    fn();
    puts_(n_fail == before ? "[ ok ] " : "[FAIL] ");
    puts_(name);
    puts_("\n");
    if (n_fail == before)
        n_pass++;
}

#define mfspr(n) ({ uint64_t v_; __asm__ volatile("mfspr %0, %1" : "=r"(v_) : "i"(n)); v_; })
#define mtspr(n, v) __asm__ volatile("mtspr %0, %1" :: "i"(n), "r"((uint64_t)(v)) : "memory")
static inline uint64_t mfmsr(void) { uint64_t v; __asm__ volatile("mfmsr %0" : "=r"(v)); return v; }
static inline void mtmsr(uint64_t v) { __asm__ volatile("mtmsr %0; isync" :: "r"(v) : "memory", "ctr"); }

#define MSR_SFHV 0x9000000000000000ul
#define MSR_POW 0x40000ul
#define MSR_EE 0x8000ul
#define MSR_FP 0x2000ul
#define MSR_IR 0x20ul
#define MSR_DR 0x10ul
#define XER_SO 0x80000000u
#define XER_OV 0x40000000u
#define XER_CA 0x20000000u

/* Operands the compiler cannot fold. */
static volatile uint64_t OPS[] = {
    0, 1, 3, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0x100000000, 0x123456789ABCDEF0,
    0x7FFFFFFFFFFFFFFF, 0x8000000000000000, 0xFFFFFFFF80000000, 0xFFFFFFFFFFFFFFFF,
};
#define NOPS (sizeof(OPS) / sizeof(OPS[0]))

/* ---- traps ---------------------------------------------------------------- */

typedef struct frame { uint64_t r[32], cr, lr, ctr, xer, srr0, srr1, dar, dsisr; } frame;
static volatile uint64_t trap_n, dec_n, ext_n, last_vec, last_srr0, last_srr1, last_dar, last_dsisr, resume;

uint64_t trap_handler(frame *f, uint64_t vec);
uint64_t trap_handler(frame *f, uint64_t vec)
{
    last_vec = vec;
    last_srr0 = f->srr0;
    last_srr1 = f->srr1;
    last_dar = f->dar;
    last_dsisr = f->dsisr;
    if (vec == 0x900) {
        dec_n++;
        mtspr(22, 0x7FFFFFFF);
        f->srr1 &= ~MSR_POW;
        return f->srr0;
    }
    if (vec == 0x500) {
        ext_n++;
        UART_IER = 0;
        (void)UART_IIR;
        f->srr1 &= ~MSR_POW;
        return f->srr0;
    }
    trap_n++;
    f->srr1 &= ~(MSR_IR | MSR_DR);
    if (vec == 0xC00)
        return f->srr0;             /* already past the sc */
    if (vec == 0x400)
        return resume;
    return f->srr0 + 4;
}

/* ---- arithmetic ------------------------------------------------------------- */

static void t_carry(void)
{
    /* 256-bit addition and subtraction, against the same in 32-bit halves */
    for (unsigned i = 0; i < NOPS; i++) for (unsigned j = 0; j < NOPS; j++) {
        uint64_t a[4] = { OPS[i], OPS[j], ~OPS[i], OPS[(i + j) % NOPS] };
        uint64_t b[4] = { OPS[j], ~OPS[j], OPS[i], OPS[(i + 5) % NOPS] }, s[4], d[4], ws[4], wd[4];
        __asm__ volatile("addc %0,%4,%8; adde %1,%5,%9; adde %2,%6,%10; adde %3,%7,%11"
                         : "=&r"(s[0]), "=&r"(s[1]), "=&r"(s[2]), "=&r"(s[3])
                         : "r"(a[0]), "r"(a[1]), "r"(a[2]), "r"(a[3]), "r"(b[0]), "r"(b[1]), "r"(b[2]), "r"(b[3])
                         : "xer");
        __asm__ volatile("subfc %0,%8,%4; subfe %1,%9,%5; subfe %2,%10,%6; subfe %3,%11,%7"
                         : "=&r"(d[0]), "=&r"(d[1]), "=&r"(d[2]), "=&r"(d[3])
                         : "r"(a[0]), "r"(a[1]), "r"(a[2]), "r"(a[3]), "r"(b[0]), "r"(b[1]), "r"(b[2]), "r"(b[3])
                         : "xer");
        uint64_t c = 0, w = 1;
        for (unsigned k = 0; k < 4; k++) {
            uint64_t l = (a[k] & 0xFFFFFFFF) + (b[k] & 0xFFFFFFFF) + c, h = (a[k] >> 32) + (b[k] >> 32) + (l >> 32);
            ws[k] = h << 32 | (l & 0xFFFFFFFF);
            c = h >> 32;
            uint64_t nb = ~b[k];
            l = (a[k] & 0xFFFFFFFF) + (nb & 0xFFFFFFFF) + w;
            h = (a[k] >> 32) + (nb >> 32) + (l >> 32);
            wd[k] = h << 32 | (l & 0xFFFFFFFF);
            w = h >> 32;
        }
        for (unsigned k = 0; k < 4; k++) {
            eq(s[k], ws[k], "adde chain");
            eq(d[k], wd[k], "subfe chain");
        }
    }
}

#define OV2(insn, a, b, x) ({ uint64_t r_, x_; __asm__ volatile("li %1,0; mtxer %1; " insn " %0,%2,%3; mfxer %1" \
        : "=&r"(r_), "=&r"(x_) : "r"((uint64_t)(a)), "r"((uint64_t)(b)) : "xer", "cr0"); *(x) = x_; r_; })

static void t_overflow(void)
{
    const uint64_t max = OPS[8], min = OPS[9], m1 = OPS[11];
    uint64_t x;
    eq(OV2("addo", max, 1, &x), min, "addo"); eq(x, XER_SO | XER_OV, "addo max 1");
    eq(OV2("addo", 0x7FFFFFFF, 1, &x), 0x80000000, "addo"); eq(x, 0, "addo at bit 32");
    eq(OV2("addco", m1, 1, &x), 0, "addco"); eq(x, XER_CA, "addco -1 1");
    eq(OV2("subfo", 1, min, &x), max, "subfo"); eq(x, XER_SO | XER_OV, "subfo min - 1");
    eq(OV2("mulldo", max, 2, &x), m1 - 1, "mulldo"); eq(x, XER_SO | XER_OV, "mulldo max 2");
    eq(OV2("mulldo", m1, max, &x), min + 1, "mulldo"); eq(x, 0, "mulldo -1 max");
    eq(OV2("mullwo", 0x7FFFFFFF, 2, &x), 0xFFFFFFFE, "mullwo"); eq(x, XER_SO | XER_OV, "mullwo max 2");
    (void)OV2("divdo", 5, 0, &x); eq(x, XER_SO | XER_OV, "divdo by zero");
    (void)OV2("divdo", min, m1, &x); eq(x, XER_SO | XER_OV, "divdo min -1");
    (void)OV2("divduo", min, m1, &x); eq(x, 0, "divduo");
    (void)OV2("divwo", 0x80000000, m1, &x); eq(x, XER_SO | XER_OV, "divwo min -1");
    uint64_t cr;
    __asm__ volatile("li %0,0; mtxer %0; add. %0,%1,%1; mfcr %0" : "=&r"(cr) : "r"(0x80000000ul) : "xer", "cr0");
    eq(cr >> 28, 4, "add.: 2^32 is positive");
    __asm__ volatile("add. %0,%1,%1; mfcr %0" : "=&r"(cr) : "r"(0x4000000000000000ul) : "cr0");
    eq(cr >> 28, 8, "add.: 2^63 is negative");
}

/* The 128-bit product from 32-bit halves. */
static void mul128(uint64_t a, uint64_t b, uint64_t *hi, uint64_t *lo)
{
    uint64_t al = (uint32_t)a, ah = a >> 32, bl = (uint32_t)b, bh = b >> 32;
    uint64_t p0 = al * bl, p1 = al * bh, p2 = ah * bl, p3 = ah * bh;
    uint64_t mid = (p0 >> 32) + (uint32_t)p1 + (uint32_t)p2;
    *lo = mid << 32 | (uint32_t)p0;
    *hi = p3 + (p1 >> 32) + (p2 >> 32) + (mid >> 32);
}

static void t_muldiv(void)
{
    for (unsigned i = 0; i < NOPS; i++) for (unsigned j = 0; j < NOPS; j++) {
        const uint64_t a = OPS[i], b = OPS[j];
        uint64_t hi, lo, r;
        mul128(a, b, &hi, &lo);
        __asm__("mulld %0,%1,%2" : "=r"(r) : "r"(a), "r"(b)); eq(r, lo, "mulld");
        __asm__("mulhdu %0,%1,%2" : "=r"(r) : "r"(a), "r"(b)); eq(r, hi, "mulhdu");
        const uint64_t shi = hi - ((int64_t)a < 0 ? b : 0) - ((int64_t)b < 0 ? a : 0);
        __asm__("mulhd %0,%1,%2" : "=r"(r) : "r"(a), "r"(b)); eq(r, shi, "mulhd");
        if (!b)
            continue;
        __asm__("divdu %0,%1,%2" : "=r"(r) : "r"(a), "r"(b));
        uint64_t q = 0, m = 0;           /* long division, a bit at a time */
        for (int k = 63; k >= 0; k--) {
            const uint64_t top = m >> 63;
            m = m << 1 | ((a >> k) & 1);
            q <<= 1;
            if (top || m >= b) { m -= b; q |= 1; }
        }
        eq(r, q, "divdu");
        if (a == 0x8000000000000000ul && b == ~0ul)
            continue;
        __asm__("divd %0,%1,%2" : "=r"(r) : "r"(a), "r"(b));
        const uint64_t ua = (int64_t)a < 0 ? -a : a, ub = (int64_t)b < 0 ? -b : b;
        __asm__("divdu %0,%1,%2" : "=r"(q) : "r"(ua), "r"(ub));
        eq(r, ((int64_t)(a ^ b) < 0) ? -q : q, "divd");
    }
}

static void t_shift(void)
{
    static volatile const unsigned N[] = { 0, 1, 31, 32, 33, 63, 64, 100, 127, 128 };
    for (unsigned i = 0; i < NOPS; i++) for (unsigned j = 0; j < sizeof(N) / sizeof(N[0]); j++) {
        const uint64_t a = OPS[i];
        const unsigned n = N[j] & 127;
        uint64_t l = a, r = a, s = a, lost = 0, v, ca;
        for (unsigned k = 0; k < n; k++) {
            l += l; lost |= s & 1; r = (r >> 1) & 0x7FFFFFFFFFFFFFFFul;
            s = ((s >> 1) & 0x7FFFFFFFFFFFFFFFul) | (s & 0x8000000000000000ul);
            __asm__ volatile("" : "+r"(l), "+r"(r), "+r"(s));
        }
        __asm__("sld %0,%1,%2" : "=r"(v) : "r"(a), "r"((uint64_t)N[j])); eq(v, l, "sld");
        __asm__("srd %0,%1,%2" : "=r"(v) : "r"(a), "r"((uint64_t)N[j])); eq(v, r, "srd");
        __asm__ volatile("srad %0,%2,%3; mfxer %1" : "=&r"(v), "=r"(ca) : "r"(a), "r"((uint64_t)N[j]) : "xer");
        eq(v, s, "srad"); eq((ca & XER_CA) != 0, (int64_t)a < 0 && lost, "srad: CA");
    }
    const uint64_t v = OPS[7];
    uint64_t r;
    __asm__("rldicl %0,%1,8,56" : "=r"(r) : "r"(v)); eq(r, 0x12, "rldicl");
    __asm__("rldicr %0,%1,40,15" : "=r"(r) : "r"(v)); eq(r, 0xBCDE000000000000, "rldicr");
    __asm__("rldic %0,%1,4,8" : "=r"(r) : "r"(v)); eq(r, 0x00456789ABCDEF00, "rldic");
    r = ~0ul; __asm__("rldimi %0,%1,32,16" : "+r"(r) : "r"(v)); eq(r, 0xFFFFDEF0FFFFFFFF, "rldimi");
    __asm__("rldcl %0,%1,%2,32" : "=r"(r) : "r"(v), "r"(68ul)); eq(r, 0xABCDEF01, "rldcl");
    __asm__("rlwinm %0,%1,0,24,7" : "=r"(r) : "r"(v)); eq(r, 0x9ABCDEF09A0000F0, "rlwinm that wraps");
    __asm__("rlwinm %0,%1,8,0,31" : "=r"(r) : "r"(v)); eq(r, 0xBCDEF09A, "rlwinm");
    __asm__("cntlzd %0,%1" : "=r"(r) : "r"(v)); eq(r, 3, "cntlzd");
    __asm__("extsw %0,%1" : "=r"(r) : "r"(v)); eq(r, 0xFFFFFFFF9ABCDEF0, "extsw");
}

static void t_compare(void)
{
    for (unsigned i = 0; i < NOPS; i++) for (unsigned j = 0; j < NOPS; j++) {
        const uint64_t a = OPS[i], b = OPS[j], sa = a ^ 0x8000000000000000ul, sb = b ^ 0x8000000000000000ul;
        const uint32_t ah = a >> 32, bh = b >> 32, al = a, bl = b, sh = sa >> 32, th = sb >> 32;
        uint64_t cr;
        __asm__ volatile("cmpld 0,%1,%2; cmpd 1,%1,%2; cmplw 5,%1,%2; cmpw 6,%1,%2; mfcr %0"
                         : "=r"(cr) : "r"(a), "r"(b) : "cr0", "cr1", "cr5", "cr6");
        const int lt = ah < bh || (ah == bh && al < bl), eqv = ah == bh && al == bl;
        const int slt = sh < th || (sh == th && al < bl);
        const uint32_t xl = al ^ 0x80000000u, yl = bl ^ 0x80000000u;
        eq(cr >> 29 & 7, lt ? 4 : eqv ? 1 : 2, "cmpld");
        eq(cr >> 25 & 7, slt ? 4 : eqv ? 1 : 2, "cmpd");
        eq(cr >> 9 & 7, al < bl ? 4 : al == bl ? 1 : 2, "cmplw");
        eq(cr >> 5 & 7, xl < yl ? 4 : xl == yl ? 1 : 2, "cmpw");
    }
}

/* ---- memory above 4 GiB ------------------------------------------------------ */

static void t_memory(void)
{
    volatile uint64_t *p = (volatile uint64_t *)HIGH_DATA;
    volatile uint32_t *w = (volatile uint32_t *)HIGH_DATA;
    volatile uint8_t *b = (volatile uint8_t *)HIGH_DATA;
    volatile uint64_t *low = (volatile uint64_t *)(HIGH_DATA - HIGH);
    *low = 0x5555;
    p[0] = 0x8899AABBCCDDEEFF;
    p[1] = 0x0011223344556677;
    eq(b[0], 0x88, "big-endian"); eq(b[7], 0xFF, "big-endian"); eq(w[1], 0xCCDDEEFF, "lwz");
    eq(*low, 0x5555, "the same address below 4 GiB");
    eq(((volatile uint64_t *)(HIGH_DATA | 0xC000000000000000ul))[1], 0x0011223344556677, "the two high bits");
    uint64_t v, a;
    __asm__ volatile("lwa %0,0(%1)" : "=r"(v) : "b"(p)); eq(v, 0xFFFFFFFF8899AABB, "lwa");
    __asm__ volatile("lwax %0,%1,%2" : "=r"(v) : "b"(p), "r"(8ul)); eq(v, 0x00112233, "lwax");
    a = HIGH_DATA - 4; __asm__ volatile("lwaux %0,%1,%2" : "=r"(v), "+b"(a) : "r"(4ul));
    eq(v, 0xFFFFFFFF8899AABB, "lwaux"); eq(a, HIGH_DATA, "lwaux: rA");
    a = HIGH_DATA - 8; __asm__ volatile("ldu %0,16(%1)" : "=r"(v), "+b"(a));
    eq(v, 0x0011223344556677, "ldu"); eq(a, HIGH_DATA + 8, "ldu: rA");
    a = HIGH_DATA + 16; __asm__ volatile("ldux %0,%1,%2" : "=r"(v), "+b"(a) : "r"(-16l));
    eq(v, 0x8899AABBCCDDEEFF, "ldux"); eq(a, HIGH_DATA, "ldux: rA");
    a = HIGH_DATA; __asm__ volatile("stdu %1,24(%0)" : "+b"(a) : "r"(0xA5A5000000005A5Aul) : "memory");
    eq(p[3], 0xA5A5000000005A5A, "stdu"); eq(a, HIGH_DATA + 24, "stdu: rA");
    __asm__ volatile("stdux %1,%0,%2" : "+b"(a) : "r"(0x1234ul), "r"(8ul) : "memory");
    eq(p[4], 0x1234, "stdux"); eq(a, HIGH_DATA + 32, "stdux: rA");
}

static void t_atomic(void)
{
    volatile uint64_t *p = (volatile uint64_t *)(HIGH_DATA + 0x100);
    *p = 0xFFFFFFFF;
    uint64_t v, cr;
    for (int i = 0; i < 3; i++)
        __asm__ volatile("1: ldarx %0,0,%1; addi %0,%0,1; stdcx. %0,0,%1; bne- 1b" : "=&b"(v) : "r"(p) : "cr0", "memory");
    eq(*p, 0x100000002, "ldarx / stdcx.");
    __asm__ volatile("stdcx. %1,0,%2; mfcr %0" : "=r"(cr) : "r"(7ul), "r"(p) : "cr0", "memory");
    eq(cr >> 29 & 1, 0, "stdcx. without a reservation"); eq(*p, 0x100000002, "stores nothing");
}

/* ---- code above 4 GiB ---------------------------------------------------------- */

uint64_t high_fn(uint64_t n);
__attribute__((section(".high"), noinline)) uint64_t high_fn(uint64_t n)
{
    uint64_t lr, s = 0;
    __asm__ volatile("bl 1f; 1: mflr %0" : "=r"(lr) :: "lr");
    for (uint64_t i = 0; i < n; i++)
        s += i ^ (s << 1);
    return (lr >> 32) << 32 | (s & 0xFFFFFFFF);
}

/* Its address from data: too far for one relative to the TOC. */
static uint64_t (*volatile fn)(uint64_t) = high_fn;

static void t_high_code(void)
{
    uint64_t s = 0;
    for (uint64_t i = 0; i < 100; i++) {
        s += i ^ (s << 1);
        __asm__ volatile("" : "+r"(s));
    }
    eq((uint64_t)fn >> 32, 1, "its address");
    eq(fn(100), HIGH | (s & 0xFFFFFFFF), "a call through CTR, and LR there");
}

/* ---- interrupts ------------------------------------------------------------------ */

static void t_traps(void)
{
    const uint64_t msr = mfmsr();
    eq(msr, MSR_SFHV | MSR_FP, "MSR");
    uint64_t pc;
#define PC_OF_NEXT "bl 1f; 1: mflr %0; addi %0,%0,12; "
    trap_n = 0;
    __asm__ volatile(PC_OF_NEXT "nop; tdi 31,0,0" : "=&b"(pc) :: "lr", "ctr", "memory");
    eq(trap_n, 1, "tdi"); eq(last_vec, 0x700, "tdi: vector"); eq(last_srr0, pc, "tdi: SRR0");
    eq(last_srr1, msr | 0x20000, "tdi: SRR1");
    __asm__ volatile("td 4,%0,%1" :: "r"(1ul), "r"(0x100000001ul) : "ctr", "memory");
    eq(trap_n, 1, "td compares 64 bits");
    __asm__ volatile("tw 4,%0,%1" :: "r"(1ul), "r"(0x100000001ul) : "ctr", "memory");
    eq(trap_n, 2, "tw compares 32");
    __asm__ volatile(PC_OF_NEXT "nop; sc" : "=&b"(pc) :: "lr", "ctr", "memory");
    eq(trap_n, 3, "sc"); eq(last_vec, 0xC00, "sc: vector"); eq(last_srr0, pc + 4, "sc: SRR0"); eq(last_srr1, msr, "sc: SRR1");
    __asm__ volatile(".long 0" ::: "ctr", "memory");
    eq(trap_n, 4, "illegal"); eq(last_srr1, msr | 0x80000, "illegal: SRR1");
    uint64_t v;
    __asm__ volatile("ldarx %0,0,%1" : "=r"(v) : "r"(HIGH_DATA + 4) : "ctr", "memory");
    eq(trap_n, 5, "ldarx misaligned"); eq(last_vec, 0x600, "alignment"); eq(last_dar, HIGH_DATA + 4, "alignment: DAR");
    /* translation asked for: there is none yet */
    __asm__ volatile("mtmsr %1; ld %0,0(%2)" : "=&r"(v) : "r"(msr | MSR_DR), "b"(HIGH_DATA) : "ctr", "memory");
    eq(last_vec, 0x300, "MSR[DR]"); eq(last_dar, HIGH_DATA, "DAR"); eq(last_dsisr, 0x40000000, "DSISR");
    eq(mfmsr(), msr, "and off again");
    __asm__ volatile("bl 1f; 1: mflr %0; addi %0,%0,20; std %0,0(%2); mtmsr %1; nop"
                     : "=&b"(pc) : "r"(msr | MSR_IR), "b"(&resume) : "lr", "ctr", "memory");
    eq(last_vec, 0x400, "MSR[IR]"); eq(last_srr0, pc - 4, "ISI: SRR0"); eq(last_srr1, msr | MSR_IR | 0x40000000, "ISI: SRR1");
}

static void t_timers(void)
{
    mtspr(284, 0);
    mtspr(285, 0x12345678);
    uint64_t tb, tbu;
    __asm__ volatile("mftb %0; mftbu %1" : "=r"(tb), "=r"(tbu));
    eq(tb >> 32, 0x12345678, "mftb: 64 bits"); eq(tbu, 0x12345678, "mftbu");
    const uint64_t msr = mfmsr();
    dec_n = 0;
    mtspr(22, 200);
    mtmsr(msr | MSR_EE);
    while (!dec_n) {}
    mtmsr(msr);
    eq(dec_n, 1, "the decrementer");
    mtspr(22, 5000);
    mtmsr(msr | MSR_EE | MSR_POW);           /* sleeps until it comes */
    mtmsr(msr);
    eq(dec_n, 2, "MSR[POW]: woken by the decrementer");
    ext_n = 0;
    UART_IER = 2;                               /* transmitter empty: at once */
    mtmsr(msr | MSR_EE);
    while (!ext_n) {}
    mtmsr(msr);
    eq(ext_n, 1, "the UART's interrupt");
}

static void t_ident(void)
{
    eq(mfspr(287), 0x00FD0000, "PVR");
    eq(mfspr(1023), 0, "PIR");
    mtspr(272, 0x0123456789ABCDEF);
    eq(mfspr(272), 0x0123456789ABCDEF, "SPRG0");
}

uint32_t main(void);
uint32_t main(void)
{
    puts_("ppc64 self-test\n");
    run("carry", t_carry);
    run("overflow", t_overflow);
    run("muldiv", t_muldiv);
    run("shift", t_shift);
    run("compare", t_compare);
    run("memory", t_memory);
    run("atomic", t_atomic);
    run("high-code", t_high_code);
    run("traps", t_traps);
    run("timers", t_timers);
    run("ident", t_ident);
    puts_("result: ");
    puthex(n_pass);
    puts_(" passed, ");
    puthex(n_fail);
    puts_(" failed\n");
    puts_(n_fail ? "SELFTEST FAIL\n" : "SELFTEST PASS\n");
    return n_fail ? 0x3333u | (n_fail & 0xFFFF) << 16 : 0x5555u;
}
