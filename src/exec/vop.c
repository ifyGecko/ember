/*
 * vop.c - The V profile's operations in portable C (vop.h; docs/uam-isa.md section 7.9 and
 * uam/ir.h, "The V profile", say what each one computes).
 *
 * Integer arithmetic only, the same bits on every host. The loops are written so that a
 * compiler can turn most of them into its host's vector instructions, which is a matter of
 * speed alone: no branch in a lane, conditions as masks of the lane's width.
 */
#include "vop.h"

#include <string.h>

/* A slot. Of the arrays, element k is the lane k-th from the least significant one on a
 * little-endian host; on a big-endian one the lanes of each half stand the other way round,
 * which AT undoes where a lane's place matters. */
typedef union slot {
    uint64_t u64[2];
    uint32_t u32[4];
    uint16_t u16[8];
    uint8_t  u8[16];
} slot;

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#define AT(w, k) ((k) ^ (64 / (w) - 1))
static inline uint64_t le64(uint64_t v) { return __builtin_bswap64(v); }
#else
#define AT(w, k) (k)
static inline uint64_t le64(uint64_t v) { return v; }
#endif

static inline slot get(const uint8_t *p)
{
    slot s;
    memcpy(&s, p, 16);
    s.u64[0] = le64(s.u64[0]);
    s.u64[1] = le64(s.u64[1]);
    return s;
}
static inline void put(uint8_t *p, slot s)
{
    s.u64[0] = le64(s.u64[0]);
    s.u64[1] = le64(s.u64[1]);
    memcpy(p, &s, 16);
}

/* The lanes' types: W bits, unsigned and signed, and one a product of two fits its low
 * half's worth of without overflow of a signed int (16-bit lanes promote to int). */
#define U8  uint8_t
#define U16 uint16_t
#define U32 uint32_t
#define U64 uint64_t
#define S8  int8_t
#define S16 int16_t
#define S32 int32_t
#define S64 int64_t
#define P8  uint32_t
#define P16 uint32_t
#define P32 uint32_t
#define P64 uint64_t

#define ARGS uint8_t *d, const uint8_t *a, const uint8_t *b, const uint8_t *c, uint32_t imm
#define UNUSED (void)a, (void)b, (void)c, (void)imm
#define EACH(W) for (unsigned k = 0; k < 128 / (W); k++)
/* 1 in every bit of a lane if cond, else 0 */
#define MASK(W, cond) ((U##W)-(U##W)(cond))

#define WIDTHS4(X) X(8) X(16) X(32) X(64)
#define WIDTHS3(X) X(8) X(16) X(32)

/* ---- lane by lane ------------------------------------------------------------ */

/* x, y, z: the same lane of a, b and c; the expression is the lane of d. */
#define LANES1(W, name, expr)                                                   \
    static uint32_t name##W(ARGS)                                               \
    {                                                                           \
        UNUSED;                                                                 \
        const slot A = get(a);                                                  \
        slot r;                                                                 \
        EACH(W) { const U##W x = A.u##W[k]; r.u##W[k] = (U##W)(expr); }         \
        put(d, r);                                                              \
        return 0;                                                               \
    }
#define LANES2(W, name, expr)                                                   \
    static uint32_t name##W(ARGS)                                               \
    {                                                                           \
        UNUSED;                                                                 \
        const slot A = get(a), B = get(b);                                      \
        slot r;                                                                 \
        EACH(W) {                                                               \
            const U##W x = A.u##W[k], y = B.u##W[k];                            \
            r.u##W[k] = (U##W)(expr);                                           \
        }                                                                       \
        put(d, r);                                                              \
        return 0;                                                               \
    }
#define LANES3(W, name, expr)                                                   \
    static uint32_t name##W(ARGS)                                               \
    {                                                                           \
        UNUSED;                                                                 \
        const slot A = get(a), B = get(b), C = get(c);                          \
        slot r;                                                                 \
        EACH(W) {                                                               \
            const U##W x = A.u##W[k], y = B.u##W[k], z = C.u##W[k];             \
            r.u##W[k] = (U##W)(expr);                                           \
        }                                                                       \
        put(d, r);                                                              \
        return 0;                                                               \
    }

LANES2(64, and, x & y)
LANES2(64, andc, x & ~y)
LANES2(64, or, x | y)
LANES2(64, xor, x ^ y)
LANES2(64, nor, ~(x | y))
LANES3(64, sel, (x & ~z) | (y & z))

#define X(W)                                                                    \
    LANES2(W, add, x + y)                                                       \
    LANES2(W, sub, x - y)                                                       \
    /* the carry out of a + b; that of a + ~b + 1 */                            \
    LANES2(W, addc, (U##W)(x + y) < x)                                          \
    LANES2(W, subc, x >= y)                                                     \
    LANES2(W, minu, x < y ? x : y)                                              \
    LANES2(W, maxu, x > y ? x : y)                                              \
    LANES2(W, mins, (S##W)x < (S##W)y ? x : y)                                  \
    LANES2(W, maxs, (S##W)x > (S##W)y ? x : y)                                  \
    /* (a + b + 1) >> 1 without the carry: a | b is a & b plus a ^ b */         \
    LANES2(W, absdu, x > y ? x - y : y - x)                                     \
    LANES2(W, avgu, (x | y) - ((x ^ y) >> 1))                                   \
    LANES2(W, avgs, (x | y) - ((S##W)(x ^ y) >> 1))                             \
    LANES2(W, mul, (P##W)x * y)                                                 \
    LANES3(W, muladd, (P##W)x * y + z)                                          \
    LANES1(W, shli, x << imm)                                                   \
    LANES1(W, shri, x >> imm)                                                   \
    LANES1(W, sari, (S##W)x >> imm)                                             \
    LANES1(W, rotli, (U##W)(x << imm) | x >> (-imm & (W - 1)))                  \
    LANES2(W, rotl, (U##W)(x << (y & (W - 1))) | x >> (-(P##W)y & (W - 1)))
WIDTHS4(X)
#undef X

/* The shifts by b's lanes: modulo the width with UAM_V_MODULO, else a count of the width or
 * more, of b's lane whole or modulo twice the width, shifts every bit out (sar: fills with the
 * sign). */
#define SHIFT(W, name, modulo, whole)                                           \
    static uint32_t name##W(ARGS)                                               \
    {                                                                           \
        UNUSED;                                                                 \
        const slot A = get(a), B = get(b);                                      \
        slot r;                                                                 \
        if (imm == UAM_V_MODULO) {                                              \
            EACH(W) {                                                           \
                const U##W x = A.u##W[k];                                       \
                const unsigned n = (unsigned)B.u##W[k] & (W - 1);               \
                r.u##W[k] = (U##W)(modulo);                                     \
            }                                                                   \
        } else if (imm) {                                                       \
            const unsigned neg = 0u - (imm == UAM_V_NEGATED_2W);                \
            EACH(W) {                                                           \
                const U##W x = A.u##W[k];                                       \
                const unsigned y = (((unsigned)B.u##W[k] ^ neg) - neg) & (2 * W - 1); \
                const unsigned n = y & (W - 1);                                 \
                r.u##W[k] = y < W ? (U##W)(modulo) : (U##W)(whole);             \
            }                                                                   \
        } else {                                                                \
            EACH(W) {                                                           \
                const U##W x = A.u##W[k], y = B.u##W[k];                        \
                const unsigned n = (unsigned)y & (W - 1);                       \
                r.u##W[k] = y < W ? (U##W)(modulo) : (U##W)(whole);             \
            }                                                                   \
        }                                                                       \
        put(d, r);                                                              \
        return 0;                                                               \
    }
#define X(W)                                                                    \
    SHIFT(W, shl, x << n, 0)                                                    \
    SHIFT(W, shr, x >> n, 0)                                                    \
    SHIFT(W, sar, (S##W)x >> n, (S##W)x >> (W - 1))
WIDTHS4(X)
#undef X

/* A summary of the result: `over`, a lane of ones where it was saturated. */
#define SATURATING(W, name, wrapped, over, limited)                             \
    static uint32_t name##W(ARGS)                                               \
    {                                                                           \
        UNUSED;                                                                 \
        const slot A = get(a), B = get(b);                                      \
        slot r;                                                                 \
        U##W any = 0;                                                           \
        EACH(W) {                                                               \
            const U##W x = A.u##W[k], y = B.u##W[k], v = (U##W)(wrapped);       \
            const U##W m = MASK(W, over);                                       \
            r.u##W[k] = (U##W)((v & ~m) | ((U##W)(limited) & m));               \
            any |= m;                                                           \
        }                                                                       \
        put(d, r);                                                              \
        return any ? UAM_V_SATURATED : 0;                                       \
    }
/* A signed sum or difference that overflows is limited to the side a is on. */
#define SIDE(W) (((U##W)-1 >> 1) + (x >> (W - 1)))
#define X(W)                                                                    \
    SATURATING(W, addus, x + y, v < x, -1)                                      \
    SATURATING(W, subus, x - y, x < y, 0)                                       \
    SATURATING(W, addss, x + y, ((x ^ v) & (y ^ v)) >> (W - 1) & 1, SIDE(W))    \
    SATURATING(W, subss, x - y, ((x ^ y) & (x ^ v)) >> (W - 1) & 1, SIDE(W))
WIDTHS4(X)
#undef X

#define COMPARE(W, name, cond)                                                  \
    static uint32_t name##W(ARGS)                                               \
    {                                                                           \
        UNUSED;                                                                 \
        const slot A = get(a), B = get(b);                                      \
        slot r;                                                                 \
        EACH(W) {                                                               \
            const U##W x = A.u##W[k], y = B.u##W[k];                            \
            r.u##W[k] = MASK(W, cond);                                          \
        }                                                                       \
        put(d, r);                                                              \
        return ((r.u64[0] & r.u64[1]) == ~UINT64_C(0) ? UAM_V_ALL : 0)          \
             | ((r.u64[0] | r.u64[1]) == 0 ? UAM_V_NONE : 0);                   \
    }
#define X(W)                                                                    \
    COMPARE(W, cmpeq, x == y)                                                   \
    COMPARE(W, cmpgtu, x > y)                                                   \
    COMPARE(W, cmpgts, (S##W)x > (S##W)y)
WIDTHS4(X)
#undef X

/* ---- the slot as one integer ------------------------------------------------- */

/* The 128 bits of hi:lo from bit 8 * n on, n below 16. */
static inline slot bytes_from(slot hi, slot lo, unsigned n)
{
    const uint64_t v[4] = { lo.u64[0], lo.u64[1], hi.u64[0], hi.u64[1] };
    const unsigned q = n / 8, sh = 8 * (n % 8);
    slot r;
    for (unsigned h = 0; h < 2; h++)   /* two shifts: the second is by 64 where sh is 0 */
        r.u64[h] = v[q + h] >> sh | v[q + h + 1] << 1 << (63 - sh);
    return r;
}
static const slot zero;
static uint32_t bshl8(ARGS)
{
    UNUSED;
    put(d, imm ? bytes_from(get(a), zero, 16 - imm) : get(a));
    return 0;
}
static uint32_t bshr8(ARGS)
{
    UNUSED;
    put(d, bytes_from(zero, get(a), imm));
    return 0;
}
static uint32_t concat8(ARGS)
{
    UNUSED;
    put(d, imm ? bytes_from(get(a), get(b), 16 - imm) : get(a));
    return 0;
}

/* ---- lanes that move --------------------------------------------------------- */

#define X(W)                                                                    \
    static uint32_t splat##W(ARGS)                                              \
    {                                                                           \
        UNUSED;                                                                 \
        const slot A = get(a);                                                  \
        const U##W x = A.u##W[AT(W, 128 / W - 1 - imm)];                        \
        slot r;                                                                 \
        EACH(W) r.u##W[k] = x;                                                  \
        put(d, r);                                                              \
        return 0;                                                               \
    }
WIDTHS4(X)
#undef X

/* What a byte from 0x80 up stands for with UAM_V_CONSTANTS, by its bits 5 and 6. */
static const uint8_t perm_constant[4] = { 0x00, 0x00, 0xFF, 0x80 };
static uint32_t perm8(ARGS)
{
    UNUSED;
    const slot C = get(c);
    uint8_t from[32];   /* byte 0 the least significant of b */
    memcpy(from, b, 16);
    memcpy(from + 16, a, 16);
    slot r;
    if (imm)
        EACH(8) r.u8[k] = C.u8[k] < 0x80 ? from[~C.u8[k] & 31u] : perm_constant[C.u8[k] >> 5 & 3];
    else
        EACH(8) r.u8[k] = from[~C.u8[k] & 31u];
    put(d, r);
    return 0;
}

/* The lanes of half `from` (0 the less significant) of a and b in turn, a's above b's. */
#define MERGE(W, name, from)                                                    \
    static uint32_t name##W(ARGS)                                               \
    {                                                                           \
        UNUSED;                                                                 \
        const slot A = get(a), B = get(b);                                      \
        slot r;                                                                 \
        for (unsigned k = 0; k < 64 / W; k++) {                                 \
            r.u##W[AT(W, 2 * k)] = B.u##W[AT(W, (from) * (64 / W) + k)];        \
            r.u##W[AT(W, 2 * k + 1)] = A.u##W[AT(W, (from) * (64 / W) + k)];    \
        }                                                                       \
        put(d, r);                                                              \
        return 0;                                                               \
    }
#define X(W) MERGE(W, mergeh, 1) MERGE(W, mergel, 0)
WIDTHS4(X)
#undef X

/* W the lanes' width in the sources, N in d. x is a lane, v its value cut to N bits, `over`
 * whether it does not fit, `limited` what it becomes then. */
#define PACK(W, N, name, over, limited)                                         \
    static uint32_t name##W(ARGS)                                               \
    {                                                                           \
        UNUSED;                                                                 \
        const slot A = get(a), B = get(b);                                      \
        slot r;                                                                 \
        U##N any = 0;                                                           \
        for (unsigned h = 0; h < 2; h++)                                        \
            EACH(W) {                                                           \
                const U##W x = (h ? A : B).u##W[AT(W, k)];                      \
                const U##N m = MASK(N, over);                                   \
                r.u##N[AT(N, h * (128 / W) + k)] = (U##N)(((U##N)x & ~m) | ((U##N)(limited) & m)); \
                any |= m;                                                       \
            }                                                                   \
        put(d, r);                                                              \
        return any ? UAM_V_SATURATED : 0;                                       \
    }
#define X(W, N)                                                                 \
    PACK(W, N, pack, 0, 0)                                                      \
    PACK(W, N, packuu, x >> N != 0, -1)                                         \
    PACK(W, N, packsu, x >> N != 0, x >> (W - 1) ? 0 : -1)                      \
    PACK(W, N, packss, (S##W)x != (S##N)x, ((U##N)-1 >> 1) + (U##N)(x >> (W - 1)))
X(16, 8) X(32, 16) X(64, 32)
#undef X

/* The lanes of half `from` sign-extended to twice their width. */
#define UNPACK(W, D, name, from)                                                \
    static uint32_t name##W(ARGS)                                               \
    {                                                                           \
        UNUSED;                                                                 \
        const slot A = get(a);                                                  \
        slot r;                                                                 \
        for (unsigned k = 0; k < 64 / W; k++)                                   \
            r.u##D[AT(D, k)] = (U##D)(S##D)(S##W)A.u##W[AT(W, (from) * (64 / W) + k)]; \
        put(d, r);                                                              \
        return 0;                                                               \
    }
#define X(W, D) UNPACK(W, D, unpackh, 1) UNPACK(W, D, unpackl, 0)
X(8, 16) X(16, 32) X(32, 64)
#undef X

/* ---- products ---------------------------------------------------------------- */

/* Of each pair of lanes, the more (upper 1) or the less significant ones' product, plus z: 0,
 * or c's lane of twice the width. */
#define MULTIPLY(W, D, name, T, upper, z)                                       \
    static uint32_t name##W(ARGS)                                               \
    {                                                                           \
        UNUSED;                                                                 \
        const slot A = get(a), B = get(b);                                      \
        slot r;                                                                 \
        for (unsigned k = 0; k < 64 / W; k++)                                   \
            r.u##D[AT(D, k)] = (U##D)((U##D)((T##D)(T##W)A.u##W[AT(W, 2 * k + (upper))] \
                                      * (T##D)(T##W)B.u##W[AT(W, 2 * k + (upper))]) + (z)); \
        put(d, r);                                                              \
        return 0;                                                               \
    }
#define X(W, D)                                                                 \
    MULTIPLY(W, D, muleu, U, 1, 0) MULTIPLY(W, D, mules, S, 1, 0)               \
    MULTIPLY(W, D, mulou, U, 0, 0) MULTIPLY(W, D, mulos, S, 0, 0)               \
    MULTIPLY(W, D, mulaeu, U, 1, get(c).u##D[AT(D, k)]) MULTIPLY(W, D, mulaes, S, 1, get(c).u##D[AT(D, k)]) \
    MULTIPLY(W, D, mulaou, U, 0, get(c).u##D[AT(D, k)]) MULTIPLY(W, D, mulaos, S, 0, get(c).u##D[AT(D, k)])
X(8, 16) X(16, 32) X(32, 64)
#undef X

/* The multiply-sums: exact in 64 bits, then cut or limited. */
#define MSUM(W)                                                                 \
    static inline __attribute__((always_inline)) uint32_t                       \
    msum_as##W(uint8_t *d, const uint8_t *a, const uint8_t *b, const uint8_t *c, \
               bool sa, bool sb, bool saturate)                                 \
    {                                                                           \
        const slot A = get(a), B = get(b), C = get(c);                          \
        slot r;                                                                 \
        uint32_t any = 0;                                                       \
        for (unsigned g = 0; g < 4; g++) {                                      \
            int64_t v = sa ? (int64_t)(int32_t)C.u32[AT(32, g)] : (int64_t)C.u32[AT(32, g)]; \
            for (unsigned k = g * (32 / W); k < (g + 1) * (32 / W); k++) {      \
                const U##W x = A.u##W[AT(W, k)], y = B.u##W[AT(W, k)];          \
                v += (sa ? (int64_t)(S##W)x : (int64_t)x) * (sb ? (int64_t)(S##W)y : (int64_t)y); \
            }                                                                   \
            if (saturate) {                                                     \
                const int64_t lo = sa ? INT32_MIN : 0, hi = sa ? INT32_MAX : UINT32_MAX; \
                any |= v < lo || v > hi;                                        \
                v = v < lo ? lo : v > hi ? hi : v;                              \
            }                                                                   \
            r.u32[AT(32, g)] = (uint32_t)v;                                     \
        }                                                                       \
        put(d, r);                                                              \
        return any ? UAM_V_SATURATED : 0;                                       \
    }                                                                           \
    static uint32_t msum##W(ARGS)                                               \
    {                                                                           \
        switch (imm) {                                                          \
        case 0:  return msum_as##W(d, a, b, c, false, false, false);            \
        case 1:  return msum_as##W(d, a, b, c, true, false, false);             \
        case 2:  return msum_as##W(d, a, b, c, false, true, false);             \
        case 3:  return msum_as##W(d, a, b, c, true, true, false);              \
        case 4:  return msum_as##W(d, a, b, c, false, false, true);             \
        case 5:  return msum_as##W(d, a, b, c, true, false, true);              \
        case 6:  return msum_as##W(d, a, b, c, false, true, true);              \
        default: return msum_as##W(d, a, b, c, true, true, true);               \
        }                                                                       \
    }
_Static_assert(UAM_V_A_SIGNED == 1 && UAM_V_B_SIGNED == 2 && UAM_V_SATURATE == 4, "msum's immediate");
MSUM(8)
MSUM(16)

/* ---- the table --------------------------------------------------------------- */

#define E(f, W)  { f##W, "uam_vop_" #f #W }
#define NO       { NULL, NULL }
#define ALL4(f)  { E(f, 8), E(f, 16), E(f, 32), E(f, 64) }
#define TO32(f)  { E(f, 8), E(f, 16), E(f, 32), NO }
#define FROM16(f) { NO, E(f, 16), E(f, 32), E(f, 64) }
#define ONLY8(f) { E(f, 8), NO, NO, NO }
#define ONLY64(f) { NO, NO, NO, E(f, 64) }

const uam_vop_entry uam_vop_entries[UAM_V__COUNT][4] = {
    [UAM_V_AND] = ONLY64(and),       [UAM_V_ANDC] = ONLY64(andc),     [UAM_V_OR] = ONLY64(or),
    [UAM_V_XOR] = ONLY64(xor),       [UAM_V_NOR] = ONLY64(nor),       [UAM_V_SEL] = ONLY64(sel),
    [UAM_V_ADD] = ALL4(add),         [UAM_V_SUB] = ALL4(sub),
    [UAM_V_ADDUS] = ALL4(addus),     [UAM_V_ADDSS] = ALL4(addss),
    [UAM_V_SUBUS] = ALL4(subus),     [UAM_V_SUBSS] = ALL4(subss),
    [UAM_V_ADDC] = ALL4(addc),       [UAM_V_SUBC] = ALL4(subc),
    [UAM_V_AVGU] = ALL4(avgu),       [UAM_V_AVGS] = ALL4(avgs),
    [UAM_V_MINU] = ALL4(minu),       [UAM_V_MINS] = ALL4(mins),
    [UAM_V_MAXU] = ALL4(maxu),       [UAM_V_MAXS] = ALL4(maxs),
    [UAM_V_CMPEQ] = ALL4(cmpeq),     [UAM_V_CMPGTU] = ALL4(cmpgtu),   [UAM_V_CMPGTS] = ALL4(cmpgts),
    [UAM_V_SHL] = ALL4(shl),         [UAM_V_SHR] = ALL4(shr),
    [UAM_V_SAR] = ALL4(sar),         [UAM_V_ROTL] = ALL4(rotl),
    [UAM_V_SHLI] = ALL4(shli),       [UAM_V_SHRI] = ALL4(shri),
    [UAM_V_SARI] = ALL4(sari),       [UAM_V_ROTLI] = ALL4(rotli),
    [UAM_V_BSHL] = ONLY8(bshl),      [UAM_V_BSHR] = ONLY8(bshr),      [UAM_V_CONCAT] = ONLY8(concat),
    [UAM_V_SPLAT] = ALL4(splat),     [UAM_V_PERM] = ONLY8(perm),
    [UAM_V_MERGEH] = ALL4(mergeh),   [UAM_V_MERGEL] = ALL4(mergel),
    [UAM_V_PACK] = FROM16(pack),     [UAM_V_PACKUU] = FROM16(packuu),
    [UAM_V_PACKSU] = FROM16(packsu), [UAM_V_PACKSS] = FROM16(packss),
    [UAM_V_UNPACKH] = TO32(unpackh), [UAM_V_UNPACKL] = TO32(unpackl),
    [UAM_V_MUL] = ALL4(mul),         [UAM_V_MULADD] = ALL4(muladd),
    [UAM_V_MULEU] = TO32(muleu),     [UAM_V_MULES] = TO32(mules),
    [UAM_V_MULOU] = TO32(mulou),     [UAM_V_MULOS] = TO32(mulos),
    [UAM_V_MSUM] = { E(msum, 8), E(msum, 16), NO, NO },
    [UAM_V_ABSDU] = ALL4(absdu),
    [UAM_V_MULAEU] = TO32(mulaeu),   [UAM_V_MULAES] = TO32(mulaes),
    [UAM_V_MULAOU] = TO32(mulaou),   [UAM_V_MULAOS] = TO32(mulaos),
};
