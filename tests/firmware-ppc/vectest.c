/*
 * vectest.c - Bare-metal self-test of the PowerPC vector facility for the UAM ppc-ref
 * board with -o altivec=1: the vector-unavailable interrupt taken once by the first vector
 * instruction (the handler sets MSR[VEC] and retries, as a system that switches the
 * registers lazily does), vector loads and stores at every offset, element loads and
 * stores, lvsl and lvsr, the logical instructions, vsel, the splats of immediates, the
 * VSCR, VRSAVE and the registers in problem state, the data-stream touches, and all 32
 * registers kept across interrupts.
 *
 * start.S has no vector at 0xF20: main copies the one at 0xD00 there.
 */
#include <altivec.h>
#include <stdint.h>

#define UART0 0xf0000000u
#define UART_THR (*(volatile uint8_t *)(UART0 + 0))
#define UART_LSR (*(volatile uint8_t *)(UART0 + 5))

static void putc_(char c) { while (!(UART_LSR & 0x20)) {} UART_THR = (uint8_t)c; }
static void puts_(const char *s) { for (; *s; s++) { if (*s == '\n') putc_('\r'); putc_(*s); } }
static void puthex(uint32_t v)
{
    puts_("0x");
    for (int i = 28; i >= 0; i -= 4)
        putc_("0123456789abcdef"[(v >> i) & 0xF]);
}

static unsigned n_pass, n_fail;
static const char *current;

static void eq(uint32_t got, uint32_t want, const char *what)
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

typedef union quad { uint8_t b[16]; uint16_t h[8]; uint32_t w[4]; vector unsigned int v; } quad;

static void eq_quad(vector unsigned int got, const quad *want, const char *what)
{
    quad g;
    g.v = got;
    for (unsigned i = 0; i < 4; i++)
        eq(g.w[i], want->w[i], what);
}

#define MSR_VEC 0x02000000u
#define MSR_PR  0x4000u
static inline uint32_t mfmsr(void) { uint32_t v; __asm__ volatile("mfmsr %0" : "=r"(v)); return v; }

typedef struct frame {
    uint32_t r[32];
    uint32_t cr, lr, ctr, xer, srr0, srr1, dar, dsisr, vec;
} frame;

static volatile uint32_t n_vec, n_sc, n_other, last_vec, sc_msr;
void user_resume(void);
void enter_user(uint32_t pc, uint32_t arg);

uint32_t trap_handler(frame *f, uint32_t vec);
uint32_t trap_handler(frame *f, uint32_t vec)
{
    last_vec = vec;
    if (vec == 0xF20) {          /* make the facility available and try again */
        n_vec++;
        f->srr1 |= MSR_VEC;
        return f->srr0;
    }
    if (vec == 0xC00) {          /* r0 = 1: the end of a problem-state excursion */
        n_sc++;
        sc_msr = mfmsr();
        if (f->r[0] == 1) {
            f->srr1 &= ~MSR_PR;
            return (uint32_t)(uintptr_t)user_resume;
        }
        return f->srr0;
    }
    n_other++;
    return f->srr0 + 4;
}

/* The vector at 0xF20: the one at 0xD00 (save r3, load the offset, branch), its offset and
 * its relative branch adjusted. */
static void install_vector(void)
{
    static volatile uint32_t at[2] = { 0xD00, 0xF20 };   /* not constants to the compiler */
    volatile uint32_t *from = (volatile uint32_t *)at[0], *to = (volatile uint32_t *)at[1];
    to[0] = from[0];
    to[1] = (from[1] & 0xFFFF0000u) | 0xF20;
    to[2] = from[2] - (0xF20 - 0xD00);
    __asm__ volatile("dcbst 0,%0; sync; icbi 0,%0; sync; isync" :: "r"(to) : "memory");
}

static uint8_t mem[64] __attribute__((aligned(16)));
static uint8_t out[64] __attribute__((aligned(16)));

static void fill(void)
{
    for (unsigned i = 0; i < 64; i++) {
        mem[i] = (uint8_t)(0x40 + i);
        out[i] = 0xEE;
    }
}

/* ---- the tests -------------------------------------------------------------- */

/* Compiled without the facility, so that the splat is the first vector instruction there is. */
static __attribute__((noinline, target("no-altivec"))) void t_unavailable(void)
{
    eq(mfmsr() & MSR_VEC, 0, "off at reset");
    __asm__ volatile("dss 0; dssall" ::: "memory");
    eq(n_vec, 0, "the stream instructions do not need it");
    __asm__ volatile("vspltisw 2,-3; stvx 2,0,%0" :: "r"(out) : "memory");
    eq(n_vec, 1, "one interrupt");
    eq(last_vec, 0xF20, "its vector");
    eq(mfmsr() & MSR_VEC, MSR_VEC, "on after it");
    for (unsigned i = 0; i < 16; i++)
        eq(out[i], (i & 3) == 3 ? 0xFD : 0xFF, "retried");
}

static void t_loadstore(void)
{
    fill();
    for (unsigned o = 0; o < 48; o++) {
        quad w;
        for (unsigned i = 0; i < 16; i++)
            w.b[i] = (uint8_t)(0x40 + (o & 0x30) + i);
        eq_quad((vector unsigned int)vec_ld((int)o, mem), &w, "lvx");
        eq_quad((vector unsigned int)vec_ldl((int)o, mem), &w, "lvxl");
        vec_st(vec_ld((int)o, mem), (int)o, out);
        for (unsigned i = 0; i < 64; i++)
            eq(out[i], i / 16 == o / 16 ? mem[i] : 0xEE, "stvx");
        vec_stl(vec_splat_u8(-0x12 & 0xF), (int)o, out);
        for (unsigned i = 0; i < 64; i++) {
            eq(out[i], i / 16 == o / 16 ? 0x0E : 0xEE, "stvxl");
            out[i] = 0xEE;
        }
    }
}

static void t_elements(void)
{
    fill();
    for (unsigned o = 0; o < 32; o++) {
        quad q;
        vector unsigned char s = vec_ld(16, mem);
        q.v = (vector unsigned int)vec_lde((int)o, mem);
        eq(q.b[o & 15], mem[o], "lvebx");
        q.v = (vector unsigned int)vec_lde((int)o, (const unsigned short *)mem);
        eq(q.h[(o & 15) >> 1], *(uint16_t *)(mem + (o & ~1u)), "lvehx");
        q.v = vec_lde((int)o, (const unsigned int *)mem);
        eq(q.w[(o & 15) >> 2], *(uint32_t *)(mem + (o & ~3u)), "lvewx");
        for (unsigned size = 1; size <= 4; size *= 2) {
            for (unsigned i = 0; i < 64; i++)
                out[i] = 0xEE;
            if (size == 1)
                vec_ste(s, (int)o, out);
            else if (size == 2)
                vec_ste((vector unsigned short)s, (int)o, (unsigned short *)out);
            else
                vec_ste((vector unsigned int)s, (int)o, (unsigned int *)out);
            const unsigned at = o & ~(size - 1);
            for (unsigned i = 0; i < 64; i++)
                eq(out[i], i - at < size ? mem[16 + (i & 15)] : 0xEE, "stve*x");
        }
    }
}

static void t_shift(void)
{
    for (unsigned o = 0; o < 16; o++) {
        quad l, r;
        for (unsigned i = 0; i < 16; i++) {
            l.b[i] = (uint8_t)(o + i);
            r.b[i] = (uint8_t)(16 - o + i);
        }
        eq_quad((vector unsigned int)vec_lvsl((int)o, mem), &l, "lvsl");
        eq_quad((vector unsigned int)vec_lvsr((int)o, mem), &r, "lvsr");
    }
}

static volatile uint32_t A[4] = { 0x00FF00FFu, 0x0F0F0F0Fu, 0x33333333u, 0x12345678u };
static volatile uint32_t B[4] = { 0x0000FFFFu, 0x00FF00FFu, 0x55555555u, 0x9ABCDEF0u };
static volatile uint32_t C[4] = { 0xFF00FF00u, 0x33333333u, 0x0F0F0F0Fu, 0x0F1E2D3Cu };

static void t_logic(void)
{
    quad a, b, c, w[6];
    for (unsigned i = 0; i < 4; i++) {
        const uint32_t x = a.w[i] = A[i], y = b.w[i] = B[i], z = c.w[i] = C[i];
        w[0].w[i] = x & y;
        w[1].w[i] = x & ~y;
        w[2].w[i] = x | y;
        w[3].w[i] = x ^ y;
        w[4].w[i] = ~(x | y);
        w[5].w[i] = (x & ~z) | (y & z);
    }
    eq_quad(vec_and(a.v, b.v), &w[0], "vand");
    eq_quad(vec_andc(a.v, b.v), &w[1], "vandc");
    eq_quad(vec_or(a.v, b.v), &w[2], "vor");
    eq_quad(vec_xor(a.v, b.v), &w[3], "vxor");
    eq_quad(vec_nor(a.v, b.v), &w[4], "vnor");
    eq_quad(vec_sel(a.v, b.v, c.v), &w[5], "vsel");
    const quad b5 = { .w = { 0xF5F5F5F5u, 0xF5F5F5F5u, 0xF5F5F5F5u, 0xF5F5F5F5u } };
    const quad h7 = { .w = { 0x00070007u, 0x00070007u, 0x00070007u, 0x00070007u } };
    eq_quad((vector unsigned int)vec_splat_s8(-11), &b5, "vspltisb");
    eq_quad((vector unsigned int)vec_splat_s16(7), &h7, "vspltish");
}

static void t_status(void)
{
    quad q = { .w = { 1, 2, 3, 0x00010001u } }, w = { .w = { 0, 0, 0, 0x00010001u } };
    vec_mtvscr(q.v);
    eq_quad((vector unsigned int)vec_mfvscr(), &w, "NJ, SAT");
    vec_mtvscr(vec_splat_u32(0));
    w.w[3] = 0;
    eq_quad((vector unsigned int)vec_mfvscr(), &w, "0");
}

static volatile uint32_t user_vrsave;
static quad user_v __attribute__((aligned(16)));

static void user_code(uint32_t arg)
{
    uint32_t v;
    __asm__ volatile("mtspr 256,%1; mfspr %0,256" : "=r"(v) : "r"(arg));
    user_vrsave = v;
    user_v.v = vec_nor(user_v.v, user_v.v);
    vec_dst((const unsigned char *)0x7F000000, 0x10010020, 1);   /* nothing is there */
    __asm__ volatile("li 0,1; sc" ::: "r0", "memory");
    for (;;) {}
}

static void t_user(void)
{
    const quad w = { .w = { ~1u, ~2u, ~3u, ~4u } };
    for (unsigned i = 0; i < 4; i++)
        user_v.w[i] = i + 1;
    const uint32_t before = n_sc;
    enter_user((uint32_t)(uintptr_t)user_code, 0xF000000Fu);
    eq(n_sc - before, 1, "one system call");
    eq(sc_msr & MSR_VEC, 0, "the handler runs with the facility off");
    eq(user_vrsave, 0xF000000Fu, "vrsave in problem state");
    eq_quad(user_v.v, &w, "vnor in problem state");
    eq(n_vec, 1, "still one interrupt");
}

#define EACH(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) \
    X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)

static quad all[32] __attribute__((aligned(16)));

/* Every register its own value, a system call, every register back. */
static void t_registers(void)
{
    for (unsigned n = 0; n < 32; n++)
        for (unsigned i = 0; i < 4; i++)
            all[n].w[i] = n * 0x01010101u + (i << 28);
    register uint32_t p __asm__("r9") = (uint32_t)(uintptr_t)all;
#define LOAD(n)  "li 10," #n "*16; lvx " #n ",9,10;"
#define STORE(n) "li 10," #n "*16; vnor " #n "," #n "," #n "; stvx " #n ",9,10;"
#define NAME(n)  , "v" #n
    __asm__ volatile(EACH(LOAD) "li 0,0; sc;" EACH(STORE) :: "r"(p) : "r0", "r10", "memory" EACH(NAME));
    for (unsigned n = 0; n < 32; n++)
        for (unsigned i = 0; i < 4; i++)
            eq(all[n].w[i], ~(n * 0x01010101u + (i << 28)), "a register across an interrupt");
}

int main(void);
int main(void)
{
    puts_("UAM vector self-test (ppc32v, ppc-ref -o altivec=1)\n");
    install_vector();
    run("unavailable", t_unavailable);
    run("loadstore", t_loadstore);
    run("elements", t_elements);
    run("shift", t_shift);
    run("logic", t_logic);
    run("status", t_status);
    run("user", t_user);
    run("registers", t_registers);
    eq(n_other, 0, "other interrupts");

    puts_("result: ");
    puthex(n_pass);
    puts_(" passed, ");
    puthex(n_fail);
    puts_(" failed\n");
    puts_(n_fail ? "SELFTEST FAIL\n" : "SELFTEST PASS\n");
    return n_fail ? (int)((n_fail << 16) | 0x3333) : 0x5555;
}
