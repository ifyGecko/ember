/*
 * bus_table_6502.h - An independent bus-cycle table of the 6502 family (NMOS 6502, the
 * 2A03, the WDC W65C02S and the Rockwell R65C02), for the stepped interpreter (stepped.h).
 *
 * Written from the processors' documentation (the cycle-by-cycle listings of each
 * addressing mode), not from ember's lifter: a test compares the two access by access.
 * See bus_table_6502.c for the sources, the conventions and the places the documentation
 * leaves open.
 *
 * The `what` codes name the address of a cycle (what_name gives the short text).
 */
#ifndef BUS_TABLE_6502_H
#define BUS_TABLE_6502_H

#include "uam/stepped.h"

enum bt_what {
    BT_NONE,        /* "-": an internal cycle */
    BT_PC,          /* "pc": the opcode */
    BT_PC1,         /* "pc+1": the first operand byte (or the byte after a 1-byte opcode) */
    BT_PC2,         /* "pc+2": the second operand byte */
    BT_NEXT,        /* "next": the instruction after a branch (read and dropped) */
    BT_NEXT_WRONG,  /* "next.wrong-page": a branch target's low byte in next's page */
    BT_RETURN,      /* "return": the address RTS pulled, read before it is incremented */
    BT_ZP_BASE,     /* "zp.base": the zero-page operand read while an index is added */
    BT_ZP,          /* "zp": the zero-page operand */
    BT_ZPX,         /* "zp+x" */
    BT_ZPY,         /* "zp+y" */
    BT_PTR_LO,      /* "ptr.lo": an indirect pointer's low byte */
    BT_PTR_HI,      /* "ptr.hi": its high byte */
    BT_EA,          /* "ea": the effective address of an absolute, indexed or indirect mode */
    BT_EA_WRONG,    /* "ea.wrong-page": base + index without the carry into the high byte */
    BT_STACK,       /* "stack": page 1 */
    BT_VEC_LO,      /* "vec.lo": 0xFFFE */
    BT_VEC_HI,      /* "vec.hi": 0xFFFF */
    BT__COUNT
};

extern const uam_bus_table bus_table_6502;

#endif /* BUS_TABLE_6502_H */
