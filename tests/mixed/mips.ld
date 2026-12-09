/* rv32-mips-test: the MIPS hart's image in shared RAM at physical 0x20000 (kseg0). */
OUTPUT_ARCH(mips)
ENTRY(_start)

SECTIONS
{
    . = 0x80020000;
    .text : { KEEP(*(.text.start)) *(.text .text.*) }
    .rodata : { *(.rodata .rodata.*) }
    .data : { *(.data .data.* .sdata .sdata.* .sbss .sbss.* .bss .bss.*) }
    /DISCARD/ : { *(.MIPS.abiflags) *(.reginfo) *(.pdr) *(.gnu.attributes) }
    __stack_top = 0x8002f000;
}
