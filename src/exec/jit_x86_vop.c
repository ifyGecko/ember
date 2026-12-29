/*
 * jit_x86_vop.c - V ops as host vector instructions (docs/uam-isa.md section 7.9) for the
 * x86-64 code generator (jit_x86.c). vop.c is the definition; test_vprofile and test_jitdiff
 * check that what is emitted here computes the same bits at every level below, and
 * tests/unit/vop_enc.py that every encoding is the instruction the tables below name.
 *
 * Levels. SSE2 is always there. What a host has beyond it is one number, each level all of
 * those before it: SSSE3, SSE4.1, SSE4.2, AVX2. UAM_JIT_VNATIVE=N (0: none, 1: SSE2, ... 5:
 * AVX2) and UAM_JIT_BASELINE=1 (SSE2) lower it, for the tests. An operation with no sequence
 * at the host's level is a call of its function in vop.c (jit_x86.c, emit_vop): level_of has
 * them all.
 *
 * Registers: xmm0 to xmm5 are the templates' scratch, xmm6 to xmm15 hold slots (below); of
 * the general ones only rax and rcx (scratch everywhere) are written, and the result's.
 *
 * Slots in registers. A register file slot a V op read or wrote stays in its xmm register for
 * the V ops after it in the block. The register file is never behind: a result is stored
 * where it is computed, so that nothing about where a block may stop, fault or be observed
 * changes, and what is known is only that a register equals its slot. It is forgotten when
 * something else writes the slot (a PUT, done or deferred), and altogether at an op whose
 * code may call C (every xmm register is the callee's); the bridge path of a load or store,
 * which rejoins the code of the inline path, loads the registers again (jit_vop_refill).
 *
 * Notation: lanes are numbered from the most significant end in the IR, so the "even" lane of
 * a pair is its upper half here, and a's lanes of a pack or merge are the upper ones.
 */
#if defined(__x86_64__) || defined(UAM_VOP_ENC_TEST)

#include "jit_impl.h"

#include <stdlib.h>
#include <string.h>

/* ---- instructions --------------------------------------------------------------- */

/* X(name, mnemonic, prefix (0: none), opcode map (1: 0F, 2: 0F 38, 3: 0F 3A), opcode):
 * op xmm_d, xmm_s/m128. */
#define X86V_OPS(X)                                                                         \
    X(PAND, "pand", 0x66, 1, 0xDB)           X(PANDN, "pandn", 0x66, 1, 0xDF)               \
    X(POR, "por", 0x66, 1, 0xEB)             X(PXOR, "pxor", 0x66, 1, 0xEF)                 \
    X(PADDB, "paddb", 0x66, 1, 0xFC)         X(PADDW, "paddw", 0x66, 1, 0xFD)               \
    X(PADDD, "paddd", 0x66, 1, 0xFE)         X(PADDQ, "paddq", 0x66, 1, 0xD4)               \
    X(PSUBB, "psubb", 0x66, 1, 0xF8)         X(PSUBW, "psubw", 0x66, 1, 0xF9)               \
    X(PSUBD, "psubd", 0x66, 1, 0xFA)         X(PSUBQ, "psubq", 0x66, 1, 0xFB)               \
    X(PADDUSB, "paddusb", 0x66, 1, 0xDC)     X(PADDUSW, "paddusw", 0x66, 1, 0xDD)           \
    X(PADDSB, "paddsb", 0x66, 1, 0xEC)       X(PADDSW, "paddsw", 0x66, 1, 0xED)             \
    X(PSUBUSB, "psubusb", 0x66, 1, 0xD8)     X(PSUBUSW, "psubusw", 0x66, 1, 0xD9)           \
    X(PSUBSB, "psubsb", 0x66, 1, 0xE8)       X(PSUBSW, "psubsw", 0x66, 1, 0xE9)             \
    X(PAVGB, "pavgb", 0x66, 1, 0xE0)         X(PAVGW, "pavgw", 0x66, 1, 0xE3)               \
    X(PMINUB, "pminub", 0x66, 1, 0xDA)       X(PMAXUB, "pmaxub", 0x66, 1, 0xDE)             \
    X(PMINSW, "pminsw", 0x66, 1, 0xEA)       X(PMAXSW, "pmaxsw", 0x66, 1, 0xEE)             \
    X(PCMPEQB, "pcmpeqb", 0x66, 1, 0x74)     X(PCMPEQW, "pcmpeqw", 0x66, 1, 0x75)           \
    X(PCMPEQD, "pcmpeqd", 0x66, 1, 0x76)     X(PCMPGTB, "pcmpgtb", 0x66, 1, 0x64)           \
    X(PCMPGTW, "pcmpgtw", 0x66, 1, 0x65)     X(PCMPGTD, "pcmpgtd", 0x66, 1, 0x66)           \
    X(PMULLW, "pmullw", 0x66, 1, 0xD5)       X(PMULHW, "pmulhw", 0x66, 1, 0xE5)             \
    X(PMULHUW, "pmulhuw", 0x66, 1, 0xE4)     X(PMADDWD, "pmaddwd", 0x66, 1, 0xF5)           \
    X(PMULUDQ, "pmuludq", 0x66, 1, 0xF4)                                                    \
    X(PACKSSWB, "packsswb", 0x66, 1, 0x63)   X(PACKSSDW, "packssdw", 0x66, 1, 0x6B)         \
    X(PACKUSWB, "packuswb", 0x66, 1, 0x67)                                                  \
    X(PUNPCKLBW, "punpcklbw", 0x66, 1, 0x60) X(PUNPCKLWD, "punpcklwd", 0x66, 1, 0x61)       \
    X(PUNPCKLDQ, "punpckldq", 0x66, 1, 0x62) X(PUNPCKLQDQ, "punpcklqdq", 0x66, 1, 0x6C)     \
    X(PUNPCKHBW, "punpckhbw", 0x66, 1, 0x68) X(PUNPCKHWD, "punpckhwd", 0x66, 1, 0x69)       \
    X(PUNPCKHDQ, "punpckhdq", 0x66, 1, 0x6A) X(PUNPCKHQDQ, "punpckhqdq", 0x66, 1, 0x6D)     \
    X(MOVAPS, "movaps", 0, 1, 0x28)                                                         \
    X(PSHUFB, "pshufb", 0x66, 2, 0x00)       /* SSSE3 */                                    \
    X(PMINSB, "pminsb", 0x66, 2, 0x38)       X(PMINSD, "pminsd", 0x66, 2, 0x39)  /* 4.1 */  \
    X(PMINUW, "pminuw", 0x66, 2, 0x3A)       X(PMINUD, "pminud", 0x66, 2, 0x3B)             \
    X(PMAXSB, "pmaxsb", 0x66, 2, 0x3C)       X(PMAXSD, "pmaxsd", 0x66, 2, 0x3D)             \
    X(PMAXUW, "pmaxuw", 0x66, 2, 0x3E)       X(PMAXUD, "pmaxud", 0x66, 2, 0x3F)             \
    X(PMULLD, "pmulld", 0x66, 2, 0x40)       X(PMULDQ, "pmuldq", 0x66, 2, 0x28)             \
    X(PCMPEQQ, "pcmpeqq", 0x66, 2, 0x29)     X(PACKUSDW, "packusdw", 0x66, 2, 0x2B)         \
    X(PCMPGTQ, "pcmpgtq", 0x66, 2, 0x37)     /* SSE4.2 */

/* The same with an immediate byte. */
#define X86V_IMM_OPS(X)                                                                     \
    X(PSHUFD, "pshufd", 0x66, 1, 0x70)       X(PSHUFLW, "pshuflw", 0xF2, 1, 0x70)           \
    X(PSHUFHW, "pshufhw", 0xF3, 1, 0x70)     X(SHUFPS, "shufps", 0, 1, 0xC6)                \
    X(PALIGNR, "palignr", 0x66, 3, 0x0F)     /* SSSE3 */

/* X(name, mnemonic, opcode, digit): 66 0F op /digit ib, op xmm, imm8 */
#define X86V_SHIFTS(X)                                                                      \
    X(PSLLW_I, "psllw", 0x71, 6) X(PSRLW_I, "psrlw", 0x71, 2) X(PSRAW_I, "psraw", 0x71, 4)  \
    X(PSLLD_I, "pslld", 0x72, 6) X(PSRLD_I, "psrld", 0x72, 2) X(PSRAD_I, "psrad", 0x72, 4)  \
    X(PSLLQ_I, "psllq", 0x73, 6) X(PSRLQ_I, "psrlq", 0x73, 2)                               \
    X(PSLLDQ_I, "pslldq", 0x73, 7) X(PSRLDQ_I, "psrldq", 0x73, 3)

/* X(name, mnemonic, W, opcode): VEX.128.66.0F38, op xmm_d, xmm_v, xmm_s (AVX2) */
#define X86V_VEX_OPS(X)                                                                     \
    X(VPSLLVD, "vpsllvd", 0, 0x47) X(VPSLLVQ, "vpsllvq", 1, 0x47)                           \
    X(VPSRLVD, "vpsrlvd", 0, 0x45) X(VPSRLVQ, "vpsrlvq", 1, 0x45)                           \
    X(VPSRAVD, "vpsravd", 0, 0x46)

enum {
#define X(name, mn, pfx, map, opc) name = (pfx) << 16 | (map) << 8 | (opc),
    X86V_OPS(X) X86V_IMM_OPS(X)
#undef X
#define X(name, mn, opc, digit) name = (digit) << 8 | (opc),
    X86V_SHIFTS(X)
#undef X
#define X(name, mn, w, opc) name = (w) << 8 | (opc),
    X86V_VEX_OPS(X)
#undef X
};

static void b8(uam_jit *j, unsigned v)
{
    if (j->n < CBUF_MAX)
        j->cb[j->n] = (uint8_t)v;
    else
        j->overflow = true;
    j->n++;
}
static void b32(uam_jit *j, uint32_t v) { for (int i = 0; i < 4; i++) b8(j, v >> (8 * i) & 0xFF); }

static void head(uam_jit *j, uint32_t opc, bool r, bool b)
{
    if (opc >> 16)
        b8(j, opc >> 16);
    if (r || b)
        b8(j, 0x40u | (unsigned)r << 2 | (unsigned)b);
    b8(j, 0x0F);
    if ((opc >> 8 & 0xFF) == 2)
        b8(j, 0x38);
    else if ((opc >> 8 & 0xFF) == 3)
        b8(j, 0x3A);
    b8(j, opc & 0xFF);
}
static void modrr(uam_jit *j, int reg, int rm) { b8(j, 0xC0u | (unsigned)(reg & 7) << 3 | (unsigned)(rm & 7)); }
/* [base + disp], base rbx (3) or r15 (15), neither of which needs a SIB byte */
static void modm(uam_jit *j, int reg, int base, uint32_t disp)
{
    const bool short_ = disp < 128;
    b8(j, (short_ ? 0x40u : 0x80u) | (unsigned)(reg & 7) << 3 | (unsigned)(base & 7));
    if (short_)
        b8(j, disp);
    else
        b32(j, disp);
}

/* op xmm_d, xmm_s */
static void op(uam_jit *j, uint32_t opc, int d, int s) { head(j, opc, d >= 8, s >= 8); modrr(j, d, s); }
static void op_i(uam_jit *j, uint32_t opc, int d, int s, unsigned imm) { op(j, opc, d, s); b8(j, imm); }
/* a shift by an immediate, in place */
static void sh(uam_jit *j, uint32_t shift, int d, unsigned n)
{
    head(j, 0x66u << 16 | 1 << 8 | (shift & 0xFF), false, d >= 8);
    modrr(j, (int)(shift >> 8), d);
    b8(j, n);
}
static void vex(uam_jit *j, uint32_t opc, int d, int v, int s)
{
    b8(j, 0xC4);
    b8(j, (d >= 8 ? 0 : 0x80u) | 0x40u | (s >= 8 ? 0 : 0x20u) | 2);
    b8(j, (opc >> 8 ? 0x80u : 0) | (~(unsigned)v & 15) << 3 | 1);
    b8(j, opc & 0xFF);
    modrr(j, d, s);
}
static void mov(uam_jit *j, int d, int s) { if (d != s) op(j, MOVAPS, d, s); }

/* Between xmm_x and the slot at `off` (r15 + off): whole, or a load in two halves, which a
 * host can forward from two stores of 8 bytes still on their way (jit_vop_put). */
enum { LOAD_WHOLE = 1 << 8 | 0x10, STORE_WHOLE = 1 << 8 | 0x11,          /* movups */
       LOAD_LOW = 0xF3 << 16 | 1 << 8 | 0x7E, LOAD_HIGH = 1 << 8 | 0x16 };   /* movq, movhps */
#define R_CTX 3
#define R_RF  15
static void mem(uam_jit *j, uint32_t opc, int x, int base, uint32_t disp)
{
    head(j, opc, x >= 8, base >= 8);
    modm(j, x, base, disp);
}

/* ---- constants (jc->vconst, 16-aligned) ----------------------------------------- */

/* X(name, lane width, lane) */
#define X86V_CONSTS(X)                                                                      \
    X(K_SIGN8, 8, 0x80)      X(K_SIGN16, 16, 0x8000)      X(K_SIGN32, 32, 0x80000000u)      \
    X(K_SIGN64, 64, UINT64_C(1) << 63)                                                      \
    X(K_MAX32, 32, 0x7FFFFFFFu)                           X(K_MAX64, 64, INT64_MAX)         \
    X(K_LOW16, 16, 0x00FF)   X(K_LOW32, 32, 0xFFFF)       X(K_LOW64, 64, 0xFFFFFFFFu)       \
    X(K_HIGH32, 32, 0xFFFF0000u)                                                            \
    X(K_ONE8, 8, 1)          X(K_CNT8, 8, 7)              X(K_CNT16, 16, 15)                \
    X(K_CNT32, 32, 31)       X(K_CNT64, 64, 63)           X(K_W32, 32, 32)                  \
    X(K_W64, 64, 64)         X(K_IDX, 8, 31)              X(K_NIB, 8, 15)                   \
    X(K_10, 8, 0x10)         X(K_70, 8, 0x70)             X(K_BYTES16, 16, 0x0800)          \
    X(K_HALF16, 16, 0x80)    X(K_HALF32, 32, 0x8000)      X(K_HALF64, 64, 0x80000000u)      \
    /* bytes 0 to 7: 1 << byte number */                                                    \
    X(K_POW2, 128, UINT64_C(0x8040201008040201))
enum vconst {
#define X(name, w, v) name,
    X86V_CONSTS(X)
#undef X
    K__COUNT
};
_Static_assert(K__COUNT <= UAM_JIT_VCONSTS, "uam_jit_ctx.vconst has a place for each");

static void op_k(uam_jit *j, uint32_t opc, int d, enum vconst k)
{
    mem(j, opc, d, R_CTX, (uint32_t)(OFF(vconst) + 16 * (int)k));
}

/* ---- what is where ---------------------------------------------------------------- */

#define T0 0
#define T1 1
#define T2 2
#define T3 3
#define T4 4
#define T5 5
#define POOL 6          /* xmm6 up to xmm15 hold slots */
#define NO_SLOT 0xFFFFu
#define HALVES(j, slot) ((j)->v.halves[(slot) / 16 / 64] >> ((slot) / 16 % 64) & 1)

static void set_halves(uam_jit *j, uint32_t slot, bool yes)
{
    const uint64_t bit = UINT64_C(1) << (slot / 16 % 64);
    uint64_t *w = &j->v.halves[slot / 16 / 64];
    *w = yes ? *w | bit : *w & ~bit;
}

static void vload(uam_jit *j, int x, uint32_t slot)
{
    if (HALVES(j, slot)) {
        mem(j, LOAD_LOW, x, R_RF, slot);
        mem(j, LOAD_HIGH, x, R_RF, slot + 8);
    } else {
        mem(j, LOAD_WHOLE, x, R_RF, slot);
    }
}

/* A register for a slot: a free one, else the one used longest ago by an earlier op. */
static int take(uam_jit *j)
{
    int best = -1;
    for (int x = POOL; x < 16; x++) {
        if (j->v.slot[x] == NO_SLOT && j->v.used[x] != j->v.now)
            return x;
        if (j->v.used[x] != j->v.now && (best < 0 || j->v.used[x] < j->v.used[best]))
            best = x;
    }
    return best;   /* an op holds four at most */
}

/* The register that holds slot `slot`, loaded if none does; not to be written. */
static int src(uam_jit *j, uint32_t slot)
{
    int x;
    for (x = POOL; x < 16; x++)
        if (j->v.slot[x] == slot)
            break;
    if (x == 16) {
        x = take(j);
        vload(j, x, slot);
        j->v.slot[x] = (uint16_t)slot;
        j->v.held = true;
    }
    j->v.used[x] = j->v.now;
    return x;
}

void jit_vop_begin(uam_jit *j)
{
    memset(j->v.slot, 0xFF, sizeof(j->v.slot));
    memset(j->v.used, 0, sizeof(j->v.used));
    memset(j->v.halves, 0, sizeof(j->v.halves));
    j->v.now = 0;
    j->v.held = false;
}
void jit_vop_forget(uam_jit *j)
{
    memset(j->v.slot, 0xFF, sizeof(j->v.slot));
    j->v.held = false;
}
void jit_vop_put(uam_jit *j, uint32_t off, unsigned width)
{
    const uint32_t end = off + (width + 7) / 8;
    for (uint32_t s = off & ~15u; s < end && s < 4096; s += 16) {
        for (int x = POOL; x < 16; x++)
            if (j->v.slot[x] == s)
                j->v.slot[x] = NO_SLOT;
        set_halves(j, s, true);
    }
}
void jit_vop_called(uam_jit *j, const uam_insn *in)
{
    jit_vop_forget(j);
    set_halves(j, uam_vop_slot(in, 0), true);   /* how the compiler stores is not known */
}
void jit_vop_refill(uam_jit *j)
{
    for (int x = POOL; j->v.held && x < 16; x++)
        if (j->v.slot[x] != NO_SLOT)
            mem(j, LOAD_WHOLE, x, R_RF, j->v.slot[x]);
}

/* ---- pieces ------------------------------------------------------------------------ */

/* The opcode for lanes of w bits */
static unsigned lg(unsigned w) { return w == 8 ? 0 : w == 16 ? 1 : w == 32 ? 2 : 3; }
static uint32_t padd(unsigned w) { return (const uint32_t[]){ PADDB, PADDW, PADDD, PADDQ }[lg(w)]; }
static uint32_t psub(unsigned w) { return (const uint32_t[]){ PSUBB, PSUBW, PSUBD, PSUBQ }[lg(w)]; }
/* w 16 to 64 */
static uint32_t psll(unsigned w) { return (const uint32_t[]){ 0, PSLLW_I, PSLLD_I, PSLLQ_I }[lg(w)]; }
static uint32_t psrl(unsigned w) { return (const uint32_t[]){ 0, PSRLW_I, PSRLD_I, PSRLQ_I }[lg(w)]; }

static void zero(uam_jit *j, int x) { op(j, PXOR, x, x); }
static void ones(uam_jit *j, int x) { op(j, PCMPEQD, x, x); }

/* x = its lanes' top bits in every bit of the lane; t (w 8 only) is written. */
static void spread_sign(uam_jit *j, int x, unsigned w, int t)
{
    switch (w) {
    case 8:  zero(j, t); op(j, PCMPGTB, t, x); mov(j, x, t); break;
    case 16: sh(j, PSRAW_I, x, 15); break;
    case 32: sh(j, PSRAD_I, x, 31); break;
    default: sh(j, PSRAD_I, x, 31); op_i(j, PSHUFD, x, x, 0xF5); break;
    }
}

/* The top bit of each lane of r: the borrow of x - y (unsigned; sgn: x < y as signed
 * numbers), `diff` holding x - y: (~x & y) | (~(x ^ y) & diff), x and y in the first term
 * changing places for signed ones. t is written. */
static void borrow(uam_jit *j, int r, int t, int x, int y, int diff, bool sgn)
{
    mov(j, t, x);
    op(j, PXOR, t, y);
    op(j, PANDN, t, diff);
    mov(j, r, sgn ? y : x);
    op(j, PANDN, r, sgn ? x : y);
    op(j, POR, r, t);
}
/* ... the carry out of x + y, `sum` holding it: (x & y) | ((x | y) & ~sum) */
static void carry(uam_jit *j, int r, int t, int x, int y, int sum)
{
    mov(j, r, x);
    op(j, POR, r, y);
    mov(j, t, sum);
    op(j, PANDN, t, r);
    mov(j, r, x);
    op(j, PAND, r, y);
    op(j, POR, r, t);
}

/* r = all ones in the lanes where x > y; t and T5 are written. */
static void greater(uam_jit *j, int r, int t, int x, int y, unsigned w, bool sgn)
{
    if (w == 64 && j->v.level < UAM_JIT_V_SSE42) {   /* y < x: the borrow of y - x */
        mov(j, T5, y);
        op(j, PSUBQ, T5, x);
        borrow(j, r, t, y, x, T5, sgn);
        spread_sign(j, r, 64, t);
        return;
    }
    static const uint32_t gt[] = { PCMPGTB, PCMPGTW, PCMPGTD, PCMPGTQ };
    static const uint8_t sign[] = { K_SIGN8, K_SIGN16, K_SIGN32, K_SIGN64 };
    mov(j, r, x);
    if (sgn) {
        op(j, gt[lg(w)], r, y);
    } else {   /* 2^(w-1) less, they compare as signed numbers */
        op_k(j, PXOR, r, sign[lg(w)]);
        mov(j, t, y);
        op_k(j, PXOR, t, sign[lg(w)]);
        op(j, gt[lg(w)], r, t);
    }
}

/* d = x + y or x - y (w 32 or 64) limited, and T1 = all ones in the lanes that were. x and y
 * are neither d nor T1, T2; flip (-1: none) holds top bits that invert the overflow. */
static void saturate(uam_jit *j, int d, int x, int y, unsigned w, bool sub, bool sgn, int flip)
{
    mov(j, d, x);
    op(j, sub ? psub(w) : padd(w), d, y);
    if (!sgn) {
        if (sub)
            borrow(j, T1, T2, x, y, d, false);
        else
            carry(j, T1, T2, x, y, d);
        spread_sign(j, T1, w, T2);
        if (sub) {
            mov(j, T2, T1);
            op(j, PANDN, T2, d);
            mov(j, d, T2);
        } else {
            op(j, POR, d, T1);
        }
        return;
    }
    /* overflow: the sum's sign is neither operand's; a difference's is not x's, whose sign
     * is not y's */
    mov(j, T1, x);
    op(j, PXOR, T1, sub ? y : d);
    mov(j, T2, sub ? x : y);
    op(j, PXOR, T2, d);
    op(j, PAND, T1, T2);
    if (flip >= 0)
        op(j, PXOR, T1, flip);
    spread_sign(j, T1, w, T2);
    /* the limit on y's side (a sum's operands have one sign, a product sum's may not show
     * it: see msum) or x's (a difference) */
    mov(j, T2, sub ? x : y);
    spread_sign(j, T2, w, T2);
    op_k(j, PXOR, T2, w == 32 ? K_MAX32 : K_MAX64);
    /* d = T1 ? T2 : d */
    op(j, PXOR, T2, d);
    op(j, PAND, T2, T1);
    op(j, PXOR, d, T2);
}

/* x's bytes in the low (or high) halves of the 16-bit lanes, extended to them */
static void widen8(uam_jit *j, int x, bool high, bool sgn)
{
    if (!sgn) {
        if (high)
            sh(j, PSRLW_I, x, 8);
        else
            op_k(j, PAND, x, K_LOW16);
    } else {
        if (!high)
            sh(j, PSLLW_I, x, 8);
        sh(j, PSRAW_I, x, 8);
    }
}

/* r = x + y where r is neither: a copy first */
static void op3(uam_jit *j, uint32_t opc, int r, int x, int y) { mov(j, r, x); op(j, opc, r, y); }

/* ---- the general registers, for a summary -------------------------------------------- */

static void movmsk(uam_jit *j, int x)   /* pmovmskb eax, xmm_x */
{
    b8(j, 0x66);
    if (x >= 8)
        b8(j, 0x41);
    b8(j, 0x0F); b8(j, 0xD7); modrr(j, 0, x);
}
/* rd = 1 if a bit of x is 1 (or, with `all`, if not every bit is), all of a byte's alike */
static void any(uam_jit *j, int rd, int x, bool all)
{
    movmsk(j, x);
    if (all) {
        b8(j, 0x3D); b32(j, 0xFFFF);                 /* cmp eax, 0xffff */
    } else {
        b8(j, 0x85); b8(j, 0xC0);                    /* test eax, eax */
    }
    b8(j, 0x0F); b8(j, 0x95); b8(j, 0xC0);           /* setne al */
    if (rd >= 8)
        b8(j, 0x44);
    b8(j, 0x0F); b8(j, 0xB6); modrr(j, rd, 0);       /* movzx rd, al */
}
/* rd = UAM_V_ALL if every bit of x is 1, UAM_V_NONE if none is, else 0 */
static void all_none(uam_jit *j, int rd, int x)
{
    _Static_assert(UAM_V_ALL == 1 && UAM_V_NONE == 2, "the summary's bits");
    movmsk(j, x);
    b8(j, 0x31); b8(j, 0xC9);                        /* xor ecx, ecx */
    b8(j, 0x85); b8(j, 0xC0);                        /* test eax, eax */
    b8(j, 0x0F); b8(j, 0x94); b8(j, 0xC1);           /* sete cl */
    b8(j, 0x3D); b32(j, 0xFFFF);                     /* cmp eax, 0xffff */
    b8(j, 0x0F); b8(j, 0x94); b8(j, 0xC0);           /* sete al */
    b8(j, 0x0F); b8(j, 0xB6); b8(j, 0xC0);           /* movzx eax, al */
    if (rd >= 8)
        b8(j, 0x44);
    b8(j, 0x8D); b8(j, 0x04u | (unsigned)(rd & 7) << 3); b8(j, 0x48);   /* lea rd, [rax + rcx*2] */
}
/* xmm_x = v in every 32 bits, through eax */
static void splat32(uam_jit *j, int x, uint32_t v)
{
    b8(j, 0xB8); b32(j, v);                          /* mov eax, v */
    b8(j, 0x66); b8(j, 0x0F); b8(j, 0x6E); modrr(j, x, 0);   /* movd xmm_x, eax (x < 8) */
    op_i(j, PSHUFD, x, x, 0);
}

/* ---- the operations --------------------------------------------------------------------- */

/* The least level at which operation `in` has a sequence; UAM_JIT_V_NEVER: none has one. */
static unsigned level_of(const uam_insn *in)
{
    const unsigned w = in->width, imm = uam_vop_imm(in);
    switch (uam_vop_kind(in)) {
    case UAM_V_SHL: case UAM_V_SHR: case UAM_V_SAR: case UAM_V_ROTL:   /* pshufb; vps?lv? */
        return w <= 16 ? UAM_JIT_V_SSSE3 : UAM_JIT_V_AVX2;
    case UAM_V_PERM:
        return UAM_JIT_V_SSSE3;
    case UAM_V_MSUM:   /* the 16-bit lanes signed alike; not unsigned sums of signed terms, limited */
        if (w == 16)
            return !(imm & UAM_V_A_SIGNED) != !(imm & UAM_V_B_SIGNED) ? UAM_JIT_V_NEVER : UAM_JIT_V_SSE2;
        return imm == (UAM_V_B_SIGNED | UAM_V_SATURATE) ? UAM_JIT_V_NEVER : UAM_JIT_V_SSE2;
    default:
        return UAM_JIT_V_SSE2;
    }
}

/* t = 2^n in each lane of 8 or 16 bits, n the count y modulo the width, or with `rest` the
 * width less one less that; u is written. (SSSE3) */
static void pow2(uam_jit *j, int t, int u, int y, unsigned w, bool rest)
{
    mov(j, u, y);
    op_k(j, rest ? PANDN : PAND, u, w == 8 ? K_CNT8 : K_CNT16);
    if (w == 16) {   /* the index n of the low byte, n - 8 of the high one: 8 to 15 give 0 */
        mov(j, t, u);
        sh(j, PSLLW_I, t, 8);
        op(j, POR, u, t);
        op_k(j, PXOR, u, K_BYTES16);
    }
    op_k(j, MOVAPS, t, K_POW2);
    op(j, PSHUFB, t, u);
}

/* d = x >> y (zeros in), lanes of 8 or 16 bits: x * 2^(w-1-n) has x >> n from bit w-1 on.
 * T1 to T3 are written; x may be T4. */
static void shr_small(uam_jit *j, int d, int x, int y, unsigned w)
{
    pow2(j, T3, T1, y, w, true);
    if (w == 16) {
        op3(j, PMULHUW, d, x, T3);
        op3(j, PMULLW, T1, x, T3);
        sh(j, PSLLW_I, d, 1);
        sh(j, PSRLW_I, T1, 15);
    } else {
        mov(j, d, x);
        op_k(j, PAND, d, K_LOW16);
        mov(j, T2, T3);
        op_k(j, PAND, T2, K_LOW16);
        op(j, PMULLW, d, T2);
        sh(j, PSRLW_I, d, 7);
        mov(j, T1, x);
        sh(j, PSRLW_I, T1, 8);
        sh(j, PSRLW_I, T3, 8);
        op(j, PMULLW, T1, T3);
        sh(j, PSRLW_I, T1, 7);
        sh(j, PSLLW_I, T1, 8);
    }
    op(j, POR, d, T1);
}

static void shift(uam_jit *j, uam_vop_op k, unsigned w, bool modulo, int d, int a, int b)
{
    int x = a, y = b;
    if (k == UAM_V_SAR && w != 32) {   /* (x ^ s) >> n ^ s, s the sign in every bit */
        mov(j, T4, a);
        spread_sign(j, T4, w, T1);
        mov(j, T0, T4);
        op(j, PXOR, T0, a);
        x = T0;
    }
    if (w >= 32) {   /* a count of w or more gives 0, or the sign, by itself */
        if (modulo || k == UAM_V_ROTL) {
            mov(j, T1, b);
            op_k(j, PAND, T1, w == 32 ? K_CNT32 : K_CNT64);
            y = T1;
        }
        const uint32_t left = w == 32 ? VPSLLVD : VPSLLVQ, right = w == 32 ? VPSRLVD : VPSRLVQ;
        switch (k) {
        case UAM_V_SHL: vex(j, left, d, x, y); break;
        case UAM_V_ROTL:
            vex(j, left, d, x, y);
            op_k(j, MOVAPS, T2, w == 32 ? K_W32 : K_W64);
            op(j, psub(w), T2, y);
            vex(j, right, T2, x, T2);
            op(j, POR, d, T2);
            break;
        default: vex(j, k == UAM_V_SAR && w == 32 ? VPSRAVD : right, d, x, y); break;
        }
    } else {
        if (k == UAM_V_SHR || k == UAM_V_SAR) {
            shr_small(j, d, x, y, w);
        } else {
            pow2(j, T3, T1, y, w, false);
            if (w == 16) {
                op3(j, PMULLW, d, x, T3);
                if (k == UAM_V_ROTL) {
                    op3(j, PMULHUW, T1, x, T3);
                    op(j, POR, d, T1);
                }
            } else if (k == UAM_V_SHL) {
                op3(j, PMULLW, d, x, T3);
                op_k(j, PAND, d, K_LOW16);
                mov(j, T1, x);
                sh(j, PSRLW_I, T1, 8);
                sh(j, PSRLW_I, T3, 8);
                op(j, PMULLW, T1, T3);
                sh(j, PSLLW_I, T1, 8);
                op(j, POR, d, T1);
            } else {   /* the products' low and high bytes together */
                mov(j, d, x);
                op_k(j, PAND, d, K_LOW16);
                mov(j, T2, T3);
                op_k(j, PAND, T2, K_LOW16);
                op(j, PMULLW, d, T2);
                mov(j, T2, d);
                sh(j, PSRLW_I, T2, 8);
                op(j, POR, d, T2);
                op_k(j, PAND, d, K_LOW16);
                mov(j, T1, x);
                sh(j, PSRLW_I, T1, 8);
                sh(j, PSRLW_I, T3, 8);
                op(j, PMULLW, T1, T3);
                mov(j, T2, T1);
                sh(j, PSLLW_I, T2, 8);
                op(j, POR, T1, T2);
                op_k(j, MOVAPS, T2, K_LOW16);
                op(j, PANDN, T2, T1);
                op(j, POR, d, T2);
            }
        }
        if (!modulo && k != UAM_V_ROTL) {   /* 0 where the count has a bit above the modulo's */
            op_k(j, MOVAPS, T1, w == 8 ? K_CNT8 : K_CNT16);
            op(j, PANDN, T1, b);
            zero(j, T2);
            op(j, w == 8 ? PCMPEQB : PCMPEQW, T1, T2);
            op(j, PAND, d, T1);
        }
    }
    if (k == UAM_V_SAR && w != 32)
        op(j, PXOR, d, T4);
}

static void shift_imm(uam_jit *j, uam_vop_op k, unsigned w, unsigned n, int d, int a)
{
    mov(j, d, a);
    if (!n)
        return;
    if (k == UAM_V_SARI && (w == 16 || w == 32)) {
        sh(j, w == 16 ? PSRAW_I : PSRAD_I, d, n);
        return;
    }
    if (k == UAM_V_SARI) {
        mov(j, T4, a);
        spread_sign(j, T4, w, T1);
        op(j, PXOR, d, T4);
    }
    const unsigned hw = w == 8 ? 16 : w;   /* no shift of bytes: words, and a mask */
    if (k == UAM_V_ROTLI) {
        mov(j, T1, a);
        sh(j, psrl(hw), T1, w - n);
    }
    sh(j, k == UAM_V_SHLI || k == UAM_V_ROTLI ? psll(hw) : psrl(hw), d, n);
    if (w == 8) {
        const uint32_t left = (0xFFu << n & 0xFF) * 0x01010101u, right = (0xFFu >> n) * 0x01010101u;
        splat32(j, T2, k == UAM_V_SHLI || k == UAM_V_ROTLI ? left : right);
        op(j, PAND, d, T2);
        if (k == UAM_V_ROTLI) {
            op(j, PANDN, T2, T1);
            mov(j, T1, T2);
        }
    }
    if (k == UAM_V_ROTLI)
        op(j, POR, d, T1);
    if (k == UAM_V_SARI)
        op(j, PXOR, d, T4);
}

static void multiply(uam_jit *j, unsigned w, int d, int a, int b)
{
    switch (w) {
    case 8:
        op3(j, PMULLW, d, a, b);
        op_k(j, PAND, d, K_LOW16);
        mov(j, T1, a);
        sh(j, PSRLW_I, T1, 8);
        mov(j, T2, b);
        sh(j, PSRLW_I, T2, 8);
        op(j, PMULLW, T1, T2);
        sh(j, PSLLW_I, T1, 8);
        op(j, POR, d, T1);
        break;
    case 16:
        op3(j, PMULLW, d, a, b);
        break;
    case 32:
        if (j->v.level >= UAM_JIT_V_SSE41) {
            op3(j, PMULLD, d, a, b);
            break;
        }
        op3(j, PMULUDQ, d, a, b);
        mov(j, T1, a);
        sh(j, PSRLQ_I, T1, 32);
        mov(j, T2, b);
        sh(j, PSRLQ_I, T2, 32);
        op(j, PMULUDQ, T1, T2);
        op_i(j, PSHUFD, d, d, 0x08);
        op_i(j, PSHUFD, T1, T1, 0x08);
        op(j, PUNPCKLDQ, d, T1);
        break;
    default:   /* the low halves' product, and the crossed ones' 32 bits up */
        mov(j, T1, a);
        sh(j, PSRLQ_I, T1, 32);
        op(j, PMULUDQ, T1, b);
        mov(j, T2, b);
        sh(j, PSRLQ_I, T2, 32);
        op(j, PMULUDQ, T2, a);
        op(j, PADDQ, T1, T2);
        sh(j, PSLLQ_I, T1, 32);
        op3(j, PMULUDQ, d, a, b);
        op(j, PADDQ, d, T1);
        break;
    }
}

/* The whole products of the upper (even lanes) or lower lane of each pair */
static void multiply_wide(uam_jit *j, unsigned w, bool upper, bool sgn, int d, int a, int b)
{
    mov(j, d, a);
    mov(j, T1, b);
    if (w == 8) {
        widen8(j, d, upper, sgn);
        widen8(j, T1, upper, sgn);
        op(j, PMULLW, d, T1);
    } else if (w == 16 && sgn) {   /* a sum of two products, the other lane's 0 */
        if (upper) {
            sh(j, PSRLD_I, d, 16);
            sh(j, PSRLD_I, T1, 16);
        } else {
            op_k(j, PAND, d, K_LOW32);
        }
        op(j, PMADDWD, d, T1);
    } else if (w == 16) {
        op(j, PMULLW, d, b);
        op(j, PMULHUW, T1, a);
        if (upper) {
            sh(j, PSRLD_I, d, 16);
            op_k(j, PAND, T1, K_HIGH32);
        } else {
            op_k(j, PAND, d, K_LOW32);
            sh(j, PSLLD_I, T1, 16);
        }
        op(j, POR, d, T1);
    } else {
        if (upper) {
            sh(j, PSRLQ_I, d, 32);
            sh(j, PSRLQ_I, T1, 32);
        }
        if (!sgn) {
            op(j, PMULUDQ, d, T1);
        } else if (j->v.level >= UAM_JIT_V_SSE41) {
            op(j, PMULDQ, d, T1);
        } else {   /* less, 32 bits up, each factor where the other is negative */
            mov(j, T2, d);
            sh(j, PSRAD_I, T2, 31);
            op(j, PAND, T2, T1);
            mov(j, T3, T1);
            sh(j, PSRAD_I, T3, 31);
            op(j, PAND, T3, d);
            op(j, PADDD, T2, T3);
            sh(j, PSLLQ_I, T2, 32);
            op(j, PMULUDQ, d, T1);
            op(j, PSUBQ, d, T2);
        }
    }
}

/* The result in d and, with UAM_V_SATURATE, ones in T1 where a sum was limited */
static void multiply_sum(uam_jit *j, unsigned w, unsigned imm, int d, int a, int b, int c)
{
    const bool sa = imm & UAM_V_A_SIGNED, sb = imm & UAM_V_B_SIGNED, sat = imm & UAM_V_SATURATE;
    if (w == 8) {   /* two products and two, exact in 32 bits with room to spare */
        mov(j, T3, a);
        widen8(j, T3, false, sa);
        mov(j, T1, b);
        widen8(j, T1, false, sb);
        op(j, PMADDWD, T3, T1);
        mov(j, T2, a);
        widen8(j, T2, true, sa);
        mov(j, T1, b);
        widen8(j, T1, true, sb);
        op(j, PMADDWD, T2, T1);
        op(j, PADDD, T3, T2);
        if (sat)
            saturate(j, d, T3, c, 32, false, sa, -1);
        else
            op3(j, PADDD, d, T3, c);
    } else if (sa) {
        op3(j, PMADDWD, T3, a, b);
        if (!sat) {
            op3(j, PADDD, d, T3, c);
            return;
        }
        /* Four factors of -2^15 give 2^31, which reads as -2^31: no other sum does. Then
         * p + c overflows where it seems not to, and the other way round; c's sign says
         * which limit it is in every case. */
        op_k(j, MOVAPS, T4, K_SIGN32);
        op(j, PCMPEQD, T4, T3);
        saturate(j, d, T3, c, 32, false, true, T4);
    } else {
        op3(j, PMULLW, T3, a, b);
        op3(j, PMULHUW, T4, a, b);
        if (!sat) {   /* the high halves of both products, then the low ones */
            mov(j, T1, T4);
            sh(j, PSLLD_I, T1, 16);
            op(j, PADDD, T4, T1);
            op_k(j, PAND, T4, K_HIGH32);
            op3(j, PADDD, d, T4, c);
            mov(j, T1, T3);
            sh(j, PSRLD_I, T1, 16);
            op_k(j, PAND, T3, K_LOW32);
            op(j, PADDD, d, T1);
            op(j, PADDD, d, T3);
            return;
        }
        /* the products of the upper lanes in T5, of the lower in T3 */
        mov(j, T5, T3);
        sh(j, PSRLD_I, T5, 16);
        mov(j, T1, T4);
        op_k(j, PAND, T1, K_HIGH32);
        op(j, POR, T5, T1);
        op_k(j, PAND, T3, K_LOW32);
        sh(j, PSLLD_I, T4, 16);
        op(j, POR, T3, T4);
        saturate(j, T4, T3, T5, 32, false, false, -1);
        mov(j, T5, T1);
        saturate(j, d, T4, c, 32, false, false, -1);
        op(j, POR, T1, T5);
    }
}

/* Packs. With a summary, T3 is left with ones in every bit where nothing was limited. */
static void pack(uam_jit *j, uam_vop_op k, unsigned w, bool summary, int d, int a, int b)
{
    const bool sse41 = j->v.level >= UAM_JIT_V_SSE41;
    if (w == 64) {   /* the low halves in d, the high ones in T1 */
        mov(j, d, b);
        op_i(j, SHUFPS, d, a, 0x88);
        if (k == UAM_V_PACK)
            return;
        mov(j, T1, b);
        op_i(j, SHUFPS, T1, a, 0xDD);
        if (k == UAM_V_PACKSS) {   /* it fits if the high half is the low one's sign */
            mov(j, T3, d);
            sh(j, PSRAD_I, T3, 31);
            op(j, PCMPEQD, T3, T1);
            sh(j, PSRAD_I, T1, 31);
            op_k(j, PXOR, T1, K_MAX32);
            op(j, PAND, d, T3);
            mov(j, T2, T3);
            op(j, PANDN, T2, T1);
            op(j, POR, d, T2);
            return;
        }
        zero(j, T3);
        op(j, PCMPEQD, T3, T1);
        ones(j, T2);
        op(j, PXOR, T2, T3);
        op(j, POR, d, T2);
        if (k == UAM_V_PACKSU) {   /* 0 for a negative lane */
            sh(j, PSRAD_I, T1, 31);
            op(j, PANDN, T1, d);
            mov(j, d, T1);
        }
        return;
    }
    const uint32_t lanes = psrl(w);
    if (summary && k != UAM_V_PACK) {   /* the bits above w / 2, of a signed pack x + 2^(w/2-1)'s */
        mov(j, T3, a);
        if (k == UAM_V_PACKSS) {
            const enum vconst half = w == 16 ? K_HALF16 : K_HALF32;
            op_k(j, padd(w), T3, half);
            mov(j, T1, b);
            op_k(j, padd(w), T1, half);
            op(j, POR, T3, T1);
        } else {
            op(j, POR, T3, b);
        }
        sh(j, lanes, T3, w / 2);
        zero(j, T1);
        op(j, PCMPEQD, T3, T1);
    }
    mov(j, d, b);
    if (k == UAM_V_PACKSS) {
        op(j, w == 16 ? PACKSSWB : PACKSSDW, d, a);
        return;
    }
    if (k == UAM_V_PACKSU && w == 16) {
        op(j, PACKUSWB, d, a);
        return;
    }
    if (k == UAM_V_PACKSU && sse41) {
        op(j, PACKUSDW, d, a);
        return;
    }
    mov(j, T1, a);
    if (k == UAM_V_PACK) {
        if (w == 16) {
            op_k(j, PAND, d, K_LOW16);
            op_k(j, PAND, T1, K_LOW16);
            op(j, PACKUSWB, d, T1);
        } else {   /* sign-extended, the low halves fit */
            sh(j, PSLLD_I, d, 16);
            sh(j, PSRAD_I, d, 16);
            sh(j, PSLLD_I, T1, 16);
            sh(j, PSRAD_I, T1, 16);
            op(j, PACKSSDW, d, T1);
        }
        return;
    }
    for (unsigned h = 0; h < 2; h++) {
        const int x = h ? T1 : d;
        if (k == UAM_V_PACKUU && w == 16) {        /* min(x, 255) */
            mov(j, T2, x);
            op_k(j, PSUBUSW, T2, K_LOW16);
            op(j, PSUBW, x, T2);
        } else if (k == UAM_V_PACKUU) {            /* the low half, or ones if the high is not 0 */
            mov(j, T2, x);
            sh(j, PSRLD_I, T2, 16);
            zero(j, T0);
            op(j, PCMPEQD, T2, T0);
            ones(j, T0);
            op(j, PXOR, T2, T0);
            op(j, POR, x, T2);
            sh(j, PSLLD_I, x, 16);
            sh(j, PSRAD_I, x, 16);
        } else {                                   /* max(x, 0) - 2^15 */
            mov(j, T2, x);
            sh(j, PSRAD_I, T2, 31);
            op(j, PANDN, T2, x);
            op_k(j, PSUBD, T2, K_HALF32);
            mov(j, x, T2);
        }
    }
    op(j, w == 16 ? PACKUSWB : PACKSSDW, d, T1);
    if (k == UAM_V_PACKSU)
        op_k(j, PXOR, d, K_SIGN16);
}

static void splat(uam_jit *j, unsigned w, unsigned lane, int d, int a)
{
    unsigned k = 128 / w - 1 - lane;   /* from the least significant end */
    if (w == 64) {
        op_i(j, PSHUFD, d, a, k ? 0xEE : 0x44);
        return;
    }
    if (w == 32) {
        op_i(j, PSHUFD, d, a, k * 0x55);
        return;
    }
    if (w == 8) {   /* each byte twice */
        mov(j, d, a);
        op(j, k < 8 ? PUNPCKLBW : PUNPCKHBW, d, d);
        a = d;
        k %= 8;
    }
    op_i(j, k < 4 ? PSHUFLW : PSHUFHW, d, a, k % 4 * 0x55);
    op_i(j, PSHUFD, d, d, k < 4 ? 0x00 : 0xFF);
}

static void permute(uam_jit *j, int d, int a, int b, int c)
{
    /* The byte number from the least significant end of a:b is 31 less z's five bits, their
     * complement. pshufb gives 0 for an index with its top bit set, else takes the low four. */
    mov(j, d, c);
    if (a == b) {
        op_k(j, PANDN, d, K_NIB);
        mov(j, T1, a);
        op(j, PSHUFB, T1, d);
        mov(j, d, T1);
        return;
    }
    op_k(j, PANDN, d, K_IDX);
    mov(j, T1, d);
    op_k(j, PADDB, T1, K_70);      /* b's: 0 to 15 as they are, 16 to 31 to 0x80 and more */
    mov(j, T2, b);
    op(j, PSHUFB, T2, T1);
    op_k(j, PSUBB, d, K_10);       /* a's: 16 to 31 less 16, 0 to 15 below 0 */
    mov(j, T1, a);
    op(j, PSHUFB, T1, d);
    op(j, POR, T1, T2);
    mov(j, d, T1);
}

/* The lesser or greater of x and y by an instruction, 0 if the level has none */
static uint32_t min_max(const uam_jit *j, uam_vop_op k, unsigned w)
{
    static const uint32_t t[4][3] = {   /* minu, mins, maxu, maxs */
        { PMINUB, PMINUW, PMINUD }, { PMINSB, PMINSW, PMINSD },
        { PMAXUB, PMAXUW, PMAXUD }, { PMAXSB, PMAXSW, PMAXSD },
    };
    if (w == 64)
        return 0;
    const uint32_t o = t[k - UAM_V_MINU][lg(w)];
    return (o >> 8 & 0xFF) == 1 || j->v.level >= UAM_JIT_V_SSE41 ? o : 0;
}

/* The result of `in` in d, which is none of a, b, c; its summary, if it has one, in rd. */
static void compute(uam_jit *j, const uam_insn *in, int rd, int d, int a, int b, int c)
{
    static const uint32_t adds[4][2] = { { PADDUSB, PADDUSW }, { PADDSB, PADDSW },
                                         { PSUBUSB, PSUBUSW }, { PSUBSB, PSUBSW } };
    static const uint32_t mh[] = { PUNPCKHBW, PUNPCKHWD, PUNPCKHDQ, PUNPCKHQDQ };
    static const uint32_t ml[] = { PUNPCKLBW, PUNPCKLWD, PUNPCKLDQ, PUNPCKLQDQ };
    _Static_assert(UAM_V_ADDSS == UAM_V_ADDUS + 1 && UAM_V_SUBUS == UAM_V_ADDUS + 2
                   && UAM_V_SUBSS == UAM_V_ADDUS + 3 && UAM_V_MINS == UAM_V_MINU + 1
                   && UAM_V_MAXU == UAM_V_MINU + 2 && UAM_V_MAXS == UAM_V_MINU + 3, "the tables' order");
    const uam_vop_op k = uam_vop_kind(in);
    const unsigned w = in->width, imm = uam_vop_imm(in);
    const bool summary = !uam_ref_is_none(in->dst);
    switch (k) {
    case UAM_V_AND: case UAM_V_OR:   /* of one slot with itself: a move */
        mov(j, d, a);
        if (a != b)
            op(j, k == UAM_V_AND ? PAND : POR, d, b);
        break;
    case UAM_V_ANDC: op3(j, PANDN, d, b, a); break;
    case UAM_V_XOR:
        if (a == b)
            zero(j, d);
        else
            op3(j, PXOR, d, a, b);
        break;
    case UAM_V_NOR:
        ones(j, d);
        op3(j, POR, T1, a, b);
        op(j, PXOR, d, T1);
        break;
    case UAM_V_SEL:   /* ((x ^ y) & z) ^ x */
        op3(j, PXOR, d, a, b);
        op(j, PAND, d, c);
        op(j, PXOR, d, a);
        break;
    case UAM_V_ADD: op3(j, padd(w), d, a, b); break;
    case UAM_V_SUB: op3(j, psub(w), d, a, b); break;
    case UAM_V_ADDUS: case UAM_V_ADDSS: case UAM_V_SUBUS: case UAM_V_SUBSS: {
        const bool sub = k >= UAM_V_SUBUS;
        if (w <= 16) {
            op3(j, adds[k - UAM_V_ADDUS][w == 16], d, a, b);
            if (summary) {   /* limited where it is not the plain sum: never that by chance */
                op3(j, sub ? psub(w) : padd(w), T1, a, b);
                op(j, PCMPEQB, T1, d);
                any(j, rd, T1, true);
            }
        } else {
            saturate(j, d, a, b, w, sub, k == UAM_V_ADDSS || k == UAM_V_SUBSS, -1);
            if (summary)
                any(j, rd, T1, false);
        }
        break;
    }
    case UAM_V_ADDC: case UAM_V_SUBC:
        op3(j, k == UAM_V_ADDC ? padd(w) : psub(w), T3, a, b);
        if (k == UAM_V_ADDC) {
            carry(j, d, T2, a, b, T3);
        } else {
            borrow(j, d, T2, a, b, T3, false);
            ones(j, T2);
            op(j, PXOR, d, T2);
        }
        sh(j, w == 8 ? PSRLW_I : psrl(w), d, w - 1);
        if (w == 8)
            op_k(j, PAND, d, K_ONE8);
        break;
    case UAM_V_AVGU: case UAM_V_AVGS: {
        static const uint8_t sign[] = { K_SIGN8, K_SIGN16, K_SIGN32, K_SIGN64 };
        const bool sgn = k == UAM_V_AVGS;
        mov(j, d, a);
        mov(j, T1, b);
        if (sgn) {   /* 2^(w-1) more, they are unsigned numbers, and so is the average */
            op_k(j, PXOR, d, sign[lg(w)]);
            op_k(j, PXOR, T1, sign[lg(w)]);
        }
        if (w <= 16) {
            op(j, w == 8 ? PAVGB : PAVGW, d, T1);
        } else {     /* (x | y) - ((x ^ y) >> 1) */
            mov(j, T2, d);
            op(j, PXOR, T2, T1);
            op(j, POR, d, T1);
            sh(j, psrl(w), T2, 1);
            op(j, psub(w), d, T2);
        }
        if (sgn)
            op_k(j, PXOR, d, sign[lg(w)]);
        break;
    }
    case UAM_V_MINU: case UAM_V_MINS: case UAM_V_MAXU: case UAM_V_MAXS: {
        const uint32_t o = min_max(j, k, w);
        if (o) {
            op3(j, o, d, a, b);
            break;
        }
        const bool max = k >= UAM_V_MAXU;   /* min: x ^ ((x ^ y) & (x > y)); max: y ^ ... */
        greater(j, T3, T2, a, b, w, k == UAM_V_MINS || k == UAM_V_MAXS);
        op3(j, PXOR, d, a, b);
        op(j, PAND, d, T3);
        op(j, PXOR, d, max ? b : a);
        break;
    }
    case UAM_V_CMPEQ:
        if (w < 64) {
            op3(j, w == 8 ? PCMPEQB : w == 16 ? PCMPEQW : PCMPEQD, d, a, b);
        } else if (j->v.level >= UAM_JIT_V_SSE41) {
            op3(j, PCMPEQQ, d, a, b);
        } else {
            op3(j, PCMPEQD, d, a, b);
            op_i(j, PSHUFD, T1, d, 0xB1);
            op(j, PAND, d, T1);
        }
        if (summary)
            all_none(j, rd, d);
        break;
    case UAM_V_CMPGTU: case UAM_V_CMPGTS:
        greater(j, d, T2, a, b, w, k == UAM_V_CMPGTS);
        if (summary)
            all_none(j, rd, d);
        break;
    case UAM_V_SHL: case UAM_V_SHR: case UAM_V_SAR: case UAM_V_ROTL:
        shift(j, k, w, imm & UAM_V_MODULO, d, a, b);
        break;
    case UAM_V_SHLI: case UAM_V_SHRI: case UAM_V_SARI: case UAM_V_ROTLI:
        shift_imm(j, k, w, imm, d, a);
        break;
    case UAM_V_BSHL: mov(j, d, a); sh(j, PSLLDQ_I, d, imm); break;
    case UAM_V_BSHR: mov(j, d, a); sh(j, PSRLDQ_I, d, imm); break;
    case UAM_V_CONCAT:
        mov(j, d, a);
        if (!imm)
            break;
        if (j->v.level >= UAM_JIT_V_SSSE3) {
            op_i(j, PALIGNR, d, b, 16 - imm);
        } else {
            sh(j, PSLLDQ_I, d, imm);
            mov(j, T1, b);
            sh(j, PSRLDQ_I, T1, 16 - imm);
            op(j, POR, d, T1);
        }
        break;
    case UAM_V_SPLAT:  splat(j, w, imm, d, a); break;
    case UAM_V_PERM:   permute(j, d, a, b, c); break;
    case UAM_V_MERGEH: op3(j, mh[lg(w)], d, b, a); break;
    case UAM_V_MERGEL: op3(j, ml[lg(w)], d, b, a); break;
    case UAM_V_PACK: case UAM_V_PACKUU: case UAM_V_PACKSU: case UAM_V_PACKSS:
        pack(j, k, w, summary, d, a, b);
        if (summary)
            any(j, rd, T3, true);
        break;
    case UAM_V_UNPACKH: case UAM_V_UNPACKL: {
        const uint32_t half = (k == UAM_V_UNPACKH ? mh : ml)[lg(w)];
        mov(j, d, a);
        if (w == 32) {
            mov(j, T1, a);
            sh(j, PSRAD_I, T1, 31);
            op(j, half, d, T1);
        } else {   /* the lane in the upper half of a wider one, brought down */
            op(j, half, d, d);
            sh(j, w == 8 ? PSRAW_I : PSRAD_I, d, w);
        }
        break;
    }
    case UAM_V_MUL: multiply(j, w, d, a, b); break;
    case UAM_V_MULADD:
        multiply(j, w, d, a, b);
        op(j, padd(w), d, c);
        break;
    case UAM_V_MULEU: multiply_wide(j, w, true, false, d, a, b); break;
    case UAM_V_MULES: multiply_wide(j, w, true, true, d, a, b); break;
    case UAM_V_MULOU: multiply_wide(j, w, false, false, d, a, b); break;
    case UAM_V_MULOS: multiply_wide(j, w, false, true, d, a, b); break;
    case UAM_V_MSUM:
        multiply_sum(j, w, imm, d, a, b, c);
        if (summary) {
            if (!(imm & UAM_V_SATURATE))   /* nothing limits it: 0 */
                zero(j, T1);
            any(j, rd, T1, false);
        }
        break;
    case UAM_V__COUNT:
        break;
    }
}

bool jit_vop_native(uam_jit *j, const uam_insn *in, int rd)
{
    if (j->v.level < level_of(in)) {
        j->v.n_called++;
        return false;
    }
    const uam_vopinfo *vi = &uam_vopinfo_table[uam_vop_kind(in)];
    const uint32_t slot = uam_vop_slot(in, 0);
    int s[3] = { -1, -1, -1 };
    j->v.now++;
    j->v.n_native++;
    for (unsigned k = 0; k < vi->n_src; k++)
        s[k] = src(j, uam_vop_slot(in, k + 1));
    const int d = take(j);
    j->v.slot[d] = NO_SLOT;
    j->v.used[d] = j->v.now;
    compute(j, in, rd, d, s[0], s[1], s[2]);
    mem(j, STORE_WHOLE, d, R_RF, slot);
    for (int x = POOL; x < 16; x++)
        if (j->v.slot[x] == slot)
            j->v.slot[x] = NO_SLOT;
    j->v.slot[d] = (uint16_t)slot;
    j->v.held = true;
    set_halves(j, slot, false);
    return true;
}

/* ---- creation ------------------------------------------------------------------------- */

#ifdef __x86_64__
void jit_vop_init(uam_jit *j, bool baseline)
{
    static const struct { uint8_t w; uint64_t v; } k[K__COUNT] = {
#define X(name, w, v) [name] = { w, v },
        X86V_CONSTS(X)
#undef X
    };
    for (unsigned i = 0; i < K__COUNT; i++)
        for (unsigned b = 0; b < 16; b++)
            j->jc.vconst[i][b] = (uint8_t)(k[i].w == 128 ? (b < 8 ? k[i].v >> 8 * b : 0)
                                                         : k[i].v >> 8 * (b % (k[i].w / 8u)));
    unsigned level = UAM_JIT_V_SSE2;
    if (!baseline) {   /* (the compiler's word for AVX2 includes the system's: XCR0) */
        if (__builtin_cpu_supports("ssse3"))
            level = UAM_JIT_V_SSSE3;
        if (level == UAM_JIT_V_SSSE3 && __builtin_cpu_supports("sse4.1"))
            level = UAM_JIT_V_SSE41;
        if (level == UAM_JIT_V_SSE41 && __builtin_cpu_supports("sse4.2"))
            level = UAM_JIT_V_SSE42;
        if (level == UAM_JIT_V_SSE42 && __builtin_cpu_supports("avx2"))
            level = UAM_JIT_V_AVX2;
    }
    const char *e = getenv("UAM_JIT_VNATIVE");
    if (e && *e && strtoul(e, NULL, 0) < level)
        level = (unsigned)strtoul(e, NULL, 0);
    j->v.level = level;
}
#endif

#endif /* __x86_64__ */
