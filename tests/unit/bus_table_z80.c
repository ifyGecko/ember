/*
 * bus_table_z80.c - An independent bus-cycle table of the Zilog Z80, for the stepped
 * interpreter (src/include/uam/stepped.h): for every opcode of every page (main, CB, ED,
 * DD/FD, DD CB / FD CB), the T-states of one execution (kind, address), the conditional
 * outcomes and block repeats computed from the registers at the instruction's start and
 * the byte read so far.
 *
 * Sources.
 *   [UM]    Zilog Z80 CPU User Manual. The instruction descriptions: each instruction's
 *           machine cycles and T-states ("M Cycles 3, T States 11 (4, 3, 4)"), the taken and
 *           not-taken counts of the conditional jumps, calls and returns, the repeating and
 *           the last iteration of the block instructions, and the text saying in what order
 *           an instruction uses the bus (which register pair addresses memory, which B a
 *           block output puts on the high byte of the port address). The timing chapter:
 *           the opcode fetch (M1: the pc on the address bus in T1 and T2, the opcode
 *           sampled at the rising edge of T3, the refresh address with I in T3 and T4),
 *           the memory read and write cycles (three T-states; WAIT sampled in T2; read data
 *           sampled in T3, the write strobe ending in T3), the input and output cycles (an
 *           automatic wait state TW after T2, so four T-states: T1 T2 TW T3; data sampled,
 *           and the write strobe ending, in T3), and the interrupt request (/INT sampled
 *           with the rising edge of the last clock of an instruction; /NMI at the same time).
 *   The undocumented forms (IXH/IXL/IYH/IYL, SLL, the DD CB / FD CB forms that copy their
 *   result to a register, the ED opcodes that act as two-M1 NOPs, IN F,(C) = ED 70,
 *   OUT (C),0 = ED 71, the duplicated NEG, RETN and IM opcodes, a DD or FD before an
 *   opcode that does not use HL) follow the processor's undocumented behaviour as
 *   published: each has the machine cycles of the documented instruction it acts as.
 *
 * Conventions (stepped.h).
 *   A cycle is one T-state; cycle 0 is T1 of the instruction's first M1. n is the
 *   instruction's T-states, [UM]'s count.
 *   Machine cycles are written with these kinds:
 *     M1 (opcode fetch, 4 T)      T1, T2 FETCH at the opcode's address (it is on the bus
 *                                 then); T3, T4 REFRESH at the refresh address. An M1 the
 *                                 manual counts as 5 or 6 T-states has its extra T-states
 *                                 INTERNAL after T4.
 *     code read (operand, displacement, the DD CB opcode byte; 3 T)
 *                                 T1, T2, T3 FETCH at the byte's address: reads of the
 *                                 code stream are no access. Extra T-states INTERNAL after.
 *     memory read / write (3 T)   T1, T2 INTERNAL, T3 READ / WRITE.
 *     input / output (4 T)        T1, T2, TW INTERNAL, T3 IO_READ / IO_WRITE.
 *     internal machine cycle      INTERNAL.
 *   The access T-state. [UM]'s timing chapter has a memory read sample its data in T3 (the
 *   data must be valid by then; a wait state, if any, is added before T3 since WAIT is
 *   sampled in T2) and a memory write end its WR strobe in T3; so a memory access is the
 *   machine cycle's third T-state (offset 2). An input or output cycle has the automatic
 *   wait state TW inserted after T2 (IORQ is active from T2, WAIT sampled in TW), and its
 *   data is sampled, or its WR strobe ends, in the T3 after TW: the cycle's fourth
 *   T-state (offset 3). A data machine cycle longer than its basic length (a read the
 *   manual counts as 4 or 5, a write as 5) keeps its access at T3 and has the extra
 *   T-states INTERNAL after it (head note 1). No access is a dummy: no read is dropped and
 *   no write writes other than the result.
 *   Addresses: memory the 16-bit address; I/O UAM_Z80_IO_BASE + (port & mask), port the
 *   16-bit port address [UM] says goes on the bus (IN A,(n) / OUT (n),A: A:n; IN r,(C),
 *   OUT (C),r, INI and IND: B:C before B is decremented; OUTI and OUTD: B is decremented
 *   first and the decremented value goes out), mask from ctx (NULL: 0xFFFF).
 *   poll. [UM]: the CPU samples /INT with the rising edge of the last clock at the end of
 *   an instruction, and /NMI at the same time. The last clock is T-state n - 1; its rising
 *   edge is that T-state's start, so a change made in T-state n - 2 or before is seen,
 *   and one made in T-state n - 1 (after the edge, or at the edge itself, which is taken
 *   as not seen) is seen only at the next instruction's end. poll = n - 2 for every
 *   instruction (n >= 4 always), a repeating block iteration included ([UM]: interrupts
 *   are accepted between iterations, at the end of each).
 *   What an instruction is (the executor's unit): each opcode with its prefixes; a DD or
 *   FD followed by DD, FD or ED is an instruction of its own (its M1 alone); EI, HALT (its
 *   M1; the halted state is not an instruction) as themselves; a repeating block
 *   instruction one iteration; a conditional decided from F (and DJNZ from B) at begin.
 *
 * Layout. begin keeps the pc, four code bytes and the registers (read through the ISA's
 * debugger view). plan builds the cycles with the machine-cycle helpers (m1, code, mr, mw,
 * ior, iow, internal) per page: main_op (also with DD/FD: the prefix's M1, then (IX+d) /
 * (IY+d) for the (HL) forms), cb_op, xcb_op (DD CB / FD CB), ed_op.
 *
 * Not established (the documentation is unclear or silent; what this table chooses):
 *   1. Where the extra T-states of a long machine cycle go. [UM] gives the lengths only
 *      (INC (HL): 11 (4, 4, 3); EX (SP),HL: 19 (4, 3, 4, 3, 5); CALL nn: 17 (4, 3, 4, 3, 3);
 *      LD (IX+d),n: 19 (4, 4, 3, 5, 3); DD CB d op: 23 (4, 4, 3, 5, 4, 3); LDI: (4, 4, 3, 5)).
 *      This table puts them after the cycle's basic T-states: after T4 of an M1, after T3
 *      of a code read, after the access of a memory read or write. So the access stays at
 *      the cycle's T3; e.g. INC (HL) reads in T-state 6 and writes in T-state 10, and LDI
 *      writes (DE) in T-state 13 followed by two internal T-states.
 *   2. INI, IND, INIR, INDR: [UM] lists their machine cycles as (4, 5, 3, 4), the same
 *      list as OUTI's, which would put a 3-T-state cycle before the 4-T-state input cycle;
 *      its text has the port read first and the byte then written to (HL). This table
 *      follows the text: M1, M1 (5), input (4), memory write (3): the I/O read in T-state
 *      12, the write in T-state 15.
 *   3. The order of the two-byte stack and memory accesses where [UM] names the machine
 *      cycles but not which byte each moves: PUSH, CALL, RST write the high byte at SP-1
 *      first, then the low byte at SP-2; POP, RET, RETI, RETN read SP (low) then SP+1
 *      (high); LD (nn),rr writes nn (low) then nn+1; LD rr,(nn) reads nn then nn+1;
 *      EX (SP),HL/IX/IY reads SP, then SP+1, writes SP+1 (high), then SP (low).
 *   4. The refresh address: I on the high byte, R on the low, R's bit 7 as at begin and
 *      its low 7 bits counted on by the M1 cycles before this one in the instruction (the
 *      value at begin for the first). [UM] says R is incremented after each opcode fetch
 *      but not whether the value on the bus is the one before or after; it is never
 *      matched (REFRESH is no access).
 *   5. The DD CB d op forms: [UM]'s (4, 4, 3, 5, 4, 3) is read as M1 (DD), M1 (CB), the
 *      displacement (3), the last opcode byte as a code read (3) with 2 internal
 *      T-states, the read of (IX+d) (4: 3 and 1 internal), the write (3). The last opcode
 *      byte is no M1 (no refresh, R not counted) as published. BIT b,(IX+d) stops after
 *      the read: 20. The register-copy forms (every opcode not in 40..7F with a register
 *      field other than 6) have the timing of the (IX+d) form, 23, as published.
 *   6. The ED opcodes that do nothing (ED 00..3F, 77, 7F, 80..9F, A4..A7, AC..AF, B4..B7,
 *      BC..BF, C0..FF): 8 T-states, two M1 cycles, as published. IN F,(C) and OUT (C),0
 *      have IN r,(C) / OUT (C),r's 12 (4, 4, 4); the duplicated NEG (ED 4C 54 5C 64 6C 74
 *      7C) 8, RETN (ED 55 5D 65 6D 75 7D) 14, IM (ED 4E 66 6E 76 7E) 8, as the documented
 *      ones.
 *   7. A DD or FD before an opcode that does not use HL (the published behaviour: the
 *      prefix acts as a NOP of one M1): the prefix's M1, then the opcode's cycles
 *      unchanged, its operands one byte further on. EX DE,HL and EXX are among these
 *      (they are not changed to IX/IY). DD 76 / FD 76 is HALT, 8 T-states. The IXH/IXL
 *      forms have the HL form's cycles after the prefix's M1 (as published, e.g. LD
 *      IXH,n 11, INC IXH 8). The (IX+d) forms have [UM]'s cycles: the displacement read,
 *      then 5 internal T-states (LD (IX+d),n: the n read with 2), then the access(es) as
 *      the (HL) form.
 *   8. The extra 5 T-states of a repeating block iteration ([UM]'s fifth machine cycle,
 *      which decrements the pc by 2) are INTERNAL; what is on the address bus then is not
 *      stated. They follow the iteration's last machine cycle (CPI's own 5 internal
 *      T-states, LDI's write, INI's write, OUTI's output).
 *   9. CPIR, CPDR: the repeat is decided from the byte read (val[] of the read cycle):
 *      repeated iff BC at begin is not 1 and the byte differs from A. Until the read is
 *      known the plan shows the last iteration (16).
 *  10. Repeat conditions from [UM]'s text: LDIR, LDDR repeat iff BC - 1 != 0 (BC at begin
 *      not 1: 0 counts as 65536); INIR, INDR, OTIR, OTDR iff B - 1 != 0 (B at begin not 1).
 *  11. The poll (Conventions) is n - 2 for EI, HALT, a lone ignored prefix and every
 *      prefixed instruction too; whether an interrupt is taken there (not after EI, not
 *      after a prefix) is the core's business. That a change made during the sampling
 *      edge's own T-state is not seen is the stepped.h convention, not [UM]'s.
 *  12. CALL cc,nn not taken: [UM]'s 10 (4, 3, 3): the high operand byte read in 3; taken
 *      17 (4, 3, 4, 3, 3), the extra T-state after the high byte. RET cc: its M1 is 5
 *      T-states taken or not (11 (5, 3, 3) / 5). DJNZ: its M1 is 5 (13 (5, 3, 5) / 8
 *      (5, 3)). JR cc: 12 (4, 3, 5) / 7 (4, 3).
 */
#include "bus_table_z80.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "uam/isa.h"
#include "uam/isa/z80.h"
#include "uam/machine_core.h"

/* ------------------------------------------------------------------------------------- */
/* State kept between begin and plan.                                                     */

typedef struct bz_state {
    uint16_t pc;
    uint16_t af, bc, de, hl, ix, iy, sp, ir;   /* ir: I << 8 | R */
    uint8_t  b[4];                             /* the code bytes at pc .. pc+3 */
} bz_state;

_Static_assert(sizeof(bz_state) <= UAM_BUS_TABLE_STATE, "bz_state too large");

/* ------------------------------------------------------------------------------------- */
/* Machine cycles.                                                                        */

typedef struct bld {
    uam_bus_plan   *o;
    const bz_state *s;
    uint16_t        mask;   /* the board's port decoding */
    unsigned        m1;     /* the M1 cycles so far (the refresh address) */
} bld;

static unsigned put(bld *b, uint8_t kind, uint8_t what, uint32_t addr)
{
    uam_bus_plan *o = b->o;
    if (o->n >= UAM_BUS_PLAN_MAX)
        return UAM_BUS_PLAN_MAX - 1u;   /* (cannot happen: the longest is 23) */
    uam_bus_cycle *c = &o->c[o->n];
    c->kind = kind;
    c->dummy = 0;
    c->what = what;
    c->size = kind == UAM_BC_INTERNAL ? 0 : 1;
    c->addr = addr;
    return o->n++;
}

static void internal(bld *b, unsigned k)
{
    while (k--)
        put(b, UAM_BC_INTERNAL, BZ_NONE, 0);
}

static uint32_t code_addr(const bld *b, unsigned off) { return (b->s->pc + off) & 0xFFFFu; }

/* [UM] opcode fetch: the pc in T1-T2, the refresh address in T3-T4 (head note 4). */
static void m1(bld *b, unsigned off)
{
    const uint32_t a = code_addr(b, off);
    const unsigned ir = b->s->ir;
    const uint32_t rf = (ir & 0xFF80u) | ((ir + b->m1) & 0x7Fu);
    put(b, UAM_BC_FETCH, (uint8_t)(BZ_PC + off), a);
    put(b, UAM_BC_FETCH, (uint8_t)(BZ_PC + off), a);
    put(b, UAM_BC_REFRESH, BZ_REFRESH, rf);
    put(b, UAM_BC_REFRESH, BZ_REFRESH, rf);
    b->m1++;
}

/* [UM] memory read of the code stream (an operand, a displacement): no access. */
static void code(bld *b, unsigned off)
{
    const uint32_t a = code_addr(b, off);
    for (unsigned i = 0; i < 3; i++)
        put(b, UAM_BC_FETCH, (uint8_t)(BZ_PC + off), a);
}

/* [UM] memory read / write: the access at T3. Returns the access's cycle. */
static unsigned mr(bld *b, unsigned addr, uint8_t what)
{
    internal(b, 2);
    return put(b, UAM_BC_READ, what, addr & 0xFFFFu);
}

static void mw(bld *b, unsigned addr, uint8_t what)
{
    internal(b, 2);
    put(b, UAM_BC_WRITE, what, addr & 0xFFFFu);
}

/* [UM] input / output: T1, T2, the automatic wait state TW, the access at T3. */
static void ior(bld *b, unsigned port, uint8_t what)
{
    internal(b, 3);
    put(b, UAM_BC_IO_READ, what, (uint32_t)(UAM_Z80_IO_BASE + (port & b->mask & 0xFFFFu)));
}

static void iow(bld *b, unsigned port, uint8_t what)
{
    internal(b, 3);
    put(b, UAM_BC_IO_WRITE, what, (uint32_t)(UAM_Z80_IO_BASE + (port & b->mask & 0xFFFFu)));
}

/* ------------------------------------------------------------------------------------- */
/* Conditions and operands.                                                               */

/* cc: NZ Z NC C PO PE P M, from F (S Z Y H X P/V N C). */
static bool cond(const bz_state *s, unsigned cc)
{
    static const uint8_t bit[4] = { 0x40, 0x01, 0x04, 0x80 };   /* Z, C, P/V, S */
    const bool set = (s->af & bit[(cc >> 1) & 3u]) != 0;
    return (cc & 1u) ? set : !set;
}

static unsigned word(const bz_state *s, unsigned off)
{
    return (unsigned)s->b[off] | ((unsigned)s->b[off + 1] << 8);
}

/* The (HL) memory forms of the main page: INC/DEC/LD (HL),n, LD r,(HL), LD (HL),r, ALU
 * A,(HL). */
static bool hl_mem(uint8_t op)
{
    if (op == 0x34 || op == 0x35 || op == 0x36)
        return true;
    if (op >= 0x40 && op < 0x80)
        return op != 0x76 && ((op & 7u) == 6u || (op & 0x38u) == 0x30u);
    if (op >= 0x80 && op < 0xC0)
        return (op & 7u) == 6u;
    return false;
}

static void push2(bld *b)
{
    mw(b, b->s->sp - 1u, BZ_SPM1);
    mw(b, b->s->sp - 2u, BZ_SPM2);
}

static void pop2(bld *b)
{
    mr(b, b->s->sp, BZ_SP);
    mr(b, b->s->sp + 1u, BZ_SP1);
}

/* ------------------------------------------------------------------------------------- */
/* The pages.                                                                             */

/* The main page; x: 0 unprefixed, 1 DD (IX), 2 FD (IY). */
static void main_op(bld *b, unsigned x)
{
    const bz_state *s = b->s;
    const unsigned p = x ? 1u : 0u, q = p + 1u;   /* the opcode's offset, the next byte's */
    const uint8_t op = s->b[p];
    const unsigned A = s->af >> 8, B = s->bc >> 8;

    if (x)
        m1(b, 0);   /* the prefix */
    m1(b, p);

    if (hl_mem(op)) {
        unsigned ea = s->hl;
        uint8_t ew = BZ_HL;
        if (x) {
            /* [UM] (IX+d): the displacement, 5 internal T-states (LD (IX+d),n: n read in
             * them, 3 + 2) (head note 7) */
            const unsigned base = x == 1 ? s->ix : s->iy;
            ea = (base + (unsigned)(int)(int8_t)s->b[q]) & 0xFFFFu;
            ew = x == 1 ? BZ_IXD : BZ_IYD;
            code(b, q);
            if (op == 0x36) {
                code(b, q + 1u);
                internal(b, 2);
            } else {
                internal(b, 5);
            }
        }
        if (op == 0x34 || op == 0x35) {          /* INC/DEC (HL): 11 (4, 4, 3) */
            mr(b, ea, ew);
            internal(b, 1);
            mw(b, ea, ew);
        } else if (op == 0x36) {                 /* LD (HL),n: 10 (4, 3, 3) */
            if (!x)
                code(b, q);
            mw(b, ea, ew);
        } else if (op >= 0x70 && op < 0x78) {    /* LD (HL),r: 7 (4, 3) */
            mw(b, ea, ew);
        } else {                                 /* LD r,(HL), ALU A,(HL): 7 (4, 3) */
            mr(b, ea, ew);
        }
        return;
    }

    if (op < 0x40) {
        switch (op) {
        case 0x01: case 0x11: case 0x21: case 0x31:   /* LD rr,nn: 10 (4, 3, 3) */
            code(b, q);
            code(b, q + 1u);
            return;
        case 0x02: mw(b, s->bc, BZ_BC); return;       /* LD (BC),A: 7 (4, 3) */
        case 0x12: mw(b, s->de, BZ_DE); return;
        case 0x0A: mr(b, s->bc, BZ_BC); return;       /* LD A,(BC): 7 (4, 3) */
        case 0x1A: mr(b, s->de, BZ_DE); return;
        case 0x22: case 0x2A: case 0x32: case 0x3A: {
            /* LD (nn),HL / LD HL,(nn): 16 (4, 3, 3, 3, 3); LD (nn),A / LD A,(nn): 13 */
            const unsigned nn = word(s, q);
            code(b, q);
            code(b, q + 1u);
            if (op == 0x22) {
                mw(b, nn, BZ_NN);
                mw(b, nn + 1u, BZ_NN1);
            } else if (op == 0x2A) {
                mr(b, nn, BZ_NN);
                mr(b, nn + 1u, BZ_NN1);
            } else if (op == 0x32) {
                mw(b, nn, BZ_NN);
            } else {
                mr(b, nn, BZ_NN);
            }
            return;
        }
        case 0x03: case 0x13: case 0x23: case 0x33:   /* INC rr: 6 */
        case 0x0B: case 0x1B: case 0x2B: case 0x3B:   /* DEC rr: 6 */
            internal(b, 2);
            return;
        case 0x06: case 0x0E: case 0x16: case 0x1E:   /* LD r,n: 7 (4, 3) */
        case 0x26: case 0x2E: case 0x3E:
            code(b, q);
            return;
        case 0x09: case 0x19: case 0x29: case 0x39:   /* ADD HL,rr: 11 (4, 4, 3) */
            internal(b, 7);
            return;
        case 0x10:                                    /* DJNZ: 13 (5, 3, 5) / 8 (5, 3) */
            internal(b, 1);
            code(b, q);
            if (((B - 1u) & 0xFFu) != 0)
                internal(b, 5);
            return;
        case 0x18:                                    /* JR e: 12 (4, 3, 5) */
            code(b, q);
            internal(b, 5);
            return;
        case 0x20: case 0x28: case 0x30: case 0x38:   /* JR cc: 12 (4, 3, 5) / 7 (4, 3) */
            code(b, q);
            if (cond(s, (op >> 3) & 3u))
                internal(b, 5);
            return;
        default:                                      /* the rest: one M1 */
            return;
        }
    }

    if (op < 0xC0)
        return;   /* LD r,r', HALT, ALU A,r: one M1 */

    switch (op & 0x07u) {
    case 0:                                           /* RET cc: 11 (5, 3, 3) / 5 */
        internal(b, 1);
        if (cond(s, (op >> 3) & 7u))
            pop2(b);
        return;
    case 2:                                           /* JP cc,nn: 10 (4, 3, 3) */
        code(b, q);
        code(b, q + 1u);
        return;
    case 4:                                           /* CALL cc,nn: 17 / 10 */
        code(b, q);
        code(b, q + 1u);
        if (cond(s, (op >> 3) & 7u)) {
            internal(b, 1);
            push2(b);
        }
        return;
    case 6:                                           /* ALU A,n: 7 (4, 3) */
        code(b, q);
        return;
    case 7:                                           /* RST p: 11 (5, 3, 3) */
        internal(b, 1);
        push2(b);
        return;
    default:
        break;
    }
    switch (op) {
    case 0xC1: case 0xD1: case 0xE1: case 0xF1:       /* POP qq: 10 (4, 3, 3) */
    case 0xC9:                                        /* RET: 10 (4, 3, 3) */
        pop2(b);
        return;
    case 0xC5: case 0xD5: case 0xE5: case 0xF5:       /* PUSH qq: 11 (5, 3, 3) */
        internal(b, 1);
        push2(b);
        return;
    case 0xC3:                                        /* JP nn: 10 (4, 3, 3) */
        code(b, q);
        code(b, q + 1u);
        return;
    case 0xCD:                                        /* CALL nn: 17 (4, 3, 4, 3, 3) */
        code(b, q);
        code(b, q + 1u);
        internal(b, 1);
        push2(b);
        return;
    case 0xD3:                                        /* OUT (n),A: 11 (4, 3, 4) */
        code(b, q);
        iow(b, (A << 8) | s->b[q], BZ_PORT_AN);
        return;
    case 0xDB:                                        /* IN A,(n): 11 (4, 3, 4) */
        code(b, q);
        ior(b, (A << 8) | s->b[q], BZ_PORT_AN);
        return;
    case 0xE3:                                        /* EX (SP),HL: 19 (4, 3, 4, 3, 5) */
        mr(b, s->sp, BZ_SP);
        mr(b, s->sp + 1u, BZ_SP1);
        internal(b, 1);
        mw(b, s->sp + 1u, BZ_SP1);
        mw(b, s->sp, BZ_SP);
        internal(b, 2);
        return;
    case 0xF9:                                        /* LD SP,HL: 6 */
        internal(b, 2);
        return;
    default:                                          /* EXX, JP (HL), EX DE,HL, DI, EI */
        return;
    }
}

/* CB op: [UM] r 8 (4, 4); (HL) 15 (4, 4, 4, 3); BIT b,(HL) 12 (4, 4, 4). */
static void cb_op(bld *b)
{
    const uint8_t op = b->s->b[1];
    m1(b, 0);
    m1(b, 1);
    if ((op & 7u) != 6u)
        return;
    mr(b, b->s->hl, BZ_HL);
    internal(b, 1);
    if ((op & 0xC0u) != 0x40u)
        mw(b, b->s->hl, BZ_HL);
}

/* DD CB d op / FD CB d op: [UM] 23 (4, 4, 3, 5, 4, 3); BIT 20 (4, 4, 3, 5, 4) (head
 * note 5). */
static void xcb_op(bld *b, unsigned x)
{
    const bz_state *s = b->s;
    const unsigned base = x == 1 ? s->ix : s->iy;
    const unsigned ea = (base + (unsigned)(int)(int8_t)s->b[2]) & 0xFFFFu;
    const uint8_t ew = x == 1 ? BZ_IXD : BZ_IYD;
    const uint8_t op = s->b[3];
    m1(b, 0);
    m1(b, 1);
    code(b, 2);
    code(b, 3);
    internal(b, 2);
    mr(b, ea, ew);
    internal(b, 1);
    if ((op & 0xC0u) != 0x40u)
        mw(b, ea, ew);
}

/* ED op. */
static void ed_op(bld *b, const uint64_t *val, uint64_t known)
{
    const bz_state *s = b->s;
    const uint8_t op = s->b[1];
    const unsigned A = s->af >> 8, B = s->bc >> 8, C = s->bc & 0xFFu;
    m1(b, 0);
    m1(b, 1);

    if (op >= 0x40 && op < 0x80) {
        switch (op & 7u) {
        case 0:   /* IN r,(C) (ED 70: IN F,(C)): 12 (4, 4, 4) */
            ior(b, s->bc, BZ_PORT_BC);
            return;
        case 1:   /* OUT (C),r (ED 71: OUT (C),0): 12 (4, 4, 4) */
            iow(b, s->bc, BZ_PORT_BC);
            return;
        case 2:   /* SBC HL,rr / ADC HL,rr: 15 (4, 4, 4, 3) */
            internal(b, 7);
            return;
        case 3: { /* LD (nn),rr / LD rr,(nn): 20 (4, 4, 3, 3, 3, 3) */
            const unsigned nn = word(s, 2);
            code(b, 2);
            code(b, 3);
            if (op & 8u) {
                mr(b, nn, BZ_NN);
                mr(b, nn + 1u, BZ_NN1);
            } else {
                mw(b, nn, BZ_NN);
                mw(b, nn + 1u, BZ_NN1);
            }
            return;
        }
        case 4:   /* NEG and its duplicates: 8 (4, 4) */
            return;
        case 5:   /* RETN, RETI and the duplicates: 14 (4, 4, 3, 3) */
            pop2(b);
            return;
        case 6:   /* IM and its duplicates: 8 (4, 4) */
            return;
        default:
            switch (op) {
            case 0x47: case 0x4F: case 0x57: case 0x5F:   /* LD I,A ..: 9 (4, 5) */
                internal(b, 1);
                return;
            case 0x67: case 0x6F:                         /* RRD, RLD: 18 (4, 4, 3, 4, 3) */
                mr(b, s->hl, BZ_HL);
                internal(b, 4);
                mw(b, s->hl, BZ_HL);
                return;
            default:                                      /* ED 77, ED 7F: 8 */
                return;
            }
        }
    }

    if (op >= 0xA0 && op < 0xC0 && (op & 7u) < 4u) {
        const bool rep = (op & 0x10u) != 0;
        bool again = false;
        switch (op & 3u) {
        case 0:   /* LDI / LDD: 16 (4, 4, 3, 5); LDIR / LDDR repeating: 21 (+5) */
            mr(b, s->hl, BZ_HL);
            mw(b, s->de, BZ_DE);
            internal(b, 2);
            again = rep && s->bc != 1u;
            break;
        case 1: { /* CPI / CPD: 16 (4, 4, 3, 5); CPIR / CPDR repeating: 21 (head note 9) */
            const unsigned k = mr(b, s->hl, BZ_HL);
            internal(b, 5);
            again = rep && s->bc != 1u && ((known >> k) & 1u)
                    && (unsigned)(val[k] & 0xFFu) != A;
            break;
        }
        case 2:   /* INI / IND: 16 (4, 5, 4, 3) (head note 2); INIR / INDR: 21 */
            internal(b, 1);
            ior(b, s->bc, BZ_PORT_BC);
            mw(b, s->hl, BZ_HL);
            again = rep && B != 1u;
            break;
        default:  /* OUTI / OUTD: 16 (4, 5, 3, 4); OTIR / OTDR: 21 */
            internal(b, 1);
            mr(b, s->hl, BZ_HL);
            iow(b, (((B - 1u) & 0xFFu) << 8) | C, BZ_PORT_B1C);
            again = rep && B != 1u;
            break;
        }
        if (again)
            internal(b, 5);
        return;
    }
    /* the ED opcodes that do nothing: 8 (4, 4) (head note 6) */
}

/* ------------------------------------------------------------------------------------- */
/* The table's entry points.                                                              */

static void bz_begin(const uam_bus_table *t, uam_hart *h, void *stv)
{
    (void)t;
    bz_state *s = stv;
    uint64_t v;
    memset(s, 0, sizeof *s);
    s->pc = (uint16_t)(uam_hart_pc(h) & 0xFFFFu);
    for (unsigned i = 0; i < 4; i++)
        s->b[i] = uam_stepped_peek(h, (s->pc + i) & 0xFFFFu);
    /* the registers through the ISA's debugger view, their numbers found once by name */
    enum { NREG = 8 };
    static const char *const names[NREG] = { "af", "bc", "de", "hl", "ix", "iy", "sp", "ir" };
    static unsigned regno[NREG];
    static const uam_isa *found;
    uam_cpu *cpu = h->cpu;
    const uam_gdb_arch *g = cpu->isa->gdb;
    if (found != cpu->isa) {
        for (unsigned i = 0; i < NREG; i++)
            if (!uam_isa_reg_by_name(cpu->isa, names[i], &regno[i]))
                regno[i] = ~0u;
        found = cpu->isa;
    }
    uint16_t *dst[NREG] = { &s->af, &s->bc, &s->de, &s->hl, &s->ix, &s->iy, &s->sp, &s->ir };
    for (unsigned i = 0; i < NREG; i++)
        if (g && g->read_reg && regno[i] != ~0u && g->read_reg(cpu, regno[i], &v))
            *dst[i] = (uint16_t)v;
}

static void bz_plan(const uam_bus_table *t, const void *stv, const uint64_t *val,
                    uint64_t known, uam_bus_plan *out)
{
    const bz_state *s = stv;
    memset(out, 0, sizeof *out);
    bld b = { .o = out, .s = s, .mask = t->ctx ? *(const uint16_t *)t->ctx : 0xFFFFu, .m1 = 0 };
    const uint8_t op = s->b[0];
    if (op == 0xCB) {
        cb_op(&b);
    } else if (op == 0xED) {
        ed_op(&b, val, known);
    } else if (op == 0xDD || op == 0xFD) {
        const unsigned x = op == 0xDD ? 1u : 2u;
        const uint8_t nx = s->b[1];
        if (nx == 0xDD || nx == 0xFD || nx == 0xED)
            m1(&b, 0);   /* the ignored prefix: its M1 alone */
        else if (nx == 0xCB)
            xcb_op(&b, x);
        else
            main_op(&b, x);
    } else {
        main_op(&b, 0);
    }
    /* [UM] /INT and /NMI sampled at the rising edge of the last T-state (Conventions) */
    out->poll = (uint8_t)(out->n >= 2 ? out->n - 2 : 0);
}

static const char *bz_what_name(unsigned what)
{
    static const char *const names[BZ__COUNT] = {
        [BZ_NONE] = "-", [BZ_PC] = "pc", [BZ_PC1] = "pc+1", [BZ_PC2] = "pc+2",
        [BZ_PC3] = "pc+3", [BZ_REFRESH] = "refresh", [BZ_HL] = "hl", [BZ_BC] = "bc",
        [BZ_DE] = "de", [BZ_IXD] = "ix+d", [BZ_IYD] = "iy+d", [BZ_NN] = "nn",
        [BZ_NN1] = "nn+1", [BZ_SP] = "sp", [BZ_SP1] = "sp+1", [BZ_SPM1] = "sp-1",
        [BZ_SPM2] = "sp-2", [BZ_PORT_AN] = "port.a:n", [BZ_PORT_BC] = "port.bc",
        [BZ_PORT_B1C] = "port.b-1:c",
    };
    return what < BZ__COUNT ? names[what] : "?";
}

const uam_bus_table bus_table_z80 = {
    .isa = "z80",
    .ctx = NULL,
    .begin = bz_begin,
    .plan = bz_plan,
    .what_name = bz_what_name,
};
