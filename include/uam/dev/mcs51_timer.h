/*
 * uam/dev/mcs51_timer.h - The 8051's Timer 0 and Timer 1 and the TCON register they
 * share with the external interrupts INT0 and INT1: the timer block every 8051 has.
 *
 * Register map (offsets from base; map it at SFR 0x88), bytes:
 *   0 TCON  TF1 TR1 TF0 TR0 IE1 IT1 IE0 IT0
 *   1 TMOD  GATE C/T M1 M0 (Timer 1, high nibble; Timer 0, low nibble)
 *   2 TL0   3 TL1   4 TH0   5 TH1
 * Modes 0 (13 bits), 1 (16 bits), 2 (8 bits, reloaded from THx) and 3 (Timer 0 as two
 * 8-bit timers, TH0 run by TR1 and setting TF1; Timer 1 stopped). A timer counts one
 * per cycle of its clock (uam_device_clock: a machine cycle when the board joins it to
 * the hart's cycle clock, one instruction on the machine's instruction clock) while TRx
 * is set and, with GATE, INTx is high; as a counter (C/T) it counts the falling edges of
 * its T pin, which nothing drives here, so it does not count. INTx: with ITx set a
 * falling edge sets IEx, which taking the interrupt clears; with ITx clear IEx follows
 * the pin (low = request).
 *
 * Interrupt lines, in the 8051's source order: IE0, TF0, IE1, TF1 (the ends below). Wire
 * line k to the core's source k and join the core's acknowledge of that source to the
 * timer's offer of the same name, which clears TF0/TF1 and edge-triggered IE0/IE1 as the
 * 8051 does when the source is taken.
 *
 * Line ends (uam/wire.h): outputs "ie0", "tf0", "ie1", "tf1" (the sources in the 8051's
 * order: wire each to the core's source of that number); inputs "int0" and "int1", the
 * INT0 and INT1 pins (level 1 high, idle; 0 low, asserted). Port ends (uam/port.h): offers
 * "ie0", "tf0", "ie1", "tf1", notify ends (the argument is not read) that acknowledge the
 * source of that name: join the core's "ack<k>" to each.
 */
#ifndef UAM_DEV_MCS51_TIMER_H
#define UAM_DEV_MCS51_TIMER_H

#include "uam/device.h"
#include "uam/machine.h"
#include "uam/signal.h"

#define UAM_MCS51_TIMER_SIZE 6u

/* The timers in m, counting on the device's clock: m's unless the board joins them to
 * another (uam_device_set_clock). NULL with the reason logged. */
uam_device *uam_mcs51_timer_create(uam_machine *m, const char *name);
/* Drive pin INTn (n = 0, 1): level 1 high (idle), 0 low (asserted). For uam_signal
 * connections the input is the pin number. */
void        uam_mcs51_timer_int_pin(void *dev, unsigned n, int level);

#endif /* UAM_DEV_MCS51_TIMER_H */
