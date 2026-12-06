/* The operating-system workload on ppc-ref: linked at physical 0, the exception
 * vectors at their offsets (os-ppc.S), the entry point at 0x3000. The user program
 * (.utext) runs at 0x10000000 in every process and is loaded, page aligned, after the
 * kernel's data; the hashed page table (64 KiB, aligned to its size) follows .bss. */
OUTPUT_ARCH(powerpc:common)
ENTRY(_start)

MEMORY {
    KERNEL (rwx) : ORIGIN = 0x00000000, LENGTH = 16M
    USER (rx)    : ORIGIN = 0x10000000, LENGTH = 8K
}

SECTIONS
{
    .text : {
        KEEP(*(.text.init))
        *(.text .text.*)
    } > KERNEL
    .rodata : { *(.rodata .rodata.* .sdata2 .sdata2.*) } > KERNEL
    .data   : { *(.data .data.* .sdata .sdata.*) } > KERNEL
    __utext_lma = ALIGN(LOADADDR(.data) + SIZEOF(.data), 0x1000);
    .utext : AT(__utext_lma) { *(.utext) } > USER
    .bss __utext_lma + 0x2000 (NOLOAD) : ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.* .sbss .sbss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } > KERNEL
    .htab (NOLOAD) : ALIGN(0x10000) {
        htab = .;
        . += 0x10000;
    } > KERNEL
    .stack (NOLOAD) : ALIGN(16) {
        . += 0x8000;
        __stack_top = .;
    } > KERNEL
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame) *(.got2) }
}
