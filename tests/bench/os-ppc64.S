/*
 * os-ppc64.S - The operating-system workload's exception vectors, start code and trap
 * glue on ppc64-ref (os.c), as os-ppc.S has them on ppc-ref. The vectors run untranslated
 * in 64-bit mode, as the processor enters them; the common path saves every register to
 * g_frame, turns translation on (the kernel's segments map it where it is), calls
 * kernel_trap(vector) on the kernel stack, and returns with rfid from g_frame (which a
 * process switch has replaced): SRR1 there turns problem state on for the process.
 */
    .macro ADDR r, sym
    lis     \r, \sym@ha
    addi    \r, \r, \sym@l
    .endm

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
    VEC 0x380
    VEC 0x400
    VEC 0x480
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
    ADDR    r1, g_frame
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
    mfmsr   r0                  /* the kernel runs translated */
    ori     r0, r0, 0x30
    mtmsrd  r0
    isync
    ADDR    r1, __stack_top
    ADDR    r2, .TOC.
    li      r0, 0
    stdu    r0, -32(r1)
    bl      kernel_trap         /* r3 = the vector */
    nop

    .globl arch_user_enter
arch_user_enter:
    ADDR    r1, g_frame
    ld      r0, 288(r1)
    mtsrr0  r0
    ld      r0, 296(r1)
    mtsrr1  r0
    ld      r0, 256(r1)
    mtcr    r0
    ld      r0, 264(r1)
    mtlr    r0
    ld      r0, 272(r1)
    mtctr   r0
    ld      r0, 280(r1)
    mtxer   r0
    .irp n, 31, 30, 29, 28, 27, 26, 25, 24, 23, 22, 21, 20, 19, 18, 17, 16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4
    ld      \n, (8 * \n)(r1)
    .endr
    ld      r0, 0(r1)
    ld      r2, 16(r1)
    ld      r3, 24(r1)
    ld      r1, 8(r1)
    rfid

    .org 0x3000
    .globl _start
_start:
    mfmsr   r3                  /* ME, which only rfid sets; no translation yet */
    ori     r3, r3, 0x1000
    mtsrr1  r3
    ADDR    r3, 1f
    mtsrr0  r3
    rfid
1:  ADDR    r1, __stack_top
    ADDR    r2, .TOC.
    li      r0, 0
    stdu    r0, -32(r1)
    ADDR    r3, __bss_start     /* zero .bss */
    ADDR    r4, __bss_end
1:  cmpld   r3, r4
    bge     2f
    std     r0, 0(r3)
    addi    r3, r3, 8
    b       1b
2:  bl      main
    nop
3:  b       3b
