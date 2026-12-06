/* The operating-system workload on x86_64-ref: a flat image at physical 0 (os-x86.S
 * first). The user program (.utext) runs at 0x40000000 in every process and is
 * loaded, page aligned, after the kernel's data; tables, data and stacks are from
 * 1 MiB on. */
OUTPUT_FORMAT(elf64-x86-64)
ENTRY(_start)

MEMORY {
    IMAGE (rwx)  : ORIGIN = 0x00000000, LENGTH = 0x90000
    KERNEL (rw)  : ORIGIN = 0x00100000, LENGTH = 15M
    USER (rx)    : ORIGIN = 0x40000000, LENGTH = 8K
}

SECTIONS
{
    .text : {
        KEEP(*(.text.init))
        *(.text .text.*)
    } > IMAGE
    .rodata : { *(.rodata .rodata.*) } > IMAGE
    .data   : { *(.data .data.*) } > IMAGE
    __utext_lma = ALIGN(LOADADDR(.data) + SIZEOF(.data), 0x1000);
    .utext : AT(__utext_lma) { *(.utext) } > USER
    ASSERT(__utext_lma + 0x2000 <= 0x90000, "the image must fit below 0x90000")
    .boot (NOLOAD) : {
        kpml4 = .; . += 4096;
        kpdpt = .; . += 4096;
        kpd = .;   . += 4096;
        hipd = .;  . += 4096;
    } > KERNEL
    .bss (NOLOAD) : ALIGN(4096) {
        __bss_start = .;
        *(.bss .bss.* COMMON)
        . = ALIGN(16);
        __bss_end = .;
    } > KERNEL
    .stack (NOLOAD) : ALIGN(16) {
        . += 0x10000;
        __stack_top = .;
        . += 0x4000;
        __istack_top = .;
    } > KERNEL
    /DISCARD/ : { *(.note* .comment .eh_frame*) }
}
