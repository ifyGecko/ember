# TODO

What is left after step 3 of the redesign (2026-12-10, tree at `031de54`, ABI 51). The
fix round of 2026-12-06 (`git log 9c79d26..f952ea2`; measurements in `docs/jit-perf.md`,
"Changes of translation"), step 3 (`REDESIGN.md` 16.12) and step 5 (`REDESIGN.md` 18.7)
are the record of what was closed. The design work is in `REDESIGN.md`.

Every item says how it is known:

- **seen:** a run showed it (a sanitizer report, a counter, a failing build).
- **read:** the code was read and says this; no failing run was produced.

Reproduce before fixing, and add the reproducer as a test.

## Speed for operating-system guests

Measured with `tools/xbench.sh --os` (`tests/bench/os.c`); counters from `--stats`.

- **Invalidations that name an address but still drop everything:** Book E `tlbwe` and
  `tlbivax`, AVR32 and Xtensa TLB writes, MIPS entries larger than 4 KiB, ARM's
  inner-shareable operations. *(read)*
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

- **ARM inner-shareable TLB operations (c8, c3) reach only the processor that issued
  them.** *(read)*
- **A debugger's write to an x86 segment base does not recompute the privilege key or the
  code key** (gdb and monitor register writes to `cs.base`). *(read)*
- **`fres`/`frsqrte` flags and the invalid flag of ∞×0 with a NaN addend** were fixed from
  memory of the architecture text, not from a hardware trace: confirm against one. *(read)*
- **AHCI and NVMe do not save their signal levels in a snapshot.** *(read)*
- **Undefined behaviour:** a NULL pointer argument at `fuzz/mutate.c:756`. *(seen, UBSan)*
- **A leak in `tests/unit/test_core.c`, `test_subpage_cache`.** *(seen, ASan)*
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

`REDESIGN.md` section 12 is the order of work. Steps 1 to 5 are done (2026-12-06,
2026-12-08, 2026-12-10, 2026-12-13, 2026-12-15); the next is step 6 as section 19
specifies it (the cycle clock). What step 4 left open is in `REDESIGN.md` 17.27, what
step 5 left open (kept caches, several translations per pc, the refill path) in 18.12.
