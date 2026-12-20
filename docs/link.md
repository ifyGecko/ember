# Links: connecting emulations

A **link** carries timestamped messages between a device model and whatever it
is connected to: another emulation, a tool, a recorded trace, a fuzz input. It
is how two or more emulated devices talk over a channel that is not Ethernet —
a serial protocol, a field bus, a radio, a handful of wires — and how they do
so with **deterministic timing** when that is needed.

ember ships the mechanism and no protocol. A message is a payload of exact
length plus a key, flags and a kind; what those mean belongs to the device
models at the two ends.

Contents: [quick start](#quick-start) · [when to use it](#when-to-use-a-link)
· [concepts](#concepts) · [time](#keeping-time-free-loose-exact) ·
[using a port](#using-a-port) · [buses](#buses-and-media) ·
[one process](#several-machines-in-one-process) · [snapshots](#snapshots) ·
[fuzzing](#fuzzing) · [diagnostics](#diagnostics) · [cost](#what-it-costs) ·
[limits](#limits) · [wire protocol](#the-wire-protocol) · [API](#api-map)

## Quick start

Start a hub, then connect two emulations to it. Each gives its port a name, a
bus, and its own name on the hub. Here the two boards' console UARTs are wired
to each other, which works on every board:

```sh
uam-link-hub unix:/tmp/hub.sock --nodes 2 &
while [ ! -S /tmp/hub.sock ]; do sleep 0.1; done      # the hub is listening

uam-run -b BOARD --link p0=unix:/tmp/hub.sock,bus=wire --link-name left  \
        --console link:p0 left.elf &
uam-run -b BOARD --link p0=unix:/tmp/hub.sock,bus=wire --link-name right \
        --console link:p0 right.elf
```

On a board with a network port, `--nic PORT=link:p0` connects that instead
(ember's own reference boards have none; `build/tests/uam-test-run -b rv32-test`
has `net0`), and a board can hand a port to a device of its own
([using a port](#using-a-port)).

That is the default, `free` mode: messages are delivered as they arrive and
nothing is promised about time. For a run that is the same every time:

```sh
uam-link-hub unix:/tmp/hub.sock --sync exact --nodes 2 &
uam-run ... --link p0=unix:/tmp/hub.sock,bus=wire,latency=50us ...
```

About the hub:

- **Start it first.** An emulation that finds no hub exits with status 2.
- **`--nodes N` starts everyone together.** Each emulation waits at the hub,
  for as long as it takes, until N have connected. Without it each starts as it
  connects, and a message sent on a bus nobody else has joined yet goes
  nowhere, as on a cable not plugged in.
- **It leaves with its last emulation** (`--keep` makes it stay), and an
  emulation whose hub goes away exits with status 132.
- It listens on `unix:PATH` or `tcp:[HOST:]PORT`; HOST defaults to 127.0.0.1,
  so name an address of the machine (`tcp:0.0.0.0:7000`) for emulations on
  other machines to reach it.

## When to use a link

| You have | Use |
|---|---|
| Two emulations, Ethernet frames of 60 bytes or more, timing does not matter | `--nic PORT=udp:...` still works and needs no hub |
| Frames shorter than 60 bytes (they must arrive at their real length) | a link |
| More than two devices on one medium | a link (a bus) |
| A byte stream between two emulated UARTs | `--console link:PORT` |
| A device of your own: a bus controller, a radio, GPIO lines | a link port taken by the board |
| A run that must be repeatable, or a snapshot of several devices at once | a link, `--sync exact` |
| Fuzzing a device through its communication channel | a link port left unconnected, `--fuzz-input PORT` |

## Concepts

- **Message**: `time`, `key` (64 bits), `flags` (32), `kind` (32), and a
  payload of 0 to 16 MiB at its exact length. `key` is whatever the medium
  arbitrates or filters on (an identifier, a channel, a chip select). Flag bits
  0–15 are ember's (`UAM_LINK_F_ERROR`, `_LOST`, `_LATE`), bits 16–31 are the
  device models'. Kinds: `UAM_LINK_DATA` (payload bytes) and `UAM_LINK_LEVEL`
  (a line changed: `key` is the line, `payload[0]` the level).
- **Port**: one end of a device model's connection. What the device cannot
  take yet waits in the port; nothing is dropped.
- **Node**: one machine's ports, its clock, and its connection to a hub. Its
  name identifies it on the hub and must be unique there.
- **Hub**: connects nodes. It routes messages over named **buses** and, for
  nodes of other processes, decides how time is kept. `uam-link-hub` is a hub as
  a process; a world holds one for the nodes of its machines
  (`uam_world_link_hub`), which only routes: the world's runner keeps their time
  (below). A program can hold one of its own (`uam_link_hub_create`).
- **Latency**: how long a port's messages take to reach the far end. Each
  message is stamped with the sender's time plus its port's latency: that is
  when it takes effect at the receiver.
- **Grant**: on a hub that keeps time, the time a node may run to. A node that
  reaches its grant tells the hub where it stands and waits for a new one: a
  **round trip** to the hub, which is what keeping time costs.

Port, bus and node names are up to 31 characters.

## Keeping time: free, loose, exact

The hub chooses (`--sync`); every node connected to it follows. Between machines of
one process (a world, [below](#several-machines-in-one-process)) time is always kept
exactly, by the world's runner: the modes are for hubs of other processes.

| Mode | What is guaranteed | Cost | Use it for |
|---|---|---|---|
| `free` (default) | Nothing about time. A message is delivered when it arrives. | none | real hardware and tools at the far end; links whose protocol tolerates any timing |
| `loose[=TIME]` | No node runs more than TIME (default 1 ms) further ahead than the others allow. A message whose time has already passed is delivered at once and flagged `UAM_LINK_F_LATE`. Not deterministic. Every port needs a latency, as for `exact`. | a round trip to the hub per grant | emulations whose guest timeouts must not fire spuriously |
| `exact` | Every message is delivered at its time, ties in a fixed order. A run is deterministic. | a round trip per grant; grants are a latency long while a guest is busy | repeatable runs, regression tests, a snapshot of all nodes at one moment |

**`free` and guest time.** Each emulation's virtual time runs as fast as its
host allows, so two `free` nodes drift apart: one can be seconds of guest time
ahead of the other. A guest timeout (a retransmit timer, a bus-off counter)
can then fire although the answer took a millisecond of host time. Either pace
both to the host clock (`--realtime`), or use `loose`.

**How `exact` works.** A node only passes a tick once every message that takes
effect before it is known. Each node tells the hub where it stands; the hub
grants it time up to the earliest moment a neighbour's message could arrive,
which is that neighbour's position plus its latency. The latency is therefore
the *lookahead*: the longer it is, the further a busy node runs between round
trips. A machine whose processors all wait tells the hub how long it stays
quiet (until its next timer), and the others run ahead to there.

What `exact` needs:

- **A latency on every port** (`latency=TIME`, at least one time unit). A hub
  that keeps time, `loose` or `exact`, refuses a port without one.
- **Every node present at the start**: `--nodes N` holds every node at the
  hub until N have joined (in any mode), so none runs ahead alone.
- **Stable names** (`--link-name`): ties between messages for the same instant
  are broken by the sender's name, so the order nodes connected in does not
  matter.
- **No other source of nondeterminism**: an interactive console or a `tap`
  network port still makes a run differ. Use `--console file:OUT` or `null`.
  (A console that can produce input also keeps an idle node from promising to
  stay quiet, which costs round trips.)

What `exact` promises to be identical from run to run: the guests' state and
everything they observe, and the `--trace link` output. Where blocks are cut
follows the grants, so `--trace blocks` and the executor's statistics may
differ.

**What a tick is worth.** A machine's ticks count instructions; on a link they
have to mean time. `--link-tick-hz N` says how many ticks make an emulated
second (default: `--realtime`'s rate, else 100 M). Two machines with different
rates meet in link time. The hub's time unit is the picosecond (`--unit`
changes it; 64 bits of picoseconds are 213 days).

## Using a port

`--link PORT=HUB[,bus=BUS][,latency=TIME]` creates port `PORT`. `HUB` is
`unix:PATH`, `tcp:HOST:PORT`, or `none` (not connected). `BUS` defaults to the
port's name, so two emulations that both call their port `p0` meet without it.
`TIME` is a number with `ps`, `ns`, `us`, `ms` or `s`, and defaults to 0.
Ports that name the same hub share one connection (one node); ports on
different hubs, or some on a hub and some on `none`, make one node per hub,
all under the emulation's `--link-name`. A port is then used in one of three
ways.

**As a console** — `--console link:PORT`. The bytes of one UART write are one
message; a message's bytes are the UART's input. Any board's console works.

**As a network port** — `--nic NAME=link:PORT[,pcap=FILE]`. A frame is a
message at its exact length (nothing is padded to 60 bytes). The line is up
while the port reaches a hub.

**By a device of the board's own.** The board looks the port up by name and
its device model takes it:

```c
/* in the board's build function */
uam_link_port *port = uam_board_config_link(cfg, "bus0");   /* --link bus0=... */
if (port)
    my_controller_attach(dev, port);

/* in the device model */
static bool my_can_receive(void *ctx) { return rx_fifo_has_room(ctx); }

static void my_receive(void *ctx, const uam_link_msg *m)
{
    my_dev *d = ctx;
    if (m->flags & UAM_LINK_F_LOST) {       /* our own message: it lost the bus */
        retry_later(d);
        return;
    }
    rx_fifo_push(d, m->key, m->data, m->len);
    uam_signal_set(&d->irq, 1);
}

void my_controller_attach(my_dev *d, uam_link_port *port)
{
    d->port = port;
    uam_link_port_set_frontend(port, my_can_receive, my_receive, NULL, d);
}

/* the guest wrote the transmit register */
uam_link_send(d->port, identifier, 0, UAM_LINK_DATA, payload, len);

/* the guest read the receive FIFO: there is room again */
uam_link_accept_input(d->port);
```

A line (a GPIO, a strobe) to another process is the same with `UAM_LINK_LEVEL`:
send when the level changes, with the line number as the key. Between two machines
of one process a line needs no device model of its own: a cross wire
(`uam_wire_cross`, below) carries it. A device model may use any
kind below `0x80000000` for messages of its own; the hub passes them on unread.

What a device model should know:

- **Nothing connected.** `uam_board_config_link` returns NULL when the option
  was not given, and `uam_link_send` returns false when the port reaches no
  hub. Model both as the real part behaves with nothing on the wire.
- **Events.** The fourth argument of `uam_link_port_set_frontend` is called
  with `UAM_LINK_EV_UP` when the port reaches a hub, `UAM_LINK_EV_DOWN` when
  the hub is gone, and `UAM_LINK_EV_REWOUND` after a snapshot restore the far
  end did not take part in ([snapshots](#snapshots)).
- **No room.** While `can_receive` returns false the message waits in the
  port. Call `uam_link_accept_input` when room appears; a model that is not
  told when that is asks to be offered the messages again later with
  `uam_link_port_retry(port, ticks)`.
- **Flags of its own** start at `1u << UAM_LINK_F_MODEL_SHIFT` (bit 16).
- **State.** What the device has taken belongs in its own `save`/`restore`;
  what still waits in the port is saved by the node. An adapter that keeps
  messages on the port's behalf registers them with `uam_link_port_set_state`.
- **Headers.** A device includes `uam/link.h` only. `uam/host.h` (hubs,
  connections, the chardev and netdev adapters) is for the program that builds
  the machine, not for boards or devices.

A worked example with its state saved is the `msgport` device of the test
board `rv32-test` (`tests/boards/test_boards.c`), on the port `msg0`.

## Buses and media

A bus is created the first time a port names it, as a broadcast bus. Declare
it on the hub to give it another medium (`--bus NAME=MEDIUM`):

| Medium | Behaviour |
|---|---|
| `broadcast` | Every other port on the bus gets every message. |
| `p2p` | The same; a third port is refused. |
| `arbitrated[,slot=TIME]` | Messages for the same time contend: the lowest key takes the bus and goes to everyone else; the others return to their senders flagged `UAM_LINK_F_LOST`. Times are rounded up to the slot. Under `free` nothing contends: each message has the bus to itself. |
| custom | In a program of your own: `uam_link_hub_set_medium(hub, bus, fn, ctx)` installs `fn(ctx, hub, bus, member, port, msg)`, called for each message sent on the bus; it hands messages on with `uam_link_hub_deliver(hub, member, port, msg)`: to whom, when, and changed how is its business (on a hub that keeps time, never earlier than the message's own time). |

A program that holds the hub itself declares a bus with
`uam_link_hub_add_bus(hub, name, medium, slot)`, which is what `--bus` does.

## Several machines in one process

The machines of one world (`uam/world.h`) talk over the world's hub. A board
gives a machine its link ports through the machine, which makes the machine's
node (named after the machine, held by the world); it declares the hub's buses
through the world. Sealing binds the nodes and makes the world's lookahead
graph, and `uam_world_run`, the world runner's turns, drives the machines on one
thread, keeping exact time between them:

```c
static uam_status build(uam_world *w, const uam_board_config *cfg)
{
    uam_link_hub *hub = uam_world_link_hub(w);
    uam_link_hub_add_bus(hub, "wire", UAM_LINK_POINT_TO_POINT, 0);
    uam_machine *a = uam_machine_new(w, "a");
    /* ... harts, memory, a device ... */
    uam_clock_set_hz(uam_machine_clock(a), 1000000000);  /* what a tick is worth; default 100 M */
    uam_link_port *pa = uam_machine_add_link_port(a, "p0", "wire", 50 * 1000 * 1000 /* ps */);
    /* ... hand pa to the device (uam_link_port_set_frontend); the same for "b" ... */
    return UAM_OK;
}

uam_world *w = uam_world_new();
board->build(w, &cfg);
uam_world_seal(w);                                 /* joins, the nodes bound, the first reset */
uam_world_run(w, UAM_LINK_NEVER);
uam_world_free(w);                                 /* the machines, their nodes, the hub */
```

No sockets and no waiting. The hub routes each message (its buses' media as
above) and hands it to the receiving node as a timer at its time; it grants
nothing. The runner keeps the time, from a **lookahead graph** made at sealing: a
machine hears from every other machine on a bus it has a port on, a message
taking at least the least latency of the sender's ports on that bus, and from
every machine a cross wire (below) runs from, at the wire's latency. A machine
may run while its world time is below its **grant**: the least, over the
machines it hears from, of the earliest each can act (a running machine at its
world time, one that waits with nothing armed when a message can first reach it,
a stopped one never) plus that latency. Each turn runs the machine furthest
behind whose grant is ahead of it, ties to the machine created first, to the
least of its grant and the bound; after it, only the grants of the machines that
hear from it are made again. Where a machine is cut changes nothing its guest
sees, so the result is deterministic and the same on the interpreter and the JIT.

- World time is in picoseconds (the hub's unit if its configuration sets
  another): `uam_machine_world_time(m)`, and `uam_world_time(w)`, the least of
  them.
- **Exact only.** The world's hub is made keeping exact time, and sealing
  refuses `free` and `loose` on it (naming the hub) wherever a machine has a
  link port: two machines of one process gain nothing from drifting apart, and
  a turn costs some 20 ns. Free and loose time are for hubs of other processes
  (`uam-link-hub`). Sealing also refuses a port of latency 0 on a bus another
  machine is on (naming both ports): neither machine could run ahead of the other.
- Add the ports and declare the buses before sealing the world (`uam_world_seal`,
  uam/world.h), which binds each node to its machine (`uam_link_node_bind`: the
  clock at its rate, `uam_clock_hz`, the one the machine's devices count with; the
  node's record in the machine's snapshots, a named input per port) and attaches
  it to the hub, in the order the machines were created. A port added after it is
  refused (`UAM_ERR_SEALED`), and so is a machine (`uam_machine_new`).
- **Every machine takes part.** A machine with no link port, or on no bus with
  another, hears from nobody: it has no grant, and runs to the bound in one turn.
- `uam_world_run(w, until)` returns true when every machine has stopped or waits
  for a message that cannot come, and false when all that run have reached
  `until` (in world time; `UAM_LINK_NEVER` for no bound). It can be called again.
  `uam_world_reason(w, i)` says why machine `i` stopped. A machine that stops
  holds nobody back: the others run on, unless `uam_world_set_end(w,
  UAM_WORLD_END_FIRST)` makes the first stop end the run (`uam_world_ended_by`
  names it). `uam_world_stop(w, status)` ends a run between two turns, from a
  device, a hook or a signal handler; `uam_world_stopped` says so afterwards.
- **Cross wires.** A line from one machine into another is a cross wire
  (`uam/wire.h`): `uam_wire_cross(out, in, latency_ps)`, or by path,
  `uam_wire_cross_named(w, "a/uart0:irq", "b/pic:in3", latency_ps)`. It needs
  no hub and no port. Each change of the output arrives at the sender's world
  time plus the latency, rounded up to a tick of the receiving machine, as a
  timer of that machine: after its own timers due at that tick, before the link
  messages due there; several at one tick by their time, then the sending
  machine in the order created, then the order made. The wire is an edge of the
  lookahead graph from sender to receiver, so a change is never late and a
  waiting receiver is woken by it. Sealing refuses a latency below one tick of
  the receiving machine, two ends of one machine, an input already driven (but
  a wired-OR's `in` and the reset requests, which take many) and an output also
  wired in its own machine (a fan-out brick takes both), naming both ends.
  Neither machine's reset touches the wire; what is in flight is in the
  receiving machine's snapshot (the record `state/cross-wires`, in the world's
  snapshot with the machine's other records).
- **Remote windows.** A range of one machine's space (the reader's) may be the
  memory of another (the owner's): `uam_space_map_remote(reader, name, base,
  size, owner, owner_base, attrs)` (`uam/space.h`), before sealing. The window is
  a device region of the reader (a brick of kind device, type `remote-window`,
  named `name`), so it is never on the inline path, and a fetch from it faults:
  data only. Each access first brings the owner up to the access's world time
  (a run of the owner from inside the access, on the same thread, the owner's
  instructions and events at that tick excluded: an access at a tick comes before
  the owner's own timers, cross-wire changes and messages due there), then is
  made in the owner's space as a tool's access: a write marks the owner's pages
  dirty and drops its translations of them. A device of the reader moves a block
  with one catch-up (`uam_remote_read`, `uam_remote_write`);
  `uam_remote_get_stats` counts accesses and catch-ups. In the lookahead graph
  the window is an edge of latency 0 from reader to owner, so the owner never
  passes its reader's time, and the reader's grant is bounded by whatever bounds
  the owner. Sealing refuses (naming both bricks) a range that is not wholly RAM
  or ROM of the owner, two machines with windows onto one owner, and windows that
  form a cycle; the call refuses a window onto its own machine or onto a machine
  of another world. Refused at run time: a catch-up of a machine that is in a run
  of its own (the access faults, logged once), and running, or taking or
  restoring a snapshot of, a reader in the middle of an access (the world's
  snapshot too). The window holds nothing: each machine's memory is in its own
  part of the world's snapshot, and owner and reader are restored together with
  the turns (either alone is refused); a reset of either touches nothing of the
  other.
- An arbitrated bus settles what it holds for a time once every machine on it
  has passed that time, which the runner tells the hub; until then no machine on
  it passes the message's time.
- Host input (a console or network port the host reads from a file descriptor)
  reaches its machine only from that machine's own run, at its time, never in
  another machine's turn: the host loop's seat of a machine services that
  machine's sources, and marks the run state of another machine whose source has
  input waiting, which the runner wakes. A machine that waits with no timer armed
  never blocks the world's one thread: its turn ends and it parks. When every
  machine waits, the runner asks the host loop to wait for host input
  (`uam_world_set_host_wait`, internal); a world without host input has no such
  wait and its run ends as before, at no cost per turn. Input comes from outside
  world time: the machine it wakes first skips to the time of the machine furthest
  on, as if it had waited until then, so that its answer reaches the others no
  sooner than where they stand. A run with host input is as deterministic as its
  input's arrival; scripted consoles (`string:`, `script:`, `file:,in=`) have no
  host file descriptor and stay deterministic.
- A machine's node in its world and a node of the caller's own are separate:
  the runner's `--link` ports are on a node it makes, connects to a hub in
  another process and binds to the machine itself (`uam_link_node_bind`), and
  a board finds them with `uam_board_config_link`. A machine may have both.

### uam-run on a board of several machines

A board declares several machines by creating them in its `build` (`uam_machine_new(w,
"a")`, `uam_machine_new(w, "b")`), each with its own harts, memory and devices, joined by
link ports on the world's buses, cross wires and remote windows as above. `uam-run` (and a
board's own runner, `uam/runner.h`) builds the world, seals it and runs it with the
world's runner in exact time, `UAM_WORLD_END_FIRST`: the run ends at the first machine
that stops, by request, fault, guard, breakpoint or rule, the others standing where their
turns left them. A board of one machine runs as it always has.

What the board takes from the command line, by machine:

- `--image MACHINE=PATH`: the board looks each image up by its machine's name
  (`uam_board_config_image(cfg, "a")`) and places it (`uam_machine_add_image`). The IMAGE
  operand, `--raw-base` and `--entry` are refused.
- `--console MACHINE/SPEC`: the world's backend `/MACHINE.console`, which the board finds
  with `uam_world_find(w, "/a.console")` (`uam_brick_chardev`); a machine without one has
  no console (its output is dropped). A plain `--console SPEC` is refused. A console with
  host input (`stdio`, `stdio-raw`, `pty`, a socket) is taken: its input reaches its
  machine and wakes it (above); one machine's console at most on stdio (the process has
  one stdin).
- `--nic MACHINE/PORT=SPEC` (`uam_board_config_netdev(cfg, "a/net0")`, the backend
  `/a.net0`) and `-o MACHINE/KEY=VALUE` (`uam_board_config_option(cfg, "a/net0.mac")`):
  the board reads them by those names; a `-o` it never reads is refused as on a board of
  one. A network port the host serves (`tap`, `tun`, `udp:`) is taken as a console with
  host input is.

Every option that acts in a machine names it, with an item `machine=NAME` (as a last
`,item`, like `hart=` and `space=`) or with the machine part of its `hart=` or `space=`
(`hart=a/hart0`); the two must agree. Without one the run is refused, listing the
machines; so is a machine the board has not. On a board of one, `machine=` must name its
machine (`main` on the reference boards) and changes nothing. The options:

| option | on a board of several machines |
|---|---|
| `-t LIST` | per `-t`, in the machine named; several `-t` for one machine add up (the selectors of the last); `link` taps the machine's node in the world |
| `--break`, `--log-pc`, `--on`, `--on-file FILE,machine=M` | in that machine; a symbol is looked up in its image (`--image M=PATH`) |
| `--guard`, `--watch`, `--dump-mem`, `--history N`, `--mmio-rule` | in that machine (its spaces and harts) |
| `--quantum N`, `--caches`, `--map` | in that machine; without one, in every machine |
| `--trace-file`, `--trace-range`, `--trace-mmio-range`, `--trace-after`, `--log-stamp`, `--jit`, `--no-chain`, `--no-opt`, `--no-verify`, `--block-insns`, `--max-stall`, `--virtual-time`, `-v`, `-s`, `-d`, `--state-digest` | every machine |
| `--max-time TIME` | the run's bound in world time (exit 124); also on a board of one, in its clock's time |
| `--save-snapshot`, `--load-snapshot` | the world's snapshot (`uam_world_save_snapshot`, `uam_world_load_snapshot`): every machine and the turns, format 5 |
| `-n`, `--max-ticks` | refused (`--max-time`): an instruction or tick count of one machine is no bound of a world |
| `--link*`, `--realtime`, `--uart-input`, `--ram`, `--unknown-mmio`, `--mmio-input`, `--snapshot-at`, `--guard-returns`, `--return-ok`, `--backtrace` | refused, naming the option |
| `--monitor SPEC`, `--monitor-wait`, `--monitor-hold` | one monitor over the world (below; `docs/monitor.md`) |
| `--gdb MACHINE/PORT` | a gdb stub for that machine on PORT (a machine of harts of several kinds: PORT, PORT+1, ... as on a board of one), all-stop (below); a `--gdb` per machine debugged |
| `--monitor-script`, `--monitor-log` | refused (their timed lines count one machine's instructions) |
| `--max-time` with `--gdb` or `--monitor` | refused (the monitor's `run-for TIME` runs for a time) |
| `--fuzz-*`, `--cov-*`, an extension's options, and on a fuzz run `-n`, `--mmio-input`, `--guard-returns`, `--return-ok`, `--backtrace` | the fuzz harness on the machine under test, named by `--fuzz-begin ...,hart=MACHINE/HART` (or `--fuzz-input MACHINE/ROUTE`), the others beside it ([below](#fuzzing); `docs/fuzzing.md`) |

Each machine's trace and log lines start with its name (`a: link msg0 tx ...`, `b: guard
...`, `a: pc=...` of `-d`); the runner's own lines name it after `uam-run:`. The closing
lines come last: every machine but the one that ended the run where it stands (`waiting`
or `running`, or why it stopped), then that machine's, as a board of one's with its name
and world time:

```
uam-run: b: waiting at pc=0x80000356 after 30641 instructions, world time 306410000
uam-run: a: stop requested (status 0) at pc=0x80000044 after 16111 instructions, world time 330150000
```

The exit status is that machine's, as on a board of one (its firmware's status, 127 a
breakpoint or rule, 129 a guard, ...); 124 when the run reached `--max-time` (`uam-run:
world: time limit`), 130 after SIGINT or SIGTERM (`uam_world_stop`), 125 when no machine
can go on. `--state-digest` prints each machine's digest and the world's. A world's
snapshot saved at `--max-time` and loaded by a later run goes on as the run would have;
a machine stopped in it stays stopped. The run ends at the first stop in the runner's turn
order, which is world-time order except where a machine is held back (a window's owner
waits for its reader): where the others stand then depends on where their turns were cut,
unless they wait for good. `-d` and `--state-digest` of such a machine are of a point on
its way, not of its end.

#### The monitor and gdb on a world

One monitor runs over the world (`uam_monitor_create_world`): its clients, ways in and run
control are the world's, and each machine has a machine's monitor that runs the commands
acting in it. A command acting in a machine names it, as the runner's options do
(`regs hart=b/hart0`, `x 0x80000000 16 hart=a/hart0`, `dev b/uart0`, `send b/console
TEXT`), or acts in the machine of the hart the client selected (`hart b/hart0`); naming
none is refused with the machines. `status` names the machine that stopped or ended the
run and gives each machine's world time, count and harts. `stop` ends the world's run
between two turns (all-stop: every machine stands between two of its instructions, at
its own world time; a stop asked while every machine waits for host input ends that
wait). A breakpoint, guard or rule of any machine stops the world: the machines behind
it run up to its time first (`UAM_WORLD_END_FIRST`), the reason names the machine (`b:
break 1`), and `cont` takes that machine's stop back (`uam_world_resume`) so it goes on
as if it had not stopped. `step [N] [hart=MACHINE/HART]` runs until that machine has run N
instructions more (`uam_world_step`): the others take their turns as in any run, those
behind it first, so a stepped world goes on exactly as an unstepped one. `run-for TIME`
runs for TIME of world time; `until` is refused (a breakpoint and `cont` do it). `snap
save NAME [FILE]` and `snap load NAME|FILE` take and restore the world's snapshot
(`uam_world_snapshot_*`) while it is stopped, and a run continued from a loaded snapshot
is the run that followed the save.

gdb takes a stub per machine (`--gdb a/1234 --gdb b/1235`, `uam_gdb_serve_world`), each
a remote target of its own. The world runs while every stub still taking part has a
client that let it go on (continue or step): one client's `continue` alone runs nothing.
A breakpoint, watchpoint or guard of any machine, or a client's Ctrl-C, stops the world
between two turns, and every client hears a stop: the one concerned its own (`T05
swbreak`, a watch, `T02` for its Ctrl-C), the others signal 0 (`T00`) at their thread,
so every gdb shows its machine stopped. A step runs the world until the stepping
thread's machine has retired an instruction of that thread (`uam_world_step`, exact time
as above), the others hearing `T00`. A client that detaches lets its machine go: it no
longer holds the world. A kill ends the run for all (the others hear `X09`, exit 130). A
machine that stops for good (its firmware's exit) ends the run: every client hears
`W` with that machine's status. gdb's `monitor CMD` is not offered on a world.

A stop of a remote window's owner inside its catch-up (a breakpoint in the owner reached
while the reader's access brings it up to the access's time) ends the run at once: the
reader's access already saw the owner short of the access's time, so neither going on
nor a snapshot is sound from there (`uam_world_caught_stop`). The monitor shows it as
the run's end (`caught: yes`) and refuses `cont` and `snap save` (`snap load` brings the
world back); gdb shows the stop, and the next resume ends the session.

The test boards `pair-test` (two RV32 machines, `a` and `b`, each `rv32-test`'s machine:
the message port `msg0` on the bus `words` at 20 us, a doorbell `bell` whose output rings
the other machine's over a cross wire of 1 us, and `b`'s 64 KiB window onto `a`'s RAM at
`0x80F00000`) and `rv32-mips-pair-test` (an RV32 `rv` and a big-endian MIPS32 `mips` at
80 MHz) are in `tests/boards/test_boards.c`, with their firmware in
`tests/firmware/pairtest.c` and `pair.h`; `tests/firmware/echotest.c` is a machine asleep
until console input comes. `tests/world/world-input.sh` checks host input (scripted
consoles repeated alike, a pipe-fed console waking its machine beside a waiting or a busy
one), `world-monitor-check.py` the monitor and `world-gdb-check.py` the stubs (on
`pair-test` and `rv32-mips-pair-test`). `tests/world/world-hub.sh` runs
`tests/link/hub-trace.sh`'s words scenario on `pair-test` and checks that each machine's
record (`--trace link`, console, closing line, `-d`) is the record of two processes on an
exact hub, `tests/link/hub-trace.ref`, in both its scenarios (words through `msg0`; frames
through each machine's `net0` on a link port of the world, `-o M/net0.bus=wire -o
M/net0.latency=50us`). As uam-run ends the world at `a`'s stop, `b`'s end is reached by a
second run from the world's snapshot saved there.

## Snapshots

A node's queues and timers are part of its machine's snapshot (the record
`link-NAME`), and so is the queue of a console or network port that sits on a
link: the port's record holds it, not a `backend/NAME` record of the stream
(`uam/backend.h`), so the bytes are saved once. A message enters the console or
network port through `uam_stream_input`, stamped with the time its port delivers it.
Rules:

- A snapshot taken with link ports restores only with the same ports in the
  same order and the same `--link-name`: the record is named after the node,
  and each port's name is checked. Create ports before the first snapshot.
- A machine without link ports is unchanged: its snapshots are byte for byte
  what they were.
- **Not connected** (`none`): a snapshot is complete.
- **Connected to a `free` or `loose` hub** of another process: a
  snapshot holds this node only. What is at the far end does not go back with
  it. On restore the device models get `UAM_LINK_EV_REWOUND` (a network port
  sees its line drop and come back), so a protocol can resynchronise as after
  a pulled cable.
- **Several machines in one process**: take the world's snapshot between two
  calls of `uam_world_run` (`uam_world_snapshot_take`, `uam/snapshot.h`): every
  machine and the world's turns (each machine stopped or not and why, waiting or
  not, and what reached it since) in one snapshot and one file (format 5, the
  format of every snapshot). Inside a run it is refused: in a turn, and in the
  middle of a remote window's access whose owner is caught up. What is in flight
  between machines is the receiving machine's own: a message in its node's
  record, a cross-wire change in its record `state/cross-wires`. The machines
  stand where their turns ended, each at its own world time: a machine with no
  edge runs to the bound, a stopped one stays where it stopped, and only on a
  shared bus are two machines within a latency of each other. To go back,
  `uam_world_snapshot_restore`: it checks every machine (the same count, the
  same names in the order created, each machine's bricks) before anything
  changes, puts back every machine and then the turns. The run then ends as
  the uninterrupted one would have, and the same world run to the same world
  time, cut anywhere on the way, gives snapshots of the same bytes (`test_link`,
  `test_world_snapshot`). One machine of such a world restored alone
  (`uam_snapshot_restore`) is refused. What an arbitrated bus holds is not in a
  snapshot: when it holds a message, the restore detaches the nodes from the
  hub, which forgets it, and attaches them again (`uam_world_unlink`,
  `_relink`, which a program no longer calls itself); otherwise the nodes stay
  attached.
- **What a node saves holds nothing of its hub's progress** (the grant it had
  reached, which on a hub of other processes the host's timing decides): a
  restored node waits for its hub's next grant, and `--state-digest` on an
  `exact` hub is the same in every run.
- **Connected to an `exact` hub**: take one consistent snapshot of every node
  by stopping them all at the same link time:

  ```sh
  uam-run ... --link-stop-at 2ms --save-snapshot a.snap     # on every node
  ```

  Each node runs to that time, the hub confirms once all stand there and
  everything sent before has been handed over, and each saves and exits with
  status 0 (not the 124 of a time limit). To resume,
  start a new hub and every node with `--load-snapshot`; the run continues
  exactly as the uninterrupted one would have. The hub needs no file.

## Fuzzing

A fuzz run restores a snapshot for every input, and whatever is at the other
end of a hub does not go back with it. So:

- **A run that fuzzes is not connected to a hub** — `uam-run` refuses it.
- **The port is the input.** Leave it unconnected and name it as the route:

  ```sh
  uam-run -b BOARD --link bus0=none --fuzz-begin ADDR --fuzz-input bus0 ...
  ```

  The input's bytes are records, each a 16-bit little-endian length followed
  by that many payload bytes; each record becomes one `UAM_LINK_DATA` message
  handed to the port, in order. A record that runs past the end takes what is
  left; an input shorter than two bytes is one message, and so is a single
  byte left behind the last record: no byte of an input goes unused. The messages carry key 0 and no
  flags. A board that wants another framing, or keys and flags from the input,
  publishes an input of its own (`uam_machine_add_input`) and hands each
  message to the port with `uam_link_port_inject(port, &msg, 0)`.
- A port named like an input the board already has (`uart0` on the stock
  boards) does not become one; the runner says so. Give the port another name.

**Several machines in one process.** A board of several machines fuzzes one of them,
the machine under test, with the others running beside it in exact time: every input
starts from the world's snapshot at the begin pc, the input reaches the machine under test
(which may pass it on over the board's links, wires and windows within the input's run),
and its boundaries, oracles and coverage are that machine's. A machine beside it that
stops first is a verdict of its own, crash (peer), naming it. Before each input only the
machines something reached since the snapshot are restored; a machine that waited
through the input is left as it stands. In `docs/fuzzing.md`, *A board of several
machines*:

```sh
uam-run -b pair-test --image a=target.elf --image b=peer.elf \
    --fuzz-begin handler,hart=a/hart0 --fuzz-input uart0 --fuzz-replay inputs/
```

Its runs keep no connection to the host: consoles that take host input and `--nic` are
refused, as are `--gdb` and the monitor. Fuzzing emulations of several processes together
(over a hub) is not built (see [limits](#limits)).

## Diagnostics

All off unless asked for.

- `--trace link`: one line per message a port sends (`tx`) or hands to its
  device (`rx`), with time, key, flags, kind, length, the first 16 payload
  bytes, and for `rx` the node's own time (`at=`), followed by the guest pc
  and instruction count. `time=` and `at=` are in the hub's unit, picoseconds
  unless the hub was given another. A program of its own gets the same
  messages with `uam_link_node_set_tap`.
- `uam-link-hub --log`: joins, leaves, refusals, and every message routed.
- A message delivered after its time carries `UAM_LINK_F_LATE` and is counted
  in the port's statistics (`uam_link_port_stats`: sent, received, dropped for
  want of a hub, late).

Exit statuses: `uam-run` exits **132** when its hub goes away, **125** when
every node on a timed hub is idle with nothing left that could wake any of
them, and **2** when a hub cannot be reached or refuses a port.

## What it costs

A machine with no link pays nothing: no check on any path, and its snapshots
are unchanged. With a link, `tests/link/throughput.py` measures the rest
(`meson test -C build --suite link-throughput`); the figures for the recording
host are in `tests/link/throughput.ref`.

Two `linktest` guests on `rv32-test` exchanging 17-byte frames through a hub on one
x86-64 host, on the JIT (`--runs 5`, the best of each):

| Run | Result | Host time per message |
|---|---|---|
| `udp` — `--nic udp:` straight to the peer, 60-byte frames, no time kept | 31 600 messages/s | 32 µs |
| `free` — through a hub that keeps no time | 19 800 messages/s | 51 µs |
| `loose` — 1 ms skew | 31 400 messages/s | 32 µs |
| `exact` — lockstep, guests asleep between frames, 50 µs latency | 26 600 messages/s | 38 µs |
| `bytes` — lockstep, the console as the link, one message a byte, 87 µs latency, the UART polled | 6 900 messages/s | 145 µs |

| Run | Host time, relative to the same guests running free of each other |
|---|---|
| `exact-busy` — lockstep, both guests polling, 500 µs latency | 7.4× |
| 50 µs latency | 22× |
| 5 µs latency | 205× |

(The timed modes look for the other side's answer for 30 µs before going to sleep
for it, which is why `loose` and `exact` beat `free` here; `free` never waits for the
hub at all, it only sleeps when its guest does. The guests' polling loop runs at
3.6 G instructions/s on this host, so a latency of 50 µs at 100 M ticks/s is 1.4 µs of
host time: the busy figures are almost entirely the round trips.)

How to read that:

- `free` costs a hop through the hub process per message, compared with a UDP
  socket straight to the peer.
- `exact` with guests that sleep between messages costs little more than
  `free`: an idle machine tells the hub how long it stays quiet, so a message
  costs a few round trips whatever the latency.
- `exact` with guests that never sleep costs one round trip per latency of
  guest time, so the slowdown grows as the latency shrinks. Set the latency to
  what the medium really takes for a **frame**, not for a bit.
- One message per UART byte means one latency per byte. A device model of
  your own can send a whole frame as one message.

## Limits

Inherent in keeping exact time:

- **Nothing takes effect in zero time between two emulated processors.** A
  latency of at least one time unit is the lookahead. A full-duplex exchange
  where the answer travels during the request (SPI), or an acknowledge inside
  the transfer (I²C), arrives one step late across a link; model the
  responder as a device in the same machine, or have the controller's model
  hold the guest until the answer is in.
- **`exact` needs every node to keep virtual time.** Real hardware, or a tool
  that does not speak the hub's protocol with reports and grants, belongs on a
  `free` or `loose` hub.
- **A node waiting for a peer that is stopped waits too**: pausing one
  emulation in a debugger pauses all of them, and a node blocked that way
  cannot be interrupted from its own debugger.

Not built yet (in `TODO.md`):

- fuzzing emulations of several processes together over a hub (the machines of one
  process fuzz together on a board of several machines; between processes, the port as
  the input, from a snapshot taken after the peers' handshake, covers the usual cases);
- the machines of one world on several host threads (a world of linked machines runs on
  one thread; [`threads.md`](threads.md));
- `uam-run` driving more than one machine;
- a machine on more than one hub that keeps time (several buses on one hub
  are fine, and so are several hubs when at most one keeps time);
- a shared-memory transport, and a converter from the hub's log to pcapng.

## The wire protocol

A unix or TCP stream of frames, all integers little-endian:

```
u32 length of the body    u16 type    u16 0    body
```

A reader skips frame types it does not know. Version 1:

| Type | From | Body |
|---|---|---|
| 1 HELLO | node | u32 version, u32 capabilities (0), name |
| 2 WELCOME | hub | u32 version, u32 capabilities (0), u32 sync (0 free, 1 loose, 2 exact), u32 0, u64 time units per second, u64 skew |
| 3 PORT | node | u32 port, u32 0, u64 latency in units, bus name |
| 4 READY | node | — (its ports are declared) |
| 5 JOINED | hub | — (sent once every node the hub waits for, `--nodes`, has joined) |
| 6 ERROR | hub | text; the connection ends |
| 7 MSG | both | u32 port, u32 flags, u32 kind, u32 source, u32 sequence, u32 0, u64 time, u64 key, payload |
| 8 REPORT | node | u64 reached, u64 quiet until, u64 messages received so far |
| 9 GRANT | hub | u64 time the node may run to |
| 10 QUIESCENT | hub | — (every node is quiet; nothing will happen) |
| 11 BARRIER_AT | node | u64 time (it stands there) |
| 12 BARRIER_DONE | hub | u64 time (every node does) |
| 13 BYE | either | — |

A session: HELLO, WELCOME, one PORT per port, READY, JOINED (or ERROR), then
MSG in both directions and, on a hub that keeps time, REPORT and GRANT. A node
that does not report is simply never granted time by anyone waiting on it, so
a tool that only sends and receives messages belongs on a `free` hub.

## API map

| Header | What |
|---|---|
| `uam/link.h` | messages; ports (`uam_link_send`, `uam_link_port_set_frontend`, `uam_link_accept_input`, `uam_link_port_retry`, `uam_link_port_inject`, `uam_link_port_set_state`, `uam_link_port_stats`); nodes (`uam_link_node_create`, `_add_port`, `_set_tap`, `_save`, `_restore`); the transport interface a hub connection implements; the hub (`uam_link_hub_create`, `_set_config`, `_add_bus`, `_set_medium`, `_deliver`, `_attach`, `_reset`, members) |
| `uam/world.h` | a machine's link ports (`uam_machine_add_link_port`, `_link_node`; the rate is the clock's, `uam_clock_set_hz`), the world's hub (`uam_world_link_hub`), `uam_world_seal` (binds the nodes), `_unlink`, `_relink`, `uam_world_run` (the world runner's turns), `_set_slice`, `_reason`; `uam_link_node_bind`, `uam_link_input_deliver` |
| `uam/host.h` | `uam_link_node_connect` (it waits while the hub holds the node for `--nodes`), the server (`uam_link_server_*`), `uam_chardev_link_create`, `uam_netdev_link_create`, `uam_host_add_link`, `uam_link_node_barrier`, `uam_link_parse_time` |
| `uam/machine.h` | `uam_board_config.links`, `uam_board_config_link` |

Sources: `src/core/link.c` (ports, nodes, timed delivery, grants, saved
state), `src/core/link_hub.c` (routing, granting), `src/machine/world_link.c`
(a node bound to its machine, the world's hub, running a world's machines in
turn), `src/host/link_wire.c` (protocol, transport, server, times on a command
line), `src/host/link_adapters.c` (chardev and netdev on a port),
`tools/uam-link-hub.c`. Tests: `tests/unit/test_link.c`, `tests/unit/test_world.c`,
`tests/link/link-check.sh`, `tests/link/throughput.py`.
