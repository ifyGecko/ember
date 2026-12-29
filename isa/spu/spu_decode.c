/*
 * spu_decode.c - The opcode lookup and the instruction fields of the SPU's formats
 * (spu_opc.h).
 */
#include "spu_opc.h"

/* An opcode and its length as one number, a case label: two rows of one length with the
 * same opcode do not compile. That no opcode begins another is the unit test's to check. */
#define KEY(len, op) ((uint32_t)(len) << 11 | (op))

static spu_op lookup(uint32_t w)
{
    static const uint8_t lengths[] = { 11, 8, 9, 10, 7, 4 };
    for (unsigned k = 0; k < sizeof(lengths); k++) {
        switch (KEY(lengths[k], w >> (32 - lengths[k]))) {
#define X(name, fmt, op) case KEY(SPU_OPBITS_##fmt, SPU_BIN(op)): return SPU_OP_##name;
        SPU_OPS(X)
#undef X
        default: break;
        }
    }
    return SPU_OP_INVALID;
}

spu_format spu_op_format(spu_op op)
{
    static const uint8_t formats[SPU_OP__COUNT] = {
#define X(name, fmt, op) [SPU_OP_##name] = SPU_FMT_##fmt,
        SPU_OPS(X)
#undef X
    };
    return (spu_format)formats[op];
}

const char *spu_op_name(spu_op op)
{
    static const char *const names[SPU_OP__COUNT] = {
        [SPU_OP_INVALID] = "invalid",
#define X(name, fmt, op) [SPU_OP_##name] = #name,
        SPU_OPS(X)
#undef X
    };
    return (unsigned)op < SPU_OP__COUNT ? names[op] : "invalid";
}

/* Bits first:last of w, in the ISA's numbering (bit 0 is the most significant). */
static uint32_t field(uint32_t w, unsigned first, unsigned last)
{
    return w >> (31 - last) & ((UINT32_C(1) << (last - first + 1)) - 1);
}

static int32_t field_signed(uint32_t w, unsigned first, unsigned last)
{
    const uint32_t sign = UINT32_C(1) << (last - first);
    return (int32_t)(field(w, first, last) ^ sign) - (int32_t)sign;
}

spu_insn spu_decode(uint32_t w)
{
    spu_insn i = { .op = lookup(w) };
    if (i.op == SPU_OP_INVALID)
        return i;
    const uint8_t f11 = (uint8_t)field(w, 11, 17), f18 = (uint8_t)field(w, 18, 24),
                  f25 = (uint8_t)field(w, 25, 31);
    const int32_t ro7 = (int32_t)((field_signed(w, 7, 8) * 128) | f25);     /* HBI's ROH || ROL */
    const int32_t ro16 = (int32_t)((field_signed(w, 16, 17) * 128) | f25);  /* HBR's */
    switch (spu_op_format(i.op)) {
    case SPU_FMT_RR:    i.rb = f11; i.ra = f18; i.rt = f25; break;
    case SPU_FMT_RR2:   i.ra = f18; i.rt = f25; break;
    case SPU_FMT_RT:    i.rt = f25; break;
    case SPU_FMT_NONE:  break;
    case SPU_FMT_RRR:   i.rt = (uint8_t)field(w, 4, 10); i.rb = f11; i.ra = f18; i.rc = f25; break;
    case SPU_FMT_RI7:   i.imm = field_signed(w, 11, 17); i.ra = f18; i.rt = f25; break;
    case SPU_FMT_RI8:   i.imm = (int32_t)field(w, 10, 17); i.ra = f18; i.rt = f25; break;
    case SPU_FMT_RI10:  i.imm = field_signed(w, 8, 17); i.ra = f18; i.rt = f25; break;
    case SPU_FMT_RI16:  i.imm = field_signed(w, 9, 24); i.rt = f25; break;
    case SPU_FMT_RI16N: i.imm = field_signed(w, 9, 24); break;
    case SPU_FMT_RI18:  i.imm = (int32_t)field(w, 7, 24); i.rt = f25; break;
    case SPU_FMT_BI:    i.rt = f25;
                        /* fall through */
    case SPU_FMT_BI1:   i.ra = f18;
                        i.feature = (uint8_t)((field(w, 12, 12) ? SPU_F_D : 0) | (field(w, 13, 13) ? SPU_F_E : 0));
                        break;
    case SPU_FMT_HBR:   i.ra = f18; i.ro = (int16_t)ro16; i.feature = field(w, 11, 11) ? SPU_F_P : 0; break;
    case SPU_FMT_HBI:   i.imm = field_signed(w, 9, 24); i.ro = (int16_t)ro7; break;
    case SPU_FMT_STOP:  i.imm = (int32_t)field(w, 18, 31); break;
    case SPU_FMT_SYNC:  i.feature = field(w, 11, 11) ? SPU_F_C : 0; break;
    }
    return i;
}
