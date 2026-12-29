# job.s - The SPUs' part of joined.c's `jobs`: until a 0 comes, take a source and a target
# address from the inbound mailbox, get the 4 KiB block, change every word, put it, and say so
# with the target's address in the outbound mailbox. Then stop 0x10.
        .equ    PUT, 0x20
        .equ    GET, 0x40

        .org    0x80
        .entry  _start
        .func   _start
        ila     $40, 0x15A5
        il      $41, 1
        wrch    22, $41                 # tag group 0, all along
next:   rdch    $10, 29
        brz     $10, over
        rdch    $11, 29
        ila     $20, GET
        ori     $22, $10, 0
        brsl    $lr, move
        ila     $6, block
        il      $7, 256
.L1:    lqd     $8, 0($6)
        roti    $9, $8, 7
        a       $8, $8, $9
        xor     $8, $8, $40
        stqd    $8, 0($6)
        ai      $6, $6, 16
        ai      $7, $7, -1
        brnz    $7, .L1
        ila     $20, PUT
        ori     $22, $11, 0
        brsl    $lr, move
        wrch    28, $11
        br      next
over:   stop    0x10
        .endfunc

# The block from or to $22, whole when this returns.
        .func   move
        ila     $21, block
        ila     $23, 0x1000
        wrch    16, $21
        wrch    18, $22
        wrch    19, $23
        wrch    21, $20
        il      $24, 2
        wrch    23, $24
        rdch    $24, 24
        bi      $lr
        .endfunc

        .align  128
block:  .space  0x1000
