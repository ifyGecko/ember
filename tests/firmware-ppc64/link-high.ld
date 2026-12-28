/* A 64-bit PowerPC image above 4 GiB, in the high RAM of the UAM ppc64-ref board: only the
 * interrupt vectors and _start (start.S with HIGH_IMAGE) are at real address 0. Its pcs, data
 * and stacks need more than 32 bits. */
OUTPUT_ARCH(powerpc:common64)
ENTRY(_start)

MEMORY
{
    LOW (rwx)  : ORIGIN = 0x00000000, LENGTH = 1M
    RAM (rwx)  : ORIGIN = 0x100000000, LENGTH = 15M
}

SECTIONS
{
    .init : { KEEP(*(.text.init)) } > LOW
    .text : { *(.text .text.*) } > RAM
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
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame) }
}
