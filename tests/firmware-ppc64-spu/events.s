# events.s - The SPUs' part of joined.c's `interrupts`: do what the inbound mailbox says.
#   1 stop 0x123   2 a halt   3 an invalid instruction   4 an invalid channel
#   5 a word into the outbound interrupt mailbox   6 a get of a size that is none
        .org    0x80
        .entry  _start
        .func   _start
next:   rdch    $10, 29
        ceqi    $11, $10, 1
        brnz    $11, do1
        ceqi    $11, $10, 2
        brnz    $11, do2
        ceqi    $11, $10, 3
        brnz    $11, do3
        ceqi    $11, $10, 4
        brnz    $11, do4
        ceqi    $11, $10, 5
        brnz    $11, do5
        ila     $20, 0x40
        il      $23, 3
        il      $24, 7
        wrch    16, $20
        wrch    18, $20
        wrch    19, $23
        wrch    20, $24
        wrch    21, $20
        br      next
do1:    stop    0x123
        br      next
do2:    heq     $10, $10
        br      next
do3:    .word   0x00800000              # no instruction
        br      next
do4:    rdch    $12, 28
        br      next
do5:    ila     $12, 0x2BEEF
        wrch    30, $12
        br      next
        .endfunc
