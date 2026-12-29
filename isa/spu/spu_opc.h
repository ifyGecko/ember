/*
 * spu_opc.h - The SPU instruction set as a table, and the decoded instruction.
 * Not part of the public interface.
 *
 * Reference: "Synergistic Processor Unit Instruction Set Architecture", Version 1.2,
 * January 27, 2007 (the ISA). Every one of its 199 instructions has a row
 *
 *     X(mnemonic, format, opcode)
 *
 * in the section and the order in which the ISA describes it, the opcode written with the
 * binary digits the ISA prints (SPU_BIN reads them). An opcode is the instruction's first
 * bits, 4 to 11 of them, as many as the format says; the ISA numbers bits from the most
 * significant, bit 0. A word that begins with no opcode of the table is an invalid
 * instruction.
 *
 * Formats (ISA 2.3 and the instructions' own pages; the numbers are the fields' bits):
 *   RR     op 0:10  RB 11:17  RA 18:24  RT 25:31 (stopd calls the last RC)
 *   RR2    op 0:10  RA 18:24  RT 25:31  (SA of the special-purpose register moves and CA of
 *                   the channel instructions lie where RA does)
 *   RT     op 0:10  RT 25:31
 *   NONE   op 0:10
 *   RRR    op 0:3   RT 4:10   RB 11:17  RA 18:24  RC 25:31
 *   RI7    op 0:10  I7 11:17  RA 18:24  RT 25:31
 *   RI8    op 0:9   I8 10:17  RA 18:24  RT 25:31
 *   RI10   op 0:7   I10 8:17  RA 18:24  RT 25:31
 *   RI16   op 0:8   I16 9:24  RT 25:31
 *   RI16N  op 0:8   I16 9:24
 *   RI18   op 0:6   I18 7:24  RT 25:31
 *   BI     op 0:10  D 12  E 13  RA 18:24  RT 25:31  (an indirect branch)
 *   BI1    op 0:10  D 12  E 13  RA 18:24
 *   HBR    op 0:10  P 11  ROH 16:17  RA 18:24  ROL 25:31
 *   HBI    op 0:6   ROH 7:8  I16 9:24  ROL 25:31
 *   STOP   op 0:10  stop and signal type 18:31
 *   SYNC   op 0:10  C 11
 * The bits a format does not name are reserved: programs should have zeros there, whether
 * the processor checks them or not (ISA, Table ii). They are ignored here.
 */
#ifndef UAM_SPU_OPC_H
#define UAM_SPU_OPC_H

#include <stdint.h>


/* Section 3, memory: load/store */
#define SPU_OPS_MEMORY(X) \
    X(lqd,      RI10,  00110100) \
    X(lqx,      RR,    00111000100) \
    X(lqa,      RI16,  001100001) \
    X(lqr,      RI16,  001100111) \
    X(stqd,     RI10,  00100100) \
    X(stqx,     RR,    00101000100) \
    X(stqa,     RI16,  001000001) \
    X(stqr,     RI16,  001000111) \
    X(cbd,      RI7,   00111110100) \
    X(cbx,      RR,    00111010100) \
    X(chd,      RI7,   00111110101) \
    X(chx,      RR,    00111010101) \
    X(cwd,      RI7,   00111110110) \
    X(cwx,      RR,    00111010110) \
    X(cdd,      RI7,   00111110111) \
    X(cdx,      RR,    00111010111)

/* Section 4, constant formation */
#define SPU_OPS_CONST(X) \
    X(ilh,      RI16,  010000011) \
    X(ilhu,     RI16,  010000010) \
    X(il,       RI16,  010000001) \
    X(ila,      RI18,  0100001) \
    X(iohl,     RI16,  011000001) \
    X(fsmbi,    RI16,  001100101)

/* Section 5, integer and logical */
#define SPU_OPS_INTEGER(X) \
    X(ah,       RR,    00011001000) \
    X(ahi,      RI10,  00011101) \
    X(a,        RR,    00011000000) \
    X(ai,       RI10,  00011100) \
    X(sfh,      RR,    00001001000) \
    X(sfhi,     RI10,  00001101) \
    X(sf,       RR,    00001000000) \
    X(sfi,      RI10,  00001100) \
    X(addx,     RR,    01101000000) \
    X(cg,       RR,    00011000010) \
    X(cgx,      RR,    01101000010) \
    X(sfx,      RR,    01101000001) \
    X(bg,       RR,    00001000010) \
    X(bgx,      RR,    01101000011) \
    X(mpy,      RR,    01111000100) \
    X(mpyu,     RR,    01111001100) \
    X(mpyi,     RI10,  01110100) \
    X(mpyui,    RI10,  01110101) \
    X(mpya,     RRR,   1100) \
    X(mpyh,     RR,    01111000101) \
    X(mpys,     RR,    01111000111) \
    X(mpyhh,    RR,    01111000110) \
    X(mpyhha,   RR,    01101000110) \
    X(mpyhhu,   RR,    01111001110) \
    X(mpyhhau,  RR,    01101001110) \
    X(clz,      RR2,   01010100101) \
    X(cntb,     RR2,   01010110100) \
    X(fsmb,     RR2,   00110110110) \
    X(fsmh,     RR2,   00110110101) \
    X(fsm,      RR2,   00110110100) \
    X(gbb,      RR2,   00110110010) \
    X(gbh,      RR2,   00110110001) \
    X(gb,       RR2,   00110110000) \
    X(avgb,     RR,    00011010011) \
    X(absdb,    RR,    00001010011) \
    X(sumb,     RR,    01001010011) \
    X(xsbh,     RR2,   01010110110) \
    X(xshw,     RR2,   01010101110) \
    X(xswd,     RR2,   01010100110) \
    X(and,      RR,    00011000001) \
    X(andc,     RR,    01011000001) \
    X(andbi,    RI10,  00010110) \
    X(andhi,    RI10,  00010101) \
    X(andi,     RI10,  00010100) \
    X(or,       RR,    00001000001) \
    X(orc,      RR,    01011001001) \
    X(orbi,     RI10,  00000110) \
    X(orhi,     RI10,  00000101) \
    X(ori,      RI10,  00000100) \
    X(orx,      RR2,   00111110000) \
    X(xor,      RR,    01001000001) \
    X(xorbi,    RI10,  01000110) \
    X(xorhi,    RI10,  01000101) \
    X(xori,     RI10,  01000100) \
    X(nand,     RR,    00011001001) \
    X(nor,      RR,    00001001001) \
    X(eqv,      RR,    01001001001) \
    X(selb,     RRR,   1000) \
    X(shufb,    RRR,   1011)

/* Section 6, shift and rotate */
#define SPU_OPS_SHIFT(X) \
    X(shlh,     RR,    00001011111) \
    X(shlhi,    RI7,   00001111111) \
    X(shl,      RR,    00001011011) \
    X(shli,     RI7,   00001111011) \
    X(shlqbi,   RR,    00111011011) \
    X(shlqbii,  RI7,   00111111011) \
    X(shlqby,   RR,    00111011111) \
    X(shlqbyi,  RI7,   00111111111) \
    X(shlqbybi, RR,    00111001111) \
    X(roth,     RR,    00001011100) \
    X(rothi,    RI7,   00001111100) \
    X(rot,      RR,    00001011000) \
    X(roti,     RI7,   00001111000) \
    X(rotqby,   RR,    00111011100) \
    X(rotqbyi,  RI7,   00111111100) \
    X(rotqbybi, RR,    00111001100) \
    X(rotqbi,   RR,    00111011000) \
    X(rotqbii,  RI7,   00111111000) \
    X(rothm,    RR,    00001011101) \
    X(rothmi,   RI7,   00001111101) \
    X(rotm,     RR,    00001011001) \
    X(rotmi,    RI7,   00001111001) \
    X(rotqmby,  RR,    00111011101) \
    X(rotqmbyi, RI7,   00111111101) \
    X(rotqmbybi,RR,    00111001101) \
    X(rotqmbi,  RR,    00111011001) \
    X(rotqmbii, RI7,   00111111001) \
    X(rotmah,   RR,    00001011110) \
    X(rotmahi,  RI7,   00001111110) \
    X(rotma,    RR,    00001011010) \
    X(rotmai,   RI7,   00001111010)

/* Section 7, compare, branch and halt */
#define SPU_OPS_COMPARE(X) \
    X(heq,      RR,    01111011000) \
    X(heqi,     RI10,  01111111) \
    X(hgt,      RR,    01001011000) \
    X(hgti,     RI10,  01001111) \
    X(hlgt,     RR,    01011011000) \
    X(hlgti,    RI10,  01011111) \
    X(ceqb,     RR,    01111010000) \
    X(ceqbi,    RI10,  01111110) \
    X(ceqh,     RR,    01111001000) \
    X(ceqhi,    RI10,  01111101) \
    X(ceq,      RR,    01111000000) \
    X(ceqi,     RI10,  01111100) \
    X(cgtb,     RR,    01001010000) \
    X(cgtbi,    RI10,  01001110) \
    X(cgth,     RR,    01001001000) \
    X(cgthi,    RI10,  01001101) \
    X(cgt,      RR,    01001000000) \
    X(cgti,     RI10,  01001100) \
    X(clgtb,    RR,    01011010000) \
    X(clgtbi,   RI10,  01011110) \
    X(clgth,    RR,    01011001000) \
    X(clgthi,   RI10,  01011101) \
    X(clgt,     RR,    01011000000) \
    X(clgti,    RI10,  01011100) \
    X(br,       RI16N, 001100100) \
    X(bra,      RI16N, 001100000) \
    X(brsl,     RI16,  001100110) \
    X(brasl,    RI16,  001100010) \
    X(bi,       BI1,   00110101000) \
    X(iret,     BI1,   00110101010) \
    X(bisled,   BI,    00110101011) \
    X(bisl,     BI,    00110101001) \
    X(brnz,     RI16,  001000010) \
    X(brz,      RI16,  001000000) \
    X(brhnz,    RI16,  001000110) \
    X(brhz,     RI16,  001000100) \
    X(biz,      BI,    00100101000) \
    X(binz,     BI,    00100101001) \
    X(bihz,     BI,    00100101010) \
    X(bihnz,    BI,    00100101011)

/* Section 8, hint for branch */
#define SPU_OPS_HINT(X) \
    X(hbr,      HBR,   00110101100) \
    X(hbra,     HBI,   0001000) \
    X(hbrr,     HBI,   0001001)

/* Section 9, floating point */
#define SPU_OPS_FLOAT(X) \
    X(fa,       RR,    01011000100) \
    X(dfa,      RR,    01011001100) \
    X(fs,       RR,    01011000101) \
    X(dfs,      RR,    01011001101) \
    X(fm,       RR,    01011000110) \
    X(dfm,      RR,    01011001110) \
    X(fma,      RRR,   1110) \
    X(dfma,     RR,    01101011100) \
    X(fnms,     RRR,   1101) \
    X(dfnms,    RR,    01101011110) \
    X(fms,      RRR,   1111) \
    X(dfms,     RR,    01101011101) \
    X(dfnma,    RR,    01101011111) \
    X(frest,    RR2,   00110111000) \
    X(frsqest,  RR2,   00110111001) \
    X(fi,       RR,    01111010100) \
    X(csflt,    RI8,   0111011010) \
    X(cflts,    RI8,   0111011000) \
    X(cuflt,    RI8,   0111011011) \
    X(cfltu,    RI8,   0111011001) \
    X(frds,     RR2,   01110111001) \
    X(fesd,     RR2,   01110111000) \
    X(dfceq,    RR,    01111000011) \
    X(dfcmeq,   RR,    01111001011) \
    X(dfcgt,    RR,    01011000011) \
    X(dfcmgt,   RR,    01011001011) \
    X(dftsv,    RI7,   01110111111) \
    X(fceq,     RR,    01111000010) \
    X(fcmeq,    RR,    01111001010) \
    X(fcgt,     RR,    01011000010) \
    X(fcmgt,    RR,    01011001010) \
    X(fscrwr,   RR2,   01110111010) \
    X(fscrrd,   RT,    01110011000)

/* Section 10, control */
#define SPU_OPS_CONTROL(X) \
    X(stop,     STOP,  00000000000) \
    X(stopd,    RR,    00101000000) \
    X(lnop,     NONE,  00000000001) \
    X(nop,      RT,    01000000001) \
    X(sync,     SYNC,  00000000010) \
    X(dsync,    NONE,  00000000011) \
    X(mfspr,    RR2,   00000001100) \
    X(mtspr,    RR2,   00100001100)

/* Section 11, channel */
#define SPU_OPS_CHANNEL(X) \
    X(rdch,     RR2,   00000001101) \
    X(rchcnt,   RR2,   00000001111) \
    X(wrch,     RR2,   00100001101)

#define SPU_OPS(X)                                                                  \
    SPU_OPS_MEMORY(X) SPU_OPS_CONST(X) SPU_OPS_INTEGER(X) SPU_OPS_SHIFT(X)          \
    SPU_OPS_COMPARE(X) SPU_OPS_HINT(X) SPU_OPS_FLOAT(X) SPU_OPS_CONTROL(X)          \
    SPU_OPS_CHANNEL(X)

/* An opcode's binary digits as a number: written after a 0 they are an octal constant, whose
 * digits are three bits apart. */
#define SPU_BIN(digits) SPU_BIN_(0##digits##ull)
#define SPU_BIN_(o)                                                                 \
    ((unsigned)(((o) >> 0 & 1) | ((o) >> 3 & 1) << 1 | ((o) >> 6 & 1) << 2          \
                | ((o) >> 9 & 1) << 3 | ((o) >> 12 & 1) << 4 | ((o) >> 15 & 1) << 5 \
                | ((o) >> 18 & 1) << 6 | ((o) >> 21 & 1) << 7 | ((o) >> 24 & 1) << 8 \
                | ((o) >> 27 & 1) << 9 | ((o) >> 30 & 1) << 10))

/* The formats and how many bits their opcodes have. */
#define SPU_FORMATS(X)                                                              \
    X(RR, 11) X(RR2, 11) X(RT, 11) X(NONE, 11) X(RRR, 4) X(RI7, 11) X(RI8, 10)      \
    X(RI10, 8) X(RI16, 9) X(RI16N, 9) X(RI18, 7) X(BI, 11) X(BI1, 11) X(HBR, 11)    \
    X(HBI, 7) X(STOP, 11) X(SYNC, 11)

typedef enum spu_format {
#define X(name, bits) SPU_FMT_##name,
    SPU_FORMATS(X)
#undef X
} spu_format;

enum {
#define X(name, bits) SPU_OPBITS_##name = bits,
    SPU_FORMATS(X)
#undef X
};

typedef enum spu_op {
    SPU_OP_INVALID,
#define X(name, fmt, op) SPU_OP_##name,
    SPU_OPS(X)
#undef X
    SPU_OP__COUNT
} spu_op;

/* A decoded instruction. The fields its format does not have are 0. */
typedef struct spu_insn {
    spu_op  op;
    uint8_t rt, ra, rb, rc;
    uint8_t feature;     /* SPU_F_* of the indirect branches, hbr and sync */
    /* I7, I10 and I16 sign-extended, I8 and I18 as they are, the stop and signal type;
     * HBI's I16. An instruction that takes the field without its sign, or only its low
     * bits, masks it. */
    int32_t imm;
    int16_t ro;          /* HBR, HBI: ROH || ROL sign-extended, a distance in words */
} spu_insn;

#define SPU_F_D 1u   /* indirect branch: disable interrupts at the target */
#define SPU_F_E 2u   /* indirect branch: enable interrupts at the target */
#define SPU_F_P 4u   /* hbr: a hint to prefetch, not of a branch */
#define SPU_F_C 8u   /* sync: synchronise the channels first */

/* spu_decode.c: a pure function of the word, SPU_OP_INVALID (with every field 0) for one
 * that is no instruction. */
spu_insn    spu_decode(uint32_t word);
spu_format  spu_op_format(spu_op op);    /* of a valid op */
const char *spu_op_name(spu_op op);      /* its mnemonic; "invalid" */

#endif /* UAM_SPU_OPC_H */
