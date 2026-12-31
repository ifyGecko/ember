# Boards of several machines

A **world** (`uam/world.h`) holds the machines a board makes. Most boards make one. A board
of several machines makes more: each its own harts, memory, clock and devices, joined by
link buses, cross wires and remote windows, run in one process with exact time between
them: on one thread by default, or on several with the threaded runner (`uam-run
--threads`; [`threads.md`](threads.md)), with the same result. This is the guide to such a
board: how to declare it, how its time is kept, what joins machines, how `uam-run`,
snapshots, the monitor, gdb and the fuzz harness treat it, and what is refused. The design
and its measurements are `REDESIGN.md` section 21, and section 22 for threads.

Machines in **separate processes** (another `uam-run`, real hardware, a tool) talk over a
hub of their own: [`link.md`](link.md). A link port of a world's machine and a link port to
another process are the same API; this guide covers the first.

Contents: [quick start](#quick-start) · [declaring machines](#declaring-machines) ·
[time](#time-and-turns) · [link buses](#link-buses) · [cross wires](#cross-wires) ·
[remote windows](#remote-windows) · [reset](#reset) · [names](#names-the-machine-part) ·
[host input](#host-input) · [uam-run](#uam-run-on-a-world) · [snapshots](#snapshots) ·
[monitor and gdb](#the-monitor-and-gdb) · [fuzzing](#fuzzing) ·
[refused](#what-is-refused-and-why) · [test boards](#the-test-boards-and-tests) ·
[not built](#not-built) · [API](#api-map)

## Quick start

The tree ships no board of several machines to `uam-run`; its test boards are registered
by the test runner, `build/tests/uam-test-run`, which is `uam-run` with the test boards
added. `pair-test` is two RV32 machines, `a` and `b`:

```sh
F=build/tests/firmware
build/tests/uam-test-run -b pair-test --image a=$F/pairtest-a.elf --image b=$F/pairtest-b.elf \
    --console a/stdio --console b/file:/dev/stdout -s
```

```
pair b: start
pair b: 8 rounds, window ok
pair a: 8 rounds, 8 bells, window ok
uam-run: b: waiting at pc=0x80000356 after 30641 instructions, world time 306410000
uam-run: a: stop requested (status 0) at pc=0x80000044 after 16111 instructions, world time 330150000
stats: a: blocks translated=63 executed=7766 exceptions=0 interrupts=8 resets=0 idle ticks=16904 virtual time=33015 instructions=16111
stats: b: blocks translated=24 executed=15210 exceptions=0 interrupts=0 resets=0 idle ticks=0 virtual time=30641 instructions=30641
stats: time=0.001s instructions=46752 MIPS=42.1 world time=306410000
```

Each machine has its image (`--image MACHINE=PATH`) and its console
(`--console MACHINE/SPEC`). The run ends at the first machine that stops (`a`, status 0,
which is the exit status); the other's closing line comes first, saying where it stands.
World time is in picoseconds.

## Declaring machines

A board's `build` creates each machine with `uam_machine_new(w, NAME)` and builds it as a
board of one builds its machine; then it joins them. From `tests/boards/test_boards.c`,
shortened:

```c
static uam_status build(uam_world *w, const uam_board_config *cfg)
{
    uam_machine *a = uam_machine_new(w, "a"), *b = uam_machine_new(w, "b");
    /* each: uam_machine_add_hart, uam_space_map_ram, devices, wires within it,
     * its image: uam_machine_add_image(m, h, uam_board_config_image(cfg, "a"), 0, &info),
     * its console: uam_brick_chardev(uam_world_find(w, "/a.console")) */
    uam_clock_set_hz(uam_machine_clock(a), 100000000);    /* what a tick is worth */

    /* a link bus: a port of each machine on the world's bus "words", 20 us */
    uam_link_port *pa = uam_machine_add_link_port(a, "msg0", "words", 20000000);
    uam_link_port *pb = uam_machine_add_link_port(b, "msg0", "words", 20000000);
    /* ... hand each port to a device (uam_link_port_set_frontend) ... */

    /* a cross wire each way, 1 us */
    uam_wire_cross_named(w, "a/bell:ring", "b/bell:in", 1000000);
    uam_wire_cross_named(w, "b/bell:ring", "a/bell:in", 1000000);

    /* b reads and writes 64 KiB of a's RAM at its own 0x40000000 */
    return uam_space_map_remote(uam_machine_space(b), "win", 0x40000000, 0x10000,
                                uam_machine_space(a), 0x80F00000, NULL);
}
```

A program of its own does the same with a world it holds:

```c
uam_world *w = uam_world_new();
build(w, &cfg);
uam_world_seal(w);                 /* every machine filled, fitted and joined; the first reset */
uam_world_set_end(w, UAM_WORLD_END_FIRST);
uam_world_run(w, UAM_LINK_NEVER);  /* until the first stop; or a bound in world time */
uam_world_free(w);
```

- Machines are named (up to 31 characters) and ordered by creation; that order breaks every
  tie and is the order of every list.
- Everything is declared before sealing. `uam_machine_new` after sealing returns NULL with
  a line naming the machine; a port after it is refused (`UAM_ERR_SEALED`).
- Sealing fits each machine as on a board of one, then the joins between them; every
  refusal names both ends.
- What may cross between machines: link messages, cross wires (a level) and remote windows
  (memory). Every other join refuses two machines (wires, ports, clocks, reset domains, a
  device's clock or space), and so does a shared store (`uam_space_map_shared`).

## Time and turns

Each machine keeps its own clock. **World time** is a machine's clock's time in
picoseconds (or the world hub's unit, `uam_link_hub_config.unit_hz`, if set):
`uam_machine_world_time(m)`; `uam_world_time(w)` is the least of them.

Sealing makes a **lookahead graph** from what joins the machines, each join declaring a
latency: a link bus (each member's least port latency on it), a cross wire (its latency,
from sender to receiver), a remote window (latency 0, from reader to owner). A machine may
run while its world time is below its **grant**: the least, over the machines it hears
from, of the earliest time each can act plus the latency. A running machine can act at its
world time; one that waits with nothing armed only when something can reach it; a stopped
one never. A machine that hears from nobody has no grant and runs to the bound in one turn.

`uam_world_run(w, until)` runs **turns**: the machine furthest behind in world time whose
grant is ahead of it (ties to the machine created first), with `uam_machine_run`, to the
least of its grant, `until` and its own limits. Where a machine is cut changes nothing its
guest sees: the run is deterministic and the same on the interpreter and the JIT. A turn
costs some 20 to 25 ns; two busy machines a thousand instructions of lookahead apart run
at 1.13 of one machine running the same instructions, four thousand apart at 1.04
(`tools/xbench.sh --world`). This is the **turn runner**, the world's default runner,
which runs one machine at a time on the calling thread; the **threaded runner** runs the
same turns on several host threads, with the same result ([`threads.md`](threads.md)).

A machine of **several harts on cycle clocks** (harts in rounds, `docs/clock.md`) is cut by
its grant as by any time limit: the grant pauses the hart whose turn it is, and the next
turn goes on from there, so where its turns are cut changes nothing either. A bound that
falls on a barrier (the round's end, a timer, a message due at the bound) pauses the hart
there too, so the pause is the same whether that message was taken in before the run or
after it. A bound therefore leaves such a machine's harts apart, up to a round: the ones
after the paused hart stand where their last turn ended. Its time, the one it publishes and the one a
world snapshot and `uam-run`'s lines report, is its timeline (the latest any hart has shown
it), never past the bound; every message it sends carries that time.

A machine whose harts run on a **cost table** (`docs/clock.md`) never runs past its grant:
its hart stops before an instruction that would end past it, and the machine is runnable
again only on a grant that reaches that instruction's end. Where instructions are longer
than the latencies between machines, every machine may be held so at once, each waiting
for another; then the machine furthest behind (ties to the first created) runs one turn
to that end, past its grant by that one instruction (or the entry it stands before,
below), the only place a grant is passed.
That point depends on the world's state alone, so the result is the same on both runners
however runs are cut; events due within that instruction arrive late, as many in every
run (`REDESIGN.md` 22.17, "Decided after step 9"). The stalls and steals a machine's
devices declare (`uam_device_max_stall`) are foreseen the same way, and so are the
entries into a device that stalls: an interrupt's that would not fit in the grant is held
at its boundary, the machine short of the grant, runnable on a grant that reaches the
entry's end, and taken there; an instruction that may raise an exception runs only where
it fits with the exception's entry; a fetch fault and a requested reset are held at their
boundary as an interrupt is; an access the bus serves in several calls into a device is
foreseen at its most calls (`docs/clock.md`, the time limit).

- `uam_world_run` returns true when every machine has stopped or waits for what cannot
  come, or the run was ended; false when every machine that runs reached `until` (world
  time; `UAM_LINK_NEVER` for none). It can be called again.
- **How a run ends.** Under `UAM_WORLD_END_ALL` (the default) a machine that stops holds
  nobody back and the others run on. Under `UAM_WORLD_END_FIRST` (`uam_world_set_end`,
  what `uam-run` uses) the first stop in world time ends the run: the machines behind it
  run up to its time first. `uam_world_ended_by(w)` names it, `uam_world_reason(w, i)` says
  why machine `i` stopped.
- `uam_world_stop(w, status)` ends a run between two turns, from a device, a hook or a
  signal handler (`uam_world_stopped`); asked between runs it ends the next at once
  (`uam_world_stop_pending`). On the threaded runner it may also be asked from any other
  thread.
- For tools: `uam_world_resume(w, i)` lets a machine stopped by a tool (a breakpoint, a
  watchpoint, a guard) take part again; `uam_world_step(w, i, n, &done)` runs until
  machine `i` has retired `n` instructions more, the others taking their turns as in any
  run; `uam_world_step_until` adds a bound in world time.
- Every machine's clock has its own rate (`uam_clock_set_hz`);
  `uam_machine_world_span(m, ticks)` converts its ticks to world time.

## Link buses

A link port of a machine (`uam_machine_add_link_port(m, PORT, BUS, latency_ps)`) is on a bus
of the world's hub (`uam_world_link_hub(w)`; declare other media with
`uam_link_hub_add_bus`). The hub routes each message (broadcast, point-to-point,
arbitrated, a medium of your own: [`link.md`](link.md#buses-and-media)) and hands it to the
receiving machine's node as a timer at the sender's time plus the latency; it grants
nothing, the runner keeps the time. A message sent and delivered costs about 80 ns.

- **Exact only.** The world's hub keeps exact time; sealing refuses its `free` and `loose`
  settings wherever a machine has a link port (naming the hub): in one process they gain
  nothing. They are for hubs of other processes.
- A port of latency 0 on a bus another machine is on is refused at sealing, naming both
  ports: neither machine could run ahead of the other.
- An arbitrated bus settles what it holds for a time once every machine on it has passed
  that time.
- The device side is a board of one's: [`link.md`](link.md#using-a-port). A console or
  network port on a link port of the world (`uam_chardev_link_create`,
  `uam_netdev_link_create`) carries bytes or frames between machines.
- The runner's `--link` (a node of its own, to a hub of another process) is refused on a
  world.

## Cross wires

A level from an output of one machine into an input of another (`uam/wire.h`):

```c
uam_wire_cross(uam_line_of(&x->brick, "ring"), uam_line_of(&y->brick, "in"), 1000000);
uam_wire_cross_named(w, "a/uart0:irq", "b/pic:in3", latency_ps);
uint64_t ps = uam_line_latency(out, in);
```

- Each change of the output arrives at the sender's world time plus the latency, rounded
  up to a tick of the receiving machine, as a timer of that machine: after its own timers
  due at that tick, before the link messages due there; several at one tick by their time,
  then the sending machine in creation order, then the order made. A pulse is two changes.
  The wire is an edge of the lookahead graph, so a change is never late and a waiting
  receiver is woken by it. A change costs about 48 ns; no hub, no port.
- The level at sealing reaches the input at once; from the first reset on, a change takes
  its latency.
- The wire is a brick of the output's machine (kind wire, type `cross-wire`, named
  `OUTBRICK.OUTLINE`, a further one from the same output `.2`, `.3`). The receiver's line
  observers see what it delivers, and `uam_line_drive` holds its input as any input's.
- Changes in flight are the receiving machine's: its record `state/cross-wires` in the
  world's snapshot. Neither machine's reset touches the wire.
- **Refused at sealing**, naming both ends: a latency below one tick of the receiving
  machine; two ends of one machine (that is `uam_wire`); an input already driven, but one
  that takes many (a wired-OR's `in`, the reset requests); an output also wired within its
  machine (a fan-out brick takes both). A path naming no line is refused at the call.
- A line to another *process* is a link message of kind `UAM_LINK_LEVEL`.

## Remote windows

A range of one machine's space (the reader's) that is memory of another (the owner's):

```c
uam_space_map_remote(reader_space, "win", 0x40000000, 0x10000, owner_space, 0x80F00000, NULL);
uam_remote_read(window, off, buf, len);     /* a device of the reader: a block, one catch-up */
uam_remote_write(window, off, buf, len);
uam_remote_get_stats(window, &stats);       /* reads, writes, catch-ups, ahead, refused */
```

- The window is a device region of the reader (a brick of kind device, type
  `remote-window`, named as given): never on the inline path, and the reader's TLB never
  holds the owner's memory. **Data only:** a fetch from it faults.
- **Each access first catches the owner up:** the owner runs, from inside the access, on
  the same thread, to the access's world time, everything of the owner at that tick
  excluded (an access at a tick comes before the owner's own events there). Then the access
  is made in the owner's space as a tool's (little-endian, so either byte order sees memory
  order): a write marks the owner's pages dirty and drops its translations of them. An
  owner that waits with nothing to wake it, or has stopped, is not run. An owner whose run
  left it past the tick (a delay slot, an instruction of several cycles) is counted
  `ahead`. An access costs about 63 ns with the catch-up, 28 ns without.
- In the lookahead graph the window is an edge of latency 0 from reader to owner: the owner
  never passes its reader's time, and the reader's grant is bounded by whatever bounds the
  owner.
- A debugger's read of a window (the monitor's `x`, gdb's memory read) reads the owner
  without running it.
- The window holds no state; a reset of either machine touches nothing of the other.

**Limits** (refused at sealing, naming the windows, unless said):

- the owner's range must be wholly RAM or ROM (an alias of either counts): a hole, a
  device, ROMD or MMIO region, or a device mapped over it later in sealing, is refused;
  after sealing a change of the owner's map that would leave the range on anything else
  (a region enabled, disabled or moved, an alias of a device's region or an MMIO rule
  decoded there) is refused as the call is made, naming the window, the map as it was;
- **one reader per owner:** two machines with windows onto one owner are refused (each
  catch-up would wait for the other reader); one reader may read several owners, and a
  chain (a reader of a reader) is allowed;
- windows that form a cycle;
- at the call: a window onto its own machine or onto another world's;
- at run time: a catch-up of an owner already in a run (an access that calls back into
  it) faults the access, logged once per window; running the reader, or taking or
  restoring a snapshot, from inside an access is refused;
- a breakpoint or stop of the owner inside a catch-up ends the run at once
  (`uam_world_caught_stop`): the reader's access already saw the owner short of its time,
  so neither going on nor a snapshot is sound from there;
- a reset of the reader from inside a catch-up (a device of the owner calling
  `uam_machine_reset` on it) is refused, logged, the reader untouched: it is inside an
  instruction then. Drive its reset line through a cross wire instead, which reaches it at
  its own time.

## Reset

- Each machine resets alone: `uam_machine_reset(m, entry)` between runs, or its own reset
  bricks from inside it. There is no reset of the whole world in one call.
- A reset across machines is a cross wire into the other machine's `reset` brick
  (`system`, `cpu`) or a reset domain's `reset` line. Reset domains stay within a machine.
- What a device drives in its reset travels over a cross wire as any change, a latency
  later; changes in flight to a machine that is reset still arrive.
- The monitor's `reset` acts in one machine: the selected hart's (`hart b/hart0`, then
  `reset`) or the domain named (`reset b/DOMAIN`).

## Names: the machine part

Where a world has several machines every name a tool takes carries its machine, and no
tool guesses one:

```
[MACHINE/]BRICK[:END]     a brick, a line, a port: a/uart0, b/bell:in
hart=[MACHINE/]NAME       space=[MACHINE/]NAME       machine=NAME   (the runner's)
```

- A runner option's machine is its `machine=` item, else the machine part of its `hart=`
  or `space=`; the two must agree. Naming none is refused with the list:
  `uam-run: --trace: board 'pair-test' has several machines: name one (machine=NAME, or
  MACHINE/NAME in hart= or space=; its machines: a, b)`.
- On a board of one, every command line that worked before works unchanged; `machine=`
  must name its machine (`main` on the reference boards), and the machine part of
  `--console` is refused.
- **Output.** Every line a machine's traces, logs and `-d` write is headed `MACHINE: `
  (`a: irq: 8 interrupt handler entries ...`), the hart named inside as on a board of one;
  the runner's own lines `uam-run: MACHINE: `. A world of one machine prints what it
  printed.
- In a program, `uam_world_find(w, "a/uart0")` takes the same names, and `"/a.console"`
  for a brick of the world (a backend).

## Host input

A console or network port the host reads from a descriptor (`stdio`, a pty, a socket, a
host interface, `udp:`) feeds its machine only from that machine's own run, at its time. A
machine that waits with no timer parks instead of blocking the thread that runs the world; the
runner wakes it when its input comes, and when every machine waits, it waits for host input
itself. The woken machine first skips to the time of the machine furthest on (input comes
from outside world time). A run fed that way is as deterministic as its input's arrival;
scripted consoles (`string:`, `script:`, `file:,in=`) have no descriptor and stay
deterministic, and so does a scripted input file (`--input FILE`, [`record.md`](record.md#input-the-scripted-input-file)):
its waits, frames, places and conditions among them, are those of the machine whose device takes `/input`.
One machine's console at most is on stdio (the process has one stdin), and
`--monitor stdio` is refused when one is.

**Recording it.** `uam-run --record FILE` on a world (turn runner) logs each live input
where it enters its machine, as a timer of that machine's clock, and closes with every
machine's state digest, the world's, and the bound of the last run; `--replay FILE` runs the
world again from the log, on the turn runner or with `--threads`, reading no live input,
and says whether the digests agree (`uam/record.h`; the guide is [`record.md`](record.md)). Three rules keep
a recording and its replay alike where host input meets the turns: a machine woken by
host input after waiting with nothing armed skips no further than the earliest time a
message could still reach it; one woken by a message or a cross wire's change waits on the
same way, up to that change's tick, before its run may look at the host; and at the end of a
bounded run a machine taking a recorded stream that waits parked is run on, waiting, to the
bound, as the replay (its next entry armed) runs it. The host is not looked at while a machine
is run on so: what it read would enter where the machine slept, behind the others. A machine
with a slot, on a host loop, is woken by the same rules without a recorder too. A replay on threads that ends by a machine's stop with others ahead of it
(the stop is not where host timing left them, see [`threads.md`](threads.md)) compares no
digests and keeps the run's exit status; bound it in world time (`--max-time`) for digests.

## uam-run on a world

`uam-run` builds the board's machines, seals them and runs them with `UAM_WORLD_END_FIRST`;
a board of one machine runs as it always has.

| option | on a board of several machines |
|---|---|
| `--image MACHINE=PATH` | the image the board reads by that name (`uam_board_config_image(cfg, "a")`) |
| `--console MACHINE/SPEC` | the world's backend `/MACHINE.console`; a machine without one drops its output |
| `--nic MACHINE/PORT=SPEC`, `-o MACHINE/KEY=VALUE` | read by the board under those names (`uam_board_config_netdev(cfg, "a/net0")`, `uam_board_config_option(cfg, "a/net0.mac")`); a `-o` it never reads is refused |
| `-t LIST`, `--break`, `--log-pc`, `--on`, `--on-file FILE,machine=M` | in the machine named; a symbol is looked up in its image; `-t link` taps its node |
| `--guard`, `--watch`, `--dump-mem`, `--history N`, `--mmio-rule` | in the machine named |
| `--plug MACHINE/SLOT=OCCUPANT@TICK` | the slot of the machine named, at a tick of that machine's clock |
| `--medium MACHINE/DEVICE.DRIVE=STORE@TICK` | the drive of the machine named, likewise; the store by its name in the world ([`slots-buses-media.md`](slots-buses-media.md)) |
| `--quantum N`, `--caches`, `--map` | in the machine named; without one, in every machine |
| `--trace-file`, `--trace-range`, `--trace-mmio-range`, `--trace-after`, `--log-stamp`, `--jit`, `--no-chain`, `--no-opt`, `--no-verify`, `--block-insns`, `--max-stall`, `--virtual-time`, `-v`, `-s`, `-d`, `--state-digest` | every machine |
| `--max-time TIME` | the run's bound in world time (`2ms`; exit 124) |
| `--save-snapshot`, `--load-snapshot` | the world's snapshot ([below](#snapshots)) |
| `--monitor SPEC`, `--monitor-wait`, `--monitor-hold` | one monitor over the world ([below](#the-monitor-and-gdb)) |
| `--gdb MACHINE/PORT` | a stub for that machine ([below](#the-monitor-and-gdb)) |
| `--fuzz-*`, `--cov-*`, an extension's options | the fuzz harness on one machine ([below](#fuzzing)) |
| `--threads[=K]`, `--threads-group TIME` | the world on K host threads (the threaded runner; [`threads.md`](threads.md)); refused on a board of one machine |
| everything else that names one machine's counts | refused ([below](#what-is-refused-and-why)) |

**Closing lines and status.** Every machine but the one that ended the run says where it
stands (`waiting`, `running`, or why it stopped, with its world time); then the one that
ended it. The exit status is that machine's, as on a board of one (its firmware's status,
127 a breakpoint or rule, 129 a guard); 124 at `--max-time` (`uam-run: world: time limit
(--max-time) at world time ...`), 130 after SIGINT or SIGTERM, 125 when no machine can go
on. `-s` prints a line per machine and one for the run with its world time;
`--state-digest` a digest per machine and the world's:

```
uam-run: a: state digest c331a41473753cd2
uam-run: b: state digest be13632dd60df325
uam-run: state digest c9ed6f2805131d4e
```

At the end the machines behind the one that stopped stand at its time; those ahead, or
waiting, where their turns left them. `-d` and `--state-digest` of a machine that was still
running are of a point on its way. With `--threads`, where a machine ahead stands is host
timing: its closing line ends `(ahead of the stop: where host timing left it)`, its `-d`
and `--dump-mem` are left out, no state digest is printed and `--save-snapshot` is refused
([`threads.md`](threads.md), "Running it"); at `--max-time` everything is the turn
runner's. So on threads, take a snapshot or digest at a time budget (`--max-time` short of
the stop), not at a machine's stop, or run without `--threads`; `uam-run` warns of this
before such a run ([`threads.md`](threads.md), "Snapshots and digests on threads").

## Snapshots

A world's snapshot is every machine and the world's turns (each machine stopped or not
and why, waiting or not, what reached it and was not yet seen), in one file of format 6,
the format of every snapshot (a world of one machine writes the file its machine always
wrote, byte for byte).

```sh
P="build/tests/uam-test-run -b pair-test --image a=$F/pairtest-a.elf --image b=$F/pairtest-b.elf"
$P --console a/null --console b/null --max-time 100us --save-snapshot w.snap   # exit 124
$P --console a/null --console b/null --load-snapshot w.snap                   # goes on as the run would have
```

In a program: `uam_world_snapshot_take(w)` between two calls of `uam_world_run`,
`uam_world_snapshot_restore`, `_save`, `_load`, `_digest`, `_free`; the one-shot
`uam_world_save_snapshot(w, path)` and `uam_world_load_snapshot(w, path)`
(`uam/snapshot.h`).

- **Taken between runs only:** inside a turn and inside a remote window's catch-up it is
  refused. The machines stand where their turns ended, each at its own world time; run the
  world to one time first if a tool wants them there.
- **What is in flight** is the receiving machine's: a link message in its node's record, a
  cross-wire change in `state/cross-wires`.
- **Restoring** matches the snapshot's machines to the world's by name (the order either
  was created in does not matter) and checks, before anything changes, that every machine
  has its part and every part its machine (a refusal names the one missing, on either
  side) and each machine's bricks; then it restores every machine, then the turns. The
  order created breaks ties between machines, so a world created in another order runs on
  as that world runs (a cross wire's change in flight names its sender by its index in the
  world: the restore turns it into this world's). A machine
  of a world of several restored alone (`uam_snapshot_restore`) is refused: owner and
  reader go back together.
- **Partial restores** (`uam_world_snapshot_restore_changed`) leave as it stands a machine
  that nothing reached since the snapshot (no turn, catch-up, wire change, message, window
  write, clock skip or reset); this is how the fuzz harness restores. A change made from
  outside a run of the world through ember's calls marks the machine too, so the partial
  restore restores it: a direct `uam_machine_run`, a memory or register write (the
  monitor's, gdb's, the rules engine's), a read of a device, a region moved or enabled, a
  line driven, a clock node's ratio or gate, a reset domain pulsed, host input into a
  stream one of its devices took, a message sent or injected. A board's host code that
  changes a device itself between runs calls `uam_machine_note_changed(m)` (the monitor's
  `input` does, before the named input's fn), or its caller restores whole.
- **A message held on an arbitrated bus** (sent, not yet settled) is the world's: the
  snapshot holds it (the world state's record `held`, written only when the hub holds
  any, so a world on other buses saves and digests what it did), and a restore, whole or
  partial, puts the hub back as it held, the nodes staying attached.
- An older file is refused with one line: `the file is from an older ember (format version
  5; this one reads version 6)`.

## The monitor and gdb

**The monitor** (`--monitor SPEC`, `docs/monitor.md`; `uam_monitor_create_world` in a
program): one over the world. A command acting in a machine names it (`regs hart=b/hart0`,
`x 0x80000000 16 hart=a/hart0`, `bricks b/bell`, `lines b/bell`, `send b/console TEXT`) or
acts in the machine of the selected hart (`hart b/hart0`); naming none is refused with the
machines. The world's own commands:

| command | on a world |
|---|---|
| `status` | each machine's world time, count and harts; the machine that stopped or ended the run |
| `stop`, `cont`, `wait` | all-stop: the world stops between two turns; `cont` takes a tool's stop back (`uam_world_resume`) |
| `step [N] [hart=MACHINE/HART]` | until that machine has run N instructions more; the others take their turns |
| `run-for TIME` | for TIME of world time, in picoseconds |
| `snap save NAME [FILE]`, `snap load NAME\|FILE`, `snap list` | the world's snapshots, while stopped |
| `until` | refused, a PC as a wait: a breakpoint, or a rule with `stop`, and `cont` do it |
| `event /STREAM ...` | enters events in the machine whose device took the stream |

```sh
$P --console a/null --console b/null --monitor unix:m.sock --monitor-wait &
build/uam-mon unix:m.sock -c 'status; step 3 hart=b/hart0; break add 0x80000284 hart=b/hart0; cont; wait; snap save s1 s1.snap; quit 0'
```

A breakpoint, guard or rule of any machine stops the world, its reason naming the machine
(`b: break 1`). A stop inside a remote window's catch-up shows `caught: yes`: `cont` and
`snap save` are refused from there, `snap load` brings the world back.

**gdb**: a stub per machine, each a remote target of its own:

```sh
$P --console a/null --console b/null --gdb a/23456 --gdb b/23457 &
gdb -ex 'target remote :23456'     # machine a; another gdb on :23457 for b
```

All-stop. The world runs while every stub still taking part has a client that let it go on
(continue or step): one client's `continue` alone runs nothing. A breakpoint, watchpoint or
guard of any machine, or a client's Ctrl-C, stops the world between two turns, and every
client hears a stop (its own, or `T00` at its thread). A step runs until the stepping
thread's machine has retired an instruction of that thread. A client that detaches lets its
machine go; a kill ends the run for all (exit 130); a machine that stops for good ends it
(every client hears its status). gdb's `monitor CMD` is not offered on a world, and the
monitor and gdb do not combine.

## Fuzzing

The fuzz harness takes one machine of the world, the **machine under test**; the others
run beside it in exact time. Every input starts from the world's snapshot at the begin pc;
before each, only the machines something reached since are restored. The input reaches the
machine under test, which may pass it on over the board's links, wires and windows; the
boundaries, oracles and coverage are that machine's.

```sh
F=build/tests/firmware
build/tests/uam-test-run -b pair-test --image a=$F/fuzzpair-a.elf --image b=$F/fuzzpair-b.elf \
    --fuzz-begin fuzz_iteration,hart=a/hart0 --fuzz-crash-pc fuzz_panic \
    --fuzz-input uart0 --fuzz-iter-insns 200000 -n 1000000 --fuzz-replay inputs/
```

- The machine part of `--fuzz-begin`'s `hart=` names the machine under test (with a
  boundary file, `--fuzz-input MACHINE/ROUTE`). Every fuzz, coverage and extension option,
  and `-n`, `--mmio-input`, `--guard-returns`, `--return-ok`, `--backtrace`, act on it.
- **`crash-peer`** (exit 27): another machine stopped first in world time with anything but
  a finish (status 0). The replay line names it:
  `crash-peer machine=b (stop requested, status=81) pc=0x80000308 detail=0x201000000000051`;
  the detail is `UAM_FUZZ_PEER_DETAIL(index, reason, low)`.
- An input ends when the machine under test reaches an end pc, stops, retires its budget,
  or the world reaches the input's bound in world time (by default the time the budget
  takes on the target's clock).
- `--fuzz-snapshot FILE` saves and loads the world's begin snapshot. Its key holds the
  command line, every image and the ABI: a file from an older ember is made again once.
- The summary adds the peer crashes and how many machines were restored and left as they
  stood. Beside an idle peer the target runs at 0.95 of its speed alone.
- To look at a peer's stop, save the begin snapshot (`--fuzz-snapshot begin.snap` on a
  replay of the input) and run the world from it as a plain run, the input on the target's
  console (its route here), the peer traced; the exit status is the peer's (81 here):

  ```sh
  build/tests/uam-test-run -b pair-test --image a=$F/fuzzpair-a.elf --image b=$F/fuzzpair-b.elf \
      --load-snapshot begin.snap --console a/file:/dev/null,in=inputs/peer --max-time 10ms \
      -t exc,machine=b --history 8,machine=b
  ```

  Add the monitor or `--gdb b/PORT` to stop in the peer. The skill
  `skills/ember-fuzz-triage` walks through it.

Refused on a fuzz run of a world: consoles that take host input and `--nic` (what the host
sends would reach a machine outside the input and the snapshot), an option naming another
machine (its crash pcs, exception classes, guards), an input route into another machine or
into its memory (an input put into a waiting machine does not wake it), `--gdb`, the
monitor and `--save-snapshot`. `docs/fuzzing.md`, *A board of several machines*, has the
rest.

## What is refused, and why

| Refused on a world | Why |
|---|---|
| the IMAGE operand, `--raw-base`, `--entry`, `--ram`, `--uart-input`, a plain `--console SPEC` | they name no machine: `--image MACHINE=PATH`, `--console MACHINE/SPEC` |
| `-n`, `--max-ticks` (outside a fuzz run) | a count of one machine is no bound of a world: `--max-time` |
| `--unknown-mmio`, `--mmio-input`, `--snapshot-at`, `--guard-returns`, `--return-ok`, `--backtrace` (outside a fuzz run), coverage options (outside a fuzz run) | not carried per machine; a world's snapshot is refused inside a turn |
| `--link`, `--link-name`, `--link-tick-hz`, `--link-stop-at` | a world machine on a hub of another process is not built |
| `--realtime` | pacing counts one machine's ticks |
| `--monitor-script`, `--monitor-log` | their timed lines count one machine's instructions |
| `--max-time` with `--gdb` or `--monitor` | the monitor's `run-for` runs for a time |
| `uam_machine_run_until` and the monitor's `until` | they run one machine that is alone; a script waits on a world (`frame`, `on`, `poll`) |
| two machines' consoles on stdio; `--monitor stdio` beside a machine's console on stdio | one stdin |
| a name without its machine | no tool guesses one |
| a hub in `free` or `loose`; a port of latency 0 on a shared bus | exact time needs a lookahead |
| a cross wire below one tick, within one machine, into a driven input | sealing names both ends |
| a window onto a device or MMIO, two readers of one owner, a cycle | a catch-up must reach memory and end |
| `uam_machine_new` after sealing; one machine's snapshot restored alone | the graph and the turns are the world's |
| with `--threads`: `--gdb`, `--monitor`, a fuzz run, a console or `--nic` that reads the host, a board of one machine; on two threads or more an arbitrated or custom bus | the tools, host input and the hub's arbitration run a world from one thread ([`threads.md`](threads.md)); drop `--threads`, the result is the same |
| `--record` with `--threads`; `--record` or `--replay` with fuzzing | live input arrives at host timing (record on the turn runner, replay with `--threads`); a fuzz input leaves the log's run |

## The test boards and tests

`pair-test` and `rv32-mips-pair-test` are in `tests/boards/test_boards.c`, reached through
`build/tests/uam-test-run`:

- `pair-test`: machines `a` and `b`, each `rv32-test`'s machine, joined three ways: the
  message port `msg0` on the bus `words` at 20 us; a doorbell `bell` at `0x10020000`
  whose output rings the other machine's over a cross wire of 1 us each way; `b`'s 64 KiB
  window `win` at `0x40000000` onto `a`'s RAM at `0x80F00000`. `-o join=none` leaves every
  join out, `-o only=a` builds `a` alone, `-o arbitrated=BUS` makes the world's bus BUS
  arbitrated (which `--threads` refuses). Firmware: `tests/firmware/pairtest.c`
  (`pairtest-a.elf`, `pairtest-b.elf`), `fuzzpair.c` (the fuzz target and its peer),
  `echotest.c` (asleep until console input comes), or `linktest.elf` on both.
- `rv32-mips-pair-test`: an RV32 `rv` and a big-endian MIPS32 `mips` at 80 MHz, joined as
  `pair-test`'s (`tests/firmware-mips/pairtest.c`).

Tests: `tests/unit/test_world.c` (grants, turns, ends), `test_cross_wire.c`,
`test_remote.c` (windows, the tools' calls), `test_world_snapshot.c`, each built again on
the threaded runner (`-threaded`, `-threaded-seeded`); `test_threaded.c` (the threaded
runner's own); the determinism tester `tests/threads/dtester.c` (`tester-*`, the
`threads-long` suite; [`threads.md`](threads.md)); the `world` suite: `world-run`,
`world-hub` (one process against two on an exact `uam-link-hub`, the same record),
`world-input`, `world-monitor`, `world-gdb`, `world-fuzz` (`test_world_fuzz`),
`world-fuzz-run`, `world-threads` (`uam-run --threads` against the turn runner);
`world-smoke` (16 machines); the bench `tests/bench/wbench.c`, run by `tools/xbench.sh
--world` and `--threads`.

## Not built

- A world reset in one call; a `turns` command of the monitor; `--trace link` lines for a
  cross-wire change or a window access; the world's turns and catch-ups in `--stats`.
- Windows onto devices, several readers of one owner, windows answered by a request and a
  reply; plain shared stores across machines. (Versioned pages and windows whose reader and
  owner run on two threads were measured for the threaded runner and not taken: a window's
  two machines share a thread.)
- A world machine on a hub of another process; free or loose time between machines of one
  process.
- One coverage map over several machines; input routes into another machine; fuzzing with
  the other machines replayed.
- Rules whose action reaches another machine; gdb's multiple inferiors on one connection;
  plugging a machine in at run time.
- On threads: the monitor, gdb, host input and the fuzz harness; an arbitrated or custom
  bus on two workers ([`threads.md`](threads.md)).

`REDESIGN.md` 21.17 and 22.17 and `TODO.md` ("Left open by step 8", "Left open by step 9")
list what is open, with the defects known.

## API map

| Header | What |
|---|---|
| `uam/world.h` | `uam_world_new`, `_seal`, `_free`, `uam_machine_new`, `uam_world_machine`, `_nmachines`, `_find`; time: `uam_machine_world_time`, `uam_world_time`, `uam_machine_world_span`; the runner: `uam_world_run`, `_reason`, `_set_end`, `_stop`, `_stopped`, `_stop_pending`, `_ended_by`, `_caught_stop`, `_resume`, `_step`, `_step_until`; the threaded runner: `uam_world_add_threaded_runner`, `uam_world_workers`, `_thread_groups`, `_thread_group`, `_ahead`, `_worker_stats`; links: `uam_machine_add_link_port`, `uam_world_link_hub`, `_unlink`, `_relink` |
| `uam/wire.h` | `uam_wire_cross`, `uam_wire_cross_named`, `uam_line_latency` |
| `uam/space.h` | `uam_space_map_remote`, `uam_remote_read`, `uam_remote_write`, `uam_remote_get_stats` |
| `uam/snapshot.h` | `uam_world_snapshot_take`, `_restore`, `_restore_changed`, `_save`, `_load`, `_digest`, `_free`, `_forget`, `_nmachines`, `_machine`, `_time`; `uam_world_save_snapshot`, `uam_world_load_snapshot` |
| `uam/monitor.h`, `uam/gdbstub.h` | `uam_monitor_create_world`, `uam_gdb_serve_world` |
| `uam/fuzz.h` | `uam_fuzz_create` on the machine under test, `UAM_FUZZ_CRASH_PEER`, `UAM_FUZZ_PEER_DETAIL`, `uam_fuzz_config.iter_time` |

Sources: `src/machine/turn_runner.c` (the graph, grants, turns),
`src/machine/threaded_runner.c` and `src/machine/crossing.c` (threads), `src/machine/wire.c`
(cross wires), `src/machine/remote.c` (windows), `src/machine/snapshot.c` (format 6),
`src/runner/runner.c` (`run_world`), `src/runner/prefix.c` (the `MACHINE: ` heads).
