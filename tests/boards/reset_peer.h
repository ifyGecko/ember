/*
 * reset_peer.h - A test device that resets another machine of its world (tests/unit/
 * test_remote.c): a timer every `period` ticks of its machine's clock calls
 * uam_machine_reset on the peer while the peer is in a run of its own (on the turn runner,
 * only inside a remote window's catch-up of its machine, run for the peer's access), and
 * counts the calls and those refused. With `try` false it counts and calls nothing.
 */
#ifndef TEST_RESET_PEER_H
#define TEST_RESET_PEER_H

#include "uam/machine.h"

typedef struct reset_peer reset_peer;

reset_peer *reset_peer_new(uam_machine *m, const char *name, uam_machine *peer, uint64_t entry,
                           uint64_t period, bool try);
/* Calls made (the peer in a run), and calls refused (UAM_ERR_INVALID). */
unsigned reset_peer_tried(const reset_peer *d);
unsigned reset_peer_refused(const reset_peer *d);

#endif
