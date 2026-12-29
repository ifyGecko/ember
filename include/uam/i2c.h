/*
 * uam/i2c.h - The I2C bus: a brick between one controller and the targets at its positions.
 *
 * Transactions, not lines. A transfer is a call that runs from the controller through the
 * bus to the targets and brings the answer back; no wire is modelled, so there is one
 * controller, no arbitration, no target that stretches the clock, and no guest that drives
 * the two lines bit by bit from general-purpose pins.
 *
 *     uam_device *bus = uam_i2c_bus_create(m, "i2c0", 4);
 *     uam_port_join_named(m, "i2cctl:bus", "i2c0:bus");     // the controller, one at most
 *     uam_port_join_named(m, "i2c0:t0", "mem0:i2c");        // a target at position 0
 *     uam_port_join_named(m, "i2c0:t1", "slot0:i2c");       // or a slot's end (slot.h)
 *
 * The bus is a device brick of type "i2c-bus" with no registers: it offers "bus" to the
 * controller and needs a target at each position, "t0", "t1", ...; one left open is empty.
 * What a position is does not matter to a guest: a target is found by its address alone,
 * which the target knows and the bus does not. The controller and the targets are the
 * board's devices: ember has none beyond its tests'.
 *
 * A controller, which needs the bus:
 *
 *     uam_port_need_i2c_bus(&dev->brick, "bus", &s->bus, UAM_PORT_REQUIRED);
 *     ...
 *     if (uam_i2c_start(&s->bus, addr, false) && uam_i2c_write(&s->bus, reg)
 *         && uam_i2c_start(&s->bus, addr, true))            // a repeated start
 *         v = uam_i2c_read(&s->bus, false);                 // the last byte: not acknowledged
 *     uam_i2c_stop(&s->bus);
 *
 * Time is the controller's. The bus arms no timer and every answer is in the call: a
 * controller arms its own timer for what a byte takes on the wire and calls the bus when the
 * byte is done. So a transaction spans time by as much as its controller lets pass between
 * two calls, and a snapshot may fall inside it.
 *
 * What the bus does with a call:
 *
 *   start  offered to every position with a target, in the order of the positions, whether
 *          or not a transaction is under way (then it is a repeated start). Those that
 *          acknowledge are selected until the next start or stop, and every later call goes
 *          to them alone. Acknowledged if one of them did.
 *   write  to the selected ones; acknowledged if one of them did. One that does not
 *          acknowledge stays selected: what follows is the controller's to decide.
 *   read   from the selected ones: the AND of what they send. With `ack` the controller
 *          asks for another byte; without, this was the last.
 *   stop   to the selected ones, which are then selected no longer.
 *
 * With nothing selected (nobody answered, no start was made, the transaction is over) a
 * write is not acknowledged and a read gives 0xFF: what the wire gives. So is it for a write
 * in a transaction started for reading and a read in one started for writing, which reach
 * no target. Two targets at one address both answer, as above; sealing cannot know and
 * refuses nothing, and --trace i2c shows who answered.
 *
 * An address has 7 bits, and the bus passes on no more. A 10-bit one is what it is on the
 * wire, a prefix in the start's address and the rest in the byte written next: the target's
 * to decode.
 *
 * A slot at a position (slot.h, a port end of type uam_port_i2c_target that offers): an
 * empty one answers nothing. A change of what is in it, made in the middle of a
 * transaction, takes that position out of the selected ones, whatever comes in: the rest
 * of the transaction reaches the other targets that answered, or nobody. The target taken
 * out is told by its `detach` op, not by a stop. The bus itself may be an occupant, with
 * targets of its own; a controller outside the slot then asks uam_port_joined first.
 *
 * Snapshots: which positions are selected and the direction, in the bus's record; what a
 * target has under way is in the target's, and what the controller waits for in its own. A
 * machine with another number of positions refuses it.
 *
 * Resets. A reset of the bus ends the transaction without a stop: a target under the same
 * reset forgets it too. One outside it, where a reset domain (machine.h) holds the bus and
 * not its targets, is not touched, so it is told nothing: it keeps what it had under way until
 * the next start, which every target sees and which ends it, as after a stop that never
 * came. A domain that holds a target and not the bus leaves it selected: what it answers
 * then, before the next start, is its own to decide.
 *
 * Dependencies: brick.h, device.h, port.h.
 */
#ifndef UAM_I2C_H
#define UAM_I2C_H

#include "uam/brick.h"
#include "uam/common.h"
#include "uam/device.h"
#include "uam/port.h"

/* The port types "i2c-bus", which a bus offers its one controller, and "i2c-target", which a
 * target offers the bus. Both have the functions below; either offer takes one peer. */
extern const uam_port_type uam_port_i2c_bus;
extern const uam_port_type uam_port_i2c_target;

typedef struct uam_port_i2c_ops {
    /* A start, or a repeated one: the 7-bit address and the direction. True: acknowledged.
     * A target sees every start of the bus: one whose address is not its own ends what it
     * had under way, and is answered with false. */
    bool    (*start)(void *ctx, uint8_t addr, bool read);
    bool    (*write)(void *ctx, uint8_t byte);     /* true: acknowledged */
    uint8_t (*read)(void *ctx, bool ack);          /* ack: the controller wants another */
    void    (*stop)(void *ctx);
} uam_port_i2c_ops;

typedef struct uam_port_i2c_ref { uam_port_ref ref; } uam_port_i2c_ref;

static inline void uam_port_offer_i2c_target(uam_brick *b, const char *name,
                                             const uam_port_i2c_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_port_i2c_target, ops, ctx);
}
static inline void uam_port_need_i2c_bus(uam_brick *b, const char *name, uam_port_i2c_ref *r,
                                         unsigned flags)
{
    uam_port_need(b, name, &uam_port_i2c_bus, &r->ref, flags);
}

/* The controller's calls, on a joined reference (uam_port_joined). */
static inline bool uam_i2c_start(const uam_port_i2c_ref *r, uint8_t addr, bool read)
{
    return ((const uam_port_i2c_ops *)r->ref.ops)->start(r->ref.ctx, addr, read);
}
static inline bool uam_i2c_write(const uam_port_i2c_ref *r, uint8_t byte)
{
    return ((const uam_port_i2c_ops *)r->ref.ops)->write(r->ref.ctx, byte);
}
static inline uint8_t uam_i2c_read(const uam_port_i2c_ref *r, bool ack)
{
    return ((const uam_port_i2c_ops *)r->ref.ops)->read(r->ref.ctx, ack);
}
static inline void uam_i2c_stop(const uam_port_i2c_ref *r)
{
    ((const uam_port_i2c_ops *)r->ref.ops)->stop(r->ref.ctx);
}

/* A bus with positions "t0" to "t<positions - 1>", from 1 to UAM_I2C_POSITIONS_MAX of them.
 * NULL, logged: another number, or as uam_device_new (machine.h). */
#define UAM_I2C_POSITIONS_MAX 64u
uam_device *uam_i2c_bus_create(uam_machine *m, const char *name, unsigned positions);

/*
 * For tools: told of every call a bus of m was given, once it is answered, on the machine's
 * thread; it changes nothing. `answered` has bit k set for position k: the targets that
 * acknowledged a start or a write, sent the byte of a read, were told of a stop. The add
 * returns an id (>= 0), or -1; without an observer a call pays one test.
 */
typedef enum uam_i2c_event_kind {
    UAM_I2C_START, UAM_I2C_WRITE, UAM_I2C_READ, UAM_I2C_STOP,
} uam_i2c_event_kind;

typedef struct uam_i2c_event {
    uam_i2c_event_kind kind;
    uint8_t            addr;       /* START */
    uint8_t            byte;       /* WRITE, READ */
    bool               read;       /* START: the direction */
    bool               ack;        /* START, WRITE: acknowledged; READ: the controller's */
    uint64_t           answered;
} uam_i2c_event;

typedef void (*uam_i2c_observer_fn)(void *ctx, uam_device *bus, const uam_i2c_event *e);
int  uam_machine_add_i2c_observer(uam_machine *m, uam_i2c_observer_fn fn, void *ctx);
void uam_machine_remove_i2c_observer(uam_machine *m, int id);

#endif /* UAM_I2C_H */
