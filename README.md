# UAM: a Universal Abstract Machine firmware emulator

UAM runs raw firmware images by lifting the native instruction set into a small,
ISA-neutral IR (47 opcodes, plus COV, CMPLOG and FRAME for instrumentation) and executing that IR. The abstract machine only does
computation. Memory, time, interrupts and devices all sit behind explicit interfaces,
with one module per concern.

- [docs/architecture.md](docs/architecture.md): modules, interfaces, dependency rules
- [docs/uam-isa.md](docs/uam-isa.md): the IR specification (normative)
- [docs/monitor.md](docs/monitor.md): the monitor, a live command channel into a run (`--monitor`, `uam-mon`, Ctrl-A m)
- [docs/threads.md](docs/threads.md): threads: the threaded runner (the machines of one world on several host threads, `uam-run --threads`, the determinism tester) and the thread rules (what the process shares, the thread sanitizer)
- [docs/link.md](docs/link.md): links between emulations (`--link`, `uam-link-hub`, free, loose and exact time)
- [docs/world.md](docs/world.md): boards of several machines (one process, exact time, link buses, cross wires, remote windows; `uam-run`, snapshots, the monitor, gdb and fuzzing on them; on one host thread or several)
- [docs/clock.md](docs/clock.md): clocks: the instruction clock, cycle clocks with cost tables (`-o clock=cycle|unit`), clock nodes and rate changes, and bus timing on the 6502 and the Z80 (each device access at its cycle, wait states, DMA steals)
- [docs/record.md](docs/record.md): recording a run's live input and replaying it (`--record`, `--replay`), and the media streams: video (`--video`, the VGA presenter), audio (`--audio`) and scripted input (`--input`)
- [docs/calls.md](docs/calls.md): a guest's system calls answered by a function of the board, in place of the guest's own software
- [docs/dma-map.md](docs/dma-map.md): the addresses a device was given, translated by another brick or by a hart's own page tables
- [docs/slots-buses-media.md](docs/slots-buses-media.md): devices put in and taken out while the machine runs (`--plug`), I2C and SPI buses, disks whose medium is changed (`--medium`) and how a store keeps what is written
- [docs/spu.md](docs/spu.md): the SPU and its memory flow controller: putting one in a machine, what is modelled
- [docs/gfx.md](docs/gfx.md): 3D drawing for device models, the capture stream (`--gfx`, `uam-gfx-replay`), showing a surface;
  [docs/gfx-view.md](docs/gfx-view.md): `uam-gfx-view`, a stream drawn with the host's GPU
- [docs/fuzzing.md](docs/fuzzing.md): coverage and the fuzz harness, its oracles, the brain
- [docs/fuzz-formats.md](docs/fuzz-formats.md): the site list, boundary file, coverage region and fuzz protocol
- [docs/fuzz-ideas.md](docs/fuzz-ideas.md): design notes on the fuzz brain's campaign side, and a backlog
- [docs/jit-perf.md](docs/jit-perf.md): the JIT's performance, how to measure it;
  [docs/jit-dead-puts-design.md](docs/jit-dead-puts-design.md) and
  [docs/jit-carry-design.md](docs/jit-carry-design.md): two of its design steps

Status: thirteen guest ISAs - RV32IMAC (+Zicsr, Zifencei, M-mode) on the `rv32-ref` board,
MIPS32r2 big/little-endian (CP0, an R4K-style TLB or fixed mapping, GPR shadow register sets,
vectored and external-controller interrupts, configurable CPU model) on the `mips-ref` /
`mipsel-ref` boards and, as a MIPS32 microcontroller, the PIC32 memory map with a vectored
interrupt controller on the `pic32-ref` board (`-o model=mx|mm|mz`), and ARMv7-A (ARM and Thumb-2 with interworking, banked modes, CP15 with
the short-descriptor MMU, generic timer; little-endian and BE8) on the `arm-ref` / `armeb-ref`
boards with a GIC, x86-64 (real, protected, virtual-8086 and long mode, SMM, x87/MMX/
SSE2) on the `x86_64-ref` board (a generic PC that starts boot flash or a BIOS ROM at the reset
vector), and 32-bit
PowerPC (the user instruction set with the FPU, and either privileged architecture as the CPU
model selects: the classic one of the 6xx/7xx/74xx - BATs, segments and the hashed page table -
or Book E - IVORs, critical and machine-check classes, TCR/TSR timers and watchdog, TLB arrays
with the MAS interface; implementation SPRs, DCRs and TLB interfaces left to the board) on the
`ppc-ref` board, the same with AltiVec (`-o altivec=1`) and as 64-bit PowerPC (a classic
processor of Version 2.01 with both computation modes, the segment lookaside buffer and the
hashed page table with large pages, and AltiVec as an option) on the `ppc64-ref` board, and
8-bit AVR (every core family of the AVR Instruction Set Manual: AVRe,
AVRe+, AVRxm (XMEGA, with its PMIC, DES and XCH/LAS/LAC/LAT), AVRxt (with its CPUINT) and
the reduced core AVRrc, each with the memory layout of common devices of the family) on the
`avr-ref` board, and AVR32 (both microarchitectures of the AVR32 Architecture Manual: AVR32A, the
UC3 class, with events on the system stack and an MPU, and AVR32B, the AP7 class, with
RSR/RAR per context, INT3 shadow registers, the P0-P4 segments, an ITLB and a DTLB and the
SIMD instructions; the DSP instructions on both) on the `avr32-ref` board with an AVR32-style
interrupt controller, and 8-bit PIC (the baseline, mid-range, enhanced mid-range and PIC18
instruction sets as CPU models of one module, with PIC18's extended instruction set as an
option; the core's own registers, hardware stack and interrupt gating, the peripherals left to
the board) on the `pic-ref` board, and the 8051 (the MCS-51 instruction set, with the
core's differences as CPU models: the 8051 and 8052, and a CIP-51-style core with extended
interrupts, SFR paging and code banking) on the `mcs51-ref` board with the 8051's own timers,
serial port and ports, the 6502 (the NMOS 6502 with its undefined opcodes, the 2A03 without
decimal mode and the WDC 65C02 as CPU models of one module) on the `6502-ref` board, and the
Z80 (documented and undocumented: the index registers' halves, the flags' bits 3 and 5,
MEMPTR, R, interrupt modes 0-2 and NMI; NMOS and CMOS models) on the `z80-ref` board with a
16550 and a Z80 CTC on its I/O ports, and Xtensa (a configurable core: the options of the
LX106, LX6 and LX7 cores as the ESP8266, ESP32 and ESP32-S3 have them, as CPU models of one
module - register windows, zero-overhead loops, booleans, MAC16, the single-precision FPU,
the XEA2 exceptions with up to seven interrupt levels, the NMI the highest, CCOUNT/CCOMPARE, Region
Protection - little- and big-endian) on the `xtensa-ref` and `xtensaeb-ref` boards, and the
SPU (the Synergistic Processor Unit: 128 registers of 128 bits, a local store, channels, run
control; its memory flow controller as a device) on the `spu-ref` board - run by a
reference interpreter or, with `--jit`, a native JIT for x86-64 and AArch64 hosts
with block chaining (a block optimizer feeds both). Every reference board but `avr-ref`,
`avr32-ref`, `pic-ref`, `pic32-ref`, `mcs51-ref`, `6502-ref` and `z80-ref` (the microcontroller
boards have one processor) takes `-o cpus=N`:
the processors run interleaved deterministically, so snapshots, coverage, fuzzing and the gdb
stub (one thread per processor; a stub per ISA when a board mixes cores of several) work on
multiprocessor machines too. Machine snapshots (boot
once, resume in milliseconds), a gdb stub, guarded and watched guest memory (`--guard`,
`--watch`), an opt-in check for reads of memory nothing wrote (`--fuzz-uninit`), a return guard and call stacks (`--guard-returns`, `--backtrace`), a guarded heap
a board puts behind a firmware's allocator, bring-up traces that are off until asked for (device accesses, system registers,
interrupt lines, the register and value a polling loop waits for, stamped console lines), a persistent-mode fuzz harness, host console and network backends (tap, tun, UDP,
pcap; a virtio-net device model), keys and pointer events from a script that can wait for what the guest does, or from a tool
(`--input`, `docs/record.md`), a guest's system calls answered by a board (`docs/calls.md`), a device's addresses translated
by a hart's own tables (`docs/dma-map.md`), a 3D drawing library for device models that gives the same
pixels on every host (`docs/gfx.md`), whose calls can leave a run as a stream (`--gfx`) that
`uam-gfx-view` draws with the host's GPU (`docs/gfx-view.md`), links that connect emulations over any channel with free, loose or exact timing (`docs/link.md`), boards of several machines in one process in exact time, on one host thread or, with the threaded runner, on several with the same result (`docs/world.md`, `docs/threads.md`), and a library build for out-of-tree boards. C11, no
dependencies beyond libc.

## Hosts

Ember builds and runs on any POSIX host with a C11 compiler (GCC or Clang) that has
`__int128`; the interpreter needs nothing more. The JIT has a code generator for x86-64
(`src/exec/jit_x86.c`) and one for little-endian AArch64 (`src/exec/jit_a64.c`), both on
the host-independent core in `src/exec/jit.c`; on any other host `--jit` falls back to the
interpreter. Guest behaviour does not depend on the host: every FPU model, the x87 and its
transcendentals included, computes on the software floating-point core (`uam/fp.h`), and
`meson test -C build` passes the same checks on both JIT hosts.

- **Linux on x86-64 and on AArch64**: everything, tested.
- **macOS on Apple silicon**: tested; `meson test -C build` passes every check whose
  firmware toolchain Homebrew has (below). Intel Macs are written for and not yet tested. The code arena
  is a `MAP_JIT` mapping that a thread switches between writable and executable
  (`pthread_jit_write_protect_np`), and the AArch64 code generator leaves `x18`, the
  platform register, alone. A binary signed with the hardened runtime needs the
  `com.apple.security.cs.allow-jit` entitlement. The tap backend is a vmnet host-mode
  segment and tun a utun interface, both needing root (`net-check` then runs as
  `sudo sh tests/net/net-check.sh build/tests/uam-test-run build/tests/firmware/nettest.elf`,
  and skips itself without it); the checks use a cross toolchain's `readelf` (or
  LLVM's) where the host has none, and stand-ins for GNU `timeout` and `sha256sum`.

To build for another host, give meson a cross file that names its compiler:
`meson setup build-a64 --cross-file cross/aarch64-linux-gnu.ini` configures an AArch64
Linux build next to the native one (`cross/x86_64-linux-gnu.ini` an x86-64 one). Run `meson test -C build-a64` on that host (or from the
build machine, once a second cross file tells meson how to run the host's programs: the
cross file's header says how). The firmware images are host-independent.

## Build and test

Ember builds with [meson](https://mesonbuild.com) (1.1 or newer) and ninja; nothing else
is needed for the library and the runner.

```bash
meson setup build                        # configure, once; the options: meson_options.txt
meson compile -C build                   # build/uam-run, build/uam-link-hub, build/uam-mon, the libraries (build/libuam.a), the test programs
meson test -C build                      # everything: unit tests, RISC-V, MIPS, ARM, x86, PowerPC, AVR, AVR32,
                                         # PIC, PIC32, 8051, 6502, Z80, Xtensa and SPU firmware self-tests, harts of
                                         # two ISAs in one machine, reset domains, the
                                         # external-board example, snapshot split runs (interpreter and JIT),
                                         # coverage and fuzzing checks, the gdb stub, the monitor, the runner's debugging
                                         # options, the cross-ISA benchmark's checksums, fuzz throughput
                                         # (and site lists, boundary files and the fuzz brain), links
                                         # between emulations and what a message costs, boards of
                                         # several machines under uam-run, the fuzz harness on
                                         # one of them (world-fuzz, world-fuzz-run), the threaded
                                         # runner (world-threads) and its determinism tester's
                                         # short mode (tester-*)
meson test -C build --suite threads-long # the determinism tester's long mode (left out of the
                                         # default run; about a minute and a quarter)
meson test -C build --suite runner       # one group on its own: unit, firmware, mips, arm, x86, ppc, avr,
                                         # avr32, pic, mcs51, pic32, 6502, z80, xtensa, mixed, domains, example,
                                         # snapshot, cov, fuzz, fuzz-lists, gdb, monitor, runner, world, link, gfx,
                                         # bench, fuzz-throughput, link-throughput
meson test -C build --list               # every test by name; `meson test -C build NAME` runs one
meson compile -C build firmware          # every test firmware image (build/tests/firmware*/)
meson compile -C build jitdiff-soak      # the JIT-against-interpreter differential test, at length
meson compile -C build xbench            # time the cross-ISA benchmark (docs/jit-perf.md; the script's
                                         # arguments: -Dxbench_args="--per-kernel")
meson compile -C build fuzz-throughput-record  # rewrite the figures the fuzz-throughput test checks against
                                         # (tests/fuzz/throughput.ref; on a quiet machine)
meson compile -C build link-throughput-record  # the same for the link-throughput test (tests/link/throughput.ref)
meson compile -C build net-check         # ARP/ping between an rv32-test guest and the host kernel over a real tap and tun
meson install -C build                   # headers, libraries, uam-run, uam-link-hub, uam-mon and uam.pc (meson setup --prefix DIR)
```

`meson configure build` lists the options and `meson configure build -Dname=value` changes
one: the toolchain prefixes of the test firmware (below), `buildtype`, `b_sanitize=address`,
`c_args`, `-Dtests=false` (the library and the runner only), `-Djitdiff_blocks=N` (the
length of `jitdiff-soak`), `-Dthroughput_ref=` (empty: the fuzz-throughput test only
reports), `-Dlink_throughput_ref=` (the same for link-throughput). The whole suite runs in a
`-Db_sanitize=address,undefined` build too (`meson test --timeout-multiplier 5`; the two
throughput tests then only report); for `-Db_sanitize=thread` there is
`tools/tsan.sh` (`docs/threads.md`).
`tools/clang.sh` does the same with the second compiler, in a build directory of its own:
the tree without a warning and the whole suite (`tools/clang.sh`), the suite under the
address and undefined-behaviour sanitizers (`--sanitize`), and with `--against build` the
results, snapshots and record logs of the two builds compared. Run it after a change to the
build, to shared headers or to anything that leans on what a compiler does.
`-Dgfx_view=auto|enabled|disabled` says whether `uam-gfx-view` is built (it needs the EGL and
OpenGL headers, and SDL2 for its window). The
tests are registered one per check (`rv32-ref` self-test on the interpreter,
on the JIT, each snapshot split, ...), run in parallel, and report failures by name; the
full output of each is in `build/meson-logs/testlog.txt`. A test firmware is built only
when its toolchain is found: the summary at the end of `meson setup` says which were, and
the tests of a missing one are left out, not failed.

Each toolchain is named by a prefix option (`-Dmips_cross=mips-linux-gnu-`: the compiler is
`<prefix>gcc`) or a tool option (`-Dnasm=`, `-Dsdcc=`), with the defaults given here.

The MIPS self-test needs `mips-linux-gnu-gcc` / `mipsel-linux-gnu-gcc` (`-Dmips_cross=`,
`-Dmipsel_cross=`); so does the PIC32 self-test (`pic32-ref`), which is built as MIPS32
little-endian.

The ARM self-test (built as ARM and as Thumb-2 code, little-endian and BE8) needs
`arm-linux-gnueabi-gcc` or `arm-none-eabi-gcc` (the first found; `-Darm_cross=` names another).

The firmware self-test needs a RISC-V GCC (`riscv64-linux-gnu-gcc`,
`riscv64-unknown-elf-gcc` and Homebrew's `riscv64-elf-gcc` all work; `-Driscv_cross=` names another).

On macOS, Homebrew core has the RISC-V, ARM, x86 (the benchmark's `x86_64-elf-gcc`), PIC,
6502, Z80 and SDCC toolchains and the generator check's rizin: `brew install meson ninja
riscv64-elf-gcc arm-none-eabi-gcc x86_64-elf-gcc nasm sdcc gputils rizin` (and `pip3 install
rzpipe`; Homebrew's rizin has no RISC-V disassembler, so that generator check skips RV32).
The rest come from elsewhere, each named with its option:

- AVR: `brew tap osx-cross/avr && brew install avr-gcc@14` (then `brew link --force
  avr-gcc@14`; GCC 14, see the AVR paragraph below).
- MIPS, PIC32 and PowerPC: musl-cross-make's GCC for `mips-linux-musl`, `mipsel-linux-musl`
  and `powerpc-linux-musl` (`brew install filosottile/musl-cross/musl-cross --with-mips
  --with-mipsel --with-powerpc` builds them), named with `-Dmips_cross=`, `-Dmipsel_cross=`
  and `-Dppc_cross=` (e.g. `-Dmips_cross=mips-linux-musl-`). The firmware is freestanding, so
  the C library does not matter.
- Xtensa LX6 and LX7: Espressif's `xtensa-esp-elf` release for `aarch64-apple-darwin`
  (`-Dxtensa_lx6_cross=…/bin/xtensa-esp32-elf-`, `-Dxtensa_lx7_cross=…/bin/xtensa-esp32s3-elf-`).
  The LX106 toolchain has no Apple-silicon build.
- 8051: as31 built from source with Debian's patches (below), named with `-Das31=`.
- AVR32: no toolchain runs on macOS; its checks are left out.

The PowerPC self-test needs a GCC for PowerPC: by default `powerpc64le-linux-gnu-gcc`, which
builds the 32-bit big-endian code with `-m32 -mbig-endian`; a 32-bit one works too
(`meson configure build -Dppc_cross=powerpc-linux-gnu-`). The 64-bit PowerPC tests are built
with the same compiler. The SPU's tests bring their own assembler
(`tests/firmware-spu/spuasm.c`).

The x86 self-tests are assembled with `nasm`; the x86-64 operating-system images (os-h4,
os-h4p) need a GCC for x86-64 (`x86_64-linux-gnu-gcc` or `x86_64-elf-gcc`, or `-Dx86_cross=`); the BIOS boot and gdb stub checks need `python3`,
as do the 8051, 6502, Z80, Xtensa and PIC32 firmware builds and their checks, the fuzz
tools' self-tests in `meson test -C build --suite unit`, and `meson test -C build --suite fuzz-lists`. That target's generator
check needs `rizin` with `rzpipe` (it is skipped without them) and also runs the Ghidra
route when it finds headless Ghidra with Jython (`GHIDRA_HEADLESS`, `GHIDRA_HOME`, `PATH`,
`~/ghidra*`, `/opt/ghidra*`).

The AVR self-tests (one per core family) and the AVR builds of the fuzz target and the
benchmark need `avr-gcc` and avr-libc (Debian: `gcc-avr`, `binutils-avr`, `avr-libc`), and
`python3` for their flag vectors. The reduced-core self-test only fits the ATtiny40's 4 KiB
with a GCC that makes small enough code: GCC 14 does (4040 bytes); 9, 15 and 16 do not.

The AVR32 self-tests, fuzz target and benchmark builds need `avr32-gcc`, from the AVR32 GNU
toolchain (3.4.3, gcc 4.4; no distribution packages it). `-Davr32_cross=PREFIX` points
the build at it (default `avr32-` in PATH); without it the AVR32 firmware checks are left
out. Its tools want `LC_ALL=C`, and its static binaries call the legacy vsyscall page,
which current kernels no longer provide: they crash in `time`/`gettimeofday` unless the kernel
emulates vsyscalls (`vsyscall=emulate`) or the two calls are patched into system calls.

The PIC self-tests (one per core family, and PIC18's extended instruction set) and the PIC
fuzz target are assembled with `gpasm` from gputils (Debian: `gputils`) and need `python3`;
without gpasm they are left out (`-Dgpasm=path` names another). There is no PIC build
of the benchmark: its data (about 20 KiB) does not fit an 8-bit PIC's data space.
The 8051 self-tests (one per core model) are assembled with `as31` (Debian: `as31`; built
from PJRC's 2.3.1 source it needs Debian's patches, without which it repeats each source's
last line, and every run uses the same temporary file, so parallel builds read each other's
input); the
8051 fuzz target and benchmark build need SDCC (Debian: `sdcc`). Without either, its checks
are left out (`-Das31=`, `-Dsdcc=` point the build at them).
The 6502 self-tests (one per core model) are assembled with SDCC's `sdas6500` and linked with
its `sdld`; the 6502 fuzz target and benchmark build need `sdcc` (all in Debian's `sdcc`).
Without them those checks are left out (`-Dsdas6500=`, `-Dsdld=`, `-Dsdcc=`).
The Z80 self-tests (one per core model) are assembled with SDCC's `sdasz80`, and the Z80 fuzz
target and benchmark build with SDCC; without them they are left out (`-Dsdasz80=`, `-Dsdldz80=` and `-Dsdcc=` name them).
The Xtensa firmware (self-test, fuzz target, benchmark) is built with each core's GNU
toolchain: the LX106's `xtensa-lx106-elf-` (Debian's `gcc-xtensa-lx106`), the LX6's and LX7's
`xtensa-esp32-elf-` and `xtensa-esp32s3-elf-` (Espressif's `xtensa-esp-elf` release). A model
whose toolchain is missing is left out (`-Dxtensa_lx106_cross=`, `-Dxtensa_lx6_cross=`,
`-Dxtensa_lx7_cross=` give the prefixes). No big-endian Xtensa toolchain is needed: the
big-endian self-test is the little-endian build laid out the big-endian way
(tests/isa-xtensa/le2be.py).

## Run firmware

```bash
build/uam-run build/tests/firmware/selftest.elf
build/uam-run --stats --trace exc --unknown-mmio zero path/to/firmware.elf
build/uam-run --raw-base 0x80000000 path/to/image.bin
build/uam-run -b arm-ref build/tests/firmware-arm/selftest-thumb.elf   # ARMv7, Thumb-2 code
build/uam-run -b armeb-ref build/tests/firmware-arm/selftest-arm-be.elf # big-endian (BE8)
build/uam-run -b ppc-ref build/tests/firmware-ppc/selftest.elf        # 32-bit PowerPC
build/uam-run -b ppc-ref -o model=booke build/tests/firmware-ppc/selftest-booke.elf  # Book E
build/uam-run -b ppc64-ref build/tests/firmware-ppc64/selftest.elf    # 64-bit PowerPC
build/uam-run -b spu-ref build/tests/firmware-spu/selftest.elf        # an SPU program
build/uam-run -b ppc-ref --raw-base 0xfff00000 --entry 0xfff00100 boot.bin   # a PowerPC boot ROM
build/uam-run -b x86_64-ref --image flash=fw.rom -o cpus=4       # a PC: boot flash ending at 4 GiB
build/uam-run -b x86_64-ref --image bios=bios.rom                # a legacy BIOS ROM (also below 1 MiB)
build/uam-run -b x86_64-ref --raw-base 0 --entry 0 flat.bin      # a flat image, entered in real mode
build/uam-run --raw-base 0x80100000 --entry 0x801002bc image.bin  # reset code not at the base
build/uam-run -b avr-ref build/tests/firmware-avr/selftest-eplus.elf   # 8-bit AVR (ATmega2560 layout)
build/uam-run -b avr-ref -o model=xm build/tests/firmware-avr/selftest-xm.elf  # XMEGA
build/uam-run -b avr32-ref build/tests/firmware-avr32/selftest-a.elf   # AVR32A (UC3 class)
build/uam-run -b avr32-ref -o model=b build/tests/firmware-avr32/selftest-b.elf  # AVR32B (AP7 class)
build/uam-run -b pic-ref build/tests/firmware-pic/selftest-pic18.elf  # PIC18
build/uam-run -b pic-ref -o model=enhanced build/tests/firmware-pic/selftest-enhanced.elf  # PIC16F1xxx
build/uam-run -b mcs51-ref build/tests/firmware-mcs51/selftest-8052.bin  # an 8052 (raw image at 0)
build/uam-run -b mcs51-ref -o model=cip51 build/tests/firmware-mcs51/selftest-cip51.bin  # CIP-51 style
build/uam-run -b 6502-ref build/tests/firmware-6502/selftest-nmos.bin  # NMOS 6502 (raw ROM image at 0x8000)
build/uam-run -b 6502-ref -o model=65c02 build/tests/firmware-6502/selftest-65c02.bin  # WDC 65C02
build/uam-run -b z80-ref build/tests/firmware-z80/selftest-nmos.bin  # a Z80 (raw image at 0)
build/uam-run -b xtensa-ref -o model=lx106 build/tests/firmware-xtensa/selftest-lx106.elf  # ESP8266's core
build/uam-run -b xtensa-ref build/tests/firmware-xtensa/selftest-lx6.elf  # the ESP32's core (lx6, the default)
build/uam-run -b pic32-ref -o model=mz build/tests/firmware-pic32/selftest-mz.elf  # PIC32 (MIPS32, TLB, EIC)
build/uam-run --jit path/to/firmware.elf       # native execution on x86-64 and AArch64 hosts
build/uam-run --jit --no-chain fw.elf          # return to the run loop after every block
build/uam-run --jit --perf-map fw.elf          # /tmp/perf-PID.map: perf names compiled blocks by guest pc
build/uam-run --jit --jit-opmap ops.txt fw.elf # which IR op each piece of native code came from
                                               # (tools/jitprof.py; docs/jit-perf.md)
build/uam-run --jit --jit-code code.txt fw.elf # the native code of every block, comparable across
                                               # builds (tools/identity.sh code; docs/jit-perf.md)
build/uam-run --caches kept fw.elf             # every hart keeps across an address-space switch what
                                               # its ISA proves unchanged (refused on an ISA that keeps none)
build/uam-run --no-opt path/to/firmware.elf    # skip the block optimizer
build/uam-run --cov-blocks --cov-out cov.map fw.elf  # block coverage map of a plain run
build/uam-run --fuzz-begin handler --fuzz-input uart0 --fuzz-replay crashes/ fw.elf  # fuzz: block coverage by default
build/uam-run --help
```

A board may declare **several machines** (a world of several machines, below). `uam-run`
runs them in one process, in exact time between them, and ends at the first that stops:
the exit status is that machine's (as for a board of one) and its closing line, named, is
the last. What acts in a machine names it: `machine=NAME` as a last item of the option
(or `MACHINE/NAME` in `hart=` or `space=`), `--image MACHINE=PATH`, `--console
MACHINE/SPEC`, `--nic MACHINE/PORT=SPEC`, `-o MACHINE/KEY=VALUE`; an option left without
one is refused with the machines listed. `--max-time TIME` bounds the run in world time,
and `--save-snapshot`/`--load-snapshot` take a world's snapshot. The test boards
`pair-test` and `rv32-mips-pair-test` (`build/tests/uam-test-run`) are examples:

```bash
build/tests/uam-test-run -b pair-test --image a=build/tests/firmware/pairtest-a.elf \
    --image b=build/tests/firmware/pairtest-b.elf --console a/stdout --console b/file:b.txt \
    -t link,machine=b --break main,machine=b
```

A console or network port with host input (`--console b/stdio`, a pty, a socket, a host
interface) reaches its machine and wakes it; one monitor runs over the world (`--monitor
unix:mon.sock`: a command names its machine, `regs hart=b/hart0`, stops are all-stop) and
gdb takes a stub per machine (`--gdb a/1234 --gdb b/1235`).

```bash
build/tests/uam-test-run -b pair-test --image a=build/tests/firmware/pairtest-a.elf \
    --image b=build/tests/firmware/pairtest-b.elf --gdb a/1234 --gdb b/1235
# then: gdb-multiarch pairtest-a.elf -ex 'target remote :1234', and one on :1235 for b
```

A fuzz run fuzzes one machine of the board, named by `--fuzz-begin`'s `hart=MACHINE/HART`,
with the others running beside it; a machine beside it that stops first is a verdict of its
own, crash (peer) (`docs/fuzzing.md`, "A board of several machines"):

```bash
build/tests/uam-test-run -b pair-test --image a=build/tests/firmware/fuzzpair-a.elf \
    --image b=build/tests/firmware/fuzzpair-b.elf --fuzz-begin fuzz_iteration,hart=a/hart0 \
    --fuzz-crash-pc fuzz_panic --fuzz-input uart0 --fuzz-replay crashes/
```

`--threads[=K]` runs the machines on K host threads (the threaded runner; default: as many
as the board has thread groups, at most the processors), with the result of one thread:
the same lines, digests, snapshots and exit status, two machines' lines in the order the
host wrote them. It helps where several machines are busy and the latencies between them
are long; the monitor, gdb, fuzzing and consoles that read the host refuse it (drop it for
those). `docs/threads.md` is its guide.

`docs/world.md` is the guide to boards of several machines: each option's treatment, what
is refused and why, snapshots, the monitor and gdb on a world, fuzzing one machine of
several.

Boards take options (`-o KEY=VALUE`) and named images (`--image NAME=PATH`); `--board list`
names the boards. The keys and image names are each board's own (the ones of the reference
boards are in this section); a key the board never looks up (a misspelling, another board's option, `-o cpus=2` on a
one-processor board) is a setup error: `uam-run: board 'rv32-ref' has no option 'bogus'`,
exit 2, after the board is built and before anything runs. A board's source says which keys
it reads (`uam_board_config_option`). Every reference board takes `--ram SIZE` and, but `avr-ref`, `avr32-ref`, `pic-ref`,
`pic32-ref`, `mcs51-ref`, `6502-ref` and `z80-ref`,
`-o cpus=N` (up to 8; `x86_64-ref` 64, Xtensa 4)
(`--quantum N`: instructions each processor runs before the next, default 4096; root ticks per round on cycle
clocks); `ppc-ref` takes
`-o model=classic|booke` (default `classic`), and `ppc-ref` and `ppc64-ref` take
`-o altivec=1` (the vector facility). `--map` prints any board's map on stderr. Default
RAM is 128 MiB at 0x80000000 on `rv32-ref`, 32 MiB at physical 0 on `mips-ref`, 64 MiB at 0 on
`arm-ref` and `ppc-ref` (which also has a 1 MiB boot ROM at 0xfff00000), 512 MiB on `x86_64-ref`,
16 MiB (`-o model=a`) or 32 MiB (`b`) on `avr32-ref`, and what the part has on `pic32-ref`
(512 KiB for `mz`); `--map` shows the size and place on any board. `avr-ref` takes `-o model=e|eplus|xm|xt|rc` (default `eplus`), each
with the memory layout of a common part of that core family, so firmware built for that part
runs (`e` ATmega328P, `eplus` ATmega2560, `xm` ATxmega128A1U, `xt` ATmega4809, `rc`
ATtiny40; boards/avr_ref.c has the map); its devices (a 16550, a timer, the test finisher) are
generic, not those parts' peripherals, and `--ram` sets the size of its SRAM. `avr32-ref` takes
`-o model=a|b` (default `a`: RAM at 0 and code memory at the reset address 0x80000000; `b`: code
memory at physical 0, reset through P2 at 0xa0000000, RAM at physical 0x10000000), with its
interrupt controller, a 16550 and the test finisher at 0xffff0800, 0xffff1400 and 0xffff1800.
`pic-ref` takes `-o model=baseline|mid|enhanced|pic18` (default `pic18`; the program memory and
data space of a PIC16F59, PIC16F877 and PIC16F19197, and the program memory of a PIC18F4620) and `-o xinst=1` (PIC18's
extended instruction set); its data space is RAM wherever the core has no register (except PIC18's 0x800-0xF5F, unmapped),
with a 16550, the test finisher and, except on `baseline`, a timer (boards/pic_ref.c has the map). gpasm writes Intel hex:
tests/firmware-pic/hex2elf.py turns a hex file and its listing into an ELF image with the
listing's labels as symbols.
`mcs51-ref` takes `-o model=8051|8052|cip51` (default `8052`): 64 KiB of program memory (128
KiB banked from 0x8000 on `cip51`, with PSBANK at SFR 0xB1 and SFR paging), external data RAM
below 0xFF00 (`--ram` sets its size) with the test finisher at 0xFF00, and in the SFR space the
8051's Timer 0/1 (TCON at 0x88), serial port (the console, SCON at 0x98) and ports P0-P3; an
image built with SDCC runs as a raw binary (`makebin -p`).
`z80-ref` takes `-o model=nmos|cmos` (default `nmos`; they differ in what OUT (C),0 writes):
64 KiB of RAM (`--ram` sets less), and on I/O ports (the low byte decoded) a 16550 (the
console, ports 0x00-0x07), a Z80 CTC (0x10-0x13), whose vectors serve interrupt mode 2, and
the test finisher (0xF0); images are raw binaries loaded at 0.
Every stock board takes `-o clock=insn|unit` (default `insn`, one tick per instruction; `unit` gives
each hart time of its own at one cycle per instruction, and several harts then take turns in rounds of
`--quantum` ticks). `mcs51-ref`, `z80-ref`, `avr-ref`, `6502-ref` and `pic-ref` also take `-o clock=cycle`
(each instruction costs what the model's manual says: machine cycles, T-states, clocks or instruction
cycles; the board's timers count them) and `-o osc=HZ` (the oscillator, with any clock); `--stats` prints
each hart's cycles. A board on a 6502 or a Z80 may also place bus timing on its hart
(`uam_hart_set_bus_timing`: each device access at its cycle inside the instruction, wait
states and DMA steals); the reference boards do not. See [`docs/clock.md`](docs/clock.md).
`xtensa-ref` (little-endian) and `xtensaeb-ref` (big-endian) take `-o model=lx106|lx6|lx7`
(default `lx6`; the cores of the ESP8266, ESP32 and ESP32-S3, with their options, interrupt
tables and vectors) and `-o cpus=N` (1-4; PRID 0xCDCD, 0xABAB, ...): RAM at 0x40000000, where
VECBASE and the reset vectors are (`--ram`, default 4 MiB), a 16550 at 0x60000000 (interrupt
5), timers at 0x60001000 (interrupt 10, edge) and 0x60002000 (interrupt 14, the NMI) and the
test finisher at 0x60003000; designer-defined TIE (the ESP32-S3's AI instructions, the ESP32's
double-precision helpers) is not modelled.
`pic32-ref` is a MIPS32 microcontroller with the PIC32 memory map (boot flash at 0x1fc00000,
program flash at 0x1d000000, RAM at physical 0) and a PIC32-style vectored interrupt controller;
`-o model=mx|mm|mz` (default `mx`) picks the core (mx: MIPS16e-capable, fixed mapping; mm: microMIPS-only; mz:
MIPS32 + microMIPS, a TLB, FPU and DSP), and on mz `-o bootisa=micromips` resets into microMIPS.
MIPS32, MIPS16e and microMIPS firmware runs (mx and mz switch between their two ISAs through
JALX and jumps to odd addresses; mm is microMIPS only), and mz has the FPU (FR = 0 and 1, in
either ISA) and the DSP ASE revision 2 (again in either ISA).
`6502-ref` takes `-o model=nmos|2a03|65c02` (default `nmos`): RAM from 0 to 0x7EFF (`--ram` sets
its size), an I/O page at 0x7F00 with a 16550 (the console, IRQ line 0), the test finisher at
0x7F10 and two general-purpose timers at 0x7F20 (IRQ line 1) and 0x7F30 (the NMI), and ROM from
0x8000 with the vectors at its top; a raw image is loaded at 0x8000 and the core starts at its
reset vector.
`x86_64-ref` takes the images `flash` (a CFI boot flash of up to 16 MiB ending at 4 GiB, its file only read; `-o persist=1` writes programs and erases back to it, which must then be whole 4 KiB blocks; fuzzing refuses it, as a restore does not undo the file, and so do `--record` and `--replay`) and `bios`
(a legacy BIOS ROM of 64 KiB to 1 MiB in 4 KiB steps, its last 128 KiB also just below 1 MiB), `-o apic-hz=HZ`
(the local APIC timer clock, default 1 GHz), `-o smm-map=intel64|amd64` (the SMRAM
save-state layout the firmware's SMM handler expects; `amd64` also brings AMD's SMM_ADDR,
SMM_MASK and HWCR.SMMLOCK: the TSeg closed outside SMM, locked until RESET),
`-o smm-code-chk=1` (offer Intel's SMM code-access check, which the firmware enables),
`-o smm-blocked=1` (offer Intel's MSR_SMM_BLOCKED/MSR_SMM_DELAYED: the processors that hold
an SMI while they wait for a startup IPI) and
`-o smm-confine=1` (an SMM instruction fetch outside SMRAM is a machine check, on any
vendor: a crash oracle for SMM call-outs).

With `--jit`, compiled blocks jump straight into each other (block chaining) instead of
returning to the run loop after every block, which pays off most on firmware with short
blocks: an RTOS boot on a MIPS32 board ran 7.6x faster (19.8 s to 2.6 s for 3e9 instructions).
Results are bit-identical with and without it, and to the interpreter. `--stats` reports how
many blocks were entered by chaining.

**Coverage is ember's own by default.** Fuzzing counts the blocks ember runs, with no site
list and no static analysis: N-gram edges (`--cov-ngram N`, `--cov-rotate`), a block ember had
to split counting once, a block resumed after a timer counting not at all, and interrupt
handlers kept apart from the code they interrupt (`--cov-irq`), so the map follows the code's
path only; `--cov-range SYM` keeps an RTOS's other tasks out, and harts of unlike ISAs count apart
(`--cov-by hart`: every hart; `--cov-by shared`: none). `--cov-blocks` asks for the same
on a plain run, and `--cov-out FILE` writes the raw map when the run stops. The interpreter and
the JIT produce byte-identical maps, and the guest runs exactly as without coverage. Overhead on a
synthetic worst case (a MIPS loop of 2-7 instruction blocks, 3e8 instructions): JIT 0.145 s
to 0.190 s (+31%), interpreter 2.93 s to 3.05 s (+4%). Real firmware has longer blocks.

`--fuzz-begin PC` turns the runner into a persistent-mode fuzz harness: it boots to PC,
snapshots there and runs every input from the snapshot, delivered through `--fuzz-input`
(`mem:ADDR`, `mmio`, `events:/input` for keys and pointer events, or a board input such as `uart0`), and classifies each run as ok, crash
(an exception, a `--fuzz-crash-pc`, a reset, a touched redzone or guard), hang or timeout, or
rejected when the route refuses an input. The `mem:` route can put read and/or write redzones
in front of its buffer and past the input in it (`before=N`, `after`). On a machine of
several harts, `--fuzz-begin PC,hart=NAME` fuzzes that hart (its arrivals alone are the
boundaries, and the input is written through it); the crash pcs, the route and
`--cov-range` take `hart=` (the route `space=` too), and a crash's line names the hart that crashed. `--fuzz-replay
FILE|DIR` runs saved inputs once each and exits with the most severe verdict of any input
(20/21/25 crash, else 22 hang, else 23 timeout, else 26 an input that depended on memory nothing
wrote (`--fuzz-uninit`, below), else 24 rejected, else 0). See [`docs/fuzzing.md`](docs/fuzzing.md).

`--fuzz-uninit[=PATTERN]` is opt-in and off by default: it re-runs the inputs that found new
coverage (every input under `--fuzz-replay`) from the same snapshot with the RAM pages no write
had reached filled with a pattern (default `0x1337c0d3`), and reports an input whose run differs
(its verdict, length, path or what the devices were sent): a read of memory the firmware never
wrote, which is zero here and garbage on hardware. It is a differential check at page
granularity, not a shadow memory, so a clean result is not a proof; `--fuzz-uninit-exclude
LO-HI` leaves RAM the hardware zeroes out of the fill. Read "Reads of memory nothing wrote" in
[`docs/fuzzing.md`](docs/fuzzing.md) before relying on it.

Begin, end and crash pcs are addresses or ELF symbols (`--fuzz-begin net_rx`). **Site lists
are opt-in**, for targets that are worth the static-analysis pass (instrumenting chosen points
only, site names in errors, coverage keyed on a list you control: `docs/fuzzing.md`, "Block
coverage or a site list"): made by `fuzz/tools/gen_sites.py` and `gen_boundaries.py` on rizin or
headless Ghidra, `--cov-sites fw.uams` replaces block coverage with site-id or hashed-pc
N-gram coverage (N=1..8, optionally order-sensitive),
`--cov-boundary fw.uamb` replaces `--fuzz-begin`/`--fuzz-end`, and `--cov-strict` checks every
site's bytes in memory against the list. `--fuzz-net HOST:PORT` lets ember's coverage-guided
brain (`fuzz/tools/fuzz_brain.py`) drive the campaign: a queue with a favored set,
calibration, trimming and nine power schedules, ember dictionaries, adaptive mutation
operators, compare logging (an input-to-state stage that writes the values the target's
compares expected into the input) and sparse coverage replies, with ember itself mutating
(havoc, splice and dictionaries in batches), trimming and deriving the input-to-state
candidates; `fuzz/tools/fuzz_launch.py` runs several brain +
ember workers that boot the firmware once and share their queues. `--cov-shm PATH` publishes the maps in a
shared-memory coverage region. The formats are in [`docs/fuzz-formats.md`](docs/fuzz-formats.md).

A run is as bounded as you make it: with neither option, a guest that spins forever runs
until it is stopped. `-n N` bounds guest instructions and `--max-ticks N` bounds virtual
time, which also advances while the hart idles in WFI/WAIT (both exit 124). When a hart
waits for an interrupt that the device timers can never deliver (an interrupt line left
unwired, say), `--max-stall N` timer events with no instruction retired (default 4194304)
end the time skipping: with a console or network input attached, the run sleeps until
input arrives (typing still wakes the guest, SIGINT/SIGTERM still stop it); with none,
nothing can ever wake the hart and the run stops as a livelock (exit 128). Idle time costs next to
nothing (the default 4194304 events take about 0.1 s). Virtual time never passes 2^62 ticks.
All of these are counted in virtual time, so runs stay deterministic.
The other exit statuses: the firmware's own status when it ends the run (0-123 or 130; any other value exits 1), 2 usage or setup error
(including a library/header ABI mismatch), 125 deadlock (waiting with nothing that could wake it),
126 internal error or fetch-fault loop, 127 breakpoint or debug trap, 129 a `--guard`, the return
guard or a guarded heap stopped the run, 130 SIGINT/SIGTERM, 131 `--unknown-mmio stop` stopped it at an unmapped access,
132 the link hub went away (`--link`), 133 a `--replay` that diverged or whose digests disagree
([`docs/record.md`](docs/record.md)). `--fuzz-replay` has its own (20-25, above).

```bash
build/uam-run -n 50000000 --max-ticks 1000000000 fw.elf   # bound both instructions and idle time
```

`--unknown-mmio zero|echo` keeps firmware running past unmodelled peripherals and
logs the first access to each address. That log is the bring-up to-do list.
`--unknown-mmio stop` instead stops at the first such access (exit 131), one item at a time.

`--mmio-rule` answers individual unmodelled registers, for when firmware needs more than
zero, for example a status register that must read "ready". The syntax is
`ADDR[+SIZE]=POLICY[,width=N][,set=MASK][,clear=MASK]`, and the policies are `zero`, `echo`,
`fixed:VALUE`, `fault` (bus error), and `input`, which reads the next bytes of
`--mmio-input FILE` (for fuzzing). Rules sit over a board's catch-all windows and unmapped
holes and under its real devices; later rules win where they overlap. Values are what the
CPU reads, on either byte order. Registers are 4 bytes unless `width=` says otherwise. `-v`
logs each rule's first access to each register and an access summary. A rule is an instrument
on the address space, not a device of the board (the monitor's `bricks` lists it among the
instruments, `map` shows its region), and the monitor's `mmio-rule` places one while the
machine runs. A snapshot holds each rule's
state, so one taken with rules is restored with the same rules; a different set is refused,
with a line naming the rule.

```bash
build/uam-run --mmio-rule 0x18040000=fixed:0x1 fw.elf                 # a status register reads 1
build/uam-run --mmio-rule 0x18020000+0x100=echo,set=0x60 fw.elf       # read back writes, bits 5-6 set
build/uam-run --mmio-rule 0x18060010=input,width=1 --mmio-input case.bin fw.elf
```
Every trace is off unless asked for; a normal run prints only the catch-all windows'
to-do list and how it ended. `--trace LIST` (repeatable, comma-separated) turns on the
ones a bring-up step needs, all on stderr:

| kind | what it shows | for |
|---|---|---|
| `exc` | exceptions (`exc: kind=2 (load-fault) pc=.. cause=.. tval=.. icount=N`), interrupts taken (handler, the pc they came from, the pending lines), resets; at the stop, the exceptions counted by kind, cause and pc, and the interrupt handlers entered | where control went; an exception storm in one line |
| `call` | every call instruction (a system call, a breakpoint, a conditional trap that fired) and what became of it: `call: system number=0 pc=0x80000012 answered by sys0 icount=5`, or `declined` by every instrument asked, or `not offered`: there is none for it (`docs/calls.md`). An answered call is no exception, so `exc` does not show it; not in `all` | a board that answers its guest's calls: which number is missing |
| `blocks`, `ir` | every block executed; the IR of each translated block | control flow, the lifter |
| `mmio` | every access a device serves (MMIO, a ROM device in device mode, an unmapped address, x86 ports): `mmio: r 1 0x10000005 uart0+0x5 = 0x60 reg=LSR pc=0x8000025e icount=141` (with ` reg=NAME` after the value for a device that names its registers); at the stop, one line per register: `mmio:   0x10000005 uart0+0x5: 324 reads (always 0x60), 0 writes, first pc=0x8000025e reg=LSR` | the register protocol a driver speaks: what to model, in which order, with which values |
| `mmio-summary` | only that per-register summary | the register map a firmware uses, on a long boot; the register a stalled run polls (the most accessed one, reads that always return the same value) |
| `sysreg` | the first read and the first write of each system register (CSR, CP0, CP15, SPR, MSR, ...) with value and pc, every access that faults, and a per-register summary at the stop; `sysreg-all`: every access | which core and implementation registers the firmware relies on |
| `irq` | each change a wire carries, by its ends' paths (`irq-in: uart0:irq -> plic:in10 = 1 icount=N`), and each change of a hart's interrupt input that comes another way (`irq-in: hart0:mei = 1`); at the stop, each input's rises and falls and whether an interrupt is pending and enabled | "was the interrupt raised, did it reach the CPU, is it masked" |
| `console` | each line the guest prints, with the icount and pc of its first byte | lining console output up with `--trace-after`, `--snapshot-at`, `-n N -d` |
| `dma` | every DMA transfer a device makes: `dma: r 16 0x80001720 dram+0x1720 pc=.. icount=N` | descriptor rings and buffers of network, storage and DMA engines |
| `link` | every message a link port sends or hands to its device: `link p0 rx time=5003000 key=0x0 flags=0x0 kind=0 len=17 data=.. at=5003000 pc=.. icount=N` (times in the hub's unit: picoseconds) | what two emulations said to each other, and when (`docs/link.md`) |
| `slot` | every change of what is in a slot: `slot: slot0: card out, card2 in at tick 7000 icount=N ...` | was the card there when the driver looked (`docs/slots-buses-media.md`) |
| `i2c`, `spi` | every start, byte and stop on an I2C bus, every select and word on an SPI bus, with the positions that answered: `i2c: i2c0: start 0x51 write: ack t1 at tick N` | a driver's transactions; an address nobody answers |
| `all` | `exc,mmio,sysreg,irq,console,dma,link,slot,i2c,spi` | a first look at a short run |

`--trace-mmio-range LO:HI` limits the `mmio` trace (and its summary) to physical addresses in
[LO, HI); with `-t mmio-summary` it gives the summary of that range without the per-access
lines, and on its own it turns the `mmio` trace on. `--trace-file FILE` writes the traces (and `--watch`, `--history`, the log lines of `--on`
rules) to FILE instead of stderr, where the logs and the runner's own lines stay.

Three more probes for "how did it get here" and "what does it want":

- `--history N` keeps each processor's last N events (blocks entered, exceptions taken,
  interrupt handlers entered) and prints them at the stop, oldest first; with
  `--fuzz-replay`, for each input that is not ok. With `--jit` blocks are not chained while it
  is on.
- `--unknown-mmio stop`: the first access to an address nothing decodes does not happen; the
  run stops at its instruction (exit 131) with a line naming the access, so `-d`,
  `--dump-mem` and `--save-snapshot` capture the machine right there. It is for bring-up runs,
  not fuzzing.
- `--log-pc ADDR,REG,...` (ADDR, as for `--break`, may be an ELF symbol, `SYMBOL[+OFFSET]`)
  adds register values (as the ISA's gdb description names them:
  `a0`, `r3`, `eax`, ...; an unknown name lists them) to each arrival: a function's
  arguments, a return address.
To see what a stalled run waits on, `--trace mmio` on the register it reads over and over
shows the value it keeps getting. The catch-all logs (`unknown-mmio`, `unimp`, `mmio-stub`,
the PC `master-abort`) name the instruction of each first access (`pc=0x... icount=N`), and
`--log-stamp` starts every log line made while the guest runs with `@ICOUNT`
(`@ICOUNT:HART`, the hart's name, on a hart other than the machine's first). All of it is
the same with and without `--jit`.

```bash
build/uam-run -t mmio --trace-mmio-range 0x18040000:0x18041000 fw.elf   # one peripheral's protocol
build/uam-run -t sysreg,irq,console fw.elf    # system registers, interrupt lines, stamped console
```

`--trace ir` prints every translated block in the IR's text form; `--trace blocks`
can be narrowed with `--trace-range LO:HI` and `--trace-after N` (which holds back every
trace but `ir`; the `sysreg` and `irq` summaries, and what counts as a register's first
access, start from there too). Every trace line carries the `icount` (and `hart=NAME` on a
hart other than the machine's first), and so do `--watch` lines, so the traces can be merged
by icount.
An unknown trace name is an error (exit 2). With `--fuzz-replay` (or a fuzz campaign) each
input gets its own section: `trace: input ID`, its lines, then its summaries. A block trace lists every
block also with `--jit`: blocks are not chained while it is on. `--trace-after N` is an
absolute instruction count, like the `icount` the runner prints, and a snapshot keeps that
count; `--trace-after +N` counts from where the run starts. `-n` and `--max-ticks` always
count from where the run starts (after `--load-snapshot`, from the snapshot).

```bash
build/uam-run --log-pc 0x8023f00c fw.elf      # report every arrival at a pc
build/uam-run --log-pc 0x8023f00c,a0,a1,ra fw.elf   # ... with register values
build/uam-run --history 64 -n 50000000 fw.elf # the last 64 blocks/exceptions/interrupts at the stop
build/uam-run --unknown-mmio stop -d fw.elf   # stop at the first unmapped access, dump the hart
build/uam-run --break 0x8023f00c -d fw.elf    # stop there and dump the hart
build/uam-run --break 0x8023f00c --dump-mem 0x80100000+256 fw.elf   # and hex-dump guest memory
build/uam-run --break 0x8023f00c --dump-mem p:0x100000+64K=heap.bin fw.elf  # physical, raw to a file
build/uam-run --guard 0x80100000-16+16:w fw.elf   # stop before any write within 16 bytes of an address
build/uam-run --watch p:0x3000+4 fw.elf          # log every access to 4 physical bytes
build/uam-run --gdb 1234 fw.elf               # then: gdb-multiarch fw.elf -ex 'target remote :1234'
                                              # (gdb: `monitor help` for ember's monitor commands)
build/uam-run --monitor unix:mon.sock fw.elf  # then: build/uam-mon mon.sock (stop, step, until, regs,
                                              # x, break, guard, rule, trace, cont...; docs/monitor.md);
                                              # --console stdio-raw: Ctrl-A m
build/uam-run --console pty fw.elf            # console on a pseudo-terminal (also tcp:PORT, unix:PATH,
                                              # stdio-raw, stdout (output only), file:OUT[,in=FILE], string:TEXT,
                                              # script:FILE, null, link:PORT: another
                                              # emulation's UART, "Links between emulations")
build/uam-run --console 'string:ls\n,after=# ' fw.elf  # type "ls" once the shell's prompt is printed
build/uam-run --uart-input 'ls\n' fw.elf      # shorthand for --console 'string:ls\n'
build/uam-run --input keys.txt fw.elf         # keys and pointer events from a script, to the
                                              # board's input controller (an 8042, ...); --input tool:
                                              # from the monitor's `event` (docs/record.md)
build/uam-run --video file:frame- fw.elf      # the board's display (a VGA presenter) to a PPM a
                                              # frame; --audio wav:out.wav its sound (docs/record.md)
build/uam-run --record s.log fw.elf           # record the console typed (live input) to s.log, then
build/uam-run --replay s.log fw.elf           # run it again from the log (docs/record.md)
build/uam-run --plug slot0=card@5000 fw.elf   # put a card into the board's slot at tick 5000;
                                              # --medium disk0.a=STORE@TICK changes a drive's
                                              # medium (docs/slots-buses-media.md)
build/uam-run --realtime fw.elf               # pace virtual time to the host clock
build/uam-run --map -n 1 -b mips-ref fw.elf   # print the bus map on stderr, then run: -n 1 stops at
                                              # once (--map alone goes on; with no image the board
                                              # runs empty memory and ends with exit 126)
```

On a machine of several harts or address spaces, the options that mean one take it as a last
item, by the brick's name (`hart0`, `bus`: what `--map` and `-d` print) or as
`MACHINE/NAME`: `hart=NAME` on `--break`, `--log-pc` (its registers are that hart's ISA's),
`--snapshot-at`, `--history N`, `--backtrace=hart=NAME`, `--guard-returns`, and `--trace`
(the `blocks`, `ir` and `exc` lines); `space=NAME` on `--guard`, `--watch`, `--mmio-rule`,
`--map=space=NAME` and `--trace` (`mmio`, `mmio-summary`, `dma`); `--dump-mem` takes
either (a virtual address is translated as that hart, or as the first hart of the space,
sees it). Without one, a pc option is on every hart and an address in the machine's first
space. A name that is not there is an error that lists the names there are.

```bash
build/tests/uam-test-run -b rv32-mips-test --image mips=mips.elf --break 0x80020020,hart=hart1 rv.elf
build/uam-run --log-pc 0x8023f00c,a0,hart=hart1 --history 64,hart=hart1 -o cpus=2 fw.elf
```

`--dump-mem` and gdb read memory without side effects. A device region (a ROM or flash window
served by a read handler, a frame buffer) is readable only if its device implements
`uam_device_ops.peek`, a side-effect-free read (ember's VGA memory and PCI option ROMs do);
otherwise the dump names the region and its device and writes no file. On PC boards a memory access
no device claims reads all ones (master abort), as on hardware; an unclaimed I/O port on
`x86_64-ref` reads as zero and ignores writes. The first access at each memory page or port is
logged as a warning, and the most frequent are listed at the end of the run.

`--on RULE` checks a condition and acts at a place in the guest's run:
`WHERE[,hart=NAME][,space=NAME][,if COND][,count=N][,delay=N][,name=NAME],ACTION[,ACTION...]`.
WHERE is `pc=ADDR` (each arrival there, before that instruction), or `write=`, `read=` or
`access=[p:]ADDR[,len=N]`: each instruction that stores to, loads from, or touches those N
bytes (1 unless given; in the space `space=` names, else the one the `hart=` hart executes in,
else the machine's first; virtual as that hart, or the first of the space, maps them when the
run starts, `p:` physical), once that instruction has completed. The actions are `set DST=EXPR` (store into a register or
into memory, `[ADDR]`), `log [EXPR...]` (a line with each value:
`rule NAME: hart0 pc 0x.. a0=0x1 [sp+8]:4=0x20 icount=N`; an access rule's line also says
`write 4 at 0x.. value 0x..` and names the accessing instruction), `dump [p:]ADDR LEN` (a hex
dump of up to 64K bytes) and `stop` (exit 127, as `--break`). Expressions are C's on unsigned
64-bit values: numbers, registers as the ISA's gdb description names them (and `pc`), the
ELF image's symbols, memory as `[ADDR]` or `[ADDR]:1|2|4|8` (virtual, as the processor maps
it, in its byte order; `[p:ADDR]` is physical), in an access rule `addr` and `value` (the
address touched, the value stored or loaded), with
`( ) - ~ ! * + - << >> < <= > >= == != & ^ | && ||`. `if COND` fires the rule only when COND
is not zero, `count=N` at most N times, `hart=NAME` for that hart only (its name, `hart1`; on
harts of unlike ISAs a rule that names a register needs it). `cpu=N` is an error that
names `hart=`. `delay=N` makes the
rule's stores happen N ticks of virtual time after it fires, with the values and addresses
worked out when it fired, and the rule does not fire again before: something that answers a
request after a while. One mechanism gives conditional breakpoints, value logs, "who writes
this" and injected results, and it can stand in for something the machine does not model: a
firmware that spins until a coprocessor stores the value it expects, through a pointer it
holds, gets that value where it looks, and its own code runs on unchanged:

```bash
build/uam-run --on 'pc=0x9a144b2,set [[rsp+0x30]:4]:4=[rsp+0x38]:4' ...  # the word a wait loop polls
build/uam-run --on 'write=p:0x7f000,len=4,if value==1,delay=2000,set [p:0x7f010]:4=0x80000001' ...
                                                                         # a doorbell answered a while later
build/uam-run --on 'pc=parse,if a1>0x400,log a0 a1 [a0]:4,stop' fw.elf   # a conditional breakpoint
build/uam-run --on 'write=rx_count,len=4,log value' fw.elf               # who writes a variable, and what
build/uam-run --on 'pc=send,dump a0 a1' fw.elf                           # a buffer each time it is sent
build/uam-run --on 'pc=0x8000456c,count=1,set a0=-1' fw.elf              # one call fails, once
build/uam-run --on-file board.rules fw.elf                               # one rule per line, # comments
```

Rules read and write memory as a debugger does: reads see RAM, ROM and what a device shows
without side effects, stores reach RAM only, and no device, watch, guard or other rule sees
either. An access rule sees the processors' data accesses to RAM, ROM and devices alike (not
fetches, gdb or DMA), and an instruction that touches its range more than once fires it
once. An operand that cannot be read makes its condition or action fail without stopping the
run; the stop line says how many failed, `-v` names the first, and `--stats` prints each
rule's arrivals and firings. Rules are configuration, like breakpoints, with one exception:
how often a `count=N` rule has fired, and the stores of a `delay=N` rule that are on their
way, are machine state, so a snapshot keeps them (a fuzz iteration sees the rule exactly as
the first one did), and a snapshot taken with rules that have a count or a delay loads only
with the same such rules. A hooked pc ends its block and is not skipped as a spin loop, so a
rule on a wait loop is checked on every pass; a watched range takes its pages off the fast
memory path. `uam/rules.h` is the same in a program: a board can carry the rules its
firmware needs instead of a command line.

`--guard [p:]ADDR[-BEFORE][+AFTER][:r|w|rw][,stop|,fault|,log][,name=NAME]` guards the bytes
`[ADDR-BEFORE, ADDR+AFTER)` (a bare ADDR is one byte; ADDR is virtual unless `p:`). A data access
that touches them in the given directions (default both) is refused and stops the run at that
instruction (`stop`, the default: exit 129, SIGSEGV in gdb), becomes a bus fault for the guest
(`fault`), or is allowed and logged (`log`; `--watch SPEC` is `--guard SPEC,log`). Instruction
fetches, gdb and `--dump-mem` reads and DMA are not guarded. `uam/guard.h` is the same in a
program; the fuzz harness builds its redzones on it ([`docs/fuzzing.md`](docs/fuzzing.md#guards---guard---watch)).

`--guard-returns` stops the run (exit 129) when a return goes to an address that no call
instruction returns to, which is what a smashed return address looks like on memory where
nothing faults; `--return-ok ADDR` names a target a firmware returns to on purpose (a
scheduler entering a new task), and `--guard-returns=log` lists those. `--backtrace` prints
the calls each processor is inside when the run stops, named from the ELF's symbols. For
heap bugs ember has a guarded allocator (`uam/heap.h`: redzones, a quarantine, byte-exact
checks, double and bad frees) that a board runs in place of the firmware's own by hooking
the firmware's allocation functions; which functions those are is the board's knowledge, so
there is no switch for it. All of it is in
[`docs/fuzzing.md`](docs/fuzzing.md#memory-oracles-the-return-guard-and-the-guarded-heap).

Fixed console input (`string:TEXT`, `file:OUT,in=FILE`) reaches the guest when the run starts,
after the board's power-on reset and any `--load-snapshot`, never while the board is being built.
Firmware that drains its UART while booting, or an OS driver that clears the receive FIFO,
discards input typed ahead like this, as real hardware does. To type at a prompt instead, add
`,after=PATTERN` as the last option: each line of the input (through its `\n`) waits until the
guest has printed PATTERN (`\n`, `\r`, `\t`, `\\`, `\xHH` escapes; the rest of the spec, commas
included). Nothing is queued before the prompt, so nothing during boot can eat it, and the run stays
deterministic: the guest's output is. A session with different prompts is a script,
`--console script:FILE` (or `file:OUT,script=FILE`), one step per line:

```
# log in, then run a command
expect login:\x20
send root\n
expect #\x20
send /wmi_example\n
```

`expect TEXT` holds the following steps until the guest prints TEXT (only output after the step is
reached counts); `send TEXT` queues TEXT. The text is everything after the keyword's single space,
with the escapes above. Input still waiting at the end of the run is reported as a warning.
Patterns match output of this run: after `--load-snapshot` at a prompt that is not printed again,
use plain input (`--load-snapshot shell.snap --console 'string:help\n'`).

Keys, pointer buttons and pointer motion come from a scripted input file, `--input FILE`, written
the same way, one step a line:

```
# at the boot menu, down twice and enter; later type a name at the prompt
expect Boot menu
wait 10ms
press down down enter
expect login:\x20
type root\n
button 0 down
move 40 -12
button 0 up
```

`expect TEXT` waits for the console as above; `wait TIME` waits that long from the step, `at TIME`
until the machine's time from power-on (TIME in ticks, or N with `ns`, `us`, `ms` or `s`);
`down KEY...`, `up KEY...` and `press KEY...` press and release keys by ember's names (`a`, `0`,
`enter`, `left-shift`, `f1`, `kp-7`, ... in `uam/input.h`); `type TEXT` types text as a US
keyboard does, shift included; `button N down|up`, `click N...`, `move DX DY`, `wheel D` and
`axis N VALUE` are the pointer's; `frame N` and `wait N frames` wait for the board's frames,
`on WHERE` until the guest reaches a pc or touches memory (`on write=flag,if value==1,count=2`) and `poll TIME COND`
until a condition holds; `device N` sends what follows to the board's input device N.
Event lines in a row enter together. The events go to the world's input stream `/input`, which a
board's input controller takes (an 8042 makes scan codes and mouse reports of them); a board
with none is refused. The script begins when the run starts, is deterministic (a snapshot keeps
its place; `--record` names it in the log by its digest instead of recording it) and is taken
with fuzzing as a console script is, on a board of several machines and with `--threads` too.
`--input tool` opens the stream for the monitor's `event "press enter"` instead of a script, and the
monitor's `until frame 3` runs to such a wait. The guide is [`docs/record.md`](docs/record.md).

The console and each `--nic` port are backends: bricks of the world rather than of the machine,
named `/console` and `/PORT` (a board's disks `/KEY`, whose image files are not changed unless
`-o KEY-mode=rw` asks for it), freed after the machine and in no
snapshot's brick list; what a stream a device took holds undelivered is the machine's state, and a
snapshot keeps it (the record `backend/NAME`).
A stream whose input comes from the host as the guest runs (stdio, a pty, a socket, tap, tun, UDP,
a link to a hub in another process that keeps no exact time) is *live*: a tool that needs a
deterministic run (`UAM_NEED_DETERMINISTIC`) refuses one a device took, unless it is held or opened
for output only (`stdout`). The monitor's `bricks` lists them, each with who took it.

## Snapshots

Boot once, then start every later run from the booted state:

```bash
build/uam-run --break 0x8023f00c --save-snapshot booted.snap fw.elf   # stop where "booted" is, save
build/uam-run --snapshot-at 0x8023f00c --save-snapshot booted.snap fw.elf  # or save there and run on
build/uam-run -n 100000000 --save-snapshot booted.snap fw.elf         # or after N instructions
build/uam-run --load-snapshot booted.snap -n 5000000                  # resume (same board and options)
```

A run split by `--save-snapshot` / `--load-snapshot` is bit-identical to the uninterrupted run,
whichever backend (interpreter or `--jit`) runs each half. Without `--snapshot-at`, the snapshot
is saved when the run stops, Ctrl-C included.

A snapshot is of one sealed machine and carries its brick list: the harts, address spaces,
clock and devices in the order placed, then the altering instruments placed on it (MMIO
rules, a guarded heap, a set of `--on` rules once one of them stores). It restores only into
a machine built and altered the same way; the first difference is refused, naming the brick.
Observing instruments (coverage, traces, guards) are not in the list; one that keeps machine
state (the call tracking of `--guard-returns` and `--backtrace`) saves it as a record of its
own. The file format is version 6, and a file of another version is refused with a message.
A world of several machines has one snapshot of them all (`uam_world_snapshot_take`): every
machine and the world's turns, in the same format (`docs/world.md`).

In-process, `uam/snapshot.h` restores a machine in microseconds. Writes are tracked per 4 KiB
page, so restoring the last snapshot copies back only what the guest changed, and translated or
JIT-compiled code is kept for unchanged pages:

```c
#include "uam/snapshot.h"

uam_snapshot *booted;
uam_machine_run(m, boot_insns);          /* the slow part, once */
uam_snapshot_take(m, &booted);           /* or uam_snapshot_load("booted.snap", &booted) */
for (int i = 0; i < n_tests; i++) {
    uam_snapshot_restore(m, booted);
    /* ... feed input, uam_machine_run(m, budget), check the outcome ... */
}
uam_snapshot_save(booted, "booted.snap");
uam_snapshot_free(booted);
```

Every device must take part. Implement `save` and `restore` in its `uam_device_ops` (in its
brick type, `.brick`) with the
state stream in `uam/state.h`, or set `.flags = UAM_BRICK_STATELESS` if it holds no
guest-visible state. Save registers, FIFOs, latched conditions and counters, and timers
(`uam_state_put_timer`) and output lines (`uam_state_put_signal`). Don't save wiring,
configuration or host handles. Board-private state goes in with `uam_machine_add_state`.
Taking a snapshot fails, naming the culprit, if a device has neither, or if an armed timer is
not saved by its owner. Code that writes a RAM/ROMD backing store directly, rather than through
the address space or `uam_space_romd_dirty`, must report it with `uam_space_mark_dirty`.

## Networking

A board names its network ports; `--nic PORT=SPEC` (repeatable) plugs one into a host
backend, and a port left out is an unplugged cable. Backends:

| SPEC | what the guest is attached to |
|---|---|
| `tap:[IFNAME]` | a Linux tap interface: a real Ethernet segment (bridge it, or give the tap an address) |
| `tap:[HOSTADDR[/PREFIX]]` | macOS: a new vmnet host-mode segment (root), the host at HOSTADDR on its bridge interface (`tap:10.0.2.2/24`; empty: vmnet's choice) |
| `tun:[IFNAME]` | a tun interface (IP only) behind an adapter that answers ARP / IPv6 ND as one host-side station: Linux tun, or on macOS a new utun (`tun:utunN`, `tun:` the first free one; root), addressed once it exists |
| `tap-fd:FD`, `tun-fd:FD` | an interface already attached by a privileged launcher |
| `udp:LPORT:RHOST:RPORT` | a UDP socket pair: a "cable" or radio "air" to another emulator (frames shorter than 60 bytes arrive padded to 60; nothing is promised about time) |
| `link:PORT` | a link port (`--link PORT=...`, below): frames at their exact length, to any number of emulations through a hub, with deterministic timing if the hub keeps it |
| `null` | a cable with nothing on the other end |

Append `,pcap=FILE` to record the port's traffic. The reference boards have no network
ports (not every board of their architecture has one). The test board `rv32-test`
(`tests/boards/`, run by `build/tests/uam-test-run`) shows how a board adds them: ports
`net0`..`net7` put a virtio-net device in the matching virtio-mmio slot
(`-o net0.mac=02:75:61:6d:01:00`).

```bash
ip tuntap add dev tap0 mode tap user $USER       # Linux, once, as root: then no privilege is needed
ip addr add 10.0.2.2/24 dev tap0 && ip link set tap0 up
build/tests/uam-test-run -b rv32-test --nic net0=tap:tap0,pcap=net0.pcap fw.elf
sudo build/tests/uam-test-run -b rv32-test --nic net0=tap:10.0.2.2/24 fw.elf   # macOS
```

A host interface implies `--realtime`, because a guest network stack times out in virtual
time; `--virtual-time` keeps the run deterministic anyway. Boards built on the library get
ports with `uam_board_config_netdev(cfg, "wan")`; devices reach guest memory with
`uam_space_dma_read` / `uam_space_dma_write`, naming themselves as the transfer's master.

## Links between emulations

A **link** connects emulated devices over any channel that is not Ethernet - a serial
protocol, a field bus, a radio, a few wires - or over Ethernet when frames must keep their
length or runs must be repeatable. It carries timestamped messages (a payload of exact
length, a key, flags) between link **ports**; a **hub** routes them over named buses.
ember ships the mechanism and no protocol: what a message means belongs to the device
models at the ends. `docs/link.md` is the guide.

```bash
build/uam-link-hub unix:/tmp/hub.sock --nodes 2 &            # a hub: routes, decides how time is kept, and
                                                             # (--nodes) lets both start only when both are there
while [ ! -S /tmp/hub.sock ]; do sleep 0.1; done             # start it first: with no hub an emulation exits 2
build/uam-run -b BOARD --link p0=unix:/tmp/hub.sock,bus=wire --link-name left  --console link:p0 a.elf &
build/uam-run -b BOARD --link p0=unix:/tmp/hub.sock,bus=wire --link-name right --console link:p0 b.elf
```

That wires the two boards' console UARTs to each other, which every board can do. The hub
leaves with its last emulation (`--keep`: it stays).

`--link PORT=HUB[,bus=BUS][,latency=TIME]` creates a port (`HUB`: `unix:PATH`,
`tcp:HOST:PORT`, or `none` for a port that is not connected). It is used as a console
(`--console link:PORT`: any UART talks over it), as a network port (`--nic NAME=link:PORT`, on a
board that has one: `rv32-test`'s `net0`),
or by a device of the board's own (`uam_board_config_link(cfg, "name")`, then
`uam_link_port_set_frontend` / `uam_link_send`; `rv32-test`'s `msg0` is a worked example).
Each emulation needs its own `--link-name` on a hub; names are up to 31 characters.

The hub decides how time is kept between the emulations (`uam-link-hub --sync MODE`):

| MODE | what it guarantees | for |
|---|---|---|
| `free` (default) | nothing about time: a message is delivered when it arrives. Costs nothing. Two emulations drift apart in guest time unless both run with `--realtime` | real hardware or tools at the far end; protocols that tolerate any timing |
| `loose[=TIME]` | no emulation runs more than TIME (1 ms) ahead of the others; late messages are flagged. Not deterministic | guest timeouts that must not fire spuriously |
| `exact` | lockstep: every message is delivered at its time, the run is the same every time (guest state and `--trace link`). Every port needs a `latency=`; use `--nodes N` | repeatable runs, regression tests, one snapshot of every emulation (`--link-stop-at TIME --save-snapshot` on each) |

`uam-link-hub --bus NAME=p2p|broadcast|arbitrated[,slot=TIME]` gives a bus its medium
(broadcast unless declared; on an arbitrated bus messages for the same time contend and
the lowest key wins). A fuzz run is not connected to a hub; it leaves the port unconnected
and feeds it: `--link bus0=none --fuzz-input bus0`. The machines of one world share the
world's hub inside one process, which only routes: the world's runner keeps their time,
always exactly (`uam_world_run`). `uam-run` exits 132 when its hub goes away.
`meson test -C build --suite link-throughput` measures what a message costs in each mode.

## Building a board on ember

Ember is a component library: processors (the ISA modules), the bus, the scheduler, the
executors, generic device models, the runner's command line. An emulated board or device
is **its own project, outside this tree**, that links the library. This section is the
layout such a project has and the meson files it starts from. It is prescriptive on
purpose: every ember board is organised the same way, so anyone (and any tool) who has seen
one can work on another. `examples/external-board/` is this layout as a complete, tested
project to copy; `skills/ember-dev-build/scripts/new-emulation.sh <board> --isa <isa>`
generates it for any of ember's architectures (`<isa>` is the name of an ISA descriptor:
`mips32be`, `rv32`, `arm`, `x86_64`, ...; the script's header lists them with their CPU
models), with the bring-up helpers on top (`skills/README.md`).

### What belongs where

| in ember (this repository) | in your board project |
|---|---|
| ISA modules: decoders, lifters, CPU models with their reference identities (`isa/`, `include/uam/isa/`) | the CPU identity your firmware checks: a board-local copy of the reference model with its fields changed |
| the bus, scheduler, signals, snapshots, executors, the JIT, the loader, the runner (`src/`) | nothing of this kind: a capability ember lacks is a patch to ember, proposed upstream |
| generic device models that exist as parts or standards: 16550, GIC, CLINT/PLIC, 8259/8254, CFI flash, virtio-net, ... (`devices/`, `include/uam/dev/`) | every device specific to your SoC or board: its UART, timers, interrupt controller, clock/reset block, flash controller, MACs. One file each. |
| the reference boards `<arch>-ref`: only what every board of an architecture has (`boards/`) | your board: the memory map, image placement, which devices exist, how their lines are wired |
| the fuzz harness, coverage, the fuzz brain (`fuzz/`) | the fuzz target's addresses and input route, as options to the runner; firmware-specific hooks |
| - | the firmware images, and everything named after a product, a vendor, a firmware function or its ABI |

Ember names no device and no firmware. If a change to ember would mention your board, it
belongs in your project. Nothing of yours is ever written into the ember tree, and no file
of ember is copied into yours: you include its public headers (`include/uam/`) and link
`libuam.a`. They show you handles and functions, never the layout of a machine, its address
space, clock or executors (`m->bus` does not compile): a board reaches its machine through
`uam_machine_space`, `uam_machine_clock` and `uam_machine_hart`.

The boards ember itself carries have two places (the owner's rule, 2026-12-20). `boards/`
holds the **reference boards**: one for each architecture of high generic applicability,
supplying the common components universal to every machine of that architecture (as
`x86_64-ref` does for x86), and written to be read as the worked example of how a board is
put together: a true reference design. `tests/boards/` holds the **test boards**, boards
designed for ember's tests (to exercise a feature: added devices, harts of two ISAs, reset
domains, several machines), registered only by `build/tests/uam-test-run`; most run a
reference board's build and add to it.

### The model

A board fills a **world** (`uam/world.h`): its `build(uam_world *w, const uam_board_config
*cfg)` creates one or more **machines** in it by name (`uam_machine_new(w, "main")` for a
board of one machine) and places their **bricks** (`uam/brick.h`): harts (`uam/hart.h`, each
with its ISA, its own reset pc and byte order; harts of unlike ISAs may share a machine),
address spaces (`uam/space.h`; a machine's first is `bus`, and a hart may execute in another
or have register spaces of its own), the clock (`uam/clock.h`, with the rate it states),
devices (`uam/device.h`) and reset domains; it draws wires between the bricks' named line
ends (`uam/wire.h`) and joins their typed port ends (`uam/port.h`). Every brick has a name unique in its machine
(`hart0`, `bus`, `clock`, the board's device names); tools take it as `BRICK`, or
`MACHINE/BRICK` in a world of several machines, and a line or port end as `BRICK:END`
(`uam/name.h`). What joins two bricks (a mapping of a device, a wire, a port join, a link
port) is only recorded when the board says it; **sealing** the world (`uam_world_seal`)
checks every brick and join, refuses a bad one with a line naming both ends, carries the
joins out, then resets each machine; after it, nothing is joined and no hart, space, clock
or device is placed.
**Instruments** (`uam/instrument.h`) are bricks placed on a hart, an address space or the
whole machine at any time, before or after sealing: coverage, compare logging, call
tracking, traces, guards and the history only observe; MMIO rules, a guarded heap, `--on`
rules that store and a board's hooks alter what the guest computes, and a snapshot names
those. **Backends** (`uam/backend.h`: consoles, network ports, disks) are bricks of the
world, of no machine (`/console`). A world is touched by one thread at a time, and its
machines are run on that thread or, under the threaded runner, on its workers, a machine on
one at a time ([docs/threads.md](docs/threads.md)).

A board of **several machines** creates each by its name and takes what the runner gives
it by that name: its image (`uam_board_config_image(cfg, "a")`, from `--image a=PATH`,
placed with `uam_machine_add_image`), its console (the world's backend `/a.console`, from
`--console a/SPEC`: `uam_brick_chardev(uam_world_find(w, "/a.console"))`, NULL when none
was given), its network ports (`uam_board_config_netdev(cfg, "a/net0")`) and its options
(`uam_board_config_option(cfg, "a/KEY")`). It joins the machines with link ports on the
world's buses, cross wires (`uam_wire_cross`) and remote windows (`uam_space_map_remote`);
`uam-run` runs them in exact time to the first that stops (with `--threads`, on several
host threads). `docs/world.md` is the guide;
`tests/boards/test_boards.c`'s `pair-test` is a worked example.

### The layout

```
<board>/                         a git repository of its own
  meson.build                    the project: ember as a subproject, the runner <board>-run
  subprojects/
    ember.wrap                   where ember comes from, and the revision the project is pinned to
    ember/                       (not committed) the ember checkout at that revision
  emulation/                     all C code of the emulation, nothing else
    meson.build                  the list of sources, one per line
    main.c                       registers the board, calls uam_run_main()
    <board>_board.c  .h          the board: processor, memory, images, wiring. No device logic.
    <chip>_uart.c    .h          one hardware component per file, with its header
    <chip>_intc.c    .h
    <chip>_timer.c   .h
    <board>_hle.c    .h          (only if needed) hooks that replace firmware functions
  firmware/                      the firmware images the board runs: inputs, never edited
    README.md                    where each image came from, its SHA-256
  tests/                         the board's checks, run by `meson test`
    meson.build
    registered.sh                the runner lists the board
    boot.sh  boot.expect         the firmware boots to the console lines in boot.expect
  tools/                         (when needed) generators for data the firmware reads (flash, NVRAM) -> build/
  patches/                       (when needed) changes to ember itself, as git format-patch files
  README.md                      what the board is, the pin and why it moved, how to run it
  build/                         (not committed) meson's build directory: build/<board>-run
```

Names are fixed by the board's name, lower case `[a-z0-9-]` (`<board>`; in C identifiers
and file names `-` becomes `_`): the runner is `<board>-run`, the board file
`<board>_board.c`, the descriptor `<board>_board`, and `-b <board>` selects it. A board
whose only purpose is to be the plain member of an architecture is named `<arch>-ref`, as
ember's own are; a board for a product is named after the product. Device files are named
after the chip family and the function (`<chip>_uart.c`), never after the board.
(`examples/external-board/` has the layout but not these names: it is ember's own test of
an out-of-tree build, with a board `ext-mips` in `ext_board.c` and a runner `ext-run`.)

### The meson files

`meson.build`, complete; only the two names at the top change from project to project
(the project's and the board's):

```meson
project('<board>', 'c',
  version: '0.1',
  meson_version: '>= 1.1',
  default_options: [
    'c_std=c11',
    'warning_level=2',
    'werror=true',
    'buildtype=debugoptimized',
    'wrap_mode=forcefallback',   # always the pinned ember of subprojects/, never a system one
  ],
)

board = '<board>'

add_project_arguments('-D_DEFAULT_SOURCE',
  meson.get_compiler('c').get_supported_arguments('-Wshadow', '-Wstrict-prototypes', '-Wmissing-prototypes'),
  language: 'c')

uam_dep = dependency('uam')      # ember: its public headers and libuam.a

subdir('emulation')              # sets board_sources

runner = executable(board + '-run', board_sources,
  include_directories: include_directories('emulation'),
  dependencies: uam_dep)

subdir('tests')
```

`subprojects/ember.wrap`, the pin. `revision` is a full commit hash, the latest ember
commit when the project was created or last moved, never a branch: a fresh clone of the
project then builds the same runner. (The in-tree example alone follows `head`, because it
tests the ember it sits in.)

```ini
[wrap-git]
url = https://github.com/ifyGecko/ember.git
revision = 0123456789abcdef0123456789abcdef01234567

[provide]
uam = uam_dep
```

`emulation/meson.build`, every source listed (meson compiles what is listed; there is no
wildcard):

```meson
board_sources = files(
  'main.c',
  '<board>_board.c',
  '<chip>_uart.c',
  '<chip>_intc.c',
  '<chip>_timer.c',
)
```

`tests/meson.build`:

```meson
test('registered', find_program('registered.sh'), args: [runner, board])

boot_image = meson.project_source_root() / 'firmware' / 'firmware.bin'
test('boot', find_program('boot.sh'),
  args: [runner, board, boot_image, meson.current_source_dir() / 'boot.expect'],
  timeout: 300)
```

`registered.sh` and `boot.sh` are in `examples/external-board/tests/`; `boot` reports itself
skipped (exit status 77) while `firmware/` has no image.

`emulation/main.c` is the same in every project: it registers the board and hands over to
ember's stock command line (consoles, network ports, tracing, breakpoints, gdb, snapshots,
fuzzing), so `<board>-run` takes every option `uam-run` does:

```c
#include "uam/runner.h"

#include "<board>_board.h"

int main(int argc, char **argv)
{
    uam_board_register(&<board>_board);
    return uam_run_main(argc, argv);
}
```

The board file starts from the reference board of its architecture: read that board's
file in `boards/` (one per ISA module: `mips_ref.c` is both `mips-ref` and `mipsel-ref`,
`arm_ref.c` both `arm-ref` and `armeb-ref`, `m6502_ref.c` is `6502-ref`) for the ISA
descriptor (`uam_isa_mips32`, `uam_isa_rv32`, `uam_isa_x86_64`, ...; each is declared in
its header in `include/uam/isa/`), the CPU model call and the memory every board of that
architecture maps, then describe your hardware. `examples/external-board/emulation/ext_board.c` is a whole one, and
`ext_id.c` beside it a whole device.

### The rules

1. **The project is out of tree and pins ember.** It builds against the ember revision in
   `subprojects/ember.wrap`, compiled as its subproject with its own options: the library
   and the runner are always built together, from the same headers. (A runner linked
   against a libuam from other headers stops at `uam_board_register`, `uam_world_new` or
   `uam_machine_new` with an `abi:` error that names each struct whose size differs, exit
   status 2, instead of corrupting memory.) Move the pin deliberately: change `revision`, update
   `subprojects/ember` (`meson subprojects update ember`), rebuild, re-run `meson test`,
   and note the move in the README.
2. **The board file wires; it does not implement.** `<board>_board.c` creates the
   processor, maps memory, places images, instantiates devices, maps them and joins
   their lines and ports. Register behaviour, state machines and timing live in device files.
3. **One hardware component, one file.** Each device is a `.c` with a `.h` for its create
   function and its lines. A device includes only ember's device-side interfaces
   (`uam/common.h access.h device.h signal.h wire.h port.h clock.h backend.h chardev.h netdev.h
   blockdev.h media.h i2c.h spi.h slot.h state.h space.h`, stock device headers `uam/dev/*.h`): never the CPU, an ISA,
   the machine or the board. What it needs from them the board passes to its create
   function (the machine's clock, its address space for DMA, a character device, a
   callback), wires to one of its lines, or joins to one of its ports (a call with a
   reply: an interrupt acknowledge, a reset or stop request to the machine). That keeps a
   device reusable on the next board and testable alone.
4. **Reuse before writing.** If `include/uam/dev/` has the part, use it; write a device
   only for what is specific to your hardware, its registers as a register table
   (`uam/regs.h`): the library serves the accesses, the reset and the snapshot record, and
   tools name every register.
5. **Every device saves its state** (`save`/`restore` in its ops, or
   `UAM_BRICK_STATELESS`), so the board can be snapshotted and fuzzed from a snapshot.
6. **Firmware and data are inputs with a fixed place.** Images live in `firmware/` and are
   never edited; data the firmware reads that is not part of an image is generated by a
   script in `tools/` into `build/`. The board takes them as named images
   (`--image name=path`), not as paths compiled in.
7. **Diagnostics are opt-in.** A normal run prints the guest's console and, on stderr, one
   line saying how it ended, and nothing else;
   board options (`-o key=value`) and the runner's `--trace` switches turn the rest on.
8. **A change to ember is a patch, not a fork.** When the public API is not enough, the
   change is a `git format-patch` file in `patches/`, written for ember's history (no
   board or firmware names), applied to `subprojects/ember` on top of the pin, and sent
   upstream. Never an edit that only your checkout has.

### Build, test, run

```bash
meson setup build                # fetches ember at the pinned revision into subprojects/ember
meson compile -C build           # ember's libraries and build/<board>-run
meson test -C build              # tests/: registered, boot
build/<board>-run -b <board> --image os=firmware/firmware.bin    # every uam-run option applies
```

The image names (`os` here) are the board's: each is a name its build function asks for
with `uam_board_config_image`, and the board places the file where its hardware has it.

Ember's own tests are not built in a board project, and its warnings-as-errors apply to
its sources only. Compiler and build options given to the project (`buildtype`,
`b_sanitize`, `c_args`) apply to ember too, as it is compiled with it.

An ember installed with `meson install` can be used instead of the subproject
(`meson setup build -Dwrap_mode=nofallback` finds it through pkg-config, package `uam`;
outside meson, `pkg-config --cflags --libs uam`). That suits packaging a finished board; a
board under development uses the pinned subproject, so that its ember cannot change under
it.

Only the modules you reference are linked: a MIPS-only board pulls in neither
the RISC-V lifter nor the stock boards.

## Agent skills

`skills/` holds agent skills that take a firmware image from an unknown blob to a running
ember board and then fuzz it: `ember-dev-recon` (triage: architecture, load address, memory
map, MMIO, whether ember can run it), `ember-dev-build` (an out-of-tree board in the layout
of "Building a board on ember", brought up one device at a time, against a local ember
clone pinned to the latest commit, with any change to ember kept as `git am`-ready patch
files), `ember-fuzz` (the snapshot
fuzz harness with ember's own block coverage, the brain, and opt-in site lists) and `ember-fuzz-triage` (from a crashing input to an
explanation: replay, the runner's traces and probes, gdb on the emulation, a written report), and
`ember-fuzz-llm` (a reader of the firmware feeding a running campaign: the import route, the
import log, live dictionaries, the frontier report). They are plain `SKILL.md` folders; `skills/install.sh` links them
into Claude Code and Qwen Code (`--claude`, `--qwen`, or `--agents` for `~/.agents/skills`).
`skills/tests/run-tests.sh ~/ember` checks their tooling end to end. See `skills/README.md`.

## Layout

```
include/uam/       public interfaces: common.h access.h ir.h isa.h brick.h name.h device.h signal.h
                   wire.h port.h clock.h space.h hart.h cpu.h loader.h machine.h world.h state.h
                   snapshot.h backend.h chardev.h netdev.h link.h blockdev.h media.h slot.h
                   i2c.h spi.h video.h audio.h input.h record.h host.h debug.h
                   gdbstub.h monitor.h runner.h boards.h pass.h instrument.h cov.h coverage.h
                   cmp.h guard.h rules.h mmio_rule.h frames.h heap.h uninit.h fuzz.h
                   fuzz_campaign.h fuzz_mutate.h fuzz_i2s.h fp.h gfx.h gfx_ir.h gfx_sink.h gfx_stream.h
include/uam/dev/   one header per device model
include/uam/isa/   one header per ISA module (riscv.h mips32.h arm.h x86.h ppc.h avr.h avr32.h
                   pic.h mcs51.h m6502.h z80.h xtensa.h spu.h)
src/include/uam/   the core's own: bus.h sched.h exec.h machine_core.h (not installed; not for boards,
                   devices or tools)
src/ir/            IR builder, verifier, printer, block optimizer, pass pipeline
src/fp/            the software floating-point core (uam/fp.h, libuam-fp.a): IEEE binary32,
                   binary64 and the x87's 80-bit format in integer arithmetic, the same bits
                   on every host
src/gfx/           3D drawing for device models (uam/gfx.h, libuam-gfx.a), the same pixels on
                   every host, and the capture stream (docs/gfx.md)
src/core/          bus, scheduler, logging, chardev/netdev plumbing, state streams, links (ports,
                   nodes, timed delivery, the hub); the threaded runner's crossing queue (xq.c)
                   and its host waits and fences (hostwait.c)
src/exec/          interpreter, translation cache, run loop, the JIT (jit.c: analyses, arena,
                   linking; code generators jit_x86.c and jit_a64.c), coverage, spin-loop
                   skipping
src/loader/        ELF / raw loaders
src/machine/       machine lifecycle, the world, its turn runner and its threaded runner
                   (threaded_runner.c, crossing.c) and the links between its machines, sealing, names, wires, ports, reset domains, backends, board
                   registry, snapshots; the instruments: guards, rules, call tracking, the
                   guarded heap, MMIO rules, coverage, the uninitialised-read check
src/host/          chardev/netdev/block-device backends, host loop, real-time pacing; links
                   between processes (link_wire.c), a port as a chardev or netdev
                   (link_adapters.c)
src/debug/         gdb remote stub, the debugger's view of memory and registers
src/monitor/       the monitor (uam/monitor.h): its protocol and commands
src/runner/        the command-line runner as a library (uam_run_main)
analysis/          IR passes (cov.c: coverage; cmp.c: compare logging; frames.c: call tracking)
fuzz/              the persistent-mode fuzz harness, the replay frontend, the runner's fuzz
                   options, site lists, boundary files, the coverage region and the fuzz
                   protocol; fuzz/tools/: the list generators, the brain and its tools
isa/riscv/         RISC-V lifter (rv_lift.c) and privileged architecture (rv_system.c)
isa/mips32/        MIPS32 lifter (mips_lift.c) and privileged architecture (mips_system.c);
                   mips16.c (MIPS16e), mips_umips.c (microMIPS), mips_fpu.c (the FPU),
                   mips_dsp.c (the DSP ASE; umips_dsp.h, its microMIPS encodings)
isa/arm/           ARM lifters (arm_lift.c: A32 and the shared emitters, arm_thumb.c: T16/T32)
                   and privileged architecture (arm_system.c: modes, exceptions, CP15, MMU, timer)
isa/ppc32/         PowerPC, 32- and 64-bit: lifter (ppc_lift.c), floating-point unit (ppc_fpu.c), MMU
                   (ppc_mmu.c: BATs, segments, hashed page table; ppc64_mmu.c: the 64-bit SLB and
                   page table), AltiVec (ppc_vec*.c), operating environment
                   (ppc_system.c: MSR, SPRs, exceptions, decrementer, time base) and the Book E
                   model (ppc_booke.c: interrupts, timers, TLB arrays, MAS registers)
isa/x86/           x86-64 lifter (real, protected, virtual-8086 and long mode; x87 on the
                   software floating-point core (x86_x87.c, the transcendentals on its
                   elementary functions), MMX, SSE/SSE2) and system architecture (segmentation, call gates, hardware
                   task switching, the I/O permission bitmap, paging, SMM with the Intel 64
                   or AMD64 save-state map, SMRAM protection (SMRR, AMD TSeg/ASeg,
                   SMMLOCK) and per-access SMRAM decode (the SMM view), A20M#, CPUID/MSRs)
isa/avr8/          8-bit AVR lifter (avr_lift.c: every core family, the model's instructions),
                   system side (avr_system.c: the CPU models, the data space on the bus,
                   interrupt entry, the AVRxm PMIC and AVRxt CPUINT, the core's I/O registers)
                   and the AVRxm DES instruction (avr_des.c)
isa/avr32/         AVR32 decoder (avr32_dec.c, avr32_op.h), lifter (avr32_lift.c: the whole
                   instruction set), DSP and SIMD (avr32_dsp.c), and system side
                   (avr32_system.c: SR and the modes, events and autovectored interrupts for
                   AVR32A and AVR32B, system registers, COUNT/COMPARE, the AVR32A MPU, the
                   AVR32B segments and TLBs)
isa/pic8/          8-bit PIC lifter (pic_lift.c: the baseline, mid-range, enhanced mid-range and
                   PIC18 instruction sets) and system side (pic_system.c: the CPU models, the
                   data space on the bus, the core's registers, the hardware stack, interrupt
                   entry with PIC18's priorities and the enhanced core's context save)
isa/mcs51/         8051 lifter (mcs51_lift.c: the MCS-51 instruction set, register banks and
                   the data pointer as translation state) and system side (mcs51_system.c:
                   the CPU models, interrupt levels and extended sources, SFR page saving,
                   code banking, the core SFRs)
isa/m6502/         6502 lifter (m6502_lift.c: the NMOS and 65C02 opcode maps, decimal mode as
                   translation state) and system side (m6502_system.c: the CPU models, the
                   interrupt poll's latency, NMI and IRQ entry, decimal arithmetic)
isa/z80/           Z80 lifter (z80_lift.c: the documented and undocumented instruction set,
                   prefixes, flags with bits 3 and 5, MEMPTR, Q and R) and system side
                   (z80_system.c: the CPU models, IFF1/IFF2 and the interrupt modes, NMI)
isa/xtensa/        Xtensa: the decoder (xtensa_decode.c over xtensa_opc.h, generated from
                   tests/isa-xtensa/opcodes.py; the big-endian field order), the lifter
                   (xtensa_lift.c: every option's instructions, the window-overflow check,
                   zero-overhead loops), the system side (xtensa_system.c: the LX106, LX6
                   and LX7 models, XEA2 exceptions and interrupts, register windows,
                   CCOUNT/CCOMPARE, Region Protection) and the FPU (xtensa_fpu.c: single
                   precision in software, the divide and square-root steps)
isa/spu/           SPU: the decoder (spu_decode.c over spu_opc.h), lifter (spu_lift.c), channels
                   (spu_chan.c), single precision (spu_fp.c) and run control (spu_system.c)
devices/           clint, plic, gic, uart16550, test_finisher, unknown_mmio, unimp,
                   virtio_net; PC architecture: i8259, i8254, mc146818, lapic, ioapic, hpet,
                   i8042, acpi_pm, pc_misc (port 92, A20 gate, POST codes), i8237 DMA, fdc
                   (82077), ide (PIO + bus master), lpt, vga; pci (bridges, MSI/MSI-X,
                   expansion ROMs), ahci, nvme, cfi_flash; ipi; gptimer (a general-purpose
                   timer for CPUs without one of their own); avr32_intc (AVR32-style interrupt
                   controller: groups with a level and an autovector each); pic32_intc
                   (PIC32-style vectored interrupt controller on the MIPS EIC interface); the 8051's own
                   peripherals: mcs51_timer (Timer 0/1 and TCON), mcs51_serial (SCON/SBUF),
                   mcs51_port (ports and plain SFR registers); z80_ctc (the Z80 CTC: four
                   counter/timers with mode 2 vectors and daisy-chain priority); spu_mfc (the SPU's
                   memory flow controller); scanout (a presenter of a surface in memory)
boards/            rv32_ref.c (RISC-V), mips_ref.c (MIPS), arm_ref.c (ARM),
                   x86_64_ref.c (x86-64), ppc_ref.c and ppc64_ref.c (PowerPC), avr_ref.c (8-bit AVR),
                   avr32_ref.c (AVR32), pic_ref.c (8-bit PIC), pic32_ref.c (PIC32),
                   mcs51_ref.c (8051),
                   m6502_ref.c (6502), z80_ref.c (Z80), xtensa_ref.c (Xtensa),
                   spu_ref.c (the SPU):
                   reference boards of generic
                   parts, the only files that pair an ISA with devices; mmio_rules.c:
                   per-register rules for any board
tools/uam-run.c    uam-run: registers the stock boards and calls uam_run_main
tools/uam-link-hub.c  uam-link-hub: a link hub as a process (docs/link.md)
tools/uam-mon.c    uam-mon: the monitor's client (docs/monitor.md)
tools/uam-gfx-replay.c  uam-gfx-replay: draws a stream of 3D calls (docs/gfx.md)
tools/gfx-view/    uam-gfx-view: draws one with the host's GPU (docs/gfx-view.md)
tools/             also xbench.sh / jitbench.sh (timing),
                   jitprof.py (native-code profiles; docs/jit-perf.md), identity.sh
                   (whether a change leaves what a guest sees on the reference boards as it was),
                   tsan.sh (what runs on threads, under the thread sanitizer; docs/threads.md),
                   clang.sh (the whole suite on a build by clang, its sanitizers, and that
                   build's results against another's)
meson.build        the build (meson_options.txt: its options; tests/meson.build: the tests;
                   cross/: cross files for other hosts)
examples/          external-board: an out-of-tree board project in the prescribed layout
skills/            agent skills (recon, board bring-up, fuzzing), their installer and tests
tests/unit/        IR semantics/verifier, core (bus, resets, hooks, guards, ABI), the model (bricks,
                   sealing, worlds, address spaces, clocks, wires, ports, names, reset domains,
                   instruments, backends, the thread rules), host side,
                   snapshots, JIT chaining and the JIT-vs-interpreter differential test, spin
                   loops, stores next to code, MMIO rules, coverage, the fuzz harness, links
                   (test_link: ports, timed delivery, the hub, two machines in one process),
                   worlds of several machines (test_world: grants, turns, how a run ends;
                   test_cross_wire; test_remote: remote windows and the tools' calls;
                   test_world_snapshot; test_world_fuzz: the fuzz harness on a world; each
                   again on the threaded runner; test_threaded: the threaded runner's own),
                   multiprocessor observers, the fuzz formats and golden coverage maps, the x87's 80-bit
                   operations on the core (test_f80, against the host's x87 on x86-64), the
                   x87 against a golden file per form, rounding and precision control and
                   environment (test_x87), the Xtensa FPU against exact
                   arithmetic (test_xtensa_fpu), the PowerPC FPU's results and FPSCR against
                   golden files every host must match (test_ppc_fpu; test_ppc_fpu_pin, per
                   instruction, rounding mode and FPSCR environment), the MIPS FPU against
                   the PIC32 self-test's vectors (test_mips_fpu) and a golden file per
                   instruction, rounding mode and FCSR environment (test_mips_fpu_pin), the
                   x86 SSE/SSE2 floating point against a golden file per form, rounding mode
                   and MXCSR environment (test_x86_sse_fp), the software
                   floating-point core against exact vectors on every host, with the
                   compiler's wide integers and without (test_fp; tests/fp: the generator
                   and the no-host-float check); and one test_<arch>.c
                   per ISA for what its self-test cannot reach (such as the CPU models and reset state, exception
                   and interrupt entry through the board's API, timers, the debugger view): test_riscv (with
                   the CLINT and PLIC), test_mips (CP0, TLB, vectored and EIC interrupts,
                   MIPS16e/microMIPS modes), test_arm (banked modes, aborts, CP15, the MMU's
                   formats, the generic timer, the GIC), test_x86 (reset and SIPI, IVT/IDT
                   delivery and double faults, SMM on both save maps, MSRs, CPUID), test_ppc,
                   test_avr (interrupt controllers, the general-purpose timer), test_avr32
                   (the event model of A and B, MPU and MMU, the interrupt controller),
                   test_pic (stacks, interrupt priorities), test_mcs51 (interrupts, SFR
                   pages, code banks, its timers and serial port), test_m6502 (arithmetic
                   over every input, the interrupt poll), test_z80 (interrupt modes, block
                   instruction flags, MEMPTR, the CTC) and test_xtensa (special registers per
                   model, interrupt levels, CCOMPARE, window exceptions, BREAK, the ERI)
tests/boards/      the test boards ("What belongs where"), run by build/tests/uam-test-run:
                   x86_64-test, rv32-test, rv32-mips-test, rv32-domain-test, pair-test and
                   rv32-mips-pair-test, rv32-gfx-test (a 3D device), spu-mfc-test and
                   ppc64-spu-test, arm-view-test and mips-view-test (devices behind a hart's
                   translation), 6502-test and z80-test (calls answered), mostly reference boards plus what only the tests use
                   (storage, VGA, printer, virtio-net, a device on a link port, a guarded heap's
                   hooks, harts of two ISAs, reset domains, two machines)
tests/firmware/    bare-metal RV32 self-test, network-test, multiprocessor, fuzz-target and
                   scripted-console images, and linktest (two of them talk over a link: frames,
                   UART bytes, or words through a device of the board's own)
tests/firmware-mips/ bare-metal MIPS32 self-test (big and little endian), fuzz target, multiprocessor
                   test, several processors with a TLB each (for kept caches),
                   the operating-system images os-h4 and os-h4p (from tests/bench/os.c)
tests/firmware-arm/ bare-metal ARMv7 self-test (ARM and Thumb-2, LE and BE8), fuzz target, multiprocessor test
tests/firmware-ppc/ bare-metal 32-bit PowerPC self-test (classic and Book E builds), multiprocessor
                   test and fuzz target, the operating-system images os-h4 and os-h4p
tests/firmware-ppc64/ 64-bit PowerPC self-test, translation and multiprocessor tests
tests/firmware-spu/ the SPU's self-test, its memory flow controller's, fuzz target, and their
                   assembler (spuasm.c)
tests/firmware-ppc64-spu/ a 64-bit PowerPC hart and SPUs in one machine (ppc64-spu-test)
tests/gfx-view/    uam-gfx-view against the reference rasteriser
tests/firmware-avr/ 8-bit AVR self-test, one build per core family (flag vectors from the
                   manual's equations: gen_vectors.py), and fuzz target
tests/firmware-avr32/ AVR32 self-test (AVR32A and AVR32B builds) and fuzz target
tests/firmware-pic/ 8-bit PIC self-tests in gpasm assembly, one per core family and one for
                   PIC18's extended instructions (flag vectors from the data sheets'
                   definitions: gen_vectors.py), fuzz target, hex2elf.py
tests/firmware-mcs51/ 8051 self-test (as31), one build per core model (arithmetic vectors from
                   the instruction set's definitions: gen_vectors.py; CIP-51 code banks:
                   mkimage.py), and fuzz target (SDCC)
tests/firmware-6502/ 6502 self-test (sdas6500), one build per core model (instruction vectors
                   from the instruction definitions: gen_vectors.py), and fuzz target (SDCC)
tests/firmware-z80/ Z80 self-test (sdasz80), one build per core model (vectors from the
                   instruction set's definitions: gen_vectors.py), fuzz target and start code
                   for SDCC (crt0.s)
tests/firmware-xtensa/ Xtensa self-test, one build per model (computational vectors from
                   gen_vectors.py; windows, loops, exceptions, interrupts, ...), and with
                   start.S the C programs: fuzz target, benchmark
tests/isa-xtensa/  the opcode table (opcodes.py) and its generator, the decoder check against
                   the GNU disassemblers (xt-check.py), the big-endian layout (le2be.py)
tests/firmware-pic32/ self-test for the pic32-ref board (MIPS32 and microMIPS on mz, MIPS16e
                   on mx, microMIPS on mm) and fuzz targets
tests/isa-mips/    the MIPS16e, microMIPS and DSP decoders checked against binutils
tests/firmware-x86/ x86-64 self-test, multiprocessor, legacy (tasks, V86, MMX), PAE paging,
                   AMD SMM and BIOS ROM tests (nasm); the operating-system images os-h4 and os-h4p (GCC)
tests/smp/         the multiprocessor self-test shared by RISC-V, MIPS, ARM and PowerPC
tests/snapshot/    snapshot-check.sh: split runs must equal the uninterrupted run
tests/cov/ tests/fuzz/  block-coverage maps across backends; the fuzz harness on planted bugs
tests/fuzz/        also site lists, boundary files, the coverage region, the fuzz protocol and
                   a session with the brain (meson test -C build --suite fuzz-lists)
tests/gdb/         gdb-check.py: the gdb stub over the remote protocol
tests/monitor/     monitor-check.py and its companions: the monitor's commands, names and reset domains
tests/mixed/       an RV32 and a big-endian MIPS32 hart in one machine (rv32-mips-test)
tests/headers/     what the installed headers show a board outside the core
tests/guide-check.sh  builds and runs the programs of docs/slots-buses-media.md, calls.md,
                   dma-map.md and record.md, compares their output with the text's
tests/runner/      runner-check.sh: --log-pc, --dump-mem, --trace-after, --guard/--watch;
                   trace-check.sh: --trace exc/mmio/mmio-summary/sysreg/irq/console/dma,
                   --history, --trace-file, --log-pc registers, --unknown-mmio stop, --log-stamp;
                   rules-check.sh: --on / --on-file rules (pc and access rules, set, log, dump,
                   if, stop, count, delay, snapshots)
tests/bench/       one C benchmark for every guest ISA but the 8-bit PIC, a meson project of
                   its own (meson test -C build --suite bench, meson compile -C build xbench);
                   wbench.c: worlds of several machines (turns, cross wires, windows, world
                   snapshots, fuzzing beside a peer; tools/xbench.sh --world; world-smoke) and
                   the threaded runner's shapes (tools/xbench.sh --threads; world-threads-shapes)
tests/threads/     dtester.c: the determinism tester, the threaded runner against the turn
                   runner (tester-*, meson test -C build --suite threads-long; docs/threads.md)
tests/net/         net-check.sh: the network test against real tap/tun interfaces (Linux; macOS
                   as root, utun-launch.py making the utun)
tests/link/        link-check.sh: a hub and two or three emulations in every mode; throughput.py:
                   what a message costs (meson test -C build --suite link, link-throughput)
tests/world/       boards of several machines under uam-run (meson test -C build --suite world):
                   world-hub.sh and world-run.sh (the runner, names, refusals, the first stop,
                   world snapshots), world-input.sh (host input: scripted consoles stay
                   deterministic, a pipe-fed console wakes its machine), world-monitor-check.py
                   (one monitor over the world), world-gdb-check.py (a gdb stub per machine)
                   and world-fuzz.sh (world-fuzz-run: replays, crash-peer, --fuzz-snapshot, a
                   campaign), world-threads.sh (uam-run --threads against the turn runner);
                   docs/world.md
```
