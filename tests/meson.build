# ember's tests: `meson test -C build` runs all of them but threads-long (below), `--suite
# NAME` one group:
#
#   unit          the unit tests (tests/unit: one test_<arch>.c per ISA among them; the
#                 device pins, against tests/unit/device_pins.txt; the register table
#                 library, test_regs.c; the software floating-point core against its exact
#                 vectors, test_fp.c, with the compiler's wide integers and without, and
#                 no floating point of the host in it, tests/fp), the JIT differential
#                 test, the fuzz tools' self-tests, what the installed headers show outside
#                 the core (tests/headers), sixteen machines in one world (world-smoke),
#                 step 9's bench shapes (world-threads-shapes), the determinism tester's
#                 short mode (tester-*), a stop asked while the harts wait (stop-wait*)
#   firmware      the RISC-V firmware self-tests, interpreter and JIT, and scripted consoles
#   mips arm x86 ppc ppc64 avr avr32 pic mcs51 pic32 6502 z80 xtensa spu
#                 each ISA's firmware self-test on its reference board, every model,
#                 interpreter and JIT
#   mixed         an RV32 and a big-endian MIPS32 hart in one machine (tests/mixed),
#                 interpreter, JIT and split by a snapshot
#   joined        a 64-bit PowerPC hart and SPUs with memory flow controllers in one machine
#                 (tests/firmware-ppc64-spu), interpreter and JIT, transfers at once and late,
#                 as fuzz iterations, coverage, and what looks into a run
#   domains       reset domains (rv32-domain-test): a domain's members reset, the rest
#                 not, interpreter, JIT and split by a snapshot
#   slot          what is in a slot changed by the guest and by --plug (uam/slot.h)
#   i2c           an I2C bus with a slot at one of its positions (uam/i2c.h)
#   spi           an SPI bus likewise (uam/spi.h)
#   disk          the media base (uam/media.h): a disk whose medium is changed
#   calls         a guest's calls answered by an instrument (uam/calls.h): every ISA's, and
#                 rv32-test, 6502-test and z80-test -o calls=1 end to end
#   kept          harts whose caches are kept: x86 with PAE paging, four MIPS processors with
#                 a TLB each, through snapshots, restores and fuzz iterations
#   example       the out-of-tree example board (examples/external-board)
#   snapshot      runs split by --save-snapshot / --load-snapshot equal the uninterrupted run
#   cov           block coverage maps: the same from every backend
#   fuzz          the fuzz harness on planted-bug firmware, the memory oracles
#   fuzz-lists    site lists, boundary files, the coverage region, the fuzz brain, the
#                 network frontend, a parallel campaign
#   gdb           the gdb stub over the remote protocol; a stub per ISA on a machine of two
#   monitor       the monitor (--monitor, uam-mon, Ctrl-A m) on a few bytes of x86 code
#   runner        uam-run's debugging options, traces and --on rules, --record and --replay,
#                 --audio
#   world         boards of several machines under uam-run (pair-test, rv32-mips-pair-test):
#                 one process against two on an exact hub (world-hub), names, refusals,
#                 the first stop, world snapshots, repeated runs (world-run), the same on
#                 the threaded runner (world-threads)
#   link          links between emulations: a hub and two or three uam-test-run processes
#                 in the free, loose and exact modes (tests/link/link-check.sh); the exact
#                 exchanges against their record (tests/link/hub-trace.sh)
#   bench         the cross-ISA benchmark's correctness run (tools/xbench.sh --check)
#   fuzz-throughput  what a fuzz execution costs, against tests/fuzz/throughput.ref
#   link-throughput  what a message between two emulations costs in each of a hub's modes,
#                    against tests/link/throughput.ref
#
# Suites run only when named (meson test -C build --suite NAME), not by the default run:
#   threads-long  the determinism tester's long mode (REDESIGN 22.10): 200 perturbed seeds
#                 a world on the threaded runner, every route, a test a world, about a
#                 minute (docs/threads.md)
#
# Targets outside the test run (`meson compile -C build NAME`):
#   firmware                 every test firmware image
#   net-check                boot the network test on rv32-test against a real tap and tun
#                            interface (Linux: rootless, in a user+network namespace;
#                            macOS: skipped unless root, sudo sh tests/net/net-check.sh ...)
#   jitdiff-soak             the JIT differential test at length (-Djitdiff_blocks=N)
#   fuzz-throughput-record   rewrite tests/fuzz/throughput.ref (on a quiet machine)
#   link-throughput-record   rewrite tests/link/throughput.ref (on a quiet machine)
#   link-hub-trace-record    rewrite tests/link/hub-trace.ref
#   xbench                   time the cross-ISA benchmark (-Dxbench_args="--per-kernel";
#                            "--world": several machines in one process)
#
# Built with every build, run by hand (no test, no target):
#   regbench                 what a device register access, a save and a restore cost per
#                            device type, for comparing two builds on one machine:
#                            taskset -c 4 build/tests/regbench [--runs N] [--filter TEXT]
#   fpbench                  what an operation of the software floating-point core costs,
#                            per operation and format, in nanoseconds (best of five):
#                            taskset -c 4 build/tests/fpbench [--runs N]
#   recbench                 what a recorder and a replayer cost an entry (stage B1's bar,
#                            30 ns): taskset -c 4 build/tests/recbench [--runs N]
#   wbench                   several machines in one process, one shape a run (its smoke
#                            shapes are the world-smoke and world-threads-shapes tests):
#                            tools/xbench.sh --world, and --threads for step 9's bars
#   dtester                  the determinism tester (its check is the tester-reference test,
#                            its threaded half tester-threaded, tester-planted and
#                            tester-draws, its long mode the threads-long suite):
#                            dtester ref [WORLD [ROUTE]] prints the records; dtester replay
#                            WORLD SEED reruns the run a failing test printed
#
# The firmware is built with each guest's toolchain (meson_options.txt); a toolchain that is
# not found leaves its images and the tests that run them out, and the configure summary
# says so.

python = find_program('python3')
sh = find_program('sh')
cat = find_program('cat')
sdcc = find_program(get_option('sdcc'), required: false)
makebin = find_program('makebin', required: false)

src_root = meson.project_source_root()
build_root = meson.project_build_root()
# Every check runs from the source tree, as its scripts expect, and gets time to finish
# under a loaded, parallel test run.
std = {'workdir': src_root, 'timeout': 1800}
# Checks that measure time or run a campaign against deadlines run on their own.
alone = {'workdir': src_root, 'timeout': 3600, 'is_parallel': false}

firmware_all = []
# The operating-system workload as self-checking firmware (REDESIGN 18.5): tests/bench/os.c
# with four processes switching address spaces every round, 200 rounds a process, with
# shared code (os-h4) and with each process's code a copy of its own at the same address
# (os-h4p), built per ISA in tests/firmware-{x86,ppc,mips} with tests/bench's start code,
# link scripts and flags. The host build's results are compiled into each image
# (OS_EXPECT); the guest ends with the failure code if its own differ. Needs a C compiler
# for the build machine (to run the host build): without one, the images are left out.
os_fw = {
  'os-h4': ['-DNPROC=4', '-DYIELD_EVERY=1', '-DOS_ROUNDS=200'],
  'os-h4p': ['-DNPROC=4', '-DYIELD_EVERY=1', '-DOS_ROUNDS=200', '-DPRIVATE_CODE=1'],
}
os_fw_src = files('bench/os.c')
os_fw_cflags = ['-O2', '-g', '-std=gnu11', '-Wall', '-Wextra', '-ffreestanding', '-fno-builtin',
  '-fno-pic', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
  '-fno-tree-loop-distribute-patterns', '-nostdlib', '-nostartfiles', '-fno-jump-tables',
  '-static', '-no-pie', '-Wl,--build-id=none', '-Wl,--no-warn-rwx-segments']
os_fw_expect = {}   # name -> the header with the host build's results
have_native_c = add_languages('c', native: true, required: false)
if have_native_c
  foreach name, defs : os_fw
    os_host = executable(name + '-host', os_fw_src, native: true,
      c_args: ['-O2', '-std=gnu11', '-Wall', '-Wextra', '-DBENCH_HOST'] + defs)
    os_fw_expect += {name: custom_target(name + '-expect',
      output: name + '-expect.h', input: os_host,
      command: [sh, '-ec', '''
        r=$("$1" | sed -n 's/^os: //p')
        [ -n "$r" ] || { echo "no results from $1" >&2; exit 1; }
        echo "#define OS_EXPECT { 0x$(echo $r | sed 's/ /u, 0x/g')u }" >"$2"
        ''', 'sh', '@INPUT@', '@OUTPUT@'])}
  endforeach
endif
subdir('firmware')
subdir('firmware-mips')
subdir('firmware-arm')
subdir('firmware-x86')
subdir('firmware-ppc')
subdir('firmware-ppc64')
subdir('firmware-pic32')
subdir('firmware-avr')
subdir('firmware-avr32')
subdir('firmware-pic')
subdir('firmware-mcs51')
subdir('firmware-6502')
subdir('firmware-z80')
subdir('firmware-xtensa')
subdir('firmware-spu')
subdir('firmware-ppc64-spu')
subdir('mixed')
# alias_target needs at least one target: with no guest toolchain at all, `firmware` builds nothing.
if firmware_all.length() > 0
  alias_target('firmware', firmware_all)
else
  run_target('firmware', command: [python, '-c', ''])
endif

# The checks read symbols with readelf (READELF in their environment). GNU readelf reads
# every target's ELF, so where the host has none (macOS) a guest toolchain's will do, or
# LLVM's.
readelf_names = ['readelf']
foreach p : [rv_prefix, get_option('mips_cross'), get_option('mipsel_cross'), get_option('ppc_cross')]
  readelf_names += p + 'readelf'
endforeach
if have_arm
  readelf_names += arm_prefix + 'readelf'
endif
readelf_names += ['llvm-readelf', '/opt/homebrew/opt/llvm/bin/llvm-readelf', '/usr/local/opt/llvm/bin/llvm-readelf']
readelf = find_program(readelf_names, required: false)
# The default run leaves out the suites run only when named (--suite NAME): threads-long.
add_test_setup('default', env: readelf.found() ? {'READELF': readelf.full_path()} : {},
  exclude_suites: ['threads-long'], is_default: true)

summary({
  'readelf': readelf.found() ? readelf.full_path() : 'not found (the fuzz and runner checks need one)',
}, section: 'Tools')

summary({
  'RISC-V': have_rv,
  'MIPS': have_mips,
  'ARM': have_arm,
  'x86 (nasm)': have_x86,
  'x86-64 OS images (gcc)': have_x86_os,
  'PowerPC': have_ppc,
  '64-bit PowerPC': have_ppc64,
  'PIC32': have_pic32,
  'AVR': have_avr,
  'AVR32': have_avr32,
  'PIC (gpasm)': have_pic,
  '8051 (as31)': have_mcs51,
  '6502 (sdas6500)': have_6502,
  'Z80 (sdasz80)': have_z80,
  'SDCC fuzz targets': sdcc.found(),
  'SPU (spuasm)': have_spu,
  'Xtensa models': xtensa_models.length() > 0 ? ' '.join(xtensa_models) : 'none',
}, section: 'Test firmware (a missing toolchain leaves its tests out)', bool_yn: true)

# uam-run plus the boards only ember's tests use (tests/boards/): the reference boards with
# the generic components they leave out (the 0xB2 SMI port, storage, VGA, printer, virtio-net).
uam_test_run = executable('uam-test-run',
  'boards/uam-test-run.c', 'boards/test_boards.c', 'boards/heap_hooks.c', 'boards/tone.c',
  'boards/m6502_test.c', 'boards/calls8.c', 'boards/stamp.c', 'boards/z80_test.c', 'boards/busram.c',
  'boards/card.c', 'boards/i2c_dev.c', 'boards/spi_dev.c', 'boards/disk.c',
  'boards/gfx_test.c', 'boards/gfxtoy.c', 'boards/spu_mfc_test.c', 'boards/iomap.c', 'boards/ppc64_spu_test.c',
  'boards/view_test.c', 'boards/copier.c',
  dependencies: uam_dep)

# ---------------------------------------------------------------------------------------
# unit
# ---------------------------------------------------------------------------------------
# Unit tests are the core's tests: they and the ISA modules' own harnesses see the core's
# headers (src/include) besides include/; everything else here builds with include/ alone.
# The library needs no libm; a few tests compare against the host's own arithmetic with it.
m_dep = cc.find_library('m', required: false)
core_dep = declare_dependency(include_directories: core_inc, dependencies: [uam_dep, m_dep])
# What a unit test takes besides its own file: the test cards of boards/card.c.
unit_srcs = { 'record': ['boards/card.c'] }
foreach n : ['ir', 'core', 'host', 'snapshot', 'jit', 'spin', 'codestore', 'mmio', 'cov', 'cov_group', 'fuzz',
             'mutate', 'oracles', 'smp', 'ppc', 'ppc64', 'ppc64_mmu', 'ppc_vec', 'avr', 'pic', 'mcs51', 'm6502', 'z80', 'xtensa',
             'arm', 'riscv', 'x86', 'mips', 'avr32', 'f80', 'rules', 'link', 'xlate', 'bricks',
             'world', 'seal', 'clock', 'space', 'wire', 'cross_wire', 'world_snapshot', 'port',
             'instrument',
             'backends', 'name',
             'domain', 'keep', 'clock_tree', 'cycles', 'cycles_mcs51', 'cycles_z80',
             'cycles_6502', 'cycles_pic', 'record', 'video', 'bus_offsets', 'code_pages', 'small_pages', 'reg_key',
             'slot']
  # (test_record replays the logs of older formats kept in unit/record-logs)
  exe = executable('test_' + n, ['unit/test_' + n + '.c'] + unit_srcs.get(n, []),
    dependencies: core_dep,
    c_args: n == 'record' ? ['-DRECORD_LOGS="' + src_root / 'tests/unit/record-logs' + '"'] : [])
  test(n, exe, suite: 'unit', kwargs: std)
  if n == 'ppc_vec'   # its V ops on the least a host has
    test('ppc_vec-baseline', exe, env: {'UAM_JIT_BASELINE': '1'}, suite: 'unit', kwargs: std)
  endif
endforeach
# The SPU, with its test programs assembled by unit/spu_asm.h on the module's own table. Its
# single precision against exact arithmetic, unit/spu_fp_model.h; the estimates over every
# operand, which takes some ten seconds: build/tests/test_spu_fp --all
foreach n : ['spu_decode', 'spu', 'spu_fp', 'spu_chan', 'spu_mfc']
  exe = executable('test_' + n, ['unit/test_' + n + '.c'] + (n == 'spu_mfc' ? ['boards/iomap.c'] : []),
    include_directories: include_directories('../isa/spu'), dependencies: core_dep)
  test(n, exe, suite: 'unit', kwargs: std)
  if n == 'spu'   # its V ops as calls, and on the least a host has
    test('spu-called', exe, env: {'UAM_JIT_VNATIVE': '0'}, suite: 'unit', kwargs: std)
    test('spu-baseline', exe, env: {'UAM_JIT_BASELINE': '1'}, suite: 'unit', kwargs: std)
  endif
endforeach
# Remote windows (unit/test_remote.c), with a device of the owner that resets the reader
# (boards/reset_peer.c); its -queued and -threaded builds below take the same sources.
world_srcs = { 'remote': ['boards/reset_peer.c'] }
test('remote', executable('test_remote', 'unit/test_remote.c', world_srcs['remote'],
    include_directories: include_directories('boards'), dependencies: core_dep),
  suite: 'unit', kwargs: std)
# A restore drives no line (unit/test_line_restore.c): a device that restores its output with
# uam_signal_set (boards/busram.c) into a reset input, a domain's, an edge latch, across a
# cross wire; cut at every tick, restored fresh and in place.
world_srcs += { 'line_restore': ['boards/busram.c'] }
test('line_restore', executable('test_line_restore', 'unit/test_line_restore.c', world_srcs['line_restore'],
    include_directories: include_directories('boards'), dependencies: core_dep),
  suite: 'unit', kwargs: std)
# The AVR's instruction timing on a cycle clock (unit/test_cycles_avr.c), and an interrupt's
# entry held at the time limit with its stack in a logging device that stalls (boards/busram.c).
test('cycles_avr', executable('test_cycles_avr', 'unit/test_cycles_avr.c', 'boards/busram.c',
    include_directories: include_directories('boards'), dependencies: core_dep),
  suite: 'unit', kwargs: std)
# Entries, accesses and the time limit (unit/test_entry_held.c, REDESIGN 23.18): harts on a
# cost table, an exception's, an interrupt's and a helper's accesses, accesses the bus serves in
# pieces (x86, AVR32A, RISC-V, 6502 and Z80 on every executor), PowerPC's table walk and SPRs,
# into a logging device that stalls (boards/busram.c), cut at every limit and in a world; a reset
# hook's accesses and a reset the host poll requests.
test('entry_held', executable('test_entry_held', 'unit/test_entry_held.c', 'unit/bus_table_6502.c',
    'unit/bus_table_z80.c', 'boards/busram.c',
    include_directories: include_directories('boards'), dependencies: core_dep),
  suite: 'unit', kwargs: std)
# The 6502's bus schedules (unit/test_bus_probe_6502.c, REDESIGN 23.19 T3): the probes of every
# addressing mode and class on the four models against cycle-stamping test devices
# (boards/stamp.c), the timer read, the sample point with the 6502's own latency, cuts and
# snapshots, interpreter = JIT; 6502-test's bus option (boards/m6502_test.c).
test('bus_probe_6502', executable('test_bus_probe_6502', 'unit/test_bus_probe_6502.c', 'boards/stamp.c',
    'boards/calls8.c', 'boards/m6502_test.c', include_directories: include_directories('boards'), dependencies: core_dep),
  suite: 'unit', kwargs: std)
# The differential bus-timing test (unit/test_bus_6502.c, REDESIGN 23.6, stage T4): the bus-timed
# interpreter, the bus-timed JIT and the stepped interpreter (src/include/uam/stepped.h) with an
# independent bus-cycle table (unit/bus_table_6502.c) on every opcode and model, the sample point,
# generated sequences cut and restored, against logging memory devices (boards/busram.c); with
# stalls and steals (stage T5: the devices' stall and DMA options); and with BRKs that an instrument
# answers (unit/bus_calls.h).
test('bus_6502', executable('test_bus_6502', 'unit/test_bus_6502.c', 'unit/bus_table_6502.c',
    'boards/busram.c', 'boards/stamp.c', 'boards/calls8.c', 'boards/m6502_test.c',
    include_directories: include_directories('boards'), dependencies: core_dep),
  suite: 'unit', kwargs: std)
# The Z80's differential bus-timing test (unit/test_bus_z80.c, REDESIGN 23.19 T6): the bus-timed
# interpreter, the JIT and the stepped interpreter's two modes driven by an independent bus-cycle
# table (unit/bus_table_z80.c) on every opcode of every page and both models, the sample point
# with EI's latency and /NMI, generated sequences cut and restored, stalls and steals, probes of
# the schedule derived by hand, against logging memory and I/O devices (boards/busram.c), with RSTs
# that an instrument answers (unit/bus_calls.h), and z80-test's bus option (boards/z80_test.c);
# with --long many more.
test('bus_z80', executable('test_bus_z80', 'unit/test_bus_z80.c', 'unit/bus_table_z80.c',
    'boards/busram.c', 'boards/stamp.c', 'boards/calls8.c', 'boards/z80_test.c',
    include_directories: include_directories('boards'), dependencies: core_dep),
  suite: 'unit', kwargs: std)
# Audio streams (unit/test_audio.c, REDESIGN 23.9, stage B4): the chunk digest, the digest, WAV
# and pipe sinks, and the sample-generating test device (boards/tone.c) presenting on a
# machine, a snapshot and a world of two; `test_audio --bench` reports a digest sink's cost.
test('audio', executable('test_audio', 'unit/test_audio.c', 'boards/tone.c',
    include_directories: include_directories('boards'), dependencies: core_dep),
  suite: 'unit', kwargs: std)
# The scan-out presenter (uam/dev/scanout.h) and the tests' 3D device (boards/gfxtoy.h), driven
# from outside: every format and layout shown, nothing of the machine touched, every command and
# refusal, a snapshot while a draw is under way, random registers and programs.
test('scanout', executable('test_scanout', 'unit/test_scanout.c', 'boards/gfxtoy.c',
    include_directories: include_directories('boards'), dependencies: core_dep),
  suite: ['unit', 'gfx'], kwargs: std)
# Streams of 3D calls leaving a machine: the sinks, slow and lost readers, gfxtoy's capture across
# restores (uam/gfx_sink.h, uam/dev/gfx_capture.h).
test('gfx-sink', executable('test_gfx_sink', 'unit/test_gfx_sink.c', 'boards/gfxtoy.c',
    include_directories: include_directories('boards'), dependencies: core_dep),
  suite: ['unit', 'gfx'], kwargs: std)
# Input streams (unit/test_input.c, REDESIGN 23.9, stage B5): the encoding, the scripted input
# file's grammar and refusals, its entries at their times across runs, backends and snapshots,
# the 8042 on rv32-test -o kbd=1 with a guest reading it (firmware/kbdtest.c), a live test
# source recorded and replayed (one machine, a world of two, threads), the recorder naming the
# script.
test('input', executable('test_input', 'unit/test_input.c', 'boards/test_boards.c',
    'boards/heap_hooks.c', 'boards/tone.c', 'boards/card.c', 'boards/i2c_dev.c', 'boards/spi_dev.c', 'boards/disk.c', include_directories: include_directories('boards'),
    dependencies: core_dep),
  args: have_rv ? [fw_rv['kbdtest']] : [], suite: 'unit', kwargs: std)
# The fuzz route events: (unit/test_fuzz_events.c, uam/fuzz.h; REDESIGN 26.6, stage S9): any
# bytes as events, their ticks, one input one digest whatever ran before it, what is left
# over, what does not fit, refusals; RV32, MIPS32, both, one asleep, a world of two.
test('fuzz-events', executable('test_fuzz_events', 'unit/test_fuzz_events.c', dependencies: core_dep),
  suite: 'fuzz', kwargs: std)
# Waits (unit/test_waits.c, uam/wait.h; REDESIGN 26.6): frames; a scripted input's frame, on and
# poll and uam_machine_run_until on RV32, MIPS32 and 6502, one hart and two, instruction and
# cycle clocks and a timed bus, held to the ticks a run stepped one instruction at a time gives;
# cut at every tick; a recording and its replay; a mapping changed in the middle of a wait;
# machines asleep; the refusals.
test('waits', executable('test_waits', 'unit/test_waits.c', dependencies: core_dep),
  suite: 'unit', kwargs: std)
# uam-run --audio end to end (runner/audio-run.sh): rv32-test -o tone=1 and a few raw
# instructions; the digest line, the state the same with any sink or none, the WAV header,
# the pipe's chunks, a run cut by a snapshot, a recording and its replay, the refusals.
test('audio-run', sh, args: [files('runner/audio-run.sh'), uam_test_run], suite: 'runner',
  kwargs: std)
# uam-run --video end to end (runner/video-run.sh, REDESIGN 23.19 P2b): rv32-test -o vga=1 and a
# few raw instructions writing the palette; the digest line on both backends, one hart and two
# in rounds, the state the same with any sink or none, the PPM files, the pipe's frames, runs
# cut by a snapshot, pair-test on the turn runner and on threads, the refusals.
if have_rv
  test('video-run', sh, args: [files('runner/video-run.sh'), uam_test_run, fw_rv['pairtest-a'],
    fw_rv['pairtest-b']], suite: 'runner', kwargs: std)
endif
# A stop asked from a device's timer while every hart waits (REDESIGN 21.17's run-loop quirk,
# fixed by step 9's T1, 22.13): seen at the tick asked, in a world and on a board of one,
# whole and cut, one hart and several, instruction and cycle clocks; and the idle's stall
# count the same however a run is cut. `stop-wait-run`: the same through uam-run on a board
# of one (rv32-test -o stop-at=TICK).
test_stop_wait = executable('test_stop_wait', 'unit/test_stop_wait.c', dependencies: core_dep)
test('stop-wait', test_stop_wait, suite: 'unit', kwargs: std)
test('stop-wait-run', sh, args: [files('runner/stop-wait-run.sh'), uam_test_run],
  suite: 'unit', kwargs: std)
# The tools that take an address space; the runner's device trace among them.
test('space_tools', executable('test_space_tools', 'unit/test_space_tools.c',
    '../src/runner/trace.c', include_directories: include_directories('../src/runner'),
    dependencies: core_dep),
  suite: 'unit', kwargs: std)

# ... and on a bus-timed hart (unit/test_trace_bus.c, REDESIGN 23.18): each access's cycle, a
# device's stall taken off, against a logging device's times (6502 and Z80, interpreter and JIT);
# no cycle on a hart without bus timing.
test('trace_bus', executable('test_trace_bus', 'unit/test_trace_bus.c', '../src/runner/trace.c',
    'boards/busram.c', include_directories: include_directories('../src/runner', 'boards'),
    dependencies: core_dep),
  suite: 'unit', kwargs: std)

# The tick a slot's change is made at on a cycle clock: the runner's --plug (src/runner/plug.c)
# at every tick, and a change from outside, however the machine is run (unit/test_plug.c).
test('plug', executable('test_plug', 'unit/test_plug.c', '../src/runner/plug.c', 'boards/card.c',
    include_directories: include_directories('../src/runner', 'boards'), dependencies: core_dep),
  suite: ['unit', 'slot'], kwargs: std)

# The I2C bus (unit/test_i2c.c, uam/i2c.h): every call against scripted targets, a slot at a
# position, snapshots inside a transaction, and the test devices (boards/i2c_dev.c).
test('i2c', executable('test_i2c', 'unit/test_i2c.c', 'boards/i2c_dev.c', dependencies: core_dep),
  suite: ['unit', 'i2c'], kwargs: std)
# The SPI bus (unit/test_spi.c, uam/spi.h): transfers and selects against scripted targets,
# selects driven by another device's pin, a slot at a position under a select that is up,
# snapshots under one, and the test devices (boards/spi_dev.c).
test('spi', executable('test_spi', 'unit/test_spi.c', 'boards/spi_dev.c', dependencies: core_dep),
  suite: ['unit', 'spi'], kwargs: std)

# The media base (unit/test_media.c, uam/media.h) and the store in host memory: requests at their
# ticks and in their order, changes of medium under them, snapshots with some in flight, and the
# test device (boards/disk.c).
test('media', executable('test_media', 'unit/test_media.c', 'boards/disk.c', dependencies: core_dep),
  suite: ['unit', 'disk'], kwargs: std)

# Calls answered (unit/test_calls.c, uam/calls.h): every ISA's call instructions, those that raise
# no exception too, the refusals, snapshots, records, charges, several harts, an instrument placed
# and removed in the middle of a run.
test('calls', executable('test_calls', 'unit/test_calls.c', dependencies: core_dep),
  suite: ['unit', 'calls'], kwargs: std)

# A device's addresses translated (unit/test_dma_map.c, uam/dma_map.h): the helper against a model,
# and the table of the test boards (boards/iomap.c).
test('dma_map', executable('test_dma_map', 'unit/test_dma_map.c', 'boards/iomap.c', dependencies: core_dep),
  suite: ['unit', 'map'], kwargs: std)
# A hart's own translation as the one who answers (unit/test_dma_view.c): against its own accesses
# on every ISA that offers it, one file each in unit/view.
test('dma_view', executable('test_dma_view', 'unit/test_dma_view.c', 'unit/view/view_arm.c',
    'unit/view/view_mips.c', 'unit/view/view_ppc.c', 'unit/view/view_x86.c', 'unit/view/view_avr32.c',
    'unit/view/view_xtensa.c', dependencies: core_dep),
  suite: ['unit', 'map'], kwargs: std)

# x86 addresses that are not canonical (unit/test_canonical.c): each access and transfer on each
# backend, the exception and what it leaves as it was, cut by a snapshot at every instruction.
test('canonical', executable('test_canonical', 'unit/test_canonical.c', dependencies: core_dep),
  suite: ['unit', 'x86'], kwargs: std)

# The floppy controller's disks (unit/test_fdc.c, uam/dev/fdc.h on uam/media.h): what declaring
# refuses, changes at rest and under a transfer, snapshots, the bytes a drive with one saves.
test('fdc', executable('test_fdc', 'unit/test_fdc.c', dependencies: core_dep),
  suite: ['unit', 'disk'], kwargs: std)

# The runner's prefix streams (src/runner/prefix.c): each line onto the target whole, in one
# call, however many calls wrote it, beside another stream's (REDESIGN 22.9).
test('prefix', executable('test_prefix', 'unit/test_prefix.c', '../src/runner/prefix.c',
    include_directories: include_directories('../src/runner')),
  suite: 'unit', kwargs: std)

# Register tables (uam/regs.h): the library, and its names in the runner's trace.
test('regs', executable('test_regs', 'unit/test_regs.c',
    '../src/runner/trace.c', include_directories: include_directories('../src/runner'),
    dependencies: core_dep),
  suite: 'unit', kwargs: std)

# The names-only register tables of the hand-written device families.
test('reg_names', executable('test_reg_names', 'unit/test_reg_names.c',
    dependencies: core_dep),
  suite: 'unit', kwargs: std)

# Two host threads, each with its own origin provider.
test('instruments', executable('test_instruments', 'unit/test_instruments.c',
    dependencies: [core_dep, dependency('threads')]),
  suite: 'unit', kwargs: std)

# The crossing queue (src/include/uam/xq.h): order, growth, a segment's turn, the empty
# and full edges on one thread, then a producer and a consumer on two (REDESIGN 22.4).
test('xq', executable('test_xq', 'unit/test_xq.c',
    dependencies: [core_dep, dependency('threads')]),
  suite: 'unit', kwargs: std)

# Two machines on two host threads at once.
test('threads', executable('test_threads', 'unit/test_threads.c',
    dependencies: [core_dep, dependency('threads')]),
  suite: 'unit', kwargs: std)

# The Xtensa FPU test's vectors are computed with exact arithmetic when it is built.
xtensa_fpu_vectors = custom_target('xtensa_fpu_vectors.h',
  output: 'xtensa_fpu_vectors.h',
  input: 'isa-xtensa/gen-fpu-vectors.py',
  depend_files: files('isa-xtensa/opcodes.py'),
  capture: true,
  command: [python, '-I', '-B', '@INPUT@'])
test('xtensa_fpu',
  executable('test_xtensa_fpu', 'unit/test_xtensa_fpu.c', xtensa_fpu_vectors,
    include_directories: include_directories('../isa/xtensa'),
    dependencies: core_dep),
  suite: 'unit', kwargs: std)

# The Xtensa FPU pinned: every instruction of the helper in the four rounding modes over
# edge values and a fixed-seed random set, hashed per instruction and mode and compared
# with tests/unit/xtensa_fpu_golden.txt (rewritten only by hand:
# build/tests/test_xtensa_fpu_pin --write tests/unit/xtensa_fpu_golden.txt).
# This pin, the MIPS pin and the x86 SSE pin below also run their cases through lifted code
# (REDESIGN 20.12): each case's instruction in guest memory, run on the interpreter
# (-lifted-interp) and on the JIT (-lifted-jit), against the same golden file
# (tests/unit/lifted_pin.h).
test_xtensa_fpu_pin = executable('test_xtensa_fpu_pin', 'unit/test_xtensa_fpu_pin.c',
  xtensa_fpu_vectors, include_directories: include_directories('../isa/xtensa'),
  dependencies: core_dep)
test('xtensa_fpu_pin', test_xtensa_fpu_pin, args: [files('unit/xtensa_fpu_golden.txt')],
  suite: 'unit', kwargs: std)
foreach backend : ['interp', 'jit']
  test('xtensa_fpu_pin-lifted-' + backend, test_xtensa_fpu_pin,
    args: ['--lifted', backend, files('unit/xtensa_fpu_golden.txt')], suite: 'unit', kwargs: std)
endforeach

# The PowerPC FPU on this host against the golden hashes every host must produce.
test('ppc_fpu',
  executable('test_ppc_fpu', 'unit/test_ppc_fpu.c',
    include_directories: include_directories('../isa/ppc32'),
    dependencies: core_dep),
  args: [files('unit/ppc_fpu_golden.txt')],
  suite: 'unit', kwargs: std)

# The PowerPC FPU pinned: every instruction of the helper in the four rounding modes and
# four FPSCR environments over edge values, a fixed-seed random set and built cases, hashed
# per instruction, mode and environment and compared with tests/unit/ppc_fpu_pin_golden.txt
# (rewritten only by hand: build/tests/test_ppc_fpu_pin --write tests/unit/ppc_fpu_pin_golden.txt).
# Its cases also run through lifted code on the interpreter and the JIT, as the pins above.
test_ppc_fpu_pin = executable('test_ppc_fpu_pin', 'unit/test_ppc_fpu_pin.c',
  include_directories: include_directories('../isa/ppc32'),
  dependencies: core_dep)
test('ppc_fpu_pin', test_ppc_fpu_pin, args: [files('unit/ppc_fpu_pin_golden.txt')],
  suite: 'unit', kwargs: std)
foreach backend : ['interp', 'jit']
  test('ppc_fpu_pin-lifted-' + backend, test_ppc_fpu_pin,
    args: ['--lifted', backend, files('unit/ppc_fpu_pin_golden.txt')], suite: 'unit', kwargs: std)
endforeach
# The conversions only the 64-bit descriptor has (--ppc64 --write rewrites their file).
test('ppc64_fpu_pin', test_ppc_fpu_pin, args: ['--ppc64', files('unit/ppc64_fpu_pin_golden.txt')],
  suite: 'unit', kwargs: std)
foreach backend : ['interp', 'jit']
  test('ppc64_fpu_pin-lifted-' + backend, test_ppc_fpu_pin,
    args: ['--ppc64', '--lifted', backend, files('unit/ppc64_fpu_pin_golden.txt')],
    suite: 'unit', kwargs: std)
endforeach

# The MIPS FPU against the PIC32 self-test's vectors (tests/firmware-pic32/gen_fpvectors.py,
# exact arithmetic, computed when it is built), through the helper, so that MIPS float is
# checked without the PIC32 cross compiler.
mips_fpu_vectors = custom_target('mips_fpvectors.h',
  output: 'mips_fpvectors.h',
  input: 'firmware-pic32/gen_fpvectors.py',
  command: [python, '-I', '-B', '@INPUT@', '@OUTPUT@'])
test('mips_fpu',
  executable('test_mips_fpu', 'unit/test_mips_fpu.c', mips_fpu_vectors,
    include_directories: include_directories('../isa/mips32'),
    dependencies: core_dep),
  suite: 'unit', kwargs: std)

# The MIPS FPU pinned: every instruction of the helper (and CFC1, CTC1) in the four rounding
# modes and four FCSR environments over edge values, a fixed-seed random set and built cases,
# hashed per instruction, mode and environment and compared with
# tests/unit/mips_fpu_pin_golden.txt (rewritten only by hand:
# build/tests/test_mips_fpu_pin --write tests/unit/mips_fpu_pin_golden.txt).
test_mips_fpu_pin = executable('test_mips_fpu_pin', 'unit/test_mips_fpu_pin.c',
  include_directories: include_directories('../isa/mips32'), dependencies: core_dep)
test('mips_fpu_pin', test_mips_fpu_pin, args: [files('unit/mips_fpu_pin_golden.txt')],
  suite: 'unit', kwargs: std)
foreach backend : ['interp', 'jit']
  test('mips_fpu_pin-lifted-' + backend, test_mips_fpu_pin,
    args: ['--lifted', backend, files('unit/mips_fpu_pin_golden.txt')], suite: 'unit', kwargs: std)
endforeach

# The x86 SSE/SSE2 floating point pinned: every form of the float helper (and the encodings
# it declines) in the four rounding modes and six MXCSR environments over edge values, a
# fixed-seed random set and built cases, through the X86_H_SSE helper, hashed per form, mode
# and environment and compared with tests/unit/x86_sse_fp_golden.txt (rewritten only by
# hand: build/tests/test_x86_sse_fp --write tests/unit/x86_sse_fp_golden.txt).
test_x86_sse_fp = executable('test_x86_sse_fp', 'unit/test_x86_sse_fp.c', dependencies: core_dep)
test('x86_sse_fp', test_x86_sse_fp, args: [files('unit/x86_sse_fp_golden.txt')],
  suite: 'unit', kwargs: std)
foreach backend : ['interp', 'jit']
  test('x86_sse_fp-lifted-' + backend, test_x86_sse_fp,
    args: ['--lifted', backend, files('unit/x86_sse_fp_golden.txt')], suite: 'unit', kwargs: std)
endforeach

# The x87 (isa/x86/x86_x87.c) pinned the same way: every form (the transcendentals in groups
# of their own, checked on every host like the rest) in the four rounding
# controls and four precision controls where the form rounds, in five environments (clear,
# sticky flags, unmasked exceptions, an empty and a full stack), through the X86_H_X87
# helper, against tests/unit/x87_golden.txt (rewritten only by hand:
# build/tests/test_x87 --write tests/unit/x87_golden.txt).
test('x87',
  executable('test_x87', 'unit/test_x87.c', dependencies: core_dep),
  args: [files('unit/x87_golden.txt')],
  suite: 'unit', kwargs: std)

# The software float core (uam/fp.h, src/fp): its vectors are computed with exact
# arithmetic when it is built (tests/fp/gen_fp_vectors.py); the test runs them against the
# library as built (`fp`) and against a copy compiled with the portable multiply, divide
# and count (`fp-portable`), which print the same digest.
fp_vectors = custom_target('fp_vectors', output: 'fp_vectors.txt',
  input: 'fp/gen_fp_vectors.py', command: [python, '-I', '-B', '@INPUT@', '@OUTPUT@'],
  build_by_default: true)
test('fp', executable('test_fp', 'unit/test_fp.c', dependencies: uam_dep),
  args: [fp_vectors], suite: 'unit', kwargs: std)
fp_portable = static_library('uam-fp-portable', fp_src,
  c_args: ['-DUAM_FP_PORTABLE'] + fp_args, include_directories: uam_inc)
test('fp-portable', executable('test_fp_portable', 'unit/test_fp.c',
    c_args: ['-DUAM_FP_PORTABLE'], link_with: fp_portable, include_directories: uam_inc),
  args: [fp_vectors], suite: 'unit', kwargs: std)
# The F profile (docs/uam-isa.md section 7.8): every F op over the same vectors as IR blocks
# on the interpreter (and its JIT check), the IR's rules for it and the core's folds and fit
# rule (tests/unit/test_fprofile.c); built also with the core compiled with UAM_FP_PORTABLE,
# both printing the same digest.
test('fprofile', executable('test_fprofile', 'unit/test_fprofile.c', dependencies: core_dep),
  args: [fp_vectors], suite: 'unit', kwargs: std)
test('fprofile-portable', executable('test_fprofile_portable', 'unit/test_fprofile.c',
    c_args: ['-DUAM_FP_PORTABLE'], link_whole: fp_portable, dependencies: core_dep),
  args: [fp_vectors], suite: 'unit', kwargs: std)
# The V profile (section 7.9): every V op at every lane width against an independent model,
# on the interpreter and the JIT, as built and optimized; V ops among reads and writes of the
# slots they name; the IR's rules for them and the fit rule (tests/unit/test_vprofile.c).
# Then the same where the JIT may use less of the host: UAM_JIT_VNATIVE's levels below this
# host's best (0: every V op a call; a host that has less runs its own level again) and the
# baseline.
test_vprofile = executable('test_vprofile', 'unit/test_vprofile.c', dependencies: core_dep)
test('vprofile', test_vprofile, suite: 'unit', kwargs: std)
vlevels = host_machine.cpu_family() == 'x86_64' ? ['0', '1', '2', '3', '4'] : ['0']
foreach l : vlevels
  test('vprofile-level' + l, test_vprofile, env: {'UAM_JIT_VNATIVE': l}, suite: 'unit', kwargs: std)
endforeach
test('vprofile-baseline', test_vprofile, env: {'UAM_JIT_BASELINE': '1'}, suite: 'unit', kwargs: std)
# Every instruction the native V ops are made of, as a disassembler reads what the code
# generator's encoder writes (tests/unit/vop_enc.py; no host of that kind is needed).
objdumps = {'x86': ['objdump', 'x86_64-linux-gnu-objdump'],
            'a64': ['aarch64-linux-gnu-objdump', 'objdump']}
foreach a, names : objdumps
  test('vop-enc-' + a, python, args: ['-B', files('unit/vop_enc.py'), a,
      executable('vop_enc_' + a, 'unit/vop_enc_' + a + '.c', dependencies: core_dep), names],
    suite: 'unit', kwargs: std)
endforeach
# The x86-64 JIT's native F ops (REDESIGN 20.4, 20.8) against the core: every op the native
# path may take over aimed operands, every rule set and environment, and the cold path's
# count where the rules send an op to the core (tests/unit/test_fp_host.c). Longer:
# build/tests/test_fp_host --cases N [--seed S]; per-op timing: --time.
test_fp_host = executable('test_fp_host', 'unit/test_fp_host.c', dependencies: core_dep)
test('fp_host', test_fp_host, suite: 'unit', kwargs: std)
# the same without the host's fused multiply-add (the baseline code generator: FMA calls)
test('fp_host-baseline', test_fp_host, args: ['--seed', '2'], env: {'UAM_JIT_BASELINE': '1'},
  suite: 'unit', kwargs: std)
# The elementary functions' constants (src/fp/fp_elem_tab.h) are what their script computes.
test('fp-elem-tab', python, args: ['-I', '-B', files('fp/gen_fp_elem_tab.py'), '--check',
    files('../src/fp/fp_elem_tab.h')], suite: 'unit', kwargs: std)

# The device pins: every stock device with registers, driven standalone through a fixed
# script, what came back hashed per group and compared with tests/unit/device_pins.txt
# (rewritten only by hand: build/tests/test_device_pins --write tests/unit/device_pins.txt).
# The example board's ext-id is pinned too, compiled in from its own directory.
test('device_pins',
  executable('test_device_pins', 'unit/test_device_pins.c',
    '../examples/external-board/emulation/ext_id.c',
    include_directories: include_directories('../examples/external-board/emulation'),
    dependencies: core_dep),
  args: [files('unit/device_pins.txt')],
  suite: 'unit', kwargs: std)

# The register bench (tests/bench/regbench.c): a host program, built always, never run by
# `meson test` (see the header comment of this file).
executable('regbench', 'bench/regbench.c', 'boards/i2c_dev.c', 'boards/spi_dev.c', 'boards/disk.c', dependencies: core_dep)
# The recorder's bench (tests/bench/recbench.c, REDESIGN 23.8): what a recorder and a
# replayer cost an entry; built always, never run by meson test.
executable('recbench', 'bench/recbench.c', dependencies: core_dep)

# The software floating-point core's bench (tests/bench/fpbench.c): built always, never
# run by `meson test`.
executable('fpbench', 'bench/fpbench.c', dependencies: uam_dep)

# The world bench (tests/bench/wbench.c, REDESIGN 21.1 and 21.10): several machines in one
# process, timed by tools/xbench.sh --world; its `smoke` shape, sixteen machines in every
# time mode on both backends, each run twice to the same digest, is a unit test.
wbench = executable('wbench', 'bench/wbench.c', 'boards/test_boards.c', 'boards/heap_hooks.c', 'boards/tone.c', 'boards/card.c', 'boards/i2c_dev.c', 'boards/spi_dev.c', 'boards/disk.c',
  include_directories: include_directories('unit'), dependencies: uam_dep)
test('world-smoke', wbench, args: ['smoke'], suite: 'unit', kwargs: std)
# Step 9's shapes (REDESIGN 22.11, 22.12: tbusy, tapart, tbeacon, twire), small: on the turn
# runner they run, and on the threaded runner (a worker a machine, and two) they give the
# turn runner's instructions, events and digest.
test('world-threads-shapes', wbench, args: ['tsmoke'], suite: 'unit', kwargs: std)

# A time limit pauses the running hart inside its turn (unit/test_turn_cut.c, REDESIGN 19.9):
# 6502 machines of one to four harts on every clock kind, interpreter and JIT, cut at a time
# (once, in pieces, by a snapshot restored in a new world, a hart that waits), each ending as
# the run not cut; a world with such a machine the same on the turn runner and the threaded
# runner (two and three workers, perturbation seeds, in one run and in seven). Passive timers
# (clock.h, REDESIGN 23.19 P2a) from a stand-in presenter: the guest's state the same with and
# without one, the same deadlock, and its frames the same across cuts, pieces, restores, the
# two backends and the two runners (turn-cut-passive). The time limit tested before the
# barrier: the state at a pause at T the same whether a timer due at T was armed before the
# run or after it, every clock kind, one to three harts, busy or waiting, three quanta, both
# backends (turn-cut-armed). Steals from the harts in turn, cut at every tick (turn-cut-steals);
# what other machines send a machine in rounds, by cross wires and on a bus, cut at every tick
# (turn-cut-arrivals).
# `build/tests/test_turn_cut --long`: every cut and 40 seeds, T to 1500.
test_turn_cut = executable('test_turn_cut', 'unit/test_turn_cut.c', dependencies: core_dep)
test('turn-cut', test_turn_cut, args: ['cuts'], suite: 'unit', kwargs: std)
test('turn-cut-world', test_turn_cut, args: ['world'], suite: 'unit', kwargs: std)
test('turn-cut-passive', test_turn_cut, args: ['passive'], suite: 'unit', kwargs: std)
test('turn-cut-armed', test_turn_cut, args: ['armed'], suite: 'unit', kwargs: std)
test('turn-cut-steals', test_turn_cut, args: ['steals'], suite: 'unit', kwargs: std)
test('turn-cut-arrivals', test_turn_cut, args: ['arrivals'], suite: 'unit', kwargs: std)

# The determinism tester of REDESIGN 22.10, its reference half (tests/threads/dtester.c):
# worlds run on the turn runner to pause points bounded in world time, the records (world
# and machine snapshot digests, each machine's event order) equal over repeated runs, runs
# cut at other bounds, a restored run, and ahead runs (run on past the snapshot for a seeded
# stretch, as a fuzz harness runs an input, then restored whole and partly). From T3 the
# threaded runs are compared with it.
# The core's two run functions are wrapped at link time (where the linker can), so that every
# turn is held to the reference's (the turn check) without a hook in the library.
dt_wrap = ['-Wl,--wrap=uam_run_harts', '-Wl,--wrap=uam_run_harts_cycles']
if not cc.has_multi_link_arguments(dt_wrap) or get_option('b_lto')
  dt_wrap = []
endif
dt_args = dt_wrap != [] ? ['-DDT_TURNS'] : []
dtester = executable('dtester', 'threads/dtester.c', 'boards/test_boards.c',
  'boards/heap_hooks.c', 'boards/tone.c', 'boards/card.c', 'boards/i2c_dev.c', 'boards/spi_dev.c', 'boards/disk.c', 'boards/busram.c', 'boards/iomap.c', 'boards/copier.c',
  include_directories: include_directories('unit', '../isa/spu'), c_args: dt_args, link_args: dt_wrap, dependencies: core_dep)
# The test boards' worlds (pair-test, rv32-mips-pair-test) take their firmware.
dtester_images = []
if have_rv
  dtester_images += ['--image-a', fw_rv['pairtest-a'], '--image-b', fw_rv['pairtest-b']]
  if have_mips
    dtester_images += ['--image-mips', fw_mips['pairtest']]
  endif
endif
# A run's watchdog is 20 s of host time: in a sanitizer build, where the runs take several
# times as long, 200.
if sanitized
  dtester_images += ['--watchdog', '200']
endif
test('tester-reference', dtester, args: ['check'] + dtester_images, suite: 'unit', kwargs: std)
# The same with every machine on the interpreter (the default runs take the JIT where the
# ISA has one).
test('tester-reference-interp', dtester, args: ['check', '--interp'] + dtester_images,
  suite: ['unit', 'cut'], kwargs: std)
# Its threaded half, short mode (REDESIGN 22.10): every world on the threaded runner on its
# default workers, on two, restored, and on 8 perturbed seeds a world, against the reference
# at every pause point; the planted race (queues taken in before the grants are read) found;
# perturb_seed's draws, each kind taken and a seed drawing the same choices twice. The long
# mode is the threads-long suite (below).
# (12 s alone; the timeouts allow for a host with many times its processors' work.)
test('tester-threaded', dtester, args: ['threaded', '8'] + dtester_images, suite: 'unit',
  timeout: 900, workdir: src_root)
test('tester-planted', dtester, args: ['planted', '16'], suite: 'unit', timeout: 900,
  workdir: src_root)
test('tester-draws', dtester, args: ['draws', '4'] + dtester_images, suite: 'unit',
  timeout: 900, workdir: src_root)
# Machines that take events in while their harts run on cycle costs, exact under cuts: a hart
# on a cost table stops before an instruction that would end past its time limit (REDESIGN
# 22.17, the defect this test pinned as an expected failure until it was fixed). Also among
# tester-reference's worlds; kept by name.
test('tester-cycle-costs', dtester, args: ['check', '--world', 'cycle-costs'], suite: 'unit',
  kwargs: std)
# A machine of two harts in rounds on cycle clocks, asleep and woken by messages due where
# its runs were cut: its stall count the same on every route (REDESIGN 22.17); kept by name.
# Also among the threaded modes' and threads-long's worlds (a message due at a run's bound
# taken in after the run: the pause there one state, the limit tested before the barrier).
test('tester-takeback-harts', dtester, args: ['check', '--world', 'takeback-harts'],
  suite: 'unit', kwargs: std)
# The long mode (REDESIGN 22.10): 200 perturbed seeds a world on every route, restored runs
# among them; a test a world, one at a time. Not in the default run:
# meson test -C build --suite threads-long
foreach w : ['beacons', 'wires', 'relays', 'windows', 'pair', 'mips-pair', 'cycles',
             'cycle-costs', 'held', 'held-harts', 'takeback', 'takeback-harts', 'stops',
             'parks', 'mates', 'wakes', 'steals', 'steals-held', 'steal-harts', 'bus',
             'slots', 'calls', 'maps', 'views']
  test('tester-long-' + w, dtester,
    args: ['threaded', '200', '--long', '--draws', '--world', w] + dtester_images,
    suite: 'threads-long', timeout: 600, is_parallel: false, workdir: src_root)
endforeach

# The world tests again on the crossing queues' path (tests/unit/queued.h, REDESIGN 22.4,
# step 9's T2): every world sealed with its crossing events between thread groups through
# crossing queues, on the turn runner; the same logs, digests and records as on the
# sender's path (dtester's reference among them).
foreach n : ['world', 'cross_wire', 'link', 'remote', 'world_snapshot', 'line_restore']
  test(n + '-queued', executable('test_' + n + '_queued', 'unit/test_' + n + '.c',
      world_srcs.get(n, []), include_directories: include_directories('boards'),
      c_args: '-DUAM_TEST_QUEUED', dependencies: core_dep),
    suite: 'unit', kwargs: std)
endforeach
wbench_queued = executable('wbench_queued', 'bench/wbench.c', 'boards/test_boards.c',
  'boards/heap_hooks.c', 'boards/tone.c', 'boards/card.c', 'boards/i2c_dev.c', 'boards/spi_dev.c', 'boards/disk.c', c_args: '-DUAM_TEST_QUEUED',
  include_directories: include_directories('unit'), dependencies: core_dep)
test('world-smoke-queued', wbench_queued, args: ['smoke'], suite: 'unit', kwargs: std)
test('world-threads-shapes-queued', wbench_queued, args: ['tsmoke'], suite: 'unit', kwargs: std)
dtester_queued = executable('dtester_queued', 'threads/dtester.c', 'boards/test_boards.c',
  'boards/heap_hooks.c', 'boards/tone.c', 'boards/card.c', 'boards/i2c_dev.c', 'boards/spi_dev.c', 'boards/disk.c', 'boards/busram.c', 'boards/iomap.c', 'boards/copier.c',
  c_args: ['-DUAM_TEST_QUEUED'] + dt_args, link_args: dt_wrap,
  include_directories: include_directories('unit', '../isa/spu'), dependencies: core_dep)
test('tester-reference-queued', dtester_queued, args: ['check'] + dtester_images, suite: 'unit',
  kwargs: std)

# The threaded runner's own (tests/unit/test_threaded.c, REDESIGN 22.12): workers 1 to N,
# groups, cuts, UAM_WORLD_END_FIRST, stops from another thread and a signal handler, world
# snapshots across the runners, the refusals.
test('threaded', executable('test_threaded', 'unit/test_threaded.c', dependencies: uam_dep),
  suite: 'unit', timeout: 900, workdir: src_root)

# The world tests again on the threaded runner (tests/unit/threaded.h, REDESIGN 22.12, step
# 9's T3): every world sealed without a runner of its own runs on the threaded runner, a
# worker a thread group; and once more on perturbed schedules of a fixed seed. The same
# logs, digests and records as on the turn runner.
foreach n : ['world', 'cross_wire', 'link', 'remote', 'world_snapshot', 'line_restore']
  test(n + '-threaded', executable('test_' + n + '_threaded', 'unit/test_' + n + '.c',
      world_srcs.get(n, []), include_directories: include_directories('boards'),
      c_args: '-DUAM_TEST_THREADED', dependencies: core_dep),
    suite: 'unit', timeout: 300, workdir: src_root)
  test(n + '-threaded-seeded', executable('test_' + n + '_threaded_seeded',
      'unit/test_' + n + '.c', world_srcs.get(n, []),
      include_directories: include_directories('boards'), c_args: ['-DUAM_TEST_THREADED', '-DUAM_TEST_THREADED_SEED=0x5eed'],
      dependencies: core_dep),
    suite: 'unit', timeout: 300, workdir: src_root)
endforeach

# The JIT differential test: default length, and two more seeds on the baseline code
# generator and with register allocation forced.
test_jitdiff = executable('test_jitdiff', 'unit/test_jitdiff.c', dependencies: core_dep)
test('jitdiff', test_jitdiff, suite: 'unit', kwargs: std)
test('jitdiff-baseline', test_jitdiff, args: ['1000', '2'], env: {'UAM_JIT_BASELINE': '1'},
  suite: 'unit', kwargs: std)
test('jitdiff-regs', test_jitdiff, args: ['1000', '3'], env: {'UAM_JIT_REGS': '1'},
  suite: 'unit', kwargs: std)
foreach l : vlevels
  if l != '1'   # what jitdiff-baseline runs
    test('jitdiff-vlevel' + l, test_jitdiff, args: ['600', '1' + l], env: {'UAM_JIT_VNATIVE': l},
      suite: 'unit', kwargs: std)
  endif
endforeach

# test_cov_formats: the site-list and boundary readers, the coverage region's ownership and
# the coverage formula's golden maps (tests/unit/cov_golden.txt) on every backend. With it,
# fuzz/formats.h must build on its own with ember's strict flags.
fuzz_inc = include_directories('../fuzz')
formats_header_check = static_library('formats-header-check', 'unit/formats_header_check.c',
  include_directories: [uam_inc, fuzz_inc])
test('cov_formats',
  executable('test_cov_formats', 'unit/test_cov_formats.c',
    include_directories: fuzz_inc, dependencies: core_dep),
  args: files('unit/cov_golden.txt'),
  depends: formats_header_check,
  suite: 'unit', kwargs: std)

# What code outside the core sees: every installed header compiles on its own with
# include/ alone, and a board-side program that names a machine's field does not.
header_check = files('headers/header-check.sh')
cc_cmd = meson.get_compiler('c').cmd_array()
# The programs of these guides: each built and run, its output the text's. Not where the library is instrumented or built for another host.
if not meson.is_cross_build() and get_option('b_sanitize') == 'none'
  foreach guide : ['slots-buses-media', 'calls', 'dma-map', 'record']
    test('guide-' + guide, sh, args: [files('guide-check.sh'),
        files('../docs' / guide + '.md'), src_root / 'include', libuam] + cc_cmd,
      suite: 'unit', kwargs: std)
  endforeach
endif
# No floating point of the host in the software float core: its sources, the names
# libuam-fp.a needs and its instructions; and in the x87 model and the SPU's floating point,
# which compute on it: their sources and their objects in libuam-x86.a and libuam-spu.a
# (tests/fp/no-host-float.sh).
test('no-host-float', sh, args: [files('fp/no-host-float.sh'), src_root, module_libs['fp'],
    '--object', module_libs['x86'], 'x86_x87.c', '--object', module_libs['spu'], 'spu_fp.c'] + cc_cmd,
  suite: 'unit', kwargs: std)
# 3D drawing (uam/gfx.h, docs/gfx.md): exact checks and golden frames, one file for every host
# (rewritten only by hand: build/tests/test_gfx --write tests/unit/gfx_golden.txt); shader
# programs and vertex streams (uam/gfx_ir.h), the same way (gfx_ir_golden.txt); textures
# (gfx_tex_golden.txt); the pixel tests, blending and several targets (gfx_out_golden.txt);
# layouts, packed targets and compressed blocks (gfx_layout_golden.txt); index buffers
# (gfx_index_golden.txt); the capture stream and hostile bytes (gfx_stream_golden.txt);
# no libm and no fused multiply-add in the library (tests/gfx/arith-check.sh).
test('gfx', executable('test_gfx', 'unit/test_gfx.c', dependencies: [uam_dep, m_dep]),
  args: [files('unit/gfx_golden.txt')], suite: 'unit', kwargs: std)
test('gfx-ir', executable('test_gfx_ir', 'unit/test_gfx_ir.c', dependencies: [uam_dep, m_dep]),
  args: [files('unit/gfx_ir_golden.txt')], suite: 'unit', kwargs: std)
test('gfx-tex', executable('test_gfx_tex', 'unit/test_gfx_tex.c', dependencies: [uam_dep, m_dep]),
  args: [files('unit/gfx_tex_golden.txt')], suite: 'unit', kwargs: std)
test('gfx-out', executable('test_gfx_out', 'unit/test_gfx_out.c', dependencies: [uam_dep, m_dep]),
  args: [files('unit/gfx_out_golden.txt')], suite: 'unit', kwargs: std)
test('gfx-layout', executable('test_gfx_layout', 'unit/test_gfx_layout.c', dependencies: [uam_dep, m_dep]),
  args: [files('unit/gfx_layout_golden.txt')], suite: 'unit', kwargs: std)
test('gfx-index', executable('test_gfx_index', 'unit/test_gfx_index.c', dependencies: uam_dep),
  args: [files('unit/gfx_index_golden.txt')], suite: 'unit', kwargs: std)
test('gfx-stream', executable('test_gfx_stream', 'unit/test_gfx_stream.c', dependencies: uam_dep),
  args: [files('unit/gfx_stream_golden.txt')], suite: 'unit', kwargs: std)
test('gfx-arith', sh, args: [files('gfx/arith-check.sh'), module_libs['gfx']] + cc_cmd,
  suite: 'unit', kwargs: std)
test('headers', sh, args: [header_check, 'headers', src_root] + cc_cmd, suite: 'unit', kwargs: std)
test('headers-no-layout', sh, args: [header_check, 'layout', src_root] + cc_cmd,
  should_fail: true, suite: 'unit', kwargs: std)

test('fuzz_dict-selftest', python, args: [files('../fuzz/tools/fuzz_dict.py'), '--selftest'],
  suite: 'unit', kwargs: std)
test('status_tui-selftest', python, args: [files('../fuzz/tools/status_tui.py'), '--selftest'],
  suite: 'unit', kwargs: std)
test('brain_unit', python, args: files('fuzz/brain_unit.py'), suite: 'unit', kwargs: std)
test('brain-who', python, args: files('fuzz/brain-who.py'), suite: 'fuzz', kwargs: std)
test('frontier_unit', python, args: files('fuzz/frontier_unit.py'), suite: 'unit', kwargs: std)

# ---------------------------------------------------------------------------------------
# The firmware runs. Each table row is one check; the registration loops are at the end.
# ---------------------------------------------------------------------------------------
# [suite, name, runner, arguments, image, modes]: the image on the interpreter and/or the JIT
runs = []
# [name, runner, board, image, splits and, after '--', runner arguments] (snapshot-check.sh)
snapshots = []
# [name, board, image, runner arguments] (cov-check.sh)
covs = []
# [name, board, images (ELF, raw), environment, targets to build that are not among the images] (fuzz-check.sh)
fuzzes = []
# [name, board, image[, environment]]: the fuzz target for the fuzz-lists checks named
lists = {'formats': [], 'gen': [], 'brain': [], 'fuzz-net': [], 'parallel': [], 'uninit-net': [], 'llm': []}
both = ['interp', 'jit']
raw0 = ['--raw-base', '0', '--entry', '0']
snapshot_check = files('snapshot/snapshot-check.sh')
cov_check = files('cov/cov-check.sh')
fuzz_check = files('fuzz/fuzz-check.sh')
uninit_check = files('fuzz/uninit-check.sh')
no_traps = {'FUZZ_CHECK_NO_TRAPS': '1'}

if have_rv
  rv = fw_rv
  runs += [
    ['firmware', 'selftest', uam_run, ['--stats'], rv['selftest'], both],
    ['firmware', 'smptest', uam_run, ['-o', 'cpus=4'], rv['smptest'], both],
    ['firmware', 'smptest-unit', uam_run, ['-o', 'cpus=4', '-o', 'clock=unit'], rv['smptest'], both],
  ]
  # Scripted console input: queued at power-on it is eaten by the boot (the run times out
  # at the prompt); released by the prompt it reaches the shell.
  test('console-input-at-power-on', sh,
    args: [files('expect-exit.sh'), '124', uam_run, '-n', '2000000', '--uart-input', 'exit\\n',
           rv['consoletest']],
    suite: 'firmware', kwargs: std)
  test('console-input-after-prompt', uam_run,
    args: ['--console', 'string:ping\\nexit\\n,after=sh# ', rv['consoletest']],
    suite: 'firmware', kwargs: std)
  test('console-script', uam_run,
    args: ['--jit', '--console', 'script:tests/firmware/consoletest.script', rv['consoletest']],
    suite: 'firmware', kwargs: std)
  # --caches: flushed is the default; kept is refused at sealing on an ISA that cannot keep
  # (RV32 keeps nothing).
  test('caches-flushed', uam_run, args: ['--jit', '--caches', 'flushed', rv['selftest']],
    suite: 'firmware', kwargs: std)
  test('caches-kept-refused', sh,
    args: [files('expect-exit.sh'), '2', uam_run, '--caches', 'kept', rv['selftest']],
    suite: 'firmware', kwargs: std)

  snapshots += [
    ['rv32-selftest', uam_run, 'rv32-ref', rv['selftest'], ['1', '3000', '6900']],
    ['rv32-smptest', uam_run, 'rv32-ref', rv['smptest'],
     ['3000', '70001', '--', '-o', 'cpus=4', '--quantum', '97']],
    # several harts on cycle clocks: rounds of time (REDESIGN 19.9)
    ['rv32-smptest-unit', uam_run, 'rv32-ref', rv['smptest'],
     ['3000', '70001', '--', '-o', 'cpus=4', '--quantum', '97', '-o', 'clock=unit']],
  ]
  # -n N on several harts (both clocks, interpreter and JIT): the limit's exit after N
  # instructions in all, or the rest of an instruction group more (machine.h), the same
  # stop and state digest on every run and backend (runner/insn-limit-check.sh).
  test('insn-limit-rv32', sh,
    args: [files('runner/insn-limit-check.sh'), uam_run, 'rv32-ref', rv['smptest'], '0'],
    suite: 'runner', kwargs: std)
  # Runs cut at a pc hook (--snapshot-at, --break then --load-snapshot) end with the uncut
  # run's state digest, one hart and four, interpreter and JIT (snapshot/hook-split-check.sh).
  test('hook-split-rv32-selftest', sh,
    args: [files('snapshot/hook-split-check.sh'), uam_run, 'rv32-ref', rv['selftest'],
           '0x800000f8'],
    suite: 'snapshot', kwargs: std)
  test('hook-split-rv32-smptest', sh,
    args: [files('snapshot/hook-split-check.sh'), uam_run, 'rv32-ref', rv['smptest'],
           '0x80000154,hart=hart1', '--', '-o', 'cpus=4', '--quantum', '97'],
    suite: 'snapshot', kwargs: std)
  covs += [['rv32-selftest', 'rv32-ref', rv['selftest'], []]]
  fuzzes += [['rv32', 'rv32-ref', [rv['fuzztarget']], {}, []]]
  # --fuzz-uninit on the planted read of RAM nothing writes (uninit-check.sh): the last
  # argument is the physical address the target reads.
  # A crash's hart on the wire and in what the brain keeps (fuzz/who-check.py): on one hart, none.
  test('who-rv32', python,
    args: [files('fuzz/who-check.py'), uam_run, 'rv32-ref', rv['fuzztarget'], 'one'],
    suite: 'fuzz', kwargs: std)
  # Coverage by group (--cov-by) on harts of one ISA.
  test('cov-by-rv32', python,
    args: [files('fuzz/cov-by-check.py'), uam_run, 'rv32-ref', rv['smptest'], 'hart0=0,hart1=0,hart2=0',
      'smp_main', 'mem:0x80100000,max=16', '-o', 'cpus=3'],
    suite: 'fuzz', kwargs: std)
  test('uninit-rv32', sh, args: [uninit_check, uam_run, 'rv32-ref', rv['fuzztarget'], '0x80100000'],
    suite: 'fuzz', kwargs: std)
  foreach k : ['formats', 'gen', 'brain', 'fuzz-net', 'parallel', 'uninit-net', 'llm']
    lists += {k: lists[k] + [['rv32', 'rv32-ref', rv['fuzztarget']]]}
  endforeach

  # The memory oracles: the guarded heap and the return guard on planted bugs.
  test('oracles', sh, args: [files('fuzz/oracle-check.sh'), uam_test_run, rv['heaptarget']],
    suite: 'fuzz', kwargs: std)
  # --fuzz-uninit with the guarded heap: fresh allocations are filled in the filled run.
  test('uninit-heap', sh, args: [files('fuzz/uninit-heap-check.sh'), uam_test_run, rv['heaptarget']],
    suite: 'fuzz', kwargs: std)

  # Fuzz throughput: what one execution costs (a HAVOC batch, the input-to-state and trim
  # stages), in guest instructions at this host's plain JIT speed, against the figures
  # recorded for the host architecture in tests/fuzz/throughput.ref: a stage that costs
  # over 1.5 times its figure fails. -Dthroughput_ref= (empty) only reports.
  # fuzz-throughput-record rewrites the figures (on a quiet machine, after a change meant
  # to move them).
  throughput = [files('fuzz/throughput.py'), uam_run, 'rv32-ref', rv['fuzztarget']]
  # In a sanitizer build the figures only report: its costs are not the recorded host's.
  throughput_ref = sanitized ? '' : get_option('throughput_ref')
  test('fuzz-throughput', python,
    args: throughput + (throughput_ref != '' ? ['--ref', src_root / throughput_ref] : []),
    suite: 'fuzz-throughput', kwargs: alone)
  run_target('fuzz-throughput-record',
    command: [python, throughput, '--ref', src_root / 'tests/fuzz/throughput.ref', '--record',
              '--runs', '7'])

  # What a message between two emulations costs (tests/link/throughput.py): two linktest
  # guests through a hub in each mode, and over --nic udp: for comparison. A figure more
  # than twice the one recorded for this host fails. -Dlink_throughput_ref= only reports.
  link_throughput = [files('link/throughput.py'), uam_link_hub, uam_test_run, rv['linktest']]
  link_throughput_ref = sanitized ? '' : get_option('link_throughput_ref')
  test('link-throughput', python,
    args: link_throughput + (link_throughput_ref != '' ? ['--ref', src_root / link_throughput_ref] : []),
    suite: 'link-throughput', kwargs: alone)
  run_target('link-throughput-record',
    command: [python, link_throughput, '--ref', src_root / 'tests/link/throughput.ref', '--record',
              '--runs', '5'])

  run_target('net-check',
    command: [sh, files('net/net-check.sh'), uam_test_run, rv['nettest'], 'both'])
endif

view_late = ['-o', 'delay=5000']   # (viewtest: a copy is due after the change it makes)
if have_mips
  runs += [
    ['mips', 'selftest-be', uam_run, ['-b', 'mips-ref', '--stats'], fw_mips['selftest-be'], both],
    ['mips', 'selftest-el', uam_run, ['-b', 'mipsel-ref', '--stats'], fw_mips['selftest-el'], both],
    ['mips', 'smptest-be', uam_run, ['-b', 'mips-ref', '-o', 'cpus=4'], fw_mips['smptest-be'], ['interp']],
    ['mips', 'smptest-el', uam_run, ['-b', 'mipsel-ref', '-o', 'cpus=4'], fw_mips['smptest-el'], ['jit']],
    ['mips', 'smptest-el-unit', uam_run, ['-b', 'mipsel-ref', '-o', 'cpus=4', '-o', 'clock=unit'],
     fw_mips['smptest-el'], both],
  ]
  snapshots += [
    ['mips-selftest-be', uam_run, 'mips-ref', fw_mips['selftest-be'], ['777', '6000', '11800']],
    ['mips-selftest-el', uam_run, 'mipsel-ref', fw_mips['selftest-el'], ['5000']],
    ['mips-smptest-be', uam_run, 'mips-ref', fw_mips['smptest-be'],
     ['50000', '--', '-o', 'cpus=4', '--quantum', '333']],
    ['mips-smptest-be-unit', uam_run, 'mips-ref', fw_mips['smptest-be'],
     ['50000', '--', '-o', 'cpus=4', '--quantum', '333', '-o', 'clock=unit']],
  ]
  # Copiers behind the hart's own translation, a TLB software fills (view/view_test.h, uam/dma_map.h).
  runs += [
    ['mips', 'viewtest', uam_test_run, ['-b', 'mips-view-test', '--stats'], fw_mips['viewtest'], both],
    ['mips', 'viewtest-late', uam_test_run, ['-b', 'mips-view-test', '--stats'] + view_late, fw_mips['viewtest'], both],
  ]
  snapshots += [
    ['mips-viewtest', uam_test_run, 'mips-view-test', fw_mips['viewtest'], ['150000', '201234', '400001', '--'] + view_late],
  ]
  test('restore-repeat-view-mips', sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run, fw_mips['viewtest'],
    'sym:view_test', '-b', 'mips-view-test'] + view_late + ['--fuzz-input', 'mem:0x807ff000,max=4'],
    suite: ['fuzz', 'map'], kwargs: std)
  test('record-view-mips', sh, args: [files('runner/record-view.sh'), uam_test_run, 'mips-view-test', fw_mips['viewtest']],
    suite: ['runner', 'map'], kwargs: std)
  # -n N on several harts (runner/insn-limit-check.sh; the slack: a delay slot)
  test('insn-limit-mips-be', sh,
    args: [files('runner/insn-limit-check.sh'), uam_run, 'mips-ref', fw_mips['smptest-be'], '1'],
    suite: 'runner', kwargs: std)
  test('insn-limit-mips-el', sh,
    args: [files('runner/insn-limit-check.sh'), uam_run, 'mipsel-ref', fw_mips['smptest-el'], '1',
           '--quantum', '97'],
    suite: 'runner', kwargs: std)
  # the budget under the gdb stub: spent, a detach stops the run there (one hart and four)
  test('gdb-limit-mips', python,
    args: [files('gdb/gdb-limit-check.py'), uam_run, 'mips-ref', fw_mips['smptest-be'], '1'],
    suite: 'gdb', kwargs: std)
  covs += [
    ['mips-selftest-be', 'mips-ref', fw_mips['selftest-be'], []],
    ['mips-selftest-el', 'mipsel-ref', fw_mips['selftest-el'], []],
  ]
  fuzzes += [
    ['mips', 'mips-ref', [fw_mips['fuzztarget-be'], fw_mips['fuzztarget-be.bin']], {}, []],
    ['mipsel', 'mipsel-ref', [fw_mips['fuzztarget-el']], {}, []],
  ]
  test('uninit-mips', sh, args: [uninit_check, uam_run, 'mips-ref', fw_mips['fuzztarget-be'], '0x800000'],
    suite: 'fuzz', kwargs: std)
  test('uninit-mipsel', sh, args: [uninit_check, uam_run, 'mipsel-ref', fw_mips['fuzztarget-el'], '0x800000'],
    suite: 'fuzz', kwargs: std)
  foreach k : ['formats', 'gen', 'brain', 'fuzz-net', 'llm']
    lists += {k: lists[k] + [['mips', 'mips-ref', fw_mips['fuzztarget-be']]]}
  endforeach
  foreach k : ['formats', 'gen', 'fuzz-net']
    lists += {k: lists[k] + [['mipsel', 'mipsel-ref', fw_mips['fuzztarget-el']]]}
  endforeach
endif

if have_arm
  runs += [
    ['arm', 'selftest-arm', uam_run, ['-b', 'arm-ref', '--stats'], fw_arm['selftest-arm'], both],
    ['arm', 'selftest-thumb', uam_run, ['-b', 'arm-ref', '--stats'], fw_arm['selftest-thumb'], both],
    ['arm', 'selftest-arm-be', uam_run, ['-b', 'armeb-ref', '--stats'], fw_arm['selftest-arm-be'], both],
    ['arm', 'selftest-thumb-be', uam_run, ['-b', 'armeb-ref', '--stats'], fw_arm['selftest-thumb-be'], both],
    ['arm', 'smptest-arm', uam_run, ['-b', 'arm-ref', '-o', 'cpus=4'], fw_arm['smptest-arm'], ['interp']],
    ['arm', 'smptest-arm-unit', uam_run, ['-b', 'arm-ref', '-o', 'cpus=4', '-o', 'clock=unit'],
     fw_arm['smptest-arm'], both],
    ['arm', 'smptest-thumb-be', uam_run, ['-b', 'armeb-ref', '-o', 'cpus=4'], fw_arm['smptest-thumb-be'], ['jit']],
  ]
  snapshots += [
    ['arm-selftest-arm', uam_run, 'arm-ref', fw_arm['selftest-arm'], ['900', '30000', '52000']],
    ['arm-selftest-thumb', uam_run, 'arm-ref', fw_arm['selftest-thumb'], ['4321', '40000', '61000']],
    ['arm-selftest-thumb-be', uam_run, 'armeb-ref', fw_arm['selftest-thumb-be'], ['2500', '52000', '66000']],
    ['arm-smptest-thumb-be', uam_run, 'armeb-ref', fw_arm['smptest-thumb-be'],
     ['40000', '--', '-o', 'cpus=4', '--quantum', '211']],
    ['arm-smptest-thumb-be-unit', uam_run, 'armeb-ref', fw_arm['smptest-thumb-be'],
     ['40000', '--', '-o', 'cpus=4', '--quantum', '211', '-o', 'clock=unit']],
  ]
  # Copiers behind the hart's own translation, tables it walks (view/view_test.h, uam/dma_map.h).
  runs += [
    ['arm', 'viewtest', uam_test_run, ['-b', 'arm-view-test', '--stats'], fw_arm['viewtest'], both],
    ['arm', 'viewtest-late', uam_test_run, ['-b', 'arm-view-test', '--stats'] + view_late, fw_arm['viewtest'], both],
  ]
  snapshots += [
    ['arm-viewtest', uam_test_run, 'arm-view-test', fw_arm['viewtest'], ['150000', '201234', '400001', '--'] + view_late],
  ]
  test('restore-repeat-view-arm', sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run, fw_arm['viewtest'],
    'sym:view_test', '-b', 'arm-view-test'] + view_late + ['--fuzz-input', 'mem:0x7ff000,max=4'],
    suite: ['fuzz', 'map'], kwargs: std)
  test('record-view-arm', sh, args: [files('runner/record-view.sh'), uam_test_run, 'arm-view-test', fw_arm['viewtest']],
    suite: ['runner', 'map'], kwargs: std)
  # -n N on several harts (runner/insn-limit-check.sh; Thumb's slack: the rest of an IT block)
  test('insn-limit-thumb-be', sh,
    args: [files('runner/insn-limit-check.sh'), uam_run, 'armeb-ref', fw_arm['smptest-thumb-be'],
           '4'],
    suite: 'runner', kwargs: std)
  test('insn-limit-arm', sh,
    args: [files('runner/insn-limit-check.sh'), uam_run, 'arm-ref', fw_arm['smptest-arm'], '0',
           '--quantum', '211'],
    suite: 'runner', kwargs: std)
  covs += [
    ['arm-selftest-arm', 'arm-ref', fw_arm['selftest-arm'], []],
    ['arm-selftest-thumb', 'arm-ref', fw_arm['selftest-thumb'], []],
    ['arm-selftest-arm-be', 'armeb-ref', fw_arm['selftest-arm-be'], []],
  ]
  fuzzes += [
    ['arm', 'arm-ref', [fw_arm['fuzztarget'], fw_arm['fuzztarget.bin']], {}, []],
    ['armeb', 'armeb-ref', [fw_arm['fuzztarget-be'], fw_arm['fuzztarget-be.bin']], {}, []],
  ]
  test('uninit-arm', sh, args: [uninit_check, uam_run, 'arm-ref', fw_arm['fuzztarget'], '0x800000'],
    suite: 'fuzz', kwargs: std)
  test('uninit-armeb', sh, args: [uninit_check, uam_run, 'armeb-ref', fw_arm['fuzztarget-be'], '0x800000'],
    suite: 'fuzz', kwargs: std)
  foreach k : ['formats', 'gen', 'brain', 'fuzz-net', 'llm']
    lists += {k: lists[k] + [['arm', 'arm-ref', fw_arm['fuzztarget']]]}
  endforeach
  foreach k : ['formats', 'gen', 'fuzz-net']
    lists += {k: lists[k] + [['armeb', 'armeb-ref', fw_arm['fuzztarget-be']]]}
  endforeach
endif

# The monitor needs no toolchain: its test writes its own few bytes of x86 code.
test('monitor', python, args: [files('monitor/monitor-check.py'), uam_run, uam_mon, uam_test_run],
  suite: 'monitor', kwargs: std)

# Flat images entered in real mode at 0. The self-test and the AMD SMM test raise SMIs
# through the 0xB2 port, and the BIOS boot needs storage, VGA and a printer: x86_64-test
# (tests/boards/).
if have_x86
  x86_test = ['-b', 'x86_64-test'] + raw0
  x86_ref = ['-b', 'x86_64-ref'] + raw0
  runs += [
    ['x86', 'selftest', uam_test_run, x86_test + ['--stats'], fw_x86['selftest'], both],
    ['x86', 'legacy', uam_run, x86_ref, fw_x86['legacy'], both],
    ['x86', 'smm-amd', uam_test_run, ['-b', 'x86_64-test', '-o', 'smm-map=amd64'] + raw0, fw_x86['smm-amd'], both],
    ['x86', 'selftest-smm-confine', uam_test_run,
     ['-b', 'x86_64-test', '-o', 'smm-confine=1', '-o', 'smm-code-chk=1'] + raw0 + ['--stats'],
     fw_x86['selftest'], ['jit']],
    ['x86', 'smm-amd-confine', uam_test_run,
     ['-b', 'x86_64-test', '-o', 'smm-map=amd64', '-o', 'smm-confine=1'] + raw0, fw_x86['smm-amd'], ['interp']],
    ['x86', 'smp', uam_run, ['-b', 'x86_64-ref', '-o', 'cpus=4'] + raw0, fw_x86['smp'], both],
    ['x86', 'smp-unit', uam_run, ['-b', 'x86_64-ref', '-o', 'cpus=4', '-o', 'clock=unit'] + raw0,
     fw_x86['smp'], both],
  ]
  test('bios', python, args: [files('firmware-x86/bios-check.py'), uam_test_run, fw_x86['biosrom']],
    suite: 'x86', kwargs: std)
  # a guest that writes its disk (runner/store-run.py): the image file unchanged by default,
  # written with -o KEY-mode=rw; recorded and replayed, and what is refused.
  test('store-run', python,
    args: [files('runner/store-run.py'), uam_test_run, fw_x86['biosrom']],
    suite: ['x86', 'runner'], kwargs: std)
  # floppies changed under a guest (runner/floppy-run.py), by the run and from outside it: split
  # by snapshots, recorded, replayed.
  test('floppy-run', python,
    args: [files('runner/floppy-run.py'), uam_test_run, fw_x86['biosrom'], fw_x86['floppy']],
    suite: ['x86', 'runner', 'disk'], kwargs: std)
  snapshots += [
    ['x86-selftest', uam_test_run, 'x86_64-test', fw_x86['selftest'], ['1000', '5000', '15000', '--'] + raw0],
    ['x86-legacy', uam_run, 'x86_64-ref', fw_x86['legacy'], ['300', '700', '900', '--'] + raw0],
    ['x86-smm-amd', uam_test_run, 'x86_64-test', fw_x86['smm-amd'],
     ['200', '370', '420', '2000', '14000', '--', '-o', 'smm-map=amd64'] + raw0],
    ['x86-smp', uam_run, 'x86_64-ref', fw_x86['smp'],
     ['1', '5000', '20001', '40000', '--', '-o', 'cpus=4', '--quantum', '1000'] + raw0],
    ['x86-smp-unit', uam_run, 'x86_64-ref', fw_x86['smp'],
     ['1', '5000', '20001', '40000', '--', '-o', 'cpus=4', '--quantum', '1000', '-o', 'clock=unit']
     + raw0],
  ]
  # The gdb stub over the remote protocol, on a four-processor machine.
  test('gdb-stub', python,
    args: [files('gdb/gdb-check.py'), uam_run, fw_x86['smp'], fw_x86_lst['smp']],
    suite: 'gdb', kwargs: std)
  # uam-run's debugging options (--log-pc, --dump-mem, --trace-after, traces with --jit)
  test('runner-options', sh, args: [files('runner/runner-check.sh'), uam_test_run, fw_x86['selftest']],
    suite: 'runner', kwargs: std)
  # Fuzz iterations that turn x2APIC mode on, each restored to before the APIC's register
  # page is first written: every input ends as the first (tests/fuzz/restore-repeat.sh).
  test('restore-repeat-x86', sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run,
    fw_x86['selftest'], 'lst:' + fw_x86_lst['selftest'].full_path() + ':dword [rdi + 0x310], 0',
    '-b', 'x86_64-test', '--fuzz-input', 'mem:0x70000,max=4'] + raw0,
    depends: fw_x86_lst['selftest'], suite: 'fuzz', kwargs: std)
endif

# Links between processes: a hub and emulations that talk through it.
if have_rv
  test('link-processes', sh,
    args: [files('link/link-check.sh'), uam_link_hub, uam_run, uam_test_run, fw_rv['linktest'],
           fw_rv['fuzztarget']],
    suite: 'link', kwargs: std)
  # What the exact exchanges of two processes show (--trace link, consoles, the runner's
  # last line, -d) against tests/link/hub-trace.ref: what a board of several
  # machines in one process must equal (REDESIGN 21.11). link-hub-trace-record rewrites it.
  hub_trace = [files('link/hub-trace.sh'), uam_link_hub, uam_test_run, fw_rv['linktest']]
  test('link-hub-trace', sh, args: hub_trace + [files('link/hub-trace.ref')], suite: 'link',
    kwargs: std)
  run_target('link-hub-trace-record',
    command: [sh, hub_trace, '--record', src_root / 'tests/link/hub-trace.ref'])
  # The same two machines as one process, a board of several machines (pair-test) under
  # uam-run: each machine's record equals two processes' on the exact hub (REDESIGN 21.11).
  test('world-hub', sh,
    args: [files('world/world-hub.sh'), uam_test_run, fw_rv['linktest'],
           files('link/hub-trace.ref')],
    suite: 'world', kwargs: std)
endif

# uam-run on a board of several machines (tests/world/world-run.sh): pair-test and
# rv32-mips-pair-test (with a MIPS toolchain) with their firmware, names, refusals, the
# first stop, world snapshots, repeated runs.
if have_rv
  test('world-run', sh,
    args: [files('world/world-run.sh'), uam_test_run, fw_rv['pairtest-a'], fw_rv['pairtest-b'],
           have_mips ? fw_mips['pairtest'] : '-'],
    suite: 'world', kwargs: std)
  # uam-run --threads (tests/world/world-threads.sh, REDESIGN 22.9, step 9's T5): the
  # threaded runner prints the turn runner's lines, exit status, digests and snapshot (but
  # for the order of two machines' lines), on pair-test, rv32-mips-pair-test and two thread
  # groups exchanging frames (linktest.elf); a scripted input file (kbdtest.elf); the first stop and the machines
  # ahead of it;
  # --stats' threads lines; the refusals.
  test('world-threads', sh,
    args: [files('world/world-threads.sh'), uam_test_run, fw_rv['pairtest-a'],
           fw_rv['pairtest-b'], have_mips ? fw_mips['pairtest'] : '-', fw_rv['linktest'],
           fw_rv['kbdtest']],
    suite: 'world', kwargs: std)
  # Host input on a board of several machines (tests/world/world-input.sh): scripted
  # consoles stay deterministic, a pipe-fed console reaches its machine and wakes it.
  test('world-input', sh,
    args: [files('world/world-input.sh'), uam_test_run, fw_rv['echotest'],
           fw_rv['consoletest']],
    suite: 'world', kwargs: std)
  # uam-run --record and --replay end to end (runner/record-run.sh, REDESIGN 23.8, 23.13): a
  # piped console recorded, replayed with the same output and digest; a script named, not
  # recorded; two harts, a board of two machines (replayed on threads too), a replay cut (at
  # a time bound, at a --break) and replayed on from its snapshot, SIGINT while recording;
  # harts in rounds on cycle clocks (smptest): SIGINT while recording, replays cut at time
  # bounds; the refusals.
  # a fuzz run of one machine refuses live input (fuzz/fuzz-live.sh): consoles on stdio or
  # a pty and a --nic to a host socket refused, scripted and output-only ones taken, the
  # default console output only (stdin not read), --fuzz-snapshot refusing it too.
  test('fuzz-live', sh,
    args: [files('fuzz/fuzz-live.sh'), uam_test_run, fw_rv['fuzztarget']],
    suite: 'fuzz', kwargs: std)
  test('record-run', sh,
    args: [files('runner/record-run.sh'), uam_test_run, fw_rv['echotest'],
           fw_rv['consoletest'], fw_rv['smptest']],
    suite: 'runner', kwargs: std)
  # the same where messages arrive on a port (runner/record-link.sh): two machines on the
  # world's own bus (replayed on threads too), --link ports of hubs that keep no time, loose
  # and exact time, replayed with no hub, a hub killed in the middle, a host socket.
  test('record-link', sh,
    args: [files('runner/record-link.sh'), uam_test_run, fw_rv['linktest'], uam_link_hub],
    suite: 'runner', kwargs: std)
  # a recorded console entry on the tick a message is delivered (runner/record-tick.py).
  test('record-tick', python,
    args: [files('runner/record-tick.py'), uam_test_run, fw_rv['linktest'], fw_rv['echotest']],
    suite: 'runner', kwargs: std)
  # uam-run --input end to end (runner/input-run.sh, REDESIGN 23.9, stage B5): rv32-test -o
  # kbd=1 and a guest printing what its 8042 gives (firmware/kbdtest.c), interpreter and JIT;
  # a recording naming the script and its replay; runs cut by snapshots; the refusals.
  test('input-run', sh,
    args: [files('runner/input-run.sh'), uam_test_run, fw_rv['kbdtest']],
    suite: 'runner', kwargs: std)
  # The tools that write, end to end (runner/record-tools.py, REDESIGN 23.13): gdb's and the
  # monitor's writes refused while recording, ending a replay as diverged (exit 133).
  test('record-tools', python,
    args: [files('runner/record-tools.py'), uam_test_run, uam_mon, fw_rv['echotest'],
           fw_rv['kbdtest']],
    suite: 'runner', kwargs: std)
  # One monitor over pair-test (tests/world/world-monitor-check.py): machine parts, all-stop
  # at a breakpoint, step, a world snapshot saved and loaded from the monitor, stops while
  # a machine waits and while every machine waits for host input.
  test('world-monitor', python,
    args: [files('world/world-monitor-check.py'), uam_test_run, fw_rv['pairtest-a'],
           fw_rv['pairtest-b'], fw_rv['echotest'], fw_rv['consoletest']],
    suite: 'world', kwargs: std)
  # The fuzz harness on pair-test (unit/test_world_fuzz.c, REDESIGN 21.8): the planted
  # verdicts with a live machine beside the one under test, the peer's own verdict, the same
  # verdict and coverage for an input whatever ran before it on either backend, partial
  # restores against the begin snapshot's digest, coverage of the target alone, refusals.
  test('world-fuzz', executable('test_world_fuzz', 'unit/test_world_fuzz.c',
      'boards/test_boards.c', 'boards/heap_hooks.c', 'boards/tone.c', 'boards/card.c', 'boards/i2c_dev.c', 'boards/spi_dev.c', 'boards/disk.c', dependencies: core_dep),
    args: [fw_rv['fuzzpair-a'], fw_rv['fuzzpair-b']], suite: 'world', kwargs: std)
  # ... and uam-run's (tests/world/world-fuzz.sh): replays, --fuzz-snapshot, a campaign of
  # the brain that must find the bug the two machines reach together, refusals, a board of one.
  test('world-fuzz-run', sh,
    args: [files('world/world-fuzz.sh'), uam_test_run, fw_rv['fuzzpair-a'], fw_rv['fuzzpair-b'],
           fw_rv['fuzztarget']],
    suite: 'world', kwargs: std)
  # The route events: by uam-run (tests/fuzz/events-check.sh; REDESIGN 26.6, stage S9): replays,
  # a begin snapshot, a board of two, a campaign of the brain, refusals.
  test('fuzz-events-run', sh,
    args: [files('fuzz/events-check.sh'), uam_test_run, fw_rv['eventtest'], fw_rv['fuzzpair-b']],
    suite: 'fuzz', kwargs: std)
  # A gdb stub per machine (tests/world/world-gdb-check.py): pair-test and, with a MIPS
  # toolchain, rv32-mips-pair-test.
  test('world-gdb', python,
    args: [files('world/world-gdb-check.py'), uam_test_run, fw_rv['pairtest-a'],
           fw_rv['pairtest-b'], have_mips ? fw_mips['pairtest'] : '-'],
    suite: 'world', kwargs: std)
endif

# Which hart a stop is of: the closing line and a replay's verdict (stop-hart.sh)
test('stop-hart', sh, args: [files('runner/stop-hart.sh'), uam_run], suite: 'runner', kwargs: std)
test('stop-tools', python, args: [files('runner/stop-tools.py'), uam_run], suite: ['runner', 'gdb', 'monitor'], kwargs: std)

# ... and its traces (--trace exc/blocks/mmio/sysreg/irq/console/dma, --history,
# --trace-file, --log-stamp, --unknown-mmio stop, with --fuzz-replay)
if have_rv
  test('runner-traces', sh,
    args: [files('runner/trace-check.sh'), uam_run, fw_rv['selftest'], fw_rv['smptest'],
           fw_rv['fuzztarget'], uam_test_run, fw_rv['nettest']],
    suite: 'runner', kwargs: std)
  # ... and its --on rules (set, log, if, stop, count and snapshots, --on-file, with fuzzing)
  test('runner-rules', sh,
    args: [files('runner/rules-check.sh'), uam_run, fw_rv['selftest'], fw_rv['fuzztarget']],
    suite: 'runner', kwargs: std)
endif

if have_ppc
  booke = ['-o', 'model=booke']
  vec = ['-o', 'altivec=1']
  runs += [
    ['ppc', 'vectest', uam_run, ['-b', 'ppc-ref'] + vec + ['--stats'], fw_ppc['vectest'], both],
    ['ppc', 'selftest', uam_run, ['-b', 'ppc-ref', '--stats'], fw_ppc['selftest'], both],
    ['ppc', 'smptest', uam_run, ['-b', 'ppc-ref', '-o', 'cpus=4'], fw_ppc['smptest'], both],
    ['ppc', 'smptest-unit', uam_run, ['-b', 'ppc-ref', '-o', 'cpus=4', '-o', 'clock=unit'],
     fw_ppc['smptest'], both],
    ['ppc', 'selftest-booke', uam_run, ['-b', 'ppc-ref'] + booke + ['--stats'], fw_ppc['selftest-booke'], both],
  ]
  snapshots += [
    ['ppc-selftest', uam_run, 'ppc-ref', fw_ppc['selftest'], ['777', '7300', '21000', '39800', '40400', '41000']],
    ['ppc-smptest', uam_run, 'ppc-ref', fw_ppc['smptest'],
     ['50000', '120001', '--', '-o', 'cpus=4', '--quantum', '97']],
    ['ppc-smptest-unit', uam_run, 'ppc-ref', fw_ppc['smptest'],
     ['50000', '120001', '--', '-o', 'cpus=4', '--quantum', '97', '-o', 'clock=unit']],
    ['ppc-selftest-booke', uam_run, 'ppc-ref', fw_ppc['selftest-booke'],
     ['1', '8000', '8400', '9500', '11900', '13000', '14850', '--'] + booke],
    ['ppc-vectest', uam_run, 'ppc-ref', fw_ppc['vectest'], ['900', '60000', '150000', '195000', '500000', '832000', '880000', '930000', '970000', '1000000', '1060000', '1104000', '--'] + vec],
  ]
  # -n N on several harts (runner/insn-limit-check.sh)
  test('insn-limit-ppc', sh,
    args: [files('runner/insn-limit-check.sh'), uam_run, 'ppc-ref', fw_ppc['smptest'], '0'],
    suite: 'runner', kwargs: std)
  covs += [
    ['ppc-selftest', 'ppc-ref', fw_ppc['selftest'], []],
    ['ppc-selftest-booke', 'ppc-ref', fw_ppc['selftest-booke'], ['--'] + booke],
    ['ppc-vectest', 'ppc-ref', fw_ppc['vectest'], ['--'] + vec],
  ]
  fuzzes += [['ppc', 'ppc-ref', [fw_ppc['fuzztarget'], fw_ppc['fuzztarget.bin']], {}, []]]
  test('uninit-ppc', sh, args: [uninit_check, uam_run, 'ppc-ref', fw_ppc['fuzztarget'], '0x800000'],
    suite: 'fuzz', kwargs: std)
  # Book E fuzz iterations from main to the test finisher, its timers running (FIT, the
  # watchdog, the decrementer): every input ends as the first (tests/fuzz/restore-repeat.sh).
  test('restore-repeat-booke', sh, args: [files('fuzz/restore-repeat.sh'), uam_run,
    fw_ppc['selftest-booke'], 'sym:main', '-b', 'ppc-ref'] + booke
    + ['--fuzz-crash-exc', 'none', '--fuzz-input', 'mem:0x00ff0000,max=4'], suite: 'fuzz', kwargs: std)
  foreach k : ['formats', 'gen', 'brain', 'fuzz-net', 'llm']
    lists += {k: lists[k] + [['ppc', 'ppc-ref', fw_ppc['fuzztarget']]]}
  endforeach
endif

if have_ppc64
  runs += [
    ['ppc64', 'selftest', uam_run, ['-b', 'ppc64-ref', '--stats'], fw_ppc64['selftest'], both],
    ['ppc64', 'mmutest', uam_run, ['-b', 'ppc64-ref', '--stats'], fw_ppc64['mmutest'], both],
    ['ppc64', 'smptest', uam_run, ['-b', 'ppc64-ref', '-o', 'cpus=4'], fw_ppc64['smptest'], both],
    ['ppc64', 'smptest-mmu', uam_run, ['-b', 'ppc64-ref', '-o', 'cpus=4'], fw_ppc64['smptest-mmu'], both],
    ['ppc64', 'smptest-unit', uam_run, ['-b', 'ppc64-ref', '-o', 'cpus=4', '-o', 'clock=unit'],
     fw_ppc64['smptest'], both],
    ['ppc64', 'vectest', uam_run, ['-b', 'ppc64-ref'] + vec + ['--stats'], fw_ppc64['vectest'], both],
  ]
  snapshots += [
    ['ppc64-selftest', uam_run, 'ppc64-ref', fw_ppc64['selftest'],
     ['1', '777', '60000', '190000', '199500', '200000', '201100', '201500', '202500',
      '203500', '211500']],
    ['ppc64-mmutest', uam_run, 'ppc64-ref', fw_ppc64['mmutest'],
     ['100000', '135000', '141000', '150000', '165000', '180000', '200000', '300000', '450000', '600000']],
    ['ppc64-smptest', uam_run, 'ppc64-ref', fw_ppc64['smptest'],
     ['50000', '120001', '--', '-o', 'cpus=4', '--quantum', '97']],
    ['ppc64-smptest-mmu', uam_run, 'ppc64-ref', fw_ppc64['smptest-mmu'],
     ['300000', '370001', '430000', '--', '-o', 'cpus=4', '--quantum', '97']],
    ['ppc64-smptest-unit', uam_run, 'ppc64-ref', fw_ppc64['smptest'],
     ['50000', '120001', '--', '-o', 'cpus=4', '--quantum', '97', '-o', 'clock=unit']],
    ['ppc64-vectest', uam_run, 'ppc64-ref', fw_ppc64['vectest'],
     ['900', '60000', '150000', '195000', '500000', '832000', '880000', '930000', '970000', '1000000',
      '1060000', '1130000', '--'] + vec],
  ]
  # gdb itself on the board (skipped without a gdb that knows 64-bit PowerPC).
  test('gdb-ppc64', python,
    args: [files('gdb/ppc64-gdb-check.py'), uam_run, fw_ppc64['selftest'], fw_ppc64['vectest']],
    suite: 'gdb', kwargs: std)
  test('insn-limit-ppc64', sh,
    args: [files('runner/insn-limit-check.sh'), uam_run, 'ppc64-ref', fw_ppc64['smptest'], '0'],
    suite: 'runner', kwargs: std)
  covs += [
    ['ppc64-selftest', 'ppc64-ref', fw_ppc64['selftest'], []],
    ['ppc64-mmutest', 'ppc64-ref', fw_ppc64['mmutest'], []],
    ['ppc64-vectest', 'ppc64-ref', fw_ppc64['vectest'], ['--'] + vec],
  ]
  # The fuzz target below 4 GiB and above, where pcs need more than 32 bits.
  fuzzes += [
    ['ppc64', 'ppc64-ref', [fw_ppc64['fuzztarget'], fw_ppc64['fuzztarget.bin']], {}, []],
    ['ppc64-high', 'ppc64-ref', [fw_ppc64['fuzztarget-high']], {}, []],
  ]
  test('uninit-ppc64', sh, args: [uninit_check, uam_run, 'ppc64-ref', fw_ppc64['fuzztarget-high'], '0x800000'],
    suite: 'fuzz', kwargs: std)
  foreach k : ['formats', 'brain', 'fuzz-net', 'llm']
    lists += {k: lists[k] + [['ppc64', 'ppc64-ref', fw_ppc64['fuzztarget-high']]]}
  endforeach
  # rizin's lists only: Ghidra ends _start's flow at its rfid, where rizin reads on.
  test('gen-ppc64', sh, args: [files('fuzz/gen-check.sh'), uam_run, 'ppc64-ref', fw_ppc64['fuzztarget-high']],
    env: {'GHIDRA_HEADLESS': ''}, suite: 'fuzz-lists', kwargs: std)
endif

# PIC32: the self-test as MIPS32 on the mz model (TLB, shadow sets, the external interrupt
# controller, the FPU with FR = 1 and FR = 0, the DSP ASE), as MIPS16e on mx, as microMIPS
# on mm and on mz reset into microMIPS; the MIPS16e, microMIPS and DSP decoders against
# binutils.
if have_pic32
  mips_inc = include_directories('../isa/mips32')   # the decoders' oracle harnesses see the module's internal header
  foreach d : ['mips16', 'umips', 'dsp']
    dec = executable(d + '-dec', 'isa-mips/' + d + '-dec.c',
      include_directories: mips_inc, dependencies: core_dep)
    test(d + '-decoder', python,
      args: ['-I', files('isa-mips/' + d + '-check.py'), dec, meson.current_build_dir()],
      env: {'CROSS': get_option('mipsel_cross')},
      suite: 'pic32', kwargs: std)
  endforeach
  # image: its board options
  pic32_images = {
    'selftest-mz': ['-o', 'model=mz'],
    'selftest-mz-fr0': ['-o', 'model=mz'],
    'selftest-mx': ['-o', 'model=mx'],
    'selftest-mm': ['-o', 'model=mm'],
    'selftest-mz-um': ['-o', 'model=mz', '-o', 'bootisa=micromips'],
  }
  # image: its snapshot splits
  pic32_splits = {
    'selftest-mz': ['777', '50000', '120000', '180000'],
    'selftest-mz-fr0': ['777', '120000', '200000', '230000'],
    'selftest-mx': ['777', '9000', '18000', '27000'],
    'selftest-mm': ['777', '9000', '18000', '27000'],
    'selftest-mz-um': ['777', '9000', '18000', '27000'],
  }
  foreach name, opts : pic32_images
    runs += [['pic32', name, uam_run, ['-b', 'pic32-ref'] + opts + ['--stats'], fw_pic32[name], both]]
    snapshots += [['pic32-' + name, uam_run, 'pic32-ref', fw_pic32[name], pic32_splits[name] + ['--'] + opts]]
    covs += [['pic32-' + name, 'pic32-ref', fw_pic32[name], ['--'] + opts]]
  endforeach
  fuzzes += [
    ['pic32-mz', 'pic32-ref', [fw_pic32['fuzztarget-mz']], {}, []],
    ['pic32-mx', 'pic32-ref', [fw_pic32['fuzztarget-mx']], {}, []],
  ]
endif

# The 8-bit AVR self-test on every core family the board models.
if have_avr
  foreach m : avr_models
    image = fw_avr['selftest-' + m]
    runs += [['avr', 'selftest-' + m, uam_run, ['-b', 'avr-ref', '-o', 'model=' + m, '--stats'], image, both]]
    covs += [['avr-selftest-' + m, 'avr-ref', image, ['--', '-o', 'model=' + m]]]
  endforeach
  snapshots += [
    ['avr-selftest-eplus', uam_run, 'avr-ref', fw_avr['selftest-eplus'], ['1', '5000', '100000', '200000', '280000']],
    ['avr-selftest-xm', uam_run, 'avr-ref', fw_avr['selftest-xm'], ['777', '150000', '260000', '--', '-o', 'model=xm']],
    ['avr-selftest-rc', uam_run, 'avr-ref', fw_avr['selftest-rc'], ['300', '7000', '14000', '--', '-o', 'model=rc']],
  ]
  # On a cycle clock (REDESIGN 19.12): the instruction timing measured with the timer, and
  # the self-test with its timer counting clocks.
  cycle = ['-o', 'clock=cycle']
  foreach m : avr_models
    runs += [['avr', 'selftest-cycles-' + m, uam_run, ['-b', 'avr-ref', '-o', 'model=' + m, '--stats'] + cycle,
              fw_avr['selftest-cycles-' + m], both]]
    runs += [['avr', 'selftest-' + m + '-cycle', uam_run, ['-b', 'avr-ref', '-o', 'model=' + m, '--stats'] + cycle,
              fw_avr['selftest-' + m], both]]
    snapshots += [['avr-selftest-cycles-' + m, uam_run, 'avr-ref', fw_avr['selftest-cycles-' + m],
                   ['1', '500', '1000', '2000', '2600', '3000', '3300', '--', '-o', 'model=' + m] + cycle]]
  endforeach
  fuzzes += [['avr', 'avr-ref', [fw_avr['fuzztarget']], no_traps, []]]
endif

if have_avr32
  model_b = ['-o', 'model=b']
  runs += [
    ['avr32', 'selftest-a', uam_run, ['-b', 'avr32-ref', '--stats'], fw_avr32['selftest-a'], both],
    ['avr32', 'selftest-b', uam_run, ['-b', 'avr32-ref'] + model_b + ['--stats'], fw_avr32['selftest-b'], both],
  ]
  snapshots += [
    ['avr32-selftest-a', uam_run, 'avr32-ref', fw_avr32['selftest-a'],
     ['777', '164500', '165000', '165300', '165600', '165900']],
    ['avr32-selftest-b', uam_run, 'avr32-ref', fw_avr32['selftest-b'],
     ['777', '189000', '189500', '190000', '190300', '190600', '--'] + model_b],
  ]
  covs += [
    ['avr32-selftest-a', 'avr32-ref', fw_avr32['selftest-a'], []],
    ['avr32-selftest-b', 'avr32-ref', fw_avr32['selftest-b'], ['--'] + model_b],
  ]
  fuzzes += [['avr32', 'avr32-ref', [fw_avr32['fuzztarget-a']], {}, []]]
endif

# The 8-bit PIC self-test on every core family the board models, and the extended
# instruction set.
if have_pic
  foreach m : pic_models
    image = fw_pic['selftest-' + m]
    runs += [['pic', 'selftest-' + m, uam_run, ['-b', 'pic-ref', '-o', 'model=' + m, '--stats'], image, both]]
    covs += [['pic-selftest-' + m, 'pic-ref', image, ['--', '-o', 'model=' + m]]]
  endforeach
  runs += [['pic', 'selftest-xinst', uam_run, ['-b', 'pic-ref', '-o', 'xinst=1', '--stats'], fw_pic['selftest-xinst'], both]]
  covs += [['pic-selftest-xinst', 'pic-ref', fw_pic['selftest-xinst'], ['--', '-o', 'xinst=1']]]
  # --map names the enhanced core's common-RAM mirrors as the board built them
  # (runner/map-names-check.sh).
  test('pic-map-names', sh,
    args: [files('runner/map-names-check.sh'), uam_run, fw_pic['selftest-enhanced']],
    suite: 'pic', kwargs: std)
  snapshots += [
    ['pic-selftest-pic18', uam_run, 'pic-ref', fw_pic['selftest-pic18'], ['1', '5000', '12000', '18000', '19000', '19300']],
    ['pic-selftest-enhanced', uam_run, 'pic-ref', fw_pic['selftest-enhanced'],
     ['777', '16500', '16800', '16950', '--', '-o', 'model=enhanced']],
    ['pic-selftest-mid', uam_run, 'pic-ref', fw_pic['selftest-mid'], ['300', '5200', '5300', '--', '-o', 'model=mid']],
    ['pic-selftest-baseline', uam_run, 'pic-ref', fw_pic['selftest-baseline'], ['300', '1300', '--', '-o', 'model=baseline']],
  ]
  # On a cycle clock (REDESIGN 19.12): the instruction timing measured with the timer, and
  # the self-test with its timer counting instruction cycles.
  cycle = ['-o', 'clock=cycle']
  foreach m : pic_models
    runs += [['pic', 'selftest-' + m + '-cycle', uam_run, ['-b', 'pic-ref', '-o', 'model=' + m, '--stats'] + cycle,
              fw_pic['selftest-' + m], both]]
  endforeach
  foreach m : ['mid', 'enhanced', 'pic18']
    runs += [['pic', 'selftest-cycles-' + m, uam_run, ['-b', 'pic-ref', '-o', 'model=' + m, '--stats'] + cycle,
              fw_pic['selftest-cycles-' + m], both]]
    snapshots += [['pic-selftest-cycles-' + m, uam_run, 'pic-ref', fw_pic['selftest-cycles-' + m],
                   ['1', '60', '120', '200', '300', '400', '--', '-o', 'model=' + m] + cycle]]
  endforeach
  fuzzes += [['pic', 'pic-ref', [fw_pic['fuzztarget']], no_traps + {'FUZZ_CHECK_NO_MAGIC': '1'}, []]]
endif

# The 8051 self-test on every core the board models.
if have_mcs51
  foreach m : mcs51_models
    image = fw_mcs51['selftest-' + m]
    runs += [['mcs51', 'selftest-' + m, uam_run, ['-b', 'mcs51-ref', '-o', 'model=' + m, '--stats'], image, both]]
    covs += [['mcs51-selftest-' + m, 'mcs51-ref', image, ['--', '-o', 'model=' + m]]]
  endforeach
  snapshots += [
    ['mcs51-selftest-8052', uam_run, 'mcs51-ref', fw_mcs51['selftest-8052'],
     ['1', '5000', '263500', '264700', '264900', '265000', '265100', '265400']],
    ['mcs51-selftest-cip51', uam_run, 'mcs51-ref', fw_mcs51['selftest-cip51'],
     ['777', '265100', '265400', '--', '-o', 'model=cip51']],
  ]
  # On a cycle clock (REDESIGN 19.12): the instruction timing measured with Timer 0, and
  # the self-test with its timers counting machine cycles.
  cycle = ['-o', 'clock=cycle']
  foreach m : ['8051', '8052']
    runs += [['mcs51', 'selftest-cycles-' + m, uam_run, ['-b', 'mcs51-ref', '-o', 'model=' + m, '--stats'] + cycle,
              fw_mcs51['selftest-cycles'], both]]
    runs += [['mcs51', 'selftest-' + m + '-cycle', uam_run, ['-b', 'mcs51-ref', '-o', 'model=' + m, '--stats'] + cycle,
              fw_mcs51['selftest-' + m], both]]
    snapshots += [['mcs51-selftest-cycles-' + m, uam_run, 'mcs51-ref', fw_mcs51['selftest-cycles'],
                   ['1', '300', '420', '470', '900', '1600', '1910', '--', '-o', 'model=' + m] + cycle]]
  endforeach
  # The CIP-51's timing, its taken branches included, measured with Timer 0, and its
  # self-test with the timers counting twelfths of the system clock.
  runs += [['mcs51', 'selftest-cycles-cip51', uam_run, ['-b', 'mcs51-ref', '-o', 'model=cip51', '--stats'] + cycle,
            fw_mcs51['selftest-cycles-cip51'], both]]
  runs += [['mcs51', 'selftest-cip51-cycle', uam_run, ['-b', 'mcs51-ref', '-o', 'model=cip51', '--stats'] + cycle,
            fw_mcs51['selftest-cip51'], both]]
  snapshots += [['mcs51-selftest-cycles-cip51', uam_run, 'mcs51-ref', fw_mcs51['selftest-cycles-cip51'],
                 ['1', '300', '700', '1100', '2500', '6000', '9000', '--', '-o', 'model=cip51'] + cycle]]
endif
if have_mcs51_fuzz
  fuzzes += [['mcs51', 'mcs51-ref', [fw_mcs51_fuzz[0].full_path()], no_traps, [fw_mcs51_fuzz]]]
endif

# The 6502 self-test on every core the board models.
if have_6502
  foreach m : m6502_models
    image = fw_6502['selftest-' + m]
    runs += [['6502', 'selftest-' + m, uam_run, ['-b', '6502-ref', '-o', 'model=' + m, '--stats'], image, both]]
    covs += [['6502-selftest-' + m, '6502-ref', image, ['--', '-o', 'model=' + m]]]
  endforeach
  snapshots += [
    ['6502-selftest-nmos', uam_run, '6502-ref', fw_6502['selftest-nmos'],
     ['1', '5000', '60000', '127000', '127500', '127800', '128000']],
    ['6502-selftest-65c02', uam_run, '6502-ref', fw_6502['selftest-65c02'],
     ['777', '40000', '86400', '86900', '87200', '--', '-o', 'model=65c02']],
  ]
  # On a cycle clock (REDESIGN 19.12): the instruction timing measured with timer 0, and
  # the self-test with its timers counting cycles.
  cycle = ['-o', 'clock=cycle']
  foreach m : m6502_models
    runs += [['6502', 'selftest-cycles-' + m, uam_run, ['-b', '6502-ref', '-o', 'model=' + m, '--stats'] + cycle,
              fw_6502['selftest-cycles-' + m], both]]
    runs += [['6502', 'selftest-' + m + '-cycle', uam_run, ['-b', '6502-ref', '-o', 'model=' + m, '--stats'] + cycle,
              fw_6502['selftest-' + m], both]]
    snapshots += [['6502-selftest-cycles-' + m, uam_run, '6502-ref', fw_6502['selftest-cycles-' + m],
                   ['1', '100', '300', '500', '600', '800', '1000', '--', '-o', 'model=' + m] + cycle]]
  endforeach
endif
if have_6502_fuzz
  fuzzes += [['6502', '6502-ref', [fw_6502_fuzz[0].full_path()], no_traps, [fw_6502_fuzz]]]
endif

# The Z80 self-test on both cores the board models.
if have_z80
  foreach m : z80_models
    image = fw_z80['selftest-' + m]
    runs += [['z80', 'selftest-' + m, uam_run, ['-b', 'z80-ref', '-o', 'model=' + m, '--stats'], image, both]]
    covs += [['z80-selftest-' + m, 'z80-ref', image, ['--', '-o', 'model=' + m]]]
  endforeach
  snapshots += [
    ['z80-selftest-nmos', uam_run, 'z80-ref', fw_z80['selftest-nmos'],
     ['1', '5000', '100000', '180200', '180400', '180600', '180700']],
    ['z80-selftest-cmos', uam_run, 'z80-ref', fw_z80['selftest-cmos'], ['777', '180500', '--', '-o', 'model=cmos']],
  ]
  # On a cycle clock (REDESIGN 19.12): the instruction timing measured with the CTC. (The
  # self-test's own interrupt checks count on a CTC period of 64 instructions, shorter in
  # T-states than its service routine: it does not run on a cycle clock.)
  cycle = ['-o', 'clock=cycle']
  foreach m : z80_models
    runs += [['z80', 'selftest-cycles-' + m, uam_run, ['-b', 'z80-ref', '-o', 'model=' + m, '--stats'] + cycle,
              fw_z80['selftest-cycles'], both]]
    snapshots += [['z80-selftest-cycles-' + m, uam_run, 'z80-ref', fw_z80['selftest-cycles'],
                   ['1', '500', '1000', '1500', '2500', '4000', '5000', '--', '-o', 'model=' + m] + cycle]]
  endforeach
endif
if have_z80_fuzz
  fuzzes += [['z80', 'z80-ref', [fw_z80_fuzz[0].full_path()], no_traps + {'FUZZ_CHECK_ARGS': '--ram 0xFF00'}, [fw_z80_fuzz]]]
endif

# The Xtensa self-test on each model with a toolchain: little-endian (xtensa-ref) and,
# laid out the big-endian way, on xtensaeb-ref; the decoder against each toolchain's
# disassembler.
if have_xtensa
  xt_tools = []
  foreach m : xtensa_models
    opts = ['-o', 'model=' + m]
    reset = m == 'lx106' ? '0x40000080' : '0x40000400'
    runs += [
      ['xtensa', 'selftest-' + m, uam_run, ['-b', 'xtensa-ref'] + opts + ['--stats'], fw_xtensa['selftest-' + m], both],
      ['xtensa', 'selftest-' + m + '-be', uam_run,
       ['-b', 'xtensaeb-ref'] + opts + ['--raw-base', '0x40000000', '--entry', reset],
       fw_xtensa['selftest-' + m + '-be.bin'], both],
    ]
    snapshots += [['xtensa-selftest-' + m, uam_run, 'xtensa-ref', fw_xtensa['selftest-' + m],
                   ['1', '500', '3000', '9000', '14000', '--'] + opts]]
    covs += [['xtensa-selftest-' + m, 'xtensa-ref', fw_xtensa['selftest-' + m], ['--'] + opts]]
    fuzzes += [['xtensa-' + m, 'xtensa-ref', [fw_xtensa['fuzztarget-' + m]],
                {'FUZZ_CHECK_ARGS': '-o model=' + m}, []]]
    xt_tools += m + '=' + xtensa_objdump[m].full_path()
  endforeach
  xt_dec = executable('xt-dec', 'isa-xtensa/xt-dec.c',
    include_directories: include_directories('../isa/xtensa'), dependencies: core_dep)
  test('decoder', python,
    args: ['-I', '-B', files('isa-xtensa/xt-check.py'), xt_dec, meson.current_build_dir()] + xt_tools,
    suite: 'xtensa', kwargs: std)
endif

# The SPU's self-test on spu-ref, with the optional compares too; four SPUs that pass a token
# round; the kernels that time the module, a few rounds; every way to stop and its exit
# status; gdb at the protocol, since no gdb knows the architecture.
if have_spu
  spu_dfcmp = ['-o', 'dfcmp=1']
  spu_four = ['-o', 'cpus=4', '--image', 'spu=' + fw_spu['smptest.elf'].full_path()]
  spu_unit = ['-o', 'clock=unit']
  runs += [
    ['spu', 'selftest', uam_run, ['-b', 'spu-ref', '--stats'], fw_spu['selftest.elf'], both],
    ['spu', 'selftest-dfcmp', uam_run, ['-b', 'spu-ref', '--stats'] + spu_dfcmp, fw_spu['selftest-dfcmp.elf'], both],
    ['spu', 'smptest', uam_run, ['-b', 'spu-ref'] + spu_four, fw_spu['smptest.elf'], both],
    ['spu', 'smptest-unit', uam_run, ['-b', 'spu-ref'] + spu_four + spu_unit, fw_spu['smptest.elf'], both],
  ]
  snapshots += [
    ['spu-selftest', uam_run, 'spu-ref', fw_spu['selftest.elf'], ['1', '700', '1400', '1700', '1760', '1900']],
    ['spu-selftest-dfcmp', uam_run, 'spu-ref', fw_spu['selftest-dfcmp.elf'], ['777', '1300', '--'] + spu_dfcmp],
    ['spu-smptest', uam_run, 'spu-ref', fw_spu['smptest.elf'],
     ['1', '50000', '120001', '--'] + spu_four + ['--quantum', '97']],
    ['spu-smptest-unit', uam_run, 'spu-ref', fw_spu['smptest.elf'],
     ['50000', '120001', '--'] + spu_four + ['--quantum', '97'] + spu_unit],
  ]
  # The memory flow controller on spu-mfc-test: every kind of command, done at once and late,
  # and four SPUs that count in one line of main storage (tests/boards/spu_mfc_test.c).
  mfc_late = ['-o', 'delay=300']
  mfc_four = ['-o', 'cpus=4', '--image', 'spu=' + fw_spu['mfcsmp.elf'].full_path()]
  runs += [
    ['spu', 'mfctest', uam_test_run, ['-b', 'spu-mfc-test', '--stats'], fw_spu['mfctest.elf'], both],
    ['spu', 'mfctest-late', uam_test_run, ['-b', 'spu-mfc-test', '--stats', '-o', 'queue=3'] + mfc_late, fw_spu['mfctest.elf'], both],
    ['spu', 'mfcsmp', uam_test_run, ['-b', 'spu-mfc-test'] + mfc_four, fw_spu['mfcsmp.elf'], both],
  ]
  foreach q : ['1', '7', '50', '997']
    runs += [['spu', 'mfcsmp-q' + q, uam_test_run, ['-b', 'spu-mfc-test', '--quantum', q] + mfc_late + mfc_four,
      fw_spu['mfcsmp.elf'], both]]
  endforeach
  # The same controller, its addresses translated by a table of pages the guest mends as it
  # misses (-o map=1, boards/iomap.c, uam/dma_map.h).
  mfc_map = ['-o', 'map=1']
  runs += [
    ['spu', 'maptest', uam_test_run, ['-b', 'spu-mfc-test', '--stats'] + mfc_map, fw_spu['maptest.elf'], both],
    ['spu', 'maptest-late', uam_test_run, ['-b', 'spu-mfc-test', '--stats', '-o', 'queue=2'] + mfc_map + mfc_late,
     fw_spu['maptest.elf'], both],
  ]
  test('restore-repeat-map', sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run, fw_spu['maptest.elf'],
    'sym:work', '-b', 'spu-mfc-test'] + mfc_map + mfc_late + ['--fuzz-input', 'mem:0x3ff00,max=4'],
    suite: ['fuzz', 'map'], kwargs: std)
  snapshots += [
    ['spu-maptest', uam_test_run, 'spu-mfc-test', fw_spu['maptest.elf'], ['1500', '5000', '9001', '--'] + mfc_map + mfc_late],
    ['spu-mfctest', uam_test_run, 'spu-mfc-test', fw_spu['mfctest.elf'], ['1500', '3170', '3290', '3400', '--'] + mfc_late],
    ['spu-mfcsmp', uam_test_run, 'spu-mfc-test', fw_spu['mfcsmp.elf'],
     ['2000', '20001', '40000', '--'] + mfc_four + mfc_late + ['--quantum', '97']],
  ]
  foreach k : ['int', 'shuffle', 'float']
    image = fw_spu['bench-' + k + '.elf']
    runs += [['spu', 'bench-' + k, uam_run, ['-b', 'spu-ref', '--stats'], image, both]]
    snapshots += [['spu-bench-' + k, uam_run, 'spu-ref', image, ['3000', '40001']]]
  endforeach
  foreach n, e : spu_exits
    foreach mode : both
      test('exit-' + n + '-' + mode, sh,
        args: [files('expect-exit.sh'), e[1], uam_run, '-b', 'spu-ref'] + (mode == 'jit' ? ['--jit'] : [])
          + [fw_spu['exit-' + n + '.elf']], suite: 'spu', kwargs: std)
    endforeach
  endforeach
  test('gdb-spu', python,
    args: [files('gdb/spu-gdb-check.py'), uam_run, fw_spu['selftest.elf'], fw_spu['smptest.elf']],
    suite: 'gdb', kwargs: std)
  test('spu-tools', python,
    args: [files('runner/spu-tools-check.py'), uam_run, uam_mon, fw_spu['selftest.elf'], fw_spu['fuzztarget.elf']],
    suite: 'runner', kwargs: std)
  test('insn-limit-spu', sh,
    args: [files('runner/insn-limit-check.sh'), uam_run, 'spu-ref', fw_spu['smptest.elf'], '0',
      '--image', 'spu=' + fw_spu['smptest.elf'].full_path()],
    suite: 'runner', kwargs: std)
  covs += [
    ['spu-selftest', 'spu-ref', fw_spu['selftest.elf'], []],
    ['spu-smptest', 'spu-ref', fw_spu['smptest.elf'], ['--'] + spu_four],
  ]
  # The planted bugs end in halts, which are traps; there is no handler behind them.
  spu_fuzz_env = no_traps + {'FUZZ_CHECK_ARGS': '--fuzz-crash-exc trap', 'FUZZ_CHECK_FAULT': 'trap'}
  fuzzes += [['spu', 'spu-ref', [fw_spu['fuzztarget.elf'], fw_spu['fuzztarget.bin']], spu_fuzz_env, []]]
  test('uninit-spu', sh, args: [uninit_check, uam_run, 'spu-ref', fw_spu['fuzztarget.elf'], '0x20000'],
    suite: 'fuzz', kwargs: std)
  foreach k : ['formats', 'brain', 'fuzz-net', 'llm']
    lists += {k: lists[k] + [['spu', 'spu-ref', fw_spu['fuzztarget.elf'], spu_fuzz_env]]}
  endforeach
endif

# The out-of-tree example board (examples/external-board), configured and built as an
# external project would (build-external.sh): with ember as its subproject, the layout
# every board project uses, and against this build's ember through pkg-config, as with an
# installed ember.
have_example = have_mips and not meson.is_cross_build()
if have_example
  example = '../examples/external-board'
  example_files = files(example / 'meson.build', example / 'emulation/meson.build',
    example / 'emulation/main.c', example / 'emulation/ext_board.c', example / 'emulation/ext_board.h',
    example / 'emulation/ext_id.c', example / 'emulation/ext_id.h', example / 'tests/meson.build',
    example / 'tests/registered.sh', example / 'tests/boot.sh', example / 'tests/monitor.sh', 'build-external.sh')
  ext_run = custom_target('ext-run',
    output: 'ext-run',
    depends: libuam,
    depend_files: example_files,
    command: [sh, files('build-external.sh'), 'subproject', src_root / 'examples/external-board',
              meson.current_build_dir() / 'external-board', src_root, 'ext-run', '@OUTPUT@',
              b_sanitize])
  ext_run_pc = custom_target('ext-run-pkgconfig',
    output: 'ext-run-pkgconfig',
    depends: libuam,
    depend_files: example_files,
    command: [sh, files('build-external.sh'), 'pkgconfig', src_root / 'examples/external-board',
              meson.current_build_dir() / 'external-board-pkgconfig', build_root / 'meson-uninstalled',
              'ext-run', '@OUTPUT@', b_sanitize])
  ext_args = ['-b', 'ext-mips', '-o', 'banner=external', '--stats', fw_mips['selftest-be']]
  expect_ok = [files('expect-exit.sh'), '0']
  test('ext-mips', sh, args: expect_ok + [ext_run] + ext_args, suite: 'example', kwargs: std)
  test('ext-mips-pkgconfig', sh, args: expect_ok + [ext_run_pc] + ext_args, suite: 'example', kwargs: std)
  # The board's own monitor command (ext_board.c offers "ext-id").
  test('ext-mips-monitor', sh, args: [files(example / 'tests/monitor.sh'), ext_run, 'ext-mips'],
    suite: 'example', kwargs: std)
  snapshots += [['example-ext-mips', ext_run, 'ext-mips', fw_mips['selftest-be'], ['4000']]]
endif

# Two harts of unlike ISAs in one machine (rv32-mips-test, tests/mixed): the run on each
# backend, split by a snapshot (kept out of the snapshot table: that table is the identity
# gate's), a gdb stub per ISA, and the options' hart= and space=.
mixed_cuts = []
if have_rv and have_mips
  mixed = ['-b', 'rv32-mips-test', '--image', 'mips=' + fw_mixed['mips'].full_path()]
  runs += [['mixed', 'rv32-mips', uam_test_run, mixed, fw_mixed['rv'], both]]
  test('rv32-mips-snapshot', sh,
    args: [snapshot_check, uam_test_run, 'rv32-mips-test', fw_mixed['rv'], '1', '5000', '20000',
           '30000', '--', '--image', 'mips=' + fw_mixed['mips'].full_path(), '--quantum', '97'],
    depends: fw_mixed['mips'], suite: 'mixed', kwargs: std)
  # The two harts on cycle clocks (REDESIGN 19.9), at one rate and at two (the MIPS hart's
  # clock at half the root's): the run, split by a snapshot, and cut anywhere.
  foreach rate : [['unit', []], ['div2', ['-o', 'mips-div=2']]]
    timed = ['--image', 'mips=' + fw_mixed['mips'].full_path(), '--quantum', '97',
             '-o', 'clock=unit'] + rate[1]
    runs += [['mixed', 'rv32-mips-' + rate[0], uam_test_run, ['-b', 'rv32-mips-test'] + timed,
              fw_mixed['rv'], both]]
    test('rv32-mips-snapshot-' + rate[0], sh,
      args: [snapshot_check, uam_test_run, 'rv32-mips-test', fw_mixed['rv'], '1', '5000',
             '12001', '20000', '--'] + timed,
      depends: fw_mixed['mips'], suite: 'mixed', kwargs: std)
    mixed_cuts += [['rv32-mips-' + rate[0], fw_mixed['rv'], timed]]
  endforeach
  # hart= and space= on uam-run's options (runner/names-check.sh).
  test('rv32-mips-names', sh,
    args: [files('runner/names-check.sh'), uam_test_run, fw_mixed['rv'], fw_mixed['mips']],
    suite: 'mixed', kwargs: std)
  # hart= and space= in the monitor's commands (monitor/monitor-names-check.py).
  test('rv32-mips-monitor', python,
    args: [files('monitor/monitor-names-check.py'), uam_test_run, fw_mixed['rv'], fw_mixed['mips']],
    suite: 'monitor', kwargs: std)
  test('rv32-mips-gdb', python,
    args: [files('gdb/mixed-gdb-check.py'), uam_test_run, fw_mixed['rv'], fw_mixed['mips']],
    suite: 'gdb', kwargs: std)
  # A board of several machines of several harts (rv32-mips-test -o twice=1,
  # world/world-harts.sh): -d heads each machine's harts as one machine's.
  test('world-harts', sh,
    args: [files('world/world-harts.sh'), uam_test_run, fw_mixed['rv'], fw_mixed['mips']],
    suite: 'world', kwargs: std)
endif

# A 64-bit PowerPC hart and SPUs with their memory flow controllers in one machine
# (ppc64-spu-test, tests/firmware-ppc64-spu/joined.c): every program on each backend, with
# transfers at once and late, in short and long turns and on cycle clocks; split by
# snapshots with SPUs parked on channels and transfers under way; as fuzz iterations; and
# what looks into a run (runner/joined-check.py).
if have_joined
  joined = ['-b', 'ppc64-spu-test']
  joined_late = ['-o', 'delay=300']
  foreach name, harts : {
    'jobs': ['-o', 'spus=2'],
    'mailbox': ['-o', 'spus=2'],
    'atomic': ['-o', 'spus=2'],
    'atomic-smp': ['-o', 'cpus=2', '-o', 'spus=4'],
    'interrupts': ['-o', 'spus=2'],
    'runcontrol': ['-o', 'spus=2'],
  }
    image = fw_joined[name]
    runs += [
      ['joined', 'joined-' + name, uam_test_run, joined + harts, image, both],
      ['joined', 'joined-' + name + '-late', uam_test_run, joined + harts + joined_late, image, both],
      ['joined', 'joined-' + name + '-unit', uam_test_run, joined + harts + ['-o', 'delay=40', '-o', 'clock=unit'], image, both],
    ]
    foreach q, d : {'7': '17', '50': '40', '997': '111'}
      runs += [['joined', 'joined-' + name + '-q' + q, uam_test_run,
        joined + harts + ['--quantum', q, '-o', 'delay=' + d], image, both]]
    endforeach
    test('restore-repeat-joined-' + name, sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run, image,
      'sym:' + name.split('-')[0]] + joined + harts + joined_late
      + ['--fuzz-crash-exc', 'none', '--fuzz-input', 'mem:0x800000,max=4'],
      suite: ['fuzz', 'joined'], kwargs: std)
    test('cov-joined-' + name, sh, args: [cov_check, uam_test_run, 'ppc64-spu-test', image, '--'] + harts,
      suite: ['cov', 'joined'], kwargs: std)
  endforeach
  # the splits of `jobs`: transfers of both SPUs under way, the main processor computing
  snapshots += [
    ['ppc64-spu-jobs', uam_test_run, 'ppc64-spu-test', fw_joined['jobs'],
     ['5000', '400001', '900000', '--', '-o', 'spus=2'] + joined_late + ['--quantum', '97']],
    ['ppc64-spu-jobs-unit', uam_test_run, 'ppc64-spu-test', fw_joined['jobs'],
     ['400001', '--', '-o', 'spus=2'] + joined_late + ['--quantum', '97', '-o', 'clock=unit']],
    ['ppc64-spu-mailbox', uam_test_run, 'ppc64-spu-test', fw_joined['mailbox'],
     ['30000', '34567', '--', '-o', 'spus=2'] + joined_late + ['--quantum', '97']],
    ['ppc64-spu-atomic', uam_test_run, 'ppc64-spu-test', fw_joined['atomic-smp'],
     ['30000', '60001', '200000', '--', '-o', 'cpus=2', '-o', 'spus=4', '-o', 'delay=40', '--quantum', '97']],
    ['ppc64-spu-atomic-unit', uam_test_run, 'ppc64-spu-test', fw_joined['atomic-smp'],
     ['60001', '--', '-o', 'cpus=2', '-o', 'spus=4', '-o', 'delay=40', '--quantum', '97', '-o', 'clock=unit']],
    ['ppc64-spu-interrupts', uam_test_run, 'ppc64-spu-test', fw_joined['interrupts'],
     ['23000', '25000', '27001', '--', '-o', 'spus=2'] + joined_late],
    ['ppc64-spu-interrupts-unit', uam_test_run, 'ppc64-spu-test', fw_joined['interrupts'],
     ['25000', '--', '-o', 'spus=2'] + joined_late + ['--quantum', '97', '-o', 'clock=unit']],
    ['ppc64-spu-runcontrol', uam_test_run, 'ppc64-spu-test', fw_joined['runcontrol'],
     ['3000', '20000', '47000', '--', '-o', 'spus=2'] + joined_late],
  ]
  test('fuzz-check-joined', sh,
    args: [files('fuzz/fuzz-check.sh'), uam_test_run, 'ppc64-spu-test', fw_joined['fuzztarget']],
    env: no_traps + {'FUZZ_CHECK_ARGS': '-o spus=2 -o delay=40 --fuzz-crash-exc trap', 'FUZZ_CHECK_FAULT': 'trap'},
    suite: ['fuzz', 'joined'], kwargs: std)
  test('who-joined', python,
    args: [files('fuzz/who-check.py'), uam_test_run, 'ppc64-spu-test', fw_joined['fuzztarget'], 'spu',
      '-o', 'spus=2', '-o', 'delay=40', '--fuzz-crash-exc', 'trap'],
    suite: ['fuzz', 'joined'], kwargs: std)
  # Coverage and identities by group (--cov-by): two ISAs, and each hart its own.
  test('who-joined-by-hart', python,
    args: [files('fuzz/who-check.py'), uam_test_run, 'ppc64-spu-test', fw_joined['fuzztarget'], 'each',
      '-o', 'spus=2', '-o', 'delay=40', '--fuzz-crash-exc', 'trap', '--cov-by', 'hart'],
    suite: ['fuzz', 'joined'], kwargs: std)
  test('restore-repeat-joined-by-hart', sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run,
      fw_joined['atomic-smp'], 'sym:atomic'] + joined + ['-o', 'cpus=2', '-o', 'spus=4', '-o', 'delay=300',
      '--cov-by', 'hart', '--fuzz-crash-exc', 'none', '--fuzz-input', 'mem:0x800000,max=4'],
    suite: ['fuzz', 'joined'], kwargs: std)
  test('cov-by-joined', python,
    args: [files('fuzz/cov-by-check.py'), uam_test_run, 'ppc64-spu-test', fw_joined['fuzztarget'],
      'hart0=0,spu0=1,spu1=1', 'fuzz_iteration', 'uart0', '-o', 'spus=2', '-o', 'delay=40'],
    suite: ['fuzz', 'joined'], kwargs: std)
  test('joined-tools', python,
    args: [files('runner/joined-check.py'), uam_test_run, uam_mon, fw_joined['jobs'], fw_joined['mailbox'],
      fw_joined['fuzztarget'], fw_joined_spu['jobs']],
    suite: ['runner', 'joined'], kwargs: std)
endif

# Reset domains (rv32-domain-test, tests/firmware/domaintest.c): a guest write resets what
# a domain holds and nothing else, on each backend, split by a snapshot (kept out of the
# identity gate's table, like the mixed rows), and the monitor's reset and bricks.
if have_rv
  domain = ['-b', 'rv32-domain-test', '-o', 'cpus=2']
  runs += [['domains', 'rv32-domain', uam_test_run, domain, rv['domaintest'], both]]
  test('rv32-domain-snapshot', sh,
    args: [snapshot_check, uam_test_run, 'rv32-domain-test', rv['domaintest'], '1', '1000',
           '2000', '3000', '4000', '5000', '6000', '--', '-o', 'cpus=2', '--quantum', '97'],
    suite: 'domains', kwargs: std)
  test('rv32-domain-monitor', python,
    args: [files('monitor/monitor-domain-check.py'), uam_test_run, rv['domaintest']],
    suite: 'monitor', kwargs: std)
endif

# The operating-system images (os_fw above): on each backend, split by snapshots, and in
# the identity gate's table (decision 2 of REDESIGN 18.11), on x86_64-ref, ppc-ref,
# mips-ref and ppc64-ref.
OS_SPLITS = ['200000', '2000000', '10000000']   # instructions: all three images run more than 13 M
foreach name, expect : os_fw_expect
  os_rows = []
  if have_x86_os
    os_rows += [['x86', 'x86_64-ref', fw_x86[name], raw0]]
  endif
  if have_ppc
    os_rows += [['ppc', 'ppc-ref', fw_ppc[name], []]]
  endif
  if have_mips
    os_rows += [['mips', 'mips-ref', fw_mips[name], []]]
  endif
  if have_ppc64
    os_rows += [['ppc64', 'ppc64-ref', fw_ppc64[name], []]]
  endif
  foreach r : os_rows
    runs += [[r[0], name, uam_run, ['-b', r[1], '--stats'] + r[3], r[2], both]]
    snapshots += [[r[0] + '-' + name, uam_run, r[1], r[2], OS_SPLITS + ['--'] + r[3]]]
  endforeach
endforeach
# The same image on harts whose caches are kept (REDESIGN 18.5): os-h4 on classic PowerPC,
# on x86-64 and on MIPS.
kept = ['--caches', 'kept']
if have_ppc and 'os-h4' in os_fw_expect
  runs += [['ppc', 'os-h4-kept', uam_run, ['-b', 'ppc-ref', '--stats'] + kept, fw_ppc['os-h4'], both]]
  snapshots += [['ppc-os-h4-kept', uam_run, 'ppc-ref', fw_ppc['os-h4'], OS_SPLITS + ['--'] + kept]]
endif
if have_x86_os and 'os-h4' in os_fw_expect
  runs += [['x86', 'os-h4-kept', uam_run, ['-b', 'x86_64-ref', '--stats'] + raw0 + kept,
            fw_x86['os-h4'], both]]
  snapshots += [['x86-os-h4-kept', uam_run, 'x86_64-ref', fw_x86['os-h4'],
                 OS_SPLITS + ['--'] + raw0 + kept]]
endif
if have_mips and 'os-h4' in os_fw_expect
  runs += [['mips', 'os-h4-kept', uam_run, ['-b', 'mips-ref', '--stats'] + kept, fw_mips['os-h4'], both]]
  snapshots += [['mips-os-h4-kept', uam_run, 'mips-ref', fw_mips['os-h4'], OS_SPLITS + ['--'] + kept]]
endif

# The float and vector kernels (tests/bench/fbench.c, REDESIGN 20.12) at 16 rounds, as
# tests/bench builds them for tools/xbench.sh --float: on x86_64-ref with SSE scalar float
# (x86-fbench) and with the x87 (x87-fbench), on ppc-ref with its FPU (ppc-fbench), on
# pic32-ref model mz with the FPU and the DSP ASE (pic32-fbench); on each backend, split by
# snapshots, and in the identity gate's table. x86-fbench checks its results against the
# host build's (FBENCH_EXPECT; the guest's float is the host's) and ends with the failure
# code if one differs; the others are pinned by their digests in the identity gate.
FB_ROUNDS = '-DFBENCH_ROUNDS=16'
FB_SPLITS = ['100000', '1000000', '5000000']   # instructions: every image runs about 8 M
fb_src = files('bench/fbench.c')
fb_cflags = ['-O2', '-g', '-std=gnu11', '-Wall', '-Wextra', '-ffreestanding', '-fno-builtin', '-fno-pic',
  '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
  '-fno-tree-loop-distribute-patterns', '-fno-tree-vectorize', '-fno-math-errno', '-nostdlib',
  '-nostartfiles', '-static', '-no-pie', '-Wl,--build-id=none', '-Wl,--no-warn-rwx-segments', FB_ROUNDS]
fb_rows = []   # [suite, row, board, image, extra args]
if have_native_c and x86_gcc.found()
  fb_host = executable('fbench-host', fb_src, native: true,
    c_args: ['-O2', '-std=gnu11', '-Wall', '-Wextra', '-fno-tree-vectorize', '-fno-math-errno',
      '-ffp-contract=off', '-DBENCH_HOST', FB_ROUNDS])
  fb_expect = custom_target('fbench-expect',
    output: 'fbench-expect.h', input: fb_host,
    command: [sh, '-ec', '''
      r=$("$1" | sed -n '/^fb: total /d; s/^fb: [a-z0-9]* //p')
      [ $(echo $r | wc -w) = 12 ] || { echo "not 12 results from $1" >&2; exit 1; }
      echo "#define FBENCH_EXPECT { 0x$(echo $r | sed 's/ /u, 0x/g')u }" >"$2"
      ''', 'sh', '@INPUT@', '@OUTPUT@'])
  fb_objcopy = find_program(x86_os_prefix + 'objcopy')
  foreach name, v : {'x86-fbench': [[], ['-include', '@INPUT2@']], 'x87-fbench': [['-mfpmath=387'], []]}
    fb_elf = custom_target(name + '-elf',
      output: name + '.elf', input: [files('bench/x86-start.S'), fb_src, fb_expect],
      depend_files: files('bench/x86.ld'),
      command: [x86_gcc, '-m64', '-mno-red-zone', '-DBENCH_SSE', v[0], v[1], fb_cflags,
        '-Wl,-T,' + src_root / 'tests/bench/x86.ld', '@INPUT0@', '@INPUT1@', '-o', '@OUTPUT@'])
    fb_bin = custom_target(name,
      output: name + '.bin', input: fb_elf,
      command: [fb_objcopy, '-O', 'binary', '@INPUT@', '@OUTPUT@'])
    firmware_all += fb_bin
    fb_rows += [['x86', name, 'x86_64-ref', fb_bin, raw0]]
  endforeach
endif
if have_ppc
  fb_img = custom_target('ppc-fbench',
    output: 'ppc-fbench.elf', input: files('firmware-ppc/start.S', 'bench/fbench.c'),
    depend_files: files('firmware-ppc/link.ld'),
    command: [ppc_gcc, '-m32', '-mbig-endian', '-mcpu=750', '-mhard-float', '-mno-altivec', '-mno-vsx',
      '-msdata=none', '-G0', '-Wa,-mregnames', fb_cflags,
      '-Wl,-T,' + src_root / 'tests/firmware-ppc/link.ld', '@INPUT@', '-o', '@OUTPUT@'])
  firmware_all += fb_img
  fb_rows += [['ppc', 'ppc-fbench', 'ppc-ref', fb_img, []]]
endif
if have_pic32
  fb_img = custom_target('pic32-fbench',
    output: 'pic32-fbench.elf', input: files('firmware-pic32/start.S', 'bench/fbench.c'),
    depend_files: files('bench/pic32.ld'),
    command: [pic32_gcc, '-march=mips32r2', '-mhard-float', '-mfp64', '-mdspr2', '-DBENCH_PIC32', '-mabi=32',
      '-mno-abicalls', '-G0', '-EL', '-fno-optimize-sibling-calls', fb_cflags,
      '-Wl,-T,' + src_root / 'tests/bench/pic32.ld', '@INPUT@', '-o', '@OUTPUT@'])
  firmware_all += fb_img
  fb_rows += [['pic32', 'pic32-fbench', 'pic32-ref', fb_img, ['-o', 'model=mz']]]
endif
# ppc64-ref: the FPU alone (ppc64-fbench) and with the vector facility (ppc64-fbench-vec),
# which ends sooner (4.6 million instructions) and so has its own last split.
if have_ppc64
  foreach name, v : {
    'ppc64-fbench': [['-mno-altivec'], [], FB_SPLITS],
    'ppc64-fbench-vec': [['-maltivec', '-mabi=altivec', '-DBENCH_ALTIVEC', '-ftree-vectorize'], ['-o', 'altivec=1'],
      ['100000', '1000000', '3000000']],
  }
    fb_img = custom_target(name,
      output: name + '.elf', input: files('firmware-ppc64/start.S', 'bench/fbench.c'),
      depend_files: files('firmware-ppc64/link.ld'),
      command: [ppc_gcc, '-m64', '-mbig-endian', '-mabi=elfv2', '-mcmodel=medium', '-mcpu=powerpc64', '-mno-vsx',
        '-Wa,-mregnames', fb_cflags, '-g0', v[0],   # -g0: -mregnames warns about debug info
        '-Wl,-T,' + src_root / 'tests/firmware-ppc64/link.ld', '@INPUT@', '-o', '@OUTPUT@'])
    firmware_all += fb_img
    fb_rows += [['ppc64', name, 'ppc64-ref', fb_img, v[1], v[2]]]
  endforeach
endif
foreach r : fb_rows
  runs += [[r[0], r[1], uam_run, ['-b', r[2]] + r[4], r[3], both]]
  snapshots += [[r[1], uam_run, r[2], r[3], r.get(5, FB_SPLITS) + ['--'] + r[4]]]
endforeach

# ---------------------------------------------------------------------------------------
# Registration
# ---------------------------------------------------------------------------------------
# Each self-test runs on the interpreter and on the JIT.
foreach r : runs
  foreach mode : r[5]
    test(r[1] + '-' + mode, r[2],
      args: r[3] + (mode == 'jit' ? ['--jit'] : []) + [r[4]],
      suite: r[0], kwargs: std)
  endforeach
endforeach

# A guest that changes what is in a slot (rv32-test -o slot=1, uam/slot.h).
if have_rv
  snapshots += [['rv32-slot', uam_test_run, 'rv32-test', rv['slottest'],
                 ['1', '3000', '3600', '20000', '50000', '--', '-o', 'slot=1']]]
  # ... and one driving an I2C bus, a slot at one of its positions (-o i2c=1, uam/i2c.h).
  snapshots += [['rv32-i2c', uam_test_run, 'rv32-test', rv['i2ctest'],
                 ['1', '9000', '9001', '20000', '50000', '--', '-o', 'i2c=1']]]
  # ... and one driving an SPI bus, likewise (-o spi=1, uam/spi.h).
  snapshots += [['rv32-spi', uam_test_run, 'rv32-test', rv['spitest'],
                 ['1', '6520', '6521', '20000', '50000', '--', '-o', 'spi=1']]]
  # ... and one driving a disk whose medium it changes (-o disk=1, uam/media.h).
  snapshots += [['rv32-disk', uam_test_run, 'rv32-test', rv['disktest'],
                 ['1', '3000', '3300', '20000', '90000', '--', '-o', 'disk=1']]]
  # ... and one whose calls an instrument answers (-o calls=1, uam/calls.h).
  snapshots += [['rv32-calls', uam_test_run, 'rv32-test', rv['callstest'],
                 ['1', '300', '301', '9000', '20000', '--', '-o', 'calls=1']]]
endif

# Calls that raise no exception, answered on the 8-bit test boards (-o calls=1, boards/calls8.h):
# on the instruction clock, on a cycle clock and with the bus timed.
calls8 = []   # [name, board, image, options, the pc of its work, a free address]
foreach t : ((have_6502 ? [['6502', fw_6502['callstest'], '0x8040', '0x3000']] : [])
             + (have_z80 ? [['z80', fw_z80['callstest'], '0x200', '0x9800']] : []))
  foreach how : [['', []], ['-cycle', ['-o', 'clock=cycle']], ['-bus', ['-o', 'clock=cycle', '-o', 'bus=1']]]
    calls8 += [[t[0] + '-calls' + how[0], t[0] + '-test', t[1], ['-o', 'calls=1'] + how[1], t[2], t[3]]]
  endforeach
endforeach
foreach c : calls8
  snapshots += [[c[0], uam_test_run, c[1], c[2], ['1', '100', '101', '3000', '4001', '--'] + c[3]]]
endforeach

# A run split by --save-snapshot / --load-snapshot must equal the uninterrupted run, on the
# stock boards and on the out-of-tree example board.
foreach s : snapshots
  test(s[0], sh, args: [snapshot_check, s[1], s[2], s[3]] + s[4], suite: 'snapshot', kwargs: std)
endforeach

# The identity gate's table (tools/identity.sh): the same rows, each run to its end, for
# comparing the runner of one commit with another's. The rows of other runners are left out.
identity_rows = []
foreach s : snapshots
  if not s[0].startswith('example-')
    extra = []
    past = false
    foreach a : s[4]
      if past
        extra += a
      elif a == '--'
        past = true
      endif
    endforeach
    identity_rows += ['::', s[0], s[1].full_path(), s[2], s[3]] + extra
  endif
endforeach
custom_target('identity-list', output: 'identity.list',
  command: [sh, files('../tools/identity.sh'), 'list', '@OUTPUT@'] + identity_rows,
  build_by_default: true)
# A run cut anywhere ends where the whole run ends (REDESIGN 19.16): each single-hart row of
# that table, and each row of several harts on cycle clocks (19.9; and the mixed rows on
# them), built in-process (unit/test_cut.c) and run whole, then cut at seeded points by
# instruction limits, snapshots taken and restored, and pc hooks, on each backend.
test_cut = executable('test_cut', 'unit/test_cut.c', 'boards/test_boards.c', 'boards/heap_hooks.c', 'boards/tone.c',
  'boards/card.c', 'boards/i2c_dev.c', 'boards/spi_dev.c', 'boards/disk.c',
  'boards/gfx_test.c', 'boards/gfxtoy.c', 'boards/spu_mfc_test.c', 'boards/iomap.c', 'boards/ppc64_spu_test.c',
  'boards/view_test.c', 'boards/copier.c',
  'boards/m6502_test.c', 'boards/z80_test.c', 'boards/calls8.c', 'boards/stamp.c', 'boards/busram.c',
  dependencies: core_dep)
# The rows of several harts on cycle clocks, recorded (REDESIGN 19.16): the whole run's
# digest, on every backend and host. A change that moves the rounds' interleaving moves it
# (and one of the rounds record: its settled tick, format 6, REDESIGN 23.19).
cut_pins = {
  'rv32-smptest-unit': 'db4f306617754ce5',
  'mips-smptest-be-unit': 'c4f8a19643d9c9ee',
  'arm-smptest-thumb-be-unit': '7fca701bcb5952df',
  'x86-smp-unit': 'f35cdc337f9ac128',
  'ppc-smptest-unit': '82b3e42c85d99b79',
  'ppc64-smptest-unit': '4a4d30dd3907c5fe',
  'rv32-mips-unit': 'ec4370478b26163b',
  'rv32-mips-div2': '48af617a577fe2bc',
  'ppc64-spu-jobs-unit': '1dc9fda27bff9e8b',
  'ppc64-spu-atomic-unit': '56849f12dc6df3d6',
  'ppc64-spu-interrupts-unit': '1ea6db54e06c5ec2',
}
foreach s : snapshots
  extra = []
  past = false
  foreach a : s[4]
    if past
      extra += a
    elif a == '--'
      past = true
    endif
  endforeach
  smp = false
  foreach a : extra
    smp = smp or a.startswith('cpus=') or a.startswith('spus=')
  endforeach
  # (several harts: on cycle clocks only, whose rounds of time end alike however cut)
  if not s[0].startswith('example-') and (not smp or 'clock=unit' in extra)
    pin = s[0] in cut_pins ? ['--pin', cut_pins[s[0]]] : []
    test('cut-' + s[0], test_cut, args: pin + [s[0], s[2], s[3]] + extra, suite: 'cut',
      kwargs: std)
    # restored as a fuzz harness restores, into the machine that ran on past the snapshot
    # (--ahead): it ends alike (unit/test_cut.c)
    test('ahead-' + s[0], test_cut, args: ['--ahead'] + pin + [s[0], s[2], s[3]] + extra,
      suite: 'cut', kwargs: std)
    # the same row on a unit-cost cycle clock (-o clock=unit): its cycles are cut too; a
    # row that chooses its clock is cut on that clock alone
    if not ('clock=cycle' in extra) and not ('clock=unit' in extra)
      test('cutu-' + s[0], test_cut, args: [s[0], s[2], s[3]] + extra + ['-o', 'clock=unit'],
        suite: 'cut', kwargs: std)
      test('aheadu-' + s[0], test_cut,
        args: ['--ahead', s[0], s[2], s[3]] + extra + ['-o', 'clock=unit'], suite: 'cut',
        kwargs: std)
    endif
  endif
endforeach
foreach c : mixed_cuts
  test('cut-' + c[0], test_cut, args: ['--pin', cut_pins[c[0]], c[0], 'rv32-mips-test', c[1]]
    + c[2], suite: 'cut', kwargs: std)
  test('ahead-' + c[0], test_cut, args: ['--ahead', '--pin', cut_pins[c[0]], c[0],
    'rv32-mips-test', c[1]] + c[2], suite: 'cut', kwargs: std)
endforeach

# Regions a guest places at run time (rv32-test -o window=1, tests/firmware/windowtest.c): a
# device whose restore does not place its windows again, so only the snapshot's places put
# them back (snapshot.c, "places"). The run on each backend, split by a snapshot into
# another process, cut anywhere and restored into a machine that ran past (test_cut, the
# instruction and the unit clock), and fuzz iterations restored to their begin snapshot
# (kept out of the identity gate's table: its rows are the reference boards').
if have_rv
  window = ['-b', 'rv32-test', '-o', 'window=1']
  foreach mode : both
    test('rv32-window-' + mode, uam_test_run,
      args: window + (mode == 'jit' ? ['--jit'] : []) + [rv['windowtest']], suite: 'places',
      kwargs: std)
  endforeach
  test('rv32-window-snapshot', sh,
    args: [snapshot_check, uam_test_run, 'rv32-test', rv['windowtest'], '1', '700', '3001',
           '6500', '9000', '--', '-o', 'window=1'],
    suite: 'places', kwargs: std)
  foreach clk : [['', []], ['u', ['-o', 'clock=unit']]]
    foreach how : [['cut', []], ['ahead', ['--ahead']]]
      test(how[0] + clk[0] + '-rv32-window', test_cut,
        args: how[1] + ['rv32-window', 'rv32-test', rv['windowtest'], '-o', 'window=1'] + clk[1],
        suite: ['cut', 'places'], kwargs: std)
    endforeach
  endforeach
  test('restore-repeat-window', sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run,
    rv['windowtest'], 'sym:work'] + window + ['--fuzz-input', 'mem:0x80f00000,max=4'],
    suite: ['fuzz', 'places'], kwargs: std)
endif
# A slot the guest and --plug change (rv32-test -o slot=1, tests/firmware/slottest.c, uam/slot.h):
# the guest's own run is a row of the snapshot table above (split by a snapshot, cut anywhere,
# the identity gate). Here the run on each backend, with --plug changes beside the guest's and
# split by snapshots around them, fuzz iterations restored across the changes (an empty slot's
# load and store faults are the guest's to handle, no crash), and uam-run's
# options end to end (runner/slot-run.sh).
if have_rv
  slot = ['-b', 'rv32-test', '-o', 'slot=1']
  plugs = ['--plug', 'slot0=card2@1', '--plug', 'slot0=@2000', '--plug', 'slot0=card@2001',
           '--plug', 'slot0=card2@20011', '--plug', 'slot0=@47000', '--plug', 'slot0=card@61003']
  foreach mode : both
    test('rv32-slot-' + mode, uam_test_run,
      args: slot + (mode == 'jit' ? ['--jit'] : []) + [rv['slottest']], suite: 'slot', kwargs: std)
    test('rv32-slot-plug-' + mode, uam_test_run,
      args: slot + plugs + (mode == 'jit' ? ['--jit'] : []) + [rv['slottest']], suite: 'slot',
      kwargs: std)
  endforeach
  test('rv32-slot-plug-snapshot', sh,
    args: [snapshot_check, uam_test_run, 'rv32-test', rv['slottest'], '1', '1700', '1733', '1734',
           '1735', '18000', '45000', '60000', '--', '-o', 'slot=1'] + plugs,
    suite: 'slot', kwargs: std)
  foreach r : [['', []], ['-plug', plugs]]
    test('restore-repeat-slot' + r[0], sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run,
      rv['slottest'], 'sym:work'] + slot + r[1] + ['--fuzz-crash-exc', 'fetch,align',
      '--fuzz-input', 'mem:0x80f00000,max=4'],
      suite: ['fuzz', 'slot'], kwargs: std)
  endforeach
  test('slot-run', sh, args: [files('runner/slot-run.sh'), uam_test_run, rv['slottest'],
    rv['consoletest']], suite: ['slot', 'runner'], kwargs: std)
endif
# An I2C bus with a slot at one of its positions (rv32-test -o i2c=1, tests/firmware/i2ctest.c,
# uam/i2c.h), its guest changing what is in the slot between and inside transactions: its own
# run is a row of the snapshot table above. Here the run on each backend, alone and with --plug
# changes beside the guest's, those split by snapshots around them, fuzz iterations begun
# between two transactions and inside one, and uam-run end to end (runner/i2c-run.sh).
if have_rv
  i2c = ['-b', 'rv32-test', '-o', 'i2c=1']
  plugs = ['--plug', 'i2cslot=mem2@5310', '--plug', 'i2cslot=@6000', '--plug', 'i2cslot=mem1@6001',
           '--plug', 'i2cslot=@47000', '--plug', 'i2cslot=mem2@61003']
  foreach mode : both
    jit = mode == 'jit' ? ['--jit'] : []
    test('rv32-i2c-' + mode, uam_test_run, args: i2c + jit + [rv['i2ctest']], suite: 'i2c',
      kwargs: std)
    test('rv32-i2c-plug-' + mode, uam_test_run, args: i2c + plugs + jit + [rv['i2ctest']],
      suite: 'i2c', kwargs: std)
  endforeach
  test('rv32-i2c-plug-snapshot', sh,
    args: [snapshot_check, uam_test_run, 'rv32-test', rv['i2ctest'], '1', '5305', '5309', '5310',
           '5311', '5999', '30000', '47000', '--', '-o', 'i2c=1'] + plugs,
    suite: 'i2c', kwargs: std)
  foreach r : [['', 'work'], ['-midway', 'midway']]
    test('restore-repeat-i2c' + r[0], sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run,
      rv['i2ctest'], 'sym:' + r[1]] + i2c + plugs + ['--fuzz-input', 'mem:0x80f00000,max=4'],
      suite: ['fuzz', 'i2c'], kwargs: std)
  endforeach
  test('i2c-run', sh, args: [files('runner/i2c-run.sh'), uam_test_run, rv['i2ctest']],
    suite: ['i2c', 'runner'], kwargs: std)
endif
# The same for an SPI bus (rv32-test -o spi=1, tests/firmware/spitest.c, uam/spi.h), its guest
# changing what is in the slot between frames and inside them, the select up over the change.
if have_rv
  spi = ['-b', 'rv32-test', '-o', 'spi=1']
  plugs = ['--plug', 'spislot=smem2@6540', '--plug', 'spislot=@7200', '--plug', 'spislot=smem1@7201',
           '--plug', 'spislot=@47000', '--plug', 'spislot=smem2@61003']
  foreach mode : both
    jit = mode == 'jit' ? ['--jit'] : []
    test('rv32-spi-' + mode, uam_test_run, args: spi + jit + [rv['spitest']], suite: 'spi',
      kwargs: std)
    test('rv32-spi-plug-' + mode, uam_test_run, args: spi + plugs + jit + [rv['spitest']],
      suite: 'spi', kwargs: std)
  endforeach
  test('rv32-spi-plug-snapshot', sh,
    args: [snapshot_check, uam_test_run, 'rv32-test', rv['spitest'], '1', '6535', '6539', '6540',
           '6541', '7199', '30000', '47000', '--', '-o', 'spi=1'] + plugs,
    suite: 'spi', kwargs: std)
  foreach r : [['', 'work'], ['-midway', 'midway']]
    test('restore-repeat-spi' + r[0], sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run,
      rv['spitest'], 'sym:' + r[1]] + spi + plugs + ['--fuzz-input', 'mem:0x80f00000,max=4'],
      suite: ['fuzz', 'spi'], kwargs: std)
  endforeach
  test('spi-run', sh, args: [files('runner/spi-run.sh'), uam_test_run, rv['spitest']],
    suite: ['spi', 'runner'], kwargs: std)
endif
# Calls an instrument answers (rv32-test -o calls=1, tests/firmware/callstest.c, uam/calls.h): the
# guest's own run is a row of the snapshot table above. Here the run on each backend, fuzz
# iterations restored with the handler's state, and uam-run end to end (runner/calls-run.py).
if have_rv
  calls = ['-b', 'rv32-test', '-o', 'calls=1']
  foreach mode : ['interp', 'jit']
    test('rv32-calls-' + mode, uam_test_run, args: calls + (mode == 'jit' ? ['--jit'] : [])
      + [rv['callstest']], suite: 'calls', kwargs: std)
  endforeach
  test('restore-repeat-calls', sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run,
    rv['callstest'], 'sym:work'] + calls + ['--fuzz-input', 'mem:0x80f00000,max=4'],
    suite: ['fuzz', 'calls'], kwargs: std)
  test('calls-run', python, args: [files('runner/calls-run.py'), uam_test_run, uam_mon,
    rv['callstest']], suite: ['calls', 'runner'], kwargs: std)
endif
foreach c : calls8
  foreach mode : ['interp', 'jit']
    test(c[0] + '-' + mode, uam_test_run, args: ['-b', c[1]] + c[3] + (mode == 'jit' ? ['--jit'] : [])
      + [c[2]], suite: 'calls', kwargs: std)
  endforeach
  test('restore-repeat-' + c[0], sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run, c[2],
    'at:' + c[4], '-b', c[1]] + c[3] + ['--fuzz-input', 'mem:' + c[5] + ',max=4'],
    suite: ['fuzz', 'calls'], kwargs: std)
endforeach
# A disk whose medium is changed (rv32-test -o disk=1, tests/firmware/disktest.c, uam/media.h), by
# its guest between requests and while some wait: its own run is a row of the snapshot table
# above. Here the run on each backend, alone and with --medium changes beside the guest's, those
# split by snapshots around them, fuzz iterations begun before the work and with a request in
# flight, each from the same media, and uam-run end to end (runner/disk-run.sh).
if have_rv
  disk = ['-b', 'rv32-test', '-o', 'disk=1']
  media = ['--medium', 'disk0.a=blue@3000', '--medium', 'disk0.a=@9000', '--medium', 'disk0.a=red@20011',
           '--medium', 'disk0.a=blue@61003']
  foreach mode : both
    jit = mode == 'jit' ? ['--jit'] : []
    test('rv32-disk-' + mode, uam_test_run, args: disk + jit + [rv['disktest']], suite: 'disk',
      kwargs: std)
    test('rv32-disk-medium-' + mode, uam_test_run, args: disk + media + jit + [rv['disktest']],
      suite: 'disk', kwargs: std)
  endforeach
  test('rv32-disk-medium-snapshot', sh,
    args: [snapshot_check, uam_test_run, 'rv32-test', rv['disktest'], '1', '2990', '2999', '3000',
           '3001', '8999', '30000', '61000', '--', '-o', 'disk=1'] + media,
    suite: 'disk', kwargs: std)
  foreach r : [['', 'work'], ['-midway', 'midway']]
    test('restore-repeat-disk' + r[0], sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run,
      rv['disktest'], 'sym:' + r[1]] + disk + media + ['--fuzz-input', 'mem:0x80f00000,max=4'],
      suite: ['fuzz', 'disk'], kwargs: std)
  endforeach
  test('disk-run', sh, args: [files('runner/disk-run.sh'), uam_test_run, rv['disktest'], rv['slottest']],
    suite: ['disk', 'runner'], kwargs: std)
endif
# A guest drawing with a 3D device (rv32-gfx-test, boards/gfx_test.c, firmware/gfxtest.c): the
# frames against runner/gfx_golden.txt, any sink or none, cuts in the middle of a frame, a
# recording (runner/gfx-run.sh); split by a snapshot into another process, cut anywhere and
# restored into a machine that ran past (test_cut, both clocks); fuzz iterations of one frame.
if have_rv
  gfx_elf = fw_rv['gfxtest']
  test('gfx-run', sh, args: [files('runner/gfx-run.sh'), uam_test_run, gfx_elf,
    files('runner/gfx_golden.txt')], suite: ['runner', 'gfx'], kwargs: std)
  # Its calls as a stream (--gfx), drawn again by uam-gfx-replay.
  test('gfx-stream-run', sh, args: [files('runner/gfx-stream.sh'), uam_test_run, uam_gfx_replay, gfx_elf],
    suite: ['runner', 'gfx'], kwargs: std)
  test('rv32-gfx-snapshot', sh,
    args: [snapshot_check, uam_test_run, 'rv32-gfx-test', gfx_elf, '60000', '91000', '92500',
           '200001', '330000'], suite: ['snapshot', 'gfx'], kwargs: std)
  foreach clk : [['', []], ['u', ['-o', 'clock=unit']]]
    foreach how : [['cut', []], ['ahead', ['--ahead']]]
      test(how[0] + clk[0] + '-rv32-gfx', test_cut,
        args: how[1] + ['rv32-gfx', 'rv32-gfx-test', gfx_elf] + clk[1], suite: ['cut', 'gfx'],
        kwargs: std)
    endforeach
  endforeach
  test('restore-repeat-gfx', sh, args: [files('fuzz/restore-repeat.sh'), uam_test_run, gfx_elf,
    'sym:work', '-b', 'rv32-gfx-test', '--fuzz-input', 'mem:0x80f00000,max=4'],
    suite: ['fuzz', 'gfx'], kwargs: std)
endif
# The same streams drawn with the host's GPU, where uam-gfx-view was built.
if gfx_view_ok
  subdir('gfx-view')
endif
# Harts whose caches are kept, on self-checking images made for it (kept out of the identity
# gate's table): PAE paging with global pages under three roots (firmware-x86/pae.asm), and
# four MIPS processors with three address spaces each (firmware-mips/tlbsmp.c; on the
# instruction clock and in rounds on cycle clocks). Each runs flushed and kept on each
# backend, and kept is split by a snapshot into another process, cut anywhere and restored into
# a machine that ran past (test_cut), and repeated as fuzz iterations from a begin snapshot
# near its end.
kept_rows = []   # [suite, name, board, image, arguments, --fuzz-input, begin, splits, clocks]
if have_x86
  kept_rows += [['x86', 'x86-pae', 'x86_64-ref', fw_x86['pae'], raw0, '0x80000',
    'lst:' + fw_x86_lst['pae'].full_path() + ':fuzz iterations begin', ['1000', '50001', '150000'],
    ['', 'unit']]]
endif
if have_mips
  kept_rows += [['mips', 'mips-tlbsmp', 'mips-ref', fw_mips['tlbsmp'], ['-o', 'cpus=4'], '0x80600000',
    'sym:tlb_late', ['3000', '20001', '90000'], ['unit']]]
endif
foreach r : kept_rows
  foreach caches : ['flushed', 'kept']
    foreach mode : both
      test(r[1] + '-' + caches + '-' + mode, uam_run,
        args: ['-b', r[2]] + r[4] + ['--caches', caches] + (mode == 'jit' ? ['--jit'] : []) + [r[3]],
        suite: [r[0], 'kept'], kwargs: std)
    endforeach
  endforeach
  test(r[1] + '-kept-snapshot', sh,
    args: [snapshot_check, uam_run, r[2], r[3]] + r[7] + ['--'] + r[4] + kept,
    suite: ['snapshot', 'kept'], kwargs: std)
  foreach clk : r[8]
    foreach how : [['cut', []], ['ahead', ['--ahead']]]
      test(how[0] + (clk == 'unit' ? 'u' : '') + '-' + r[1] + '-kept', test_cut,
        args: how[1] + [r[1] + '-kept', r[2], r[3]] + r[4] + kept
          + (clk == 'unit' ? ['-o', 'clock=unit'] : []),
        suite: ['cut', 'kept'], kwargs: std)
    endforeach
  endforeach
  test('restore-repeat-' + r[1], sh,
    args: [files('fuzz/restore-repeat.sh'), uam_run, r[3], r[6], '-b', r[2]] + r[4] + kept
      + ['--fuzz-input', 'mem:' + r[5] + ',max=4'],
    depends: r[0] == 'x86' ? [fw_x86_lst['pae']] : [], suite: ['fuzz', 'kept'], kwargs: std)
endforeach
# Unit-cost equivalence (REDESIGN 19.16): each of those rows on a cycle clock charging one
# cycle per instruction (-o clock=unit; on the interpreter and on the JIT's cycle form) ends
# as on the instruction clock, and the two backends to the cycle (unit/test_unit_cost.c). Not
# where calls are answered: the handler charges cycles, which the instruction clock does not
# count (uam/calls.h).
test_unit_cost = executable('test_unit_cost', 'unit/test_unit_cost.c', 'boards/test_boards.c', 'boards/spu_mfc_test.c', 'boards/iomap.c', 'boards/ppc64_spu_test.c',
  'boards/view_test.c', 'boards/copier.c',
  'boards/heap_hooks.c', 'boards/tone.c',
  'boards/card.c', 'boards/i2c_dev.c', 'boards/spi_dev.c', 'boards/disk.c',
  dependencies: core_dep)
foreach s : snapshots
  extra = []
  past = false
  foreach a : s[4]
    if past
      extra += a
    elif a == '--'
      past = true
    endif
  endforeach
  smp = false
  foreach a : extra
    smp = smp or a.startswith('cpus=') or a.startswith('spus=')
  endforeach
  if not s[0].startswith('example-') and not smp \
      and not ('clock=cycle' in extra) and not ('calls=1' in extra)
    test('cycles-' + s[0], test_unit_cost, args: [s[0], s[2], s[3]] + extra, suite: 'cycles',
      kwargs: std)
  endif
endforeach
# The gate's own footing: every row gives the same output, state and digest twice, and the
# same digest on the interpreter and the JIT.
test('identity', sh, args: [files('../tools/identity.sh'), 'self', build_root],
  suite: 'snapshot', kwargs: std)

# Block coverage: identical maps from the interpreter and the JIT (chained or not), and
# runs that end exactly as without coverage, on every ISA.
foreach c : covs
  test(c[0], sh, args: [cov_check, uam_run, c[1], c[2]] + c[3], suite: 'cov', kwargs: std)
endforeach

# The fuzz harness end to end: planted bugs found, the same on every backend, crash files
# reproduce on their own.
foreach f : fuzzes
  test(f[0], sh, args: [fuzz_check, uam_run, f[1]] + f[2], env: f[3], depends: f[4], suite: 'fuzz', kwargs: std)
endforeach
if have_rv and have_mips and have_arm and have_ppc
  test('cov-blocks', python,
    args: [files('fuzz/cov_blocks_check.py'), uam_run, build_root],
    depends: [fw_rv['fuzztarget'], fw_rv['irqtarget'], fw_mips['fuzztarget-be'], fw_arm['fuzztarget'],
              fw_arm['fuzztarget.bin'], fw_ppc['fuzztarget']]
             + (have_ppc64 ? [fw_ppc64['fuzztarget-high']] : []),
    suite: 'fuzz', kwargs: std)
endif

# Site lists, boundary files, the coverage region and the fuzz network frontend through the
# runner: lists written by tests/fuzz/mk_lists.py, and by fuzz/tools' rizin generators when
# rizin is installed (gen-check; with headless Ghidra on PATH, the Ghidra route must write
# the same files); the region read back by fuzz/tools/cov_region.py and an independent
# reader; sessions with fuzz/tools/fuzz_brain.py (every power schedule, a dictionary find);
# the protocol frame by frame against a scripted brain (tests/fuzz/fake_brain.py), SPARSE
# replies included; and a parallel campaign through fuzz/tools/fuzz_launch.py.
foreach kind, rows : lists
  foreach l : rows
    test(kind + '-' + l[0], sh,
      args: [files('fuzz/' + kind + '-check.sh'), uam_run, l[1], l[2]],
      env: l.get(3, {}), suite: 'fuzz-lists',
      kwargs: kind == 'formats' or kind == 'gen' ? std : alone)
  endforeach
endforeach

# The cross-ISA benchmark (tests/bench, a meson project of its own that tools/xbench.sh
# configures and builds): bench checks every guest build, with the interpreter and the
# JIT, against the host build in two rounds; the xbench target times them
# (-Dxbench_args="--per-kernel" for each kernel on its own).
xbench_env = {
  'RISCV_CROSS': get_option('riscv_cross'),
  'MIPS_CROSS': get_option('mips_cross'),
  'MIPSEL_CROSS': get_option('mipsel_cross'),
  'ARM_CROSS': get_option('arm_cross'),
  'PPC_CROSS': get_option('ppc_cross'),
  'AVR_CROSS': get_option('avr_cross'),
  'AVR32_CROSS': get_option('avr32_cross'),
  'XTENSA_LX106_CROSS': get_option('xtensa_lx106_cross'),
  'XTENSA_LX6_CROSS': get_option('xtensa_lx6_cross'),
  'XTENSA_LX7_CROSS': get_option('xtensa_lx7_cross'),
  'SDCC': get_option('sdcc'),
  'SDASZ80': get_option('sdasz80'),
}
xbench = [files('../tools/xbench.sh'), '--run', uam_run, '--out', build_root / 'firmware-bench']
test('xbench-check', sh, args: xbench + ['--check'], env: xbench_env, suite: 'bench', kwargs: alone)
# xbench_args is read as shell words, so a list can be quoted: -Dxbench_args='--variants "rv32 x86"'
run_target('xbench',
  command: [sh, '-c', '''eval 'exec sh "$@"' "$XBENCH_ARGS"''', 'sh', xbench],
  env: xbench_env + {'XBENCH_ARGS': get_option('xbench_args')})

# The JIT differential test at length: -Djitdiff_blocks random blocks per seed, several seeds.
run_target('jitdiff-soak',
  command: [sh, '-ec', '''
    t=$1 n=$2
    "$t" "$n" 1
    "$t" "$n" 2
    "$t" "$n" 3
    UAM_JIT_REGS=1 "$t" "$n" 4
    UAM_JIT_REGS=2 "$t" "$n" 5
    for l in 0 1 2 3 4; do UAM_JIT_VNATIVE=$l "$t" "$n" 1$l; done
    ''', 'sh', test_jitdiff, get_option('jitdiff_blocks').to_string()])
