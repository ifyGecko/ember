# TODO

Findings from the design research of 2026-12-03 (tree at `e53571e`). The design work itself
is in `REDESIGN.md`; this file holds what can be done, or must be checked, without it.

Every item says how it is known:

- **read:** the code was read and says this; no failing run was produced.
- **inferred:** follows from what was read; the consequence itself was not seen.

Nothing below has been reproduced. Reproduce before fixing, and add the reproducer as a
test.

## Latent defects

### Translated code and invalidation

- **Adding a region does not unlink chained translations.** `add_region`
  (`src/core/bus.c:63`) calls `tlb_flush` only. `map_changed` (`src/core/bus.c:936`), used
  by region enable and move, also calls the code-write hook, with the comment "chained
  translations bypass the lookup that would revalidate them". So a region mapped while the
  machine runs leaves direct block-to-block links in place. *(read; effect inferred)*
  Fix: `add_region` goes through `map_changed`.
- **Adding a region or a watch from inside a block does not end the block.** Neither
  `add_region` nor `uam_bus_add_watch` (`src/core/bus.c:232`) requests an exit, so the rest
  of the running block keeps its inline data-TLB entries; only chaining stops. *(inferred)*
- **Discarding translations from inside a running block frees what the interpreter is
  reading.** `uam_tcache_flush` (`src/exec/tcache.c:44`) frees block IR at once. A device or
  helper that adds a hook, a pass or coverage mid-block triggers it. Native code survives in
  its arena; the interpreter's `blk->insn` does not. *(inferred)*
- **x86: the CS base is baked into a block and is in no cache key.** The lifter captures it
  (`isa/x86/x86_lift.c:1002`) and uses it for relative-branch IP wrap and the I/O-restart
  RIP (`isa/x86/x86_lift_ops.c:317`, `:373`). It is not part of the privilege key, and
  `x86_seg.c` does not invalidate on a CS load. The same linear pc reached under another CS
  base reuses the block. Effect limited to 16/32-bit IP wrap and SMM I/O restart. *(read;
  effect inferred)*
- **CPU model setters change what lifters emit and flush nothing.** `uam_<isa>_set_config`
  on MIPS, ARM, 6502, 8051, AVR, PIC, AVR32, and `uam_z80_set_io_decode`, are plain struct
  copies. Safe only because every board calls them before the first instruction; nothing
  enforces that. *(read)* Fix: refuse after the first run, or flush.

### Executor and harts

- **`run_smp` tests the slice's processor for `switch_in` and then calls processor 0's**
  (`src/exec/run.c:1232`). Harmless while every processor of a machine has one ISA. *(read)*
- **The bus has one code-write hook slot.** `uam_exec_init` sets it to the last executor
  initialised (`src/exec/run.c:106`); `uam_machine_add_cpus` overwrites it with the fan-out
  (`src/machine/machine.c:316`). An executor added by another path takes it silently.
  *(read)*
- **A hart added after the first run is not JIT-enabled, traced, hooked or covered** until
  the next `uam_exec_run`: `sync_settings` runs once (`src/exec/run.c:1185`). *(read)*

### Devices, signals, snapshots

- **Reconnecting a signal leaves the old sink at its last level.** `uam_signal_connect`
  replays the level into the new sink (`include/uam/signal.h:33`); there is no disconnect.
  *(read)*
- **Device `destroy` ops are not required to cancel their timers.** `uam_machine_fini`
  relies on `uam_sched_cancel_all` first (`src/machine/machine.c:125`). Fine at teardown;
  wrong for any removal of one device. *(read)*
- **The snapshot's device-table cache is keyed on list head and count**
  (`src/machine/snapshot.c:683`). It cannot see a swapped device that is not the head.
  Harmless while devices are never removed. *(read)*
- **Dirty tracking cannot be turned off once on:** `bus->track_dirty` is only ever set
  (`src/core/bus.c:1014`, `:1041`). *(read)*
- **Disk contents are outside snapshots** (`include/uam/blockdev.h:11`), and so is flash
  write-through under `-o persist`. A fuzz restore then does not undo writes to a backend
  that is not opened volatile. *(inferred; check what the fuzz harness opens)*

### Instruments competing for one slot

One owner each, so the second user loses silently: the bus's device observer and DMA
observer (`include/uam/bus.h:211`, `:213`); the hart's observer; the exception hook and the
interrupt hook, both taken by the fuzz harness (`include/uam/fuzz.h:30`); the origin
provider, one per process (`src/core/common.c:12`). *(read)* Which pairs of tools collide
in practice has not been worked out.

### Determinism across hosts

- **The PowerPC FPU helpers compute on the host's FPU** (`isa/ppc32/ppc_fpu.c`:
  `fesetround`, `fetestexcept`). Whether results and flags match between x86-64 and AArch64
  hosts is unchecked. *(read)*

## Speed for operating-system guests

Three changes to the default path that alter no guest-visible result (`REDESIGN.md` 5.2).
Measure an OS guest before and after each.

- **A data TLB per privilege level.** Today every change of privilege clears the data TLB
  at the next JIT entry (`src/exec/jit.c:1256`, `key_priv`): each system call and
  interrupt. Blocks are translated per level already, so the probe can address its level's
  table as a constant.
- **Invalidating one page drops one page.** x86 `INVLPG`, ARM's per-address operations and
  a MIPS TLB write all go through `uam_cpu_xlate_changed`, which drops everything. Add an
  entry point that names an address.
- **Mode changes that keep the mappings do not invalidate.** PowerPC exception entry and
  return go through the full invalidation: two per interrupt.

## Thread hazards

Process-global state that two machines on two host threads would race on (`REDESIGN.md`
5.8 has the full list): the origin provider; the list of every PowerPC hart
(`isa/ppc32/ppc_system.c:133`); the list of guarded heaps; the monitor's offered commands
and scratch cursor; the network backends' static receive buffers; the Xtensa decoder's
lazily built index; `strtok` in the rule parser. None matters on one thread. *(read)*

## Board code that is done by hand

What reference boards write themselves today and a framework should carry (`REDESIGN.md`
5.5, 5.7):

- function pointers between hart and interrupt controller (acknowledge and vector on x86,
  Z80, AVR32, AVR, 8051; the four-field request on MIPS);
- glue sinks with logic in them (a wired-OR from two levels, a line fanned out to every
  processor, interrupt pin remapping);
- ordering rules kept by convention (configure a CPU model after the machine exists and
  before the first reset; machine-wide hooks only after the harts; bind a link node before
  the first snapshot);
- the tick rate stated by hand in three places (each timer device, the link node, host
  pacing).

## Redesign

`REDESIGN.md` section 12 is the order of work. Its first step is the three speed items
above.
