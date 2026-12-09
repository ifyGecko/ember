/*
 * uam/port.h - Ports: a brick's named, typed ends that carry a call and its reply, and the
 * joins a board draws between them.
 *
 * A port joins a brick that needs a service to a brick that gives it: a hart asks its
 * interrupt controller for a vector, a peripheral watches for the end of an interrupt, a
 * device asks the machine to stop. A wire (wire.h) carries a level; a port carries
 * everything else.
 *
 * A port type is a named struct of functions: the functions the offering end gives the
 * needing end. A header declares it, ember's (below) or an ISA module's or a library's
 * own; the set of types is open. Two ends join when they are of one type, compared by
 * the address of its uam_port_type.
 *
 * A brick declares its ends while it is created (a device in its create function, a hart
 * in its ISA module's init), and their names are part of its header. A needing end keeps
 * a uam_port_ref, which sealing fills with the offering end's functions and context; an
 * offering end hands over its functions and context:
 *
 *     uam_port_need_irq_ack(brick, "inta", &s->inta, 0);           // a hart
 *     uam_port_offer_irq_ack(&dev->brick, "inta", &ctc_inta, ctc);  // its controller
 *
 * A board joins a needing end to an offering end, by handle or by path:
 *
 *     uam_port_join(uam_port_of(hart, "inta"), uam_port_of(ctc, "inta"));
 *     uam_port_join_named(m, "hart0:inta", "ctc:inta");
 *
 * A port's path is `brick:port` inside a machine and `machine/brick:port` in a world. A
 * brick's ports have a namespace of their own, apart from its lines: "reset:system" is the
 * machine's reset brick's input line to uam_wire_named and its offer to
 * uam_port_join_named. A join is recorded and carried out when the world is sealed
 * (world.h), after the wires and in the order recorded: the needing end's reference gets
 * the offering end's functions and context. The call is then one indirect call through
 * the reference, the cost of the function pointer a port stands for:
 *
 *     if (uam_port_joined(&s->inta.ref))
 *         vector = uam_port_call_ack(&s->inta, 0);
 *
 * A needing end left open keeps a NULL reference (ops == NULL), and the brick does what it
 * does with nothing to call. A needing end declared UAM_PORT_REQUIRED cannot be left open.
 *
 * Sealing refuses, each as a fit refusal naming both ends by path: two ends of unlike
 * types; a needing end joined twice; an offering end joined twice unless its type takes
 * several peers (UAM_PORT_MANY); a required end left open (that end alone); ends of two
 * machines; a join that does not run from a needing end to an offering end. A join drawn
 * after sealing is refused (UAM_ERR_SEALED). A device taken out of its machine
 * (uam_machine_remove_device) takes its joins with it, and every reference joined to one
 * of its offers reads NULL again.
 *
 * The machine offers what a board would otherwise hand a callback: its reset brick
 * (uam_machine_resets, machine.h) offers "system" and "cpu", notify ends that request a
 * reset of that kind, and its stop brick (uam_machine_stops) offers "status", a notify end
 * that stops the run with the call's argument as the exit status.
 *
 * Dependencies: common.h, brick.h.
 */
#ifndef UAM_PORT_H
#define UAM_PORT_H

#include "uam/brick.h"
#include "uam/common.h"

typedef struct uam_port uam_port;

/* uam_port_type.flags and uam_port_need's flags. */
enum uam_port_flag {
    UAM_PORT_MANY     = 1u << 0,   /* type: an offering end takes several needing ends */
    UAM_PORT_REQUIRED = 1u << 1,   /* need: sealing refuses the end left open */
};

/* A port type: a named struct of functions, which its header declares beside it. */
typedef struct uam_port_type {
    const char *name;        /* "irq-ack", [a-z0-9_.-]+ */
    unsigned    flags;       /* UAM_PORT_MANY */
} uam_port_type;

/* The end a brick calls through: the offering end's functions (a struct of the port's
 * type) and their context. ops is NULL while nothing is joined. */
typedef struct uam_port_ref {
    const void *ops;
    void       *ctx;
} uam_port_ref;

static inline bool uam_port_joined(const uam_port_ref *r) { return r->ops != NULL; }

/*
 * Declaring, in a brick's create function (a device) or its ISA module's init (a hart).
 * Each end has a name unique among the brick's ports, [a-z0-9_.-]+. A duplicate name, an
 * invalid one, no type, or declaring once the world is sealed is refused with an error
 * line; a brick placed in no machine (a register view) declares nothing. The brick owns
 * its ends, which go with it.
 *
 * uam_port_offer: `ops` points at a struct of `type`'s functions, which stays where it is
 * (a static const). uam_port_need: `ref` is the brick's own, zeroed here and filled at
 * sealing; flags UAM_PORT_REQUIRED or 0. A type's header gives typed forms of both, which
 * the compiler holds to the type (below for ember's types).
 */
void uam_port_offer(uam_brick *b, const char *name, const uam_port_type *type,
                    const void *ops, void *ctx);
void uam_port_need(uam_brick *b, const char *name, const uam_port_type *type,
                   uam_port_ref *ref, unsigned flags);

/*
 * For a board. uam_port_of: brick b's port called `name`, or NULL with an error line (no
 * brick, no such port). uam_port_join: a join of needing end `need` to offering end
 * `offer`, recorded in need's machine; UAM_ERR_INVALID (logged) for a NULL end,
 * UAM_ERR_SEALED after sealing. uam_port_join_named: the same by paths in machine m,
 * "brick:port" (or "machine/brick:port" in m's world); UAM_ERR_INVALID when a path names
 * no port.
 */
uam_port  *uam_port_of(uam_brick *b, const char *name);
uam_status uam_port_join(uam_port *need, uam_port *offer);
uam_status uam_port_join_named(uam_machine *m, const char *need, const char *offer);

/*
 * Listing a brick's ports, in the order declared. uam_port_npeers and uam_port_peer: the
 * ends it is joined to (a needing end: the offer; an offering end: the needs), in the
 * order the joins were drawn, whether or not sealing has carried them out.
 * uam_port_path writes "brick:port" into buf and returns buf.
 */
unsigned             uam_brick_nports(const uam_brick *b);
uam_port            *uam_brick_port_at(const uam_brick *b, unsigned i);   /* NULL beyond */
const char          *uam_port_name(const uam_port *p);
uam_brick           *uam_port_brick(const uam_port *p);
const uam_port_type *uam_port_type_of(const uam_port *p);
bool                 uam_port_is_offer(const uam_port *p);
bool                 uam_port_required(const uam_port *p);   /* a needing end's flag */
unsigned             uam_port_npeers(const uam_port *p);
uam_port            *uam_port_peer(const uam_port *p, unsigned i);        /* NULL beyond */
const char          *uam_port_path(const uam_port *p, char *buf, size_t n);

/*
 * The types ember ships. For each: the type, its functions, a typed reference (a
 * uam_port_ref the compiler keeps to that type), the typed forms of offer and need, and
 * the call. A call is made on a joined reference only (uam_port_joined).
 *
 * "irq-ack": an acknowledge that returns a small reply. `arg` is the type's user's to
 * define: the Z80 hart passes the index of the data-bus byte it reads (0, then 1 and 2
 * for an IM 0 CALL). An offering end answers one needing end.
 */
extern const uam_port_type uam_port_irq_ack;

typedef struct uam_port_irq_ack_ops {
    uint32_t (*ack)(void *ctx, unsigned arg);
} uam_port_irq_ack_ops;

typedef struct uam_port_irq_ack_ref { uam_port_ref ref; } uam_port_irq_ack_ref;

static inline void uam_port_offer_irq_ack(uam_brick *b, const char *name,
                                          const uam_port_irq_ack_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_port_irq_ack, ops, ctx);
}
static inline void uam_port_need_irq_ack(uam_brick *b, const char *name,
                                         uam_port_irq_ack_ref *r, unsigned flags)
{
    uam_port_need(b, name, &uam_port_irq_ack, &r->ref, flags);
}
static inline uint32_t uam_port_call_ack(const uam_port_irq_ack_ref *r, unsigned arg)
{
    return ((const uam_port_irq_ack_ops *)r->ref.ops)->ack(r->ref.ctx, arg);
}

/*
 * "notify": a notice with no reply, its argument the type's user's to define (a vector
 * taken, a status, a kind of reset; 0 where there is nothing to say). An offering end
 * takes any number of needing ends (UAM_PORT_MANY).
 */
extern const uam_port_type uam_port_notify;

typedef struct uam_port_notify_ops {
    void (*notify)(void *ctx, uint64_t arg);
} uam_port_notify_ops;

typedef struct uam_port_notify_ref { uam_port_ref ref; } uam_port_notify_ref;

static inline void uam_port_offer_notify(uam_brick *b, const char *name,
                                         const uam_port_notify_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_port_notify, ops, ctx);
}
static inline void uam_port_need_notify(uam_brick *b, const char *name,
                                        uam_port_notify_ref *r, unsigned flags)
{
    uam_port_need(b, name, &uam_port_notify, &r->ref, flags);
}
static inline void uam_port_call_notify(const uam_port_notify_ref *r, uint64_t arg)
{
    ((const uam_port_notify_ops *)r->ref.ops)->notify(r->ref.ctx, arg);
}

/*
 * "value": a value read from another brick (a hart's counter a device reads). An offering
 * end takes any number of needing ends (UAM_PORT_MANY).
 */
extern const uam_port_type uam_port_value;

typedef struct uam_port_value_ops {
    uint64_t (*read)(void *ctx);
} uam_port_value_ops;

typedef struct uam_port_value_ref { uam_port_ref ref; } uam_port_value_ref;

static inline void uam_port_offer_value(uam_brick *b, const char *name,
                                        const uam_port_value_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_port_value, ops, ctx);
}
static inline void uam_port_need_value(uam_brick *b, const char *name,
                                       uam_port_value_ref *r, unsigned flags)
{
    uam_port_need(b, name, &uam_port_value, &r->ref, flags);
}
static inline uint64_t uam_port_call_read(const uam_port_value_ref *r)
{
    return ((const uam_port_value_ops *)r->ref.ops)->read(r->ref.ctx);
}

#endif /* UAM_PORT_H */
