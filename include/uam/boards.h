/*
 * uam/boards.h - The stock boards shipped with UAM.
 *
 * Kept out of the core library: a program that only needs its own board does
 * not link these (or their ISAs and devices). uam-run registers them all.
 */
#ifndef UAM_BOARDS_H
#define UAM_BOARDS_H

#include "uam/machine.h"

extern const uam_board uam_board_rv32_ref;    /* "rv32-ref": RV32IMAC */
extern const uam_board uam_board_mips_ref;    /* "mips-ref": MIPS32 big-endian */
extern const uam_board uam_board_mipsel_ref;  /* "mipsel-ref": MIPS32 little-endian */
extern const uam_board uam_board_arm_ref;     /* "arm-ref": ARMv7-A (ARM + Thumb-2) */
extern const uam_board uam_board_armeb_ref;   /* "armeb-ref": ARMv7-A big-endian (BE8) */
extern const uam_board uam_board_x86_64_ref;  /* "x86_64-ref": x86-64 PC of generic components */
extern const uam_board uam_board_ppc_ref;     /* "ppc-ref": 32-bit PowerPC */
extern const uam_board uam_board_avr_ref;     /* "avr-ref": 8-bit AVR (-o model=) */
extern const uam_board uam_board_avr32_ref;   /* "avr32-ref": AVR32A (UC3 class) or AVR32B (AP7 class) */
extern const uam_board uam_board_pic_ref;     /* "pic-ref": 8-bit PIC (-o model=) */
extern const uam_board uam_board_mcs51_ref;   /* "mcs51-ref": 8051 (-o model=) */
extern const uam_board uam_board_z80_ref;     /* "z80-ref": Z80 (-o model=nmos|cmos) */
extern const uam_board uam_board_xtensa_ref;  /* "xtensa-ref": Xtensa LE (-o model=lx106|lx6|lx7) */
extern const uam_board uam_board_xtensaeb_ref;/* "xtensaeb-ref": Xtensa BE */
extern const uam_board uam_board_pic32_ref;   /* "pic32-ref": PIC32MX, PIC32MM or PIC32MZ class MIPS */
extern const uam_board uam_board_m6502_ref;   /* "6502-ref": NMOS 6502, 2A03 or 65C02 (-o model=) */

/* Register every stock board with uam_board_register(). */
void uam_boards_register_stock(void);

/* ---- helpers for any board (stock or out of tree) ----------------------- */

#include "uam/dev/mmio_stub.h"

#define UAM_MAX_MMIO_RULES 512

/*
 * Answer unmodelled registers with per-register rules (uam/dev/mmio_stub.h): one
 * stub device per rule, added to the machine and mapped over the rule's range at
 * UAM_PRIO_STUB + i in the CPU's byte order, so later rules win where rules
 * overlap, every rule wins over catch-all windows and unmapped holes, and every
 * real device wins over the rules. Devices are named "rule@0xADDR" ("#n" on
 * duplicates). `in` feeds INPUT rules (required if any, and must outlive the
 * machine); when given it is also registered as the extra state "mmio-input", so
 * snapshots carry its position. Call after the board is built, with the same rules
 * when restoring a snapshot taken with them. At most UAM_MAX_MMIO_RULES rules.
 */
uam_status uam_board_add_mmio_rules(uam_machine *m, const uam_mmio_rule *rules, size_t n,
                                    uam_mmio_input *in);

/*
 * Publish a NS16550A's receive FIFO as the machine input `name` (machine.h): the
 * bytes are queued as if received on the line; what does not fit the FIFO's free
 * space is dropped. The stock boards publish "uart0".
 */
uam_status uam_board_add_uart_input(uam_machine *m, const char *name, uam_device *uart);

/*
 * Open the disk image that option `key` names (-o KEY=PATH) with sectors of
 * `sector_size` bytes. Option "KEY-mode" picks how: "rw" (the default),
 * "ro", or "volatile" (writes stay in host memory, and snapshots hold them:
 * blockdev.h). *out is NULL when the option is absent; an image that cannot be
 * opened is UAM_ERR_INVALID. An "rw" image is written through to its file,
 * which no snapshot restore undoes: it is noted on m
 * (uam_machine_note_unrestorable), so the fuzz harness refuses the machine.
 */
#include "uam/blockdev.h"
uam_status uam_board_open_disk(uam_machine *m, const uam_board_config *cfg, const char *key,
                               uint32_t sector_size, uam_blockdev **out);

#endif /* UAM_BOARDS_H */
