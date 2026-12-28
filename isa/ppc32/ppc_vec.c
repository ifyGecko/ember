/*
 * ppc_vec.c - The PowerPC vector facility (AltiVec): the decoding and lifting of its
 * instructions, and its registers as a debugger and the state dump see them.
 *
 * References are to the AltiVec Technology Programming Environments Manual (PEM), Rev. 3.
 *
 * A vector register lies in the register file as a 128-bit little-endian integer, like
 * every other register: the architecture's element 0, the most significant, is at the
 * highest address (ppc.h, ppc_vr_off and ppc_vr_byte). Every form here is plain IR on its
 * two doublewords: no helper, and no op the optimiser or the JIT do not know as an access
 * of the register file.
 *
 * What exists: the loads and stores (whole registers, elements), lvsl and lvsr, the
 * data-stream touches (no-ops: memory is always coherent and nothing is prefetched),
 * mfvscr and mtvscr, the logical instructions, vsel and vspltis*. The other vector
 * instructions are illegal.
 *
 * The caller (ppc_lift.c) computes the effective address, so its width is the hart's, and
 * takes the vector-unavailable interrupt.
 */
#include "ppc.h"

#define NONE UAM_REF_NONE

#define VD(i) (((i) >> 21) & 31u)   /* also vS */
#define VA(i) (((i) >> 16) & 31u)
#define VB(i) (((i) >> 11) & 31u)
#define VC(i) (((i) >> 6) & 31u)

/* Extended opcodes: of the VX forms (primary opcode 4, 11 bits), of the VA forms
 * (opcode 4, 6 bits), of the X forms (opcode 31, 10 bits). */
enum {
    VX_VSPLTISB = 780, VX_VSPLTISH = 844, VX_VSPLTISW = 908,
    VX_VAND = 1028, VX_VANDC = 1092, VX_VOR = 1156, VX_VXOR = 1220, VX_VNOR = 1284,
    VX_MFVSCR = 1540, VX_MTVSCR = 1604,
    VA_VSEL = 42,
    X_LVSL = 6, X_LVEBX = 7, X_LVSR = 38, X_LVEHX = 39, X_LVEWX = 71, X_LVX = 103,
    X_STVEBX = 135, X_STVEHX = 167, X_STVEWX = 199, X_STVX = 231, X_DST = 342, X_LVXL = 359,
    X_DSTST = 374, X_STVXL = 487, X_DSS = 822,
};
#define XO_VX(i) ((i) & 0x7FFu)
#define XO_VA(i) ((i) & 0x3Fu)
#define XO_X(i)  (((i) >> 1) & 0x3FFu)

ppc_vec_form ppc_vec_decode(uint32_t i)
{
    if ((i >> 26) == 31) {
        switch (XO_X(i)) {
        case X_DST: case X_DSTST: case X_DSS:
            return PPC_VEC_STREAM;
        case X_LVSL: case X_LVSR: case X_LVEBX: case X_LVEHX: case X_LVEWX: case X_LVX: case X_LVXL:
        case X_STVEBX: case X_STVEHX: case X_STVEWX: case X_STVX: case X_STVXL:
            return PPC_VEC_EA;
        default:
            return PPC_VEC_NONE;
        }
    }
    if (XO_VA(i) == VA_VSEL)
        return PPC_VEC_REG;
    switch (XO_VX(i)) {
    case VX_VSPLTISB: case VX_VSPLTISH: case VX_VSPLTISW:
    case VX_VAND: case VX_VANDC: case VX_VOR: case VX_VXOR: case VX_VNOR:
    case VX_MFVSCR: case VX_MTVSCR:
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
    uam_ref sh = op64(V, UAM_OP_SHL, op64(V, UAM_OP_SUB, imm(V, 16 - size), ea_offset(V, ea, size)),
                      imm(V, 3));
    uam_ref shh = op64(V, UAM_OP_SUB, sh, imm(V, 64));
    if (store) {
        v2 v = vr(V, VD(i));
        uam_ref e = op64(V, UAM_OP_OR, op64(V, UAM_OP_LSHR, v.hi, shh), op64(V, UAM_OP_LSHR, v.lo, sh));
        uam_st(V->b, w, UAM_ACC_BE, a, uam_unop(V->b, UAM_OP_TRUNC, w, e), NONE);
    } else {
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

/* vspltisb, vspltish, vspltisw: the 5-bit signed field in every element of w bits. */
static void vsplti(vl *V, uint32_t i, unsigned w)
{
    const uint64_t e = (uint64_t)uam_sext(VA(i), 5) & uam_mask(w);
    uint64_t v = 0;
    for (unsigned k = 0; k < 64; k += w)
        v |= e << k;
    vr_w(V, VD(i), (v2){ imm(V, v), imm(V, v) });
}

void ppc_vec_lift(uam_builder *b, const ppc_layout *lay, uint32_t i, uam_ref ea)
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
        default: break;   /* the streams: nothing */
        }
        return;
    }
    if (XO_VA(i) == VA_VSEL) {
        vsel(V, i);
        return;
    }
    switch (XO_VX(i)) {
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
    default:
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

/* gdb: the 71 registers of the 32-bit view (ppc_system.c), then feature power.altivec:
 * vr0-vr31 (71-102), vscr (103), vrsave (104). A register without a number follows the one
 * before it. */
#define NVR0   PPC_GDB_NREGS
#define NVSCR  (NVR0 + 32)
#define NVSAVE (NVR0 + 33)
#define NREGS  (NVR0 + 34)

#define R(n) "<reg name=\"r" #n "\" bitsize=\"32\" type=\"uint32\"/>"
#define F(n) "<reg name=\"f" #n "\" bitsize=\"64\" type=\"ieee_double\"/>"
#define V(n) "<reg name=\"vr" #n "\" bitsize=\"128\" type=\"vec128\"/>"
#define ALL32(X) X(0) X(1) X(2) X(3) X(4) X(5) X(6) X(7) X(8) X(9) X(10) X(11) X(12) X(13) X(14) X(15) \
    X(16) X(17) X(18) X(19) X(20) X(21) X(22) X(23) X(24) X(25) X(26) X(27) X(28) X(29) X(30) X(31)
static const char target_xml[] =
    "<?xml version=\"1.0\"?><!DOCTYPE target SYSTEM \"gdb-target.dtd\">"
    "<target><architecture>powerpc:common</architecture>"
    "<feature name=\"org.gnu.gdb.power.core\">" ALL32(R)
    "<reg name=\"pc\" bitsize=\"32\" type=\"code_ptr\" regnum=\"64\"/>"
    "<reg name=\"msr\" bitsize=\"32\" type=\"uint32\"/>"
    "<reg name=\"cr\" bitsize=\"32\" type=\"uint32\"/>"
    "<reg name=\"lr\" bitsize=\"32\" type=\"code_ptr\"/>"
    "<reg name=\"ctr\" bitsize=\"32\" type=\"uint32\"/>"
    "<reg name=\"xer\" bitsize=\"32\" type=\"uint32\"/>"
    "</feature><feature name=\"org.gnu.gdb.power.fpu\">"
    "<reg name=\"f0\" bitsize=\"64\" type=\"ieee_double\" regnum=\"32\"/>"
    F(1) F(2) F(3) F(4) F(5) F(6) F(7) F(8) F(9) F(10) F(11) F(12) F(13) F(14) F(15) F(16)
    F(17) F(18) F(19) F(20) F(21) F(22) F(23) F(24) F(25) F(26) F(27) F(28) F(29) F(30) F(31)
    "<reg name=\"fpscr\" bitsize=\"32\" group=\"float\" regnum=\"70\"/>"
    "</feature><feature name=\"org.gnu.gdb.power.altivec\">"
    "<vector id=\"v4f\" type=\"ieee_single\" count=\"4\"/>"
    "<vector id=\"v4i32\" type=\"int32\" count=\"4\"/>"
    "<vector id=\"v8i16\" type=\"int16\" count=\"8\"/>"
    "<vector id=\"v16i8\" type=\"int8\" count=\"16\"/>"
    "<union id=\"vec128\">"
    "<field name=\"uint128\" type=\"uint128\"/><field name=\"v4_float\" type=\"v4f\"/>"
    "<field name=\"v4_int32\" type=\"v4i32\"/><field name=\"v8_int16\" type=\"v8i16\"/>"
    "<field name=\"v16_int8\" type=\"v16i8\"/></union>" ALL32(V)
    "<reg name=\"vscr\" bitsize=\"32\" type=\"int\" group=\"vector\"/>"
    "<reg name=\"vrsave\" bitsize=\"32\" type=\"int\" group=\"vector\"/>"
    "</feature></target>";
#undef R
#undef F
#undef V

#define S8(n) n, n, n, n, n, n, n, n
#define S32(n) S8(n), S8(n), S8(n), S8(n)
static const uint8_t reg_sizes[NREGS] = {
    S32(4), S32(8), 4, 4, 4, 4, 4, 4, 4, S32(16), 4, 4,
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

const uam_gdb_arch ppc_vec_gdb = {
    .target_xml = target_xml,
    .n_regs = NREGS,
    .reg_bytes = 4,
    .read_reg = gdb_read,
    .write_reg = gdb_write,
    .reg_sizes = reg_sizes,
    .read_wide = gdb_read_wide,
    .write_wide = gdb_write_wide,
};
