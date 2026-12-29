# JIT performance: measuring it, and where it stands

This note is about the native backend: its host-independent core (`src/exec/jit.c`: the
analyses, the arena, linking) and its code generators, `src/exec/jit_x86.c` for x86-64 and
`src/exec/jit_a64.c` for AArch64. It covers the tools for measuring the JIT, a log of what
each change bought, and how the guest ISAs compare. The log was measured on x86-64 and names
x86-64 registers; the AArch64 code generator emits the same design op for op (one
add and an untaken branch per instruction, the same register allocation, flag fusion,
deferred writes, data-TLB probes, code-page store stubs and chaining), so every step there
applies to both. When the core was split out of `jit_x86.c`, the x86-64 code stayed
identical: every block of every self-test has the same size and region offsets in the op
map.
Ember's own reference measure is the cross-ISA benchmark in `tests/bench` ("Parity
across ISAs" below): every change is judged on all guests at once with it.

How to read it. "Measuring" is the tools, and is current. "Log" is one row per step, in
order, with the newest last; the sections "After step N" under "Parity across ISAs" give
each step's figures on the bench, and the last of them is where the JIT stands now.
"After step 8c" is a snapshot from that step, kept for its profile. "Not done yet", at
the end, is the open list. The words the log uses for the JIT's parts (a block's exit
*slot* and the *epoch* that invalidates links, the *bridge* from native code to C for a
slow load or store, the *stop stub* an instruction's check branches to, the *data TLB*
the inline memory path probes, the *chain budget* that bounds jumps from block to block,
`code_gen` and the *tcache*, the translation cache) are explained in
[`architecture.md`](architecture.md), section 6 (the bullets "JIT block chaining" and
"Stores next to code"), and at the top of `src/exec/jit.h`.

## Measuring

### `--stats`

With `-s`/`--stats`, `uam-run` prints these lines besides the block counters:

```
stats: time=3.921s instructions=1000000000 MIPS=255.0 translate=0.157s ir ops lifted=... final=... code bytes=...
stats: jit calls eval=... load=... store=...
stats: translation changes=... blocks dropped=... data-tlb flushes=... fills=... link epochs=...
stats: xlate switches=... full=... pages=... pages-code=... pages-unbounded=... isa-walks=... dtlb-page-drops=... dtlb-kept=...
stats: tcache remaps-held=... remaps-failed=... dropped-key=... dropped-code=... replaced=... flushes=... full-flushes=... max-blocks=...
stats: links epochs-xlate=... epochs-tc=... epochs-key=... unlinks=... links=... slot-links=... dtlb-handoffs=... arena-flushes=...
stats: helper calls=... x86_sse=... x86_sse_check=... ...
```

- `time` is the host wall time of the run. `instructions` is the guest instructions it
  retired, and `MIPS` is the ratio of the two.
- `translate` is host time spent turning guest code into blocks: lift, verify,
  optimize, passes and compile.
- `ir ops lifted` / `final` count IR instructions as the lifter produced them, and
  after the optimizer and passes.
- `code bytes` is the native code the JIT emitted.
- `jit calls` count calls from native code into C:
  - `eval`: pure ops the JIT does not inline, run by the interpreter's evaluator
    (`ir_eval.h`).
  - `load` / `store`: accesses that missed the inline data-TLB path, such as MMIO, a
    page not yet cached, or a page-crossing access.

- The last line is what changes of translation cost, for a guest that runs an operating
  system: `translation changes` counts the moves of `cpu->xlate_gen` (every
  `uam_cpu_xlate_changed`, a `uam_cpu_xlate_changed_page` under translated code, and a
  `uam_cpu_xlate_appeared_page` while a block that stopped at a failed fetch is cached),
  `blocks dropped` the translated blocks found stale at lookup (and translated again if
  they run again), `data-tlb flushes` flushes of the JIT's data TLB (all its sets, or
  the set of one privilege class handed to another), `fills` the entries the JIT made in
  it after an access through the bridge, and `link epochs` how often the JIT dropped
  every link between blocks (on a hart whose caches are kept, every link but those
  between blocks a change of translation left in place).
- The next three lines take those apart (REDESIGN 18.5). They are counted always, on
  paths that are already slow (a change of translation, a lookup that finds a stale
  block, a link, an arena flush), never on a path native code or the interpreter's loop
  takes per instruction, and printed only here:
  - `xlate`: `switches` address-space switches (the x86 CR3 load and task switch, the
    classic PowerPC `mtsr`/`mtsrin`, the MIPS ASID change); `full` full changes
    (`uam_cpu_xlate_changed`); `pages` page changes (`uam_cpu_xlate_changed_page`),
    `pages-code` those that moved `xlate_gen` because the page may hold translated code,
    and `pages-unbounded` those that moved it only because a block that cannot be
    remapped was cached; `isa-walks` the page-table walks of the ISA's own cache (x86's
    walk cache, PowerPC's software TLB) on a miss; `dtlb-page-drops` the JIT data-TLB
    entries page changes dropped; `dtlb-kept` the entries switches kept, in the sets they
    visited (0 on a hart whose caches are not kept, `--caches kept`; step 7 below).
  - `tcache` (a pc keeps up to eight blocks: those of other privilege levels, modes and
    address spaces stay): at a lookup that finds only blocks of another `xlate_gen`,
    `remaps-held` the revalidations that kept one and `remaps-failed` the lookups that
    kept none (its pages moved or are gone; the blocks stay for the space they belong
    to), with blocks that can never be revalidated, dropped; `dropped-key` blocks dropped
    for another key (none now) and `dropped-code` for a code write; `replaced` blocks
    freed at insertion because their pc held its most; `flushes`
    whole-cache flushes, `full-flushes` those because the cache was full; `max-blocks`
    the most blocks it held (the largest of the processors').
  - `links` (with `--jit`): `link epochs` by cause, `epochs-xlate` (a move of
    `xlate_gen`), `epochs-tc` (of the translation cache's generation) and `epochs-key`
    (of the key; the first epoch counts here); `unlinks` direct links unpatched,
    `links` direct links made, `slot-links` jump-table and computed-exit entries made;
    `dtlb-handoffs` data-TLB sets handed to another privilege class; `arena-flushes` code
    arena recycles.
- `helper calls` (printed last, not when fuzzing) is the number of `HELPER` ops the run
  executed, then each helper by name, most called first, the harts of one ISA added up.
  Only a run with `--stats` counts them (`uam_machine_count_helpers`; one pointer test per
  `HELPER` op otherwise): it shows where a guest leaves translated code for C, such as the
  float and vector forms left on helpers (REDESIGN 20.10). F ops are not helpers and are
  not counted.

 IR-op, code-byte and jit-call counters are in `uam_exec_stats` (`uam_machine_get_stats` sums the processors); time, instructions and MIPS are computed by the runner.

### Profiling native code

`perf record` cannot name samples in JIT code by itself, because that code lives in an
anonymous mapping. Two runner options describe it:

- **`--perf-map`** (env `UAM_PERF_MAP=1`) writes `/tmp/perf-<pid>.map`, one line per
  compiled block, after one `uam:code-store-stubs` line: `start size uam:<isa>:0x<guest pc>`. `perf report` then names samples
  by guest block.
- **`--jit-opmap FILE`** (env `UAM_JIT_OPMAP=FILE`) appends, for each compiled block, the
  code offset where each region starts and the IR instruction it came from:

  ```
  B <code addr> <size> <guest pc> <isa>
  M <offset> <kind> <insn index> [<mnemonic>.<width>[@<reg offset>]] [0x<guest pc> on an imark]
  ```

  The kinds are:
  - `op`: the IR instruction itself. For an `imark` this is the per-instruction
    interrupt/deadline check.
  - `imark-pc`: the icount increment.
  - `stub`: the out-of-line IMARK stop stubs.
  - `replay`: deferred writes and the ops they need, on a cold path.
  - `code-st`: the store probe of a page holding code.
  - `slow`: the bridge path of a load or store.
  - `chain`: the block-to-block link check.
  - `prologue`, `epilogue`, `slots`.
  - `R` marks an arena recycle: addresses after it are reused.

Both are cheap enough to leave on in a timed run.

- **`--jit-code FILE`** (env `UAM_JIT_CODE=FILE`) writes the native code itself, each
  block as the JIT places it:

  ```
  block cpu<n> <isa> pc=0x<guest pc> priv=<level> key=0x<code key> bytes=<size>
    <hex bytes, 32 a line; a host address placed as an immediate is written {its name}>
  slots at 0x<offset>: 0x<exit offset> / - ...
  ```

  A block left to the interpreter is written `... interpreted`, an arena recycle `arena
  recycled`. The callee of every helper call is written by name and the link slots as
  emitted, before they are patched, so nothing depends on where the arena or the library
  was mapped: two builds that emit the same code write the same file. That is the
  emitted-code check, `tools/identity.sh code REF` (below). Not meant for timed runs.

`tools/jitprof.py` joins a perf profile with the op map:

```
uam-run ... --jit --jit-opmap ops.txt                              # under perf record -o perf.data
uam-run ... --jit -t ir 2> ir.log                                  # separate run: printing IR is slow
tools/jitprof.py --opmap ops.txt --perf perf.data --ir ir.log
```

It prints:
- the share of samples in native code by region and by IR opcode;
- the hottest C functions, which are the bridges, device models and run loop;
- the hottest blocks with a per-block breakdown, and the IR of the top few.

Runs are deterministic, so the IR from a second run matches the profiled one.

### Timing

`tools/jitbench.sh --runs N --label NAME -- COMMAND...` runs a command N times and
prints one tab-separated row:
- median wall time and MIPS;
- host instructions per guest instruction, when `perf stat` has hardware counters;
- the translation and `jit calls` statistics;
- a hash of the guest console output, so two builds can be checked for identical guest
  behaviour.

On a VM without a PMU the host-instruction column is `-`; use the median time there.

Two builds differ by more than their code. **Byte-identical copies of one runner file
time differently**: on the MIPS operating-system image, eight fresh copies of one build
spread over 3 % and a ninth was 8 % slower, each stable over runs (the physical pages the
file got decide it; no number of rounds removes it). Compare several fresh copies of each
runner, at least four a side, interleaved. **Code placement** moves a guest that leaves
native code often (a software-refilled TLB) by a few per cent with every function it runs
the same: the run's hot path (the run loop, the JIT's entry, bridges and linking, the
translation cache, the bus's slow paths, the scheduler's next deadline, MIPS's TLB and
exception code) is placed together, ahead of the rest of the code, by `UAM_HOT(key)`
(`src/include/uam/hot.h`; an ELF link with the default GNU link script sorts those
sections, other linkers and Mach-O are untested), so its layout changes only with it. A
function a profile shows hot on that path belongs in the group; to tell placement from
work, time the reference with the same shift of code (a pad) and compare.

### Checking a change

A change to the JIT is checked before it is timed:
- `meson test -C build` runs every firmware self-test on the interpreter and the JIT, and
  `test_jitdiff`, which runs random and hand-written blocks on both backends (and at
  `UAM_JIT_REGS=1`, so that values spill) and compares the whole state;
- `meson compile -C build jitdiff-soak` is the same differential test at length
  (`-Djitdiff_blocks=N` random blocks per seed, default 200000);
- `meson test -C build --suite bench` requires the host build's checksums from the bench on
  every guest, interpreted and compiled, and from every variant of the operating-system
  workload below;
- `tools/identity.sh base REF` runs every row of the snapshot table on REF's runners and
  the tree's, interpreter and JIT, and compares what the guest sees (console, hart state,
  `--state-digest`); `tools/identity.sh code REF` runs every row and every operating-
  system variant (at 64 rounds) on the JIT with `--jit-code` and `--stats` at REF and in
  the tree and compares the code: equal when a change emits the same native code. REF
  needs `--jit-code` for `code` (`--state-digest` for `base`); an older REF is refused,
  so for it build REF with the commit that added `--jit-code` applied and use
  `identity.sh code-record RBUILD DIR` and `identity.sh compare`. Both runs take the tree's
  table: a row REF's table lacks is still run on both and its differences are marked
  `new row:` (listed after the rows of both tables), and a row only REF's table has is
  named as vanished (not run).
- a change to V ops or their native code needs `vprofile*`, `jitdiff*`, `ppc_vec*` and `vop-enc-*`
  (every encoding read back by a disassembler), which `meson test` runs at each level of the host
  (`UAM_JIT_VNATIVE=N` lowers it, 0 for calls only);
- a change to F ops (the core's entry points, an FPU's lifting, the x86-64 JIT's host
  instructions) also needs `fprofile`, `fp_host` and the FPU pins' `*-lifted-*` tests,
  which `meson test` runs; `build/tests/test_fp_host --cases N` runs the host
  instructions' test at length, `UAM_JIT_FNATIVE=0` in the environment turns them off
  (every F op on the core's call) and `UAM_JIT_BASELINE=1` leaves `FMA` on the call.

`tools/xbench.sh --os` times the operating-system workload (`tests/bench/os.c`): a small
kernel and user processes on mips-ref, x86_64-ref, ppc-ref and ppc64-ref. The default
(`os-mips`, `os-x86`, `os-ppc`, `os-ppc64`) has two processes, as below. Each process touches a
word in each of 192 data pages in user mode, then makes a system call in which the kernel
touches 128 pages of its own; every 8th round the kernel moves one of the process's pages
to another frame and invalidates that one page, every 64th round it switches address
space, and a timer interrupts throughout. On MIPS the TLB is refilled in software (16
entries for 98 page pairs: a refill every few accesses), x86 uses 4-level page tables with
SYSCALL/SYSRET, INVLPG and CR3 reloads, PowerPC BATs and a hashed page table with MSR[IR],
[DR] and [PR] switched on every exception entry and `rfi` (at 64 bits an SLB entry per
segment in place of the BATs, and a switch replaces the process's); the x86 kernel maps itself
with global pages (CR4.PGE), as a kernel without page-table isolation does. The bare-metal
bench never changes privilege; this one does it some 20 000 times per run, so it shows what
those changes cost.

Its shape is set at build time (`os.c`'s head lists the parameters), and `--os` runs these
variants of it too, each checked against its own host build (`tests/bench/meson.build` has
their parameters; all but the default run 5000 rounds a process, `--os-rounds` sets every
variant's):

| variant | processes | a switch every | data pages (user / kernel) | code |
|---|---|---|---|---|
| (default) | 2 | 64 rounds | 192 / 128 | shared |
| `-m4` | 4 | 8 rounds | 192 / 128 | shared |
| `-h4` | 4 | round | 192 / 128 | shared |
| `-h8` | 8 | round | 32 / 16 | shared |
| `-h4p`, `-h8p` | as `-h4`, `-h8` | | | each process its own copy at the same address |
| `-kpti` (x86-64) | 4 | 8 rounds | 192 / 128 | shared; CR3 reloaded at every kernel entry and exit, the kernel not global |

`os-h4` and `os-h4p` at 200 rounds are also firmware tests on all four boards and rows
of the identity table (`tests/meson.build`, `os_fw`).

`tools/xbench.sh --float` times the kernels of `tests/bench/fbench.c` (dot products and
matrix products in int32, binary32 and binary64, a square-root and division loop,
conversions, 128-bit copies, packed integer and packed binary32 arithmetic, a DSP loop),
each on its own: x86 SSE (`x86`), the x87 (`x87`), PowerPC (`ppc`), PIC32MZ (`pic32mz`), and 64-bit
PowerPC without and with the vector facility (`ppc64`, `ppc64v`), at
fbench.c's full rounds unless `--rounds` says otherwise, `--interp` on the interpreter. With
`--ref UAM_RUN` it runs a second runner's copies interleaved and prints each kernel's ratio
to it; the bars of REDESIGN 20.11 are set on that ratio. The same kernels at 16 rounds are
the firmware rows `x86-fbench`, `x87-fbench`, `ppc-fbench`, `pic32-fbench`, `ppc64-fbench` and
`ppc64-fbench-vec`. `ppc64v` differs from `ppc64` in `sdot`: its products are rounded before
they are added, where the scalar code fuses the two.

## External workloads used for the log below

The log was measured on two firmware images run by boards that are not
part of ember (separate projects built against the tree under test, nothing of them in
this repository). They are kept here only as the record of those measurements. Both
runs use a fixed instruction budget and no input.
- **x86-64 UEFI boot.** An installed OVMF booted to the UEFI shell,
  1e9 instructions, 512 MiB RAM. This exercises SEC/PEI decompression, DXE drivers,
  I/O-port polling, and x86 flag computation.
- **MIPS32 BE VxWorks 5.5.1.** An RTOS image, 4e9 instructions. The boot banner
  comes at about 6e7 instructions; after that it is mostly the idle task spinning on a
  memory word, so this measures the tight-loop costs: load fast path, per-instruction
  checks, chaining.

## Baseline (main at c84a436, before any of the work below)

Medians of 5 runs on a 12-core x86-64 VM (no PMU):

| workload | time | MIPS | translate | eval calls | code bytes |
|---|---:|---:|---:|---:|---:|
| OVMF, 1e9 insns | 3.96 s | 253 | 0.16 s | 14.8 M | 40.5 MB |
| VxWorks, 4e9 insns | 3.10 s | 1291 | 0.05 s | 6.2 M | 13.6 MB |

**OVMF profile.**
- 71% of samples are in native code:
  - x86 flag computation dominates: `put.8` 9.6%, `zext.8` 7.6%, plus most of the
    compares (9.5%) and the `xor`/`and` ALU ops (13.6%) that build CF/OF/AF/ZF/SF.
  - memory fast paths take 15%.
  - the per-instruction checks and fault-pc bookkeeping take 3.5%, and EXIT/chaining 4%.
- The largest C cost is bus `resolve` at 8.7%, from I/O-port and MMIO accesses.
- Blocks average about 340 bytes of host code per guest instruction.

**VxWorks profile.**
- 83% of samples are in native code, and 68% are one 4-instruction idle loop (`lui`,
  `lw`, `bne`, `nop`) that compiles to 664 bytes. Its cost is spread over:
  - the load fast path, 27%;
  - the `ne` compare, 13%;
  - per-instruction checks and bookkeeping, 16%;
  - EXIT and chaining, 14%.
- `uam_tcache_lookup` takes 5.6%: a dispatch every time a chain is cut for host polling.

## Log

Each step below lists its effect on the two workloads (5-run medians, same machine). From
step 14 on the two columns are `-`: the external boards were no longer available to
measure with, and those steps were judged on the bench alone (their figures are in the
"After step N" sections below).

| step | OVMF time | VxWorks time | notes |
|---|---:|---:|---|
| baseline | 3.96 s | 3.10 s | |
| 0: measurement | 3.92 s | 3.07 s | stats, perf map, op map, tools; no codegen change |
| 1: differential test | - | - | `test_jitdiff`; fixed trunc.1, sext from 1 bit and shifts by an immediate >= 256 in the JIT, immediate guards in the interpreter |
| 2: inline pure ops | 3.91 s | 3.09 s | carry/overflow, rotates, bit counts, bswap, mulh, div/rem and variable shifts inline (POPCNT if the host has it; `UAM_JIT_BASELINE=1` turns optional host features off, to test the C-evaluator fallback); eval calls 14.8 M / 6.2 M -> 0. These workloads barely used them; ARM/PPC flag code (CARRY, SBORROW) does |
| 3: encodings | 3.72 s | 2.96 s | immediates as imm32/simm32, reg-imm and reg-mem ALU forms, compares at width W (no sign-extension), 32-bit forms that need no mask, PUT of a constant as one store, guards tested in memory; code -17% |
| 4: per-instruction checks | 3.51 s | 2.61 s | one `cmp r13, [icount_stop]` + untaken branch per IMARK (stop stubs out of line), fault pc/parent/cont as a per-instruction record pointed to only on bridge calls; r12 freed |
| 5: optimizer | 3.39 s | 2.51 s | canonical commutative operands, CSE, peepholes for flag bytes read back (zext/trunc/compare/negate/select), PUTs overwritten within one instruction removed; final IR ops -3.8% (OVMF) |
| 6: register allocation | 2.47 s | 2.39 s | temps in r12/rsi/rdi/r8-r10 (linear scan, furthest-next-use spills; live caller-saved registers saved around calls); results defined after a guard's paths join; memory fast paths on rdx/r11. `UAM_JIT_REGS=N` limits the pool (test_jitdiff runs N=1 to stress spills) |
| 7: flag fusion, chain path | 2.37 s | 2.19 s | a compare (or carry/overflow) read once by the next guard or select stays in the host flags (jcc/cmovcc), also across a continuation imark (icount by lea); there is no separate hop counter in memory: hops are the budget minus what is left |
| 8a: dispatch | 2.38 s | 2.12 s | a block's code pages are rechecked only when bus->code_gen moved (a code write or a map change); a direct-mapped cache of recent tcache entries; buckets double as blocks accumulate (ABI 15) |
| 8b: bus sub-page cache | 2.07 s | 2.10 s | regions smaller than a page (I/O ports, register blocks) were resolved by a linear scan of every region on each access; a 64-entry cache keyed by 8-byte granule now serves them (ABI 16) |
| 8c: constant-address probes | 2.07 s | 1.86 s | a load/store to a constant address compares one known data-TLB entry with its page (a constant access that crosses a page or is misaligned goes straight to the bridge) |
| 9: deferred register writes | 1.70 s | 1.81 s | a register write that a later instruction of the block overwrites unread is replayed only where the block can stop (IMARK stop stubs, load/store slow paths), and the pure ops only those writes need are recomputed there (docs/jit-dead-puts-design.md). Measured against 2.04 s / 1.87 s for the build before it in the same session; code +20% / +2%, translation 0.17 -> 0.23 s / 0.048 -> 0.061 s. Consoles and the interpreter-vs-JIT state identical on both |
| 10: jump table for computed exits | 1.69 s | 1.72 s | a computed EXIT whose slot holds another target looks its target pc up in a 4096-entry direct-mapped table of links shared by all blocks (hash, then pc and epoch compared) and links it there on a miss, instead of returning to the run loop. Measured against 1.71 s / 1.81 s in the same session; blocks returning to the run loop 0.41 M -> 0.25 M / 5.5 M -> 3.2 M; code +1%. `UAM_JIT_JTAB_BITS=N` uses 2^N entries (test_jit runs N=1 so links collide). Consoles and the interpreter-vs-JIT state identical on both |
| 11: spin loops | 1.69 s | 0.51 s | not a code generation change: the run loop adds the passes of a block that waits on memory (jumps back to itself, only loads, pure ops and register writes) up to the next deadline or host poll to icount at once, after evaluating one pass without effect shows it would change nothing (src/exec/spin.h; both backends). Measured against 1.68 s / 1.72 s in the same session; VxWorks under the interpreter 40.2 s -> 4.4 s; xbench unchanged (no kernel spins). `UAM_SPIN_SKIP=0` turns it off. Consoles, block counts and the interpreter-vs-JIT state identical on both |
| 12: stores next to code | 1.74 s | 0.54 s | a page holding translated code goes into the data-TLB write set under a tag the inline probe never matches; a store that misses calls one of 16 shared stubs (size, byte order, alignment) that read the page's 64-byte code-line mask and store inline unless a byte falls in a code line (src/exec/jit_x86.c, emit_code_probe; `uam_bus_page_host_code`). Unchanged against 1.74 s / 0.53 s in the same session (bridge stores 76 K -> 38 K / 1.56 M -> 1.56 M, the rest device writes); code +1.1% / +1.5% (inline probes instead of stubs were +11% / +17% for 1-2% more on the bench). Consoles and the interpreter-vs-JIT state identical on both |
| 13N: narrow register reads | 1.61 s | 8.22 s* | a GET of the low bytes of a register whose wider value the block already knows (from a PUT or a GET) becomes a TRUNC of that value instead of a register-file read, and folds from there (src/ir/opt.c, `lookup_wider`; docs/jit-carry-design.md, stage N). Only x86 has such reads (455 sites on the bench, 7802 on OVMF; none on the other guests, whose IR is unchanged). Measured against 1.64 s / 8.37 s in the same session; OVMF code +0.2%. *VxWorks is not comparable with the rows above: the external board's own sources changed in between (it models more hardware), and the baseline build of the same board sources gives the same console. Consoles and the interpreter-vs-JIT state identical on both |
| 14: results in place | - | - | the allocator picks a result's register before the op is emitted (a free one, or that of an operand read for the last time) and the op computes there: no move through rax / x0 afterwards, `lea` for a three-operand add on x86-64 |
| 15: data-TLB probe | - | - | the probe reads the address in its temp's register and a store its value there (or as an immediate); the page-crossing test is folded into the tag compare (first byte's entry, last byte's page), and an ACC_ALIGNED access keeps only its alignment test |
| 16: exit path | - | - | an EXIT stores res only on the ways out of native code (stop, budget spent, link miss); a constant target reads its slot's epoch and entry pc-relative; one `sub` on memory tests and counts the chain budget |
| 17: icount against the stop point | - | - | the icount register holds icount - icount_stop as last read (on entry, after every bridge): an IMARK is `inc r13; jg stub`, an EXIT tests the sign; nothing read from memory. A stop from a signal handler is seen at the next return to the run loop (chains without a host poll are bounded to 4096 blocks) |
| 18: direct links | - | - | an EXIT to a constant pc ends in `jmp rel32` (AArch64: `b`), patched to the next block's body when linked and back to the miss path when the epoch moves (the JIT lists the linked jumps); no epoch compare, no indirect jump: 5 host instructions per exit on x86-64, 6 on AArch64. Each linked jump records the arena generation; one from before a recycle is never written, and a patch whose site is not a jump of the current code aborts. `UAM_JIT_ARENA=bytes` shrinks the arena, to test recycling |
| 19: flags read where they already are | - | - | after the host instruction that computed a subtract, a compare or an add, every compare, carry and overflow of the IR over the same operands, and the sign and zero tests of its result, is one set-on-condition from the host flags (`jit_hf` in `jit_impl.h`; `UAM_JIT_NOFLAGS=1` turns it off); the x86 lifter states the overflow of an add or subtract as `SCARRY`/`SBORROW`; call tracking's push and pop inline |

## After step 8c

A snapshot from that step, on the two external workloads; the steps after it are in the
log above and in the "After step N" sections below.

Against the baseline: OVMF 3.96 s -> 2.06 s (253 -> 485 MIPS, 1.9x), VxWorks
3.10 s -> 1.87 s (1291 -> 2143 MIPS, 1.7x).

Correctness, end to end:
- The guest console is identical to the baseline's on both workloads.
- The interpreter and the JIT end with the same console and `-d` state: OVMF at 1e9
  instructions, VxWorks at 2e9.
- The external x86 board's own UEFI boot and secure-boot checks pass on this build.

**OVMF profile.**
- 64% of samples are now in native code.
- Compares take 14%, zero-extensions 4.6%, `put.8` 1.8%, and part of the ALU ops
  build the x86 flags (CF/OF/AF/ZF/SF/PF). Roughly 15-20% of the run is flag work.
  Most of it is overwritten by the next instruction and never read, which is what
  removing dead flag stores across instructions would recover (step 9 then did).
- The remaining C costs are small: port I/O 3.5%, libc 6%, translation 4%.

**VxWorks profile.** Its idle loop is now one constant-address load, a fused compare
and branch, and the chain path back to itself.

## Parity across ISAs

The reference workloads say little about how the guests compare. `tests/bench/bench.c`
is one C benchmark built for every reference board but `pic-ref` and `xtensaeb-ref` (PIC32 MX/MM/MZ included)
and natively: CRC-32, heapsort,
matrix multiply, string search, a switch-dispatch bytecode interpreter, pointer
chasing, 64-bit arithmetic and number formatting, about 5e8 guest instructions in all.
Everything it checksums is fixed-width (plain `int` and `unsigned` only for small counters and indices), so every build prints the same checksums.
- `meson test -C build --suite bench` (part of `meson test -C build`) runs two rounds on every guest, under the
  interpreter and the JIT, and requires the host build's checksums.
- `tools/xbench.sh` (`meson compile -C build xbench`; the script's options go through the build option, `meson configure build -Dxbench_args="--per-kernel"`, or run the script itself) times the full run on every guest. Each does the
  same work, so wall time is the number to compare; `vs_best` divides it by the fastest
  guest's. `--times` also prints each kernel's seconds and their geometric mean. `--per-kernel` times each kernel on its own and prints the ratio matrix with
  a geometric mean per guest; `--interp` uses the interpreter.

Whole run, JIT, medians of 5 (main at 6835bab, on a faster host than the per-kernel table
below):

| Guest | Guest instructions | Time | MIPS | vs best |
|---|---:|---:|---:|---:|
| RV32 | 519M | 0.235 s | 2208 | 1.00 |
| MIPS32 BE / LE | 540M | 0.258 / 0.254 s | 2093 / 2126 | 1.10 / 1.08 |
| ARM | 451M | 0.327 s | 1381 | 1.39 |
| Thumb-2 LE / BE8 | 450M | 0.326 / 0.325 s | 1382 / 1386 | 1.39 / 1.38 |
| PowerPC | 502M | 0.305 s | 1645 | 1.30 |
| x86-64 | 454M | 0.345 s | 1317 | 1.47 |
| AVR32A / AVR32B | 488M / 484M | 0.346 / 0.414 s | 1410 / 1170 | 1.47 / 1.76 |
| 8-bit AVR (AVRe+) | 4695M | 5.573 s | 843 | 23.71 |

The 8-bit AVR does the same work in nine times the instructions (32- and 64-bit arithmetic
on an 8-bit CPU), so its time measures the ISA more than the emulator; per instruction it
runs at 843 MIPS. AVR32B is slower than AVR32A here (not profiled); the benchmark runs in the untranslated P1/P2 segments, so its TLB is not consulted. The AVR32 rows
need an AVR32 toolchain (README, "Build and test"); without one they are skipped.

The 8051 build (SDCC, `bench-mcs51.bin`) is in `meson test -C build --suite bench`'s checksum check but not in
the timed run: SDCC's reentrant 8051 code needs about 450 million instructions per round,
some 350 times what RV32 needs, which a 400-round run would take minutes to show
(`tools/xbench.sh --variants mcs51 --rounds 4` times it). Its rate is near 400 MIPS: the
stack and @Ri accesses that code is made of go through helpers into the internal RAM.
The 6502 builds (SDCC, `bench-6502.bin` for the NMOS model and `bench-65c02.bin`) are the same:
in the check, not the timed run, at about 180 million instructions a round. Their checksums
equal the host's, and the JIT runs them at about 900 MIPS (the interpreter near 27): the code
is short blocks of 8-bit loads, stores and flag updates, with SDCC's 32-bit arithmetic in
zero-page pseudo-registers.

The Z80 build (SDCC, `bench-z80.bin`) is in the checksum check too and out of the timed run
for the same reason: about 137 million instructions per round, most of them SDCC's 64-bit
arithmetic helpers (`tools/xbench.sh --variants z80 --rounds 4` times it). It runs near 420
MIPS with the JIT and 20 MIPS interpreted: every instruction computes the whole flags byte,
bits 3 and 5 included, and counts R.

The Xtensa builds (`bench-lx106.elf` with the LX106's CALL0 code, `bench-lx6.elf` and
`bench-lx7.elf` with the windowed ABI) are in the timed run. Measured with the JIT against RV32
(0.279 s, 1860 MIPS in that session, which is not the one of the table above: compare within
this paragraph): LX106 0.459 s at 1700 MIPS (780 million instructions: no MULUH and no
divide, so libgcc's routines run instead), LX6 0.567 s at 840 MIPS and LX7 0.491 s at 980 MIPS
(about 480 million). The windowed builds pay for every call and return: ENTRY and RETW are
helpers that store the current window into the physical register file and load the next one
(32 register moves), and each block's first instruction that names a4-a15 tests the window.

Before step 9, each kernel on its own (`--per-kernel --rounds 1600`, medians of 3): time over the
fastest guest's on that kernel.

| Kernel | RV32 | MIPS | MIPSel | ARM | Thumb | Thumb BE8 | PPC | x86 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| crc | 1.00 | 1.17 | 1.18 | 1.31 | 1.44 | 1.45 | 1.07 | 2.84 |
| sort | 1.00 | 1.20 | 1.20 | 1.37 | 1.34 | 1.35 | 1.38 | 1.58 |
| matmul | 1.00 | 1.12 | 1.10 | 1.35 | 1.68 | 1.70 | 1.01 | 3.73 |
| string | 1.00 | 1.06 | 1.09 | 1.36 | 1.51 | 1.55 | 1.37 | 2.11 |
| interp | 1.40 | 1.02 | 1.38 | 1.00 | 1.42 | 1.05 | 1.41 | 1.38 |
| list | 1.00 | 1.16 | 1.13 | 1.38 | 1.47 | 1.47 | 1.30 | 1.95 |
| u64 | 1.00 | 1.11 | 1.09 | 1.20 | 1.56 | 1.55 | 1.33 | 1.55 |
| fmt | 1.00 | 1.14 | 1.15 | 1.25 | 1.57 | 1.55 | 1.30 | 3.28 |
| **geomean** | 1.04 | 1.12 | 1.16 | 1.27 | 1.50 | 1.45 | 1.26 | 2.17 |

Under the interpreter (one run) the order is the same and the spread wider: MIPS 1.00,
RV32 1.08, PPC 1.30, ARM 1.40, Thumb 1.58, x86 2.79.

What it showed before steps 9 and 10:
- **x86 is the outlier, and flags are why.** On the ALU kernels (crc, matmul, fmt,
  string) x86 runs 2.1-3.7x the time of RV32 for about the same instruction count. The
  matmul inner loop (`mov; imul; add; add; add; cmp; jne`) is about 90 IR ops, three
  quarters of them CF/OF/AF/ZF/SF/PF computations that the next instruction overwrites
  before `jne` reads ZF. That is what step 9 removes.
- **Thumb trails ARM by ~15%** on the same instruction counts: nearly every 16-bit
  Thumb ALU op sets NZCV, again dead flag work.
- **The interpreter kernel is bimodal** (1.0 or 1.4 by guest, varying between runs):
  its switch is an indirect jump, and a computed exit links only its last target, so
  about 30% of its block exits return to the run loop (3.8M of 12.6M on MIPS). A
  multi-target cache for computed exits would help every ISA alike (step 10 did that).
- RV32, MIPS and PPC are within 1.4x of each other on every kernel; endianness costs nothing
  measurable (MIPS BE/LE, Thumb LE/BE8).

### After step 9

Step 9 defers register writes that a later instruction overwrites unread, and the
arithmetic that only feeds them (docs/jit-dead-puts-design.md). Each kernel's time
before over after (`--per-kernel --times --rounds 1600`, medians of 5; above 1 is
faster):

| Kernel | RV32 | MIPS | MIPSel | ARM | Thumb | Thumb BE8 | PPC | x86 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| crc | 1.03 | 1.01 | 1.03 | 1.01 | 1.08 | 1.09 | 1.01 | 1.58 |
| sort | 0.99 | 1.00 | 1.03 | 1.01 | 1.02 | 1.01 | 1.01 | 1.02 |
| matmul | 0.99 | 1.00 | 1.00 | 1.02 | 1.20 | 1.22 | 1.00 | 2.11 |
| string | 1.01 | 1.02 | 1.03 | 1.03 | 1.04 | 1.04 | 1.02 | 1.34 |
| list | 1.03 | 1.03 | 1.03 | 1.01 | 1.04 | 1.05 | 1.01 | 1.29 |
| u64 | 1.10 | 1.13 | 1.15 | 1.28 | 1.64 | 1.60 | 1.13 | 3.32 |
| fmt | 1.04 | 1.08 | 1.03 | 1.04 | 1.26 | 1.22 | 1.04 | 1.93 |
| **geomean** | 1.03 | 1.04 | 1.04 | 1.05 | 1.17 | 1.16 | 1.03 | 1.68 |

The interp kernel is left out: it is bimodal between runs on every build (above).
Parity, as each guest's geometric-mean kernel time over RV32's (interp left out; the
ratio matrix overstates the others now that x86, with native 64-bit arithmetic, is the
fastest guest on u64):

| | MIPS BE / LE | PPC | ARM | Thumb LE / BE8 | x86 |
|---|---:|---:|---:|---:|---:|
| before step 9 | 1.12 / 1.12 | 1.23 | 1.30 | 1.48 / 1.50 | 2.27 |
| after | 1.11 / 1.10 | 1.23 | 1.27 | 1.31 / 1.33 | 1.39 |

x86 is still the slowest guest on most kernels (crc 1.78x, matmul 1.71x, fmt 1.74x of
RV32; not yet profiled after this step). Thumb's gap to ARM is down to 3-4%.

### After step 10

Step 10 gives computed exits a shared jump table, so an EXIT with many targets chains
too. On the interp kernel, whose switch is such an EXIT, the share of blocks entered by
chaining goes from 70% to 99.9% on every guest, and its time drops 2.9-5.5x (RV32
0.68 -> 0.13 s, x86 0.48 -> 0.17 s); it is no longer bimodal. The other kernels are
unchanged (within +-2%, run-to-run noise). Each kernel's time after the step
(`--per-kernel --times --rounds 1600`, medians of 5):

| Kernel | RV32 | MIPS | MIPSel | ARM | Thumb | Thumb BE8 | PPC | x86 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| crc | 0.118 | 0.137 | 0.139 | 0.151 | 0.161 | 0.161 | 0.128 | 0.211 |
| sort | 0.650 | 0.761 | 0.749 | 0.874 | 0.856 | 0.859 | 0.858 | 1.007 |
| matmul | 0.092 | 0.102 | 0.102 | 0.125 | 0.127 | 0.131 | 0.093 | 0.161 |
| string | 0.309 | 0.328 | 0.331 | 0.417 | 0.455 | 0.453 | 0.408 | 0.491 |
| interp | 0.133 | 0.121 | 0.122 | 0.152 | 0.155 | 0.157 | 0.151 | 0.166 |
| list | 0.169 | 0.197 | 0.191 | 0.240 | 0.242 | 0.246 | 0.222 | 0.262 |
| u64 | 0.051 | 0.054 | 0.054 | 0.051 | 0.053 | 0.053 | 0.065 | 0.025 |
| fmt | 0.083 | 0.092 | 0.093 | 0.105 | 0.105 | 0.104 | 0.107 | 0.148 |
| **geomean** | 0.146 | 0.159 | 0.159 | 0.185 | 0.190 | 0.191 | 0.177 | 0.201 |

Parity over RV32, now with the interp kernel included: MIPS 1.09 / 1.09, PPC 1.21,
ARM 1.26, Thumb 1.30 / 1.31, x86 1.38.

### After step 11

68% of the VxWorks run was one 4-instruction block: load a word, compare, branch back
(its idle loop). Step 11 skips the passes of such loops up to the next event instead of
running them, which leaves exactly the state running them would. VxWorks (4e9
instructions) takes 0.51 s, from 1.72 s; OVMF waits by polling I/O ports, which reads
devices, so it runs as before; the bench kernels do not spin and are unchanged.

### After step 12

A page that holds translated code had no data-TLB write entry, so every store to it took
the C path even when it missed the code lines. The bench keeps its data next to its code
(about 30 M such stores on sort on every guest, 73% of RV32 sort's time). Each kernel's
time before over after (`--per-kernel --times --rounds 1600`, medians of 5):

| Kernel | RV32 | MIPS | MIPSel | ARM | Thumb | Thumb BE8 | PPC | x86 |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| crc | 1.55 | 1.62 | 1.60 | 1.53 | 1.59 | 1.62 | 1.65 | 1.57 |
| sort | 2.80 | 2.90 | 2.95 | 2.37 | 2.50 | 2.43 | 2.62 | 2.86 |
| matmul | 1.19 | 1.21 | 1.19 | 1.16 | 1.17 | 1.17 | 1.22 | 1.19 |
| string | 1.18 | 1.23 | 1.21 | 1.17 | 1.20 | 1.19 | 1.17 | 1.24 |
| interp | 0.99 | 0.98 | 0.99 | 0.99 | 0.99 | 0.99 | 0.97 | 0.99 |
| list | 1.68 | 1.71 | 1.76 | 1.53 | 1.56 | 1.53 | 1.66 | 1.83 |
| u64 | 0.98 | 0.98 | 1.00 | 1.00 | 0.98 | 1.00 | 0.99 | 1.00 |
| fmt | 1.00 | 0.99 | 0.99 | 1.00 | 0.99 | 0.99 | 1.00 | 1.00 |
| **geomean** | 1.33 | 1.36 | 1.36 | 1.29 | 1.30 | 1.30 | 1.33 | 1.36 |

Geometric-mean kernel time per guest after it: RV32 0.110 s, MIPS 0.117 / 0.116,
PPC 0.133, ARM 0.143, Thumb 0.145 / 0.147, x86 0.149. The workloads store little next
to their code and are unchanged.

### After step 13, stage N

x86 kernel time before over after (`--per-kernel --times --rounds 1600 --runs 9
--variants x86`, two alternating pairs of runs, both pairs agreeing to 1%):

| crc | sort | matmul | string | interp | list | u64 | fmt | **geomean** |
|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| 1.06 | 1.03 | 1.05 | 1.02 | 1.00 | 1.05 | 1.02 | 1.05 | **1.035** |

The other guests' IR is identical before and after, so their runs only showed noise
(up to 12% on single kernels in a full run). x86 over RV32 per kernel is now about 1.35-1.65x (full run, same session).
Stages C1 and C2 (writes carried across chained exits) are next.

### After steps 14 to 17

Four changes to the code both generators emit, none to what a block does. The two
external workloads are not measurable at the moment, so these were judged on the bench
alone. Full-run time on an x86-64 host, each step over the build before step 14 (one
pinned core, medians of 9 interleaved runs; every run's checksums match the host
build's):

| Guest | before | 14 | 15 | 16 | 17 | code bytes after |
|---|---:|---:|---:|---:|---:|---:|
| RV32 | 0.232 s | 1.12x | 1.15x | 1.26x | **1.40x** | 104% |
| MIPS | 0.256 s | 1.13x | 1.18x | 1.28x | **1.40x** | 103% |
| ARM | 0.325 s | 1.24x | 1.25x | 1.35x | **1.49x** | 101% |
| Thumb | 0.321 s | 1.24x | 1.25x | 1.35x | **1.47x** | 101% |
| PPC | 0.301 s | 1.18x | 1.21x | 1.27x | **1.43x** | 101% |
| x86 | 0.344 s | 1.28x | 1.29x | 1.33x | **1.43x** | 96% |

Code shrinks through step 15 (92-95%) and grows again with step 17, whose bridge sites
form cpu->icount and re-read the stop point: cold code.

On AArch64 no timing was taken (no AArch64 machine at hand). Counting the host
instructions executed under an instruction-level emulator, joined with the op map, gives
host instructions per guest instruction, before and after the four steps:

| | RV32 | MIPS | ARM | Thumb | PPC | x86 |
|---|---:|---:|---:|---:|---:|---:|
| before | 13.5 | 13.7 | 19.9 | 19.9 | 16.5 | 21.5 |
| after | 8.0 | 8.3 | 11.6 | 11.7 | 10.1 | 12.6 |

Counts are not time: on x86-64 the memory fast paths were 20% of the instructions but
38% of the sampled time before these steps. After them an RV32 guest instruction on
AArch64 costs 2.1 host instructions of EXIT and chaining (11 per exit), 1.8 of icount,
1.6 of memory access.

A VxWorks boot (3e9 instructions) ends with the same console and `-d` state on the
interpreter, the JIT before and the JIT after. Its time barely moves (6.8 s to 6.6 s):
in its current state the board spends that run in 261 M bridge calls to devices.

### After step 18

Full-run time on an x86-64 host over step 17 (medians of 9 interleaved runs): RV32 1.06x,
MIPS 1.05x, ARM 1.05x, Thumb 1.08x, PPC 1.03x, x86 1.04x. Host instructions per guest
instruction on AArch64, counted as above: RV32 8.0 to 7.2, MIPS 8.3 to 7.5, ARM 11.6 to
10.7, Thumb 11.7 to 10.7, PPC 10.1 to 9.3, x86 12.6 to 12.0.

### After step 19 (flags read where they already are)

After the host instruction that computed a subtract, a compare or an add, the flags hold
every compare, carry and overflow result of the IR over the same operands, and the sign
and zero tests of the result. ARM's and x86's flag-setting instructions lift to four or
five such ops in a row; each was a compare of its own and is now one set-on-condition
(`jit_hf` in `jit_impl.h`; `UAM_JIT_NOFLAGS=1` turns it off for bisecting). The x86 lifter
now states the overflow of an add or subtract without carry-in as `SCARRY`/`SBORROW`
(one op, and then one `seto`) instead of four ops over the signs.

Full-run time on an x86-64 host over step 18 (best of 7 interleaved runs, one pinned
core): ARM 1.07x, Thumb 1.06x, x86 1.07x, PPC 1.02x, RV32 and MIPS unchanged. Not timed on
AArch64, where an add or subtract takes its flag-setting form only when a following op
reads the flags.

Measured on the way, with a sampling profiler joined to the op map (shares of time,
RV32 / ARM / x86 guest): memory fast paths 38 / 36 / 28%, the per-instruction count and
check 26 / 11 / 14% (overstated by sample skid), exit and chaining 21 / 14 / 11%,
register file reads and writes 8 / 8 / 11%, arithmetic and flags 5 / 28 / 34% (before
this step). The code is bound by how many micro-ops it is, not by one dependency chain
alone: on RV32 a block of 5.6 guest instructions takes about 7.5 cycles.

Tried and left out:
- **The chain budget in a register.** An EXIT that chains counts its hop in
  `jc->chain_left`, a memory read-modify-write and a second branch per block. Removing
  both outright (not correct, as a bound) is worth 5% on RV32. Three ways to keep the count
  were built and measured on x86-64: packed into the icount register's low bits (the
  16-bit test of it cost what the memory counter did), in r12 with its own branch (about
  1%), and in r12 negated so that one `test r13, r12` covers stop and budget (about 1%).
  All need r12, the only temp register that survives a bridge call, and with five
  call-clobbered temp registers ARM's 64-bit arithmetic kernel ran 12% slower and the
  list kernel 3 to 5%. Net loss; the budget stays in memory.
- **Add-with-carry and multiply-high pairs.** A guest's carry is a register value made by
  one guest instruction and read by another, with an IMARK's count between them, so the
  host carry flag cannot span them; `mul`/`mulhu` over the same operands are rarely
  adjacent. Under 2% on one kernel at best.
- **Slow paths out of line.** The bridge path of a load or store needs the register
  allocation as it was at that op (what `jit_ra_save` saves, where replays find their
  operands): emitting it later needs a snapshot of the allocator, as IMARK stubs have for
  their replays only. A larger change than its 0 to 2% (measured earlier as a bound).

## Changes of translation (the operating-system workload)

The steps of this section are numbered on their own. Measured with `tools/xbench.sh --os`
on a 12-core x86-64 VM: best of 5 runs of each image with the JIT, and the counters of
`--stats` (identical on every run). Every run prints the same checksum, `os: 2dfc4a58
7b1966e0`.

### Before (main at 1496060: the workload and its counters)

| image | time | translation changes | blocks dropped | data-tlb flushes | fills | link epochs |
|---|---|---|---|---|---|---|
| mips | 3.298 s | 2 137 453 | 336 016 | 7 924 817 | 15 133 985 | 6 123 378 |
| x86 | 0.613 s | 2 823 | 0 | 53 282 | 13 064 221 | 50 455 |
| ppc | 0.492 s | 86 288 | 0 | 223 207 | 13 115 781 | 83 785 |

Every change of privilege level flushed the whole data TLB, and so did every TLB write
(MIPS), `INVLPG` (x86), and every exception entry and `rfi` (PowerPC, whose MSR[IR], [DR]
and [PR] change there).

### After step 1 (a data-TLB set per privilege class)

The data TLB has `UAM_DTLB_SETS` (4) sets, each owned by one privilege class
(`isa->xlate_class`: the part of `cpu->priv` that translation depends on). A class gets a
set at its first compiled inline probe, the least recently used one, and keeps it while
the JIT lives; entering native code at a class whose set another class holds flushes that
set. `sizeof(uam_cpu)` grows from 33 000 to 131 312 bytes (the data TLB from 32 to 128 KiB).

| image | time | data-tlb flushes | fills |
|---|---|---|---|
| mips | 3.005 s | 4 274 907 | 15 106 118 |
| x86 | 0.158 s | 5 644 | 1 718 291 |
| ppc | 0.476 s | 172 579 | 13 115 781 |

Translation changes, drops and epochs are as before. x86 (CPL 0 and 3 sharing nothing
now) runs 3.9x faster; MIPS's flushes left are those of its TLB writes, PowerPC's those of
its MSR changes.

### After step 2 (one page invalidated)

`uam_cpu_xlate_changed_page(cpu, vaddr)` for an invalidation that names one address or one
TLB entry: x86-64 `INVLPG`, MIPS `TLBWI`/`TLBWR` of 4 KiB pages, PowerPC `tlbie`, ARM's TLB
maintenance by MVA. It drops the data-TLB entries the mapping may have made, and moves
`xlate_gen` only if translated code may have been fetched through it.

| image | time | translation changes | blocks dropped | data-tlb flushes | fills | link epochs |
|---|---|---|---|---|---|---|
| mips | 2.374 s | 672 228 | 336 016 | 320 | 7 300 811 | 4 658 153 |
| x86 | 0.090 s | 323 | 0 | 326 | 224 961 | 47 955 |
| ppc | 0.478 s | 83 788 | 0 | 83 793 | 13 113 288 | 81 285 |

MIPS 1.27x and x86 1.76x over step 1. What MIPS still pays is translated code: a refill
that evicts the TLB entry of a user code page makes that page's blocks fail their
revalidation, so 336 016 blocks are dropped and translated again (see below).

### After step 3 (PowerPC mode changes keep translations)

`cpu->priv` carries MSR[IR] and MSR[DR] (Book E: IS and DS), the software TLB's entries
are keyed by the problem state (and address space) they were made in, and a change of
those MSR bits alone no longer invalidates anything.

| image | time | translation changes | blocks dropped | data-tlb flushes | fills | link epochs |
|---|---|---|---|---|---|---|
| ppc | 0.073 s | 339 | 7 | 344 | 231 363 | 81 292 |

PowerPC 6.5x over step 2. MIPS and x86 are unchanged (2.357 s, 0.094 s).

Over the whole section: MIPS 1.40x, x86 6.5x, PowerPC 6.7x. The bare-metal bench
(`--per-kernel --times`, three runs each, time geomeans per guest) does not move:

| build | rv32 | mips | mipsel | arm | thumb | thumb-be | ppc | x86 | avr | pic32mx | pic32mm | pic32mz | lx106 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| before | .0184-.0185 | .0200-.0203 | .0196-.0198 | .0212-.0214 | .0214-.0219 | .0220-.0225 | .0214-.0216 | .0221-.0227 | .662-.665 | .0277-.0282 | .0208-.0212 | .0211-.0214 | .0286-.0289 |
| step 1 | .0184-.0186 | .0197-.0200 | .0193-.0197 | .0210-.0211 | .0214-.0217 | .0218-.0220 | .0211-.0212 | .0223-.0224 | .659-.662 | .0275-.0276 | .0209-.0210 | .0210-.0212 | .0287-.0288 |
| step 2 | .0186 | .0200-.0201 | .0193-.0194 | .0211-.0212 | .0214-.0216 | .0219-.0220 | .0212-.0213 | .0219-.0225 | .662-.664 | .0274-.0276 | .0209-.0210 | .0210-.0211 | .0286-.0288 |
| step 3 | .0186 | .0199-.0200 | .0195-.0197 | .0211 | .0214-.0215 | .0219-.0220 | .0210-.0213 | .0217-.0224 | .661-.663 | .0272-.0276 | .0210 | .0211-.0212 | .0286-.0288 |

Nor does fuzzing (`tests/fuzz/throughput.py`, rv32-ref, three runs each, execs/s): havoc
184 k before, 178-184 k after steps 1 and 2; i2s 149-161 k, 152-159 k; trim 128 k, 125-128 k.

### Steps 4 to 7: step 5 of the redesign (`REDESIGN.md` section 18)

Steps 4 to 6 change every hart; step 7 is a brick a board places. The ratios below are run
times, new over old (below 1 faster), from the stages' own measurements: JIT, `taskset`,
medians of 11 to 21 interleaved rounds; "4p" marks the geometric mean over four code
placements of each build (a single build moves 1 to 2 % with placement alone), the others
are one placement. Every instruction count and checksum stayed as it was, kept or flushed,
on the interpreter and the JIT.

**Step 4: link epochs per privilege key.** The epoch the JIT links under was one value
for the translation cache's generation, `xlate_gen`, the privilege level and the code key
together, so every system call and interrupt unpatched every direct link. Now a base epoch
moves with the first two and unlinks; within it each (privilege, code key) has a value of
its own (up to eight remembered, never reused), and a change of key switches the value and
unlinks nothing. `epochs-key` counts those switches; `unlinks` the links unpatched. MIPS
orig unpatches 3 216 360 links a run instead of 11 881 646. Time: MIPS orig 4p 0.899, m4
4p 0.863, h4 0.761; PowerPC orig 4p 0.754; x86 orig 4p 0.925; no variant slower.

**Step 5: a MIPS TLB write changes only what it changed.** The old entry's pages change
only if that entry could have answered under the current ASID with a valid half; a new
entry's page that no entry mapped before gains a translation
(`uam_cpu_xlate_appeared_page`), which drops no data-TLB entry. `pages-code` (the page
changes that moved `xlate_gen`) fell by 50 to 85 % on the MIPS variants; the time did not
move (4p 0.987 to 1.013).

**Step 6: up to eight blocks per pc.** The translation cache keeps the blocks of other
privilege keys and other address spaces at one pc (told apart by their physical pages), the
most recently returned first; a ninth evicts the least recently returned (`replaced`). A
block whose mapping went away is no longer freed: it stays for when its mapping returns,
which is what MIPS paid for most (336 016 blocks dropped and lifted again a run; now none,
and orig translates 166 blocks). Time: private code at one address x86 h4p 0.361, h8p
0.128; PowerPC h4p 0.564, h8p 0.291; MIPS orig 0.361, m4 0.431, h4 0.708, h4p 0.506, h8p
0.290. Shared-code h8 is 0.6 to 0.9 % slower (4p), likely the bucket walk before a
revalidation. Peak memory on h4p, h8p and MIPS orig fell from 72-77 MB to 12-14 MB: the
JIT arena no longer fills with copies.

After steps 4 to 6, the default variants on a default hart, one run (JIT, `taskset`):

| image | time | translation changes | blocks dropped | data-tlb flushes | fills | link epochs | unlinks |
|---|---|---|---|---|---|---|---|
| mips | 0.765 s | 336 025 | 0 | 320 | 7 300 771 | 3 985 934 | 2 208 924 |
| x86 | 0.085 s | 324 | 0 | 327 | 224 961 | 47 955 | 11 401 |
| ppc | 0.054 s | 339 | 0 | 344 | 231 363 | 81 285 | 17 906 |

`link epochs` still counts every switch of key; `unlinks` is what they cost now.

**Step 7: caches kept across a switch** (`uam_hart_set_caches(h, UAM_CACHES_KEPT)`,
`uam-run --caches kept`; x86-64, classic PowerPC and MIPS; refused at sealing on any
other ISA). On a default hart every address-space switch is a full change: the data TLB,
the ISA's walk cache and every link go, and each block translates its pages again at its
next lookup. On a kept hart the ISA gives each translation a scope (the part of its
translation state the answer depends on), and a switch names the scopes it changed:

- x86-64: a CR3 load keeps the global pages (leaf G, CR4.PGE set) whose path from the
  root is the same under the new root; every non-global answer goes, as the architecture
  requires. A kernel that maps itself non-global (`-kpti`) keeps nothing.
- classic PowerPC: a write of segment register n with a new value drops segment n's
  answers; BAT answers and the other segments stay; the same value drops nothing.
- MIPS: an ASID change keeps the answers of the unmapped segments and of global entries,
  except on a page an entry of the new ASID now shadows.

The data-TLB entries of each scope are on lists threaded through the entries (41 KiB a
hart), so a switch visits only what it drops. A block whose code was fetched through
kept scopes is returned with no translation, and the direct links between two such blocks
survive the switch (jump-table and computed-exit entries do not). MIPS keeps no code this
way: its kernel code is unmapped (never revalidated) and its user code belongs to an ASID.

Kept over flushed, after the whole step (one placement):

| ISA | orig | m4 | h4 | h8 | h8p | kpti |
|---|---|---|---|---|---|---|
| x86 | 0.94 | 0.79 | 0.68 | 0.73 | | 1.02 |
| ppc | 0.96 | 0.83 | 0.77 | 0.72 | 0.72 | |
| mips | 1.02 | | 0.90 | | 0.93 | |

MIPS orig and m4 are 2 % slower kept (4p 1.020, 1.017): with few switches the lists cost
more than they save. That is why MIPS keeps only on a kept hart.

The counters on h4, flushed and kept (one run):

| image | full | dtlb-kept | fills | isa-walks | remaps-held | unlinks |
|---|---|---|---|---|---|---|
| x86 flushed | 20 014 | 0 | 13 063 806 | 6 701 504 | 352 525 | 327 201 |
| x86 kept | 10 | 28 516 457 | 7 693 394 | 3 892 203 | 100 960 | 78 465 |
| ppc flushed | 20 029 | 0 | 13 100 282 | 6 635 435 | 733 222 | 694 138 |
| ppc kept | 9 | 27 426 594 | 7 694 279 | 3 871 739 | 122 555 | 100 037 |
| mips flushed | 20 007 | 0 | 12 995 034 | 0 | 278 672 | 1 108 127 |
| mips kept | 3 | 27 894 010 | 7 693 626 | 0 | 278 672 | 1 108 127 |

How to read them for a guest of your own:

- `xlate switches` per million instructions says whether a kept hart can pay: the tree's
  orig variants switch 1.6 to 2.5 times per M and gain at most 6 %; h4 switches about 95
  times per M.
- On a kept hart `full` should be a handful (reset, paging turned on); if it is close to
  `switches`, nothing is kept: on x86, a kernel mapped without global pages (`dtlb-kept`
  0, as `-kpti` shows), or a CR3 load whose new root reaches none of the old regions.
- `dtlb-kept` is how many data-TLB entries the switches left in place (in the sets they
  visited); `fills` and `isa-walks` falling are the gain.
- `remaps-held` falling is translated code found with no new translation; `unlinks`
  falling is links between kept blocks that survived.
- `remaps-failed` and `replaced` high on a default hart mean blocks of several spaces at
  one pc; `dropped-key` is always 0 now.

**64-bit PowerPC** (`os-ppc64*`; one run of best times, a lightly loaded host). `tlbie` drops one
page on every hart, by the size of each valid segment that maps it. Before, it dropped every
translation, and the default variant took 0.118 s.

| variant | ppc | ppc64 | ratio |
|---|---|---|---|
| (default) | 0.053 s | 0.058 s | 1.09 |
| `-m4` | 0.110 s | 0.129 s | 1.17 |
| `-h4` | 0.518 s | 0.624 s | 1.20 |
| `-h8` | 0.317 s | 0.379 s | 1.20 |

A switch still costs all of a hart's translations: it replaces SLB entries, and the loss of
a valid one drops everything (`keeps_scopes` is not offered). `tests/firmware-ppc64/switch.elf`,
400 001 exceptions and switches and nothing else, takes 5.67 s interpreted and 1.06 s on
the JIT, the same as before.

The float kernels (`--float`, the same host):

| kernel | ppc | ppc64 | ppc64v |
|---|---|---|---|
| idot | 0.321 s | 0.319 s | 6.098 s |
| sdot | 0.603 s | 0.605 s | 0.897 s |
| ddot | 0.286 s | 0.275 s | 0.272 s |
| imat | 1.319 s | 1.433 s | 25.261 s |
| smat | 2.178 s | 2.150 s | 1.587 s |
| dmat | 1.179 s | 1.176 s | 1.175 s |
| dsqdiv | 0.271 s | 0.267 s | 0.266 s |
| cvt | 1.169 s | 1.104 s | 1.103 s |
| vcopy | 0.354 s | 0.178 s | 0.190 s |
| vint | 0.058 s | 0.048 s | 0.338 s |
| vflt | 0.625 s | 0.636 s | 0.330 s |
| dsp | 0.018 s | 0.019 s | 0.020 s |

`ppc64v` is the compiler's own vectorisation. It pays where one call to the float core does
four elements (`vflt`, `smat`). In this table the integer kernels run a multiple of the scalar
time: `vperm`, the multiplies and multiply-sums and the element shifts were each a helper call.

Those are V ops now ([`uam-isa.md`](uam-isa.md) 7.9), which both JITs run by calling the
operation's function (`src/exec/vop.c`). Before and after, best of 9 interleaved runs at 1500
rounds (load average 2):

| kernel | helper | V ops | ratio | `ppc64`, scalar |
|---|---|---|---|---|
| idot | 0.452 s | 0.112 s | 0.25 | 0.024 s |
| imat | 1.855 s | 0.551 s | 0.30 | 0.106 s |
| vint | 0.026 s | 0.008 s | 0.31 | 0.004 s |
| vflt (float: the helper still) | 0.025 s | 0.025 s | 1.00 | 0.048 s |

One instruction in a chain in which each takes the result of the one before, in ns (best of 3):

| | helper | V op | | helper | V op |
|---|---|---|---|---|---|
| `vrlw` | 24.8 | 7.4 | `vperm` | 37.3 | 8.8 |
| `vslw` | 23.8 | 7.4 | `vpkshss` | 49.3 | 15.6 |
| `vsrah` | 26.6 | 8.8 | `vmulouh` | 24.8 | 7.9 |
| `vaddubs` | 35.9 | 3.1 | `vmladduhm` | 35.4 | 2.4 |
| `vmaxsw` | 24.4 | 2.2 | `vmsumuhm` | 35.1 | 8.9 |
| `vcmpgtuw` | 23.6 | 2.1 | `vmsumshs` | 36.8 | 12.9 |

The x86-64 JIT runs them as host vector instructions now (`src/exec/jit_x86_vop.c`; which at what
level of the host is in `uam-isa.md` 7.9), and the lifter makes V ops of everything there is one
for, logic, modulo sums, merges, splats and modulo packs included, which it did with 64-bit ops on
the halves while a V op was a call. The bench at its own rounds, fastest of 7, on a host with AVX2
(load average 9 to 4; the ratios, not the seconds, are the result):

| kernel | V ops as calls | native | vector / scalar |
|---|---|---|---|
| idot | 1.87 s | 0.207 s | 0.64 |
| imat | 7.6 s | 1.203 s | 0.84 |
| vint | 0.100 s | 0.013 s | 0.27 |
| vflt (float: the helper still) | 0.331 s | 0.331 s | 0.52 |

(The calls were timed in a run of their own, at load 10 to 23, where idot's scalar code took 0.380 s
and not 0.323.) The chain of one instruction, in ns, before and after (fastest of 5, load 4):

| | call | native | | call | native |
|---|---|---|---|---|---|
| `vrlw` | 7.1 | 0.55 | `vperm` | 8.6 | 0.61 |
| `vslw` | 7.1 | 0.25 | `vpkshss` | 15.0 | 0.53 |
| `vsrah` | 8.4 | 1.6 | `vmulouh` | 7.9 | 1.0 |
| `vaddubs` | 3.0 | 0.47 | `vmladduhm` | 2.4 | 0.81 |
| `vmaxsw` | 2.2 | 0.25 | `vmsumuhm` | 8.8 | 1.8 |
| `vcmpgtuw` | 2.1 | 0.46 | `vmsumshs` | 12.6 | 2.0 |

and of what was 64-bit ops on the halves: `vadduwm` 0.74 to 0.25, `vcmpequb` 1.76 to 0.25, `vmrghb`
1.66 to 0.25, `vpkuhum` 1.59 to 0.61, `vspltw` 0.71 to 0.24; `vand` (0.20 to 0.25) and `vsel` (0.36 to
0.60) lose a little in a chain. The interpreter gains too, one call in place of ten ops: idot
17.0 s to 9.3 s, imat 100 s to 62 s (one run each, load 3 to 7).

Two things carry the kernels, tried one at a time in the same run (idot, imat):

- **Slots stay in xmm registers from one V op to the next**, written through: 0.274 s and 1.525 s
  without. Keeping results only in registers was not tried: every stop, fault and bridge would have
  to write them back.
- **A slot last written by halves is loaded by halves** (`movq`, `movhps`), as `lvx`'s two loads
  leave it: 0.500 s and 2.749 s with one 16-byte load, whose store forwarding fails.

The AArch64 JIT emits Advanced SIMD for every V op (`src/exec/jit_a64_vop.c`), with the same slots in
registers and loads by halves. Its results are checked under user-mode emulation only; nothing was
timed on an AArch64 host, so neither its gain nor whether those two choices pay there is known.

**The SPU** (`tests/firmware-spu/bench.s`, three kernels over 4 KiB of words, 20 000 rounds). An
instruction there works on 128 bits. It was 64-bit IR on the register's two halves, or a helper
call where that would take too many ops (`shufb`, `absdb`, halfword shifts by a register); it is V
ops now wherever there is one ([`uam-isa.md`](uam-isa.md) 10m). The whole run, fastest of 9 (the
interpreter: of 2), on a host with AVX2, load average 8 to 11:

| kernel | instructions | JIT, before | V ops | ratio | interpreter, before | V ops |
|---|---|---|---|---|---|---|
| INT: `lqx`, `roti`, `a`, `mpyu`, `xor`, `shlhi` | 51.3M | 0.052 s | 0.034 s | 0.64 | 3.87 s | 1.61 s |
| SHUFFLE: `shufb`, `rotqbyi`, `selb`, `stqx` | 51.3M | 0.236 s | 0.052 s | 0.22 | 3.11 s | 1.76 s |
| FLOAT: `fma`, `fa`, `stqx` (the helper still) | 35.9M | 0.599 s | 0.599 s | 1.00 | 2.36 s | 2.28 s |

One instruction in a chain of 32, each on the result of the one before, in ns (fastest of 7, load 2
to 8):

| | before | V op | | before | V op | | before | V op |
|---|---|---|---|---|---|---|---|---|
| `shufb` | 32.0 | 1.15 | `shl` | 1.90 | 0.46 | `ceqb` | 2.17 | 0.47 |
| `absdb` | 25.9 | 0.90 | `rot` | 2.31 | 0.79 | `cgtb` | 2.71 | 0.47 |
| `shlh` | 23.6 | 1.06 | `rotma` | 1.81 | 0.48 | `clgth` | 2.39 | 0.64 |
| `roth` | 23.8 | 1.13 | `roti` | 1.05 | 0.68 | `ceqbi` | 2.26 | 0.81 |
| `rothm` | 22.7 | 1.54 | `rotmai` | 1.43 | 0.46 | `mpy` | 2.65 | 1.01 |
| `rotmah` | 24.1 | 2.06 | `shlqbyi` | 0.79 | 0.65 | `mpyu` | 1.73 | 1.21 |
| `a` | 1.01 | 0.47 | `rotqbyi` | 0.73 | 0.65 | `mpya` | 3.25 | 1.20 |
| `sf` | 1.15 | 0.46 | `xshw` | 1.18 | 0.65 | `mpyh` | 2.29 | 1.21 |
| `cg` | 2.33 | 1.06 | `xswd` | 1.18 | 1.38 | `avgb` | 1.15 | 0.65 |

What decides is the neighbours. A value that goes from halves in general registers to a V op and
back waits for two stores and a load by halves; with every logic and immediate form left as IR, a
chain of `a`, `xori`, `roti`, `andi`, `ahi` took 33 ms where all IR took 7.4 and all V ops 5.3. With
every one a V op, a loop that loads a word, ANDs and compares it took 1.9 times as long as before,
and is no loop the executor can skip while it waits. So logic, and sums with an immediate, are V ops
where a V op of the same block left an operand (`follows`, `spu_lift.c`), and none of the ten
mixtures tried got slower: 0.48 (a 32-bit multiply of `mpyh`, `mpyh`, `mpyu`) to 0.94 (addresses).

Tried and left: compares of words stay IR for the compare pass; loads, constants, `clz`, `cntb`,
`sumb`, `gb*`, `fsm*`, carries in and quadword shifts by a register have no V op that would do them.
Without AVX2 a shift of words by a register is a call, 6 to 8 ns where the IR took 2.

To repeat it: `build/tests/firmware-spu/spuasm -D FLOAT -D ROUNDS=20000 tests/firmware-spu/bench.s
b.elf`, then `uam-run -b spu-ref --jit --stats b.elf`.

## Not done yet

- **The x86 gap** (x86 at about 1.35-1.65x RV32's kernel time): writes live at block exits.
  Step 13, stages C1 and C2 in docs/jit-carry-design.md (approved; stage N done). That
  design's code generation and linking predate step 18's direct links and need redoing
  for them first.
- **Translation cost on OVMF**: about 0.23 s of 1.6-1.7 s (last measured at step 9).
- **"Option B" for icount.** Count and check the deadline once at block entry instead of
  an add and a branch per instruction (step 17). It changes how stopping at a deadline is
  implemented, so it needs sign-off.
- **A data-TLB fill translates the access a second time** (`dtlb_fill`, after the bridge's
  access translated it): a walk-cache lookup or an ISA walk per fill.
- **The rest of step 5's open list** is `REDESIGN.md` 18.12.
- **Page invalidation for the other ISAs:** Book E `tlbivax` and `tlbwe`, AVR32, Xtensa,
  and MIPS entries larger than 4 KiB still invalidate everything (ARM's inner-shareable
  TLB maintenance drops one page by MVA, on every processor, since clean-up stage 5).
- **Slow paths out of line** (with an allocator snapshot; see above).
- **Float** (REDESIGN 20.17): the interpreter's packed SSE float at 1.09 of the runner
  before step 7; `FTOI` not a host instruction; the per-block `x86_sse_check` call; no MIPS
  or PowerPC F op native (every one reports); host instructions on AArch64.
