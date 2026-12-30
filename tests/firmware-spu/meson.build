# The SPU images for spu-ref (boards/spu_ref.c), assembled by spuasm (spuasm.c, which has the
# sources' format), a small assembler built here for the machine that builds: the self-test
# (selftest-dfcmp: with the optional double-precision compares), the multiprocessor one, the
# three for spu-mfc-test (tests/boards/spu_mfc_test.c), the ways to stop, the fuzz target, and the kernels that time the module (docs/jit-perf.md; a
# few rounds of each are a test). Without a C compiler for the build machine they are left out.

have_spu = have_native_c
fw_spu = {}

if have_spu
  spuasm = executable('spuasm', 'spuasm.c', native: true,
    include_directories: include_directories('../unit', '../../isa/spu'))
  # image: [source, arguments]
  spu_images = {
    'selftest.elf': ['selftest.s', []],
    'selftest-dfcmp.elf': ['selftest.s', ['-D', 'DFCMP']],
    'smptest.elf': ['smptest.s', []],
    'mfctest.elf': ['mfctest.s', []],
    'mfcsmp.elf': ['mfcsmp.s', []],
    'maptest.elf': ['maptest.s', []],
    'fuzztarget.elf': ['fuzztarget.s', []],
    'fuzztarget.bin': ['fuzztarget.s', ['--raw']],   # its bytes alone, for --raw-base, --entry
    'bench-int.elf': ['bench.s', ['-D', 'INT', '-D', 'ROUNDS=40']],
    'bench-shuffle.elf': ['bench.s', ['-D', 'SHUFFLE', '-D', 'ROUNDS=40']],
    'bench-float.elf': ['bench.s', ['-D', 'FLOAT', '-D', 'ROUNDS=40']],
  }
  # name: [how the program stops, the status uam-run exits with]
  spu_exits = {'code': ['CODE=7', '7'], 'big-code': ['CODE=0x3FFE', '1'], 'halt': ['HALT', '120'],
    'invalid': ['INVALID', '121'], 'channel': ['CHANNEL', '122'], 'stopd': ['STOPD', '1']}
  foreach n, e : spu_exits
    spu_images += {'exit-' + n + '.elf': ['exits.s', ['-D', e[0]]]}
  endforeach
  foreach name, v : spu_images
    fw_spu += {name: custom_target('spu-' + name,
      output: name, input: v[0], command: [spuasm, v[1], '@INPUT@', '@OUTPUT@'])}
    firmware_all += fw_spu[name]
  endforeach
endif
