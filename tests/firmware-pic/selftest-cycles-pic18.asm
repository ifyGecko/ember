; selftest-cycles-pic18.asm - PIC18's instruction timing, measured with the board's own
; timer, for pic-ref -o model=pic18. Run with -o clock=cycle: the hart counts instruction
; cycles and the timer counts those cycles.
;
;  1. A fixed sequence - skips that skip and do not, one over a two-word instruction,
;     branches taken and not, BRA, GOTO, CALL, RCALL and RETURN, MOVFF, LFSR, MULLW, a
;     table read, a computed goto through PCL - timed by the timer: the store of LOAD's low
;     byte starts a period of 0x10000 cycles at the end of that store, and the load of
;     COUNT's low byte reads it at the end of that load, so it reads 0x100 - E, E the
;     cycles of the instructions after the store up to and including the load. Each line's
;     cycles are the instruction set table's, written beside it, and E is their sum.
;  2. A counting loop of 4 cycles a pass (INCF, BTFSS not skipping, BRA) that ends once the
;     timer's interrupt, one-shot after LOOP_N cycles, sets a flag (worked out at t_loop).
;
; Reports through the UART and the test finisher (a failing part's number is the exit code).
        radix   dec
        errorlevel -302, -1302

A       equ     0                   ; the access bank

PCLATU  equ     0xFFB
PCLATH  equ     0xFFA
PCL     equ     0xFF9
TBLPTRU equ     0xFF8
TBLPTRH equ     0xFF7
TBLPTRL equ     0xFF6
INTCON  equ     0xFF2
STATUS  equ     0xFD8
Z       equ     2
GIE     equ     7
PEIE    equ     6

; pic-ref devices
UTHR    equ     0xF60
ULSR    equ     0xF65
TFIN    equ     0xF68
TCODE   equ     0xF69
TCTRL   equ     0xF70               ; +0 CTRL (EN 1, IE 4), +4 STATUS, +8 LOAD, +12 COUNT
TSTAT   equ     0xF74
TLOAD   equ     0xF78
TCOUNT  equ     0xF7C

; access RAM
V1      equ     0x00
V2      equ     0x01
V3      equ     0x02
V4      equ     0x03
V5      equ     0x04
RESULT  equ     0x05
FLAG    equ     0x06
X       equ     0x07
T1      equ     0x08
T2      equ     0x09

SEQ_E   equ     38
LOOP_N  equ     401
LOOP_X  equ     101

        org     0
        goto    start
        org     0x08
isr:    movlw   1
        movwf   FLAG,A
        movwf   TSTAT,A             ; clear the timer's flag
        retfie  0

start:  clrf    INTCON,A
        movlw   'C'
        rcall   putc
        movlw   ' '
        rcall   putc
        rcall   seq
        movf    RESULT,w,A
        rcall   puthex
        movf    RESULT,w,A
        xorlw   (0x100 - SEQ_E) & 0xFF
        movlw   1
        bnz     fail
        rcall   t_loop
        movf    RESULT,w,A
        rcall   puthex
        movf    RESULT,w,A
        xorlw   LOOP_X
        movlw   2
        bnz     fail
        movlw   'P'
        rcall   putc
        movlw   'A'
        rcall   putc
        movlw   'S'
        rcall   putc
        movlw   'S'
        rcall   putc
        movlw   '\n'
        rcall   putc
        movlw   0x55
        movwf   TFIN,A
done:   bra     done

fail:   movwf   T1,A
        movlw   'F'
        rcall   putc
        movlw   '\n'
        rcall   putc
        movf    T1,w,A
        movwf   TCODE,A
fhang:  bra     fhang

; ---- reporting ----
putc:   btfss   ULSR,5,A
        bra     putc
        movwf   UTHR,A
        return  0
puthex: movwf   T1,A
        swapf   T1,w,A
        rcall   nibble
        movf    T1,w,A
        rcall   nibble
        movlw   ' '
        bra     putc
nibble: andlw   0x0F
        addlw   0xF6
        btfsc   STATUS,0,A
        addlw   7
        addlw   0x3A
        bra     putc

sub:    return  0

; ---- 1. a fixed sequence -----------------------------------------------------------

seq:    clrf    TCTRL,A
        clrf    TLOAD+3,A           ; LOAD = 0x10000: bytes 3, 2, 1 first
        clrf    TLOAD+2,A
        movlw   1
        movwf   TLOAD+1,A
        movwf   TCTRL,A             ; CTRL = EN
        movwf   V5,A
        movlw   2
        movwf   V2,A
        clrf    V1,A
        movlw   upper cg
        movwf   PCLATU,A
        movlw   high cg
        movwf   PCLATH,A
        clrf    TBLPTRU,A
        clrf    TBLPTRH,A
        clrf    TBLPTRL,A
        clrf    TLOAD,A             ; start: the period begins at its end
        nop                         ; 1
        movlw   5                   ; 1
        addwf   V1,f,A              ; 1   Z clear
        decfsz  V2,f,A              ; 1   2 -> 1
        decfsz  V2,f,A              ; 2   1 -> 0: skips a one-word instruction
        nop
        decfsz  V5,f,A              ; 3   1 -> 0: skips a two-word one (its second word
        movff   V1,V4               ;     runs as a NOP: 2 + 1)
        movff   V1,V4               ; 2   (11)
        bz      b1                  ; 1   not taken
        bnz     b1                  ; 2   taken
        nop
b1:     bra     b2                  ; 2
b2:     goto    g1                  ; 2
g1:     call    sub,0               ; 2 + RETURN 2
        rcall   sub                 ; 2 + RETURN 2   (26)
        lfsr    0,0x080             ; 2
        movlw   3                   ; 1
        mullw   7                   ; 1
        tblrd*+                     ; 2
        movlw   low cg              ; 1
        movwf   PCL,A               ; 2   a computed goto
        nop
cg:     setf    V3,A                ; 1
        btg     V3,0,A              ; 1
        movf    TCOUNT,w,A          ; 1   (38)
        movwf   RESULT,A
        clrf    TCTRL,A
        return  0

; ---- 2. a counting loop ------------------------------------------------------------
;
; The timer one-shot after N = 401 cycles with its interrupt, from the end of the store
; that sets EN and IE. A pass is INCF 1, BTFSS 1 (not skipping), BRA 2, so pass k's
; instructions end at 4(k-1) + 1, + 2 and 4k. The interrupt is taken at the first of those
; at or past N (taking it costs no cycles here): 401 = 4 * 100 + 1, after the INCF of pass
; 101, whose BTFSS then reads the flag set and the loop ends with X = 101 (taken one
; boundary later: 102).

t_loop: clrf    TCTRL,A
        clrf    FLAG,A
        clrf    X,A
        clrf    TLOAD+3,A
        clrf    TLOAD+2,A
        movlw   high LOOP_N
        movwf   TLOAD+1,A
        movlw   low LOOP_N
        movwf   TLOAD,A
        bsf     INTCON,PEIE,A
        bsf     INTCON,GIE,A
        movlw   5                   ; EN | IE, one-shot
        movwf   TCTRL,A             ; the period begins at its end
lp:     incf    X,f,A
        btfss   FLAG,0,A
        bra     lp
        bcf     INTCON,GIE,A
        clrf    TCTRL,A
        movf    X,w,A
        movwf   RESULT,A
        return  0

        end
