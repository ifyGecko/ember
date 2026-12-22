/*
 * uam/dev/i8042.h - 8042-compatible PS/2 keyboard controller with a keyboard
 * and a mouse attached.
 *
 * Views, mapped by the board:
 *   uam_i8042_data(dev)     1 byte: data (PC: port 0x60)
 *   uam_i8042_cmd(dev)      1 byte: status (read), command (write) (PC: 0x64)
 *
 * Controller: the configuration byte (0x20/0x60), self tests (0xAA, 0xAB,
 * 0xA9), keyboard/mouse interface enable and disable (0xAD/0xAE, 0xA7/0xA8),
 * the output port (0xD0/0xD1: bit 0 low resets the system, bit 1 is the A20
 * gate; 0xDD/0xDF turn A20 off/on), writes to the
 * keyboard/mouse output buffers (0xD2/0xD3), commands to the mouse (0xD4),
 * and output-line pulses (0xF0-0xFF; 0xFE resets). Keyboard: reset, identify,
 * enable/disable, LEDs, typematic, scan-code set (2 native; the controller
 * translates to set 1 when configuration bit 6 is set), echo. Mouse: reset,
 * identify, enable/disable and the parameter commands; movement reports only of an input
 * stream's events (below).
 *
 * The host types through uam_i8042_key (set-2 scan codes) or
 * uam_i8042_type (ASCII text), or the board gives the controller an input stream
 * (uam/input.h) with uam_i8042_take_input before sealing. Its device 0's events then reach
 * the guest: a key event as the key's set-2 scan codes, as the keyboard sends them (make;
 * 0xF0 and the code for a release; 0xE0 first for the extended keys; print screen and
 * pause as their sequences, pause sending nothing on release), translated to set 1 when
 * configuration bit 6 is set, and dropped, as a keyboard drops keys, while the keyboard
 * does not scan or its interface is off; a button (0 left, 1 right, 2 middle) or a motion
 * along X or Y as a 3-byte movement report of the mouse (buttons, X, Y up positive, each
 * clamped to -256..255 with its overflow bit), only while the mouse reports (0xF4) and its
 * interface is on, otherwise dropped (the buttons' state kept). A wheel, an axis and other
 * devices' events are passed over. The controller takes events while its output queue has
 * room for the longest sequence of each (8 bytes), so nothing is lost to an overrun; the
 * rest waits in the stream until the guest reads the data port. Without a stream none of
 * this runs, and the controller saves what it saved before.
 *
 * Line ends (uam/wire.h): outputs "kbd" (the keyboard's interrupt, PC: IRQ 1), "aux"
 * (the mouse's, PC: IRQ 12), "reset" (pulsed for a system reset) and "a20" (output port
 * bit 1, the A20 gate: high = on).
 */
#ifndef UAM_DEV_I8042_H
#define UAM_DEV_I8042_H

#include "uam/device.h"
#include "uam/input.h"
#include "uam/machine.h"
#include "uam/signal.h"

/* A controller in m (NULL with the reason logged). */
uam_device *uam_i8042_create(uam_machine *m, const char *name);
uam_device *uam_i8042_data(uam_device *dev);   /* the device itself */
uam_device *uam_i8042_cmd(uam_device *dev);
/* Queue keyboard bytes as the keyboard sends them (set-2 scan codes:
 * make codes, 0xF0 break prefixes, 0xE0 extended prefixes). */
void        uam_i8042_key(uam_device *dev, const uint8_t *codes, size_t n);
/* Type printable ASCII, '\n' and '\b' (make and break of each key, with
 * Shift where needed). Returns the number of characters it could type. */
size_t      uam_i8042_type(uam_device *dev, const char *text, size_t n);
/* Take key and pointer events from `in` (above), before sealing: the controller takes the
 * stream when sealed. UAM_ERR_INVALID: dev or in is NULL. */
uam_status  uam_i8042_take_input(uam_device *dev, uam_input *in);

#endif /* UAM_DEV_I8042_H */
