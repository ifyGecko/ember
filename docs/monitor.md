# The monitor

The monitor is a live command channel into a running `uam-run`. You can look at the
machine and steer it while it runs, without restarting. It does not touch the guest's
serial line, and a run without it does exactly what it did before (`include/uam/monitor.h`
says why).

The commands: run control (`stop`, `cont`, `wait`, `step`, `until`, `run-for`, `quit`),
the machine's state (`status`, `hart`, `regs`, `reg`, `map`, `history`, `bt`), its memory
(`x`, `write`, `load`, `dump`), live instrumentation (`break`, `guard`, `watch`, `rule`,
`trace`, `mmio-rule`), the machine as a whole (`snap`, `reset`, `bricks`, `dev`, `heap`,
`lines`, `ports`, `irq`, `cpustate`), and its ways in and out (`send`, `expect`, `tap`, `input`, `event`, `slot`,
`medium`, `link`).
Boards add their own (`uam_monitor_offer_command`, below).

## When it is the right tool

Every other diagnostic (`-t`, `--watch`, `--break`, `--on`, `--history`, ...) is chosen
before the run starts. The monitor is for what you cannot choose in advance: **a moment of
a long run** (where a boot hangs, what memory and the devices hold there) and **changing a
run while it goes** (a register value tried, a breakpoint or a guard added, a snapshot
taken where you are). One run answers question after question instead of one rerun per
question:

| work | what the monitor gives |
|---|---|
| bring-up: a boot that hangs or loops after a long run-up | `stop; status; regs; history 32; bt; cpustate` on the hung run; `x`, `dev NAME` for the register it polls and the model behind it |
| bring-up: "does it get past if this register reads V?" | `mmio-rule ADDR=fixed:V; cont` on the same run; `snap save` / `snap load` between tries |
| recon on a bare board | the entry state (`until ENTRY; regs`), a stage the loader built (`dump ADDR+LEN=FILE`), the windows (`map`) |
| a console dialog before the interesting part | `send console "...\n"; expect console "PROMPT"` |
| before a fuzz campaign | `break add BEGIN; cont; wait` (the boot reaches the begin pc), `input uart0 ...` (the route delivers), `snap save` / `snap load` to try hand-made inputs from one point |
| triage of a crash | the plain run held at the crash (`--monitor-hold`), breakpoints and guards that stop into the monitor, `snap load` to go back |
| a core gdb cannot drive (6502, 8051, PIC, Z80, Xtensa, AVR32) | breakpoints, stepping, registers and memory on every ISA |
| a reproducible record of an interactive session | `--monitor-log`, replayed by `--monitor-script` |

What a whole-run trace answers (every register access in order, a summary of a run,
whether code ever runs) stays a switch. The skills say where the monitor fits their
workflows: `skills/ember-dev-build/references/monitor.md`.

## Connecting

```
uam-run ... --monitor unix:mon.sock fw.bin     # a Unix socket (the usual way)
uam-mon mon.sock                               # a prompt; or plain socat - UNIX-CONNECT:mon.sock
uam-mon mon.sock -c "stop; status; cont"       # one shot, for scripts
```

`uam-mon WHERE [-j] [-c "CMD; CMD"]...`: WHERE is `unix:PATH`, a plain `PATH`, `tcp:PORT`
or `tcp:HOST:PORT`. `-c` runs the commands in order, each after the last one's reply, and
exits: 0 if all succeeded, 1 if one failed (its `error:` on stderr), 2 if the monitor
could not be reached or went away. `-j` gives JSON replies. Without `-c` it reads commands
from stdin (a prompt on a terminal). From a script or an agent, start the run in the
background and wait for the socket:

```bash
uam-run ... --monitor unix:mon.sock --monitor-hold > console.txt 2> run.log < /dev/null &
while [ ! -S mon.sock ]; do sleep 0.1; done
uam-mon mon.sock -c "break add 0x80001234; cont; wait; regs; bt"
uam-mon mon.sock -c "quit"
```

After `cont`, `wait` holds the batch until the machine stops again (a breakpoint, a
guard, a rule, the end), so the commands after it see a stopped machine.

| Way in | What it is |
|---|---|
| `--monitor unix:PATH` | a Unix socket. File permissions decide who gets in. A stale socket file at PATH is replaced; the file is removed when the run ends. |
| `--monitor tcp:PORT` | TCP on 127.0.0.1 only, with no authentication. From another host, forward it over ssh. |
| `--monitor stdio` | stdin/stdout, one line at a time, for when the guest console is somewhere else (`--console pty`, `file:`, `unix:`, `link:`). |
| `--console stdio-raw` | **Ctrl-A m** switches the terminal between the guest and the monitor. |

`--monitor` can be given up to four times, and several clients can be connected at once.
Every client sees the events. Nothing ever waits for a client: what a socket client has
not read yet is kept for it, and a client that lets 1 MiB pile up is dropped. A line
longer than 8 KiB is refused whole.

### Guest serial on stdin/stdout

With `--console stdio-raw`, your terminal is the guest's UART. Press **Ctrl-A m** and the
terminal becomes the monitor (an `ember-mon>` prompt):

- What you type goes to the monitor, not the guest.
- The guest's output is held and written out when you switch back. Up to 1 MiB is kept;
  anything beyond that is counted and reported.
- Ctrl-A m again gives the terminal back to the guest, and so does `cont`.
- When the machine stops, or the run ends under `--monitor-hold`, the prompt comes up by
  itself.
- Ctrl-A x still quits, and Ctrl-A Ctrl-A still sends a Ctrl-A.
- The prompt edits lines with backspace, Ctrl-U (clear the line) and Ctrl-C (drop the
  line).

This works in any run whose console is `stdio-raw` on a terminal. No `--monitor` is needed.
A `--monitor unix:...` given as well is available at the same time, for a script or a
second window.

### Options

| Option | Effect |
|---|---|
| `--monitor-wait` | Stopped before the first instruction; `cont` starts it. |
| `--monitor-hold` | When the run ends (any reason), stay for inspection until `quit`. The exit status is the run's own, unless `quit N` gives one. |
| `--monitor-script FILE` | Commands to run before the first instruction, one per line. Output goes to stderr, prefixed `uam-run: monitor:`. A failing command stops the script and the run (exit 2). The machine starts afterwards, unless the script said `stop` or `--monitor-wait` is set (and then something must reach the monitor to let it go on: a `--monitor`, or the run is refused, exit 2). A line `@N COMMAND` runs when the machine reaches instruction N instead (a failure there is reported, and the run goes on). |
| `--monitor-log FILE` | Records every command that changed the machine, from any client, as `@N COMMAND` (N: the instruction count when it took effect). Given back to `--monitor-script`, with the same command line otherwise, it plays the session again: the same commands at the same instructions, so the same run. |

The monitor does not combine with fuzzing. With `--gdb`, gdb runs the machine and the
monitor is reached through gdb instead (below); `--monitor` is refused then.

### From gdb

Under `--gdb`, gdb's `monitor CMD` runs a monitor command while gdb has the machine
stopped, and shows its reply:

```
(gdb) monitor help
(gdb) monitor dev com1
(gdb) monitor snap save before
(gdb) monitor rule add pc=0x8000123c,log a0 a1
```

Run control stays gdb's: `stop`, `cont`, `step`, `until`, `run-for`, `wait`, `quit`,
`break`, `guard`, `watch`, `expect` and `tap` answer that they are not available from
there (use gdb's own `continue`, `stepi`, `break`, `watch`). On a machine of several ISAs every
stub (one per ISA and byte order) takes `monitor CMD`. After a command that changes
registers behind gdb's back (`reg`, `snap load`, `reset`), tell gdb to read them again:
`maintenance flush register-cache`.

### On a board of several machines

On a board of several machines ([`world.md`](world.md), the guide to such boards)
`--monitor SPEC` opens one monitor over the whole world, with `--monitor-wait` and
`--monitor-hold` as above (`--monitor-script` and `--monitor-log` are refused: their
`@N` lines count one machine's instructions; so is `--max-time` with it, `run-for` runs
for a time). Its clients and run control are the world's; each machine's commands, and
those its board offered, run in that machine:

- A command acting in a machine names it: `hart=MACHINE/HART`, `space=MACHINE/SPACE`
  (also as an item of a comma list, `guard add 0x80F00000+4:w,hart=a/hart0`), or a first
  argument `MACHINE/NAME` of `bricks`, `dev`, `lines`, `ports`, `irq`, `reset`, `slot`,
  `medium` (`medium a/disk0.a -`) and of
  `send`, `expect`, `tap`, `input` (`send b/console hi`: the machine's console). `event
  /STREAM ...` acts in the machine whose device took the stream. Without
  one it acts in the machine of the hart the client selected (`hart b/hart0`); with
  neither, or naming two machines or one not there, it is refused with the machines:

  ```
  regs
  error: regs: name the machine it acts in: hart=MACHINE/HART, space=MACHINE/SPACE, MACHINE/NAME, or select a hart first (hart MACHINE/HART); machines: a, b
  ```

- The world's own commands: `help`, `json`, `hart [MACHINE/HART]`, and run control.
  `status` gives the state, the machine that stopped or ended the run (`machine: b`), the
  world's time (the least of the machines', picoseconds) and a line per machine (`b
  time=120000 icount=12`, `waiting`, or `stopped REASON`) and per hart. `stop` stops the
  world between two turns (all-stop: every machine between two of its instructions, each at
  its own world time; it also ends a wait of every machine for host input). `cont`, `wait`
  and `quit [N]` are as on one machine.
- A breakpoint, guard or rule of any machine stops the world, the machines behind it
  running up to its time first; the reason names the machine (`stopped reason=b: break 1
  machine=b pc=0x80000284`), and `cont` goes on as if it had not stopped.
- `step [N] [hart=MACHINE/HART]` runs until that machine (the selected hart's) has run N
  instructions more; the other machines take their turns as in any run, those behind it
  first, so the world keeps exact time and a stepped run goes on as an unstepped one would.
  `run-for TIME` runs for TIME of world time (picoseconds). `until` is refused (`break add
  PC hart=MACHINE/HART`, then `cont`).
- `snap save NAME [FILE]`, `snap load NAME|FILE` and `snap list` take and restore the
  world's snapshot (every machine and the turns), only while the world is stopped or has
  ended; after `snap load` the world goes on from there, the run that followed the save.
- A breakpoint of a remote window's owner reached inside its catch-up (the reader's access
  bringing it up to the access's time) ends the run (`ended ... caught=yes`): the reader's
  access already happened, so `cont` and `snap save` are refused from there; `snap load`
  brings the world back.

gdb on a world takes a stub per machine (`--gdb a/1234 --gdb b/1235`), all-stop: the world
runs while every attached gdb has let it go on (`continue` or `stepi`); a breakpoint,
watchpoint or guard of any machine, or a Ctrl-C in any gdb, stops the world and every gdb
sees its machine stopped (the one concerned its own stop, the others a stop with signal 0);
`stepi` runs the world until the stepping thread's machine has run one instruction of it,
exact time kept; `detach` lets that machine go (it no longer holds the world); `kill` ends
the run for all. gdb's `monitor CMD` is not offered on a world, and `--monitor` does not
combine with `--gdb`, as on one machine.

Not offered on a world: a `turns` command (`status` gives each machine's world time, not
its grant) and Ctrl-A m on a machine's stdio console. `--monitor stdio` is taken when no
machine's console is on stdio, and refused when one is (`the console of machine b is on
stdio already`). The names `lines` and `reset` give carry their machine: `lines b/bell`
prints `b/bell:ring out 0 -> a/bell:in` (the cross wire's far end is `a`'s), `reset
hart=b/hart0` answers `hart: b/hart0`.

The monitor and gdb refuse `uam-run --threads` (the world on several host threads,
[`threads.md`](threads.md)): they stop and step the world between two turns of one thread.
Drop `--threads` to debug; the run is the same.

## Protocol

One command per line: `[#ID ]COMMAND [ARG...]`.

- **Arguments** are separated by blanks. `"double quotes"` keep blanks; write `\"` and `\\`
  inside them for a literal quote or backslash.
- **Replies:** the command's output lines, then one final line, `ok` or `error: WHY`. If the
  command had an `#ID`, the final line starts `#ID ` too, so a client can tell exactly
  where a reply ends.
- **Named results** are shown as `name: value` lines.
- **Events** are lines starting `! `. They arrive between replies, never inside one:
  - `! hello protocol=1 state=running` — when a client connects
  - `! running` — when a stopped machine goes on
  - `! stopped reason=monitor pc=0x9 icount=370118` — when the machine stops (`reason`:
    `monitor`, `step`, `until`, `run-for`, `break-N`, `guard-N`, `rule-NAME`, `snap`,
    `reset`, `start`); on a machine of several harts `hart=NAME` before `pc`
  - `! ended reason=instruction-limit-reached status=0 pc=0x9 icount=50000000` — when the
    run ends
  - `! watch id=N pc=0x... what=...` — an access to a `watch`
  - `! output chardev=console text="..."` — guest output, to a client that has `tap` on
  - `! link port=P dir=in|out kind=K key=0x.. len=N data="..."` — to a client with
    `link tap on`

  Each value is one word: spaces in it are written as `-`.
- **Names** are those of `include/uam/name.h`, the runner's own: a brick is `[MACHINE/]BRICK`
  (`com1`, `main/com1`; `/NAME` a brick of the world), a line end `[MACHINE/]BRICK:LINE`. A
  command that acts on one hart or one space takes `hart=NAME` and `space=NAME` as words of
  their own, anywhere after the command (`regs hart=hart1`, `x p:0x2000 16 space=bus`); a
  command whose argument is a comma list of its own (`guard add`, `watch add`, `rule add`,
  `mmio-rule`, `trace on`) takes them as items of that list, as uam-run's options do
  (`guard add p:0x5000+4:w,space=bus`). With one hart or one space they are never needed.
  A name that is not there is refused with what there is: `no brick "hart7" in machine
  main (harts: hart0 hart1)`.
- **The selected hart:** a command that acts on one hart and is given no `hart=` acts on the
  client's own selection, `hart NAME` (the machine's first unless it chose another); the
  memory commands reach the space that hart executes in. `break`, `until` and `history on`
  without `hart=` are on every hart.
- **Comments:** a line starting `# ` (a `#` that is not an id) is ignored.
- **JSON:** after `json on`, that client gets one JSON object per line:

```
{"id":"7","ok":true,"lines":["hart0 pc=0x9 icount=1028"],"data":{"state":"stopped","icount":"1028",...}}
{"id":"8","ok":false,"error":"unknown command 'nope' (help lists them)"}
{"event":"stopped","reason":"monitor","pc":"0x9","icount":"1028"}
```

  In `data`, every value is a string.

### Replaying a session

```
uam-run -b BOARD --monitor unix:mon.sock --monitor-log session.log fw.bin   # explore
uam-run -b BOARD --monitor-script session.log fw.bin                         # the same run again
```

What the log holds: `reg` and `write`, `load`, `snap`, `reset`, `irq`, `input`, `send`,
`event`, `slot`, `medium`, `link`, `rule`, `mmio-rule`, and a board's commands that say they change the
machine (`UAM_MONITOR_CHANGES`); before a command for another hart than the last one, a line
`hart NAME` that selects it. Run control is not in it: the instruction counts are the
timeline. A run that depends on the host clock (`--realtime`, a host network) does not
replay the same.

### When commands take effect

- **While the machine runs,** commands are read between blocks: every 1024 blocks, and
  whenever the guest idles. Commands that read or change the machine's state (registers,
  memory, `step`, `history`, `bt`, `break`, `guard`, `watch`, `rule`, `mmio-rule`) need it
  stopped and say so otherwise. `map`, `status`, `hart`, `wait`, `send`, `expect`, `tap`,
  `event`, `slot`, `medium`, `link`, `trace` (but `blocks` and `ir`) and `help` work at any time. A command sent while
  the machine runs takes effect between blocks, not at an exact instruction: `break`,
  `until` and `step` are exact.
- **What the monitor adds stops into the monitor.** A breakpoint, guard or rule added
  here stops the run into the monitor, where `cont` goes on. The ones uam-run was started
  with (`--break`, `--guard`, `--on`) still end the run, as without a monitor
  (`--monitor-hold` keeps it there for a look).
- **Memory and registers** are accessed the way a debugger does (`include/uam/debug.h`,
  which the gdb stub and `--dump-mem` use as well). A device region answers a read only
  through its side-effect-free read (`uam_device_ops.peek`); otherwise the command says
  why it could not read. A device built on a register table is readable register by
  register: a register whose read has side effects is refused by name (`physical 0x.. is
  register RBR of device region 'uart0' (16550a-uart), whose read has side effects`).
- **`stop`** replies only once the machine has actually stopped. Lines the same client
  sends after it wait until then, so `stop; status` always shows a stopped machine.
- **A machine stopped by the monitor** keeps its whole state. `cont` goes on as if nothing
  had happened. Under `--realtime`, pacing restarts from the host clock, so the pause is
  not made up for.
- **SIGINT** (or Ctrl-A x) ends the run, stopped or not. Exit codes are as usual (130 for
  SIGINT).

## Commands

| Command | What it does |
|---|---|
| `help [COMMAND]` | Lists the commands, or says what one does. |
| `status` | `state` (`running`, `stopped`, `ended`), `reason` (why it is stopped: `start`, `monitor`, `step`, `until`, `run-for`, `break N`, `guard N`, `rule NAME`, `snap`, `reset`, `debugger` under gdb; or how the run ended, with `status`), `board`, `icount`, `time` (scheduler ticks), `harts` (their names), and one line per hart: `NAME pc=0x... icount=N [waiting]`. |
| `stop` | Stops the machine at the next block boundary. The reply carries `state`, `pc` and `icount`. Before the start, it keeps the machine stopped. |
| `cont` | A stopped machine goes on. Refused once the run has ended. |
| `wait` | Replies once the machine stops (a breakpoint, a guard, a rule, another client's `stop`) or the run ends (with or without `--monitor-hold`; `state: ended` and how), with the same fields as `stop`. At once if it is not running. For scripts: `cont; wait; regs`. |
| `step [N]` | Runs N instructions (default 1) in all, across every processor, then stops. Replies once it has stopped (`reason: step`). Needs the machine stopped; not in a script. |
| `until PC [hart=NAME]` | Runs until a hart (that one, with `hart=`) reaches PC again (where one stands now does not count), then stops (`reason: until`). An ARM Thumb address can be given with or without bit 0. On a machine of harts of several ISAs, PC is read as the ISA of the `hart=` hart (else the selected one) reads it and each hart is watched with its own ISA's pc bits. |
| `until WAIT` | Runs until a wait passes, then stops (`reason: until`). WAIT is a wait of the scripted input file ([`record.md`](record.md#waiting-for-the-guest)): `wait TIME`, `at TIME`, `frame N`, `wait N frames` (frames the board declares), `on WHERE[,if COND][,count=N]`, `poll TIME COND`. `until on write=p:0x10000000,if value==10,count=2`, `until poll 500 [main]:4!=0`. A time or a frame past stops at once. An `on` without an end runs until something else stops the machine. With `event` between them these make a session that is the same every time. |
| `run-for TICKS` | Runs for TICKS of virtual time (scheduler ticks, as `status` shows `time`), then stops (`reason: run-for`). A `--max-ticks` limit still ends the run. |
| `hart [NAME]` | Selects the hart (by name, `[MACHINE/]NAME`) that the commands acting on one hart look at when they are given no `hart=`, for this client (the machine's first unless chosen): `regs`, `reg`, `cpustate`, `history`, `bt`, the memory commands (which reach the space it executes in), the pc `reset` replies with. Shows the selection (`hart`) and the machine's harts (`harts`). `cpu` is not a command: a hart is named. |
| `regs [hart=NAME]` | Every register in the ISA's debugger view, as `name: 0x...`, padded to the register's width. In JSON, the members of `data`. |
| `reg NAME [VALUE] [hart=NAME]` | One register by its debugger name (`a0`, `r3`, `rax`, `pc`), of the hart's ISA. With VALUE, it is set first. Registers wider than 64 bits can be read but not set. An unknown name lists the hart's registers. |
| `x [p:]ADDR [LEN] [w1\|w2\|w4\|w8] [hart=NAME] [space=NAME]` | Shows LEN bytes (64 by default, at most 64 KiB) as bytes with text, or as 2-, 4- or 8-byte words in the hart's byte order. ADDR is virtual, as the hart maps it; `p:` makes it physical. With `space=` the bytes are that space's, a virtual address translated through `hart=`, else the first hart that executes there (a space no hart executes in takes physical addresses only, words in the selected hart's byte order). A read that stops early shows what it got, with `short: WHY`. |
| `write [p:]ADDR w1\|w2\|w4\|w8 VALUE... [hart=NAME] [space=NAME]` | Writes the values one after another, in the hart's byte order. |
| `load [p:]ADDR FILE [hart=NAME] [space=NAME]` | Writes a file's bytes (at most 64 MiB) to memory. |
| `dump [p:]ADDR+LEN[=FILE] [hart=NAME] [space=NAME]` | Memory as `--dump-mem` takes it: shown (at most 64 KiB), or the raw bytes written to FILE. |
| `map [space=NAME]` | The address spaces: every region with its range, kind (ram, rom, mmio, romd, alias), priority and name; on a machine of more than one space (a hart's register spaces count) each space's map follows a line `space NAME:`. With `space=`, that space's alone. Works while the machine runs. |
| `history [N] [hart=NAME]` | The last N events (all kept, by default) of the hart: blocks, exceptions, interrupts. Needs a history: `--history N`, or `history on`. |
| `history on [N] [hart=NAME] \| off \| clear` | Keep the last N events per hart (64 by default), on every hart or on the `hart=` one; keep none, or forget what is kept. |
| `bt [hart=NAME]` | The hart's call chain, innermost first, named from an ELF image's symbols as `--backtrace` names them. Needs `--backtrace`. |
| `break add PC [hart=NAME] \| del ID\|all \| list` | Breakpoints: the run stops into the monitor when a hart (that one, with `hart=`) reaches PC (`reason: break ID`; PC read as for `until`), and `cont` goes on from there. One breakpoint per PC. `list` shows each with its hart and its hits (`1 pc=0x80020020 hart=hart1 hits=0`). |
| `guard add SPEC[,space=NAME] \| del ID\|all \| list` | Guards as `--guard` takes them (`[p:]ADDR[-BEFORE][+AFTER][:r\|w\|rw][,stop\|,fault\|,log][,name=NAME][,space=NAME]`), in the monitor's guard set of that space (`monitor-guards` on the machine's first, `monitor-guards-SPACE` on another). A hit stops the run into the monitor at the access, before it happens (`reason: guard ID`). `cont` lets that one access happen: the guard is lifted for one instruction, then it is back. (With several processors that one instruction is the machine's next; if another processor's slice comes first, the guard stops once more at the same access, and `cont` again goes on.) An action in SPEC decides: `,log` makes it report like a watch. |
| `watch add SPEC[,space=NAME] \| del ID\|all \| list` | Watches as `--watch` takes them: every access is an event, `! watch id=ID pc=0x... what=...`, and the run goes on (`,stop` in SPEC makes it stop like a guard). |
| `rule add TEXT \| load FILE \| list \| on ID \| off ID \| del ID` | Rules as `--on` and `--on-file` take them (`include/uam/rules.h`: `hart=NAME`, `space=NAME` among their items), with the image's symbols. A rule's `stop` stops the run into the monitor (`reason: rule NAME`). `list` shows each rule's id, name, whether it is on, and its counts. A deleted rule keeps its id. `off` and `del` also drop the stores of a `delay=` rule still on their way. Rules with `count=` or `delay=` become part of the snapshot state (as `rules-monitor`). |
| `trace [on LIST[,hart=NAME][,space=NAME] \| off LIST \| file PATH\|-]` | The `-t` traces (LIST as `-t` takes it; `off all` turns every one off): on, off, and where they go (`-` is stderr). Without arguments, which are on (and `hart`, `space` when one is chosen). `hart=` puts the executor traces (`blocks`, `ir`, `exc`) on that hart alone, `space=` the MMIO and DMA traces on that space alone; without them they stay where `-t` or an earlier `trace on` put them. `blocks` and `ir` change how code is translated and need the machine stopped; `link` can only be set when the run starts. |
| `mmio-rule RULE[,space=NAME]` | Answers an unmodelled register, as `--mmio-rule` does, from now on (above every `--mmio-rule`, below every real device): the rule is placed on the address space `space=` names, else the one the selected hart executes in, as the instrument `mon-rule<N>-0x<ADDR>` (the `rule` field), a region of the map but no device. Not `input`. |
| `snap save NAME [FILE]` | Keeps the machine as it is now, in memory as NAME (and in FILE, as `--save-snapshot` writes it). |
| `snap load NAME\|FILE` | Puts the machine back to snapshot NAME, or to the snapshot in FILE (`--save-snapshot`'s files). It is stopped there (`reason: snap`); `cont` goes on. This also works after the run has ended under `--monitor-hold`: the run comes back. A snapshot no longer fits once an `mmio-rule` or a rule with `count=` or `delay=` was added after it, or when it is of another machine (another brick list); the reply says why, as the snapshot code logged it (`snap: 'a' does not fit the machine: brick 4 is ...`, `snap: cannot load F: the file is from an older ember ...`). |
| `snap list \| write NAME FILE \| read NAME FILE \| drop NAME` | The snapshots kept (pc, icount, time, pages), one written to a file, one read from a file (not restored), one forgotten. |
| `reset [system\|cpu\|[MACHINE/]DOMAIN] [hart=NAME]` | Resets the machine (devices and harts; RAM stays), or every hart only, or what a reset domain holds (its devices and harts, its nested domains' too; `bricks` lists the domains), as a reset the guest asks for would: the reset hooks first (`uam_machine_perform_reset`). Stopped there (`reason: reset`), also after the end of the run. Replies `hart` and its `pc`: the `hart=` hart's, else the selected one's. A brick that is not a reset domain is refused. |
| `bricks [[MACHINE/]BRICK\|/NAME]` | With a name, that brick's line alone (an instrument's, a backend's too). Without: every brick of the machine in the order placed, one line each: its kind (`hart`, `space`, `clock`, `device`), its type and its name (`hart x86-64 hart0`, `space bus bus`, `clock instruction-clock clock describe`, `device 16550a-uart com1 ...`). A device also shows the regions mapped to it in every space, and whether it can be read without side effects (`peek`), whether it names its registers (`regs`: a register table, `uam/regs.h`); any brick, whether it can describe itself (`describe`). A reset domain shows what it is put under and its own members, in the order placed (`machine reset-domain sub under=blk members=dma1,uart2 describe`; `under=machine`: none). Then the machine's instruments, in the order placed, one line each: `instrument`, its type and name, what it is placed on (`on=hart1`, `on=bus`, or `on=machine` for the whole machine) and whether it alters the guest (`altering`, which a snapshot's brick list names) or only observes (`observing`): `instrument mmio-rule mon-rule0-0x90000000 on=bus altering`, `instrument trace trace on=machine observing` (`trace on exc`). An MMIO rule is such an instrument (`map` shows its region). Then the world's backends, in the order opened, one line each: `backend`, its type, its path (`/name`: a brick of the world, of no machine), for a stream whether it is live now (its input comes from the host as the guest runs, and it is not held: `live=yes`), for a store its mode (`mode=read-only`, `volatile`, `persistent`), and the device that took it (`by=main/com1`; `by=none`): `backend chardev-stdio /console live=no by=main/com1`, `backend netdev-tap /wan live=yes by=main/nic0`, `backend blockdev-file /disk mode=volatile by=main/ahci`. uam-run names its console `/console` and each `--nic PORT=` `/PORT`; the chardev commands below name the console `console`. |
| `dev [MACHINE/]NAME` | One device: its type, its regions (each with ` in SPACE` on a machine of more than one space), and what it says of its state (its brick type's `describe`), then, for a device that names its registers (`regs`), every register at its offset with its value read without side effects and its fields (`+0x005 LSR = 0x60  DR=0x0 THRE=0x1 TEMT=0x1`; a register it cannot read so says: `(write-only)`, `(read has side effects)`, `(not shown)`; an overlay not selected now ends `(inactive)`; an array shows its first 256 instances; a table device's default description is this listing, shown once); with neither, its registers as it shows them without side effects (read through its space's peek path, as a tool's access). NAME is the device's name (`bricks` lists them), alone or after the machine's name (`main/com1`; a machine is `main` unless its board names it). A brick of another machine than the monitor's is refused. |
| `heap [ADDR]` | The board's guarded heaps (`include/uam/heap.h`): arena and counts. With ADDR, the block it lies in, live or freed, and where it was allocated and freed. |
| `lines [[MACHINE/]BRICK]` | The line ends (`include/uam/wire.h`) of one brick, or of every brick of the machine in the order placed: one line each, `PATH in\|out LEVEL`, then what it is wired to by path (`-> a:x, b:y` from an output, in the order the wires were drawn; `<- c:z` into an input), and `(held by irq)` on an input `irq` holds high. An input's level is the OR of the outputs wired to it and of what `irq` holds. `hart0:mti in 1 <- clint:mtip0`, `isa0:out out 0 -> pic:in0, gsi2:in`, `com1:irq out 0 -> isa4:in`. A brick without ends: `(NAME has no line ends)`. |
| `ports [[MACHINE/]BRICK]` | The port ends (`include/uam/port.h`) of one brick, or of every brick of the machine in the order placed: one line each, `PATH need\|offer TYPE`, `required` on a needing end sealing cannot leave open, then what it is joined to by path (`-> a:x` from a needing end; `<- b:y, c:z` into an offering end, in the order the joins were drawn), or `(open)`. `hart0:inta need irq-ack -> ctc:inta`, `ctc:reti offer notify <- hart0:reti`. A brick without ports: `(NAME has no port ends)`. |
| `irq [[MACHINE/]BRICK:LINE 0\|1]` | The monitor's own driver on an input end, by path (`irq hart0:mei 1`, `irq pic:in4 1`): ORed with the wires drawn to it. `1` holds the input high whatever its wires do (they go on, and `lines` shows their levels; the input's sink sees no change while it is held); `0` hands it back to them (the sink sees the wires' level, if that differs). Replies `line`, `held`, `level` (the input's level now). Refused: an output (its brick drives it), an input that takes many wires (a wired-OR's `in`, `reset:system`), a path that names no end. A snapshot restore lets go of every held input without a call (the sinks hold what the snapshot saved); a system reset hands them back first, as `irq PATH 0`. A board's own sink that calls an input directly is no wire, and is not ORed. Without arguments, the inputs held. |
| `cpustate [hart=NAME]` | The hart's whole state as the ISA dumps it (`-d`): system and control registers too. |
| `send CHARDEV TEXT` | Types TEXT into a console as if on its host end (uam-run's console is `console`, whatever its backend: stdio, a socket, a link port), stamped with the machine's time now (`uam_stream_input`). What the guest has not taken yet is in the next snapshot. TEXT takes `\n`, `\r`, `\t`, `\0`, `\xHH`, `"quotes"` for blanks; or `hex:BYTES`. At most 4 KiB. Works while the machine runs. |
| `expect CHARDEV PATTERN [SECONDS]` | Replies once the guest has written PATTERN (escapes as for `send`) to the console. What it wrote since this client last matched (or connected; the last 64 KiB) counts, so `send` then `expect` sees the answer even when it came first. A match is used up: the next `expect` looks after it. SECONDS (host time) bounds the wait: `error: expect: timed out`. It fails when the run ends first. Not in a script. |
| `tap CHARDEV on\|off` | The guest's output on a console, as events to this client only: `! output chardev=console text="..."` (C escapes; a line at a time, or what has come by the next host poll). |
| `input [NAME DATA]` | Hands DATA (as for `send`) to one of the board's named inputs (a UART's receive FIFO, a DMA buffer: `uam_machine_add_input`), as the fuzz harness does. Without arguments, the names. Needs the machine stopped. |
| `event [/STREAM] [LINE...]` | Keys, buttons and pointer motion into an input stream (`uam/input.h`; `uam-run --input tool` opens one, `/input`). Each LINE is one event line of the scripted input file, quoted where it has blanks (`event "press enter" "move 3 -1"`; `device N` holds for the lines after it), and all of them are one entry. It comes in at the next tick of the machine's clock, after everything else due there, and the reply gives that `tick`; `tick: later` when it is not known yet (a machine asleep in a world of several is woken first; the stream's queue is full). Works while the machine runs. Without `/STREAM`, the machine's only input stream; without a LINE, the machine's input streams, with how many events have not come in. A script's stream takes it too, but not under `--record`. Recorded, it is logged; during a `--replay` it ends the replay as diverged and enters ([`record.md`](record.md)). While a client may enter something, a machine asleep with nothing to wake it is waited for, not ended as a deadlock. |
| `slot [[MACHINE/]NAME [OCCUPANT\|-]]` | The machine's slots (`uam/slot.h`), one line each: `slot0 in=card occupants=card,card2`, then `request=NAME@TICK` while a change the run asked for stands and `asked=NAME@TICK` while one from outside has not entered (`-`: nothing in, or take out). With NAME, that slot. With OCCUPANT, that device is put in, what is in taken out first; with `-` what is in is taken out. The change is input, as a key typed: it is made at the next tick of the machine's clock, after everything else due there, and the reply gives that `tick`; while the machine runs or is stopped (then once it goes on). A second one before the tick replaces the first. A machine asleep in a world of several is woken for it (`tick: wake`, and `asked=NAME@wake`): it is made the tick after the time the world wakes it at. Under `--record` it is logged; during a `--replay` it ends the replay as diverged and is made ([`record.md`](record.md)). |
| `medium [[MACHINE/]DEVICE.DRIVE [STORE\|-]]` | The machine's drives (`uam/media.h`), one line each: `disk0.a in=red media=red,blue waiting=0` (`waiting`: the device's requests under way), then `request=NAME@TICK` and `asked=NAME@TICK` as for `slot`. With STORE, a medium the drive declares, by its store's name: that is put in, what is in taken out first; with `-` what is in is taken out. Requests still waiting fail then. It is input, as a change of a slot, with the same rules: the tick in the reply, a second one before it, a machine asleep, `--record` and `--replay`. |
| `link [status]` | The link nodes (`--link`): connected or not, and each port's bus, whether it is up, messages sent, received, dropped and late, and those waiting for the device. |
| `link inject PORT DATA` | Hands the port a DATA message (as for `send`) now, as if it had come from the hub. |
| `link tap on\|off` | Every message of every port as an event to this client: `! link port=p0 dir=in\|out kind=0 key=0x0 len=N data="..."` (the first 256 bytes). Not with `-t link`, which has the links' tap. |
| `quit [STATUS]` | Ends the run. uam-run exits with STATUS (0-123). Without STATUS: 0, or after the end of the run under `--monitor-hold`, the run's own status. |
| `json on\|off` | JSON replies and events for this client. |

## A device's description

A device model can say what state it is in for `dev NAME`: the `describe` op of its brick
type (`uam_device_ops.brick.describe`, `uam/brick.h`) is called with a function to call once
per line of text (no newline). It must change nothing. The 16550 UART has one:

```c
static void uart_describe(uam_brick *brick, void (*line)(void *ctx, const char *text),
                          void *ctx)
{
    const uart *u = to_uart(uam_device_of(brick));
    char t[160];
    snprintf(t, sizeof(t), "ier=0x%02x lcr=0x%02x ...", ...);
    line(ctx, t);
}
```

A device built on a register table (`uam/regs.h`) needs none: `uam_regs_describe` lists its
registers, and its `regs` op gives every tool their names (`--trace mmio`'s `reg=NAME`, a
debugger's refusal). A device that serves its accesses by hand can still name its registers:
its own `regs` op gives a names-only table (`UAM_REGS_DESCRIBE`), and `dev` lists them after
its own description, with the values its `peek` gives (`(not shown)` without one).

## A board's own commands

```c
static void press(uam_monitor_call *c, void *ctx)
{
    my_board *b = ctx;
    if (uam_monitor_argc(c) != 2) {
        uam_monitor_fail(c, "press: which button?");
        return;
    }
    ...
    uam_monitor_field(c, "button", "%s", uam_monitor_arg(c, 1));
}

/* in the board's build(), before any monitor exists */
uam_monitor_offer_command(m, "press", "BUTTON", "press and release a button",
                          UAM_MONITOR_STOPPED_ONLY | UAM_MONITOR_CHANGES, press, b);
```

Every monitor created over that machine then has the command (the example board's
`ext-id [scratch VALUE]`, `examples/external-board/emulation/ext_board.c`). A program that
holds the monitor itself adds commands with `uam_monitor_add_command(mon, ...)`, the same
arguments without the machine (uam-run adds `trace` and `mmio-rule` that way).

- `UAM_MONITOR_STOPPED_ONLY` refuses a command while the machine runs.
- `UAM_MONITOR_CHANGES` says it changes the machine: `--monitor-log` records it.
- `UAM_MONITOR_SERVE_ONLY` says it needs the monitor to run the machine: it is refused
  from gdb.
- `uam_monitor_rest(c, i)` gives the line from argument `i` on, as typed (for text with its
  own syntax).
- `uam_monitor_where(c, allow, &where)` takes `hart=` and `space=` off the arguments and
  resolves them (`UAM_SEL_HART`, `UAM_SEL_SPACE`; with `UAM_MONITOR_SEL_OWN` the client's
  hart stands in when neither is given); `uam_monitor_hart(c)` is the client's hart.
- A name that is already taken is replaced.
- ember names no device here: a board developer decides what a board's commands do.
