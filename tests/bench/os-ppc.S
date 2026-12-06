/*
 * os-ppc.S - The operating-system workload's exception vectors, start code and trap
 * glue on ppc-ref (os.c). The vectors are at 0 (MSR[IP] = 0) and run untranslated, as
 * the processor enters them: each saves r3 in SPRG0, loads its offset and joins the
 * common path, which saves every register to g_frame, turns translation on (the
 * kernel's BATs map it where it is), calls kernel_trap(vector) on the kernel stack,
 * and returns with rfi from g_frame (which a process switch has replaced): SRR1 there
 * turns problem state and translation on for the process.
 */
    .section .text.init, "ax"

    .macro VEC off
    .org \off
    mtsprg0 r3
    li      r3, \off
    b       exc_common
    .endm

    VEC 0x100
    VEC 0x200
    VEC 0x300
    VEC 0x400
    VEC 0x500
    VEC 0x600
    VEC 0x700
    VEC 0x800
    VEC 0x900
    VEC 0xc00
    VEC 0xd00

    .org 0x1000
exc_common:
    mtsprg1 r1
    lis     r1, g_frame@ha
    addi    r1, r1, g_frame@l
    stw     r0, 0(r1)
    mfsprg1 r0
    stw     r0, 4(r1)
    stw     r2, 8(r1)
    mfsprg0 r0
    stw     r0, 12(r1)
    stmw    r4, 16(r1)
    mfcr    r0
    stw     r0, 128(r1)
    mflr    r0
    stw     r0, 132(r1)
    mfctr   r0
    stw     r0, 136(r1)
    mfxer   r0
    stw     r0, 140(r1)
    mfsrr0  r0
    stw     r0, 144(r1)
    mfsrr1  r0
    stw     r0, 148(r1)
    mfmsr   r0                  /* the kernel runs translated */
    ori     r0, r0, 0x30
    mtmsr   r0
    isync
    lis     r1, __stack_top@ha
    addi    r1, r1, __stack_top@l
    li      r0, 0
    stwu    r0, -16(r1)
    bl      kernel_trap         /* r3 = the vector */

    .globl arch_user_enter
arch_user_enter:
    lis     r1, g_frame@ha
    addi    r1, r1, g_frame@l
    lwz     r0, 144(r1)
    mtsrr0  r0
    lwz     r0, 148(r1)
    mtsrr1  r0
    lwz     r0, 128(r1)
    mtcr    r0
    lwz     r0, 132(r1)
    mtlr    r0
    lwz     r0, 136(r1)
    mtctr   r0
    lwz     r0, 140(r1)
    mtxer   r0
    lwz     r0, 0(r1)
    lwz     r2, 8(r1)
    lwz     r3, 12(r1)
    lmw     r4, 16(r1)
    lwz     r1, 4(r1)
    rfi

    .org 0x3000
    .globl _start
_start:
    li      r3, 0x1000          /* MSR: ME; IP = 0 (vectors at 0), no translation yet */
    mtmsr   r3
    isync
    lis     r1, __stack_top@ha
    addi    r1, r1, __stack_top@l
    li      r0, 0
    stwu    r0, -16(r1)
    lis     r3, __bss_start@ha  /* zero .bss */
    addi    r3, r3, __bss_start@l
    lis     r4, __bss_end@ha
    addi    r4, r4, __bss_end@l
1:  cmplw   r3, r4
    bge     2f
    stw     r0, 0(r3)
    addi    r3, r3, 4
    b       1b
2:  bl      main
3:  b       3b
