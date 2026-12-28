/*
 * ppc_vec.h - The vector instructions that are a helper's, for the decoder and lifter
 * (ppc_vec.c) and the helper (ppc_vec_ops.c, ppc_vec_fp.c). Not part of the public interface.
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

/* X(extended opcode, element width, function of ppc_vec_ops.c): each element of vD is the
 * function of the same element of vA and vB. */
#define PPC_VEC_LANE_OPS(X)                                                        \
    X( 384, 32, addcu)  /* vaddcuw */    X(1408, 32, subcu)  /* vsubcuw */         \
    X( 512,  8, addus)  /* vaddubs */    X( 576, 16, addus)  /* vadduhs */         \
    X( 640, 32, addus)  /* vadduws */    X( 768,  8, addss)  /* vaddsbs */         \
    X( 832, 16, addss)  /* vaddshs */    X( 896, 32, addss)  /* vaddsws */         \
    X(1536,  8, subus)  /* vsububs */    X(1600, 16, subus)  /* vsubuhs */         \
    X(1664, 32, subus)  /* vsubuws */    X(1792,  8, subss)  /* vsubsbs */         \
    X(1856, 16, subss)  /* vsubshs */    X(1920, 32, subss)  /* vsubsws */         \
    X(   2,  8, maxu)   /* vmaxub */     X(  66, 16, maxu)   /* vmaxuh */          \
    X( 130, 32, maxu)   /* vmaxuw */     X( 258,  8, maxs)   /* vmaxsb */          \
    X( 322, 16, maxs)   /* vmaxsh */     X( 386, 32, maxs)   /* vmaxsw */          \
    X( 514,  8, minu)   /* vminub */     X( 578, 16, minu)   /* vminuh */          \
    X( 642, 32, minu)   /* vminuw */     X( 770,  8, mins)   /* vminsb */          \
    X( 834, 16, mins)   /* vminsh */     X( 898, 32, mins)   /* vminsw */          \
    X(   4,  8, rotl)   /* vrlb */       X(  68, 16, rotl)   /* vrlh */            \
    X( 132, 32, rotl)   /* vrlw */       X( 260,  8, shl)    /* vslb */            \
    X( 324, 16, shl)    /* vslh */       X( 388, 32, shl)    /* vslw */            \
    X( 516,  8, shr)    /* vsrb */       X( 580, 16, shr)    /* vsrh */            \
    X( 644, 32, shr)    /* vsrw */       X( 772,  8, sar)    /* vsrab */           \
    X( 836, 16, sar)    /* vsrah */      X( 900, 32, sar)    /* vsraw */

/* The same for the compares, which also exist with PPC_VXR_RC: CR6 from the result. */
#define PPC_VEC_COMPARE_OPS(X)                                                     \
    X( 518,  8, gtu)    /* vcmpgtub */   X( 582, 16, gtu)    /* vcmpgtuh */        \
    X( 646, 32, gtu)    /* vcmpgtuw */   X( 774,  8, gts)    /* vcmpgtsb */        \
    X( 838, 16, gts)    /* vcmpgtsh */   X( 902, 32, gts)    /* vcmpgtsw */

/* X(extended opcode, function of ppc_vec_ops.c with its arguments): vD from the whole of vA
 * and vB. The arguments: the width of a source element, whether the elements (of a pack: the
 * sources, the results) are signed, which of each pair is multiplied (0: the even ones), how
 * many bits of vA a sum takes in. */
#define PPC_VEC_WIDE_OPS(X)                                                                         \
    X( 142, pack(a, b, 16, false, false, &sat)) /* vpkuhus */                                       \
    X( 206, pack(a, b, 32, false, false, &sat)) /* vpkuwus */                                       \
    X( 270, pack(a, b, 16, true, false, &sat))  /* vpkshus */                                       \
    X( 334, pack(a, b, 32, true, false, &sat))  /* vpkswus */                                       \
    X( 398, pack(a, b, 16, true, true, &sat))   /* vpkshss */                                       \
    X( 462, pack(a, b, 32, true, true, &sat))   /* vpkswss */                                       \
    X( 782, pack_pixel(a, b))                   /* vpkpx */                                         \
    X( 846, unpack_pixel(b, 0))                 /* vupkhpx */                                       \
    X( 974, unpack_pixel(b, 4))                 /* vupklpx */                                       \
    X( 520, mul(a, b, 8, false, 0))   /* vmuleub */  X( 584, mul(a, b, 16, false, 0)) /* vmuleuh */ \
    X( 776, mul(a, b, 8, true, 0))    /* vmulesb */  X( 840, mul(a, b, 16, true, 0))  /* vmulesh */ \
    X(   8, mul(a, b, 8, false, 1))   /* vmuloub */  X(  72, mul(a, b, 16, false, 1)) /* vmulouh */ \
    X( 264, mul(a, b, 8, true, 1))    /* vmulosb */  X( 328, mul(a, b, 16, true, 1))  /* vmulosh */ \
    X(1544, sum(a, b, 8, false, 32, &sat))      /* vsum4ubs */                                      \
    X(1800, sum(a, b, 8, true, 32, &sat))       /* vsum4sbs */                                      \
    X(1608, sum(a, b, 16, true, 32, &sat))      /* vsum4shs */                                      \
    X(1672, sum(a, b, 32, true, 64, &sat))      /* vsum2sws */                                      \
    X(1928, sum(a, b, 32, true, 128, &sat))     /* vsumsws */

/* The same for the VA forms, which read vC too. A multiply-sum's arguments: the width of a
 * factor, whether vA's are signed, whether vB's are, NULL for a modulo sum. */
#define PPC_VEC_VA_OPS(X)                                                                           \
    X(32, mul_high_add(a, b, c, 0, &sat))       /* vmhaddshs */                                     \
    X(33, mul_high_add(a, b, c, 0x4000, &sat))  /* vmhraddshs */                                    \
    X(34, mul_low_add(a, b, c))                 /* vmladduhm */                                     \
    X(36, mul_sum(a, b, c, 8, false, false, NULL))  /* vmsumubm */                                  \
    X(37, mul_sum(a, b, c, 8, true, false, NULL))   /* vmsummbm */                                  \
    X(38, mul_sum(a, b, c, 16, false, false, NULL)) /* vmsumuhm */                                  \
    X(39, mul_sum(a, b, c, 16, false, false, &sat)) /* vmsumuhs */                                  \
    X(40, mul_sum(a, b, c, 16, true, true, NULL))   /* vmsumshm */                                  \
    X(41, mul_sum(a, b, c, 16, true, true, &sat))   /* vmsumshs */                                  \
    X(43, perm(a, b, c))                        /* vperm */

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

/* PPC_HELPER_VEC: run vector instruction `insn`, one of the above. It reads and writes the
 * vector registers, the VSCR and CR6 in the register file, and never fails. */
uint64_t ppc_helper_vec(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st);

#endif /* UAM_PPC_VEC_H */
