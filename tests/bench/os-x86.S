/*
 * os-x86.S - The operating-system workload's start code and trap glue on x86_64-ref
 * (os.c): a flat image at physical 0, entered in real mode at 0 (--raw-base 0
 * --entry 0). Switches to long mode with the low 1 GiB identity mapped in 2 MiB
 * supervisor pages and the local APIC's page (os.c builds each process's tables on
 * them), global with CR4.PGE set as a kernel without page-table isolation maps itself
 * (with KPTI: not global, PGE clear), and calls main. SYSCALL enters syscall_entry, which saves the registers to
 * g_frame, calls kernel_syscall on the kernel stack and returns to user mode from
 * g_frame (which a process switch has replaced) with SYSRET. The timer's interrupt
 * gate (vector 0x40) is taken from user mode only, on the task state segment's stack.
 */
    .section .text.init, "ax"
    .code16
    .globl _start
_start:
    cli
    xorw    %ax, %ax
    movw    %ax, %ds
    lgdtl   gdt_desc
    movl    %cr0, %eax
    orl     $1, %eax                    /* PE */
    movl    %eax, %cr0
    ljmpl   $0x30, $pm32

    .code32
pm32:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movl    $kpml4, %edi                /* clear the four boot tables */
    movl    $4 * 1024, %ecx
    xorl    %eax, %eax
    rep stosl
    movl    $kpdpt + 7, kpml4           /* user pages live under it too */
    movl    $kpd + 3, kpdpt
    movl    $hipd + 3, kpdpt + 24
#ifdef KPTI
#define KGLOBAL 0
#define CR4_SET 0x20                    /* PAE */
#else
#define KGLOBAL 0x100                   /* G: the kernel is the same in every space */
#define CR4_SET 0xA0                    /* PAE, PGE */
#endif
    movl    $kpd, %edi                  /* 512 x 2 MiB: present, writable, large */
    movl    $0x83 | KGLOBAL, %eax
1:  movl    %eax, (%edi)
    addl    $0x200000, %eax
    addl    $8, %edi
    cmpl    $kpd + 4096, %edi
    jne     1b
    movl    $0xFEE0009B | KGLOBAL, hipd + 8 * 0x1F7   /* the local APIC: uncached */
    movl    %cr4, %eax
    orl     $CR4_SET, %eax
    movl    %eax, %cr4
    movl    $kpml4, %eax
    movl    %eax, %cr3
    movl    $0xC0000080, %ecx           /* EFER: LME, SCE */
    rdmsr
    orl     $0x101, %eax
    wrmsr
    movl    %cr0, %eax
    orl     $0x80000000, %eax           /* PG */
    movl    %eax, %cr0
    ljmpl   $0x08, $lm64

    .code64
lm64:
    movw    $0x10, %ax
    movw    %ax, %ds
    movw    %ax, %es
    movw    %ax, %ss
    movq    $__stack_top, %rsp
    movq    $__bss_start, %rdi          /* zero .bss */
    movq    $__bss_end, %rcx
    subq    %rdi, %rcx
    xorl    %eax, %eax
    rep stosb
    call    main
2:  hlt
    jmp     2b

    .p2align 3
    .globl gdt
gdt:
    .quad   0
    .quad   0x00AF9A000000FFFF          /* 0x08 kernel code, 64-bit */
    .quad   0x00CF92000000FFFF          /* 0x10 kernel data */
    .quad   0x00CFFA000000FFFF          /* 0x18 user code, 32-bit (SYSRET's base) */
    .quad   0x00CFF2000000FFFF          /* 0x20 user data */
    .quad   0x00AFFA000000FFFF          /* 0x28 user code, 64-bit */
    .quad   0x00CF9A000000FFFF          /* 0x30 kernel code, 32-bit (the way in) */
    .quad   0, 0                        /* 0x38 the task state segment (os.c) */
gdt_desc:
    .word   gdt_desc - gdt - 1
    .long   gdt

    .text
/* SYSCALL: rcx = the user rip, r11 = its rflags, rsp still the user's. */
    .globl syscall_entry
syscall_entry:
    movq    %rsp, g_frame + 8 * 15
    movq    $__stack_top, %rsp
    movq    %rax, g_frame + 8 * 0
    movq    %rbx, g_frame + 8 * 1
    movq    %rdx, g_frame + 8 * 3
    movq    %rsi, g_frame + 8 * 4
    movq    %rdi, g_frame + 8 * 5
    movq    %rbp, g_frame + 8 * 6
    movq    %r8,  g_frame + 8 * 7
    movq    %r9,  g_frame + 8 * 8
    movq    %r10, g_frame + 8 * 9
    movq    %r12, g_frame + 8 * 11
    movq    %r13, g_frame + 8 * 12
    movq    %r14, g_frame + 8 * 13
    movq    %r15, g_frame + 8 * 14
    movq    %rcx, g_frame + 8 * 16
    movq    %r11, g_frame + 8 * 17
#ifdef KPTI
    movq    kpti_kcr3, %rax             /* the kernel's own root at every entry */
    movq    %rax, %cr3
#endif
    call    kernel_syscall

    .globl arch_user_enter
arch_user_enter:
#ifdef KPTI
    movq    kpti_ucr3, %rax             /* the process's root at every exit */
    movq    %rax, %cr3
#endif
    movq    g_frame + 8 * 16, %rcx
    movq    g_frame + 8 * 17, %r11
    movq    g_frame + 8 * 0, %rax
    movq    g_frame + 8 * 1, %rbx
    movq    g_frame + 8 * 3, %rdx
    movq    g_frame + 8 * 4, %rsi
    movq    g_frame + 8 * 5, %rdi
    movq    g_frame + 8 * 6, %rbp
    movq    g_frame + 8 * 7, %r8
    movq    g_frame + 8 * 8, %r9
    movq    g_frame + 8 * 9, %r10
    movq    g_frame + 8 * 11, %r12
    movq    g_frame + 8 * 12, %r13
    movq    g_frame + 8 * 13, %r14
    movq    g_frame + 8 * 14, %r15
    movq    g_frame + 8 * 15, %rsp
    sysretq

/* The timer, from user mode: count, acknowledge, return. */
    .globl timer_isr
timer_isr:
    pushq   %rax
    pushq   %rcx
    pushq   %rdx
    pushq   %rsi
    pushq   %rdi
    pushq   %r8
    pushq   %r9
    pushq   %r10
    pushq   %r11
    call    kernel_tick
    movl    $0xFEE000B0, %eax           /* EOI */
    movl    $0, (%rax)
    popq    %r11
    popq    %r10
    popq    %r9
    popq    %r8
    popq    %rdi
    popq    %rsi
    popq    %rdx
    popq    %rcx
    popq    %rax
    iretq

/* Any other vector: report it. */
    .globl fatal_isr
fatal_isr:
    movl    $0xEEEE, %edi
    call    kernel_fatal
