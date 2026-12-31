# The monitor: steering a run while it runs

Every other diagnostic in `diagnostics.md` is decided before the run starts: you pick the
switches, the run goes, you read the log, you change the switches, you run again. The
**monitor** is the other way round: one run stays up, and you stop it, look at it, change
it and let it go on, as often as you like, without restarting. ember's `docs/monitor.md` (in
the pinned checkout) is the reference for every command; this page says **when it is the
right tool and how an agent drives it**.

It needs an ember pin that has it: `build/<board>-run --help` lists `--monitor` (ember
`816133b` and later). Every board runner built on `uam_run_main` has it, `run.sh` passes
it through, and the client `uam-mon` is built with ember:
`build/subprojects/ember/uam-mon` in a project, `build/uam-mon` in an ember checkout.

## When to reach for it (and when not)

| situation | without the monitor | with it |
|---|---|---|
| the boot hangs somewhere after a long run-up | `-n N -d` guesses, a rerun per guess | `stop; status; regs; history; bt` on the hung run, then `x`, `dev`, `cpustate` |
| "would it get past if this register read V?" | `--mmio-rule ADDR=fixed:V` and a rerun from the start | `mmio-rule ADDR=fixed:V; cont`, on the same run, as many tries as needed (`snap save` first, `snap load` between tries) |
| "what is in this structure / register / device right now?" | `--break PC --dump-mem`, rerun | `break add PC; cont; wait; x ADDR 64 w4; dev NAME` |
| "who writes this variable?" | `--guard ADDR+4:w` (the run ends at the hit) | `guard add ADDR+4:w; cont; wait; bt; history 16`, then `cont` to the next writer |
| a console dialog the firmware needs (login, menu) before the part you are working on | `--console script:` written up front, rerun when it is wrong | `send console "root\n"; expect console "# " 10`, interactively, then write the script from what worked |
| experiments from the same point | `--snapshot-at/--save-snapshot`, one rerun per experiment | `snap save here`; try; `snap load here`; try something else |
| a device model's state while the guest drives it | prints in the model, rebuild | `dev NAME` (its `describe` op; write one for your devices, `device-anatomy.md`) |
| what a driver does when a card or a disk goes, or comes back | `--plug`, `--medium` at a known tick | `slot`, `slot NAME OCCUPANT\|-`, `medium`, `medium DEVICE.DRIVE STORE\|-` |
| two emulations on a link: what is in flight | `-t link` on both, read afterwards | `link`, `link tap on`, `link inject PORT DATA` |

**Not the right tool** for questions a whole-run trace answers better: the order of every
register access (`-t mmio`), a summary of a run (`-t mmio-summary`, `-t exc`), "does this
code ever run" (`--log-pc`). Those stay switches. The monitor is for **looking at a moment**
and **changing the run interactively**. It does not run under fuzzing (the harness refuses
it); under `--gdb` its commands are gdb's `monitor CMD` instead.

## How an agent drives it

There is no interactive terminal for an agent: start the run in the background with a
socket, and talk to it with `uam-mon -c`, one batch of commands per call.

```bash
S=build/mon.sock; M=build/subprojects/ember/uam-mon
IMAGE=fw.bin timeout -k 5 1800 ./run.sh -n 2000000000 --monitor unix:$S --monitor-hold \
    > build/console.txt 2> build/emu.log < /dev/null &
while [ ! -S $S ]; do sleep 0.1; done        # the socket is there once the run listens
$M $S -c "status"                            # running, where, how far
$M $S -c "stop; status; regs; bt"            # stop it and look
$M $S -c "cont"                              # let it go on
$M $S -c "quit"                              # end it: uam-run prints its stop line, exits
```

- **Batches run in order, one reply each.** `stop` replies once the machine has stopped,
  and the commands after it wait for that, so `stop; regs` always reads a stopped machine.
  `step N`, `until PC`, `run-for TICKS` and `wait` reply when the machine has stopped
  again. **After `cont`, put `wait` before anything that needs it stopped**:
  `break add 0x80001234; cont; wait; regs`. Without `wait`, `regs` answers "the machine is
  running" (an error; `uam-mon` then exits 1).
- **`--monitor-hold`** keeps the machine there when the run ends (a crash, a deadlock, the
  `-n` budget), stopped and inspectable; `wait` returns at the end too, with `state: ended`
  and the reason. `quit` ends it with the run's own exit status. Without `--monitor-hold`
  the run exits at its end and the socket goes away.
- **`--monitor-wait`** stops the machine before the first instruction: set breakpoints,
  guards and rules first, then `cont`.
- **`uam-mon` exit status:** 0 all ok, 1 a command failed (its `error:` is on stderr), 2 no
  monitor there (the run has not started listening, or has exited). `-j` gives JSON, one
  object per reply (`data` holds the named results), when you want to parse instead of
  read.
- Keep `timeout -k` on the run as always: a held run waits for `quit` forever otherwise.
  Never run `uam-mon` without `-c` from an agent: it then reads commands from stdin.
- A human at a terminal uses `--console stdio-raw` and **Ctrl-A m** instead (the terminal
  switches between the guest's UART and an `ember-mon>` prompt), or `uam-mon $S` in a
  second window.

## Recipes for bring-up

**Where is it stuck?** A run that ends in 124 (budget), 125 or 128 tells you little about
the moment it got stuck. Instead:

```bash
... ./run.sh -n 2000000000 --monitor unix:$S --history 64 --backtrace ... &
$M $S -c "status"          # a few times: is icount moving? the pc the same?
$M $S -c "stop; status; regs; history 32; bt; cpustate"
```

`history` shows the loop's blocks; `x ADDR` / `dev NAME` show the register it polls and what
the device model thinks; `cpustate` has the system registers (interrupt enable, pending
cause). Then test the fix live: `mmio-rule ADDR=fixed:V; cont` or
`rule add pc=LOOP,count=1,set a0=1`, and see whether `status` moves on.

**Probe registers without rebuilding.** `stop; snap save before` once; then per hypothesis
`snap load before; mmio-rule ADDR=fixed:V; cont; ...`. A snapshot does not fit any more
once an `mmio-rule` was added after it (it places an altering instrument, which a
snapshot's brick list names): to try another value, `snap save` again after the rule, or
restart. What worked goes into the board (or a journaled
`--mmio-rule`), as `diagnostics.md` says.

**Stop exactly where it matters.** `--monitor-wait`, then `break add PC; cont; wait`, or
`until PC` (runs to the next arrival at PC). `until` takes the waits of an input script too: `until on
write=p:0x10000000,if value==10,count=2` (the second newline to a UART), `until poll 500 [flag]!=0` (memory a device
writes), `until frame 3` (a board that declares frames), `until at 5ms`; the run is then `reason: until`. An `on` that never
comes true runs on: `-c stop` from another `uam-mon`. `step N` steps N instructions in all; `hart NAME`
picks the hart that `regs`, `reg`, `x` and `bt` look at, and `hart=NAME` / `space=NAME` on one
command name another for it alone (`regs hart=hart1`, `x p:ADDR 16 space=bus`, `break add PC
hart=hart1`; `guard add SPEC,space=NAME` as an item of the list). Breakpoints, guards and rules
added through the monitor stop the run *into the monitor* (`reason: break 1`, `guard 2`,
`rule NAME`), where `cont` goes on; `--break`, `--guard`, `--on` given on the command line
still end the run as they always did.

**Who corrupts this?** `guard add p:ADDR+4:w; cont; wait; bt; history 16; regs`. The guard
stops before the write happens; `cont` lets that one write through (the guard is lifted for
one instruction) and runs on to the next. `watch add ...` reports every access as an event
instead, without stopping.

**Bookmark a booted machine.** When the boot reaches the part you are working on,
`stop; snap save booted build/booted.snap`. Later runs start there with
`--load-snapshot build/booted.snap` (the same board and options): this is the same file
`--save-snapshot` writes.

**Drive the console.** `send console "help\n"; expect console "> " 5`; `tap console on`
streams the guest's output to your client as `! output` events. `expect` sees output that
arrived before it was issued (since your client last matched), so `send` then `expect` is
safe. Once a dialog works, write it as the run's `--console script:FILE` for later runs.

**Device state.** `bricks` lists the machine's bricks (harts, the bus, the clock, the
devices: kind, type, name), then its instruments (MMIO rules, traces, guards, rules, the
board's altering hooks: type, name, `on=` what each sits on, `altering` or `observing`),
then the world's backends (`/console`, `/PORT` of each `--nic`: type, `live=`, and the
device that took it, `by=main/uart0`);
`dev NAME` (or `dev main/NAME`) prints what a device says about
itself.
Give your device models a `describe` op (`device-anatomy.md`) from the start: it costs a
few lines and makes every later `dev NAME` an answer instead of a hex dump.

**Lines.** `lines NAME` lists a brick's line ends with their levels and what each is wired
to (`uart0:irq out 1 -> plic:in10`, `hart0:mei in 0 <- plic:ctx0`); `lines` alone, every
end of the machine. A line that should be high and is not, or an end wired to nothing,
shows there. `irq PATH 1` holds an input high on top of its wires (`irq hart0:mei 1`,
`irq plic:in10 1`: does the firmware's handler run when the interrupt does arrive?),
`irq PATH 0` hands it back; a snapshot load or a reset lets go of it.

**Ports.** `ports NAME` lists a brick's port ends (`uam/port.h`: calls one brick makes to
another, such as an interrupt acknowledge or a reset request) with their type and what each
is joined to (`hart0:inta need irq-ack -> ctc:inta`, `ctc:reti offer notify <-
hart0:reti`); `ports` alone, every end of the machine. A needing end shown `(open)` calls
nothing: an acknowledge reads its default (a Z80 bus: 0xFF), a notice goes nowhere.

**Record what you did.** `--monitor-log build/session.log` records every command that
changed the machine with the instruction count it took effect at (`@N write ...`); give
the file to `--monitor-script` on the same command line and the run repeats exactly, the
interpreter and `--jit` alike. Put that file in the iteration's journal when a live
experiment found the answer: it is the evidence, and anyone can replay it.

## Recipes for recon, fuzzing and triage

- **Recon** (ember-dev-recon, `references/dynamic-recon.md`): on the minimal board,
  `--monitor-wait`, `until ENTRY; regs` (the entry state), `x`/`dump ADDR+LEN=FILE` (a
  structure or a stage the loader built), `map` (where windows really are),
  `trace on mmio` for a stretch, then `trace off mmio`.
- **Before a campaign** (ember-fuzz): on a plain run of the campaign's machine,
  `break add BEGIN; cont; wait` proves the boot reaches the begin pc;
  `status` there and again after `until END` gives the instructions an ordinary input
  takes (a basis for `--fuzz-iter-insns`); on a board with keys, `--input tool` and `event "press enter"; until wait 2 frames`
  walk to the handler (`record-replay.md`, "Playing by hand"); `input uart0 "..."; cont; expect console ...`
  shows the route delivers. A hanging smoke-test input: replay it as a plain run (the
  triage skill's step 6) and `stop; history; bt` on the hang instead of waiting for the
  budget.
- **Triage** (ember-fuzz-triage): the plain run from `begin.snap` with the input, plus
  `--monitor unix:$S --monitor-wait --monitor-hold`: `guard add` on the buffer, `cont;
  wait; bt; history 32; regs`, and after the crash the machine is still there. `snap save`
  / `snap load` go back to a point within the session; `--monitor-log` makes the session
  part of the report.
- **gdb** (`--gdb`): gdb runs the machine, and `monitor help`, `monitor dev NAME`,
  `monitor snap save NAME`, `monitor rule add ...` reach the monitor from gdb's prompt. Run
  control (`stop`, `step`, `break`, `guard`...) stays gdb's.

## On a board of several machines

One monitor runs over all the machines (`several-machines.md`). Every command that acts in a
machine names it, or acts in the machine of the hart selected with `hart MACHINE/HART`;
naming none is an error that lists the machines. A tested session on a board of two
machines `a` and `b` (images and consoles per machine, `--monitor unix:$S
--monitor-wait --monitor-hold`):

```bash
$M $S -c "regs"                                       # error: ... name the machine ...; machines: a, b
$M $S -c "break add 0x80000284 hart=b/hart0; cont; wait"
$M $S -c "status"                                     # every machine's time, icount and pc; reason: b: break 1
$M $S -c "hart b/hart0; regs; cpustate"                # select b, then the usual commands
$M $S -c "step 10 hart=a/hart0"                       # a runs 10 instructions; b keeps time with it
$M $S -c "run-for 1000000; status"                    # 1 us of world time (picoseconds)
$M $S -c "snap save s1 world.snap; snap list"         # the whole world: every machine
$M $S -c "x 0x80000000 16 hart=a/hart0; dev b/uart0; lines b/bell; send b/console hi"
$M $S -c "quit"
```

- **All-stop.** A breakpoint, guard or rule in any machine stops every machine (the ones
  behind first run up to its time); `cont` resumes all of them; `stop` stops all of them.
- `step N hart=M/H` runs until that machine has run N instructions more; the others take
  their turns in exact time. `until`, a PC as a wait, is refused: `break add PC hart=M/H; cont; wait`.
- `run-for TIME` takes world time in **picoseconds** (no `us` suffix).
- `snap save`/`snap load` are the world's snapshot; `--save-snapshot` files load too.
- Refused on such a board: `--monitor-script`, `--monitor-log`, `--max-time` together with
  the monitor, `--monitor stdio` when a machine's console is on stdio, Ctrl-A m, and
  `--threads` (drop it to debug; the run is the same).
- `lines M/BRICK` names every end with its machine: `b/bell:ring out 0 -> a/bell:in` is a
  cross wire into machine `a`.
- gdb instead: one stub per machine (`--gdb a/1234 --gdb b/1235`); the world runs only when
  every attached gdb has continued.

## What to keep in mind

- **Commands that read or change the machine need it stopped** (`stop` first): registers,
  memory, `step`, `history`, `bt`, `break`, `guard`, `watch`, `rule`, `mmio-rule`, `input`.
  `status`, `map`, `hart`, `wait`, `send`, `expect`, `tap`, `slot`, `medium`, `link`, `trace` (but `blocks`,
  `ir`) and `help` work while it runs.
  Commands sent while it runs take effect between blocks, not at an exact instruction:
  for exactness use `break`, `until` or `step`.
- **The monitor does not change a run you do not touch.** A run with `--monitor` and no
  commands is the same run. Every change you make is real: after a `write` or `reg`, what
  follows is no longer the firmware's own run (record it with `--monitor-log`).
- **Snapshots versus live additions.** A snapshot no longer fits after an `mmio-rule` or
  a rule with `count=`/`delay=` (altering instruments) was added since it was taken: `snap load`
  refuses, and uam-run's log says which part. Take snapshots after such additions.
- **Not in a script:** `--monitor-script` lines run before the start (or at `@N`), so the
  commands that wait for the machine (`step`, `until`, `run-for`, `wait`, `expect`, `tap`)
  are refused there.
- A run paced to the host clock (`--realtime`, a host network) does not replay the same
  from a `--monitor-log`.
- Under `--gdb`, after `monitor reg`, `monitor snap load` or `monitor reset`, gdb still
  shows the old registers until `maintenance flush register-cache`.
