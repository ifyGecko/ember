/*
 * uam/world.h - The world: the machines a board builds.
 *
 * A board fills a world (uam_board.build): it creates its machines in it, by name
 * (uam_machine_new; a board of one machine names it "main"), and places their bricks.
 * Whoever asked for the board makes the world, hands it to `build`, and frees it whatever
 * `build` returned:
 *
 *     uam_world   *w = uam_world_new();
 *     uam_status   st = board->build(w, &cfg);
 *     ...                                   (st == UAM_OK: run uam_world_machine(w, 0))
 *     uam_world_free(w);
 *
 * A program without a board (a unit test) is the same few lines:
 *
 *     uam_world   *w = uam_world_new();
 *     uam_machine *m = uam_machine_new(w, "main");
 *     uam_hart    *h = uam_machine_add_hart(m, "hart0", &uam_isa_rv32);
 *     uam_space_map_ram(uam_machine_space(m), "ram", 0x80000000, 1 << 20);
 *     uam_machine_reset(m, 0x80000000);
 *     uam_machine_run(m, 1000);
 *     uam_world_free(w);
 *
 * Names. A machine's name is unique in its world and follows the brick name rule
 * ([a-z0-9_.-]+). A brick's path is "machine/brick"; where the world has one machine,
 * "brick" alone names a brick of it.
 *
 * Links. The machines of a world talk over the world's hub (uam/link.h): a board gives a
 * machine link ports (uam_machine_add_link_port), which makes the machine's node, named
 * after the machine and held by the world, and configures the hub through
 * uam_world_link_hub (time mode, buses and their media). Once the board is built, the
 * caller binds the nodes to their machines and attaches them to the hub
 * (uam_world_bind_links), then runs the machines in turn (uam_world_run):
 *
 *     uam_world *w = uam_world_new();
 *     board->build(w, &cfg);                    (ports: uam_machine_add_link_port)
 *     uam_world_bind_links(w);
 *     uam_world_run(w, UAM_LINK_NEVER);
 *     uam_world_free(w);
 *
 * A node of the caller's own reaches a hub in another process instead (uam/host.h:
 * uam_link_node_connect, the runner's --link); a machine may have both, each node
 * bound to it once.
 *
 * Dependencies: machine.h, link.h.
 */
#ifndef UAM_WORLD_H
#define UAM_WORLD_H

#include "uam/link.h"
#include "uam/machine.h"

/* An empty world; NULL when out of memory. A macro: it passes the layout the caller was
 * compiled with (the ABI handshake, machine.h). */
uam_world   *uam_world_new_abi(const uam_abi_layout *abi);
#define uam_world_new() uam_world_new_abi(UAM_ABI_LAYOUT)
/* Free the world: its machines in the reverse order they were created, each with every
 * brick it holds, the last placed first. NULL: nothing. */
void         uam_world_free(uam_world *w);

/*
 * A machine of the world, called `name`, with no brick yet: the board places its harts
 * (uam_machine_add_hart), maps its address space and creates its devices. NULL, with
 * the reason logged: the name is not one, or the world has a machine of that name already
 * (the line names both). A macro, like uam_world_new.
 */
uam_machine *uam_machine_new_abi(uam_world *w, const char *name, const uam_abi_layout *abi);
#define uam_machine_new(w, name) uam_machine_new_abi((w), (name), UAM_ABI_LAYOUT)

/* The machines in the order created: how many, and machine i (NULL beyond the last). */
unsigned     uam_world_nmachines(const uam_world *w);
uam_machine *uam_world_machine(uam_world *w, unsigned i);
/* The world a machine is in. */
uam_world   *uam_machine_world(const uam_machine *m);

/* The brick at `path`: "machine/brick", or "brick" in a world of one machine. NULL: none. */
uam_brick   *uam_world_find(uam_world *w, const char *path);

/* ---- links between the machines of a world ---------------------------------------- */

/*
 * A link port of machine m called `name`, on bus `bus` of the world's hub, its messages
 * taking `latency` picoseconds to arrive (uam_link_node_add_port): the first one makes
 * m's node, named after m (the hub's ties are broken by it) and freed with the world.
 * A device takes the port with uam_link_port_set_frontend. NULL, with the reason logged:
 * a port of that name already, a name too long, the links already bound.
 */
uam_link_port *uam_machine_add_link_port(uam_machine *m, const char *name, const char *bus,
                                         uint64_t latency);
/* What one of m's ticks is worth on its links: ticks per emulated second (0, the default:
 * 100 M). Set before the links are bound. */
void           uam_machine_set_link_tick_hz(uam_machine *m, uint64_t tick_hz);
/* m's node in its world (NULL: m has no link port). */
uam_link_node *uam_machine_link_node(const uam_machine *m);

/* The world's hub, made when first asked for with the defaults (no time kept): configure
 * it (uam_link_hub_set_config, _add_bus, _set_medium) before the links are bound. NULL
 * when out of memory. */
uam_link_hub  *uam_world_link_hub(uam_world *w);
/* Bind every machine's node to its machine (uam_link_node_bind, at the machine's tick
 * rate) and attach it to the world's hub, in the order the machines were created. Once,
 * after `build` and before the first run or snapshot; a world without link ports has
 * nothing to do. An error stops at the machine it names. */
uam_status     uam_world_bind_links(uam_world *w);
/*
 * To go back to a snapshot of every machine (each taken between two runs of the world):
 * uam_world_unlink detaches the nodes from the hub, which forgets them and keeps its
 * configuration and buses; restore the machines; uam_world_relink attaches the nodes
 * again, where the snapshots left them, and the world's turns start afresh (no machine
 * counts as stopped). The hub keeps nothing a snapshot would hold.
 */
void           uam_world_unlink(uam_world *w);
uam_status     uam_world_relink(uam_world *w);

/*
 * Run the machines of the world in turn on this thread: in a timed mode each up to its
 * grant, the one furthest behind first; with no time kept, `slice` instructions at a time
 * (uam_world_set_slice; 4096 unless set), so the result is deterministic in every mode.
 * Until every machine has stopped or waits for a message that cannot come (true), or until
 * all have reached `until_time` in the hub's unit (UAM_LINK_NEVER: no bound; false). Can
 * be called again. Every machine takes part and needs a link port and the links bound;
 * otherwise nothing runs (an error line, true). uam_world_reason: why machine i stopped
 * (UAM_STOP_NONE while it runs or waits).
 */
bool            uam_world_run(uam_world *w, uint64_t until_time);
void            uam_world_set_slice(uam_world *w, uint64_t insns);
uam_stop_reason uam_world_reason(const uam_world *w, unsigned i);

/*
 * Give a node its machine: the machine's clock at `tick_hz` ticks per emulated
 * second (0: 100 M, the host loop's default rate), the node's state in the
 * machine's snapshots (as "link-NAME", NAME being the node's; a further node
 * of the same name as "link-NAME#2", in the order bound), and one named input
 * per port, unless the machine already has an input of that name
 * (uam_machine_add_input, under the port's name) that hands the guest a block
 * of bytes as messages - see uam_link_input_deliver. Call it once the board is
 * built and before the first snapshot. The node must outlive the machine's devices
 * (free the world first, then the node). For a node of the caller's own (the runner's
 * --link node, which reaches a hub in another process); a machine's node in its world
 * is bound by uam_world_bind_links.
 */
uam_status uam_link_node_bind(uam_link_node *n, uam_machine *m, uint64_t tick_hz);
/* The named input of a port (ctx is the uam_link_port): the bytes are records,
 * each a 16-bit little-endian length followed by that many payload bytes, and
 * each becomes one UAM_LINK_DATA message handed to the port at once, in order.
 * A record that runs past the end takes what is left; bytes too few to hold a
 * length (a whole input of one or none, or one byte behind the last record)
 * are one message themselves: no byte of an input goes unused. */
uam_status uam_link_input_deliver(void *ctx, uam_machine *m, const uint8_t *data,
                                  size_t len);

#endif /* UAM_WORLD_H */
