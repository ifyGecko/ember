# Threads

Ember runs a world on the thread that calls it. Nothing in the library starts a thread
unless a world is given the threaded runner (below), and nothing on the path of a guest
instruction takes a lock. What makes several threads safe is one rule and a short list of
things that are the process's.

## The rule

**A machine is touched by one thread at a time.** (On the threaded runner, below, the
runner hands each machine to one of its worker threads for a turn; the rule holds machine
by machine.) In practice: one world per thread at a
time. The thread that builds a world, seals it, runs it and frees it is the only one that
touches the world, its machines, their bricks (harts, spaces, clocks, devices, wires,
ports, instruments) and the world's own bricks (its runner, its backends). Two worlds run
on two threads at once and meet nowhere in the library, except in what the table below
lists.

A world may move to another thread between two calls, when the program orders the two
threads itself (a mutex, a join, a queue): the library holds no thread's identity.

Inside one world:

- **Machines exchange only timed messages, cross-wire changes and remote-window accesses.**
  The in-process link hub delivers into a peer's node from the sender's thread, a cross
  wire arms a timer in the receiving machine from it, and a remote window's access runs its
  owner from inside the reader's access, all without a lock, so a world of several
  machines runs on one thread (`uam_world_run`, [`world.md`](world.md)).
- **A backend is its world's.** Input enters a stream (`uam_stream_input`) on the world's
  thread, and the stream's observers are called on the thread that enters it;
  `uam_backend_now` and a snapshot read a stream's queue without a lock. A program that
  reads host input on a thread of its own hands the bytes to the world's thread and enters
  them there. The host loop attached to a world (`uam_host_attach`) polls on that thread.
- **A machine's bricks change only on its thread.** Bricks and joins are placed before
  sealing; instruments are placed and removed after it, between runs or from a hook or a
  monitor command during one, on the machine's thread.
- **A reset domain's pulse** (`uam_reset_domain_pulse`) is made on the machine's thread,
  not from a signal handler.
- **A stop may be asked from anywhere.** A machine's stop flag and the world runner's are C11
  atomics (lock-free, so a signal handler may store them): `uam_machine_stop` and
  `uam_world_stop` store the status, then the flag with release; the run loop polls the
  flag relaxed, and what reads the status first loads the flag with acquire.
- **A machine's traces and logs, under `uam-run`, reach their target a whole line at a
  time** (the prefix streams): two machines' lines never interleave.

## The threaded runner

A world's machines run on several host threads when the world is given the threaded
runner before sealing (`uam_world_add_threaded_runner`, `uam/world.h`; REDESIGN 22). It is
a brick like the turn runner, and a world without it is untouched: the turn runner's code,
its cost and its results. Its configuration:

| Field | Meaning |
|---|---|
| `threads` | workers, the calling thread one of them; 0: the least of the world's thread groups and the online processors. More than the online processors (or 64) is refused at sealing |
| `group_below` | world units: two machines joined by an edge (a bus both are on, a cross wire) of a latency below it share a thread group; 0: only remote windows join machines |
| `spin_ns` | how long a waiting worker spins before it sleeps (0: 50 us) |
| `perturb_seed` | the determinism tester's: yields, sleeps and cut turns drawn from the seed, the workers and the deal of groups too; changes no result; 0: none |

Thread groups are dealt round robin, in the order of their first machines, to workers;
worker 0 is the thread that calls `uam_world_run`, the others are started at the first
run, sleep between runs and are joined when the world is freed. Each worker runs its
machines by the turn runner's rule; a machine's grant comes from what the machines of other
groups publish after each turn, and its turn ends at half the least latency of its edges
from other groups. Link messages and cross-wire changes between groups go through queues
the receiving machine's worker takes in. Where the world has one group, or the runner one
worker, the turn runner's code runs on the calling thread.

**What a run gives is the turn runner's.** A run bounded in world time, or one ended by
every machine stopping or waiting, ends at a pause point whose world state, snapshot
included, is byte for byte the turn runner's. Under `UAM_WORLD_END_FIRST` the stopped
machine and every machine at or behind its time are the turn runner's; machines ahead of
it stand where host timing left them (`uam_world_ahead`), and a world snapshot is refused
until the world is run to a bound at or past them, or restored. A run ended by `uam_world_stop` leaves every
machine where host timing left it; run on, the result is the uninterrupted run's.

**What a board must keep to.** A device of one machine reaches another machine only through
a link port, a cross wire or a remote window. Nothing else of a machine may be touched from
another machine's devices: such a write would come from another thread. A remote window's
reader and owner share a thread group, so a window's access runs its owner on the reader's
thread, as on the turn runner.

**Refused**, each naming the runner and the other brick or tool: at sealing, `threads`
above the processors, on two workers or more a bus with an arbitrated or custom medium,
and a live backend (input read from the host as the machine runs; scripted input is
taken) taken by a device of a machine; on a sealed threaded world, the fuzz harness, the
monitor, the gdb stub, the host loop (`uam_host_attach`) and the tools' calls
`uam_world_step`, `_step_until` and `_resume`. Each of these runs on the turn runner with
the same result.

**From any thread or a signal handler:** `uam_world_stop` on a threaded world (atomics and a
wake, safe in a handler). Worker threads block every signal, so a process's handler runs on
the thread that called `uam_world_run` or on one of the program's own.

**The host's part** is `src/core/hostwait.c`: a word to sleep on (the futex on Linux, a
mutex and condition variable elsewhere, bounded to a millisecond), the processors online,
and the asymmetric fence (Linux: the private expedited membarrier, so that the side of a
store-then-load pair that runs every turn needs only a compiler barrier; elsewhere a full
fence both sides).

### The determinism tester

`build/tests/dtester threaded [SEEDS]` runs the tester's worlds (`tests/threads/dtester.c`:
sixteen beacons on one bus, eight machines in cross wires at unlike rates, relays asleep
until a message wakes them, a window chain beside messages) on the threaded runner on its
default workers, on two, restored from a snapshot, and on SEEDS perturbed schedules each,
against the turn runner's reference at every pause point: the world's and each machine's
snapshot digest, each machine's order of events taken in, and no late event. The unit
suite runs 4 seeds (`tester-threaded`); `dtester threaded 200` is the long mode.
`dtester planted [SEEDS]` turns on a test hook of the runner that takes a machine's queues
in before its grants are read and must find the difference within SEEDS seeds a world
(`tester-planted`): the tester sees the race it is there for. With the hook the runner's
workers step by a token, each step the read and turn of one look and the take-in of the
next, so every other worker sends and publishes between a take-in and its read: the race
bites whatever the host's timing, and on a set number of workers (the tester asks for two)
a seed's run is the same on every host and every run (it is found at world beacons, seed
1).

### The thread sanitizer and the threaded runner

```
meson setup build-tsan -Db_sanitize=thread -Dc_args=-Wno-tsan
ninja -C build-tsan tests/test_threaded tests/dtester tests/test_xq \
    tests/test_world_threaded tests/test_cross_wire_threaded tests/test_link_threaded \
    tests/test_remote_threaded tests/test_world_snapshot_threaded
build-tsan/tests/test_threaded
build-tsan/tests/dtester threaded 4
build-tsan/tests/test_xq
build-tsan/tests/test_world_threaded   # and the other -threaded world tests
```

Run with the interpreter as well as the JIT where a test switches (the sanitizer does not
see the loads and stores of JIT-emitted code). The asymmetric fence's pairs are seen by
the sanitizer as relaxed atomics: it checks them for data races, not for the store-load
order the fence gives.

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
| the runner program's own state | `src/runner/runner.c` | one `uam_run_main` per process, below |

Nothing else under `src/`, `isa/`, `devices/`, `boards/`, `fuzz/` and `analysis/` is
written after the program starts: every other object of static storage is a constant
table. Each JIT owns its code arena, and on a host where the arena is switched between
writable and executable the switch is per thread.

**The runner.** `uam_run_main` and `uam_run_main_ext` (`uam/runner.h`) are not re-entrant:
one call at a time per process. The runner keeps its extensions, its option tables, the
machine its SIGINT and SIGTERM handler stops, the symbols of `--backtrace` and its trace
tables in file-scope variables, and runs one world on the calling thread. The tools
`uam-mon` and `uam-link-hub` are programs of one thread.

## From another thread, or a signal handler

- **From a signal handler:** `uam_machine_stop` and `uam_fuzz_abort`, which set flags the
  run reads between blocks; the runner's handler calls only these. The handler must
  interrupt the thread that runs the machine (in a program of one thread, any handler
  does). Under the JIT the request is seen at a block boundary at most a few thousand
  blocks on. Nothing else is called from a handler: `uam_log` allocates and writes through
  stdio.
- **From another thread:** the log's setters and getters, `uam_board_find` and
  `uam_board_list`, and everything on a world of the calling thread's own. No call on a
  machine is safe while another thread runs it. To stop it from outside, signal the thread
  that runs it (`pthread_kill`) and call `uam_machine_stop` in the handler, or have that
  thread check a flag of the program's own between runs.

## Writing a brick

A brick is run by whichever thread runs its world, and two worlds holding the same brick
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
- **A line of output is written whole.** Log with `uam_log`, which writes one call per
  line. A line written to a shared stream in several calls holds the stream's lock across
  them (`flockfile`, `funlockfile`), or is built in a buffer and written once.

## The thread sanitizer

`tests/unit/test_threads.c` starts pairs of threads behind a barrier, each building,
running and freeing machines of its own, and compares each thread's result with the same
work run alone: two PowerPC harts per machine whose `tlbie` reaches the machine's other
hart and no hart of the other thread's machine, the first Xtensa lift in the process, guarded heaps, rule sets, a monitor per machine, UDP backends, two machines
logging at once with stderr captured, and worlds sealed and freed at once; then the board
registry's refusal and the raw terminal's second owner. The parts that run guest code run
again under the JIT. `tests/unit/test_instruments.c` checks the origin provider per thread.
As plain tests they check results; under the thread sanitizer they report any state the
threads share:

```
meson setup build-tsan -Db_sanitize=thread -Dc_args=-Wno-tsan
ninja -C build-tsan tests/test_threads tests/test_instruments
build-tsan/tests/test_threads
build-tsan/tests/test_instruments
```

Use a build directory of its own; it is only for these tests. `-Wno-tsan`: the fuzz
library's shared coverage region publishes its counters to another process with a release
fence, which the compiler warns the sanitizer does not model, and the build makes warnings
errors. The fence orders memory for a reader in another process, not for a thread of this
one.

Under the JIT the sanitizer sees what the run loop, the helpers, the devices and the JIT
itself touch, but not the loads and stores of the code the JIT emits, which is not
instrumented. Both programs finish with no report from the sanitizer.
