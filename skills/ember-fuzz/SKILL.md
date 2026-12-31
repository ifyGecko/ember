---
name: ember-fuzz
description: "Fuzz firmware that already runs on an ember (UAM) board with ember's in-process, snapshot-based harness, any ISA. Use when an ember-dev-build emulation (one machine or several) works and the user wants to fuzz it, measure coverage (ember's own block coverage by default, site lists opt-in), replay or triage crashing inputs, or run ember's fuzz brain. Covers: the readiness gate (snapshot-exact, deterministic), the handler and begin/end pcs, input routes (a guest buffer, MMIO input rules, a board's named input, a link port), crash oracles (exception classes, crash pcs, interrupts, mem: redzones, --guard; cores without exceptions), --fuzz-replay smoke tests, coverage, campaigns (ember's brain over --fuzz-net, or uam/fuzz.h). Not for bring-up (ember-dev-build). Triggers: 'fuzz this firmware with ember', '--fuzz-begin', '--fuzz-replay', 'fuzz input route', 'uart0 input', 'coverage map', 'triage crashes', 'crash-guard', 'crash-peer', 'redzone', '--guard', 'fuzz brain', '--fuzz-net', '--cov-sites', 'cmplog'."
---

# ember-fuzz: fuzzing firmware on a working ember board

Input: an emulation project from **ember-dev-build** (its `emulation/`, `run.sh`,
`RECON.md` and `iter-XX.md` journal) whose firmware reaches the code you want to fuzz.
Output: a fuzz configuration that is checked against hand-made inputs, a corpus or
campaign, and reproducible crash reports, journaled in `fuzz-XX.md`.

Ember's harness boots once to a **begin pc**, snapshots there, and runs every input from that
snapshot through a named **route**, classifying each run as ok, crash (fault, oracle or
guard), hang, timeout or rejected. Runs are deterministic: the same input from the same
snapshot gives the same verdict and the same coverage map, on the interpreter and the JIT.
So a fuzz run takes no live input: its default console is output only, and a console on
`stdio`, a pty or a socket, or a `--nic` to the host, is refused (exit 2, `fuzzing: live
input is refused`); scripted input (`string:`, `script:`, `--input FILE`) is taken. It works the same on every ISA ember has; what differs per core is which crash oracles
exist. Inputs come from a frontend: saved inputs (`--fuzz-replay`), ember's coverage-guided
brain (`fuzz/tools/fuzz_brain.py` over `--fuzz-net`), or your own program on `uam/fuzz.h`.
**Coverage is ember's own by default**: fuzzing counts the blocks ember runs (N-gram edges,
split blocks counting once, interrupts kept apart), so no static-analysis pass is needed.
Site lists (`--cov-sites`, made with rizin or Ghidra) are an opt-in for targets worth it
(step 6).

Read `references/harness.md` before configuring a target (routes, boundaries, oracles,
per-ISA notes, verdicts, coverage, triage), and `references/lists-and-brain.md` for the brain
and, when you opt in, site lists and boundary files (ember's rizin generators or, without
rizin, their Ghidra ports run by headless Ghidra on the recon project). This skill ships in ember's repository (`skills/ember-fuzz/`, beside
`skills/ember-dev-recon/` and `skills/ember-dev-build/`), but the project links the ember
it pins: that checkout's `docs/fuzzing.md`, `docs/fuzz-formats.md` and `build/<board>-run --help`
are the authority on option details, and a pin older than this skill may lack options used
here. Script paths are relative to this skill's directory; python3 is all
`scripts/replay_summary.py` needs.

**Standard ember is fully documented here — but the board is custom code.** Everything this
skill describes (routes, oracles, guards, coverage, the brain) is ember's stock interface,
and it is complete. The emulation you are fuzzing, though, is an out-of-tree board that may
add its own: extra input routes or named regions, input fix-ups (a checksum or length the
board repairs, so you need not), board-specific crash oracles or `--guard` presets, extra
traces, `--on` shorthands, link ports, or snapshot hooks — and the project may carry a
`git format-patch` that adds an ember option this skill does not mention. Before you decide
the stock set is all you have, read `build/<board>-run --help`, the board source
(`emulation/<board>_board.c` and its devices, `run.sh`) and the ember-dev-build `iter-XX.md` journal, and **use any
board feature that helps the fuzzing or triage** — not only the stock ones. Confirm an option
exists in `--help` or the source before relying on it; do not invent one.

## Gate: is the emulation ready to fuzz?
Fuzzing an emulation that is still missing devices finds emulator gaps, not firmware bugs.
Before anything else, check and **stop and hand back to ember-dev-build** if one fails:
- the firmware boots past the target handler's first input read, with no guest exceptions
  on the way (ember-dev-build milestones 1-5 as far as the target needs them);
- the board is **snapshot-exact**: a run split by `--save-snapshot` / `--load-snapshot`
  equals the uninterrupted run, interpreter and JIT on either side (ember-dev-build
  `references/snapshots.md`). Every device needs `save`/`restore`; the harness cannot start
  otherwise. Nor does it start while the board writes through to a host file that a restore
  does not undo (a disk image under `-o KEY-mode=rw`, a flash under `-o persist=1`): it names the item
  and the fix (drop the option). A volatile disk, the default, is in the
  snapshot, so each input sees the disk as it was at the begin pc. So is what sits in each slot
  and drive: a card the handler takes out is back for the next input. A `--plug` or `--medium`
  whose tick falls after the begin is made again in every input that runs that long: put it
  before the begin, unless the change is what you are testing;
- the run is **not connected to a link hub**. Each input starts from the snapshot, and the
  emulation at the other end of a hub does not go back with it; ember refuses such a run
  (exit 2). A device that talks over a link is fuzzed through its port instead: leave the
  port unconnected and make it the route, `--link bus0=none --fuzz-input bus0`
  (`references/harness.md`, "Routes"). Fuzzing two live emulations of two processes
  together is not built; a **board of several machines** in one process is fuzzed one
  machine at a time, the others live beside it (below, and `references/harness.md`, "A
  board of several machines");
- the interpreter and `--jit` agree on the boot. If they don't, that is an ember bug to
  report, not something to fuzz around. (`--jit` compiles on x86-64 and AArch64 hosts;
  elsewhere it falls back to the interpreter and this check proves nothing.)

**Check the gate, the begin pc and the route on a live run.** The monitor (ember-dev-build's
`references/monitor.md`) answers the questions before a campaign on one plain run of the
campaign's machine (`fuzz.sh`'s options, without the `--fuzz-*` ones; the harness itself
refuses the monitor):

```bash
./run.sh -n 2000000000 --monitor unix:build/mon.sock --monitor-wait --monitor-hold ... &
M=build/subprojects/ember/uam-mon
$M build/mon.sock -c "break add BEGIN_PC; cont; wait; status; bt"   # the boot reaches the begin pc?
$M build/mon.sock -c "snap save begin; input uart0 \"help\\n\"; until END_PC; status"   # the route delivers;
                                         # the icount difference is what an ordinary input takes
$M build/mon.sock -c "snap load begin; input uart0 hex:ffff; cont"  # another input from the same point
```

`snap save` / `snap load` give a cheap loop over hand-made inputs from the begin pc, with
`regs`, `x` and `bt` at any point; what the harness then reports for them is the smoke
test of step 5.

All board and device changes below follow ember-dev-build's organization rules: the project
is the same meson project in the same layout, the board only wires, one device per file
(listed in `emulation/meson.build`), `scripts/rebuild.sh` after edits (it ends in
`meson compile -C build`; the runner is `build/<board>-run`). Fuzzing adds no build of its
own: the harness is part of ember's library, which the project already links.

## Workflow

1. **Pick the target** in Ghidra (MCP, or headless through ember-dev-recon's
   `scripts/ghidra-query.sh` when the server is unavailable): the function that consumes
   untrusted input (a command parser, a packet handler, a config loader). Record its entry,
   where it reads its input (a FIFO, a buffer, registers), and the RTOS's
   fatal-error/exception reporter. Name the functions; cite addresses. On a core without
   exceptions (8-bit AVR and PIC, 8051, 6502, Z80) there is no exception reporter: note
   the firmware's own error paths and see `references/harness.md`, "Per ISA".
2. **Pick the route** (`references/harness.md`, "Routes"): the device the input arrives
   through, published by the board as a named input (`uart0`, `eth0.rx`; ember's PC board
   names its serial port `com1`), is the most faithful; `mem:ADDR` to a buffer the handler
   reads is the quickest; `events:/input` (with `--input tool`) presses keys and moves a pointer; `mmio` feeds `--mmio-rule ...=input` registers (`--trace mmio
   --trace-mmio-range` on a normal run shows which registers the handler reads its input
   from, with their pcs). If the firmware
   reaches the handler only after console interaction (a login, a menu choice), script it
   for the boot (`--console file:OUT,script=FILE`, or `string:TEXT,after=PATTERN`; keys
   for a keyboard-driven board: `--input FILE`), all of it consumed before the begin pc
   (`references/harness.md`, "Reaching the handler"). A session only a person can walk
   through is recorded once (`--record`), replayed to a snapshot, and fuzzed from that
   snapshot (same section); `--record`/`--replay` themselves are refused with fuzzing.
3. **Publish the input** if the route is a device: a feed function in the device's file and
   a wrapper plus `uam_machine_add_input` in the board (`references/harness.md`,
   "Publishing an input"). Rebuild.
4. **Configure the boundaries and oracles**: `--fuzz-begin` at the handler entry (before the
   input is read), optional `--fuzz-end`, `--fuzz-crash-pc` at the fatal-error reporter
   (each an address or, for an ELF with symbols, a name: `--fuzz-begin net_rx`),
   `--fuzz-crash-exc` for the firmware's normal exceptions, `--fuzz-iter-insns` from a
   measured ok run. Put them in a `fuzz.sh` next to `run.sh` that wraps it, sends the
   guest console to a file, away from the replay lines, and sets `UNKNOWN_MMIO=fault`:
   `run.sh`'s bring-up default answers wild accesses with 0, so no fault oracle would fire.
   **Add a memory oracle** whenever the handler parses lengths or offsets from the input:
   on flat memory an overflow faults nowhere, so without one it is an ok. On a `mem:` route
   use its redzones (`after:r`, plus `extent=@OFF:SZ` when the input carries its own
   length field, `before=N` for underflows); on a device route, `--guard` the firmware's
   own buffer (`references/harness.md`, "Redzones" and "Guards"; on 8-bit AVR and PIC both
   take the plain data address: "Per ISA"). A `--guard` is armed
   during boot: guard only what the boot does not write (`:r` otherwise), or the boot
   stops at it and never reaches the begin pc.
   **Stack and heap**: add `--guard-returns` (a return to an address no call returns to: a
   smashed return address; name a target the boot reports with `--return-ok`), and, when
   the handler allocates, have the board put ember's guarded heap behind the firmware's
   allocator (`-o guard-heap=1` once ember-dev-build's `board-skeleton.md` recipe is in the
   board): overflows by one byte, use after free, double frees
   (`references/harness.md`, "Return guard and guarded heap").
   **Optional, and only knowingly: `--fuzz-uninit`** re-runs inputs with the RAM no boot write
   reached filled with a pattern and reports a run that differs, i.e. one that depends on memory
   the firmware never wrote (replay exit 26; the brain saves them under `uninit/`). It is a
   differential check at page granularity, so a clean result proves nothing, and firmware that
   relies on RAM being zero outside its own writes makes every input differ until that range is
   named with `--fuzz-uninit-exclude`. Leave it out unless you want it and have read
   `references/harness.md`, "Reads of memory nothing wrote".
   **An x86 SMM handler** also wants SMM code-fetch confinement (`uam_x86_set_smm_confine`,
   `-o smm-confine=1` on the PC template and `x86_64-ref`): a call-out of SMRAM becomes a `fetch` crash at its
   first instruction; a `--guard` in SMRAM decoded through the SMM view takes
   `p:0x400000000000+ADDR`, and a processor shutdown reads as a `hang` ("Per ISA").
5. **Smoke-test with replay**: a directory of hand-made inputs whose verdicts you can
   predict (an empty input, a valid request, an oversized one, one that reaches a known bad
   path if there is one). `--fuzz-replay` must give exactly those verdicts, twice, and with
   `--jit`. A `hang` on an ordinary input usually means a device still missing on that path:
   back to ember-dev-build. To see why an input crashed or hung, replay it alone with
   `--history 64` (its last blocks, exceptions and interrupt entries) and, as needed,
   `-t mmio,exc`: each input gets its own `trace: input ID` section and summaries. A hang
   is quicker to see on a plain run with the monitor: the input through the route from the
   begin snapshot (ember-fuzz-triage, step 6), then `stop; history 32; bt; regs` while it
   hangs instead of waiting for the budget.
6. **Check coverage moves**: `--cov-out` with two different inputs must give different
   maps; identical maps mean the input never reaches the handler (begin pc after the read,
   wrong route, input dropped by a full FIFO). Fuzzing collects **ember's block coverage by
   default**: N-gram edges of the blocks ember runs (`--cov-ngram 3 --cov-rotate` for
   path-sensitive parsers), a split block counting once, a resumed one not at all, and an
   interrupt handler with a history of its own (`--cov-irq isolate`, the default), so timer
   interrupts add no noise. Add `--cov-range` (`SYM`, `SYM-SYM2`, `LO-HI`) around the code
   under test so an RTOS's scheduler and other tasks stay out of the map. Several
   processors with firmware of their own: `--cov-by hart` (`references/harness.md`, "Coverage").
   **Opt into a site list** (`--cov-sites`, `references/lists-and-brain.md`) only when the
   target is worth the rizin or Ghidra pass: you want to instrument chosen points only
   (a huge image where most blocks are noise and ranges cannot express the selection), site
   names in errors and reports, coverage keyed on a list that stays stable across rebuilds
   of the same source, or a list you are reusing from another tool.
7. **Run the campaign**: the brain (`references/lists-and-brain.md`) or a program on
   `uam/fuzz.h`. The brain logs each queue entry's compares once and writes the values
   they expected into the input (compare logging, on by default), which finds magic values
   and command words by itself; still give it a dictionary of what you saw in Ghidra
   (`--dict`, ember's format: integers follow the target's byte order) for compares done
   byte by byte in a loop (`strcmp`, `memcmp`) or on computed values. Use every
   core: `fuzz_launch.py -n N` runs N brain + ember workers that boot the firmware once
   (`--fuzz-snapshot`) and share their queues, each on a different power schedule. An `UNSTABLE` line from the brain means the harness leaks
   state between iterations: back to the readiness gate. Keep inputs, crashes and hangs in
   `fuzz/` of the project.
8. **Triage**: replay the crash directory, group with `scripts/replay_summary.py`, reproduce
   each group's smallest input alone, then debug it from the snapshot
   (`--load-snapshot`, `--break`, `-d`, gdb). The **ember-fuzz-triage** skill is the
   step-by-step guide to that: where, how and why an input crashes, with every runner probe
   and a gdb cheat sheet, ending in a report. A `crash-guard` (replay exit 25;
   to the brain it arrives as `GUARD` with the pc) is an out-of-bounds access stopped
   before it happened: its replay line names the guard and the access's offset into it
   (`read 1 at 0x80000470: +0 into guard mem-after [...]`), which says whether it is an
   off-by-one, a trusted length or an underflow (`references/harness.md`, "Reading a
   crash-guard line"). A line that starts `(heap-...:` or `(return:` comes from the heap or
   return guard and names the block, its allocation and free sites, or the bad return
   target; `--backtrace` adds the call stack. Decide for each: firmware bug, or emulation gap (a device that
   behaves unlike hardware). Emulation gaps go back to ember-dev-build as iterations.
   On a board of several machines a `crash-peer` (replay exit 27) is another machine that
   stopped first: the input made the machine under test send its peer something the peer
   could not take (ember-fuzz-triage, "crash-peer").

**A board of several machines** (ember-dev-build's `references/several-machines.md`): the
harness fuzzes one machine, the *machine under test*, named by the machine part of
`--fuzz-begin ...,hart=MACHINE/HART` (or `--fuzz-input MACHINE/ROUTE` with a boundary
file); the others run beside it in exact time. Every fuzz option acts on that machine; the
route must be one of its own (its firmware passes the input on); another machine's crash
pcs, exception classes and guards are refused, its stop is the verdict `crash-peer`.
Before each input only the machines the last input reached are restored. Refused while
fuzzing such a board: consoles that take host input, `--nic`, `--gdb`, the monitor,
`--save-snapshot`. A `--fuzz-snapshot` file holds every machine and is made again once
after each ember upgrade that moves the ABI (its key holds the ABI).

## Journaling: `fuzz-XX.md` (required)
One per configuration change or campaign, next to `RECON.md` and the `iter-XX.md` files:
the target (function, address, why), route, boundaries and oracles (the exact `fuzz.sh`
command), the ember and emulation commits, smoke-test verdicts, campaign length and
coverage, and every crash group with its reproducer, root cause, and firmware-bug-or-
emulation-gap call.

## Guardrails
- Don't fuzz an emulation that fails the gate. Don't paper over a device gap the fuzzer
  found with an oracle or an HLE hook; fix the device (ember-dev-build).
- Every crash is reproduced from a single input file with `--fuzz-replay` before it is
  reported, interpreter and JIT.
- Oracles describe the firmware, not the emulator: a crash pc is a firmware error reporter;
  an exception class is excluded only because the firmware takes it normally (TLB refills,
  x86 software interrupts). On a core without exceptions keep `fetch,load,store`: a bus
  fault outside the policy halts the core, and the input reads as a hang.
  A redzone or guard covers only memory the firmware has no business touching: a zone the
  firmware legitimately writes (a terminator at `buf[len]`, a neighbouring object) makes
  every input a crash; narrow it (`:r`, a smaller `after=N`) and journal why.
- Keep the begin pc before the input read; a snapshot taken after it fuzzes nothing.
- Fuzzing changes nothing in ember. A harness feature ember lacks is ember work (ask the
  user), as in ember-dev-build's organization rule 4.
- Bound everything: `-n` for the boot, `--fuzz-iter-insns` per input, `timeout -k` around
  replays, stdin from `/dev/null`.
