/*
 * calls8.h - The calls an instrument answers on the 8-bit test boards (6502-test and z80-test
 * -o calls=1; uam/calls.h, REDESIGN 26.16 S2). ember's tests only.
 *
 * A guest asks by the number of its call: the byte behind a BRK, the vector of an RST. The
 * argument and the result are in the accumulator:
 *   0x08  the character printed on the board's UART
 *   0x10  a sum kept from call to call: 5 times itself plus the argument; its low byte
 *   0x18  the hart's clock, its low byte
 *   0x20  an interrupt, 3 times the argument and 20 counts from now ("callsrv:irq", held)
 *   0x28  that line lowered; the accumulator as it was
 * and any other number is declined: the guest's own vector takes it. An answered call charges
 * its result modulo 29 cycles. What it keeps is saved with the instrument "calls0".
 */
#ifndef UAM_TEST_CALLS8_H
#define UAM_TEST_CALLS8_H

#include "uam/boards.h"
#include "uam/machine.h"

/* With -o calls=1: the device "callsrv" and the instrument on hart 0, whose accumulator is the
 * bits from `shift` of register `reg`; the UART's data register at `uart` of the machine's
 * space; the line wired to `irq`. */
uam_status test_calls8_add(uam_machine *m, const uam_board_config *cfg, const char *board,
                           const char *reg, unsigned shift, uint64_t uart, const char *irq);

#endif /* UAM_TEST_CALLS8_H */
