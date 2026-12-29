/*
 * spu_lift.c - The SPU lifter.
 *
 * References are to the SPU ISA, Version 1.2 (spu_opc.h). Its numbering: byte 0 and bit 0
 * are the most significant.
 *
 * A register is lifted as its two doublewords (sv), and an instruction on its elements as
 * operations on elements side by side in a doubleword. The sv_ functions are the only ones
 * that know this: an instruction's case names elements and widths, not halves, so that
 * another representation of a register's value replaces those functions alone.
 *
 * What some tens of 64-bit operations do is IR. The few that would take more (a shuffle, an
 * absolute difference of bytes, halfwords each shifted by a count of its own) and the
 * floating-point ones are calls of helpers, which read and write the registers themselves
 * (spu_ops.c, spu_fp.c).
 *
 * Every register access is of a doubleword (the preferred slot is taken out of one), so that
 * the optimiser, which knows a register by offset and width, sees what an earlier
 * instruction of the block left there.
 *
 * Addresses are computed in 32 bits and ANDed with LSLR, the local store's size less 1 (ISA
 * 3), which is fixed when the hart is sealed; so is the program counter, and a block ends
 * at the local store's last word.
 */
#include "spu.h"

#define NONE UAM_REF_NONE

typedef enum { LIFT_SEQ, LIFT_DONE } lift_result;

typedef struct sl {
    uam_builder     *b;
    const spu_state *s;
    uint32_t         pc;
} sl;

/* ---- operands ------------------------------------------------------------------- */

static uam_ref imm(sl *L, uint64_t v) { return uam_imm(L->b, v); }
static uam_ref op32(sl *L, uam_opcode op, uam_ref a, uam_ref b) { return uam_binop(L->b, op, 32, a, b); }
static uam_ref op64(sl *L, uam_opcode op, uam_ref a, uam_ref b) { return uam_binop(L->b, op, 64, a, b); }
static uam_ref not64(sl *L, uam_ref a) { return op64(L, UAM_OP_XOR, a, imm(L, ~UINT64_C(0))); }

/* Register n's preferred slot, bytes 0-3. */
static uam_ref preferred(sl *L, unsigned n)
{
    uam_ref hi = uam_get(L->b, 64, SPU_R_HI(n));
    return uam_unop(L->b, UAM_OP_TRUNC, 32, op64(L, UAM_OP_LSHR, hi, imm(L, 32)));
}

/* ---- a register's value ----------------------------------------------------------- */

typedef struct sv { uam_ref hi, lo; } sv;   /* bytes 0-7, bytes 8-15 */

static sv sv_get(sl *L, unsigned n)
{
    return (sv){ .hi = uam_get(L->b, 64, SPU_R_HI(n)), .lo = uam_get(L->b, 64, SPU_R_LO(n)) };
}

static void sv_put(sl *L, unsigned n, sv v)
{
    uam_put(L->b, 64, SPU_R_HI(n), v.hi, NONE);
    uam_put(L->b, 64, SPU_R_LO(n), v.lo, NONE);
}

/* e's low w bits in every element of w bits. */
static uint64_t each(unsigned w, uint64_t e)
{
    uint64_t v = 0;
    for (unsigned k = 0; k < 64; k += w)
        v |= (e & uam_mask(w)) << k;
    return v;
}

static sv sv_splat(sl *L, unsigned w, uint64_t e)
{
    uam_ref h = imm(L, each(w, e));
    return (sv){ h, h };
}

/* The 32-bit value v in the preferred slot, zeros in the others: a link register. */
static sv sv_preferred(sl *L, uint32_t v)
{
    return (sv){ .hi = imm(L, (uint64_t)v << 32), .lo = imm(L, 0) };
}

static sv sv_bitop(sl *L, uam_opcode op, sv a, sv b)
{
    return (sv){ op64(L, op, a.hi, b.hi), op64(L, op, a.lo, b.lo) };
}

static sv sv_not(sl *L, sv a) { return (sv){ not64(L, a.hi), not64(L, a.lo) }; }

/*
 * Sums and differences of elements side by side. With the top bit of every element taken out
 * of an operand (in a minuend, set), no sum carries and no difference borrows into the next
 * element; the top bit, a sum without carry out, is put back with XORs:
 *     a + b = ((a & ~T) + (b & ~T)) ^ ((a ^ b) & T)
 *     a - b = ((a | T) - (b & ~T)) ^ (~(a ^ b) & T)      T: the top bits
 */
static uam_ref add_half(sl *L, unsigned w, uam_ref a, uam_ref b)
{
    const uint64_t t = each(w, UINT64_C(1) << (w - 1));
    uam_ref s = op64(L, UAM_OP_ADD, op64(L, UAM_OP_AND, a, imm(L, ~t)), op64(L, UAM_OP_AND, b, imm(L, ~t)));
    return op64(L, UAM_OP_XOR, s, op64(L, UAM_OP_AND, op64(L, UAM_OP_XOR, a, b), imm(L, t)));
}

static uam_ref sub_half(sl *L, unsigned w, uam_ref a, uam_ref b)
{
    const uint64_t t = each(w, UINT64_C(1) << (w - 1));
    uam_ref s = op64(L, UAM_OP_SUB, op64(L, UAM_OP_OR, a, imm(L, t)), op64(L, UAM_OP_AND, b, imm(L, ~t)));
    return op64(L, UAM_OP_XOR, s, op64(L, UAM_OP_AND, not64(L, op64(L, UAM_OP_XOR, a, b)), imm(L, t)));
}

static sv sv_add(sl *L, unsigned w, sv a, sv b)
{
    return (sv){ add_half(L, w, a.hi, b.hi), add_half(L, w, a.lo, b.lo) };
}

static sv sv_sub(sl *L, unsigned w, sv a, sv b)
{
    return (sv){ sub_half(L, w, a.hi, b.hi), sub_half(L, w, a.lo, b.lo) };
}

/*
 * The carries out of sums side by side. `s` is a + b, with or without 1 more in an element.
 * The carry out of a top bit is the majority of a's, b's and the carry into it, which is 0
 * where s has a 1 and just one of a and b does. The result's other bits mean nothing.
 */
static uam_ref carry_half(sl *L, uam_ref a, uam_ref b, uam_ref s)
{
    return op64(L, UAM_OP_OR, op64(L, UAM_OP_AND, a, b),
                op64(L, UAM_OP_AND, op64(L, UAM_OP_OR, a, b), not64(L, s)));
}

/* a + b + c in each word, with c 0 or 1, and the carry out of it: 0 or 1. */
static sv sv_add_carry(sl *L, sv a, sv b, sv c) { return sv_add(L, 32, sv_add(L, 32, a, b), c); }

static sv sv_carry_out(sl *L, sv a, sv b, sv c)
{
    sv s = sv_add_carry(L, a, b, c), n31 = sv_splat(L, 64, 31);
    sv t = { carry_half(L, a.hi, b.hi, s.hi), carry_half(L, a.lo, b.lo, s.lo) };
    return sv_bitop(L, UAM_OP_AND, sv_bitop(L, UAM_OP_LSHR, t, n31), sv_splat(L, 32, 1));
}

/* Every element's top bit alone; and, of values that have no others, that bit in the n bits
 * below it as well (n < w): t | (t - (t >> n)). No difference borrows from the next element. */
static uam_ref top_bits(sl *L, unsigned w, uam_ref v)
{
    return op64(L, UAM_OP_AND, v, imm(L, each(w, UINT64_C(1) << (w - 1))));
}

static uam_ref smear(sl *L, uam_ref t, unsigned n)
{
    return op64(L, UAM_OP_OR, t, op64(L, UAM_OP_SUB, t, op64(L, UAM_OP_LSHR, t, imm(L, n))));
}

/* ---- compares: all ones in the elements where it holds ---- */

/* Elements differ if their XOR has its top bit, or bits below it that carry into it when all
 * ones there are added. */
static uam_ref equal_half(sl *L, unsigned w, uam_ref a, uam_ref b)
{
    uam_ref x = op64(L, UAM_OP_XOR, a, b), low = imm(L, each(w, uam_mask(w - 1)));
    uam_ref differ = op64(L, UAM_OP_OR, op64(L, UAM_OP_ADD, op64(L, UAM_OP_AND, x, low), low), x);
    return smear(L, top_bits(L, w, not64(L, differ)), w - 1);
}

static sv sv_equal(sl *L, unsigned w, sv a, sv b)
{
    return (sv){ equal_half(L, w, a.hi, b.hi), equal_half(L, w, a.lo, b.lo) };
}

/* a > b of unsigned elements: a + ~b, that is a - b - 1, carries. */
static uam_ref greater_half(sl *L, unsigned w, uam_ref a, uam_ref b)
{
    b = not64(L, b);
    return smear(L, top_bits(L, w, carry_half(L, a, b, add_half(L, w, a, b))), w - 1);
}

static sv sv_greater_u(sl *L, unsigned w, sv a, sv b)
{
    return (sv){ greater_half(L, w, a.hi, b.hi), greater_half(L, w, a.lo, b.lo) };
}

/* Of signed ones: the order is that of the unsigned numbers with the top bits inverted. */
static sv sv_greater_s(sl *L, unsigned w, sv a, sv b)
{
    sv t = sv_splat(L, w, UINT64_C(1) << (w - 1));
    return sv_greater_u(L, w, sv_bitop(L, UAM_OP_XOR, a, t), sv_bitop(L, UAM_OP_XOR, b, t));
}

/* Words are compared one by one in the left half: no more operations than the above, and a
 * program's scalar compares, which are these in the preferred slot, are compares for the pass
 * that logs them (uam/cmp.h) as well. op is EQ, or ULT or SLT with the operands exchanged. */
static sv sv_compare_words(sl *L, uam_opcode op, sv a, sv b)
{
    if (op != UAM_OP_EQ) {
        sv t = a;
        a = b;
        b = t;
    }
    uam_ref mask[2];
    for (unsigned k = 0; k < 2; k++) {
        const unsigned at = k ? 0 : 32;
        uam_ref x = op64(L, UAM_OP_LSHR, a.hi, imm(L, at)), y = op64(L, UAM_OP_LSHR, b.hi, imm(L, at));
        uam_ref c = op32(L, op, uam_unop(L->b, UAM_OP_TRUNC, 32, x), uam_unop(L->b, UAM_OP_TRUNC, 32, y));
        mask[k] = uam_select(L->b, 64, c, imm(L, (uint64_t)UINT32_MAX << at), imm(L, 0));
    }
    const uam_ref hi = op64(L, UAM_OP_OR, mask[0], mask[1]);
    if (op == UAM_OP_EQ)
        return (sv){ hi, equal_half(L, 32, a.lo, b.lo) };
    if (op == UAM_OP_SLT) {
        const uam_ref top = imm(L, UINT64_C(0x8000000080000000));
        a.lo = op64(L, UAM_OP_XOR, a.lo, top);
        b.lo = op64(L, UAM_OP_XOR, b.lo, top);
    }
    return (sv){ hi, greater_half(L, 32, b.lo, a.lo) };
}

/* ---- shifts and rotates of elements ---- */

typedef enum { LEFT, RIGHT, RIGHT_SIGN, ROTATE } shift_kind;   /* ROTATE: to the left, n < w */

/* All by n: the whole half shifted, without the bits that came from the next element. */
static uam_ref shift_half(sl *L, unsigned w, shift_kind k, uam_ref a, unsigned n)
{
    if (k == RIGHT_SIGN && n >= w)
        n = w - 1;
    if (n == 0)
        return a;
    if (n >= w)
        return imm(L, 0);
    uam_ref left = NONE, right = NONE;
    if (k == LEFT || k == ROTATE)
        left = op64(L, UAM_OP_AND, op64(L, UAM_OP_SHL, a, imm(L, n)), imm(L, each(w, uam_mask(w) << n)));
    const unsigned r = k == ROTATE ? w - n : n;
    if (k != LEFT)
        right = op64(L, UAM_OP_AND, op64(L, UAM_OP_LSHR, a, imm(L, r)), imm(L, each(w, uam_mask(w - r))));
    switch (k) {
    case LEFT:   return left;
    case RIGHT:  return right;
    case ROTATE: return op64(L, UAM_OP_OR, left, right);
    default:     return op64(L, UAM_OP_OR, right, smear(L, top_bits(L, w, a), n));
    }
}

static sv sv_shift(sl *L, unsigned w, shift_kind k, sv a, unsigned n)
{
    return (sv){ shift_half(L, w, k, a.hi, n), shift_half(L, w, k, a.lo, n) };
}

/* ---- the words of a half, one at a time, as 64-bit integers ---- */

typedef struct pair { uam_ref l, r; } pair;   /* the left word, the right one */

/* Of each word the w bits from bit `at` up, with their sign or without. */
static pair fields(sl *L, uam_ref h, unsigned at, unsigned w, bool with_sign)
{
    uam_ref v[2];
    for (unsigned k = 0; k < 2; k++) {
        const unsigned bit = k ? at : 32 + at;
        if (with_sign)
            v[k] = op64(L, UAM_OP_ASHR, op64(L, UAM_OP_SHL, h, imm(L, 64 - bit - w)), imm(L, 64 - w));
        else
            v[k] = op64(L, UAM_OP_AND, op64(L, UAM_OP_LSHR, h, imm(L, bit)), imm(L, uam_mask(w)));
    }
    return (pair){ v[0], v[1] };
}

static pair pair_op(sl *L, uam_opcode op, pair a, pair b)
{
    return (pair){ op64(L, op, a.l, b.l), op64(L, op, a.r, b.r) };
}

static pair pair_imm(sl *L, uam_opcode op, pair a, uint64_t n)
{
    return pair_op(L, op, a, (pair){ imm(L, n), imm(L, n) });
}

/* The low 32 bits of each. */
static uam_ref join(sl *L, pair p)
{
    return op64(L, UAM_OP_OR, op64(L, UAM_OP_SHL, p.l, imm(L, 32)), op64(L, UAM_OP_AND, p.r, imm(L, UINT32_MAX)));
}

/* The products of a halfword of each word of a and one of b (its lowest bit: 16 the left
 * halfword, 0 the right one), with their upper halves alone (`high`) or their lower halves in
 * the upper's place (`up`). */
typedef enum { WHOLE, HIGH, UP } product_part;

static uam_ref multiply_half(sl *L, uam_ref a, unsigned at_a, uam_ref b, unsigned at_b, bool with_sign,
                             product_part part)
{
    pair p = pair_op(L, UAM_OP_MUL, fields(L, a, at_a, 16, with_sign), fields(L, b, at_b, 16, with_sign));
    if (part != WHOLE)
        p = pair_imm(L, part == HIGH ? UAM_OP_ASHR : UAM_OP_SHL, p, 16);
    return join(L, p);
}

static sv sv_multiply(sl *L, sv a, unsigned at_a, sv b, unsigned at_b, bool with_sign, product_part part)
{
    return (sv){ multiply_half(L, a.hi, at_a, b.hi, at_b, with_sign, part),
                 multiply_half(L, a.lo, at_a, b.lo, at_b, with_sign, part) };
}

/* Each word of a by a count of its own, b's, taken modulo 64 (a rotate's modulo 32). The
 * right shifts take it negated. A count of 32 and more shifts everything out of a word that
 * is a 64-bit integer, and the IR defines counts of any size. */
static uam_ref shift_words_half(sl *L, shift_kind k, uam_ref a, uam_ref b)
{
    pair n = fields(L, b, 0, 6, false), v = fields(L, a, 0, 32, k == RIGHT_SIGN);
    if (k != LEFT)
        n = pair_imm(L, UAM_OP_AND, pair_op(L, UAM_OP_SUB, (pair){ imm(L, 0), imm(L, 0) }, n), 63);
    if (k == ROTATE) {   /* to the right, then, by the negated count: of the word twice over */
        v = pair_op(L, UAM_OP_OR, v, pair_imm(L, UAM_OP_SHL, v, 32));
        return join(L, pair_op(L, UAM_OP_LSHR, v, pair_imm(L, UAM_OP_AND, n, 31)));
    }
    return join(L, pair_op(L, k == LEFT ? UAM_OP_SHL : k == RIGHT ? UAM_OP_LSHR : UAM_OP_ASHR, v, n));
}

static sv sv_shift_words(sl *L, shift_kind k, sv a, sv b)
{
    return (sv){ shift_words_half(L, k, a.hi, b.hi), shift_words_half(L, k, a.lo, b.lo) };
}

static uam_ref clz_half(sl *L, uam_ref h)   /* of a word on the left with ones behind it */
{
    uam_ref ones = imm(L, UINT32_MAX), right = op64(L, UAM_OP_SHL, h, imm(L, 32));
    return join(L, (pair){ uam_unop(L->b, UAM_OP_CLZ, 64, op64(L, UAM_OP_OR, h, ones)),
                           uam_unop(L->b, UAM_OP_CLZ, 64, op64(L, UAM_OP_OR, right, ones)) });
}

/* ---- the quadword as one integer ---- */

/* Shifted by n bits, a 64-bit value up to 255. Where n is 64 or more, the third term is what
 * is left of the other half; elsewhere its count is negative, which as an unsigned number is
 * so large that the term is 0, as the second is where n is 0 or above 64. */
static sv sv_quad_shift(sl *L, bool left, sv a, uam_ref n)
{
    const uam_opcode out = left ? UAM_OP_SHL : UAM_OP_LSHR, in = left ? UAM_OP_LSHR : UAM_OP_SHL;
    const uam_ref near = left ? a.hi : a.lo, far = left ? a.lo : a.hi, n64 = imm(L, 64);
    uam_ref v = op64(L, UAM_OP_OR, op64(L, out, near, n), op64(L, in, far, op64(L, UAM_OP_SUB, n64, n)));
    v = op64(L, UAM_OP_OR, v, op64(L, out, far, op64(L, UAM_OP_SUB, n, n64)));
    const uam_ref u = op64(L, out, far, n);
    return left ? (sv){ v, u } : (sv){ u, v };
}

/* Rotated to the left by n bits, up to 127. */
static sv sv_quad_rotate(sl *L, sv a, uam_ref n)
{
    uam_ref swap = op64(L, UAM_OP_NE, op64(L, UAM_OP_AND, n, imm(L, 64)), imm(L, 0));
    uam_ref rest = op64(L, UAM_OP_AND, n, imm(L, 63));
    uam_ref hi = uam_select(L->b, 64, swap, a.lo, a.hi), lo = uam_select(L->b, 64, swap, a.hi, a.lo);
    uam_ref back = op64(L, UAM_OP_SUB, imm(L, 64), rest);
    return (sv){ op64(L, UAM_OP_OR, op64(L, UAM_OP_SHL, hi, rest), op64(L, UAM_OP_LSHR, lo, back)),
                 op64(L, UAM_OP_OR, op64(L, UAM_OP_SHL, lo, rest), op64(L, UAM_OP_LSHR, hi, back)) };
}

/* Register n's preferred slot as a 64-bit number, for a count. */
static uam_ref preferred64(sl *L, unsigned n)
{
    return op64(L, UAM_OP_LSHR, uam_get(L->b, 64, SPU_R_HI(n)), imm(L, 32));
}

/* ---- masks and gathered bits ---- */

/* One bit for each element of w bits of the quadword, the rightmost of v the last one's, as
 * that element's mask. In each half, a copy of the bits lies over every element, all but the
 * element's own bit are dropped, and what is left carries into its top bit. */
static sv sv_form_mask(sl *L, unsigned w, uam_ref v)
{
    const unsigned n = 64 / w;
    const uint64_t low = each(w, uam_mask(w - 1));
    uint64_t own = 0;
    uam_ref h[2];
    for (unsigned k = 0; k < n; k++)
        own |= UINT64_C(1) << (w * k + k);
    for (unsigned k = 0; k < 2; k++) {
        uam_ref bits = op64(L, UAM_OP_AND, op64(L, UAM_OP_LSHR, v, imm(L, k ? 0 : n)), imm(L, uam_mask(n)));
        uam_ref m = op64(L, UAM_OP_AND, op64(L, UAM_OP_MUL, bits, imm(L, each(w, 1))), imm(L, own));
        h[k] = smear(L, top_bits(L, w, op64(L, UAM_OP_ADD, m, imm(L, low))), w - 1);
    }
    return (sv){ h[0], h[1] };
}

/* The rightmost bits of a half's elements side by side: the product has element k's, at bit
 * w * k, at bit 64 - n + k as well, for its factor's bit 64 - n - (w - 1) * k; no two bits of
 * the sum meet. */
static uam_ref gather_half(sl *L, unsigned w, uam_ref h)
{
    const unsigned n = 64 / w;
    uint64_t f = 0;
    for (unsigned k = 0; k < n; k++)
        f |= UINT64_C(1) << (64 - n - (w - 1) * k);
    h = op64(L, UAM_OP_AND, h, imm(L, each(w, 1)));
    return op64(L, UAM_OP_LSHR, op64(L, UAM_OP_MUL, h, imm(L, f)), imm(L, 64 - n));
}

static sv sv_gather(sl *L, unsigned w, sv a)
{
    uam_ref left = op64(L, UAM_OP_SHL, gather_half(L, w, a.hi), imm(L, 64 / w));
    uam_ref bits = op64(L, UAM_OP_OR, left, gather_half(L, w, a.lo));
    return (sv){ op64(L, UAM_OP_SHL, bits, imm(L, 32)), imm(L, 0) };
}

/* ---- bytes ---- */

static uam_ref count_ones_half(sl *L, uam_ref v)   /* of bits, pairs, fours */
{
    uam_ref two = imm(L, each(8, 0x33)), one = imm(L, each(8, 0x55));
    v = op64(L, UAM_OP_SUB, v, op64(L, UAM_OP_AND, op64(L, UAM_OP_LSHR, v, imm(L, 1)), one));
    v = op64(L, UAM_OP_ADD, op64(L, UAM_OP_AND, v, two), op64(L, UAM_OP_AND, op64(L, UAM_OP_LSHR, v, imm(L, 2)), two));
    return op64(L, UAM_OP_AND, op64(L, UAM_OP_ADD, v, op64(L, UAM_OP_LSHR, v, imm(L, 4))), imm(L, each(8, 0x0F)));
}

/* (a + b + 1) >> 1 is (a | b) - ((a ^ b) >> 1) */
static uam_ref average_half(sl *L, uam_ref a, uam_ref b)
{
    uam_ref d = op64(L, UAM_OP_AND, op64(L, UAM_OP_XOR, a, b), imm(L, each(8, 0xFE)));
    return op64(L, UAM_OP_SUB, op64(L, UAM_OP_OR, a, b), op64(L, UAM_OP_LSHR, d, imm(L, 1)));
}

static uam_ref sum_bytes_half(sl *L, uam_ref v)   /* of each word, in 16 bits */
{
    uam_ref m = imm(L, each(16, 0xFF));
    v = op64(L, UAM_OP_ADD, op64(L, UAM_OP_AND, v, m), op64(L, UAM_OP_AND, op64(L, UAM_OP_LSHR, v, imm(L, 8)), m));
    return op64(L, UAM_OP_AND, op64(L, UAM_OP_ADD, v, op64(L, UAM_OP_LSHR, v, imm(L, 16))), imm(L, each(32, 0xFFFF)));
}

/* The right half of every element of w bits, with its sign. */
static uam_ref extend_half(sl *L, unsigned w, uam_ref v)
{
    const uint64_t s = UINT64_C(1) << (w / 2 - 1);
    uam_ref sign = op64(L, UAM_OP_AND, v, imm(L, each(w, s)));
    /* s times 2^(w/2 + 1) - 2 is all ones in the left half */
    return op64(L, UAM_OP_OR, op64(L, UAM_OP_AND, v, imm(L, each(w, uam_mask(w / 2)))),
                op64(L, UAM_OP_MUL, sign, imm(L, (UINT64_C(4) << (w / 2 - 1)) - 2)));
}

static sv sv_extend(sl *L, unsigned w, sv a) { return (sv){ extend_half(L, w, a.hi), extend_half(L, w, a.lo) }; }

/* shufb's control for the insertion of an element of `size` bytes at the address `ea`: the
 * bytes 0x10 to 0x1F, which take RB as it is, but for the element's place, which takes the
 * preferred slot's bytes of RA (a doubleword's: the left half). */
static sv insertion_control(sl *L, unsigned size, uam_ref ea)
{
    static const uint64_t place[4] = { UINT64_C(0x03) << 56, UINT64_C(0x0203) << 48, UINT64_C(0x00010203) << 32,
                                       UINT64_C(0x0001020304050607) };
    const uint64_t bytes = place[size == 1 ? 0 : size == 2 ? 1 : size == 4 ? 2 : 3];
    const uint64_t mask = ~UINT64_C(0) << (64 - 8 * size);
    uam_ref n = op64(L, UAM_OP_SHL, op64(L, UAM_OP_AND, ea, imm(L, 16 - size)), imm(L, 3));
    uam_ref h[2];
    for (unsigned k = 0; k < 2; k++) {   /* in the half where it is not, the count is 64 or more, or below 0 */
        uam_ref at = k ? op64(L, UAM_OP_SUB, n, imm(L, 64)) : n;
        uam_ref rest = imm(L, k ? UINT64_C(0x18191A1B1C1D1E1F) : UINT64_C(0x1011121314151617));
        rest = op64(L, UAM_OP_AND, rest, not64(L, op64(L, UAM_OP_LSHR, imm(L, mask), at)));
        h[k] = op64(L, UAM_OP_OR, rest, op64(L, UAM_OP_LSHR, imm(L, bytes), at));
    }
    return (sv){ h[0], h[1] };
}

/* ---- the helpers ---- */

static lift_result helper(sl *L, uint32_t id, spu_insn i)
{
    uam_helper(L->b, &spu_helpers, id, imm(L, spu_pack(i)), NONE, NONE, NONE);
    return LIFT_SEQ;
}

/* ---- memory ----------------------------------------------------------------------- */

/* The quadword at `ea`, whose low 4 bits are ignored, modulo the local store. */
static uam_ref ls_address(sl *L, uam_ref ea)
{
    return op32(L, UAM_OP_AND, ea, imm(L, (L->s->cfg.ls_size - 1) & ~UINT32_C(15)));
}

static uam_ref second_half(sl *L, uam_ref a) { return op32(L, UAM_OP_OR, a, imm(L, 8)); }

static void load(sl *L, unsigned rt, uam_ref ea)
{
    uam_ref a = ls_address(L, ea);
    sv v;
    v.hi = uam_ld(L->b, 64, UAM_ACC_BE, a, NONE);
    v.lo = uam_ld(L->b, 64, UAM_ACC_BE, second_half(L, a), NONE);
    sv_put(L, rt, v);
}

static void store(sl *L, unsigned rt, uam_ref ea)
{
    uam_ref a = ls_address(L, ea);
    sv v = sv_get(L, rt);
    uam_st(L->b, 64, UAM_ACC_BE, a, v.hi, NONE);
    uam_st(L->b, 64, UAM_ACC_BE, second_half(L, a), v.lo, NONE);
}

/* The effective addresses of the d-, x- and a-forms and the instruction-relative one. */
static uam_ref ea_d(sl *L, spu_insn i)
{
    return op32(L, UAM_OP_ADD, preferred(L, i.ra), imm(L, (uint32_t)i.imm * 16u));
}

static uam_ref ea_x(sl *L, spu_insn i)
{
    return op32(L, UAM_OP_ADD, preferred(L, i.ra), preferred(L, i.rb));
}

static uam_ref ea_a(sl *L, spu_insn i) { return imm(L, (uint32_t)i.imm * 4u); }
static uam_ref ea_r(sl *L, spu_insn i) { return imm(L, L->pc + (uint32_t)i.imm * 4u); }

/* ---- branches --------------------------------------------------------------------- */

static uint32_t next_pc(const sl *L) { return spu_pc(L->s, (uint64_t)L->pc + 4); }

/* The D and E bits of an indirect branch, where it is taken (`guard`): interrupts disabled
 * or enabled before the target executes. Both bits are undefined (ISA Table 12-1), and
 * leave things as they are. Before the instruction's PUTs: it is a system register write. */
static void feature_bits(sl *L, spu_insn i, uam_ref guard)
{
    if (i.feature == SPU_F_D || i.feature == SPU_F_E)
        uam_syswr(L->b, 32, SPU_SYS_IE, imm(L, i.feature == SPU_F_E), guard);
}

/* An indirect branch's target: read before the link register, which may be the same, is
 * written. */
static uam_ref target_of(sl *L, unsigned ra)
{
    return op32(L, UAM_OP_AND, preferred(L, ra), imm(L, (L->s->cfg.ls_size - 1) & ~UINT32_C(3)));
}

static lift_result jump(sl *L, uint32_t target)
{
    uam_exit(L->b, NONE, imm(L, spu_pc(L->s, target)), UAM_EXIT_JUMP);
    return LIFT_DONE;
}

/* bisled: where an event is counted, a bisl. The link register is written either way (ISA 7),
 * and D and E are for a branch that is taken. */
static lift_result branch_if_event(sl *L, spu_insn i)
{
    uam_ref t = target_of(L, i.ra);
    uam_ref c = op32(L, UAM_OP_NE, uam_sysrd(L->b, 32, SPU_SYS_EVENT, NONE), imm(L, 0));
    feature_bits(L, i, c);
    sv_put(L, i.rt, sv_preferred(L, next_pc(L)));
    uam_exit(L->b, c, t, UAM_EXIT_CALL);
    return jump(L, next_pc(L));
}

/* A branch through register 0, the ABI's link register, is marked a return. */
static uam_exit_kind indirect_kind(unsigned ra) { return ra == 0 ? UAM_EXIT_RET : UAM_EXIT_JUMP; }

/* brsl, brasl. One whose target is the next instruction only reads the program counter, and
 * is no call. */
static lift_result call(sl *L, unsigned rt, uint32_t target)
{
    target = spu_pc(L->s, target);
    sv_put(L, rt, sv_preferred(L, next_pc(L)));
    uam_exit(L->b, NONE, imm(L, target), target == next_pc(L) ? UAM_EXIT_JUMP : UAM_EXIT_CALL);
    return LIFT_DONE;
}

/* Is RT's preferred slot, or its right halfword (bytes 2 and 3), zero (or not)? */
static uam_ref condition(sl *L, unsigned rt, bool halfword, bool zero)
{
    uam_ref v = preferred(L, rt);
    if (halfword)
        v = op32(L, UAM_OP_AND, v, imm(L, 0xFFFF));
    return op32(L, zero ? UAM_OP_EQ : UAM_OP_NE, v, imm(L, 0));
}

static lift_result branch_if(sl *L, spu_insn i, bool halfword, bool zero)
{
    uam_ref c = condition(L, i.rt, halfword, zero);
    uam_exit(L->b, c, imm(L, spu_pc(L->s, L->pc + (uint32_t)i.imm * 4u)), UAM_EXIT_JUMP);
    return jump(L, next_pc(L));
}

static lift_result branch_indirect_if(sl *L, spu_insn i, bool halfword, bool zero)
{
    uam_ref c = condition(L, i.rt, halfword, zero), t = target_of(L, i.ra);
    feature_bits(L, i, c);
    uam_exit(L->b, c, t, indirect_kind(i.ra));
    return jump(L, next_pc(L));
}

/* ---- stops ------------------------------------------------------------------------ */

static lift_result trap(sl *L, uam_spu_exc cause, uint32_t word, uam_ref guard)
{
    uam_trap(L->b, guard, UAM_TRAP_EXCEPTION, imm(L, cause), imm(L, word));
    return LIFT_DONE;
}

static lift_result stop(sl *L, uint32_t code)
{
    uam_syswr(L->b, 64, SPU_SYS_STOP, imm(L, (uint64_t)next_pc(L) << 32 | code), NONE);
    uam_wait(L->b, imm(L, next_pc(L)));
    return LIFT_DONE;
}

/* ---- channels --------------------------------------------------------------------- */

/*
 * rdch and wrch. One that finds its channel's count 0 has done nothing: the hart waits at the
 * instruction, and executes it again when it wakes (spu_chan.c).
 */
static lift_result channel(sl *L, spu_insn i, uint32_t word)
{
    const spu_access access = spu_channel_access(i.ra, i.op == SPU_OP_wrch);
    if (access == SPU_ACCESS_INVALID)
        return trap(L, UAM_SPU_EXC_CHANNEL, word, NONE);
    uam_ref r = uam_helper(L->b, &spu_helpers, SPU_HELPER_CHANNEL, imm(L, spu_pack(i)), NONE, NONE, NONE);
    if (access == SPU_ACCESS_DONE)
        return LIFT_SEQ;
    trap(L, UAM_SPU_EXC_CHANNEL, word, uam_binop(L->b, UAM_OP_EQ, 64, r, imm(L, UAM_SPU_CHANNEL_INVALID)));
    uam_exit(L->b, uam_binop(L->b, UAM_OP_EQ, 64, r, imm(L, UAM_SPU_CHANNEL_DONE)), imm(L, next_pc(L)),
             UAM_EXIT_JUMP);
    uam_wait(L->b, imm(L, L->pc));
    return LIFT_DONE;
}

static lift_result halt_if(sl *L, uam_ref c)
{
    uam_trap(L->b, c, UAM_TRAP_EXCEPTION, imm(L, UAM_SPU_EXC_HALT), imm(L, 0));
    return LIFT_SEQ;
}

static lift_result invalid(sl *L, uint32_t word)
{
    return trap(L, UAM_SPU_EXC_INVALID, word, NONE);
}

/* ---- the instructions ------------------------------------------------------------- */

static lift_result lift_insn(sl *L, uint32_t word)
{
    const spu_insn i = spu_decode(word);
    const uint32_t uimm = (uint32_t)i.imm;
#define RA sv_get(L, i.ra)
#define RB sv_get(L, i.rb)
#define RT(v) sv_put(L, i.rt, v); return LIFT_SEQ
    switch (i.op) {
    /* memory: load/store (3) */
    case SPU_OP_lqd:   load(L, i.rt, ea_d(L, i)); return LIFT_SEQ;
    case SPU_OP_lqx:   load(L, i.rt, ea_x(L, i)); return LIFT_SEQ;
    case SPU_OP_lqa:   load(L, i.rt, ea_a(L, i)); return LIFT_SEQ;
    case SPU_OP_lqr:   load(L, i.rt, ea_r(L, i)); return LIFT_SEQ;
    case SPU_OP_stqd:  store(L, i.rt, ea_d(L, i)); return LIFT_SEQ;
    case SPU_OP_stqx:  store(L, i.rt, ea_x(L, i)); return LIFT_SEQ;
    case SPU_OP_stqa:  store(L, i.rt, ea_a(L, i)); return LIFT_SEQ;
    case SPU_OP_stqr:  store(L, i.rt, ea_r(L, i)); return LIFT_SEQ;
#define EA_D7 op64(L, UAM_OP_ADD, preferred64(L, i.ra), imm(L, uimm))
#define EA_X  op64(L, UAM_OP_ADD, preferred64(L, i.ra), preferred64(L, i.rb))
    case SPU_OP_cbd:   RT(insertion_control(L, 1, EA_D7));
    case SPU_OP_cbx:   RT(insertion_control(L, 1, EA_X));
    case SPU_OP_chd:   RT(insertion_control(L, 2, EA_D7));
    case SPU_OP_chx:   RT(insertion_control(L, 2, EA_X));
    case SPU_OP_cwd:   RT(insertion_control(L, 4, EA_D7));
    case SPU_OP_cwx:   RT(insertion_control(L, 4, EA_X));
    case SPU_OP_cdd:   RT(insertion_control(L, 8, EA_D7));
    case SPU_OP_cdx:   RT(insertion_control(L, 8, EA_X));
#undef EA_D7
#undef EA_X

    /* constant formation (4) */
    case SPU_OP_ilh:   RT(sv_splat(L, 16, uimm));
    case SPU_OP_ilhu:  RT(sv_splat(L, 32, uimm << 16));
    case SPU_OP_il:    RT(sv_splat(L, 32, uimm));
    case SPU_OP_ila:   RT(sv_splat(L, 32, uimm));
    case SPU_OP_iohl:  RT(sv_bitop(L, UAM_OP_OR, sv_get(L, i.rt), sv_splat(L, 32, uimm & 0xFFFF)));
    case SPU_OP_fsmbi: {   /* bit j of the field, from the left, in every bit of byte j */
        uint64_t h[2] = { 0, 0 };
        for (unsigned j = 0; j < 16; j++)
            if (uimm >> (15 - j) & 1)
                h[j / 8] |= UINT64_C(0xFF) << (56 - 8 * (j % 8));
        RT(((sv){ .hi = imm(L, h[0]), .lo = imm(L, h[1]) }));
    }

    /* integer and logical (5) */
    case SPU_OP_a:     RT(sv_add(L, 32, RA, RB));
    case SPU_OP_ai:    RT(sv_add(L, 32, RA, sv_splat(L, 32, uimm)));
    case SPU_OP_ah:    RT(sv_add(L, 16, RA, RB));
    case SPU_OP_ahi:   RT(sv_add(L, 16, RA, sv_splat(L, 16, uimm)));
    case SPU_OP_sf:    RT(sv_sub(L, 32, RB, RA));   /* RA is subtracted from the other */
    case SPU_OP_sfi:   RT(sv_sub(L, 32, sv_splat(L, 32, uimm), RA));
    case SPU_OP_sfh:   RT(sv_sub(L, 16, RB, RA));
    case SPU_OP_sfhi:  RT(sv_sub(L, 16, sv_splat(L, 16, uimm), RA));
#define RT_IN sv_bitop(L, UAM_OP_AND, sv_get(L, i.rt), sv_splat(L, 32, 1))   /* a carry in */
#define ZERO  sv_splat(L, 32, 0)
#define ONE   sv_splat(L, 32, 1)
    case SPU_OP_addx:  RT(sv_add_carry(L, RA, RB, RT_IN));
    case SPU_OP_sfx:   RT(sv_add_carry(L, sv_not(L, RA), RB, RT_IN));
    case SPU_OP_cg:    RT(sv_carry_out(L, RA, RB, ZERO));
    case SPU_OP_cgx:   RT(sv_carry_out(L, RA, RB, RT_IN));
    case SPU_OP_bg:    RT(sv_carry_out(L, sv_not(L, RA), RB, ONE));   /* 1: no borrow */
    case SPU_OP_bgx:   RT(sv_carry_out(L, sv_not(L, RA), RB, RT_IN));
#undef RT_IN
#undef ZERO
#undef ONE
    case SPU_OP_mpy:   RT(sv_multiply(L, RA, 0, RB, 0, true, WHOLE));
    case SPU_OP_mpyu:  RT(sv_multiply(L, RA, 0, RB, 0, false, WHOLE));
    case SPU_OP_mpyi:  RT(sv_multiply(L, RA, 0, sv_splat(L, 32, uimm), 0, true, WHOLE));
    case SPU_OP_mpyui: RT(sv_multiply(L, RA, 0, sv_splat(L, 32, uimm), 0, false, WHOLE));
    case SPU_OP_mpya:  RT(sv_add(L, 32, sv_multiply(L, RA, 0, RB, 0, true, WHOLE), sv_get(L, i.rc)));
    case SPU_OP_mpyh:  RT(sv_multiply(L, RA, 16, RB, 0, false, UP));
    case SPU_OP_mpys:  RT(sv_multiply(L, RA, 0, RB, 0, true, HIGH));
    case SPU_OP_mpyhh: RT(sv_multiply(L, RA, 16, RB, 16, true, WHOLE));
    case SPU_OP_mpyhhu: RT(sv_multiply(L, RA, 16, RB, 16, false, WHOLE));
    case SPU_OP_mpyhha: RT(sv_add(L, 32, sv_multiply(L, RA, 16, RB, 16, true, WHOLE), sv_get(L, i.rt)));
    case SPU_OP_mpyhhau: RT(sv_add(L, 32, sv_multiply(L, RA, 16, RB, 16, false, WHOLE), sv_get(L, i.rt)));
    case SPU_OP_clz:   { sv a = RA; RT(((sv){ clz_half(L, a.hi), clz_half(L, a.lo) })); }
    case SPU_OP_cntb:  { sv a = RA; RT(((sv){ count_ones_half(L, a.hi), count_ones_half(L, a.lo) })); }
    case SPU_OP_fsmb:  RT(sv_form_mask(L, 8, preferred64(L, i.ra)));
    case SPU_OP_fsmh:  RT(sv_form_mask(L, 16, preferred64(L, i.ra)));
    case SPU_OP_fsm:   RT(sv_form_mask(L, 32, preferred64(L, i.ra)));
    case SPU_OP_gbb:   RT(sv_gather(L, 8, RA));
    case SPU_OP_gbh:   RT(sv_gather(L, 16, RA));
    case SPU_OP_gb:    RT(sv_gather(L, 32, RA));
    case SPU_OP_avgb:  { sv a = RA, b = RB; RT(((sv){ average_half(L, a.hi, b.hi), average_half(L, a.lo, b.lo) })); }
    case SPU_OP_sumb: {   /* RB's sums in the left halfword of each word, RA's in the right one */
        sv a = RA, b = RB;
        a = (sv){ sum_bytes_half(L, a.hi), sum_bytes_half(L, a.lo) };
        b = (sv){ sum_bytes_half(L, b.hi), sum_bytes_half(L, b.lo) };
        RT(sv_bitop(L, UAM_OP_OR, a, sv_bitop(L, UAM_OP_SHL, b, sv_splat(L, 64, 16))));
    }
    case SPU_OP_xsbh:  RT(sv_extend(L, 16, RA));
    case SPU_OP_xshw:  RT(sv_extend(L, 32, RA));
    case SPU_OP_xswd:  RT(sv_extend(L, 64, RA));
    case SPU_OP_and:   RT(sv_bitop(L, UAM_OP_AND, RA, RB));
    case SPU_OP_andc:  RT(sv_bitop(L, UAM_OP_AND, RA, sv_not(L, RB)));
    case SPU_OP_andbi: RT(sv_bitop(L, UAM_OP_AND, RA, sv_splat(L, 8, uimm)));
    case SPU_OP_andhi: RT(sv_bitop(L, UAM_OP_AND, RA, sv_splat(L, 16, uimm)));
    case SPU_OP_andi:  RT(sv_bitop(L, UAM_OP_AND, RA, sv_splat(L, 32, uimm)));
    case SPU_OP_or:    RT(sv_bitop(L, UAM_OP_OR, RA, RB));
    case SPU_OP_orc:   RT(sv_bitop(L, UAM_OP_OR, RA, sv_not(L, RB)));
    case SPU_OP_orbi:  RT(sv_bitop(L, UAM_OP_OR, RA, sv_splat(L, 8, uimm)));
    case SPU_OP_orhi:  RT(sv_bitop(L, UAM_OP_OR, RA, sv_splat(L, 16, uimm)));
    case SPU_OP_ori:   RT(sv_bitop(L, UAM_OP_OR, RA, sv_splat(L, 32, uimm)));
    case SPU_OP_orx: {   /* the four words ORed, in the preferred slot */
        sv a = RA;
        uam_ref d = op64(L, UAM_OP_OR, a.hi, a.lo);
        d = op64(L, UAM_OP_OR, d, op64(L, UAM_OP_SHL, d, imm(L, 32)));
        RT(((sv){ .hi = op64(L, UAM_OP_AND, d, imm(L, UINT64_C(0xFFFFFFFF00000000))), .lo = imm(L, 0) }));
    }
    case SPU_OP_xor:   RT(sv_bitop(L, UAM_OP_XOR, RA, RB));
    case SPU_OP_xorbi: RT(sv_bitop(L, UAM_OP_XOR, RA, sv_splat(L, 8, uimm)));
    case SPU_OP_xorhi: RT(sv_bitop(L, UAM_OP_XOR, RA, sv_splat(L, 16, uimm)));
    case SPU_OP_xori:  RT(sv_bitop(L, UAM_OP_XOR, RA, sv_splat(L, 32, uimm)));
    case SPU_OP_nand:  RT(sv_not(L, sv_bitop(L, UAM_OP_AND, RA, RB)));
    case SPU_OP_nor:   RT(sv_not(L, sv_bitop(L, UAM_OP_OR, RA, RB)));
    case SPU_OP_eqv:   RT(sv_not(L, sv_bitop(L, UAM_OP_XOR, RA, RB)));
    case SPU_OP_selb: {   /* RB where RC has a 1, RA elsewhere */
        sv a = RA, c = sv_get(L, i.rc);
        RT(sv_bitop(L, UAM_OP_XOR, a, sv_bitop(L, UAM_OP_AND, sv_bitop(L, UAM_OP_XOR, a, RB), c)));
    }

    case SPU_OP_absdb: case SPU_OP_shufb:
        return helper(L, SPU_HELPER_DATA, i);

    /* shift and rotate (6). The counts are the low bits of a register or an immediate, those
     * of the right shifts ("rotate and mask") negated first */
#define COUNT(mask)     op64(L, UAM_OP_AND, preferred64(L, i.rb), imm(L, mask))
#define NEG_COUNT(mask) op64(L, UAM_OP_AND, op64(L, UAM_OP_SUB, imm(L, 0), COUNT(mask)), imm(L, mask))
#define BYTES(n)        op64(L, UAM_OP_SHL, n, imm(L, 3))
    case SPU_OP_shlh: case SPU_OP_roth: case SPU_OP_rothm: case SPU_OP_rotmah:
        return helper(L, SPU_HELPER_DATA, i);
    case SPU_OP_shlhi:   RT(sv_shift(L, 16, LEFT, RA, uimm & 31));
    case SPU_OP_shl:     RT(sv_shift_words(L, LEFT, RA, RB));
    case SPU_OP_shli:    RT(sv_shift(L, 32, LEFT, RA, uimm & 63));
    case SPU_OP_rothi:   RT(sv_shift(L, 16, ROTATE, RA, uimm & 15));
    case SPU_OP_rot:     RT(sv_shift_words(L, ROTATE, RA, RB));
    case SPU_OP_roti:    RT(sv_shift(L, 32, ROTATE, RA, uimm & 31));
    case SPU_OP_rothmi:  RT(sv_shift(L, 16, RIGHT, RA, (0 - uimm) & 31));
    case SPU_OP_rotm:    RT(sv_shift_words(L, RIGHT, RA, RB));
    case SPU_OP_rotmi:   RT(sv_shift(L, 32, RIGHT, RA, (0 - uimm) & 63));
    case SPU_OP_rotmahi: RT(sv_shift(L, 16, RIGHT_SIGN, RA, (0 - uimm) & 31));
    case SPU_OP_rotma:   RT(sv_shift_words(L, RIGHT_SIGN, RA, RB));
    case SPU_OP_rotmai:  RT(sv_shift(L, 32, RIGHT_SIGN, RA, (0 - uimm) & 63));

    case SPU_OP_shlqbi:    RT(sv_quad_shift(L, true, RA, COUNT(7)));
    case SPU_OP_shlqbii:   RT(sv_quad_shift(L, true, RA, imm(L, uimm & 7)));
    case SPU_OP_shlqby:    RT(sv_quad_shift(L, true, RA, BYTES(COUNT(31))));
    case SPU_OP_shlqbyi:   RT(sv_quad_shift(L, true, RA, imm(L, (uimm & 31) * 8)));
    case SPU_OP_shlqbybi:  RT(sv_quad_shift(L, true, RA, COUNT(31 * 8)));
    case SPU_OP_rotqbi:    RT(sv_quad_rotate(L, RA, COUNT(7)));
    case SPU_OP_rotqbii:   RT(sv_quad_rotate(L, RA, imm(L, uimm & 7)));
    case SPU_OP_rotqby:    RT(sv_quad_rotate(L, RA, BYTES(COUNT(15))));
    case SPU_OP_rotqbyi:   RT(sv_quad_rotate(L, RA, imm(L, (uimm & 15) * 8)));
    case SPU_OP_rotqbybi:  RT(sv_quad_rotate(L, RA, COUNT(15 * 8)));
    case SPU_OP_rotqmbi:   RT(sv_quad_shift(L, false, RA, NEG_COUNT(7)));
    case SPU_OP_rotqmbii:  RT(sv_quad_shift(L, false, RA, imm(L, (0 - uimm) & 7)));
    case SPU_OP_rotqmby:   RT(sv_quad_shift(L, false, RA, BYTES(NEG_COUNT(31))));
    case SPU_OP_rotqmbyi:  RT(sv_quad_shift(L, false, RA, imm(L, ((0 - uimm) & 31) * 8)));
    case SPU_OP_rotqmbybi: RT(sv_quad_shift(L, false, RA, NEG_COUNT(31 * 8)));
#undef COUNT
#undef NEG_COUNT
#undef BYTES

    /* compares (7) */
    case SPU_OP_ceqb:   RT(sv_equal(L, 8, RA, RB));
    case SPU_OP_ceqbi:  RT(sv_equal(L, 8, RA, sv_splat(L, 8, uimm)));
    case SPU_OP_ceqh:   RT(sv_equal(L, 16, RA, RB));
    case SPU_OP_ceqhi:  RT(sv_equal(L, 16, RA, sv_splat(L, 16, uimm)));
    case SPU_OP_ceq:    RT(sv_compare_words(L, UAM_OP_EQ, RA, RB));
    case SPU_OP_ceqi:   RT(sv_compare_words(L, UAM_OP_EQ, RA, sv_splat(L, 32, uimm)));
    case SPU_OP_cgtb:   RT(sv_greater_s(L, 8, RA, RB));
    case SPU_OP_cgtbi:  RT(sv_greater_s(L, 8, RA, sv_splat(L, 8, uimm)));
    case SPU_OP_cgth:   RT(sv_greater_s(L, 16, RA, RB));
    case SPU_OP_cgthi:  RT(sv_greater_s(L, 16, RA, sv_splat(L, 16, uimm)));
    case SPU_OP_cgt:    RT(sv_compare_words(L, UAM_OP_SLT, RA, RB));
    case SPU_OP_cgti:   RT(sv_compare_words(L, UAM_OP_SLT, RA, sv_splat(L, 32, uimm)));
    case SPU_OP_clgtb:  RT(sv_greater_u(L, 8, RA, RB));
    case SPU_OP_clgtbi: RT(sv_greater_u(L, 8, RA, sv_splat(L, 8, uimm)));
    case SPU_OP_clgth:  RT(sv_greater_u(L, 16, RA, RB));
    case SPU_OP_clgthi: RT(sv_greater_u(L, 16, RA, sv_splat(L, 16, uimm)));
    case SPU_OP_clgt:   RT(sv_compare_words(L, UAM_OP_ULT, RA, RB));
    case SPU_OP_clgti:  RT(sv_compare_words(L, UAM_OP_ULT, RA, sv_splat(L, 32, uimm)));

    /* floating point (9), and the FPSCR, whose write has a false target */
    case SPU_OP_fa: case SPU_OP_fs: case SPU_OP_fm: case SPU_OP_fma: case SPU_OP_fnms: case SPU_OP_fms:
    case SPU_OP_frest: case SPU_OP_frsqest: case SPU_OP_fi:
    case SPU_OP_csflt: case SPU_OP_cflts: case SPU_OP_cuflt: case SPU_OP_cfltu:
    case SPU_OP_fceq: case SPU_OP_fcmeq: case SPU_OP_fcgt: case SPU_OP_fcmgt:
        return helper(L, SPU_HELPER_FP, i);
    case SPU_OP_dfceq: case SPU_OP_dfcmeq: case SPU_OP_dfcgt: case SPU_OP_dfcmgt: case SPU_OP_dftsv:
        if (!(L->s->cfg.options & UAM_SPU_OPT_DFCMP))
            return invalid(L, word);
        /* fall through */
    case SPU_OP_dfa: case SPU_OP_dfs: case SPU_OP_dfm: case SPU_OP_dfma: case SPU_OP_dfms: case SPU_OP_dfnms:
    case SPU_OP_dfnma: case SPU_OP_frds: case SPU_OP_fesd:
        return helper(L, SPU_HELPER_FP64, i);
    case SPU_OP_fscrrd: case SPU_OP_fscrwr: {
        const bool read = i.op == SPU_OP_fscrrd;
        const sv bits = { imm(L, SPU_FPSCR_HI_BITS), imm(L, SPU_FPSCR_LO_BITS) };
        sv_put(L, read ? i.rt : SPU_FPSCR, sv_bitop(L, UAM_OP_AND, sv_get(L, read ? SPU_FPSCR : i.ra), bits));
        return LIFT_SEQ;
    }

    /* halts (7): RT is a false target, never written */
    case SPU_OP_heq:   return halt_if(L, op32(L, UAM_OP_EQ, preferred(L, i.ra), preferred(L, i.rb)));
    case SPU_OP_heqi:  return halt_if(L, op32(L, UAM_OP_EQ, preferred(L, i.ra), imm(L, uimm)));
    case SPU_OP_hgt:   return halt_if(L, op32(L, UAM_OP_SLT, preferred(L, i.rb), preferred(L, i.ra)));
    case SPU_OP_hgti:  return halt_if(L, op32(L, UAM_OP_SLT, imm(L, uimm), preferred(L, i.ra)));
    case SPU_OP_hlgt:  return halt_if(L, op32(L, UAM_OP_ULT, preferred(L, i.rb), preferred(L, i.ra)));
    case SPU_OP_hlgti: return halt_if(L, op32(L, UAM_OP_ULT, imm(L, uimm), preferred(L, i.ra)));

    /* branches (7, 12) */
    case SPU_OP_br:    return jump(L, L->pc + uimm * 4u);
    case SPU_OP_bra:   return jump(L, uimm * 4u);
    case SPU_OP_brsl:  return call(L, i.rt, L->pc + uimm * 4u);
    case SPU_OP_brasl: return call(L, i.rt, uimm * 4u);
    case SPU_OP_brnz:  return branch_if(L, i, false, false);
    case SPU_OP_brz:   return branch_if(L, i, false, true);
    case SPU_OP_brhnz: return branch_if(L, i, true, false);
    case SPU_OP_brhz:  return branch_if(L, i, true, true);
    case SPU_OP_biz:   return branch_indirect_if(L, i, false, true);
    case SPU_OP_binz:  return branch_indirect_if(L, i, false, false);
    case SPU_OP_bihz:  return branch_indirect_if(L, i, true, true);
    case SPU_OP_bihnz: return branch_indirect_if(L, i, true, false);
    case SPU_OP_bi: {
        uam_ref t = target_of(L, i.ra);
        feature_bits(L, i, NONE);
        uam_exit(L->b, NONE, t, indirect_kind(i.ra));
        return LIFT_DONE;
    }
    case SPU_OP_bisl: {
        uam_ref t = target_of(L, i.ra);
        feature_bits(L, i, NONE);
        sv_put(L, i.rt, sv_preferred(L, next_pc(L)));
        uam_exit(L->b, NONE, t, UAM_EXIT_CALL);
        return LIFT_DONE;
    }
    case SPU_OP_bisled: return branch_if_event(L, i);
    case SPU_OP_iret: {   /* what wrch wrote to SRR0 is there at once: sync.c does no more than sync */
        uam_ref t = uam_sysrd(L->b, 32, SPU_SYS_SRR0, NONE);
        feature_bits(L, i, NONE);
        uam_exit(L->b, NONE, t, UAM_EXIT_EXC_RETURN);
        return LIFT_DONE;
    }

    /* hints (8) and no operations (10): nop's RT is a false target */
    case SPU_OP_hbr: case SPU_OP_hbra: case SPU_OP_hbrr: case SPU_OP_nop: case SPU_OP_lnop:
        return LIFT_SEQ;

    /* control (10) */
    case SPU_OP_stop:  return stop(L, uimm);
    case SPU_OP_stopd: return stop(L, UAM_SPU_STOPD_CODE);
    case SPU_OP_sync:  /* and sync.c: a channel's effects are never late here */
        uam_fence(L->b, UAM_FENCE_FULL);
        uam_fence(L->b, UAM_FENCE_INSN);
        return jump(L, next_pc(L));
    case SPU_OP_dsync:
        uam_fence(L->b, UAM_FENCE_FULL);
        return LIFT_SEQ;
    case SPU_OP_rchcnt:
        uam_helper(L->b, &spu_helpers, SPU_HELPER_CHANNEL, imm(L, spu_pack(i)), NONE, NONE, NONE);
        return LIFT_SEQ;
    case SPU_OP_rdch: case SPU_OP_wrch:
        return channel(L, i, word);
    case SPU_OP_mfspr: /* no special-purpose register is defined: zeros */
        RT(sv_splat(L, 32, 0));
    case SPU_OP_mtspr: /* and nothing is done */
        return LIFT_SEQ;

    default:           /* no instruction */
        return invalid(L, word);
    }
#undef RA
#undef RB
#undef RT
}

uam_status spu_lift(uam_lift_ctx *lc)
{
    sl L = { .b = lc->b, .s = spu_st(lc->cpu) };
    uint32_t pc = spu_pc(L.s, lc->pc);

    /* In single-step mode a block is one instruction, and the hart stops behind it where an
     * interrupt would be taken (spu_system.c). */
    const uint32_t max_insns = L.s->stepping ? 1 : lc->max_insns;
    for (uint32_t n = 0; n < max_insns; n++) {
        uint64_t word = 0;
        if (lc->fetch(lc, pc, 4, &word) != UAM_OK) {
            if (n == 0)
                return UAM_ERR_FAULT;
            break;
        }
        uam_imark(lc->b, pc, 4);
        L.pc = pc;
        if (L.s->stepping)
            uam_syswr(lc->b, 32, SPU_SYS_STEP, uam_imm(lc->b, 1), NONE);
        if (lift_insn(&L, (uint32_t)word) == LIFT_DONE)
            return UAM_OK;
        pc = next_pc(&L);
        if (pc == 0)   /* wrapped: the block's code would not be in one piece */
            break;
    }
    uam_exit(lc->b, NONE, uam_imm(lc->b, pc), UAM_EXIT_JUMP);
    return UAM_OK;
}
