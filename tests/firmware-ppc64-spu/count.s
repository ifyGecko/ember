# count.s - The SPUs' part of joined.c's `atomic`. The inbound mailbox gives the address of a
# line and a number of rounds. Each round adds one to the doubleword at the line's 0 and to
# the word at its 8 with getllar and putllc, both in one update, and then puts the round into
# the word at 64 + 4 n with an ordinary put: a store into a line that others may have
# reserved, and that an update which missed it would undo. What the word reads in the next
# update must be the last round put. The failed putllc are counted in the outbound mailbox.
# Then tokens: the words 1 to 100, each put into the word at 260 + 128 n once a get finds it
# 0 again. stop 0x30, or stop 0x31 where a put was undone.
        .equ    PUT, 0x20
        .equ    GET, 0x40
        .equ    PUTLLC, 0xB4
        .equ    GETLLAR, 0xD0

        .org    0x80
        .entry  _start
        .func   _start
        shli    $80, $3, 2
        ai      $80, $80, 64            # this SPU's word in the line
        rdch    $81, 29
        rdch    $82, 29
        il      $83, 0                  # the round
        il      $84, 0                  # failures
        lqr     $40, ones
        lqr     $41, high
        ila     $21, line
        il      $23, 4
        il      $5, 1
        wrch    22, $5
.L1:    ila     $20, GETLLAR
        wrch    16, $21
        wrch    18, $81
        wrch    21, $20
        rdch    $5, 27
        lqx     $6, $21, $80            # the word put last, to the preferred slot
        rotqby  $6, $6, $80
        ceq     $6, $6, $83
        brz     $6, .L9
        lqr     $6, line
        cg      $7, $6, $40             # $40: one in words 1 and 2
        shlqbyi $8, $7, 4               # the carry of word 1 to word 0
        and     $8, $8, $41
        a       $6, $6, $40
        a       $6, $6, $8
        stqr    $6, line
        ila     $20, PUTLLC
        wrch    16, $21
        wrch    18, $81
        wrch    21, $20
        rdch    $5, 27
        brz     $5, .L2
        ai      $84, $84, 1
        br      .L1
.L2:    ai      $83, $83, 1
        cwx     $7, $21, $80            # the round where the put takes it from
        lqx     $8, $21, $80
        shufb   $8, $83, $8, $7
        ila     $9, out
        andi    $10, $80, 15
        stqd    $8, 0($9)
        a       $9, $9, $10
        a       $10, $81, $80
        ila     $20, PUT
        wrch    16, $9
        wrch    18, $10
        wrch    19, $23
        wrch    21, $20
        il      $5, 2
        wrch    23, $5
        rdch    $5, 24
        cgt     $5, $82, $83
        brnz    $5, .L1
        wrch    28, $84

        shli    $85, $3, 7
        a       $10, $85, $81
        ai      $10, $10, 260
        ila     $9, out + 4
        il      $83, 1
.L3:    rotqbyi $8, $83, 12             # word 0 to word 1
        stqr    $8, out
        ila     $20, PUT
.L4:    wrch    16, $9
        wrch    18, $10
        wrch    19, $23
        wrch    21, $20
        il      $5, 2
        wrch    23, $5
        rdch    $5, 24
        ila     $20, GET
        lqr     $8, out                 # after the put, the token: once more
        rotqbyi $8, $8, 4
        brnz    $8, .L4
        ai      $83, $83, 1
        cgti    $5, $83, 100
        brz     $5, .L3
        stop    0x30
.L9:    stop    0x31
        .endfunc
        .align  128
line:   .space  128
out:    .space  16
ones:   .word   0, 1, 1, 0
high:   .word   -1, 0, 0, 0
