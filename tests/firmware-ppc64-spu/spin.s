# spin.s - The SPUs' part of joined.c's `runcontrol`: count for ever at `count`; `other` is
# another entry, `step` a line of code to single-step, `patch` an instruction that the main
# processor changes.
        .org    0x80
        .entry  _start
        .func   _start
.L1:    lqr     $5, count
patch:  ai      $5, $5, 1
        stqr    $5, count
        br      .L1
        .endfunc
        .org    0xC0
        .func   other
        rdch    $6, 29
        wrch    28, $6
        stop    0x55
        .endfunc
        .org    0x100
        .func   step
        ai      $7, $7, 1
        ai      $7, $7, 2
        ai      $7, $7, 4
        br      .L2
        stop    0x3
.L2:    stqr    $7, count
        stop    0x56
        .endfunc
        .org    0x140
count:  .word   0, 0, 0, 0
