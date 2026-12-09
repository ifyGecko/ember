/* rv-start.S - the RISC-V hart's reset entry: a stack, then main. */
    .section .text.start, "ax"
    .globl _start
_start:
    la      sp, __stack_top
    call    main
1:  j       1b
