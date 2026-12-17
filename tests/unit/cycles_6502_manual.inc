/*
 * cycles_6502_manual.inc - per-opcode clock-cycle counts of the 6502 family,
 * transcribed by hand from the manufacturers' data sheets, for every one of
 * the 256 opcodes, in opcode order. It is meant to be #included by a test and
 * holds data only.
 *
 * Sources:
 *   - MOS 6500 family data sheet (NMOS 6502), "Instruction Set - Op Codes,
 *     Execution Time, Memory Requirements": the "N" (cycles) and "#" (bytes)
 *     columns; footnote (1) "add 1 to N if page boundary is crossed" (marked
 *     on ADC, AND, CMP, EOR, LDA, LDX, LDY, ORA, SBC, so applied to their
 *     abs,X / abs,Y / (zp),Y forms), footnote (2) "add 1 to N if branch
 *     occurs to same page, add 2 to N if branch occurs to different page".
 *   - Rockwell R65C02/R65C102/R65C112 (R65C00 family) data sheet, Rev. 6,
 *     June 1987: the Instruction Set Op Code Matrix (page 1-11) is the source
 *     of the r65c02 column, cross-checked against the Instruction Set Summary
 *     (page 1-12). Its marks: dagger = add 1 in decimal mode, * = add 1 if a
 *     page boundary is crossed, ** = add 1 if the branch occurs to the same
 *     page, add 2 if to a different page.
 *   - WDC W65C02S data sheet: Table 4-1 (instruction times per addressing
 *     mode, notes 1-5), Table 5-2 (opcode matrix, which gives each opcode its
 *     mode) and Table 7-1 (caveats: unused opcodes, JMP indirect, decimal
 *     mode, read-modify-write absolute indexed). The W65C02S data sheet has
 *     no per-opcode cycle table, so the w65c02s column is each opcode's mode
 *     figure from Table 4-1 with its notes applied: (1) +1 on a page crossing
 *     when forming the address, and +1 for STA abs,X regardless; (2) +1 when
 *     a branch is taken; (3) +2 for read-modify-write (ASL, LSR, ROL, ROR,
 *     INC, DEC, TRB, TSB on memory, the list of the data sheet's Memory Lock
 *     section); the caveat "flags after decimal operation: one additional
 *     cycle" gives ADC/SBC their d; the caveat "read/modify/write
 *     instructions absolute indexed in same page: six cycles" together with
 *     a,x 4 (1,3) gives the RMW abs,X forms 6, +1 on a page crossing.
 *
 * Cycle strings: a base count, then suffix letters, each one more cycle:
 *   p  indexing crosses a page (base and effective address differ in the
 *      high byte), on the forms the document marks;
 *   t  a branch is taken;
 *   x  a taken branch's target is in a different page from the address of
 *      the instruction after the branch (BRA, always taken, has x alone);
 *   d  decimal mode (D set), ADC/SBC where the document says so.
 * The NMOS branch rule (+1 same page, +2 other page) and Rockwell's ** are
 * written "tx"; WDC's relative 2 (1,2) is also "2tx".
 *
 * Rules applied where the documents are silent or unclear:
 *   - NMOS undocumented opcodes (the MOS data sheet does not list them; their
 *     names are the conventional ones and the cycle figures are stated
 *     rules, not transcriptions): the read-modify-write combinations SLO,
 *     RLA, SRE, RRA, DCP, ISC take zp 5, zp,X 6, abs 6, abs,X 7, abs,Y 7,
 *     (zp,X) 8, (zp),Y 8, with no page-crossing extra; LAX is timed as LDA in
 *     the same mode (zp 3, zp,Y 4, abs 4, abs,Y 4p, (zp,X) 6, (zp),Y 5p); SAX
 *     as STA (zp 3, zp,Y 4, abs 4, (zp,X) 6); SHA abs,Y 5 and (zp),Y 6; SHX
 *     abs,Y 5; SHY abs,X 5; TAS abs,Y 5; LAS abs,Y 4p; the immediate
 *     combinations ANC, ALR, ARR, SBX, XAA, LXA and the extra SBC # at 0xEB
 *     take 2; the undocumented NOPs are timed as a read in their mode
 *     (implied 2, # 2, zp 3, zp,X 4, abs 4, abs,X 4p); the JAM opcodes (the
 *     x2 column except 0x82, 0xA2, 0xC2, 0xE2) are given 2 and 1 byte.
 *   - 65C02 unused opcodes: the W65C02S caveats say all are NOPs and give
 *     02,22,42,62,82,C2,E2: 2 bytes, 2 cycles; x3, 0B-BB, EB, FB: 1 byte,
 *     1 cycle; 44: 2 bytes, 3 cycles; 54, D4, F4: 2 bytes, 4 cycles; 5C:
 *     3 bytes, 8 cycles; DC, FC: 3 bytes, 4 cycles. The Rockwell document
 *     only says invalid opcodes are NOPs, with no bytes or cycles, so the
 *     r65c02 column uses the same W65C02S figures. The cmos_name of these
 *     rows ("NOP", "NOP #", "NOP zp", "NOP zp,X", "NOP abs") is only a label
 *     for the byte count; the documents name no addressing mode for them.
 *   - 0xCB (WAI) and 0xDB (STP) do not exist on the R65C02: its column treats
 *     them as unused 1-byte opcodes of the xB column, 1 cycle (the W65C02S
 *     caveat's figure for that column). In the w65c02s column they take 2,
 *     the implied-mode time of Table 4-1 (Table 5-2 gives both mode i); the
 *     data sheet gives no other figure for them, and the 2 counts only up to
 *     the wait or stop state.
 *   - The W65C02S data sheet times stack instructions only as "3-7"; its
 *     column uses PHA/PHP/PHX/PHY 3, PLA/PLP/PLX/PLY 4, JSR/RTS/RTI 6, BRK 7,
 *     the figures the NMOS and Rockwell tables give.
 *   - JMP abs: Table 4-1 gives only the absolute mode's 4; the w65c02s
 *     column uses 3, the figure of the NMOS and Rockwell tables (Table 4-1's
 *     own NMOS column also says 4 for absolute while the NMOS table times
 *     JMP abs 3).
 *   - BBR/BBS: the W65C02S matrix labels them mode r and gives no figure;
 *     the w65c02s column uses Rockwell's 5** ("5tx"). Rockwell's summary
 *     page lists 5 for them without the branch note; the matrix is used.
 *   - RMB/SMB: the W65C02S Memory Lock list omits them; they are timed as
 *     zp read-modify-write (3 + 2 = 5), which is also Rockwell's figure.
 *   - BRA: Rockwell's matrix gives 3* (one more on a page crossing), its
 *     summary marks BRA with the conditional-branch note instead; the matrix
 *     is used ("3x"). W65C02S: relative 2, +1 taken, +1 page = "3x".
 *   - STA abs,Y, STA (zp),Y and STZ abs,X on the W65C02S: Table 4-1's mode
 *     rows carry the page-crossing note (1) and note 1 states the fixed +1
 *     only for STA abs,X, so the rule read literally would give 4p, 5p and
 *     4p. Table 4-1 times addressing modes, not opcodes (its own NMOS column
 *     gives JMP abs 4 where the NMOS table gives 3), so a store's figure is
 *     taken from the per-opcode matrix, Rockwell's 5, 6 and 5.
 *   - Bytes: BRK is 1 byte as both tables print it; the W65C02S data sheet
 *     (note 5) adds that BRK skips a second, signature byte.
 *
 * Differences between the R65C02 and W65C02S columns for defined opcodes:
 * the RMW abs,X forms (0x1E, 0x3E, 0x5E, 0x7E, 0xDE, 0xFE: Rockwell 7,
 * WDC 6p) and 0xCB/0xDB (WAI/STP). Decimal-mode extras agree (both d on every
 * ADC/SBC). Each row carrying a difference has a comment.
 */
typedef struct m6502_manual_row {
    uint8_t     op;
    const char *nmos_name;   /* mnemonic and mode as the NMOS table prints it, or the rule's name for an undocumented opcode */
    const char *cmos_name;   /* the same for the 65C02 (both vendors decode the same opcodes) */
    uint8_t     nmos_bytes, cmos_bytes;
    const char *nmos;        /* cycles on the NMOS 6502 */
    const char *r65c02;      /* cycles on the Rockwell R65C02 */
    const char *w65c02s;     /* cycles on the WDC W65C02S */
} m6502_manual_row;

static const m6502_manual_row m6502_manual[256] = {
    { 0x00, "BRK",         "BRK",            1, 1, "7",   "7",   "7"   },  /* WDC note 5: BRK skips a signature byte (PC advances 2); tables list 1 byte */
    { 0x01, "ORA (zp,X)",  "ORA (zp,X)",     2, 2, "6",   "6",   "6"   },
    { 0x02, "JAM",         "NOP #",          1, 2, "2",   "2",   "2"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 2 bytes, 2 cycles */
    { 0x03, "SLO (zp,X)",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x04, "NOP zp",      "TSB zp",         2, 2, "3",   "5",   "5"   },  /* NMOS undocumented */
    { 0x05, "ORA zp",      "ORA zp",         2, 2, "3",   "3",   "3"   },
    { 0x06, "ASL zp",      "ASL zp",         2, 2, "5",   "5",   "5"   },
    { 0x07, "SLO zp",      "RMB0 zp",        2, 2, "5",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0x08, "PHP",         "PHP",            1, 1, "3",   "3",   "3"   },
    { 0x09, "ORA #",       "ORA #",          2, 2, "2",   "2",   "2"   },
    { 0x0A, "ASL A",       "ASL A",          1, 1, "2",   "2",   "2"   },
    { 0x0B, "ANC #",       "NOP",            2, 1, "2",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x0C, "NOP abs",     "TSB abs",        3, 3, "4",   "6",   "6"   },  /* NMOS undocumented */
    { 0x0D, "ORA abs",     "ORA abs",        3, 3, "4",   "4",   "4"   },
    { 0x0E, "ASL abs",     "ASL abs",        3, 3, "6",   "6",   "6"   },
    { 0x0F, "SLO abs",     "BBR0 zp,rel",    3, 3, "6",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0x10, "BPL rel",     "BPL rel",        2, 2, "2tx", "2tx", "2tx" },
    { 0x11, "ORA (zp),Y",  "ORA (zp),Y",     2, 2, "5p",  "5p",  "5p"  },
    { 0x12, "JAM",         "ORA (zp)",       1, 2, "2",   "5",   "5"   },  /* NMOS undocumented */
    { 0x13, "SLO (zp),Y",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x14, "NOP zp,X",    "TRB zp",         2, 2, "4",   "5",   "5"   },  /* NMOS undocumented */
    { 0x15, "ORA zp,X",    "ORA zp,X",       2, 2, "4",   "4",   "4"   },
    { 0x16, "ASL zp,X",    "ASL zp,X",       2, 2, "6",   "6",   "6"   },
    { 0x17, "SLO zp,X",    "RMB1 zp",        2, 2, "6",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0x18, "CLC",         "CLC",            1, 1, "2",   "2",   "2"   },
    { 0x19, "ORA abs,Y",   "ORA abs,Y",      3, 3, "4p",  "4p",  "4p"  },
    { 0x1A, "NOP",         "INC A",          1, 1, "2",   "2",   "2"   },  /* NMOS undocumented */
    { 0x1B, "SLO abs,Y",   "NOP",            3, 1, "7",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x1C, "NOP abs,X",   "TRB abs",        3, 3, "4p",  "6",   "6"   },  /* NMOS undocumented */
    { 0x1D, "ORA abs,X",   "ORA abs,X",      3, 3, "4p",  "4p",  "4p"  },
    { 0x1E, "ASL abs,X",   "ASL abs,X",      3, 3, "7",   "7",   "6p"  },  /* RMW abs,X: Rockwell 7; WDC Table 4-1 a,x 4 (1,3) + caveat (six cycles in same page) gives 6, +1 on a page cross */
    { 0x1F, "SLO abs,X",   "BBR1 zp,rel",    3, 3, "7",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0x20, "JSR abs",     "JSR abs",        3, 3, "6",   "6",   "6"   },
    { 0x21, "AND (zp,X)",  "AND (zp,X)",     2, 2, "6",   "6",   "6"   },
    { 0x22, "JAM",         "NOP #",          1, 2, "2",   "2",   "2"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 2 bytes, 2 cycles */
    { 0x23, "RLA (zp,X)",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x24, "BIT zp",      "BIT zp",         2, 2, "3",   "3",   "3"   },
    { 0x25, "AND zp",      "AND zp",         2, 2, "3",   "3",   "3"   },
    { 0x26, "ROL zp",      "ROL zp",         2, 2, "5",   "5",   "5"   },
    { 0x27, "RLA zp",      "RMB2 zp",        2, 2, "5",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0x28, "PLP",         "PLP",            1, 1, "4",   "4",   "4"   },
    { 0x29, "AND #",       "AND #",          2, 2, "2",   "2",   "2"   },
    { 0x2A, "ROL A",       "ROL A",          1, 1, "2",   "2",   "2"   },
    { 0x2B, "ANC #",       "NOP",            2, 1, "2",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x2C, "BIT abs",     "BIT abs",        3, 3, "4",   "4",   "4"   },
    { 0x2D, "AND abs",     "AND abs",        3, 3, "4",   "4",   "4"   },
    { 0x2E, "ROL abs",     "ROL abs",        3, 3, "6",   "6",   "6"   },
    { 0x2F, "RLA abs",     "BBR2 zp,rel",    3, 3, "6",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0x30, "BMI rel",     "BMI rel",        2, 2, "2tx", "2tx", "2tx" },
    { 0x31, "AND (zp),Y",  "AND (zp),Y",     2, 2, "5p",  "5p",  "5p"  },
    { 0x32, "JAM",         "AND (zp)",       1, 2, "2",   "5",   "5"   },  /* NMOS undocumented */
    { 0x33, "RLA (zp),Y",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x34, "NOP zp,X",    "BIT zp,X",       2, 2, "4",   "4",   "4"   },  /* NMOS undocumented */
    { 0x35, "AND zp,X",    "AND zp,X",       2, 2, "4",   "4",   "4"   },
    { 0x36, "ROL zp,X",    "ROL zp,X",       2, 2, "6",   "6",   "6"   },
    { 0x37, "RLA zp,X",    "RMB3 zp",        2, 2, "6",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0x38, "SEC",         "SEC",            1, 1, "2",   "2",   "2"   },
    { 0x39, "AND abs,Y",   "AND abs,Y",      3, 3, "4p",  "4p",  "4p"  },
    { 0x3A, "NOP",         "DEC A",          1, 1, "2",   "2",   "2"   },  /* NMOS undocumented */
    { 0x3B, "RLA abs,Y",   "NOP",            3, 1, "7",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x3C, "NOP abs,X",   "BIT abs,X",      3, 3, "4p",  "4p",  "4p"  },  /* NMOS undocumented */
    { 0x3D, "AND abs,X",   "AND abs,X",      3, 3, "4p",  "4p",  "4p"  },
    { 0x3E, "ROL abs,X",   "ROL abs,X",      3, 3, "7",   "7",   "6p"  },  /* RMW abs,X: Rockwell 7; WDC Table 4-1 a,x 4 (1,3) + caveat (six cycles in same page) gives 6, +1 on a page cross */
    { 0x3F, "RLA abs,X",   "BBR3 zp,rel",    3, 3, "7",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0x40, "RTI",         "RTI",            1, 1, "6",   "6",   "6"   },
    { 0x41, "EOR (zp,X)",  "EOR (zp,X)",     2, 2, "6",   "6",   "6"   },
    { 0x42, "JAM",         "NOP #",          1, 2, "2",   "2",   "2"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 2 bytes, 2 cycles */
    { 0x43, "SRE (zp,X)",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x44, "NOP zp",      "NOP zp",         2, 2, "3",   "3",   "3"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 2 bytes, 3 cycles */
    { 0x45, "EOR zp",      "EOR zp",         2, 2, "3",   "3",   "3"   },
    { 0x46, "LSR zp",      "LSR zp",         2, 2, "5",   "5",   "5"   },
    { 0x47, "SRE zp",      "RMB4 zp",        2, 2, "5",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0x48, "PHA",         "PHA",            1, 1, "3",   "3",   "3"   },
    { 0x49, "EOR #",       "EOR #",          2, 2, "2",   "2",   "2"   },
    { 0x4A, "LSR A",       "LSR A",          1, 1, "2",   "2",   "2"   },
    { 0x4B, "ALR #",       "NOP",            2, 1, "2",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x4C, "JMP abs",     "JMP abs",        3, 3, "3",   "3",   "3"   },  /* WDC: Table 4-1 gives only the absolute mode's 4; JMP abs 3 as in the NMOS and Rockwell tables */
    { 0x4D, "EOR abs",     "EOR abs",        3, 3, "4",   "4",   "4"   },
    { 0x4E, "LSR abs",     "LSR abs",        3, 3, "6",   "6",   "6"   },
    { 0x4F, "SRE abs",     "BBR4 zp,rel",    3, 3, "6",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0x50, "BVC rel",     "BVC rel",        2, 2, "2tx", "2tx", "2tx" },
    { 0x51, "EOR (zp),Y",  "EOR (zp),Y",     2, 2, "5p",  "5p",  "5p"  },
    { 0x52, "JAM",         "EOR (zp)",       1, 2, "2",   "5",   "5"   },  /* NMOS undocumented */
    { 0x53, "SRE (zp),Y",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x54, "NOP zp,X",    "NOP zp,X",       2, 2, "4",   "4",   "4"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 2 bytes, 4 cycles */
    { 0x55, "EOR zp,X",    "EOR zp,X",       2, 2, "4",   "4",   "4"   },
    { 0x56, "LSR zp,X",    "LSR zp,X",       2, 2, "6",   "6",   "6"   },
    { 0x57, "SRE zp,X",    "RMB5 zp",        2, 2, "6",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0x58, "CLI",         "CLI",            1, 1, "2",   "2",   "2"   },
    { 0x59, "EOR abs,Y",   "EOR abs,Y",      3, 3, "4p",  "4p",  "4p"  },
    { 0x5A, "NOP",         "PHY",            1, 1, "2",   "3",   "3"   },  /* NMOS undocumented */
    { 0x5B, "SRE abs,Y",   "NOP",            3, 1, "7",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x5C, "NOP abs,X",   "NOP abs",        3, 3, "4p",  "8",   "8"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 3 bytes, 8 cycles */
    { 0x5D, "EOR abs,X",   "EOR abs,X",      3, 3, "4p",  "4p",  "4p"  },
    { 0x5E, "LSR abs,X",   "LSR abs,X",      3, 3, "7",   "7",   "6p"  },  /* RMW abs,X: Rockwell 7; WDC Table 4-1 a,x 4 (1,3) + caveat (six cycles in same page) gives 6, +1 on a page cross */
    { 0x5F, "SRE abs,X",   "BBR5 zp,rel",    3, 3, "7",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0x60, "RTS",         "RTS",            1, 1, "6",   "6",   "6"   },
    { 0x61, "ADC (zp,X)",  "ADC (zp,X)",     2, 2, "6",   "6d",  "6d"  },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0x62, "JAM",         "NOP #",          1, 2, "2",   "2",   "2"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 2 bytes, 2 cycles */
    { 0x63, "RRA (zp,X)",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x64, "NOP zp",      "STZ zp",         2, 2, "3",   "3",   "3"   },  /* NMOS undocumented */
    { 0x65, "ADC zp",      "ADC zp",         2, 2, "3",   "3d",  "3d"  },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0x66, "ROR zp",      "ROR zp",         2, 2, "5",   "5",   "5"   },
    { 0x67, "RRA zp",      "RMB6 zp",        2, 2, "5",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0x68, "PLA",         "PLA",            1, 1, "4",   "4",   "4"   },
    { 0x69, "ADC #",       "ADC #",          2, 2, "2",   "2d",  "2d"  },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0x6A, "ROR A",       "ROR A",          1, 1, "2",   "2",   "2"   },
    { 0x6B, "ARR #",       "NOP",            2, 1, "2",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x6C, "JMP (abs)",   "JMP (abs)",      3, 3, "5",   "6",   "6"   },  /* NMOS 5; 65C02 6 (page address increments, one additional cycle) */
    { 0x6D, "ADC abs",     "ADC abs",        3, 3, "4",   "4d",  "4d"  },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0x6E, "ROR abs",     "ROR abs",        3, 3, "6",   "6",   "6"   },
    { 0x6F, "RRA abs",     "BBR6 zp,rel",    3, 3, "6",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0x70, "BVS rel",     "BVS rel",        2, 2, "2tx", "2tx", "2tx" },
    { 0x71, "ADC (zp),Y",  "ADC (zp),Y",     2, 2, "5p",  "5pd", "5pd" },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0x72, "JAM",         "ADC (zp)",       1, 2, "2",   "5d",  "5d"  },  /* NMOS undocumented */
    { 0x73, "RRA (zp),Y",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x74, "NOP zp,X",    "STZ zp,X",       2, 2, "4",   "4",   "4"   },  /* NMOS undocumented */
    { 0x75, "ADC zp,X",    "ADC zp,X",       2, 2, "4",   "4d",  "4d"  },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0x76, "ROR zp,X",    "ROR zp,X",       2, 2, "6",   "6",   "6"   },
    { 0x77, "RRA zp,X",    "RMB7 zp",        2, 2, "6",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0x78, "SEI",         "SEI",            1, 1, "2",   "2",   "2"   },
    { 0x79, "ADC abs,Y",   "ADC abs,Y",      3, 3, "4p",  "4pd", "4pd" },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0x7A, "NOP",         "PLY",            1, 1, "2",   "4",   "4"   },  /* NMOS undocumented */
    { 0x7B, "RRA abs,Y",   "NOP",            3, 1, "7",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x7C, "NOP abs,X",   "JMP (abs,X)",    3, 3, "4p",  "6",   "6"   },  /* NMOS undocumented */
    { 0x7D, "ADC abs,X",   "ADC abs,X",      3, 3, "4p",  "4pd", "4pd" },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0x7E, "ROR abs,X",   "ROR abs,X",      3, 3, "7",   "7",   "6p"  },  /* RMW abs,X: Rockwell 7; WDC Table 4-1 a,x 4 (1,3) + caveat (six cycles in same page) gives 6, +1 on a page cross */
    { 0x7F, "RRA abs,X",   "BBR7 zp,rel",    3, 3, "7",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0x80, "NOP #",       "BRA rel",        2, 2, "2",   "3x",  "3x"  },  /* Rockwell matrix 3* (+1 on page cross); its summary marks BRA with (2) instead; WDC: relative 2, +1 taken, +1 page */
    { 0x81, "STA (zp,X)",  "STA (zp,X)",     2, 2, "6",   "6",   "6"   },
    { 0x82, "NOP #",       "NOP #",          2, 2, "2",   "2",   "2"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 2 bytes, 2 cycles */
    { 0x83, "SAX (zp,X)",  "NOP",            2, 1, "6",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x84, "STY zp",      "STY zp",         2, 2, "3",   "3",   "3"   },
    { 0x85, "STA zp",      "STA zp",         2, 2, "3",   "3",   "3"   },
    { 0x86, "STX zp",      "STX zp",         2, 2, "3",   "3",   "3"   },
    { 0x87, "SAX zp",      "SMB0 zp",        2, 2, "3",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0x88, "DEY",         "DEY",            1, 1, "2",   "2",   "2"   },
    { 0x89, "NOP #",       "BIT #",          2, 2, "2",   "2",   "2"   },  /* NMOS undocumented */
    { 0x8A, "TXA",         "TXA",            1, 1, "2",   "2",   "2"   },
    { 0x8B, "XAA #",       "NOP",            2, 1, "2",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x8C, "STY abs",     "STY abs",        3, 3, "4",   "4",   "4"   },
    { 0x8D, "STA abs",     "STA abs",        3, 3, "4",   "4",   "4"   },
    { 0x8E, "STX abs",     "STX abs",        3, 3, "4",   "4",   "4"   },
    { 0x8F, "SAX abs",     "BBS0 zp,rel",    3, 3, "4",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0x90, "BCC rel",     "BCC rel",        2, 2, "2tx", "2tx", "2tx" },
    { 0x91, "STA (zp),Y",  "STA (zp),Y",     2, 2, "6",   "6",   "6"   },  /* WDC: Table 4-1 is per mode, (zp),y 5 (1); a store is timed by the per-opcode matrix, Rockwell 6 */
    { 0x92, "JAM",         "STA (zp)",       1, 2, "2",   "5",   "5"   },  /* NMOS undocumented */
    { 0x93, "SHA (zp),Y",  "NOP",            2, 1, "6",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x94, "STY zp,X",    "STY zp,X",       2, 2, "4",   "4",   "4"   },
    { 0x95, "STA zp,X",    "STA zp,X",       2, 2, "4",   "4",   "4"   },
    { 0x96, "STX zp,Y",    "STX zp,Y",       2, 2, "4",   "4",   "4"   },
    { 0x97, "SAX zp,Y",    "SMB1 zp",        2, 2, "4",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0x98, "TYA",         "TYA",            1, 1, "2",   "2",   "2"   },
    { 0x99, "STA abs,Y",   "STA abs,Y",      3, 3, "5",   "5",   "5"   },  /* WDC: Table 4-1 is per mode, a,y 4 (1); a store is timed by the per-opcode matrix, Rockwell 5 */
    { 0x9A, "TXS",         "TXS",            1, 1, "2",   "2",   "2"   },
    { 0x9B, "TAS abs,Y",   "NOP",            3, 1, "5",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0x9C, "SHY abs,X",   "STZ abs",        3, 3, "5",   "4",   "4"   },  /* NMOS undocumented */
    { 0x9D, "STA abs,X",   "STA abs,X",      3, 3, "5",   "5",   "5"   },  /* WDC note 1: +1 for STA abs,X regardless of page crossing */
    { 0x9E, "SHX abs,Y",   "STZ abs,X",      3, 3, "5",   "5",   "5"   },  /* WDC: Table 4-1 is per mode, a,x 4 (1); a store is timed by the per-opcode matrix, Rockwell 5 */
    { 0x9F, "SHA abs,Y",   "BBS1 zp,rel",    3, 3, "5",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0xA0, "LDY #",       "LDY #",          2, 2, "2",   "2",   "2"   },
    { 0xA1, "LDA (zp,X)",  "LDA (zp,X)",     2, 2, "6",   "6",   "6"   },
    { 0xA2, "LDX #",       "LDX #",          2, 2, "2",   "2",   "2"   },
    { 0xA3, "LAX (zp,X)",  "NOP",            2, 1, "6",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0xA4, "LDY zp",      "LDY zp",         2, 2, "3",   "3",   "3"   },
    { 0xA5, "LDA zp",      "LDA zp",         2, 2, "3",   "3",   "3"   },
    { 0xA6, "LDX zp",      "LDX zp",         2, 2, "3",   "3",   "3"   },
    { 0xA7, "LAX zp",      "SMB2 zp",        2, 2, "3",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0xA8, "TAY",         "TAY",            1, 1, "2",   "2",   "2"   },
    { 0xA9, "LDA #",       "LDA #",          2, 2, "2",   "2",   "2"   },
    { 0xAA, "TAX",         "TAX",            1, 1, "2",   "2",   "2"   },
    { 0xAB, "LXA #",       "NOP",            2, 1, "2",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0xAC, "LDY abs",     "LDY abs",        3, 3, "4",   "4",   "4"   },
    { 0xAD, "LDA abs",     "LDA abs",        3, 3, "4",   "4",   "4"   },
    { 0xAE, "LDX abs",     "LDX abs",        3, 3, "4",   "4",   "4"   },
    { 0xAF, "LAX abs",     "BBS2 zp,rel",    3, 3, "4",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0xB0, "BCS rel",     "BCS rel",        2, 2, "2tx", "2tx", "2tx" },
    { 0xB1, "LDA (zp),Y",  "LDA (zp),Y",     2, 2, "5p",  "5p",  "5p"  },
    { 0xB2, "JAM",         "LDA (zp)",       1, 2, "2",   "5",   "5"   },  /* NMOS undocumented */
    { 0xB3, "LAX (zp),Y",  "NOP",            2, 1, "5p",  "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0xB4, "LDY zp,X",    "LDY zp,X",       2, 2, "4",   "4",   "4"   },
    { 0xB5, "LDA zp,X",    "LDA zp,X",       2, 2, "4",   "4",   "4"   },
    { 0xB6, "LDX zp,Y",    "LDX zp,Y",       2, 2, "4",   "4",   "4"   },
    { 0xB7, "LAX zp,Y",    "SMB3 zp",        2, 2, "4",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0xB8, "CLV",         "CLV",            1, 1, "2",   "2",   "2"   },
    { 0xB9, "LDA abs,Y",   "LDA abs,Y",      3, 3, "4p",  "4p",  "4p"  },
    { 0xBA, "TSX",         "TSX",            1, 1, "2",   "2",   "2"   },
    { 0xBB, "LAS abs,Y",   "NOP",            3, 1, "4p",  "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0xBC, "LDY abs,X",   "LDY abs,X",      3, 3, "4p",  "4p",  "4p"  },
    { 0xBD, "LDA abs,X",   "LDA abs,X",      3, 3, "4p",  "4p",  "4p"  },
    { 0xBE, "LDX abs,Y",   "LDX abs,Y",      3, 3, "4p",  "4p",  "4p"  },
    { 0xBF, "LAX abs,Y",   "BBS3 zp,rel",    3, 3, "4p",  "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0xC0, "CPY #",       "CPY #",          2, 2, "2",   "2",   "2"   },
    { 0xC1, "CMP (zp,X)",  "CMP (zp,X)",     2, 2, "6",   "6",   "6"   },
    { 0xC2, "NOP #",       "NOP #",          2, 2, "2",   "2",   "2"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 2 bytes, 2 cycles */
    { 0xC3, "DCP (zp,X)",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0xC4, "CPY zp",      "CPY zp",         2, 2, "3",   "3",   "3"   },
    { 0xC5, "CMP zp",      "CMP zp",         2, 2, "3",   "3",   "3"   },
    { 0xC6, "DEC zp",      "DEC zp",         2, 2, "5",   "5",   "5"   },
    { 0xC7, "DCP zp",      "SMB4 zp",        2, 2, "5",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0xC8, "INY",         "INY",            1, 1, "2",   "2",   "2"   },
    { 0xC9, "CMP #",       "CMP #",          2, 2, "2",   "2",   "2"   },
    { 0xCA, "DEX",         "DEX",            1, 1, "2",   "2",   "2"   },
    { 0xCB, "SBX #",       "WAI",            2, 1, "2",   "1",   "2"   },  /* R65C02 has no WAI: unused 1-byte opcode of the xB column (1 cycle, WDC caveat figure); WDC: implied 2 (Table 4-1), then waits for an interrupt */
    { 0xCC, "CPY abs",     "CPY abs",        3, 3, "4",   "4",   "4"   },
    { 0xCD, "CMP abs",     "CMP abs",        3, 3, "4",   "4",   "4"   },
    { 0xCE, "DEC abs",     "DEC abs",        3, 3, "6",   "6",   "6"   },
    { 0xCF, "DCP abs",     "BBS4 zp,rel",    3, 3, "6",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0xD0, "BNE rel",     "BNE rel",        2, 2, "2tx", "2tx", "2tx" },
    { 0xD1, "CMP (zp),Y",  "CMP (zp),Y",     2, 2, "5p",  "5p",  "5p"  },
    { 0xD2, "JAM",         "CMP (zp)",       1, 2, "2",   "5",   "5"   },  /* NMOS undocumented */
    { 0xD3, "DCP (zp),Y",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0xD4, "NOP zp,X",    "NOP zp,X",       2, 2, "4",   "4",   "4"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 2 bytes, 4 cycles */
    { 0xD5, "CMP zp,X",    "CMP zp,X",       2, 2, "4",   "4",   "4"   },
    { 0xD6, "DEC zp,X",    "DEC zp,X",       2, 2, "6",   "6",   "6"   },
    { 0xD7, "DCP zp,X",    "SMB5 zp",        2, 2, "6",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0xD8, "CLD",         "CLD",            1, 1, "2",   "2",   "2"   },
    { 0xD9, "CMP abs,Y",   "CMP abs,Y",      3, 3, "4p",  "4p",  "4p"  },
    { 0xDA, "NOP",         "PHX",            1, 1, "2",   "3",   "3"   },  /* NMOS undocumented */
    { 0xDB, "DCP abs,Y",   "STP",            3, 1, "7",   "1",   "2"   },  /* R65C02 has no STP: unused 1-byte opcode of the xB column (1 cycle, WDC caveat figure); WDC: implied 2 (Table 4-1), then stops until reset */
    { 0xDC, "NOP abs,X",   "NOP abs",        3, 3, "4p",  "4",   "4"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 3 bytes, 4 cycles */
    { 0xDD, "CMP abs,X",   "CMP abs,X",      3, 3, "4p",  "4p",  "4p"  },
    { 0xDE, "DEC abs,X",   "DEC abs,X",      3, 3, "7",   "7",   "6p"  },  /* RMW abs,X: Rockwell 7; WDC Table 4-1 a,x 4 (1,3) + caveat (six cycles in same page) gives 6, +1 on a page cross */
    { 0xDF, "DCP abs,X",   "BBS5 zp,rel",    3, 3, "7",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0xE0, "CPX #",       "CPX #",          2, 2, "2",   "2",   "2"   },
    { 0xE1, "SBC (zp,X)",  "SBC (zp,X)",     2, 2, "6",   "6d",  "6d"  },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0xE2, "NOP #",       "NOP #",          2, 2, "2",   "2",   "2"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 2 bytes, 2 cycles */
    { 0xE3, "ISC (zp,X)",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0xE4, "CPX zp",      "CPX zp",         2, 2, "3",   "3",   "3"   },
    { 0xE5, "SBC zp",      "SBC zp",         2, 2, "3",   "3d",  "3d"  },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0xE6, "INC zp",      "INC zp",         2, 2, "5",   "5",   "5"   },
    { 0xE7, "ISC zp",      "SMB6 zp",        2, 2, "5",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0xE8, "INX",         "INX",            1, 1, "2",   "2",   "2"   },
    { 0xE9, "SBC #",       "SBC #",          2, 2, "2",   "2d",  "2d"  },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0xEA, "NOP",         "NOP",            1, 1, "2",   "2",   "2"   },
    { 0xEB, "SBC #",       "NOP",            2, 1, "2",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0xEC, "CPX abs",     "CPX abs",        3, 3, "4",   "4",   "4"   },
    { 0xED, "SBC abs",     "SBC abs",        3, 3, "4",   "4d",  "4d"  },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0xEE, "INC abs",     "INC abs",        3, 3, "6",   "6",   "6"   },
    { 0xEF, "ISC abs",     "BBS6 zp,rel",    3, 3, "6",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
    { 0xF0, "BEQ rel",     "BEQ rel",        2, 2, "2tx", "2tx", "2tx" },
    { 0xF1, "SBC (zp),Y",  "SBC (zp),Y",     2, 2, "5p",  "5pd", "5pd" },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0xF2, "JAM",         "SBC (zp)",       1, 2, "2",   "5d",  "5d"  },  /* NMOS undocumented */
    { 0xF3, "ISC (zp),Y",  "NOP",            2, 1, "8",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0xF4, "NOP zp,X",    "NOP zp,X",       2, 2, "4",   "4",   "4"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 2 bytes, 4 cycles */
    { 0xF5, "SBC zp,X",    "SBC zp,X",       2, 2, "4",   "4d",  "4d"  },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0xF6, "INC zp,X",    "INC zp,X",       2, 2, "6",   "6",   "6"   },
    { 0xF7, "ISC zp,X",    "SMB7 zp",        2, 2, "6",   "5",   "5"   },  /* WDC: zp 3 + RMW 2 (rule chosen; WDC's MLB list omits RMB/SMB) */
    { 0xF8, "SED",         "SED",            1, 1, "2",   "2",   "2"   },
    { 0xF9, "SBC abs,Y",   "SBC abs,Y",      3, 3, "4p",  "4pd", "4pd" },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0xFA, "NOP",         "PLX",            1, 1, "2",   "4",   "4"   },  /* NMOS undocumented */
    { 0xFB, "ISC abs,Y",   "NOP",            3, 1, "7",   "1",   "1"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 1 byte, 1 cycle */
    { 0xFC, "NOP abs,X",   "NOP abs",        3, 3, "4p",  "4",   "4"   },  /* NMOS undocumented; 65C02 unused: WDC caveat 3 bytes, 4 cycles */
    { 0xFD, "SBC abs,X",   "SBC abs,X",      3, 3, "4p",  "4pd", "4pd" },  /* 65C02: +1 in decimal mode (Rockwell dagger; WDC caveat: one additional cycle) */
    { 0xFE, "INC abs,X",   "INC abs,X",      3, 3, "7",   "7",   "6p"  },  /* RMW abs,X: Rockwell 7; WDC Table 4-1 a,x 4 (1,3) + caveat (six cycles in same page) gives 6, +1 on a page cross */
    { 0xFF, "ISC abs,X",   "BBS7 zp,rel",    3, 3, "7",   "5tx", "5tx" },  /* Rockwell matrix 5** (+1 taken same page, +2 other page; its summary shows 5 with no note); WDC gives no figure (mode r): Rockwell figure used */
};
