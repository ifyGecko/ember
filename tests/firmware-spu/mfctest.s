# mfctest.s - The commands of the memory flow controller as a program gives them, on
# spu-mfc-test (tests/boards/spu_mfc_test.c), whatever its delay: each kind of command, waits
# for tags, stalls and events on their channels. It prints nothing that depends on the time;
# tests/unit/test_spu_mfc.c has the edges. A check that differs (.check, spuasm.c) ends the
# run with stop 1, its number printed.
#
# $70 the next expected quadword, $72 the number of checks; $20 to $26 are `give`'s.
        .equ    MAIN, 0x10000           # main storage used
        .equ    PUT, 0x20
        .equ    PUTB, 0x21
        .equ    PUTL, 0x24
        .equ    GET, 0x40
        .equ    GETB, 0x41
        .equ    GETF, 0x42
        .equ    GETL, 0x44
        .equ    SDCRZ, 0x89
        .equ    SNDSIG, 0xA0
        .equ    PUTLLUC, 0xB0
        .equ    PUTLLC, 0xB4
        .equ    PUTQLLUC, 0xB8
        .equ    BARRIER, 0xC0
        .equ    GETLLAR, 0xD0
        .equ    EVENT_TG, 1
        .equ    EVENT_SN, 2
        .equ    EVENT_LR, 0x400

        .org    0x80
        .entry  _start
        .func   _start
        ila     $70, checks
        il      $72, 0
        il      $26, 0                  # MFC_EAH

        # 4 KiB of a pattern out and back; the sum of what came
        ila     $10, block
        lqr     $11, pattern
        lqr     $12, stride
        il      $13, 256
.L1:    stqd    $11, 0($10)
        a       $11, $11, $12
        ai      $10, $10, 16
        ai      $13, $13, -1
        brnz    $13, .L1
        ila     $21, block
        ila     $22, MAIN
        ila     $23, 0x1000
        il      $24, 1
        il      $20, PUT
        brsl    $lr, give
        ila     $21, copy
        il      $20, GETF               # behind the put: the same tag
        brsl    $lr, give
        brsl    $lr, all
        ila     $4, copy
        brsl    $lr, sum
        .check  0xF3FFBFFF, 0xEEEE4DBF, 0x06678793, 0xCCC5D5CB

        # above 4 GiB, 4 bytes and a doubleword; the high half does not persist
        lqr     $5, pattern
        stqr    $5, small
        il      $26, 1
        ila     $21, small + 4
        il      $22, 0x104
        il      $23, 4
        il      $24, 2
        il      $20, SNDSIG
        brsl    $lr, give
        il      $26, 1
        ila     $21, small + 8
        il      $22, 0x108
        il      $23, 8
        il      $20, PUTB
        brsl    $lr, give
        il      $26, 1
        ila     $21, copy
        il      $22, 0x100
        il      $23, 16
        il      $20, GETF
        brsl    $lr, give
        il      $26, 0
        ila     $21, copy + 16
        il      $20, GETF
        brsl    $lr, give
        brsl    $lr, all
        lqr     $3, copy
        .check  0, 0x11111111, 0x22222222, 0x33333333
        lqr     $3, copy + 16
        .check  0, 0, 0, 0

        # a list that stalls after its first element; the next one is changed meanwhile, and a
        # barrier of the queue behind it holds another tag's command
        il      $5, EVENT_SN
        wrch    1, $5
        ila     $21, gathered
        ila     $22, list
        il      $23, 24
        il      $24, 3
        il      $20, GETL
        brsl    $lr, give
        il      $20, BARRIER
        brsl    $lr, give
        ila     $21, copy
        ila     $22, MAIN + 0x20
        il      $23, 16
        il      $24, 4
        il      $20, GET
        brsl    $lr, give
        rdch    $3, 0                   # waits
        wrch    2, $3
        .check  EVENT_SN, 0, 0, 0
        rdch    $3, 25
        .check  8, 0, 0, 0
        il      $5, 0x18
        wrch    22, $5
        il      $5, 0
        wrch    23, $5
        rdch    $3, 24
        .check  0, 0, 0, 0
        lqr     $5, element
        stqr    $5, list + 16           # the third element: 16 bytes of the pattern's start
        il      $5, 3
        wrch    26, $5
        brsl    $lr, all
        lqr     $3, gathered
        .check  0x00000040, 0x11111151, 0x22222262, 0x33333373
        lqr     $3, gathered + 16
        .check  0x00000000, 0x00000000, 0x22222222, 0x33333333
        lqr     $3, gathered + 32
        .check  0x00000000, 0x11111111, 0x22222222, 0x33333333
        lqr     $3, copy
        .check  0x00000080, 0x11111191, 0x222222A2, 0x333333B3

        # tags: the event for any of them
        il      $5, -1
        wrch    2, $5
        il      $5, EVENT_TG
        wrch    1, $5
        ila     $21, scattered
        ila     $22, plist
        il      $23, 16
        il      $24, 31
        il      $20, PUTL
        brsl    $lr, give
        ilhu    $5, 0x8000
        wrch    22, $5
        il      $5, 1
        wrch    23, $5
        rdch    $3, 0
        wrch    2, $3
        .check  EVENT_TG, 0, 0, 0
        rdch    $3, 24
        .check  0x80000000, 0, 0, 0
        rdch    $3, 12
        .check  0x80000000, 0, 0, 0

        # the atomic commands: a line taken, added to, put, once; and put without asking
        il      $5, EVENT_LR
        wrch    1, $5
        ila     $21, line
        ila     $22, MAIN + 0x100
        il      $20, GETLLAR
        brsl    $lr, give
        rdch    $3, 27
        .check  4, 0, 0, 0
        lqr     $3, line
        .check  0x00000400, 0x11111511, 0x22222622, 0x33333733
        ai      $3, $3, 1
        stqr    $3, line
        il      $20, PUTLLC
        brsl    $lr, give
        rdch    $3, 27
        .check  0, 0, 0, 0
        il      $20, PUTLLC
        brsl    $lr, give
        rdch    $3, 27
        .check  1, 0, 0, 0
        ila     $22, MAIN + 0x180
        il      $20, PUTLLUC
        brsl    $lr, give
        rdch    $3, 27
        .check  2, 0, 0, 0
        ila     $22, MAIN + 0x200
        il      $24, 5
        il      $20, PUTQLLUC
        brsl    $lr, give
        rchcnt  $3, 0
        .check  0, 0, 0, 0

        # a line of zeros between the last two, and all of it read back
        ila     $22, MAIN + 0x181
        il      $23, 1
        il      $20, SDCRZ
        brsl    $lr, give
        ila     $21, copy
        ila     $22, MAIN + 0x100
        il      $23, 0x180
        il      $20, GETB
        brsl    $lr, give
        brsl    $lr, all
        lqr     $3, copy
        .check  0x00000401, 0x11111512, 0x22222623, 0x33333734
        lqr     $3, copy + 0x80
        .check  0, 0, 0, 0
        lqr     $3, copy + 0x100
        .check  0x00000401, 0x11111512, 0x22222623, 0x33333734

        # code: `overlay` is called, replaced by a get, and called again
        brsl    $lr, overlay
        .check  1, 1, 1, 1
        ila     $21, other
        ila     $22, MAIN + 0x4000
        il      $23, 16
        il      $24, 6
        il      $20, PUT
        brsl    $lr, give
        ila     $21, overlay
        il      $20, GETF
        brsl    $lr, give
        brsl    $lr, all
        sync
        brsl    $lr, overlay
        .check  2, 2, 2, 2

        il      $5, 0
        wrch    9, $5
        rchcnt  $3, 9
        .check  1, 0, 0, 0
        rchcnt  $3, 27
        .check  0, 0, 0, 0

        ila     $4, .Lok
        brsl    $lr, puts
        stop    0
        .endfunc

# A command: $20 the opcode, $21 the local address, $22 and $26 the effective one, $23 the
# size, $24 the tag.
        .func   give
        wrch    16, $21
        wrch    17, $26
        wrch    18, $22
        wrch    19, $23
        wrch    20, $24
        wrch    21, $20
        bi      $lr
        .endfunc

# Wait for every tag.
        .func   all
        il      $75, -1
        wrch    22, $75
        il      $75, 2
        wrch    23, $75
        rdch    $75, 24
        bi      $lr
        .endfunc

# $3 the sum of the 256 quadwords at $4, turned a bit at each.
        .func   sum
        il      $3, 0
        il      $75, 256
.L20:   lqd     $76, 0($4)
        roti    $3, $3, 1
        a       $3, $3, $76
        ai      $4, $4, 16
        ai      $75, $75, -1
        brnz    $75, .L20
        bi      $lr
        .endfunc

        .align  16
        .func   overlay
        il      $3, 1
        bi      $lr
        nop
        lnop
        .endfunc
        .align  16
other:  il      $3, 2
        bi      $lr
        nop
        lnop

        .func   check
        lqd     $71, 0($70)
        ai      $70, $70, 16
        ai      $72, $72, 1
        ceq     $73, $3, $71
        gb      $73, $73
        ceqi    $73, $73, 15
        binz    $73, $lr
        ila     $4, .Lfailed
        brsl    $lr, puts
        ori     $4, $72, 0
        brsl    $lr, puthex
        ori     $80, $3, 0
        il      $81, 4
.L30:   ori     $4, $80, 0
        brsl    $lr, puthex
        rotqbyi $80, $80, 4
        ai      $81, $81, -1
        brnz    $81, .L30
        il      $4, 10
        wrch    28, $4
        stop    1
        .endfunc

# The string at $4, to the console.
        .func   puts
        lqd     $74, 0($4)
        rotqby  $74, $74, $4
        rotmi   $74, $74, -24
        biz     $74, $lr
        wrch    28, $74
        ai      $4, $4, 1
        br      puts
        .endfunc

# $4's word 0, in hexadecimal and a blank.
        .func   puthex
        il      $75, 8
.L50:   rotmi   $76, $4, -28
        cgti    $77, $76, 9
        andi    $77, $77, 'a' - '0' - 10
        a       $76, $76, $77
        ai      $76, $76, '0'
        wrch    28, $76
        shli    $4, $4, 4
        ai      $75, $75, -1
        brnz    $75, .L50
        il      $76, ' '
        wrch    28, $76
        bi      $lr
        .endfunc

.Lok:   .asciz  "mfctest: ok\n"
.Lfailed: .asciz "mfctest: failed at check "

        .align  16
pattern: .word  0, 0x11111111, 0x22222222, 0x33333333
stride: .word   0x40, 0x40, 0x40, 0x40
        .align  16
list:   .word   16 + (1 << 31), MAIN + 0x10     # stalls
        .word   8, MAIN + 8
        .word   16, 0xFFFF0                     # replaced by `element`
        .word   0, 0
element: .word  16, MAIN, 0, 0
plist:  .word   16, MAIN + 0x5000, 4, MAIN + 0x5014
scattered: .word 1, 2, 3, 4, 5, 6, 7, 8
small:  .space  16
gathered: .space 48
        .align  128
line:   .space  128
copy:   .space  0x1000
block:  .space  0x1000
        .word   0, 0, 0, 0
