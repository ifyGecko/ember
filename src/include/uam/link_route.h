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

/* Whether n is connected to a hub outside this process (its transport is not the in-process
 * hub's): what it hears then comes from no machine of the run. */
bool       uam_link_node_outside(const uam_link_node *n);

/* The nodes bound to machine m (uam_link_node_bind, world.h: the world's own and its caller's),
 * in the order bound: the i-th, NULL past the last. */
struct uam_machine;
uam_link_node *uam_machine_bound_node(const struct uam_machine *m, unsigned i);

#endif /* UAM_LINK_ROUTE_H */
