# ember skills

Agent skills for taking a raw embedded firmware image from "unknown blob" to "boots on
ember" (the UAM firmware emulator in this repository: guest code lifted into a small IR,
devices behind explicit interfaces), then fuzzing it there, and then explaining what the
fuzzer found. They are plain `SKILL.md`
folders with no harness-specific content, so any agent that reads the Agent Skills format
can use them; `install.sh` sets them up for Claude Code, Qwen Code and OpenCode. Two skills form the
pipeline every ember build goes through; the other three are for later, once the
emulation works:

| Skill | Job |
|---|---|
| **`ember-dev-recon`** | Triage an unknown image: container members and flash layout, architecture/endianness and **whether ember can run it**, load address of each stage (with evidence), entry state, memory map, RTOS identity, an MMIO table with per-register offsets and owning functions, and what the image's own strings, tables and constants say about the hardware it was written for (chips, console path, waits, the expected boot log); on PC firmware the flash descriptor, firmware volumes, I/O ports, PCI config and MSRs. Emits `RECON.md`. |
| **`ember-dev-build`** | Write an ember board for it and bring the firmware up **iteratively**, one blocker and one device at a time, with an `iter-XX.md` journal per iteration. The project is a separate tree that links against its own local ember clone, pinned to the latest ember commit; no emulation code ever lives in the ember tree, and any change ember itself needs is a `git format-patch` file in the project, applied to the clone as a commit and ready to `git am` upstream. Every device saves its own state, so the finished board snapshots and resumes bit-identically. |
| **`ember-fuzz`** | *Later, when the emulation is functional.* Fuzz the firmware with ember's snapshot-based harness: pick a target handler and begin pc, publish the input route from the board, set crash oracles and guards (redzones, the return guard, a guarded heap behind the firmware's allocator), smoke-test with replay, check coverage (ember's own block coverage by default; site lists only when a target is worth them), run a campaign (ember's fuzz brain, with ember mutating), and triage crashes into firmware bugs or emulation gaps, journaled in `fuzz-XX.md`. |
| **`ember-fuzz-triage`** | *After a campaign.* Explain a crashing, hanging or timing-out input: replay it, read the verdict, find where it stopped and how execution got there (`--history`, `--backtrace`, traces), reproduce it as a plain run from a snapshot, look around with gdb (`--gdb`: breakpoints, watchpoints, memory, registers, scripted sessions), follow the bad value back to the input bytes (`--watch`, `--guard`, `--on` rules), decide between a firmware bug and an emulation gap, and write the report. Uses only what every ember emulation has, and is written step by step for a newcomer or a small model. |
| **`ember-fuzz-llm`** | *Beside a running campaign.* Guide the fuzzer as an LLM: read its live state (`status.jsonl`, the queue, crashes), see which branches are still uncovered and the values that gate them (`fuzz/tools/fuzz_frontier.py`: replay + CFG + the compare instruction), craft inputs the blind mutator has not reached and feed them into a worker queue (the peer import route: `id:NNNNNN,orig:` names, the `,keep` tag), add dictionary tokens live (`--watch-dict`), and read back what each input did (`--import-log` verdicts; crash provenance in the `.info`). Additive and read-only toward the campaign, which keeps fuzzing throughout. |

They cover every ISA ember has: RV32IMAC, MIPS32r2 (big and little endian, and the PIC32
cores: MIPS16e, microMIPS, FPU, DSP), ARMv7-A (ARM and Thumb-2, LE and BE8), x86-64 PCs from
the reset vector, PowerPC (32-bit classic and Book E, 64-bit, AltiVec), 8-bit AVR, AVR32 A/B, 8-bit PIC, the
8051, the 6502, the Z80, Xtensa (LX106, LX6, LX7; LE and BE) and the SPU. `ember-dev-build`
scaffolds a project for each but the SPU, whose board has no devices at addresses (`new-emulation.sh --isa ... [--model ...]`, defaults from the matching
`boards/*_ref.c`).

Everything about building, running, diagnosing and modelling follows ember's own design:
out-of-tree boards on `libuam`, `uam_device` models behind ember's layering rules,
deterministic virtual time, instruction and virtual-time budgets, per-register MMIO rules,
guarded memory, scripted console input, machine snapshots, ember's diagnostics, its gdb
stub and its monitor (a live run stopped, inspected and changed without a restart); and, for ember-fuzz, its coverage and fuzz harness, fuzz brain and (opt-in) site lists. The ember
checkout a project pins is the authority on options and APIs; the skills say where to look.

## Requirements

| for | needs |
|---|---|
| recon | python3 (stdlib only); optional `binwalk`; Ghidra for the analysis pass (headless `analyzeHeadless`, or a Ghidra MCP server for interactive work); for facts settled by running the image (`references/dynamic-recon.md`), what build needs |
| build | git, a C11 compiler, meson (1.1 or newer) and ninja, python3, an ember git checkout or URL; `gdb-multiarch` for debugging (see ember-dev-build for which ISAs it can drive) |
| fuzz | a working ember-dev-build project. Nothing else by default (ember collects coverage itself). Only for opt-in site lists: one of the two tools ember's list generators run on, rizin with python3's `rzpipe` or headless Ghidra with the Jython extension (the Ghidra recon already uses) |
| tests | the build requirements; `mips-linux-gnu-gcc` (fixture firmware) and gcc with `-m32` (the PC fixture); ember's own test firmware (`meson setup build && meson compile -C build firmware` in the ember checkout; `EMBER_BUILD` names another build directory) for the bare-board runs. Optional: gdb-multiarch, OVMF, Ghidra. Parts whose tools are missing are skipped |

## Install

```bash
skills/install.sh            # symlinks the skills into every harness found: Claude Code,
                             # Qwen Code, OpenCode
skills/install.sh --claude   # only Claude Code: $CLAUDE_SKILLS_DIR or ~/.claude/skills
skills/install.sh --qwen     # only Qwen Code: $QWEN_SKILLS_DIR, $QWEN_HOME/skills or ~/.qwen/skills
skills/install.sh --opencode # only OpenCode: $OPENCODE_SKILLS_DIR or
                             # ${XDG_CONFIG_HOME:-~/.config}/opencode/skills
skills/install.sh --agents   # the harness-neutral ~/.agents/skills ($AGENTS_SKILLS_DIR), which
                             # Qwen Code also reads: use it or --qwen, not both
skills/install.sh --uninstall [--claude|--qwen|--opencode|--agents]   # remove the links it made
```
The links point into this checkout, so pulling ember updates the skills. Re-running the
script replaces links left by an earlier install (for example from another checkout) and
refuses to touch a real directory of the same name. Before linking it checks
each `SKILL.md` the way the harnesses do: a `name` equal to the folder name (lowercase
letters, digits and `-`) and a `description` of 1 to 1024 characters. Restart the harness, or
run `/skills`, to see them. For another harness, point its skills directory at the five
folders or copy them.

## Test against an ember checkout

```bash
skills/tests/run-tests.sh ~/ember
```
Scaffolds a project for every ISA and model, builds each warning-free and checks the board
registers; runs ember's own self-test firmware on each bare board (each must end at the
board's console UART); runs a fixture firmware that exercises every example device (UART,
word-spaced 16550, timer, interrupt controller, reset block, NOR flash as ROMD, an HLE hook,
the guest's system calls answered, a guest-triggered chip reset, an `--mmio-rule`; a card in a slot, memories on an I2C and an SPI
bus, a disk whose medium changes), and on the PC template the PC examples as a
Q35-class chipset from the reset vector (and OVMF to the UEFI shell when it is installed);
splits runs with `--save-snapshot` / `--load-snapshot` across the interpreter and the JIT
(every example device must save and restore its state exactly); replays fuzz inputs through
the board's named input and summarizes them with ember-fuzz's `replay_summary.py` (oracle
crashes, and crash-guard verdicts from a `--guard`); runs the recon tools on the fixture
images, and `strings_scan.py` on a made-up image holding every kind of lead; and checks the
guardrails (layering, uncaptured ember edits, a dirty working copy).
Re-run it whenever the ember pin moves.

## Environment variables (all optional)

| Variable | Used by | Default |
|---|---|---|
| `GHIDRA_HOME` | recon | auto-detected (`analyzeHeadless` on PATH, `~/ghidra*`, `/opt/ghidra*`) |
| `GHIDRA_PROJECTS` | recon | `~/GhidraProjects` |
| `EMU_ROOT` | build | `~/emu` (default parent of new projects when `--dir` is not given) |
| `EMBER_UPSTREAM` | build, tests | `~/ember` (clone source for a project's own ember checkout) |
| `EMBER_SRC` | build | build in this existing checkout (else `ember.src`, else `<project>/subprojects/ember`) |
| `PROJ_DIR` | build | the project the build scripts work on (else `--proj`, the directory above the script, the current one) |
| `CFLAGS` | build | extra compiler flags for `build-ember.sh` (as its `--cflags`) |
| `EMU_BIN` | build | the runner `run.sh` starts (default `<project>/build/<board>-run`) |
| `UNKNOWN_MMIO`, `TRACE` | build | `run.sh`: the `--unknown-mmio` policy (the generated default: `zero`, `fault` on the cores without a bus error) and the `--trace` list (`exc`; empty for none) |
| `BOOT_BUDGET` | build | instructions the project's boot test may run (200000000) |
| `OVMF_DIR` | tests | `/usr/share/OVMF` (an OVMF install for the PC board checks; skipped when absent) |
| `EMBER_BUILD` | tests | `<ember checkout>/build` (ember's meson build directory, for its test firmware) |
| `CLAUDE_SKILLS_DIR`, `QWEN_SKILLS_DIR` (`QWEN_HOME`), `OPENCODE_SKILLS_DIR` (`XDG_CONFIG_HOME`), `AGENTS_SKILLS_DIR` | install | see Install |

## Layout

```
skills/
  install.sh
  ember-dev-recon/  SKILL.md
                    scripts/  recon.sh, basefind.py, strings_scan.py, mmio_scan.py, flashmap_scan.py,
                              uefi_scan.py, fwinfo.py, ghidra-query.sh,
                              ghidra/{FirmwareRecon,FindMmio,FindX86Io,Decompile,SeedEntries}.java
                    references/  arch-cheatsheet, reading-firmware, mmio-discovery,
                                 recon-report-schema, recon-pitfalls, uefi-recon, dynamic-recon
  ember-dev-build/  SKILL.md
                    scripts/  new-emulation.sh, build-ember.sh, rebuild.sh, regen-patches.sh, repin.sh,
                              check-layering.sh, _common.sh, log_summary.py, gdb_trace_calls.py
                    templates/  meson.build.in, emulation.meson.build.in, tests.meson.build.in,
                                registered.sh, boot.sh, board.c.in, board-pc.c.in, board.h.in,
                                main.c.in, master_abort_log.{c,h}
                    references/  organization, iteration-loop, diagnostics, monitor (a live run
                                 steered with uam-mon), board-skeleton, device-anatomy, snapshots,
                                 links (emulations connected through a link hub),
                                 several-machines (a board of several machines in one process),
                                 pc-platform, record-replay, bus-timing,
                                 slots-buses-media (slots, I2C and SPI buses, drives),
                                 examples/ (tested device models;
                                 examples/pc/ a Q35-class chipset)
  ember-fuzz/       SKILL.md
                    scripts/  replay_summary.py
                    references/  harness, lists-and-brain
  ember-fuzz-triage/  SKILL.md
                    scripts/  triage.py (the first pass on one input, as a report),
                              minimize.py (the smallest input that still stops the same way)
                    references/  flags (every runner option for triage, with its output;
                                 how addresses are written on each architecture),
                                 gdb (connecting, a cheat sheet, scripted sessions, pitfalls),
                                 verdicts (reading each verdict; usual causes), report (the template)
  ember-fuzz-llm/     SKILL.md
                    references/  assist (the import route, import log, live dictionaries and
                                 the frontier tool in full)
  tests/
    run-tests.sh    end-to-end regression against an ember checkout
    fixture/        the wired test boards, an HLE example, and the fixture firmware
```

The skills and their examples are documentation for emulation projects, never part of the
ember library: the example device models (including the PC chipset ones) show how a project
writes its own, in its own tree.
