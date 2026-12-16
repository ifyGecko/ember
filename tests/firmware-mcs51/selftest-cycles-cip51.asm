; selftest-cycles-cip51.asm - the CIP-51's instruction timing, measured with its own
; Timer 0 (as31). Run on mcs51-ref with -o model=cip51 -o clock=cycle: the hart counts
; system clocks, and Timer 0/1 count a twelfth of them (the prescaler at reset).
;
;  1. A fixed sequence, branches taken and not, run 12 times and timed by Timer 0 in
;     mode 1. The clocks of each line are the CIP-51 instruction set summary's (the
;     "n/m" of a conditional branch: n not taken, m taken), written beside it with the
;     running sum: 169 a pass. Timer 0 counts the twelfths of the system clock that
;     fall between the end of SETB TR0 and the end of CLR TR0 (each write takes effect
;     when its instruction ends); the twelfths fall at a phase the program does not
;     know, so the time between is made a multiple of 12, and then the count is exact
;     whatever the phase: 9 NOPs 9, MOV R7,#12 2, 12 passes of 169, DJNZ R7 taken 11
;     times (3) and not once (2), CLR TR0 2: 12 x 169 + 48 = 2076 = 12 x 173. A line
;     the table misreads by d clocks moves the count by d.
;  2. A delay loop calibrated in clocks, with Timer 0 in mode 2 interrupting every 200
;     twelfths (2400 clocks): it must end with 10 interrupts taken (worked out below).
;
; Console: the serial port (SBUF), polled. The finisher is at external data 0xFF00:
; 0x55 there passes, a byte at 0xFF01 fails with that code (the failing part's tag in
; R7; `fail` prints it and A).

        .equ    FIN, 0xff00
        .equ    STACK, 0x60
        .equ    ISR_CNT, 0x30       ; Timer 0 interrupts taken
        .equ    SEQ_N, 173          ; part 1: (12 x 169 + 48) / 12

        .org    0x0000
        ljmp    start
        .org    0x000b              ; Timer 0
        inc     ISR_CNT             ; 2 clocks
        reti                        ; 5 clocks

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

; ---- 1. a fixed sequence, 12 times ----------------------------------------------------

t_seq:  mov     tmod, #0x01         ; Timer 0: mode 1 (16 bits), a timer, no gate
        mov     th0, #0
        mov     tl0, #0
        mov     0x20, #0x02         ; bit 0x01 (0x20.1) set, 0x00 clear
        setb    tr0                 ; Timer 0 counts from the end of this instruction
        nop                         ; 9 NOPs: 9 clocks
        nop
        nop
        nop
        nop
        nop
        nop
        nop
        nop
        mov     r7, #12             ; 2
                                    ; clocks  sum (a pass)
pass:
        mov     dptr,#jtab          ;  3      3   MOV DPTR,#data16
        mov     r0,#0x40            ;  2      5   MOV Rn,#data
        mov     a,#0x12             ;  2      7   MOV A,#data
        mov     r2,#0x34            ;  2      9
        add     a,r2                ;  1     10   ADD A,Rn: A = 0x46, CY 0
        addc    a,#0x01             ;  2     12   A = 0x47
        mov     0x50,#0x05          ;  3     15   MOV direct,#data
        mov     0x51,0x50           ;  3     18   MOV direct,direct
        mov     @r0,a               ;  2     20   MOV @Ri,A
        inc     @r0                 ;  2     22   INC @Ri: (0x40) = 0x48
        mov     b,#0x03             ;  3     25
        mul     ab                  ;  4     29   0x47 * 3 = 0xD5, B = 0
        mov     b,#0x10             ;  3     32
        div     ab                  ;  8     40   A = 0x0D, B = 0x05
        swap    a                   ;  1     41   A = 0xD0
        rl      a                   ;  1     42   A = 0xA1
        xch     a,0x50              ;  2     44   A = 0x05, (0x50) = 0xA1
        orl     0x50,#0x0e          ;  3     47   ORL direct,#data: 0xAF
        anl     0x50,a              ;  2     49   ANL direct,A: 0x05
        mov     a,0x50              ;  2     51   MOV A,direct
        xrl     a,#0x05             ;  2     53   A = 0
        movc    a,@a+dptr           ;  3     56   A = jtab[0] = 2
        jmp     @a+dptr             ;  3     59   to jtab + 2 = s_j
jtab:   .db     2, 0
s_j:    push    acc                 ;  2     61
        pop     0x52                ;  2     63
        lcall   s_sub               ;  9     72   LCALL 4, and s_sub's RET 5
        acall   s_sub               ;  8     80   ACALL 3, and s_sub's RET 5
        sjmp    s_1                 ;  3     83
s_1:    clr     c                   ;  1     84
        jc      s_2                 ;  2     86   not taken (each branch's target is the next line)
s_2:    jnc     s_3                 ;  3     89   taken
s_3:    jz      s_4                 ;  2     91   not taken (A = 2)
s_4:    jnz     s_5                 ;  3     94   taken
s_5:    setb    0x00                ;  2     96   SETB bit
        jnb     0x00,s_6            ;  3     99   not taken
s_6:    jb      0x00,s_7            ;  4    103   taken
s_7:    jbc     0x00,s_8            ;  4    107   taken, clears the bit
s_8:    jbc     0x00,s_9            ;  3    110   not taken
s_9:    cjne    a,#0x02,s_10        ;  3    113   not taken
s_10:   cjne    a,#0x03,s_11        ;  4    117   taken
s_11:   mov     r3,#2               ;  2    119
s_12:   djnz    r3,s_12             ;  5    124   taken (3), then not (2)
        mov     0x53,#2             ;  3    127
s_13:   djnz    0x53,s_13           ;  7    134   DJNZ direct: taken (4), then not (3)
        cjne    @r0,#0x48,s_14      ;  4    138   not taken
s_14:   cjne    r2,#0x34,s_15       ;  3    141   not taken
s_15:   cjne    a,0x52,s_16         ;  3    144   CJNE A,direct: not taken (2)
s_16:   mov     r4,0x52             ;  2    146   MOV Rn,direct
        mov     0x54,r4             ;  2    148   MOV direct,Rn
        mov     dptr,#0x0100        ;  3    151
        movx    @dptr,a             ;  3    154
        movx    a,@dptr             ;  3    157   A = 2
        inc     dptr                ;  1    158   INC DPTR
        mov     c,0x01              ;  2    160   MOV C,bit
        anl     c,/0x00             ;  2    162   ANL C,/bit
        cpl     c                   ;  1    163
        subb    a,#0x01             ;  2    165   A = 1
        xchd    a,@r0               ;  2    167   A = 0x08, (0x40) = 0x41
        da      a                   ;  1    168
        dec     a                   ;  1    169
        djnz    r7, pass            ; 3 taken, 2 the last time
        clr     tr0                 ; 2: its own clocks end the count
        mov     a, th0
        jnz     seq_bad             ; the count is below 256
        mov     a, tl0
        cjne    a, #SEQ_N, seq_bad
        mov     a, 0x40             ; and the arithmetic went as written beside it
        cjne    a, #0x41, seq_bad
        mov     a, 0x54
        cjne    a, #0x02, seq_bad
        mov     a, 0x50
        cjne    a, #0x05, seq_bad
        mov     a, 0x20             ; bits: 0x00 clear, 0x01 set
        cjne    a, #0x02, seq_bad
        ret
seq_bad:
        clr     tr0
        mov     r7, #1
        ljmp    fail

s_sub:  ret                         ; 5 (counted with its call above)

; ---- 2. a delay loop calibrated in clocks ---------------------------------------------
;
; Timer 0 in mode 2 reloads 56: it overflows every 256 - 56 = 200 twelfths of the
; system clock, 2400 clocks, and interrupts (IE: EA, ET0). The loop below takes, from
; the end of SETB TR0 to the end of CLR TR0:
;     MOV R5,#100              2
;     100 x (MOV R6,#82        2
;            81 x DJNZ R6      243 (taken: 3)
;            DJNZ R6           2   (not taken)
;            DJNZ R5           3)  (taken; 2 the last time)
;                                  = 100 x 250 - 1 = 24999
;     CLR TR0                  2   = 25003 clocks
; and each interrupt adds its service routine, INC direct (2) and RETI (5), plus the
; hardware's call to the vector (none on the core here; a few clocks on the part):
; with 10 interrupts 25003 + 70 = 25073, a little more on the part. Overflows fall
; within 12 clocks of 2400, 4800, ..., 24000 and the eleventh of 26400, after the loop:
; 10 interrupts.

t_delay:
        mov     tcon, #0
        mov     tmod, #0x02         ; Timer 0: mode 2, auto-reload from TH0
        mov     th0, #56
        mov     tl0, #56
        mov     ISR_CNT, #0
        mov     ie, #0x82           ; EA, ET0
        setb    tr0
        mov     r5, #100
dl_o:   mov     r6, #82
dl_i:   djnz    r6, dl_i
        djnz    r5, dl_o
        clr     tr0
        mov     ie, #0
        mov     a, ISR_CNT
        cjne    a, #10, dl_bad
        ret
dl_bad: mov     r7, #2
        ljmp    fail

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

banner:     .db "CIP-51 cycle self-test", 13, 10, 0
s_seq:      .db "timed sequence", 0
s_delay:    .db "calibrated delay", 0
s_ok:       .db ": ok", 13, 10, 0
s_pass:     .db "PASS", 13, 10, 0
s_fail:     .db "FAIL t=", 0
s_a:        .db " a=", 0
