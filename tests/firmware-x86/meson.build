# The bare-metal x86-64 images: flat binaries entered in real mode at physical 0 (the
# self-test walks through protected mode into long mode, pae stays in protected mode with PAE
# paging), each with its listing. (biosrom is a boot ROM, floppy a boot sector it starts.)

nasm = find_program(get_option('nasm'), required: false)
have_x86 = nasm.found()
fw_x86 = {}       # image name -> the .bin
fw_x86_lst = {}   # image name -> its listing

if have_x86
  foreach name : ['selftest', 'smp', 'legacy', 'biosrom', 'smm-amd', 'pae', 'floppy']
    fw_x86 += {name: custom_target('x86-' + name,
      output: name + '.bin',
      input: name + '.asm',
      depfile: name + '.d',
      command: [nasm, '-f', 'bin', '-MD', '@DEPFILE@', '@INPUT@', '-o', '@OUTPUT@'])}
    fw_x86_lst += {name: custom_target('x86-' + name + '-lst',
      output: name + '.lst',
      input: name + '.asm',
      depfile: name + '.lst.d',
      command: [nasm, '-f', 'bin', '-MD', '@DEPFILE@', '-MT', '@OUTPUT@', '-l', '@OUTPUT@', '@INPUT@',
                '-o', '/dev/null'])}
    firmware_all += [fw_x86[name], fw_x86_lst[name]]
  endforeach
endif

# The operating-system images (os_fw in tests/meson.build): flat images for x86_64-ref,
# entered in real mode at 0, built with GCC as tests/bench builds them (-Dx86_cross).
x86_os_prefixes = get_option('x86_cross') != '' ? [get_option('x86_cross')] : [
  'x86_64-linux-gnu-', 'x86_64-elf-']
x86_os_prefix = x86_os_prefixes[0]
x86_gcc = find_program(x86_os_prefix + 'gcc', required: false)
foreach p : x86_os_prefixes
  if not x86_gcc.found()
    x86_gcc = find_program(p + 'gcc', required: false)
    x86_os_prefix = p
  endif
endforeach
have_x86_os = x86_gcc.found() and os_fw_expect.keys().length() > 0
if have_x86_os
  x86_objcopy = find_program(x86_os_prefix + 'objcopy')
  foreach name, expect : os_fw_expect
    os_elf = custom_target('x86-' + name + '-elf',
      output: name + '.elf', input: [files('../bench/os-x86.S', '../bench/os.c'), expect],
      depend_files: files('../bench/os-x86.ld'),
      command: [x86_gcc, '-m64', '-mno-red-zone', '-mgeneral-regs-only', os_fw_cflags, os_fw[name],
        '-include', '@INPUT2@', '-Wl,-T,' + meson.current_source_dir() / '../bench/os-x86.ld',
        '@INPUT0@', '@INPUT1@', '-o', '@OUTPUT@'])
    fw_x86 += {name: custom_target('x86-' + name,
      output: name + '.bin', input: os_elf,
      command: [x86_objcopy, '-O', 'binary', '@INPUT@', '@OUTPUT@'])}
    firmware_all += fw_x86[name]
  endforeach
endif
