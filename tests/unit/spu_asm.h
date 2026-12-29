/*
 * spu_asm.h - An assembler for SPU test programs: one function per instruction,
 * spu_<mnemonic>, that returns its word (no assembler for this architecture is assumed).
 *
 * The opcodes are the module's table's (isa/spu/spu_opc.h), checked against the ISA's pages
 * by test_spu_decode.c's written-out words; the fields are placed here and not by the
 * module, so a round trip through spu_decode checks one against the other. Arguments go in
 * the order of the ISA's syntax: rt first, then ra, rb and rc or the immediate. An immediate
 * is taken modulo its field, so a negative one is written as such; the immediates of the
 * RI16 branches and of lqa, lqr, stqa and stqr count words, those of lqd and stqd
 * quadwords, as the field does.
 *
 *   RR      spu_a(rt, ra, rb); a halt's rt, which is never written, is 0:
 *           spu_heq(0, ra, rb)
 *   RR2     spu_clz(rt, ra); spu_mfspr, _mtspr, _rdch, _rchcnt, _wrch(rt, number)
 *   RRR     spu_selb(rt, ra, rb, rc)
 *   RI7, RI8, RI10   spu_ai(rt, ra, imm), spu_lqd(rt, ra, quadwords)
 *   RI16, RI18       spu_il(rt, imm); RI16N spu_br(words)
 *   BI      spu_bisl(rt, ra, feature); BI1 spu_bi(ra, feature): feature 0, SPU_F_D, SPU_F_E
 *   HBR     spu_hbr(ro, ra, feature); HBI spu_hbra(ro, imm)
 *   STOP    spu_stop(type)    SYNC  spu_sync(feature)    NONE  spu_lnop()    RT  spu_nop(rt)
 */
#ifndef TEST_SPU_ASM_H
#define TEST_SPU_ASM_H

#include "../../isa/spu/spu_opc.h"

/* v's low `width` bits, `up` bits up */
static inline uint32_t spu_bits(int32_t v, unsigned width, unsigned up)
{
    return ((uint32_t)v & ((UINT32_C(1) << width) - 1)) << up;
}

#define SPU_ASM_RR(n, op) \
    static inline uint32_t spu_##n(int rt, int ra, int rb) \
    { return (op) << 21 | spu_bits(rb, 7, 14) | spu_bits(ra, 7, 7) | spu_bits(rt, 7, 0); }
#define SPU_ASM_RR2(n, op) \
    static inline uint32_t spu_##n(int rt, int ra) \
    { return (op) << 21 | spu_bits(ra, 7, 7) | spu_bits(rt, 7, 0); }
#define SPU_ASM_RT(n, op) \
    static inline uint32_t spu_##n(int rt) { return (op) << 21 | spu_bits(rt, 7, 0); }
#define SPU_ASM_NONE(n, op) \
    static inline uint32_t spu_##n(void) { return (op) << 21; }
#define SPU_ASM_RRR(n, op) \
    static inline uint32_t spu_##n(int rt, int ra, int rb, int rc) \
    { return (op) << 28 | spu_bits(rt, 7, 21) | spu_bits(rb, 7, 14) | spu_bits(ra, 7, 7) | spu_bits(rc, 7, 0); }
#define SPU_ASM_RI7(n, op) \
    static inline uint32_t spu_##n(int rt, int ra, int imm) \
    { return (op) << 21 | spu_bits(imm, 7, 14) | spu_bits(ra, 7, 7) | spu_bits(rt, 7, 0); }
#define SPU_ASM_RI8(n, op) \
    static inline uint32_t spu_##n(int rt, int ra, int imm) \
    { return (op) << 22 | spu_bits(imm, 8, 14) | spu_bits(ra, 7, 7) | spu_bits(rt, 7, 0); }
#define SPU_ASM_RI10(n, op) \
    static inline uint32_t spu_##n(int rt, int ra, int imm) \
    { return (op) << 24 | spu_bits(imm, 10, 14) | spu_bits(ra, 7, 7) | spu_bits(rt, 7, 0); }
#define SPU_ASM_RI16(n, op) \
    static inline uint32_t spu_##n(int rt, int imm) \
    { return (op) << 23 | spu_bits(imm, 16, 7) | spu_bits(rt, 7, 0); }
#define SPU_ASM_RI16N(n, op) \
    static inline uint32_t spu_##n(int imm) { return (op) << 23 | spu_bits(imm, 16, 7); }
#define SPU_ASM_RI18(n, op) \
    static inline uint32_t spu_##n(int rt, int imm) \
    { return (op) << 25 | spu_bits(imm, 18, 7) | spu_bits(rt, 7, 0); }
#define SPU_ASM_BI(n, op) \
    static inline uint32_t spu_##n(int rt, int ra, unsigned f) \
    { return (op) << 21 | (f & SPU_F_D ? 1u << 19 : 0) | (f & SPU_F_E ? 1u << 18 : 0) \
             | spu_bits(ra, 7, 7) | spu_bits(rt, 7, 0); }
#define SPU_ASM_BI1(n, op) \
    static inline uint32_t spu_##n(int ra, unsigned f) \
    { return (op) << 21 | (f & SPU_F_D ? 1u << 19 : 0) | (f & SPU_F_E ? 1u << 18 : 0) | spu_bits(ra, 7, 7); }
#define SPU_ASM_HBR(n, op) \
    static inline uint32_t spu_##n(int ro, int ra, unsigned f) \
    { return (op) << 21 | (f & SPU_F_P ? 1u << 20 : 0) | spu_bits(ro >> 7, 2, 14) | spu_bits(ra, 7, 7) \
             | spu_bits(ro, 7, 0); }
#define SPU_ASM_HBI(n, op) \
    static inline uint32_t spu_##n(int ro, int imm) \
    { return (op) << 25 | spu_bits(ro >> 7, 2, 23) | spu_bits(imm, 16, 7) | spu_bits(ro, 7, 0); }
#define SPU_ASM_STOP(n, op) \
    static inline uint32_t spu_##n(int type) { return (op) << 21 | spu_bits(type, 14, 0); }
#define SPU_ASM_SYNC(n, op) \
    static inline uint32_t spu_##n(unsigned f) { return (op) << 21 | (f & SPU_F_C ? 1u << 20 : 0); }

#define X(name, fmt, op) SPU_ASM_##fmt(name, SPU_BIN(op))
SPU_OPS(X)
#undef X

#endif /* TEST_SPU_ASM_H */
