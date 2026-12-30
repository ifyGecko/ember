; callstest.s - A guest whose BRKs an instrument answers (sdas6500; 6502-test -o calls=1,
; tests/boards/calls8.h, uam/calls.h). On the instruction clock, a cycle clock or bus-timed,
; on every model.
;
; 256 rounds: a sum the handler keeps, compared with the guest's own; every 8th round BRK 30h,
; which nobody answers, so that the guest's vector complements A; every 16th an interrupt asked
; for and waited for, whose handler lowers the line through a call. An answered BRK goes on
; behind its signature with nothing pushed: the vector sees no other number.
; Prints "calls: PASS" through calls, and ends with status 0; else "calls: FAIL", status 1.

        .module callstest
        .area   CODE (ABS)

        FIN     = 0x7f10
        round   = 0x10
        sum     = 0x11
        arg     = 0x12
        irqs    = 0x13
        traps   = 0x14
        bad     = 0x15
        spat    = 0x16
        old     = 0x17

        .org    0x8000
start:  sei
        cld
        ldx     #0xff
        txs
        lda     #0
        sta     *round
        sta     *sum
        sta     *irqs
        sta     *traps
        sta     *bad
        cli
        jmp     work

        .org    0x8040
work:
loop:   lda     *round
        asl     a
        eor     #0x5a
        sta     *arg
        lda     *sum            ; sum = 5 sum + arg
        asl     a
        asl     a
        clc
        adc     *sum
        clc
        adc     *arg
        sta     *sum
        tsx
        stx     *spat
        lda     *arg
        .db     0x00,0x10       ; brk 10
        cmp     *sum
        beq     1$
        inc     *bad
1$:     tsx
        cpx     *spat
        beq     2$
        inc     *bad
2$:     lda     *round
        and     #7
        bne     3$
        lda     *arg
        .db     0x00,0x30       ; brk 30: nobody
        eor     #0xff
        cmp     *arg
        beq     3$
        inc     *bad
3$:     lda     *round
        and     #15
        bne     next
        lda     *irqs
        sta     *old
        lda     *round
        .db     0x00,0x20       ; brk 20
wait:   lda     *irqs
        cmp     *old
        beq     wait
next:   inc     *round
        bne     loop

        lda     *traps
        cmp     #32
        beq     4$
        inc     *bad
4$:     lda     *irqs
        cmp     #16
        beq     5$
        inc     *bad
5$:     ldy     #0
        ldx     *bad
        bne     fail
6$:     lda     s_pass,y
        beq     7$
        .db     0x00,0x08       ; brk 08
        iny
        bne     6$
7$:     lda     #0x55
        sta     FIN
8$:     jmp     8$
fail:   lda     s_fail,y
        beq     9$
        .db     0x00,0x08
        iny
        bne     fail
9$:     lda     #1
        sta     FIN+1
        jmp     9$

vector: pha
        txa
        pha
        tsx
        lda     0x0103,x
        and     #0x10
        bne     isbrk
        inc     *irqs
        .db     0x00,0x28       ; brk 28, with interrupts off
        pla
        tax
        pla
        rti
isbrk:  inc     *traps
        pla
        tax
        pla
        eor     #0xff
        rti

s_pass: .ascii  "calls: PASS"
        .db     10,0
s_fail: .ascii  "calls: FAIL"
        .db     10,0

        .org    0xfffa
        .dw     vector
        .dw     start
        .dw     vector
