# The images for ppc64-spu-test (tests/boards/ppc64_spu_test.c): joined.c, 64-bit PowerPC code
# on the start code and memory of ../firmware-ppc64, once for each of its programs, with the
# SPUs' program in it as the assembler of ../firmware-spu wrote it. `atomic-smp` is for two
# PowerPC processors and four SPUs (-o cpus=2 -o spus=4), the others for one and two.

have_joined = have_ppc64 and have_spu
fw_joined = {}
fw_joined_spu = {}

if have_joined
  # image: [program of joined.c, the SPUs' source, PowerPC processors, SPUs]
  foreach name, v : {
    'jobs': ['JOBS', 'job', '1', '2'],
    'mailbox': ['MAILBOX', 'pingpong', '1', '2'],
    'atomic': ['ATOMIC', 'count', '1', '2'],
    'atomic-smp': ['ATOMIC', 'count', '2', '4'],
    'interrupts': ['INTERRUPTS', 'events', '1', '2'],
    'runcontrol': ['RUNCONTROL', 'spin', '1', '2'],
    'fuzztarget': ['FUZZING', 'parse', '1', '2'],
  }
    spu_part = custom_target('joined-spu-' + name, output: name + '-spu.elf', input: v[1] + '.s',
      command: [spuasm, '@INPUT@', '@OUTPUT@'])
    fw_joined_spu += {name: spu_part}
    fw_joined += {name: custom_target('joined-' + name,
      output: name + '.elf',
      input: [files('../firmware-ppc64/smpstart.S', 'joined.c'), spu_part],
      depend_files: files('../firmware-ppc64/link.ld'),
      command: [ppc_gcc, ppc64_flags, '-DPROGRAM=' + v[0], '-DCPUS=' + v[2], '-DSPUS=' + v[3],
        '-DSPU_ELF="@INPUT2@"', '-Wl,-T,' + ppc64_dir / 'link.ld', '@INPUT0@', '@INPUT1@', '-o', '@OUTPUT@'])}
    firmware_all += fw_joined[name]
  endforeach
endif
