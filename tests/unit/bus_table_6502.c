/*
 * bus_table_6502.c - An independent bus-cycle table of the 6502 family, for the stepped
 * interpreter (src/include/uam/stepped.h): for every opcode of every model, the cycles of
 * one execution (kind, address, dummy), the page crossings and branch outcomes computed
 * from the registers at the instruction's start and the bytes read so far.
 *
 * Sources.
 *   [MOS]   MOS MCS6500 Microcomputer Family Hardware Manual, appendix A: the summary of
 *           single-cycle execution (each addressing mode and instruction class, cycle by
 *           cycle: the address bus, the data bus, R/W).
 *   [WDC]   WDC W65C02S data sheet: the opcode matrix (bytes and cycles of every opcode,
 *           the unused ones included), the addressing-mode table with its cycle-by-cycle
 *           listing (address, R/W; "IO" for internal cycles) and its notes (add 1 for a
 *           page crossing, add 1 in decimal mode for ADC and SBC; RMW abs,X 6 + crossing).
 *   [RW]    Rockwell R65C02 data sheet: the instruction matrix and the table of operational
 *           differences from the NMOS part (an indexed page crossing reads the last
 *           instruction byte instead of the invalid address; read-modify-write reads its
 *           address twice instead of writing it twice; JMP (abs) one cycle longer and
 *           correct across a page; decimal ADC/SBC one cycle longer).
 *   The NMOS undocumented opcodes appear in none of these: they are decoded by the
 *   processor's addressing-mode logic, so each is given the [MOS] listing of its mode and
 *   class (read, write, read-modify-write).
 *
 * Conventions (stepped.h).
 *   Cycle 0 is the opcode fetch. Every read of the code stream (operands, the byte after a
 *   1-byte opcode, a branch's reads at the pc, a 65C02 re-reading an instruction byte) is
 *   FETCH. Every other read or write is READ/WRITE with its address, dummy when its value
 *   is dropped or the write is not the result. Internal cycles with no address stated are
 *   INTERNAL. poll = n - 2 (the cycle before the last), 0 for 1- and 2-cycle instructions,
 *   except a taken branch that crosses no page (poll 0: it does not poll in its added
 *   cycle, so an interrupt waits one instruction); a taken branch that crosses polls again
 *   (n - 2).
 *
 * Layout. Templates (T_*) are lists of cycles with a symbolic address (S_*) and a condition
 * (C_*: always, on an index page crossing, on a taken branch, ...); one opcode table per
 * family (nmos_ops, cmos_ops: all 256 opcodes each) names a kind (K_*, mode + class) and the
 * index register; kind_nmos/kind_cmos map a kind to its template; the model differences
 * that are not a family's (bit operations, WAI/STP, RMW abs,X timing, decimal) are applied
 * in plan(). resolve() turns a symbolic address into a bus address from the state and val[].
 *
 * Not established (the documentation is unclear or silent; what this table chooses):
 *   1. CMOS indexed extra cycles: abs,X / abs,Y (the read's crossing cycle, the store's
 *      and the RMW's extra cycle) are FETCH at pc+2, the last instruction byte ([RW]; [WDC]
 *      lists PC+2 there). For (zp),Y the "last instruction byte" is pc+1: FETCH at pc+1;
 *      neither data sheet states the address of that cycle for (zp),Y explicitly.
 *      For a CMOS store abs,X / abs,Y / (zp),Y that crosses no page the same pc+2 / pc+1
 *      FETCH is assumed.
 *   2. CMOS zp,X / zp,Y and (zp,X): the cycle in which the index is added is FETCH at
 *      pc+1 ([WDC] lists PC+1 as IO there; [RW] says only that no invalid address is read).
 *   3. RMW abs,X on CMOS: W65C02S timing 6 cycles, 7 on a page crossing ([WDC]); R65C02
 *      timing 7 always (its matrix). The extra cycle is FETCH pc+2 on both. Whether INC
 *      and DEC abs,X differ from the shifts there is not stated: all six are treated alike.
 *   4. CMOS JMP (abs) and JMP (abs,X): the extra cycle is cycle 3, FETCH at pc+2, before
 *      the two pointer reads ([WDC] listing as read); the pointer is read across the page.
 *   5. CMOS decimal ADC/SBC: the extra cycle is appended after the data read as INTERNAL;
 *      the data sheets give only "+1 cycle", not its place or its address.
 *   6. Branches on CMOS: the page-crossing cycle's address is not given; this table puts
 *      the target's low byte in next's page there, as on NMOS (FETCH either way, so no
 *      access). Whether the 65C02 shares the NMOS poll rule of taken branches is not stated:
 *      the NMOS rule is applied to every model, BRA included.
 *   7. BBR/BBS (zp, rel): 0F 1F 2R(zp) 3R(zp, dummy) 4F(pc+2) [taken: 5F(next)] [crossing:
 *      6F(next.wrong-page)]: 5 cycles, +1 taken, +1 more crossing ([RW] counts). The
 *      dummy second zero-page read in cycle 3 and the addresses of the taken cycles are
 *      not established; poll is the default n - 2 (no statement for these).
 *   8. CMOS unused opcodes: the data sheets give bytes and cycles only. x2 (02 22 42 62 82
 *      C2 E2): 2 bytes 2 cycles, 0F 1F. x3 and xB (and on R65C02 CB, DB; without bit
 *      operations x7, xF): 1 byte 1 cycle, 0F, poll 0. 44: 0F 1F 2I. 54 D4 F4: 0F 1F 2I 3I.
 *      DC FC: 0F 1F 2F 3I. 5C: 0F 1F 2F then five I. Whether these read memory in the
 *      internal cycles is not established (the conservative choice: they do not).
 *      That the R65C02's 1-byte NOPs take 1 cycle like the W65C02S's is assumed.
 *   9. WAI and STP: 3 cycles ([WDC] matrix), 0F 1F(pc+1) 2F(pc+1), then the wait or the
 *      stop; the address of cycle 2 (IO) is taken as pc+1.
 *  10. NMOS JAM (02 12 22 32 42 52 62 72 92 B2 D2 F2): 0F 1F(pc+1), then the processor
 *      stops; what is on the bus afterwards is undocumented. n = 2.
 *  11. NMOS undocumented opcodes: cycles of their mode and class (see Sources). For SHA,
 *      SHX, SHY, TAS on a page crossing the write's high address byte is replaced by the
 *      value stored (register & (base high + 1)), as observed on NMOS parts; without a
 *      crossing the address is the plain effective address. XAA, LXA, ANC, ALR, ARR, SBX,
 *      SBC 0xEB are immediates (2 cycles); LAS abs,Y a read.
 *  12. BRK polls at the default n - 2 (the data sheets say nothing of its poll).
 *  13. A 1-cycle instruction (CMOS NOPs) has poll 0 (n - 2 does not exist).
 */
#include "bus_table_6502.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "uam/isa.h"
#include "uam/isa/m6502.h"
#include "uam/machine_core.h"

/* ------------------------------------------------------------------------------------- */
/* State kept between begin and plan.                                                     */

typedef struct bt_state {
    uint16_t pc;
    uint8_t  op, b1, b2;
    uint8_t  a, x, y, s, p;
    uint8_t  cmos, decimal, bitops, wai_stp, wdc_timing;
} bt_state;

_Static_assert(sizeof(bt_state) <= UAM_BUS_TABLE_STATE, "bt_state too large");

/* ------------------------------------------------------------------------------------- */
/* Templates.                                                                             */

enum src {          /* the symbolic address of a cycle */
    S_NONE,
    S_PC, S_PC1, S_PC2,         /* the code stream */
    S_NEXT, S_NEXT_WRONG,       /* a branch's next instruction; its target's low byte there */
    S_RET,                      /* RTS: the pulled address */
    S_ZPBASE,                   /* the zero-page operand (b1) as the base of an index */
    S_EA, S_EA_WRONG,           /* the effective address; base + index, carry dropped */
    S_PTR_LO, S_PTR_HI,         /* a pointer's two bytes */
    S_STK0, S_STKM1, S_STKM2,   /* 0x100 | S, S - 1, S - 2 */
    S_STKP1, S_STKP2, S_STKP3,  /* 0x100 | S + 1 .. S + 3 */
    S_VEC_LO, S_VEC_HI,
};

enum cond {
    C_ALL,      /* always */
    C_CROSS,    /* the indexed effective address is in another page than its base */
    C_RMWX,     /* CMOS RMW abs,X extra cycle: on a crossing (W65C02S), always (R65C02) */
    C_TAKEN,    /* the branch is taken */
    C_BCROSS,   /* the branch is taken and its target is in another page than next */
};

enum mode {         /* how S_EA, S_PTR_* and the branch addresses are computed */
    M_NONE, M_ZP, M_ZPI, M_ABS, M_ABSI, M_IZX, M_IZY, M_IZP, M_JMPI, M_JMPIX, M_BR, M_BBR,
};

enum pollrule { P_DEF, P_BR };

#define END 0xFFu
typedef struct tcyc { uint8_t kind, dummy, src, cond; } tcyc;
typedef struct tmpl { uint8_t mode, poll; tcyc c[10]; } tmpl;

#define F_(s)      { UAM_BC_FETCH, 0, s, C_ALL }
#define Fc(s, c)   { UAM_BC_FETCH, 0, s, c }
#define R_(s)      { UAM_BC_READ, 0, s, C_ALL }
#define RD(s)      { UAM_BC_READ, 1, s, C_ALL }
#define RDc(s, c)  { UAM_BC_READ, 1, s, c }
#define W_(s)      { UAM_BC_WRITE, 0, s, C_ALL }
#define WD(s)      { UAM_BC_WRITE, 1, s, C_ALL }
#define I_         { UAM_BC_INTERNAL, 0, S_NONE, C_ALL }
#define E_         { END, 0, 0, 0 }

/* --- shared by every model --- */

/* [MOS] A.1 single byte (implied, accumulator): the next byte is read and dropped. */
static const tmpl T_IMPL = { M_NONE, P_DEF, { F_(S_PC), F_(S_PC1), E_ } };
/* [MOS] A.2 immediate. */
static const tmpl T_IMM = { M_NONE, P_DEF, { F_(S_PC), F_(S_PC1), E_ } };
/* [MOS] A.3 zero page, read and write. */
static const tmpl T_ZP_R = { M_ZP, P_DEF, { F_(S_PC), F_(S_PC1), R_(S_EA), E_ } };
static const tmpl T_ZP_W = { M_ZP, P_DEF, { F_(S_PC), F_(S_PC1), W_(S_EA), E_ } };
/* [MOS] A.4 absolute, read and write. */
static const tmpl T_ABS_R = { M_ABS, P_DEF, { F_(S_PC), F_(S_PC1), F_(S_PC2), R_(S_EA), E_ } };
static const tmpl T_ABS_W = { M_ABS, P_DEF, { F_(S_PC), F_(S_PC1), F_(S_PC2), W_(S_EA), E_ } };
/* [MOS] A.5.1 / A.5.3 push (PHA, PHP; PHX, PHY on CMOS). */
static const tmpl T_PUSH = { M_NONE, P_DEF, { F_(S_PC), F_(S_PC1), W_(S_STK0), E_ } };
/* [MOS] A.5.2 / A.5.4 pull (PLA, PLP; PLX, PLY on CMOS): S on the bus while it is incremented. */
static const tmpl T_PULL = { M_NONE, P_DEF,
    { F_(S_PC), F_(S_PC1), RD(S_STK0), R_(S_STKP1), E_ } };
/* [MOS] A.5.5 JSR: low address, stack (internal), push PCH, push PCL, high address. */
static const tmpl T_JSR = { M_NONE, P_DEF,
    { F_(S_PC), F_(S_PC1), RD(S_STK0), W_(S_STK0), W_(S_STKM1), F_(S_PC2), E_ } };
/* [MOS] A.5.6 BRK: pushes PCH, PCL, P; the vector at 0xFFFE/0xFFFF. */
static const tmpl T_BRK = { M_NONE, P_DEF,
    { F_(S_PC), F_(S_PC1), W_(S_STK0), W_(S_STKM1), W_(S_STKM2), R_(S_VEC_LO), R_(S_VEC_HI),
      E_ } };
/* [MOS] A.5.7 RTI: P, PCL, PCH. */
static const tmpl T_RTI = { M_NONE, P_DEF,
    { F_(S_PC), F_(S_PC1), RD(S_STK0), R_(S_STKP1), R_(S_STKP2), R_(S_STKP3), E_ } };
/* [MOS] A.5.8 JMP absolute. */
static const tmpl T_JMP = { M_NONE, P_DEF, { F_(S_PC), F_(S_PC1), F_(S_PC2), E_ } };
/* [MOS] A.5.10 RTS: PCL, PCH, then the pulled address is read and incremented. */
static const tmpl T_RTS = { M_NONE, P_DEF,
    { F_(S_PC), F_(S_PC1), RD(S_STK0), R_(S_STKP1), R_(S_STKP2), F_(S_RET), E_ } };
/* [MOS] A.5.9 branches: offset; taken: next opcode read, PCL added; crossing: the
 * uncarried address read, PCH fixed. [WDC]/[RW] BRA the same, always taken. */
static const tmpl T_BR = { M_BR, P_BR,
    { F_(S_PC), F_(S_PC1), Fc(S_NEXT, C_TAKEN), Fc(S_NEXT_WRONG, C_BCROSS), E_ } };

/* --- NMOS --- */

/* [MOS] A.3 / A.4 read-modify-write: read, the unmodified byte written back, the result. */
static const tmpl T_N_ZP_M = { M_ZP, P_DEF,
    { F_(S_PC), F_(S_PC1), R_(S_EA), WD(S_EA), W_(S_EA), E_ } };
static const tmpl T_N_ABS_M = { M_ABS, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), R_(S_EA), WD(S_EA), W_(S_EA), E_ } };
/* [MOS] A.3 zero page indexed: the base is read while the index is added. */
static const tmpl T_N_ZPI_R = { M_ZPI, P_DEF,
    { F_(S_PC), F_(S_PC1), RD(S_ZPBASE), R_(S_EA), E_ } };
static const tmpl T_N_ZPI_W = { M_ZPI, P_DEF,
    { F_(S_PC), F_(S_PC1), RD(S_ZPBASE), W_(S_EA), E_ } };
static const tmpl T_N_ZPI_M = { M_ZPI, P_DEF,
    { F_(S_PC), F_(S_PC1), RD(S_ZPBASE), R_(S_EA), WD(S_EA), W_(S_EA), E_ } };
/* [MOS] A.4 absolute indexed: the uncarried address is read; a read stops there when no
 * page is crossed, a store or RMW always reads it and then uses the carried address. */
static const tmpl T_N_ABSI_R = { M_ABSI, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), RDc(S_EA_WRONG, C_CROSS), R_(S_EA), E_ } };
static const tmpl T_N_ABSI_W = { M_ABSI, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), RD(S_EA_WRONG), W_(S_EA), E_ } };
static const tmpl T_N_ABSI_M = { M_ABSI, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), RD(S_EA_WRONG), R_(S_EA), WD(S_EA), W_(S_EA), E_ } };
/* [MOS] A.3 (zp,X): base read while X is added, the pointer (zero-page wrap), the data. */
static const tmpl T_N_IZX_R = { M_IZX, P_DEF,
    { F_(S_PC), F_(S_PC1), RD(S_ZPBASE), R_(S_PTR_LO), R_(S_PTR_HI), R_(S_EA), E_ } };
static const tmpl T_N_IZX_W = { M_IZX, P_DEF,
    { F_(S_PC), F_(S_PC1), RD(S_ZPBASE), R_(S_PTR_LO), R_(S_PTR_HI), W_(S_EA), E_ } };
static const tmpl T_N_IZX_M = { M_IZX, P_DEF,
    { F_(S_PC), F_(S_PC1), RD(S_ZPBASE), R_(S_PTR_LO), R_(S_PTR_HI), R_(S_EA), WD(S_EA),
      W_(S_EA), E_ } };
/* [MOS] A.3 (zp),Y: the pointer, then as absolute indexed. */
static const tmpl T_N_IZY_R = { M_IZY, P_DEF,
    { F_(S_PC), F_(S_PC1), R_(S_PTR_LO), R_(S_PTR_HI), RDc(S_EA_WRONG, C_CROSS), R_(S_EA),
      E_ } };
static const tmpl T_N_IZY_W = { M_IZY, P_DEF,
    { F_(S_PC), F_(S_PC1), R_(S_PTR_LO), R_(S_PTR_HI), RD(S_EA_WRONG), W_(S_EA), E_ } };
static const tmpl T_N_IZY_M = { M_IZY, P_DEF,
    { F_(S_PC), F_(S_PC1), R_(S_PTR_LO), R_(S_PTR_HI), RD(S_EA_WRONG), R_(S_EA), WD(S_EA),
      W_(S_EA), E_ } };
/* [MOS] A.5.8 JMP indirect: the pointer's high byte from the same page. */
static const tmpl T_N_JMPI = { M_JMPI, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), R_(S_PTR_LO), R_(S_PTR_HI), E_ } };
/* JAM: opcode, next byte, then the processor stops (not established, head note 10). */
static const tmpl T_N_JAM = { M_NONE, P_DEF, { F_(S_PC), F_(S_PC1), E_ } };

/* --- CMOS (W65C02S, R65C02) --- */

/* [WDC]/[RW] read-modify-write: the address read twice, the result written once. */
static const tmpl T_C_ZP_M = { M_ZP, P_DEF,
    { F_(S_PC), F_(S_PC1), R_(S_EA), RD(S_EA), W_(S_EA), E_ } };
static const tmpl T_C_ABS_M = { M_ABS, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), R_(S_EA), RD(S_EA), W_(S_EA), E_ } };
/* [WDC] zero page indexed: PC+1 while the index is added (head note 2). */
static const tmpl T_C_ZPI_R = { M_ZPI, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC1), R_(S_EA), E_ } };
static const tmpl T_C_ZPI_W = { M_ZPI, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC1), W_(S_EA), E_ } };
static const tmpl T_C_ZPI_M = { M_ZPI, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC1), R_(S_EA), RD(S_EA), W_(S_EA), E_ } };
/* [WDC]/[RW] absolute indexed: the last instruction byte re-read in the extra cycle
 * (head notes 1, 3). */
static const tmpl T_C_ABSI_R = { M_ABSI, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), Fc(S_PC2, C_CROSS), R_(S_EA), E_ } };
static const tmpl T_C_ABSI_W = { M_ABSI, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), F_(S_PC2), W_(S_EA), E_ } };
static const tmpl T_C_ABSI_M = { M_ABSI, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), Fc(S_PC2, C_RMWX), R_(S_EA), RD(S_EA), W_(S_EA), E_ } };
/* [WDC] (zp,X): PC+1 while X is added. */
static const tmpl T_C_IZX_R = { M_IZX, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC1), R_(S_PTR_LO), R_(S_PTR_HI), R_(S_EA), E_ } };
static const tmpl T_C_IZX_W = { M_IZX, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC1), R_(S_PTR_LO), R_(S_PTR_HI), W_(S_EA), E_ } };
/* [WDC]/[RW] (zp),Y: the extra cycle re-reads the last instruction byte (head note 1). */
static const tmpl T_C_IZY_R = { M_IZY, P_DEF,
    { F_(S_PC), F_(S_PC1), R_(S_PTR_LO), R_(S_PTR_HI), Fc(S_PC1, C_CROSS), R_(S_EA), E_ } };
static const tmpl T_C_IZY_W = { M_IZY, P_DEF,
    { F_(S_PC), F_(S_PC1), R_(S_PTR_LO), R_(S_PTR_HI), F_(S_PC1), W_(S_EA), E_ } };
/* [WDC] (zp): the pointer (zero-page wrap), the data. */
static const tmpl T_C_IZP_R = { M_IZP, P_DEF,
    { F_(S_PC), F_(S_PC1), R_(S_PTR_LO), R_(S_PTR_HI), R_(S_EA), E_ } };
static const tmpl T_C_IZP_W = { M_IZP, P_DEF,
    { F_(S_PC), F_(S_PC1), R_(S_PTR_LO), R_(S_PTR_HI), W_(S_EA), E_ } };
/* [WDC]/[RW] JMP (abs): one cycle more, the pointer read across a page (head note 4). */
static const tmpl T_C_JMPI = { M_JMPI, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), F_(S_PC2), R_(S_PTR_LO), R_(S_PTR_HI), E_ } };
/* [WDC] JMP (abs,X): X added in cycle 3, then the pointer. */
static const tmpl T_C_JMPIX = { M_JMPIX, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), F_(S_PC2), R_(S_PTR_LO), R_(S_PTR_HI), E_ } };
/* [RW]/[WDC] BBR/BBS zp,rel (head note 7). */
static const tmpl T_C_BBR = { M_BBR, P_DEF,
    { F_(S_PC), F_(S_PC1), R_(S_EA), RD(S_EA), F_(S_PC2), Fc(S_NEXT, C_TAKEN),
      Fc(S_NEXT_WRONG, C_BCROSS), E_ } };
/* [WDC] WAI, STP: 3 cycles to the wait or the stop (head note 9). */
static const tmpl T_C_WAIT = { M_NONE, P_DEF, { F_(S_PC), F_(S_PC1), F_(S_PC1), E_ } };
/* [WDC] unused opcodes as NOPs (head note 8). */
static const tmpl T_C_NOP1 = { M_NONE, P_DEF, { F_(S_PC), E_ } };
static const tmpl T_C_NOP_ZP = { M_NONE, P_DEF, { F_(S_PC), F_(S_PC1), I_, E_ } };
static const tmpl T_C_NOP_ZPX = { M_NONE, P_DEF, { F_(S_PC), F_(S_PC1), I_, I_, E_ } };
static const tmpl T_C_NOP_ABS = { M_NONE, P_DEF, { F_(S_PC), F_(S_PC1), F_(S_PC2), I_, E_ } };
static const tmpl T_C_NOP_5C = { M_NONE, P_DEF,
    { F_(S_PC), F_(S_PC1), F_(S_PC2), I_, I_, I_, I_, I_, E_ } };

/* ------------------------------------------------------------------------------------- */
/* Kinds (mode + class) and the opcode tables.                                            */

enum kind {
    K_IMPL, K_IMM,
    K_ZP_R, K_ZP_W, K_ZP_M,
    K_ABS_R, K_ABS_W, K_ABS_M,
    K_ZPI_R, K_ZPI_W, K_ZPI_M,
    K_ABSI_R, K_ABSI_W, K_ABSI_M,
    K_IZX_R, K_IZX_W, K_IZX_M,
    K_IZY_R, K_IZY_W, K_IZY_M,
    K_IZP_R, K_IZP_W,
    K_PUSH, K_PULL, K_JSR, K_RTS, K_RTI, K_BRK, K_JMP, K_JMPI, K_JMPIX, K_BR, K_BBR,
    K_JAM, K_WAIT, K_NOP1, K_NOP_ZP, K_NOP_ZPX, K_NOP_ABS, K_NOP_5C,
    K__COUNT
};

static const tmpl *const kind_nmos[K__COUNT] = {
    [K_IMPL] = &T_IMPL, [K_IMM] = &T_IMM,
    [K_ZP_R] = &T_ZP_R, [K_ZP_W] = &T_ZP_W, [K_ZP_M] = &T_N_ZP_M,
    [K_ABS_R] = &T_ABS_R, [K_ABS_W] = &T_ABS_W, [K_ABS_M] = &T_N_ABS_M,
    [K_ZPI_R] = &T_N_ZPI_R, [K_ZPI_W] = &T_N_ZPI_W, [K_ZPI_M] = &T_N_ZPI_M,
    [K_ABSI_R] = &T_N_ABSI_R, [K_ABSI_W] = &T_N_ABSI_W, [K_ABSI_M] = &T_N_ABSI_M,
    [K_IZX_R] = &T_N_IZX_R, [K_IZX_W] = &T_N_IZX_W, [K_IZX_M] = &T_N_IZX_M,
    [K_IZY_R] = &T_N_IZY_R, [K_IZY_W] = &T_N_IZY_W, [K_IZY_M] = &T_N_IZY_M,
    [K_PUSH] = &T_PUSH, [K_PULL] = &T_PULL, [K_JSR] = &T_JSR, [K_RTS] = &T_RTS,
    [K_RTI] = &T_RTI, [K_BRK] = &T_BRK, [K_JMP] = &T_JMP, [K_JMPI] = &T_N_JMPI,
    [K_BR] = &T_BR, [K_JAM] = &T_N_JAM,
};

static const tmpl *const kind_cmos[K__COUNT] = {
    [K_IMPL] = &T_IMPL, [K_IMM] = &T_IMM,
    [K_ZP_R] = &T_ZP_R, [K_ZP_W] = &T_ZP_W, [K_ZP_M] = &T_C_ZP_M,
    [K_ABS_R] = &T_ABS_R, [K_ABS_W] = &T_ABS_W, [K_ABS_M] = &T_C_ABS_M,
    [K_ZPI_R] = &T_C_ZPI_R, [K_ZPI_W] = &T_C_ZPI_W, [K_ZPI_M] = &T_C_ZPI_M,
    [K_ABSI_R] = &T_C_ABSI_R, [K_ABSI_W] = &T_C_ABSI_W, [K_ABSI_M] = &T_C_ABSI_M,
    [K_IZX_R] = &T_C_IZX_R, [K_IZX_W] = &T_C_IZX_W,
    [K_IZY_R] = &T_C_IZY_R, [K_IZY_W] = &T_C_IZY_W,
    [K_IZP_R] = &T_C_IZP_R, [K_IZP_W] = &T_C_IZP_W,
    [K_PUSH] = &T_PUSH, [K_PULL] = &T_PULL, [K_JSR] = &T_JSR, [K_RTS] = &T_RTS,
    [K_RTI] = &T_RTI, [K_BRK] = &T_BRK, [K_JMP] = &T_JMP, [K_JMPI] = &T_C_JMPI,
    [K_JMPIX] = &T_C_JMPIX, [K_BR] = &T_BR, [K_BBR] = &T_C_BBR, [K_WAIT] = &T_C_WAIT,
    [K_NOP1] = &T_C_NOP1, [K_NOP_ZP] = &T_C_NOP_ZP, [K_NOP_ZPX] = &T_C_NOP_ZPX,
    [K_NOP_ABS] = &T_C_NOP_ABS, [K_NOP_5C] = &T_C_NOP_5C,
};

enum { IX_0, IX_X, IX_Y };
enum {
    FL_DEC  = 1,   /* ADC/SBC: one more cycle in decimal mode on CMOS */
    FL_SHAX = 2,   /* SHA, TAS: the stored value A & X & (H + 1) */
    FL_SHX  = 4,   /* SHX: X & (H + 1) */
    FL_SHY  = 8,   /* SHY: Y & (H + 1) */
};

typedef struct bt_op { uint8_t kind, ix, fl; } bt_op;

#define E(k, i, f) { k, i, f }
#define IMP  E(K_IMPL, IX_0, 0)
#define IMM  E(K_IMM, IX_0, 0)
#define IMMd E(K_IMM, IX_0, FL_DEC)
#define ZPR  E(K_ZP_R, IX_0, 0)
#define ZPRd E(K_ZP_R, IX_0, FL_DEC)
#define ZPW  E(K_ZP_W, IX_0, 0)
#define ZPM  E(K_ZP_M, IX_0, 0)
#define ABR  E(K_ABS_R, IX_0, 0)
#define ABRd E(K_ABS_R, IX_0, FL_DEC)
#define ABW  E(K_ABS_W, IX_0, 0)
#define ABM  E(K_ABS_M, IX_0, 0)
#define ZXR  E(K_ZPI_R, IX_X, 0)
#define ZXRd E(K_ZPI_R, IX_X, FL_DEC)
#define ZXW  E(K_ZPI_W, IX_X, 0)
#define ZXM  E(K_ZPI_M, IX_X, 0)
#define ZYR  E(K_ZPI_R, IX_Y, 0)
#define ZYW  E(K_ZPI_W, IX_Y, 0)
#define AXR  E(K_ABSI_R, IX_X, 0)
#define AXRd E(K_ABSI_R, IX_X, FL_DEC)
#define AXW  E(K_ABSI_W, IX_X, 0)
#define AXM  E(K_ABSI_M, IX_X, 0)
#define AYR  E(K_ABSI_R, IX_Y, 0)
#define AYRd E(K_ABSI_R, IX_Y, FL_DEC)
#define AYW  E(K_ABSI_W, IX_Y, 0)
#define AYM  E(K_ABSI_M, IX_Y, 0)
#define IXR  E(K_IZX_R, IX_X, 0)
#define IXRd E(K_IZX_R, IX_X, FL_DEC)
#define IXW  E(K_IZX_W, IX_X, 0)
#define IXM  E(K_IZX_M, IX_X, 0)
#define IYR  E(K_IZY_R, IX_Y, 0)
#define IYRd E(K_IZY_R, IX_Y, FL_DEC)
#define IYW  E(K_IZY_W, IX_Y, 0)
#define IYM  E(K_IZY_M, IX_Y, 0)
#define IZR  E(K_IZP_R, IX_0, 0)
#define IZRd E(K_IZP_R, IX_0, FL_DEC)
#define IZW  E(K_IZP_W, IX_0, 0)
#define PSH  E(K_PUSH, IX_0, 0)
#define PUL  E(K_PULL, IX_0, 0)
#define JSR  E(K_JSR, IX_0, 0)
#define RTS  E(K_RTS, IX_0, 0)
#define RTI  E(K_RTI, IX_0, 0)
#define BRK  E(K_BRK, IX_0, 0)
#define JMP  E(K_JMP, IX_0, 0)
#define JMI  E(K_JMPI, IX_0, 0)
#define JMX  E(K_JMPIX, IX_X, 0)
#define BRN  E(K_BR, IX_0, 0)
#define BBX  E(K_BBR, IX_0, 0)
#define JAM  E(K_JAM, IX_0, 0)
#define WAI  E(K_WAIT, IX_0, 0)
#define NP1  E(K_NOP1, IX_0, 0)
#define NZP  E(K_NOP_ZP, IX_0, 0)
#define NZX  E(K_NOP_ZPX, IX_0, 0)
#define NAB  E(K_NOP_ABS, IX_0, 0)
#define N5C  E(K_NOP_5C, IX_0, 0)
#define SHA_IY E(K_IZY_W, IX_Y, FL_SHAX)
#define SHA_AY E(K_ABSI_W, IX_Y, FL_SHAX)
#define SHX_AY E(K_ABSI_W, IX_Y, FL_SHX)
#define SHY_AX E(K_ABSI_W, IX_X, FL_SHY)

/* The NMOS 6502 (and 2A03): documented and undocumented opcodes. */
static const bt_op nmos_ops[256] = {
/*        0    1    2    3    4    5    6    7    8    9    A    B    C    D    E    F  */
/* 0 */ BRK, IXR, JAM, IXM, ZPR, ZPR, ZPM, ZPM, PSH, IMM, IMP, IMM, ABR, ABR, ABM, ABM,
        /* BRK ORA JAM SLO NOP ORA ASL SLO PHP ORA ASL ANC NOP ORA ASL SLO */
/* 1 */ BRN, IYR, JAM, IYM, ZXR, ZXR, ZXM, ZXM, IMP, AYR, IMP, AYM, AXR, AXR, AXM, AXM,
        /* BPL ORA JAM SLO NOP ORA ASL SLO CLC ORA NOP SLO NOP ORA ASL SLO */
/* 2 */ JSR, IXR, JAM, IXM, ZPR, ZPR, ZPM, ZPM, PUL, IMM, IMP, IMM, ABR, ABR, ABM, ABM,
        /* JSR AND JAM RLA BIT AND ROL RLA PLP AND ROL ANC BIT AND ROL RLA */
/* 3 */ BRN, IYR, JAM, IYM, ZXR, ZXR, ZXM, ZXM, IMP, AYR, IMP, AYM, AXR, AXR, AXM, AXM,
        /* BMI AND JAM RLA NOP AND ROL RLA SEC AND NOP RLA NOP AND ROL RLA */
/* 4 */ RTI, IXR, JAM, IXM, ZPR, ZPR, ZPM, ZPM, PSH, IMM, IMP, IMM, JMP, ABR, ABM, ABM,
        /* RTI EOR JAM SRE NOP EOR LSR SRE PHA EOR LSR ALR JMP EOR LSR SRE */
/* 5 */ BRN, IYR, JAM, IYM, ZXR, ZXR, ZXM, ZXM, IMP, AYR, IMP, AYM, AXR, AXR, AXM, AXM,
        /* BVC EOR JAM SRE NOP EOR LSR SRE CLI EOR NOP SRE NOP EOR LSR SRE */
/* 6 */ RTS, IXR, JAM, IXM, ZPR, ZPR, ZPM, ZPM, PUL, IMM, IMP, IMM, JMI, ABR, ABM, ABM,
        /* RTS ADC JAM RRA NOP ADC ROR RRA PLA ADC ROR ARR JMP ADC ROR RRA */
/* 7 */ BRN, IYR, JAM, IYM, ZXR, ZXR, ZXM, ZXM, IMP, AYR, IMP, AYM, AXR, AXR, AXM, AXM,
        /* BVS ADC JAM RRA NOP ADC ROR RRA SEI ADC NOP RRA NOP ADC ROR RRA */
/* 8 */ IMM, IXW, IMM, IXW, ZPW, ZPW, ZPW, ZPW, IMP, IMM, IMP, IMM, ABW, ABW, ABW, ABW,
        /* NOP STA NOP SAX STY STA STX SAX DEY NOP TXA XAA STY STA STX SAX */
/* 9 */ BRN, IYW, JAM, SHA_IY, ZXW, ZXW, ZYW, ZYW, IMP, AYW, IMP, SHA_AY, SHY_AX, AXW, SHX_AY,
        SHA_AY,
        /* BCC STA JAM SHA STY STA STX SAX TYA STA TXS TAS SHY STA SHX SHA */
/* A */ IMM, IXR, IMM, IXR, ZPR, ZPR, ZPR, ZPR, IMP, IMM, IMP, IMM, ABR, ABR, ABR, ABR,
        /* LDY LDA LDX LAX LDY LDA LDX LAX TAY LDA TAX LXA LDY LDA LDX LAX */
/* B */ BRN, IYR, JAM, IYR, ZXR, ZXR, ZYR, ZYR, IMP, AYR, IMP, AYR, AXR, AXR, AYR, AYR,
        /* BCS LDA JAM LAX LDY LDA LDX LAX CLV LDA TSX LAS LDY LDA LDX LAX */
/* C */ IMM, IXR, IMM, IXM, ZPR, ZPR, ZPM, ZPM, IMP, IMM, IMP, IMM, ABR, ABR, ABM, ABM,
        /* CPY CMP NOP DCP CPY CMP DEC DCP INY CMP DEX SBX CPY CMP DEC DCP */
/* D */ BRN, IYR, JAM, IYM, ZXR, ZXR, ZXM, ZXM, IMP, AYR, IMP, AYM, AXR, AXR, AXM, AXM,
        /* BNE CMP JAM DCP NOP CMP DEC DCP CLD CMP NOP DCP NOP CMP DEC DCP */
/* E */ IMM, IXR, IMM, IXM, ZPR, ZPR, ZPM, ZPM, IMP, IMM, IMP, IMM, ABR, ABR, ABM, ABM,
        /* CPX SBC NOP ISC CPX SBC INC ISC INX SBC NOP SBC CPX SBC INC ISC */
/* F */ BRN, IYR, JAM, IYM, ZXR, ZXR, ZXM, ZXM, IMP, AYR, IMP, AYM, AXR, AXR, AXM, AXM,
        /* BEQ SBC JAM ISC NOP SBC INC ISC SED SBC NOP ISC NOP SBC INC ISC */
};

/* The 65C02 (W65C02S, R65C02): with bit operations and WAI/STP; plan() turns x7/xF into
 * 1-byte NOPs without bit operations and CB/DB into 1-byte NOPs without WAI/STP. */
static const bt_op cmos_ops[256] = {
/*         0     1     2     3     4     5     6     7     8     9     A     B     C     D     E     F */
/* 0 */  BRK,  IXR,  IMM,  NP1,  ZPM,  ZPR,  ZPM,  ZPM,  PSH,  IMM,  IMP,  NP1,  ABM,  ABR,  ABM,  BBX,
         /* BRK  ORA   NOP   NOP   TSB   ORA   ASL   RMB0  PHP   ORA   ASL   NOP   TSB   ORA   ASL   BBR0 */
/* 1 */  BRN,  IYR,  IZR,  NP1,  ZPM,  ZXR,  ZXM,  ZPM,  IMP,  AYR,  IMP,  NP1,  ABM,  AXR,  AXM,  BBX,
         /* BPL  ORA   ORA   NOP   TRB   ORA   ASL   RMB1  CLC   ORA   INC   NOP   TRB   ORA   ASL   BBR1 */
/* 2 */  JSR,  IXR,  IMM,  NP1,  ZPR,  ZPR,  ZPM,  ZPM,  PUL,  IMM,  IMP,  NP1,  ABR,  ABR,  ABM,  BBX,
         /* JSR  AND   NOP   NOP   BIT   AND   ROL   RMB2  PLP   AND   ROL   NOP   BIT   AND   ROL   BBR2 */
/* 3 */  BRN,  IYR,  IZR,  NP1,  ZXR,  ZXR,  ZXM,  ZPM,  IMP,  AYR,  IMP,  NP1,  AXR,  AXR,  AXM,  BBX,
         /* BMI  AND   AND   NOP   BIT   AND   ROL   RMB3  SEC   AND   DEC   NOP   BIT   AND   ROL   BBR3 */
/* 4 */  RTI,  IXR,  IMM,  NP1,  NZP,  ZPR,  ZPM,  ZPM,  PSH,  IMM,  IMP,  NP1,  JMP,  ABR,  ABM,  BBX,
         /* RTI  EOR   NOP   NOP   NOP   EOR   LSR   RMB4  PHA   EOR   LSR   NOP   JMP   EOR   LSR   BBR4 */
/* 5 */  BRN,  IYR,  IZR,  NP1,  NZX,  ZXR,  ZXM,  ZPM,  IMP,  AYR,  PSH,  NP1,  N5C,  AXR,  AXM,  BBX,
         /* BVC  EOR   EOR   NOP   NOP   EOR   LSR   RMB5  CLI   EOR   PHY   NOP   NOP   EOR   LSR   BBR5 */
/* 6 */  RTS,  IXRd, IMM,  NP1,  ZPW,  ZPRd, ZPM,  ZPM,  PUL,  IMMd, IMP,  NP1,  JMI,  ABRd, ABM,  BBX,
         /* RTS  ADC   NOP   NOP   STZ   ADC   ROR   RMB6  PLA   ADC   ROR   NOP   JMP() ADC   ROR   BBR6 */
/* 7 */  BRN,  IYRd, IZRd, NP1,  ZXW,  ZXRd, ZXM,  ZPM,  IMP,  AYRd, PUL,  NP1,  JMX,  AXRd, AXM,  BBX,
         /* BVS  ADC   ADC   NOP   STZ   ADC   ROR   RMB7  SEI   ADC   PLY   NOP   JMP(,X)ADC  ROR   BBR7 */
/* 8 */  BRN,  IXW,  IMM,  NP1,  ZPW,  ZPW,  ZPW,  ZPM,  IMP,  IMM,  IMP,  NP1,  ABW,  ABW,  ABW,  BBX,
         /* BRA  STA   NOP   NOP   STY   STA   STX   SMB0  DEY   BIT#  TXA   NOP   STY   STA   STX   BBS0 */
/* 9 */  BRN,  IYW,  IZW,  NP1,  ZXW,  ZXW,  ZYW,  ZPM,  IMP,  AYW,  IMP,  NP1,  ABW,  AXW,  AXW,  BBX,
         /* BCC  STA   STA   NOP   STY   STA   STX   SMB1  TYA   STA   TXS   NOP   STZ   STA   STZ   BBS1 */
/* A */  IMM,  IXR,  IMM,  NP1,  ZPR,  ZPR,  ZPR,  ZPM,  IMP,  IMM,  IMP,  NP1,  ABR,  ABR,  ABR,  BBX,
         /* LDY  LDA   LDX   NOP   LDY   LDA   LDX   SMB2  TAY   LDA   TAX   NOP   LDY   LDA   LDX   BBS2 */
/* B */  BRN,  IYR,  IZR,  NP1,  ZXR,  ZXR,  ZYR,  ZPM,  IMP,  AYR,  IMP,  NP1,  AXR,  AXR,  AYR,  BBX,
         /* BCS  LDA   LDA   NOP   LDY   LDA   LDX   SMB3  CLV   LDA   TSX   NOP   LDY   LDA   LDX   BBS3 */
/* C */  IMM,  IXR,  IMM,  NP1,  ZPR,  ZPR,  ZPM,  ZPM,  IMP,  IMM,  IMP,  WAI,  ABR,  ABR,  ABM,  BBX,
         /* CPY  CMP   NOP   NOP   CPY   CMP   DEC   SMB4  INY   CMP   DEX   WAI   CPY   CMP   DEC   BBS4 */
/* D */  BRN,  IYR,  IZR,  NP1,  NZX,  ZXR,  ZXM,  ZPM,  IMP,  AYR,  PSH,  WAI,  NAB,  AXR,  AXM,  BBX,
         /* BNE  CMP   CMP   NOP   NOP   CMP   DEC   SMB5  CLD   CMP   PHX   STP   NOP   CMP   DEC   BBS5 */
/* E */  IMM,  IXRd, IMM,  NP1,  ZPR,  ZPRd, ZPM,  ZPM,  IMP,  IMMd, IMP,  NP1,  ABR,  ABRd, ABM,  BBX,
         /* CPX  SBC   NOP   NOP   CPX   SBC   INC   SMB6  INX   SBC   NOP   NOP   CPX   SBC   INC   BBS6 */
/* F */  BRN,  IYRd, IZRd, NP1,  NZX,  ZXRd, ZXM,  ZPM,  IMP,  AYRd, PUL,  NP1,  NAB,  AXRd, AXM,  BBX,
         /* BEQ  SBC   SBC   NOP   NOP   SBC   INC   SMB7  SED   SBC   PLX   NOP   NOP   SBC   INC   BBS7 */
};

/* ------------------------------------------------------------------------------------- */
/* The resolver.                                                                          */

typedef struct rctx {
    const bt_state *s;
    const bt_op    *e;
    const tmpl     *t;
    const uint64_t *val;
    uint64_t        known;
    int i_lo, i_hi, i_p1, i_p2, i_ea;   /* the cycles of the reads later addresses use */
} rctx;

static unsigned V(const rctx *c, int i)
{
    if (i < 0 || i >= 64 || !((c->known >> i) & 1u))
        return 0;   /* not read yet: anything (the executor plans again) */
    return (unsigned)(c->val[i] & 0xFFu);
}

static unsigned ixval(const rctx *c)
{
    return c->e->ix == IX_X ? c->s->x : c->e->ix == IX_Y ? c->s->y : 0u;
}

/* The two pointer addresses of an indirect mode. */
static void ptr_addrs(const rctx *c, unsigned *lo, unsigned *hi)
{
    const bt_state *s = c->s;
    unsigned abs = (unsigned)s->b1 | ((unsigned)s->b2 << 8);
    switch (c->t->mode) {
    case M_IZX:
        *lo = (s->b1 + s->x) & 0xFFu;
        *hi = (*lo + 1u) & 0xFFu;
        break;
    case M_IZY: case M_IZP:
        *lo = s->b1;
        *hi = (*lo + 1u) & 0xFFu;
        break;
    case M_JMPI:
        *lo = abs;
        *hi = s->cmos ? (abs + 1u) & 0xFFFFu                        /* across the page */
                      : (abs & 0xFF00u) | ((abs + 1u) & 0xFFu);     /* the NMOS wrap */
        break;
    case M_JMPIX:
        *lo = (abs + s->x) & 0xFFFFu;
        *hi = (*lo + 1u) & 0xFFFFu;
        break;
    default:
        *lo = *hi = 0;
        break;
    }
}

/* The effective address, the uncarried one, and whether indexing crossed a page. */
static void ea_of(const rctx *c, unsigned *ea, unsigned *wrong, bool *cross)
{
    const bt_state *s = c->s;
    unsigned base = 0, ix = 0;
    bool indexed = false;
    switch (c->t->mode) {
    case M_ZP: case M_BBR:
        base = s->b1;
        break;
    case M_ZPI:
        *ea = *wrong = (s->b1 + ixval(c)) & 0xFFu;   /* zero-page wrap */
        *cross = false;
        return;
    case M_ABS:
        base = (unsigned)s->b1 | ((unsigned)s->b2 << 8);
        break;
    case M_ABSI:
        base = (unsigned)s->b1 | ((unsigned)s->b2 << 8);
        ix = ixval(c);
        indexed = true;
        break;
    case M_IZX: case M_IZP:
        base = V(c, c->i_lo) | (V(c, c->i_hi) << 8);
        break;
    case M_IZY:
        base = V(c, c->i_lo) | (V(c, c->i_hi) << 8);
        ix = s->y;
        indexed = true;
        break;
    default:
        break;
    }
    *ea = (base + ix) & 0xFFFFu;
    *wrong = (base & 0xFF00u) | ((base + ix) & 0xFFu);
    *cross = indexed && ((*ea ^ base) & 0xFF00u) != 0;
    if (*cross && (c->e->fl & (FL_SHAX | FL_SHX | FL_SHY))) {
        /* Head note 11: the stored value replaces the high address byte. */
        unsigned r = (c->e->fl & FL_SHAX) ? (unsigned)(s->a & s->x)
                   : (c->e->fl & FL_SHX)  ? s->x : s->y;
        unsigned v = r & (((base >> 8) + 1u) & 0xFFu);
        *ea = (v << 8) | (*ea & 0xFFu);
    }
}

/* A branch's next instruction, its target and whether it is taken. */
static void branch(const rctx *c, unsigned *next, unsigned *target, bool *taken)
{
    const bt_state *s = c->s;
    uint8_t op = s->op, rel;
    if (c->t->mode == M_BBR) {
        unsigned bit = (op >> 4) & 7u, want = op >> 7;   /* BBRn: 0x0F + 16n, BBSn: 0x8F + 16n */
        *next = (s->pc + 3u) & 0xFFFFu;
        rel = s->b2;
        *taken = ((V(c, c->i_ea) >> bit) & 1u) == want;
    } else {
        *next = (s->pc + 2u) & 0xFFFFu;
        rel = s->b1;
        if (op == 0x80 && s->cmos) {
            *taken = true;                               /* BRA */
        } else {
            static const uint8_t flag[4] = { UAM_M6502_P_N, UAM_M6502_P_V, UAM_M6502_P_C,
                                             UAM_M6502_P_Z };
            bool set = (s->p & flag[op >> 6]) != 0;
            *taken = set == (((op >> 5) & 1u) != 0);
        }
    }
    *target = (*next + (unsigned)(int)(int8_t)rel) & 0xFFFFu;
}

static bool cond_holds(const rctx *c, uint8_t cond)
{
    unsigned a, b;
    bool x;
    switch (cond) {
    case C_ALL:
        return true;
    case C_CROSS:
        ea_of(c, &a, &b, &x);
        return x;
    case C_RMWX:
        ea_of(c, &a, &b, &x);
        return x || !c->s->wdc_timing;
    case C_TAKEN:
        branch(c, &a, &b, &x);
        return x;
    case C_BCROSS:
        branch(c, &a, &b, &x);
        return x && ((a ^ b) & 0xFF00u) != 0;
    default:
        return false;
    }
}

static uint32_t stk(const bt_state *s, int d)
{
    return 0x100u | ((unsigned)(s->s + d) & 0xFFu);
}

static void resolve(const rctx *c, uint8_t src, uint32_t *addr, uint8_t *what)
{
    const bt_state *s = c->s;
    unsigned a, b;
    bool x;
    switch (src) {
    case S_PC:   *addr = s->pc;                       *what = BT_PC;  return;
    case S_PC1:  *addr = (s->pc + 1u) & 0xFFFFu;      *what = BT_PC1; return;
    case S_PC2:  *addr = (s->pc + 2u) & 0xFFFFu;      *what = BT_PC2; return;
    case S_NEXT:
        branch(c, &a, &b, &x);
        *addr = a; *what = BT_NEXT;
        return;
    case S_NEXT_WRONG:
        branch(c, &a, &b, &x);
        *addr = (a & 0xFF00u) | (b & 0xFFu); *what = BT_NEXT_WRONG;
        return;
    case S_RET:
        *addr = V(c, c->i_p1) | (V(c, c->i_p2) << 8); *what = BT_RETURN;
        return;
    case S_ZPBASE: *addr = s->b1; *what = BT_ZP_BASE; return;
    case S_EA:
        ea_of(c, &a, &b, &x);
        *addr = a;
        *what = (c->t->mode == M_ZP || c->t->mode == M_BBR) ? BT_ZP
              : c->t->mode == M_ZPI ? (c->e->ix == IX_X ? BT_ZPX : BT_ZPY) : BT_EA;
        return;
    case S_EA_WRONG:
        ea_of(c, &a, &b, &x);
        *addr = b; *what = BT_EA_WRONG;
        return;
    case S_PTR_LO: ptr_addrs(c, &a, &b); *addr = a; *what = BT_PTR_LO; return;
    case S_PTR_HI: ptr_addrs(c, &a, &b); *addr = b; *what = BT_PTR_HI; return;
    case S_STK0:  *addr = stk(s, 0);  *what = BT_STACK; return;
    case S_STKM1: *addr = stk(s, -1); *what = BT_STACK; return;
    case S_STKM2: *addr = stk(s, -2); *what = BT_STACK; return;
    case S_STKP1: *addr = stk(s, 1);  *what = BT_STACK; return;
    case S_STKP2: *addr = stk(s, 2);  *what = BT_STACK; return;
    case S_STKP3: *addr = stk(s, 3);  *what = BT_STACK; return;
    case S_VEC_LO: *addr = UAM_M6502_VEC_IRQ;      *what = BT_VEC_LO; return;
    case S_VEC_HI: *addr = UAM_M6502_VEC_IRQ + 1u; *what = BT_VEC_HI; return;
    default:       *addr = 0; *what = BT_NONE; return;
    }
}

/* ------------------------------------------------------------------------------------- */
/* The table's entry points.                                                              */

static void bt_begin(const uam_bus_table *t, uam_hart *h, void *stv)
{
    (void)t;
    bt_state *s = stv;
    uint64_t v;
    memset(s, 0, sizeof *s);
    s->pc = (uint16_t)(uam_hart_pc(h) & 0xFFFFu);
    s->op = uam_stepped_peek(h, s->pc);
    s->b1 = uam_stepped_peek(h, (s->pc + 1u) & 0xFFFFu);
    s->b2 = uam_stepped_peek(h, (s->pc + 2u) & 0xFFFFu);
    /* the registers through the ISA's debugger view, their numbers found once (by name,
     * as uam_hart_reg_read does, which costs most of a stepped instruction's time) */
    static const char *const names[5] = { "a", "x", "y", "sp", "p" };
    static unsigned regno[5];
    static const uam_isa *found;
    uam_cpu *cpu = h->cpu;
    const uam_gdb_arch *g = cpu->isa->gdb;
    if (found != cpu->isa) {
        for (unsigned i = 0; i < 5; i++)
            if (!uam_isa_reg_by_name(cpu->isa, names[i], &regno[i]))
                regno[i] = ~0u;
        found = cpu->isa;
    }
    uint8_t *dst[5] = { &s->a, &s->x, &s->y, &s->s, &s->p };
    for (unsigned i = 0; i < 5; i++)
        if (g && g->read_reg && regno[i] != ~0u && g->read_reg(cpu, regno[i], &v))
            *dst[i] = (uint8_t)v;
    const uam_m6502_config *m = uam_m6502_config_of(h);
    if (m) {
        s->cmos = m->cmos;
        s->decimal = m->decimal;
        s->bitops = m->bitops;
        s->wai_stp = m->wai_stp;
        s->wdc_timing = m->timing == UAM_M6502_TIMING_W65C02S;
    } else {
        s->decimal = 1;   /* the default model: the NMOS 6502 */
    }
}

static void bt_plan(const uam_bus_table *t, const void *stv, const uint64_t *val,
                    uint64_t known, uam_bus_plan *out)
{
    (void)t;
    const bt_state *s = stv;
    const bt_op *e = s->cmos ? &cmos_ops[s->op] : &nmos_ops[s->op];
    uint8_t kind = e->kind;
    if (s->cmos) {
        /* Model differences within the CMOS family. */
        if (!s->bitops && (s->op & 0x07u) == 0x07u)
            kind = K_NOP1;                               /* x7, xF without RMB/SMB/BBR/BBS */
        if (!s->wai_stp && (s->op == 0xCBu || s->op == 0xDBu))
            kind = K_NOP1;                               /* the R65C02: no WAI, no STP */
    }
    const tmpl *tp = s->cmos ? kind_cmos[kind] : kind_nmos[kind];
    rctx c = { .s = s, .e = e, .t = tp, .val = val, .known = known,
               .i_lo = -1, .i_hi = -1, .i_p1 = -1, .i_p2 = -1, .i_ea = -1 };
    unsigned n = 0;
    bool taken = false, bcross = false;

    memset(out, 0, sizeof *out);
    for (unsigned j = 0; tp->c[j].kind != END; j++) {
        const tcyc *tc = &tp->c[j];
        if (!cond_holds(&c, tc->cond))
            continue;
        if (tc->cond == C_TAKEN)  taken = true;
        if (tc->cond == C_BCROSS) bcross = true;
        uam_bus_cycle *o = &out->c[n];
        o->kind = tc->kind;
        o->dummy = tc->dummy;
        o->size = tc->kind == UAM_BC_INTERNAL ? 0 : 1;
        uint32_t addr = 0;
        uint8_t what = BT_NONE;
        if (tc->kind != UAM_BC_INTERNAL)
            resolve(&c, tc->src, &addr, &what);
        o->addr = addr;
        o->what = what;
        if (tc->kind == UAM_BC_READ) {
            switch (tc->src) {
            case S_PTR_LO: c.i_lo = (int)n; break;
            case S_PTR_HI: c.i_hi = (int)n; break;
            case S_STKP1:  c.i_p1 = (int)n; break;
            case S_STKP2:  c.i_p2 = (int)n; break;
            case S_EA:     if (c.i_ea < 0) c.i_ea = (int)n; break;
            default: break;
            }
        }
        n++;
    }
    /* Head note 5: decimal ADC/SBC on CMOS, one more (internal) cycle at the end. */
    if ((e->fl & FL_DEC) && s->cmos && s->decimal && (s->p & UAM_M6502_P_D)) {
        out->c[n].kind = UAM_BC_INTERNAL;
        out->c[n].what = BT_NONE;
        n++;
    }
    out->n = (uint8_t)n;
    out->poll = (uint8_t)(n >= 2 ? n - 2 : 0);
    if (tp->poll == P_BR && taken && !bcross)
        out->poll = 0;   /* a taken branch in the page: no poll in its added cycle */
}

static const char *bt_what_name(unsigned what)
{
    static const char *const names[BT__COUNT] = {
        [BT_NONE] = "-", [BT_PC] = "pc", [BT_PC1] = "pc+1", [BT_PC2] = "pc+2",
        [BT_NEXT] = "next", [BT_NEXT_WRONG] = "next.wrong-page", [BT_RETURN] = "return",
        [BT_ZP_BASE] = "zp.base", [BT_ZP] = "zp", [BT_ZPX] = "zp+x", [BT_ZPY] = "zp+y",
        [BT_PTR_LO] = "ptr.lo", [BT_PTR_HI] = "ptr.hi", [BT_EA] = "ea",
        [BT_EA_WRONG] = "ea.wrong-page", [BT_STACK] = "stack", [BT_VEC_LO] = "vec.lo",
        [BT_VEC_HI] = "vec.hi",
    };
    return what < BT__COUNT ? names[what] : "?";
}

const uam_bus_table bus_table_6502 = {
    .isa = "m6502",
    .ctx = NULL,
    .begin = bt_begin,
    .plan = bt_plan,
    .what_name = bt_what_name,
};
