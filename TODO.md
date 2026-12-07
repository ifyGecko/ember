# TODO

What is left after the fix round of 2026-12-06 (tree at `f952ea2`, ABI 37). That round
closed the earlier list's latent defects, instrument slots, thread hazards, the PowerPC FPU
check and the three speed items; `git log 9c79d26..f952ea2` is the record, and
`docs/jit-perf.md` ("Changes of translation") has the measurements. The design work is in
`REDESIGN.md`.

Every item says how it is known:

- **seen:** a run showed it (a sanitizer report, a counter, a failing build).
- **read:** the code was read and says this; no failing run was produced.

Reproduce before fixing, and add the reproducer as a test.

## Speed for operating-system guests

Measured with `tools/xbench.sh --os` (`tests/bench/os.c`); counters from `--stats`.

- **MIPS translates the same blocks again and again.** 336 016 blocks dropped in the
  workload: a user code page whose TLB entry a `tlbwr` evicted fails revalidation at lookup
  and its block is freed, then lifted again when the entry returns. Keeping the block and
  only missing would remove most of what MIPS still pays. *(seen)*
- **Links do not survive a privilege change.** 4.66 M link epochs on MIPS, about 81 k on
  PowerPC and 48 k on x86 in the workload: every system call and interrupt unlinks.
  *(seen)*
- **One block per address.** The translation cache holds one block per pc, so code run
  under two privilege keys (PowerPC with IR on and off, for one) is lifted again at each
  switch. Rare in the workload (7 drops). *(seen)*
- **Invalidations that name an address but still drop everything:** Book E `tlbwe` and
  `tlbivax`, AVR32 and Xtensa TLB writes, MIPS entries larger than 4 KiB, ARM's
  inner-shareable operations. *(read)*
- **Mode changes that keep the mappings but still invalidate:** MIPS `Status.ERL` and ASID
  changes, ARM `SCTLR.M`, x86 CR0/CR4/`EFER.NXE`, SMM entry and exit, A20M. Each may go
  only when every bit that changes an answer of `isa->translate` is in the privilege key.
  *(read)*
- **The data TLB is 4 sets, 128 KiB a hart** (`sizeof(uam_cpu)` went from 33 000 to
  131 312 bytes). 8 sets were not measured: the workload has at most 3 classes per ISA.
  Allocate on first use if many-hart machines feel it. *(seen)*
- **AArch64 hosts:** a probe of a set beyond 32 KiB costs one more instruction, and the
  round was timed on an x86-64 host only. Time it on AArch64 hardware. *(read)*

## Defects met on the way, not fixed

- **ARM inner-shareable TLB operations (c8, c3) reach only the processor that issued
  them.** *(read)*
- **A debugger's write to an x86 segment base does not recompute the privilege key or the
  code key** (gdb and monitor register writes to `cs.base`). *(read)*
- **`uam_arm_set_config` is not refused after the first run**, unlike the other models'
  setters (`uam_cpu_model_check`): ARM boards reconfigure on purpose and were left alone.
  *(read)*
- **`fres`/`frsqrte` flags and the invalid flag of ∞×0 with a NaN addend** were fixed from
  memory of the architecture text, not from a hardware trace: confirm against one. *(read)*
- **`nvme_destroy` frees its MSI-X tables only when on a PCI bus.** *(read)*
- **AHCI and NVMe do not save their signal levels in a snapshot.** *(read)*
- **Slots that still have one owner:** the guard observer, the chardev tap, the machine's
  reset hook. *(read)*
- **Undefined behaviour:** a NULL pointer argument at `fuzz/mutate.c:756`. *(seen, UBSan)*
- **A leak in `tests/unit/test_core.c`, `test_subpage_cache`.** *(seen, ASan)*

## Build and tools

- **Sanitizer builds do not link the ext-run and pkgconfig tests.** *(seen)*
- **`fuzz/cov_region.c` uses `__atomic_thread_fence`, which fails `-Werror=tsan`.** *(seen)*
- **Scripts in `tools/` run cross-built binaries without the exe wrapper.** *(seen)*
- **The `monitor` test fails now and then under load** (broken pipe in
  `monitor-check.py`); it passes alone. *(seen)*
- **The board skeleton in `skills/` teaches a process-global `static uam_heap *g_heap`;**
  heaps belong to their machine now. *(read)*

## Board code that is done by hand

What reference boards write themselves today and a framework should carry (`REDESIGN.md`
5.5, 5.7):

- function pointers between hart and interrupt controller (acknowledge and vector on x86,
  Z80, AVR32, AVR, 8051; the four-field request on MIPS);
- glue sinks with logic in them (a wired-OR from two levels, a line fanned out to every
  processor, interrupt pin remapping);
- ordering rules kept by convention (bind a link node before the first snapshot; whether
  machine-wide hooks may now precede the harts, which inherit processor 0's instruments
  when added, is unchecked). Configuring a CPU model after the first run is now refused,
  except on ARM;
- the tick rate stated by hand in three places (each timer device, the link node, host
  pacing).

## Redesign

`REDESIGN.md` section 12 is the order of work. Its first step, the three speed items, is
done; the next is its second.
