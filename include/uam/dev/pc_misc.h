/*
 * uam/dev/pc_misc.h - Small PC platform registers.
 *
 *   uam_pc_sysctl_create   System Control Port A (PC: port 0x92). Bit 0
 *                          (fast reset) pulses the reset line on a 0->1
 *                          write; bit 1 ("fast A20") drives the A20 line.
 *   uam_a20_gate_create    The A20 gate: enable inputs (port 92's bit 1, the
 *                          keyboard controller's output port bit 1, ...;
 *                          input n through uam_a20_gate_input) and the
 *                          processor's A20M# output, high (A20 masked) while
 *                          no input enables A20.
 *   uam_postcode_create    POST-code latch (PC: port 0x80): the last byte
 *                          written reads back. A code that differs from the
 *                          last one is logged at info level, a repeat (an
 *                          I/O delay write) at debug level.
 *   uam_master_abort_create  Unclaimed accesses: reads all ones; the first
 *                          access to each place is logged (warning).
 *   uam_smi_port_create    Software SMI port (PC: port 0xB2): every write
 *                          keeps the byte and pulses the output line, which
 *                          the board wires to the processors' SMI# - the
 *                          SMI is raised by the OUT itself, as a chipset's
 *                          I/O trap does. Reads return the last byte.
 *   uam_debugcon_create    Debug console port: bytes written go to a
 *                          character device; reads return `read_val`. The
 *                          board maps it where its firmware writes debug
 *                          output, if anywhere.
 * Line ends (uam/wire.h): port 92's outputs "reset" and "a20"; the A20 gate's inputs
 * "in0" .. "in7" and output "a20m"; the SMI port's output "smi".
 * Each creates its device in the machine it is given, under the name given (NULL with
 * the reason logged).
 */
#ifndef UAM_DEV_PC_MISC_H
#define UAM_DEV_PC_MISC_H

#include "uam/chardev.h"
#include "uam/device.h"
#include "uam/machine.h"
#include "uam/signal.h"

uam_device *uam_pc_sysctl_create(uam_machine *m, const char *name);
uam_signal *uam_pc_sysctl_reset_line(uam_device *dev);
uam_signal *uam_pc_sysctl_a20_line(uam_device *dev);

uam_device *uam_a20_gate_create(uam_machine *m, const char *name);
void        uam_a20_gate_input(void *gate, unsigned n, int level);   /* signal sink, n < 8 */
uam_signal *uam_a20_gate_a20m_line(uam_device *dev);

uam_device *uam_postcode_create(uam_machine *m, const char *name);
uint8_t     uam_postcode_last(uam_device *dev);

uam_device *uam_debugcon_create(uam_machine *m, const char *name, uam_chardev *out,
                                uint8_t read_val);

uam_device *uam_smi_port_create(uam_machine *m, const char *name);
uam_signal *uam_smi_port_line(uam_device *dev);

/* Master abort: what a PC returns for an access no device claims. Reads are
 * all ones, writes are dropped. Boards install it as the bus's unmapped device.
 * All ones reads like an absent device to firmware, which then quietly takes
 * another path, so the first access to each place - a 4 KiB memory page, or an
 * I/O port - is logged as a warning, and the most frequent places are listed
 * when the device is destroyed (the end of the run). Up to 256 places are
 * reported; further ones are only counted. */
uam_device *uam_master_abort_create(uam_machine *m, const char *name);
/* Name the window [base, base + size) in the log: an access there is reported
 * as "<what> +offset", e.g. what = "I/O port" for a PC board's port space.
 * `per_address`: each address is its own place (ports), else each 4 KiB page.
 * Up to 4 windows; false if there is no room. */
bool        uam_master_abort_name_window(uam_device *dev, uint64_t base, uint64_t size,
                                         const char *what, bool per_address);

#endif /* UAM_DEV_PC_MISC_H */
