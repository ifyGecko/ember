/*
 * uam/slot.h - Slots: a place a device is put into and taken out of while the machine runs.
 *
 * A slot is a brick of its machine that stands between the board and the devices that may
 * sit in it, its occupants. The board places every occupant before sealing, as any device,
 * and declares it to the slot; from then on it is in the slot or out of it (parked).
 * Nothing is built, freed or allocated by a change, so a snapshot's brick list stays what
 * sealing made it and a restore only switches.
 *
 *     uam_slot   *s = uam_slot_add(m, "slot0");
 *     uam_device *card = my_card_create(m, "card");
 *     uam_slot_occupant(s, card);
 *     uam_slot_initial(s, card);                        // in at power-on; else empty
 *     uam_slot_map(s, card, bus, 0x20000000, 0x100, NULL);
 *     uam_slot_line_out(s, "irq", 0);                   // the slot's own end
 *     uam_slot_line_to(s, "irq", card, "irq");          // the occupant's, behind it
 *     uam_wire_named(m, "slot0:irq", "plic:in5");       // the board wires the slot's
 *     uam_wire_named(m, "slot0:present", "plic:in6");
 *     ...
 *     uam_slot_request(s, NULL, uam_clock_now(uam_machine_clock(m)) + 1000);  // in the run
 *
 * What a slot switches: the regions handed to it (uam_slot_map, uam_slot_region), the lines
 * and the ports declared on it. What an occupant is joined to beside the slot stays joined.
 *
 * Taking an occupant out, in this order: the line `present` goes low; the slot's outputs go
 * to their idle level, then the occupant's inputs to theirs; the ports are let go; the
 * regions are disabled; the occupant's `detach` op runs (brick.h). uam_slot_now answers NULL
 * from the first of these on.
 *
 * Putting one in: the device is reset (UAM_RESET_SYSTEM); its regions are enabled; its ports
 * are joined; its lines are connected: uam_slot_now answers it, the slot's outputs take its
 * levels, its inputs are handed the board's (each is called with its level, as when sealing
 * connects a wire); then `present` goes high.
 *
 * A change that names another occupant while one is in takes the one out and puts the other
 * in, at one tick. One that names what is in already does nothing.
 *
 * When. A change is a timer of the machine's clock: it happens between two blocks, at its
 * tick, in the order timers of that tick were armed. (On a hart whose accesses are timed
 * inside an instruction, uam_hart_set_bus_timing, a timer due before an access of the
 * instruction fires before that access: the change is then between two accesses, never in
 * one.) Code of an occupant's memory that was translated is dropped with its region.
 *
 * An empty slot: its outputs stand at their idle levels, a port joined to it reads as not
 * joined, and an access to where an occupant's region would be decodes as any unmapped
 * address does.
 *
 * A parked occupant makes no access, arms no timer and drives nothing. That is its `detach`
 * op's promise: after each change the slot looks for a timer still armed that lies in the
 * device's own allocation and logs an error naming the device if there is one (a timer in
 * memory the device allocated itself is not seen). A stream the device took keeps what
 * arrives for it. A machine's reset skips it, as a reset domain's does, and changes no
 * occupancy; a request that stands, stands after a reset. An occupant parked when the world
 * is sealed has its seal op called as any brick and its `detach` op after it, and no reset
 * until it is put in.
 *
 * From outside the run: a person, a tool, the host program (uam_slot_change). Such a change is
 * input, and enters as live input does under a recorder (record.h): at the tick after the one
 * it was asked for at, from a timer of the class UAM_TIMER_ORDER_INPUT, the last thing of its
 * tick, whether the run is recorded or not. A recorder writes it to its log, and a replay
 * makes it at the same tick. It leaves a request of the run's that stands as it is: that one
 * is still made, at its own tick. On a machine asleep in a world of several, which the others
 * may have run past, it enters the tick after the time the machine is woken at, as its
 * console's input does (world.h).
 *
 * Snapshots (format 6, unchanged). The slot's record holds which occupant is in, the request
 * that stands with its timer, and the levels of its lines; every occupant saves its own
 * record, parked or not; the regions' places are the space's (snapshot.h). A restore puts
 * the occupancy back whatever is in the slot then, calling no line's sink, no reset and no
 * `detach`: each brick restores its own state. What is in at power-on is the machine's
 * configuration: a machine sealed with another initial occupant refuses the snapshot. A
 * change from outside that has not entered yet is in no snapshot, as input not read yet is
 * not, and a restore of the machine drops it.
 *
 * What an occupant may be: a device of the slot's machine, one with cross wires (wire.h)
 * included. Not a remote window (an edge of the world's time), not a slot. Its type has a
 * `detach` op: sealing refuses one without.
 *
 * Sealing also refuses, each naming the bricks or ends: a needing end marked
 * UAM_PORT_REQUIRED joined to a slot, which may be empty (its brick asks uam_port_joined
 * before each call and keeps no copy of the reference); an occupant's required end behind a
 * slot's end that is left open; a region handed over that its space does not have; and a
 * region that would overlap, at one priority, an enabled one of another brick, one of the
 * same occupant or one of another slot's (two occupants of one slot may share a place).
 *
 * Dependencies: brick.h, device.h, space.h, wire.h, port.h.
 */
#ifndef UAM_SLOT_H
#define UAM_SLOT_H

#include "uam/brick.h"
#include "uam/common.h"
#include "uam/device.h"
#include "uam/port.h"
#include "uam/space.h"
#include "uam/wire.h"

typedef struct uam_slot uam_slot;

/*
 * Building, before sealing. Every call here logs why it fails. UAM_ERR_SEALED once the world
 * is sealed; UAM_ERR_INVALID: a missing argument, a device that is not one of the slot's
 * occupants, a name that names nothing; UAM_ERR_NOMEM.
 *
 * uam_slot_add places a slot, a device brick of type "slot", in m under `name`: empty at
 * power-on unless uam_slot_initial says otherwise. NULL as uam_device_new (machine.h).
 */
uam_slot   *uam_slot_add(uam_machine *m, const char *name);
/* The slot as the device it is placed as (its line and port ends are on its brick); the slot
 * a device is, or NULL if it is none. */
uam_device *uam_slot_device(uam_slot *s);
uam_slot   *uam_device_slot(const uam_device *dev);

/* dev may sit in s, under its brick's name. A device is an occupant of one slot, once. */
uam_status  uam_slot_occupant(uam_slot *s, uam_device *dev);
/* dev, an occupant, is in when the machine powers on (NULL: the slot is empty). */
uam_status  uam_slot_initial(uam_slot *s, uam_device *dev);

/*
 * Occupant dev's regions, which decode only while dev is in. uam_slot_map maps dev as
 * uam_space_map_device does. uam_slot_region takes over a region the board maps itself (a
 * RAM or ROM of the occupant's, a ROM device), found by name in sp at sealing; the board
 * maps it with uam_map_attrs.disabled where another occupant's lies at the same place. The
 * enable bit of a region handed over is the slot's: nothing else sets it (moving the region
 * is free). A memory keeps its contents while its occupant is out.
 */
uam_status  uam_slot_map(uam_slot *s, uam_device *dev, uam_space *sp, uint64_t base,
                         uint64_t size, const uam_map_attrs *attrs);
uam_status  uam_slot_region(uam_slot *s, uam_device *dev, uam_space *sp, const char *region);

/*
 * Lines. uam_slot_line_out and _line_in give the slot an output or an input `end`, which the
 * board wires as any line end (wire.h), across machines too. uam_slot_line_to puts occupant
 * dev's end `theirs`, of the same direction, behind it: dev's output drives the slot's while
 * dev is in, the slot's input drives dev's. An output reads `idle` while nothing is in, or
 * what is in has no end behind it; an input of a parked occupant is held at `idle`, and so
 * is one in if the board wired nothing to the slot's end. Every slot has the output
 * "present": high while something is in.
 *
 * Between the two ends stands one of the slot's own per occupant, "END.OCCUPANT", wired to
 * the occupant's when it is declared: a listing and a line observer show both wires.
 */
uam_status  uam_slot_line_out(uam_slot *s, const char *end, int idle);
uam_status  uam_slot_line_in(uam_slot *s, const char *end, int idle);
uam_status  uam_slot_line_to(uam_slot *s, const char *end, uam_device *dev, const char *theirs);
/*
 * Ports, the same way, of any type (port.h). offer: the slot's end offers to the board's
 * needing ends what the occupant's offering end `theirs` offers. Not offer: the slot's end
 * needs of the board what the occupant's needing end asks for, so that several occupants
 * share one offer that takes one peer. A change writes the needing ends' references: joined
 * to the occupant that is in, or not joined.
 */
uam_status  uam_slot_port(uam_slot *s, const char *end, const uam_port_type *type, bool offer);
uam_status  uam_slot_port_to(uam_slot *s, const char *end, uam_device *dev, const char *theirs);

/*
 * In the run (a device's callback, a rule, a script) of the slot's machine: put dev in, or
 * NULL: take out what is in, at tick `when` of the machine's clock; at or before now: the
 * next tick. One request stands at a time, and a later one replaces it, whatever its tick.
 * It is part of the run: a snapshot holds it, and a recording needs no entry for it
 * (record.h), since the replay makes it again. UAM_ERR_INVALID, logged: the world is not
 * sealed, or dev is not an occupant. (A change from outside the run, by a person or a tool,
 * is not this call's: it would be in no log.)
 */
uam_status  uam_slot_request(uam_slot *s, uam_device *dev, uint64_t when);

/*
 * From outside the run (a person, a tool, the host program), on the thread that runs the
 * world, between runs or at a host poll (a host loop's tick or descriptor, a monitor's
 * command): put dev in, or NULL: take out what is in, at the next tick, as input (above). One
 * asked for before the last has entered takes its place. A world of several machines makes it
 * in its own runs (uam_world_run), not in one of the machine alone.
 *
 * UAM_ERR_INVALID, logged: the world is not sealed, or dev is not an occupant.
 * UAM_ERR_ILLEGAL, logged: while a replay follows its log on the slot's machine (record.h; one
 * that diverged takes it again), after a recorder was told to stop its input, or on a world
 * whose runner is the threaded one, which takes no live input.
 */
uam_status  uam_slot_change(uam_slot *s, uam_device *dev);
/* Whether a change from outside was asked for and has not entered, and then what it puts in
 * (*dev; NULL: takes out) and when (UINT64_MAX: once the world has woken the machine). */
bool        uam_slot_asked(const uam_slot *s, uam_device **dev, uint64_t *when);

/* What is in: NULL if the slot is empty. */
uam_device *uam_slot_now(const uam_slot *s);
/* Whether a request stands, and then what it puts in (*dev; NULL: takes out) and when. */
bool        uam_slot_pending(const uam_slot *s, uam_device **dev, uint64_t *when);
/* Its occupants in the order declared (NULL beyond the last). */
unsigned    uam_slot_noccupants(const uam_slot *s);
uam_device *uam_slot_occupant_at(const uam_slot *s, unsigned i);
/* The occupant of brick name `name`, or NULL. */
uam_device *uam_slot_find(const uam_slot *s, const char *name);

/*
 * For tools: told of every change of a slot of m once it is made, with what came out and
 * what went in (either NULL), on the machine's thread; it changes nothing. A restore is no
 * change. The add returns an id (>= 0), or -1; nothing is paid without an observer.
 */
typedef void (*uam_slot_observer_fn)(void *ctx, uam_slot *s, uam_device *out, uam_device *in);
int  uam_machine_add_slot_observer(uam_machine *m, uam_slot_observer_fn fn, void *ctx);
void uam_machine_remove_slot_observer(uam_machine *m, int id);

#endif /* UAM_SLOT_H */
