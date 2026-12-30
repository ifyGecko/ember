; callstest.s - A guest whose RSTs an instrument answers (sdasz80; z80-test -o calls=1,
; tests/boards/calls8.h, uam/calls.h). On the instruction clock, a cycle clock or bus-timed.
;
; 256 rounds: a sum the handler keeps, compared with the guest's own; every 8th round RST 30h,
; which nobody answers, so that the guest's vector complements A; every 16th an interrupt asked
; for, waited for awake or in HALT, whose handler lowers the line through a call. An answered
; RST goes on behind it with nothing pushed: the vectors 08h to 28h are never reached.
; Prints "calls: PASS" through calls, and ends with status 0; else "calls: FAIL", status 1.

TEST    = 0xF0
IRQS    = 0x9000
TRAPS   = 0x9001
BAD     = 0x9002
SPAT    = 0x9004        ; SP before a call

	.area	_HEADER (ABS)
	.org	0
	jp	start
	.org	0x08
	jp	wrong
	.org	0x10
	jp	wrong
	.org	0x18
	jp	wrong
	.org	0x20
	jp	wrong
	.org	0x28
	jp	wrong
	.org	0x30
	jp	nobody
	.org	0x38
	push	af
	push	hl
	ld	hl,#IRQS
	inc	(hl)
	.db	0xDD            ; a prefix that does nothing to it
	rst	0x28
	pop	hl
	pop	af
	ei
	reti

nobody:	push	hl
	ld	hl,#TRAPS
	inc	(hl)
	pop	hl
	cpl
	ret

wrong:	ld	a,#1
	out	(TEST+1),a
	halt

	.org	0x100
start:	ld	sp,#0xA000
	im	1
	xor	a
	ld	(IRQS),a
	ld	(TRAPS),a
	ld	(BAD),a
	ld	b,a             ; the round
	ld	e,a             ; the guest's sum
	ei
	jp	work

	.org	0x200
work:
loop:	ld	a,b
	rrca
	xor	#0x5A
	ld	c,a             ; the argument
	ld	a,e             ; E = 5 E + C
	add	a,a
	add	a,a
	add	a,e
	add	a,c
	ld	e,a
	ld	(SPAT),sp
	ld	a,c
	rst	0x10
	cp	e
	call	nz,isbad
	ld	hl,#0
	add	hl,sp
	ld	a,(SPAT)
	cp	l
	call	nz,isbad
	ld	a,b
	and	#7
	jr	nz,no30
	ld	a,c
	rst	0x30
	cpl
	cp	c
	call	nz,isbad
no30:	ld	a,b
	and	#15
	jr	nz,next
	ld	hl,#IRQS
	ld	d,(hl)
	ld	a,b
	rst	0x20
	bit	4,b
	jr	z,awake
asleep:	di
	ld	a,(hl)
	cp	d
	jr	nz,woken
	ei
	halt
	jr	asleep
woken:	ei
	jr	next
awake:	ld	a,(hl)
	cp	d
	jr	z,awake
next:	inc	b
	jr	nz,loop

	ld	a,(TRAPS)
	cp	#32
	call	nz,isbad
	ld	a,(IRQS)
	cp	#16
	call	nz,isbad
	ld	hl,#s_pass
	ld	a,(BAD)
	or	a
	jr	z,1$
	ld	hl,#s_fail
1$:	ld	a,(hl)
	or	a
	jr	z,2$
	inc	hl
	ei
	rst	0x08            ; behind EI
	jr	1$
2$:	ld	a,(BAD)
	or	a
	jp	nz,wrong
	ld	a,#0x55
	out	(TEST),a
	halt

isbad:	push	hl
	ld	hl,#BAD
	ld	(hl),#1
	pop	hl
	ret

s_pass:	.ascii	"calls: PASS"
	.db	10,0
s_fail:	.ascii	"calls: FAIL"
	.db	10,0
