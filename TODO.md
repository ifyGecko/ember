# TODO

What is left after step 3 of the redesign (2026-12-10, tree at `031de54`, ABI 51). The
fix round of 2026-12-06 (`git log 9c79d26..f952ea2`; measurements in `docs/jit-perf.md`,
"Changes of translation") and step 3 (`REDESIGN.md` 16.12) are the record of what was
closed. The design work is in `REDESIGN.md`.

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
- **`fres`/`frsqrte` flags and the invalid flag of ∞×0 with a NaN addend** were fixed from
  memory of the architecture text, not from a hardware trace: confirm against one. *(read)*
- **AHCI and NVMe do not save their signal levels in a snapshot.** *(read)*
- **Undefined behaviour:** a NULL pointer argument at `fuzz/mutate.c:756`. *(seen, UBSan)*
- **A leak in `tests/unit/test_core.c`, `test_subpage_cache`.** *(seen, ASan)*
- **The bench on `mips-ref` with `-o cpus=2` does not finish** (interpreter and JIT): the
  guest prints `bench: unexpected exception` and the run goes on, idle, until stopped;
  with one hart it finishes at once, and `rv32-ref`, `arm-ref`, `ppc-ref` and
  `x86_64-ref` finish with two. Not known whether the guest or ember. *(seen)*
- **Freeing a world before the host loop attached to it is a use after free:**
  `uam_host_destroy` tells the world it lets go (`uam_world_drop_host`). Only the order
  is documented (`uam/host.h`). *(read)*
- **`uam_machine_destroy` frees the line and port ends of every brick that is not a
  device or a wire** (harts, the `reset` and `stop` bricks, reset domains) before the
  devices' `destroy` ops run. *(read)*
- **`uam_machine_new` is not refused once the world is sealed,** as every other placing
  is (`UAM_ERR_SEALED`). *(read)*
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

## Build and tools

- **Sanitizer builds do not link the ext-run and pkgconfig tests.** *(seen)*
- **`fuzz/cov_region.c` uses `__atomic_thread_fence`, which fails `-Werror=tsan`.** *(seen)*
- **Scripts in `tools/` run cross-built binaries without the exe wrapper.** *(seen)*
- **The `monitor` test fails now and then under load** (broken pipe in
  `monitor-check.py`); it passes alone. *(seen)*

## Redesign

`REDESIGN.md` section 12 is the order of work. Steps 1 to 3 are done (2026-12-06,
2026-12-08, 2026-12-10); the next is step 4.
