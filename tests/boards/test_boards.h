/*
 * test_boards.h - Boards for ember's own tests (test_boards.c).
 */
#ifndef UAM_TEST_BOARDS_H
#define UAM_TEST_BOARDS_H

#include "uam/machine.h"

extern const uam_board test_board_x86_64;   /* "x86_64-test" */
extern const uam_board test_board_rv32;     /* "rv32-test" */
extern const uam_board test_board_rv32_mips;   /* "rv32-mips-test" */
extern const uam_board test_board_rv32_domain; /* "rv32-domain-test" */
extern const uam_board test_board_pair;        /* "pair-test": two machines */
extern const uam_board test_board_rv32_mips_pair; /* "rv32-mips-pair-test" */
extern const uam_board test_board_m6502;       /* "6502-test" (m6502_test.c, with stamp.c) */
extern const uam_board test_board_z80;         /* "z80-test" (z80_test.c, with stamp.c and busram.c) */
extern const uam_board test_board_rv32_gfx;    /* "rv32-gfx-test" (gfx_test.c, with gfxtoy.c) */
extern const uam_board test_board_spu_mfc;     /* "spu-mfc-test" (spu_mfc_test.c) */
extern const uam_board test_board_ppc64_spu;   /* "ppc64-spu-test" (ppc64_spu_test.c) */
extern const uam_board test_board_arm_view;    /* "arm-view-test" (view_test.c, with copier.c) */
extern const uam_board test_board_mips_view;   /* "mips-view-test" (the same) */

/* heap_hooks.c: with -o heap=BASE+SIZE, a guarded heap behind the firmware's allocation
 * functions (-o malloc=ADDR, free=ADDR, realloc=ADDR), on a RISC-V board. */
uam_status test_heap_hooks_install(uam_machine *m, const uam_board_config *cfg);

#endif /* UAM_TEST_BOARDS_H */
