# exits.s - One way each for an SPU to stop, for the exit statuses of spu-ref
# (boards/spu_ref.c): spuasm -D CODE, HALT, INVALID, CHANNEL or STOPD.
        .entry  _start
        .func   _start
        il      $5, 9
        .ifdef  CODE
        stop    CODE
        .endif
        .ifdef  HALT
        heqi    $5, 9
        .endif
        .ifdef  INVALID
        .word   0x00800000              # no instruction's opcode
        .endif
        .ifdef  CHANNEL
        wrch    21, $5                  # no memory flow controller
        .endif
        .ifdef  STOPD
        stopd   $5, $5, $5
        .endif
        stop    0
        .endfunc
