# UAM firmware emulator (ember) - top-level build.
#
#   meson setup build            configure (once); options: meson_options.txt, `meson configure build`
#   meson compile -C build       build/uam-run, build/uam-link-hub and the libraries
#   meson test -C build          the whole test suite (tests/meson.build lists the suites)
#   meson test -C build --suite unit      one suite on its own
#   meson install -C build       headers, libraries, uam-run, uam-link-hub and uam.pc under --prefix
#
# Out-of-tree use (README.md, "Building a board on ember"): a board project consumes ember
# as a meson subproject - `dependency('uam')` with subprojects/ember.wrap pinning a
# revision - or, installed, through pkg-config (`uam`).
#
# Libraries, one per module group (each is also contained in libuam.a):
#   libuam-core.a     IR, bus, scheduler, signals/chardev/netdev plumbing, links (ports,
#                     nodes, the hub), executor, analysis passes, loader, machine, world
#   libuam-riscv.a    RISC-V ISA module
#   libuam-mips.a     MIPS32 ISA module (its FPU computes on libuam-fp.a)
#   libuam-arm.a      ARM (AArch32) ISA module
#   libuam-ppc.a      PowerPC ISA module, 32- and 64-bit (its FPU computes on libuam-fp.a)
#   libuam-x86.a      x86-64 ISA module
#   libuam-avr.a      8-bit AVR ISA module       libuam-avr32.a  AVR32 (A and B) ISA module
#   libuam-pic.a      8-bit PIC ISA module
#   libuam-mcs51.a    8051 (MCS-51) ISA module   libuam-m6502.a  6502 (NMOS, 2A03, 65C02) ISA module
#   libuam-z80.a      Z80 ISA module
#   libuam-xtensa.a   Xtensa (LX106, LX6, LX7; little- and big-endian) ISA module (its FPU
#                     computes on libuam-fp.a)
#   libuam-spu.a      SPU (Synergistic Processor Unit) ISA module (its floating point computes
#                     on libuam-fp.a)
#   libuam-fp.a       the software float core (uam/fp.h; integer arithmetic only)
#   libuam-gfx.a      3D drawing for device models (uam/gfx.h, docs/gfx.md)
#   libuam-devices.a  stock device models        libuam-boards.a stock boards (rv32-ref, mips-ref, ...)
#   libuam-fuzz.a     the fuzz harness and its frontends (fuzz/)
#   libuam-host.a     host backends, links to hubs in other processes, gdb stub, the stock
#                     runner (uam_run_main; uses libuam-fuzz)

project('ember', 'c',
  version: '0.2',
  meson_version: '>= 1.1',
  default_options: [
    'c_std=c11',
    'warning_level=2',          # -Wall -Wextra
    'werror=true',
    'buildtype=debugoptimized', # -O2 -g
    'default_library=static',
    'b_staticpic=false',
  ],
)

cc = meson.get_compiler('c')

# Required flags, always applied (to ember's own sources only, also as a subproject).
# _DEFAULT_SOURCE is glibc's (and musl's) name for the BSD and SVID extensions on top of
# C11; Darwin's headers hide theirs (cfmakeraw, MAP_ANON, ...) whenever a file asks for a
# POSIX level unless _DARWIN_C_SOURCE is defined.
platform_args = host_machine.system() == 'darwin' ? ['-D_DARWIN_C_SOURCE'] : []
add_project_arguments('-D_DEFAULT_SOURCE', platform_args,
  cc.get_supported_arguments('-Wshadow', '-Wstrict-prototypes', '-Wmissing-prototypes'),
  language: 'c')
# The sanitizers of this build as one string ("none", "address,undefined", ...): meson 1.8
# made b_sanitize an array. sanitized: any sanitizer (the tests' time-bound checks and
# speed figures do not hold in such a build).
b_sanitize = get_option('b_sanitize')
if meson.version().version_compare('>=1.8')
  b_sanitize = b_sanitize.length() > 0 ? ','.join(b_sanitize) : 'none'
endif
sanitized = b_sanitize != 'none'
# A ThreadSanitizer build (-Db_sanitize=thread): gcc warns at each atomic_thread_fence that
# TSan does not model fences (-Wtsan), which werror makes an error; the fences stay (they are
# what the code needs), so the warning is off in such a build. TSan sees the atomic
# accesses, not what a fence orders: a report on data a fence publishes (the coverage
# region's seqlock, the host wait) needs reading against the fence.
if b_sanitize.contains('thread')
  add_project_arguments(cc.get_supported_arguments('-Wno-tsan'), language: 'c')
endif

# include/: what boards, devices, ISA modules and tools include (uam_inc, installed).
# src/include/: the core's headers (layouts), not installed; only the core's own targets
# add them (core_inc): the core, the executor, in-tree ISA modules, the host loop, unit tests.
uam_inc = include_directories('include')
core_inc = include_directories('include', 'src/include')
# macOS: the tap backend is a vmnet segment (src/host/netdev_backends.c).
# The threaded runner's workers (src/machine/threaded_runner.c).
host_deps = [dependency('threads')]
if host_machine.system() == 'darwin'
  host_deps += dependency('appleframeworks', modules: ['vmnet'])
endif

# One list per module, mirroring the dependency rules in docs/architecture.md.
ir_src = files('src/ir/builder.c', 'src/ir/verify.c', 'src/ir/print.c', 'src/ir/opt.c', 'src/ir/pass.c')
core_src = files('src/core/common.c', 'src/core/bus.c', 'src/core/sched.c', 'src/core/chardev.c',
  'src/core/netdev.c', 'src/core/input.c', 'src/core/state.c', 'src/core/link.c',
  'src/core/link_hub.c', 'src/core/regs.c', 'src/core/regs_names.c', 'src/core/xq.c',
  'src/core/hostwait.c')
exec_src = files('src/exec/interp.c', 'src/exec/tcache.c', 'src/exec/run.c', 'src/exec/cpu.c',
  'src/exec/jit.c', 'src/exec/jit_x86.c', 'src/exec/jit_a64.c', 'src/exec/coverage.c',
  'src/exec/jit_vop.c', 'src/exec/jit_x86_vop.c', 'src/exec/jit_a64_vop.c',
  'src/exec/cmp.c', 'src/exec/frames.c', 'src/exec/vop.c', 'src/exec/spin.c', 'src/exec/interp_cycles.c',
  'src/exec/run_cycles.c', 'src/exec/interp_bus.c',
  'src/exec/bus_timing.c', 'src/exec/stepped.c', 'src/exec/call.c')
analysis_src = files('analysis/cov.c', 'analysis/cmp.c', 'analysis/frames.c')
loader_src = files('src/loader/loader.c')
machine_src = files('src/machine/machine.c', 'src/machine/world.c', 'src/machine/world_link.c',
  'src/machine/turn_runner.c', 'src/machine/threaded_runner.c', 'src/machine/crossing.c',
  'src/machine/backend.c', 'src/machine/record.c',
  'src/machine/handles.c', 'src/machine/clock_node.c', 'src/machine/seal.c', 'src/machine/wire.c', 'src/machine/remote.c', 'src/machine/port.c', 'src/machine/snapshot.c', 'src/machine/guard.c',
  'src/machine/frames.c', 'src/machine/heap.c', 'src/machine/uninit.c', 'src/machine/rules.c',
  'src/machine/wait.c', 'src/machine/mmio_rule.c', 'src/machine/instrument.c', 'src/machine/calls.c', 'src/machine/name.c',
  'src/machine/coverage.c', 'src/machine/hart_tools.c', 'src/machine/reset_domain.c',
  'src/machine/change.c', 'src/machine/slot.c', 'src/machine/media.c',
  'src/machine/positions.c', 'src/machine/i2c.c',
  'src/machine/spi.c', 'src/machine/dma_map.c', 'src/machine/input_tool.c')
# The software float core (uam/fp.h): IEEE 754 binary32, binary64 and the x87's 80-bit
# format in integer arithmetic; it needs nothing of the rest of ember. fp_call.c is its
# entry points for the F profile's ops (src/include/uam/fp_call.h), which the executor calls.
fp_src = files('src/fp/fp_core.c', 'src/fp/fp_conv.c', 'src/fp/fp_arch.c', 'src/fp/fp_elem.c',
  'src/fp/fp_xr.c', 'src/fp/fp_call.c')
# The core is integer arithmetic: where the compiler can, it is told so, and a
# floating-point type in it then does not compile (tests/fp/no-host-float.sh checks the
# objects as well, for a compiler that accepts the flag and calls a library instead).
fp_args = cc.get_supported_arguments('-mgeneral-regs-only')
# 3D drawing (uam/gfx.h): surfaces, clipping and the reference rasteriser, in the host's
# binary32 under rules that give the same bits on every host (src/gfx/gfx_int.h). These flags
# are two of the rules, so a compiler without them is refused; they come after a builder's
# c_args, in this order (clang's -fno-fast-math puts the contraction default back).
gfx_src = files('src/gfx/codec.c', 'src/gfx/surface.c', 'src/gfx/draw.c', 'src/gfx/vertex.c', 'src/gfx/raster.c',
  'src/gfx/ir.c', 'src/gfx/exec.c', 'src/gfx/elem.c', 'src/gfx/tex.c', 'src/gfx/output.c',
  'src/gfx/stream.c', 'src/gfx/capture.c', 'src/gfx/reader.c')
gfx_args = ['-fno-fast-math', '-ffp-contract=off']
foreach a : gfx_args
  if not cc.has_argument(a)
    error('src/gfx needs a compiler that takes ' + a)
  endif
endforeach

modules = {
  'core': ir_src + core_src + exec_src + analysis_src + loader_src + machine_src,
  'riscv': files('isa/riscv/rv_lift.c', 'isa/riscv/rv_system.c'),
  'mips': files('isa/mips32/mips_lift.c', 'isa/mips32/mips_system.c', 'isa/mips32/mips16.c',
    'isa/mips32/mips_umips.c', 'isa/mips32/mips_fpu.c', 'isa/mips32/mips_dsp.c'),
  'arm': files('isa/arm/arm_lift.c', 'isa/arm/arm_thumb.c', 'isa/arm/arm_system.c'),
  'x86': files('isa/x86/x86_decode.c', 'isa/x86/x86_lift.c',
    'isa/x86/x86_lift_ops.c', 'isa/x86/x86_lift0f.c', 'isa/x86/x86_string.c', 'isa/x86/x86_sse.c',
    'isa/x86/x86_sse_ops.c', 'isa/x86/x86_sse_fp.c', 'isa/x86/x86_x87.c',
    'isa/x86/x86_helpers.c',
    'isa/x86/x86_mmu.c', 'isa/x86/x86_seg.c', 'isa/x86/x86_msr.c', 'isa/x86/x86_smm.c',
    'isa/x86/x86_gdb.c', 'isa/x86/x86_system.c', 'isa/x86/x86_task.c'),
  'ppc': files('isa/ppc32/ppc_lift.c', 'isa/ppc32/ppc_fpu.c', 'isa/ppc32/ppc_mmu.c',
    'isa/ppc32/ppc64_mmu.c', 'isa/ppc32/ppc_booke.c', 'isa/ppc32/ppc_vec.c', 'isa/ppc32/ppc_vec_ops.c', 'isa/ppc32/ppc_vec_fp.c',
    'isa/ppc32/ppc_system.c'),
  'avr': files('isa/avr8/avr_lift.c', 'isa/avr8/avr_system.c', 'isa/avr8/avr_des.c'),
  'avr32': files('isa/avr32/avr32_lift.c', 'isa/avr32/avr32_dec.c', 'isa/avr32/avr32_dsp.c',
    'isa/avr32/avr32_system.c'),
  'pic': files('isa/pic8/pic_lift.c', 'isa/pic8/pic_system.c'),
  'mcs51': files('isa/mcs51/mcs51_lift.c', 'isa/mcs51/mcs51_system.c'),
  'm6502': files('isa/m6502/m6502_lift.c', 'isa/m6502/m6502_system.c'),
  'z80': files('isa/z80/z80_lift.c', 'isa/z80/z80_system.c'),
  'xtensa': files('isa/xtensa/xtensa_decode.c', 'isa/xtensa/xtensa_lift.c',
    'isa/xtensa/xtensa_system.c', 'isa/xtensa/xtensa_fpu.c'),
  'spu': files('isa/spu/spu_decode.c', 'isa/spu/spu_lift.c',
    'isa/spu/spu_chan.c', 'isa/spu/spu_fp.c', 'isa/spu/spu_system.c'),
  'fp': fp_src,
  'gfx': gfx_src,
  'devices': files('devices/clint.c', 'devices/plic.c', 'devices/uart16550.c',
    'devices/test_finisher.c', 'devices/unknown_mmio.c', 'devices/unimp.c', 'devices/virtio_net.c',
    'devices/gic.c', 'devices/i8259.c', 'devices/i8254.c',
    'devices/mc146818.c', 'devices/lapic.c', 'devices/ioapic.c', 'devices/pci.c',
    'devices/ata_core.c', 'devices/ahci.c', 'devices/ide.c', 'devices/nvme.c',
    'devices/cfi_flash.c', 'devices/pc_misc.c', 'devices/acpi_pm.c', 'devices/ipi.c',
    'devices/i8237.c', 'devices/vga.c', 'devices/vga_present.c', 'devices/fdc.c', 'devices/lpt.c', 'devices/i8042.c',
    'devices/hpet.c', 'devices/gptimer.c', 'devices/avr32_intc.c', 'devices/mcs51_timer.c',
    'devices/mcs51_serial.c', 'devices/mcs51_port.c', 'devices/pic32_intc.c', 'devices/z80_ctc.c',
    'devices/scanout_present.c', 'devices/gfx_capture.c', 'devices/spu_mfc.c'),
  'boards': files('boards/rv32_ref.c', 'boards/mips_ref.c', 'boards/arm_ref.c',
    'boards/x86_64_ref.c', 'boards/ppc_ref.c', 'boards/ppc64_ref.c', 'boards/avr_ref.c',
    'boards/avr32_ref.c',
    'boards/pic_ref.c', 'boards/mcs51_ref.c', 'boards/pic32_ref.c', 'boards/m6502_ref.c',
    'boards/z80_ref.c', 'boards/xtensa_ref.c', 'boards/spu_ref.c', 'boards/stock.c', 'boards/mmio_rules.c'),
  'fuzz': files('fuzz/harness.c', 'fuzz/frontend_replay.c', 'fuzz/stock_exts.c',
    'fuzz/cov_scheme.c', 'fuzz/site_list.c', 'fuzz/cov_cli.c', 'fuzz/frontend_net.c',
    'fuzz/cov_region.c', 'fuzz/mutate.c', 'fuzz/campaign.c', 'fuzz/i2s.c'),
  'host': files('src/host/chardev_backends.c', 'src/host/netdev_backends.c',
    'src/host/blockdev_file.c', 'src/host/video_backends.c', 'src/host/audio_backends.c',
    'src/host/gfx_backends.c',
    'src/host/media_sink.c', 'src/host/link_adapters.c', 'src/host/link_wire.c',
    'src/host/script_text.c', 'src/host/input_script.c', 'src/debug/gdbstub.c',
    'src/debug/debug.c',
    'src/monitor/monitor.c', 'src/monitor/monitor_inspect.c',
    'src/monitor/monitor_instr.c', 'src/monitor/monitor_state.c',
    'src/monitor/monitor_io.c',
    'src/runner/runner.c', 'src/runner/trace.c', 'src/runner/plug.c',
    'src/runner/prefix.c'),
}

# The modules outside the core: built with include/ alone, as an outside board would be.
outside_modules = ['devices', 'boards', 'fuzz', 'host', 'fp', 'gfx']
# Compiler arguments of one module's own sources.
module_args = {'fp': fp_args, 'gfx': gfx_args}
# The core's part of an outside module (the host loop is the core's side of the host
# bridge): compiled with the core's headers, archived into that module's library.
core_parts = {
  'host': files('src/host/hostloop.c'),
}

# Every source is compiled once: each module library is built from its sources, and
# libuam.a is made of the same objects. module_libs names each module's library (the
# tests reach libuam-fp.a by it).
uam_objects = []
module_libs = {}
foreach name, src : modules
  part_objects = []
  if name in core_parts
    part_objects = static_library('uam-' + name + '-core', core_parts[name],
      include_directories: core_inc).extract_all_objects(recursive: false)
  endif
  module_lib = static_library('uam-' + name, src,
    objects: part_objects,
    include_directories: name in outside_modules ? uam_inc : core_inc,
    c_args: module_args.get(name, []),
    install: true)
  module_libs += {name: module_lib}
  uam_objects += module_lib.extract_all_objects(recursive: false)
  if name in core_parts
    uam_objects += part_objects
  endif
endforeach

libuam = static_library('uam',
  objects: uam_objects,
  include_directories: uam_inc,
  install: true)

# What an out-of-tree project links: `dependency('uam')` resolves to this when ember is
# its subproject (subprojects/ember.wrap: `[provide] uam = uam_dep`).
uam_dep = declare_dependency(
  link_with: libuam,
  include_directories: uam_inc,
  dependencies: host_deps,
  version: meson.project_version())
meson.override_dependency('uam', uam_dep)

uam_run = executable('uam-run', 'tools/uam-run.c',
  dependencies: uam_dep,
  install: true)

uam_link_hub = executable('uam-link-hub', 'tools/uam-link-hub.c',
  dependencies: uam_dep,
  install: true)

# What a stream of 3D calls (uam-run --gfx SINK) shows, drawn by the reference rasteriser.
uam_gfx_replay = executable('uam-gfx-replay', 'tools/uam-gfx-replay.c',
  dependencies: uam_dep,
  install: true)

# The same stream drawn with the host's GPU, where its libraries are (-Dgfx_view).
subdir('tools/gfx-view')

# The monitor's client (uam-run --monitor SPEC); it needs nothing of libuam.
uam_mon = executable('uam-mon', 'tools/uam-mon.c',
  install: true)

install_subdir('include/uam', install_dir: get_option('includedir'))

# uam.pc for an installed ember (and build/meson-uninstalled/uam-uninstalled.pc for a
# build tree).
import('pkgconfig').generate(libuam,
  name: 'uam',
  filebase: 'uam',
  description: 'UAM firmware emulator library',
  libraries: host_deps)

# The tests, their firmware and their check targets: only in ember's own build.
if get_option('tests') and not meson.is_subproject()
  subdir('tests')
endif
