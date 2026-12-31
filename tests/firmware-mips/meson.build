# The bare-metal MIPS32 self-test, fuzz target and multiprocessor self-test, one ELF per
# endianness, and the MIPS32 machine of rv32-mips-pair-test.

mips_be_gcc = find_program(get_option('mips_cross') + 'gcc', required: false)
mips_el_gcc = find_program(get_option('mipsel_cross') + 'gcc', required: false)
have_mips = mips_be_gcc.found() and mips_el_gcc.found()
fw_mips = {}

if have_mips
  mips_dir = meson.current_source_dir()
  mips_flags = ['-march=mips32r2', '-mabi=32',
    '-O2', '-g', '-std=gnu11', '-Wall', '-Wextra', '-ffreestanding', '-fno-builtin', '-fno-pic',
    '-mno-abicalls', '-fno-stack-protector', '-nostdlib', '-nostartfiles', '-G0',
    '-static', '-no-pie', '-Wl,-T,' + mips_dir / 'link.ld', '-Wl,--build-id=none']
  foreach end, tools : {
    'be': [mips_be_gcc, '-EB', get_option('mips_cross')],
    'el': [mips_el_gcc, '-EL', get_option('mipsel_cross')],
  }
    foreach name, start : {'selftest': 'start.S', 'fuzztarget': 'start.S', 'smptest': 'smpstart.S'}
      fw_mips += {name + '-' + end: custom_target('mips-' + name + '-' + end,
        output: name + '-' + end + '.elf',
        input: files(start, name + '.c'),
        depend_files: files('link.ld', '../fuzz/fuzztarget.h', '../smp/smp_test.h'),
        command: [tools[0], tools[1], mips_flags, '@INPUT@', '-o', '@OUTPUT@'])}
    endforeach
    firmware_all += custom_target('mips-selftest-' + end + '-dis',
      output: 'selftest-' + end + '.dis', input: fw_mips['selftest-' + end], capture: true,
      command: [find_program(tools[2] + 'objdump'), '-d', '@INPUT@'])
  endforeach
  # Several processors with a TLB and address spaces each, for kept harts (tlbsmp.c).
  fw_mips += {'tlbsmp': custom_target('mips-tlbsmp',
    output: 'tlbsmp-be.elf', input: files('tlbstart.S', 'tlbsmp.c'), depend_files: files('link.ld'),
    command: [mips_be_gcc, '-EB', mips_flags, '-Wl,--no-warn-rwx-segments', '@INPUT@', '-o', '@OUTPUT@'])}
  # Copiers behind the processor's TLB (../view/view_test.h).
  fw_mips += {'viewtest': custom_target('mips-viewtest',
    output: 'viewtest-be.elf', input: files('start.S', 'viewtest.c'),
    depend_files: files('link.ld', '../view/view_test.h'),
    command: [mips_be_gcc, '-EB', mips_flags, '-Wl,--no-warn-rwx-segments', '@INPUT@', '-o', '@OUTPUT@'])}
  # The MIPS32 machine of rv32-mips-pair-test (tests/firmware/pair.h), big-endian, with
  # tests/mixed's entry and link script (kseg0 0x80020000: its RAM is at physical 0).
  fw_mips += {'pairtest': custom_target('mips-pairtest',
    output: 'pairtest-mips.elf',
    input: files('../mixed/mips-start.S', 'pairtest.c'),
    depend_files: files('../mixed/mips.ld', '../firmware/pair.h'),
    command: [mips_be_gcc, '-EB', '-march=mips32r2', '-mabi=32', '-O2', '-g', '-std=gnu11',
      '-Wall', '-Wextra', '-ffreestanding', '-fno-builtin', '-fno-pic', '-mno-abicalls',
      '-fno-stack-protector', '-nostdlib', '-nostartfiles', '-G0', '-static', '-no-pie',
      '-Wl,-T,' + mips_dir / '../mixed/mips.ld', '-Wl,--build-id=none', '@INPUT@', '-o',
      '@OUTPUT@'])}
  # The operating-system images (os_fw in tests/meson.build), big-endian, for mips-ref.
  foreach name, expect : os_fw_expect
    fw_mips += {name: custom_target('mips-' + name,
      output: name + '.elf', input: [files('../bench/os-mips.S', '../bench/os.c'), expect],
      depend_files: files('../bench/os-mips.ld'),
      command: [mips_be_gcc, '-march=mips32r2', '-mabi=32', '-mno-abicalls', '-G0', '-EB', os_fw_cflags,
        os_fw[name], '-include', '@INPUT2@', '-Wl,-T,' + mips_dir / '../bench/os-mips.ld', '@INPUT0@',
        '@INPUT1@', '-o', '@OUTPUT@'])}
  endforeach
  # The same image without its ELF wrapper, for the raw-image path (--raw-base, --entry).
  fw_mips += {'fuzztarget-be.bin': custom_target('mips-fuzztarget-be-bin',
    output: 'fuzztarget-be.bin', input: fw_mips['fuzztarget-be'],
    command: [find_program(get_option('mips_cross') + 'objcopy'), '-O', 'binary', '@INPUT@', '@OUTPUT@'])}
  foreach name, t : fw_mips
    firmware_all += t
  endforeach
endif
