# Diagnostics: ember's logs, traces and probes, and how to use them for bring-up

Ember tells you what the firmware wants from the hardware, if you ask the right question.
This page lists every logging and tracing mechanism the runner has (`uam-run`, and every
board runner built on `uam_run_main`, so `run.sh` takes all of them), what each line means,
and which one answers which bring-up question. `iteration-loop.md` says *when* in the loop
to use them; this page says *which* and *how*. All of these are chosen before a run starts;
to stop a run that is already going, look at it and change it without restarting, use the
monitor (`monitor.md`).

## Ground rules

- **Everything diagnostic goes to stderr; the guest console goes to stdout.** Keep them
  apart (`> build/console.txt 2> build/emu.log`). `--trace-file FILE` moves the traces
  (and `--watch`, `--history`) out of stderr into FILE, so a big trace never buries the
  log lines and the stop line that `log_summary.py` reads.
- **Off unless asked.** A plain run prints only the catch-all logs below and the stop line.
  Every trace and probe is a switch; turn on the one or two that answer the current
  question. `-t all` on a long boot produces gigabytes.
- **The icount is the common clock.** Runs are deterministic, and every trace line carries
  the instruction count at which it happened (`icount=N`), plus `hart=NAME` on a hart
  other than the machine's first. `--log-stamp` prefixes the log lines too (`@N [warn] ...`,
  `@N:hart1 [warn] ...` on another hart). So lines from
  different traces sort into one timeline, and any icount you read can be fed back:
  `-n N -d` stops exactly there, `--trace-after N` starts tracing there, and the run after
  your next edit reaches the same icount until your change takes effect.
- **Interpreter and `--jit` print the same traces.** If they differ, that is an ember bug:
  stop and report it. `--trace blocks` and `--history` make the JIT run block by block
  (no chaining), so they cost speed; the other traces do not change how code runs.
- **Narrow before you widen:** a range (`--trace-mmio-range LO:HI`, `--trace-range LO:HI`),
  a start (`--trace-after N`, or `+N` from the run's start), a summary instead of a stream
  (`mmio-summary`), a bounded run (`-n`).

## Who touches this address? (look here first)

"What reads or writes address X, or anything in a range" is one switch, and which one
depends on what kind of address X is. All of them name the pc and the icount of each access.

| X is | you want | use |
|---|---|---|
| a device register, a block of them, an x86 I/O port (`0x10000000000 + port`) | every access in order, with values | `-t mmio --trace-mmio-range LO:HI` |
| the same | one line per register: counts, the value reads return, the first pc | `-t mmio-summary --trace-mmio-range LO:HI` (without the range: every register of the run) |
| RAM, ROM or flash data (a variable, a buffer, a table, a flash partition), or a register when you want one tool for both | every read and write by the processors | `--watch [p:]ADDR+LEN` (`:r` reads only, `:w` writes only) |
| the same | to stop at the first one, before it happens, with the state intact | `--guard [p:]ADDR+LEN[:r\|w]` (exit 129), then `-d`, `--history N`, `--backtrace` |
| memory a device fills or reads by itself (a DMA ring, a receive buffer) | what the device moved, and for which instruction | `-t dma` (`--watch` does not see DMA) |
| code | every arrival, with registers | `--log-pc ADDR[,REG...]`; `--break ADDR -d` to stop there; `-t blocks --trace-range LO:HI` for a region |
| an address nothing decodes | the first access, stopped before it happens | `--unknown-mmio stop` (exit 131); `zero` logs each first access and goes on |
| a system register (CSR, CP0, CP15, SPR, MSR) | who reads or writes it, and what | `-t sysreg` (first of each) or `-t sysreg-all` |
| a message to or from another emulation (`--link`) | every one a port sends or hands to its device, with its time and the guest pc | `-t link` on each emulation; `uam-link-hub --log` for what the hub routed and refused |
| a part on an I2C or SPI bus | every transaction, and which position answered | `-t i2c`, `-t spi` (`slots-buses-media.md`); `nack nobody`: no part has that address |

What `--watch` and `--guard` cover: data accesses of the processors, on any kind of
region (RAM, ROM, a ROM device, a device's registers). They do not see instruction
fetches (use `--log-pc` or `-t blocks`), DMA by a device (`-t dma`), or gdb and
`--dump-mem` reads. A virtual ADDR is translated once, as the first hart of its space
(`,space=NAME`; processor 0 by default) maps data when the
run starts; give `p:ADDR` for a physical address, and always for one the firmware maps
later. The watch sits on that bus address: the same memory seen through another window
(a flash mirror, an alias) is another address and needs its own.

## Do not take the hard route

Each of these has been done the slow way. The switch on the right already exists.

| instead of | use |
|---|---|
| adding prints to a device model to see how the firmware drives it | `-t mmio --trace-mmio-range` on its window |
| writing a logging stub device to find out which registers a block has | a catch-all `unimp` window (the board template has them) and `-t mmio-summary` |
| single-stepping in gdb to find how the run reached a fault or a loop | `--history N` at the stop; `--backtrace` for the call chain |
| bisecting with `-n` to find when a variable goes wrong | `--guard ADDR+LEN:w` (stops before the first write) or `--watch` (logs every one) |
| a gdb script that prints registers at a function | `--log-pc ADDR,REG,...` |
| reading the decompiler to guess whether a function ever runs | `--log-pc ADDR`, or `-t blocks --trace-range` over it |
| rebuilding the board to try a register value | `--mmio-rule ADDR=fixed:V` |
| re-running a long boot for every experiment | `--snapshot-at PC --save-snapshot F`, then `--load-snapshot F` |
| restarting a long run for each look at the state it is stuck in | `--monitor unix:S --monitor-hold`, then `uam-mon S -c "stop; status; regs; history 32; bt"` on the same run (`monitor.md`) |
| a rebuild or a rerun per register value tried on a stuck boot | the monitor's `mmio-rule ADDR=fixed:V; cont` on the live run (`snap save` first, `snap load` between tries) |
| giving up on breakpoints where gdb cannot drive the core (6502, 8051, PIC, Z80, Xtensa, AVR32) | the monitor's `break add`, `step`, `regs`, `x` work on every ISA |
| guessing which interrupt is missing from the firmware's tables | `-t irq,exc`: which lines rose, what is pending and enabled at the stop |
| capturing a guest's network traffic with host tools | `--nic PORT=SPEC,pcap=FILE` |
| patching ember to print something | section 7: the board can log, hook a pc and watch the bus itself |

## 1. Always on: the catch-all logs and the stop line

These come from the board's fallbacks and need no switch. Each first access names the
instruction that made it (`pc=0x.. icount=N`): decompile that pc.

| line | from | tells you |
|---|---|---|
| `[warn] unimp: WIN+0xOFF (0xPHYS): first read\|write of S bytes[: 0xV] pc=.. icount=N` | a catch-all `unimp` window over a RECON MMIO range | the first touch of each unmodelled register, in time order: the next device to write, and which register first |
| `[warn] unimp: WIN: N accesses to K unimplemented offsets; hottest:` then `[warn] unimp:   WIN+0xOFF: R reads, W writes (last 0xV)` | the same, at exit | the hottest offsets: a read offset with millions of reads is a status bit polled in a loop |
| `[warn] unknown-mmio: first read\|write of S bytes at 0xADDR ... pc=.. icount=N` | `--unknown-mmio zero` / `echo` (run.sh's default is `zero`) | an address no window covers: a window RECON missed, or a garbage pointer from a wrong base |
| `[info] mmio-stub: RULE (POLICY): first read ...` (needs `-v`) and a per-rule summary | `--mmio-rule` | your hypothesis registers being used |
| `[warn] master-abort: first read ...` | the PC board's unclaimed-address device | an x86 address or I/O port nothing decodes (`pc-platform.md`) |
| `[error] ISA: pc=..: load from nothing at 0x..: core halted` | AVR, 8-bit PIC, 8051, 6502, Z80 | these cores have no bus error: the hart stopped on an access nothing answers |
| `x86: triple fault ...`, `x86: ... hart shut down` | the x86 core | the processor shut down; the *first* exception before it is the blocker |
| `[warn] chardev: console input: N byte(s) never sent, waiting for '...'` | scripted console input | the prompt never came |
| `[error] snapshot: ...`, `[error] abi: ...` | snapshots, the library check | a device without save/restore; a board built against other headers |
| `RUNNER: REASON (status S) at pc=0x.. after N instructions` | the runner, when the run stops (only what was asked to print at the stop follows it: `history:`, `backtrace:`, the trace summaries, `--dump-mem`, `stats:`) | how the run ended: the exit code table in SKILL.md / `iteration-loop.md`. With several harts the pc is that of the hart that ended it, named at the line's end when it is not the first (`... instructions (hart1)`); a limit or a deadlock is no one hart's and gives the first's |
| `stats: ...` | `-s` / `--stats` (run.sh passes it) | instructions, exceptions, interrupts, idle ticks vs instructions (a hart that mostly idled), time; the last line, `stats: helper calls=N NAME=n ...`, the C helpers the guest ran most (on x86, PowerPC, MIPS and Xtensa scalar float is not among them: it runs as the IR's F ops) |
| `[error] fit: main/hart0 (ISA) and pass NAME: profile F not known` | sealing, or placing a pass | an IR pass of your board on an x86, MIPS, PowerPC or Xtensa hart does not declare the float ops those lifters emit: set `.profiles = UAM_PROFILE_F` in its `uam_pass` if it handles or ignores them (docs/uam-isa.md 7.8). `profile V`: the same for the vector op of a PowerPC hart that can have the vector facility (every 64-bit one, `ppc32v`): add `| UAM_PROFILE_V` (7.9) |

## 2. Traces (`-t KIND[,KIND...]`, repeatable)

| kind | each event | at the stop | answers |
|---|---|---|---|
| `mmio` | `mmio: r\|w SIZE 0xADDR DEV+0xOFF = 0xVAL pc=.. icount=N` for every access a device serves (MMIO, a ROM device in device mode, unmapped addresses, x86 ports at `0x10000000000 + port`); `(fault)` when it failed; ` reg=NAME` after that for a device that names its registers (a register table: the register at that offset after the access; absent for any other device); `space=NAME` before `pc=` on a machine of more than one address space (a hart's register spaces count: an x86 board's MSR devices show as `space=hart0.msr`); ` cycle=N` at the end on a bus-timed hart (`bus-timing.md`): the cycle the access was made at | the per-register summary (next row) | the register protocol a driver speaks: order, values, which pc |
| `mmio-summary` | nothing | `mmio:   0xADDR DEV+0xOFF: R reads (always\|last 0xV), W writes (last 0xV), first pc=..` (and `space=NAME` as above; ` reg=NAME` at the end for a device that names its registers, `reg=R/W` when the read and write registers differ) for every register touched, sorted by space and address, then `mmio: most accessed: ...` | the register map the firmware uses (cheap even on a long boot); the register a stalled run polls ("always" on a hot register is the value it keeps getting) |
| `exc` | `exc: kind=K (NAME) pc=.. cause=.. tval=.. icount=N`; `irq: entered handler at 0xH from pc=0xF lines=0xL icount=N`; `reset: system\|cpu icount=N` | `exc:   NAME cause=.. pc=..: N times, last tval=.., first icount=..` per (kind, cause, pc); `irq:   0xH: N times, last lines=..` per handler | where control went; an exception storm in one line; which interrupts the firmware actually takes and how often |
| `call` | `call: CLASS number=N pc=.. answered by NAME\|declined\|not offered icount=N` for every call instruction (system call, breakpoint, conditional trap that fired) | | which of the guest's calls the board still has to answer (`board-skeleton.md`, "Answering the guest's system calls"). An answered one is no exception and is not in `exc`; not part of `all` |
| `irq` | `irq-in: OUT -> IN = 0\|1 icount=N (HART at pc=..)` for every change a wire carries, both ends by path (`uart0:irq -> plic:in10`, `plic:ctx0 -> hart0:mei`); `irq-in: hart0:mei = 0\|1 ...` for a change of a hart's input that no wire made (a board's own sink, the monitor's `irq`) | each input's rises and falls and its level (`irq-in: plic:in10: 1 rises, 1 falls, level 0 at the stop`); `irq-in: at the stop hart0 has an interrupt pending and enabled ...` | did the device raise its line, did it reach the interrupt controller and the hart, is it masked |
| `sysreg` | `sysreg: first read 0xID = 0xV pc=.. icount=N`, `sysreg: first write 0xID <- 0xV pc=..` (the first of each register, and every access that faults: the guest then takes an exception) | `sysreg:   0xID: R reads, W writes, first at pc=..` | which core and implementation registers the firmware relies on (ids as `uam/isa/<arch>.h` numbers them): CPU identity, caches, MMU, timers |
| `sysreg-all` | every system register access | as `sysreg` | a register whose value sequence matters |
| `console` | `console: icount=N pc=.. "text"` per line the guest prints | | where in the run a message was printed: aim `--trace-after`, `-n N -d` and `--snapshot-at` at a console line |
| `dma` | `dma: r\|w LEN 0xADDR REGION+0xOFF by DEVICE pc=.. icount=N` for every DMA transfer a device makes (DEVICE: the one that made it); `(fault)` when no RAM is there; `space=NAME` as for `mmio` | | descriptor rings and buffers of network, storage and DMA engines: what the device reads and writes, and whether the addresses the driver gave it are sane |
| `blocks` | `blk 0xPC icount=N` per block executed (narrow it: `--trace-range LO:HI`, `--trace-after N`) | | control flow through a region |
| `ir` | the IR of each translated block | | ember lifter questions (reports, not bring-up) |
| `link` | `link PORT tx\|rx time=T key=0xK flags=0xF kind=N len=L data=HEX.. [at=T] pc=.. icount=N` for every message a `--link` port sends (`tx`) or hands to its device (`rx`; `at`: this emulation's time then). Times are in the hub's unit, picoseconds by default | | what two emulations said to each other, and when (`links.md`) |
| `slot` | `slot: SLOT: OUT out, IN in at tick T icount=N (HART at pc=..)` for every change of what is in a slot (a drive's medium has no line) | | was the card there when the driver looked (`slots-buses-media.md`) |
| `i2c` | `i2c: BUS: start 0xADDR read\|write: ack tN` (or `nack nobody`), `write 0xB: ack tN`, `read 0xB, more\|last: tN`, `stop: tN`, each `at tick T icount=N (HART at pc=..)` | | which parts a driver looks for, at which addresses, and what it reads from them |
| `spi` | `spi: BUS: selectN up\|down: tN`, `0xOUT out, 0xIN in, B bits, mode M: tN`, each `at tick T ...` | | the commands a driver sends to a flash or converter; words sent with no select up |
| `all` | `exc,mmio,sysreg,irq,console,dma,link,slot,i2c,spi` | | a first look at a *short* run |

An unknown name is an error (exit 2) and lists the valid ones. `--trace-after N` holds
back every trace but `ir` until icount N, and the summaries and sysreg's "first" count
from there. `--trace-mmio-range LO:HI` limits `mmio` and its summary to physical
addresses in [LO, HI); given without either, it turns the `mmio` trace on.

## 3. Probes

| probe | does | use it for |
|---|---|---|
| `--unknown-mmio stop` | the first access to an address nothing decodes does not happen; the run stops at that instruction (exit 131) with `RUNNER: unmapped read\|write of S bytes at 0xADDR by HART pc 0x.. (icount N)` (HART: the hart's name, `hart0`) | the fastest bring-up loop on a new board: each run stops exactly at the next unmodelled register, with `-d`, `--dump-mem` and `--save-snapshot` capturing the machine *before* the access |
| `--unknown-mmio zero` / `echo` / `fault` | answer unmapped accesses with 0 / the last value written / a bus fault for the guest | `zero`: survey all unmodelled addresses in one run; `fault`: hardware-faithful (and what fuzzing uses) |
| `--history N` | keeps each processor's last N events (blocks entered, exceptions taken, interrupt handlers entered) and prints them at the stop: `history: HART: the last K events ...` (the hart's name, `hart0`) then `history:   blk\|exc\|irq ...` | "how did it get here": the path into a fault loop, a deadlock, a guard or unmapped stop, a breakpoint, or simply the stop at `-n`. Far cheaper than `--trace blocks` |
| `--backtrace` | tracks calls and returns and prints the calls each processor is inside at the stop, innermost first, named from the ELF's symbols: `backtrace: #0 0x.. <parse+0x1c> called, returns to 0x.. <rx_task+0x40>` (`interrupted at` for an interrupt or exception taken on the way) | "who called this": the call chain into a crash, a guard stop, a breakpoint. A best-effort history (tasks are not told apart; a function left without returning stays until an older frame's return drops it). A snapshot taken with it is loaded with it |
| `--log-pc ADDR[,REG...]` | `RUNNER: pc 0xADDR reached (hit H, icount N) a0=0x.. ra=0x..` at each arrival | a function's calls and arguments; a loop's iteration count. Register names as the ISA's gdb description has them (`a0`, `ra` on RISC-V; `r4`, `r31` on MIPS, not `a0`, `ra`; `r0`, `lr` on ARM; `rdi` on x86-64; `r3` on PowerPC); an unknown name lists them. (Board code is the other namespace: `board_entry_regs` and an HLE hook's `reg()` use the ISA module's own register table, where MIPS has `a0`, `v0`, `ra`.) |
| `--break ADDR` (+ `-d`) | stop when ADDR is reached (exit 127) and dump the processors. ADDR must be the first byte of an instruction: a breakpoint inside one never fires (Thumb, RVC, MIPS16e, x86: take the address from the disassembly). One on a MIPS delay slot, after AVR `SEI`, an 8051 `IE`/`IP` write or a Z80 prefix ends the run with an error naming the address to use instead (exit 126) | the state at a point of interest |
| `--on 'WHERE[,hart=NAME][,space=NAME][,if COND][,count=N][,delay=N][,name=NAME],ACTION...'` (`--on-file FILE`: one per line) | WHERE: `pc=ADDR` (each arrival, before the instruction) or `write=`/`read=`/`access=[p:]ADDR[,len=N]` (after each instruction that touches those bytes). When COND is not 0: `set DST=EXPR` (a register, or memory `[ADDR]`), `log [EXPR...]` (`rule NAME: HART pc 0x.. [write S at 0x.. value 0x..] a0=0x.. [sp+8]:4=0x.. icount=N`), `dump [p:]ADDR LEN` (hex dump), `stop` (exit 127). EXPR is C's: numbers, registers by their gdb names (and `pc`), ELF symbols, `[ADDR]`/`[ADDR]:1\|2\|4\|8` (virtual; `[p:ADDR]` physical), `addr` and `value` in an access rule, operators. `count=N`: at most N firings; `delay=N`: the stores land N ticks later; `hart=NAME`: that hart only (`cpu=N` is refused), `space=NAME`: an access rule's space | a conditional breakpoint (`pc=parse,if a1>0x400,stop`); memory and registers at a point, not just registers (`log a0 [a0]:4`, `dump a0 64`); who writes a variable and what, with a condition `--watch` cannot give (`write=p:0x20001000,len=4,if value==0,log`); testing a hypothesis about a value before writing C: store what the firmware waits for (`set [[sp+8]]=[sp+12]`), answer a doorbell a while later (`write=p:ADDR,len=4,delay=2000,set [p:REPLY]:4=1`), force a result once (`count=1,set a0=-1`). Stores reach RAM only and nothing touches a device; an unreadable operand is counted (`--stats`, the stop line; `-v` names the first), not fatal. A pc must be the first byte of an instruction, as for `--break`; rules with `count=` or `delay=` tie a snapshot to themselves |
| `-n N -d` | stop at exactly instruction N and dump every processor | the state at an icount from any trace line |
| `--dump-mem [p:]ADDR+LEN[=FILE]` | hex-dump (or save) guest memory when the run stops | a descriptor ring, a buffer, a structure the firmware built |
| `--watch [p:]ADDR+LEN[:r\|w]` | log every data access of the processors to those bytes, reads and writes, in RAM, ROM or a device: `guard ... (log): HART pc .. read\|write S at .. (+OFF) value .. icount=N` | who reads or writes this variable, buffer, flash range or register, and with what ("Who touches this address?" above has what it does not see) |
| `--guard [p:]ADDR[-BEFORE][+AFTER][:r\|w\|rw][,stop\|,fault\|,log][,name=NAME]` | the range [ADDR-BEFORE, ADDR+AFTER); a bare ADDR is one byte. `stop` (default): the run stops *before* the first access there (exit 129). `fault`: the guest takes a bus fault instead. `log`: what `--watch` does. `name=` labels the hit line | the instruction that corrupts memory; `ADDR-16+16:w` catches a write near an address; `fault` to see how the firmware's own handler reacts |
| `--guard-returns[=log]` | stop (exit 129) when a return goes to an address no call instruction returns to; `=log` reports each such address once and goes on. `--return-ok ADDR` (or `SYMBOL[+OFF]`) accepts a target the firmware uses on purpose (a scheduler starting a task by returning into it) | a run that "returns into garbage": the smashed return address is caught at the return, not thousands of instructions later at the fault. Run `=log` first to collect the deliberate ones, and add `--backtrace` for the chain |
| `--mmio-rule ADDR=POLICY` (+ `-v`) | answer one register with a fixed value, an echo, a set/clear mask, ... | test a register hypothesis in one run before writing C |
| `--map` | print the bus map the board built (with more than one address space, as a hart's register spaces on a PC board, each after a `space NAME:` line) | is the window where you think it is |
| `--snapshot-at PC --save-snapshot F` / `--load-snapshot F` | bookmark a state and start later runs there | skip a long boot; trace only the part you are working on |
| `--dump-mem ...=FILE` | the same bytes written raw to FILE | code or data the firmware built in RAM (a stage it decompressed or relocated), to load into Ghidra at that address |
| `--nic PORT=SPEC,pcap=FILE` | records every frame of that network port in a pcap file | what the guest sent and received, read with any pcap tool |
| `-t link` | one line per message of a `--link` port: `link bus0 tx time=.. key=0x.. flags=0x.. kind=0 len=N data=.. pc=.. icount=N` when the guest sends, `rx ... at=..` when the device gets it (`at`: this emulation's time; `time`: when it took effect; bit 2 of `flags`: it came late) | what two emulations said to each other and when; under an exact hub the trace is the same every run, so `diff` two runs (`links.md`) |
| `--monitor unix:PATH` (`--monitor-wait`, `--monitor-hold`, `--monitor-log FILE`; client `uam-mon PATH -c "CMD; CMD"`) | a live command channel into the run: stop, step, run to a pc; registers, memory, devices, the call chain, the history; breakpoints, guards, watches, rules, traces and `mmio-rule`s added and removed while it runs; snapshots taken and restored; console input sent and output awaited. `monitor.md` | everything about one moment of a long run, without a rerun per question; trying a fix on the stuck run itself; a recorded session (`--monitor-log`) that replays exactly |
| `--gdb PORT` (`scripts/gdb_trace_calls.py`) | a gdb remote stub: breakpoints, `watch`/`rwatch`/`awatch` (on RAM and on device registers), single-step, reading **and writing** registers and memory, one gdb thread per processor | interactive digging; call tracing without stopping the guest; changing a register or a RAM word by hand to test "would it get past if this were V" |
| `-v` / `-v -v` | more logging: `-v` shows `info` lines (`mmio-stub` first accesses), `-v -v` `debug` lines (POST codes on a PC); your own `uam_log` lines follow the same levels (section 7) | |

**Symbols.** With an ELF image, `--break`, `--log-pc`, `--snapshot-at` and `--return-ok`
(and the fuzz pcs, `--fuzz-begin`, `--fuzz-end`, `--fuzz-crash-pc`) take `SYMBOL[+OFFSET]`
as well as a number, and an `--on` rule takes symbols anywhere in its expressions
(`pc=main+0x10`, `[rx_count]:4`). Every other address is a number: `--watch`, `--guard`,
`--dump-mem` and the trace ranges do not take names, so look the address up first (`nm`,
Ghidra). `--backtrace` names its frames from the same symbols.

## 4. Recipes: which tool for which bring-up question

**First runs of a new board: what does it want?**
1. `./run.sh -n 50000000 -t mmio-summary,exc --history 32` with `--unknown-mmio stop`:
   the run stops at the first register nothing models, names its pc, and the history shows
   the code path into it. Decompile that pc; add the window or a stub device; repeat. Each
   iteration costs one run and needs no guessing about *which* register comes next.
2. When stops come too often to handle one at a time (a driver probing a whole block),
   switch to `--unknown-mmio zero` and read every first access of the run in time order
   (`log_summary.py` "first distinct events"), plus the `mmio-summary` lines for the
   registers your models *do* serve.

**Writing a device model from what the firmware does:**
- `-t mmio --trace-mmio-range BASE:BASE+SIZE --trace-file build/dev.trace` lists every
  access to the block in order with values and pcs: the init sequence, the reset values it
  expects (reads), the configuration it writes, and the pcs of the driver's functions
  (decompile them for the bit meanings).
- `-t mmio-summary` over the same range gives one line per register: which ones matter at
  all (model those), which are write-only configuration (a stub that stores them), which are
  read in loops.
- Test the semantics with `--mmio-rule` (`fixed:V`, `echo,set=0x1`, ...) and `-v` before
  writing C; then put them in the device and keep its `save`/`restore` in step.

**A stalled run (exit 124 with the budget used, or a hang):**
- `-t mmio-summary`: the most accessed register, with reads "always 0xV", is the one a
  polling loop waits on, and V is what it keeps getting. Decompile the loop (its pc is in
  `--history 64`, or `-t mmio --trace-mmio-range` over that register) for the bit it wants,
  then `--mmio-rule ADDR=fixed:WANTED` to confirm.
- No hot register: the loop spins on RAM or on a timer that never moves. `--history 64`
  shows the loop's blocks; `--log-pc LOOP_PC,REG` shows the counter or pointer it checks;
  `--watch` the RAM word it reads to see who should have written it.

- The loop waits for a value that something you do not model would store (a coprocessor's
  acknowledge in shared RAM, a counter another core bumps): confirm it with a rule that
  stores the value where the loop looks, taking both from the loop's own registers and
  frame, e.g. `--on 'pc=LOOP_PC,set [[rsp+0x30]:4]:4=[rsp+0x38]:4'`. The firmware's own
  code then runs on unchanged, which patching the loop or moving the pc does not give you.
  When the firmware first writes a request and the answer's place is fixed, hang the rule on
  that write instead (`write=p:REQ,len=4,if value==1,set [p:REPLY]:4=...`), and give it
  `delay=N` if the firmware must not see the answer at once (a timeout path, a busy flag it
  expects to observe first).
  If the boot goes on, decide what it becomes: a device model when the value depends on
  what the firmware sent, or the same rules in the board (`uam/rules.h`, or a `--on-file`
  next to it) when one fixed handshake is all there is.

**Deadlock (125) or livelock (128): interrupts.**
- `-t irq,exc`: does the device's line rise (`irq-in: uart0:irq -> plic:in10 = 1`), does
  the controller's output to the hart follow (`irq-in: plic:ctx0 -> hart0:mei = 1`), and at
  the stop is an interrupt pending and enabled? Are handlers entered (`irq:` summary) and how
  often? The monitor's `lines BRICK` shows each end's level and wires at a stop.
- No line ever rose: the timer or device never asserts, or is not wired: `-t mmio` on the
  timer and the interrupt controller shows what the guest programmed and unmasked.
- A line rose but no handler entry: masked in the CPU (`-t sysreg` shows the status/mask
  register writes) or wired to the wrong input.

**Exceptions, crashes, a fault loop (126):**
- `-t exc`: the summary lists every (kind, cause, pc) with its first icount; the earliest
  one is usually the real blocker, a big count at one pc is a storm.
- `--history 64` shows the blocks leading to the stop; `-n FIRST_ICOUNT -d` (from the
  summary) dumps the registers at the first fault. `--trace blocks --trace-after N
  --trace-range LO:HI` when you need every block of a stretch.

**A wrong value in memory (a size, a pointer, a status):** `--watch ADDR+LEN` (every
access, with pc and value) or `--guard ADDR+LEN:w` (stop before the first write), then
decompile the writer. gdb `watch` does the same interactively. If no processor writes it,
a device did, by DMA: `-t dma`.

**Who reads this table or flash range:** `--watch p:ADDR+LEN:r` on the bus address of the
data (a configuration partition, a calibration block, a descriptor table) lists the
readers by pc. That names the code that parses it, which is faster than hunting for
cross-references to an address the firmware computes.

**A return into garbage, a crash far from its cause:** `--guard-returns=log` once, to see
which unusual returns the firmware makes on purpose; then `--guard-returns --return-ok
ADDR ... --backtrace`: the run stops at the return whose address was overwritten, with
the call chain. `--guard` the stack slot or the buffer next to it to find the writer.

**Does this code run at all, and what runs in this region:** `--log-pc ADDR` for one
function (the hit count and the icount of each arrival), or `-t blocks --trace-range
LO:HI --trace-file build/blocks.txt` for every block executed in a region, in order.
(`--cov-blocks` is not for this: it fills a hashed coverage map for fuzzing and prints
only how many buckets were hit.)

**Network:** `--nic PORT=SPEC,pcap=build/lan.pcap` records the frames; `-t dma,mmio` on
the controller shows the descriptors behind each one (below).

**Which function fails:** `--log-pc` on the candidates with their argument and return
registers (`--log-pc 0x80012340,a0,a1,ra` on RISC-V; `r4,r5,r31` on MIPS), or `scripts/gdb_trace_calls.py`; a call that
returns an error code leads to the device it needed.

**DMA devices (network, storage, DMA engines):** `-t dma,mmio` shows the descriptor ring
address the driver programs (an MMIO write), then the device's reads of descriptors and
writes of buffers and status. A `(fault)` DMA line means the address is not RAM: a wrong
base or descriptor format. `--dump-mem` the ring at a `--break` to read it whole.

**System registers and CPU identity:** `-t sysreg` lists the first read and write of each
register with its value: the identity registers the firmware checks (PRId, MIDR, PVR,
x86 MSRs), cache and MMU setup, and every access that faults (a register the CPU model
lacks). Match the CPU model to what it expects. On the PC template, `-o msr-trace=1` also
logs every MSR no device answers (`pc-platform.md`).

**Long boots:** `-t console` gives the icount of each console line; take a snapshot past
the stable part (`--snapshot-at PC --save-snapshot`), start every run from it with
`--load-snapshot`, and aim `--trace-after ICOUNT` (absolute, as printed) at the stretch
you are working on.

**Several processors:** every trace line ends with `hart=NAME` for harts other than the
machine's first; `--history` prints each hart's events under its name; `-d` dumps all of
them. To point an option at one hart or address space, end it with `hart=NAME` or
`space=NAME` (the brick's name: `hart0`, `bus`, as `--map` and `-d` print them; or
`MACHINE/NAME`): `hart=` on `--break`, `--log-pc` (registers of that hart's ISA),
`--snapshot-at`, `--history N,hart=hart1`, `--backtrace=hart=hart1`, `--guard-returns`,
`-t blocks,hart=hart1`; `space=` on `--guard`, `--watch`, `--mmio-rule`, `--map=space=NAME`,
`-t mmio,space=NAME`; `--dump-mem` takes either. Without one: every hart, the machine's first
space. An unknown name is refused with the names there are (exit 2).

**Fuzzing triage** (ember-fuzz): in `--fuzz-replay` each input gets its own trace section
(`trace: input ID`) and summaries, and `--history N` prints for every input that is not ok.

**A board of several machines** (`several-machines.md`): every switch that acts in a
machine names it (`-t exc,machine=b`, `--history 32,machine=b`, `--log-pc PC,machine=a`,
`--watch 0x80F00000+4:w,space=a/bus`); without one the run is refused, listing the machines.
Several `-t` for one machine add up. Every line a machine writes is headed `MACHINE: `
(`b: exc: kind=...`), the runner's own `uam-run: MACHINE: `; the stop line of the machine
that ended the run comes last, after where every other machine stands. `log_summary.py`
reads one machine at a time:

```bash
sed -n -e 's/^b: //p' -e 's/^uam-run: b: /uam-run: /p' build/emu.log > build/emu-b.log
python3 scripts/log_summary.py build/emu-b.log
```

## 5. Cost and size

| cheap (fine on long runs) | moderate | heavy (narrow it first) |
|---|---|---|
| the catch-all logs, `-s`, `mmio-summary`, `console`, `exc` on a boot without timer interrupts, `sysreg`, `irq` (unless a timer line toggles constantly), `--unknown-mmio stop`, `--log-pc` on a rare pc, `--watch`/`--guard` on cold memory | `--history N` (no chaining with `--jit`), `exc` once timer interrupts run (a line per interrupt; the summary stays short), `dma` on a busy NIC | `mmio` without a range on a polling loop, `blocks`, `sysreg-all`, `ir`, `all` |

Write heavy traces to a file (`--trace-file`), and grep them; `log_summary.py` reads the
summary lines, the first events and the stop line, not millions of access lines.

## 6. `log_summary.py`

`python3 scripts/log_summary.py build/emu.log` condenses the stderr of a run into the next
blocker: how the run ended (with the exit code's meaning), the first distinct events in
time order (first accesses, first exceptions, the unmapped stop), the hottest catch-all
offsets, unmapped pages, exceptions by kind and pc, and, when the run had them, the
`mmio` register summary (with likely polls marked), the `exc` summary, `irq` lines, `dma`
per region, the `--history` tail and `--log-pc` registers. Read it top-down; the first
event is usually the blocker.

## 7. When no switch answers it: diagnostics in your own board

Reach for these only after the tables above. They are ember's public API, so none of
them needs a patch to ember.

- **A device's own log line**: `uam_log(UAM_LOG_INFO, "mydev", "...")` (`uam/common.h`).
  `error` and `warn` always print, `info` needs `-v`, `debug` needs `-v -v` (a program of
  your own that does not use `uam_run_main` sets the level with `uam_log_set_threshold`,
  one setting for the whole process), and `--log-stamp` prefixes the icount. To say which code touched the device, append
  `uam_origin_format(buf, sizeof buf)`: it gives `" pc=0x... icount=N"` in the form the
  traces use, so your line sorts into the same timeline. A device never asks for the
  processor itself (layering).
- **A probe at a code address**: `uam_machine_add_pc_hook(m, pc, fn, ctx)` in a
  board-level file. The hook runs before the instruction at `pc` with the state precise
  and may read registers and memory: use it to print a structure the firmware just
  built, or to decode arguments `--log-pc` can only show as numbers.
- **A watch of your own**: `uam_space_add_watch(uam_machine_space(m), base, size,
  UAM_WATCH_READ | UAM_WATCH_WRITE, fn, ctx)` (`uam/space.h`), in a board-level file, calls `fn` on every
  matching access, for a check `--watch` cannot express (only values with a bit set,
  only after some event).
- **Guarded heap**: `uam/heap.h` behind a board option (`board-skeleton.md`) for heap
  overflows and use-after-free in the firmware.

Rules for all of them: **off unless asked**. Put each behind a board option
(`uam_board_config_option(cfg, "trace-foo")`, turned on with `-o trace-foo=1`) or a log
level below `warn`, so a normal run stays quiet and pays nothing. Print to stderr through
`uam_log`, never to stdout (the guest console). Do not read host time. A probe kept past
the iteration that needed it is journaled, like an HLE hook.
