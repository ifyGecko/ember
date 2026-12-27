/*
 * tlbstart.S - Vectors and reset entry of the several-processor TLB test (tlbsmp.c). Every
 * processor arrives at _start, sets EBase (0x80100000), empties its TLB and takes a 4 KiB
 * stack by EBase.CPUNum; processor 0 clears .bss while the others wait for it, then all
 * call tlb_main(CPUNum). A TLB refill (the vector at +0) fills the page pair from the
 * running table of this processor (cur_table[CPUNum]) with tlbwr; any other exception
 * ends the test (tlb_fail).
 */
    .set noreorder
    .set noat

    .section .text.init, "ax"
    .org 0x000
refill:
    mfc0    $k1, $15, 1
    andi    $k1, $k1, 0x3ff
    sll     $k1, $k1, 2
    lui     $k0, %hi(cur_table)
    addu    $k1, $k1, $k0
    lw      $k1, %lo(cur_table)($k1)
    mfc0    $k0, $8                 /* BadVAddr: 0x00400000 on, a pair every 8 KiB */
    srl     $k0, $k0, 10
    andi    $k0, $k0, 0x38          /* 8 pairs of 8 bytes */
    addu    $k1, $k1, $k0
    lw      $k0, 0($k1)
    mtc0    $k0, $2                 /* EntryLo0 */
    lw      $k0, 4($k1)
    mtc0    $k0, $3                 /* EntryLo1 */
    ehb
    tlbwr
    eret

    .org 0x180
exc_vector:
    mfc0    $a0, $13
    srl     $a0, $a0, 2
    andi    $a0, $a0, 0x1f
    j       tlb_fail
    ori     $a0, $a0, 0x100         /* (delay slot) not a refill: 0x100 | ExcCode */

    .globl _start
_start:
    mtc0    $zero, $12              /* Status = 0: kernel, BEV off, interrupts off */
    ehb
    la      $t0, 0x80100000
    mtc0    $t0, $15, 1             /* EBase */
    mtc0    $zero, $5               /* PageMask: 4 KiB */
    mtc0    $zero, $6               /* Wired */
    mtc0    $zero, $2
    mtc0    $zero, $3
    mfc0    $t1, $16, 1
    srl     $t1, $t1, 25            /* Config1.MMUSize: entries - 1 */
    andi    $t1, $t1, 0x3f
    lui     $t0, 0x8000
1:  mtc0    $t0, $10                /* a kseg0 page of its own each: no match */
    mtc0    $t1, $0
    ehb
    tlbwi
    addiu   $t0, $t0, 0x2000
    bne     $t1, $zero, 1b
    addiu   $t1, $t1, -1
    mtc0    $zero, $10
    ehb
    mfc0    $a0, $15, 1
    andi    $a0, $a0, 0x3ff         /* CPUNum */
    sltiu   $t0, $a0, 4
    beq     $t0, $zero, park        /* stacks for processors 0..3 only */
    nop
    la      $sp, __stack_top
    sll     $t0, $a0, 12
    subu    $sp, $sp, $t0
    bne     $a0, $zero, wait_bss
    nop

    la      $t0, __bss_start
    la      $t1, __bss_end
2:  sltu    $t2, $t0, $t1
    beq     $t2, $zero, 3f
    nop
    sw      $zero, 0($t0)
    b       2b
    addiu   $t0, $t0, 4
3:  sync
    la      $t0, bss_ready
    li      $t1, 1
    b       go
    sw      $t1, 0($t0)

wait_bss:
    la      $t0, bss_ready
4:  lw      $t1, 0($t0)
    beq     $t1, $zero, 4b
    nop
    sync
go:
    jal     tlb_main
    addiu   $sp, $sp, -16           /* (delay slot) the o32 argument area */
park:
    wait
    b       park
    nop

    .data
    .align 2
bss_ready:
    .word   0
