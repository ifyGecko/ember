# The bare-metal 64-bit PowerPC self-test, translation's (mmutest; switch is its two
# processes alone, for timing), the multiprocessor one (smptest-mmu: with translation on),
# the vector facility's (../firmware-ppc/vectest.c as 64-bit code) and the fuzz target, below
# 4 GiB and, but for its vectors, above (fuzztarget-high): big-endian code for the ELFv2 ABI
# (which has no function descriptors, so that a function's address is its code's), from any
# 64-bit GCC for PowerPC of either byte order: the one of -Dppc_cross where it makes 64-bit code (the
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
  # image: [source, start code, extra flags, link script (link.ld)]
  foreach name, v : {
    'selftest': ['selftest.c', 'start.S', []],
    'mmutest': ['mmutest.c', 'start.S', []],
    'switch': ['mmutest.c', 'start.S', ['-DSWITCH_ROUNDS=200000']],
    'smptest': ['smptest.c', 'smpstart.S', []],
    'smptest-mmu': ['smptest.c', 'smpstart.S', ['-DSMP_TRANSLATED']],
    'vectest': ['../firmware-ppc/vectest.c', 'start.S',
      ['-maltivec', '-mabi=altivec', '-fno-tree-vectorize', '-I' + ppc64_dir]],
    'fuzztarget': ['../firmware-ppc/fuzztarget.c', 'start.S', []],
    'fuzztarget-high': ['../firmware-ppc/fuzztarget.c', 'start.S', ['-DHIGH_IMAGE'], 'link-high.ld'],
  }
    fw_ppc64 += {name: custom_target('ppc64-' + name,
      output: name + '.elf',
      input: files(v[1], v[0]),
      depend_files: files('link.ld', 'link-high.ld', 'mmu.h', '../smp/smp_test.h', '../fuzz/fuzztarget.h'),
      command: [ppc_gcc, ppc64_flags, v[2], '-Wl,-T,' + ppc64_dir / v.get(3, 'link.ld'), '@INPUT@', '-o', '@OUTPUT@'])}
  endforeach
  # The operating-system images (os_fw, tests/meson.build).
  foreach name, expect : os_fw_expect
    fw_ppc64 += {name: custom_target('ppc64-' + name,
      output: name + '.elf',
      input: [files('../bench/os-ppc64.S', '../bench/os.c'), expect],
      depend_files: files('../bench/os-ppc64.ld', 'mmu.h'),
      command: [ppc_gcc, '-m64', '-mbig-endian', '-mabi=elfv2', '-mcmodel=medium', '-mcpu=powerpc64',
        '-mno-altivec', '-mno-vsx', '-msoft-float', '-Wa,-mregnames', os_fw_cflags, os_fw[name],
        '-include', '@INPUT2@', '-Wl,-T,' + src_root / 'tests/bench/os-ppc64.ld', '@INPUT0@', '@INPUT1@',
        '-o', '@OUTPUT@'])}
  endforeach
  # The fuzz target without its ELF wrapper, for the raw-image path (--raw-base, --entry).
  fw_ppc64 += {'fuzztarget.bin': custom_target('ppc64-fuzztarget-bin',
    output: 'fuzztarget.bin', input: fw_ppc64['fuzztarget'],
    command: [find_program(get_option('ppc_cross') + 'objcopy'), '-O', 'binary', '@INPUT@', '@OUTPUT@'])}
  foreach name, t : fw_ppc64
    firmware_all += t
  endforeach
endif
