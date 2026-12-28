/*
 * smpstart.S - Vectors and reset entry for the multiprocessor self-test (smptest.c),
 * 64-bit. Every processor arrives at _start, sets MSR[ME] and MSR[FP] with rfid and takes a
 * 4 KiB stack by its number in PIR; processor 0 clears .bss while the others wait for it,
 * then all call smp_main(PIR). The external interrupt and decrementer vectors save the
 * registers a C call may clobber on the interrupted stack, below the 288 bytes a leaf
 * function may use there, and call smp_trap(vector).
 */
    .section .text.init, "ax"

    .set    FRAME, 288 + 32 + 8 * 20

    .macro VEC off
    .org \off
    stdu    r1, -FRAME(r1)
    std     r3, 32(r1)
    li      r3, \off
    b       irq_common
    .endm

    VEC 0x500   /* external */
    VEC 0x900   /* decrementer */

    .org 0x1000
irq_common:
    std     r0, 40(r1)
    std     r2, 48(r1)
    .irp n, 4, 5, 6, 7, 8, 9, 10, 11, 12
    std     \n, (32 + 8 * \n)(r1)
    .endr
    mfcr    r0
    std     r0, 136(r1)
    mflr    r0
    std     r0, 144(r1)
    mfctr   r0
    std     r0, 152(r1)
    mfxer   r0
    std     r0, 160(r1)
    mfsrr0  r0
    std     r0, 168(r1)
    mfsrr1  r0
    std     r0, 176(r1)
    bl      smp_trap
    nop
    ld      r0, 176(r1)
    mtsrr1  r0
    ld      r0, 168(r1)
    mtsrr0  r0
    ld      r0, 160(r1)
    mtxer   r0
    ld      r0, 152(r1)
    mtctr   r0
    ld      r0, 144(r1)
    mtlr    r0
    ld      r0, 136(r1)
    mtcr    r0
    .irp n, 4, 5, 6, 7, 8, 9, 10, 11, 12
    ld      \n, (32 + 8 * \n)(r1)
    .endr
    ld      r2, 48(r1)
    ld      r0, 40(r1)
    ld      r3, 32(r1)
    addi    r1, r1, FRAME
    rfid

    .org 0x3000
    .globl _start
_start:
    mfmsr   r3
    ori     r3, r3, 0x3000      /* FP, ME */
    mtsrr1  r3
    lis     r3, 1f@ha
    addi    r3, r3, 1f@l
    mtsrr0  r3
    rfid
1:  lis     r2, .TOC.@ha
    addi    r2, r2, .TOC.@l
    mfspr   r3, 1023            /* PIR */
    cmpldi  r3, 4
    bge     park                /* stacks for processors 0..3 only */
    lis     r1, __stack_top@ha
    addi    r1, r1, __stack_top@l
    sldi    r4, r3, 12
    subf    r1, r4, r1
    li      r0, 0
    stdu    r0, -32(r1)
    cmpdi   r3, 0
    bne     wait_bss

    lis     r4, __bss_start@ha
    addi    r4, r4, __bss_start@l
    lis     r5, __bss_end@ha
    addi    r5, r5, __bss_end@l
1:  cmpld   r4, r5
    bge     2f
    std     r0, 0(r4)
    addi    r4, r4, 8
    b       1b
2:  sync
    lis     r4, bss_ready@ha
    li      r5, 1
    stw     r5, bss_ready@l(r4)
    b       go

wait_bss:
    lis     r4, bss_ready@ha
3:  lwz     r5, bss_ready@l(r4)
    cmpwi   r5, 0
    beq     3b
    isync
go:
    mfspr   r3, 1023
    bl      smp_main
    nop
park:
    lis     r3, 0x0004          /* MSR[POW]: sleep (interrupts off: for good) */
    ori     r3, r3, 0x2000
    mtmsr   r3
    b       park

    .data
    .align 2
bss_ready:
    .long   0
