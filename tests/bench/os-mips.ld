/* The operating-system workload on mips-ref: the kernel in kseg0 at 0x80100000
 * (physical 0x00100000), EBase there (os-mips.S). The user program (.utext) runs at
 * 0x00400000 in every process and is loaded, page aligned, after the kernel's data. */
OUTPUT_ARCH(mips)
ENTRY(_start)

MEMORY {
    KERNEL (rwx) : ORIGIN = 0x80100000, LENGTH = 7M
    USER (rx)    : ORIGIN = 0x00400000, LENGTH = 8K
}

SECTIONS
{
    .text : {
        KEEP(*(.text.init))
        *(.text .text.*)
    } > KERNEL
    .rodata : { *(.rodata .rodata.*) } > KERNEL
    .data   : { *(.data .data.* .sdata .sdata.*) } > KERNEL
    __utext_lma = ALIGN(LOADADDR(.data) + SIZEOF(.data), 0x2000);
    .utext : AT(__utext_lma) { *(.utext) } > USER
    .bss __utext_lma + 0x2000 (NOLOAD) : ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.* .sbss .sbss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } > KERNEL
    .stack (NOLOAD) : ALIGN(16) {
        . += 0x8000;
        __stack_top = .;
    } > KERNEL
    /DISCARD/ : { *(.note* .comment .MIPS.abiflags .reginfo .pdr .gnu.attributes) }
}
