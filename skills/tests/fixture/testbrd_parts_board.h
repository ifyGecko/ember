/* testbrd_parts_board.h - the parts of -o parts=1 (testbrd_parts_board.c). */
#ifndef TESTBRD_PARTS_BOARD_H
#define TESTBRD_PARTS_BOARD_H

#include "uam/boards.h"
#include "uam/machine.h"

/* After the board's intc. With -o parts=1: a slot, an I2C and an SPI bus, a disk. */
uam_status testbrd_parts_install(uam_machine *m, const uam_board_config *cfg);

#endif
