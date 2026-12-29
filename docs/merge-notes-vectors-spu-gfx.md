# Merge notes: 64-bit PowerPC, vectors, the SPU, 3D drawing

For whoever merges this branch (from bb997e3, ABI 94, to ABI 104). It leaves `README.md`,
`REDESIGN.md` and `TODO.md` alone, as other work is going on in them; what each should gain is
below. When that is done and the merge is in, this file has served and can go.

## What is on the branch

| piece | where | guide |
|---|---|---|
| 64-bit PowerPC, `uam_isa_ppc64`, board `ppc64-ref` | `isa/ppc32/ppc64_mmu.c` and the shared lifter | `uam/isa/ppc.h`, `uam-isa.md` 10c |
| the vector facility (AltiVec), at 32 bits `uam_isa_ppc32v`, at 64 a model's | `isa/ppc32/ppc_vec*.c` | `uam-isa.md` 10c |
| the V profile, one IR opcode, native on both JITs | `src/exec/vop.c`, `jit_vop.c`, `jit_x86_vop.c`, `jit_a64_vop.c` | `uam-isa.md` 7.9 |
| the SPU, `uam_isa_spu`, board `spu-ref` | `isa/spu/`, `src/fp/fp_xr.c` | `spu.md`, `uam-isa.md` 10m |
| its memory flow controller, a device | `devices/spu_mfc.c` | `spu.md` |
| 3D drawing for device models, `libuam-gfx.a` | `src/gfx/`, `uam/gfx.h`, `uam/gfx_ir.h` | `gfx.md` |
| the capture stream, `--gfx SINK`, `uam-gfx-replay` | `src/gfx/capture.c`, `stream.c`, `reader.c`, `src/host/gfx_backends.c` | `gfx.md` |
| `uam-gfx-view`, a stream drawn with OpenGL, a program apart | `tools/gfx-view/` | `gfx-view.md` |
| `uam/dev/scanout.h`, a presenter of a surface in memory | `devices/scanout.c` | its header |

What existed at bb997e3 is as it was: every row of `tools/identity.sh base bb997e3` and
`code bb997e3` gives the same results and the same native code.
Its speed too: over the 36 guests and operating-system images of `tests/bench` that bb997e3 has, on
the JIT, the geometric mean of the times is 0.9995 of bb997e3's (rows 0.975 to 1.011, load 2 to 3);
on the interpreter 1.006 over six (0.989 to 1.024, load 5).

## ABI numbers

| ABI | on the branch | main has its own |
|---|---|---|
| 95 | `uam_isa_ppc64`; the vector facility's registers; the 3D library's programs and streams (three branches, one number) | 95, 96: step 11 |
| 96 | `uam_ppc_config.extras`; textures in `uam_gfx_state` | |
| 97 | the vector branch merged; stencil, blending, four targets | |
| 98 | the segment lookaside buffer and the hashed page table; index buffers | |
| 99 | `uam_ppc_config.large_pte_lp`: a page table entry says its page's size | |
| 100 | the 3D branch merged; on the SPU's branch `uam_spu_config.options` | |
| 101 | the V profile; on the SPU's branch `abi_start` and `args` | |
| 102 | `uam_space_break_reservations` (SPU's branch) | |
| 103 | the SPU's branch merged | |
| 104 | five V ops, three immediates, `uam_isa.regfile_scratch` | |

The merge needs a number above both sides': **105**, or one above main's if that is higher by then.
The snapshot format is unchanged here (6). The recorder's log format is main's.

## Conflicts to expect

Tried in memory on 2026-12-28 with main at a98899c. Four files, all lists or the number; keep both
sides everywhere:

- `include/uam/common.h`: `UAM_ABI_VERSION`, above.
- `tests/meson.build`, five places: the sources of `uam-test-run`, `test_cut` and `test_unit_cost`
  (main adds `boards/card.c`; here `gfx_test.c`, `gfxtoy.c`, `spu_mfc_test.c`, `ppc64_spu_test.c`),
  the loop of unit tests (main adds `slot` and `test_record`'s `c_args`; here `ppc_vec-baseline` in the
  same loop and the SPU's loop after it), and the two blocks at the end (slots; the 3D guest).
- `tests/firmware/meson.build`: a comment, and `slottest` beside `gfxtest`.
- `docs/architecture.md`: the list of `tests/runner`.

What merges without a conflict and still wants a look:

- `src/machine/backend.c`, `record.c`, `seal.c`, `snapshot.c`: a seventh backend class,
  `UAM_BACKEND_GFX`, stands wherever the video and audio classes are named. Code of main's that
  lists the classes has to name it too.
- `src/runner/runner.c`: `--gfx` beside main's `--plug`; the refusals of combinations are lists.
- `skills/`: ISA lists in three `SKILL.md`s (descriptions stay within 1024 characters).
- New unit tests and boards of main's that have a table of ISAs want rows for `ppc64` and `spu`.

After it: the whole suite, `skills/tests/run-tests.sh`, `tools/identity.sh base` and `code` against
main before the merge.

## `README.md`

1. "Status: twelve guest ISAs" becomes **thirteen**. After "on the `ppc-ref` board," insert:

   > the same with AltiVec (`-o altivec=1`) and as 64-bit PowerPC (a classic processor of Version
   > 2.01 with both computation modes, the segment lookaside buffer and the hashed page table with
   > large pages, and AltiVec as an option) on the `ppc64-ref` board,

   and before "- run by a reference interpreter":

   > and the SPU (the Synergistic Processor Unit: 128 registers of 128 bits, a local store,
   > channels, run control; its memory flow controller as a device) on the `spu-ref` board

2. In the paragraph of what works on them, after "a virtio-net device model)":

   > a 3D drawing library for device models that gives the same pixels on every host
   > (`docs/gfx.md`), whose calls can leave a run as a stream (`--gfx`) that `uam-gfx-view` draws with
   > the host's GPU (`docs/gfx-view.md`),

3. "Build and test": "8051, 6502, Z80 and Xtensa firmware self-tests" gains "SPU". Suites: `gfx`. An
   option: `-Dgfx_view=auto|enabled|disabled` (EGL and OpenGL headers; SDL2 for the window).
   The compiler of the 64-bit PowerPC tests is the one of the 32-bit self-test; the SPU's tests
   bring their assembler (`tests/firmware-spu/spuasm.c`).

4. Examples:

   ```bash
   build/uam-run -b ppc64-ref build/tests/firmware-ppc64/selftest.elf    # 64-bit PowerPC
   build/uam-run -b spu-ref build/tests/firmware-spu/selftest.elf        # an SPU program
   ```

5. The map: `isa/ppc32/` "32-bit PowerPC" becomes "PowerPC, 32- and 64-bit", with "`ppc64_mmu.c`: the
   64-bit SLB and page table; `ppc_vec*.c`: AltiVec"; new lines for `isa/spu/`, `src/gfx/`,
   `tools/uam-gfx-replay.c`, `tools/gfx-view/`, `tests/firmware-ppc64/`, `tests/firmware-spu/`,
   `tests/firmware-ppc64-spu/`, `tests/gfx-view/`; `devices/` gains `spu_mfc` and `scanout`, `boards/`
   `ppc64_ref.c` and `spu_ref.c`, `tests/boards/` `rv32-gfx-test`, `spu-mfc-test` and
   `ppc64-spu-test`. `docs/architecture.md` has the wording for all of them.

## `REDESIGN.md`

- **20.1, 20.17 and 23.17** (the V profile deferred until a real need): built, on this branch. The
  need was 20.1's own reopening rule, a lifter for AltiVec and one for a vector-only ISA.
- **20.6**: what was built is not that model, and `uam-isa.md` 7.9 is its reference:

  | 20.6 | built |
  |---|---|
  | eleven to fifteen opcodes with a lane field | one opcode, `VOP`, with 56 operations in a table (`UAM_VOPS`) |
  | 128-bit temporaries, a second register class in both JITs | operands and results are 128-bit slots of the register file; no new kind of value. The JITs keep slots in host registers within a block |
  | a scalar shift count, `VINS`, `VEXT`, `VMASK` | counts by lane or an immediate; what moves between slots and scalars is `GET` and `PUT` of halves |
  | F ops with a lane count | none: AltiVec's and the SPU's float rules are neither F's nor a host's; helpers |
  | evidence from SSE2's 69 forms | evidence from AltiVec and the SPU; the x86, DSP and SIMD helpers of the other ISAs are untouched |

- **12.1 or a section of its own**: this file's first two tables.
- Section 14's question on V's size: 56 operations, 178 forms with their lane widths.

## `TODO.md`

A section "Left open by the vector, SPU and 3D work", with these. **seen**, **read** as that file
has them.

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
- **The interpreter's speed hangs on how the compiler lays out its loop**: one more case in the switch of
  `src/exec/interp.c`, never taken, cost guests 9 to 15 % (GCC 14.2; put right by sharing a case).
  Time `--interp` after any change there; no test does. *(seen)*
- The open points below, as far as someone needs them.

## Not modelled, not done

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

**The memory flow controller.** No translation: an effective address is an address of the space the
board gives it. Nothing of CBEA 8 and the privileged chapters, which are a board's. Transfers do not
overtake each other and take no time by size. Class identifiers are ignored.

**`ppc64-spu-test`** is a test board, no reference: its map of local stores and problem-state
registers is its own. pcs of harts of two ISAs share the coverage map and a fuzz verdict does not
name the hart. With `--quantum 1` no reservation survives a turn.

**The 3D library.** Triangles only; no 3D textures, vertex-stage textures, depth-compare textures,
anisotropy, logic operations, or targets of binary16, one or two components; one set of blend
equations. One thread, written to be right. A device model for a particular GPU, and the
translation of its microcode to `uam/gfx_ir.h`, is a board project's. `gfx.md`, "Later stages".

**The capture stream.** Version 1 of its format. Outside snapshots and recordings: after a restore
the device sends the memory again. A lost reader ends the stream, not the run.

**The viewer.** OpenGL through EGL, SDL2 for the window; no Vulkan. Tested with Mesa's
software driver only; what GLSL leaves to a driver is listed in `gfx-view.md`. A shader with long
loops can hold a GPU until its driver steps in.
