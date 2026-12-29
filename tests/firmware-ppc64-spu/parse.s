# parse.s - The SPUs' part of joined.c's `fuzzing`: for each address and length the inbound
# mailbox gives, get the 256 bytes there and parse them, with the planted bugs of
# tests/fuzz/fuzztarget.h: "FUZ!" a halt, "FUZ?" the answer 1, at which the main processor
# panics, "L..." a loop that never ends, "Mxxx" and 0x6A3C91E5, little-endian, a halt on the
# comparison. Otherwise the answer, in the outbound mailbox, is 0.
        .org    0x80
        .entry  _start
        .func   _start
        il      $5, 1
        wrch    22, $5
next:   rdch    $10, 29
        rdch    $4, 29
        ila     $21, buf
        il      $23, 256
        ila     $20, 0x40
        wrch    16, $21
        wrch    18, $10
        wrch    19, $23
        wrch    21, $20
        il      $5, 2
        wrch    23, $5
        rdch    $5, 24
        il      $30, 0                  # the answer
        brsl    $lr, parse
        wrch    28, $30
        br      next
        .endfunc

        .func   parse
        lqr     $11, buf
        rotmi   $12, $11, -24
        ceqi    $7, $12, 'L'
.L1:    brnz    $7, .L1                 # planted bug: no way out
        clgti   $7, $4, 3
        biz     $7, $lr
        ceqi    $7, $12, 'F'
        brz     $7, .L2
        ilhu    $13, 'F' << 8 | 'U'
        iohl    $13, 'Z' << 8 | '!'
        heq     $11, $13                # planted bug: a halt
        ai      $13, $13, '?' - '!'
        ceq     $7, $11, $13
        andi    $30, $7, 1              # planted bug: a panic
        bi      $lr
.L2:    ceqi    $7, $12, 'M'
        biz     $7, $lr
        clgti   $7, $4, 7
        biz     $7, $lr
        rotqbyi $13, $11, 4
        lqr     $14, swap
        shufb   $13, $13, $13, $14
        ilhu    $14, 0x6A3C
        iohl    $14, 0x91E5
        heq     $13, $14                # planted bug: a halt of its own
        bi      $lr
        .endfunc
        .align  16
swap:   .word   0x03020100, 0x03020100, 0x03020100, 0x03020100
        .align  128
buf:    .space  256
