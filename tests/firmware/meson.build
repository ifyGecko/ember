# The bare-metal RV32IMAC images: the self-test, the network test, the fuzz targets, the
# multiprocessor self-test, the scripted-console test, the reset domain test, the RV32
# machines of the test boards of several machines (pairtest.c, and fuzzpair.c for the fuzz
# harness on one), a machine that sleeps until console input comes (echotest.c), a
# guest reading an 8042 keyboard controller (kbdtest.c), one moving windows at run time
# (windowtest.c), one changing what is in a slot (slottest.c), one driving an I2C bus
# (i2ctest.c), one an SPI bus (spitest.c), one a disk (disktest.c),
# one that calls (callstest.c), a fuzz target driven by input events (eventtest.c) and one drawing with a 3D device (gfxtest.c).
# Any riscv64 GCC works (rv64 toolchains build rv32 freestanding code fine).

rv_prefixes = get_option('riscv_cross') != '' ? [get_option('riscv_cross')] : [
  'riscv64-unknown-elf-', 'riscv64-linux-gnu-', 'riscv32-unknown-elf-', 'riscv64-elf-']
rv_prefix = rv_prefixes[0]
rv_gcc = find_program(rv_prefix + 'gcc', required: false)
foreach p : rv_prefixes
  if not rv_gcc.found()
    rv_gcc = find_program(p + 'gcc', required: false)
    rv_prefix = p
  endif
endforeach
have_rv = rv_gcc.found()
fw_rv = {}

if have_rv
  rv_objdump = find_program(rv_prefix + 'objdump')
  rv_dir = meson.current_source_dir()
  rv_flags = ['-march=rv32imac_zicsr_zifencei', '-mabi=ilp32', '-mcmodel=medany',
    '-O2', '-g', '-std=gnu11', '-Wall', '-Wextra', '-ffreestanding', '-fno-builtin',
    '-fno-pic', '-fno-stack-protector', '-nostdlib', '-nostartfiles',
    '-static', '-T', rv_dir / 'link.ld', '-Wl,--build-id=none']
  foreach name, start : {
    'selftest': 'start.S', 'nettest': 'start.S', 'fuzztarget': 'start.S',
    'irqtarget': 'start.S', 'heaptarget': 'start.S', 'consoletest': 'start.S',
    'smptest': 'smpstart.S', 'linktest': 'start.S', 'domaintest': 'smpstart.S',
    'echotest': 'start.S', 'kbdtest': 'start.S', 'windowtest': 'start.S',
    'slottest': 'start.S', 'i2ctest': 'start.S', 'spitest': 'start.S',
    'disktest': 'start.S', 'callstest': 'start.S', 'eventtest': 'start.S',
  }
    fw_rv += {name: custom_target('rv32-' + name,
      output: name + '.elf',
      input: files(start, name + '.c'),
      depend_files: files('link.ld', '../fuzz/fuzztarget.h', '../smp/smp_test.h'),
      command: [rv_gcc, rv_flags, '@INPUT@', '-o', '@OUTPUT@'])}
  endforeach
  # A guest of the tests' 3D device (boards/gfxtoy.h), with the library's instruction format.
  fw_rv += {'gfxtest': custom_target('rv32-gfxtest',
    output: 'gfxtest.elf',
    input: files('start.S', 'gfxtest.c'),
    depend_files: files('link.ld', '../boards/gfxtoy_regs.h', '../../include/uam/gfx_ir.h',
                        '../../include/uam/gfx.h'),
    command: [rv_gcc, rv_flags, '-I' + rv_dir / '../boards', '-I' + rv_dir / '../../include',
              '@INPUT@', '-o', '@OUTPUT@'])}
  # The RV32 machines of the test boards of several machines (pair.h): the first machine's
  # side, and the second's.
  foreach name, defs : {'pairtest-a': [], 'pairtest-b': ['-DPAIR_SECOND']}
    fw_rv += {name: custom_target('rv32-' + name,
      output: name + '.elf',
      input: files('start.S', 'pairtest.c'),
      depend_files: files('link.ld', 'pair.h'),
      command: [rv_gcc, rv_flags, defs, '@INPUT@', '-o', '@OUTPUT@'])}
  endforeach
  # The fuzz harness on pair-test (fuzzpair.c): the machine under test, and the one beside it.
  foreach name, defs : {'fuzzpair-a': [], 'fuzzpair-b': ['-DPAIR_SECOND']}
    fw_rv += {name: custom_target('rv32-' + name,
      output: name + '.elf',
      input: files('start.S', 'fuzzpair.c'),
      depend_files: files('link.ld'),
      command: [rv_gcc, rv_flags, defs, '@INPUT@', '-o', '@OUTPUT@'])}
  endforeach
  firmware_all += custom_target('rv32-selftest-dis',
    output: 'selftest.dis', input: fw_rv['selftest'], capture: true,
    command: [rv_objdump, '-d', '@INPUT@'])
  foreach name, t : fw_rv
    firmware_all += t
  endforeach
endif
