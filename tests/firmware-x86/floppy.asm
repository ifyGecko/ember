; floppy.asm - the boot sector of a floppy that is changed under it, for the x86_64-test board
; (tests/runner/floppy-run.py), started by biosrom.asm at 0000:7C00 with the drive at rest.
;
; It polls the drive's disk-change flag. When it goes up it recalibrates until a step clears it:
; '-' is printed if the first one does not (the drive is empty). Of the disk it then finds it
; reads sector 2, prints its first byte (the disk's letter), counts the first byte of sector 3
; up by one on the disk and prints that. The second count on one disk, '2', ends the run with
; status 0; a transfer that fails ends it with status 1. Output goes to the printer.

        bits    16
        org     0x7C00

FINISH  equ     0x700
BUF     equ     0x8000

start:  mov     dx, 0x3F7
.wait:  in      al, dx
        test    al, 0x80
        jz      .wait
        call    recal
        jz      .in
        mov     al, '-'
        call    print
.empty: call    recal
        jnz     .empty
.in:    mov     cx, 0x4602                      ; READ DATA, sector 2
        call    move
        mov     al, [BUF]
        call    print
        mov     cx, 0x4603
        call    move
        inc     byte [BUF]
        mov     cx, 0x4503                      ; WRITE DATA, sector 3
        call    move
        mov     byte [BUF], 0
        mov     cx, 0x4603                      ; what the disk has now
        call    move
        mov     al, [BUF]
        call    print
        cmp     al, '2'
        jne     start
        mov     al, 10
        call    print
        mov     eax, 0x5555
        jmp     end
bad:    mov     eax, 0x13333
end:    mov     dx, FINISH
        out     dx, eax
        hlt

recal:                                          ; RECALIBRATE drive 0; ZF: the flag is down
        mov     al, 0x07
        call    put
        xor     al, al
        call    put
        mov     al, 0x08
        call    put
        call    get
        call    get
        mov     dx, 0x3F7
        in      al, dx
        test    al, 0x80
        ret

move:                                           ; command ch on sector cl of track 0, and BUF
        mov     al, 0x06                        ; DMA channel 2: 512 bytes at 0000:8000
        out     0x0A, al
        out     0x0C, al
        mov     al, 0x46                        ; to memory
        cmp     ch, 0x45
        jne     .mode
        mov     al, 0x4A                        ; from memory
.mode:  out     0x0B, al
        xor     al, al
        out     0x04, al
        out     0x81, al
        mov     al, BUF >> 8
        out     0x04, al
        mov     al, 0xFF
        out     0x05, al
        mov     al, 0x01
        out     0x05, al
        mov     al, 0x02
        out     0x0A, al
        mov     al, ch
        call    put
        mov     bx, 3                           ; drive, cylinder and head 0
.zero:  xor     al, al
        call    put
        dec     bx
        jnz     .zero
        mov     al, cl
        call    put
        mov     al, 2
        call    put
        mov     al, cl
        call    put
        mov     al, 0x1B
        call    put
        mov     al, 0xFF
        call    put
        call    get                             ; ST0
        mov     ah, al
        mov     bx, 6
.rest:  call    get
        dec     bx
        jnz     .rest
        test    ah, 0xC0
        jnz     bad
        ret

put:                                            ; al -> FIFO when the controller asks for it
        push    ax
        mov     dx, 0x3F4
.w:     in      al, dx
        and     al, 0xC0
        cmp     al, 0x80
        jne     .w
        pop     ax
        inc     dx
        out     dx, al
        ret

get:                                            ; a result byte -> al
        mov     dx, 0x3F4
.w:     in      al, dx
        and     al, 0xC0
        cmp     al, 0xC0
        jne     .w
        inc     dx
        in      al, dx
        ret

print:                                          ; al, to the printer
        push    ax
        mov     dx, 0x378
        out     dx, al
        mov     dx, 0x37A
        mov     al, 0x0D                        ; strobe
        out     dx, al
        mov     al, 0x0C
        out     dx, al
        pop     ax
        ret

        times   510 - ($ - $$) db 0
        dw      0xAA55
