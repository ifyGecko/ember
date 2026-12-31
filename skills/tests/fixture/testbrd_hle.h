/*
 * testbrd_hle.h - firmware functions replaced by native code (see testbrd_hle.c).
 */
#ifndef TESTBRD_HLE_H
#define TESTBRD_HLE_H

#include "uam/machine.h"

/* What the answered system calls keep between them: one per machine, the board's to free. */
typedef struct testbrd_sys { uint32_t total; } testbrd_sys;

uam_status testbrd_hle_install(uam_machine *m, const uam_board_config *cfg, testbrd_sys *s);

#endif
