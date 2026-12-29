/*
 * uam/spi.h - The SPI bus: a brick between one controller and the targets at its positions.
 *
 * Words, not clock edges. A transfer is a call that runs from the controller through the bus
 * to the selected targets and brings back what they sent meanwhile; the clock and the two
 * data lines are not modelled, so there is one controller, and no guest that drives them bit
 * by bit from general-purpose pins. The selects are lines (wire.h), one a position, so that
 * whatever drives a line drives them: the controller's own outputs, a pin of another device,
 * a gate between.
 *
 *     uam_device *bus = uam_spi_bus_create(m, "spi0", 4);
 *     uam_port_join_named(m, "spictl:bus", "spi0:bus");     // the controller, one at most
 *     uam_port_join_named(m, "spi0:t0", "mem0:spi");        // a target at position 0
 *     uam_port_join_named(m, "spi0:t1", "slot0:spi");       // or a slot's end (slot.h)
 *     uam_wire_named(m, "spictl:select0", "spi0:select0");  // who selects position 0
 *     uam_wire_named(m, "gpio0:out7", "spi0:select1");      // and position 1
 *
 * The bus is a device brick of type "spi-bus" with no registers: it offers "bus" to the
 * controller, needs a target at each position, "t0", "t1", ..., one left open being empty,
 * and has an input line for each, "select0", "select1", ...: 1 is selected. An active-low
 * pin is the board's to invert; a select nothing is wired to is 0. The controller and the
 * targets are the board's devices: ember has none beyond its tests'.
 *
 * A controller, which needs the bus:
 *
 *     uam_port_need_spi_bus(&dev->brick, "bus", &s->bus, UAM_PORT_REQUIRED);
 *     uam_line_outs(&dev->brick, "select", s->select, 4);
 *     ...
 *     uam_signal_set(&s->select[0], 1);
 *     in = uam_spi_transfer(&s->bus, out, 8, 0);
 *     uam_signal_set(&s->select[0], 0);
 *
 * Time is the controller's. The bus arms no timer and every answer is in the call: a
 * controller arms its own timer for what a word takes on the wire and calls the bus when the
 * word is done. A select may stay up for as long as its driver holds it, and a snapshot may
 * fall under it. Data moved by DMA, several data lines and reads through a window of memory
 * are the controller's business: it makes the transfers and answers the reads.
 *
 * What the bus does:
 *
 *   a select changes   the target at that position is told, and no other
 *   a transfer         goes to every target whose select is up, in the order of the
 *                      positions, each being sent the same; what comes back is the AND of
 *                      what they send. A target that drives nothing sends all ones
 *
 * `bits`, from 1 to 32, go out and come in at once, the first bit sent the highest of them;
 * bits above them are cut from `out` before a target sees it and from what it returns. With
 * nothing selected, or nothing at the positions selected, all of them read as ones. A call
 * for no bits, or for more than 32, reaches no target and gives 0xFFFFFFFF. `mode`, 0 to 3,
 * is the clock's polarity (bit 1) and phase (bit 0); each target is told it with every
 * transfer and decides what a wrong one reads.
 *
 * A slot at a position (slot.h, a port end of type uam_port_spi_target that offers): an
 * empty one sends nothing. A target put in while its select is up is selected as it comes
 * in: it is told so, after its reset, and hears the transfers from there on as the first of
 * its own. The one taken out is told by its `detach` op, not by its select. The bus itself
 * may be an occupant, its selects wired through the slot like its port; a controller outside
 * the slot then asks uam_port_joined first.
 *
 * Resets. The selects are their drivers' lines, so a reset of the bus changes nothing: a
 * select stays up while its driver holds it, and a driver that lets it go in its own reset
 * tells the target by that. This is so for a reset domain (machine.h) that holds the bus and
 * not its targets too. A target is told of changes alone, not of a select that stays up over
 * its own reset, nor of one that was up already when the world was sealed: its reset leaves
 * it as if just selected, so that the first transfer it hears starts anew.
 *
 * Snapshots: the levels of the selects, in the bus's record; what a target has under way is
 * in the target's, and what the controller waits for in its own. A machine with another
 * number of positions refuses it. A restore tells the targets nothing.
 *
 * Dependencies: brick.h, device.h, port.h.
 */
#ifndef UAM_SPI_H
#define UAM_SPI_H

#include "uam/brick.h"
#include "uam/common.h"
#include "uam/device.h"
#include "uam/port.h"

/* The port types "spi-bus", which a bus offers its one controller, and "spi-target", which a
 * target offers the bus. Both have the functions below; either offer takes one peer. */
extern const uam_port_type uam_port_spi_bus;
extern const uam_port_type uam_port_spi_target;

typedef struct uam_port_spi_ops {
    /* A target's: its select went up, or down. NULL: it does not care (the bus's own is). */
    void     (*select)(void *ctx, bool on);
    /* `bits` (1 to 32) out and in at once, the first bit sent the highest; mode 0 to 3. */
    uint32_t (*transfer)(void *ctx, uint32_t out, unsigned bits, unsigned mode);
} uam_port_spi_ops;

typedef struct uam_port_spi_ref { uam_port_ref ref; } uam_port_spi_ref;

static inline void uam_port_offer_spi_target(uam_brick *b, const char *name,
                                             const uam_port_spi_ops *ops, void *ctx)
{
    uam_port_offer(b, name, &uam_port_spi_target, ops, ctx);
}
static inline void uam_port_need_spi_bus(uam_brick *b, const char *name, uam_port_spi_ref *r,
                                         unsigned flags)
{
    uam_port_need(b, name, &uam_port_spi_bus, &r->ref, flags);
}

/* The controller's call, on a joined reference (uam_port_joined). */
static inline uint32_t uam_spi_transfer(const uam_port_spi_ref *r, uint32_t out, unsigned bits,
                                        unsigned mode)
{
    return ((const uam_port_spi_ops *)r->ref.ops)->transfer(r->ref.ctx, out, bits, mode);
}

/* A bus with positions "t0" to "t<positions - 1>" and as many selects, from 1 to
 * UAM_SPI_POSITIONS_MAX. NULL, logged: another number, or as uam_device_new (machine.h). */
#define UAM_SPI_POSITIONS_MAX 64u
uam_device *uam_spi_bus_create(uam_machine *m, const char *name, unsigned positions);

/*
 * For tools: told of every change of a select of a bus of m and of every transfer, once the
 * targets have answered, on the machine's thread; it changes nothing. `answered` has bit k
 * set for position k: the target told of its select, those a transfer reached. The add
 * returns an id (>= 0), or -1; without an observer a call pays one test.
 */
typedef enum uam_spi_event_kind { UAM_SPI_SELECT, UAM_SPI_TRANSFER } uam_spi_event_kind;

typedef struct uam_spi_event {
    uam_spi_event_kind kind;
    unsigned           position;   /* SELECT */
    bool               on;         /* SELECT */
    uint32_t           out, in;    /* TRANSFER */
    unsigned           bits, mode; /* TRANSFER */
    uint64_t           answered;
} uam_spi_event;

typedef void (*uam_spi_observer_fn)(void *ctx, uam_device *bus, const uam_spi_event *e);
int  uam_machine_add_spi_observer(uam_machine *m, uam_spi_observer_fn fn, void *ctx);
void uam_machine_remove_spi_observer(uam_machine *m, int id);

#endif /* UAM_SPI_H */
