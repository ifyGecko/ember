/*
 * uam/gdbstub.h - gdb remote serial protocol server for one machine.
 *
 * Built on core services only: PC hooks (software/hardware breakpoints),
 * bus watchpoints (watch/rwatch/awatch, translated to physical addresses when
 * set), single-stepping by instruction budget, and the ISA's register view
 * (uam_isa.gdb, with a target description so gdb needs no configuration).
 *
 *     uam_gdb *g = uam_gdb_create(m, NULL);
 *     uam_gdb_listen(g, "1234");              blocks until gdb connects
 *     uam_stop_reason why = uam_gdb_serve(g, 0);
 *     uam_gdb_destroy(g);
 *
 * gdb: `target remote :1234`. Ctrl-C interrupts a running guest. When gdb
 * detaches, the guest keeps running to completion; when it kills, serve
 * returns UAM_STOP_REQUEST.
 *
 * A stub serves the harts of one ISA in one byte order, each a thread (id: its index + 1;
 * named by the hart's name, "info threads" shows it):
 * gdb takes one target description and one register byte order per connection. A machine
 * of harts of several ISAs, or of one ISA in both orders, takes a stub per ISA and order
 * (uam_gdb_create with a hart of each), each opened on
 * its own port (uam_gdb_open: its client connects while they are served) and all served
 * together (uam_gdb_serve_all). The machine runs while every connected client has let it
 * run (continue or step); a breakpoint, watchpoint or guard stops it for the client of
 * the processor concerned, any other stop is told to every client, and a client that
 * detaches no longer holds the machine. A kill ends the run for all (the others hear
 * X09).
 */
#ifndef UAM_GDBSTUB_H
#define UAM_GDBSTUB_H

#include "uam/machine.h"

typedef struct uam_gdb uam_gdb;

/* A stub for machine m's harts of the ISA and byte order of `of`, one of them; NULL: the
 * machine's one kind of hart (refused, with an error line, when its harts are of several
 * ISAs or orders). NULL also when `of` is not m's or its ISA has no debugger description
 * (logged). */
uam_gdb        *uam_gdb_create(uam_machine *m, uam_hart *of);
/* Listen on localhost:port (logged, naming the stub's harts - their ISA, and their byte
 * order where the ISA has either - and processors on a machine of several kinds);
 * serving accepts the client. */
uam_status      uam_gdb_open(uam_gdb *g, const char *port);
/* uam_gdb_open, then wait for the client. */
uam_status      uam_gdb_listen(uam_gdb *g, const char *port);
/* Serve the session; returns how the guest finally stopped. max_insns: the most
 * instructions every hart runs in all (0: no limit). */
uam_stop_reason uam_gdb_serve(uam_gdb *g, uint64_t max_insns);
/* Serve n stubs of one machine (at most 16) together, as above. */
uam_stop_reason uam_gdb_serve_all(uam_gdb *const *g, unsigned n, uint64_t max_insns);
void            uam_gdb_destroy(uam_gdb *g);
/* gdb's "monitor CMD" (qRcmd): fn gets CMD and returns the text to show (malloc'd, the
 * stub frees it; NULL: nothing). Without one, gdb hears the packet is not supported.
 * uam-run hands it to the monitor (uam_monitor_execute). */
typedef char *(*uam_gdb_rcmd_fn)(void *ctx, const char *cmd);
void            uam_gdb_set_rcmd(uam_gdb *g, uam_gdb_rcmd_fn fn, void *ctx);

#endif /* UAM_GDBSTUB_H */
