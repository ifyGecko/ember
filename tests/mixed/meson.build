# Two harts of unlike ISAs in one machine (the test board rv32-mips-test, tests/boards):
# an RV32 hart and a big-endian MIPS32 hart, each with its own image and reset pc, sharing
# RAM and a mailbox (mixed.h). Built when the RISC-V and MIPS toolchains are both found.

fw_mixed = {}
if have_rv and have_mips
  mixed_dir = meson.current_source_dir()
  mixed_common = ['-O2', '-g', '-std=gnu11', '-Wall', '-Wextra', '-ffreestanding',
    '-fno-builtin', '-fno-pic', '-fno-stack-protector', '-nostdlib', '-nostartfiles', '-static',
    '-Wl,--build-id=none']
  fw_mixed += {'rv': custom_target('mixed-rv',
    output: 'mixed-rv.elf',
    build_by_default: true,
    input: files('rv-start.S', 'rv.c'),
    depend_files: files('rv.ld', 'mixed.h'),
    command: [rv_gcc, '-march=rv32imac_zicsr', '-mabi=ilp32', '-mcmodel=medany', mixed_common,
              '-T', mixed_dir / 'rv.ld', '@INPUT@', '-o', '@OUTPUT@'])}
  fw_mixed += {'mips': custom_target('mixed-mips',
    output: 'mixed-mips.elf',
    build_by_default: true,   # the tests name it in an option, not as a file
    input: files('mips-start.S', 'mips.c'),
    depend_files: files('mips.ld', 'mixed.h'),
    command: [mips_be_gcc, '-EB', '-march=mips32r2', '-mabi=32', '-mno-abicalls', '-G0',
              '-no-pie', mixed_common, '-Wl,-T,' + mixed_dir / 'mips.ld', '@INPUT@', '-o',
              '@OUTPUT@'])}
  foreach name, t : fw_mixed
    firmware_all += t
  endforeach
endif
