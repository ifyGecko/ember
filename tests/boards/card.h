/*
 * card.h - A card for a slot (uam/slot.h), and the control a guest changes a slot with
 * (card.c). ember's tests only: rv32-test -o slot=1, the determinism tester's world "slots",
 * tests/unit/test_slot.c.
 *
 * "test,card": an id, a counter driven by a timer, an interrupt, a memory of its own that the
 * board maps. Registers (32-bit):
 *   0x00 ID      read only
 *   0x04 CTRL    bit 0: run (a tick every PERIOD ticks of the machine's clock, from the
 *                write on), bit 1: interrupts
 *   0x08 PERIOD  ticks, at least 1 (0 is taken as 1); 1000 after a reset
 *   0x0C COUNT   read only: the ticks since the reset
 *   0x10 STATUS  bit 0: a tick since it was last cleared; writing 1 clears it, and the
 *                interrupt
 *   0x14 TOTAL   read only: the ticks since the machine was built, resets and time out of
 *                the slot notwithstanding: what survives being unplugged
 *   0x18 HOLD    read only: the level of the input "hold"
 * Line ends: output "irq" (STATUS while interrupts are on), input "hold" (high: a tick
 * counts nothing). Port ends: "total" offers TOTAL (uam_port_value), "tick" needs a
 * uam_port_notify, told COUNT at each tick, optional. Each tick writes COUNT to the last
 * word of the card's memory, where one was given (test_card_memory). Its detach op cancels
 * the timer and stops it; it leaves the interrupt output as it stands, since the slot no
 * longer passes it on.
 *
 * "test,slot-control": changes a slot when the guest asks, and tells it of changes.
 *   0x00 REQUEST write k: put occupant k in (from 1, in the order declared; 0: take out)
 *                DELAY ticks after the write (uam_slot_request); reads what is in
 *   0x04 DELAY   ticks
 *   0x08 PRESENT read only: the level of the input "present"
 *   0x0C CHANGES the changes of that level since the reset; any write clears the interrupt
 *   0x10 TOTAL   read only: what the slot's port offers (the card's TOTAL), 0xFFFFFFFF while
 *                nothing is joined
 *   0x14 HOLD    drives the output "hold"
 *   0x18 TICKS   read only: the notices taken at "tick" since the reset
 * Line ends: input "present", outputs "hold" and "irq" (a change of "present" not yet
 * acknowledged). Port ends: "total" needs a uam_port_value, "tick" offers a uam_port_notify.
 */
#ifndef UAM_TEST_CARD_H
#define UAM_TEST_CARD_H

#include "uam/machine.h"
#include "uam/slot.h"

#define TEST_CARD_SIZE     0x100u
#define TEST_CARD_RAM_SIZE 0x1000u

enum {
    TEST_CARD_ID = 0x00, TEST_CARD_CTRL = 0x04, TEST_CARD_PERIOD = 0x08, TEST_CARD_COUNT = 0x0C,
    TEST_CARD_STATUS = 0x10, TEST_CARD_TOTAL = 0x14, TEST_CARD_HOLD = 0x18,
};
enum {
    TEST_SLOTCTL_REQUEST = 0x00, TEST_SLOTCTL_DELAY = 0x04, TEST_SLOTCTL_PRESENT = 0x08,
    TEST_SLOTCTL_CHANGES = 0x0C, TEST_SLOTCTL_TOTAL = 0x10, TEST_SLOTCTL_HOLD = 0x14,
    TEST_SLOTCTL_TICKS = 0x18,
};

/* Not mapped, not in a slot: the caller's to do. NULL, logged. */
uam_device *test_card_create(uam_machine *m, const char *name, uint32_t id);
/* Where its memory is: TEST_CARD_RAM_SIZE bytes at base of sp, which the caller maps. */
void        test_card_memory(uam_device *card, uam_space *sp, uint64_t base);
/* A card that runs by itself: each reset starts it with this period, and each tick turns
 * the interrupt output over (a machine whose guest programs nothing). */
void        test_card_autorun(uam_device *card, uint64_t period);
uint64_t    test_card_total(uam_device *card);

uam_device *test_slotctl_create(uam_machine *m, const char *name, uam_slot *s);

/* A slot `name` with two cards, "card" and "card2" (ids 0xCA2D0001 and 0xCA2D0002), of which
 * the first is in at power-on: their registers at base, their memories ("card-ram",
 * "card2-ram") at base + TEST_CARD_RAM_SIZE, all of sp; line ends "irq" (idle 0) and
 * "hold" (idle 1), port ends "total" (offers) and "tick" (needs). The board joins the slot's
 * ends. NULL, logged. */
uam_slot   *test_card_slot(uam_machine *m, const char *name, uam_space *sp, uint64_t base);

#endif /* UAM_TEST_CARD_H */
