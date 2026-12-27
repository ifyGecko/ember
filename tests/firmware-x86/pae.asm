; pae.asm - 32-bit protected mode with PAE paging and several address spaces, for harts whose
; caches are kept across a CR3 load (REDESIGN 18.2: a global page's entries stay when the
; PDPTE above it is the same under both roots).
;
; A flat image entered in real mode at physical 0. Three roots (PDPTs), each with four PDPTEs:
;
;   00000000  one page directory for all: the image, the tables and the frames, identity
;             (global 2 MiB pages), and at KERN four global 4 KiB pages
;   40000000  a directory of each root's own: at PRIV four data pages and two code pages, not
;             global
;   80000000  one directory for roots 0 and 1, another for root 2: at SHARED four data pages
;             and two code pages, global
;   C0000000  a directory of each root's own: one 2 MiB page
;
; (Two roots that map one global page to two frames are more than the architecture allows a
; guest without a flush between them; a kept hart answers as a flushed one there, since the
; PDPTE differs, and the test holds it to that.)
;
; Each of ROUNDS rounds loads a root (a sequence of the image's own; now and then the root
; loaded already), reads, writes and runs every page, then changes one thing as the
; architecture asks a guest to: a page of this root or of the shared directories and INVLPG; a
; page of another root, or the PDPTE of its shared part (its CR3 load comes before their
; use); a global page and CR4.PGE off and on; the code of a frame. Then every page is
; read, written and run again. Each access is held to the frame the image itself notes the page
; is mapped to, read through the identity map. The result goes to the test finisher at port
; 0x700: 0x5555, or (code << 16) | 0x3333 (1: a page read another frame, 2: a store
; went to another frame, 3: a code page ran another frame's code, 4: the 2 MiB page).

        bits    16
        org     0

ROUNDS  equ     300
TEST_PORT equ   0x700

PDPTS   equ     0x20000                 ; three, 0x20 bytes each
PD_ID   equ     0x21000
PT_KERN equ     0x22000
PD_PRIV equ     0x23000                 ; one a root
PT_PRIV equ     0x26000                 ; one a root
PD_SH   equ     0x29000                 ; two: of roots 0 and 1, and of root 2
PT_SH   equ     0x2B000                 ; two
PD_BIG  equ     0x2D000                 ; one a root

; the frame each page is mapped to: dwords, six a set (four data pages, two code pages)
AT_PRIV equ     0x30000                 ; [root][6]
AT_SH   equ     0x30080                 ; [set][6]
AT_KERN equ     0x300C0                 ; [4]
SHSET   equ     0x300E0                 ; [root]: which set its 80000000 maps now
SEED    equ     0x300F0                 ; (not in the image's page: a store there drops its code)
LEFT    equ     0x300F4                 ; rounds to go

DATA    equ     0x100000                ; 32 data frames
CODE    equ     0x140000                ; 8 code frames
BIG     equ     0x400000                ; three 2 MiB frames
STACK   equ     0x90000

KERN    equ     0x00400000
PRIV    equ     0x40000000
SHARED  equ     0x80000000
BIGVA   equ     0xC0000000

start:
        cli
        xor     ax, ax
        mov     ds, ax
        lgdt    [gdt_desc]
        mov     eax, cr0
        or      al, 1
        mov     cr0, eax
        jmp     dword 0x08:pm32

        align   8
gdt:    dq      0
        dq      0x00CF9A000000FFFF      ; 0x08 code
        dq      0x00CF92000000FFFF      ; 0x10 data
gdt_desc:
        dw      gdt_desc - gdt - 1
        dd      gdt

        bits    32
; the next number of the sequence in eax, bits 0..14
rnd:
        mov     eax, [SEED]
        imul    eax, eax, 1103515245
        add     eax, 12345
        mov     [SEED], eax
        shr     eax, 16
        and     eax, 0x7FFF
        ret

; a random frame for slot ecx (0..3 data, 4..5 code) in eax
frame:
        call    rnd
        cmp     ecx, 4
        jae     .code
        and     eax, 31
        shl     eax, 12
        add     eax, DATA
        ret
.code:  and     eax, 7
        shl     eax, 12
        add     eax, CODE
        ret

; map slot ecx of the table at edi, whose frames are noted at esi, to frame eax with the
; attributes in ebx. Code slots are the table's entries 4 and 5.
map:
        mov     [esi + ecx * 4], eax
        or      eax, ebx
        mov     [edi + ecx * 8], eax
        mov     dword [edi + ecx * 8 + 4], 0
        ret

pm32:
        mov     ax, 0x10
        mov     ds, ax
        mov     es, ax
        mov     ss, ax
        mov     esp, STACK
        cld

        mov     edi, PDPTS              ; tables and notes
        mov     ecx, (0x30100 - PDPTS) / 4
        xor     eax, eax
        rep     stosd
        mov     dword [SEED], 1
        mov     dword [LEFT], ROUNDS

        xor     ecx, ecx                ; data frame n: n + D0000000
.data:  mov     edi, ecx
        shl     edi, 12
        lea     eax, [ecx + 0xD0000000]
        mov     [edi + DATA], eax
        inc     ecx
        cmp     ecx, 32
        jb      .data
        xor     ecx, ecx                ; code frame n: mov eax, C0DE0000 + n; ret
.code:  mov     edi, ecx
        shl     edi, 12
        mov     byte [edi + CODE], 0xB8
        lea     eax, [ecx + 0xC0DE0000]
        mov     [edi + CODE + 1], eax
        mov     byte [edi + CODE + 5], 0xC3
        inc     ecx
        cmp     ecx, 8
        jb      .code
        mov     dword [BIG], 0xB1600000
        mov     dword [BIG + 0x200000], 0xB1600001
        mov     dword [BIG + 0x400000], 0xB1600002

        mov     dword [PD_ID], 0x183    ; P RW PS G
        mov     dword [PD_ID + (KERN >> 21) * 8], PT_KERN + 3
        mov     dword [PD_SH], PT_SH + 3
        mov     dword [PD_SH + 0x1000], PT_SH + 0x1000 + 3
        xor     ebp, ebp                ; the roots
.root:  mov     edx, ebp
        shl     edx, 12
        mov     edi, ebp
        shl     edi, 5
        mov     dword [edi + PDPTS], PD_ID + 1
        lea     eax, [edx + PD_PRIV + 1]
        mov     [edi + PDPTS + 8], eax
        lea     eax, [edx + PD_BIG + 1]
        mov     [edi + PDPTS + 24], eax
        lea     eax, [edx + PT_PRIV + 3]
        mov     [edx + PD_PRIV], eax
        mov     eax, ebp
        shl     eax, 21
        add     eax, BIG + 0x83
        mov     [edx + PD_BIG], eax
        mov     eax, ebp                ; the shared part: set 0, 0, 1
        shr     eax, 1
        call    shpath
        mov     eax, ebp                ; its own pages
        call    priv
        xor     ecx, ecx
.priv:  call    frame
        mov     ebx, 3
        call    map
        inc     ecx
        cmp     ecx, 6
        jb      .priv
        inc     ebp
        cmp     ebp, 3
        jb      .root
        xor     edx, edx                ; the two shared sets
.set:   call    shared
        xor     ecx, ecx
.sh:    call    frame
        mov     ebx, 0x103
        call    map
        inc     ecx
        cmp     ecx, 6
        jb      .sh
        inc     edx
        cmp     edx, 2
        jb      .set
        mov     edi, PT_KERN            ; the global pages of the first part
        mov     esi, AT_KERN
        xor     ecx, ecx
.kern:  call    frame
        mov     ebx, 0x103
        call    map
        inc     ecx
        cmp     ecx, 4
        jb      .kern

        mov     eax, 0xA0               ; CR4: PAE, PGE
        mov     cr4, eax
        mov     eax, PDPTS
        mov     cr3, eax
        mov     eax, cr0
        or      eax, 0x80010000         ; PG, WP
        mov     cr0, eax

round:                                  ; ebp: the root loaded
        call    rnd
        xor     edx, edx
        mov     ecx, 3
        div     ecx
        mov     ebp, edx
        call    load
        cmp     dword [LEFT], 60
        jne     .go
        nop                             ; fuzz iterations begin here (restore-repeat-x86-pae)
.go:    call    check
        call    rnd
        mov     ebx, eax
        shr     ebx, 4
        and     eax, 7
        call    [actions + eax * 4]
        call    check
        dec     dword [LEFT]
        jnz     round
        mov     eax, 0x5555
finish:
        mov     edx, TEST_PORT
        out     dx, eax
        cli
        hlt
        jmp     $ - 1

fail:                                   ; the code on the stack
        pop     eax
        pop     eax
        shl     eax, 16
        or      eax, 0x3333
        jmp     finish

load:                                   ; root ebp
        mov     eax, ebp
        shl     eax, 5
        add     eax, PDPTS
        mov     cr3, eax
        ret

priv:                                   ; edi, esi: the table and the notes of root eax
        mov     edi, eax
        shl     edi, 12
        add     edi, PT_PRIV
        lea     esi, [eax + eax * 2]
        lea     esi, [esi * 8 + AT_PRIV]
        ret

shared:                                 ; edi, esi: of shared set edx
        mov     edi, edx
        shl     edi, 12
        add     edi, PT_SH
        lea     esi, [edx + edx * 2]
        lea     esi, [esi * 8 + AT_SH]
        ret

shpath:                                 ; root ebp's 80000000 through set eax
        mov     [SHSET + ebp * 4], eax
        shl     eax, 12
        add     eax, PD_SH + 1
        mov     edx, ebp
        shl     edx, 5
        mov     [edx + PDPTS + 16], eax
        ret

slot:                                   ; ecx: a slot of ebx's number, below eax
        mov     ecx, eax
        mov     eax, ebx
        xor     edx, edx
        div     ecx
        mov     ecx, edx
        ret

        align   4
actions:
        dd      own, own, other, comm, comm, kernel, pge, path

own:                                    ; a page of this root, and INVLPG
        mov     eax, 6
        call    slot
        mov     eax, ebp
        call    priv
        call    frame
        mov     ebx, 3
        call    map
        shl     ecx, 12
        invlpg  [ecx + PRIV]
        ret

other:                                  ; a page of the next root, which a CR3 load brings in
        mov     eax, 6
        call    slot
        lea     eax, [ebp + 1]
        cmp     eax, 3
        jb      .r
        xor     eax, eax
.r:     call    priv
        call    frame
        mov     ebx, 3
        call    map
        ret

comm:                                   ; a global page of the shared set mapped now
        mov     eax, 6
        call    slot
        mov     edx, [SHSET + ebp * 4]
        call    shared
        call    frame
        mov     ebx, 0x103
        call    map
        shl     ecx, 12
        invlpg  [ecx + SHARED]
        ret

kernel:                                 ; a global page of the first part
        call    kmap
        shl     ecx, 12
        invlpg  [ecx + KERN]
        ret

pge:                                    ; the same, by CR4.PGE; and a code frame's code
        call    kmap
        mov     eax, 0x20
        mov     cr4, eax
        mov     eax, 0xA0
        mov     cr4, eax
        call    rnd
        mov     ecx, eax
        and     ecx, 7
        shl     ecx, 12
        shl     eax, 8
        xor     [ecx + CODE + 1], eax
        ret

kmap:
        mov     eax, 4
        call    slot
        mov     edi, PT_KERN
        mov     esi, AT_KERN
        call    frame
        mov     ebx, 0x103
        jmp     map

path:                                   ; the other shared set under the next root
        push    ebp
        inc     ebp
        cmp     ebp, 3
        jb      .r
        xor     ebp, ebp
.r:     mov     eax, [SHSET + ebp * 4]
        xor     eax, 1
        call    shpath
        pop     ebp
        ret

; every page: ebx its address, esi its note
check:
        mov     ebx, PRIV
        mov     eax, ebp
        call    priv
        call    six
        mov     ebx, SHARED
        mov     edx, [SHSET + ebp * 4]
        call    shared
        call    six
        mov     ebx, KERN
        mov     esi, AT_KERN
        call    four
        mov     eax, [BIGVA]
        sub     eax, 0xB1600000
        push    dword 4
        cmp     eax, ebp
        jne     failj
        pop     eax
        ret
six:
        call    four
        call    .run
.run:   mov     edi, [esi]
        call    ebx
        push    dword 3
        cmp     eax, [edi + 1]
        jne     failj
        pop     eax
        add     esi, 4
        add     ebx, 0x1000
        ret
four:
        mov     ecx, 4
.page:  mov     edi, [esi]
        mov     eax, [ebx]
        push    dword 1
        cmp     eax, [edi]
        jne     failj
        pop     eax
        mov     eax, [edi + 8]
        inc     dword [ebx + 8]
        inc     eax
        push    dword 2
        cmp     eax, [edi + 8]
        jne     failj
        pop     eax
        add     esi, 4
        add     ebx, 0x1000
        dec     ecx
        jnz     .page
        ret
failj:  push    eax                     ; (fail drops one)
        jmp     fail
