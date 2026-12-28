# The bare-metal 64-bit PowerPC self-test and the multiprocessor one: big-endian code for the ELFv2 ABI (which has no
# function descriptors, so that a function's address is its code's), from any 64-bit GCC for
# PowerPC of either byte order: the one of -Dppc_cross where it makes 64-bit code (the
# default does), and none otherwise.

have_ppc64 = have_ppc and run_command(ppc_gcc, '-m64', '-mbig-endian', '-mabi=elfv2', '-E', '-x', 'c',
  '/dev/null', check: false).returncode() == 0
fw_ppc64 = {}

if have_ppc64
  ppc64_dir = meson.current_source_dir()
  ppc64_flags = ['-m64', '-mbig-endian', '-mabi=elfv2', '-mcpu=powerpc64', '-mno-altivec', '-mno-vsx',
    '-mcmodel=medium', '-O2', '-g', '-std=gnu11', '-Wall', '-Wextra', '-ffreestanding', '-fno-builtin',
    '-fno-pic', '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
    '-nostdlib', '-nostartfiles', '-Wa,-mregnames',
    '-static', '-no-pie', '-Wl,--build-id=none', '-Wl,--no-warn-rwx-segments']
  foreach name, start : {'selftest': 'start.S', 'smptest': 'smpstart.S'}
    fw_ppc64 += {name: custom_target('ppc64-' + name,
      output: name + '.elf',
      input: files(start, name + '.c'),
      depend_files: files('link.ld', '../smp/smp_test.h'),
      command: [ppc_gcc, ppc64_flags, '-Wl,-T,' + ppc64_dir / 'link.ld', '@INPUT@', '-o', '@OUTPUT@'])}
  endforeach
  foreach name, t : fw_ppc64
    firmware_all += t
  endforeach
endif
