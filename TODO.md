# TODO

What is left after step 10a of the redesign (2026-12-22, ABI 79; before it, step 9 at `518f6f4`, ABI 74). The
fix round of 2026-12-06 (`git log 9c79d26..f952ea2`; measurements in `docs/jit-perf.md`,
"Changes of translation"), step 3 (`REDESIGN.md` 16.12), step 5 (`REDESIGN.md` 18.7),
step 6 (`REDESIGN.md` 19.17), step 7 (`REDESIGN.md` 20.13), step 8 (`REDESIGN.md` 21.12)
step 9 (`REDESIGN.md` 22.13) and step 10a (`REDESIGN.md` 23.19) are the record of what was closed. The design work is in `REDESIGN.md`.

Every item says how it is known:

- **seen:** a run showed it (a sanitizer report, a counter, a failing build).
- **read:** the code was read and says this; no failing run was produced.

Reproduce before fixing, and add the reproducer as a test.

## Speed for operating-system guests

Measured with `tools/xbench.sh --os` (`tests/bench/os.c`); counters from `--stats`.

- **Invalidations that name an address but still drop everything:** Book E `tlbwe` and
  `tlbivax`, AVR32 and Xtensa TLB writes, MIPS entries larger than 4 KiB. *(read)*
- **Mode changes that keep the mappings but still invalidate:** MIPS `Status.ERL`, MIPS
  ASID changes on a hart whose caches are flushed (a kept hart drops only the answers of
  ASID entries and the global pages the new ASID shadows, `REDESIGN.md` 18.4.5), ARM
  `SCTLR.M`, x86 CR0/CR4/`EFER.NXE`, SMM entry and exit, A20M. Each may go only when
  every bit that changes an answer of `isa->translate` is in the privilege key. *(read)*
- **A data-TLB fill translates the access a second time** (`dtlb_fill` in
  `src/exec/jit.c`, after the bridge's access translated it): a walk-cache lookup or an
  ISA walk per fill on every hart. *(read)*
- **The data TLB is 4 sets, 128 KiB a hart** (`sizeof(uam_cpu)` went from 33 000 to
  131 312 bytes); a hart whose caches are kept adds 41 KiB of keep state. 8 sets were not
  measured: the workload has at most 3 classes per ISA. Allocate on first use if many-hart
  machines feel it. *(seen)*
- **AArch64 hosts:** a probe of a set beyond 32 KiB costs one more instruction, and the
  round was timed on an x86-64 host only. Time it on AArch64 hardware. *(read)*

## Defects met on the way, not fixed

- **A debugger's write to an x86 segment base does not recompute the privilege key or the
  code key** (gdb and monitor register writes to `cs.base`). *(read)*
- **`fres`/`frsqrte` flags and the invalid flag of ∞×0 with a NaN addend** were fixed from
  memory of the architecture text, not from a hardware trace: confirm against one. *(read)*
- **AHCI and NVMe do not save their signal levels in a snapshot.** *(read)*
- **A snapshot from before the `places` record holds no region's place** (any ember before
  clean-up stage 4a, format 6 all the same): restored, every region goes to where sealing
  left it, and only a device or ISA that places its regions again from its own restored
  state is right (PCI's BARs, `bus_restore`; x86's APIC page, `x86_restored`). An older ember
  refuses a snapshot that holds a `places` record ("holds state for 'places'"). *(read)*
- **A leak in `tests/unit/test_core.c`, `test_subpage_cache`.** *(seen, ASan)*
- **Freeing a world before the host loop attached to it is a use after free:**
  `uam_host_destroy` tells the world it lets go (`uam_world_drop_host`). Only the order
  is documented (`uam/host.h`). *(read)*
- **`uam_machine_destroy` frees the line and port ends of every brick that is not a
  device or a wire** (harts, the `reset` and `stop` bricks, reset domains) before the
  devices' `destroy` ops run. *(read)*
- **Two board registrations at once from two threads race** (`uam_board_register` reads
  the count and stores without a lock); the registry is documented as written before
  any world is sealed. *(read)*

## Left open by step 3

- **`-d` heads each hart's dump with `cpu N:`** while every other tool names harts.
  *(read)*
- **A guard set counts as observing,** STOP and FAULT guards included, although a FAULT
  guard makes the guest take a fault it would not take without the set; a snapshot's
  brick list does not name it. Whether a set with a FAULT guard should alter is open.
  *(read)*
- **Link-backed streams stamp a message with the time their port hands it over**
  (`uam_backend_now`), and bytes a full receive ring could not take with a later time;
  not with the time the message carries. *(read)*
- **A slot with one owner:** a link node's tap (`uam_link_node_set_tap`). *(read)*
- **The runner's own `--link` nodes and its `--realtime` pacing take their tick rate from
  their options** (100 M by default), not from the board's clock (`uam_clock_hz`), so a
  board whose clock runs at another rate must be told it twice. *(read)*
- **A node of the caller's own** (`uam_link_node_bind`, the runner's `--link`) is still
  bound by convention once the board is built and before the first snapshot; a world's
  own nodes are bound by sealing. *(read)*

## Left open by step 6

The cycle clock (`REDESIGN.md` 19.22 has the detail). Accepted by the user and not
defects: the Z80 fuzz target's figures on `-o clock=cycle` (havoc 0.94 to 0.95, trim
0.91 to 0.96 of the instruction clock), and Z80 jump-to-self loops that are never
spin-skipped (every instruction advances R; skipping them needs a wider spin detection).

- **The 6502 fuzz target on `-o clock=cycle`:** i2s 0.939 of the instruction clock
  (0.957 averaged over layouts), havoc 0.945 (0.963), at the 0.95 bar only within noise.
  *(seen)*
- **The Z80 fuzz target's code shares a 64-byte line with a variable written every
  exec,** so its page's blocks are translated again every exec, on both clocks. *(seen)*
- **A few bytes of padding at each chained exit move a fuzz target 0.92 to 1.00** (the
  6502's, on the instruction clock alone). *(seen)*
- **A guest spinning on a jump-to-self that is not skipped, with no timer armed, runs
  until an instruction or time limit.** *(seen)*
- **`bench-mips.elf` and `bench-arm.elf` at `-o cpus=4` never finish,** on the default
  clock too. *(seen)*
- **`test_jitdiff`'s `random_start` draws in argument-evaluation order,** so its
  sequence depends on the compiler. So does the block generator (`new_value`, the memory,
  system and trap ops): an x86-64 and an AArch64 build draw different blocks (level F:
  4 336 and 4 234 F ops at the defaults). *(seen)*
- **The arena-recycle flaw fixed in `test_jitdiff`'s ring test (`7746f74`) may remain at
  its other sites that compile several blocks.** *(read)*
- **`uam_sched_next` could be inlined** into the cycle run loop's deadline. *(read)*
- **The PowerPC and x86 ISA hot functions are not in the `UAM_HOT` group**
  (`src/include/uam/hot.h`); the group needs the default GNU ELF link script, and other
  linkers and Mach-O are untested. *(read)*
- **Not modelled:** the clocks of interrupt entry on every ISA (on a bus-timed 6502 or Z80
  too: its pushes and vector reads are made at the boundary, and the time limit does not
  foresee their stalls, `REDESIGN.md` 23.18), the CIP-51's
  clock-control register and interrupt latency, AVRxt's extra clocks for data in
  NVM-mapped space; the monitor's `hart` shows no cycles. *(read)*
- **Stale comments:** `isa/pic8/pic_system.c`'s header still lists instruction timing as
  not modelled; `include/uam/clock.h` and `src/include/uam/sched.h` open with the
  instruction clock's `now` only. *(read)*
- **No PIC kernel in the bench, and no timing on AArch64 hardware or macOS** for any
  cycle-clock figure. *(read)*

## Left open by step 7

The F profile (`REDESIGN.md` 20.17 has the detail). Nothing here changes what a guest
sees.

- **The interpreter's packed SSE float** (the `vflt` kernel) runs at 1.09 of the runner
  before step 7, against a bar of 1.0: four lanes cost four calls and their `GET`s and
  `PUT`s where the helper made one call. An interpreter pass that forwards a `PUT` to the
  `GET` reading it, or a packed F op, would close it. *(seen)*
- **`FTOI` is not a host instruction** on the x86-64 JIT: the `cvt` kernel's native time
  is 0.61 of its reference path's, against a bar of 0.5. *(seen)*
- **`x86_sse_check`, called by each block's first float instruction,** is the largest
  cost left in the scalar SSE kernels on the JIT. *(seen)*
- **x86's `dsqdiv` kernel moved about 0.5 % slower with the directed modes** (`a0e4203`);
  unexplained. *(seen)*
- **No MIPS or PowerPC F op is a host instruction:** every one reports, and the pass that
  would clear a report a later one overwrites was not built. *(read)*
- **Host instructions on AArch64** (stage F8) wait for hardware to run `test_fp_host` and
  the bars on. *(read)*
- **The per-form `--time` check through lifted code** was run for Xtensa only, not for
  SSE, MIPS or PowerPC. *(read)*
- **The lifted pins reach the native path's fallback more than the path itself:** each
  case starts from a fold, so the accumulator lacks INEXACT and ROUNDED_UP and the op goes
  to the core. `test_fprofile` and `test_fp_host` cover the kept path. *(read)*
- **A board that writes FCSR, the FPSCR or MXCSR with `uam_cpu_reg_write`** leaves the
  trap bit of the code key stale until the module next recomputes it; the gdb register
  view, register access by name, rules and the monitor recompute it. *(read)*
- **PowerPC `fsel`, on the helper, summarises FEX and VX again:** a guest cannot see it
  (every guest write of the FPSCR leaves it summarised; clean-up stage 5 compared `mffs`
  around `fsel.` over 400 FPSCR states, no difference); only an FPSCR a board or debugger
  wrote unsummarised changes. *(seen)*
- **`FCMP` is not a compare-logging source,** so float compares give the fuzzer's
  input-to-state stage nothing. *(read)*
- **`cycles_pic` takes more than ten minutes under AArch64 user-mode emulation.** *(seen)*

## Left open by step 8

Boards of several machines (`REDESIGN.md` 21.17 has the detail; `docs/world.md` is the
guide). Nothing here changes what a guest sees on a board of one machine.

- **Remote windows:** one reader per owner; no window onto a device, ROMD or MMIO region;
  no cycles. *(The owner's range is held to RAM or ROM after sealing too, and a reset of the
  reader from inside a catch-up is refused: clean-up stage 4b.)*
- *(Fixed in clean-up stage 4b.)* A message held on an arbitrated bus is in the world's
  snapshot; machines are matched by name on restore; a partial restore sees the changes
  ember's calls make from outside a run (a board's own host code calls
  `uam_machine_note_changed`).
- **Refused on a world:** `-n`, `--max-ticks`, `--ram`, `--uart-input`, `--unknown-mmio`,
  `--mmio-input`, `--snapshot-at`, `--guard-returns`, `--return-ok`, `--backtrace` (the
  last four taken by a fuzz run), the `--link` options, `--realtime`, `--monitor-script`,
  `--monitor-log`, `--max-time` with a tool, the monitor's `until`; coverage outside a fuzz
  run. Not built: a world reset, a `turns` command, `--trace link`'s `wire` and `remote`
  lines, the world's counts in `--stats`. *(read)*
- **Fuzzing a world:** no `--cov-machines`, no input route into another machine, no
  oracles of another machine beyond its stop, no fuzzing over a hub of other processes, no
  replay of the others. *(read)*
- **`UAM_NEED_ONE_MACHINE`** stays in the public enum with no user but `test_seal`.
  *(read)*
- **Request-and-reply windows** (a window answered by timed messages, so that its reader
  and owner can run on two threads) are not built; versioned pages were measured in step 9
  and not taken (`REDESIGN.md` 22.5). *(read)*

## Left open by step 9

The threaded runner (`REDESIGN.md` 22.17 has the detail; `docs/threads.md` is the guide).
Nothing here changes what a guest sees on a board of one machine or on a world under the
turn runner. Several harts in rounds on cycle clocks are cut-insensitive at a time limit
and deterministic on threads since the turn cuts (2026-12-23: a time limit pauses the
running hart inside its turn; `REDESIGN.md` 19.9, 23.19 "Turn cuts"). END_FIRST's contract
behind the stop is decided
(2026-12-21: kept, documented and warned of; on threads a snapshot is taken at a time
budget, not at a machine's stop; `REDESIGN.md` 22.17, `docs/threads.md`). Machines on cost
tables no longer overrun their grant (fixed 2026-12-21, `21acc19`: a hart on a cost table stops
before an instruction that would end past its time limit; `REDESIGN.md` 22.17,
`docs/clock.md`). Their stall count no longer depends on where runs are cut (fixed
2026-12-23: an idle that stops a run is gone on with by the next; `REDESIGN.md` 22.17).
Nor does the state at a pause depend on whether a timer due at the limit was armed before
the run or after it, as a message due at a bound is on threads (fixed 2026-12-23: the time
limit is tested before the barrier; `REDESIGN.md` 19.9, 22.17).

- **The determinism tester cannot see two orders:** END_FIRST's bound read again after the
  slots, and the heavy fence after a park's store (a store buffer's window, unreachable on
  x86-64). Planted by hand, both were missed; they rest on the reasoning in
  `src/machine/threaded_runner.c`. *(seen)*
- **Not run on an AArch64 host:** the AArch64 build passed the tester, `world-threads` and
  `world-run` only under user-mode emulation on x86-64, whose ordering is stronger. *(seen)*
- **Refused on threads:** an arbitrated or custom bus on two workers or more (decision 7's
  per-group condition is not built); the monitor, the gdb stub, host input, the fuzz
  harness and `uam_world_step`, `_step_until`, `_resume`. *(read)*
- **The bars of `tools/xbench.sh --threads` read 30 to 40 % lower on a loaded host** (eight
  machines exchanging messages 2.7 to 3.2 against 4.13 quiet and a bar of 4.0; a crossing
  event 160 to 176 ns against 97 quiet and a bar of 150). The figures of record are
  `REDESIGN.md` 22.11's, on a quiet host. *(seen)*
- **`--stats`' blocks translated and executed follow where turns are cut,** so they differ
  between runs on threads (the guest's counts do not). *(seen)*
- **No process-wide budget of workers:** a program running several threaded worlds at once
  can oversubscribe the host. *(read)*

## Left open by step 10a

The recorder and the media streams (`REDESIGN.md` 23.18 has the detail and the options;
`docs/record.md` is the guide). Nothing here changes a run that places no recorder,
replayer or media stream.

- **A presenter's frames on several harts in rounds are up to a quantum late** (the state at
  the first point between turns past their tick; passive timers, 23.19); a run of several
  harts that stops inside its first round shows none. Kept (the owner, 2026-12-25): a board
  lowers its quantum or presents from a guest event. *(seen)*
- **A replay cannot start from a snapshot cut before the log's first entry** (no place is
  written until a stream has entered something). Kept (2026-12-25). *(seen)*
- **`--on` and `--log-pc` hit counts are machine state**, so they change a replay's digest.
  Kept (2026-12-25): an instrument a run adds is part of it. *(seen)*
- **Open:** per-machine `--audio`, `--video` and `--input` (23.17). *(read)*
- **Not tested:** a big-endian host; a WAV past 4 GiB; the tone device on two-hart cycle
  clocks; `--input` with `--threads` end to end; `--record` of a host network port through
  `uam-run`. *(read)*

## Left open by step 10b

Bus timing (`REDESIGN.md` 23.18 has the detail and the options; `docs/clock.md` "Bus
timing" is the guide). Nothing here changes a run that places no bus timing, declares no
stall and arms no steal.

- **Accepted differences from the processors' documents:** the 6502's stack read at S, its
  taken branch's interrupt delay, BBR/BBS's second read, WAI/STP's cycles on the W65C02S,
  the 65C02s' halting kinds; the Z80's bus request landing at its own T-state and its
  unmodelled acknowledge. Deferred by the owner (2026-12-25) until a board that depends on
  one is built (`REDESIGN.md` 23.17). *(read)*
- **A hold is for every line:** a line raised after the poll holds the boundary for every
  line, one raised in time too (measured, `test_hold_every_line`); a hold per line needs
  the bus-timed ISAs' interrupt entries to leave held lines pending and the late lines in
  the `bus/HART` record. The boundary hold kept; a hold per line deferred by the owner
  (2026-12-26) until a board that depends on it is built (23.17). *(seen)*
- **Rules no test pins:** `steal_halts` without `OTHER` on the Z80;
  the threaded runner's hold of a boundary steal on a unit-cost hart. *(read)*
- **The allowance for declared stalls is blanket** (every access, RAM too, at its width's
  most calls into a declaring device): earlier stops at a limit; x86-64's entries are
  foreseen at a bound of 544 accesses of up to 8 bytes, so a stalling x86-64 hart on a cost
  table stops up to some 545 x 8 allowances early before an instruction that touches
  memory. Kept (the owner, 2026-12-25): it stops a machine earlier, never later. *(read)*

## Build and tools

- **Sanitizer builds do not link the ext-run and pkgconfig tests.** *(seen)*
- **`fuzz/cov_region.c` uses `__atomic_thread_fence`, which fails `-Werror=tsan`.** *(seen)*
- **Scripts in `tools/` run cross-built binaries without the exe wrapper.** *(seen)*
- **The `monitor` test fails now and then under load** (broken pipe in
  `monitor-check.py`); it passes alone. *(seen)*

## Redesign

`REDESIGN.md` section 12 is the order of work. Steps 1 to 9 are done (2026-12-06,
2026-12-08, 2026-12-10, 2026-12-13, 2026-12-15, 2026-12-17, 2026-12-19, 2026-12-20,
2026-12-21; step 7 for the F profile, V deferred), and step 10: 10a, the recorder and the
media streams (2026-12-22; the VGA presenter and `--video` on passive timers since
2026-12-23, after the turn cuts), and 10b, bus timing (2026-12-24, ABI 84: access offsets,
due timers before a device access, the sample point, declared stalls and steals, the 6502's
and the Z80's schedules, the stepped interpreter as their test; `docs/clock.md` "Bus
timing", `REDESIGN.md` 23.19). What step 4 left open is in `REDESIGN.md` 17.27, what step
5 left open (kept caches, several translations per pc, the refill path) in 18.12, what
step 6 left open (the cycle clock) in 19.22, what step 7 left open (the F profile) in
20.17, what step 8 left open (boards of several machines) in 21.17, what step 9 left open
(the threaded runner) in 22.17, what step 10 left open (the recorder, the media streams and
bus timing) in 23.18.
