/*
 * start.S - 64-bit PowerPC interrupt vectors, reset entry and the trap trampoline for the
 * self-test. Each vector saves r3 in SPRG0, loads its offset and joins the common path,
 * which saves every GPR and CR, LR, CTR, XER, SRR0, SRR1, DAR and DSISR to g_frame, calls
 * trap_handler(frame, vector) on its own stack and goes on at the address it returns.
 *
 * The way back is a branch through CTR after an mtmsr of the interrupted MSR's low half:
 * supervisor code that runs untranslated needs no more. CTR is not restored (the
 * interrupted code lists it as clobbered), and nothing here is interrupted while
 * MSR[EE] is on again and g_frame in use.
 */
    .section .text.init, "ax"

    .macro VEC off
    .org \off
    mtsprg0 r3
    li      r3, \off
    b       exc_common
    .endm

    VEC 0x100   /* system reset */
    VEC 0x200   /* machine check */
    VEC 0x300   /* data storage */
    VEC 0x400   /* instruction storage */
    VEC 0x500   /* external */
    VEC 0x600   /* alignment */
    VEC 0x700   /* program */
    VEC 0x800   /* floating point unavailable */
    VEC 0x900   /* decrementer */
    VEC 0xc00   /* system call */
    VEC 0xd00   /* trace */

    .org 0x1000
exc_common:
    mtsprg1 r1
    lis     r1, g_frame@ha
    addi    r1, r1, g_frame@l
    std     r0, 0(r1)
    mfsprg1 r0
    std     r0, 8(r1)
    std     r2, 16(r1)
    mfsprg0 r0
    std     r0, 24(r1)
    .irp n, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    std     \n, (8 * \n)(r1)
    .endr
    mfcr    r0
    std     r0, 256(r1)
    mflr    r0
    std     r0, 264(r1)
    mfctr   r0
    std     r0, 272(r1)
    mfxer   r0
    std     r0, 280(r1)
    mfsrr0  r0
    std     r0, 288(r1)
    mfsrr1  r0
    std     r0, 296(r1)
    mfdar   r0
    std     r0, 304(r1)
    mfdsisr r0
    std     r0, 312(r1)

    mr      r4, r3              /* vector */
    mr      r3, r1              /* frame */
    lis     r1, __exc_stack_top@ha
    addi    r1, r1, __exc_stack_top@l
    lis     r2, .TOC.@ha
    addi    r2, r2, .TOC.@l
    li      r0, 0
    stdu    r0, -32(r1)
    bl      trap_handler

    lis     r1, g_frame@ha
    addi    r1, r1, g_frame@l
    mtctr   r3
    ld      r0, 256(r1)
    mtcr    r0
    ld      r0, 264(r1)
    mtlr    r0
    ld      r0, 280(r1)
    mtxer   r0
    .irp n, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4
    ld      \n, (8 * \n)(r1)
    .endr
    ld      r2, 16(r1)
    ld      r3, 24(r1)
    mtsprg0 r3
    ld      r3, 296(r1)         /* the MSR as it was, last: EE may come on */
    ld      r0, 0(r1)
    ld      r1, 8(r1)
    mtmsr   r3
    mfsprg0 r3
    bctr

    .org 0x3000
    .globl _start
_start:
    li      r3, 0x2000          /* MSR: FP; no translation */
    mtmsr   r3
    isync
    lis     r1, __stack_top@ha
    addi    r1, r1, __stack_top@l
    lis     r2, .TOC.@ha
    addi    r2, r2, .TOC.@l
    li      r0, 0
    stdu    r0, -32(r1)

    lis     r3, __bss_start@ha  /* zero .bss */
    addi    r3, r3, __bss_start@l
    lis     r4, __bss_end@ha
    addi    r4, r4, __bss_end@l
1:  cmpld   r3, r4
    bge     2f
    std     r0, 0(r3)
    addi    r3, r3, 8
    b       1b
2:
    bl      main
    nop
    /* main returns the finisher word; write it to the test device, then spin */
    lis     r4, 0x7800          /* 0xf0000100: lis would sign-extend 0xf000 */
    sldi    r4, r4, 1
    stw     r3, 0x100(r4)
3:  b       3b

    .section .bss
    .align 4
    .globl g_frame
g_frame:
    .space 320
