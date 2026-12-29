/*
 * slot_card.h - a card that sits in a slot: an ID, a periodic interrupt.
 */
#ifndef SLOT_CARD_H
#define SLOT_CARD_H

#include "uam/access.h"
#include "uam/device.h"
#include "uam/machine.h"

#define SLOT_CARD_SIZE 0x10u

/* The card, created in m, its ID register reading `id`. NULL with the reason logged. The board
 * makes it an occupant of a slot (uam/slot.h) and maps it through the slot. Line end
 * (uam/wire.h): output "irq". Registers (32 bits):
 *   0x0 ID      read-only
 *   0x4 PERIOD  ticks between two events; 0 (the reset value): none
 *   0x8 COUNT   events since the card was put in, read-only
 *   0xc STATUS  1 EVENT (write 1 to clear): irq is high while it is set */
uam_device *slot_card_create(uam_machine *m, const char *name, uint32_t id);

#endif
