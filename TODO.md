# TODO

What is left after steps 1 to 11 and 16 of the redesign (2026-12-31, ABI 115). What was closed, and how, is
in `REDESIGN.md`: 16.12, 18.7, 19.17, 20.13, 21.12, 22.13, 23.19, 25.19 and 26.16 for steps 3, 5 to
11 and 16, 12.1 for the clean-up stage between steps 10 and 11;
measurements in `docs/jit-perf.md`. The design work is in `REDESIGN.md`.

Every item says how it is known:

- **seen:** a run showed it (a sanitizer report, a counter, a failing build).
- **read:** the code was read and says this; no failing run was produced.
- **not re-checked:** seen or measured when its step landed, and not repeated when this list
  was gone through on 2026-12-27; every other item was held to the code then.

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
- **The data TLB is 4 sets, 128 KiB a hart** (`sizeof(uam_cpu)` is 131 440 bytes, 33 000
  before them); a hart whose caches are kept adds 41 KiB of keep state. 8 sets were not
  measured: the workload has at most 3 classes per ISA. Allocate on first use if many-hart
  machines feel it. *(seen)*
- **AArch64 hosts:** a probe of a set beyond 32 KiB costs one more instruction, and the
  round was timed on an x86-64 host only. Time it on AArch64 hardware. *(read)*

## Defects met on the way, not fixed

- **Host input starves in a world whose machines nothing joins:** a machine that is always busy
  has a turn without end there, and the console or network port of one that waits is never asked
  for input. Any join ends the turns (`REDESIGN.md` 27.1). *(seen)*
- **The JIT's code is not the same from two compilers,** though every result is: some 980 calls in
  the lifters have two arguments that emit IR, and C leaves their order to the compiler
  (`REDESIGN.md` 27.2). Left for the owner: locals at each of them would make it the same. *(seen)*
- **`fres`/`frsqrte` flags and the invalid flag of ∞×0 with a NaN addend** were fixed from
  memory of the architecture text, not from a hardware trace: confirm against one. *(not
  re-checked)*
- **A snapshot from before the `places` record holds no region's place** (any ember before
  clean-up stage 4a, format 6 all the same): restored, every region goes to where sealing
  left it, and only a device or ISA that places its regions again from its own restored
  state is right (PCI's BARs, `bus_restore`; x86's APIC page, `x86_restored`). An older ember
  refuses a snapshot that holds a `places` record ("holds state for 'places'"). *(read)*
- **A replay of a log of format 1 with entries disagrees at its end** (exit 133), its entries
  all entered: format 2 made the streams' places part of the state, and the log's digests have
  none. So since 2026-12-22; `docs/record.md` says it. Kept (the owner, 2026-12-29;
  `REDESIGN.md` 25.16). *(seen)*
- **Two board registrations at once from two threads race** (`uam_board_register` reads
  the count and stores without a lock); the registry is documented as written before
  any world is sealed. *(read)*

## Found by the clean-up stage, not fixed

`REDESIGN.md` 12.1 has the detail.

- **FXSAVE writes MXCSR_MASK 0xFFBF** although DAZ is implemented
  (`isa/x86/x86_helpers.c`, `h_fxsave`). *(read)*
- **The fault address of a split access names the part that faulted on RISC-V only**
  (`uam_bus_fault_part`). *(read)*
- **Raw writes of Xtensa's LEND and LCOUNT through the register table** do not recompute the
  loop end in effect: the ISA has no `regs_written`. *(read)*
- **No test writes RFLAGS.VM through x86's debugger view,** which re-keys the hart. *(read)*
- **A world restored while a machine rests past its last limit** takes an event due at
  exactly that tick as late: the limit (`uam_sched.ran_to`) is in no snapshot. *(read)*
- **A board's own host code that arms a timer between runs** is not seen by a partial world
  restore unless it calls `uam_machine_note_changed`. *(read)*

## Left open by step 3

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
  *(not re-checked)*
- **The Z80 fuzz target's code shares a 64-byte line with a variable written every exec,**
  so its page's blocks are translated again every exec, on both clocks. *(not re-checked)*
- **A few bytes of padding at each chained exit move a fuzz target 0.92 to 1.00** (the
  6502's, on the instruction clock alone). *(not re-checked)*
- **A guest spinning on a jump-to-self that is not skipped, with no timer armed, runs
  until an instruction or time limit.** *(seen)*
- **`uam_sched_next` could be inlined** into the cycle run loop's deadline. *(read)*
- **The PowerPC and x86 ISA hot functions are not in the `UAM_HOT` group**
  (`src/include/uam/hot.h`); the group needs the default GNU ELF link script, and other
  linkers and Mach-O are untested. *(read)*
- **Not modelled:** the clocks of interrupt entry on every ISA (on a bus-timed 6502 or Z80
  too: its pushes and vector reads are made at the boundary, and the time limit does not
  foresee their stalls, `REDESIGN.md` 23.18), the CIP-51's
  clock-control register and interrupt latency, AVRxt's extra clocks for data in
  NVM-mapped space; the monitor's `hart` shows no cycles (its `status` does). *(read)*
- **No PIC kernel in the bench, and no timing on AArch64 hardware or macOS** for any
  cycle-clock figure. *(read)*

## Left open by step 7

The F profile (`REDESIGN.md` 20.17 has the detail). Nothing here changes what a guest
sees.

- **The interpreter's packed SSE float** (the `vflt` kernel) runs at 1.09 of the runner
  before step 7, against a bar of 1.0: four lanes cost four calls and their `GET`s and
  `PUT`s where the helper made one call. An interpreter pass that forwards a `PUT` to the
  `GET` reading it, or a packed F op, would close it. *(not re-checked)*
- **`FTOI` is not a host instruction** on the x86-64 JIT: the `cvt` kernel's native time
  is 0.61 of its reference path's, against a bar of 0.5. *(not re-checked)*
- **`x86_sse_check`, called by each block's first float instruction,** is the largest
  cost left in the scalar SSE kernels on the JIT. *(not re-checked)*
- **x86's `dsqdiv` kernel moved about 0.5 % slower with the directed modes** (`a0e4203`);
  unexplained. *(not re-checked)*
- **No MIPS or PowerPC F op is a host instruction:** every one reports, and the pass that
  would clear a report a later one overwrites was not built. *(read)*
- **Host instructions on AArch64** (stage F8) wait for hardware to run `test_fp_host` and
  the bars on. *(read)*
- **The per-form `--time` check through lifted code** was run for Xtensa only, not for
  SSE, MIPS or PowerPC. *(read)*
- **The lifted pins reach the native path's fallback more than the path itself:** each
  case starts from a fold, so the accumulator lacks INEXACT and ROUNDED_UP and the op goes
  to the core. `test_fprofile` and `test_fp_host` cover the kept path. *(read)*
- **PowerPC `fsel`, on the helper, summarises FEX and VX again:** a guest cannot see it
  (every guest write of the FPSCR leaves it summarised; clean-up stage 5 compared `mffs`
  around `fsel.` over 400 FPSCR states, no difference); only an FPSCR a board or debugger
  wrote unsummarised changes. *(seen)*
- **`FCMP` is not a compare-logging source,** so float compares give the fuzzer's
  input-to-state stage nothing. *(read)*
- **`cycles_pic` takes more than ten minutes under AArch64 user-mode emulation.** *(not
  re-checked)*

## Left open by step 8

Boards of several machines (`REDESIGN.md` 21.17 has the detail; `docs/world.md` is the
guide). Nothing here changes what a guest sees on a board of one machine.

- **Remote windows:** one reader per owner; no window onto a device, ROMD or MMIO region;
  no cycles. *(read)*
- **Refused on a world:** `-n`, `--max-ticks`, `--ram`, `--uart-input`, `--unknown-mmio`,
  `--mmio-input`, `--snapshot-at`, `--guard-returns`, `--return-ok`, `--backtrace` (the
  last four taken by a fuzz run), the `--link` options, `--realtime`, `--monitor-script`,
  `--monitor-log`, `--max-time` with a tool, the monitor's `until`; coverage outside a fuzz
  run. Not built: a world reset, a `turns` command, `--trace link`'s `wire` and `remote`
  lines, the world's counts in `--stats`. *(read)*
- **Fuzzing a world:** no `--cov-machines`, no input route into another machine, no
  oracles of another machine beyond its stop, no fuzzing over a hub of other processes, no
  replay of the others. *(read)*
- **Request-and-reply windows** (a window answered by timed messages, so that its reader
  and owner can run on two threads) are not built; versioned pages were measured in step 9
  and not taken (`REDESIGN.md` 22.5). *(read)*

## Left open by step 9

The threaded runner (`REDESIGN.md` 22.17 has the detail; `docs/threads.md` is the guide).
Nothing here changes what a guest sees on a board of one machine or on a world under the
turn runner. On threads a snapshot is taken at a time budget, not at a machine's stop
(END_FIRST's contract, decided 2026-12-21, `docs/threads.md`).

- **The determinism tester cannot see two orders:** END_FIRST's bound read again after the
  slots, and the heavy fence after a park's store (a store buffer's window, unreachable on
  x86-64). Planted by hand, both were missed; they rest on the reasoning in
  `src/machine/threaded_runner.c`. *(not re-checked)*
- **Not run on an AArch64 host:** the AArch64 build passed the tester, `world-threads` and
  `world-run` only under user-mode emulation on x86-64, whose ordering is stronger. *(not
  re-checked)*
- **Refused on threads:** an arbitrated or custom bus on two workers or more (decision 7's
  per-group condition is not built); the monitor, the gdb stub, host input, the fuzz
  harness and `uam_world_step`, `_step_until`, `_resume`. *(read)*
- **The bars of `tools/xbench.sh --threads` read 30 to 40 % lower on a loaded host** (eight
  machines exchanging messages 2.7 to 3.2 against 4.13 quiet and a bar of 4.0; a crossing
  event 160 to 176 ns against 97 quiet and a bar of 150). The figures of record are
  `REDESIGN.md` 22.11's, on a quiet host. *(not re-checked)*
- **`--stats`' blocks translated and executed follow where turns are cut,** so they differ
  between runs on threads (the guest's counts do not). *(not re-checked)*
- **No process-wide budget of workers:** a program running several threaded worlds at once
  can oversubscribe the host. *(read)*

## Left open by step 10a

The recorder and the media streams (`REDESIGN.md` 23.18 has the detail and the options;
`docs/record.md` is the guide). Nothing here changes a run that places no recorder,
replayer or media stream.

- **A presenter's frames on several harts in rounds are up to a quantum late** (the state at
  the first point between turns past their tick; passive timers, 23.19); a run of several
  harts that stops inside its first round shows none. Kept (the owner, 2026-12-25): a board
  lowers its quantum or presents from a guest event. *(not re-checked)*
- **A replay cannot start from a snapshot cut before the log's first entry** (no place is
  written until a stream has entered something). Kept (2026-12-25). *(seen)*
- **`--on` and `--log-pc` hit counts are machine state**, so they change a replay's digest.
  Kept (2026-12-25): an instrument a run adds is part of it. *(seen)*
- **Open:** per-machine `--audio`, `--video` and `--input` (23.17). *(read)*
- **A link node on an outside hub that keeps time is not recorded** where its machine has several
  harts on cycle clocks or is one of several of a world (`REDESIGN.md` 25.19, S7): refused by
  name. Recording such a run needs the waits for grants out of the harts' turns. *(read)*
- **Not tested:** a big-endian host; a WAV past 4 GiB; the tone device on two-hart cycle
  clocks. *(read)*

## Left open by step 11

Slots, the I2C and SPI buses, the media base and recording at the link node (`REDESIGN.md` 25.18
has the detail; `docs/slots-buses-media.md` and `docs/record.md` are the guides). Nothing here
changes a run that places none of them.

- **A link node on a hub that keeps time:** the item above. *(read)*
- **A second snapshot of a recording can lack a message** read from the hub after a snapshot at
  the same tick; a replay from it is right, a run resumed from it on a live exact hub is not.
  *(read)*
- **Recording a message costs more than its bar:** its place's hash goes byte by byte, as log
  format 4 has it. Accepted (the owner, 2026-12-29); a hash by words, which needs format 5, waits
  until recording heavy message traffic is a real need (`REDESIGN.md` 25.17). *(seen)*
- **A recording of a world ended by the monitor's `quit` has no bound,** so its replay may not end
  by itself. *(seen)*
- **A change asked for as a recording ends,** of a machine asleep with nothing armed: the replay
  stops by its time limit, the recording as a deadlock; the digests agree. *(read)*
- **Not modelled,** each with the rule that reopens it (`REDESIGN.md` 25.17): several I2C
  controllers, clock stretching, lines driven bit by bit, PCI hot-plug, AHCI, NVMe and IDE on
  the media base, parts for the buses.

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
- **Rules no test pins:** `steal_halts` without `OTHER` on the Z80. *(read)*
- **The allowance for declared stalls is blanket** (every access, RAM too, at its width's
  most calls into a declaring device): earlier stops at a limit; x86-64's entries are
  foreseen at a bound of 544 accesses of up to 8 bytes, so a stalling x86-64 hart on a cost
  table stops up to some 545 x 8 allowances early before an instruction that touches
  memory. Kept (the owner, 2026-12-25): it stops a machine earlier, never later. *(read)*

## Left open by the vector, SPU and 3D work

Merged 2026-12-29, `REDESIGN.md` 20.18.

- **Nothing of it was timed or run on AArch64 hardware** (user-mode emulation only): neither the
  native V ops nor `src/gfx`, whose promise of equal pixels rests on binary32 arithmetic. *(read)*
- **Two forms of `msum` are calls on x86-64**, and without AVX2 shifts by a register of 32- and 64-bit
  lanes: 6 to 8 ns where the SPU's former 64-bit ops took 2. *(seen)*
- **`xswd` on the SPU got slower in a chain,** 1.18 to 1.38 ns. *(seen)*
- **Lane compares are no compare-logging source**: `vcmpequb` or `ceqb` gives the fuzzer nothing;
  the SPU's word compares do. *(read)*
- **A block with a V op is no wait loop to skip.** The SPU's usual loops have none. *(read)*
- **The SSE integer forms could be V ops** (x86's `vint` kernel is all helper calls). *(read)*
- **`UAM_JIT_VCONSTS` is full** (32 constants of the x86-64 V code): the next one needs a larger
  pool. *(read)*
- **The interpreter's speed still moves by some 4 % with its place in the executable** (six places a
  whole number of 64-byte lines apart, GCC 14.2, `src/exec/interp.c`), and no test times it: after a
  change there run `tests/bench` on the interpreter with several copies of both runners. *(seen)*
- **The interpreter's cycle, bus and stepped forms keep one jump for all ops**, which the instruction
  clock's form no longer has (`NEXT_OP`, 8 to 11 % faster): not tried there. *(read)*

Not modelled, not done:

**64-bit PowerPC.** One model, the classic environment of Version 2.01; no 64-bit Book E. No
hypervisor resources: `MSR[HV]` reads 1, no logical partitions, no real-mode offset. Pages larger
than their segment's base size. Instructions of later versions (`popcntb` on) are illegal. Which
large pages exist, and their bits in an entry, are the board's configuration. Instruction timing.

**The vector facility.** Complete but for the data-stream touches, which do nothing. The estimates
(`vrefp`, `vrsqrtefp`, `vexptefp`, `vlogefp`) are more exact than a processor's: a guest that depends
on their exact bits differs. Float is a helper call an instruction.

**The V profile.** Integer lanes only; no 128-bit memory access (two of 64 bits); users are PowerPC
and the SPU. Nothing with a predicate or a vector length.

**The SPU.** The estimates' tables are ember's own, within the documented accuracy. No instruction
timing, no isolation, no special-purpose registers. Float is a helper call an instruction, and the
slowest thing about it (`jit-perf.md`). gdb needs a client that takes the stub's register
description; there is no SPU compiler among the tools.

**The memory flow controller.** Its addresses are translated by whoever a board joins to its port
end `map`; there is no segment or page table of its own. Nothing of CBEA 8 and the privileged
chapters, which are a board's. Transfers do not overtake each other and take no time by size. Class
identifiers are ignored.

**`ppc64-spu-test`** is a test board, no reference: its map of local stores and problem-state
registers is its own. A coverage map does not say which group of harts a bucket is of. With `--quantum 1` no reservation survives a turn.

**The 3D library.** Triangles only; no 3D textures, vertex-stage textures, depth-compare textures,
anisotropy, logic operations, or targets of binary16, one or two components; one set of blend
equations. One thread, written to be right. A device model for a particular GPU, and the
translation of its microcode to `uam/gfx_ir.h`, is a board project's. `gfx.md`, "Later stages".

**The capture stream.** Version 1 of its format. Outside snapshots and recordings: after a restore
the device sends the memory again. A lost reader ends the stream, not the run.

**The viewer.** OpenGL through EGL, SDL2 for the window; no Vulkan. Tested with a
software driver only; what GLSL leaves to a driver is listed in `gfx-view.md`. A shader with long
loops can hold a GPU until its driver steps in.

## Build and tools

- **Scripts in `tools/` run cross-built binaries without the exe wrapper.** *(seen)*
- **The `monitor` test fails now and then under load** (broken pipe in
  `monitor-check.py`); it passes alone. *(not re-checked)*

## Redesign

`REDESIGN.md` section 12 is the order of work. Steps 1 to 11 and 16 are done (step 7 for the F
profile; the V profile came later, 20.18), and the clean-up stage before step 11 (12.1). What each left open: step 4 in 17.27,
step 5 in 18.12, step 6 in 19.22, step 7 in 20.17, step 8 in 21.17, step 9 in 22.17, step
10 in 23.18, step 11 in 25.18, with 23.17 and 25.17 for what is deferred and the rule that
reopens each.

Step 16 is done (section 26; ABI 116 with the rulings of 2026-12-31): calls answered, device address translation, fuzzing
by hart, input events and waits for tools and programs. What is open is in 26.15; what is deferred, with the
rule that reopens each, in 26.14.

Step 15, high-level emulation (section 24), begins with a study.

Deferred by the owner: steps 12, 13 and 14 until a real need; a hold per
interrupt line and the 6502's and Z80's chip-exact items until a board depends on one; a
seeded interleaving of harts and compare logging of floats. Registers named by the state an
access moves: not taken.
