/* 64-bit PowerPC self-test: linked at real address 0, inside the RAM of the UAM ppc64-ref
 * board. The interrupt vectors sit at their architectural offsets; the entry point
 * _start follows them at 0x3000. .high is code run above 4 GiB, in the board's high RAM. */
OUTPUT_ARCH(powerpc:common64)
ENTRY(_start)

MEMORY
{
    RAM (rwx)  : ORIGIN = 0x00000000, LENGTH = 16M
    HIGH (rwx) : ORIGIN = 0x100000000, LENGTH = 1M
}

SECTIONS
{
    . = 0x00000000;
    .text : {
        KEEP(*(.text.init))     /* vectors and _start, with internal .org */
        *(.text .text.*)
    } > RAM

    .rodata : { *(.rodata .rodata.*) } > RAM
    .data   : { *(.data .data.* .sdata .sdata.*) } > RAM
    .got    : ALIGN(256) { *(.got .toc) } > RAM
    .TOC. = ADDR(.got) + 0x8000;
    .bss (NOLOAD) : ALIGN(16) {
        __bss_start = .;
        *(.bss .bss.* .sbss .sbss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } > RAM
    .stack (NOLOAD) : ALIGN(16) {
        . += 0x8000;
        __stack_top = .;
        . += 0x4000;
        __exc_stack_top = .;
    } > RAM
    .high : { *(.high) } > HIGH
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame) }
}
