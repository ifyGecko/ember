; selftest-cycles.s - the Z80's instruction timing, measured with the board's own CTC
; (sdasz80). Run on z80-ref with -o clock=cycle (model nmos or cmos): the hart counts
; T-states, and the CTC's prescaler counts those T-states.
;
;  1. A fixed sequence, branches taken and not, block instructions repeating and not,
;     timed by CTC channel 0 (a timer, prescaler 16, time constant 256, no interrupt).
;     The T-states of each line are the Z80 CPU user manual's, written beside it with the
;     running sum. The channel counts from the end of the OUT that writes its time
;     constant (when the write takes effect) to the end of the IN that reads it: E, the
;     sum on the RET's line plus the IN's 11, is 1136, 71 sixteens, and the IN reads
;     256 - 71. A sixteenth hides an error below 16, so the sequence runs twice, the
;     second time with 15 T-states more before it (NOP, NOP, LD r,n): both must read 71,
;     which holds only when E is exactly 1136 (any E from 1121 to 1151 reads 71 one way
;     or the other, but only 1136 reads 71 both ways).
;  2. A delay loop calibrated in T-states, with channel 1 interrupting every 800 (IM 2):
;     it must end with 10 interrupts taken (worked out below).
;  3. A JR loop waiting for an interrupt from channel 2 (prescaler 256, time constant
;     100: 25600 T-states), counting its passes in DE: it must count 733 (worked out
;     below).
;
; Console: the 16550 at port 0, written without waiting. The finisher is at port 0xF0:
; 0x55 passes, a byte at 0xF1 fails with that code (the failing part's number).

UART    = 0x00
SCR     = 0x07          ; the 16550's scratch register: an I/O byte that reads back
CTC0    = 0x10
CTC1    = 0x11
CTC2    = 0x12
TEST    = 0xF0
BUF     = 0xF100
DST     = 0xF200
IXBUF   = 0xF300
IM2TAB  = 0xF400        ; the CTC's vectors: base 0x10, channel n at 0x10 + 2n
CNT1    = 0xF500        ; channel 1's interrupts
FLAG    = 0xF501        ; channel 2's interrupt came
SEQ_N   = 71            ; part 1: E / 16

	.area	_HEADER (ABS)
	.org	0
	jp	start

	.org	0x100
start:
	ld	sp,#0x0000
	ld	de,#s_hello
	call	puts
	ld	a,#1
	call	t_seq
	ld	a,#2
	call	t_delay
	ld	a,#3
	call	t_spin
	ld	de,#s_pass
	call	puts
	ld	a,#0x55
	out	(TEST),a
	halt

; ---- 1. a fixed sequence ----------------------------------------------------------

t_seq:	ld	(part),a
	di
	ld	hl,#BUF                 ; BUF: 1, 2, 3, ...; DST and IXBUF zero
	ld	b,#16
	ld	a,#1
1$:	ld	(hl),a
	inc	hl
	inc	a
	djnz	1$
	ld	hl,#DST
	ld	de,#DST+1
	ld	bc,#0x1FF
	ld	(hl),#0
	ldir
	ld	a,#0x07                 ; channel 0: timer, prescaler 16, constant follows, reset
	out	(CTC0),a
	xor	a                       ; 256
	out	(CTC0),a                ; counts from the end of this instruction
	call	seq
	in	a,(CTC0)                ; read at the end of this instruction
	neg                             ; sixteens elapsed
	cp	#SEQ_N
	jp	nz,fail_a
	ld	a,#0x07
	out	(CTC0),a
	xor	a
	out	(CTC0),a
	nop                             ; 4
	nop                             ; 4
	ld	c,#0                    ; 7: 15 more
	call	seq
	in	a,(CTC0)
	neg
	cp	#SEQ_N
	jp	nz,fail_a
	ld	a,#0x03                 ; channel 0 stopped
	out	(CTC0),a
	ld	a,(DST+2)               ; and the data went as written beside it (twice)
	cp	#3
	jp	nz,fail_a
	ld	a,(IXBUF+2)
	cp	#0x86
	jp	nz,fail_a
	ld	a,(IXBUF)               ; 0x01 after one run, 0x03 after two
	cp	#0x03
	jp	nz,fail_a
	ld	a,(DST+10)              ; 0x88 after one run, 0xCC after two
	cp	#0xCC
	jp	nz,fail_a
	ld	hl,(DST+8)
	ld	a,h
	cp	#0x22
	jp	nz,fail_a
	ld	de,#s_seq
	jp	ok

; The sequence; T-states per line (the manual's) and the running sum from the end of the
; OUT that starts the count. A conditional branch's target is the next line, so only its
; time depends on whether it is taken. The values beside the lines are the first run's.
seq:
        ld      hl,#BUF             ;  10      27   LD dd,nn
        ld      de,#DST             ;  10      37
        ld      bc,#3               ;  10      47
        ldir                        ;  58     105   repeats twice (21 each), then ends (16)
        ld      hl,#BUF             ;  10     115
        ld      bc,#4               ;  10     125
        ld      a,#2                ;   7     132   LD r,n
        cpir                        ;  37     169   BUF[0] = 1 repeats (21), BUF[1] = 2 ends it (16)
        ld      b,#3                ;   7     176
1$:     djnz    1$                  ;  34     210   taken twice (13 each), then not (8)
        xor     a                   ;   4     214   A = 0, Z set
        jr      nz,2$               ;   7     221   not taken
2$:     jr      z,3$                ;  12     233   taken
3$:     jp      nz,4$               ;  10     243   not taken
4$:     jp      z,5$                ;  10     253   taken
5$:     call    nz,s_ret            ;  10     263   not taken
        call    z,s_ret             ;  33     296   taken (17); s_ret: RET NZ not taken (5), RET Z taken (11)
        ld      ix,#IXBUF           ;  14     310   LD IX,nn
        ld      2(ix),#5            ;  19     329   LD (IX+d),n
        inc     2(ix)               ;  23     352   6
        ld      a,2(ix)             ;  19     371   A = 6
        add     a,2(ix)             ;  19     390   A = 12
        set     7,2(ix)             ;  23     413   (IX+2) = 0x86
        bit     7,2(ix)             ;  20     433
        ld      iy,#IXBUF           ;  14     447
        ld      b,2(iy)             ;  19     466   B = 0x86
        ld      c,a                 ;   4     470   LD r,r'
        push    bc                  ;  11     481
        pop     de                  ;  10     491   DE = 0x860C
        push    ix                  ;  15     506
        ex      (sp),hl             ;  19     525   HL = IXBUF
        pop     iy                  ;  14     539   IY = BUF + 2 (HL after CPIR)
        rlc     b                   ;   8     547   B = 0x0D, carry
        rl      (hl)                ;  15     562   (IXBUF) = 0x01, no carry
        ld      a,(hl)              ;   7     569   A = 1
        sla     a                   ;   8     577   A = 2
        srl     b                   ;   8     585   B = 6, carry
        adc     a,b                 ;   4     589   A = 9
        ld      hl,#0x1234          ;  10     599
        ld      de,#0x0234          ;  10     609
        or      a                   ;   4     613   no carry
        sbc     hl,de               ;  15     628   HL = 0x1000
        adc     hl,hl               ;  15     643   HL = 0x2000
        add     hl,de               ;  11     654   HL = 0x2234
        ld      (DST+8),hl          ;  16     670   LD (nn),HL
        ld      bc,(DST+8)          ;  20     690   LD dd,(nn): BC = 0x2234
        ex      de,hl               ;   4     694
        exx                         ;   4     698
        exx                         ;   4     702
        ex      af,af'              ;   4     706
        ex      af,af'              ;   4     710
        inc     bc                  ;   6     716   BC = 0x2235
        dec     de                  ;   6     722
        neg                         ;   8     730   A = 0xF7
        cpl                         ;   4     734   A = 0x08
        ld      (DST+10),a          ;  13     747   LD (nn),A
        ld      a,(DST+10)          ;  13     760   LD A,(nn)
        ld      hl,#DST+10          ;  10     770
        rld                         ;  18     788   (DST+10) = 0x88, A = 0
        inc     (hl)                ;  11     799   0x89
        dec     (hl)                ;  11     810   0x88
        ld      a,#0x5A             ;   7     817
        out     (SCR),a             ;  11     828   OUT (n),A
        in      a,(SCR)             ;  11     839   IN A,(n)
        ld      c,#SCR              ;   7     846
        in      d,(c)               ;  12     858   IN r,(C): D = 0x5A
        out     (c),d               ;  12     870   OUT (C),r
        ld      a,i                 ;   9     879
        ld      r,a                 ;   9     888
        im      1                   ;   8     896
        scf                         ;   4     900
        ccf                         ;   4     904   no carry
        jr      c,6$                ;   7     911   not taken
6$:     jr      nc,7$               ;  12     923   taken
7$:     ld      hl,#BUF+4           ;  10     933
        ld      de,#DST+20          ;  10     943
        ld      bc,#1               ;  10     953
        lddr                        ;  16     969   ends at once (BC 1)
        ld      hl,#BUF             ;  10     979
        ld      bc,#5               ;  10     989
        cpi                         ;  16    1005
        ld      hl,#8$              ;  10    1015
        jp      (hl)                ;   4    1019
8$:     ld      ix,#9$              ;  14    1033
        jp      (ix)                ;   8    1041
9$:     ld      b,#1                ;   7    1048
10$:    djnz    10$                 ;   8    1056   not taken
        ld      a,#0x10             ;   7    1063
        daa                         ;   4    1067
        call    s_ret2              ;  27    1094   CALL nn (17), s_ret2: RET (10)
        ld      e,#0                ;   7    1101
        ld      e,#0                ;   7    1108
        ld      e,#0                ;   7    1115
        ret                         ;  10    1125

s_ret:	ret	nz                      ; (counted with its call)
	ret	z
s_ret2:	ret

; ---- 2. a delay loop calibrated in T-states ---------------------------------------
;
; Channel 1 interrupts every 16 x 50 = 800 T-states, counted from the end of the OUT that
; writes its time constant. From there the loop takes
;     LD C,#4                         7
;     4 x (LD B,#145                  7
;          144 x DJNZ taken (13)      1872
;          DJNZ not taken             8
;          DEC C                      4
;          JR NZ                      12 taken, 7 the last time)
;                                     = 7 + 4 x 1903 - 5 = 7614
;     DI                              4  = 7618
; and each interrupt adds its service routine, isr1 below, 11 + 13 + 4 + 13 + 10 + 4 +
; 14 = 69, plus the acknowledge and call (none here; 19 in IM 2 on the part): with 10
; interrupts 7618 + 690 = 8308 to 7618 + 880 = 8498. Interrupts fall at 800, 1600, ...,
; 8000, the eleventh at 8800, after the loop: 10. Channel 1 counting instructions
; instead (the instruction clock) would see 600-odd instructions and take none.

isr1:	push	af                      ; 11
	ld	a,(CNT1)                ; 13
	inc	a                       ; 4
	ld	(CNT1),a                ; 13
	pop	af                      ; 10
	ei                              ; 4
	reti                            ; 14

t_delay:
	ld	(part),a
	di
	xor	a
	ld	(CNT1),a
	ld	hl,#isr1
	ld	(IM2TAB+0x12),hl
	ld	hl,#isr2
	ld	(IM2TAB+0x14),hl
	ld	a,#>IM2TAB
	ld	i,a
	im	2
	ld	a,#0x10                 ; the vectors' base
	out	(CTC0),a
	ei
	ld	a,#0x87                 ; channel 1: interrupt, timer, prescaler 16, constant follows, reset
	out	(CTC1),a
	ld	a,#50
	out	(CTC1),a                ; counts from the end of this instruction
	ld	c,#4
1$:	ld	b,#145
2$:	djnz	2$
	dec	c
	jr	nz,1$
	di
	ld	a,#0x03                 ; channel 1 stopped
	out	(CTC1),a
	ld	a,(CNT1)
	cp	#10
	jp	nz,fail_a
	ld	de,#s_delay
	jp	ok

; ---- 3. a JR loop counted in time -------------------------------------------------
;
; Channel 2 interrupts once 256 x 100 = 25600 T-states after the end of the OUT that
; writes its time constant, where the loop starts; isr2 sets FLAG. A pass is
;     INC DE 6, LD A,(FLAG) 13, OR A 4, JR Z taken 12      = 35
; Pass k (from 0) starts at 35k: pass 731 at 25585, its LD at 25591, its OR at 25604,
; the first instruction boundary at or past 25600, where the interrupt is taken. Its LD
; read FLAG before the interrupt set it, so it loops once more: 732 + 1 = 733 passes,
; DE = 733 (0x02DD). A JR taken at 7 T-states, the not-taken time, would make a pass 30
; and DE 854.

isr2:	push	af
	ld	a,#1
	ld	(FLAG),a
	ld	a,#0x03                 ; channel 2 stopped
	out	(CTC2),a
	pop	af
	ei
	reti

t_spin:
	ld	(part),a
	di
	xor	a
	ld	(FLAG),a
	ld	de,#0
	ei
	ld	a,#0xA7                 ; channel 2: interrupt, timer, prescaler 256, constant follows, reset
	out	(CTC2),a
	ld	a,#100
	out	(CTC2),a                ; counts from the end of this instruction
1$:	inc	de
	ld	a,(FLAG)
	or	a
	jr	z,1$
	di
	ld	a,d
	cp	#0x02
	jp	nz,fail_a
	ld	a,e
	cp	#0xDD
	jp	nz,fail_a
	ld	de,#s_spin
	jp	ok

; ---- console ----------------------------------------------------------------------

puts:	ld	a,(de)
	or	a
	ret	z
	out	(UART),a
	inc	de
	jr	puts
puthex:	push	af
	rrca
	rrca
	rrca
	rrca
	call	1$
	pop	af
1$:	and	#0x0F
	add	a,#0x30
	cp	#0x3A
	jr	c,2$
	add	a,#7
2$:	out	(UART),a
	ret

ok:	call	puts
	ld	de,#s_ok
	jp	puts

; Print "FAIL t=<part> a=<A>" and end the run with the part's number.
fail_a:	push	af
	ld	de,#s_fail
	call	puts
	ld	a,(part)
	call	puthex
	ld	de,#s_a
	call	puts
	pop	af
	call	puthex
	ld	a,#10
	out	(UART),a
	ld	a,(part)
	out	(TEST+1),a
	halt

part:	.db	0
s_hello: .asciz	"Z80 cycle self-test\r\n"
s_seq:	.asciz	"timed sequence"
s_delay: .asciz	"calibrated delay"
s_spin:	.asciz	"JR loop in time"
s_ok:	.asciz	": ok\r\n"
s_pass:	.asciz	"PASS\r\n"
s_fail:	.asciz	"FAIL t="
s_a:	.asciz	" a="
