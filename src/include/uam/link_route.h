/*
 * link_route.h - The hub's routing table (link_hub.c), internal: what a send from each
 * port of a node of this process reaches, read when a world is sealed (REDESIGN 22.4).
 *
 * A world's hub routes between nodes of one process. Its table is made once the members
 * stand (uam_link_hub_routes_seal: at sealing, and again after uam_world_relink); from
 * then on a send on a broadcast or point-to-point bus reads it and writes nothing of the
 * hub, so senders on several threads share it read-only. Arbitrated and custom buses keep
 * the hub's own way (they hold and settle in the hub). Any change of members, ports or
 * buses drops the table: sends take uam_link_hub_msg's way until it is made again.
 */
#ifndef UAM_LINK_ROUTE_H
#define UAM_LINK_ROUTE_H

#include "uam/link.h"

/* How a message reaches node `to`'s port instead of uam_link_node_input on the sender's
 * thread: a crossing queue's put (the world's crossings, turn_runner.c). The message and
 * its data are the sender's until the call returns. */
typedef void (*uam_link_put_fn)(void *ctx, uam_link_node *to, unsigned port,
                                const uam_link_msg *m);

/* Make the table from the members as they stand. false: none made (no member, a member of
 * another process, whose time the hub keeps, or out of memory). */
bool uam_link_hub_routes_seal(uam_link_hub *h);
void uam_link_hub_routes_drop(uam_link_hub *h);
bool uam_link_hub_routed(const uam_link_hub *h);
/* Whether a send of member `from` can reach member `to` through the table. */
bool uam_link_hub_routes_to(const uam_link_hub *h, unsigned from, unsigned to);
/* What member `from` sends member `to` goes through put(ctx, ...) (NULL: delivered at
 * once). Between sealing and the first run, with the table made. */
/* The medium of bus `bus` (a bus not declared yet: UAM_LINK_BROADCAST, as a port naming it
 * makes it). */
uam_link_medium uam_link_hub_bus_medium(const uam_link_hub *h, const char *bus);
void uam_link_hub_route_via(uam_link_hub *h, unsigned from, unsigned to, uam_link_put_fn put,
                            void *ctx);

/* What the hub holds for a time (messages on an arbitrated bus not yet settled), for a
 * world's snapshot (snapshot.c): how many, and the i-th in the order held (its bus's name,
 * its sender's member name and port, the message as held: its data the hub's, valid until
 * the hub changes). Drop all (the hub as if it held nothing), and hold one again by names
 * (UAM_ERR_INVALID: no such bus, no live member of that name with that port on it; m NULL:
 * only that checked). */
unsigned   uam_link_hub_held_count(const uam_link_hub *h);
bool       uam_link_hub_held_get(const uam_link_hub *h, unsigned i, const char **bus,
                                 const char **member, unsigned *port, uam_link_msg *m);
void       uam_link_hub_held_drop(uam_link_hub *h);
uam_status uam_link_hub_held_put(uam_link_hub *h, const char *bus, const char *member,
                                 unsigned port, const uam_link_msg *m);

/* Whether a port of node n keeps its state in `ctx` (uam_link_port_set_state): for a chardev or
 * netdev on a link port (host.h) its stream, so whether n's messages are that stream's input. */
bool       uam_link_node_feeds(const uam_link_node *n, const void *ctx);
/* The same of one port. */
bool       uam_link_port_feeds(const uam_link_port *p, const void *ctx);

/* n's place among the nodes bound to its machine, 0 the first (uam_link_node_bind): the order
 * in which nodes with a delivery at one tick hand theirs over. */
void       uam_link_node_set_rank(uam_link_node *n, unsigned rank);

/* Whether n is connected to a hub outside this process (its transport is neither the in-process
 * hub's nor a replay's): what it hears then comes from no machine of the run. */
bool       uam_link_node_outside(const uam_link_node *n);

/* The nodes bound to machine m (uam_link_node_bind, world.h: the world's own and its caller's),
 * in the order bound: the i-th, NULL past the last. */
struct uam_machine;
uam_link_node *uam_machine_bound_node(const struct uam_machine *m, unsigned i);

/* Its name among them: the node's own, with "#2" and on for a later one of that name (what its
 * state record is called after "link-"). NULL: not bound to m. */
const char    *uam_machine_bound_name(const struct uam_machine *m, const uam_link_node *n);

/* ---- under a recorder or a replayer (record.c, REDESIGN 25.7) -------------------------- */

/* The type of the transport a replayer connects a node with. */
#define UAM_LINK_REPLAY "replay"

/*
 * What stands between a node's transport and the node while its input is recorded: the
 * recorder's, set by uam_link_node_set_gate (NULL: none, and then nothing here runs but the
 * test of the one pointer a message).
 *
 * Under a gate a message from the hub always goes into the node's queue: for its own tick
 * where the hub keeps time and it came IN TIME (a loose hub: before the tick it is due at),
 * else, AT ONCE, for the tick after the one it arrived in (late on a loose hub: with the late
 * flag, as without a gate). Those at once are handed over in the order they arrived, after
 * those due at that tick by their time. `message` is then told of it: its delivery tick `due`
 * and its arrival `at`. The queue is the node's saved state, so a snapshot holds what arrived.
 *
 * A line event waits for the gate's owner to enter it (uam_link_node_line): `line` says one is
 * to come. Between the hub's loss and the event the ports are up and take what is sent, and
 * nothing goes anywhere; time is no longer kept.
 *
 * `moved`: the node is connected anew, or disconnected, by its owner. `gone`: it is being
 * destroyed. `closed`: nothing more is taken from the hub, nor waited for. `hold`: whether the
 * hub is not read just now (not asked where the node waits for a grant, which only reading
 * brings). `saved`: the tick the
 * machine was last saved at (UINT64_MAX: not yet). What is read with its clock there still
 * is kept apart, in no snapshot, and counts as arrived once the clock has gone on: at
 * the next poll, or as it falls due. So the time of an arrival tells what a snapshot at a tick
 * had: what arrived by then and was due later. (One due at its very arrival is handed over in
 * that tick, or left to it.)
 */
struct uam_link_gate {
    void (*message)(struct uam_link_gate *g, unsigned port, const uam_link_msg *m, bool in_time,
                    uint64_t due, uint64_t at);
    void (*line)(struct uam_link_gate *g, uam_link_event ev);
    void (*moved)(struct uam_link_gate *g);
    void (*gone)(struct uam_link_gate *g);
    bool (*hold)(struct uam_link_gate *g);
    uint64_t saved;
    bool closed;
};
void       uam_link_node_set_gate(uam_link_node *n, struct uam_link_gate *g);
/* Put a message into n's queue for tick `due`, as a gate does: a replayer's. */
uam_status uam_link_node_take(uam_link_node *n, unsigned port, const uam_link_msg *m,
                              uint64_t due, bool at_once);
/* The line event now: the ports hear it, and with DOWN the node is lost and its owner told. */
void       uam_link_node_line(uam_link_node *n, uam_link_event ev);
/* n's line up or down with no event: a replay placed elsewhere in its log, whose devices'
 * state was restored. */
void       uam_link_node_set_line(uam_link_node *n, bool up);
/* Whether n's hub is lost and its ports have not heard. */
bool       uam_link_node_line_held(const uam_link_node *n);
/* Whether n was restored, connected, in a world with a recorder or a replayer placed, since the
 * last call: its ports have not heard UAM_LINK_EV_REWOUND. */
bool       uam_link_node_take_rewound(uam_link_node *n);
uint64_t   uam_link_node_tick_hz(const uam_link_node *n);
/* Whether t is a node's wait for its hub's grant; its delivery with a message that goes by its
 * arrival waiting (host input, to the run loop: run.c). */
bool       uam_link_grant_timer(const uam_timer *t);
bool       uam_link_arrival_timer(const uam_timer *t);

#endif /* UAM_LINK_ROUTE_H */
