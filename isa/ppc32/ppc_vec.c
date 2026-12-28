/*
 * ppc_vec.c - The PowerPC vector facility (AltiVec): the decoding and lifting of its
 * instructions, and its registers as a debugger and the state dump see them.
 *
 * References are to the AltiVec Technology Programming Environments Manual (PEM), Rev. 3.
 *
 * A vector register lies in the register file as a 128-bit little-endian integer, like
 * every other register: the architecture's element 0, the most significant, is at the
 * highest address (ppc.h, ppc_vr_off and ppc_vr_byte).
 *
 * What exists as plain IR on a register's two doublewords: the loads and stores (whole
 * registers, elements, and the unaligned ones some implementations have), lvsl and lvsr,
 * the data-stream touches (no-ops: memory is always coherent and nothing is prefetched),
 * mfvscr and mtvscr, the logical instructions, vsel, the splats; of the integer arithmetic
 * what a few ops a doubleword give with every element in its place: the modulo sums and
 * differences, the averages, the compares for equality, and the shifts of the whole
 * register; and what moves elements by fixed distances: vsldoi, the merges, the modulo
 * packs, the unpacks of signed elements. Nearly all the other integer instructions, vperm
 * among them, are one V operation of the IR each (docs/uam-isa.md section 7.9; the table is in
 * ppc_vec.h). The pixel packs and unpacks, the sums across, vmhaddshs and vmhraddshs, and all
 * the floating-point ones are PPC_HELPER_VEC's (ppc_vec_ops.c, ppc_vec_fp.c).
 *
 * The caller (ppc_lift.c) computes the effective address, at a register's width and, in a
 * 64-bit processor's 32-bit mode, with a zero high half, and takes the vector-unavailable interrupt.
 */
#include "ppc_vec.h"

#define NONE UAM_REF_NONE

#define VD PPC_VD
#define VA PPC_VA
#define VB PPC_VB
#define VC PPC_VC

/* Extended opcodes: of the VX forms (primary opcode 4, 11 bits), of the VA forms
 * (opcode 4, 6 bits), of the X forms (opcode 31, 10 bits). */
enum {
    VX_VSPLTB = 524, VX_VSPLTH = 588, VX_VSPLTW = 652,
    VX_VMRGHB = 12, VX_VMRGHH = 76, VX_VMRGHW = 140, VX_VMRGLB = 268, VX_VMRGLH = 332, VX_VMRGLW = 396,
    VX_VPKUHUM = 14, VX_VPKUWUM = 78,
    VX_VUPKHSB = 526, VX_VUPKHSH = 590, VX_VUPKLSB = 654, VX_VUPKLSH = 718,
    VX_VSPLTISB = 780, VX_VSPLTISH = 844, VX_VSPLTISW = 908,
    VX_VAND = 1028, VX_VANDC = 1092, VX_VOR = 1156, VX_VXOR = 1220, VX_VNOR = 1284,
    VX_MFVSCR = 1540, VX_MTVSCR = 1604,
    VX_VADDUBM = 0, VX_VADDUHM = 64, VX_VADDUWM = 128,
    VX_VSUBUBM = 1024, VX_VSUBUHM = 1088, VX_VSUBUWM = 1152,
    VX_VAVGUB = 1026, VX_VAVGUH = 1090, VX_VAVGUW = 1154,
    VX_VAVGSB = 1282, VX_VAVGSH = 1346, VX_VAVGSW = 1410,
    VX_VCMPEQUB = 6, VX_VCMPEQUH = 70, VX_VCMPEQUW = 134,   /* and with PPC_VXR_RC */
    VX_VSL = 452, VX_VSR = 708, VX_VSLO = 1036, VX_VSRO = 1100,
    VA_VSEL = 42, VA_VSLDOI = 44,
    X_LVSL = 6, X_LVEBX = 7, X_LVSR = 38, X_LVEHX = 39, X_LVEWX = 71, X_LVX = 103,
    X_STVEBX = 135, X_STVEHX = 167, X_STVEWX = 199, X_STVX = 231, X_DST = 342, X_LVXL = 359,
    X_DSTST = 374, X_STVXL = 487, X_DSS = 822,
    /* UAM_PPC_EXTRA_VLX */
    X_LVLX = 519, X_LVRX = 551, X_STVLX = 647, X_STVRX = 679,
    X_LVLXL = 775, X_LVRXL = 807, X_STVLXL = 903, X_STVRXL = 935,
};
#define XO_VX    PPC_XO_VX
#define XO_VA    PPC_XO_VA
#define XO_X(i)  (((i) >> 1) & 0x3FFu)

ppc_vec_form ppc_vec_decode(uint32_t i, unsigned extras)
{
    if ((i >> 26) == 31) {
        switch (XO_X(i)) {
        case X_DST: case X_DSTST: case X_DSS:
            return PPC_VEC_STREAM;
        case X_LVSL: case X_LVSR: case X_LVEBX: case X_LVEHX: case X_LVEWX: case X_LVX: case X_LVXL:
        case X_STVEBX: case X_STVEHX: case X_STVEWX: case X_STVX: case X_STVXL:
            return PPC_VEC_EA;
        case X_LVLX: case X_LVLXL: case X_LVRX: case X_LVRXL:
        case X_STVLX: case X_STVLXL: case X_STVRX: case X_STVRXL:
            return extras & UAM_PPC_EXTRA_VLX ? PPC_VEC_EA : PPC_VEC_NONE;
        default:
            return PPC_VEC_NONE;
        }
    }
#define CASE(xo, ...) case xo:
    if (PPC_IS_VA(i)) {
        switch (XO_VA(i)) {
        case VA_VSEL: case VA_VSLDOI:
        PPC_VEC_V_VA_OPS(CASE)
        PPC_VEC_VA_OPS(CASE)
        PPC_VEC_FLOAT_VA_OPS(CASE)
            return PPC_VEC_REG;
        default:
            return PPC_VEC_NONE;
        }
    }
    switch (XO_VX(i)) {
    case VX_VSPLTB: case VX_VSPLTH: case VX_VSPLTW:
    case VX_VMRGHB: case VX_VMRGHH: case VX_VMRGHW: case VX_VMRGLB: case VX_VMRGLH: case VX_VMRGLW:
    case VX_VPKUHUM: case VX_VPKUWUM:
    case VX_VUPKHSB: case VX_VUPKHSH: case VX_VUPKLSB: case VX_VUPKLSH:
    case VX_VSPLTISB: case VX_VSPLTISH: case VX_VSPLTISW:
    case VX_VAND: case VX_VANDC: case VX_VOR: case VX_VXOR: case VX_VNOR:
    case VX_MFVSCR: case VX_MTVSCR:
    case VX_VADDUBM: case VX_VADDUHM: case VX_VADDUWM:
    case VX_VSUBUBM: case VX_VSUBUHM: case VX_VSUBUWM:
    case VX_VAVGUB: case VX_VAVGUH: case VX_VAVGUW: case VX_VAVGSB: case VX_VAVGSH: case VX_VAVGSW:
    case VX_VCMPEQUB: case VX_VCMPEQUH: case VX_VCMPEQUW:
    case VX_VCMPEQUB | PPC_VXR_RC: case VX_VCMPEQUH | PPC_VXR_RC: case VX_VCMPEQUW | PPC_VXR_RC:
    case VX_VSL: case VX_VSR: case VX_VSLO: case VX_VSRO:
    PPC_VEC_V_OPS(CASE)
    PPC_VEC_V_COMPARE_OPS(CASE)
    PPC_VEC_WIDE_OPS(CASE)
    PPC_VEC_FLOAT_OPS(CASE)
    PPC_VEC_FLOAT_COMPARE_OPS(CASE)
#undef CASE
#define CASE(xo, ...) case (xo) | PPC_VXR_RC:
    PPC_VEC_V_COMPARE_OPS(CASE)
    PPC_VEC_FLOAT_COMPARE_OPS(CASE)
#undef CASE
        return PPC_VEC_REG;
    default:
        return PPC_VEC_NONE;
    }
}

/* ---- lifting ------------------------------------------------------------- */

typedef struct vl {
    uam_builder      *b;
    const ppc_layout *lay;
} vl;

/* A register's doublewords; hi is the architecture's doubleword 0. */
typedef struct v2 { uam_ref hi, lo; } v2;

static uam_ref imm(vl *V, uint64_t v) { return uam_imm(V->b, v); }
static uam_ref op64(vl *V, uam_opcode op, uam_ref a, uam_ref b) { return uam_binop(V->b, op, 64, a, b); }
static uam_ref not64(vl *V, uam_ref a) { return op64(V, UAM_OP_XOR, a, imm(V, ~UINT64_C(0))); }

static v2 vr(vl *V, unsigned n)
{
    const uint32_t off = ppc_vr_off(V->lay, n);
    return (v2){ .hi = uam_get(V->b, 64, off + 8), .lo = uam_get(V->b, 64, off) };
}

static void vr_w(vl *V, unsigned n, v2 v)
{
    const uint32_t off = ppc_vr_off(V->lay, n);
    uam_put(V->b, 64, off + 8, v.hi, NONE);
    uam_put(V->b, 64, off, v.lo, NONE);
}

/* ea with its low bits (those of size - 1) cleared: no vector access is misaligned, the
 * hardware ignores these bits (PEM 3.1.1). */
static uam_ref ea_align(vl *V, uam_ref ea, unsigned size)
{
    const unsigned w = V->lay->reg_bits;
    return uam_binop(V->b, UAM_OP_AND, w, ea, imm(V, uam_mask(w) & ~(uint64_t)(size - 1)));
}

/* EA[60:63], the offset in the quadword, less its low bits (those of size - 1), in 64 bits. */
static uam_ref ea_offset(vl *V, uam_ref ea, unsigned size)
{
    const unsigned w = V->lay->reg_bits;
    uam_ref m = uam_binop(V->b, UAM_OP_AND, w, ea, imm(V, 16 - size));
    if (w == 64)
        return m;
    return uam_ref_is_imm(m) ? m : uam_unop(V->b, UAM_OP_ZEXT, 64, m);
}

/* a by n bits, 0 to 128, as one 128-bit integer. A shift of 64 or more, a negative count
 * among them, gives 0 in the IR, so what crosses into the other doubleword is the OR of a
 * shift by 64 - n one way and one by n - 64 the other, and nothing is tested. less64: n is
 * known to be less than 64. */
static v2 shift128(vl *V, v2 a, uam_ref n, bool left, bool less64)
{
    const uam_opcode with = left ? UAM_OP_SHL : UAM_OP_LSHR, against = left ? UAM_OP_LSHR : UAM_OP_SHL;
    uam_ref from = left ? a.lo : a.hi, to = left ? a.hi : a.lo;
    uam_ref far = op64(V, UAM_OP_OR, op64(V, with, to, n),
                       op64(V, against, from, op64(V, UAM_OP_SUB, imm(V, 64), n)));
    if (!less64)
        far = op64(V, UAM_OP_OR, far, op64(V, with, from, op64(V, UAM_OP_SUB, n, imm(V, 64))));
    uam_ref near = op64(V, with, from, n);
    return left ? (v2){ .hi = far, .lo = near } : (v2){ .hi = near, .lo = far };
}

/* lvx, lvxl, stvx, stvxl: the aligned quadword, as two doublewords. The second lies in the
 * first one's page, and a load writes the register after both. */
static void quad(vl *V, uint32_t i, uam_ref ea, bool store)
{
    uam_ref a = ea_align(V, ea, 16);
    uam_ref a8 = uam_binop(V->b, UAM_OP_OR, V->lay->reg_bits, a, imm(V, 8));
    if (store) {
        v2 v = vr(V, VD(i));
        uam_st(V->b, 64, UAM_ACC_BE, a, v.hi, NONE);
        uam_st(V->b, 64, UAM_ACC_BE, a8, v.lo, NONE);
    } else {
        v2 v;
        v.hi = uam_ld(V->b, 64, UAM_ACC_BE, a, NONE);
        v.lo = uam_ld(V->b, 64, UAM_ACC_BE, a8, NONE);
        vr_w(V, VD(i), v);
    }
}

/* The `size` bytes of v at offset o in memory order, in the low bits: `sh` bits up in the
 * 128-bit integer, so sh - 64 in the high doubleword (element). */
static uam_ref bytes_at(vl *V, v2 v, unsigned size, uam_ref o)
{
    uam_ref sh = op64(V, UAM_OP_SHL, op64(V, UAM_OP_SUB, imm(V, 16 - size), o), imm(V, 3));
    return op64(V, UAM_OP_OR, op64(V, UAM_OP_LSHR, v.hi, op64(V, UAM_OP_SUB, sh, imm(V, 64))),
                op64(V, UAM_OP_LSHR, v.lo, sh));
}

/*
 * lvlx, lvrx, stvlx, stvrx and their forms with a cache hint: the two parts of an unaligned
 * quadword, for eb = EA[60:63]. Left is the 16 - eb bytes from EA to the end of the aligned
 * quadword, in the first elements of the register; right the eb bytes before EA in it, none
 * if eb is 0, in the last elements. A load clears the other elements.
 *
 * A load reads the aligned quadword, as lvx does, and shifts (so its fault is at the aligned
 * address), except lvrx with eb = 0, which accesses nothing. A store writes its bytes alone,
 * another processor's beside them being untouched: by aligned pieces, one of each size that
 * is a bit of their number, the lowest address first.
 */
static void unaligned_load(vl *V, uint32_t i, uam_ref ea, bool right)
{
    uam_ref eb = ea_offset(V, ea, 1), a = ea_align(V, ea, 16);
    uam_ref guard = right ? uam_binop(V->b, UAM_OP_NE, 64, eb, imm(V, 0)) : NONE;
    v2 v;
    v.hi = uam_ld(V->b, 64, UAM_ACC_BE, a, guard);   /* 0 if the guard is */
    v.lo = uam_ld(V->b, 64, UAM_ACC_BE, uam_binop(V->b, UAM_OP_OR, V->lay->reg_bits, a, imm(V, 8)), guard);
    uam_ref n = op64(V, UAM_OP_SHL, right ? op64(V, UAM_OP_SUB, imm(V, 16), eb) : eb, imm(V, 3));
    vr_w(V, VD(i), shift128(V, v, n, !right, false));
}

/* Store the `size` bytes of v at offset o there, if (n & mask) is not 0. */
static void store_piece(vl *V, uam_ref quadword, v2 v, unsigned size, uam_ref o, uam_ref n, unsigned mask)
{
    const unsigned w = V->lay->reg_bits;
    uam_ref at = w == 64 || uam_ref_is_imm(o) ? o : uam_unop(V->b, UAM_OP_TRUNC, w, o);
    uam_ref e = bytes_at(V, v, size, o);
    uam_ref guard = uam_binop(V->b, UAM_OP_NE, 64, op64(V, UAM_OP_AND, n, imm(V, mask)), imm(V, 0));
    uam_st(V->b, 8 * size, UAM_ACC_BE, uam_binop(V->b, UAM_OP_OR, w, quadword, at),
           size == 8 ? e : uam_unop(V->b, UAM_OP_TRUNC, 8 * size, e), guard);
}

static void unaligned_store(vl *V, uint32_t i, uam_ref ea, bool right)
{
    uam_ref eb = ea_offset(V, ea, 1), a = ea_align(V, ea, 16), rest = op64(V, UAM_OP_SUB, imm(V, 16), eb);
    /* the quadword as it will be, where it is written */
    v2 v = shift128(V, vr(V, VD(i)), op64(V, UAM_OP_SHL, right ? rest : eb, imm(V, 3)), right, false);
    if (right) {
        store_piece(V, a, v, 8, imm(V, 0), eb, 8);
        for (unsigned size = 4; size; size /= 2)   /* after the greater pieces */
            store_piece(V, a, v, size, op64(V, UAM_OP_AND, eb, imm(V, 16 - 2 * size)), eb, size);
    } else {
        for (unsigned size = 1; size < 8; size *= 2) {   /* before them */
            uam_ref greater = op64(V, UAM_OP_AND, rest, imm(V, 16 - 2 * size));
            store_piece(V, a, v, size, op64(V, UAM_OP_SUB, imm(V, 16 - size), greater), rest, size);
        }
        store_piece(V, a, v, 8, imm(V, 0), rest, 16);
        store_piece(V, a, v, 8, imm(V, 8), rest, 8 | 16);
    }
}

/*
 * lve*x, stve*x: the element of the register at the address's place in its quadword. As a
 * 128-bit integer the element lies `sh` bits up; in the high doubleword it is sh - 64 bits
 * up. A shift of 64 or more gives 0 in the IR, and sh - 64 is such a count when it is
 * negative, so each doubleword needs one shift and no test. A load leaves the other
 * elements undefined (PEM 6): they are 0 here.
 */
static void element(vl *V, uint32_t i, uam_ref ea, unsigned size, bool store)
{
    const unsigned w = 8 * size;
    uam_ref a = ea_align(V, ea, size);
    if (store) {
        uam_ref e = bytes_at(V, vr(V, VD(i)), size, ea_offset(V, ea, size));
        uam_st(V->b, w, UAM_ACC_BE, a, uam_unop(V->b, UAM_OP_TRUNC, w, e), NONE);
    } else {
        uam_ref sh = op64(V, UAM_OP_SHL, op64(V, UAM_OP_SUB, imm(V, 16 - size), ea_offset(V, ea, size)),
                          imm(V, 3));
        uam_ref shh = op64(V, UAM_OP_SUB, sh, imm(V, 64));
        uam_ref e = uam_unop(V->b, UAM_OP_ZEXT, 64, uam_ld(V->b, w, UAM_ACC_BE, a, NONE));
        vr_w(V, VD(i), (v2){ .hi = op64(V, UAM_OP_SHL, e, shh), .lo = op64(V, UAM_OP_SHL, e, sh) });
    }
}

/* lvsl: the bytes sh, sh + 1, ... sh + 15; lvsr: 16 - sh, ... 31 - sh, sh the address's
 * offset in its quadword. No byte's sum or difference leaves its byte. */
static void shift_control(vl *V, uint32_t i, uam_ref ea, bool right)
{
    const uint64_t ones = UINT64_C(0x0101010101010101);
    const uint64_t hi = UINT64_C(0x0001020304050607), lo = UINT64_C(0x08090A0B0C0D0E0F);
    uam_ref n = op64(V, UAM_OP_MUL, ea_offset(V, ea, 1), imm(V, ones));
    const uam_opcode op = right ? UAM_OP_SUB : UAM_OP_ADD;
    const uint64_t base = right ? 16 * ones : 0;
    vr_w(V, VD(i), (v2){ .hi = op64(V, op, imm(V, hi + base), n), .lo = op64(V, op, imm(V, lo + base), n) });
}

static void vx_logical(vl *V, uint32_t i, uam_opcode op, bool not_b, bool not_r)
{
    v2 a = vr(V, VA(i)), b = vr(V, VB(i)), r;
    if (not_b)
        b = (v2){ not64(V, b.hi), not64(V, b.lo) };
    r = (v2){ op64(V, op, a.hi, b.hi), op64(V, op, a.lo, b.lo) };
    if (not_r)
        r = (v2){ not64(V, r.hi), not64(V, r.lo) };
    vr_w(V, VD(i), r);
}

/* vD = (vA & ~vC) | (vB & vC) */
static void vsel(vl *V, uint32_t i)
{
    v2 a = vr(V, VA(i)), b = vr(V, VB(i)), c = vr(V, VC(i)), r;
    r.hi = op64(V, UAM_OP_OR, op64(V, UAM_OP_AND, a.hi, not64(V, c.hi)), op64(V, UAM_OP_AND, b.hi, c.hi));
    r.lo = op64(V, UAM_OP_OR, op64(V, UAM_OP_AND, a.lo, not64(V, c.lo)), op64(V, UAM_OP_AND, b.lo, c.lo));
    vr_w(V, VD(i), r);
}

static uint64_t each(unsigned w, uint64_t e)   /* e in every element */
{
    uint64_t v = 0;
    for (unsigned k = 0; k < 64; k += w)
        v |= e << k;
    return v;
}

/* vspltisb, vspltish, vspltisw: the 5-bit signed field in every element of w bits. */
static void vsplti(vl *V, uint32_t i, unsigned w)
{
    const uint64_t v = each(w, (uint64_t)uam_sext(VA(i), 5) & uam_mask(w));
    vr_w(V, VD(i), (v2){ imm(V, v), imm(V, v) });
}

/*
 * Elements of w bits side by side in a doubleword. With the top bit of every element taken
 * out of an operand (or, in a minuend, set), no sum carries and no difference borrows into
 * the next element; the top bit, a sum without carry out, is put back with XORs.
 */
static uint64_t tops(unsigned w) { return each(w, UINT64_C(1) << (w - 1)); }

/* vaddu*m: ((a & ~T) + (b & ~T)) ^ ((a ^ b) & T), T the top bits */
static uam_ref add_half(vl *V, unsigned w, uam_ref a, uam_ref b)
{
    uam_ref t = imm(V, tops(w)), nt = imm(V, ~tops(w));
    uam_ref s = op64(V, UAM_OP_ADD, op64(V, UAM_OP_AND, a, nt), op64(V, UAM_OP_AND, b, nt));
    return op64(V, UAM_OP_XOR, s, op64(V, UAM_OP_AND, op64(V, UAM_OP_XOR, a, b), t));
}

/* vsubu*m: ((a | T) - (b & ~T)) ^ (~(a ^ b) & T) */
static uam_ref sub_half(vl *V, unsigned w, uam_ref a, uam_ref b)
{
    uam_ref t = imm(V, tops(w)), nt = imm(V, ~tops(w));
    uam_ref s = op64(V, UAM_OP_SUB, op64(V, UAM_OP_OR, a, t), op64(V, UAM_OP_AND, b, nt));
    return op64(V, UAM_OP_XOR, s, op64(V, UAM_OP_AND, not64(V, op64(V, UAM_OP_XOR, a, b)), t));
}

/* vavgu*: (a + b + 1) >> 1 = (a | b) - ((a ^ b) >> 1), which borrows from no element, since
 * a | b is at least a ^ b in each; the bit shifted out of the element above is cleared. */
static uam_ref avgu_half(vl *V, unsigned w, uam_ref a, uam_ref b)
{
    uam_ref h = op64(V, UAM_OP_AND, op64(V, UAM_OP_LSHR, op64(V, UAM_OP_XOR, a, b), imm(V, 1)), imm(V, ~tops(w)));
    return op64(V, UAM_OP_SUB, op64(V, UAM_OP_OR, a, b), h);
}

/* vavgs*: with the top bits inverted, signed elements are unsigned ones 2^(w-1) higher, and
 * so is their average. */
static uam_ref avgs_half(vl *V, unsigned w, uam_ref a, uam_ref b)
{
    uam_ref t = imm(V, tops(w));
    return op64(V, UAM_OP_XOR, avgu_half(V, w, op64(V, UAM_OP_XOR, a, t), op64(V, UAM_OP_XOR, b, t)), t);
}

/* vcmpequ*: x = a ^ b is 0 in the elements that are equal. ((x & ~T) + ~T) | x has an
 * element's top bit set when x is not 0 there; its complement's top bits t give the mask
 * (t - (t >> (w - 1))) | t. */
static uam_ref cmpeq_half(vl *V, unsigned w, uam_ref a, uam_ref b)
{
    uam_ref nt = imm(V, ~tops(w)), x = op64(V, UAM_OP_XOR, a, b);
    uam_ref n = op64(V, UAM_OP_OR, op64(V, UAM_OP_ADD, op64(V, UAM_OP_AND, x, nt), nt), x);
    uam_ref t = not64(V, op64(V, UAM_OP_OR, n, nt));
    return op64(V, UAM_OP_OR, op64(V, UAM_OP_SUB, t, op64(V, UAM_OP_LSHR, t, imm(V, w - 1))), t);
}

typedef uam_ref half_fn(vl *V, unsigned w, uam_ref a, uam_ref b);

static v2 vx_halves(vl *V, uint32_t i, half_fn *f, unsigned w)
{
    v2 a = vr(V, VA(i)), b = vr(V, VB(i));
    v2 r = { .hi = f(V, w, a.hi, b.hi), .lo = f(V, w, a.lo, b.lo) };
    vr_w(V, VD(i), r);
    return r;
}

static void vcmpequ(vl *V, uint32_t i, unsigned w)
{
    v2 r = vx_halves(V, i, cmpeq_half, w);
    if (!(XO_VX(i) & PPC_VXR_RC))
        return;
    /* CR6: all elements equal, 0, none equal, 0 */
    uam_ref all = uam_binop(V->b, UAM_OP_EQ, 64, op64(V, UAM_OP_AND, r.hi, r.lo), imm(V, ~UINT64_C(0)));
    uam_ref none = uam_binop(V->b, UAM_OP_EQ, 64, op64(V, UAM_OP_OR, r.hi, r.lo), imm(V, 0));
    uam_ref cr = uam_select(V->b, 8, all, imm(V, CR_LT), uam_select(V->b, 8, none, imm(V, CR_EQ), imm(V, 0)));
    uam_put(V->b, 8, ppc_cr_off(V->lay, 6), cr, NONE);
}

/*
 * vsl, vsr (by 0 to 7 bits) and vslo, vsro (by 0 to 15 bytes): vA as one 128-bit integer,
 * by n = `count` bits of vB's last byte. For vsl and vsr the architecture wants the same
 * three low bits in every byte of vB and leaves vD undefined otherwise (PEM 6, vsl); here
 * the last byte's always count.
 */
static void vshift(vl *V, uint32_t i, bool left, unsigned count)
{
    uam_ref n = op64(V, UAM_OP_AND, uam_get(V->b, 64, ppc_vr_off(V->lay, VB(i))), imm(V, count));
    vr_w(V, VD(i), shift128(V, vr(V, VA(i)), n, left, count < 64));
}

/* ---- elements moved by fixed distances ---- */

/* vsldoi: 16 bytes from byte `n` of vA and vB together. (Bit 21, 0 in the form, is ignored.) */
static void vsldoi(vl *V, uint32_t i)
{
    const unsigned n = VC(i) & 15u, k = n / 8, sh = 8 * (n % 8);
    const v2 a = vr(V, VA(i)), b = vr(V, VB(i));
    const uam_ref d[4] = { a.hi, a.lo, b.hi, b.lo };
    uam_ref r[2];
    for (unsigned h = 0; h < 2; h++)
        r[h] = sh ? op64(V, UAM_OP_OR, op64(V, UAM_OP_SHL, d[k + h], imm(V, sh)),
                         op64(V, UAM_OP_LSHR, d[k + h + 1], imm(V, 64 - sh)))
                  : d[k + h];
    vr_w(V, VD(i), (v2){ r[0], r[1] });
}

/* vspltb, vsplth, vspltw: element UIMM of vB (its bits beyond the last element's number are
 * ignored) in every element. */
static void vsplt(vl *V, uint32_t i, unsigned w)
{
    const unsigned at = (VA(i) * w) % 128;
    uam_ref h = uam_get(V->b, 64, ppc_vr_off(V->lay, VB(i)) + (at < 64 ? 8 : 0));
    uam_ref e = op64(V, UAM_OP_AND, op64(V, UAM_OP_LSHR, h, imm(V, 64 - w - at % 64)), imm(V, uam_mask(w)));
    e = op64(V, UAM_OP_MUL, e, imm(V, each(w, 1)));
    vr_w(V, VD(i), (v2){ e, e });
}

/* The high (low = false) or low word of x, its elements of w bits moved apart: each in the
 * low half of 2w bits, zeros in the high one. */
static uam_ref spread(vl *V, unsigned w, uam_ref x, bool low)
{
    x = low ? op64(V, UAM_OP_AND, x, imm(V, uam_mask(32))) : op64(V, UAM_OP_LSHR, x, imm(V, 32));
    for (unsigned s = 16; s >= w; s /= 2)
        x = op64(V, UAM_OP_AND, op64(V, UAM_OP_OR, x, op64(V, UAM_OP_SHL, x, imm(V, s))),
                 imm(V, each(2 * s, uam_mask(s))));
    return x;
}

/* The other way: the low halves of x's elements of 2w bits side by side in the low word. */
static uam_ref squeeze(vl *V, unsigned w, uam_ref x)
{
    x = op64(V, UAM_OP_AND, x, imm(V, each(2 * w, uam_mask(w))));
    for (unsigned s = w; s < 32; s *= 2)
        x = op64(V, UAM_OP_AND, op64(V, UAM_OP_OR, x, op64(V, UAM_OP_LSHR, x, imm(V, s))),
                 imm(V, each(4 * s, uam_mask(2 * s))));
    return x;
}

/* vmrgh*, vmrgl*: the elements of one doubleword of vA and of vB in turn. */
static void vmrg(vl *V, uint32_t i, unsigned w, bool low)
{
    const v2 a = vr(V, VA(i)), b = vr(V, VB(i));
    const uam_ref x = low ? a.lo : a.hi, y = low ? b.lo : b.hi;
    uam_ref r[2];
    for (unsigned h = 0; h < 2; h++)
        r[h] = op64(V, UAM_OP_OR, op64(V, UAM_OP_SHL, spread(V, w, x, h), imm(V, w)), spread(V, w, y, h));
    vr_w(V, VD(i), (v2){ r[0], r[1] });
}

/* vpkuhum, vpkuwum: the low halves of vA's elements of 2w bits, then of vB's. */
static void vpkum(vl *V, uint32_t i, unsigned w)
{
    const v2 a = vr(V, VA(i)), b = vr(V, VB(i));
    const v2 r = {
        .hi = op64(V, UAM_OP_OR, op64(V, UAM_OP_SHL, squeeze(V, w, a.hi), imm(V, 32)), squeeze(V, w, a.lo)),
        .lo = op64(V, UAM_OP_OR, op64(V, UAM_OP_SHL, squeeze(V, w, b.hi), imm(V, 32)), squeeze(V, w, b.lo)),
    };
    vr_w(V, VD(i), r);
}

/* vupkhs*, vupkls*: the elements of one doubleword of vB sign-extended to 2w bits. With s
 * the sign bits, (s << (w + 1)) - (s << 1) is ones in the high half of each negative one. */
static void vupks(vl *V, uint32_t i, unsigned w, bool low)
{
    uam_ref x = uam_get(V->b, 64, ppc_vr_off(V->lay, VB(i)) + (low ? 0 : 8)), r[2];
    for (unsigned h = 0; h < 2; h++) {
        uam_ref e = spread(V, w, x, h);
        uam_ref s = op64(V, UAM_OP_AND, e, imm(V, each(2 * w, UINT64_C(1) << (w - 1))));
        r[h] = op64(V, UAM_OP_OR, e, op64(V, UAM_OP_SUB, op64(V, UAM_OP_SHL, s, imm(V, w + 1)),
                                          op64(V, UAM_OP_SHL, s, imm(V, 1))));
    }
    vr_w(V, VD(i), (v2){ r[0], r[1] });
}

/* An instruction that is one V operation: n registers are read, vA, vB and vC in this order.
 * A limited element sets VSCR[SAT], which stays set; a compare with the record bit gives CR6:
 * all elements true, 0, none true, 0. */
_Static_assert(UAM_V_SATURATED == PPC_VSCR_SAT, "the summary is VSCR's bit");
_Static_assert(CR_LT == UAM_V_ALL << 3 && CR_EQ == UAM_V_NONE, "the summary is CR6's bits");
static void vop(vl *V, uint32_t i, uam_vop_op op, unsigned w, unsigned n_imm, unsigned n, bool record)
{
    const ppc_layout *l = V->lay;
    const bool sat = uam_vopinfo_table[op].summary == 1 && (op != UAM_V_MSUM || (n_imm & UAM_V_SATURATE));
    uam_ref s = uam_vop(V->b, op, w, n_imm, ppc_vr_off(l, VD(i)), ppc_vr_off(l, VA(i)), ppc_vr_off(l, VB(i)),
                        n > 2 ? ppc_vr_off(l, VC(i)) : 0, sat || record);
    if (sat) {
        uam_put(V->b, 32, l->vscr, uam_binop(V->b, UAM_OP_OR, 32, uam_get(V->b, 32, l->vscr), s), NONE);
    } else if (record) {
        uam_ref all = uam_binop(V->b, UAM_OP_AND, 32, uam_binop(V->b, UAM_OP_SHL, 32, s, imm(V, 3)), imm(V, CR_LT));
        uam_ref cr = uam_binop(V->b, UAM_OP_OR, 32, all, uam_binop(V->b, UAM_OP_AND, 32, s, imm(V, CR_EQ)));
        uam_put(V->b, 8, ppc_cr_off(l, 6), uam_unop(V->b, UAM_OP_TRUNC, 8, cr), NONE);
    }
}

void ppc_vec_lift(uam_builder *b, const ppc_layout *lay, const uam_helper_table *helpers, uint32_t i,
                  uam_ref ea)
{
    vl L = { b, lay }, *V = &L;
    if ((i >> 26) == 31) {
        switch (XO_X(i)) {
        case X_LVSL:   shift_control(V, i, ea, false); break;
        case X_LVSR:   shift_control(V, i, ea, true); break;
        case X_LVEBX:  element(V, i, ea, 1, false); break;
        case X_LVEHX:  element(V, i, ea, 2, false); break;
        case X_LVEWX:  element(V, i, ea, 4, false); break;
        case X_LVX: case X_LVXL: quad(V, i, ea, false); break;   /* lvxl: a cache hint more */
        case X_STVEBX: element(V, i, ea, 1, true); break;
        case X_STVEHX: element(V, i, ea, 2, true); break;
        case X_STVEWX: element(V, i, ea, 4, true); break;
        case X_STVX: case X_STVXL: quad(V, i, ea, true); break;
        case X_LVLX: case X_LVLXL: unaligned_load(V, i, ea, false); break;
        case X_LVRX: case X_LVRXL: unaligned_load(V, i, ea, true); break;
        case X_STVLX: case X_STVLXL: unaligned_store(V, i, ea, false); break;
        case X_STVRX: case X_STVRXL: unaligned_store(V, i, ea, true); break;
        default: break;   /* the streams: nothing */
        }
        return;
    }
    /* a VA form's field for vC lies in the VX forms' opcode */
    switch (PPC_IS_VA(i) ? XO_VA(i) : XO_VX(i)) {
    case VA_VSEL:   vsel(V, i); break;
    case VA_VSLDOI: vsldoi(V, i); break;
    case VX_VSPLTB: vsplt(V, i, 8); break;
    case VX_VSPLTH: vsplt(V, i, 16); break;
    case VX_VSPLTW: vsplt(V, i, 32); break;
    case VX_VMRGHB: vmrg(V, i, 8, false); break;
    case VX_VMRGHH: vmrg(V, i, 16, false); break;
    case VX_VMRGHW: vmrg(V, i, 32, false); break;
    case VX_VMRGLB: vmrg(V, i, 8, true); break;
    case VX_VMRGLH: vmrg(V, i, 16, true); break;
    case VX_VMRGLW: vmrg(V, i, 32, true); break;
    case VX_VPKUHUM: vpkum(V, i, 8); break;
    case VX_VPKUWUM: vpkum(V, i, 16); break;
    case VX_VUPKHSB: vupks(V, i, 8, false); break;
    case VX_VUPKHSH: vupks(V, i, 16, false); break;
    case VX_VUPKLSB: vupks(V, i, 8, true); break;
    case VX_VUPKLSH: vupks(V, i, 16, true); break;
    case VX_VSPLTISB: vsplti(V, i, 8); break;
    case VX_VSPLTISH: vsplti(V, i, 16); break;
    case VX_VSPLTISW: vsplti(V, i, 32); break;
    case VX_VAND:  vx_logical(V, i, UAM_OP_AND, false, false); break;
    case VX_VANDC: vx_logical(V, i, UAM_OP_AND, true, false); break;
    case VX_VOR:   vx_logical(V, i, UAM_OP_OR, false, false); break;
    case VX_VXOR:  vx_logical(V, i, UAM_OP_XOR, false, false); break;
    case VX_VNOR:  vx_logical(V, i, UAM_OP_OR, false, true); break;
    case VX_MFVSCR: /* right-justified, the rest 0 */
        vr_w(V, VD(i), (v2){ imm(V, 0), uam_unop(b, UAM_OP_ZEXT, 64, uam_get(b, 32, lay->vscr)) });
        break;
    case VX_MTVSCR: /* the reserved bits read back as 0 */
        uam_put(b, 32, lay->vscr, uam_binop(b, UAM_OP_AND, 32, uam_get(b, 32, ppc_vr_off(lay, VB(i))),
                                            imm(V, PPC_VSCR_MASK)), NONE);
        break;
    case VX_VADDUBM: vx_halves(V, i, add_half, 8); break;
    case VX_VADDUHM: vx_halves(V, i, add_half, 16); break;
    case VX_VADDUWM: vx_halves(V, i, add_half, 32); break;
    case VX_VSUBUBM: vx_halves(V, i, sub_half, 8); break;
    case VX_VSUBUHM: vx_halves(V, i, sub_half, 16); break;
    case VX_VSUBUWM: vx_halves(V, i, sub_half, 32); break;
    case VX_VAVGUB: vx_halves(V, i, avgu_half, 8); break;
    case VX_VAVGUH: vx_halves(V, i, avgu_half, 16); break;
    case VX_VAVGUW: vx_halves(V, i, avgu_half, 32); break;
    case VX_VAVGSB: vx_halves(V, i, avgs_half, 8); break;
    case VX_VAVGSH: vx_halves(V, i, avgs_half, 16); break;
    case VX_VAVGSW: vx_halves(V, i, avgs_half, 32); break;
    case VX_VCMPEQUB: case VX_VCMPEQUB | PPC_VXR_RC: vcmpequ(V, i, 8); break;
    case VX_VCMPEQUH: case VX_VCMPEQUH | PPC_VXR_RC: vcmpequ(V, i, 16); break;
    case VX_VCMPEQUW: case VX_VCMPEQUW | PPC_VXR_RC: vcmpequ(V, i, 32); break;
    case VX_VSL:  vshift(V, i, true, 7); break;
    case VX_VSR:  vshift(V, i, false, 7); break;
    case VX_VSLO: vshift(V, i, true, 0x78); break;
    case VX_VSRO: vshift(V, i, false, 0x78); break;
#define CASE(xo, op, w, m) case xo: vop(V, i, UAM_V_##op, w, m, 2, false); break;
    PPC_VEC_V_OPS(CASE)
#undef CASE
#define CASE(xo, op, w, m) \
    case xo: case (xo) | PPC_VXR_RC: vop(V, i, UAM_V_##op, w, m, 2, XO_VX(i) & PPC_VXR_RC); break;
    PPC_VEC_V_COMPARE_OPS(CASE)
#undef CASE
#define CASE(xo, op, w, m) case xo: vop(V, i, UAM_V_##op, w, m, 3, false); break;
    PPC_VEC_V_VA_OPS(CASE)
#undef CASE
    default:   /* ppc_vec_decode lets nothing else through */
        uam_helper(b, helpers, PPC_HELPER_VEC, imm(V, i), NONE, NONE, NONE);
        break;
    }
}

/* ---- the registers seen from outside --------------------------------------- */

void ppc_vec_dump(uam_cpu *cpu, FILE *out)
{
    const ppc_layout *l = ppc_st(cpu)->lay;
    for (unsigned i = 0; i < 32; i++)
        fprintf(out, "v%-2u=%016llx%016llx%s", i,
                (unsigned long long)uam_cpu_reg_read(cpu, ppc_vr_off(l, i) + 8, 64),
                (unsigned long long)uam_cpu_reg_read(cpu, ppc_vr_off(l, i), 64), i % 2 ? "\n" : "  ");
    fprintf(out, "vscr=%08llx vrsave=%08llx\n", (unsigned long long)uam_cpu_reg_read(cpu, l->vscr, 32),
            (unsigned long long)uam_cpu_reg_read(cpu, l->vrsave, 32));
}

/* gdb: the 71 registers of the view without the facility (ppc_system.c), then feature
 * power.altivec: vr0-vr31 (71-102), vscr (103), vrsave (104). A register without a number
 * follows the one before it. The 64-bit descriptor's view has them whether its model has the
 * facility or not, as its register file does: a view is the descriptor's (uam_isa.gdb), one for
 * all the harts a stub serves, whose models may differ, and MIPS shows its FPU registers in the
 * same way. Without the facility they are plain storage no instruction reaches. */
#define NVR0   PPC_GDB_NREGS
#define NVSCR  (NVR0 + 32)
#define NVSAVE (NVR0 + 33)
#define NREGS  (NVR0 + 34)

#define R(n, bits) "<reg name=\"r" #n "\" bitsize=\"" bits "\" type=\"uint" bits "\"/>"
#define F(n) "<reg name=\"f" #n "\" bitsize=\"64\" type=\"ieee_double\"/>"
#define V(n) "<reg name=\"vr" #n "\" bitsize=\"128\" type=\"vec128\"/>"
#define R8(b, n0, n1, n2, n3, n4, n5, n6, n7) \
    R(n0, b) R(n1, b) R(n2, b) R(n3, b) R(n4, b) R(n5, b) R(n6, b) R(n7, b)
#define ALL32(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) \
    X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)
/* arch: gdb's name; bits: the width of r0-r31, pc, msr, lr and ctr */
#define TARGET_XML(arch, bits) \
    "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\">" \
    "<target><architecture>" arch "</architecture>" \
    "<feature name=\"org.gnu.gdb.power.core\">" \
    R8(bits, 0, 1, 2, 3, 4, 5, 6, 7) R8(bits, 8, 9, 10, 11, 12, 13, 14, 15) \
    R8(bits, 16, 17, 18, 19, 20, 21, 22, 23) R8(bits, 24, 25, 26, 27, 28, 29, 30, 31) \
    "<reg name=\"pc\" bitsize=\"" bits "\" type=\"code_ptr\" regnum=\"64\"/>" \
    "<reg name=\"msr\" bitsize=\"" bits "\" type=\"uint" bits "\"/>" \
    "<reg name=\"cr\" bitsize=\"32\" type=\"uint32\"/>" \
    "<reg name=\"lr\" bitsize=\"" bits "\" type=\"code_ptr\"/>" \
    "<reg name=\"ctr\" bitsize=\"" bits "\" type=\"uint" bits "\"/>" \
    "<reg name=\"xer\" bitsize=\"32\" type=\"uint32\"/>" \
    "</feature><feature name=\"org.gnu.gdb.power.fpu\">" \
    "<reg name=\"f0\" bitsize=\"64\" type=\"ieee_double\" regnum=\"32\"/>" \
    F(1) F(2) F(3) F(4) F(5) F(6) F(7) F(8) F(9) F(10) F(11) F(12) F(13) F(14) F(15) F(16) \
    F(17) F(18) F(19) F(20) F(21) F(22) F(23) F(24) F(25) F(26) F(27) F(28) F(29) F(30) F(31) \
    "<reg name=\"fpscr\" bitsize=\"32\" group=\"float\" regnum=\"70\"/>" \
    "</feature><feature name=\"org.gnu.gdb.power.altivec\">" \
    "<vector id=\"v4f\" type=\"ieee_single\" count=\"4\"/>" \
    "<vector id=\"v4i32\" type=\"int32\" count=\"4\"/>" \
    "<vector id=\"v8i16\" type=\"int16\" count=\"8\"/>" \
    "<vector id=\"v16i8\" type=\"int8\" count=\"16\"/>" \
    "<union id=\"vec128\">" \
    "<field name=\"uint128\" type=\"uint128\"/><field name=\"v4_float\" type=\"v4f\"/>" \
    "<field name=\"v4_int32\" type=\"v4i32\"/><field name=\"v8_int16\" type=\"v8i16\"/>" \
    "<field name=\"v16_int8\" type=\"v16i8\"/></union>" ALL32(V) \
    "<reg name=\"vscr\" bitsize=\"32\" type=\"int\" group=\"vector\"/>" \
    "<reg name=\"vrsave\" bitsize=\"32\" type=\"int\" group=\"vector\"/>" \
    "</feature></target>"
static const char target_xml[] = TARGET_XML("powerpc:common", "32");
static const char target_xml64[] = TARGET_XML("powerpc:common64", "64");

#define S8(n) n, n, n, n, n, n, n, n
#define S32(n) S8(n), S8(n), S8(n), S8(n)
static const uint8_t reg_sizes[NREGS] = {
    S32(4), S32(8), 4, 4, 4, 4, 4, 4, 4, S32(16), 4, 4,
};
static const uint8_t reg_sizes64[NREGS] = {
    S32(8), S32(8), 8, 8, 4, 8, 8, 4, 4, S32(16), 4, 4,
};

static bool gdb_read(uam_cpu *cpu, unsigned n, uint64_t *v)
{
    const ppc_layout *l = ppc_st(cpu)->lay;
    if (n < NVR0)         return ppc_gdb_read(cpu, n, v);
    else if (n == NVSCR)  *v = uam_cpu_reg_read(cpu, l->vscr, 32);
    else if (n == NVSAVE) *v = uam_cpu_reg_read(cpu, l->vrsave, 32);
    else return false;
    return true;
}

static bool gdb_write(uam_cpu *cpu, unsigned n, uint64_t v)
{
    const ppc_layout *l = ppc_st(cpu)->lay;
    if (n < NVR0)         return ppc_gdb_write(cpu, n, v);
    else if (n == NVSCR)  uam_cpu_reg_write(cpu, l->vscr, 32, v & PPC_VSCR_MASK);
    else if (n == NVSAVE) uam_cpu_reg_write(cpu, l->vrsave, 32, v);
    else return false;
    return true;
}

/* A vector register in target order: byte element 0 first. */
static bool gdb_read_wide(uam_cpu *cpu, unsigned n, uint8_t *buf)
{
    if (n < NVR0 || n >= NVSCR)
        return false;
    for (unsigned k = 0; k < 16; k++)
        buf[k] = (uint8_t)uam_cpu_reg_read(cpu, ppc_vr_byte(ppc_st(cpu)->lay, n - NVR0, k), 8);
    return true;
}

static bool gdb_write_wide(uam_cpu *cpu, unsigned n, const uint8_t *buf)
{
    if (n < NVR0 || n >= NVSCR)
        return false;
    for (unsigned k = 0; k < 16; k++)
        uam_cpu_reg_write(cpu, ppc_vr_byte(ppc_st(cpu)->lay, n - NVR0, k), 8, buf[k]);
    return true;
}

/* bytes: a GPR's */
#define VIEW(xml, bytes, sizes) { \
    .target_xml = xml, .n_regs = NREGS, .reg_bytes = bytes, .read_reg = gdb_read, .write_reg = gdb_write, \
    .reg_sizes = sizes, .read_wide = gdb_read_wide, .write_wide = gdb_write_wide }
const uam_gdb_arch ppc_vec_gdb = VIEW(target_xml, 4, reg_sizes);
const uam_gdb_arch ppc64_vec_gdb = VIEW(target_xml64, 8, reg_sizes64);
