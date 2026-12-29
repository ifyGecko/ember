# bench.s - Three kernels for timing the SPU module (docs/jit-perf.md), each over 4 KiB of
# words, ROUNDS times: spuasm -D INT, SHUFFLE or FLOAT, -D ROUNDS=N. The console says what a
# kernel computed, which does not depend on how it ran.
#   INT      a hash: lqx, roti, a, mpyu, xor, shlhi
#   SHUFFLE  each quadword's bytes reversed, turned and merged, and a hash: lqx, shufb,
#            rotqbyi, selb, stqx, roti, xor
#   FLOAT    x = x a + a and the sum: lqx, fma, fa, stqx
        .entry  _start
        .func   _start
        ila     $5, data                # the data: words that are floats from 1 up
        lqr     $7, first
        lqr     $8, step
        il      $6, 4080
.L1:    stqx    $7, $5, $6
        a       $7, $7, $8
        ai      $6, $6, -16
        cgti    $10, $6, -1
        brnz    $10, .L1
        ila     $20, ROUNDS
        il      $30, 0
        lqr     $31, first
        lqr     $11, reverse
        lqr     $12, scale
        fsmbi   $13, 0x5555
.L2:    il      $6, 4080
        .ifdef  FLOAT
        il      $31, 0
        .endif
.L3:    lqx     $7, $5, $6
        .ifdef  INT
        roti    $31, $31, 5
        a       $31, $31, $7
        mpyu    $9, $31, $7
        xor     $31, $31, $9
        shlhi   $9, $31, 3
        a       $30, $30, $9
        .endif
        .ifdef  SHUFFLE
        shufb   $8, $7, $7, $11
        rotqbyi $8, $8, 3
        selb    $7, $7, $8, $13
        stqx    $7, $5, $6
        roti    $31, $31, 1
        xor     $31, $31, $7
        .endif
        .ifdef  FLOAT
        fma     $7, $7, $12, $12
        fa      $31, $31, $7
        stqx    $7, $5, $6
        .endif
        ai      $6, $6, -16
        cgti    $10, $6, -1
        brnz    $10, .L3
        ai      $20, $20, -1
        brnz    $20, .L2
        xor     $31, $31, $30

        il      $7, 32                  # $31, four words, in hexadecimal
.L4:    rotmi   $6, $31, -28
        cgti    $9, $6, 9
        andi    $9, $9, 'a' - '0' - 10
        a       $6, $6, $9
        ai      $6, $6, '0'
        wrch    28, $6
        shlqbii $31, $31, 4
        ai      $7, $7, -1
        brnz    $7, .L4
        il      $6, 10
        wrch    28, $6
        stop    0
        .endfunc
        .align  16
first:  .word   0x3F800000, 0x3F900000, 0x3FA00000, 0x3FB00000
step:   .word   0x00010203, 0x00020301, 0x00030102, 0x00010101
scale:  .word   0x3F000000, 0x3E800000, 0x3F400000, 0x3F200000
reverse: .word  0x0F0E0D0C, 0x0B0A0908, 0x07060504, 0x03020100
data:   .space  4096
        .word   0, 0, 0, 0
