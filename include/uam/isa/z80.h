/*
 * uam/isa/z80.h - Public face of the Z80 ISA module.
 *
 * One descriptor, uam_isa_z80, for cores that run the Zilog Z80 instruction set. The CPU
 * model, uam_z80_config, says what differs between them; the board selects it with
 * uam_z80_configure() after uam_machine_add_hart() and before the world is sealed
 * (uam_world_seal, which resets first; without that call the hart is uam_z80_nmos_ref).
 * Today the models are the NMOS and CMOS Z80; the structure leaves room for relatives
 * (8080, Z180) as further models. Everything outside the core - the CTC, PIO, SIO, memory
 * banking - is a device the board wires.
 *
 * The instruction set is the whole Z80, documented and undocumented: IXH/IXL/IYH/IYL,
 * SLL, the DDCB/FDCB forms that also copy their result to a register, the flags' bits 3
 * and 5 (from the result, from MEMPTR for BIT n,(HL), from the pc for repeating block
 * instructions, from Q for SCF and CCF), MEMPTR itself, chains of DD/FD prefixes (the last
 * one counts), the ED opcodes that do nothing, and R counting every opcode fetch (bit 7
 * kept).
 *
 * Time. On the machine's instruction clock every instruction, prefixes included, is one
 * tick of virtual time. On a cycle clock (clock.h, hart.h) each instruction costs its
 * T-states as the Z80 CPU user manual counts them, a taken conditional JR, DJNZ, CALL or
 * RET and a repeating iteration of LDIR and its kind their extra T-states; the cycle
 * clock runs at the processor's clock. Both models share the table. Taking an interrupt
 * costs no T-states here (the part's acknowledge and call take 11 to 19).
 *
 * Bus timing (uam_hart_set_bus_timing, on a cycle clock): every memory and I/O access is
 * made at its T-state from the instruction's start, as the manual's machine cycles place
 * it - a memory read or write in its machine cycle's T3, an input or output in the T3
 * after the automatic wait state; opcode fetches, operand reads and refreshes are no
 * accesses. /INT and /NMI are sampled at the rising edge of an instruction's last T-state:
 * a line raised in that T-state is seen at the next instruction's end. A bus request (a
 * steal, uam_hart_steal) halts the hart at any T-state from its time on (the part grants it
 * at the end of the machine cycle; REDESIGN 23.19 T6). The interrupt acknowledge's own
 * T-states are not modelled (as above). Without the brick every access is made at the
 * instruction's end, as before.
 *
 * Memory. ember puts the two address spaces on the one bus:
 *   memory (64 KiB)         bus 0x00000 + address
 *   I/O ports               UAM_Z80_IO_BASE + port
 * The core puts a 16-bit port address on the bus, as the Z80 does: IN/OUT (n) put A on the
 * high byte, IN/OUT (C) and the block I/O instructions B. Most boards decode only the low
 * byte; uam_z80_set_io_decode() masks the port address before it reaches the bus.
 *
 * Interrupts. Input line UAM_Z80_LINE_INT is /INT (level: 1 = asserted), taken when IFF1
 * is set, never directly after EI, in the mode IM selected:
 *   IM 0   the core executes the byte the interrupting device puts on the data bus: RST p,
 *          or CALL nn (three bytes)
 *   IM 1   RST 38h
 *   IM 2   a call through the word at (I << 8) | the device's byte
 * The data-bus bytes come from the hart's interrupt-acknowledge port, which is called in
 * every mode, as the acknowledge cycle runs (in IM 1 the byte is ignored); with nothing
 * joined to it the bus reads 0xFF, which is RST 38h in IM 0. Line UAM_Z80_LINE_NMI is
 * /NMI: a rising edge latches a non-maskable interrupt, a call to 0x0066 that clears IFF1
 * and keeps IFF2 for RETN. RETI (ED 4D) is told through the hart's RETI port, as Z80
 * peripherals watch the bus for it to end their interrupt.
 * HALT waits for an interrupt; the address pushed is the instruction after it.
 */
#ifndef UAM_ISA_Z80_H
#define UAM_ISA_Z80_H

#include "uam/isa.h"

extern const uam_isa uam_isa_z80;

#define UAM_Z80_IO_BASE UINT64_C(0x10000)

enum { UAM_Z80_LINE_INT = 0, UAM_Z80_LINE_NMI = 1 };

typedef struct uam_z80_config {
    const char *name;
    uint8_t     out_c_zero;  /* the byte OUT (C),0 (ED 71) writes: 0x00 NMOS, 0xFF CMOS */
} uam_z80_config;

extern const uam_z80_config uam_z80_nmos_ref;   /* the NMOS Z80 */
extern const uam_z80_config uam_z80_cmos_ref;   /* the CMOS Z80 (Z84C00) */

/* Select the CPU model of a Z80 hart. Takes effect at the next reset; set before sealing.
 * Returns UAM_ERR_INVALID if hart is not a Z80 hart; UAM_ERR_SEALED once the world is
 * sealed (the model stands). */
uam_status uam_z80_configure(uam_hart *hart, const uam_z80_config *cfg);
/* The model in effect, or NULL if hart is not a Z80 hart. */
const uam_z80_config *uam_z80_config_of(uam_hart *hart);

/* The board's port address decoding: the core ANDs every port address with mask
 * (0xFFFF, the default: all 16 bits; 0x00FF: the low byte only). Set it before sealing
 * (part of the model). UAM_ERR_INVALID if hart is not a Z80 hart; UAM_ERR_SEALED once the
 * world is sealed (translated code holds the mask). */
uam_status uam_z80_set_io_decode(uam_hart *hart, uint16_t mask);

/*
 * A Z80 hart's ends (uam/wire.h, uam/port.h):
 *   lines  "int"  input: /INT (UAM_Z80_LINE_INT)
 *          "nmi"  input: /NMI (UAM_Z80_LINE_NMI)
 *   ports  "inta" needs irq-ack: the interrupt acknowledge; ack(ctx, n) answers data-bus
 *                 byte n (0, then 1 and 2 for an IM 0 CALL), its low 8 bits read. Open:
 *                 the bus reads 0xFF.
 *          "reti" needs notify: called (argument 0) each time the core executes RETI.
 *                 Open: nothing is told.
 *     uam_port_join_named(m, "hart0:inta", "ctc:inta");
 */

/* True if `isa` is the Z80 descriptor. */
static inline bool uam_z80_is(const uam_isa *isa) { return isa == &uam_isa_z80; }

#endif /* UAM_ISA_Z80_H */
