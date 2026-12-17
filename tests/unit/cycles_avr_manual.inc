/*
 * cycles_avr_manual.inc - test_cycles_avr's transcription, included by it alone.
 *
 * Source: Microchip "AVR Instruction Set Manual", DS40002198B, chapter 6: each
 * instruction page's opcode bit pattern(s) and its "Table 6-N. Cycles", rows
 * AVRe, AVRxm, AVRxt, AVRrc.  Chapter 5's summary tables were used as a
 * cross-check only.  Clocks are copied as printed, footnote marks dropped and
 * spaces removed.  Conventions:
 *  - one row per syntax form with its own opcode pattern; aliases of another
 *    opcode (BRxx, SEx/CLx, LSL, ROL, CLR, TST, SBR, CBR, SER) are left out,
 *    their base instruction (BRBS/BRBC, BSET/BCLR, ADD, ADC, EOR, AND, ORI,
 *    ANDI, LDI) stands for them;
 *  - register and constant fields are free bits (0 in mask); overlapping rows
 *    (LD Rd,Y vs LDD Rd,Y+q ...) are resolved by the most 1 bits in mask;
 *  - tables with condition columns i/ii(/iii) (branches, skips, DES) are
 *    joined with '/' in column order, e.g. "1/2/3";
 *  - [..][0] is the 16-bit (printed "9/16-bit") PC figure, [..][1] the 22-bit
 *    PC figure; one figure for both widths is repeated; NULL is N/A or a form
 *    that does not exist on that PC width;
 *  - the 32-bit LDS/STS rows are NULL for AVRrc; AVRrc's 16-bit LDS/STS are
 *    their own rows, NULL for the other cores.  Those AVRrc rows overlap
 *    LDD/STD with equal mask weight; the two never share a core.
 */
typedef struct avr_manual_form {
    uint16_t    mask, match;   /* first opcode word w is this form when (w & mask) == match */
    uint8_t     words;         /* 1 or 2 */
    const char *name;          /* mnemonic and operands as the manual prints the form, e.g. "LD Rd, X+" */
    const char *clk[4][2];     /* [AVRe, AVRxm, AVRxt, AVRrc][16-bit PC, 22-bit PC]: the Cycles
                                * entry exactly as printed, footnote marks dropped, spaces removed
                                * ("1", "1/2/3", "2/3", "3"); NULL where the manual prints N/A or the
                                * form does not exist on that PC width; where the manual gives one
                                * figure for both PC widths, the same string in both */
} avr_manual_form;

static const avr_manual_form avr_manual[] = {
    { 0xFC00, 0x1C00, 1, "ADC Rd,Rr",           { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0001 11rd dddd rrrr */
    { 0xFC00, 0x0C00, 1, "ADD Rd,Rr",           { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0000 11rd dddd rrrr */
    { 0xFF00, 0x9600, 1, "ADIW Rd,K",           { {"2", "2"}, {"2", "2"}, {"2", "2"}, {NULL, NULL} } },   /* 1001 0110 KKdd KKKK */
    { 0xFC00, 0x2000, 1, "AND Rd,Rr",           { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0010 00rd dddd rrrr */
    { 0xF000, 0x7000, 1, "ANDI Rd,K",           { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0111 KKKK dddd KKKK */
    { 0xFE0F, 0x9405, 1, "ASR Rd",              { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 010d dddd 0101 */
    { 0xFF8F, 0x9488, 1, "BCLR s",              { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 0100 1sss 1000 */
    { 0xFE08, 0xF800, 1, "BLD Rd,b",            { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1111 100d dddd 0bbb */
    { 0xFC00, 0xF400, 1, "BRBC s,k",            { {"1/2", "1/2"}, {"1/2", "1/2"}, {"1/2", "1/2"}, {"1/2", "1/2"} } },   /* 1111 01kk kkkk ksss */
    { 0xFC00, 0xF000, 1, "BRBS s,k",            { {"1/2", "1/2"}, {"1/2", "1/2"}, {"1/2", "1/2"}, {"1/2", "1/2"} } },   /* 1111 00kk kkkk ksss */
    { 0xFFFF, 0x9598, 1, "BREAK",               { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 0101 1001 1000 */
    { 0xFF8F, 0x9408, 1, "BSET s",              { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 0100 0sss 1000 */
    { 0xFE08, 0xFA00, 1, "BST Rd,b",            { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1111 101d dddd 0bbb */
    { 0xFE0E, 0x940E, 2, "CALL k",              { {"4", "5"}, {"3", "4"}, {"3", "4"}, {NULL, NULL} } },   /* 1001 010k kkkk 111k */
    { 0xFF00, 0x9800, 1, "CBI A,b",             { {"2", "2"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 1000 AAAA Abbb */
    { 0xFE0F, 0x9400, 1, "COM Rd",              { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 010d dddd 0000 */
    { 0xFC00, 0x1400, 1, "CP Rd,Rr",            { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0001 01rd dddd rrrr */
    { 0xFC00, 0x0400, 1, "CPC Rd,Rr",           { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0000 01rd dddd rrrr */
    { 0xF000, 0x3000, 1, "CPI Rd,K",            { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0011 KKKK dddd KKKK */
    { 0xFC00, 0x1000, 1, "CPSE Rd,Rr",          { {"1/2/3", "1/2/3"}, {"1/2/3", "1/2/3"}, {"1/2/3", "1/2/3"}, {"1/2", "1/2"} } },   /* 0001 00rd dddd rrrr */
        /* ^ AVRrc: page prints 1 | 2 | N/A (no two-word skip on AVRrc); summary prints 1/2 */
    { 0xFE0F, 0x940A, 1, "DEC Rd",              { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 010d dddd 1010 */
    { 0xFF0F, 0x940B, 1, "DES K",               { {NULL, NULL}, {"1/2", "1/2"}, {NULL, NULL}, {NULL, NULL} } },   /* 1001 0100 KKKK 1011 */
    { 0xFFFF, 0x9519, 1, "EICALL",              { {NULL, "4"}, {NULL, "3"}, {NULL, "3"}, {NULL, NULL} } },   /* 1001 0101 0001 1001 */
        /* ^ page prints one column; its note: only on devices with a 22-bit PC */
    { 0xFFFF, 0x9419, 1, "EIJMP",               { {NULL, "2"}, {NULL, "2"}, {NULL, "2"}, {NULL, NULL} } },   /* 1001 0100 0001 1001 */
        /* ^ page prints one column and no 22-bit-only note; placed as 22-bit only */
    { 0xFFFF, 0x95D8, 1, "ELPM",                { {"3", "3"}, {"3", "3"}, {"3", "3"}, {NULL, NULL} } },   /* 1001 0101 1101 1000 */
    { 0xFE0F, 0x9006, 1, "ELPM Rd, Z",          { {"3", "3"}, {"3", "3"}, {"3", "3"}, {NULL, NULL} } },   /* 1001 000d dddd 0110 */
    { 0xFE0F, 0x9007, 1, "ELPM Rd, Z+",         { {"3", "3"}, {"3", "3"}, {"3", "3"}, {NULL, NULL} } },   /* 1001 000d dddd 0111 */
    { 0xFC00, 0x2400, 1, "EOR Rd,Rr",           { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0010 01rd dddd rrrr */
    { 0xFF88, 0x0308, 1, "FMUL Rd,Rr",          { {"2", "2"}, {"2", "2"}, {"2", "2"}, {NULL, NULL} } },   /* 0000 0011 0ddd 1rrr */
    { 0xFF88, 0x0380, 1, "FMULS Rd,Rr",         { {"2", "2"}, {"2", "2"}, {"2", "2"}, {NULL, NULL} } },   /* 0000 0011 1ddd 0rrr */
    { 0xFF88, 0x0388, 1, "FMULSU Rd,Rr",        { {"2", "2"}, {"2", "2"}, {"2", "2"}, {NULL, NULL} } },   /* 0000 0011 1ddd 1rrr */
    { 0xFFFF, 0x9509, 1, "ICALL",               { {"3", "4"}, {"2", "3"}, {"2", "3"}, {"3", NULL} } },   /* 1001 0101 0000 1001 */
        /* ^ 16-bit column headed "9/16-bit PC" */
    { 0xFFFF, 0x9409, 1, "IJMP",                { {"2", "2"}, {"2", "2"}, {"2", "2"}, {"2", "2"} } },   /* 1001 0100 0000 1001 */
    { 0xF800, 0xB000, 1, "IN Rd,A",             { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1011 0AAd dddd AAAA */
    { 0xFE0F, 0x9403, 1, "INC Rd",              { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 010d dddd 0011 */
    { 0xFE0E, 0x940C, 2, "JMP k",               { {"3", "3"}, {"3", "3"}, {"3", "3"}, {NULL, NULL} } },   /* 1001 010k kkkk 110k */
    { 0xFE0F, 0x9206, 1, "LAC Z,Rd",            { {NULL, NULL}, {"2", "2"}, {NULL, NULL}, {NULL, NULL} } },   /* 1001 001r rrrr 0110 */
    { 0xFE0F, 0x9205, 1, "LAS Z,Rd",            { {NULL, NULL}, {"2", "2"}, {NULL, NULL}, {NULL, NULL} } },   /* 1001 001r rrrr 0101 */
    { 0xFE0F, 0x9207, 1, "LAT Z,Rd",            { {NULL, NULL}, {"2", "2"}, {NULL, NULL}, {NULL, NULL} } },   /* 1001 001r rrrr 0111 */
    { 0xFE0F, 0x900C, 1, "LD Rd, X",            { {"2", "2"}, {"2", "2"}, {"2", "2"}, {"1/2", "1/2"} } },   /* 1001 000d dddd 1100 */
    { 0xFE0F, 0x900D, 1, "LD Rd, X+",           { {"2", "2"}, {"2", "2"}, {"2", "2"}, {"2/3", "2/3"} } },   /* 1001 000d dddd 1101 */
    { 0xFE0F, 0x900E, 1, "LD Rd, -X",           { {"2", "2"}, {"3", "3"}, {"2", "2"}, {"2/3", "2/3"} } },   /* 1001 000d dddd 1110 */
    { 0xFE0F, 0x8008, 1, "LD Rd, Y",            { {"2", "2"}, {"2", "2"}, {"2", "2"}, {"1/2", "1/2"} } },   /* 1000 000d dddd 1000 */
    { 0xFE0F, 0x9009, 1, "LD Rd, Y+",           { {"2", "2"}, {"2", "2"}, {"2", "2"}, {"2/3", "2/3"} } },   /* 1001 000d dddd 1001 */
    { 0xFE0F, 0x900A, 1, "LD Rd, -Y",           { {"2", "2"}, {"3", "3"}, {"2", "2"}, {"2/3", "2/3"} } },   /* 1001 000d dddd 1010 */
    { 0xD208, 0x8008, 1, "LDD Rd, Y+q",         { {"2", "2"}, {"3", "3"}, {"2", "2"}, {NULL, NULL} } },   /* 10q0 qq0d dddd 1qqq */
    { 0xFE0F, 0x8000, 1, "LD Rd, Z",            { {"2", "2"}, {"2", "2"}, {"2", "2"}, {"1/2", "1/2"} } },   /* 1000 000d dddd 0000 */
    { 0xFE0F, 0x9001, 1, "LD Rd, Z+",           { {"2", "2"}, {"2", "2"}, {"2", "2"}, {"2/3", "2/3"} } },   /* 1001 000d dddd 0001 */
    { 0xFE0F, 0x9002, 1, "LD Rd, -Z",           { {"2", "2"}, {"3", "3"}, {"2", "2"}, {"2/3", "2/3"} } },   /* 1001 000d dddd 0010 */
    { 0xD208, 0x8000, 1, "LDD Rd, Z+q",         { {"2", "2"}, {"3", "3"}, {"2", "2"}, {NULL, NULL} } },   /* 10q0 qq0d dddd 0qqq */
    { 0xF000, 0xE000, 1, "LDI Rd,K",            { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1110 KKKK dddd KKKK */
    { 0xFE0F, 0x9000, 2, "LDS Rd,k",            { {"2", "2"}, {"3", "3"}, {"3", "3"}, {NULL, NULL} } },   /* 1001 000d dddd 0000 */
        /* ^ summary row prints AVRrc 2: that figure belongs to the AVRrc form below */
    { 0xF800, 0xA000, 1, "LDS Rd,k (AVRrc)",    { {NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {"2", "2"} } },   /* 1010 0kkk dddd kkkk */
    { 0xFFFF, 0x95C8, 1, "LPM",                 { {"3", "3"}, {"3", "3"}, {"3", "3"}, {NULL, NULL} } },   /* 1001 0101 1100 1000 */
    { 0xFE0F, 0x9004, 1, "LPM Rd, Z",           { {"3", "3"}, {"3", "3"}, {"3", "3"}, {NULL, NULL} } },   /* 1001 000d dddd 0100 */
    { 0xFE0F, 0x9005, 1, "LPM Rd, Z+",          { {"3", "3"}, {"3", "3"}, {"3", "3"}, {NULL, NULL} } },   /* 1001 000d dddd 0101 */
    { 0xFE0F, 0x9406, 1, "LSR Rd",              { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 010d dddd 0110 */
    { 0xFC00, 0x2C00, 1, "MOV Rd,Rr",           { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0010 11rd dddd rrrr */
    { 0xFF00, 0x0100, 1, "MOVW Rd,Rr",          { {"1", "1"}, {"1", "1"}, {"1", "1"}, {NULL, NULL} } },   /* 0000 0001 dddd rrrr */
    { 0xFC00, 0x9C00, 1, "MUL Rd,Rr",           { {"2", "2"}, {"2", "2"}, {"2", "2"}, {NULL, NULL} } },   /* 1001 11rd dddd rrrr */
    { 0xFF00, 0x0200, 1, "MULS Rd,Rr",          { {"2", "2"}, {"2", "2"}, {"2", "2"}, {NULL, NULL} } },   /* 0000 0010 dddd rrrr */
    { 0xFF88, 0x0300, 1, "MULSU Rd,Rr",         { {"2", "2"}, {"2", "2"}, {"2", "2"}, {NULL, NULL} } },   /* 0000 0011 0ddd 0rrr */
    { 0xFE0F, 0x9401, 1, "NEG Rd",              { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 010d dddd 0001 */
    { 0xFFFF, 0x0000, 1, "NOP",                 { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0000 0000 0000 0000 */
    { 0xFC00, 0x2800, 1, "OR Rd,Rr",            { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0010 10rd dddd rrrr */
    { 0xF000, 0x6000, 1, "ORI Rd,K",            { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0110 KKKK dddd KKKK */
    { 0xF800, 0xB800, 1, "OUT A,Rr",            { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1011 1AAr rrrr AAAA */
    { 0xFE0F, 0x900F, 1, "POP Rd",              { {"2", "2"}, {"2", "2"}, {"2", "2"}, {"3", "3"} } },   /* 1001 000d dddd 1111 */
    { 0xFE0F, 0x920F, 1, "PUSH Rr",             { {"2", "2"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 001d dddd 1111 */
    { 0xF000, 0xD000, 1, "RCALL k",             { {"3", "4"}, {"2", "3"}, {"2", "3"}, {"3", NULL} } },   /* 1101 kkkk kkkk kkkk */
        /* ^ 16-bit column headed "9/16-bit PC" */
    { 0xFFFF, 0x9508, 1, "RET",                 { {"4", "5"}, {"4", "5"}, {"4", "5"}, {"6", NULL} } },   /* 1001 0101 0000 1000 */
        /* ^ 16-bit column headed "9/16-bit PC" */
    { 0xFFFF, 0x9518, 1, "RETI",                { {"4", "5"}, {"4", "5"}, {"4", "5"}, {"6", NULL} } },   /* 1001 0101 0001 1000 */
        /* ^ 16-bit column headed "9/16-bit PC" */
    { 0xF000, 0xC000, 1, "RJMP k",              { {"2", "2"}, {"2", "2"}, {"2", "2"}, {"2", "2"} } },   /* 1100 kkkk kkkk kkkk */
    { 0xFE0F, 0x9407, 1, "ROR Rd",              { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 010d dddd 0111 */
    { 0xFC00, 0x0800, 1, "SBC Rd,Rr",           { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0000 10rd dddd rrrr */
    { 0xF000, 0x4000, 1, "SBCI Rd,K",           { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0100 KKKK dddd KKKK */
    { 0xFF00, 0x9A00, 1, "SBI A,b",             { {"2", "2"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 1010 AAAA Abbb */
    { 0xFF00, 0x9900, 1, "SBIC A,b",            { {"1/2/3", "1/2/3"}, {"2/3/4", "2/3/4"}, {"1/2/3", "1/2/3"}, {"1/2", "1/2"} } },   /* 1001 1001 AAAA Abbb */
        /* ^ AVRrc: page prints 1 | 2 | N/A; summary prints 1/2 */
    { 0xFF00, 0x9B00, 1, "SBIS A,b",            { {"1/2/3", "1/2/3"}, {"2/3/4", "2/3/4"}, {"1/2/3", "1/2/3"}, {"1/2", "1/2"} } },   /* 1001 1011 AAAA Abbb */
        /* ^ AVRrc: page prints 1 | 2 | N/A; summary prints 1/2 */
    { 0xFF00, 0x9700, 1, "SBIW Rd,K",           { {"2", "2"}, {"2", "2"}, {"2", "2"}, {NULL, NULL} } },   /* 1001 0111 KKdd KKKK */
    { 0xFE08, 0xFC00, 1, "SBRC Rr,b",           { {"1/2/3", "1/2/3"}, {"1/2/3", "1/2/3"}, {"1/2/3", "1/2/3"}, {"1/2", "1/2"} } },   /* 1111 110r rrrr 0bbb */
        /* ^ AVRrc: page prints 1 | 2 | N/A; summary prints 1/2 */
    { 0xFE08, 0xFE00, 1, "SBRS Rr,b",           { {"1/2/3", "1/2/3"}, {"1/2/3", "1/2/3"}, {"1/2/3", "1/2/3"}, {"1/2", "1/2"} } },   /* 1111 111r rrrr 0bbb */
        /* ^ AVRrc: page prints 1 | 2 | N/A; summary prints 1/2 */
    { 0xFFFF, 0x9588, 1, "SLEEP",               { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 0101 1000 1000 */
    { 0xFFFF, 0x95E8, 1, "SPM",                 { {"-", "-"}, {"-", "-"}, {"-", "-"}, {NULL, NULL} } },   /* 1001 0101 1110 1000 */
        /* ^ AVRe from 6.112, AVRxm/AVRxt from 6.113 (same opcode) */
    { 0xFFFF, 0x95F8, 1, "SPM Z+",              { {NULL, NULL}, {"-", "-"}, {"-", "-"}, {NULL, NULL} } },   /* 1001 0101 1111 1000 */
    { 0xFE0F, 0x920C, 1, "ST X, Rr",            { {"2", "2"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 001r rrrr 1100 */
    { 0xFE0F, 0x920D, 1, "ST X+, Rr",           { {"2", "2"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 001r rrrr 1101 */
    { 0xFE0F, 0x920E, 1, "ST -X, Rr",           { {"2", "2"}, {"2", "2"}, {"1", "1"}, {"2", "2"} } },   /* 1001 001r rrrr 1110 */
    { 0xFE0F, 0x8208, 1, "ST Y, Rr",            { {"2", "2"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1000 001r rrrr 1000 */
    { 0xFE0F, 0x9209, 1, "ST Y+, Rr",           { {"2", "2"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 001r rrrr 1001 */
    { 0xFE0F, 0x920A, 1, "ST -Y, Rr",           { {"2", "2"}, {"2", "2"}, {"1", "1"}, {"2", "2"} } },   /* 1001 001r rrrr 1010 */
    { 0xD208, 0x8208, 1, "STD Y+q, Rr",         { {"2", "2"}, {"2", "2"}, {"1", "1"}, {NULL, NULL} } },   /* 10q0 qq1r rrrr 1qqq */
    { 0xFE0F, 0x8200, 1, "ST Z, Rr",            { {"2", "2"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1000 001r rrrr 0000 */
    { 0xFE0F, 0x9201, 1, "ST Z+, Rr",           { {"2", "2"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 001r rrrr 0001 */
    { 0xFE0F, 0x9202, 1, "ST -Z, Rr",           { {"2", "2"}, {"2", "2"}, {"1", "1"}, {"2", "2"} } },   /* 1001 001r rrrr 0010 */
    { 0xD208, 0x8200, 1, "STD Z+q, Rr",         { {"2", "2"}, {"2", "2"}, {"1", "1"}, {NULL, NULL} } },   /* 10q0 qq1r rrrr 0qqq */
    { 0xFE0F, 0x9200, 2, "STS k,Rr",            { {"2", "2"}, {"2", "2"}, {"2", "2"}, {NULL, NULL} } },   /* 1001 001d dddd 0000 */
        /* ^ summary row prints AVRrc 1: that figure belongs to the AVRrc form below */
    { 0xF800, 0xA800, 1, "STS k,Rr (AVRrc)",    { {NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {"1", "1"} } },   /* 1010 1kkk dddd kkkk */
    { 0xFC00, 0x1800, 1, "SUB Rd,Rr",           { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0001 10rd dddd rrrr */
    { 0xF000, 0x5000, 1, "SUBI Rd,K",           { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 0101 KKKK dddd KKKK */
    { 0xFE0F, 0x9402, 1, "SWAP Rd",             { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 010d dddd 0010 */
    { 0xFFFF, 0x95A8, 1, "WDR",                 { {"1", "1"}, {"1", "1"}, {"1", "1"}, {"1", "1"} } },   /* 1001 0101 1010 1000 */
    { 0xFE0F, 0x9204, 1, "XCH Z,Rd",            { {NULL, NULL}, {"2", "2"}, {NULL, NULL}, {NULL, NULL} } },   /* 1001 001r rrrr 0100 */
};

/*
 * Footnotes that apply (paraphrased from the manual):
 *  - CALL, ICALL, EICALL, RCALL, RET, RETI, POP and PUSH (AVRxm), LD/LDD/LDS,
 *    ST/STD/STS on AVRe and AVRxm: data memory figures assume internal RAM;
 *    external RAM takes longer.
 *  - LD/LDD/LDS, ST/STD/STS on AVRxt: figures assume internal RAM; NVM costs at
 *    least one more cycle, how many depends on the device's NVM controller.
 *  - LD/LDD/LDS on AVRxm: one cycle can be deducted when the access hits an
 *    I/O register.
 *  - DES (AVRxm only): two cycles when it follows a non-DES instruction,
 *    otherwise one ("1/2").
 *  - SPM, SPM Z+: "-" because the time varies with the device's programming
 *    time.  Table 6-113's columns are headed "i-iii" and "iv-vi" while the
 *    syntax lists (i)-(iv) SPM and (v)-(viii) SPM Z+; read as SPM / SPM Z+.
 *  - EICALL: only on devices with a 22-bit PC.
 *  - LDS/STS (AVRrc): r0..r15 are remapped to r16..r31.
 */
