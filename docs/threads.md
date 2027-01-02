# Threads

Ember uses host threads in two ways, and this guide covers both:

- **The threaded runner** runs the machines of one world (a board of several machines,
  [`world.md`](world.md)) on several host threads at once, with exactly the result the
  default runner gives on one thread. It is opt-in: a program places it, or `uam-run
  --threads` asks for it. Most of this guide is about it.
- **The thread rules** say what a program may do with ember from several threads of its
  own: run two worlds on two threads at once, stop a run from a signal handler, write a
  brick that two worlds can hold at the same time. They hold whichever runner a world has.

Nothing in the library starts a thread unless a world is given the threaded runner, and
nothing on the path of a guest instruction takes a lock. The design, the study it was
sized by and every measurement are `REDESIGN.md` section 22.

Contents: [the threaded runner](#the-threaded-runner) ·
[thread groups and workers](#thread-groups-and-workers) ·
[what a run gives](#what-a-run-gives-and-what-it-does-not) · [refused](#what-is-refused-and-why) ·
[uam-run --threads](#running-it-uam-run---threads) · [in a program](#placing-it-in-a-program) ·
[devices on threads](#writing-a-device-that-is-safe-on-threads) ·
[the bench](#the-bench-toolsxbenchsh---threads) · [the tester](#the-determinism-tester) ·
[the sanitizer](#the-thread-sanitizer-and-the-threaded-runner) · [the rule](#the-rule) ·
[what is the process's](#what-is-the-processs) ·
[from another thread](#from-another-thread-or-a-signal-handler) ·
[writing a brick](#writing-a-brick) · [the thread sanitizer](#the-thread-sanitizer)

## The threaded runner

A world's **runner** is the brick that decides which machine runs when. The default, the
**turn runner**, runs a world's machines one at a time on the calling thread, keeping exact
time between them from the latencies of what joins them (link buses, cross wires, remote
windows; `world.md`, "Time and turns"). The **threaded runner** (type `threaded-runner`)
runs the same machines on several host threads, by the same rule, and gives the same
result: the same guest state at the same world time, byte for byte.

**When it helps.** Several machines that are each busy (running code, not asleep) and that
talk across joins of long latency. A machine may run ahead of the machines it hears from by
at most the least latency of its joins from them (in turns of half that), so the latency is
the room each thread has before it must wait for another: two busy machines a few microseconds of guest time
apart run about 1.75 times faster on a fast guest, eight about 6 times, eight with no join
between them about 7 times (`REDESIGN.md` 22.11 has the figures). Below about 500 ticks of
latency between two machines it gains nothing.

**When it cannot help.** A board of one machine (refused: there is nothing to run beside
it). Machines that form one thread group (below), such as the two machines of a remote
window: they run on one thread, the turn runner's code. Machines that are mostly asleep,
waiting for each other. A host whose processors are busy with other work: the threads wait
for each other every half lookahead, and a thread without a processor holds back every
machine that hears from it. Debugging and fuzzing: the monitor, gdb and the fuzz harness
refuse it (below); drop `--threads` for those, which changes no result.

## Thread groups and workers

A **thread group** is a set of machines that one thread always runs together. Sealing makes
the groups:

- the reader and the owner of every remote window share a group (a chain of windows joins
  every machine on it): a window's access runs its owner from inside the reader's access,
  which must happen on one thread;
- with `group_below` set (`--threads-group TIME`), two machines joined by a link bus or a
  cross wire of a latency below it share a group: worth it where two machines talk so often
  that waiting for each other across threads costs more than running them in turn;
- every other machine is a group of its own.

A **worker** is a host thread of the runner. The calling thread (the one that calls
`uam_world_run`) is worker 0; the others are started at the world's first run, sleep
between runs and are joined when the world is freed. By default there are as many workers
as the least of the thread groups and the online processors; never more than the
processors (asked for, it is refused). Groups are dealt to workers round robin, in the
order of their first machines. A world whose machines form one group, or a runner of one
worker, runs the turn runner's code on the calling thread.

Each worker runs its machines by the turn runner's rule. After every turn a machine
**publishes** its world time; a machine may run up to its **grant**, the least, over the
machines it hears from in other groups, of their published time plus the latency of the
join, and a turn on threads ends at half the least such latency. Link messages and
cross-wire changes between groups go through a queue per sending and receiving machine,
which the receiving machine's worker takes in, in exact order, before it runs. A worker
with nothing to run spins about 50 us, then sleeps until a machine it depends on publishes.

## What a run gives, and what it does not

- **A run bounded in world time** (`uam_world_run` returns false, `uam-run --max-time`), or
  ended by every machine stopping or waiting, ends at a **pause point** whose world state is
  byte for byte the turn runner's: every machine's state, what is in flight between them,
  and the world snapshot with its digest. A snapshot taken under one runner restores under
  the other. That holds for a machine of several harts on cycle clocks too: a grant pauses
  its running hart inside its turn rather than ending every hart's turn, so where the
  grants fall (which depends on how far the other workers have got) changes nothing
  (`docs/clock.md`, "Several harts"; the `turn-cut-world` test); and so does a message due
  at the bound itself, which a worker may take in before or after its run to the bound
  (the time limit is tested before the barrier: the `turn-cut-armed` test). A hart held at
  a boundary by the time limit (a steal that would end past it, `docs/clock.md` "Bus
  timing") stays held on threads on every cycle clock, unit cost included. The tester runs
  held steals (`steals`, `steals-held`), steals on harts in rounds (`steal-harts`),
  bus-timed machines (`bus`), machines that change what is in their slots (`slots`) and
  machines whose guests' calls are answered (`calls`, [`calls.md`](calls.md)) or whose devices' addresses are
  translated (`maps`, `views`, [`dma-map.md`](dma-map.md)) on threads.
- **A run ended by a machine's stop under `UAM_WORLD_END_FIRST`** (what `uam-run` uses: the
  first machine to stop in world time ends the run): the stop that ends the run is the turn
  runner's, and the stopped machine and every machine at or behind its world time are the
  turn runner's **in their own state**: their clocks, harts, memory and devices, the events
  they took in and in which order. They are **not** the turn runner's in their snapshots'
  bytes or digests: a machine's snapshot holds what is in flight to it, and the machines
  **ahead** of the stop, which stand where host timing left them, may have sent it more
  than on the turn runner. The machines ahead are marked (`uam_world_ahead`), and a world
  snapshot is refused until the world is run to a bound at or past them, or restored: take
  snapshots and digests at a time budget, not at a stop ([Snapshots and digests on
  threads](#snapshots-and-digests-on-threads)).
- **A run ended by `uam_world_stop`** leaves every machine where host timing left it, as a
  signal's stop on the turn runner leaves them where the turns were cut. Run on to a bound,
  the result is the uninterrupted run's.
- **Late events** (a crossing event found due before its receiver's time) are a defect of
  the runner: `--stats` counts them, and every test requires 0.

The guarantee rests on an argument (a machine never runs past what a message sent after
the read could reach) and on the determinism tester, which samples schedules; it is not a
proof. `REDESIGN.md` 22.3 has the argument, and 22.17 what the tester cannot see.

## Snapshots and digests on threads

**Take a snapshot at a time budget, not at a machine's stop.** On threads, machines of
different thread groups run side by side. When one machine stops and ends the run, the
others may already have run past that point in world time: they stand **ahead** of the
stop, where host timing left them, and a machine behind may hold in flight what they sent
it. A world snapshot there, and its state digest, would not be the turn runner's and would
change from run to run, so it is refused.

| How the run ended | World snapshot and state digest |
|---|---|
| at a bound in world time (`--max-time`; `uam_world_run` returned false) | given, byte for byte the turn runner's |
| every machine stopped or waiting | given, byte for byte the turn runner's |
| at the first machine's stop (`UAM_WORLD_END_FIRST`, what `uam-run` uses) | refused when a machine stands ahead, given when none does: host timing decides which, run by run |

**What `uam-run` says.** With `--threads` and `--save-snapshot` or `--state-digest` but no
`--max-time`, one warning before the run (only on two workers or more: one worker, or one
thread group, runs the turn runner's code, where nothing is ahead); the run goes on:

```
uam-run: --threads: warning: a run ended by a machine's stop gives no world snapshot (--save-snapshot) and no state digest (--state-digest) when other machines have already run past that stop (on threads machines run side by side); to take them at a time budget, bound the run with --max-time short of the stop, or run without --threads (docs/threads.md, "Snapshots and digests on threads")
```

If the run then ends at a machine's stop with a machine ahead, the end of the run names
both and the remedy (an example is under [Running it](#running-it-uam-run---threads)): no
state digest is printed (the exit status unchanged), and `--save-snapshot` is refused
(exit 2 where the run's status was 0). With `--max-time` there is no warning; if a stop
still comes first, the same end-of-run lines say so.

**The two remedies.**

- **Bound the run with `--max-time` short of the stop.** The run ends at that time budget,
  which is exact on threads: the snapshot and digest are the turn runner's at that time. A
  bound past the stop does not help: the stop still ends the run first.
- **Run without `--threads`.** The turn runner stops the world at the stop, and gives the
  snapshot and digest there.

**In a program.** After a run ended by a stop, `uam_world_ahead(w, i)` says which machines
stand ahead. `uam_world_snapshot_take` and `uam_world_save_snapshot` refuse (the log line
names a machine ahead and the remedy) until the world is run on to a bound at or past the
machines ahead (`uam_world_run(w, until)`; the result is then the turn runner's), or a
snapshot is restored. The behaviour is decided and kept: no stricter contract behind the
stop is planned (`REDESIGN.md` 22.17).

## What is refused, and why

Each refusal names the runner and the other brick or option, and each refused thing runs on
the turn runner with the same result.

| Refused | Where | Why |
|---|---|---|
| `threads` above the online processors or above 64 | sealing | more threads than processors run many times slower than one thread |
| a bus of the world's hub with an arbitrated or custom medium, on two workers or more | sealing | such a bus holds and settles messages in the hub, which the workers do not share |
| a live backend (a console or network port read from the host as the machine runs) taken by a device | sealing | host input arrives at host timing; scripted input (`string:`, `script:`, `file:OUT,in=FILE`) is taken, and so is a live stream a replayer replays (its input is the log's, entered by a timer of the taking machine, fired by that machine's worker) |
| a recorder (`uam_world_add_recorder`, `uam-run --record`) | sealing | it logs host input where host timing has it enter (decision 9): record on the turn runner, replay with `--threads` |
| the fuzz harness, the monitor, the gdb stub, the host loop (`uam_host_attach`) | when made or attached | each runs a world from one thread and stops it there; all-stop on threads is not built |
| a change from outside of what is in a slot or a drive (`uam_slot_change`, `uam_media_change`; [`slots-buses-media.md`](slots-buses-media.md)) | the call, with a line | it enters at the time the host asks. A request of the run (`--plug`, `--medium`, a device's) is taken |
| a tool's events into an input stream (`uam_input_enter`), a tool's waits (`uam_machine_run_until`) | the call, with a line | they enter, and stop the run, where the host asks. A scripted input file and its waits (`--input FILE`: `frame`, `on`, `poll`) are taken, with the ticks of the turn runner |
| `uam_world_step`, `_step_until`, `_resume` | the call, with a line | the tools' calls of the turn runner |

## Running it: `uam-run --threads`

| Option | Meaning |
|---|---|
| `--threads[=K]` | the threaded runner, K its workers (from 1; none: the least of the thread groups and the online processors) |
| `--threads-group TIME` | with `--threads`: machines joined by a link bus or cross wire of a latency below TIME (`20us`, `1ms`) share a thread group |

The tree's boards of several machines are test boards, registered by
`build/tests/uam-test-run` (`world.md`, "The test boards and tests"). `pair-test` with
`-o join=none` and the frame test firmware on both machines, each machine's `net0` on one
bus at 50 us, is two thread groups that talk:

```sh
F=build/tests/firmware
build/tests/uam-test-run -b pair-test -o join=none --image a=$F/linktest.elf \
    --image b=$F/linktest.elf -o a/net0.bus=wire -o a/net0.latency=50us \
    -o b/net0.bus=wire -o b/net0.latency=50us -o a/net0.mac=02:00:00:64:00:01 \
    -o b/net0.mac=02:00:00:64:00:02 --console a/null --console b/null \
    --max-time 3ms --state-digest -s --threads
```

```
uam-run: a: waiting at pc=0x80000762 after 27856 instructions, world time 3000000000
uam-run: b: waiting at pc=0x80000762 after 27994 instructions, world time 2995070000
uam-run: world: time limit (--max-time) at world time 3000000000
stats: a: blocks translated=65 executed=9264 exceptions=0 interrupts=53 resets=0 idle ticks=272144 virtual time=300000 instructions=27856
stats: b: blocks translated=63 executed=9277 exceptions=0 interrupts=54 resets=0 idle ticks=271513 virtual time=299507 instructions=27994
stats: time=0.001s instructions=55850 MIPS=45.1 world time=2995070000
stats: threads: workers=2 thread groups=2 late events=0
stats: thread group 0: a (worker 0)
stats: thread group 1: b (worker 1)
stats: worker 0: turns=147 waits=81 sleeps=1 runs=1
stats: worker 1: turns=148 waits=81 sleeps=1 runs=1
uam-run: a: state digest 49df4b32ef7d41fe
uam-run: b: state digest d5769442407878d2
uam-run: state digest 0ea05e5751257543
```

The same command without `--threads` prints the same digests (exit 124, the time limit,
both ways). The command shows what a run prints; these machines spend most of their time
asleep between frames, which is not where threads help (see when it helps, above).

**What a run prints is the turn runner's.** The same lines and the same exit status, with
one freedom: the lines of two machines (their traces, logs, `--log-pc` and `--break` lines,
each headed by its machine's name) come in the order the host wrote them. Each line is
whole; each machine's lines are the turn runner's in their order; everything printed after
the run (the closing lines, `--stats`, `-d`, `--dump-mem`, the digests, the snapshot's line)
comes in its place. Two machines' consoles on one host file are two byte streams and
interleave as the host writes them; give each its own file. At `--max-time`, `-d`,
`--state-digest` and `--save-snapshot` give the turn runner's bytes.

**`--stats`** adds, on threads, the late events of every link port and cross-wire inbox (0,
or a defect of the runner), each thread group's machines and worker, and, on two workers or
more, each worker's turns, waits (no machine of its own could run), sleeps (of those waits)
and runs. Its counts of blocks translated and executed follow where turns are cut (a block
stopped at a turn's end is translated again from there), as on the turn runner under other
cuts, so they differ from run to run on threads; the guest's counts (exceptions,
interrupts, resets, idle ticks, virtual time, instructions) do not.

**A run ended by a machine's stop.** Without `--max-time` the same board runs until `a`
stops; `b`, ahead of the stop, says so, and what depends on it is left out:

```
uam-run: b: running at pc=0x800002aa after 40179 instructions, world time 5575000000 (ahead of the stop: where host timing left it)
uam-run: a: stop requested (status 0) at pc=0x80000044 after 40484 instructions, world time 5525730000
uam-run: b: no -d: it stands ahead of the stop that ended the run, where host timing left it (--threads; docs/threads.md)
uam-run: no state digest: the run ended at a's stop, and b stands ahead of it (on threads machines run side by side: it had already run past the stop); rerun with --max-time short of the stop for a digest at that time budget, or without --threads for one at the stop (docs/threads.md)
```

(with `-d --state-digest`). The machine ahead has its `-d` and `--dump-mem` left out, no
state digest is printed (a machine behind holds, in its snapshot, what machines ahead sent
it at host timing), and `--save-snapshot` is refused (exit 2 where the run's status was 0).
Whether a machine stands ahead, and where, is host timing: on another run `b` may stand
behind the stop, and then everything is printed. Bound the run with `--max-time` short of
the stop for digests and a snapshot, or drop `--threads`; the run warns of this before it
starts ([Snapshots and digests on threads](#snapshots-and-digests-on-threads)).

**A replay on threads** (`--replay FILE --threads`, a log recorded on the turn runner):
the log's input enters each machine from a timer of its own clock, fired by the worker
that runs it, so a console or `--nic` the log replays reads nothing from the host and is
taken. A replay bounded in world time (the recording's last run ended at its `--max-time`,
or a SIGINT's bound) is exact: the same digests and the replay line ("every machine's
state digest agrees"). One that ends by a machine's stop is as above: a machine ahead of
the stop stands where host timing left it, the replay line says that no digests were
compared (`... entries entered; no digests compared: the run ended at a machine's stop
with machines ahead of it ...`) and the run keeps its exit status (not 133); where no
machine stands ahead, the digests are compared as on the turn runner. Recording on
threads is refused (`--record --threads`: record without it, replay with it).
[`record.md`](record.md) is the guide to recording and replaying.

**Refused** before the run, a line each naming `--threads` and the other option: `--gdb`,
`--monitor`, a fuzz run, a console or `--nic` that reads the host (`stdio`, `pty`, a
socket, a host interface) unless a replay replays it, `--record`, a board of one machine, K above 64 or above the online
processors, `--threads=0`, `--threads-group` without `--threads`. An arbitrated or custom
bus on two workers is refused at sealing, the line naming the runner and the bus.

**An oversubscribed host.** Where the workers are more than the processors the host's load
average leaves idle, `uam-run --threads` says so once, before the run (`uam-run: --threads:
warning: ...`); a host with room says nothing.

Tested by `world-threads` (`tests/world/world-threads.sh`, the `world` suite).

## Placing it in a program

```c
#include "uam/world.h"

/* after the board has built its machines, before uam_world_seal */
uam_threaded_runner_config tc = { .threads = 0 /* default */, .group_below = 0 };
if (!uam_world_add_threaded_runner(w, "runner", &tc))     /* NULL: why is logged */
    return UAM_ERR_INVALID;
/* then: uam_world_seal(w); uam_world_run(w, until); as on the turn runner */
```

| Field | Meaning |
|---|---|
| `threads` | workers, the calling thread one of them; 0: the least of the world's thread groups and the online processors. More than the online processors (or 64) is refused at sealing |
| `group_below` | world units (picoseconds by default): two machines joined by an edge (a bus both are on, a cross wire) of a latency below it share a thread group; 0: only remote windows join machines |
| `spin_ns` | how long a waiting worker spins before it sleeps (0: 50 us) |
| `perturb_seed` | the determinism tester's: yields, sleeps, pauses and cut turns drawn from the seed, the workers (with `threads` set, that many) and the deal of groups too; changes no result; 0: none |

`uam_world_run`, `_stop`, `_set_end`, `_reason`, `_stopped`, `_ended_by` and
`uam_world_time` take either runner. Once sealed: `uam_world_workers`,
`uam_world_thread_groups`, `uam_world_thread_group(w, i)` (machine i's group),
`uam_world_ahead(w, i)` (machine i stands ahead of the stop that ended the run) and
`uam_world_worker_stats` (each worker's turns, waits, sleeps and runs). A worker blocks
every signal, so a process's handler runs on the thread that called `uam_world_run` or on
one of the program's own. `uam_world_stop` is safe from any thread and from any thread's
handler, however many workers and thread groups (atomics, and a wake on two workers or
more). On one worker, or a world of one thread group, the runner runs the turn runner's
code on the calling thread, which looks at the stop between turns and, inside a turn, at
the machine's host poll (every 2^20 blocks, so native code chains that far between two
looks), where it ends the turn on its own thread. A tool that calls `uam_world_run` in many short pieces
pays a wake of each worker per piece (tens of microseconds on a virtual machine).

**The host's part** is `src/core/hostwait.c`: a word to sleep on (the futex on Linux, a
mutex and condition variable elsewhere, bounded to a millisecond), the processors online,
and the asymmetric fence (Linux: the private expedited membarrier, so that the side of a
store-then-load pair that runs every turn needs only a compiler barrier; elsewhere a full
fence both sides). The order of every cross-thread read and write, and why each is ordered
as it is, is the header of `src/machine/threaded_runner.c`.

## Writing a device that is safe on threads

A device belongs to one machine, and on the threaded runner each machine runs on one
worker at a time, whichever worker that is. So:

- **A device touches only its own machine:** its registers, its machine's memory, wires,
  ports, clock and timers. It reaches **another machine only through a link port, a cross
  wire or a remote window**, each declared to the world with a latency (a window's is 0).
  Those three are what the runner knows how to carry between threads.
- **No pointer into another machine.** A board's glue that hands a device of machine `a` a
  pointer to a device, a buffer or a clock of machine `b`, and writes through it, races on
  threads, and on the turn runner breaks exact time too (the write lands at whatever time
  `b` stands). Make it a message on a link port, or a level on a cross wire.
- **Nothing shared between two machines' devices** in file-scope state: two machines of one
  world are two worlds' worth of threads (the rules for every brick, [below](#writing-a-brick),
  apply).
- **Host input** reaches a device through the world's backends, which are refused on
  threads unless scripted.
- **Lines and logs** are whole: `uam_log` writes one call per line, and `uam-run`'s
  machine streams pass a line on when its newline comes. A device that writes to a stream
  of its own in several calls holds the stream's lock across them.

Within one thread group (a window's reader and owner, or machines grouped by
`group_below`) the machines share a thread, but the rule is the same: the runner may put
them in different groups on another board or another configuration.

## The bench: `tools/xbench.sh --threads`

```sh
tools/xbench.sh --threads
```

runs `wbench`'s threaded shapes (busy RV32 machines on the JIT, a tick an instruction,
50 M ticks a machine) under the turn runner and the threaded runner, interleaved, five
times each (25 for the shapes with crossing events), and the determinism tester's
reference and threaded halves, in about 15 seconds. It prints the host's processors and
one row per figure:

```
figure	bar	turn	study	threads	ratio	verdict
two busy machines, lookahead 4096 (ms)	1.6	19.8	20.1	11.3	1.75	pass
eight busy machines, lookahead 1024 (ms)	2.5	97.4	99.2	31.9	3.06	pass
a crossing event, thread time (ns; turn: a message in a turn)	150	51.2	89 to 125 (prototype)	102.8	-	pass
eight machines, a message each every 1000 ticks, lookahead 1024 (ms)	4.0	112.5	176.6 (prototype)	27.9	4.04	pass
```

(rows from one run, of eighteen). `turn` is the turn runner's figure measured now, `study`
the sizing study's, `threads` the threaded runner's, `ratio` turn divided by threads (the
speed-up, the figure most bars are set on), and `verdict` pass or miss against the bar. A
crossing event's figure is the difference of two medians of processor time (the same shape
with and without messages), so it moves by tens of nanoseconds from run to run. A figure
that misses its bar is reported, not failed.

**Read it on a quiet host.** Check `uptime` first: the one-minute load average below 1.0,
nothing else running. The threads wait for each other every half lookahead, and on a
loaded host the rows with crossing events read 30 to 40 % lower (messages near 3 against
4.1 quiet, a crossing event near 170 ns against 97). Take the median of several runs;
`REDESIGN.md` 22.11 has the figures of record, five runs on the 12-processor host.

## The determinism tester

`tests/threads/dtester.c` (built as `build/tests/dtester`) checks the threaded runner
against the turn runner. Its worlds are built so that the time of every crossing event
reaches the guests' state:

| World | What it holds |
|---|---|
| `beacons` | sixteen machines on one bus, each a timer and a message every period |
| `wires` | eight machines in cross wires at unlike rates |
| `relays` | machines asleep until a message wakes them, passing it on |
| `windows` | a chain of remote windows beside messages |
| `pair` | the `pair-test` board (`tests/boards`, its firmware `tests/firmware/pairtest.c`: messages both ways, bells by cross wires, a window) as one thread group, beside two of the tester's machines on its bus and its wires |
| `mips-pair` | the same around `rv32-mips-pair-test` (an RV32 and a big-endian MIPS32) |
| `cycles` | harts on cycle clocks: two 6502s on their cost tables, an RV32 of two harts in rounds whose guest mixes both harts' stores into one word (so that another interleaving shows), one at 2/3 of its root, one on the instruction clock, a 6502 at one cycle an instruction; a bus and cross wires among them |
| `takeback` | a machine asleep hearing two senders on one bus, passing on to a busy one: messages queued to it as it parks, and due at the tick its turn ended on |
| `steals` | two machines on cycle clocks of one cycle an instruction whose device steals up to 40 cycles from the hart at each tick: a hart held short of its grant though it has no cost table |
| `steals-held` | three such joined by cross wires shorter than the steals: every machine often held at once, one made to move |
| `steal-harts` | steals from each hart in turn of three RV32 harts in rounds, and of two 6502 harts in rounds on their cost tables |
| `bus` | a 6502 and a Z80 on bus timing with a memory device that logs each access at its cycle, stalls it, steals cycles and interrupts, beside an RV32 |
| `slots` | two machines exchanging messages, each changing what is in its slot (`uam/slot.h`) on its own schedule: a card's line through the slot, the slot's `present` by a cross wire, a guest at work in the card's memory or in the RAM under it |
| `calls` | three machines whose guests' calls a handler answers (`uam/calls.h`), folding the time into a state of its own, charging up to 12 cycles and now and then changing a cross wire to the next machine: one of unit cost with steals beside, three harts in rounds, one on the instruction clock |
| `maps` | three SPUs whose memory flow controllers find their addresses through a table of pages that a device changes while commands wait: transfers and atomic commands miss, stand and go on |
| `views` | three machines whose guests rewrite their own page tables without end while devices copy through them (`uam_hart_offer_dma_map`) |
| `held-harts` | `held` (below) with its first machine two 6502 harts in rounds on their cost tables |
| `stops` | six machines at unlike rates, three of which stop, beside messages, cross wires and a machine asleep: its runs also end at each stop (below) |
| `parks` | bursts of four messages to five machines asleep and nothing between, a pause point in each silence: the last message of a burst reaches machines that are parking |
| `mates` | a busy machine and a mate asleep in one thread group, the mate passing on to a machine of another group |
| `wakes` | one busy machine sending every 1.5 us to six asleep: a machine woken is counted in the run before it can count itself out |

The board worlds need their firmware: `--image-a`, `--image-b` (the pair's) and
`--image-mips`; meson passes them, and a world whose images are not given is left out with
a line. `--world NAME` runs one world.

- **`dtester check`** is the reference half: five routes to every pause point on the turn
  runner (the whole run, short steps, random bounds, bounds at each event, and restored
  from a snapshot) must give one record: the world's and each machine's snapshot digest,
  and each machine's order of events taken in.
- **`dtester threaded [SEEDS]`** runs each world on the threaded runner on its default
  workers, on two, restored, and on SEEDS perturbed schedules (`perturb_seed`), one in four
  with some machines grouped (`group_below`), against the reference at every pause point,
  and every late count must be 0. The `stops` world also runs under `UAM_WORLD_END_FIRST`:
  each run must end at the next stop in world time, the stopped machine and every machine
  at or behind its time must equal a turn-runner run bounded there in their own state (not
  their snapshot digests, as above), and the machines past it must be the ones
  `uam_world_ahead` marks.
- **The draws.** A seed draws, at each look of a worker: a yield (one in 8), a sleep of up
  to 63 us (one in 256), a yield between the read and the take-in, a pause between the
  reads of the acts and of the parks, a pause of a machine parking, a pause after a turn's
  publish, a pause of a sender that woke a parked machine, and a cut of the turn (one in 4); at sealing, the workers and the deal of groups
  to workers. A seed draws the same choices on every run; how many looks a run has, and so
  which turns the cuts fall on, is the host's timing. `--draws` prints a count of each kind;
  `dtester draws [SEEDS]` checks that each kind is taken and that two runs of a seed draw
  the same choices.
- **The turn check.** Every turn of every run is held to the reference as it ends, on both
  runners: it began where the machine's last one ended, did not pass the time limit it was
  granted, and passed no event of the reference's that the machine had not taken; each event
  taken is the reference's of that number; and a run that returned at its bound left no
  machine able to run on. On the turn runner the repeated run's turns are the reference's one
  by one (machine, start, limit, end). On threads a turn's limit follows how far the other
  workers have got, so it is not compared as a number: what it lets the machine run past is.
  A failing run prints the first such turn, its worker and the turns before it. The tester
  sees the turns by wrapping the core's run functions at link time (GNU ld's `--wrap`; where
  the linker has none it says so and checks the records alone); the library has no hook.
- **The watchdog.** A run in which no machine moves for `--watchdog S` seconds of host time
  (default 20; 0: none), or that has not ended after 15 times that, is a hang: the tester
  prints the run and its replay line and fails. A run that is only slow (more testers than
  processors) goes on.
- **`dtester planted [SEEDS]`** turns on a test hook of the runner that takes a machine's
  queues in before its grants are read (the order the study found wrong) and must find the
  difference: the tester sees the race it is there for. With the hook the workers step by
  a token, so the race bites at every look whatever the host's timing, and it is found at
  the first seed:

  ```
  dtester: the planted race (queues taken in before the grants are read) found: world beacons, seed 0
  dtester: replay: build/tests/dtester replay beacons 0x9e3779b97f4c152e --route whole --threads 2 --planted
  ```

- **Replay.** A failing run prints the line that reruns it, as above. `dtester replay WORLD
  SEED [--route R] [--restored] [--ahead SEED [--partial]] [--threads K] [--group-below PS] [--planted] [--repeat N]
  [--draws]` runs that one run against the reference, says where it first differs, and with
  `--draws` prints the choices drawn (the workers, the machines' workers, each kind's
  count, each worker's first draws: `y` yield, `sN` sleep, `r` read yield, `pN`, `kN`, `aN`,
  `wN` the pauses, `c` a cut, `-` none):

  ```
  $ build/tests/dtester replay relays 0xa0761d6478bda20d --route events --threads 2 --draws
  dtester: relays, seed 0xa0761d6478bda20d, events route, 2 workers: equal to the reference
  dtester: relays: workers 2; machines to workers: m0:0 m1:1 m2:1 m3:0 (groups dealt out of order)
  ...
  dtester: replay: 0 of 1 runs differ
  ```

  A difference names the pause point, the first machine that differs, and whether its
  digest, its count of events or their order differs, the first turn that is not right, and
  the late events. A failure of `dtester check` prints the command that runs that world's
  check again (the turn runner: the same each time).

**Short mode** is in the default `meson test`: `tester-reference` (the reference half),
`tester-threaded` (8 seeds a world), `tester-planted` and `tester-draws`, about 7 seconds
together on 12 processors. **Long mode** is the `threads-long` suite, left out of the
default run:

```sh
meson test -C build --suite threads-long
```

a test a world (`tester-long-WORLD`: `dtester threaded 200 --long --draws --world WORLD`),
200 seeds a world on every route, one run in eight restored, about a minute and a quarter in
all. Run it, and `tools/tsan.sh` (below), after any change to the runner, the queues,
the link node's or cross wire's ordering, or the run loop's idle.

`tester-cycle-costs` (`dtester check --world cycle-costs`) pinned a defect as an expected
failure until it was fixed: machines that take events in while their harts run on cost
tables were not exact under cuts, an instruction of several cycles carrying a machine past
its grant. It is an ordinary test now, its world among the long mode's, with `held`
(machines on cost tables all held short of their grants at once, the one furthest behind
made to move) and `held-harts` (the same with its first machine two harts in rounds on
their cost tables, the machine made to move at most of those fixpoints); `REDESIGN.md`
22.17, "Decided after step 9".

`tester-takeback-harts` (`dtester check --world takeback-harts`) pinned a defect as an
expected failure until it was fixed: `takeback` with its relay two harts in rounds on
unit-cost cycle clocks, both asleep, whose snapshot's stall count depended on where its runs
were cut (a message due at the tick a run was cut at, or one waking it after it parked, was
met by rounds rather than reached by the idle that counts). It is an ordinary test now, on
the turn runner; `REDESIGN.md` 22.17, "Several harts on cycle clocks and the stall count".
Its threaded runs showed another, fixed since: a message due at the bound of a run, taken in
after that run on threads and before it on the turn runner, left the machine in two states at
that pause point (about one threaded run in 150 differed). The time limit is now tested
before the barrier, so a pause there is one state whenever the message was armed
(`docs/clock.md`, "Several harts"; `REDESIGN.md` 22.17, "A message due at the tick a turn
paused at"); the world is among the threaded modes' and the long mode's again.

**What it cannot see** (`REDESIGN.md` 22.10, 22.17). It samples schedules and cannot prove
that none is wrong. Two orders of the runner are beyond it: END_FIRST's bound read again
after the slots (a missing re-read gives a valid turn past a stop, which ends marked ahead
and so is never compared), and the heavy fence after a park's store (a store buffer's
window, which no drawn pause widens and which cannot be reached on x86-64). Both rest on
the protocol's reasoning in `src/machine/threaded_runner.c`. Nor has the tester run on an
AArch64 host, whose memory ordering is weaker than x86-64's: the AArch64 build has passed it
only under user-mode emulation on an x86-64 host.

## The thread sanitizer and the threaded runner

`tools/tsan.sh` builds the tree with `-Db_sanitize=thread` and runs under the sanitizer
everything of ember's that starts a thread:

```sh
tools/tsan.sh                     # build-tsan, each once: some ten minutes
tools/tsan.sh --long              # before a push that touched the runner: over an hour
tools/tsan.sh --only options      # one part: tests, tester or options
```

| Part | What runs |
|---|---|
| `tests` | each test of the suite that starts threads: the runner's own, the world tests on threads and on perturbed schedules, turn cuts, bus timing, waits, the audio, video and input streams, the recorder's replays, the tester's short modes, and the scripts that give `uam-run` `--threads` (slots, I2C, SPI, media, video, records, link ports, two machines of joined harts) |
| `tester` | every world of the tester's long mode, by the JIT and by the interpreter; its draws by both |
| `options` | `uam-run --threads=2` on two machines that talk, by both, with each option that hooks into a run: traces to stderr and to a file, `--history`, `--log-pc`, `--on`, `--watch`, `--mmio-rule`, `--break`, consoles on one stdout, a snapshot, the JIT's files, a run ended by a stop |

`--long` runs each test and option ten times, the tester 40 seeds a world, and the two tests
that take ten minutes each (`record`, `bus_z80`). Any other directory can be named in place of
`build-tsan`; a build without the sanitizer is refused. It exits 0 with no report and every run
ended as it should, 1 otherwise, naming each program and its report's file. The reports are
counted from files of their own, as a test that expects its program to fail, or keeps what it
prints, would hide one.

There is no suppressions file: nothing ember does on threads is reported. Keep it so. A
report is a defect of the library or of the test, and where a race is meant it is written as
an atomic.

**What starts threads** was found by counting `pthread_create` over the whole default suite, not
by name. A new test that starts threads is added to the script's list. Two things a count
cannot tell: a world of machines that one thread group holds runs on one worker, whatever
`--threads` says (`pair-test` is one group by its window; `-o join=none` makes it two), and a
perturbation seed without `threads` may draw one worker. Check `stats: threads: workers=` or
`uam_world_workers`.

**What the sanitizer does not see.** The loads and stores of JIT-emitted code: hence the
tester by the interpreter too. The asymmetric fence's pairs are relaxed atomics to it: it
checks them for data races, not for the store-load order the fence gives. A race that no run
took: it reports what a run's own order left unsynchronized, on schedules that differ from
an uninstrumented run's (it slows the tester by ten to forty times). An order that is wrong and
yet synchronized, as the planted race is: that is the tester's to find.

## The rule

**A machine is touched by one thread at a time.** Under the turn runner that is one world
per thread at a time: the thread that builds a world, seals it, runs it and frees it is the
only one that touches the world, its machines, their bricks (harts, spaces, clocks, devices,
wires, ports, instruments) and the world's own bricks (its runner, its backends). Under the
threaded runner its workers run the machines inside `uam_world_run`, each machine on one
worker at a time; everything else (building, sealing, snapshots, restores, every tool's
call) is the calling thread's, between runs. Two worlds run on two threads at once and meet
nowhere in the library, except in what the table below lists.

A world may move to another thread between two calls, when the program orders the two
threads itself (a mutex, a join, a queue): the library holds no thread's identity.

Inside one world:

- **Machines exchange only timed messages, cross-wire changes and remote-window accesses.**
  On the turn runner the in-process link hub delivers into a peer's node from the sender's
  thread, a cross wire arms a timer in the receiving machine from it, and a remote window's
  access runs its owner from inside the reader's access, all without a lock. On the
  threaded runner messages and changes between thread groups go through queues the
  receiver takes in, and a window's two machines share a thread.
- **A backend is its world's.** Input enters a stream (`uam_stream_input`) on the world's
  thread, and the stream's observers are called on the thread that enters it;
  `uam_backend_now` and a snapshot read a stream's queue without a lock. A program that
  reads host input on a thread of its own hands the bytes to the world's thread and enters
  them there, between runs. The host loop attached to a world (`uam_host_attach`) polls on
  that thread (the turn runner only).
- **A machine's bricks change only on its thread.** Bricks and joins are placed before
  sealing; instruments are placed and removed after it, between runs or from a hook or a
  monitor command during one, on the machine's thread.
- **A reset domain's pulse** (`uam_reset_domain_pulse`) is made on the machine's thread,
  not from a signal handler.
- **A stop may be asked from a signal handler.** A machine's stop flag and the world
  runner's are C11 atomics (lock-free, so a signal handler may store them): `uam_machine_stop` and
  `uam_world_stop` store the status, then the flag with release; the run loop polls the
  flag relaxed, and what reads the status first loads the flag with acquire.
- **A machine's traces and logs, under `uam-run`, reach their target a whole line at a
  time** (the prefix streams): two machines' lines never interleave within a line.

## What is the process's

Everything a world holds hangs off the world. What the process holds besides, and when it
may be written:

| State | Where | Rule |
|---|---|---|
| the log threshold and the stamp switch | `src/core/common.c` | atomic: any thread sets or reads them at any time (`uam_log_set_threshold`, `uam_log_set_stamp` and their getters) |
| a log line | `src/core/common.c` | built in one buffer and written with one call: the lines of two threads never interleave |
| the origin provider | `src/core/common.c` | one per thread: a stamp and `uam_origin_get` answer for the machine the calling thread runs |
| the board registry | `src/machine/machine.c` | written before any world is sealed, read by any thread after; `uam_board_register` while a sealed world is alive returns `UAM_ERR_SEALED` with a line |
| the count of sealed worlds alive | `src/machine/seal.c` | atomic, counted at sealing and at a sealed world's free, never per run |
| the raw terminal (stdin, its mode, the exit handler that restores it) | `src/host/chardev_backends.c` | one stdio backend owns it at a time; a second asking for a raw terminal is refused with a line, whichever thread asks first |
| the snapshot id counter | `src/machine/snapshot.c` | atomic |
| the last snapshot refusal (`uam_snapshot_error`) | `src/machine/snapshot.c` | one per thread |
| the JIT's answer to `UAM_JIT_NOFLAGS` | `src/exec/jit.c` | read once, atomic |
| whether the host has the asymmetric fence | `src/core/hostwait.c` | asked once, at the first threaded world sealed, atomic |
| the runner program's own state | `src/runner/runner.c` | one `uam_run_main` per process, below |

Nothing else under `src/`, `isa/`, `devices/`, `boards/`, `fuzz/` and `analysis/` is
written after the program starts: every other object of static storage is a constant
table. Each JIT owns its code arena, and on a host where the arena is switched between
writable and executable the switch is per thread.

**The runner.** `uam_run_main` and `uam_run_main_ext` (`uam/runner.h`) are not re-entrant:
one call at a time per process. The runner keeps its extensions, its option tables, the
machine its SIGINT and SIGTERM handler stops, the symbols of `--backtrace` and its trace
tables in file-scope variables, and runs one world, on the calling thread or, with
`--threads`, on the threaded runner's workers. The tools `uam-mon` and `uam-link-hub` are
programs of one thread.

## From another thread, or a signal handler

- **From a signal handler:** `uam_machine_stop`, `uam_world_stop` and `uam_fuzz_abort`,
  which set flags the run reads between blocks; the runner's handler calls only these. On
  the turn runner the handler must interrupt the thread that runs the machine (in a program
  of one thread, any handler does); on the threaded runner, whose workers block every
  signal, `uam_world_stop` from a handler on any thread ends the run.
  Under the JIT the request is seen at a block boundary at most a few thousand blocks on
  (on the threaded runner on one worker, 2^20: the host poll that sees a stop from another
  thread lets native code chain that far).
  Nothing else is called from a handler: `uam_log` allocates and writes through stdio.
- **From another thread:** the log's setters and getters, `uam_board_find` and
  `uam_board_list`, `uam_world_stop` on a world of the threaded runner, and
  everything on a world of the calling thread's own. No other call on a machine is safe
  while another thread runs it. To stop one machine of a turn-runner world from outside,
  signal the thread that runs it (`pthread_kill`) and call `uam_machine_stop` in the
  handler, or have that thread check a flag of the program's own between runs.

## Writing a brick

A brick is run by whichever thread runs its machine, and two worlds holding the same brick
type run at once. So:

- **No file-scope or function-local `static` written at run time.** State belongs to the
  brick: put it in the brick's struct (the size handed to `uam_device_new`), and save it in
  `save` and `restore` when it is state a guest sees.
- **No scratch buffer of static storage.** Use one on the stack, or one in the brick.
- **No table built on first use.** Make it `const`, written out in the source or generated
  at build time; where it must be worked out at run time, work it out when the brick is
  created and keep it in the brick.
- **No library call that keeps hidden state:** `strtok_r` rather than `strtok`, a generator
  whose state is in the brick rather than `rand`.
- **Something the process has once** (a terminal, a fixed host port, an environment
  variable read once) is claimed with an atomic, and a second owner is refused with a line,
  as the stdio backend does with the raw terminal.
- **A handler of calls** ([`calls.md`](calls.md)) runs on its machine's thread: one `ctx` a machine.
- **A line of output is written whole.** Log with `uam_log`, which writes one call per
  line. A line written to a shared stream in several calls holds the stream's lock across
  them (`flockfile`, `funlockfile`), or is built in a buffer and written once.
- **Another machine only through a port, a wire or a window** ([above](#writing-a-device-that-is-safe-on-threads)).

## The thread sanitizer

`tests/unit/test_threads.c` starts pairs of threads behind a barrier, each building,
running and freeing machines of its own, and compares each thread's result with the same
work run alone: two PowerPC harts per machine whose `tlbie` reaches the machine's other
hart and no hart of the other thread's machine, the first Xtensa lift in the process,
guarded heaps, rule sets, a monitor per machine, UDP backends, two machines logging at once
with stderr captured, and worlds sealed and freed at once; then the board registry's
refusal and the raw terminal's second owner. The parts that run guest code run again under
the JIT. `tests/unit/test_instruments.c` checks the origin provider per thread. As plain
tests they check results; under the thread sanitizer they report any state the threads
share. `tools/tsan.sh` ([above](#the-thread-sanitizer-and-the-threaded-runner)) runs them
with the rest.

A sanitizer build has a directory of its own; it is only for these tests. `CC=clang` before
`tools/tsan.sh`, with a new directory, makes it with clang's sanitizer. gcc warns at each
fence that the sanitizer does not model it, so `meson.build` turns that warning off in such a
build (`-Wno-tsan`): the fuzz library's shared coverage region publishes its counters to another
process with a release fence, and the asymmetric fence of the host wait has a full one.

Under the JIT the sanitizer sees what the run loop, the helpers, the devices and the JIT
itself touch, but not the loads and stores of the code the JIT emits, which is not
instrumented. Both programs finish with no report from the sanitizer.
