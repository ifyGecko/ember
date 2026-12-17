/*
 * cycles_pic_manual.inc - the instruction-set summary tables of Microchip's
 * four 8-bit PIC core families (encoding of the first word, words, the
 * cycles column and the note numbers), transcribed from Microchip's data
 * sheets:
 *
 *   baseline (12-bit):  PIC12F508/509/16F505 Data Sheet, DS41236E (2009),
 *                       Table 8-2 "Instruction Set Summary" (page 58)
 *   mid-range (14-bit): PIC16F87XA Data Sheet, DS39582C (2001-2013),
 *                       Table 15-2 "PIC16F87XA Instruction Set" (page 160)
 *   enhanced (14-bit):  PIC16(L)F1938/9 Data Sheet, DS40001574C (2011-2013),
 *                       Table 29-3 "PIC16(L)F193X Enhanced Instruction Set"
 *                       (pages 365-366)
 *   PIC18 (16-bit):     PIC18F2525/2620/4525/4620 Data Sheet, DS39626E (2008),
 *                       Table 24-2 "PIC18FXXXX Instruction Set" (pages 270-272)
 *                       and Table 24-3 "Extensions to the PIC18 Instruction
 *                       Set" (page 309)
 *
 * Rows are in each table's order, every row of the table (PIC18: NOP and
 * RETLW appear twice, as printed). mask/match come from the opcode column
 * of the first word: '0'/'1' are in the mask, operand letters (f d a b k n
 * s z m) and 'x' (don't care) are not. Operand dashes ("-") are left out
 * of the names; subscripts are flattened (fs, fd, zs, zd). Note lists are
 * written without spaces ("1,2,4").
 *
 * Section text with cycle rules (not table notes):
 *   baseline / mid-range: one cycle unless a conditional test is true or
 *     the PC is changed; then two (mid-range: second cycle is a NOP).
 *   enhanced: CALL, CALLW, RETURN, RETLW, RETFIE, GOTO, BRA, BRW take two;
 *     BTFSS, BTFSC, DECFSZ, INCFSZ two when they branch; "One additional
 *     instruction cycle will be used when any instruction references an
 *     indirect file register and the file select register is pointing to
 *     program memory."
 *   PIC18: single-word instructions take one cycle unless a conditional
 *     test is true or the PC is changed (two, extra cycle a NOP); the
 *     double-word instructions take two; "Two-word branch instructions (if
 *     true) would take 3 us" (at 4 MHz). The skip instructions' own
 *     descriptions say "Note: 3 cycles if skip and followed by a 2-word
 *     instruction." The second word of a 2-word instruction has 1111 in
 *     its 4 MSbs and executes alone as a NOP.
 *
 * Readings chosen:
 *   - DS41236E prints the skip cycles as "1" with a superscript "(2)"; it is
 *     not a reference to note 2 (an I/O pin note), so it is given as "1(2)"
 *     like the other families.
 *   - DS39582C's mid-range table has no OPTION or TRIS rows (the section
 *     says not to use them); none are added.
 *   - In DS40001574C the second MOVIW/MOVWI rows print only "k[n]" in the
 *     operand column under the mnemonic above; named "MOVIW k[n]" and
 *     "MOVWI k[n]". RETFIE is printed with operand "k"; kept as printed.
 *     TRIS f (00 0000 0110 0fff) covers the OPTION, SLEEP and CLRWDT
 *     encodings, as in the baseline table (0000 0000 0fff covers NOP,
 *     OPTION, SLEEP, CLRWDT); the exact rows are the more specific ones.
 *   - DS39626E Table 24-2: the TBLRD and TBLWT groups print "2" only on the
 *     first row of each group of four, the other cells empty; read as "2"
 *     for all eight. The notes column is transcribed as printed even where
 *     it looks misplaced (e.g. note 4, the two-word note, on CPFSEQ, CPFSGT,
 *     INCFSZ, SWAPF; note 3, the PC/skip note, on DECF and INCF but not on
 *     CPFSxx, DCFSNZ, INFSNZ, TSTFSZ or any branch). LFSR's description
 *     prints "2nd word" on the first line and "1st word" on the second; the
 *     encoding column's first line (1110 1110 00ff kkkk) is the first word.
 *   - DS39626E Table 24-3 has no notes column. ADDULNK/SUBULNK are the
 *     f = 3 forms of ADDFSR/SUBFSR (more specific rows).
 */
typedef struct pic_manual_row {
    uint32_t    mask, match;   /* on the instruction's FIRST word (12, 14 or 16 bits), from the table's opcode column */
    uint8_t     words;         /* program words, as the table gives (PIC18 2-word instructions: 2) */
    const char *name;          /* mnemonic and operands as printed, e.g. "DECFSZ f, d" */
    const char *cycles;        /* the cycles column as printed, e.g. "1", "2", "1(2)", "1 (2 or 3)", "1 (2)" */
    const char *notes;         /* the note numbers the table attaches to the row, e.g. "1,2", or "" */
} pic_manual_row;

/* DS41236E Table 8-2 notes */
static const char *const pic_baseline_notes[] = {
    "1: The 9th bit of the program counter will be forced to a '0' by any instruction that writes to the PC except for GOTO.",
    "2: When an I/O register is modified as a function of itself (e.g. MOVF PORTB, 1), the value used will be that value present on the pins themselves.",
    "3: The instruction TRIS f, where f = 6, causes the contents of the W register to be written to the tri-state latches of PORTB.",
    "4: If this instruction is executed on the TMR0 register (and, where applicable, d = 1), the prescaler will be cleared (if assigned to TMR0).",
};

/* DS39582C Table 15-2 notes */
static const char *const pic_mid_notes[] = {
    "1: When an I/O register is modified as a function of itself (e.g., MOVF PORTB, 1), the value used will be that value present on the pins themselves.",
    "2: If this instruction is executed on the TMR0 register (and where applicable, d = 1), the prescaler will be cleared if assigned to the Timer0 module.",
    "3: If Program Counter (PC) is modified, or a conditional test is true, the instruction requires two cycles. The second cycle is executed as a NOP.",
};

/* DS40001574C Table 29-3 notes */
static const char *const pic_enhanced_notes[] = {
    "1: If the Program Counter (PC) is modified, or a conditional test is true, the instruction requires two cycles. The second cycle is executed as a NOP.",
    "2: If this instruction addresses an INDF register and the MSb of the corresponding FSR is set, this instruction will require one additional instruction cycle.",
    "3: See Table in the MOVIW and MOVWI instruction descriptions (mm: 00 ++FSRn, 01 --FSRn, 10 FSRn++, 11 FSRn--).",
};

/* DS39626E Table 24-2 notes (Table 24-3 has none) */
static const char *const pic18_notes[] = {
    "1: When a PORT register is modified as a function of itself (e.g., MOVF PORTB, 1, 0), the value used will be that value present on the pins themselves.",
    "2: If this instruction is executed on the TMR0 register (and where applicable, 'd' = 1), the prescaler will be cleared if assigned.",
    "3: If the Program Counter (PC) is modified or a conditional test is true, the instruction requires two cycles. The second cycle is executed as a NOP.",
    "4: Some instructions are two-word instructions. The second word of these instructions will be executed as a NOP unless the first word of the instruction retrieves the information embedded in these 16 bits.",
};

static const pic_manual_row pic_baseline_manual[] = {
    { 0xFC0, 0x1C0, 1, "ADDWF f, d",      "1",          "1,2,4"    },  /* 0001 11df ffff */
    { 0xFC0, 0x140, 1, "ANDWF f, d",      "1",          "2,4"      },  /* 0001 01df ffff */
    { 0xFE0, 0x060, 1, "CLRF f",          "1",          "4"        },  /* 0000 011f ffff */
    { 0xFFF, 0x040, 1, "CLRW",            "1",          ""         },  /* 0000 0100 0000 */
    { 0xFC0, 0x240, 1, "COMF f, d",       "1",          ""         },  /* 0010 01df ffff */
    { 0xFC0, 0x0C0, 1, "DECF f, d",       "1",          "2,4"      },  /* 0000 11df ffff */
    { 0xFC0, 0x2C0, 1, "DECFSZ f, d",     "1(2)",       "2,4"      },  /* 0010 11df ffff */
    { 0xFC0, 0x280, 1, "INCF f, d",       "1",          "2,4"      },  /* 0010 10df ffff */
    { 0xFC0, 0x3C0, 1, "INCFSZ f, d",     "1(2)",       "2,4"      },  /* 0011 11df ffff */
    { 0xFC0, 0x100, 1, "IORWF f, d",      "1",          "2,4"      },  /* 0001 00df ffff */
    { 0xFC0, 0x200, 1, "MOVF f, d",       "1",          "2,4"      },  /* 0010 00df ffff */
    { 0xFE0, 0x020, 1, "MOVWF f",         "1",          "1,4"      },  /* 0000 001f ffff */
    { 0xFFF, 0x000, 1, "NOP",             "1",          ""         },  /* 0000 0000 0000 */
    { 0xFC0, 0x340, 1, "RLF f, d",        "1",          "2,4"      },  /* 0011 01df ffff */
    { 0xFC0, 0x300, 1, "RRF f, d",        "1",          "2,4"      },  /* 0011 00df ffff */
    { 0xFC0, 0x080, 1, "SUBWF f, d",      "1",          "1,2,4"    },  /* 0000 10df ffff */
    { 0xFC0, 0x380, 1, "SWAPF f, d",      "1",          "2,4"      },  /* 0011 10df ffff */
    { 0xFC0, 0x180, 1, "XORWF f, d",      "1",          "2,4"      },  /* 0001 10df ffff */
    { 0xF00, 0x400, 1, "BCF f, b",        "1",          "2,4"      },  /* 0100 bbbf ffff */
    { 0xF00, 0x500, 1, "BSF f, b",        "1",          "2,4"      },  /* 0101 bbbf ffff */
    { 0xF00, 0x600, 1, "BTFSC f, b",      "1(2)",       ""         },  /* 0110 bbbf ffff */
    { 0xF00, 0x700, 1, "BTFSS f, b",      "1(2)",       ""         },  /* 0111 bbbf ffff */
    { 0xF00, 0xE00, 1, "ANDLW k",         "1",          ""         },  /* 1110 kkkk kkkk */
    { 0xF00, 0x900, 1, "CALL k",          "2",          "1"        },  /* 1001 kkkk kkkk */
    { 0xFFF, 0x004, 1, "CLRWDT",          "1",          ""         },  /* 0000 0000 0100 */
    { 0xE00, 0xA00, 1, "GOTO k",          "2",          ""         },  /* 101k kkkk kkkk */
    { 0xF00, 0xD00, 1, "IORLW k",         "1",          ""         },  /* 1101 kkkk kkkk */
    { 0xF00, 0xC00, 1, "MOVLW k",         "1",          ""         },  /* 1100 kkkk kkkk */
    { 0xFFF, 0x002, 1, "OPTION",          "1",          ""         },  /* 0000 0000 0010 */
    { 0xF00, 0x800, 1, "RETLW k",         "2",          ""         },  /* 1000 kkkk kkkk */
    { 0xFFF, 0x003, 1, "SLEEP",           "1",          ""         },  /* 0000 0000 0011 */
    { 0xFF8, 0x000, 1, "TRIS f",          "1",          "3"        },  /* 0000 0000 0fff */
    { 0xF00, 0xF00, 1, "XORLW k",         "1",          ""         },  /* 1111 kkkk kkkk */
};

static const pic_manual_row pic_mid_manual[] = {
    { 0x3F00, 0x0700, 1, "ADDWF f, d",      "1",          "1,2"      },  /* 00 0111 dfff ffff */
    { 0x3F00, 0x0500, 1, "ANDWF f, d",      "1",          "1,2"      },  /* 00 0101 dfff ffff */
    { 0x3F80, 0x0180, 1, "CLRF f",          "1",          "2"        },  /* 00 0001 1fff ffff */
    { 0x3F80, 0x0100, 1, "CLRW",            "1",          ""         },  /* 00 0001 0xxx xxxx */
    { 0x3F00, 0x0900, 1, "COMF f, d",       "1",          "1,2"      },  /* 00 1001 dfff ffff */
    { 0x3F00, 0x0300, 1, "DECF f, d",       "1",          "1,2"      },  /* 00 0011 dfff ffff */
    { 0x3F00, 0x0B00, 1, "DECFSZ f, d",     "1(2)",       "1,2,3"    },  /* 00 1011 dfff ffff */
    { 0x3F00, 0x0A00, 1, "INCF f, d",       "1",          "1,2"      },  /* 00 1010 dfff ffff */
    { 0x3F00, 0x0F00, 1, "INCFSZ f, d",     "1(2)",       "1,2,3"    },  /* 00 1111 dfff ffff */
    { 0x3F00, 0x0400, 1, "IORWF f, d",      "1",          "1,2"      },  /* 00 0100 dfff ffff */
    { 0x3F00, 0x0800, 1, "MOVF f, d",       "1",          "1,2"      },  /* 00 1000 dfff ffff */
    { 0x3F80, 0x0080, 1, "MOVWF f",         "1",          ""         },  /* 00 0000 1fff ffff */
    { 0x3F9F, 0x0000, 1, "NOP",             "1",          ""         },  /* 00 0000 0xx0 0000 */
    { 0x3F00, 0x0D00, 1, "RLF f, d",        "1",          "1,2"      },  /* 00 1101 dfff ffff */
    { 0x3F00, 0x0C00, 1, "RRF f, d",        "1",          "1,2"      },  /* 00 1100 dfff ffff */
    { 0x3F00, 0x0200, 1, "SUBWF f, d",      "1",          "1,2"      },  /* 00 0010 dfff ffff */
    { 0x3F00, 0x0E00, 1, "SWAPF f, d",      "1",          "1,2"      },  /* 00 1110 dfff ffff */
    { 0x3F00, 0x0600, 1, "XORWF f, d",      "1",          "1,2"      },  /* 00 0110 dfff ffff */
    { 0x3C00, 0x1000, 1, "BCF f, b",        "1",          "1,2"      },  /* 01 00bb bfff ffff */
    { 0x3C00, 0x1400, 1, "BSF f, b",        "1",          "1,2"      },  /* 01 01bb bfff ffff */
    { 0x3C00, 0x1800, 1, "BTFSC f, b",      "1 (2)",      "3"        },  /* 01 10bb bfff ffff */
    { 0x3C00, 0x1C00, 1, "BTFSS f, b",      "1 (2)",      "3"        },  /* 01 11bb bfff ffff */
    { 0x3E00, 0x3E00, 1, "ADDLW k",         "1",          ""         },  /* 11 111x kkkk kkkk */
    { 0x3F00, 0x3900, 1, "ANDLW k",         "1",          ""         },  /* 11 1001 kkkk kkkk */
    { 0x3800, 0x2000, 1, "CALL k",          "2",          ""         },  /* 10 0kkk kkkk kkkk */
    { 0x3FFF, 0x0064, 1, "CLRWDT",          "1",          ""         },  /* 00 0000 0110 0100 */
    { 0x3800, 0x2800, 1, "GOTO k",          "2",          ""         },  /* 10 1kkk kkkk kkkk */
    { 0x3F00, 0x3800, 1, "IORLW k",         "1",          ""         },  /* 11 1000 kkkk kkkk */
    { 0x3C00, 0x3000, 1, "MOVLW k",         "1",          ""         },  /* 11 00xx kkkk kkkk */
    { 0x3FFF, 0x0009, 1, "RETFIE",          "2",          ""         },  /* 00 0000 0000 1001 */
    { 0x3C00, 0x3400, 1, "RETLW k",         "2",          ""         },  /* 11 01xx kkkk kkkk */
    { 0x3FFF, 0x0008, 1, "RETURN",          "2",          ""         },  /* 00 0000 0000 1000 */
    { 0x3FFF, 0x0063, 1, "SLEEP",           "1",          ""         },  /* 00 0000 0110 0011 */
    { 0x3E00, 0x3C00, 1, "SUBLW k",         "1",          ""         },  /* 11 110x kkkk kkkk */
    { 0x3F00, 0x3A00, 1, "XORLW k",         "1",          ""         },  /* 11 1010 kkkk kkkk */
};

static const pic_manual_row pic_enhanced_manual[] = {
    { 0x3F00, 0x0700, 1, "ADDWF f, d",      "1",          "2"        },  /* 00 0111 dfff ffff */
    { 0x3F00, 0x3D00, 1, "ADDWFC f, d",     "1",          "2"        },  /* 11 1101 dfff ffff */
    { 0x3F00, 0x0500, 1, "ANDWF f, d",      "1",          "2"        },  /* 00 0101 dfff ffff */
    { 0x3F00, 0x3700, 1, "ASRF f, d",       "1",          "2"        },  /* 11 0111 dfff ffff */
    { 0x3F00, 0x3500, 1, "LSLF f, d",       "1",          "2"        },  /* 11 0101 dfff ffff */
    { 0x3F00, 0x3600, 1, "LSRF f, d",       "1",          "2"        },  /* 11 0110 dfff ffff */
    { 0x3F80, 0x0180, 1, "CLRF f",          "1",          "2"        },  /* 00 0001 1fff ffff */
    { 0x3FFC, 0x0100, 1, "CLRW",            "1",          ""         },  /* 00 0001 0000 00xx */
    { 0x3F00, 0x0900, 1, "COMF f, d",       "1",          "2"        },  /* 00 1001 dfff ffff */
    { 0x3F00, 0x0300, 1, "DECF f, d",       "1",          "2"        },  /* 00 0011 dfff ffff */
    { 0x3F00, 0x0A00, 1, "INCF f, d",       "1",          "2"        },  /* 00 1010 dfff ffff */
    { 0x3F00, 0x0400, 1, "IORWF f, d",      "1",          "2"        },  /* 00 0100 dfff ffff */
    { 0x3F00, 0x0800, 1, "MOVF f, d",       "1",          "2"        },  /* 00 1000 dfff ffff */
    { 0x3F80, 0x0080, 1, "MOVWF f",         "1",          "2"        },  /* 00 0000 1fff ffff */
    { 0x3F00, 0x0D00, 1, "RLF f, d",        "1",          "2"        },  /* 00 1101 dfff ffff */
    { 0x3F00, 0x0C00, 1, "RRF f, d",        "1",          "2"        },  /* 00 1100 dfff ffff */
    { 0x3F00, 0x0200, 1, "SUBWF f, d",      "1",          "2"        },  /* 00 0010 dfff ffff */
    { 0x3F00, 0x3B00, 1, "SUBWFB f, d",     "1",          "2"        },  /* 11 1011 dfff ffff */
    { 0x3F00, 0x0E00, 1, "SWAPF f, d",      "1",          "2"        },  /* 00 1110 dfff ffff */
    { 0x3F00, 0x0600, 1, "XORWF f, d",      "1",          "2"        },  /* 00 0110 dfff ffff */
    { 0x3F00, 0x0B00, 1, "DECFSZ f, d",     "1(2)",       "1,2"      },  /* 00 1011 dfff ffff */
    { 0x3F00, 0x0F00, 1, "INCFSZ f, d",     "1(2)",       "1,2"      },  /* 00 1111 dfff ffff */
    { 0x3C00, 0x1000, 1, "BCF f, b",        "1",          "2"        },  /* 01 00bb bfff ffff */
    { 0x3C00, 0x1400, 1, "BSF f, b",        "1",          "2"        },  /* 01 01bb bfff ffff */
    { 0x3C00, 0x1800, 1, "BTFSC f, b",      "1 (2)",      "1,2"      },  /* 01 10bb bfff ffff */
    { 0x3C00, 0x1C00, 1, "BTFSS f, b",      "1 (2)",      "1,2"      },  /* 01 11bb bfff ffff */
    { 0x3F00, 0x3E00, 1, "ADDLW k",         "1",          ""         },  /* 11 1110 kkkk kkkk */
    { 0x3F00, 0x3900, 1, "ANDLW k",         "1",          ""         },  /* 11 1001 kkkk kkkk */
    { 0x3F00, 0x3800, 1, "IORLW k",         "1",          ""         },  /* 11 1000 kkkk kkkk */
    { 0x3FE0, 0x0020, 1, "MOVLB k",         "1",          ""         },  /* 00 0000 001k kkkk */
    { 0x3F80, 0x3180, 1, "MOVLP k",         "1",          ""         },  /* 11 0001 1kkk kkkk */
    { 0x3F00, 0x3000, 1, "MOVLW k",         "1",          ""         },  /* 11 0000 kkkk kkkk */
    { 0x3F00, 0x3C00, 1, "SUBLW k",         "1",          ""         },  /* 11 1100 kkkk kkkk */
    { 0x3F00, 0x3A00, 1, "XORLW k",         "1",          ""         },  /* 11 1010 kkkk kkkk */
    { 0x3E00, 0x3200, 1, "BRA k",           "2",          ""         },  /* 11 001k kkkk kkkk */
    { 0x3FFF, 0x000B, 1, "BRW",             "2",          ""         },  /* 00 0000 0000 1011 */
    { 0x3800, 0x2000, 1, "CALL k",          "2",          ""         },  /* 10 0kkk kkkk kkkk */
    { 0x3FFF, 0x000A, 1, "CALLW",           "2",          ""         },  /* 00 0000 0000 1010 */
    { 0x3800, 0x2800, 1, "GOTO k",          "2",          ""         },  /* 10 1kkk kkkk kkkk */
    { 0x3FFF, 0x0009, 1, "RETFIE k",        "2",          ""         },  /* 00 0000 0000 1001 */
    { 0x3F00, 0x3400, 1, "RETLW k",         "2",          ""         },  /* 11 0100 kkkk kkkk */
    { 0x3FFF, 0x0008, 1, "RETURN",          "2",          ""         },  /* 00 0000 0000 1000 */
    { 0x3FFF, 0x0064, 1, "CLRWDT",          "1",          ""         },  /* 00 0000 0110 0100 */
    { 0x3FFF, 0x0000, 1, "NOP",             "1",          ""         },  /* 00 0000 0000 0000 */
    { 0x3FFF, 0x0062, 1, "OPTION",          "1",          ""         },  /* 00 0000 0110 0010 */
    { 0x3FFF, 0x0001, 1, "RESET",           "1",          ""         },  /* 00 0000 0000 0001 */
    { 0x3FFF, 0x0063, 1, "SLEEP",           "1",          ""         },  /* 00 0000 0110 0011 */
    { 0x3FF8, 0x0060, 1, "TRIS f",          "1",          ""         },  /* 00 0000 0110 0fff */
    { 0x3F80, 0x3100, 1, "ADDFSR n, k",     "1",          ""         },  /* 11 0001 0nkk kkkk */
    { 0x3FF8, 0x0010, 1, "MOVIW n mm",      "1",          "2,3"      },  /* 00 0000 0001 0nmm */
    { 0x3F80, 0x3F00, 1, "MOVIW k[n]",      "1",          "2"        },  /* 11 1111 0nkk kkkk */
    { 0x3FF8, 0x0018, 1, "MOVWI n mm",      "1",          "2,3"      },  /* 00 0000 0001 1nmm */
    { 0x3F80, 0x3F80, 1, "MOVWI k[n]",      "1",          "2"        },  /* 11 1111 1nkk kkkk */
};

static const pic_manual_row pic18_manual[] = {   /* the standard table */
    { 0xFC00, 0x2400, 1, "ADDWF f, d, a",   "1",          "1,2"      },  /* 0010 01da ffff ffff */
    { 0xFC00, 0x2000, 1, "ADDWFC f, d, a",  "1",          "1,2"      },  /* 0010 00da ffff ffff */
    { 0xFC00, 0x1400, 1, "ANDWF f, d, a",   "1",          "1,2"      },  /* 0001 01da ffff ffff */
    { 0xFE00, 0x6A00, 1, "CLRF f, a",       "1",          "2"        },  /* 0110 101a ffff ffff */
    { 0xFC00, 0x1C00, 1, "COMF f, d, a",    "1",          "1,2"      },  /* 0001 11da ffff ffff */
    { 0xFE00, 0x6200, 1, "CPFSEQ f, a",     "1 (2 or 3)", "4"        },  /* 0110 001a ffff ffff */
    { 0xFE00, 0x6400, 1, "CPFSGT f, a",     "1 (2 or 3)", "4"        },  /* 0110 010a ffff ffff */
    { 0xFE00, 0x6000, 1, "CPFSLT f, a",     "1 (2 or 3)", "1,2"      },  /* 0110 000a ffff ffff */
    { 0xFC00, 0x0400, 1, "DECF f, d, a",    "1",          "1,2,3,4"  },  /* 0000 01da ffff ffff */
    { 0xFC00, 0x2C00, 1, "DECFSZ f, d, a",  "1 (2 or 3)", "1,2,3,4"  },  /* 0010 11da ffff ffff */
    { 0xFC00, 0x4C00, 1, "DCFSNZ f, d, a",  "1 (2 or 3)", "1,2"      },  /* 0100 11da ffff ffff */
    { 0xFC00, 0x2800, 1, "INCF f, d, a",    "1",          "1,2,3,4"  },  /* 0010 10da ffff ffff */
    { 0xFC00, 0x3C00, 1, "INCFSZ f, d, a",  "1 (2 or 3)", "4"        },  /* 0011 11da ffff ffff */
    { 0xFC00, 0x4800, 1, "INFSNZ f, d, a",  "1 (2 or 3)", "1,2"      },  /* 0100 10da ffff ffff */
    { 0xFC00, 0x1000, 1, "IORWF f, d, a",   "1",          "1,2"      },  /* 0001 00da ffff ffff */
    { 0xFC00, 0x5000, 1, "MOVF f, d, a",    "1",          "1"        },  /* 0101 00da ffff ffff */
    { 0xF000, 0xC000, 2, "MOVFF fs, fd",    "2",          ""         },  /* 1100 ffff ffff ffff */
    { 0xFE00, 0x6E00, 1, "MOVWF f, a",      "1",          ""         },  /* 0110 111a ffff ffff */
    { 0xFE00, 0x0200, 1, "MULWF f, a",      "1",          "1,2"      },  /* 0000 001a ffff ffff */
    { 0xFE00, 0x6C00, 1, "NEGF f, a",       "1",          ""         },  /* 0110 110a ffff ffff */
    { 0xFC00, 0x3400, 1, "RLCF f, d, a",    "1",          "1,2"      },  /* 0011 01da ffff ffff */
    { 0xFC00, 0x4400, 1, "RLNCF f, d, a",   "1",          ""         },  /* 0100 01da ffff ffff */
    { 0xFC00, 0x3000, 1, "RRCF f, d, a",    "1",          ""         },  /* 0011 00da ffff ffff */
    { 0xFC00, 0x4000, 1, "RRNCF f, d, a",   "1",          ""         },  /* 0100 00da ffff ffff */
    { 0xFE00, 0x6800, 1, "SETF f, a",       "1",          "1,2"      },  /* 0110 100a ffff ffff */
    { 0xFC00, 0x5400, 1, "SUBFWB f, d, a",  "1",          ""         },  /* 0101 01da ffff ffff */
    { 0xFC00, 0x5C00, 1, "SUBWF f, d, a",   "1",          "1,2"      },  /* 0101 11da ffff ffff */
    { 0xFC00, 0x5800, 1, "SUBWFB f, d, a",  "1",          ""         },  /* 0101 10da ffff ffff */
    { 0xFC00, 0x3800, 1, "SWAPF f, d, a",   "1",          "4"        },  /* 0011 10da ffff ffff */
    { 0xFE00, 0x6600, 1, "TSTFSZ f, a",     "1 (2 or 3)", "1,2"      },  /* 0110 011a ffff ffff */
    { 0xFC00, 0x1800, 1, "XORWF f, d, a",   "1",          ""         },  /* 0001 10da ffff ffff */
    { 0xF000, 0x9000, 1, "BCF f, b, a",     "1",          "1,2"      },  /* 1001 bbba ffff ffff */
    { 0xF000, 0x8000, 1, "BSF f, b, a",     "1",          "1,2"      },  /* 1000 bbba ffff ffff */
    { 0xF000, 0xB000, 1, "BTFSC f, b, a",   "1 (2 or 3)", "3,4"      },  /* 1011 bbba ffff ffff */
    { 0xF000, 0xA000, 1, "BTFSS f, b, a",   "1 (2 or 3)", "3,4"      },  /* 1010 bbba ffff ffff */
    { 0xF000, 0x7000, 1, "BTG f, b, a",     "1",          "1,2"      },  /* 0111 bbba ffff ffff */
    { 0xFF00, 0xE200, 1, "BC n",            "1 (2)",      ""         },  /* 1110 0010 nnnn nnnn */
    { 0xFF00, 0xE600, 1, "BN n",            "1 (2)",      ""         },  /* 1110 0110 nnnn nnnn */
    { 0xFF00, 0xE300, 1, "BNC n",           "1 (2)",      ""         },  /* 1110 0011 nnnn nnnn */
    { 0xFF00, 0xE700, 1, "BNN n",           "1 (2)",      ""         },  /* 1110 0111 nnnn nnnn */
    { 0xFF00, 0xE500, 1, "BNOV n",          "1 (2)",      ""         },  /* 1110 0101 nnnn nnnn */
    { 0xFF00, 0xE100, 1, "BNZ n",           "1 (2)",      ""         },  /* 1110 0001 nnnn nnnn */
    { 0xFF00, 0xE400, 1, "BOV n",           "1 (2)",      ""         },  /* 1110 0100 nnnn nnnn */
    { 0xF800, 0xD000, 1, "BRA n",           "2",          ""         },  /* 1101 0nnn nnnn nnnn */
    { 0xFF00, 0xE000, 1, "BZ n",            "1 (2)",      ""         },  /* 1110 0000 nnnn nnnn */
    { 0xFE00, 0xEC00, 2, "CALL n, s",       "2",          ""         },  /* 1110 110s kkkk kkkk */
    { 0xFFFF, 0x0004, 1, "CLRWDT",          "1",          ""         },  /* 0000 0000 0000 0100 */
    { 0xFFFF, 0x0007, 1, "DAW",             "1",          ""         },  /* 0000 0000 0000 0111 */
    { 0xFF00, 0xEF00, 2, "GOTO n",          "2",          ""         },  /* 1110 1111 kkkk kkkk */
    { 0xFFFF, 0x0000, 1, "NOP",             "1",          ""         },  /* 0000 0000 0000 0000 */
    { 0xF000, 0xF000, 1, "NOP",             "1",          "4"        },  /* 1111 xxxx xxxx xxxx */
    { 0xFFFF, 0x0006, 1, "POP",             "1",          ""         },  /* 0000 0000 0000 0110 */
    { 0xFFFF, 0x0005, 1, "PUSH",            "1",          ""         },  /* 0000 0000 0000 0101 */
    { 0xF800, 0xD800, 1, "RCALL n",         "2",          ""         },  /* 1101 1nnn nnnn nnnn */
    { 0xFFFF, 0x00FF, 1, "RESET",           "1",          ""         },  /* 0000 0000 1111 1111 */
    { 0xFFFE, 0x0010, 1, "RETFIE s",        "2",          ""         },  /* 0000 0000 0001 000s */
    { 0xFF00, 0x0C00, 1, "RETLW k",         "2",          ""         },  /* 0000 1100 kkkk kkkk */
    { 0xFFFE, 0x0012, 1, "RETURN s",        "2",          ""         },  /* 0000 0000 0001 001s */
    { 0xFFFF, 0x0003, 1, "SLEEP",           "1",          ""         },  /* 0000 0000 0000 0011 */
    { 0xFF00, 0x0F00, 1, "ADDLW k",         "1",          ""         },  /* 0000 1111 kkkk kkkk */
    { 0xFF00, 0x0B00, 1, "ANDLW k",         "1",          ""         },  /* 0000 1011 kkkk kkkk */
    { 0xFF00, 0x0900, 1, "IORLW k",         "1",          ""         },  /* 0000 1001 kkkk kkkk */
    { 0xFFC0, 0xEE00, 2, "LFSR f, k",       "2",          ""         },  /* 1110 1110 00ff kkkk */
    { 0xFFF0, 0x0100, 1, "MOVLB k",         "1",          ""         },  /* 0000 0001 0000 kkkk */
    { 0xFF00, 0x0E00, 1, "MOVLW k",         "1",          ""         },  /* 0000 1110 kkkk kkkk */
    { 0xFF00, 0x0D00, 1, "MULLW k",         "1",          ""         },  /* 0000 1101 kkkk kkkk */
    { 0xFF00, 0x0C00, 1, "RETLW k",         "2",          ""         },  /* 0000 1100 kkkk kkkk */
    { 0xFF00, 0x0800, 1, "SUBLW k",         "1",          ""         },  /* 0000 1000 kkkk kkkk */
    { 0xFF00, 0x0A00, 1, "XORLW k",         "1",          ""         },  /* 0000 1010 kkkk kkkk */
    { 0xFFFF, 0x0008, 1, "TBLRD*",          "2",          ""         },  /* 0000 0000 0000 1000 */
    { 0xFFFF, 0x0009, 1, "TBLRD*+",         "2",          ""         },  /* 0000 0000 0000 1001 */
    { 0xFFFF, 0x000A, 1, "TBLRD*-",         "2",          ""         },  /* 0000 0000 0000 1010 */
    { 0xFFFF, 0x000B, 1, "TBLRD+*",         "2",          ""         },  /* 0000 0000 0000 1011 */
    { 0xFFFF, 0x000C, 1, "TBLWT*",          "2",          ""         },  /* 0000 0000 0000 1100 */
    { 0xFFFF, 0x000D, 1, "TBLWT*+",         "2",          ""         },  /* 0000 0000 0000 1101 */
    { 0xFFFF, 0x000E, 1, "TBLWT*-",         "2",          ""         },  /* 0000 0000 0000 1110 */
    { 0xFFFF, 0x000F, 1, "TBLWT+*",         "2",          ""         },  /* 0000 0000 0000 1111 */
};

static const pic_manual_row pic18_xinst_manual[] = {   /* the extended instructions */
    { 0xFF00, 0xE800, 1, "ADDFSR f, k",     "1",          ""         },  /* 1110 1000 ffkk kkkk */
    { 0xFFC0, 0xE8C0, 1, "ADDULNK k",       "2",          ""         },  /* 1110 1000 11kk kkkk */
    { 0xFFFF, 0x0014, 1, "CALLW",           "2",          ""         },  /* 0000 0000 0001 0100 */
    { 0xFF80, 0xEB00, 2, "MOVSF zs, fd",    "2",          ""         },  /* 1110 1011 0zzz zzzz */
    { 0xFF80, 0xEB80, 2, "MOVSS zs, zd",    "2",          ""         },  /* 1110 1011 1zzz zzzz */
    { 0xFF00, 0xEA00, 1, "PUSHL k",         "1",          ""         },  /* 1110 1010 kkkk kkkk */
    { 0xFF00, 0xE900, 1, "SUBFSR f, k",     "1",          ""         },  /* 1110 1001 ffkk kkkk */
    { 0xFFC0, 0xE9C0, 1, "SUBULNK k",       "2",          ""         },  /* 1110 1001 11kk kkkk */
};
