/*
 * os-mips.S - The operating-system workload's start code and trap glue on mips-ref
 * (os.c). EBase is 0x80100000: the TLB refill handler at +0 fills a pair of pages
 * from the running process's table (cur_ptbl, indexed by the page pair's offset
 * from the user base 0x00400000) with tlbwr; the general vector at +0x180 saves
 * every register to g_frame, calls kernel_trap(Cause) on the kernel stack, and
 * returns to user mode from g_frame (which a process switch has replaced) with eret.
 * The kernel runs with Status.EXL set, so it is never interrupted.
 */
    .set noreorder
    .set noat

#define U_BASE  0x00400000
#ifndef UPAGES
#define UPAGES  192                     /* os.c's */
#endif
#define NPAIRS  ((4 + UPAGES) / 2)      /* os.c's: the data pages from U_BASE's fifth on */

    .section .text.init, "ax"
    .org 0x000
refill:
    mfc0    $k0, $8                 /* BadVAddr */
    lui     $k1, %hi(U_BASE)
    subu    $k0, $k0, $k1
    srl     $k0, $k0, 13            /* the page pair */
    sltiu   $k1, $k0, NPAIRS
    beq     $k1, $zero, 1f
    sll     $k0, $k0, 3
    lui     $k1, %hi(cur_ptbl)
    lw      $k1, %lo(cur_ptbl)($k1)
    addu    $k1, $k1, $k0
    lw      $k0, 0($k1)
    mtc0    $k0, $2                 /* EntryLo0 */
    lw      $k0, 4($k1)
    mtc0    $k0, $3                 /* EntryLo1 */
    ehb
    tlbwr
    eret
1:  j       exc_vector              /* outside the user space: the kernel reports it */
    nop

    .org 0x180
exc_vector:
    lui     $k0, %hi(g_frame)
    addiu   $k0, $k0, %lo(g_frame)
    sw      $1,  4($k0)
    sw      $2,  8($k0)
    sw      $3,  12($k0)
    sw      $4,  16($k0)
    sw      $5,  20($k0)
    sw      $6,  24($k0)
    sw      $7,  28($k0)
    sw      $8,  32($k0)
    sw      $9,  36($k0)
    sw      $10, 40($k0)
    sw      $11, 44($k0)
    sw      $12, 48($k0)
    sw      $13, 52($k0)
    sw      $14, 56($k0)
    sw      $15, 60($k0)
    sw      $16, 64($k0)
    sw      $17, 68($k0)
    sw      $18, 72($k0)
    sw      $19, 76($k0)
    sw      $20, 80($k0)
    sw      $21, 84($k0)
    sw      $22, 88($k0)
    sw      $23, 92($k0)
    sw      $24, 96($k0)
    sw      $25, 100($k0)
    sw      $28, 112($k0)
    sw      $29, 116($k0)
    sw      $30, 120($k0)
    sw      $31, 124($k0)
    mfhi    $8
    sw      $8,  128($k0)
    mflo    $8
    sw      $8,  132($k0)
    mfc0    $8,  $14                /* EPC */
    sw      $8,  136($k0)
    la      $sp, __stack_top
    mfc0    $4,  $13                /* a0 = Cause */
    jal     kernel_trap
    nop

    .globl exc_return
exc_return:
    la      $k0, g_frame
    lw      $8,  136($k0)
    mtc0    $8,  $14
    lw      $8,  128($k0)
    mthi    $8
    lw      $8,  132($k0)
    mtlo    $8
    lw      $1,  4($k0)
    lw      $2,  8($k0)
    lw      $3,  12($k0)
    lw      $4,  16($k0)
    lw      $5,  20($k0)
    lw      $6,  24($k0)
    lw      $7,  28($k0)
    lw      $8,  32($k0)
    lw      $9,  36($k0)
    lw      $10, 40($k0)
    lw      $11, 44($k0)
    lw      $12, 48($k0)
    lw      $13, 52($k0)
    lw      $14, 56($k0)
    lw      $15, 60($k0)
    lw      $16, 64($k0)
    lw      $17, 68($k0)
    lw      $18, 72($k0)
    lw      $19, 76($k0)
    lw      $20, 80($k0)
    lw      $21, 84($k0)
    lw      $22, 88($k0)
    lw      $23, 92($k0)
    lw      $24, 96($k0)
    lw      $25, 100($k0)
    lw      $28, 112($k0)
    lw      $29, 116($k0)
    lw      $30, 120($k0)
    lw      $31, 124($k0)
    ehb
    eret
    nop

    .globl _start
_start:
    la      $sp, __stack_top
    mtc0    $zero, $12              /* Status = 0: kernel, BEV off, interrupts off */
    ehb
    la      $t0, 0x80100000
    mtc0    $t0, $15, 1             /* EBase */
    mtc0    $zero, $13              /* Cause = 0 */
    mtc0    $zero, $6               /* Wired = 0 */
    ehb
    la      $t0, __bss_start        /* zero .bss */
    la      $t1, __bss_end
1:  sltu    $t2, $t0, $t1
    beq     $t2, $zero, 2f
    nop
    sw      $zero, 0($t0)
    b       1b
    addiu   $t0, $t0, 4
2:  jal     main
    nop
3:  b       3b
    nop

/* user_enter: Status = EXL, user mode, IE and the timer's IM7, then into g_frame. */
    .globl arch_user_enter
arch_user_enter:
    li      $t0, 0x8013
    mtc0    $t0, $12
    ehb
    j       exc_return
    nop
