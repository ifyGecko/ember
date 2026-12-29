# fuzztarget.s - The fuzz target with planted bugs (tests/fuzz/fuzztarget.h, which the C
# targets are built from) for spu-ref: fuzz_iteration takes what the inbound mailbox gives,
# a byte a word, into a buffer and parses it, forever. An SPU has no address that faults: its
# bugs end in a halt instruction, as the bounds check or the assertion of a program does (the
# trap class: --fuzz-crash-exc trap).
#   "FUZ!"        a halt (crash)
#   "FUZ?"        fuzz_panic(), a loop that a crash pc names
#   "L..."        a loop that never ends (timeout)
#   "Mxxx" and 0x6A3C91E5, little-endian: a halt of its own, on the comparison itself
#   "U..."        a branch on a byte nothing has written (--fuzz-uninit)
        .equ    BUF_SIZE, 256
        .equ    UNWRITTEN, 0x20000
        .equ    IN, 29                  # the inbound mailbox

        .org    0x80
        .entry  _start
        .func   _start
        ila     $4, .Lready
        brsl    $lr, puts
.L1:    brsl    $lr, fuzz_iteration
        br      .L1
        .endfunc

        .func   puts
.L2:    lqd     $5, 0($4)
        rotqby  $5, $5, $4
        rotmi   $5, $5, -24
        biz     $5, $lr
        wrch    28, $5
        ai      $4, $4, 1
        br      .L2
        .endfunc

# One iteration: everything the mailbox gives is one input.
        .func   fuzz_iteration
        ori     $80, $lr, 0
        ila     $10, g_buf
        il      $4, 0                   # the length
.L3:    rchcnt  $5, IN
        brz     $5, .L4
        ceqi    $5, $4, BUF_SIZE
        brnz    $5, .L4
        rdch    $5, IN
        lqx     $6, $10, $4             # a byte into the buffer
        cbx     $7, $10, $4
        shufb   $6, $5, $6, $7
        stqx    $6, $10, $4
        ai      $4, $4, 1
        br      .L3
.L4:    ori     $3, $10, 0
        brsl    $lr, parse
        stqr    $3, g_sink
        bi      $80
        .endfunc

# $3 the buffer, $4 the length; a checksum in $3.
        .func   parse
        ori     $79, $lr, 0
        il      $5, 0                   # sum = sum * 31 + byte
        il      $6, 0
.L5:    clgt    $7, $4, $6
        brz     $7, .L6
        a       $8, $3, $6
        lqd     $9, 0($8)
        rotqby  $9, $9, $8
        rotmi   $9, $9, -24
        shli    $7, $5, 5
        sf      $5, $5, $7
        a       $5, $5, $9
        ai      $6, $6, 1
        br      .L5
.L6:    lqd     $11, 0($3)              # the first bytes
        rotmi   $12, $11, -24           # p[0]
        clgti   $7, $4, 3
        brz     $7, .L8
        ceqi    $7, $12, 'F'
        brz     $7, .L8
        rotqbyi $13, $11, 1
        rotmi   $13, $13, -24
        ceqi    $7, $13, 'U'
        brz     $7, .L8
        rotqbyi $13, $11, 2
        rotmi   $13, $13, -24
        ceqi    $7, $13, 'Z'
        brz     $7, .L8
        andi    $13, $11, 0xFF          # p[3]
        heqi    $13, '!'                # planted bug: a halt
        ceqi    $7, $13, '?'
        brz     $7, .L8
        brsl    $lr, fuzz_panic         # planted bug: assertion
.L8:    clgti   $7, $4, 0
        brz     $7, .L14
        ceqi    $7, $12, 'L'
        brz     $7, .L10
.L9:    lqr     $7, g_sink                # planted bug: an endless loop
        ai      $7, $7, 1
        stqr    $7, g_sink
        br      .L9
.L10:   clgti   $7, $4, 1
        brz     $7, .L11
        ceqi    $7, $12, 'o'
        brz     $7, .L11
        rotqbyi $13, $11, 1
        rotmi   $13, $13, -24
        ceqi    $7, $13, 'k'
        brz     $7, .L11
        ila     $7, 0x5A5A
        xor     $5, $5, $7
.L11:   clgti   $7, $4, 7
        brz     $7, .L12
        ceqi    $7, $12, 'M'
        brz     $7, .L12
        lqr     $7, .Lswap              # planted bug: a 32-bit value, little-endian at 4
        shufb   $13, $11, $11, $7
        ori     $3, $13, 0
        ori     $81, $5, 0
        brsl    $lr, magic
        ori     $5, $81, 0
.L12:   ceqi    $7, $12, 'U'
        brz     $7, .L14
        ila     $7, UNWRITTEN           # planted bug: a branch on a byte nothing wrote
        lqd     $7, 0($7)
        rotmi   $7, $7, -24
        brz     $7, .L13
        xori    $5, $5, 0x11
        br      .L14
.L13:   xori    $5, $5, 0x22
.L14:   ori     $3, $5, 0
        bi      $79
        .endfunc

# The magic value's bug is a crash of its own, at another pc.
        .func   magic
        ilhu    $7, 0x6A3C
        iohl    $7, 0x91E5
        ori     $8, $3, 0
        heq     $8, $7
        bi      $lr
        .endfunc

# The firmware's fatal-error routine: a fuzz harness treats reaching it as a crash.
        .func   fuzz_panic
        lqr     $7, g_sink
        ai      $7, $7, 1
        stqr    $7, g_sink
        br      fuzz_panic
        .endfunc

# Nothing comes here: an SPU has no handler for what stops it. The site lists name it.
        .func   trap_handler
        br      fuzz_panic
        .endfunc

.Lready: .asciz "fuzztarget: ready\n"
        .align  16
.Lswap: .byte   7, 6, 5, 4, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80, 0x80
g_sink: .word   0, 0, 0, 0
g_buf:  .space  BUF_SIZE
        .word   0, 0, 0, 0
