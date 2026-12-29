/*
 * ppc_vec.h - The vector instructions that are a V operation of the IR and those that are a
 * helper's, for the decoder and lifter (ppc_vec.c) and the helper (ppc_vec_ops.c,
 * ppc_vec_fp.c). Not part of the public interface.
 */
#ifndef UAM_PPC_VEC_H
#define UAM_PPC_VEC_H

#include "ppc.h"

#define PPC_VD(i) (((i) >> 21) & 31u)   /* also vS */
#define PPC_VA(i) (((i) >> 16) & 31u)
#define PPC_VB(i) (((i) >> 11) & 31u)
#define PPC_VC(i) (((i) >> 6) & 31u)

#define PPC_XO_VX(i) ((i) & 0x7FFu)     /* the extended opcode of a VX form */
#define PPC_VXR_RC   0x400u             /* in it, the record bit of a compare (VXR form) */
#define PPC_XO_VA(i) ((i) & 0x3Fu)      /* ... of a VA form */
#define PPC_IS_VA(i) ((i) & 0x20u)      /* no VX form's opcode has this bit */

/* X(extended opcode, V operation, lane width, immediate): the instructions that are one V
 * operation of the IR (uam/ir.h, UAM_VOPS) on vA and vB. A shift or rotate count is an
 * element's low log2(width) bits (PEM 6: for vsrab the text says so too, though its
 * pseudocode takes six bits of the byte). */
#define PPC_VEC_V_OPS(X)                                                                   \
    X(1028, AND, 64, 0)     /* vand */       X(1092, ANDC, 64, 0)    /* vandc */           \
    X(1156, OR, 64, 0)      /* vor */        X(1220, XOR, 64, 0)     /* vxor */            \
    X(1284, NOR, 64, 0)     /* vnor */                                                     \
    X(   0, ADD, 8, 0)      /* vaddubm */    X(  64, ADD, 16, 0)     /* vadduhm */         \
    X( 128, ADD, 32, 0)     /* vadduwm */    X(1024, SUB, 8, 0)      /* vsububm */         \
    X(1088, SUB, 16, 0)     /* vsubuhm */    X(1152, SUB, 32, 0)     /* vsubuwm */         \
    X(1026, AVGU, 8, 0)     /* vavgub */     X(1090, AVGU, 16, 0)    /* vavguh */          \
    X(1154, AVGU, 32, 0)    /* vavguw */     X(1282, AVGS, 8, 0)     /* vavgsb */          \
    X(1346, AVGS, 16, 0)    /* vavgsh */     X(1410, AVGS, 32, 0)    /* vavgsw */          \
    X(  12, MERGEH, 8, 0)   /* vmrghb */     X(  76, MERGEH, 16, 0)  /* vmrghh */          \
    X( 140, MERGEH, 32, 0)  /* vmrghw */     X( 268, MERGEL, 8, 0)   /* vmrglb */          \
    X( 332, MERGEL, 16, 0)  /* vmrglh */     X( 396, MERGEL, 32, 0)  /* vmrglw */          \
    X(  14, PACK, 16, 0)    /* vpkuhum */    X(  78, PACK, 32, 0)    /* vpkuwum */         \
    X( 384, ADDC, 32, 0)    /* vaddcuw */    X(1408, SUBC, 32, 0)    /* vsubcuw */         \
    X( 512, ADDUS, 8, 0)    /* vaddubs */    X( 576, ADDUS, 16, 0)   /* vadduhs */         \
    X( 640, ADDUS, 32, 0)   /* vadduws */    X( 768, ADDSS, 8, 0)    /* vaddsbs */         \
    X( 832, ADDSS, 16, 0)   /* vaddshs */    X( 896, ADDSS, 32, 0)   /* vaddsws */         \
    X(1536, SUBUS, 8, 0)    /* vsububs */    X(1600, SUBUS, 16, 0)   /* vsubuhs */         \
    X(1664, SUBUS, 32, 0)   /* vsubuws */    X(1792, SUBSS, 8, 0)    /* vsubsbs */         \
    X(1856, SUBSS, 16, 0)   /* vsubshs */    X(1920, SUBSS, 32, 0)   /* vsubsws */         \
    X(   2, MAXU, 8, 0)     /* vmaxub */     X(  66, MAXU, 16, 0)    /* vmaxuh */          \
    X( 130, MAXU, 32, 0)    /* vmaxuw */     X( 258, MAXS, 8, 0)     /* vmaxsb */          \
    X( 322, MAXS, 16, 0)    /* vmaxsh */     X( 386, MAXS, 32, 0)    /* vmaxsw */          \
    X( 514, MINU, 8, 0)     /* vminub */     X( 578, MINU, 16, 0)    /* vminuh */          \
    X( 642, MINU, 32, 0)    /* vminuw */     X( 770, MINS, 8, 0)     /* vminsb */          \
    X( 834, MINS, 16, 0)    /* vminsh */     X( 898, MINS, 32, 0)    /* vminsw */          \
    X(   4, ROTL, 8, 0)     /* vrlb */       X(  68, ROTL, 16, 0)    /* vrlh */            \
    X( 132, ROTL, 32, 0)    /* vrlw */                                                     \
    X( 260, SHL, 8, UAM_V_MODULO)   /* vslb */    X( 324, SHL, 16, UAM_V_MODULO)  /* vslh */  \
    X( 388, SHL, 32, UAM_V_MODULO)  /* vslw */    X( 516, SHR, 8, UAM_V_MODULO)   /* vsrb */  \
    X( 580, SHR, 16, UAM_V_MODULO)  /* vsrh */    X( 644, SHR, 32, UAM_V_MODULO)  /* vsrw */  \
    X( 772, SAR, 8, UAM_V_MODULO)   /* vsrab */   X( 836, SAR, 16, UAM_V_MODULO)  /* vsrah */ \
    X( 900, SAR, 32, UAM_V_MODULO)  /* vsraw */                                            \
    X( 142, PACKUU, 16, 0)  /* vpkuhus */    X( 206, PACKUU, 32, 0)  /* vpkuwus */         \
    X( 270, PACKSU, 16, 0)  /* vpkshus */    X( 334, PACKSU, 32, 0)  /* vpkswus */         \
    X( 398, PACKSS, 16, 0)  /* vpkshss */    X( 462, PACKSS, 32, 0)  /* vpkswss */         \
    X( 520, MULEU, 8, 0)    /* vmuleub */    X( 584, MULEU, 16, 0)   /* vmuleuh */         \
    X( 776, MULES, 8, 0)    /* vmulesb */    X( 840, MULES, 16, 0)   /* vmulesh */         \
    X(   8, MULOU, 8, 0)    /* vmuloub */    X(  72, MULOU, 16, 0)   /* vmulouh */         \
    X( 264, MULOS, 8, 0)    /* vmulosb */    X( 328, MULOS, 16, 0)   /* vmulosh */

/* The same for those on vB alone. A splat's element is the number in vA's field, its bits
 * beyond the last element's ignored. */
#define PPC_VEC_V_B_OPS(X)                                                                 \
    X( 524, SPLAT, 8, PPC_VA(i) % 16)  /* vspltb */                                        \
    X( 588, SPLAT, 16, PPC_VA(i) % 8)  /* vsplth */                                        \
    X( 652, SPLAT, 32, PPC_VA(i) % 4)  /* vspltw */                                        \
    X( 526, UNPACKH, 8, 0)  /* vupkhsb */    X( 590, UNPACKH, 16, 0) /* vupkhsh */         \
    X( 654, UNPACKL, 8, 0)  /* vupklsb */    X( 718, UNPACKL, 16, 0) /* vupklsh */

/* The same for the compares, which also exist with PPC_VXR_RC: CR6 from the result. */
#define PPC_VEC_V_COMPARE_OPS(X)                                                           \
    X(   6, CMPEQ, 8, 0)    /* vcmpequb */   X(  70, CMPEQ, 16, 0)   /* vcmpequh */        \
    X( 134, CMPEQ, 32, 0)   /* vcmpequw */                                                 \
    X( 518, CMPGTU, 8, 0)   /* vcmpgtub */   X( 582, CMPGTU, 16, 0)  /* vcmpgtuh */        \
    X( 646, CMPGTU, 32, 0)  /* vcmpgtuw */   X( 774, CMPGTS, 8, 0)   /* vcmpgtsb */        \
    X( 838, CMPGTS, 16, 0)  /* vcmpgtsh */   X( 902, CMPGTS, 32, 0)  /* vcmpgtsw */

/* The same for the VA forms, on vA, vB and vC. */
#define PPC_VEC_V_VA_OPS(X)                                                                \
    X(42, SEL, 64, 0)       /* vsel */                                                     \
    X(34, MULADD, 16, 0)    /* vmladduhm */  X(43, PERM, 8, 0)       /* vperm */           \
    X(36, MSUM, 8, 0)       /* vmsumubm */   X(37, MSUM, 8, UAM_V_A_SIGNED) /* vmsummbm */ \
    X(38, MSUM, 16, 0)      /* vmsumuhm */   X(39, MSUM, 16, UAM_V_SATURATE) /* vmsumuhs */ \
    X(40, MSUM, 16, UAM_V_A_SIGNED | UAM_V_B_SIGNED)                  /* vmsumshm */       \
    X(41, MSUM, 16, UAM_V_A_SIGNED | UAM_V_B_SIGNED | UAM_V_SATURATE) /* vmsumshs */

/*
 * The integer ones no V operation is, the helper's. X(extended opcode, function of
 * ppc_vec_ops.c with its arguments): vD from the whole of vA and vB. A sum's arguments: the
 * width of a source element, whether the elements are signed, how many bits of vA it takes in.
 */
#define PPC_VEC_WIDE_OPS(X)                                                                \
    X( 782, pack_pixel(a, b))                   /* vpkpx */                                \
    X( 846, unpack_pixel(b, 0))                 /* vupkhpx */                              \
    X( 974, unpack_pixel(b, 4))                 /* vupklpx */                              \
    X(1544, sum(a, b, 8, false, 32, &sat))      /* vsum4ubs */                             \
    X(1800, sum(a, b, 8, true, 32, &sat))       /* vsum4sbs */                             \
    X(1608, sum(a, b, 16, true, 32, &sat))      /* vsum4shs */                             \
    X(1672, sum(a, b, 32, true, 64, &sat))      /* vsum2sws */                             \
    X(1928, sum(a, b, 32, true, 128, &sat))     /* vsumsws */

/* The same for the VA forms, which read vC too. */
#define PPC_VEC_VA_OPS(X)                                                                  \
    X(32, mul_high_add(a, b, c, 0, &sat))       /* vmhaddshs */                            \
    X(33, mul_high_add(a, b, c, 0x4000, &sat))  /* vmhraddshs */

/*
 * The floating-point ones. X(extended opcode, function of ppc_vec_fp.c with its arguments):
 * a word of vD from the same word of vA, vB and vC; `e` is what they compute under.
 */
#define PPC_VEC_FLOAT_OPS(X)                                                                        \
    X(  10, add(e, a, b))        /* vaddfp */     X(  74, sub(e, a, b))        /* vsubfp */         \
    X( 266, recip(e, b))         /* vrefp */      X( 330, recip_sqrt(e, b))    /* vrsqrtefp */      \
    X( 394, exp2_of(e, b))       /* vexptefp */   X( 458, log2_of(e, b))       /* vlogefp */        \
    X( 522, round_to(e, b, UAM_FP_RNE)) /* vrfin */  X( 586, round_to(e, b, UAM_FP_RTZ)) /* vrfiz */ \
    X( 650, round_to(e, b, UAM_FP_RUP)) /* vrfip */  X( 714, round_to(e, b, UAM_FP_RDN)) /* vrfim */ \
    X( 778, from_int(e, b, false)) /* vcfux */    X( 842, from_int(e, b, true)) /* vcfsx */         \
    X( 906, to_int(e, b, false)) /* vctuxs */     X( 970, to_int(e, b, true))  /* vctsxs */         \
    X(1034, max(e, a, b))        /* vmaxfp */     X(1098, min(e, a, b))        /* vminfp */

/* The same for the compares, which also exist with PPC_VXR_RC. */
#define PPC_VEC_FLOAT_COMPARE_OPS(X)                                                                \
    X( 198, cmp_eq(e, a, b))     /* vcmpeqfp */   X( 454, cmp_ge(e, a, b))     /* vcmpgefp */       \
    X( 710, cmp_gt(e, a, b))     /* vcmpgtfp */   X( 966, bounds(e, a, b))     /* vcmpbfp */

/* The same for the VA forms. */
#define PPC_VEC_FLOAT_VA_OPS(X)                                                                     \
    X(46, mul_add(e, a, b, c))   /* vmaddfp */    X(47, neg_mul_sub(e, a, b, c)) /* vnmsubfp */

/* A vector register's doublewords, the architecture's doubleword 0 in d[1]. */
typedef struct ppc_quad { uint64_t d[2]; } ppc_quad;

/* vD of the floating-point instruction `insn`, one of the above, with VSCR[NJ] = nj; *sat is
 * set, never cleared, when a conversion saturated. */
ppc_quad ppc_vec_fp(uint32_t insn, ppc_quad a, ppc_quad b, ppc_quad c, bool nj, bool *sat);

/* PPC_HELPER_VEC: run vector instruction `insn`, one of the helper's above. It reads and writes the
 * vector registers, the VSCR and CR6 in the register file, and never fails. */
uint64_t ppc_helper_vec(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st);

#endif /* UAM_PPC_VEC_H */
