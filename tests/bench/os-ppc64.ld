/* The operating-system workload on ppc64-ref: linked at real address 0, the exception
 * vectors at their offsets (os-ppc64.S), the entry point at 0x3000. The user program
 * (.utext) runs at 0x10000000 in every process and is loaded, page aligned, after the
 * kernel's data; the page table is at 8 MiB (../firmware-ppc64/mmu.h, HTAB). */
OUTPUT_ARCH(powerpc:common64)
ENTRY(_start)

MEMORY {
    KERNEL (rwx) : ORIGIN = 0x00000000, LENGTH = 8M
    USER (rx)    : ORIGIN = 0x10000000, LENGTH = 8K
}

SECTIONS
{
    .text : {
        KEEP(*(.text.init))
        *(.text .text.*)
    } > KERNEL
    .rodata : { *(.rodata .rodata.*) } > KERNEL
    .data   : { *(.data .data.*) } > KERNEL
    .got    : ALIGN(256) { *(.got .toc .got.*) } > KERNEL
    __utext_lma = ALIGN(LOADADDR(.got) + SIZEOF(.got), 0x1000);
    .utext : AT(__utext_lma) { *(.utext) } > USER
    .bss __utext_lma + 0x2000 (NOLOAD) : ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } > KERNEL
    .stack (NOLOAD) : ALIGN(16) {
        . += 0x8000;
        __stack_top = .;
    } > KERNEL
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame) }
}
