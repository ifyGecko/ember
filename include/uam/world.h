/*
 * uam/world.h - The world: the machines a board builds.
 *
 * A board fills a world (uam_board.build): it creates its machines in it, by name
 * (uam_machine_new; a board of one machine names it "main"), places their bricks and says
 * what joins them. Whoever asked for the board makes the world, hands it to `build`,
 * places what it wants itself, seals the world (uam_world_seal), and frees it whatever
 * `build` returned:
 *
 *     uam_world   *w = uam_world_new();
 *     uam_status   st = board->build(w, &cfg);
 *     if (st == UAM_OK)
 *         st = uam_world_seal(w);
 *     ...                                   (st == UAM_OK: run uam_world_machine(w, 0))
 *     uam_world_free(w);
 *
 * A program without a board (a unit test) is the same few lines:
 *
 *     uam_world   *w = uam_world_new();
 *     uam_machine *m = uam_machine_new(w, "main");
 *     uam_hart    *h = uam_machine_add_hart(m, "hart0", &uam_isa_rv32);
 *     uam_space_map_ram(uam_machine_space(m), "ram", 0x80000000, 1 << 20);
 *     uam_machine_set_reset_pc(m, 0x80000000);
 *     if (uam_world_seal(w) == UAM_OK)
 *         uam_machine_run(m, 1000);
 *     uam_world_free(w);
 *
 * Threads. A world, its machines and its backends are touched by one thread at a time:
 * the one that builds, seals and runs it. Under the threaded runner (below) its workers
 * run the machines inside uam_world_run, each machine on one worker at a time; every other
 * call but uam_world_stop is the calling thread's, between runs. Two worlds run on two
 * threads at once; what they share in the process is atomic or written before any world
 * runs (docs/threads.md).
 *
 * Names. A machine's name is unique in its world and follows the brick name rule
 * ([a-z0-9_.-]+). A brick's path is "machine/brick"; where the world has one machine,
 * "brick" alone names a brick of it. The world's own bricks (its runner, its backends:
 * backend.h) are of no machine: their path is "/name", their names unique among them.
 *
 * Joins and sealing. A brick is created, allocated and given its parameters when the
 * board places it. What joins two bricks is only recorded when the board says it, and
 * carried out when the world is sealed:
 *
 *   uam_space_map_device(as, dev, base, size, attrs)   the device's region is added
 *   uam_space_set_unmapped(as, dev)                    the fallback device is set
 *   uam_device_set_clock(dev, clock)                   the device's clock (default: its
 *                                                      machine's)
 *   uam_wire(out, in), uam_wire_named(m, out, in)      the output end drives the input
 *                                                      end (wire.h; the input gets the
 *                                                      output's level then)
 *   uam_wire_cross(out, in, latency)                   the same between two machines, each
 *                                                      change a latency later (wire.h)
 *   uam_port_join(need, offer),                        the needing end's reference gets
 *   uam_port_join_named(m, need, offer)                the offer's functions (port.h)
 *   uam_machine_add_link_port(m, name, bus, latency)   the machine's node is bound and
 *                                                      attached to the world's hub
 *
 * Mapping RAM, ROM and aliases, a brick's own parameters (a hart's CPU model among them),
 * inputs, state parts and reset hooks (a subscriber list, uam_machine_add_reset_hook) are
 * not joins: they happen at once and call no neighbour. What one brick calls in another
 * goes through a port (port.h), which is a join.
 *
 * Before sealing nothing runs: no brick is reset, no timer is armed, no line level reaches
 * a sink and no brick writes guest memory. Sealing does, for the whole world, in order:
 *
 *   1. fill:     a machine without an address space or a clock gets the default one; a
 *                machine without a hart is refused; a world without a runner gets the
 *                turn runner;
 *   2. fit:      every brick's fit op, in the order placed, then the world's rules (a
 *                device's clock and space its own machine's, a hart's space its own
 *                machine's, no two mappings at one priority overlapping, the wires and ports
 *                (wire.h, port.h), and what a tool asked for with uam_world_require).
 *                Every refusal is logged ("fit: ..."), then sealing fails having joined
 *                nothing: the world can only be freed;
 *   3. connect:  the recorded joins, kind by kind in the order of the table above, the
 *                clocks before the lines and the lines before the ports, and in the
 *                order recorded within a kind; so a line is connected only once every
 *                device is mapped and has its clock;
 *   4. seal ops: each brick's seal op, in the order placed;
 *   5. fix:      a hart's ISA and CPU model, which machine a brick belongs to, the bricks
 *                themselves: placing a hart and every joining call now fail with
 *                UAM_ERR_SEALED and one error line saying what was tried, and a CPU model
 *                setter is refused (uam_cpu_model_check);
 *   6. list:     each machine's bricks, in the order placed, are listed;
 *   7. reset:    each machine is reset at its reset address (uam_machine_reset_pc): the
 *                first reset the machine sees.
 *
 * Within a phase the order is that of placing or recording, whatever order the board
 * wrote its calls in across kinds. After sealing, as at any time: enabling, disabling and
 * moving regions, instruments, hooks, a hart's mode and mappings, resets (a caller that
 * loads an image and resets at its entry does so after sealing).
 *
 * Links. The machines of a world talk over the world's hub (uam/link.h): a board gives a
 * machine link ports (uam_machine_add_link_port), which makes the machine's node, named
 * after the machine and held by the world, and configures the hub through
 * uam_world_link_hub (buses and their media). Sealing binds the nodes to their machines,
 * attaches them to the hub and makes the world's lookahead graph from the ports' latencies
 * and the cross wires' (wire.h, uam_wire_cross: a line from one machine into another, each
 * change delivered a latency later as a timer of the receiving machine); the caller then
 * runs the machines in turn (uam_world_run). The hub routes the messages; the runner keeps
 * the machines' time, always exactly:
 *
 *     uam_world *w = uam_world_new();
 *     board->build(w, &cfg);                    (ports: uam_machine_add_link_port)
 *     uam_world_seal(w);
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
 * brick it holds, the last placed first; then its backends, the last opened first; then its
 * runner. A host loop still attached (uam/host.h) lets go of the world first; it may be
 * destroyed before the world or after. NULL: nothing. */
void         uam_world_free(uam_world *w);

/*
 * A machine of the world, called `name`, with no brick yet: the board places its harts
 * (uam_machine_add_hart), maps its address space and creates its devices. NULL, with
 * the reason logged: the name is not one, the world has a machine of that name already
 * (the line names both), or the world is sealed (a machine added then would have no place
 * among the edges of its time: uam_world_run). A macro, like uam_world_new.
 */
uam_machine *uam_machine_new_abi(uam_world *w, const char *name, const uam_abi_layout *abi);
#define uam_machine_new(w, name) uam_machine_new_abi((w), (name), UAM_ABI_LAYOUT)

/* The machines in the order created: how many, and machine i (NULL beyond the last). */
unsigned     uam_world_nmachines(const uam_world *w);
uam_machine *uam_world_machine(uam_world *w, unsigned i);
/* The world a machine is in. */
uam_world   *uam_machine_world(const uam_machine *m);

/* The brick at `path`: "machine/brick", "brick" in a world of one machine, or "/name" for a
 * brick of the world (its runner, a backend). NULL: none. */
uam_brick   *uam_world_find(uam_world *w, const char *path);

/* ---- the runner ------------------------------------------------------------------- */

/*
 * The world's runner decides which machine, and which hart of it, runs when. It is a brick
 * of kind runner owned by the world: in no machine's list (its machine is NULL), listed by
 * uam_world_next. One runs a world. The turn runner (type "turn-runner") runs a machine's
 * harts in instruction slices (uam_machine_run) and the machines in turn (uam_world_run),
 * and holds the host loop attached to the world (uam_host_attach, host.h).
 *
 * uam_world_add_turn_runner places it, named `name`, before sealing; sealing makes it,
 * named "runner", where nobody placed a runner. NULL, with the reason logged: the world has
 * a runner already (the line names both), the world is sealed, the name is not one.
 * uam_world_runner: the world's runner (NULL: none yet).
 */
uam_brick   *uam_world_add_turn_runner(uam_world *w, const char *name);
uam_brick   *uam_world_runner(uam_world *w);

/*
 * The threaded runner (type "threaded-runner", REDESIGN 22): the world's machines on
 * several host threads, with the turn runner's result. Sealing makes THREAD GROUPS: the
 * reader and the owner of every remote window share one (a chain of windows joins every
 * machine on it); with `group_below` set, so do two machines joined by an edge (a bus of
 * the world's hub both are on, a cross wire) of a latency below it; every other machine
 * is a group of its own. Groups are dealt round robin, in the order of their first
 * machines, to WORKERS: the least of the groups, the online processors and `threads`, the
 * calling thread being worker 0 (the others are started at the first run, sleep between
 * runs and are joined when the world is freed). A worker runs its machines by the turn
 * runner's rule, each machine's grant made from what the machines of other groups publish
 * after each turn (their world time), a turn ending at half the least latency of the
 * machine's edges from other groups; link messages and cross-wire changes between groups
 * go through queues taken in by the receiver's thread. A world in one group, or on one
 * worker, runs on the turn runner's code on the calling thread.
 *
 * What a run gives is the turn runner's: a run bounded in world time (uam_world_run
 * returned false), or one ended by every machine stopping or waiting, ends at a pause
 * point whose world state, its snapshot included, is byte for byte the turn runner's. A
 * run ended under UAM_WORLD_END_FIRST: the stopped machine and every machine at or behind
 * its time are the turn runner's in their own state (clock, harts, memory, devices), not in
 * their snapshots' bytes: what is in flight to such a machine may include what machines
 * ahead of the stop sent it at host timing. The machines ahead stand where host timing
 * left them (uam_world_ahead), and a world snapshot there is refused until a run to a bound
 * at or past them, or a restore: take a snapshot at a bound in world time, not at a
 * machine's stop (docs/threads.md). A run ended by uam_world_stop: every machine where host
 * timing left it. Ties: of two machines stopping at one world time under
 * UAM_WORLD_END_FIRST, the one created first ends the run.
 *
 * Refused at sealing, each naming the runner and the other brick: `threads` above the
 * online processors (or above 64); on two workers or more, a bus of the world's hub with
 * an arbitrated or custom medium (it holds and settles in the hub, which the workers do
 * not share); a live backend (input read from the host) taken by a device of a machine
 * (scripted input is taken). The fuzz harness,
 * the monitor, the gdb stub and the host loop refuse a world with this runner, and so do
 * uam_world_step, _step_until and _resume (a line each). Devices of one machine reach
 * another only through a link port, a cross wire or a remote window: nothing else of a
 * machine may be touched from another machine's devices (docs/threads.md).
 *
 * uam_world_add_threaded_runner places it, named `name`, before sealing (cfg NULL: the
 * defaults); NULL with the reason logged as for the turn runner.
 */
typedef struct uam_threaded_runner_config {
    unsigned threads;      /* workers, the calling thread one of them; 0: the least of the
                            * world's thread groups and the online processors */
    uint64_t group_below;  /* world units: machines joined by an edge of a latency below this
                            * share a thread group; 0: windows only */
    uint32_t spin_ns;      /* how long a waiting worker spins before it sleeps; 0: 50 000 */
    uint64_t perturb_seed; /* the determinism tester's (REDESIGN 22.10): 0 none. Draws
                            * yields, sleeps, cuts of turns, the workers (1 to the groups
                            * and processors; with `threads`, that many) and the order of
                            * groups on workers from the seed; a diagnostic, changes no
                            * result, off by default */
} uam_threaded_runner_config;

uam_brick   *uam_world_add_threaded_runner(uam_world *w, const char *name,
                                           const uam_threaded_runner_config *cfg);
/* The threaded runner's workers and thread groups once sealed (0: another runner, or not
 * sealed), and machine i's thread group (-1: none). */
unsigned     uam_world_workers(const uam_world *w);
unsigned     uam_world_thread_groups(const uam_world *w);
int          uam_world_thread_group(const uam_world *w, unsigned i);
/* Whether machine i stands ahead of the stop that ended a run under UAM_WORLD_END_FIRST on
 * the threaded runner: where host timing left it. The mark holds over later runs while the
 * machine stands past their bound, and goes with a run whose bound reaches it or a
 * restore (always false on the turn runner). */
bool         uam_world_ahead(const uam_world *w, unsigned i);
/* What worker k of the threaded runner did, every run since sealing: turns run, waits (no
 * machine of its own could run), of them sleeps, and runs taken part in. */
typedef struct uam_threaded_stats {
    uint64_t turns, waits, sleeps, runs;
} uam_threaded_stats;
bool         uam_world_worker_stats(const uam_world *w, unsigned k, uam_threaded_stats *out);
/* The world's own bricks, of no machine, in the order placed (its runner and its backends,
 * backend.h): the first after `after` (NULL: the first), NULL after the last. A name is
 * unique among them: placing a runner of a backend's name is refused. */
uam_brick   *uam_world_next(uam_world *w, uam_brick *after);

/* ---- sealing and fit ---------------------------------------------------------------- */

/*
 * Seal the world (the phases above), once, after `build` and after the caller placed what
 * it places itself. UAM_OK: every machine is joined and reset, ready to run.
 * UAM_ERR_INVALID: refused (every refusal logged as a "fit:" line) or a join could not be
 * carried out (logged); the world can only be freed. UAM_ERR_SEALED: sealed already.
 */
uam_status uam_world_seal(uam_world *w);
bool       uam_world_sealed(const uam_world *w);

/* What a tool needs of a world (uam_world_require). */
enum uam_world_need {
    UAM_NEED_DETERMINISTIC = 1u << 0,  /* no brick is UAM_BRICK_NONDETERMINISTIC, and no
                                        * backend a device took is a live stream now
                                        * (backend.h) */
    UAM_NEED_RESTORABLE    = 1u << 1,  /* a snapshot restore undoes everything: nothing is
                                        * noted unrestorable (uam_machine_note_unrestorable;
                                        * a persistent store a device took notes itself) */
    UAM_NEED_SNAPSHOT      = 1u << 2,  /* every device saves and restores (or is stateless) */
    UAM_NEED_ONE_THREAD    = 1u << 4,  /* the world runs on one host thread: its runner is
                                        * not the threaded runner */
};

/*
 * A tool states what it needs of the world before it starts: `needs` (enum uam_world_need)
 * are checked now, and every one that does not hold is refused as at sealing, one "fit:"
 * line each naming the bricks and `who` (the tool, "the fuzz harness"). Before sealing they
 * are also checked again when the world is sealed. UAM_OK, or UAM_ERR_INVALID.
 */
uam_status  uam_world_require(uam_world *w, unsigned needs, const char *who);
/* The first refusal of the world's last sealing or uam_world_require that failed, without
 * its "fit: " (for a tool that reports in its own words); NULL: none. */
const char *uam_world_fit_error(const uam_world *w);

/* ---- links between the machines of a world ---------------------------------------- */

/*
 * A link port of machine m called `name`, on bus `bus` of the world's hub, its messages
 * taking `latency` picoseconds to arrive (uam_link_node_add_port): the first one makes
 * m's node, named after m (the hub's ties are broken by it) and freed with the world.
 * A device takes the port with uam_link_port_set_frontend. Sealing binds the node to m
 * (uam_link_node_bind, at the rate of m's clock: uam_clock_set_hz says what one of m's
 * ticks is worth, on its links as to its devices) and attaches it to the world's hub, in
 * the order the machines were created. NULL, with the reason logged: a port of that name
 * already, a name too long, the world sealed.
 */
uam_link_port *uam_machine_add_link_port(uam_machine *m, const char *name, const char *bus,
                                         uint64_t latency);
/* m's node in its world (NULL: m has no link port). */
uam_link_node *uam_machine_link_node(const uam_machine *m);

/* The world's hub, made when first asked for: configure it (uam_link_hub_add_bus,
 * _set_medium, uam_link_hub_set_config for its unit) before sealing. It is made keeping exact
 * time (UAM_LINK_EXACT), and sealing refuses free and loose time on it where a machine has
 * a link port: the machines of one process keep exact time (the world's runner keeps it);
 * free and loose time are for a hub of other processes (uam-link-hub, uam/host.h). Sealing
 * also refuses a port of latency 0 on a bus another machine is on: neither machine could
 * then run ahead of the other. NULL when out of memory. */
uam_link_hub  *uam_world_link_hub(uam_world *w);
/*
 * uam_world_unlink detaches the nodes from the hub, which forgets them and what it holds,
 * keeping its configuration and buses; uam_world_relink attaches them again, where their
 * machines stand. A world's snapshot (uam/snapshot.h: every machine, the runner's turns
 * and what the hub holds for a time on an arbitrated bus) is restored with
 * uam_world_snapshot_restore, which leaves the nodes attached and puts back what the hub
 * held: neither call is needed for it.
 */
void           uam_world_unlink(uam_world *w);
uam_status     uam_world_relink(uam_world *w);

/*
 * The runner's turns (uam_world_runner). Run the machines of the world in turn on this
 * thread, every machine taking part, keeping exact time between them: deterministic.
 *
 * World time is counted in the world's unit, the picosecond (the world's hub's unit where
 * its configuration sets another: uam_link_hub_config.unit_hz); a machine's is its clock's
 * now converted at the clock's rate, rounding down (uam_machine_world_time). Sealing makes
 * the lookahead graph: machine i hears from machine j when a bus of the world's hub has a
 * port of each, a message from j taking at least the least latency of j's ports on it, and
 * when a cross wire runs from j into i, at the least latency of such wires. A machine may
 * run while its world time is below its grant: the least, over the machines it hears from,
 * of the earliest time each can act plus that latency. A running machine can act at its
 * world time; one that waits with nothing armed (its harts asleep, no timer, nothing in
 * flight to it) only when a message or a wire's change reaches it, so at the earliest a
 * machine it hears from can act plus that latency; a stopped one never. A machine that
 * hears from no machine has no grant. Each turn runs the machine furthest behind whose
 * grant is ahead of it, ties going to the machine created first, with uam_machine_run to
 * the least of its grant, `until_time` and its own time limit (uam_machine_set_max_time).
 * Where a machine is cut does not change what its guest sees: every message and every
 * change of a cross wire is delivered at its time.
 *
 * Until every machine has stopped or waits for a message that cannot come (true), until
 * all that run have reached `until_time` in world units (UAM_LINK_NEVER: no bound; false),
 * or until it is ended (true): by uam_world_stop, or under UAM_WORLD_END_FIRST by the first
 * machine that stops by request or fault. Can be called again; a world of one machine runs
 * here too (uam_machine_run is that machine's own entry). The world must be sealed;
 * otherwise nothing runs (an error line, true). uam_world_reason: why machine i stopped
 * (UAM_STOP_NONE while it runs or waits).
 */
bool            uam_world_run(uam_world *w, uint64_t until_time);
uam_stop_reason uam_world_reason(const uam_world *w, unsigned i);

/* When a run ends (uam_world_set_end): UAM_WORLD_END_ALL (the default) when every machine
 * has stopped or waits for ever, the others running on while one has stopped;
 * UAM_WORLD_END_FIRST at the first machine that stops (any reason but `until_time`), first
 * in world time: once one has stopped, the machines behind it run up to its time (no
 * further), and one that stops before it is the first; the others stand where their turns
 * left them. A machine that stops inside a catch-up of a remote window's owner (space.h)
 * ends the run at once: its reader's access saw it short of the access's time. */
typedef enum uam_world_end { UAM_WORLD_END_ALL, UAM_WORLD_END_FIRST } uam_world_end;
void            uam_world_set_end(uam_world *w, uam_world_end end);
/* End the world's run between two turns: the turn running now (from a device, a hook or a
 * signal handler of the thread running the world; on the threaded runner, from any thread
 * or any thread's signal handler) ends as uam_machine_stop ends a run,
 * and that machine does not count as stopped; between runs, the next run returns at once.
 * uam_world_stopped: whether the last run ended so, and the status given. */
void            uam_world_stop(uam_world *w, int64_t status);
bool            uam_world_stopped(const uam_world *w, int64_t *status);
/* The machine whose stop ended the last run under UAM_WORLD_END_FIRST (-1: none). */
int             uam_world_ended_by(const uam_world *w);
/*
 * For a tool that runs the world and pauses it (a monitor, a debugger; REDESIGN 21.6):
 *
 * uam_world_caught_stop: whether the last run ended at a stop of a remote window's owner
 * inside its catch-up (above), and the reader (-1: it did not). The owner then stands short
 * of the time of its reader's access, which already happened: neither going on nor a
 * snapshot is sound from there, and a tool takes the run to have ended.
 *
 * uam_world_resume: machine i, which stopped, takes part again in the next run (its stop
 * was the tool's: a breakpoint, a watchpoint, a guard it claims), as if it had not stopped.
 * Refused (false) after a stop inside a catch-up, and for a machine that did not stop.
 *
 * uam_world_step: run as uam_world_run does (no time bound) until machine i has retired
 * `insns` instructions more (every hart of it together) and its turn ends there: true and
 * *done, unless the run ended before (a stop, every machine waiting: *done false). The
 * other machines take their turns as in any run: those behind machine i run first, up to
 * their grants, so the world keeps exact time and a stepped run goes on as an unstepped one
 * would; each stands where its last turn left it, between two of its instructions.
 */
int             uam_world_caught_stop(const uam_world *w);
/* A stop asked for between runs (uam_world_stop: a signal while a tool holds the world
 * stopped), which the next run returns at at once; *status its status (NULL: not wanted). */
bool            uam_world_stop_pending(const uam_world *w, int64_t *status);
bool            uam_world_resume(uam_world *w, unsigned i);
bool            uam_world_step(uam_world *w, unsigned i, uint64_t insns, bool *done);
/* uam_world_step bounded in world time as well, as uam_world_run is by until_time
 * (UAM_LINK_NEVER: no bound), and with insns 0 a plain uam_world_run(w, until_time).
 * Returns what uam_world_run returns (false: every machine that runs reached until_time;
 * true for a machine i that has stopped, nothing run); *done as uam_world_step's. A fuzz
 * harness's run of an input (REDESIGN 21.8): the machine under test's instruction budget,
 * the world's time bound. */
bool            uam_world_step_until(uam_world *w, unsigned i, uint64_t insns,
                                     uint64_t until_time, bool *done);
/* World time (above): a machine's, and the world's (the least of its machines'). */
uint64_t        uam_machine_world_time(const uam_machine *m);
uint64_t        uam_world_time(const uam_world *w);
/* The world time `ticks` of m's clock take, rounding up (its clock's rate; a clock without
 * one: the ticks themselves). */
uint64_t        uam_machine_world_span(const uam_machine *m, uint64_t ticks);

/*
 * Give a node its machine: the machine's clock at `tick_hz` ticks per emulated
 * second (0: the clock's rate, uam_clock_hz), the node's state in the
 * machine's snapshots (as the record "state/link-NAME", NAME being the node's; a
 * further node of the same name as "state/link-NAME#2", in the order bound), and one
 * named input
 * per port, unless the machine already has an input of that name
 * (uam_machine_add_input, under the port's name) that hands the guest a block
 * of bytes as messages - see uam_link_input_deliver. Call it once the board is
 * built and before the first snapshot. The node must outlive the machine's devices
 * (free the world first, then the node). For a node of the caller's own (the runner's
 * --link node, which reaches a hub in another process); a machine's node in its world
 * is bound by sealing.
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
