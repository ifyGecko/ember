# pingpong.s - The SPUs' part of joined.c's `mailbox`. The first inbound word is the address of
# the next SPU's signal notification register 2. Then for each inbound word v, until a 0:
#   out 3 v + this SPU's number, then v ^ -1 (which waits until the first is read), and v + 1
#   to the outbound interrupt mailbox; what signal 1 brings, once it came; v to the next
#   SPU by sndsig, and what the one before sent. stop 0x20 at the end.
        .equ    SNDSIG, 0xA0

        .org    0x80
        .entry  _start
        .func   _start
        ori     $80, $3, 0
        rdch    $81, 29
next:   rdch    $10, 29
        brz     $10, over
        mpyui   $11, $10, 3
        a       $11, $11, $80
        wrch    28, $11
        nor     $11, $10, $10
        wrch    28, $11
        ai      $11, $10, 1
        wrch    30, $11
        rdch    $12, 3
        wrch    28, $12
        ila     $5, word + 12           # a word's place in its quadword is its address's
        rotqbyi $6, $10, 4              # word 0 to word 3
        stqr    $6, word
        il      $7, 4
        ila     $8, SNDSIG
        wrch    16, $5
        wrch    18, $81
        wrch    19, $7
        wrch    21, $8
        rdch    $12, 4
        wrch    28, $12
        br      next
over:   stop    0x20
        .endfunc
        .align  16
word:   .space  16
