/*
 * uam-test-run - uam-run with the test boards (test_boards.c) registered too.
 */
#include "uam/boards.h"
#include "uam/runner.h"

#include "test_boards.h"

int main(int argc, char **argv)
{
    uam_boards_register_stock();
    uam_board_register(&test_board_x86_64);
    uam_board_register(&test_board_rv32);
    uam_board_register(&test_board_rv32_mips);
    uam_board_register(&test_board_rv32_domain);
    uam_board_register(&test_board_pair);
    uam_board_register(&test_board_rv32_mips_pair);
    uam_board_register(&test_board_m6502);
    uam_board_register(&test_board_z80);
    uam_board_register(&test_board_rv32_gfx);
    uam_board_register(&test_board_spu_mfc);
    uam_board_register(&test_board_ppc64_spu);
    uam_board_register(&test_board_arm_view);
    uam_board_register(&test_board_mips_view);
    return uam_run_main(argc, argv);
}
