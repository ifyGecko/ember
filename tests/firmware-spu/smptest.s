# smptest.s - Four SPUs of spu-ref (boards/spu_ref.c, -o cpus=4 --image spu=PATH), each with
# this program in its own local store. A token goes round them, from each SPU's outbound
# interrupt mailbox to the next one's signal notification register 1, 1500 times. Each
# holder mixes into it its number and its decrementer's value, so that what the first prints
# at the end depends on how the SPUs were interleaved: a run split and restored must print the
# same. Between tokens each counts for a length of time of its own; the last round's token
# tells the others to stop.
        .equ    ROUNDS, 1500
        .entry  _start
        .func   _start
        ori     $80, $3, 0              # this SPU's number
        ori     $81, $4, 0              # how many
        il      $5, -1
        wrch    7, $5
        il      $82, ROUNDS
        il      $83, 1                  # the token, never 0
        brnz    $80, wait
send:   rdch    $5, 8
        mpyui   $6, $83, 31
        mpyh    $7, $83, $84
        a       $6, $6, $7
        xor     $83, $6, $5
        ori     $83, $83, 1
        a       $83, $83, $80
        a       $83, $83, $80
        wrch    30, $83
        ai      $82, $82, -1
        brnz    $82, work
        brnz    $80, over               # the first takes the last token back
        br      wait
work:   il      $5, 37
        mpy     $5, $5, $80
        ai      $5, $5, 3
.L1:    ai      $5, $5, -1
        ai      $85, $85, 1             # work done, in $85
        brnz    $5, .L1
wait:   rdch    $83, 3
        brnz    $82, send
        brnz    $80, over
        ila     $4, .Ltext
.L2:    lqd     $6, 0($4)
        rotqby  $6, $6, $4
        rotmi   $6, $6, -24
        brz     $6, .L3
        wrch    28, $6
        ai      $4, $4, 1
        br      .L2
.L3:    il      $7, 8
.L4:    rotmi   $6, $83, -28
        cgti    $5, $6, 9
        andi    $5, $5, 'a' - '0' - 10
        a       $6, $6, $5
        ai      $6, $6, '0'
        wrch    28, $6
        shli    $83, $83, 4
        ai      $7, $7, -1
        brnz    $7, .L4
        il      $6, 10
        wrch    28, $6
over:   stop    0
        .endfunc
.Ltext: .asciz  "spu smptest: token "
