/*
 * fbench.c - Float and vector kernels beside integer kernels of the same shape (REDESIGN
 * 20.12), for the guests whose float units the lifters decode: x86-64 with SSE2 scalar
 * float (x86) and with the x87 (-mfpmath=387: x87), PowerPC with its FPU (ppc), and
 * PIC32MZ with the FPU and the DSP ASE (pic32mz); natively for the host.
 *
 *   idot sdot ddot    dot products of 1024 int32 / binary32 / binary64
 *   imat smat dmat    16x16 matrix multiplies
 *   dsqdiv            square root and divide (binary64)
 *   cvt               int to float and back
 *   vcopy             a 128-bit copy and xor
 *   vint              packed add, shift and shuffle (vector extensions)
 *   vflt              packed binary32 multiply-add
 *   dsp               MIPS DSP addq_s.ph / shll_s.ph where built with the DSP ASE, else scalar
 *
 * Loop bounds and indices are integer only, so a run whose float results were wrong would
 * run the same guest instructions. Each kernel runs FBENCH_ROUNDS times (idot, imat and
 * vcopy ten times that, to take a comparable time); with FBENCH_ONLY=n only kernel n runs.
 * Each prints "fb: NAME SUM" and the run "fb: total X". Built with FBENCH_EXPECT (the host
 * build's sums, kernel by kernel, where the guest's float is the host's), the guest checks
 * its sums against them and fails if one differs. tools/xbench.sh --float times the kernels
 * one by one; the identity table runs them all at a few rounds (tests/meson.build).
 */
#include <stddef.h>
#include <stdint.h>

#ifndef FBENCH_ROUNDS
#define FBENCH_ROUNDS 20000
#endif

/* ---- the board: console output ------------------------------------------------ */

#if defined(BENCH_HOST)
#include <stdio.h>
static void putc_(char c) { putchar(c); }
#elif defined(__x86_64__)
#define COM1 0x3F8
static void putc_(char c)
{
    uint8_t lsr;
    do
        __asm__ volatile("inb %1, %0" : "=a"(lsr) : "Nd"((uint16_t)(COM1 + 5)));
    while (!(lsr & 0x20));
    __asm__ volatile("outb %0, %1" : : "a"((uint8_t)c), "Nd"((uint16_t)COM1));
}
#else
#if defined(__mips__) && defined(BENCH_PIC32)
#define UART0 0xbf820000u  /* pic32-ref */
#elif defined(__powerpc__)
#define UART0 0xf0000000u  /* ppc-ref */
#else
#error "no board for this ISA"
#endif
#define REG8(a) (*(volatile uint8_t *)(uintptr_t)(a))
static void putc_(char c)
{
    while (!(REG8(UART0 + 5) & 0x20))
        ;
    REG8(UART0) = (uint8_t)c;
}
#endif

static void puts_(const char *s)
{
    while (*s)
        putc_(*s++);
}

static void puthex(uint32_t v)
{
    for (int i = 28; i >= 0; i -= 4)
        putc_("0123456789abcdef"[(v >> i) & 15]);
}

#if !defined(BENCH_HOST)
/* The compiler may call these for copies and clears. */
void *memcpy(void *d, const void *s, size_t n);
void *memcpy(void *d, const void *s, size_t n)
{
    uint8_t *dp = d;
    const uint8_t *sp = s;
    while (n--)
        *dp++ = *sp++;
    return d;
}
void *memset(void *d, int c, size_t n);
void *memset(void *d, int c, size_t n)
{
    uint8_t *dp = d;
    while (n--)
        *dp++ = (uint8_t)c;
    return d;
}

#if defined(BENCH_PIC32)
/* The PIC32 start code's interrupt stubs call this; nothing here enables interrupts. */
void irq_handler(unsigned level);
void irq_handler(unsigned level) { (void)level; }
#endif

/* An exception is a failed run: report it and stop. */
uint32_t trap_handler(void *frame);
uint32_t trap_handler(void *frame)
{
    (void)frame;
    puts_("fb: unexpected exception\n");
    for (;;)
        ;
}
#endif

/* ---- data ---------------------------------------------------------------------- */

static uint32_t rng;
static uint32_t lcg(void)
{
    rng = rng * 1664525u + 1013904223u;
    return rng;
}

#define N 1024
#define M 16
typedef uint8_t  v16u8  __attribute__((vector_size(16)));
typedef uint16_t v8u16  __attribute__((vector_size(16)));
typedef uint32_t v4u32  __attribute__((vector_size(16)));
typedef float    v4f32  __attribute__((vector_size(16)));

static int32_t ia[N], ib[N];
static float   fa[N], fb[N];
static double  da[N], db[N];
static int32_t im[M][M], im2[M][M], im3[M][M];
static float   fm[M][M], fm2[M][M], fm3[M][M];
static double  dm[M][M], dm2[M][M], dm3[M][M];
static v16u8   vbuf[256], vdst[256];
static v4f32   vx[N / 4], vy[N / 4];

static uint32_t fbits(float f) { union { float f; uint32_t u; } x; x.f = f; return x.u; }
static uint32_t dbits(double d)
{
    union { double d; uint64_t u; } x;
    x.d = d;
    return (uint32_t)(x.u ^ (x.u >> 32));
}

/* ---- kernels --------------------------------------------------------------------- */

static uint32_t k_idot(void)
{
    int32_t s = 0;
    for (int i = 0; i < N; i++)
        s += ia[i] * ib[i];
    return (uint32_t)s;
}

static uint32_t k_sdot(void)
{
    float s = 0;
    for (int i = 0; i < N; i++)
        s += fa[i] * fb[i];
    return fbits(s);
}

static uint32_t k_ddot(void)
{
    double s = 0;
    for (int i = 0; i < N; i++)
        s += da[i] * db[i];
    return dbits(s);
}

static uint32_t k_imat(void)
{
    for (int i = 0; i < M; i++)
        for (int j = 0; j < M; j++) {
            int32_t s = 0;
            for (int k = 0; k < M; k++)
                s += im[i][k] * im2[k][j];
            im3[i][j] = s;
        }
    return (uint32_t)im3[3][5];
}

static uint32_t k_smat(void)
{
    for (int i = 0; i < M; i++)
        for (int j = 0; j < M; j++) {
            float s = 0;
            for (int k = 0; k < M; k++)
                s += fm[i][k] * fm2[k][j];
            fm3[i][j] = s;
        }
    return fbits(fm3[3][5]);
}

static uint32_t k_dmat(void)
{
    for (int i = 0; i < M; i++)
        for (int j = 0; j < M; j++) {
            double s = 0;
            for (int k = 0; k < M; k++)
                s += dm[i][k] * dm2[k][j];
            dm3[i][j] = s;
        }
    return dbits(dm3[3][5]);
}

#if defined(__powerpc__)
/* The 750 has no fsqrt in GCC's eyes; ppc-ref's FPU has it. */
static inline double sq(double x) { double r; __asm__("fsqrt %0,%1" : "=f"(r) : "f"(x)); return r; }
#else
#define sq __builtin_sqrt
#endif

static uint32_t k_dsqdiv(void)
{
    double s = 0;
    for (int i = 0; i < 256; i++)
        s += sq(da[i] * da[i] + 1.0) / (db[i] + 3.0);
    return dbits(s);
}

static uint32_t k_cvt(void)
{
    int32_t s = 0;
    for (int i = 0; i < N; i++)
        s += (int32_t)((float)ia[i] * 0.75f) ^ (int32_t)((double)ib[i] * 1.25);
    return (uint32_t)s;
}

static uint32_t k_vcopy(void)
{
    for (int i = 0; i < 256; i++)
        vdst[i] = vbuf[i];
    v16u8 x = { 0 };
    for (int i = 0; i < 256; i++)
        x ^= vdst[i];
    v4u32 y = (v4u32)x;
    return y[0] ^ y[1] ^ y[2] ^ y[3];
}

static uint32_t k_vint(void)
{
    v16u8 a = { 0 };
    v4u32 b = { 0 };
    v8u16 c = { 0 };
    const v4u32 sh = { 3, 2, 1, 0 };
    for (int i = 0; i < 256; i++) {
        v16u8 v = vbuf[i];
        a += v;
        b ^= ((v4u32)v) << 3;
#ifdef __clang__
        (void)sh;
        c += (v8u16)__builtin_shufflevector((v4u32)v, (v4u32)v, 3, 2, 1, 0);
#else
        c += (v8u16)__builtin_shuffle((v4u32)v, sh);
#endif
    }
    v4u32 r = (v4u32)a ^ b ^ (v4u32)c;
    return r[0] + r[1] + r[2] + r[3];
}

static uint32_t k_vflt(void)
{
    const v4f32 k = { 0.5f, 0.5f, 0.5f, 0.5f };
    for (int i = 0; i < N / 4; i++)
        vy[i] = vy[i] * k + vx[i];
    v4u32 r = (v4u32)vy[7];
    return r[0] ^ r[1];
}

static uint32_t k_dsp(void)
{
#if defined(__mips_dsp)
    typedef int16_t v2q15 __attribute__((vector_size(4)));
    v2q15 acc = { 0, 0 };
    const uint32_t *p = (const uint32_t *)vbuf;
    for (int i = 0; i < 1024; i++) {
        v2q15 v;
        __builtin_memcpy(&v, &p[i], 4);
        acc = __builtin_mips_addq_s_ph(acc, v);
        acc = __builtin_mips_shll_s_ph(acc, 1);
    }
    uint32_t r;
    __builtin_memcpy(&r, &acc, 4);
    return r;
#else
    uint32_t s = 0;
    const uint32_t *p = (const uint32_t *)vbuf;
    for (int i = 0; i < 1024; i++)
        s = (s + p[i]) << 1;
    return s;
#endif
}

static const struct { const char *name; uint32_t (*fn)(void); unsigned scale; } kernels[] = {
    { "idot", k_idot, 10 }, { "sdot", k_sdot, 1 }, { "ddot", k_ddot, 1 }, { "imat", k_imat, 10 },
    { "smat", k_smat, 1 }, { "dmat", k_dmat, 1 }, { "dsqdiv", k_dsqdiv, 1 }, { "cvt", k_cvt, 1 },
    { "vcopy", k_vcopy, 10 }, { "vint", k_vint, 1 }, { "vflt", k_vflt, 1 }, { "dsp", k_dsp, 1 },
};
#define N_KERNELS (sizeof kernels / sizeof kernels[0])

int main(void)
{
    rng = 0x1234567u;
    for (int i = 0; i < N; i++) {
        ia[i] = (int32_t)(lcg() >> 20) - 2048;
        ib[i] = (int32_t)(lcg() >> 20) - 2048;
        fa[i] = (float)ia[i] * 0.001f;
        fb[i] = (float)ib[i] * 0.002f;
        da[i] = (double)ia[i] * 0.001;
        db[i] = (double)ib[i] * 0.003 + 8.0;
        if (db[i] < 0)
            db[i] = -db[i];
    }
    for (int i = 0; i < M; i++)
        for (int j = 0; j < M; j++) {
            im[i][j] = ia[i * M + j];
            im2[i][j] = ib[i * M + j];
            fm[i][j] = fa[i * M + j];
            fm2[i][j] = fb[i * M + j];
            dm[i][j] = da[i * M + j];
            dm2[i][j] = db[i * M + j];
        }
    for (int i = 0; i < 256; i++)
        for (int j = 0; j < 16; j++)
            vbuf[i][j] = (uint8_t)(lcg() >> 24);
    for (int i = 0; i < N / 4; i++)
        for (int j = 0; j < 4; j++) {
            vx[i][j] = fa[i * 4 + j];
            vy[i][j] = fb[i * 4 + j];
        }
#ifdef FBENCH_EXPECT
    static const uint32_t expect[N_KERNELS] = FBENCH_EXPECT;
#endif
    uint32_t total = 0;
    int wrong = 0;
    for (unsigned k = 0; k < N_KERNELS; k++) {
#ifdef FBENCH_ONLY
        if (k != FBENCH_ONLY)
            continue;
#endif
        uint32_t sum = 0;
        for (unsigned r = 0; r < FBENCH_ROUNDS * kernels[k].scale; r++)
        {
            sum = (sum ^ kernels[k].fn()) * 0x01000193u;   /* every bit of each result counts */
            sum ^= sum >> 15;
        }
        puts_("fb: ");
        puts_(kernels[k].name);
        putc_(' ');
        puthex(sum);
#ifdef FBENCH_EXPECT
        if (sum != expect[k]) {
            puts_(" WRONG, the host's ");
            puthex(expect[k]);
            wrong = 1;
        }
#endif
        putc_('\n');
        total ^= sum;
    }
    puts_("fb: total ");
    puthex(total);
    putc_('\n');
#if defined(BENCH_HOST)
    return wrong;
#else
    return wrong ? 1 : 0x5555;   /* the start code hands it to the test finisher */
#endif
}
