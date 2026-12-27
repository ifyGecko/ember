# Boards of several machines

A board whose firmware is not alone: a main processor and a coprocessor with its own
firmware, two controllers on one bus, a processor and a management controller that reads
its memory. Each is a **machine** of its own (its harts, memory, clock, devices and image);
the board joins them. The full guide is `docs/world.md` in the ember checkout; this page is
what a board author needs, and the pitfalls.

## One process or several

| You have | Use |
|---|---|
| Two or more firmware images you build a board for, which must run in exact time together, snapshot together, fuzz together | **one process**: a board that makes several machines (this page) |
| Another `uam-run`, real hardware, a tool, a firmware you do not want in your board | **several processes**: `--link` and `uam-link-hub` (`references/links.md`) |

One process keeps exact time at a cost of some 20 ns a turn between machines (two busy
machines a few thousand instructions apart run at about 1.04 of one); a hub of another
process costs a socket round trip per grant. One process also gives one snapshot of
everything, one monitor, a gdb stub per machine and the fuzz harness. A world machine
cannot also be on a hub of another process (`--link` is refused on such a board).

## The board

`build` makes each machine with `uam_machine_new(w, NAME)` and builds it as a board of one
builds its machine, then joins them. It takes what the runner gives each machine by name:

```c
static uam_status build(uam_world *w, const uam_board_config *cfg)
{
    uam_machine *a = uam_machine_new(w, "a"), *b = uam_machine_new(w, "b");
    /* each machine: harts, RAM, devices, wires within it, as on a board of one;
     * its image, from --image a=PATH:        uam_board_config_image(cfg, "a"), uam_machine_add_image
     * its console, from --console a/SPEC:    uam_brick_chardev(uam_world_find(w, "/a.console"))
     * its network port, --nic a/net0=SPEC:  uam_board_config_netdev(cfg, "a/net0")
     * its options, -o a/KEY=VALUE:           uam_board_config_option(cfg, "a/KEY") */

    /* 1. a link bus: messages, each with a latency (the lookahead) */
    uam_link_port *pa = uam_machine_add_link_port(a, "msg0", "words", 20000000 /* ps */);
    uam_link_port *pb = uam_machine_add_link_port(b, "msg0", "words", 20000000);
    /* hand each to a device model (uam_link_port_set_frontend), references/links.md */

    /* 2. cross wires: a level from one machine into another, with a latency */
    uam_status st = uam_wire_cross_named(w, "a/mbox:irq", "b/intc:in3", 1000000 /* ps */);

    /* 3. a remote window: b reads and writes 64 KiB of a's RAM at its own 0x40000000 */
    if (st == UAM_OK)
        st = uam_space_map_remote(uam_machine_space(b), "win", 0x40000000, 0x10000,
                                  uam_machine_space(a), 0x80F00000, NULL);
    return st;
}
```

The names (`mbox`, `intc`, `msg0`) are your board's bricks. `tests/boards/test_boards.c`
(`pair-test`) is a complete, tested board of two machines.

- **Time.** Give each machine's clock its rate (`uam_clock_set_hz(uam_machine_clock(m),
  HZ)`): a latency in picoseconds becomes that machine's ticks. Machines at unlike rates are
  fine.
- **Latency is lookahead.** Every join between machines declares one; the larger it is,
  the longer each machine runs before the others must catch up. Use what the real medium
  takes (a mailbox interrupt: a microsecond; a frame on a bus: its length on the wire). A
  link port of latency 0 on a bus another machine is on is refused.
- **Messages or a level?** A cross wire carries a level (an interrupt, a reset, a GPIO) and
  costs about 48 ns a change; a link port carries bytes (a UART stream, frames, a protocol)
  at about 80 ns a message.
- **A window is data only.** Each access runs the owner up to the access's time first, so
  the reader sees exactly what the owner wrote by then. Only RAM or ROM of the owner, the
  whole range, after sealing too (a region of the owner enabled, moved or mapped so that
  the range would leave RAM or ROM is refused); one reader per owner; no cycles; a fetch
  from a window faults. A device of the reader moves a block with
  `uam_remote_read`/`_write` (one catch-up).
- **Reset.** Each machine resets alone. A reset across machines is a cross wire into the
  other machine's `reset` brick (`system`, `cpu`) or a reset domain's `reset` line; a
  device of an owner calling `uam_machine_reset` on its reader from inside a catch-up is
  refused (the reader is inside an instruction).
- **Snapshots.** Nothing new is owed: each machine's devices save their state as on a board
  of one; what is in flight between machines is saved by ember (`references/snapshots.md`).

## Running it

Every option that acts in a machine names it: `machine=NAME` as a last item, or the machine
part of `hart=`/`space=`. No tool guesses.

```sh
uam-run -b BOARD --image a=a.elf --image b=b.elf --console a/stdio --console b/file:b.log \
    -t exc,machine=b --break handler,machine=b --max-time 50ms
```

- Images `--image MACHINE=PATH`, consoles `--console MACHINE/SPEC`, network ports `--nic
  MACHINE/PORT=SPEC`, options `-o MACHINE/KEY=VALUE`. The IMAGE operand and a plain
  `--console SPEC` are refused.
- `--max-time TIME` bounds the run in world time. `-n` and `--max-ticks` are refused (one
  machine's count is no bound of a world).
- The run ends at the **first machine that stops**; its closing line comes last and its
  status is the exit status. The others say where they stand first:

  ```
  uam-run: b: waiting at pc=0x80000356 after 30641 instructions, world time 306410000
  uam-run: a: stop requested (status 0) at pc=0x80000044 after 16111 instructions, world time 330150000
  ```

- Every line a machine writes is headed `MACHINE: ` (`b: exc: kind=...`); `-s` and
  `--state-digest` give a line per machine and one for the world.
- One machine's console at most on stdio.

### On several host threads: `--threads`

`--threads[=K]` runs the machines on K host threads (default: as many as there are thread
groups, at most the processors) with the same result as without: the same digests,
snapshots and exit status; only two machines' lines may come in another order.

- **It helps** when several machines are busy (running code, not asleep in a wait loop) and
  the latencies between them are long: a machine runs at most the least latency of its
  joins ahead of the machines it hears from, then waits for them. Two busy machines 4 us apart
  run about 1.75 times faster, eight about 6 times (a fast guest, a quiet host).
- **It cannot** when the machines form one thread group: a remote window always puts its
  reader and owner on one thread, and `--threads-group TIME` puts machines joined below
  TIME together. Nor with `--gdb`, `--monitor`, a fuzz run, a console or `--nic` that reads
  the host (`stdio`, a pty, a socket, a tap), an arbitrated bus, or a board of one machine:
  each is refused with a line; drop `--threads` for those (the result is the same).
- At a run's end by a machine's stop, a machine that ran **ahead** of the stop is marked
  `(ahead of the stop: where host timing left it)`, and no state digest or snapshot is
  given. On threads, take a snapshot or digest at a time budget, not at a stop: bound the
  run with `--max-time` short of the stop, or drop `--threads`. `uam-run` warns of this
  before the run (`--threads` with `--save-snapshot` or `--state-digest`, no `--max-time`).

A worked command, ember's test board `pair-test` with its window left out and the frame
test firmware on both machines, each machine's `net0` on one bus at 50 us (two thread
groups that talk); it prints the same digests with and without `--threads`:

```sh
F=build/tests/firmware   # in the ember checkout
build/tests/uam-test-run -b pair-test -o join=none --image a=$F/linktest.elf \
    --image b=$F/linktest.elf -o a/net0.bus=wire -o a/net0.latency=50us \
    -o b/net0.bus=wire -o b/net0.latency=50us -o a/net0.mac=02:00:00:64:00:01 \
    -o b/net0.mac=02:00:00:64:00:02 --console a/null --console b/null \
    --max-time 3ms --state-digest -s --threads
```

`-s` adds `stats: threads: workers=2 thread groups=2 late events=0` (late events must be
0), which machine is on which worker, and each worker's turns and waits: many waits against
turns mean the machines mostly wait for each other, and threads gain little.
`docs/threads.md` in the ember checkout is the guide.

## Snapshots, the monitor, gdb

- `--save-snapshot FILE` / `--load-snapshot FILE`: the world's snapshot, every machine and
  where the runner stood; machines matched by name (a machine on one side only is refused,
  named). A machine of the world restored alone is refused. `--snapshot-at`
  is refused: run with `--max-time` to the point and save there.
- The monitor (`--monitor unix:PATH`, `references/monitor.md`): one over the world; name the
  machine (`regs hart=b/hart0`, `hart b/hart0` then `regs`); `status` shows every machine;
  `step N hart=b/hart0`; a breakpoint in any machine stops all of them.
- gdb: a stub per machine, `--gdb a/1234 --gdb b/1235`, one gdb each. The world runs only
  when every attached gdb has said `continue`: continue in **every** gdb, or detach the ones
  you do not need.

## Pitfalls and refusals

| You see | Cause | Do |
|---|---|---|
| `--trace: board 'B' has several machines: name one (...; its machines: a, b)` | an option without its machine | add `,machine=a` (or `hart=a/hart0`) |
| `--console SPEC: not on a board of several machines` | a plain console | `--console a/SPEC` per machine |
| `--max-insns: not on a board of several machines ... --max-time TIME` | `-n` | `--max-time` |
| `--link`, `--realtime`, `--monitor-script`, `--snapshot-at`, `--guard-returns`, `--backtrace`, `--ram`, `--uart-input`: `not on a board of several machines` | not carried per machine | drop them; `--console a/string:...` for scripted input |
| `another machine's console is on stdio already` | two consoles on stdio | one on stdio, the other `file:` or a socket |
| `--monitor stdio: the console of machine M is on stdio already` | the monitor and a console on stdio | the monitor on `unix:`, or that console `file:` or a socket |
| `--max-time does not combine with --gdb` (or the monitor) | a tool and a time bound | the monitor's `run-for TIME` |
| a gdb `continue` that does nothing | the other stubs' gdbs have not continued | continue in every gdb, or detach |
| sealing refuses a cross wire ("below one tick", "two ends of one machine", "already driven") | latency under the receiver's tick, a wire within one machine, an input with a driver | raise the latency, use `uam_wire`, use a wired-OR |
| sealing refuses a window (not RAM or ROM, two readers, a cycle) | a window onto a device, or two machines reading one owner | window onto RAM only; give the second reader a link port instead |
| `enabling region R: window W reaches ...` (or moving, disabling, mapping) | the owner's map changed under a window after sealing | keep the window's range on RAM or ROM; window a smaller range |
| `resetting M: it is in the middle of an access through a remote window` | a device of the owner resets the reader from inside a catch-up | a cross wire into the reader's `reset` line |
| the run never ends, every machine `waiting` (exit 125) | every machine waits for another | a peer that never answers: look at its console and `-t exc,machine=M` |
| a peer's machine prints nothing | no `--console M/...` for it | its output is dropped without one |
| `--threads: not with --gdb` (or `--monitor`, a fuzz run, a console reading the host) | those run the world on one thread | drop `--threads`: the run is the same |
| `fit: /runner (threaded-runner): bus B of the world's hub is arbitrated` | an arbitrated bus on two threads | drop `--threads`, or `--threads=1` |
| `--threads` and no faster | the machines wait on each other (short latencies, machines asleep), or one thread group, or a loaded host | `-s`: compare waits to turns; `uptime` |

Not built: a reset of the whole world in one call, a window onto a device, a world machine
on a hub of another process; on threads, the monitor, gdb, host input and fuzzing.
`docs/world.md` lists the rest.
