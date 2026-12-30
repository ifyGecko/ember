# maptest.s - Transfers through a map the program mends itself, on spu-mfc-test -o map=1
# (tests/boards/spu_mfc_test.c, iomap.c). 32 pages of effective addresses, above 4 GiB, lie
# scattered in main storage. The table never holds more than four of them: a miss stops the
# controller and interrupts, and the handler takes out the page that has been in longest, puts
# in the one that missed, for reading only until something writes there, and lets the refused
# command go on. The program under it moves blocks, lists and lines and never notices. A check
# that differs (.check, spuasm.c) ends the run with stop 1, its number printed.
#
# $70 the next expected quadword, $72 the number of checks; $20 to $26 are `give`'s; $100 to
# $121 are the handler's.
        .equ    VA, 0x10000             # the low half of the first page's address
        .equ    FRAMES, 0x20000         # where the pages lie
        .equ    PUT, 0x20
        .equ    PUTL, 0x24
        .equ    GET, 0x40
        .equ    GETF, 0x42
        .equ    GETL, 0x44
        .equ    GETLF, 0x46
        .equ    SDCRZ, 0x89
        .equ    PUTLLC, 0xB4
        .equ    PUTLLUC, 0xB0
        .equ    PUTQLLUC, 0xB8
        .equ    GETLLAR, 0xD0
        .equ    EVENT_S2, 0x100
        .equ    IOMAP, 0xE0000000       # the table's registers
        .equ    CH_ADDR, 64             # the keeper's channels
        .equ    CH_WORD, 65
        .equ    CH_ERROR, 66
        .equ    CH_MISS_LO, 67
        .equ    CH_MISS_HI, 68
        .equ    CH_MISS_CODE, 69
        .equ    CH_GO_ON, 70
        .equ    NO_TRANSLATION, 7

        .org    0                       # where an interrupt goes (ISA 12)
        br      miss

        .org    0x80
        .func   work
        ori     $80, $lr, 0
        # 4 KiB of a pattern across two pages, out and back; the sum of what came
        ila     $10, block
        lqr     $11, pattern
        lqr     $12, stride
        il      $13, 256
.L2:    stqd    $11, 0($10)
        a       $11, $11, $12
        ai      $10, $10, 16
        ai      $13, $13, -1
        brnz    $13, .L2
        ila     $21, block
        ila     $22, VA + 0x800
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

        # a list whose second element lies in two pages, out, and back in another order
        ila     $21, block
        ila     $22, list
        il      $23, 24
        il      $24, 2
        il      $20, PUTL
        brsl    $lr, give
        ila     $21, gathered
        ila     $22, back
        il      $20, GETLF
        brsl    $lr, give
        brsl    $lr, all
        lqr     $3, gathered
        .check  0x000000C0, 0x111111D1, 0x222222E2, 0x333333F3
        lqr     $3, gathered + 16
        .check  0x00000040, 0x11111151, 0x22222262, 0x33333373
        lqr     $3, gathered + 32
        .check  0x00000080, 0x11111191, 0x222222A2, 0x333333B3
        lqr     $3, gathered + 48
        .check  0, 0x11111111, 0x22222222, 0x33333333

        # a line in every page, many commands queued at once; and back
        il      $82, 0
.L3:    shli    $5, $82, 7
        ila     $21, block
        a       $21, $21, $5
        shli    $5, $82, 12
        ila     $22, VA + 0x480
        a       $22, $22, $5
        il      $23, 128
        andi    $24, $82, 7
        il      $20, PUT
        brsl    $lr, give
        ai      $82, $82, 1
        ceqi    $5, $82, 32
        brz     $5, .L3
        brsl    $lr, all
        il      $82, 31
.L4:    shli    $5, $82, 7
        ila     $21, copy
        a       $21, $21, $5
        shli    $5, $82, 12
        ila     $22, VA + 0x480
        a       $22, $22, $5
        il      $23, 128
        andi    $24, $82, 7
        il      $20, GET
        brsl    $lr, give
        ai      $82, $82, -1
        cgti    $5, $82, -1
        brnz    $5, .L4
        brsl    $lr, all
        ila     $4, copy
        brsl    $lr, sum
        .check  0xF3FFBFFF, 0xEEEE4DBF, 0x06678793, 0xCCC5D5CB

        # a line counted in twenty times, its page thrown out of the table between
        ila     $22, VA + 0x9000
        il      $23, 128
        il      $24, 3
        il      $20, SDCRZ
        brsl    $lr, give
        brsl    $lr, all
        il      $82, 20
.L5:    ila     $21, line
        ila     $22, VA + 0x9000
        il      $20, GETLLAR
        brsl    $lr, give
        rdch    $3, 27
        lqr     $5, line
        ai      $5, $5, 1
        stqr    $5, line
        il      $20, PUTLLC             # what its page is not writable for, at first
        brsl    $lr, give
        rdch    $5, 27
        brnz    $5, .L5
        ila     $21, copy               # four other pages
        ila     $22, VA + 0x10FF0
        shli    $5, $82, 12
        a       $22, $22, $5
        il      $23, 0x20
        il      $24, 4
        il      $20, GET
        brsl    $lr, give
        ila     $5, 0x2000
        sf      $22, $5, $22
        brsl    $lr, give
        brsl    $lr, all
        ai      $82, $82, -1
        brnz    $82, .L5
        ila     $21, line               # and to two more places
        ila     $22, VA + 0xB080
        il      $20, PUTLLUC
        brsl    $lr, give
        rdch    $3, 27
        .check  2, 0, 0, 0
        ila     $22, VA + 0xD100
        il      $24, 5
        il      $20, PUTQLLUC
        brsl    $lr, give
        ila     $21, copy
        ila     $22, VA + 0x9000
        il      $23, 16
        il      $20, GETF
        brsl    $lr, give
        ila     $21, copy + 16
        ila     $22, VA + 0xB080
        brsl    $lr, give
        ila     $21, copy + 32
        ila     $22, VA + 0xD100
        brsl    $lr, give
        brsl    $lr, all
        lqr     $3, copy
        .check  20, 20, 20, 20
        lqr     $3, copy + 16
        .check  20, 20, 20, 20
        lqr     $3, copy + 32
        .check  20, 20, 20, 20
        bi      $80
        .endfunc

        .entry  _start
        .func   _start
        ila     $70, checks
        il      $72, 0
        il      $26, 1                  # MFC_EAH
        il      $120, 0
        il      $121, 0
        il      $5, EVENT_S2
        wrch    1, $5
        ila     $6, .L1
        bie     $6
.L1:    brsl    $lr, work
        cgti    $3, $121, 60            # it missed often
        andi    $3, $3, 1
        fsmbi   $5, 0xF000
        and     $3, $3, $5
        .check  1, 0, 0, 0
        ila     $4, .Lok
        brsl    $lr, puts
        stop    0
        .endfunc

# The interrupt: a refused command. $120 the entry of `held` to replace, $121 the misses.
        .func   miss
        rdch    $100, 0
        wrch    2, $100
        rdch    $100, 4                 # the signal
        rdch    $101, CH_ERROR
        ceqi    $101, $101, NO_TRANSLATION
        brz     $101, .L12
        ai      $121, $121, 1
        rdch    $102, CH_MISS_HI
        rdch    $103, CH_MISS_LO
        rotmi   $103, $103, -12
        shli    $103, $103, 12          # the page
        rdch    $104, CH_MISS_CODE
        rotmi   $105, $104, -31         # 1 for a write
        shli    $105, $105, 1
        ori     $105, $105, 1           # what to put it in for
        ilhu    $106, IOMAP >> 16
        andi    $107, $104, 2           # there, but read only
        brnz    $107, .L11
        ila     $108, held              # the page that goes
        shli    $109, $120, 4
        lqx     $110, $108, $109
        stqx    $103, $108, $109
        ai      $120, $120, 1
        andi    $120, $120, 3
        wrch    CH_ADDR, $106
        wrch    CH_WORD, $102
        wrch    CH_WORD, $110
        wrch    CH_WORD, $102
        wrch    CH_WORD, $102
        il      $111, 0
        wrch    CH_WORD, $111
.L11:   rotmi   $112, $103, -12         # its frame: page number * 5 + 3, of 32
        mpyi    $112, $112, 5
        ai      $112, $112, 3
        andi    $112, $112, 31
        shli    $112, $112, 12
        ila     $113, FRAMES
        a       $112, $112, $113
        il      $111, 0
        wrch    CH_ADDR, $106
        wrch    CH_WORD, $102
        wrch    CH_WORD, $103
        wrch    CH_WORD, $111
        wrch    CH_WORD, $112
        wrch    CH_WORD, $105
        wrch    CH_GO_ON, $111
        irete
.L12:   ila     $4, .Lother             # an error of another kind
        brsl    $lr, puts
        stop    1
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

.Lok:   .asciz  "maptest: ok\n"
.Lfailed: .asciz "maptest: failed at check "
.Lother: .asciz "maptest: refused, and not for a miss\n"

        .align  16
pattern: .word  0, 0x11111111, 0x22222222, 0x33333333
stride: .word   0x40, 0x40, 0x40, 0x40
held:   .space  64
        .align  16
list:   .word   16, VA + 0x3FF0
        .word   32, VA + 0x5FF0
        .word   16, VA + 0x7010
        .word   0, 0
back:   .word   16, VA + 0x7010
        .word   32, VA + 0x5FF0
        .word   16, VA + 0x3FF0
        .word   0, 0
gathered: .space 64
        .align  128
line:   .space  128
copy:   .space  0x1000
block:  .space  0x1000
        .word   0, 0, 0, 0
