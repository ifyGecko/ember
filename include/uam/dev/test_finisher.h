/*
 * uam/dev/test_finisher.h - Test finisher: lets guest test code end the run.
 *
 * A 32-bit write to offset 0 ends the simulation, with a status the device passes
 * through its port "finish":
 *   0x5555             pass   -> status 0
 *   (code << 16)|0x3333 fail  -> status code
 *   0x7777             reset  -> status -1
 * Reads return 0. The command may arrive in either half of the word (a
 * big-endian guest's store reaches the device byte-swapped).
 *
 * An 8-bit CPU cannot make that write, so single bytes command it too:
 *   0x55 at offset 0   pass   -> status 0
 *   0x77 at offset 0   reset  -> status -1
 *   code at offset 1   fail   -> status code ? code : 1
 *
 * Port ends (uam/port.h): "finish", a notify the device calls with the status (an
 * int64_t passed as uint64_t). A board joins it to the machine's stop offer, which ends
 * the run with that exit status:
 *     uam_machine_stops(m);
 *     uam_port_join_named(m, "test:finish", "stop:status");
 * Left open, a command does nothing.
 */
#ifndef UAM_DEV_TEST_FINISHER_H
#define UAM_DEV_TEST_FINISHER_H

#include "uam/device.h"
#include "uam/machine.h"

#define UAM_TEST_FINISHER_SIZE 0x1000u

/* A finisher in m (NULL with the reason logged). */
uam_device *uam_test_finisher_create(uam_machine *m, const char *name);

#endif /* UAM_DEV_TEST_FINISHER_H */
