/*
 * cycles_z80_manual.inc - test_cycles_z80's transcription, included by it alone.
 *
 * Zilog Z80 CPU User Manual: T-state counts of the documented instructions,
 * transcribed from the "M Cycles / T States" lines of each instruction's
 * description. Undocumented forms are not entered (left 0).
 *
 * Field encodings used to expand the forms:
 *   r      B=0 C=1 D=2 E=3 H=4 L=5 A=7 (6 is the (HL)/(IX+d) slot)
 *   dd/ss  BC=0 DE=1 HL=2 SP=3     qq  BC=0 DE=1 HL=2 AF=3
 *   pp     BC=0 DE=1 IX=2 SP=3     (bits 5-4)
 *   cc     NZ=0 Z=1 NC=2 C=3 PO=4 PE=5 P=6 M=7 (bits 5-3)
 *   b      0-7 (bits 5-3)          p  00h,08h,...,38h (bits 5-3)
 */

static const uint8_t man_z80_regs[7] = { 0, 1, 2, 3, 4, 5, 7 };

/* one opcode */
static void man_z80_one(uint8_t *t, unsigned op, uint8_t ts)
{
    t[op & 0xFF] = ts;
}

/* opcode with an r field (7 registers) at bit position `shift` */
static void man_z80_r(uint8_t *t, unsigned base, unsigned shift, uint8_t ts)
{
    for (unsigned i = 0; i < 7; i++)
        t[(base | (unsigned)man_z80_regs[i] << shift) & 0xFF] = ts;
}

/* LD r,r': destination field bits 5-3, source field bits 2-0 */
static void man_z80_r_r(uint8_t *t, unsigned base, uint8_t ts)
{
    for (unsigned d = 0; d < 7; d++)
        for (unsigned s = 0; s < 7; s++)
            t[(base | (unsigned)man_z80_regs[d] << 3 | man_z80_regs[s]) & 0xFF] = ts;
}

/* opcode with a 2-bit register pair field at bits 5-4 */
static void man_z80_pair(uint8_t *t, unsigned base, uint8_t ts)
{
    for (unsigned i = 0; i < 4; i++)
        t[(base | i << 4) & 0xFF] = ts;
}

/* opcode with a 3-bit field (cc, b or p) at bits 5-3 */
static void man_z80_f3(uint8_t *t, unsigned base, uint8_t ts)
{
    for (unsigned i = 0; i < 8; i++)
        t[(base | i << 3) & 0xFF] = ts;
}

/* bit b, register r: b at bits 5-3, r at bits 2-0 */
static void man_z80_b_r(uint8_t *t, unsigned base, uint8_t ts)
{
    for (unsigned b = 0; b < 8; b++)
        for (unsigned i = 0; i < 7; i++)
            t[(base | b << 3 | man_z80_regs[i]) & 0xFF] = ts;
}

/* single conditional / repeating opcode: base figure and taken figure */
static void man_z80_two(uint8_t *t, uint8_t *tk, unsigned op, uint8_t ts, uint8_t ts_taken)
{
    t[op & 0xFF] = ts;
    tk[op & 0xFF] = ts_taken;
}

/* cc-expanded conditional opcode: base figure and taken figure */
static void man_z80_cc(uint8_t *t, uint8_t *tk, unsigned base, uint8_t ts, uint8_t ts_taken)
{
    man_z80_f3(t, base, ts);
    man_z80_f3(tk, base, ts_taken);
}

static void z80_manual(uint8_t main[256], uint8_t main_taken[256], uint8_t cb[256],
                       uint8_t ed[256], uint8_t ed_taken[256], uint8_t ix[256], uint8_t ixcb[256])
{
    for (unsigned i = 0; i < 256; i++) {
        main[i] = 0; main_taken[i] = 0; cb[i] = 0;
        ed[i] = 0; ed_taken[i] = 0; ix[i] = 0; ixcb[i] = 0;
    }

    /* ---- 8-bit load group ---- */
    man_z80_r_r(main, 0x40, 4);           /* LD r,r'        01 r r'        */
    man_z80_r(main, 0x06, 3, 7);          /* LD r,n         00 r 110       */
    man_z80_r(main, 0x46, 3, 7);          /* LD r,(HL)      01 r 110       */
    man_z80_r(ix, 0x46, 3, 19);           /* LD r,(IX+d)    DD 01 r 110    */
    man_z80_r(main, 0x70, 0, 7);          /* LD (HL),r      01 110 r       */
    man_z80_r(ix, 0x70, 0, 19);           /* LD (IX+d),r    DD 01 110 r    */
    man_z80_one(main, 0x36, 10);          /* LD (HL),n                     */
    man_z80_one(ix, 0x36, 19);            /* LD (IX+d),n                   */
    man_z80_one(main, 0x0A, 7);           /* LD A,(BC)                     */
    man_z80_one(main, 0x1A, 7);           /* LD A,(DE)                     */
    man_z80_one(main, 0x3A, 13);          /* LD A,(nn)                     */
    man_z80_one(main, 0x02, 7);           /* LD (BC),A                     */
    man_z80_one(main, 0x12, 7);           /* LD (DE),A                     */
    man_z80_one(main, 0x32, 13);          /* LD (nn),A                     */
    man_z80_one(ed, 0x57, 9);             /* LD A,I                        */
    man_z80_one(ed, 0x5F, 9);             /* LD A,R                        */
    man_z80_one(ed, 0x47, 9);             /* LD I,A                        */
    man_z80_one(ed, 0x4F, 9);             /* LD R,A                        */

    /* ---- 16-bit load group ---- */
    man_z80_pair(main, 0x01, 10);         /* LD dd,nn       00 dd0 001     */
    man_z80_one(ix, 0x21, 14);            /* LD IX,nn                      */
    man_z80_one(main, 0x2A, 16);          /* LD HL,(nn)                    */
    man_z80_pair(ed, 0x4B, 20);           /* LD dd,(nn)     ED 01 dd1 011  */
    man_z80_one(ix, 0x2A, 20);            /* LD IX,(nn)                    */
    man_z80_one(main, 0x22, 16);          /* LD (nn),HL                    */
    man_z80_pair(ed, 0x43, 20);           /* LD (nn),dd     ED 01 dd0 011  */
    man_z80_one(ix, 0x22, 20);            /* LD (nn),IX                    */
    man_z80_one(main, 0xF9, 6);           /* LD SP,HL                      */
    man_z80_one(ix, 0xF9, 10);            /* LD SP,IX                      */
    man_z80_pair(main, 0xC5, 11);         /* PUSH qq        11 qq0 101     */
    man_z80_one(ix, 0xE5, 15);            /* PUSH IX                       */
    man_z80_pair(main, 0xC1, 10);         /* POP qq         11 qq0 001     */
    man_z80_one(ix, 0xE1, 14);            /* POP IX                        */

    /* ---- exchange, block transfer and search group ---- */
    man_z80_one(main, 0xEB, 4);           /* EX DE,HL                      */
    man_z80_one(main, 0x08, 4);           /* EX AF,AF'                     */
    man_z80_one(main, 0xD9, 4);           /* EXX                           */
    man_z80_one(main, 0xE3, 19);          /* EX (SP),HL                    */
    man_z80_one(ix, 0xE3, 23);            /* EX (SP),IX                    */
    man_z80_one(ed, 0xA0, 16);            /* LDI                           */
    man_z80_two(ed, ed_taken, 0xB0, 16, 21); /* LDIR  BC=0: 16, BC!=0: 21  */
    man_z80_one(ed, 0xA8, 16);            /* LDD                           */
    man_z80_two(ed, ed_taken, 0xB8, 16, 21); /* LDDR                       */
    man_z80_one(ed, 0xA1, 16);            /* CPI                           */
    man_z80_two(ed, ed_taken, 0xB1, 16, 21); /* CPIR  repeats: 21          */
    man_z80_one(ed, 0xA9, 16);            /* CPD                           */
    man_z80_two(ed, ed_taken, 0xB9, 16, 21); /* CPDR                       */

    /* ---- 8-bit arithmetic group ---- */
    man_z80_r(main, 0x80, 0, 4);          /* ADD A,r                       */
    man_z80_one(main, 0xC6, 7);           /* ADD A,n                       */
    man_z80_one(main, 0x86, 7);           /* ADD A,(HL)                    */
    man_z80_one(ix, 0x86, 19);            /* ADD A,(IX+d)                  */
    man_z80_r(main, 0x88, 0, 4);          /* ADC A,r                       */
    man_z80_one(main, 0xCE, 7);           /* ADC A,n                       */
    man_z80_one(main, 0x8E, 7);           /* ADC A,(HL)                    */
    man_z80_one(ix, 0x8E, 19);            /* ADC A,(IX+d)                  */
    man_z80_r(main, 0x90, 0, 4);          /* SUB r                         */
    man_z80_one(main, 0xD6, 7);           /* SUB n                         */
    man_z80_one(main, 0x96, 7);           /* SUB (HL)                      */
    man_z80_one(ix, 0x96, 19);            /* SUB (IX+d)                    */
    man_z80_r(main, 0x98, 0, 4);          /* SBC A,r                       */
    man_z80_one(main, 0xDE, 7);           /* SBC A,n                       */
    man_z80_one(main, 0x9E, 7);           /* SBC A,(HL)                    */
    man_z80_one(ix, 0x9E, 19);            /* SBC A,(IX+d)                  */
    man_z80_r(main, 0xA0, 0, 4);          /* AND r                         */
    man_z80_one(main, 0xE6, 7);           /* AND n                         */
    man_z80_one(main, 0xA6, 7);           /* AND (HL)                      */
    man_z80_one(ix, 0xA6, 19);            /* AND (IX+d)                    */
    man_z80_r(main, 0xB0, 0, 4);          /* OR r                          */
    man_z80_one(main, 0xF6, 7);           /* OR n                          */
    man_z80_one(main, 0xB6, 7);           /* OR (HL)                       */
    man_z80_one(ix, 0xB6, 19);            /* OR (IX+d)                     */
    man_z80_r(main, 0xA8, 0, 4);          /* XOR r                         */
    man_z80_one(main, 0xEE, 7);           /* XOR n                         */
    man_z80_one(main, 0xAE, 7);           /* XOR (HL)                      */
    man_z80_one(ix, 0xAE, 19);            /* XOR (IX+d)                    */
    man_z80_r(main, 0xB8, 0, 4);          /* CP r                          */
    man_z80_one(main, 0xFE, 7);           /* CP n                          */
    man_z80_one(main, 0xBE, 7);           /* CP (HL)                       */
    man_z80_one(ix, 0xBE, 19);            /* CP (IX+d)                     */
    man_z80_r(main, 0x04, 3, 4);          /* INC r          00 r 100       */
    man_z80_one(main, 0x34, 11);          /* INC (HL)                      */
    man_z80_one(ix, 0x34, 23);            /* INC (IX+d)                    */
    man_z80_r(main, 0x05, 3, 4);          /* DEC r          00 r 101       */
    man_z80_one(main, 0x35, 11);          /* DEC (HL)                      */
    man_z80_one(ix, 0x35, 23);            /* DEC (IX+d)                    */

    /* ---- general-purpose arithmetic and CPU control group ---- */
    man_z80_one(main, 0x27, 4);           /* DAA                           */
    man_z80_one(main, 0x2F, 4);           /* CPL                           */
    man_z80_one(ed, 0x44, 8);             /* NEG                           */
    man_z80_one(main, 0x3F, 4);           /* CCF                           */
    man_z80_one(main, 0x37, 4);           /* SCF                           */
    man_z80_one(main, 0x00, 4);           /* NOP                           */
    man_z80_one(main, 0x76, 4);           /* HALT                          */
    man_z80_one(main, 0xF3, 4);           /* DI                            */
    man_z80_one(main, 0xFB, 4);           /* EI                            */
    man_z80_one(ed, 0x46, 8);             /* IM 0                          */
    man_z80_one(ed, 0x56, 8);             /* IM 1                          */
    man_z80_one(ed, 0x5E, 8);             /* IM 2                          */

    /* ---- 16-bit arithmetic group ---- */
    man_z80_pair(main, 0x09, 11);         /* ADD HL,ss      00 ss1 001     */
    man_z80_pair(ed, 0x4A, 15);           /* ADC HL,ss      ED 01 ss1 010  */
    man_z80_pair(ed, 0x42, 15);           /* SBC HL,ss      ED 01 ss0 010  */
    man_z80_pair(ix, 0x09, 15);           /* ADD IX,pp      DD 00 pp1 001  */
    man_z80_pair(main, 0x03, 6);          /* INC ss         00 ss0 011     */
    man_z80_one(ix, 0x23, 10);            /* INC IX                        */
    man_z80_pair(main, 0x0B, 6);          /* DEC ss         00 ss1 011     */
    man_z80_one(ix, 0x2B, 10);            /* DEC IX                        */

    /* ---- rotate and shift group ---- */
    man_z80_one(main, 0x07, 4);           /* RLCA                          */
    man_z80_one(main, 0x17, 4);           /* RLA                           */
    man_z80_one(main, 0x0F, 4);           /* RRCA                          */
    man_z80_one(main, 0x1F, 4);           /* RRA                           */
    man_z80_r(cb, 0x00, 0, 8);            /* RLC r                         */
    man_z80_one(cb, 0x06, 15);            /* RLC (HL)                      */
    man_z80_one(ixcb, 0x06, 23);          /* RLC (IX+d)                    */
    man_z80_r(cb, 0x10, 0, 8);            /* RL r                          */
    man_z80_one(cb, 0x16, 15);            /* RL (HL)                       */
    man_z80_one(ixcb, 0x16, 23);          /* RL (IX+d)                     */
    man_z80_r(cb, 0x08, 0, 8);            /* RRC r                         */
    man_z80_one(cb, 0x0E, 15);            /* RRC (HL)                      */
    man_z80_one(ixcb, 0x0E, 23);          /* RRC (IX+d)                    */
    man_z80_r(cb, 0x18, 0, 8);            /* RR r                          */
    man_z80_one(cb, 0x1E, 15);            /* RR (HL)                       */
    man_z80_one(ixcb, 0x1E, 23);          /* RR (IX+d)                     */
    man_z80_r(cb, 0x20, 0, 8);            /* SLA r                         */
    man_z80_one(cb, 0x26, 15);            /* SLA (HL)                      */
    man_z80_one(ixcb, 0x26, 23);          /* SLA (IX+d)                    */
    man_z80_r(cb, 0x28, 0, 8);            /* SRA r                         */
    man_z80_one(cb, 0x2E, 15);            /* SRA (HL)                      */
    man_z80_one(ixcb, 0x2E, 23);          /* SRA (IX+d)                    */
    man_z80_r(cb, 0x38, 0, 8);            /* SRL r                         */
    man_z80_one(cb, 0x3E, 15);            /* SRL (HL)                      */
    man_z80_one(ixcb, 0x3E, 23);          /* SRL (IX+d)                    */
    man_z80_one(ed, 0x6F, 18);            /* RLD                           */
    man_z80_one(ed, 0x67, 18);            /* RRD                           */

    /* ---- bit set, reset and test group ---- */
    man_z80_b_r(cb, 0x40, 8);             /* BIT b,r        CB 01 b r      */
    man_z80_f3(cb, 0x46, 12);             /* BIT b,(HL)                    */
    man_z80_f3(ixcb, 0x46, 20);           /* BIT b,(IX+d)                  */
    man_z80_b_r(cb, 0xC0, 8);             /* SET b,r        CB 11 b r      */
    man_z80_f3(cb, 0xC6, 15);             /* SET b,(HL)                    */
    man_z80_f3(ixcb, 0xC6, 23);           /* SET b,(IX+d)                  */
    man_z80_b_r(cb, 0x80, 8);             /* RES b,r        CB 10 b r      */
    man_z80_f3(cb, 0x86, 15);             /* RES b,(HL)                    */
    man_z80_f3(ixcb, 0x86, 23);           /* RES b,(IX+d)                  */

    /* ---- jump group ---- */
    man_z80_one(main, 0xC3, 10);          /* JP nn                         */
    man_z80_cc(main, main_taken, 0xC2, 10, 10); /* JP cc,nn (one figure)   */
    man_z80_one(main, 0x18, 12);          /* JR e                          */
    man_z80_two(main, main_taken, 0x38, 7, 12); /* JR C,e                  */
    man_z80_two(main, main_taken, 0x30, 7, 12); /* JR NC,e                 */
    man_z80_two(main, main_taken, 0x28, 7, 12); /* JR Z,e                  */
    man_z80_two(main, main_taken, 0x20, 7, 12); /* JR NZ,e                 */
    man_z80_one(main, 0xE9, 4);           /* JP (HL)                       */
    man_z80_one(ix, 0xE9, 8);             /* JP (IX)                       */
    man_z80_two(main, main_taken, 0x10, 8, 13); /* DJNZ e  B=0: 8, else 13 */

    /* ---- call and return group ---- */
    man_z80_one(main, 0xCD, 17);          /* CALL nn                       */
    man_z80_cc(main, main_taken, 0xC4, 10, 17); /* CALL cc,nn              */
    man_z80_one(main, 0xC9, 10);          /* RET                           */
    man_z80_cc(main, main_taken, 0xC0, 5, 11);  /* RET cc                  */
    man_z80_one(ed, 0x4D, 14);            /* RETI                          */
    man_z80_one(ed, 0x45, 14);            /* RETN                          */
    man_z80_f3(main, 0xC7, 11);           /* RST p          11 t 111       */

    /* ---- input and output group ---- */
    man_z80_one(main, 0xDB, 11);          /* IN A,(n)                      */
    man_z80_r(ed, 0x40, 3, 12);           /* IN r,(C)       ED 01 r 000    */
    man_z80_one(ed, 0xA2, 16);            /* INI                           */
    man_z80_two(ed, ed_taken, 0xB2, 16, 21); /* INIR  B=0: 16, else 21     */
    man_z80_one(ed, 0xAA, 16);            /* IND                           */
    man_z80_two(ed, ed_taken, 0xBA, 16, 21); /* INDR                       */
    man_z80_one(main, 0xD3, 11);          /* OUT (n),A                     */
    man_z80_r(ed, 0x41, 3, 12);           /* OUT (C),r      ED 01 r 001    */
    man_z80_one(ed, 0xA3, 16);            /* OUTI                          */
    man_z80_two(ed, ed_taken, 0xB3, 16, 21); /* OTIR                       */
    man_z80_one(ed, 0xAB, 16);            /* OUTD                          */
    man_z80_two(ed, ed_taken, 0xBB, 16, 21); /* OTDR                       */
}
