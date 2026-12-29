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
extern const uam_board uam_board_ppc64_ref;   /* "ppc64-ref": 64-bit PowerPC */
extern const uam_board uam_board_avr_ref;     /* "avr-ref": 8-bit AVR (-o model=) */
extern const uam_board uam_board_avr32_ref;   /* "avr32-ref": AVR32A (UC3 class) or AVR32B (AP7 class) */
extern const uam_board uam_board_pic_ref;     /* "pic-ref": 8-bit PIC (-o model=) */
extern const uam_board uam_board_mcs51_ref;   /* "mcs51-ref": 8051 (-o model=) */
extern const uam_board uam_board_z80_ref;     /* "z80-ref": Z80 (-o model=nmos|cmos) */
extern const uam_board uam_board_xtensa_ref;  /* "xtensa-ref": Xtensa LE (-o model=lx106|lx6|lx7) */
extern const uam_board uam_board_xtensaeb_ref;/* "xtensaeb-ref": Xtensa BE */
extern const uam_board uam_board_spu_ref;     /* "spu-ref": SPUs (Cell Broadband Engine Architecture) */
extern const uam_board uam_board_pic32_ref;   /* "pic32-ref": PIC32MX, PIC32MM or PIC32MZ class MIPS */
extern const uam_board uam_board_m6502_ref;   /* "6502-ref": NMOS 6502, 2A03 or 65C02 (-o model=) */

/* Register every stock board with uam_board_register(). */
void uam_boards_register_stock(void);

/* ---- helpers for any board (stock or out of tree) ----------------------- */

#include "uam/mmio_rule.h"

#define UAM_MAX_MMIO_RULES 512

/*
 * Answer unmodelled registers with per-register rules (uam/mmio_rule.h): rule i is
 * placed on spaces[i] (spaces NULL, or that entry NULL: the machine's first space) as the
 * instrument "rule<i>-0x<addr>" over the rule's range at
 * UAM_PRIO_STUB + i, so later rules win where rules overlap, every rule wins over
 * catch-all windows and unmapped holes, and every real device wins over the rules.
 * `in` feeds INPUT rules (required if any, and must outlive the machine); when given it
 * is also registered as the extra state "mmio-input" (the record "state/mmio-input"), so
 * snapshots carry its position.
 * Before or after sealing, with the same rules when restoring a snapshot taken with
 * them. At most UAM_MAX_MMIO_RULES rules.
 */
uam_status uam_board_add_mmio_rules(uam_machine *m, uam_space *const *spaces,
                                    const uam_mmio_rule *rules, size_t n, uam_mmio_input *in);

/*
 * Publish a NS16550A's receive FIFO as the machine input `name` (machine.h): the
 * bytes are queued as if received on the line; what does not fit the FIFO's free
 * space is dropped. The stock boards publish "uart0".
 */
uam_status uam_board_add_uart_input(uam_machine *m, const char *name, uam_device *uart);

/*
 * Open the disk image that option `key` names (-o KEY=PATH) with sectors of
 * `sector_size` bytes, as the store "/KEY" of m's world (blockdev.h), which
 * frees it after its machines. Option "KEY-mode" picks how: "volatile" (the
 * default: writes stay in host memory, snapshots hold them, and the file is
 * never changed), "rw" (a persistent store: writes reach the file) or "ro".
 * *out is NULL when the option is absent; an image that cannot be opened, or
 * another mode, is UAM_ERR_INVALID, logged. An "rw" image is written through to
 * its file, which no snapshot restore undoes: the storage controller that takes
 * it (uam_ahci_attach and the like) notes that with m, so the fuzz harness, a
 * recorder and a replayer refuse the machine.
 */
#include "uam/blockdev.h"
uam_status uam_board_open_disk(uam_machine *m, const uam_board_config *cfg, const char *key,
                               uint32_t sector_size, uam_blockdev **out);

/*
 * The time of m's harts, option "clock" (-o clock=insn|unit): "insn" (the default, the
 * option absent) leaves them on the machine's instruction clock; "unit" puts each hart on
 * a cycle clock of its own (clock.h), "<hart>.clock" at the root's rate, charging one
 * cycle per instruction (uam_hart_set_unit_cost) and leaving every device where it is.
 * Several harts then keep time apart and take turns in rounds of --quantum root ticks
 * (uam_machine_set_quantum: time, not instructions, on such a machine). Any other
 * value is UAM_ERR_INVALID, logged. Before sealing; a board calls it once its harts are
 * placed.
 */
uam_status uam_board_clock_option(uam_machine *m, const uam_board_config *cfg);

#endif /* UAM_BOARDS_H */
