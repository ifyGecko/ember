/*
 * uam/wire.h - Wires: a brick's named line ends, and the joins a board draws between them.
 *
 * A line end is a named output or input of a brick. A brick publishes its ends while it
 * is created (a device in its create function, a hart in its ISA module's init), and the
 * names are part of its header: an output is a uam_signal the brick drives (signal.h), an
 * input is a sink, its context and an input number.
 *
 *     uam_line_out(&dev->brick, "irq", &u->irq);
 *     uam_line_ins(&dev->brick, "in", plic_input, p, 0, 32);      // "in0" .. "in31"
 *
 * A board joins an output to an input with a wire, by handle or by path:
 *
 *     uam_wire(uam_line_of(uart, "irq"), uam_line_of(plic, "in10"));
 *     uam_wire_named(m, "uart0:irq", "plic:in10");
 *
 * A line's path is `brick:line` inside a machine and `machine/brick:line` in a world.
 * A wire is recorded and carried out when the world is sealed (world.h), with the other
 * line joins and in the order recorded: the output's signal is connected to the input's
 * sink (uam_signal_connect, which hands the sink the line's level then). One output into
 * one input is the level wire: a direct call from the driver to the sink, no object
 * between them, the cost of a signal.
 *
 * Sealing refuses, each as a fit refusal naming both ends by path: an output wired twice,
 * an input wired twice, an end of another machine than the output's, and a wire drawn
 * from an input or into an output. A wire drawn after sealing is refused (UAM_ERR_SEALED).
 *
 * Two wire bricks do what boards otherwise write sinks for. Both are bricks of kind wire,
 * placed and named like any brick, and hold no state of their own: each computes from
 * the levels its drivers hold, so a machine that uses one saves what it saved without it,
 * and after a snapshot restore the machine sets their outputs from the restored drivers
 * (without calling a sink: the sinks restored their own state).
 *
 *   uam_wire_or      ends "in" (takes any number of wires) and "out": out is high while
 *                    any output wired to in is high.
 *   uam_wire_fanout  ends "in" and "out" (takes any number of wires): every input wired
 *                    to out is driven with in's level, in the order the wires were drawn,
 *                    each through a signal of its own (it sees changes only).
 *
 * Every end of a brick can be listed with its level and what it is wired to, for tools.
 *
 * Dependencies: common.h, brick.h, signal.h.
 */
#ifndef UAM_WIRE_H
#define UAM_WIRE_H

#include "uam/brick.h"
#include "uam/common.h"
#include "uam/signal.h"

typedef struct uam_line uam_line;

/*
 * Publishing, in a brick's create function (a device), or its ISA module's init (a hart).
 * Each end has a name unique among the brick's ends, [a-z0-9_.-]+. A duplicate name, an
 * invalid one, or publishing once the world is sealed is refused with an error line; a
 * brick placed in no machine (a register view) publishes nothing. The brick owns its ends,
 * which go with it.
 *
 * uam_line_outs publishes n outputs STEM0 .. STEM<n-1> over lines[0 .. n); uam_line_ins n
 * inputs STEM0 .. STEM<n-1>, into sink with the input numbers first .. first + n - 1.
 */
void uam_line_out(uam_brick *b, const char *name, uam_signal *line);
void uam_line_in(uam_brick *b, const char *name, uam_signal_sink sink, void *ctx,
                 unsigned input);
void uam_line_outs(uam_brick *b, const char *stem, uam_signal *lines, unsigned n);
void uam_line_ins(uam_brick *b, const char *stem, uam_signal_sink sink, void *ctx,
                  unsigned first, unsigned n);

/*
 * For a board. uam_line_of: brick b's end called `name`, or NULL with an error line (no
 * brick, no such end). uam_wire: a wire from output `out` to input `in`, recorded in out's
 * machine; UAM_ERR_INVALID (logged) for a NULL end, UAM_ERR_SEALED after sealing.
 * uam_wire_named: the same by paths in machine m, "brick:line" (or "machine/brick:line"
 * in m's world); UAM_ERR_INVALID when a path names no end.
 */
uam_line  *uam_line_of(uam_brick *b, const char *name);
uam_status uam_wire(uam_line *out, uam_line *in);
uam_status uam_wire_named(uam_machine *m, const char *out, const char *in);

/* The two wire bricks, placed in m under `name` (brick type "wired-or", "fan-out"). NULL,
 * logged, as for any placing: a name not valid or taken, the world sealed, no memory. */
uam_brick *uam_wire_or(uam_machine *m, const char *name);
uam_brick *uam_wire_fanout(uam_machine *m, const char *name);

/*
 * Listing a brick's ends, in the order published.
 *
 * uam_line_level: an output's level (a fan-out's out: its in's); an input's, the level of
 * the outputs wired to it (an OR of them where several are; 0 with none). uam_line_npeers
 * and uam_line_peer: the ends it is wired to (an output: the inputs, an input: the
 * outputs), in the order the wires were drawn, whether or not sealing has carried them
 * out. uam_line_path writes "brick:line" into buf and returns buf.
 */
unsigned    uam_brick_nlines(const uam_brick *b);
uam_line   *uam_brick_line_at(const uam_brick *b, unsigned i);     /* NULL beyond the last */
const char *uam_line_name(const uam_line *l);
uam_brick  *uam_line_brick(const uam_line *l);
bool        uam_line_is_out(const uam_line *l);
int         uam_line_level(const uam_line *l);
unsigned    uam_line_npeers(const uam_line *l);
uam_line   *uam_line_peer(const uam_line *l, unsigned i);          /* NULL beyond the last */
const char *uam_line_path(const uam_line *l, char *buf, size_t n);

#endif /* UAM_WIRE_H */
