# mfcsmp.s - SPUs of spu-mfc-test (tests/boards/spu_mfc_test.c, -o cpus=N --image spu=PATH),
# each with this program, that share main storage through their memory flow controllers. Each
# counts 300 times in one line there with getllar and putllc, taking the line again when it
# was lost, puts a block that shows it was here, and counts itself done in a second line. The
# first waits for that line to change by the reservation lost event alone, gets every block
# and prints the count, which no update may have missed, and whether the blocks are right.
        .equ    ROUNDS, 300
        .equ    COUNT, 0x8000           # main storage: the counter's line, the done line
        .equ    DONE, 0x8080
        .equ    BLOCKS, 0x10000         # a block of 0x1000 for each SPU
        .equ    EVENT_LR, 0x400

        .entry  _start
        .func   _start
        ori     $80, $3, 0              # this SPU's number
        ori     $81, $4, 0              # how many
        il      $82, ROUNDS
.L1:    ila     $22, COUNT
        brsl    $lr, add
        ai      $82, $82, -1
        brnz    $82, .L1

        # the block: its number plus 1 in every word
        lqr     $6, splat
        ai      $5, $80, 1
        shufb   $5, $5, $5, $6
        ila     $6, block
        il      $7, 256
.L2:    stqd    $5, 0($6)
        ai      $6, $6, 16
        ai      $7, $7, -1
        brnz    $7, .L2
        ila     $21, block
        shli    $22, $80, 12
        ila     $5, BLOCKS
        a       $22, $22, $5
        ila     $23, 0x1000
        il      $20, 0x20
        brsl    $lr, give
        brsl    $lr, all
        ila     $22, DONE
        brsl    $lr, add
        brz     $80, first
        stop    0

        # the first: wait until all are done
first:  il      $5, EVENT_LR
        wrch    1, $5
.L3:    ila     $22, DONE
        ila     $21, line
        il      $20, 0xD0
        brsl    $lr, give
        rdch    $5, 27
        lqr     $5, line
        ceq     $5, $5, $81
        brnz    $5, .L4
        rdch    $5, 0                   # waits for another SPU's putllc
        wrch    2, $5
        br      .L3

        # every block, from the last to the first
.L4:    il      $83, 0                  # what is wrong with them
        ori     $84, $81, 0
.L5:    ai      $85, $84, -1
        ila     $21, block
        shli    $22, $85, 12
        ila     $5, BLOCKS
        a       $22, $22, $5
        ila     $23, 0x1000
        il      $20, 0x40
        brsl    $lr, give
        brsl    $lr, all
        lqr     $6, splat
        shufb   $5, $84, $84, $6        # its number plus 1
        ila     $6, block
        il      $7, 256
.L6:    lqd     $8, 0($6)
        xor     $8, $8, $5
        or      $83, $83, $8
        ai      $6, $6, 16
        ai      $7, $7, -1
        brnz    $7, .L6
        ori     $84, $85, 0
        brnz    $84, .L5
        orx     $83, $83

        ila     $4, .Ltext
        brsl    $lr, puts
        ila     $22, COUNT
        ila     $21, line
        il      $20, 0xD0
        brsl    $lr, give
        rdch    $5, 27
        lqr     $4, line
        brsl    $lr, puthex
        ori     $4, $83, 0
        brsl    $lr, puthex
        il      $4, 10
        wrch    28, $4
        lqr     $5, line                # ROUNDS from each
        mpyi    $6, $81, ROUNDS
        ceq     $5, $5, $6
        brz     $5, .L7
        brnz    $83, .L7
        stop    0
.L7:    stop    1
        .endfunc

# One more in the first word of the line at $22, and no update lost.
        .func   add
        ori     $78, $lr, 0
        ori     $79, $22, 0
.L10:   ori     $22, $79, 0
        ila     $21, line
        il      $20, 0xD0
        brsl    $lr, give
        rdch    $5, 27
        lqr     $5, line
        ai      $5, $5, 1
        stqr    $5, line
        il      $20, 0xB4
        brsl    $lr, give
        rdch    $5, 27
        brnz    $5, .L10
        bi      $78
        .endfunc

# A command: $20 the opcode, $21 the local address, $22 the effective one, $23 the size; tag 0.
        .func   give
        wrch    16, $21
        wrch    18, $22
        wrch    19, $23
        wrch    21, $20
        bi      $lr
        .endfunc

        .func   all
        il      $75, 1
        wrch    22, $75
        il      $75, 2
        wrch    23, $75
        rdch    $75, 24
        bi      $lr
        .endfunc

        .func   puts
        lqd     $74, 0($4)
        rotqby  $74, $74, $4
        rotmi   $74, $74, -24
        biz     $74, $lr
        wrch    28, $74
        ai      $4, $4, 1
        br      puts
        .endfunc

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

.Ltext: .asciz  "spu mfcsmp: count and blocks "
        .align  16
splat:  .word   0x00010203, 0x00010203, 0x00010203, 0x00010203
        .align  128
line:   .space  128
block:  .space  0x1000
        .word   0, 0, 0, 0
