/*
 * start.S - 64-bit PowerPC interrupt vectors, reset entry and the trap trampoline for the
 * self-test. Each vector saves r3 in SPRG0, loads its offset and joins the common path,
 * which saves every GPR and CR, LR, CTR, XER, SRR0, SRR1, DAR and DSISR to g_frame, calls
 * trap_handler(frame, vector) on its own stack and returns with rfid to the address it
 * gives, under the frame's SRR1.
 *
 * With HIGH_IMAGE (link-high.ld) the vectors and _start stay below 4 GiB and everything else is
 * above: addresses take all 64 bits, and a call from here goes through CTR.
 */
    .macro ADDR r, sym
#ifdef HIGH_IMAGE
    lis     \r, \sym@highest
    ori     \r, \r, \sym@higher
    sldi    \r, \r, 32
    oris    \r, \r, \sym@high
    ori     \r, \r, \sym@l
#else
    lis     \r, \sym@ha
    addi    \r, \r, \sym@l
#endif
    .endm

    .macro CALL fn
#ifdef HIGH_IMAGE
    ADDR    r12, \fn
    mtctr   r12
    bctrl
#else
    bl      \fn
#endif
    .endm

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
    VEC 0x380   /* data segment */
    VEC 0x400   /* instruction storage */
    VEC 0x480   /* instruction segment */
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
    mfdar   r0
    std     r0, 304(r1)
    mfdsisr r0
    std     r0, 312(r1)

    mr      r4, r3              /* vector */
    mr      r3, r1              /* frame */
    ADDR    r1, __exc_stack_top
    ADDR    r2, .TOC.
    li      r0, 0
    stdu    r0, -32(r1)
    CALL    trap_handler

    ADDR    r1, g_frame
    mtsrr0  r3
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
    ld      r2, 16(r1)
    ld      r3, 24(r1)
    ld      r0, 0(r1)
    ld      r1, 8(r1)
    rfid

    .org 0x3000
    .globl _start
_start:
    li      r3, 0x2000          /* MSR: FP; no translation */
#ifdef BENCH_ALTIVEC
    oris    r3, r3, 0x0200      /* VEC: the benchmarks have no handler that turns it on */
#endif
    mtmsr   r3
    isync
    mfmsr   r3                  /* and ME, which only rfid sets */
    ori     r3, r3, 0x1000
    mtsrr1  r3
    ADDR    r3, 1f
    mtsrr0  r3
    rfid
1:
    ADDR    r1, __stack_top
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
2:
    CALL    main
    nop
    /* main returns the finisher word; write it to the test device, then spin */
    lis     r4, 0x7800          /* 0xf0000100: lis would sign-extend 0xf000 */
    sldi    r4, r4, 1
    stw     r3, 0x100(r4)
3:  b       3b

/*
 * enter_user(pc, arg): continue at `pc` in problem state with r3 = arg, on the same stack;
 * the MSR as now plus PR, with which rfid also sets EE, IR and DR. The trap handler ends the
 * excursion by returning user_resume with PR clear in the frame's SRR1: it puts back the
 * MSR and what a function has to keep, and returns from enter_user.
 */
    .text
    .globl enter_user
enter_user:
    ADDR    r5, g_saved
    std     r1, 0(r5)
    mflr    r0
    std     r0, 8(r5)
    mfcr    r0
    std     r0, 16(r5)
    mfmsr   r6
    std     r6, 24(r5)
    .irp n, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    std     \n, (8 * \n)(r5)
    .endr
    mtsrr0  r3
    ori     r6, r6, 0x4000      /* PR */
    mtsrr1  r6
    mr      r12, r3             /* a function's address, by the ABI */
    mr      r3, r4
    rfid

    .globl user_resume
user_resume:
    ADDR    r5, g_saved
    ld      r0, 24(r5)
    mtmsrd  r0
    isync
    ld      r1, 0(r5)
    ld      r0, 8(r5)
    mtlr    r0
    ld      r0, 16(r5)
    mtcr    r0
    .irp n, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31
    ld      \n, (8 * \n)(r5)
    .endr
    blr

    .section .bss
    .align 4
    .globl g_frame
g_frame:
    .space 320
g_saved:
    .space 256

#ifdef PARK_SECONDARIES
/*
 * The entry point of the benchmarks' images (tests/bench/meson.build defines the name
 * and links with -e _park): every processor but 0 waits for good, as in
 * ../firmware-ppc/start.S.
 */
    .text
    .globl _park
_park:
    mfspr   r3, 1023            /* PIR: its number */
    cmpwi   r3, 0
    beq     2f
1:  mfmsr   r3
    oris    r3, r3, 0x0004      /* MSR[POW]: sleep, interrupts off */
    mtmsrd  r3
    isync
    b       1b
2:  b       _start
#endif
