/* mips-start.S - the MIPS hart's reset entry: a stack, then main. */
    .set    noreorder
    .section .text.start, "ax"
    .globl  _start
_start:
    la      $sp, __stack_top
    jal     main
    nop
1:  b       1b
    nop
