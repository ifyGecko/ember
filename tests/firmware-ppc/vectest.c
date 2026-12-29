/*
 * vectest.c - Bare-metal self-test of the PowerPC vector facility for the UAM ppc-ref
 * board and, built as 64-bit code, the ppc64-ref board, both with -o altivec=1: the vector-unavailable interrupt taken once by the first vector
 * instruction (the handler sets MSR[VEC] and retries, as a system that switches the
 * registers lazily does), vector loads and stores at every offset, element loads and
 * stores, lvsl and lvsr, the logical instructions, vsel, the splats of immediates, the
 * VSCR, the integer arithmetic as the compiler's intrinsics and predicates use it (against
 * the same sums in scalar C), the permutes, packs, multiplies and sums across likewise,
 * the floating point against the scalar unit, the compiler's float arithmetic, with VSCR[NJ]
 * as 0 and 1, a division refined from the estimate,
 * VRSAVE and the registers in problem state, the data-stream touches, and all 32 registers
 * kept across interrupts.
 *
 * start.S has no vector at 0xF20: main copies the one at 0xD00 there.
 */
#include <altivec.h>
#include <stdint.h>
#ifdef __powerpc64__
#include "mmu.h"
#endif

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
    uintptr_t r[32];
    uintptr_t cr, lr, ctr, xer, srr0, srr1, dar, dsisr;
} frame;

static volatile uint32_t n_vec, n_sc, n_other, last_vec, sc_msr;
void user_resume(void);
void enter_user(uintptr_t pc, uint32_t arg);

uintptr_t trap_handler(frame *f, uint32_t vec);
uintptr_t trap_handler(frame *f, uint32_t vec)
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
            f->srr1 &= ~(uintptr_t)MSR_PR;
            return (uintptr_t)user_resume;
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
    static volatile uintptr_t at[2] = { 0xD00, 0xF20 };   /* not constants to the compiler */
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

/* ---- integer arithmetic: the intrinsics against scalar C ---- */

static volatile uint32_t seed = 0x2545F491u;
static uint32_t rnd(void)
{
    uint32_t x = seed;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    return seed = x;
}

/* Operands: random, every other round with elements at the ends of their range. */
static void operands(quad *a, quad *b, unsigned round)
{
    static const uint32_t ends[4] = { 0x7F80FF00u, 0x80007FFFu, 0xFFFFFFFFu, 0x00000001u };
    for (unsigned i = 0; i < 4; i++) {
        a->w[i] = round & 1 ? ends[rnd() & 3] : rnd();
        b->w[i] = round & 2 ? ends[rnd() & 3] : rnd();
    }
}

static int32_t clamp(int32_t v, int32_t lo, int32_t hi, uint32_t *sat)
{
    if (v < lo || v > hi)
        *sat = 1;
    return v < lo ? lo : v > hi ? hi : v;
}

static uint32_t take_sat(void)
{
    quad q;
    q.v = (vector unsigned int)vec_mfvscr();
    vec_mtvscr(vec_splat_u32(0));
    return q.w[3];
}

/* One element type: T unsigned, S signed, their vectors, the elements' array in a quad, n of
 * them of w bits, the range's ends. Words saturate in t_words: their sums need more bits. */
#define NARROW(name, T, S, VT, VS, f, n, w)                                                      \
static void name(void)                                                                           \
{                                                                                                \
    const int32_t umax = (1 << (w)) - 1, smax = umax >> 1, smin = -smax - 1;                      \
    vec_mtvscr(vec_splat_u32(0));                                                                \
    for (unsigned round = 0; round < 24; round++) {                                              \
        quad a, b, r[10];                                                                        \
        uint32_t sat[4] = { 0, 0, 0, 0 };                                                        \
        operands(&a, &b, round);                                                                 \
        const VT x = (VT)a.v, y = (VT)b.v;                                                       \
        const VS sx = (VS)a.v, sy = (VS)b.v;                                                     \
        for (unsigned i = 0; i < (n); i++) {                                                     \
            const int32_t u = a.f[i], v = b.f[i], p = (S)a.f[i], q = (S)b.f[i];                  \
            r[0].f[i] = (T)clamp(u + v, 0, umax, &sat[0]);                                       \
            r[1].f[i] = (T)clamp(u - v, 0, umax, &sat[1]);                                       \
            r[2].f[i] = (T)clamp(p + q, smin, smax, &sat[2]);                                    \
            r[3].f[i] = (T)clamp(p - q, smin, smax, &sat[3]);                                    \
            r[4].f[i] = (T)((u + v + 1) >> 1);                                                   \
            r[5].f[i] = (T)((p + q + 1) >> 1);                                                   \
            r[6].f[i] = (T)(u + v);                                                              \
            r[7].f[i] = (T)(u - v);                                                              \
            r[8].f[i] = (T)(u << (v & ((w) - 1)) | u >> ((w) - (v & ((w) - 1))));                \
            r[9].f[i] = (T)(p >> (v & ((w) - 1)));                                               \
        }                                                                                        \
        eq_quad((vector unsigned int)vec_adds(x, y), &r[0], "vaddu*s");                          \
        eq(take_sat(), sat[0], "vaddu*s: SAT");                                                  \
        eq_quad((vector unsigned int)vec_subs(x, y), &r[1], "vsubu*s");                          \
        eq(take_sat(), sat[1], "vsubu*s: SAT");                                                  \
        eq_quad((vector unsigned int)vec_adds(sx, sy), &r[2], "vadds*s");                        \
        eq(take_sat(), sat[2], "vadds*s: SAT");                                                  \
        eq_quad((vector unsigned int)vec_subs(sx, sy), &r[3], "vsubs*s");                        \
        eq(take_sat(), sat[3], "vsubs*s: SAT");                                                  \
        eq_quad((vector unsigned int)vec_avg(x, y), &r[4], "vavgu*");                            \
        eq_quad((vector unsigned int)vec_avg(sx, sy), &r[5], "vavgs*");                          \
        eq_quad((vector unsigned int)vec_add(x, y), &r[6], "vaddu*m");                           \
        eq_quad((vector unsigned int)vec_sub(x, y), &r[7], "vsubu*m");                           \
        eq_quad((vector unsigned int)vec_rl(x, y), &r[8], "vrl*");                               \
        eq_quad((vector unsigned int)vec_sra(sx, y), &r[9], "vsra*");                            \
        eq(take_sat(), 0, "these leave SAT");                                                    \
        COMMON(T, S, VT, VS, f, n, w)                                                            \
    }                                                                                            \
}

/* What needs no more bits than the element has, words too; and the predicates, which the
 * compiler makes of the record forms and CR6. */
#define COMMON(T, S, VT, VS, f, n, w) {                                                          \
        quad c[9];                                                                               \
        unsigned n_eq = 0, n_gtu = 0, n_gts = 0;                                                 \
        for (unsigned i = 0; i < (n); i++) {                                                     \
            const T u = a.f[i], v = b.f[i];                                                      \
            const S p = (S)u, q = (S)v;                                                          \
            c[0].f[i] = u > v ? u : v;                                                           \
            c[1].f[i] = u < v ? u : v;                                                           \
            c[2].f[i] = (T)(p > q ? p : q);                                                      \
            c[3].f[i] = (T)(p < q ? p : q);                                                      \
            c[4].f[i] = (T)(u << (v & ((w) - 1)));                                               \
            c[5].f[i] = (T)(u >> (v & ((w) - 1)));                                               \
            c[6].f[i] = (T)(u == v ? -1 : 0);                                                    \
            c[7].f[i] = (T)(u > v ? -1 : 0);                                                     \
            c[8].f[i] = (T)(p > q ? -1 : 0);                                                     \
            n_eq += u == v;                                                                      \
            n_gtu += u > v;                                                                      \
            n_gts += p > q;                                                                      \
        }                                                                                        \
        eq_quad((vector unsigned int)vec_max(x, y), &c[0], "vmaxu*");                            \
        eq_quad((vector unsigned int)vec_min(x, y), &c[1], "vminu*");                            \
        eq_quad((vector unsigned int)vec_max(sx, sy), &c[2], "vmaxs*");                          \
        eq_quad((vector unsigned int)vec_min(sx, sy), &c[3], "vmins*");                          \
        eq_quad((vector unsigned int)vec_sl(x, y), &c[4], "vsl*");                               \
        eq_quad((vector unsigned int)vec_sr(x, y), &c[5], "vsr*");                               \
        eq_quad((vector unsigned int)vec_cmpeq(x, y), &c[6], "vcmpequ*");                        \
        eq_quad((vector unsigned int)vec_cmpgt(x, y), &c[7], "vcmpgtu*");                        \
        eq_quad((vector unsigned int)vec_cmpgt(sx, sy), &c[8], "vcmpgts*");                      \
        eq((uint32_t)vec_all_eq(x, y), n_eq == (n), "vec_all_eq");                               \
        eq((uint32_t)vec_any_eq(x, y), n_eq != 0, "vec_any_eq");                                 \
        eq((uint32_t)vec_all_eq(x, x), 1, "vec_all_eq of one operand");                          \
        eq((uint32_t)vec_all_gt(x, y), n_gtu == (n), "vec_all_gt, unsigned");                    \
        eq((uint32_t)vec_any_gt(x, y), n_gtu != 0, "vec_any_gt, unsigned");                      \
        eq((uint32_t)vec_all_gt(sx, sy), n_gts == (n), "vec_all_gt, signed");                    \
        eq((uint32_t)vec_any_gt(sx, sy), n_gts != 0, "vec_any_gt, signed");                      \
    }

NARROW(t_bytes, uint8_t, int8_t, vector unsigned char, vector signed char, b, 16, 8)
NARROW(t_halfwords, uint16_t, int16_t, vector unsigned short, vector signed short, h, 8, 16)

static void t_words(void)
{
    vec_mtvscr(vec_splat_u32(0));
    for (unsigned round = 0; round < 24; round++) {
        quad a, b, r[12];
        uint32_t sat[4] = { 0, 0, 0, 0 };
        operands(&a, &b, round);
        const vector unsigned int x = a.v, y = b.v;
        const vector signed int sx = (vector signed int)a.v, sy = (vector signed int)b.v;
        for (unsigned i = 0; i < 4; i++) {
            const uint32_t u = a.w[i], v = b.w[i], n = v & 31, sum = u + v, dif = u - v;
            const uint32_t end = 0x7FFFFFFFu + (u >> 31);     /* where a signed result ends */
            const uint32_t so = (~(u ^ v) & (u ^ sum)) >> 31, sb = ((u ^ v) & (u ^ dif)) >> 31;
            const int32_t p = (int32_t)u, q = (int32_t)v;
            r[0].w[i] = sum < u ? ~0u : sum;
            r[1].w[i] = u < v ? 0 : dif;
            r[2].w[i] = so ? end : sum;
            r[3].w[i] = sb ? end : dif;
            sat[0] |= sum < u;
            sat[1] |= u < v;
            sat[2] |= so;
            sat[3] |= sb;
            r[4].w[i] = (u >> 1) + (v >> 1) + ((u | v) & 1);
            r[5].w[i] = (uint32_t)((p >> 1) + (q >> 1) + (int32_t)((u | v) & 1));
            r[6].w[i] = sum;
            r[7].w[i] = dif;
            r[8].w[i] = u << n | (n ? u >> (32 - n) : 0);
            r[9].w[i] = (uint32_t)(p >> n);
            r[10].w[i] = sum < u;
            r[11].w[i] = u >= v;
        }
        eq_quad(vec_adds(x, y), &r[0], "vadduws");
        eq(take_sat(), sat[0], "vadduws: SAT");
        eq_quad(vec_subs(x, y), &r[1], "vsubuws");
        eq(take_sat(), sat[1], "vsubuws: SAT");
        eq_quad((vector unsigned int)vec_adds(sx, sy), &r[2], "vaddsws");
        eq(take_sat(), sat[2], "vaddsws: SAT");
        eq_quad((vector unsigned int)vec_subs(sx, sy), &r[3], "vsubsws");
        eq(take_sat(), sat[3], "vsubsws: SAT");
        eq_quad(vec_avg(x, y), &r[4], "vavguw");
        eq_quad((vector unsigned int)vec_avg(sx, sy), &r[5], "vavgsw");
        eq_quad(vec_add(x, y), &r[6], "vadduwm");
        eq_quad(vec_sub(x, y), &r[7], "vsubuwm");
        eq_quad(vec_rl(x, y), &r[8], "vrlw");
        eq_quad((vector unsigned int)vec_sra(sx, y), &r[9], "vsraw");
        eq_quad(vec_addc(x, y), &r[10], "vaddcuw");
        eq_quad(vec_subc(x, y), &r[11], "vsubcuw");
        eq(take_sat(), 0, "these leave SAT");
        COMMON(uint32_t, int32_t, vector unsigned int, vector signed int, w, 4, 32)
    }
}

/* The whole register by n bits: vslo then vsl, vsro then vsr. */
static void t_wide_shift(void)
{
    quad a, c, l, r;
    for (unsigned i = 0; i < 4; i++)
        a.w[i] = rnd();
    for (unsigned n = 0; n < 128; n++) {
        for (unsigned i = 0; i < 4; i++) {
            c.w[i] = n * 0x01010101u;
            l.w[i] = r.w[i] = 0;
        }
        for (unsigned i = 0; i < 128; i++) {
            if (i + n < 128)
                l.w[i / 32] |= (a.w[(i + n) / 32] >> (31 - (i + n) % 32) & 1u) << (31 - i % 32);
            if (i >= n)
                r.w[i / 32] |= (a.w[(i - n) / 32] >> (31 - (i - n) % 32) & 1u) << (31 - i % 32);
        }
        const vector unsigned char by = (vector unsigned char)c.v;
        eq_quad(vec_sll(vec_slo(a.v, by), by), &l, "vslo, vsl");
        eq_quad(vec_srl(vec_sro(a.v, by), by), &r, "vsro, vsr");
    }
}

/* ---- permutes, packs, multiplies, sums: the intrinsics against scalar C ---- */

typedef vector unsigned char vu8;
typedef vector signed char vs8;
typedef vector unsigned short vu16;
typedef vector signed short vs16;
typedef vector unsigned int vu32;
typedef vector signed int vs32;
#define U32(v) ((vu32)(v))

#define SIXTEEN(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15)

static void t_permute(void)
{
    for (unsigned round = 0; round < 12; round++) {
        quad a, b, c, w[16];
        operands(&a, &b, round);
        operands(&c, &w[0], 0);
        const vu8 x = (vu8)a.v, y = (vu8)b.v;
        for (unsigned i = 0; i < 16; i++) {
            const unsigned n = c.b[i] & 31;
            w[0].b[i] = n < 16 ? a.b[n] : b.b[n - 16];
        }
        eq_quad(U32(vec_perm(x, y, (vu8)c.v)), &w[0], "vperm");
        for (unsigned n = 0; n < 16; n++)
            for (unsigned i = 0; i < 16; i++)
                w[n].b[i] = n + i < 16 ? a.b[n + i] : b.b[n + i - 16];
#define SLD(n) eq_quad(U32(vec_sld(x, y, n)), &w[n], "vsldoi");
        SIXTEEN(SLD)
        for (unsigned n = 0; n < 16; n++)
            for (unsigned i = 0; i < 16; i++)
                w[n].b[i] = b.b[n];
#define SPLAT(n) eq_quad(U32(vec_splat(y, n)), &w[n], "vspltb");
        SIXTEEN(SPLAT)
        for (unsigned i = 0; i < 8; i++) {
            w[0].h[i] = b.h[5];
            w[1].w[i / 2] = b.w[2];
            w[2].b[2 * i] = a.b[i];
            w[2].b[2 * i + 1] = b.b[i];
            w[3].b[2 * i] = a.b[8 + i];
            w[3].b[2 * i + 1] = b.b[8 + i];
            w[4].h[i] = i & 1 ? b.h[i / 2] : a.h[i / 2];
            w[5].h[i] = i & 1 ? b.h[4 + i / 2] : a.h[4 + i / 2];
            w[6].w[i / 2] = i & 2 ? b.w[i / 4] : a.w[i / 4];
            w[7].w[i / 2] = i & 2 ? b.w[2 + i / 4] : a.w[2 + i / 4];
        }
        eq_quad(U32(vec_splat((vu16)b.v, 5)), &w[0], "vsplth");
        eq_quad(vec_splat(b.v, 2), &w[1], "vspltw");
        eq_quad(U32(vec_mergeh(x, y)), &w[2], "vmrghb");
        eq_quad(U32(vec_mergel(x, y)), &w[3], "vmrglb");
        eq_quad(U32(vec_mergeh((vu16)a.v, (vu16)b.v)), &w[4], "vmrghh");
        eq_quad(U32(vec_mergel((vu16)a.v, (vu16)b.v)), &w[5], "vmrglh");
        eq_quad(vec_mergeh(a.v, b.v), &w[6], "vmrghw");
        eq_quad(vec_mergel(a.v, b.v), &w[7], "vmrglw");
    }
    /* what the two are for: an unaligned quadword, by lvsl and vperm */
    fill();
    for (int o = 0; o < 32; o++) {
        quad w;
        for (int i = 0; i < 16; i++)
            w.b[i] = mem[o + i];
        eq_quad(U32(vec_perm(vec_ld(o, mem), vec_ld(o + 15, mem), vec_lvsl(o, mem))), &w, "an unaligned load");
    }
}

static void t_pack(void)
{
    vec_mtvscr(vec_splat_u32(0));
    for (unsigned round = 0; round < 24; round++) {
        quad a, b, w[15];
        uint32_t sat[6] = { 0, 0, 0, 0, 0, 0 };
        operands(&a, &b, round);
        if (round & 4)   /* few of these saturate */
            for (unsigned i = 0; i < 4; i++) {
                a.w[i] = (uint32_t)((int32_t)a.w[i] >> 15);
                b.w[i] &= 0x00FF007Fu;
            }
        for (unsigned i = 0; i < 16; i++) {
            const uint16_t h = i < 8 ? a.h[i] : b.h[i - 8];
            w[0].b[i] = (uint8_t)h;
            w[1].b[i] = (uint8_t)clamp(h, 0, 255, &sat[0]);
            w[2].b[i] = (uint8_t)clamp((int16_t)h, 0, 255, &sat[1]);
            w[3].b[i] = (uint8_t)clamp((int16_t)h, -128, 127, &sat[2]);
        }
        for (unsigned i = 0; i < 8; i++) {
            const uint32_t v = i < 4 ? a.w[i] : b.w[i - 4];
            w[4].h[i] = (uint16_t)v;
            w[5].h[i] = (uint16_t)(v > 0xFFFF ? 0xFFFF : v);
            sat[3] |= v > 0xFFFF;
            w[6].h[i] = (uint16_t)clamp((int32_t)v, 0, 0xFFFF, &sat[4]);
            w[7].h[i] = (uint16_t)clamp((int32_t)v, -0x8000, 0x7FFF, &sat[5]);
            w[8].h[i] = (uint16_t)((v >> 24 & 1) << 15 | (v >> 19 & 31) << 10 | (v >> 11 & 31) << 5 | (v >> 3 & 31));
            w[9].h[i] = (uint16_t)(int8_t)b.b[i];
            w[10].h[i] = (uint16_t)(int8_t)b.b[8 + i];
        }
        for (unsigned i = 0; i < 4; i++) {
            const uint16_t p = b.h[i], q = b.h[4 + i];
            w[11].w[i] = (uint32_t)(int16_t)p;
            w[12].w[i] = (uint32_t)(int16_t)q;
            w[13].w[i] = (p >> 15 ? 0xFF000000u : 0) | (p >> 10 & 31u) << 16 | (p >> 5 & 31u) << 8 | (p & 31u);
            w[14].w[i] = (q >> 15 ? 0xFF000000u : 0) | (q >> 10 & 31u) << 16 | (q >> 5 & 31u) << 8 | (q & 31u);
        }
        eq_quad(U32(vec_pack((vu16)a.v, (vu16)b.v)), &w[0], "vpkuhum");
        eq_quad(U32(vec_pack(a.v, b.v)), &w[4], "vpkuwum");
        eq_quad(U32(vec_packpx(a.v, b.v)), &w[8], "vpkpx");
        eq_quad(U32(vec_unpackh((vs8)b.v)), &w[9], "vupkhsb");
        eq_quad(U32(vec_unpackl((vs8)b.v)), &w[10], "vupklsb");
        eq_quad(U32(vec_unpackh((vs16)b.v)), &w[11], "vupkhsh");
        eq_quad(U32(vec_unpackl((vs16)b.v)), &w[12], "vupklsh");
        eq_quad(vec_unpackh((vector pixel)b.v), &w[13], "vupkhpx");
        eq_quad(vec_unpackl((vector pixel)b.v), &w[14], "vupklpx");
        eq(take_sat(), 0, "these leave SAT");
        eq_quad(U32(vec_packs((vu16)a.v, (vu16)b.v)), &w[1], "vpkuhus");
        eq(take_sat(), sat[0], "vpkuhus: SAT");
        eq_quad(U32(vec_packsu((vs16)a.v, (vs16)b.v)), &w[2], "vpkshus");
        eq(take_sat(), sat[1], "vpkshus: SAT");
        eq_quad(U32(vec_packs((vs16)a.v, (vs16)b.v)), &w[3], "vpkshss");
        eq(take_sat(), sat[2], "vpkshss: SAT");
        eq_quad(U32(vec_packs(a.v, b.v)), &w[5], "vpkuwus");
        eq(take_sat(), sat[3], "vpkuwus: SAT");
        eq_quad(U32(vec_packsu((vs32)a.v, (vs32)b.v)), &w[6], "vpkswus");
        eq(take_sat(), sat[4], "vpkswus: SAT");
        eq_quad(U32(vec_packs((vs32)a.v, (vs32)b.v)), &w[7], "vpkswss");
        eq(take_sat(), sat[5], "vpkswss: SAT");
    }
}

static void t_multiply(void)
{
    vec_mtvscr(vec_splat_u32(0));
    for (unsigned round = 0; round < 24; round++) {
        quad a, b, c, w[11];
        uint32_t sat[2] = { 0, 0 };
        operands(&a, &b, round);
        operands(&c, &w[0], round >> 2);
        for (unsigned i = 0; i < 8; i++) {
            const unsigned e = 2 * i, o = e + 1;
            const int32_t p = (int16_t)a.h[i] * (int16_t)b.h[i], z = (int16_t)c.h[i];
            w[0].h[i] = (uint16_t)(a.b[e] * b.b[e]);
            w[1].h[i] = (uint16_t)(a.b[o] * b.b[o]);
            w[2].h[i] = (uint16_t)((int8_t)a.b[e] * (int8_t)b.b[e]);
            w[3].h[i] = (uint16_t)((int8_t)a.b[o] * (int8_t)b.b[o]);
            w[8].h[i] = (uint16_t)clamp((p >> 15) + z, -0x8000, 0x7FFF, &sat[0]);
            w[9].h[i] = (uint16_t)clamp(((p + 0x4000) >> 15) + z, -0x8000, 0x7FFF, &sat[1]);
            w[10].h[i] = (uint16_t)((uint32_t)a.h[i] * b.h[i] + c.h[i]);
        }
        for (unsigned i = 0; i < 4; i++) {
            const unsigned e = 2 * i, o = e + 1;
            w[4].w[i] = (uint32_t)a.h[e] * b.h[e];
            w[5].w[i] = (uint32_t)a.h[o] * b.h[o];
            w[6].w[i] = (uint32_t)((int16_t)a.h[e] * (int16_t)b.h[e]);
            w[7].w[i] = (uint32_t)((int16_t)a.h[o] * (int16_t)b.h[o]);
        }
        eq_quad(U32(vec_mule((vu8)a.v, (vu8)b.v)), &w[0], "vmuleub");
        eq_quad(U32(vec_mulo((vu8)a.v, (vu8)b.v)), &w[1], "vmuloub");
        eq_quad(U32(vec_mule((vs8)a.v, (vs8)b.v)), &w[2], "vmulesb");
        eq_quad(U32(vec_mulo((vs8)a.v, (vs8)b.v)), &w[3], "vmulosb");
        eq_quad(U32(vec_mule((vu16)a.v, (vu16)b.v)), &w[4], "vmuleuh");
        eq_quad(U32(vec_mulo((vu16)a.v, (vu16)b.v)), &w[5], "vmulouh");
        eq_quad(U32(vec_mule((vs16)a.v, (vs16)b.v)), &w[6], "vmulesh");
        eq_quad(U32(vec_mulo((vs16)a.v, (vs16)b.v)), &w[7], "vmulosh");
        eq_quad(U32(vec_mladd((vu16)a.v, (vu16)b.v, (vu16)c.v)), &w[10], "vmladduhm");
        eq(take_sat(), 0, "these leave SAT");
        eq_quad(U32(vec_madds((vs16)a.v, (vs16)b.v, (vs16)c.v)), &w[8], "vmhaddshs");
        eq(take_sat(), sat[0], "vmhaddshs: SAT");
        eq_quad(U32(vec_mradds((vs16)a.v, (vs16)b.v, (vs16)c.v)), &w[9], "vmhraddshs");
        eq(take_sat(), sat[1], "vmhraddshs: SAT");
    }
}

static uint32_t clamp_word(int64_t v, int64_t lo, int64_t hi, uint32_t *sat)
{
    if (v < lo || v > hi)
        *sat = 1;
    return (uint32_t)(v < lo ? lo : v > hi ? hi : v);
}

static void t_sum(void)
{
    const int64_t smin = -(int64_t)0x80000000u, smax = 0x7FFFFFFF, umax = 0xFFFFFFFFu;
    vec_mtvscr(vec_splat_u32(0));
    for (unsigned round = 0; round < 24; round++) {
        quad a, b, c, w[11];
        uint32_t sat[7] = { 0, 0, 0, 0, 0, 0, 0 };
        int64_t all = 0;
        operands(&a, &b, round);
        operands(&c, &w[0], round >> 2);
        for (unsigned i = 0; i < 4; i++) {
            const int32_t sz = (int32_t)c.w[i];
            uint32_t ub = 0, uh = 0, mb = 0, sh = 0;   /* modulo */
            int64_t us = c.w[i], ss = sz, s4ub = c.w[i], s4sb = sz, s4sh = sz;
            for (unsigned k = 4 * i; k < 4 * i + 4; k++) {
                ub += (uint32_t)a.b[k] * b.b[k];
                mb += (uint32_t)((int8_t)a.b[k] * (int32_t)b.b[k]);
                s4ub += a.b[k];
                s4sb += (int8_t)a.b[k];
            }
            for (unsigned k = 2 * i; k < 2 * i + 2; k++) {
                const uint32_t u = (uint32_t)a.h[k] * b.h[k];
                const int32_t s = (int16_t)a.h[k] * (int16_t)b.h[k];
                uh += u;
                sh += (uint32_t)s;
                us += u;
                ss += s;
                s4sh += (int16_t)a.h[k];
            }
            w[0].w[i] = c.w[i] + ub;
            w[1].w[i] = c.w[i] + mb;
            w[2].w[i] = c.w[i] + uh;
            w[3].w[i] = c.w[i] + sh;
            w[4].w[i] = clamp_word(us, 0, umax, &sat[0]);
            w[5].w[i] = clamp_word(ss, smin, smax, &sat[1]);
            w[6].w[i] = clamp_word(s4ub, 0, umax, &sat[2]);
            w[7].w[i] = clamp_word(s4sb, smin, smax, &sat[3]);
            w[8].w[i] = clamp_word(s4sh, smin, smax, &sat[4]);
            w[9].w[i] = i & 1 ? clamp_word((int64_t)(int32_t)a.w[i - 1] + (int32_t)a.w[i] + sz, smin, smax, &sat[5]) : 0;
            w[10].w[i] = 0;
            all += (int32_t)a.w[i];
        }
        w[10].w[3] = clamp_word(all + (int32_t)c.w[3], smin, smax, &sat[6]);
        eq_quad(vec_msum((vu8)a.v, (vu8)b.v, c.v), &w[0], "vmsumubm");
        eq_quad(U32(vec_msum((vs8)a.v, (vu8)b.v, (vs32)c.v)), &w[1], "vmsummbm");
        eq_quad(vec_msum((vu16)a.v, (vu16)b.v, c.v), &w[2], "vmsumuhm");
        eq_quad(U32(vec_msum((vs16)a.v, (vs16)b.v, (vs32)c.v)), &w[3], "vmsumshm");
        eq(take_sat(), 0, "these leave SAT");
        eq_quad(vec_msums((vu16)a.v, (vu16)b.v, c.v), &w[4], "vmsumuhs");
        eq(take_sat(), sat[0], "vmsumuhs: SAT");
        eq_quad(U32(vec_msums((vs16)a.v, (vs16)b.v, (vs32)c.v)), &w[5], "vmsumshs");
        eq(take_sat(), sat[1], "vmsumshs: SAT");
        eq_quad(vec_sum4s((vu8)a.v, c.v), &w[6], "vsum4ubs");
        eq(take_sat(), sat[2], "vsum4ubs: SAT");
        eq_quad(U32(vec_sum4s((vs8)a.v, (vs32)c.v)), &w[7], "vsum4sbs");
        eq(take_sat(), sat[3], "vsum4sbs: SAT");
        eq_quad(U32(vec_sum4s((vs16)a.v, (vs32)c.v)), &w[8], "vsum4shs");
        eq(take_sat(), sat[4], "vsum4shs: SAT");
        eq_quad(U32(vec_sum2s((vs32)a.v, (vs32)c.v)), &w[9], "vsum2sws");
        eq(take_sat(), sat[5], "vsum2sws: SAT");
        eq_quad(U32(vec_sums((vs32)a.v, (vs32)c.v)), &w[10], "vsumsws");
        eq(take_sat(), sat[6], "vsumsws: SAT");
    }
}

/* ---- floating point: the intrinsics against the scalar unit ---- */

typedef vector float vf;
typedef union fquad { float f[4]; uint32_t w[4]; vf v; vu32 u; vs32 s; } fquad;

static void eq_f(vf got, const fquad *want, const char *what)
{
    const fquad g = { .v = got };
    for (unsigned i = 0; i < 4; i++)
        eq(g.w[i], want->w[i], what);
}

/* Any bits; numbers near 1, that cancel and round; the ends of the range, NaNs, zeros. */
static void float_operand(fquad *q, unsigned how)
{
    static const uint32_t ends[16] = {
        0x00000000u, 0x80000000u, 0x00000001u, 0x807FFFFFu, 0x00800000u, 0x7F7FFFFFu, 0x7F800000u, 0xFF800000u,
        0x7FC00001u, 0xFF800002u, 0x3F800000u, 0xBF800000u, 0x3F000000u, 0xC0200000u, 0x4B000001u, 0xCF000000u,
    };
    for (unsigned i = 0; i < 4; i++)
        q->w[i] = how == 0 ? rnd() : how == 1 ? (rnd() & 0x83FFFFFFu) | 0x3C000000u : ends[rnd() & 15];
}

static float flush(float x, int nj)   /* a denormal as NJ makes it */
{
    fquad q;
    q.f[0] = x;
    if (nj && !(q.w[0] & 0x7F800000u))
        q.w[0] &= 0x80000000u;
    return q.f[0];
}

static void t_float(void)
{
    static vs32 nj_on;
    nj_on = (vs32){ 0, 0, 0, 0x00010000 };
    for (unsigned round = 0; round < 72; round++) {
        const int nj = round & 1;
        vec_mtvscr(nj ? nj_on : vec_splat_s32(0));
        fquad a, b, c, r[6];
        unsigned n_eq = 0, n_ge = 0, n_gt = 0, n_in = 0;
        float_operand(&a, round / 2 % 3);
        float_operand(&b, round / 6 % 3);
        float_operand(&c, round / 18 % 3);
        for (unsigned i = 0; i < 4; i++) {
            const float x = flush(a.f[i], nj), y = flush(b.f[i], nj), z = flush(c.f[i], nj);
            float fused;
            r[0].f[i] = flush(x + y, nj);
            r[1].f[i] = flush(x - y, nj);
            __asm__("fmadds %0,%1,%2,%3" : "=f"(fused) : "f"(x), "f"(z), "f"(y));
            r[2].f[i] = flush(fused, nj);
            __asm__("fnmsubs %0,%1,%2,%3" : "=f"(fused) : "f"(x), "f"(z), "f"(y));
            r[3].f[i] = flush(fused, nj);
            r[4].f[i] = flush(1.0f / y, nj);
            r[5].w[i] = (x <= y ? 0 : 0x80000000u) | (x >= -y ? 0 : 0x40000000u);
            n_eq += x == y;
            n_ge += x >= y;
            n_gt += x > y;
            n_in += x <= y && x >= -y;
        }
        eq_f(vec_add(a.v, b.v), &r[0], "vaddfp");
        eq_f(vec_sub(a.v, b.v), &r[1], "vsubfp");
        eq_f(vec_madd(a.v, c.v, b.v), &r[2], "vmaddfp");
        eq_f(vec_nmsub(a.v, c.v, b.v), &r[3], "vnmsubfp");
        eq_f(vec_re(b.v), &r[4], "vrefp");
        eq_f((vf)vec_cmpb(a.v, b.v), &r[5], "vcmpbfp");
        eq((uint32_t)vec_all_eq(a.v, b.v), n_eq == 4, "vec_all_eq");
        eq((uint32_t)vec_any_eq(a.v, b.v), n_eq != 0, "vec_any_eq");
        eq((uint32_t)vec_all_ge(a.v, b.v), n_ge == 4, "vec_all_ge");
        eq((uint32_t)vec_any_ge(a.v, b.v), n_ge != 0, "vec_any_ge");
        eq((uint32_t)vec_all_gt(a.v, b.v), n_gt == 4, "vec_all_gt");
        eq((uint32_t)vec_all_ngt(a.v, b.v), n_gt == 0, "vec_all_ngt");
        eq((uint32_t)vec_all_in(a.v, b.v), n_in == 4, "vec_all_in");
        eq((uint32_t)vec_any_out(a.v, b.v), n_in != 4, "vec_any_out");
        for (unsigned i = 0; i < 4; i++) {
            const float x = flush(a.f[i], nj), y = flush(b.f[i], nj);
            const uint32_t nan = x != x ? a.w[i] : y != y ? b.w[i] : 0;
            fquad xq = { .f = { x, y } };
            r[0].w[i] = x == y ? ~0u : 0;
            r[1].w[i] = x >= y ? ~0u : 0;
            r[2].w[i] = x > y ? ~0u : 0;
            r[3].w[i] = nan ? nan | 0x00400000u : x > y ? xq.w[0] : x < y ? xq.w[1] : xq.w[0] & xq.w[1];
            r[4].w[i] = nan ? nan | 0x00400000u : x < y ? xq.w[0] : x > y ? xq.w[1] : xq.w[0] | xq.w[1];
        }
        eq_f((vf)vec_cmpeq(a.v, b.v), &r[0], "vcmpeqfp");
        eq_f((vf)vec_cmpge(a.v, b.v), &r[1], "vcmpgefp");
        eq_f((vf)vec_cmpgt(a.v, b.v), &r[2], "vcmpgtfp");
        eq_f(vec_max(a.v, b.v), &r[3], "vmaxfp");
        eq_f(vec_min(a.v, b.v), &r[4], "vminfp");
    }
    vec_mtvscr(vec_splat_s32(0));
}

static void t_float_int(void)
{
    vec_mtvscr(vec_splat_u32(0));
    for (unsigned round = 0; round < 24; round++) {
        fquad a, r[8];
        uint32_t sat[2] = { 0, 0 };
        quad n;
        for (unsigned i = 0; i < 4; i++) {
            n.w[i] = rnd() >> (rnd() & 31);
            a.f[i] = (float)(int32_t)rnd() * (round & 1 ? 0x1p-30f : 0x1p-12f);
            const float x = a.f[i];
            int32_t t = (int32_t)x;   /* toward zero */
            const float d = x - (float)t, m = d < 0 ? -d : d;
            const int32_t away = x < 0 ? -1 : 1, near = m > 0.5f || (m == 0.5f && (t & 1)) ? t + away : t;
            const uint32_t sign = a.w[i] & 0x80000000u;
            r[0].f[i] = (float)near;
            r[1].f[i] = (float)t;
            r[2].f[i] = (float)(d > 0 ? t + 1 : t);
            r[3].f[i] = (float)(d < 0 ? t - 1 : t);
            for (unsigned k = 0; k < 4; k++)
                r[k].w[i] |= sign;            /* a zero keeps the sign */
            r[4].f[i] = (float)((double)n.w[i] * 0x1p-9);
            r[5].f[i] = (float)((double)(int32_t)n.w[i] * 0x1p-31);
            const double u = (double)x * 0x1p12, s = (double)x * 0x1p14;
            r[6].w[i] = u <= -1.0 ? 0 : u >= 0x1p32 ? ~0u
                      : u < 0 ? 0 : u >= 0x1p31 ? (uint32_t)(int32_t)(u - 0x1p31) + 0x80000000u : (uint32_t)(int32_t)u;
            r[7].w[i] = s < -0x1p31 ? 0x80000000u : s >= 0x1p31 ? 0x7FFFFFFFu : (uint32_t)(int32_t)s;
            sat[0] |= u <= -1.0 || u >= 0x1p32;
            sat[1] |= s < -0x1p31 || s >= 0x1p31;
        }
        eq_f(vec_round(a.v), &r[0], "vrfin");
        eq_f(vec_trunc(a.v), &r[1], "vrfiz");
        eq_f(vec_ceil(a.v), &r[2], "vrfip");
        eq_f(vec_floor(a.v), &r[3], "vrfim");
        eq_f(vec_ctf(n.v, 9), &r[4], "vcfux");
        eq_f(vec_ctf((vs32)n.v, 31), &r[5], "vcfsx");
        eq(take_sat(), 0, "these leave SAT");
        eq_f((vf)vec_ctu(a.v, 12), &r[6], "vctuxs");
        eq(take_sat(), sat[0], "vctuxs: SAT");
        eq_f((vf)vec_cts(a.v, 14), &r[7], "vctsxs");
        eq(take_sat(), sat[1], "vctsxs: SAT");
    }
}

/* What the estimates are for: a quotient by the manual's Newton-Raphson step (4.2.2.1.1),
 * two of them and the residual, is the divide instruction's; and powers of two, exact. */
static void t_estimates(void)
{
    const vf one = vec_ctf(vec_splat_u32(1), 0);
    for (unsigned round = 0; round < 24; round++) {
        fquad a, b, w, l;
        for (unsigned i = 0; i < 4; i++) {
            a.w[i] = (rnd() & 0x07FFFFFFu) | 0x3C000000u;
            b.w[i] = (rnd() & 0x07FFFFFFu) | 0x3C000000u;
            w.f[i] = a.f[i] / b.f[i];
        }
        vf y = vec_re(b.v);
        y = vec_madd(vec_nmsub(y, b.v, one), y, y);
        y = vec_madd(vec_nmsub(y, b.v, one), y, y);
        const vf q = vec_madd(a.v, y, (vf)vec_sl(vec_splat_u32(-1), vec_splat_u32(-1)));
        eq_f(vec_madd(vec_nmsub(b.v, q, a.v), y, q), &w, "a / b");
        for (unsigned i = 0; i < 4; i++) {
            const uint32_t e = 1 + rnd() % 254;
            w.w[i] = e << 23;                        /* 2^(e - 127) */
            l.f[i] = (float)((int32_t)e - 127);
            const uint32_t h = (e - 1) / 2;
            a.w[i] = (1 + 2 * h) << 23;              /* 2^(2h - 126), and one over its root */
            b.w[i] = (127 + 63 - h) << 23;
        }
        eq_f(vec_expte(l.v), &w, "vexptefp");
        eq_f(vec_loge(w.v), &l, "vlogefp");
        eq_f(vec_rsqrte(a.v), &b, "vrsqrtefp");
    }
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
    enter_user((uintptr_t)user_code, 0xF000000Fu);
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
    register quad *p __asm__("r9") = all;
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
    puts_(sizeof(void *) == 8 ? "UAM vector self-test (ppc64, ppc64-ref -o altivec=1)\n"
                              : "UAM vector self-test (ppc32v, ppc-ref -o altivec=1)\n");
    install_vector();
    run("unavailable", t_unavailable);
    run("loadstore", t_loadstore);
    run("elements", t_elements);
    run("shift", t_shift);
    run("logic", t_logic);
    run("status", t_status);
    run("bytes", t_bytes);
    run("halfwords", t_halfwords);
    run("words", t_words);
    run("wide shift", t_wide_shift);
    run("permute", t_permute);
    run("pack", t_pack);
    run("multiply", t_multiply);
    run("sum", t_sum);
    run("float", t_float);
    run("float integers", t_float_int);
    run("estimates", t_estimates);
#ifdef __powerpc64__   /* problem state is translated there */
    mmu_table();
    mmu_identity();
#endif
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
