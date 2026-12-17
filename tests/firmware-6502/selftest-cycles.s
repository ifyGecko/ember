; selftest-cycles.s - the 6502's instruction timing, measured with the board's own timer
; (sdas6500). Run on 6502-ref with -o clock=cycle: the hart counts cycles, and the timer
; counts those cycles. meson.build puts the model's two symbols in front of it: CMOS (1 on
; the 65c02 model, the W65C02S) and DECIMAL (0 on the 2a03).
;
;  1. A fixed sequence, indexed reads crossing a page and not, branches taken (within
;     the page and to another) and not, calls, the stack, an indirect jump, decimal
;     arithmetic, and on CMOS its own instructions, timed by timer 0: the store of LOAD's
;     low byte starts a period of 0x10000 cycles at the end of that store, and the load of
;     COUNT's low byte reads it at the end of that load, so it reads 0x100 - E, E the
;     cycles of the instructions after the store up to and including the load. Each
;     line's cycles are the data sheet's (the MOS 6500 table; the W65C02S data sheet and
;     the Rockwell matrix on CMOS), written beside it, NMOS and CMOS, and E is their sum.
;  2. A counting loop of 8 cycles a pass (INX, LDA zp, BEQ taken) that ends once timer
;     0's interrupt, one-shot after 803 cycles, sets a flag (worked out at t_loop).
;
; Console: the 16550 at 0x7F00, polled. The finisher is at 0x7F10: 0x55 there passes, a
; byte at 0x7F11 fails with that code (the failing part's number).

        .module selftest_cycles
        .r65c02
        .area   CODE (ABS)

        UART    = 0x7f00
        LSR     = 0x7f05
        FIN     = 0x7f10
        T0      = 0x7f20        ; gptimer: +0 CTRL (EN 1, IE 4), +4 STATUS, +8 LOAD,
                                ; +12 COUNT (32 bits each, little-endian)
        sptr    = 0x10
        flag    = 0x12
        res     = 0x13
        ptr     = 0x30          ; 0x02F0: (zp),Y and (zp)
        ptrx    = 0x52          ; 0x0200: (zp,X) from 0x32 with X = 0x20
        cell    = 0x40
        bitz    = 0x41
        JVEC    = 0x0280        ; JMP (abs)'s pointer

        .if     CMOS
SEQ_E   = 182                   ; 141 + JMP (abs) 1 + decimal ADC 1 + the CMOS part 39
        .else
SEQ_E   = 141
        .endif
LOOP_N  = 803
LOOP_X  = 102

        .org    0x8000
start:  sei
        cld
        ldx     #0xff
        txs
        lda     #<banner
        ldx     #>banner
        jsr     puts
        jsr     seq
        lda     #<s_seq
        ldx     #>s_seq
        jsr     puts
        lda     *res
        jsr     phex
        lda     *res
        cmp     #<(0x100 - SEQ_E)
        beq     1$
        lda     #1
        jmp     fail
1$:     jsr     t_loop
        lda     #<s_loop
        ldx     #>s_loop
        jsr     puts
        lda     *res
        jsr     phex
        lda     *res
        cmp     #LOOP_X
        beq     2$
        lda     #2
        jmp     fail
2$:     lda     #<s_pass
        ldx     #>s_pass
        jsr     puts
        lda     #0x55
        sta     FIN
        jmp     .

fail:   pha
        lda     #<s_fail
        ldx     #>s_fail
        jsr     puts
        pla
        sta     FIN+1
        jmp     .

putc:   pha
1$:     lda     LSR
        and     #0x20
        beq     1$
        pla
        sta     UART
        rts

; puts: the zero-terminated string at A (low), X (high)
puts:   sta     *sptr
        stx     *sptr+1
        ldy     #0
1$:     lda     [*sptr],y
        beq     2$
        jsr     putc
        iny
        bne     1$
2$:     rts

; phex: A in hex, then a newline
phex:   pha
        lsr     a
        lsr     a
        lsr     a
        lsr     a
        jsr     1$
        pla
        and     #0x0f
        jsr     1$
        lda     #10
        jmp     putc
1$:     cmp     #10
        bcc     2$
        adc     #6              ; C set: + 7
2$:     adc     #0x30
        jmp     putc

; ---- 1. a fixed sequence -----------------------------------------------------------

        .org    0x9000
seq:    lda     #0              ; LOAD = 0x10000: bytes 3, 2, 1 first
        sta     T0+11
        lda     #1
        sta     T0+10
        lda     #0
        sta     T0+9
        lda     #1              ; CTRL = EN
        sta     T0
        lda     #0xf0
        sta     *ptr
        lda     #0x02
        sta     *ptr+1
        sta     *ptrx+1
        lda     #0
        sta     *ptrx
        sta     *bitz
        lda     #<j1
        sta     JVEC
        lda     #>j1
        sta     JVEC+1
        ldx     #0x20
        ldy     #0xf0
        cld
        clc
        lda     #0
        sta     T0+8            ; start: the period begins at its end
        ;                                     NMOS CMOS
        nop                     ;               2    2
        lda     #5              ;               2    2
        adc     #3              ;               2    2   (binary)
        sta     *cell           ;               3    3
        lda     *cell           ;               3    3
        inc     *cell           ;               5    5   (17)
        lda     0x0200,x        ;               4    4   0x0220
        lda     0x02f0,y        ;               5    5   0x03E0: a page crossed
        lda     0x02f0,x        ;               5    5   0x0310: crossed
        lda     0x0210,y        ;               5    5   0x0300: crossed
        ldy     #0x08           ;               2    2
        lda     0x02f0,y        ;               4    4   0x02F8
        ldy     #0xf0           ;               2    2
        sta     0x0200,x        ;               5    5   (a store: no crossing extra)
        lda     [*ptr],y        ;               6    6   0x02F0 + 0xF0: crossed
        lda     [*0x32,x]       ;               6    6   (0x0200)
        sta     [*ptr],y        ;               6    6   (67)
        ldx     #3              ;               2    2
1$:     dex                     ;               6    6   (three times)
        bne     1$              ;               8    8   (taken 3 + 3, not 2) (83)
        ldx     #0x20           ;               2    2
        pha                     ;               3    3
        pla                     ;               4    4
        jsr     sub             ;               6    6
        ;       sub: rts                        6    6   (104)
        jmp     [JVEC]          ;               5    6
j1:     inc     0x0200          ;               6    6
        asl     a               ;               2    2
        bit     *cell           ;               3    3
        sed                     ;               2    2
        clc                     ;               2    2
        adc     #1              ;               2    3   (decimal: CMOS one more; 2a03: binary)
        cld                     ;               2    2
        lda     #0              ;               2    2
        jmp     far1            ;               3    3   (133, CMOS 135)

sub:    rts

        .org    0x90f8
far1:   beq     far2            ;               4    4   (taken, to another page)
        .org    0x9110
far2:
        .if     CMOS
        bra     3$              ;                    3
3$:     stz     *bitz           ;                    3
        phx                     ;                    3
        plx                     ;                    4
        inc     a               ;                    2
        lda     [*ptr]          ;                    5
        bbr0    *bitz, 4$       ;                    6   (taken, within the page)
4$:     asl     0x0200,x        ;                    6   0x0220 (W65C02S; the matrix: 7)
        asl     0x02f0,x        ;                    7   0x0310: crossed (39)
        .endif
        lda     T0+12           ;               4    4   (141, CMOS 182)
        sta     *res
        lda     #0
        sta     T0              ; CTRL = 0
        rts

; ---- 2. a counting loop ------------------------------------------------------------
;
; Timer 0 one-shot after N = 803 cycles with its interrupt, from the end of the store
; that sets EN and IE. A pass is INX 2, LDA zp 3, BEQ 3 (taken, within the page), so
; pass k's instructions end at 8(k-1) + 2, + 5 and 8k. The interrupt is taken at the
; first of those at or past N (taking it costs no cycles here): 803 = 8 * 100 + 3, so
; at 805, after the LDA of pass 101, which read the flag clear; its BEQ is taken, pass
; 102's LDA reads it set and the loop ends with X = 102 (taken one boundary sooner,
; after pass 101's INX: 101).

        .org    0x9200
t_loop: lda     #0
        sta     T0
        sta     *flag
        sta     T0+11
        sta     T0+10
        lda     #>LOOP_N
        sta     T0+9
        lda     #<LOOP_N
        sta     T0+8
        ldx     #0
        lda     #5              ; EN | IE, one-shot
        cli
        sta     T0              ; the period begins at its end
1$:     inx
        lda     *flag
        beq     1$
        sei
        stx     *res
        lda     #0
        sta     T0
        rts

irq:    pha
        lda     #1
        sta     *flag
        sta     T0+4            ; clear IF
        pla
nmi:    rti

banner: .ascii  "6502 cycle self-test\n"
        .db     0
s_seq:  .ascii  "1. sequence: "
        .db     0
s_loop: .ascii  "2. loop: "
        .db     0
s_fail: .ascii  "FAIL\n"
        .db     0
s_pass: .ascii  "PASS\n"
        .db     0

        .org    0xfffa
        .dw     nmi, start, irq
