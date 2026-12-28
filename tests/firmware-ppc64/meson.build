# The bare-metal 64-bit PowerPC self-test: big-endian code for the ELFv2 ABI (which has no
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
  fw_ppc64 += {'selftest': custom_target('ppc64-selftest',
    output: 'selftest.elf',
    input: files('start.S', 'selftest.c'),
    depend_files: files('link.ld'),
    command: [ppc_gcc, ppc64_flags, '-Wl,-T,' + ppc64_dir / 'link.ld', '@INPUT@', '-o', '@OUTPUT@'])}
  foreach name, t : fw_ppc64
    firmware_all += t
  endforeach
endif
