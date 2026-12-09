/* rv32-mips-test: the RISC-V hart's image in shared RAM at 0x10000. */
OUTPUT_ARCH(riscv)
ENTRY(_start)

SECTIONS
{
    . = 0x10000;
    .text : { KEEP(*(.text.start)) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.* .srodata .srodata.*) }
    .data : { *(.data .data.* .sdata .sdata.* .sbss .sbss.* .bss .bss.*) }
    __stack_top = 0x1f000;
}
