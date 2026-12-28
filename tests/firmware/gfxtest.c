/*
 * gfxtest.c - A guest that draws with gfxtoy (tests/boards/gfxtoy.h) on rv32-gfx-test: a
 * triangle, shaded from corner to corner and textured, turning about its upright axis in front of a
 * plain one, in three frames of 128 x 96 on two buffers.
 *
 * It paints a 32 x 32 texture of 16-bit texels in the library's swizzled order, loads a vertex and
 * a fragment program, then for each frame clears, draws twice and presents, and waits for the
 * end of each command: by polling in the first frame, asleep until the interrupt in the others.
 * After each frame it reads the pixels back and prints "gfx: frame N: S samples, hash H" (FNV-1a
 * of the buffer's 16-bit words). Then it draws a cube of eight vertices by 36 indices into the
 * buffer that is not shown, prints "gfx: indexed: ..." the same way, and at the end checks that a
 * command the device refuses says so.
 * Status 0; else 1 for a wrong ID, 2 for an error of the device, 3 for a missing refusal.
 *
 * No floating point here: positions, colours and constants are the compiler's.
 */
#include <stdint.h>

#include "gfxtoy_regs.h"
#include "uam/gfx_ir.h"

#define UART0    0x10000000u
#define FINISHER 0x00100000u
#define PLIC     0x0C000000u
#define TOY      0x10060000u
#define TOY_IRQ  11u
#define REG8(a)  (*(volatile uint8_t *)(uintptr_t)(a))
#define REG32(a) (*(volatile uint32_t *)(uintptr_t)(a))
#define GFX(r)   REG32(TOY + (r))

#define W 128u
#define H 96u

static uint16_t frame[2][H][W] __attribute__((aligned(64)));
static uint16_t depth[H][W] __attribute__((aligned(64)));
static uint16_t texels[32 * 32] __attribute__((aligned(64)));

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

static void puthex(uint32_t v)
{
    for (int i = 28; i >= 0; i -= 4)
        putc_("0123456789abcdef"[v >> i & 15]);
}

static void putdec(unsigned v)
{
    char b[12];
    int i = 0;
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

uint32_t trap_handler(uint32_t *regs);
uint32_t trap_handler(uint32_t *regs)
{
    (void)regs;
    uint32_t cause;
    __asm__ volatile("csrr %0, mcause" : "=r"(cause));
    finish(0x40u + (cause & 0x1F));
    return 0;
}

/* ---- what is drawn ------------------------------------------------------------------- */

typedef struct vertex {
    float   at[3];
    float   uv[2];
    uint8_t rgba[4];
} vertex;

static const vertex triangle[3] = {
    { { -0.9f, -0.8f, 0 }, { 0, 2 }, { 255, 96, 64, 255 } },
    { { 0.9f, -0.8f, 0 }, { 2, 2 }, { 64, 255, 96, 255 } },
    { { 0, 0.9f, 0 }, { 1, 0 }, { 255, 255, 255, 255 } },
};
static const vertex behind[3] = {
    { { -0.9f, 0.5f, 0 }, { 0, 0 }, { 40, 60, 160, 255 } },
    { { 0, -0.9f, 0 }, { 0, 0 }, { 20, 30, 80, 255 } },
    { { 0.9f, 0.5f, 0 }, { 0, 0 }, { 40, 60, 160, 255 } },
};

/* Rows of a matrix: constants 0 to 3 are x, y, z and w of the position. Turned by 0.3, 0.8 and 1.2
 * about y, 2 away; the plain one is straight and 2.5 away. */
#define TURNED(c, s) { { 1.5f * (c), 0, 1.5f * (s), 0 }, { 0, 2.0f, 0, 0 },     \
                       { -0.5f * (s), 0, 0.5f * (c), 0.5f }, { -(s), 0, c, 2.0f } }
static const float turned[3][4][4] = {
    TURNED(0.955336f, 0.295520f), TURNED(0.696707f, 0.717356f), TURNED(0.362358f, 0.932039f),
};
static const float straight[4][4] = {
    { 1.5f, 0, 0, 0 }, { 0, 2.0f, 0, 0 }, { 0, 0, 0, 2.0f }, { 0, 0, 0, 2.5f },
};

#define IN(i)  { .file = UAM_GFX_FILE_INPUT, .index = (i), .swz = UAM_GFX_XYZW }
#define K(i)   { .file = UAM_GFX_FILE_CONST, .index = (i), .swz = UAM_GFX_XYZW }
#define TMP(i) { .file = UAM_GFX_FILE_TEMP, .index = (i), .swz = UAM_GFX_XYZW }
#define OUT(i, m) .file = UAM_GFX_FILE_OUTPUT, .dst = (i), .mask = (m)

static const uam_gfx_ins vertex_code[] = {
    { .op = UAM_GFX_OP_DP4, OUT(0, 1), .src = { IN(0), K(0) } },
    { .op = UAM_GFX_OP_DP4, OUT(0, 2), .src = { IN(0), K(1) } },
    { .op = UAM_GFX_OP_DP4, OUT(0, 4), .src = { IN(0), K(2) } },
    { .op = UAM_GFX_OP_DP4, OUT(0, 8), .src = { IN(0), K(3) } },
    { .op = UAM_GFX_OP_MOV, OUT(1, 15), .src = { IN(1) } },
    { .op = UAM_GFX_OP_MOV, OUT(2, 15), .src = { IN(2) } },
};
/* the texture times the colour, and a little of the colour added: a literal follows the code */
static const struct {
    uam_gfx_ins ins[3];
    float       lit[4];
} fragment_code = {
    { { .op = UAM_GFX_OP_TEX, .target = UAM_GFX_TEX_2D, .file = UAM_GFX_FILE_TEMP, .dst = 0,
        .mask = 15, .src = { IN(0) } },
      { .op = UAM_GFX_OP_MUL, .file = UAM_GFX_FILE_TEMP, .dst = 0, .mask = 15,
        .src = { TMP(0), IN(1) } },
      { .op = UAM_GFX_OP_MAD, OUT(0, 15), .sat = 1,
        .src = { IN(1), { .file = UAM_GFX_FILE_LITERAL, .index = 0, .swz = UAM_GFX_XYZW }, TMP(0) } } },
    { 0.125f, 0.125f, 0.125f, 0 },
};
static const struct {
    uam_gfx_ins ins[1];
} plain_code = { { { .op = UAM_GFX_OP_MOV, OUT(0, 15), .src = { IN(1) } } } };

_Static_assert(sizeof(uam_gfx_ins) == GFXTOY_INS_BYTES, "an instruction in memory");

/* Bricks in two shades, texel (x, y) at the bits of x and y in turn. */
static void paint(void)
{
    for (unsigned y = 0; y < 32; y++)
        for (unsigned x = 0; x < 32; x++) {
            unsigned at = 0;
            for (unsigned b = 0; b < 5; b++)
                at |= (x >> b & 1) << 2 * b | (y >> b & 1) << (2 * b + 1);
            const unsigned joint = y % 8 == 0 || (x + (y / 8 & 1) * 8) % 16 == 0;
            const unsigned v = 18 + ((x * 5 + y * 3) & 7);
            texels[at] = (uint16_t)(joint ? 31u << 11 | 63u << 5 | 31u : v << 11 | v << 6 | v / 2);
        }
}

/* ---- the device ---------------------------------------------------------------------------- */

static void run(uint32_t command, int asleep)
{
    GFX(GFXTOY_COMMAND) = command;
    if (asleep) {
        while (!(GFX(GFXTOY_STATUS) & GFXTOY_DONE))
            __asm__ volatile("wfi");            /* wakes for a pending line; no trap is taken */
        const uint32_t source = REG32(PLIC + 0x200004);
        GFX(GFXTOY_STATUS) = GFXTOY_DONE;
        REG32(PLIC + 0x200004) = source;
    } else {
        while (GFX(GFXTOY_STATUS) & GFXTOY_BUSY)
            ;
        GFX(GFXTOY_STATUS) = GFXTOY_DONE;
    }
    if (GFX(GFXTOY_STATUS) & GFXTOY_ERROR) {
        puts_("gfx: error ");
        putdec(GFX(GFXTOY_ERROR_CODE));
        puts_("\r\n");
        finish(2);
    }
}

static void load(uint32_t command, const void *code, unsigned nins, unsigned nlits, int asleep)
{
    GFX(GFXTOY_CODE_ADDR) = (uint32_t)(uintptr_t)code;
    GFX(GFXTOY_CODE_SIZE) = nins | nlits << 16;
    run(command, asleep);
}

static void constants(const float (*rows)[4])
{
    const uint32_t *bits = (const uint32_t *)(const void *)rows;
    for (unsigned i = 0; i < 16; i++)
        GFX(GFXTOY_CONST(i)) = bits[i];
}

static uint32_t hash_frame(const uint16_t *p)
{
    uint32_t h = 0x811C9DC5u;
    for (unsigned i = 0; i < W * H; i++)
        h = (h ^ p[i]) * 0x01000193u;
    return h;
}

/* One frame; a fuzz iteration of the tests begins here. */
void __attribute__((noinline)) work(unsigned n);
void work(unsigned n)
{
    const int asleep = n != 0;
    const uint16_t *to = &frame[n & 1][0][0];
    unsigned samples;
    GFX(GFXTOY_COLOR_ADDR) = (uint32_t)(uintptr_t)to;
    run(GFXTOY_CLEAR, asleep);

    load(GFXTOY_LOAD_FRAGMENT, &plain_code, 1, 0, asleep);
    GFX(GFXTOY_VERTEX_ADDR) = (uint32_t)(uintptr_t)behind;
    constants(straight);
    run(GFXTOY_DRAW, asleep);
    samples = GFX(GFXTOY_SAMPLES);

    load(GFXTOY_LOAD_FRAGMENT, &fragment_code, 3, 1, asleep);
    GFX(GFXTOY_VERTEX_ADDR) = (uint32_t)(uintptr_t)triangle;
    constants(turned[n]);
    run(GFXTOY_DRAW, asleep);
    samples += GFX(GFXTOY_SAMPLES);
    run(GFXTOY_PRESENT, asleep);

    puts_("gfx: frame ");
    putdec(n);
    puts_(": ");
    putdec(samples);
    puts_(" samples, hash ");
    puthex(hash_frame(to));
    puts_("\r\n");
}

/* A cube, turned a little: each of its corners is in three faces of two triangles. The first vertex
 * is not of it: VERTEX_FIRST skips it. */
static const vertex cube[9] = {
    { { 9, 9, 9 }, { 0, 0 }, { 0, 0, 0, 0 } },
    { { -0.6f, -0.6f, -0.6f }, { 0, 0 }, { 32, 32, 32, 255 } },
    { { 0.6f, -0.6f, -0.6f }, { 1, 0 }, { 255, 32, 32, 255 } },
    { { -0.6f, 0.6f, -0.6f }, { 0, 1 }, { 32, 255, 32, 255 } },
    { { 0.6f, 0.6f, -0.6f }, { 1, 1 }, { 255, 255, 32, 255 } },
    { { -0.6f, -0.6f, 0.6f }, { 1, 1 }, { 32, 32, 255, 255 } },
    { { 0.6f, -0.6f, 0.6f }, { 0, 1 }, { 255, 32, 255, 255 } },
    { { -0.6f, 0.6f, 0.6f }, { 1, 0 }, { 32, 255, 255, 255 } },
    { { 0.6f, 0.6f, 0.6f }, { 0, 0 }, { 255, 255, 255, 255 } },
};
#define FACE(a, b, c, d) (a), (b), (c), (c), (b), (d)
static const uint16_t faces[36] = {
    FACE(0, 1, 2, 3), FACE(5, 4, 7, 6), FACE(4, 0, 6, 2),
    FACE(1, 5, 3, 7), FACE(2, 3, 6, 7), FACE(4, 5, 0, 1),
};

static void indexed(void)
{
    const uint16_t *to = &frame[1][0][0];
    GFX(GFXTOY_COLOR_ADDR) = (uint32_t)(uintptr_t)to;
    run(GFXTOY_CLEAR, 1);
    GFX(GFXTOY_VERTEX_ADDR) = (uint32_t)(uintptr_t)cube;
    GFX(GFXTOY_VERTEX_FIRST) = 1;
    GFX(GFXTOY_VERTEX_COUNT) = 36;
    GFX(GFXTOY_INDEX_ADDR) = (uint32_t)(uintptr_t)faces;
    GFX(GFXTOY_INDEX_FORMAT) = GFXTOY_FMT(UAM_GFX_INDEX_U16, 0, 0);
    constants(turned[1]);
    run(GFXTOY_DRAW, 1);
    puts_("gfx: indexed: ");
    putdec(GFX(GFXTOY_SAMPLES));
    puts_(" samples, hash ");
    puthex(hash_frame(to));
    puts_("\r\n");
}

int main(void);
int main(void)
{
    if (GFX(GFXTOY_ID) != GFXTOY_ID_VALUE)
        finish(1);
    paint();
    /* the line's source, for the machine mode of hart 0: a pending one ends wfi */
    REG32(PLIC + 4 * TOY_IRQ) = 1;
    REG32(PLIC + 0x2000) = 1u << TOY_IRQ;
    REG32(PLIC + 0x200000) = 0;
    __asm__ volatile("csrs mie, %0" : : "r"(1u << 11));

    GFX(GFXTOY_COLOR_PITCH) = W * 2;
    GFX(GFXTOY_COLOR_SIZE) = GFXTOY_WH(W, H);
    GFX(GFXTOY_COLOR_FORMAT) = GFXTOY_FMT(UAM_GFX_R5G6B5, UAM_GFX_LINEAR, 0);
    GFX(GFXTOY_DEPTH_ADDR) = (uint32_t)(uintptr_t)depth;
    GFX(GFXTOY_DEPTH_PITCH) = W * 2;
    GFX(GFXTOY_DEPTH_FORMAT) = GFXTOY_FMT(UAM_GFX_D16, UAM_GFX_LINEAR, 0);
    GFX(GFXTOY_CLEAR_COLOR) = 0xFF101820u;
    GFX(GFXTOY_CLEAR_DEPTH) = 0xFFFFu;
    GFX(GFXTOY_CLEAR_WHAT) = 3;
    GFX(GFXTOY_DEPTH_TEST) = 3 | UAM_GFX_LESS << 4;
    GFX(GFXTOY_VERTEX_STRIDE) = sizeof(vertex);
    GFX(GFXTOY_VERTEX_COUNT) = 3;
    GFX(GFXTOY_PRIMITIVE) = UAM_GFX_TRIANGLES;
    GFX(GFXTOY_INPUT(0)) = GFXTOY_IN(UAM_GFX_V_F32, 3, offsetof(vertex, at));
    GFX(GFXTOY_INPUT(1)) = GFXTOY_IN(UAM_GFX_V_F32, 2, offsetof(vertex, uv));
    GFX(GFXTOY_INPUT(2)) = GFXTOY_IN(UAM_GFX_V_UNORM8, 4, offsetof(vertex, rgba));
    GFX(GFXTOY_TEXTURE_ADDR) = (uint32_t)(uintptr_t)texels;
    GFX(GFXTOY_TEXTURE_SIZE) = GFXTOY_WH(32u, 32u);
    GFX(GFXTOY_TEXTURE_FORMAT) = GFXTOY_FMT(UAM_GFX_R5G6B5, UAM_GFX_SWIZZLED, 0);
    GFX(GFXTOY_TEXTURE_SAMPLER) = 3;
    load(GFXTOY_LOAD_VERTEX, vertex_code, 6, 0, 0);
    GFX(GFXTOY_ENABLE) = GFXTOY_DONE;

    for (unsigned n = 0; n < 3; n++)
        work(n);
    indexed();

    /* a program that writes a register there is not */
    GFX(GFXTOY_ENABLE) = 0;
    static uam_gfx_ins bad = { .op = UAM_GFX_OP_MOV, OUT(40, 15), .src = { IN(0) } };
    GFX(GFXTOY_CODE_ADDR) = (uint32_t)(uintptr_t)&bad;
    GFX(GFXTOY_CODE_SIZE) = 1;
    GFX(GFXTOY_COMMAND) = GFXTOY_LOAD_FRAGMENT;
    while (GFX(GFXTOY_STATUS) & GFXTOY_BUSY)
        ;
    if (GFX(GFXTOY_ERROR_CODE) != GFXTOY_E_PROGRAM || !(GFX(GFXTOY_STATUS) & GFXTOY_ERROR))
        finish(3);
    puts_("gfx: done\r\n");
    finish(0);
    return 0;
}
