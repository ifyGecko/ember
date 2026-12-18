/*
 * fp_arch.c - The fixed floating-point rules of the architectures ember has: the NaN
 * rule, the signalling convention, tininess, the fused inf * 0 + NaN case, the default
 * NaN of each format and when a denormal operand is reported, as each architecture's
 * manual states them. The x80 default NaNs of MIPS, PowerPC and Xtensa and the
 * binary32/binary64 ones of the x87 (its stores) are what those formats' default NaNs are
 * under the architecture's convention. Every set but SSE reports every denormal operand
 * (UAM_FP_DEN_ANY).
 */
#include "fp_int.h"

/* MIPS32 release 2 CP1 with legacy NaNs (the top fraction bit set means signalling):
 * every NaN result is the default NaN; underflow is detected before rounding. */
const uam_fp_arch uam_fp_mips = {
    "mips", UAM_FP_NAN_DEFAULT, UAM_FP_SNAN_LEGACY, UAM_FP_TINY_BEFORE, 0,
    { { UINT64_C(0x7FBFFFFF), 0 }, { UINT64_C(0x7FF7FFFFFFFFFFFF), 0 },
      { UINT64_C(0xBFFFFFFFFFFFFFFF), 0x7FFF } },
    UAM_FP_DEN_ANY,
};

/* PowerPC: the first NaN operand (frA, frB, frC), quieted; tininess before rounding;
 * inf * 0 in a multiply-add is invalid whatever the addend. */
const uam_fp_arch uam_fp_ppc = {
    "ppc", UAM_FP_NAN_FIRST, UAM_FP_SNAN_IEEE, UAM_FP_TINY_BEFORE, 1,
    { { UINT64_C(0x7FC00000), 0 }, { UINT64_C(0x7FF8000000000000), 0 },
      { UINT64_C(0xC000000000000000), 0x7FFF } },
    UAM_FP_DEN_ANY,
};

/* Xtensa floating-point coprocessor: no signalling NaNs, every NaN result the default
 * NaN, tininess before rounding. */
const uam_fp_arch uam_fp_xtensa = {
    "xtensa", UAM_FP_NAN_DEFAULT, UAM_FP_SNAN_NONE, UAM_FP_TINY_BEFORE, 0,
    { { UINT64_C(0x7FC00000), 0 }, { UINT64_C(0x7FF8000000000000), 0 },
      { UINT64_C(0xC000000000000000), 0x7FFF } },
    UAM_FP_DEN_ANY,
};

/* x86 SSE/SSE2: the first source's NaN, quieted; the negative default NaN (the "real
 * indefinite"); tininess after rounding; a denormal operand reported only where no NaN
 * operand, invalid operation or division by zero comes first, never under DAZ and never
 * for a conversion to an integer (MXCSR.DE). */
const uam_fp_arch uam_fp_sse = {
    "sse", UAM_FP_NAN_FIRST, UAM_FP_SNAN_IEEE, UAM_FP_TINY_AFTER, 0,
    { { UINT64_C(0xFFC00000), 0 }, { UINT64_C(0xFFF8000000000000), 0 },
      { UINT64_C(0xC000000000000000), 0xFFFF } },
    UAM_FP_DEN_YIELD,
};

/* x86 x87: of two NaNs a quiet one, then the larger significand, then the positive one;
 * the indefinite for an invalid operation; tininess after rounding. */
const uam_fp_arch uam_fp_x87 = {
    "x87", UAM_FP_NAN_X87, UAM_FP_SNAN_IEEE, UAM_FP_TINY_AFTER, 0,
    { { UINT64_C(0xFFC00000), 0 }, { UINT64_C(0xFFF8000000000000), 0 },
      { UINT64_C(0xC000000000000000), 0xFFFF } },
    UAM_FP_DEN_ANY,
};
