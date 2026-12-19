/*
 * uam/fp_call.h - The software float core's direct entry points for the F profile
 * (docs/uam-isa.md section 7.8): what the interpreter and the JITs call to execute an F op.
 * Private to the library and its backends.
 *
 * One entry point per op, operand format and variant, each with the same plain integer
 * signature, so that a backend calls any of them as it calls a bridge:
 *
 *     uint64_t fn(uam_cpu_fp *h, uint32_t env, uint64_t a, uint64_t b, uint64_t c,
 *                 uint32_t aux);
 *
 * h is the hart's float context (&cpu->fp), env the op's environment (UAM_F_ENV: the FENV's
 * operand for an FMA, 0 for an FCMP without one, ignored by FCLASS and an exact FCVT), a, b
 * and c the op's value operands as IR temps hold them (zero-extended; b of an FTOI is its
 * invalid-result constant, c of an FMA its addend), aux the op's aux (read only by the ops
 * whose behaviour it selects at run time: FMA, FTOI, FFROMI, FCMP). Each builds a uam_fp_ctx
 * from h->arch and env, calls the core, ORs the flags it raised into h->acc and, for a
 * reporting variant (_r), replaces h->last with them and UAM_FP_LAST_SET. The result is the
 * op's destination value, zero-extended to 64 bits. Nothing else is read or written: an
 * entry point cannot fault and touches no other state.
 *
 * Names: uam_fpj_<op><w>[s][_r], w the operand format (FFROMI: the result format), s a
 * binary64 op rounded to a binary32 result (UAM_F_RF32), _r UAM_F_REPORT. FCVT: cvt32
 * widens (binary32 to binary64), cvt64 narrows, widen32 is the exact widening (UAM_F_EXACT).
 *
 * An op with any of UAM_F_XBITS (UAM_F_REPORT_OR, UAM_F_RCLASS, UAM_F_RCMP, UAM_F_WIDEN)
 * has an entry point of its own, uam_fpj_<op><w>_x, which reads aux at run time for those
 * bits and for UAM_F_REPORT and UAM_F_RF32, and does the reports and the widening inside
 * the call (ir.h, cpu.h): an op without them calls what it called before.
 *
 * uam_fpj_entry gives the entry point of an op as it stands in a block.
 */
#ifndef UAM_FP_CALL_H
#define UAM_FP_CALL_H

#include "uam/cpu.h"
#include "uam/ir.h"

typedef uint64_t (*uam_fpj_fn)(uam_cpu_fp *h, uint32_t env, uint64_t a, uint64_t b,
                               uint64_t c, uint32_t aux);

#define UAM_FPJ_DECL(name) \
    uint64_t name(uam_cpu_fp *h, uint32_t env, uint64_t a, uint64_t b, uint64_t c, uint32_t aux);
#define UAM_FPJ_DECL_ROUNDED(op)                                                        \
    UAM_FPJ_DECL(uam_fpj_##op##32) UAM_FPJ_DECL(uam_fpj_##op##32_r)                      \
    UAM_FPJ_DECL(uam_fpj_##op##64) UAM_FPJ_DECL(uam_fpj_##op##64_r)                      \
    UAM_FPJ_DECL(uam_fpj_##op##64s) UAM_FPJ_DECL(uam_fpj_##op##64s_r)
#define UAM_FPJ_DECL_PAIR(op)                                                           \
    UAM_FPJ_DECL(uam_fpj_##op##32) UAM_FPJ_DECL(uam_fpj_##op##32_r)                      \
    UAM_FPJ_DECL(uam_fpj_##op##64) UAM_FPJ_DECL(uam_fpj_##op##64_r)

UAM_FPJ_DECL_ROUNDED(add)
UAM_FPJ_DECL_ROUNDED(sub)
UAM_FPJ_DECL_ROUNDED(mul)
UAM_FPJ_DECL_ROUNDED(div)
UAM_FPJ_DECL_ROUNDED(sqrt)
UAM_FPJ_DECL_ROUNDED(fma)
UAM_FPJ_DECL_PAIR(cvt)
UAM_FPJ_DECL(uam_fpj_widen32)
UAM_FPJ_DECL_PAIR(toi)
UAM_FPJ_DECL_PAIR(fromi)
UAM_FPJ_DECL_PAIR(cmp)
UAM_FPJ_DECL(uam_fpj_class32)
UAM_FPJ_DECL(uam_fpj_class64)

#define UAM_FPJ_DECL_X(op) UAM_FPJ_DECL(uam_fpj_##op##32_x) UAM_FPJ_DECL(uam_fpj_##op##64_x)
UAM_FPJ_DECL_X(add)
UAM_FPJ_DECL_X(sub)
UAM_FPJ_DECL_X(mul)
UAM_FPJ_DECL_X(div)
UAM_FPJ_DECL_X(sqrt)
UAM_FPJ_DECL_X(fma)
UAM_FPJ_DECL_X(cvt)
UAM_FPJ_DECL_X(toi)
UAM_FPJ_DECL_X(fromi)
UAM_FPJ_DECL_X(cmp)
#undef UAM_FPJ_DECL_X

#undef UAM_FPJ_DECL_PAIR
#undef UAM_FPJ_DECL_ROUNDED
#undef UAM_FPJ_DECL

/* The entry point of the F op `op` of width w and aux `aux` (a verified one); NULL for
 * FENV, which computes nothing (its FMA reads its operand), and for any other opcode. */
uam_fpj_fn uam_fpj_entry(uam_opcode op, unsigned w, uint32_t aux);

#endif /* UAM_FP_CALL_H */
