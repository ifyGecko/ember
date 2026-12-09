/*
 * uam/dev/mcs51_port.h - Single-byte SFRs of 8051 parts: an I/O port and a plain
 * register.
 *
 * Port (P0-P3 and the like): one byte, the output latch, 0xFF after reset as on the
 * chip. A read returns latch & pins (an input pin reads low only when driven low);
 * nothing drives the pins unless the board calls uam_mcs51_port_set_pins.
 *
 * Register: one plain byte, `reset_value` after reset, reporting each value written (and
 * the reset value, and the value a snapshot restores) through its port "value"
 * (uam/port.h), a notify whose argument is the value: a code-bank select joined to the
 * 8051 hart's "code-bank" (uam/isa/mcs51.h), say. Left open, it is a plain register (a
 * page register MOVX @Ri reads).
 */
#ifndef UAM_DEV_MCS51_PORT_H
#define UAM_DEV_MCS51_PORT_H

#include "uam/device.h"
#include "uam/machine.h"

/* A port latch in m (NULL with the reason logged). */
uam_device *uam_mcs51_port_create(uam_machine *m, const char *name);
void        uam_mcs51_port_set_pins(uam_device *dev, uint8_t pins);

/* A register in m (NULL with the reason logged). */
uam_device *uam_mcs51_reg_create(uam_machine *m, const char *name, uint8_t reset_value);

#endif /* UAM_DEV_MCS51_PORT_H */
