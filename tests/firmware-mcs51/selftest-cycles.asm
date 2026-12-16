; selftest-cycles.asm - the 8051's instruction timing, measured with its own Timer 0
; (as31). Run on mcs51-ref with -o clock=cycle (model 8051 or 8052): the hart counts
; machine cycles of 12 oscillator periods, and Timer 0/1 count those machine cycles.
;
;  1. A fixed sequence, branches taken and not, timed by Timer 0 in mode 1. The cycles
;     of each line are the MCS-51 family user's manual's (its instruction set table's
;     oscillator periods divided by 12), written beside it with the running sum. The
;     timer counts from the end of SETB TR0 to the end of CLR TR0 (each write takes
;     effect when its instruction ends), so CLR TR0's own cycle is counted and SETB's
;     is not. A line the sequence jumps over is marked "not run".
;  2. A delay loop calibrated in cycles, with Timer 0 in mode 2 interrupting every 200
;     machine cycles: it must end with 10 interrupts taken (worked out below).
;
; Console: the serial port (SBUF), polled. The finisher is at external data 0xFF00:
; 0x55 there passes, a byte at 0xFF01 fails with that code (the failing part's tag in
; R7; `fail` prints it and A).

        .equ    FIN, 0xff00
        .equ    STACK, 0x60
        .equ    ISR_CNT, 0x30       ; Timer 0 interrupts taken
        .equ    SEQ_SUM, 134        ; part 1's hand sum (the sum on CLR TR0's line)

        .org    0x0000
        ljmp    start
        .org    0x000b              ; Timer 0
        inc     ISR_CNT             ; 1 cycle
        reti                        ; 2 cycles

        .org    0x0100
start:  mov     sp, #STACK
        mov     scon, #0x50         ; mode 1, REN
        mov     ie, #0
        mov     dptr, #banner
        lcall   puts
        mov     r7, #1
        lcall   t_seq
        mov     dptr, #s_seq
        lcall   ok
        mov     r7, #2
        lcall   t_delay
        mov     dptr, #s_delay
        lcall   ok
        mov     dptr, #s_pass
        lcall   puts
        mov     dptr, #FIN
        mov     a, #0x55
        movx    @dptr, a
halt:   sjmp    halt

; ---- 1. a fixed sequence ------------------------------------------------------------

t_seq:  mov     tmod, #0x01         ; Timer 0: mode 1 (16 bits), a timer, no gate
        mov     th0, #0
        mov     tl0, #0
        mov     0x20, #0x02         ; bit 0x01 (0x20.1) set, 0x00 and 0x02 clear
        mov     r0, #0x40
        mov     p2, #0x01           ; MOVX @Ri's page
        mov     dptr, #jtab
        setb    tr0                 ; Timer 0 counts from the end of this instruction
                                    ; cycles  sum
        nop                         ;  1        1
        mov     a, #0x12            ;  1        2   MOV A,#data
        mov     r2, #0x34           ;  1        3   MOV Rn,#data
        add     a, r2               ;  1        4   A = 0x46
        addc    a, #0x01            ;  1        5   A = 0x47
        mov     0x50, #0x05         ;  2        7   MOV direct,#data
        mov     0x51, 0x50          ;  2        9   MOV direct,direct
        mov     @r0, a              ;  1       10   MOV @Ri,A
        inc     @r0                 ;  1       11   INC @Ri: (0x40) = 0x48
        mov     b, #0x03            ;  2       13   MOV direct,#data
        mul     ab                  ;  4       17   0x47 * 3 = 0xD5, B = 0
        mov     b, #0x10            ;  2       19
        div     ab                  ;  4       23   A = 0x0D, B = 0x05
        swap    a                   ;  1       24   A = 0xD0
        rl      a                   ;  1       25   A = 0xA1
        xch     a, 0x50             ;  1       26   A = 0x05, (0x50) = 0xA1
        orl     0x50, #0x0e         ;  2       28   ORL direct,#data: 0xAF
        anl     0x50, a             ;  1       29   ANL direct,A: 0x05
        mov     a, 0x50             ;  1       30   MOV A,direct
        xrl     a, #0x05            ;  1       31   A = 0
        movc    a, @a+dptr          ;  2       33   A = jtab[0] = 2
        jmp     @a+dptr             ;  2       35   to jtab + 2 = s_j
jtab:   .db     2, 0
s_j:    inc     dptr                ;  2       37
        mov     dptr, #0x0100       ;  2       39   MOV DPTR,#data16
        movx    @dptr, a            ;  2       41   (0x0100) = 2
        inc     a                   ;  1       42   A = 3
        movx    a, @dptr            ;  2       44   A = 2
        mov     r1, #0x00           ;  1       45
        movx    a, @r1              ;  2       47   page 1: (0x0100), A = 2
        push    acc                 ;  2       49
        pop     0x52                ;  2       51
        lcall   s_sub               ;  4       55   LCALL 2, and s_sub's RET 2
        acall   s_sub               ;  4       59   ACALL 2, and s_sub's RET 2
        ljmp    s_l                 ;  2       61
        nop                         ;              not run
s_l:    ajmp    s_aj                ;  2       63
        nop                         ;              not run
s_aj:   sjmp    s_s                 ;  2       65
        nop                         ;              not run
s_s:    clr     c                   ;  1       66
        jc      seq_bad             ;  2       68   not taken
        jnc     s_t1                ;  2       70   taken
        nop                         ;              not run
s_t1:   jz      seq_bad             ;  2       72   not taken (A = 2)
        jnz     s_t2                ;  2       74   taken
        nop                         ;              not run
s_t2:   setb    0x00                ;  1       75   SETB bit
        jnb     0x00, seq_bad       ;  2       77   not taken
        jb      0x00, s_t3          ;  2       79   taken
        nop                         ;              not run
s_t3:   jbc     0x00, s_t4          ;  2       81   taken, clears the bit
        nop                         ;              not run
s_t4:   jbc     0x00, seq_bad       ;  2       83   not taken
        mov     c, 0x01             ;  1       84   MOV C,bit: CY = 1
        orl     c, 0x00             ;  2       86   ORL C,bit
        anl     c, /0x00            ;  2       88   ANL C,/bit: CY = 1
        mov     0x02, c             ;  2       90   MOV bit,C
        cpl     c                   ;  1       91   CY = 0
        orl     c, /0x02            ;  2       93   ORL C,/bit: CY = 0
        anl     c, 0x01             ;  2       95   ANL C,bit: CY = 0
        cpl     0x00                ;  1       96   CPL bit: sets it
        clr     0x01                ;  1       97   CLR bit
        cjne    a, #0x02, seq_bad   ;  2       99   not taken (A = 2)
        cjne    a, #0x03, s_t5      ;  2      101   taken
        nop                         ;              not run
s_t5:   mov     r3, #3              ;  1      102
s_d:    djnz    r3, s_d             ;  6      108   taken twice, then not
        mov     0x53, #2            ;  2      110
s_d2:   djnz    0x53, s_d2          ;  4      114   DJNZ direct: taken once, then not
        cjne    @r0, #0x48, seq_bad ;  2      116   not taken
        cjne    r2, #0x34, seq_bad  ;  2      118   not taken
        cjne    a, 0x52, seq_bad    ;  2      120   CJNE A,direct: not taken (2)
        add     a, #0x08            ;  1      121   A = 0x0A
        da      a                   ;  1      122   A = 0x10
        xchd    a, @r0              ;  1      123   A = 0x18, (0x40) = 0x40
        subb    a, #0x08            ;  1      124   A = 0x10 (CY 0)
        rrc     a                   ;  1      125   A = 0x08
        dec     a                   ;  1      126   A = 0x07
        cpl     a                   ;  1      127   A = 0xF8
        inc     r2                  ;  1      128
        dec     0x53                ;  1      129   DEC direct
        mov     r4, 0x52            ;  2      131   MOV Rn,direct
        mov     0x54, r4            ;  2      133   MOV direct,Rn
        clr     tr0                 ;  1      134   its own cycle ends the count
        mov     a, th0
        jnz     seq_bad             ; the count is below 256
        mov     a, tl0
        cjne    a, #SEQ_SUM, seq_bad
        mov     a, 0x50             ; and the arithmetic went as written beside it
        cjne    a, #0x05, seq_bad
        mov     a, 0x40
        cjne    a, #0x40, seq_bad
        mov     a, 0x54
        cjne    a, #0x02, seq_bad
        mov     a, 0x20             ; bits: 0x00 set, 0x01 clear, 0x02 set
        cjne    a, #0x05, seq_bad
        ret
seq_bad:
        clr     tr0
        ljmp    fail

s_sub:  ret                         ;  2 (counted with its call above)

; ---- 2. a delay loop calibrated in cycles -------------------------------------------
;
; Timer 0 in mode 2 reloads 56: it overflows every 256 - 56 = 200 machine cycles and
; interrupts (IE: EA, ET0). The loop below takes, from the end of SETB TR0 to the end
; of CLR TR0:
;     MOV R5,#5                1
;     5 x (MOV R6,#205         1
;          205 x DJNZ R6       410
;          DJNZ R5             2)    = 5 x 413 = 2065
;     CLR TR0                  1
;                                    = 2067 cycles
; and each interrupt adds its service routine, INC direct (1) and RETI (2), plus the
; hardware's call to the vector (2 machine cycles on the part; none on the core here):
; with 10 interrupts 2067 + 10 x 3 to 5 = 2097 to 2117 cycles. Overflows fall at 200,
; 400, ..., 2000 and the eleventh at 2200, after the loop: 10 interrupts. Timer 0
; counting instructions instead (the instruction clock) would see 1037 + 30 and take 5.

t_delay:
        mov     tcon, #0
        mov     tmod, #0x02         ; Timer 0: mode 2, auto-reload from TH0
        mov     th0, #56
        mov     tl0, #56
        mov     ISR_CNT, #0
        mov     ie, #0x82           ; EA, ET0
        setb    tr0
        mov     r5, #5
dl_o:   mov     r6, #205
dl_i:   djnz    r6, dl_i
        djnz    r5, dl_o
        clr     tr0
        mov     ie, #0
        mov     a, ISR_CNT
        cjne    a, #10, dl_bad
        ret
dl_bad: ljmp    fail

; ---- console --------------------------------------------------------------------------

putc:   mov     sbuf, a
putc_w: jnb     ti, putc_w
        clr     ti
        ret

puts:   clr     a
        movc    a, @a+dptr
        jz      puts_e
        lcall   putc
        inc     dptr
        sjmp    puts
puts_e: ret

puthex: push    acc
        swap    a
        lcall   putnib
        pop     acc
putnib: anl     a, #0x0f
        add     a, #0xf6            ; A - 10; CY if A >= 10
        jnc     putn_d
        add     a, #0x07
putn_d: add     a, #0x3a
        ljmp    putc

ok:     lcall   puts
        mov     dptr, #s_ok
        ljmp    puts

; Print "FAIL t=<R7> a=<A>" and end the run with code R7.
fail:   push    acc
        mov     dptr, #s_fail
        lcall   puts
        mov     a, r7
        lcall   puthex
        mov     dptr, #s_a
        lcall   puts
        pop     acc
        lcall   puthex
        mov     a, #10
        lcall   putc
        mov     dptr, #FIN + 1
        mov     a, r7
        movx    @dptr, a
fail_h: sjmp    fail_h

banner:     .db "8051 cycle self-test", 13, 10, 0
s_seq:      .db "timed sequence", 0
s_delay:    .db "calibrated delay", 0
s_ok:       .db ": ok", 13, 10, 0
s_pass:     .db "PASS", 13, 10, 0
s_fail:     .db "FAIL t=", 0
s_a:        .db " a=", 0
