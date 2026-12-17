; selftest-cycles-14.asm - The 14-bit PIC's instruction timing, measured with the board's
; own timer, for pic-ref -o model=mid and -o model=enhanced (ENH, from meson.build: 1 on
; the enhanced core). Run with -o clock=cycle: the hart counts instruction cycles and the
; timer counts those cycles.
;
;  1. A fixed sequence - skips that skip and do not, GOTO, CALL and RETURN, RETLW, a
;     computed goto through PCL, and on the enhanced core BRA, BRW, CALLW, MOVIW and INDF
;     through an FSR into program memory - timed by the timer: the store of LOAD's low byte
;     starts a period of 0x10000 cycles at the end of that store, and the load of COUNT's
;     low byte reads it at the end of that load, so it reads 0x100 - E, E the cycles of the
;     instructions after the store up to and including the load. Each line's cycles are
;     the instruction set table's, written beside it, and E is their sum.
;  2. A counting loop of 4 cycles a pass (INCF, BTFSS not skipping, GOTO) that ends once the
;     timer's interrupt, one-shot after LOOP_N cycles, sets a flag (worked out at t_loop).
;
; Reports through the UART and the test finisher (a failing part's number is the exit code).
        radix   dec
        errorlevel -302, -1302

INDF0   equ     0x00
PCL     equ     0x02
STATUS  equ     0x03
FSR0    equ     0x04                ; enhanced: FSR0L, FSR0H, FSR1L, FSR1H at 0x04-0x07
FSR0H   equ     0x05
FSR1    equ     0x06
FSR1H   equ     0x07
PCLATH  equ     0x0A
INTCON  equ     0x0B
C       equ     0
Z       equ     2
RP0     equ     5
RP1     equ     6
GIE     equ     7
PEIE    equ     6

; pic-ref devices: the UART and finisher in bank 2, the timer in bank 3
UTHR    equ     0x10C
ULSR    equ     0x111
TFIN    equ     0x114
TCODE   equ     0x115
TCTRL   equ     0x18C               ; +0 CTRL (EN 1, IE 4), +4 STATUS, +8 LOAD, +12 COUNT
TSTAT   equ     0x190
TLOAD   equ     0x194
TCOUNT  equ     0x198

; common RAM (0x70-0x7F, every bank)
V1      equ     0x70
V2      equ     0x71
V3      equ     0x72
V4      equ     0x73
RESULT     equ     0x74
FLAG    equ     0x75
X       equ     0x76
T1      equ     0x77
T2      equ     0x78

        if ENH
SEQ_E   equ     27 + 18
        else
SEQ_E   equ     27
        endif
LOOP_N  equ     401
LOOP_X  equ     101

BANK0   macro
        if ENH
        movlb   0
        else
        bcf     STATUS,RP0
        bcf     STATUS,RP1
        endif
        endm
BANK2   macro
        if ENH
        movlb   2
        else
        bcf     STATUS,RP0
        bsf     STATUS,RP1
        endif
        endm
BANK3   macro
        if ENH
        movlb   3
        else
        bsf     STATUS,RP0
        bsf     STATUS,RP1
        endif
        endm

        org     0
        goto    start
        org     4
isr:    movlw   1                   ; the loop runs in bank 3
        movwf   FLAG
        movwf   TSTAT               ; clear the timer's flag
        retfie

start:  clrf    INTCON
        BANK0
        movlw   'C'
        call    putc
        movlw   ' '
        call    putc
        call    seq
        movf    RESULT,w
        call    puthex
        movf    RESULT,w
        xorlw   (0x100 - SEQ_E) & 0xFF
        movlw   1
        btfss   STATUS,Z
        goto    fail
        call    t_loop
        movf    RESULT,w
        call    puthex
        movf    RESULT,w
        xorlw   LOOP_X
        movlw   2
        btfss   STATUS,Z
        goto    fail
        movlw   'P'
        call    putc
        movlw   'A'
        call    putc
        movlw   'S'
        call    putc
        movlw   'S'
        call    putc
        movlw   '\n'
        call    putc
        BANK2
        movlw   0x55
        movwf   TFIN
done:   goto    done

fail:   movwf   T1
        movlw   'F'
        call    putc
        movlw   '\n'
        call    putc
        movf    T1,w
        BANK2
        movwf   TCODE
fhang:  goto    fhang

; ---- reporting ----
putc:   movwf   T2
        BANK2
pw:     btfss   ULSR,5
        goto    pw
        movf    T2,w
        movwf   UTHR
        BANK0
        return
puthex: movwf   T1
        swapf   T1,w
        call    nibble
        movf    T1,w
        call    nibble
        movlw   ' '
        goto    putc
nibble: andlw   0x0F
        addlw   0xF6
        btfsc   STATUS,C
        addlw   7
        addlw   0x3A
        goto    putc

sub:    return
tbl:    retlw   7

; ---- 1. a fixed sequence -----------------------------------------------------------

seq:    BANK3
        clrf    TCTRL
        clrf    TLOAD+3             ; LOAD = 0x10000: bytes 3, 2, 1 first
        clrf    TLOAD+2
        movlw   1
        movwf   TLOAD+1
        movwf   TCTRL               ; CTRL = EN
        movlw   2
        movwf   V2
        movlw   0xFF
        movwf   V3
        clrf    V1
        movlw   high cg1
        movwf   PCLATH
        if ENH
        movlw   0x80 | high sub     ; FSR0 = 0x8000 + sub: program memory
        movwf   FSR0H
        movlw   low sub
        movwf   FSR0
        movlw   0x20                ; FSR1 = 0x2000: the linear view
        movwf   FSR1H
        clrf    FSR1
        endif
        clrf    TLOAD               ; start: the period begins at its end
        nop                         ; 1
        movlw   5                   ; 1
        addwf   V1,f                ; 1
        decfsz  V2,f                ; 1   2 -> 1
        decfsz  V2,f                ; 2   1 -> 0: skips
        nop
        incfsz  V3,f                ; 2   0xFF -> 0: skips
        nop
        btfsc   V1,0                ; 1   V1 = 5
        btfss   V1,0                ; 2   skips
        nop
        goto    g1                  ; 2   (14)
g1:     call    sub                 ; 2 + RETURN 2
        call    tbl                 ; 2 + RETLW 2
        movlw   low cg1             ; 1
        movwf   PCL                 ; 2   a computed goto
        nop
cg1:    swapf   V1,w                ; 1
        clrf    V4                  ; 1   (26)
        if ENH
        bra     b1                  ; 2
b1:     movlw   0                   ; 1
        brw                         ; 2   W = 0: the next instruction
        movlw   low sub             ; 1
        callw                       ; 2 + RETURN 2
        lslf    V1,f                ; 1
        moviw   FSR0++              ; 2   program memory: one more
        moviw   0[FSR1]             ; 1
        addfsr  FSR1,1              ; 1
        movf    INDF0,w             ; 2   program memory (FSR0 = 0x8000 + sub + 1)
        movlb   3                   ; 1   (+18)
        endif
        movf    TCOUNT,w            ; 1   (27, enhanced 45)
        movwf   RESULT
        clrf    TCTRL
        clrf    PCLATH
        BANK0
        return

; ---- 2. a counting loop ------------------------------------------------------------
;
; The timer one-shot after N = 401 cycles with its interrupt, from the end of the store
; that sets EN and IE. A pass is INCF 1, BTFSS 1 (not skipping), GOTO 2, so pass k's
; instructions end at 4(k-1) + 1, + 2 and 4k. The interrupt is taken at the first of those
; at or past N (taking it costs no cycles here): 401 = 4 * 100 + 1, after the INCF of pass
; 101, whose BTFSS then reads the flag set and the loop ends with X = 101 (taken one
; boundary later: 102).

t_loop: BANK3
        clrf    TCTRL
        clrf    FLAG
        clrf    X
        clrf    TLOAD+3
        clrf    TLOAD+2
        movlw   high LOOP_N
        movwf   TLOAD+1
        movlw   low LOOP_N
        movwf   TLOAD
        bsf     INTCON,PEIE
        bsf     INTCON,GIE
        movlw   5                   ; EN | IE, one-shot
        movwf   TCTRL               ; the period begins at its end
lp:     incf    X,f
        btfss   FLAG,0
        goto    lp
        bcf     INTCON,GIE
        clrf    TCTRL
        movf    X,w
        movwf   RESULT
        BANK0
        return

        end
