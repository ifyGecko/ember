# Board skeleton

The board file is the only place where an ISA, memory and devices meet. It creates its
machine and harts, maps RAM, places the firmware, makes the hart start at the entry point,
creates each peripheral in the machine, maps it at its MMIO address and connects its lines. **It wires things; it does
not implement devices.** One board file per target: `emulation/<board>_board.c`.

## Where the board file sits: the project and its meson files

The board is one file of a project whose layout is fixed (`organization.md` has all of it):

```
<project>/
  meson.build                 the runner build/<board>-run; ember through dependency('uam')
  subprojects/ember.wrap      ember's url and the pinned revision
  emulation/meson.build       board_sources = files('main.c', '<board>_board.c', ...)
  emulation/main.c            uam_board_register(&<board>_board); return uam_run_main(argc, argv);
  emulation/<board>_board.c   this page
  emulation/<soc>_<block>.c   one device each (device-anatomy.md)
  firmware/                   the images the board runs
  tests/                      meson test: registered, boot
```

`new-emulation.sh` writes the three meson files and they stay as written, except that
every source added to `emulation/` gets a line in `emulation/meson.build`. The project's
`meson.build` in full (generated from `templates/meson.build.in`):

```meson
project('<board>', 'c', version: '0.1', meson_version: '>= 1.1',
  default_options: ['c_std=c11', 'warning_level=2', 'werror=true', 'buildtype=debugoptimized',
                    'wrap_mode=forcefallback'])    # always the pinned ember of subprojects/
board = '<board>'
add_project_arguments('-D_DEFAULT_SOURCE',
  meson.get_compiler('c').get_supported_arguments('-Wshadow', '-Wstrict-prototypes', '-Wmissing-prototypes'),
  language: 'c')
uam_dep = dependency('uam')                        # ember's headers, libuam.a
subdir('emulation')                                # sets board_sources
runner = executable(board + '-run', board_sources,
  include_directories: include_directories('emulation'), dependencies: uam_dep)
subdir('tests')
```

and `subprojects/ember.wrap`:

```ini
[wrap-git]
url = <ember's repository>
revision = <the pinned commit, a full hash>

[provide]
uam = uam_dep
```

The board is compiled with warnings as errors, like ember. Build with
`scripts/build-ember.sh` the first time and after the pin or `patches/` change,
`scripts/rebuild.sh` after edits; both end in `meson compile -C build`.

## The generated board

`new-emulation.sh` generates a board that already builds and runs
(`templates/board.c.in`). This page explains each part and what to change. The tested
`skills/tests/fixture/testbrd_board.c` (in the ember repository, next to this skill) shows
the same board with a UART, a word-spaced 16550, a timer, an interrupt controller, a reset
block and a finisher wired in.

## Per ISA: what the generated board starts from

The defaults come from ember's reference board of each ISA (its file is in the second table
below), which has only what every board of that architecture has; `--model` picks its CPU model. Addresses are
bus (physical) addresses; RECON's numbers replace them.

| `--isa` (`--model`) | descriptor, CPU model call | memory the scaffold maps | start | the hart's interrupt ends (`hart<i>:<end>`, uam/wire.h) |
|---|---|---|---|---|
| `mips32be`, `mips32le` | `uam_isa_mips32`, `uam_hart_set_big_endian` (true for `mips32be`); `uam_mips_configure` (`uam_mips_ref`) | RAM at 0 (kseg0/kseg1 reach it) | 0xBFC00000 | inputs `hw0`..`hw5` = Cause.IP2..IP7; outputs `timer`, `swint0`, `swint1` (for an external controller); with Config3.VEIC the port `eic`, which an interrupt controller needs |
| `rv32` | `uam_isa_rv32` | RAM at 0x80000000 | 0x80000000 | inputs `msi`, `mti`, `mei` (mip bits 3, 7, 11) |
| `arm`, `armeb` | `uam_isa_arm`, `uam_hart_set_big_endian` (true for `armeb`, BE8); `uam_arm_configure` (`uam_arm_ref`) | RAM at 0 | 0 | inputs `irq`, `fiq`; the generic timer's outputs `cntp`, `cntv` |
| `x86_64` | the PC template (`pc-platform.md`) | RAM below the hole and above 4 GiB, flash ending at 4 GiB | 0xFFFFFFF0 | inputs `intr` (from the local APIC), `nmi`, `smi`, `init`, `a20m`; ports `inta` (to the local APIC's `inta`), `cpuid`, `smm` needed, `sipi` and `tsc` offered (the local APIC's `startup` and `tsc`) |
| `ppc` (classic, booke, altivec) | `uam_isa_ppc32` (altivec: `uam_isa_ppc32v`, `uam_ppc_vec_ref`); `uam_ppc_configure` (`uam_ppc_ref`, `uam_ppc_booke_ref`; the watchdog's ports `reset-core`, `reset-chip`, `reset-system` joined to `reset:cpu`/`reset:system`) | RAM at 0 (64 MiB), boot ROM 0xFFF00000 (1 MiB) | 0xFFF00100; Book E 0xFFFFFFFC | inputs `int0`..`int7` (wired-OR external pin), `mcp`, `sreset`, `cint` (Book E critical) |
| `ppc64` (base, altivec) | `uam_isa_ppc64`; `uam_ppc_configure` (`uam_ppc64_ref`, `altivec` set for the second) | RAM at 0 (64 MiB; the vectors are in it), boot ROM 0xFFF00000 (1 MiB) | 0xFFF00100 | inputs `int0`..`int7` (wired-OR external pin), `mcp`, `sreset` |
| `avr` (eplus, e, xm, xt, rc) | `uam_isa_avr`; `uam_avr_configure` (`uam_avr_<m>_ref`) | flash (ROM) at 0; SRAM at `UAM_AVR_DATA_BASE` (0x800000) + its data address; an `io` catch-all over the I/O space; xt/rc: flash also at data 0x4000 | 0 | input `irq<n>` = interrupt vector n; AVRxm/xt levels: `uam_avr_set_irq_level`; flag-clearing acknowledge: port `ack<n>` (notify, joined to the peripheral); SPM: port `spm` |
| `avr32` (a, b) | `uam_isa_avr32`; `uam_avr32_configure` (`uam_avr32a_ref`, `uam_avr32b_ref`) | A: RAM at 0, code memory 0x80000000; B: code memory at 0, RAM 0x10000000; the stock `uam_avr32_intc` at 0xFFFF0800 | A 0x80000000, B 0xA0000000 | inputs `int0`..`int3` (from the interrupt controller), `nmi`; COUNT/COMPARE is the output `compare` |
| `pic` (pic18, baseline, mid, enhanced) | `uam_isa_pic`; `uam_pic_configure` (`uam_pic18_ref`, `uam_pic_<m>_ref`) + the hart's port `reset` joined to `reset:system` | flash at 0; data RAM at `UAM_PIC_DATA_BASE` (0x800000) mapped under everything (SFRs sit among the general-purpose bytes); PIC18: an `sfr` catch-all over 0xF60-0xFFF | 0; baseline the last word | inputs `periph`, `low` (PIC18 IPEN); INTCON's own flags: `uam_pic_intcon_set` |
| `pic32` (mx, mm, mz) | `uam_isa_mips32` (little-endian); `uam_mips_configure` (`uam_mips_m16_ref`, `uam_mips_umips_ref`, `uam_mips_mz_ref`) | RAM at 0, program flash 0x1D000000, boot flash 0x1FC00000, an `sfr` catch-all over 0x1F800000-0x1F8FFFFF, the stock `uam_pic32_intc` | 0xBFC00000 | the interrupt controller's inputs `intc:in<n>` (source n), whose port `intc:eic` is joined to `hart0:eic`; the core timer and software interrupts (`timer`, `swint0`, `swint1`) are its sources 0-2 |
| `mcs51` (8052, 8051, cip51) | `uam_isa_mcs51`; `uam_mcs51_configure` (`uam_mcs51_<m>_ref`) | code (ROM) at 0; XDATA RAM at `UAM_MCS51_XDATA_BASE`; an `sfr` catch-all at `UAM_MCS51_SFR_BASE` (+ page * 0x100) | 0 | input `irq<n>` = source n (vector 0x03 + 8n); port `ack<n>` (notify, joined to the peripheral); bank select: offer `code-bank` |
| `m6502` (nmos, 2a03, 65c02, r65c02) | `uam_isa_m6502`; `uam_m6502_configure` | RAM 0-0x7FFF, ROM 0x8000-0xFFFF | the reset vector at 0xFFFC | inputs `irq0`..`irq29` wired-OR into IRQ, `nmi`, `so`; devices clear their own lines |
| `z80` (nmos, cmos) | `uam_isa_z80`; `uam_z80_configure` + `uam_z80_set_io_decode` | RAM 0-0xFFFF; an `io` catch-all over the ports at `UAM_Z80_IO_BASE` | 0 | inputs `int`, `nmi`; ports (`uam/port.h`) `inta` (IM 0/2 data-bus bytes, irq-ack) and `reti` (notify): `uam_port_join_named(m, "hart0:inta", "ctc:inta")` |
| `xtensa`, `xtensaeb` (lx6, lx106, lx7) | `uam_isa_xtensa`, `uam_hart_set_big_endian` (true for `xtensaeb`); `uam_xtensa_configure` (`uam_xtensa_<m>`) + `uam_xtensa_set_prid` | RAM at 0x40000000 (4 MiB; VECBASE resets there) | the model's reset vector (0x40000400; LX106 0x40000080) | input `irq<n>` = interrupt n as the model's table types it (level, edge, NMI); CCOMPARE timers are the core's |

Where each `--isa` lives in ember, and the name RECON.md gives the architecture
(ember-dev-recon's `--arch` and its "Architecture" line), which is not always the `--isa`:

| `--isa` (`--model`) | RECON architecture | reference board | ISA header (`include/uam/isa/`) |
|---|---|---|---|
| `mips32be`, `mips32le` | `mips32` + endianness be / le | `boards/mips_ref.c` | `mips32.h` |
| `pic32` (`mx`, `mm`, `mz`) | `pic32` | `boards/pic32_ref.c` | `mips32.h` |
| `rv32` | `rv32` | `boards/rv32_ref.c` | `riscv.h` |
| `arm`, `armeb` | `arm`, `armeb` | `boards/arm_ref.c` | `arm.h` |
| `x86_64` | `x86_64` (also `x86_16`, `x86_32` stages of the same PC) | `boards/x86_64_ref.c` | `x86.h` |
| `ppc`, `ppc64` | `ppc32`, `ppc64` | `boards/ppc_ref.c`, `ppc64_ref.c` | `ppc.h` |
| `avr`, `avr32` | `avr`, `avr32` | `boards/avr_ref.c`, `avr32_ref.c` | `avr.h`, `avr32.h` |
| `pic` (`baseline`, `mid`, `enhanced`, `pic18`) | `pic-baseline`, `pic-mid`, `pic-enhanced`, `pic18` | `boards/pic_ref.c` | `pic.h` |
| `mcs51` | `mcs51` | `boards/mcs51_ref.c` | `mcs51.h` |
| `m6502` (`nmos`, `2a03`, `65c02`, `r65c02`) | `6502`, `65c02` | `boards/m6502_ref.c` | `m6502.h` |
| `z80` | `z80` | `boards/z80_ref.c` | `z80.h` |
| `xtensa`, `xtensaeb` | `xtensa`, `xtensaeb` | `boards/xtensa_ref.c` | `xtensa.h` |

The microcontroller ISAs (AVR, AVR32, PIC, PIC32, 8051, 6502, Z80) have one processor per
board (`BOARD_MAX_CPUS` 1); the image is usually the whole flash, started at the reset vector.

## The parts of the generated board

```c
#define BOARD_RAM_BASE   UINT64_C(0x0)          /* PHYSICAL */
#define BOARD_RAM_SIZE   UINT64_C(0x2000000)
#define BOARD_IMAGE_BASE UINT64_C(0x80010000)   /* guest-virtual: RECON confirmed base */
#define BOARD_ENTRY      UINT64_C(0x80010000)   /* RECON entry */
#define BOARD_RESET_VEC  UINT64_C(0xbfc00000)   /* start pc when no --image os= is given */

static const struct board_window { ... } board_windows[] = {     /* every RECON MMIO window */
    { "sysctl", UINT64_C(0x18000000), 0x10000 },
    { NULL, 0, 0 },
};
static const struct board_reg { ... } board_entry_regs[] = {      /* RECON entry state */
    { "sp", 0x80400000 },
    { NULL, 0 },
};
```

`build(uam_world *w, const uam_board_config *cfg)` (the board's `.build`) then does, in
order:

1. `uam_machine *m = uam_machine_new(w, "main")`, its processors with
   `uam_machine_add_harts(m, &uam_isa_mips32, N)` (the ISA's descriptor; named `hart0` ..;
   N is 1, or `-o cpus=N` where the ISA can have several processors, `BOARD_MAX_CPUS` over
   1), then `uam_machine_set_board_name(m, "...")`, `uam_machine_set_reset_pc(m,
   BOARD_RESET_VEC)`. Processor i is `uam_machine_hart(m, i)` (0 the first); everything per
   processor (the CPU model of step 2, a timer or interrupt line wired to one, a
   per-processor device: `uam_device_access(dev)->master` tells a device which hart is asking) is done
   for each. The processors share the bus and the clock and take turns, `--quantum N`
   instructions each (default 4096; ticks of time on cycle clocks, below), deterministically. How the others start is the
   board's to model, as the hardware does it: held in reset or parked in a loop until the
   boot processor releases them (a register of your reset block, an IPI device; a PC's
   wait for SIPI is in `pc-platform.md`). A processor that starts elsewhere takes
   `uam_hart_set_reset_pc(h, ADDR)`; its architectural number (what `mhartid`, EBase.CPUNum,
   MPIDR.Aff0 or PIR reads) is its index unless `uam_hart_set_arch_id(h, ID)` gives another.
   Where the ISA serves both byte orders (MIPS, Xtensa, ARM),
   `uam_hart_set_big_endian(h, true)` on each processor makes it big-endian (little is the
   default; an ISA of one order refuses the other; on ARM it is the order the processor
   resets with, BE8, which the guest may switch).
   A processor that runs a multi-process operating system on x86-64, classic PowerPC or
   MIPS may take `uam_hart_set_caches(h, UAM_CACHES_KEPT)`: an address-space switch then
   keeps the translations its ISA proves unchanged, as the processor's TLB does
   (`docs/architecture.md`; `--caches kept` tries it on any board without a rebuild).
   Firmware that never switches address spaces gains nothing; leave the default.
   **Time** is the machine's instruction clock by default: one tick per instruction,
   whatever the instruction, at the rate `uam_clock_set_hz(uam_machine_clock(m), HZ)`
   states (100 MHz if the board states none). Keep it unless the firmware depends on
   instruction timing (a delay loop calibrated in cycles, a timer measured against code,
   a bit-banged protocol): then put the processor on a cycle clock,
   `uam_cycle_clock(m, "hart0.clock", uam_machine_clock(m), 1, DIV)` and
   `uam_hart_set_clock(h, clock)`, with the root at the oscillator's rate and DIV the
   oscillator periods per cycle (12 for a classic 8051, 4 for a PIC, 1 for a Z80, AVR or
   6502), and join the timers that count CPU cycles to that clock
   (`uam_device_set_clock(timer, clock)`). The 8051, Z80, AVR, 6502 and 8-bit PIC
   modules charge each instruction its manual's cost; any other ISA charges one cycle
   per instruction (`uam_hart_set_unit_cost`), which still gives each processor time of
   its own (several processors then take turns in rounds of `--quantum` ticks).
   `uam_board_clock_option(m, cfg)` gives a board `-o clock=insn|unit`. The template's
   `build` has the block, commented; `docs/clock.md` is the guide (clock nodes for a
   prescaler or PLL the firmware programs, rate changes, what is not cycle-exact). On a
   6502 or a Z80 whose firmware depends on what a device sees inside an instruction, add
   `uam_hart_set_bus_timing(h, true)` after the clock: each access at its cycle
   (`bus-timing.md`).
   A SoC of unlike cores (an application core and a DSP or microcontroller beside it) adds
   each with `uam_machine_add_hart(m, "name", &uam_isa_...)`: they share the bus and take
   turns the same way, each with its own image (`uam_machine_add_image(m, h, ...)`) and
   reset pc, and `--gdb PORT` opens a stub per ISA (and byte order). Hooks for all processors are added after
   `uam_machine_add_harts`: a hook that replaces guest behaviour (HLE, entry registers) is the
   board's altering hook, `uam_hook_create(m, NAME, NULL)` and `uam_hook_add` (an
   instrument of type `hook` that a snapshot names); one that only watches is a plain
   `uam_machine_add_pc_hook`. `uam_world_new`,
   `uam_machine_new`, `uam_device_new` and `uam_board_register` are macros that pass the
   struct layout the board was compiled with; if libuam was built from other headers, the
   run stops at once with `abi:` errors and exit 2. Rebuild the library and the board
   together (`scripts/build-ember.sh`). Every device's name is unique in the machine and
   `[a-z0-9_.-]+`; the processors are `hart0` .., the bus `bus`, the clock `clock`. A device
   is created in its machine (`soc_uart_create(m, "uart0", ...)`, every stock
   `uam_<dev>_create(m, name, ...)`), and a create function returns NULL when it cannot
   (a name taken: the log names both), so check it like any other. A board built on
   another (its `.build` first, then `uam_world_machine(w, 0)`) finds its parts with
   `uam_machine_find(m, "name")` and `uam_brick_device`.
2. **CPU model**: `uam_<isa>_configure(cpu, &cfg)` on every processor, in `build` (it
   takes effect at a reset); once the world is sealed it fails with `UAM_ERR_SEALED`
   (translated code holds the model). The config is copied, so a board-local variation of
   the reference model is fine. MIPS:
   ```c
   uam_mips_config cpu = uam_mips_ref;        /* then change what the firmware checks */
   cpu.name = "74Kc"; cpu.prid = 0x00019750; cpu.tlb_entries = 32;
   if ((st = uam_mips_configure(uam_machine_hart(m, 0), &cpu)) != UAM_OK) return st;
   ```
   Fields: `prid`, `config0`..`config3` (Config.BE is forced to the descriptor's byte order,
   Config1.MMUSize follows `tlb_entries`; Config.MT, Config1.CA/FP and Config3.ISA/VInt/VEIC/
   DSPP/DSP2P/MCU switch the TLB or fixed mapping, MIPS16e, the FPU, microMIPS, vectored and
   external-controller interrupts and the ASEs), `status_rw` (writable Status bits),
   `tlb_entries` (1..64; 0 with fixed mapping), `shadow_sets`, `fir` (with Config1.FP). Take the values from the firmware's
   PRId/Config compares in RECON. The other ISAs' fields are in their `uam/isa/*.h` (PowerPC
   PVR, BAT pairs, Book E TLB geometry; AVR flash size and features; Xtensa options and
   interrupt table; ...).
3. Board-private state (`uam_machine_set_board_data(m, b, board_fini)`; read back with
   `uam_machine_board_data(m)`). The board data holds configuration; anything in it the guest
   can observe or change is registered with `uam_machine_add_state` (see "Snapshots").
4. RAM: `uam_space_map_ram(uam_machine_space(m), "ram", BOARD_RAM_BASE,
   cfg->ram_size ?: BOARD_RAM_SIZE)`.
   `--ram SIZE` overrides the size. Then the ISA's other memory (program flash, a boot ROM,
   code memory: `map_flash()` maps a ROM erased to 0xFF that the loader fills).
5. Catch-all windows: one `uam_unimp` per `board_windows[]` row, mapped with
   `&(uam_map_attrs){ .prio = UAM_PRIO_BACKGROUND }`. Real devices mapped later (priority 0)
   win where they overlap; the window keeps logging the gaps.
6. Devices, each created in m (so it is reset, saved and destroyed with the machine) and
   mapped with one `attach(m, dev, base, size)` (`uam_space_map_device(space, dev, base,
   size, attrs)`: the region takes the device's name), and their line ends wired by name
   (`uam_wire_named(m, "uart0:irq", "hart0:hw0")`). Mappings and wires are joins: `build` records them and sealing carries them out (see
   "Sealing" below). AVR32 and PIC32 boards start with the architecture's stock interrupt
   controller already wired.
7. The unknown-MMIO fallback for addresses no region covers (`--unknown-mmio zero|echo`;
   `fault`, the runner's default, makes them bus errors). `run.sh` passes `zero`.
   `--unknown-mmio stop` needs nothing from the board: the board sees `fault`, and the
   runner puts its own fallback on the bus that stops the run at the first such access.
8. The OS: `--image os=PATH` is recorded with `uam_machine_add_image()` (ELF segments at
   their load addresses `p_paddr`, anything else raw at `BOARD_IMAGE_BASE`), which reads the
   entry from the headers now and places the image after every system reset, sealing's
   first. Passing `uam_machine_hart(m, 0)` translates the addresses as the processor does
   right after its reset (MIPS kseg0/kseg1, AVR32B's P1/P2) before the bytes reach the
   address space; an address the reset processor cannot translate is taken as physical. The
   loader writes ROM too. `uam_load_image()` through a hart is refused before sealing (the
   processor has not been reset yet).
9. The entry-register hook, then `uam_machine_set_reset_pc(m, entry)`: where the processors
   start.

## Sealing
`build` places bricks and records what joins them; it runs nothing. After `build()` returns,
the runner (not the board) places every `--mmio-rule` on the space (an instrument), then seals the world
(`uam_world_seal`, `uam/world.h`): the recorded mappings are added, the unmapped fallback set,
the wires carried out (each input gets its output's level then), each device's `seal` op runs (a
device takes its clock and attaches to its console there), and the machine is reset at its
reset pc, the first reset it sees. With `--load-snapshot` the snapshot is restored over the
sealed machine. After sealing, a mapping or a wire (`uam_space_map_device`, `uam_wire`,
`uam_space_set_unmapped`) and a CPU model setter fail with `UAM_ERR_SEALED`; enabling, moving
and disabling regions (`uam_space_region_enable/_move`), hooks and resets work as before. A
snapshot holds the place and enable bit of each region moved or enabled away from where
sealing left it, and a restore puts every region back before any device's restore op runs:
a device's `restore` need not place its regions again (doing so is harmless). A
region handle of a device mapping exists from sealing on: look it up
(`uam_space_region(space, name)`) when it is first needed. Who answers an address, highest
priority first:

| layer | priority | from |
|---|---|---|
| real devices, RAM, ROM, ROMD, aliases | 0 (default) | the board |
| per-register rules | `UAM_PRIO_STUB` (-900) + rule index: later rules win | `--mmio-rule`, or `uam_board_add_mmio_rules` in a board |
| catch-all windows | `UAM_PRIO_BACKGROUND` (-1000) | the board's `board_windows[]` (`uam_unimp`) |
| the unmapped fallback | - | `--unknown-mmio zero` or `echo` (`uam_unknown_mmio`), else a bus fault; `stop`: the runner's, which stops the run (exit 131) |

**Do not also pass the image as the runner's positional argument.** The runner would load it
a second time at `--raw-base` (default: the board's reset pc) and restart the hart at that
image's entry (`--entry` overrides it), bypassing the board's placement. Named images
(`--image NAME=PATH`) are the board's business; `run.sh` uses only those. (`--raw-base` /
`--entry` with a positional image are for quick looks on a stock board: `uam-run -b mips-ref
--raw-base 0x80100000 --entry 0x801002bc image.bin`.)

## Address spaces
- **Ember's bus is physical.** RAM, ROM and device bases are physical addresses. The MIPS ISA
  module translates kseg0 (`0x8...`) and kseg1 (`0xA...`) to `virtual & 0x1FFFFFFF` (and the
  TLB for kuseg/kseg2/3); RISC-V M-mode uses physical addresses directly.
- **Never map RAM at `0x80000000` on MIPS**: that is a virtual address. RAM goes at physical
  0 and both kseg0 and kseg1 reach it. The same holds for AVR32B's P1/P2 segments.
- **Separate address spaces share the one bus** at fixed offsets (the ISA header defines
  them): AVR and PIC data space at `UAM_AVR_DATA_BASE` / `UAM_PIC_DATA_BASE` (0x800000; program
  memory at 0, the pc a byte address), 8051 XDATA at `UAM_MCS51_XDATA_BASE` and SFRs at
  `UAM_MCS51_SFR_BASE`, Z80 I/O ports at `UAM_Z80_IO_BASE`, x86 I/O ports at
  `UAM_X86_PIO_BASE`. Devices, windows, `--mmio-rule`s, `--guard p:` and `--map` all use these
  bus addresses (an AVR register at data 0xC6 is 0x8000C6). Registers the core owns (AVR SREG
  and SP, PIC INDF/STATUS/FSR..., 8051 ACC/PSW/SP/DPTR/IE/IP...) never reach the bus.
- Image placement and the entry point are in the guest's *own* (virtual) addresses: the
  loader translates them. An avr-gcc ELF already uses the bus layout (`.data` at 0x800000+).

## Entry state
Read the first instructions at the entry point (RECON records them). A self-contained entry
(sets Status/sp/gp itself) needs nothing. A stage that expects registers from its loader
(`sp`, `a0` = boot type, `a1` = argv, a device-tree pointer) gets them from
`board_entry_regs[]`: a PC hook at the entry writes them on every arrival, so they also hold
after a guest-triggered reset. The names are the ISA's register names (`isa->regs`: MIPS
`zero at v0 v1 a0..a3 t0..t9 s0..s7 k0 k1 gp sp s8/fp ra`, RISC-V ABI names; the others as
`-d` prints them). On the 6502 the hart starts at the address in the reset vector, so the
hook's address (`BOARD_ENTRY`) must be that one.

MIPS reset state is a cold reset: Status = BEV | ERL, interrupts off, EBase 0x80000000. An OS
image started directly (without its boot loader) normally sets Status itself; check RECON.

## Multi-stage images and flash
Start with the fastest path: place the main OS in RAM and start at its entry, skipping the
boot loader. Model flash and boot through the real loader later, when the OS needs flash
contents or you need the loader's hardware setup.

| need | ember mechanism |
|---|---|
| a boot ROM / flash window the CPU only reads and executes (XIP) | `uam_space_map_rom(uam_machine_space(m), "flash", base, size, data, len)`; fill it from a named image (`--image flash=`) with `uam_load_raw(uam_machine_space(m), NULL, path, phys, &info)` (NULL hart: physical address) |
| flash that also takes commands (CFI/JEDEC writes, erase) | ROMD: `uam_space_map_romd(...)` with a flash-controller device; see `device-anatomy.md` |
| the same chip seen at several addresses (kseg0/kseg1 are free; a 8 MiB part mirrored in a 16 MiB window is not) | `uam_space_map_alias(bus, "flash.mirror", base2, size, uam_space_region(bus, "flash"), 0, NULL)` |
| on-chip SRAM that must survive a reset (self-reset tricks) | `uam_space_map_ram`: RAM is never cleared by a reset |
| start at the reset vector with the real loader | set `BOARD_RESET_VEC` / `uam_machine_set_reset_pc` to the reset address (MIPS `0xbfc00000`) and give no `os` image; or place the whole flash image as the `os` image at the flash's address, as the microcontroller scaffolds do |

A guest **write** to a plain ROM region is a bus fault (MIPS DBE). If the firmware sends flash
commands, the region must be ROMD.

## Interrupt lines
Every device publishes the lines it drives and takes as named ends (`uam/wire.h`: an output
is a `uam_signal` the device drives, published with `uam_line_out`; an input is a sink,
published with `uam_line_in`/`uam_line_ins`), and so does every processor (its hart brick,
`hart0`, `hart1`, ...). The board wires an output to an input by their paths
`"brick:end"`: `uam_wire_named(m, "timer:irq", "intc:in3")`, or `uam_wire(out, in)` with
`uam_line_of(brick, "end")` (recorded, carried out at sealing, check the status). Inside a
device, between the device and its own parts, `uam_signal_connect` stays:

| target | input end | numbers |
|---|---|---|
| a CPU | `hart<i>:<end>` | the ISA's inputs (table at the top; MIPS IP7 is shared with the CP0 timer, which needs no wiring without an external controller) |
| an interrupt controller | its inputs (`intc:in<n>` of `soc_intc`, `uam_avr32_intc` and `uam_pic32_intc`, `plic:in<n>`) | its source numbers |
| a chip reset | the machine's `reset:system` or `reset:cpu` (`uam_machine_resets(m)` places them, once) | |
| a block's reset | a reset domain's `reset` (`uam_reset_domain(m, "blk", NULL)`; below) | |

Take the routing from RECON (the RTOS interrupt table: which Cause.IP / mip bit, which
controller bit). An output takes one wire and an input one: where outputs share an input, put
a wired-OR in front of it (`uam_wire_or(m, "name")`: wire each output to `name:in`, and
`name:out` to the input); where one output feeds several inputs, a fan-out
(`uam_wire_fanout(m, "name")`: `name:in`, and a wire from `name:out` to each input, in the
order they are reached). The wire bricks hold no state.

## The reset hook
A device that resets the chip raises a line wired to the machine's `reset:system`. Between two
instructions the machine then calls the reset hooks, the board's among them if it added one
(`uam_machine_add_reset_hook(m, fn, ctx)`, which returns an id; any number, called in the
order added; `void fn(uam_machine *m, uam_reset_kind kind, uam_brick *domain, void *ctx)` is
told the kind, and for `UAM_RESET_DOMAIN` the domain),
resets every device (their `reset` op), restarts the hart
at the reset pc (`uam_machine_reset_pc`) and places the images added with
`uam_machine_add_image`. **RAM is preserved**, as on hardware.

Because the board skips the real boot loader, the generated board does the loader's job
with `uam_machine_add_image`: every system reset places a fresh `os` image (fresh `.data`)
and the reset pc stays at its entry; it needs no hook. A board that boots through the real
loader instead sets the reset pc to the reset vector and adds no image.

## Resetting one block: reset domains
Where firmware resets one block of the chip (a reset controller's bit per block, a
coprocessor held in reset), the board puts that block's devices, and any hart it holds,
under a reset domain, and wires the reset controller's output to the domain's `reset`:

```c
uam_brick *blk = uam_reset_domain(m, "blk", NULL);       /* parent: NULL, or a domain */
if (!blk || (st = uam_reset_domain_add(blk, &dma->brick)) != UAM_OK
    || (st = uam_reset_domain_add(blk, uam_hart_brick(uam_machine_hart(m, 1)))) != UAM_OK
    || (st = uam_wire_named(m, "rstctl:blk", "blk:reset")) != UAM_OK)
    return st;
```

A rising edge resets, between two instructions, every device under the domain (its `reset`
op with `UAM_RESET_DOMAIN`; a device resets as for a system reset) and starts every hart under
it at its own reset pc; RAM and the rest of the machine run on. A brick is under one domain;
a domain inside another goes with it. A system reset still resets everything. The monitor
lists the domains (`bricks`) and resets one (`reset blk`). Tested version:
`tests/boards/test_boards.c` in the ember checkout (`rv32-domain-test`).

## Replacing a firmware function (HLE), in `<board>_hle.c`
A last resort (see `iteration-loop.md`, step 4), kept out of the board and the devices. A PC
hook runs when the hart arrives at an address, with precise state; it may change registers,
memory and `cpu->pc`. Tested version: `skills/tests/fixture/testbrd_hle.c`.

```c
static void hle_return(uam_cpu *cpu, uint64_t v)       /* "return v" from the hooked function */
{
    const uam_regdesc *ret = reg(cpu, "v0"), *ra = reg(cpu, "ra");   /* RISC-V: "a0", "ra" */
    uam_cpu_reg_write(cpu, ret->offset, ret->width, v);
    cpu->pc = uam_cpu_reg_read(cpu, ra->offset, ra->width);
}

static uam_hook_action skip_rf_cal(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx; (void)pc;
    hle_return(cpu, 0);                                   /* "calibration ok" */
    return UAM_HOOK_CONTINUE;
}

uam_status board_hle_install(uam_machine *m, const uam_board_config *cfg)
{
    if (!uam_board_config_option(cfg, "hle"))             /* opt-in while it is evaluated */
        return UAM_OK;
    /* It replaces guest behaviour: the board's altering hook (an instrument of type
     * "hook"), on every processor (NULL; a hart's brick for one processor). */
    uam_instrument *hle = uam_hook_create(m, "hle", NULL);
    return hle ? uam_hook_add(hle, 0x80123450 /* rfCalibrate */, skip_rf_cal, NULL)
               : UAM_ERR_INVALID;
}
```

A snapshot taken with the hook names it (`hook "hle"`), so it loads only into a machine
built with the same option; one taken without it is refused with it on. Put every pc that
replaces firmware code in that one instrument; a probe that only reads stays a plain
`uam_machine_add_pc_hook`.

(`reg()` looks a name up in `cpu->isa->regs`, the ISA module's own register table: MIPS has
`v0`, `a0`, `ra` there. `--log-pc` and gdb use other names, `r2`, `r4`, `r31`.) Hook a function's first instruction, never a
branch delay slot (that is an error: hook the branch). Adding a hook discards translated code once; it costs nothing afterwards.
The board calls the install function in `build`, before the runner seals the world.

## Answering the guest's system calls, in `<board>_hle.c`
For a guest whose other half is not in the image: a program without its operating system, firmware that calls a
monitor in a ROM you do not have. `-t call` lists what it asks for: with nothing to answer them, every call instruction
is `not offered` and enters the guest's own vector. `uam/calls.h` answers those the board knows; the hart goes on behind the
instruction, and no exception is taken. Which registers hold the number and the arguments is your RECON's finding, never
ember's. From `skills/tests/fixture/testbrd_hle.c` (`-o calls=1`, MIPS):

```c
static uam_call_verdict sys_call(void *ctx, uam_hart *h, uam_call *c)
{
    testbrd_sys *s = ctx;                          /* the board's: state, so saved */
    uint64_t number, arg;
    uam_hart_reg_read(h, "r2", &number);
    if (number != 1)
        return UAM_CALL_DECLINED;                  /* nothing changed: the guest's own vector */
    uam_hart_reg_read(h, "r4", &arg);
    s->total += (uint32_t)arg;
    uam_hart_reg_write(h, "r2", s->total);
    (void)c;                                       /* c->number is the instruction's code field */
    return UAM_CALL_ANSWERED;                      /* on behind the syscall */
}

    /* in the install function; s: a member of the board's own struct, one per machine */
    uam_instrument *i = uam_calls_create(m, "sys0", NULL, &(uam_calls_config){
        .fn = sys_call, .ctx = s, .save = sys_save, .restore = sys_restore });
    if (!i || uam_instrument_save_as(i, "sys0") != UAM_OK)
        return UAM_ERR_INVALID;
```

```
call: system number=0 pc=0x80000008 answered by sys0 icount=3
call: system number=0 pc=0x80000018 declined icount=7
```

- `uam_hart_reg_read` takes the names gdb and `--log-pc` use (MIPS: `r2` for v0, `r4` for a0; RISC-V: `a7`, `a0`), not those of
  `cpu->isa->regs`; a name it does not know leaves the value unset and returns `UAM_ERR_INVALID`.
- Offered by default: system calls alone. `.classes = UAM_CALL_SYSTEM | UAM_CALL_BREAK | UAM_CALL_TRAP` adds breakpoints and
  conditional traps. AVR, PIC, 8051 and SPU have no call instruction.
- Decline before you change anything. In a MIPS delay slot `c->next_known` is false: set `c->next` or decline.
- What the handler keeps from call to call needs `save` and `restore` and `uam_instrument_save_as`: nothing notices a missing one, a
  run from a snapshot then differs. One that asks the host (its files, its clock) must say `.uses_host = true`; recording, replaying and fuzzing then refuse the machine. Take input through a
  backend and time from the machine's clock instead.
- A call that costs time: `c->cycles` within `.max_cycles` of the configuration. A call that waits for something is not
  built: decline it, or model what it waits for.

The whole contract, with a program: `docs/calls.md` in the ember checkout.

## A guarded heap behind the firmware's allocator, in `<board>_heap.c`
For fuzzing (ember-fuzz, "Memory oracles"): on flat memory a heap overflow or a use after
free faults nowhere. `uam/heap.h` is an allocator ember runs **in place of** the firmware's
own, over the memory the firmware's heap used (the arena): redzones around every block, a
quarantine for freed ones, every access to the arena checked to the byte, double and bad
frees reported. Ember does not know which functions of your firmware allocate or how they
take arguments; the board does, and says so with hooks (the HLE mechanism above). Tested
version: `tests/boards/heap_hooks.c` in ember (RISC-V). `<board>_heap.c` is a board-level
file like `<board>_hle.c` (`check-layering.sh` lets both include any ember header): add it
to `emulation/meson.build`. The snippet uses `reg()` and `hle_return()` from the HLE section
above: put it in `<board>_hle.c` beside them, or declare the two in `<board>_hle.h`
(without `static`) and include that.

1. **Find the functions** in Ghidra: the allocate, release and (if any) resize, zeroing
   and aligned variants the firmware's code calls (`malloc`/`free`, `pvPortMalloc`,
   `memPartAlloc`, a pool's `get`/`put`), their arguments, and the arena: the memory range
   the firmware's allocator was given (a linker symbol, an array, the range its init is
   called with). Hook the innermost functions every caller goes through.
2. **Create the heap and hook them**, in `build`:

```c
/* The heap is the hooks' context: each machine has its own, nothing is process-global. */
static uam_hook_action on_malloc(void *ctx, uam_cpu *cpu, uint64_t pc)   /* void *malloc(size) */
{
    uam_instrument *heap = ctx;
    (void)pc;
    const uam_regdesc *a0 = reg(cpu, "a0"), *ra = reg(cpu, "ra");   /* this ISA's convention */
    uint64_t caller = uam_cpu_reg_read(cpu, ra->offset, ra->width);
    hle_return(cpu, uam_heap_alloc(heap, uam_cpu_reg_read(cpu, a0->offset, a0->width), 0, caller));
    return UAM_HOOK_CONTINUE;
}

static uam_hook_action on_free(void *ctx, uam_cpu *cpu, uint64_t pc)     /* void free(ptr) */
{
    uam_instrument *heap = ctx;
    (void)pc;
    const uam_regdesc *a0 = reg(cpu, "a0"), *ra = reg(cpu, "ra");
    uam_heap_free(heap, uam_cpu_reg_read(cpu, a0->offset, a0->width),
                  uam_cpu_reg_read(cpu, ra->offset, ra->width));    /* a bad free is reported */
    hle_return(cpu, 0);
    return UAM_HOOK_CONTINUE;
}

/* The board calls it from build() with &b->heap, a field of its board data, so later code
 * of the board (a free-space hook, a statistics dump) finds the heap of its machine. */
uam_status board_heap_install(uam_machine *m, const uam_board_config *cfg,
                              uam_instrument **heap)
{
    *heap = NULL;
    if (!uam_board_config_option(cfg, "guard-heap"))      /* opt-in: -o guard-heap=1 */
        return UAM_OK;
    uam_heap_opts o = UAM_HEAP_OPTS_INIT;
    char err[256];
    o.base = 0x80200000;   /* the firmware's heap, guest-virtual (o.phys = true: physical) */
    o.size = 0x00100000;
    if (!(*heap = uam_heap_create(m, "heap", NULL, &o, err, sizeof(err)))) {   /* first space */
        uam_log(UAM_LOG_ERROR, "board", "guarded heap: %s", err);
        return UAM_ERR_INVALID;
    }
    uam_instrument *hooks = uam_hook_create(m, "allocator", NULL);   /* altering, every hart */
    uam_status st = hooks ? uam_hook_add(hooks, 0x80012340 /* malloc */, on_malloc, *heap)
                          : UAM_ERR_INVALID;
    return st != UAM_OK ? st : uam_hook_add(hooks, 0x800123a0 /* free */, on_free, *heap);
}
```

   `uam_heap_realloc(h, ptr, size, site)` and `uam_heap_calloc(h, n, size, site)` are there
   for those variants, `uam_heap_alloc`'s third argument for an aligned one, and
   `uam_heap_block` for a "size of this block" function. The last argument of each is what
   reports call the allocation or free site; pass the caller's return address. The heap
   belongs to its machine and is freed with it; `board_fini` need not free it.
3. **Check the boot still passes** with the option on. Checking starts with the first
   allocation, so start-up code clearing the arena is fine. A hit during the boot after that
   is firmware code touching its old heap structures: the allocator's init, a heap walker,
   a statistics or integrity routine. Hook or stub those as well (they have nothing to walk
   now), or disarm the heap around them (`uam_heap_arm`). A function that returns the heap's
   free space gets a hook that answers from `uam_heap_get_stats`.
4. The heap is machine state and an altering instrument (type `heap`, named by its create
   call; its record is `heap/NAME`): create it before any snapshot is taken or loaded, and
   a snapshot taken with it is loaded with it (and the same name and arena); a snapshot's
   brick list names it.

What this does not test: the firmware's own allocator (its bugs, its fragmentation, its
reuse order). Keep the option off for bring-up and on for fuzzing.

## Snapshots
Snapshots save memory, the hart, virtual time, every device's `save` stream and registered
extra state; `snapshots.md` has the whole picture. What the board itself must do:

- Every device it creates takes part (`save`/`restore` or `UAM_BRICK_STATELESS`). The
  stock devices already do. A register view inside another device's allocation is saved by
  that device.
- Guest-visible board state goes in with `uam_machine_add_state(m, "board", save, restore, b)`
  (same `uam_state_put_*` stream as a device). The generated board has none: `os_path` is
  configuration.
- Build deterministically: the same options must give the same devices, in the same order,
  with the same names. Restore matches devices by name and order and refuses a different
  board, memory map or device list. It does not notice a different image or an option that
  builds the same devices: such a restore succeeds and then runs inconsistently (a guest
  reset re-places the other image). Load a snapshot only with the board build, `-o`
  options, images, `--ram`, rules and ports it was taken with.
- Images placed after a reset (and a reset hook that writes memory) go through the bus, so
  the pages are tracked. A hook that writes a backing store directly calls
  `uam_space_mark_dirty`.

## Board options, named images, network ports, link ports
- `-o key=value` → `uam_board_config_option(cfg, "key")` (NULL if absent). Use options for
  variants (console on which UART, straps, chip revision) instead of rebuilding.
- `--image name=path` → `uam_board_config_image(cfg, "name")`.
- `--nic port=SPEC` → `uam_board_config_netdev(cfg, "port")`; NULL means the cable is
  unplugged: create the MAC anyway, report link down.
- `--link port=HUB[,bus=BUS][,latency=TIME]` → `uam_board_config_link(cfg, "port")`, a
  `uam_link_port *` for a device that talks to another emulation (`links.md`); NULL means
  the option was not given: create the device anyway, with nothing on the wire. A port
  nobody takes is reported by the runner (`nothing uses link port ...`).
- `--console SPEC` → `cfg->console`, handed to exactly one UART model (a chardev has one
  frontend). The runner holds its input until the run starts, so fixed input
  (`string:`, `in=FILE`) survives the board's power-on reset and a `--load-snapshot`;
  `,after=PATTERN` and `script:FILE` release it only as the guest prints its prompts.
- The console, the `--nic` netdevs and the disks of `uam_board_open_disk` are backends:
  bricks of the world (`uam/backend.h`), not of the machine. The runner opens them
  (`/console`, `/PORT`; a disk is `/KEY`), the world frees them after the machine: a board
  never closes one. A board finds any backend it was not handed by its path:
  `uam_brick_chardev(uam_world_find(w, "/console"))`. A device takes a stream by setting
  its frontend in its seal op; a storage controller takes a store when it is attached, and
  one written through to its file then says so to the machine by itself (no
  `uam_machine_note_write_through` from the board), which fuzzing, `--record` and `--replay`
  refuse. A disk is volatile unless asked (`-o KEY-mode=rw` writes the file, `ro` refuses
  writes): the guest's writes last for the run and in its snapshots, the image is never changed.
- `--mmio-rule` needs nothing from the board; a board that always wants some rules can
  place them itself with `uam_board_add_mmio_rules` (`uam/boards.h`), but prefer a device.
- **Monitor commands of the board's own** (a button pressed, a strap changed, a device's
  hidden state shown): offer them from `build()` with `uam_monitor_offer_command(m, NAME,
  USAGE, HELP, FLAGS, fn, ctx)` (`uam/monitor.h`); every monitor created over the machine
  then has them. Flags: `UAM_MONITOR_STOPPED_ONLY` (refused while it runs),
  `UAM_MONITOR_CHANGES` (it changes the machine: `--monitor-log` records it). The command
  does what the board says; ember names no device. ember's
  `examples/external-board/emulation/ext_board.c` (`ext-id`) is the pattern.

## API checklist for your pinned commit
Ember is young and its API moves. Before writing code against a new pin, run these in the
checkout and copy whatever the tree uses:

```bash
git -C <ember> log --oneline -5                                   # what you pinned
grep -n "UAM_ABI_VERSION" include/uam/common.h                    # bumped on every struct/signature change
ls include/uam/ include/uam/dev/ include/uam/isa/                 # interfaces, stock devices, ISAs
grep -n "build\|uam_board_config_\|add_state" include/uam/machine.h  # board API
grep -n "uam_space_map_\|uam_map_attrs\|UAM_PRIO_\|dirty" include/uam/space.h    # mapping, priorities
grep -n "impl_min\|write_masked\|endian\|save\|STATELESS" include/uam/device.h  # device ops contract
grep -n "uam_state_put_\|uam_state_get_" include/uam/state.h       # snapshot streams
grep -n "uam_board_add_" include/uam/boards.h                     # board helpers (MMIO rules)
grep -n "uam_monitor_offer_command\|UAM_MONITOR_" include/uam/monitor.h  # board monitor commands (if present)
grep -n "_configure\|_ref;\|_BASE" include/uam/isa/mips32.h      # CPU models, address spaces (your ISA's header:
                                                                  # the second table of "Per ISA")
sed -n '/^static uam_status .*build/,/^}/p' boards/mips_ref.c     # how ember wires that ISA (its reference board)
grep -n "uam_hart_add_pc_hook\|uam_hook_action\|UAM_STOP_" include/uam/hart.h
grep -n "uam_calls_create\|uam_call_verdict" include/uam/calls.h   # a guest's calls answered
grep -n "uam_machine_set_frames" include/uam/machine.h            # what a frame is, for scripts' waits
sed -n '/static void usage/,/^}/p' src/runner/runner.c            # the runner's options
sed -n '/^ \* Exit status/,/\*\//p' src/runner/runner.c             # exit codes (also in uam-run --help)
sed -n '/Dependency rules/,/^## 4/p' docs/architecture.md          # layering (check-layering.sh mirrors it)
```

Then run `skills/tests/run-tests.sh <ember checkout>` (in the ember repository that holds
these skills): it scaffolds, builds and runs a board per ISA and the example devices against
that ember and reports what broke.
