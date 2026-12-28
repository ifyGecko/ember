/*
 * ppc_vec.h - The vector instructions that are a helper's, for the decoder and lifter
 * (ppc_vec.c) and the helper (ppc_vec_ops.c). Not part of the public interface.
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

/* PPC_HELPER_VEC: run vector instruction `insn`, one of the above. It reads and writes the
 * vector registers, VSCR[SAT] and CR6 in the register file, and never fails. */
uint64_t ppc_helper_vec(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st);

#endif /* UAM_PPC_VEC_H */
