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

/* PPC_HELPER_VEC: run vector instruction `insn`, one of the above. It reads and writes the
 * vector registers, VSCR[SAT] and CR6 in the register file, and never fails. */
uint64_t ppc_helper_vec(void *env, uint64_t insn, uint64_t b, uint64_t c, uam_status *st);

#endif /* UAM_PPC_VEC_H */
