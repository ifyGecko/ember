# The bare-metal 32-bit PowerPC self-test (classic and Book E), the fuzz target, the
# multiprocessor self-test and the vector facility's. Any GCC for PowerPC works: a 32-bit one
# (-Dppc_cross=powerpc-linux-gnu-) or, by default, the 64-bit little-endian one told to
# make 32-bit big-endian code.

ppc_gcc = find_program(get_option('ppc_cross') + 'gcc', required: false)
have_ppc = ppc_gcc.found()
fw_ppc = {}

if have_ppc
  ppc_dir = meson.current_source_dir()
  ppc_objdump = find_program(get_option('ppc_cross') + 'objdump')
  ppc_flags = ['-m32', '-mbig-endian', '-mcpu=powerpc', '-mno-altivec', '-mno-vsx', '-msdata=none', '-G0',
    '-O2', '-g', '-std=gnu11', '-Wall', '-Wextra', '-ffreestanding', '-fno-builtin', '-fno-pic',
    '-fno-stack-protector', '-fno-unwind-tables', '-fno-asynchronous-unwind-tables',
    '-nostdlib', '-nostartfiles', '-Wa,-mregnames',
    '-static', '-no-pie', '-Wl,--build-id=none', '-Wl,--no-warn-rwx-segments']
  # image: [source, start code, link script, extra flags]; selftest-booke is the same
  # self-test for the Book E model (ppc-ref -o model=booke), vectest the vector facility's
  # (ppc-ref -o altivec=1); the compiler must not use vector instructions of its own choice.
  foreach name, v : {
    'selftest': ['selftest', 'start.S', 'link.ld', []],
    'selftest-booke': ['selftest', 'start-booke.S', 'link-booke.ld', ['-DPPC_BOOKE', '-Wa,-many']],
    'fuzztarget': ['fuzztarget', 'start.S', 'link.ld', []],
    'smptest': ['smptest', 'smpstart.S', 'link.ld', []],
    'vectest': ['vectest', 'start.S', 'link.ld', ['-maltivec', '-mabi=altivec', '-fno-tree-vectorize']],
  }
    fw_ppc += {name: custom_target('ppc-' + name,
      output: name + '.elf',
      input: files(v[1], v[0] + '.c'),
      depend_files: files(v[2], '../fuzz/fuzztarget.h', '../smp/smp_test.h'),
      command: [ppc_gcc, ppc_flags, v[3], '-Wl,-T,' + ppc_dir / v[2], '@INPUT@', '-o', '@OUTPUT@'])}
  endforeach
  foreach name : ['selftest', 'selftest-booke', 'vectest']
    firmware_all += custom_target('ppc-' + name + '-dis',
      output: name + '.dis', input: fw_ppc[name], capture: true,
      command: [ppc_objdump, '-d', '@INPUT@'])
  endforeach
  # The operating-system images (os_fw in tests/meson.build), for ppc-ref.
  foreach name, expect : os_fw_expect
    fw_ppc += {name: custom_target('ppc-' + name,
      output: name + '.elf', input: [files('../bench/os-ppc.S', '../bench/os.c'), expect],
      depend_files: files('../bench/os-ppc.ld'),
      command: [ppc_gcc, '-m32', '-mbig-endian', '-mcpu=powerpc', '-mno-altivec', '-mno-vsx', '-msdata=none',
        '-G0', '-Wa,-mregnames', '-msoft-float', os_fw_cflags, os_fw[name], '-include', '@INPUT2@',
        '-Wl,-T,' + ppc_dir / '../bench/os-ppc.ld', '@INPUT0@', '@INPUT1@', '-o', '@OUTPUT@'])}
  endforeach
  # The same image without its ELF wrapper, for the raw-image path (--raw-base, --entry).
  fw_ppc += {'fuzztarget.bin': custom_target('ppc-fuzztarget-bin',
    output: 'fuzztarget.bin', input: fw_ppc['fuzztarget'],
    command: [find_program(get_option('ppc_cross') + 'objcopy'), '-O', 'binary', '@INPUT@', '@OUTPUT@'])}
  foreach name, t : fw_ppc
    firmware_all += t
  endforeach
endif
