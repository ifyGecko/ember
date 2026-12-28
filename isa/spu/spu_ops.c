/*
 * spu_ops.c - The SPU's integer instructions that are not lifted to IR (spu_lift.c), run by
 * one helper in plain integer C.
 *
 * References are to the SPU ISA, Version 1.2, instruction by instruction.
 */
#include "spu.h"

/* Every element of a doubleword of w bits. */
#define EACH_ELEMENT(w, k) for (unsigned k = 0; k < 64; k += (w))
#define ELEMENT(v, w, k)   ((uint32_t)((v) >> (k) & uam_mask(w)))

/* absdb: the bytes are unsigned */
static uint64_t absolute_differences(uint64_t a, uint64_t b)
{
    uint64_t r = 0;
    EACH_ELEMENT(8, k) {
        const uint32_t x = ELEMENT(a, 8, k), y = ELEMENT(b, 8, k);
        r |= (uint64_t)(x > y ? x - y : y - x) << k;
    }
    return r;
}

/* shufb, one half of RC: a byte of RA || RB, or a constant by the control byte's first bits */
static uint64_t shuffle(spu_quad a, spu_quad b, uint64_t c)
{
    const uint64_t from[4] = { a.d[0], a.d[1], b.d[0], b.d[1] };
    uint64_t r = 0;
    EACH_ELEMENT(8, k) {
        const uint32_t n = ELEMENT(c, 8, k);
        uint64_t v;
        if (n < 0x80)
            v = from[n >> 3 & 3] >> (56 - 8 * (n & 7)) & 0xFF;
        else
            v = n < 0xC0 ? 0x00 : n < 0xE0 ? 0xFF : 0x80;
        r |= v << k;
    }
    return r;
}

/* shlh, roth, rothm, rotmah: each halfword by a count of its own, the low 5 bits of b's, of
 * which the right shifts take the negative; a rotate has only 4 */
static uint64_t shift_halfwords(spu_op op, uint64_t a, uint64_t b)
{
    uint64_t r = 0;
    EACH_ELEMENT(16, k) {
        const uint32_t x = ELEMENT(a, 16, k), n = ELEMENT(b, 16, k) & 31, back = (0u - n) & 31;
        uint32_t v;
        switch (op) {
        case SPU_OP_shlh:  v = x << n; break;
        case SPU_OP_roth:  v = (x | x << 16) << (n & 15) >> 16; break;
        case SPU_OP_rothm: v = x >> back; break;
        default:           v = (uint32_t)((int32_t)(int16_t)x >> back); break;   /* rotmah */
        }
        r |= (uint64_t)(v & 0xFFFF) << k;
    }
    return r;
}

uint64_t spu_helper_data(void *env, uint64_t insn, uint64_t b_, uint64_t c_, uam_status *st)
{
    (void)b_; (void)c_; (void)st;
    uam_cpu *cpu = env;
    const spu_insn i = spu_unpack(insn);
    const spu_quad a = spu_quad_get(cpu, i.ra), b = spu_quad_get(cpu, i.rb);
    spu_quad r;
    switch (i.op) {
    case SPU_OP_shufb: {
        const spu_quad c = spu_quad_get(cpu, i.rc);
        r = (spu_quad){ { shuffle(a, b, c.d[0]), shuffle(a, b, c.d[1]) } };
        break;
    }
    case SPU_OP_absdb:
        r = (spu_quad){ { absolute_differences(a.d[0], b.d[0]), absolute_differences(a.d[1], b.d[1]) } };
        break;
    default:   /* spu_lift.c sends no others but these */
        r = (spu_quad){ { shift_halfwords(i.op, a.d[0], b.d[0]), shift_halfwords(i.op, a.d[1], b.d[1]) } };
        break;
    }
    spu_quad_put(cpu, i.rt, r);
    return 0;
}
