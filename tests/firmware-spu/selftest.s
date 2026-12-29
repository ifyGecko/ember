# selftest.s - Every instruction of the SPU's, its channels, events and interrupts, on spu-ref
# (boards/spu_ref.c); assembled by spuasm.c, which has the format.
#
# Each instruction's result in $3 is compared with the four words behind it (.check). They
# were computed by a model of their own, written from the ISA's formulas (Version 1.2) for
# these operands; the unit tests (tests/unit/test_spu*.c) have the edges. The first that
# differs ends the run with stop 1, its number printed; "selftest: ok" and stop 0 otherwise.
#
# Registers: $3 the result, $4 to $9 for a moment's use, $10 to $13 and $20 to $26 the
# operands (`operands` below), $70 the next expected quadword, $72 the number of checks,
# $90 to $93 the interrupt handler's.

        .equ    EVENT_S1, 0x200
        .equ    EVENT_TM, 0x20
        .equ    EVENT_ME, 0x40

        .org    0                       # where an interrupt goes (ISA 12)
        br      interrupt

        .org    0x80
        .entry  _start
        .func   _start
        ila     $70, checks
        il      $72, 0
        lqr     $10, operands
        lqr     $11, operands + 0x10
        lqr     $12, operands + 0x20
        lqr     $13, operands + 0x30
        lqr     $20, operands + 0x40
        lqr     $21, operands + 0x50
        lqr     $22, operands + 0x60
        lqr     $24, operands + 0x70
        lqr     $25, operands + 0x80
        lqr     $26, operands + 0x90

        # how the board starts a program (the ABI, 2.5.1): the stack in r1, r3 the SPU's number
        ori     $3, $3, 0
        .check  0, 0, 0, 0
        ori     $3, $4, 0
        .check  1, 0, 0, 0
        ori     $3, $sp, 0
        .check  0x3FFD0, 0x3FFD0, 0, 0
        lqd     $3, 0($sp)              # the back chain ends there
        .check  0, 0, 0, 0

        # constants (ISA 4)
        il      $3, -2
        .check  0xFFFFFFFE, 0xFFFFFFFE, 0xFFFFFFFE, 0xFFFFFFFE
        ilh     $3, 0x8001
        .check  0x80018001, 0x80018001, 0x80018001, 0x80018001
        ilhu    $3, 0x1234
        .check  0x12340000, 0x12340000, 0x12340000, 0x12340000
        ila     $3, 0x3FFFF
        .check  0x0003FFFF, 0x0003FFFF, 0x0003FFFF, 0x0003FFFF
        ilhu    $3, 0x1234
        iohl    $3, 0x5678
        .check  0x12345678, 0x12345678, 0x12345678, 0x12345678
        fsmbi   $3, 0x8F01
        .check  0xFF000000, 0xFFFFFFFF, 0x00000000, 0x000000FF

        # integer arithmetic (ISA 5)
        ah      $3, $10, $11
        .check  0x8001020A, 0xFFFF0000, 0x876302E1, 0x2468ACF0
        ahi     $3, $10, -3
        .check  0x7FFE0200, 0x7FFCFFFC, 0xFFFB0402, 0x12315675
        a       $3, $10, $11
        .check  0x8001020A, 0x00000000, 0x876402E1, 0x2468ACF0
        ai      $3, $10, -3
        .check  0x80010200, 0x7FFFFFFC, 0xFFFE0402, 0x12345675
        sfh     $3, $10, $11
        .check  0x7FFFFE04, 0x00010002, 0x8767FAD7, 0x00000000
        sfhi    $3, $10, 100
        .check  0x8063FE61, 0x80650065, 0x0066FC5F, 0xEE30A9EC
        sf      $3, $10, $11
        .check  0x7FFEFE04, 0x00000002, 0x8767FAD7, 0x00000000
        sfi     $3, $10, 100
        .check  0x7FFEFE61, 0x80000065, 0x0001FC5F, 0xEDCBA9EC
        ori     $3, $12, 0
        addx    $3, $10, $11
        .check  0x8001020B, 0x00000000, 0x876402E2, 0x2468ACF1
        cg      $3, $10, $11
        .check  0x00000000, 0x00000001, 0x00000001, 0x00000000
        ori     $3, $12, 0
        cgx     $3, $10, $11
        .check  0x00000000, 0x00000001, 0x00000001, 0x00000000
        ori     $3, $12, 0
        sfx     $3, $10, $11
        .check  0x7FFEFE04, 0x00000001, 0x8767FAD7, 0x00000000
        bg      $3, $10, $11
        .check  0x00000000, 0x00000001, 0x00000000, 0x00000001
        ori     $3, $12, 0
        bgx     $3, $10, $11
        .check  0x00000000, 0x00000001, 0x00000000, 0x00000001
        mpy     $3, $10, $11
        .check  0x00000E15, 0xFFFFFFFF, 0xFFFB6A4C, 0x1D34D840
        mpyu    $3, $10, $11
        .check  0x00000E15, 0x0000FFFF, 0x04006A4C, 0x1D34D840
        mpyi    $3, $10, -7
        .check  0xFFFFF1EB, 0x00000007, 0xFFFFE3DD, 0xFFFDA2B8
        mpyui   $3, $10, -7
        .check  0x0202F1EB, 0xFFF80007, 0x0404E3DD, 0x5675A2B8
        mpya    $3, $10, $11, $12
        .check  0x00011018, 0x1011C0DF, 0x801A7461, 0x1C35D741
        mpyh    $3, $10, $11
        .check  0x80070000, 0x7FFF0000, 0x02480000, 0x00600000
        mpys    $3, $10, $11
        .check  0x00000000, 0xFFFFFFFF, 0xFFFFFFFB, 0x00001D34
        mpyhh   $3, $10, $11
        .check  0x00000000, 0xC0008000, 0x0000F136, 0x014B5A90
        ori     $3, $12, 0
        mpyhha  $3, $10, $11
        .check  0x00010203, 0xD01240E0, 0x801FFB4B, 0x004C5991
        mpyhhu  $3, $10, $11
        .check  0x00000000, 0x3FFF8000, 0x8763F136, 0x014B5A90
        ori     $3, $12, 0
        mpyhhau $3, $10, $11
        .check  0x00010203, 0x501140E0, 0x0782FB4B, 0x004C5991
        clz     $3, $12
        .check  0x0000000F, 0x00000003, 0x00000000, 0x00000000
        cntb    $3, $10
        .check  0x01010102, 0x07080808, 0x08070102, 0x02030404
        fsmb    $3, $10
        .check  0x00000000, 0x0000FF00, 0x00000000, 0x0000FFFF
        fsmh    $3, $10
        .check  0x00000000, 0x00000000, 0x00000000, 0xFFFFFFFF
        fsm     $3, $10
        .check  0x00000000, 0x00000000, 0xFFFFFFFF, 0xFFFFFFFF
        gbb     $3, $12
        .check  0x0000545B, 0x00000000, 0x00000000, 0x00000000
        gbh     $3, $12
        .check  0x000000ED, 0x00000000, 0x00000000, 0x00000000
        gb      $3, $12
        .check  0x0000000B, 0x00000000, 0x00000000, 0x00000000
        avgb    $3, $10, $11
        .check  0x40010105, 0x80808080, 0xC3B28171, 0x12345678
        absdb   $3, $10, $11
        .check  0x80010204, 0x01FFFFFE, 0x7899FAD7, 0x00000000
        sumb    $3, $10, $11
        .check  0x00070086, 0x0081037C, 0x02C60206, 0x01140114
        xsbh    $3, $10
        .check  0x00010003, 0xFFFFFFFF, 0xFFFE0005, 0x00340078
        xshw    $3, $10
        .check  0x00000203, 0xFFFFFFFF, 0x00000405, 0x00005678
        xswd    $3, $10
        .check  0x00000000, 0x7FFFFFFF, 0x00000000, 0x12345678

        # logic (ISA 5)
        and     $3, $10, $11
        .check  0x00000003, 0x00000001, 0x87640404, 0x12345678
        andc    $3, $10, $11
        .check  0x80010200, 0x7FFFFFFE, 0x789A0001, 0x00000000
        andbi   $3, $10, 90
        .check  0x00000202, 0x5A5A5A5A, 0x5A5A0000, 0x12105258
        andhi   $3, $10, -16
        .check  0x80000200, 0x7FF0FFF0, 0xFFF00400, 0x12305670
        andi    $3, $10, -256
        .check  0x80010200, 0x7FFFFF00, 0xFFFE0400, 0x12345600
        or      $3, $10, $11
        .check  0x80010207, 0xFFFFFFFF, 0xFFFFFEDD, 0x12345678
        orc     $3, $10, $11
        .check  0xFFFFFFFB, 0x7FFFFFFF, 0xFFFE0527, 0xFFFFFFFF
        orbi    $3, $10, 90
        .check  0xDA5B5A5B, 0x7FFFFFFF, 0xFFFE5E5F, 0x5A7E5E7A
        orhi    $3, $10, -16
        .check  0xFFF1FFF3, 0xFFFFFFFF, 0xFFFEFFF5, 0xFFF4FFF8
        ori     $3, $10, 255
        .check  0x800102FF, 0x7FFFFFFF, 0xFFFE04FF, 0x123456FF
        orx     $3, $13
        .check  0x0027001F, 0x00000000, 0x00000000, 0x00000000
        xor     $3, $10, $11
        .check  0x80010204, 0xFFFFFFFE, 0x789BFAD9, 0x00000000
        xorbi   $3, $10, 255
        .check  0x7FFEFDFC, 0x80000000, 0x0001FBFA, 0xEDCBA987
        xorhi   $3, $10, -1
        .check  0x7FFEFDFC, 0x80000000, 0x0001FBFA, 0xEDCBA987
        xori    $3, $10, 341
        .check  0x80010356, 0x7FFFFEAA, 0xFFFE0550, 0x1234572D
        nand    $3, $10, $11
        .check  0xFFFFFFFC, 0xFFFFFFFE, 0x789BFBFB, 0xEDCBA987
        nor     $3, $10, $11
        .check  0x7FFEFDF8, 0x00000000, 0x00000122, 0xEDCBA987
        eqv     $3, $10, $11
        .check  0x7FFEFDFB, 0x00000001, 0x87640526, 0xFFFFFFFF
        selb    $3, $10, $11, $12
        .check  0x80000003, 0x6FEE3F1F, 0xFFE50E14, 0x12345678
        shufb   $3, $10, $11, $12
        .check  0x80010203, 0x0000FF80, 0x00780400, 0x80808001

        # shifts and rotates (ISA 6)
        shlh    $3, $10, $13
        .check  0x80014060, 0xFFF00000, 0xFFF00A00, 0x12340000
        shlhi   $3, $10, 5
        .check  0x00204060, 0xFFE0FFE0, 0xFFC080A0, 0x4680CF00
        shl     $3, $10, $13
        .check  0x00204060, 0xFFFE0000, 0xFC080A00, 0x00000000
        shli    $3, $10, 13
        .check  0x20406000, 0xFFFFE000, 0xC080A000, 0x8ACF0000
        shlqbi  $3, $10, $13
        .check  0x0020406F, 0xFFFFFFFF, 0xFFC080A2, 0x468ACF00
        shlqbii $3, $10, 3
        .check  0x0008101B, 0xFFFFFFFF, 0xFFF02028, 0x91A2B3C0
        shlqby  $3, $10, $13
        .check  0xFFFFFFFF, 0xFE040512, 0x34567800, 0x00000000
        shlqbyi $3, $10, 9
        .check  0xFE040512, 0x34567800, 0x00000000, 0x00000000
        il      $4, 45
        shlqbybi $3, $10, $4
        .check  0xFFFFFFFF, 0xFE040512, 0x34567800, 0x00000000
        roth    $3, $10, $13
        .check  0x80014060, 0xFFF7FFFF, 0xFFF70A08, 0x12342B3C
        rothi   $3, $10, 7
        .check  0x00C00181, 0xFFBFFFFF, 0xFF7F0282, 0x1A093C2B
        rot     $3, $10, $13
        .check  0x00204070, 0xFFFEFFFF, 0xFC080BFF, 0x091A2B3C
        roti    $3, $10, -4
        .check  0x38001020, 0xF7FFFFFF, 0x5FFFE040, 0x81234567
        rotqby  $3, $10, $13
        .check  0xFFFFFFFF, 0xFE040512, 0x34567880, 0x0102037F
        rotqbyi $3, $10, -3
        .check  0x34567880, 0x0102037F, 0xFFFFFFFF, 0xFE040512
        rotqbybi $3, $10, $4
        .check  0xFFFFFFFF, 0xFE040512, 0x34567880, 0x0102037F
        rotqbi  $3, $10, $13
        .check  0x0020406F, 0xFFFFFFFF, 0xFFC080A2, 0x468ACF10
        rotqbii $3, $10, 6
        .check  0x004080DF, 0xFFFFFFFF, 0xFF810144, 0x8D159E20
        rothm   $3, $10, $13
        .check  0x80010000, 0x00000001, 0x00000000, 0x12342B3C
        rothmi  $3, $10, -3
        .check  0x10000040, 0x0FFF1FFF, 0x1FFF0080, 0x02460ACF
        rotm    $3, $10, $13
        .check  0x00000000, 0x00000000, 0x00000000, 0x00000000
        rotmi   $3, $10, -9
        .check  0x00400081, 0x003FFFFF, 0x007FFF02, 0x00091A2B
        rotqmby $3, $10, $13
        .check  0x00000000, 0x00000000, 0x00000000, 0x00000000
        rotqmbyi $3, $10, -5
        .check  0x00000000, 0x00800102, 0x037FFFFF, 0xFFFFFE04
        il      $4, -24
        rotqmbybi $3, $10, $4
        .check  0x00000080, 0x0102037F, 0xFFFFFFFF, 0xFE040512
        rotqmbi $3, $10, $13
        .check  0x10002040, 0x6FFFFFFF, 0xFFFFC080, 0xA2468ACF
        rotqmbii $3, $10, -6
        .check  0x02000408, 0x0DFFFFFF, 0xFFFFF810, 0x1448D159
        rotmah  $3, $10, $13
        .check  0x80010000, 0x0000FFFF, 0xFFFF0000, 0x12342B3C
        rotmahi $3, $10, -3
        .check  0xF0000040, 0x0FFFFFFF, 0xFFFF0080, 0x02460ACF
        rotma   $3, $10, $13
        .check  0xFFFFFFFF, 0x00000000, 0xFFFFFFFF, 0x00000000
        rotmai  $3, $10, -9
        .check  0xFFC00081, 0x003FFFFF, 0xFFFFFF02, 0x00091A2B

        # compares (ISA 7)
        ceqb    $3, $10, $11
        .check  0x00000000, 0x00000000, 0x00000000, 0xFFFFFFFF
        ceqbi   $3, $10, 4
        .check  0x00000000, 0x00000000, 0x0000FF00, 0x00000000
        ceqh    $3, $10, $11
        .check  0x00000000, 0x00000000, 0x00000000, 0xFFFFFFFF
        ceqhi   $3, $10, -2
        .check  0x00000000, 0x00000000, 0xFFFF0000, 0x00000000
        ceq     $3, $10, $11
        .check  0x00000000, 0x00000000, 0x00000000, 0xFFFFFFFF
        ceqi    $3, $10, -200
        .check  0x00000000, 0x00000000, 0x00000000, 0x00000000
        cgtb    $3, $10, $11
        .check  0x00FFFF00, 0xFF000000, 0xFF00FFFF, 0x00000000
        cgtbi   $3, $10, 4
        .check  0x00000000, 0xFF000000, 0x000000FF, 0xFFFFFFFF
        cgth    $3, $10, $11
        .check  0x0000FFFF, 0xFFFF0000, 0xFFFFFFFF, 0x00000000
        cgthi   $3, $10, -2
        .check  0x0000FFFF, 0xFFFFFFFF, 0x0000FFFF, 0xFFFFFFFF
        cgt     $3, $10, $11
        .check  0x00000000, 0xFFFFFFFF, 0xFFFFFFFF, 0x00000000
        cgti    $3, $10, -200
        .check  0x00000000, 0xFFFFFFFF, 0x00000000, 0xFFFFFFFF
        clgtb   $3, $10, $11
        .check  0xFFFFFF00, 0x00FFFFFF, 0xFFFF0000, 0x00000000
        clgtbi  $3, $10, 4
        .check  0xFF000000, 0xFFFFFFFF, 0xFFFF00FF, 0xFFFFFFFF
        clgth   $3, $10, $11
        .check  0xFFFFFFFF, 0x0000FFFF, 0xFFFF0000, 0x00000000
        clgthi  $3, $10, -2
        .check  0x00000000, 0x0000FFFF, 0x00000000, 0x00000000
        clgt    $3, $10, $11
        .check  0xFFFFFFFF, 0x00000000, 0xFFFFFFFF, 0x00000000
        clgti   $3, $10, -200
        .check  0x00000000, 0x00000000, 0x00000000, 0x00000000

        # single precision (ISA 9): exact results
        fa      $3, $20, $21
        .check  0x40700000, 0xBF000000, 0x3E800000, 0x43480000
        fs      $3, $20, $21
        .check  0x3F400000, 0xC0900000, 0x3F400000, 0x00000000
        fm      $3, $20, $21
        .check  0x40580000, 0xC0A00000, 0xBE000000, 0x461C4000
        fma     $3, $20, $21, $22
        .check  0x408C0000, 0xC0C00000, 0x411E0000, 0x461AB000
        fnms    $3, $20, $21, $22
        .check  0xC0180000, 0x40800000, 0x41220000, 0xC61DD000
        fms     $3, $20, $21, $22
        .check  0x40180000, 0xC0800000, 0xC1220000, 0x461DD000
        fceq    $3, $20, $21
        .check  0x00000000, 0x00000000, 0x00000000, 0xFFFFFFFF
        fcmeq   $3, $20, $21
        .check  0x00000000, 0x00000000, 0x00000000, 0xFFFFFFFF
        fcgt    $3, $20, $21
        .check  0xFFFFFFFF, 0x00000000, 0xFFFFFFFF, 0x00000000
        fcmgt   $3, $20, $21
        .check  0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0x00000000
        cflts   $3, $20, 4
        .check  0x00000024, 0xFFFFFFD8, 0x00000008, 0x00000640
        cfltu   $3, $20, 4
        .check  0x00000024, 0x00000000, 0x00000008, 0x00000640
        lqr     $4, ints
        csflt   $3, $4, 2
        .check  0x3F400000, 0xC0A00000, 0x43800000, 0xBE800000
        lqr     $5, uints
        cuflt   $3, $5, 2
        .check  0x3F400000, 0x4E000000, 0x43800000, 0x4E7FFFFF

        # double precision (ISA 9): exact results
        dfa     $3, $24, $25
        .check  0x400E0000, 0x00000000, 0xC08FFF80, 0x00000000
        dfs     $3, $24, $25
        .check  0x3FE80000, 0x00000000, 0xC0900040, 0x00000000
        dfm     $3, $24, $25
        .check  0x400B0000, 0x00000000, 0xC0500000, 0x00000000
        ori     $3, $26, 0
        dfma    $3, $24, $25
        .check  0x40030000, 0x00000000, 0xC04C0000, 0x00000000
        ori     $3, $26, 0
        dfnms   $3, $24, $25
        .check  0xC0118000, 0x00000000, 0x40520000, 0x00000000
        ori     $3, $26, 0
        dfms    $3, $24, $25
        .check  0x40118000, 0x00000000, 0xC0520000, 0x00000000
        ori     $3, $26, 0
        dfnma   $3, $24, $25
        .check  0xC0030000, 0x00000000, 0x404C0000, 0x00000000
        fesd    $3, $20
        .check  0x40020000, 0x00000000, 0x3FE00000, 0x00000000
        frds    $3, $24
        .check  0x40100000, 0x00000000, 0xC4800000, 0x00000000

        # the estimates (ISA 9): fi's y of 1/x and of 1/sqrt(x) as near as 2^-10, for four x
        frest   $4, $20
        fi      $4, $20, $4             # y
        ilhu    $5, 0x3F80              # 1.0
        fnms    $7, $4, $20, $5         # 1 - x y
        ilhu    $8, 0x3A80              # 2^-10
        fcmgt   $3, $7, $8
        .check  0, 0, 0, 0
        fm      $9, $20, $20            # positive ones, 5.0625 ...
        frsqest $4, $9
        fi      $4, $9, $4
        fm      $7, $4, $4
        fnms    $7, $7, $9, $5          # 1 - x y^2
        ilhu    $8, 0x3B00              # 2^-9
        fcmgt   $3, $7, $8
        .check  0, 0, 0, 0

        # the FPSCR (ISA 9.3): what is written, and what a rounded result adds
        il      $4, 0
        fscrwr  $4
        fscrrd  $3
        .check  0, 0, 0, 0
        fscrwr  $12                     # its bits that exist
        fscrrd  $3
        .check  0x00000203, 0x00000000, 0x00000A05, 0x00000F01
        fscrwr  $4
        lqr     $5, third
        dfm     $6, $5, $5              # inexact in both: INX, 0x800 of words 1 and 2
        fscrrd  $3
        .check  0, 0x800, 0x800, 0
        fscrwr  $4
        .ifdef  DFCMP                   # the optional compares (-o dfcmp=1)
        dfceq   $3, $24, $24
        .check  -1, -1, -1, -1
        dfcmeq  $3, $24, $25
        .check  0, 0, 0, 0
        dfcgt   $3, $24, $25
        .check  -1, -1, 0, 0
        dfcmgt  $3, $24, $25
        .check  -1, -1, -1, -1
        dftsv   $3, $24, 3              # a denormal? none here
        .check  0, 0, 0, 0
        .endif

        # memory (ISA 3): each form, the low 4 bits of an address ignored
        ila     $5, scratch
        stqd    $10, 0x10($5)
        lqa     $3, scratch + 0x10
        .check  0x80010203, 0x7FFFFFFF, 0xFFFE0405, 0x12345678
        il      $6, 0x2F
        stqx    $12, $5, $6
        lqr     $3, scratch + 0x20
        .check  0x00010203, 0x1011C0E0, 0x801F0A15, 0xFF00FF01
        stqa    $13, scratch
        lqd     $3, 0($5)
        .check  5, 0x00040011, 0x00230009, 0x1F
        stqr    $10, scratch
        lqx     $3, $5, $4
        .check  0x80010203, 0x7FFFFFFF, 0xFFFE0405, 0x12345678
        cbd     $3, 5($5)
        .check  0x10111213, 0x14031617, 0x18191A1B, 0x1C1D1E1F
        chd     $3, 5($5)
        .check  0x10111213, 0x02031617, 0x18191A1B, 0x1C1D1E1F
        cwd     $3, 9($5)
        .check  0x10111213, 0x14151617, 0x00010203, 0x1C1D1E1F
        cdd     $3, 9($5)
        .check  0x10111213, 0x14151617, 0x00010203, 0x04050607
        cbx     $3, $5, $6
        .check  0x10111213, 0x14151617, 0x18191A1B, 0x1C1D1E03
        chx     $3, $5, $6
        .check  0x10111213, 0x14151617, 0x18191A1B, 0x1C1D0203
        cwx     $3, $5, $6
        .check  0x10111213, 0x14151617, 0x18191A1B, 0x00010203
        cdx     $3, $5, $6
        .check  0x10111213, 0x14151617, 0x00010203, 0x04050607
        cwd     $6, 4($5)               # a word stored as a compiler does it
        lqd     $7, 0($5)
        shufb   $7, $11, $7, $6
        stqd    $7, 0($5)
        lqr     $3, scratch
        .check  0x80010203, 0x00000007, 0xFFFE0405, 0x12345678

        # branches (ISA 7): $8 collects a bit for each that goes where it should
        il      $8, 0
        il      $6, 0
        ilhu    $7, 1                   # 0x00010000: halfword 1 is 0, the word is not
        br      .L1
        stop    2
.L1:    ori     $8, $8, 0x001
        bra     .L2
        stop    2
.L2:    ori     $8, $8, 0x002
        brz     $7, .Lbad
        brz     $6, .L3
        stop    2
.L3:    ori     $8, $8, 0x004
        brnz    $6, .Lbad
        brnz    $7, .L4
        stop    2
.L4:    ori     $8, $8, 0x008
        brhz    $7, .L5
        stop    2
.L5:    ori     $8, $8, 0x010
        brhnz   $7, .Lbad
        ila     $9, .L6
        biz     $6, $9
        stop    2
.L6:    ori     $8, $8, 0x020
        ila     $9, .L7
        binz    $7, $9
        stop    2
.L7:    ori     $8, $8, 0x040
        ila     $9, .L8
        bihz    $7, $9
        stop    2
.L8:    ori     $8, $8, 0x080
        ila     $9, .Lbad
        bihnz   $7, $9
        biz     $7, $9
        binz    $6, $9
        brasl   $5, .L9
.Lback: ori     $8, $8, 0x100
        br      .L10
.L9:    ila     $6, .Lback
        ceq     $6, $6, $5              # the link: the next instruction's address, alone
        brz     $6, .Lbad
        bi      $5
.L10:   ila     $9, .L11
        bisl    $5, $9
        br      .L12
.L11:   bi      $5
.Lbad:  stop    2
.L12:   ori     $3, $8, 0
        .check  0x1FF, 0x1FF, 0x1FF, 0x1FF

        # halts whose condition does not hold, hints and what else shows nothing (ISA 7, 8, 10)
        heq     $10, $11
        heqi    $10, 3
        hgt     $10, $11
        hgti    $10, 0
        hlgt    $11, $10
        hlgti   $11, 7
        hbr     .Lhint, $lr
        hbra    .Lhint, _start
        hbrr    .Lhint, _start
        nop
        lnop
        sync
        syncc
        dsync
.Lhint: mtspr   5, $10                  # there are no such registers
        mfspr   $3, 5
        .check  0, 0, 0, 0

        # channels (CBEA 9): counts, and the ones of the SPU's own
        rchcnt  $3, 28
        .check  1, 0, 0, 0
        rchcnt  $3, 29
        .check  0, 0, 0, 0
        rchcnt  $3, 21                  # no memory flow controller
        .check  0, 0, 0, 0
        wrch    14, $10                 # SRR0
        rdch    $3, 15
        .check  0x80010203, 0, 0, 0
        rdch    $3, 13                  # interrupts disabled
        .check  0, 0, 0, 0
        rdch    $3, 11                  # no event enabled
        .check  0, 0, 0, 0
        wrch    30, $10                 # to the board, which signals the next SPU: this one
        rchcnt  $3, 3
        .check  1, 0, 0, 0
        wrch    30, $11
        rdch    $3, 3                   # the second in place of the first
        .check  7, 0, 0, 0
        rchcnt  $3, 3
        .check  0, 0, 0, 0
        ila     $5, 0x3FFFF
        wrch    2, $5                   # acknowledge what that raised

        # the decrementer, and a wait for its event (CBEA 9.7, 9.11)
        il      $5, 1000
        wrch    7, $5
        rdch    $6, 8
        rdch    $7, 8
        sf      $3, $7, $6
        andi    $3, $3, 0xF             # one instruction apart
        .check  1, 0, 0, 0
        il      $5, EVENT_TM
        wrch    1, $5
        rchcnt  $3, 0
        .check  0, 0, 0, 0
        rdch    $3, 0                   # waits some 980 ticks
        .check  EVENT_TM, 0, 0, 0
        rdch    $6, 8                   # below zero since
        rotmai  $3, $6, -31
        .check  -1, 0, 0, 0
        wrch    2, $5

        # interrupts (ISA 12): one by the decrementer in a loop, one by a signal that is
        # there when they are enabled, and in a wait
        il      $93, 0
        il      $5, 40
        wrch    7, $5
        ila     $6, .L20
        bie     $6
.L20:   brz     $93, .L20
        rdch    $3, 13                  # the handler came back with interrupts enabled
        .check  1, 0, 0, 0
        ori     $3, $93, 0
        .check  EVENT_TM, 0, 0, 0
        ila     $6, .L21
        bid     $6
.L21:   rdch    $3, 13
        .check  0, 0, 0, 0
        il      $5, EVENT_S1
        wrch    1, $5
        il      $93, 0
        wrch    30, $11
        ori     $3, $93, 0
        .check  0, 0, 0, 0
        ila     $6, .L22
        bie     $6
.L22:   ori     $3, $93, 0
        .check  EVENT_S1, 0, 0, 0
        rdch    $6, 3
        il      $5, EVENT_TM
        wrch    1, $5
        il      $93, 0
        il      $5, 200
        wrch    7, $5
        rdch    $3, 3                   # nothing there: the handler, which signals this one
        .check  0x5A, 0, 0, 0
        ori     $3, $93, 0
        .check  EVENT_TM, 0, 0, 0
        ila     $6, .L23
        bid     $6
.L23:   il      $5, 0
        wrch    1, $5
        ila     $5, 0x3FFFF
        wrch    2, $5

        # bisled (ISA 7) goes where an enabled event is pending, and links in either case
        ila     $6, .L24
        bisled  $5, $6
        il      $3, 0
        .check  0, 0, 0, 0
        br      .L25
.L24:   il      $3, 1
        br      .L26
.L25:   il      $7, EVENT_S1
        wrch    1, $7
        wrch    30, $11
        bisled  $5, $6
        il      $3, 0
.L26:   .check  1, 1, 1, 1

        ila     $4, .Lok
        brsl    $lr, puts
        stop    0
        .endfunc

# The next check: $3 against the next expected quadword.
        .func   check
        lqd     $71, 0($70)
        ai      $70, $70, 16
        ai      $72, $72, 1
        ceq     $73, $3, $71
        gb      $73, $73
        ceqi    $73, $73, 15
        binz    $73, $lr
        ila     $4, .Lfailed
        brsl    $lr, puts
        ori     $4, $72, 0
        brsl    $lr, puthex
        ila     $4, .Lgot
        brsl    $lr, puts
        ori     $80, $3, 0
        il      $81, 4
.L30:   ori     $4, $80, 0
        brsl    $lr, puthex
        rotqbyi $80, $80, 4
        ai      $81, $81, -1
        brnz    $81, .L30
        il      $4, 10
        wrch    28, $4
        stop    1
        .endfunc

# The one interrupt: notes the event status in $93 and acknowledges it. A decrementer event
# signals this SPU (and starts the decrementer afresh, so that it is one event).
        .func   interrupt
        rdch    $93, 0
        wrch    2, $93
        ceqi    $90, $93, EVENT_TM
        brz     $90, .L40
        ila     $91, 0x3FFFF
        wrch    7, $91
        rchcnt  $92, 3
        il      $91, 0x5A
        brnz    $92, .L40
        wrch    30, $91
.L40:   irete
        .endfunc

# The string at $4, to the console.
        .func   puts
        lqd     $74, 0($4)
        rotqby  $74, $74, $4            # the byte at $4 first
        rotmi   $74, $74, -24
        biz     $74, $lr
        wrch    28, $74
        ai      $4, $4, 1
        br      puts
        .endfunc

# $4's word 0, in hexadecimal and a blank.
        .func   puthex
        il      $75, 8
.L50:   rotmi   $76, $4, -28
        cgti    $77, $76, 9
        andi    $77, $77, 'a' - '0' - 10
        a       $76, $76, $77
        ai      $76, $76, '0'
        wrch    28, $76
        shli    $4, $4, 4
        ai      $75, $75, -1
        brnz    $75, .L50
        il      $76, ' '
        wrch    28, $76
        bi      $lr
        .endfunc

.Lok:   .asciz  "selftest: ok\n"
.Lfailed: .asciz "selftest: failed at check "
.Lgot:  .asciz  "with "

        .align  16
operands:
        .word   0x80010203, 0x7FFFFFFF, 0xFFFE0405, 0x12345678
        .word   0x00000007, 0x80000001, 0x8765FEDC, 0x12345678
        .word   0x00010203, 0x1011C0E0, 0x801F0A15, 0xFF00FF01
        .word   0x00000005, 0x00040011, 0x00230009, 0x0000001F
        .word   0x40100000, 0xC0200000, 0x3F000000, 0x42C80000  # 2.25  -2.5  0.5   100
        .word   0x3FC00000, 0x40000000, 0xBE800000, 0x42C80000  # 1.5   2     -0.25 100
        .word   0x3F800000, 0xBF800000, 0x41200000, 0xC2C80000  # 1     -1    10    -100
        .word   0x40020000, 0, 0xC0900000, 0                    # 2.25  -1024
        .word   0x3FF80000, 0, 0x3FB00000, 0                    # 1.5   0.0625
        .word   0xBFF00000, 0, 0x40200000, 0                    # -1    8
ints:   .word   3, -20, 1024, -1
uints:  .word   3, 0x80000000, 1024, 0xFFFFFF00
third:  .word   0x3FD55555, 0x55555555, 0x3FD55555, 0x55555555
scratch: .space 0x30
        .word   0, 0, 0, 0
