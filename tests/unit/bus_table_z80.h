/*
 * bus_table_z80.h - An independent bus-cycle table of the Zilog Z80, for the stepped
 * interpreter (stepped.h): every instruction T-state by T-state.
 *
 * Written from the processor's documentation (the Zilog Z80 CPU User Manual: its
 * instruction descriptions with their machine cycles and T-states, its timing chapter) and
 * from the processor's undocumented behaviour as published, not from ember's lifter: a test
 * compares the two access by access. See bus_table_z80.c for the sources, the conventions
 * and the places the documentation leaves open.
 *
 * ctx: NULL for a board that decodes all 16 bits of a port address, else a pointer to the
 * board's uint16_t port mask (uam_z80_set_io_decode).
 *
 * The `what` codes name the address of a cycle (what_name gives the short text).
 */
#ifndef BUS_TABLE_Z80_H
#define BUS_TABLE_Z80_H

#include "uam/stepped.h"

enum bz_what {
    BZ_NONE,        /* "-": an internal T-state */
    BZ_PC,          /* "pc": the instruction's first byte (an opcode or a prefix) */
    BZ_PC1,         /* "pc+1": its second byte (opcode, operand or displacement) */
    BZ_PC2,         /* "pc+2" */
    BZ_PC3,         /* "pc+3" (an operand, or the opcode byte of DD CB d op / FD CB d op) */
    BZ_REFRESH,     /* "refresh": the refresh address of an M1 cycle (I, R) */
    BZ_HL,          /* "hl" */
    BZ_BC,          /* "bc" */
    BZ_DE,          /* "de" */
    BZ_IXD,         /* "ix+d" */
    BZ_IYD,         /* "iy+d" */
    BZ_NN,          /* "nn": the address an instruction carries */
    BZ_NN1,         /* "nn+1" */
    BZ_SP,          /* "sp" */
    BZ_SP1,         /* "sp+1" */
    BZ_SPM1,        /* "sp-1" */
    BZ_SPM2,        /* "sp-2" */
    BZ_PORT_AN,     /* "port.a:n": IN A,(n) / OUT (n),A, A on the high byte */
    BZ_PORT_BC,     /* "port.bc": IN r,(C), OUT (C),r, INI/IND and their repeats */
    BZ_PORT_B1C,    /* "port.b-1:c": OUTI/OUTD and their repeats (B already decremented) */
    BZ__COUNT
};

extern const uam_bus_table bus_table_z80;

#endif /* BUS_TABLE_Z80_H */
