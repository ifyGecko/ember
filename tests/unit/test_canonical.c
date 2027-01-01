/*
 * test_canonical.c - Addresses that are not canonical on an x86-64 hart (REDESIGN 26.13, 25):
 * bits 63 to 48 of a linear address that are not bit 47's.
 *
 * Each case is a few bytes of 64-bit code and the registers it starts with, run on the
 * interpreter and under the JIT. What it must do is given: complete, or raise one exception of
 * one vector and error code at one instruction, with the registers, the flags, SS, CR2 and
 * memory as they were before that instruction. The handlers' stacks are of the IST, so that a
 * fault of the stack is delivered too.
 *
 *   - loads, stores, accesses across either end of the hole, each form of a stack access
 *     (#SS) and of an operand based on rSP and rBP, with and without an override, string
 *     instructions that run into the hole, the operands of helpers (SSE, x87, FXSAVE)
 *   - near and far jumps, calls and returns, IRET, SYSRET, straight-line code that ends at the
 *     hole and an instruction across its edge
 *   - what loads an address for later: WRMSR, LGDT, LIDT, LLDT, LTR
 *   - a delivery: the gate's offset, the IST's stack, the double fault
 *   - each case cut at every instruction, a snapshot taken there and restored on a fresh
 *     machine, which ends with the same digest; and the backends' digests alike
 *   - all of it with the hart's caches flushed and kept
 *
 *   test_canonical [table]     table: print what each case does, and judge nothing
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../isa/x86/x86.h"
#include "test_machine.h"
#include "uam/isa/x86.h"
#include "uam/snapshot.h"

static int n_checks, n_failed;
static bool table, kept;   /* kept: the hart keeps its caches (uam_hart_set_caches) */

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond) && n_failed++ < 60) {                                  \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

#define RAM_SIZE 0x00210000u
#define CODE     0x1000u
#define HANDLERS 0x3000u       /* vector v's handler at HANDLERS + 16 v, a jump to itself */
#define GDT      0x5000u
#define IDT      0x6000u
#define TSS      0x7000u
#define PTRS     0x8000u       /* pointers, descriptors and frames the cases read */
#define STACK    0x9000u
#define ISTACK   0xB000u       /* IST1, of every vector */
#define OKAY     0xC000u       /* where a case that completes by a jump goes: a jump to itself */
#define PT       0x10000u
#define FRAMES   0x200000u     /* the three pages below, in order: what a fault must leave alone */

/* The pages at the ends of the address space's two halves, and what lies between them. */
#define LOWEND   UINT64_C(0x00007FFFFFFFF000)   /* the last page of the lower half: FRAMES */
#define HOLE     UINT64_C(0x0000800000000000)   /* the first address that is not canonical */
#define HIGH     UINT64_C(0xFFFF800000000000)   /* the upper half's first page: FRAMES + 0x1000 */
#define HOLEEND  UINT64_C(0xFFFF7FFFFFFFF000)   /* the page below it, not canonical */
#define TOP      UINT64_C(0xFFFFFFFFFFFFF000)   /* the last page: FRAMES + 0x2000 */
#define ODD      UINT64_C(0x0001000000000000)   /* plus a low address: bit 48 alone is wrong */

enum { CS32 = 0x08, DS32 = 0x10, CS64 = 0x18, UCS64 = 0x23, UDS = 0x2B, TSSSEL = 0x30,
       BADTSS = 0x40, BADLDT = 0x50, BADGATE = 0x60, GOODTSS = 0x70 };
#define GDT_LIMIT 0x7Fu

static uint32_t handler(unsigned v) { return HANDLERS + 16 * v; }

static uam_cpu *cpu_of(uam_machine *m) { return uam_machine_cpu(m, 0); }
static void wr(uam_machine *m, uint64_t a, unsigned size, uint64_t v) { uam_bus_write(uam_machine_bus(m), a, size, UAM_ACC_LE, v); }
static uint64_t rd(uam_machine *m, uint64_t a, unsigned size)
{
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(m), a, size, UAM_ACC_LE, &v);
    return v;
}
static void sysw(uam_machine *m, uint32_t id, uint64_t v)
{
    CHECK(x86_sysreg_write(cpu_of(m), id, v) == UAM_OK, "write sysreg %u", (unsigned)id);
}
static void gate(uam_machine *m, unsigned v, uint64_t off, unsigned ist)
{
    wr(m, IDT + 16 * v, 8, (off & 0xFFFF) | (uint64_t)CS64 << 16 | (uint64_t)ist << 32 |
                           UINT64_C(0xEE) << 40 | (off >> 16 & 0xFFFF) << 48);
    wr(m, IDT + 16 * v + 8, 8, off >> 32);
}
static void sysdesc(uam_machine *m, unsigned sel, unsigned type, uint64_t base)
{
    wr(m, GDT + sel, 8, 0x67 | (base & 0xFFFFFF) << 16 | (uint64_t)(0x80 | type) << 40 | (base >> 24 & 0xFF) << 56);
    wr(m, GDT + sel + 8, 8, base >> 32);
}

/* 64-bit mode at CPL 0, every page a user's. */
static uam_machine *machine(bool jit)
{
    uam_machine *m = tm_new(&uam_isa_x86_64);
    if (!m || uam_bus_map_ram(uam_machine_bus(m), "ram", 0, RAM_SIZE) != UAM_OK)
        exit(1);
    if (jit && !uam_machine_set_jit(m, true))
        exit(1);
    if (kept)
        CHECK(uam_hart_set_caches(uam_machine_hart(m, 0), UAM_CACHES_KEPT) == UAM_OK, "kept");
    tm_seal_at(m, CODE);

    static const uint64_t d[] = { 0, 0x00CF9A000000FFFFull, 0x00CF92000000FFFFull, 0x00AF9A000000FFFFull,
                                  0x00AFFA000000FFFFull, 0x00CFF2000000FFFFull,
                                  0x0000890000000067ull | (uint64_t)TSS << 16, 0 };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(d); i++)
        wr(m, GDT + 8 * i, 8, d[i]);
    sysdesc(m, BADTSS, 9, HOLE);
    sysdesc(m, BADLDT, 2, HOLE);
    sysdesc(m, GOODTSS, 9, HIGH);
    wr(m, GDT + BADGATE, 8, (uint64_t)CS64 << 16 | UINT64_C(0x8C) << 40);   /* a call gate to HOLE */
    wr(m, GDT + BADGATE + 8, 8, HOLE >> 32);
    sysw(m, X86_SR_GDTR_BASE, GDT);
    sysw(m, X86_SR_GDTR_LIMIT, GDT_LIMIT);
    for (unsigned v = 0; v < 64; v++) {
        gate(m, v, handler(v), 1);
        wr(m, handler(v), 2, 0xFEEB);
    }
    gate(m, 0x20, HOLE, 1);              /* gates and stacks that are not canonical */
    gate(m, 0x21, handler(0x21), 2);
    gate(m, 0x22, handler(0x22), 3);
    gate(m, 0x23, HOLE + 0x1000, 2);
    sysw(m, X86_SR_IDTR_BASE, IDT);
    sysw(m, X86_SR_IDTR_LIMIT, 64 * 16 - 1);
    wr(m, TSS + 4, 8, STACK);
    wr(m, TSS + 0x24, 8, ISTACK);
    wr(m, TSS + 0x2C, 8, HOLE + 0x800);  /* IST2: every push */
    wr(m, TSS + 0x34, 8, HIGH + 0x10);   /* IST3: two pushes fit */
    wr(m, OKAY, 2, 0xFEEB);

    /* the RAM in place (two pages of 2 MiB); the last page of the lower half and the first of the upper to
     * pages that follow each other (an address cut to 48 bits finds them); the last page */
    wr(m, PT, 8, (PT + 0x1000) | 7);
    wr(m, PT + 0x1000, 8, (PT + 0x2000) | 7);
    wr(m, PT + 0x2000, 8, 0x000000 | 0x87);
    wr(m, PT + 0x2008, 8, 0x200000 | 0x87);
    for (unsigned k = 0; k < 3; k++) {
        const uint64_t at = k == 0 ? LOWEND : k == 1 ? HIGH : TOP, t = PT + 0x3000 + 0x3000 * k;
        wr(m, PT + 8 * (at >> 39 & 511), 8, t | 7);
        wr(m, t + 8 * (at >> 30 & 511), 8, (t + 0x1000) | 7);
        wr(m, t + 0x1000 + 8 * (at >> 21 & 511), 8, (t + 0x2000) | 7);
        wr(m, t + 0x2000 + 8 * (at >> 12 & 511), 8, (FRAMES + 0x1000 * k) | 7);
    }
    for (uint32_t i = 0; i < 0x3000; i += 8)
        wr(m, FRAMES + i, 8, UINT64_C(0x1111111111111111) ^ i);
    sysw(m, X86_SR_CR4, CR4_PAE | CR4_OSFXSR);
    sysw(m, X86_SR_CR3, PT);
    CHECK(x86_wrmsr(cpu_of(m), MSR_EFER, EFER_LME | EFER_SCE) == UAM_OK, "EFER");
    sysw(m, X86_SR_CR0, CR0_PE | CR0_PG | CR0_WP);
    sysw(m, X86_SR_CR2, 0xC2C2);
    CHECK(x86_load_seg_nocheck(cpu_of(m), X86_SEG_CS, CS64) == UAM_OK
          && x86_load_seg_nocheck(cpu_of(m), X86_SEG_SS, DS32) == UAM_OK
          && x86_load_seg_nocheck(cpu_of(m), X86_SEG_DS, DS32) == UAM_OK
          && x86_ltr(cpu_of(m), TSSSEL) == UAM_OK, "segments");
    CHECK(x86_wrmsr(cpu_of(m), MSR_STAR, (uint64_t)CS64 << 32 | (uint64_t)0x10 << 48) == UAM_OK, "STAR");
    CHECK(x86_wrmsr(cpu_of(m), MSR_LSTAR, OKAY) == UAM_OK, "LSTAR");
    x86_set_rflags(cpu_of(m), RFLAGS_ALWAYS_1 | RFLAGS_CF | RFLAGS_SF);
    return m;
}

/* ---- the cases -------------------------------------------------------------------------- */

enum { NONE_ = -1, SS = 12, GP = 13, DF = 8 };
enum { A = X86_RAX, C = X86_RCX, D = X86_RDX, B = X86_RBX, SP = X86_RSP, BP = X86_RBP, SI = X86_RSI, DI = X86_RDI };

typedef struct tcase {
    const char *what;
    uint8_t     code[24];
    unsigned    len;
    struct { uint8_t r; uint64_t v; } reg[6];   /* in order; RSP is STACK unless given */
    int         vec;        /* NONE_: completes, at `end` */
    unsigned    off;        /* the faulting instruction, from the code's start; ~0u: at `end` */
    uint64_t    end;        /* the pc it completes at (0: behind the code), or faults at */
    uint64_t    at;         /* where the code lies (0: CODE) */
    unsigned    err;
    bool        user;       /* at CPL 3 */
    bool        moved;      /* the instructions in front, or the one itself, left something:
                             * registers, flags and the three pages are not compared */
} tcase;

#define BYTES(...) .code = { __VA_ARGS__ }, .len = sizeof((const uint8_t[]){ __VA_ARGS__ })
#define REGS(...)  .reg = { __VA_ARGS__ }

static const tcase cases[] = {
    /* data */
    { "load",                   BYTES(0x48, 0x8B, 0x03), REGS({ B, HOLE + 8 }), GP },
    { "load, bit 48",           BYTES(0x48, 0x8B, 0x03), REGS({ B, ODD + FRAMES }), GP },
    { "load, bit 63",           BYTES(0x8A, 0x03), REGS({ B, (UINT64_C(1) << 63) + FRAMES }), GP },
    { "load below the upper half", BYTES(0x48, 0x8B, 0x03), REGS({ B, HOLEEND + 0x10 }), GP },
    { "store",                  BYTES(0x48, 0x89, 0x03), REGS({ B, HOLE + 8 }), GP },
    { "store of a byte",        BYTES(0x88, 0x03), REGS({ B, ODD + FRAMES }), GP },
    { "add to memory",          BYTES(0x48, 0x01, 0x03), REGS({ B, HOLE + 8 }), GP },
    { "xchg",                   BYTES(0x48, 0x87, 0x03), REGS({ B, HOLE + 8 }), GP },
    { "load by an index",       BYTES(0x48, 0x8B, 0x04, 0x0B), REGS({ B, LOWEND }, { C, 0x1000 }), GP },
    { "load by moffs",          BYTES(0x48, 0xA1, 8, 0, 0, 0, 0, 0x80, 0, 0), REGS({ B, 0 }), GP },
    { "a load behind one of the page it aliases", BYTES(0x48, 0x8B, 0x01, 0x48, 0x8B, 0x03),
      REGS({ C, HIGH + 8 }, { B, HOLE + 8 }), GP, .off = 3, .moved = true },
    { "a store behind one of the page it aliases", BYTES(0x48, 0x89, 0x01, 0x48, 0x89, 0x03),
      REGS({ C, HIGH + 8 }, { B, HOLE + 8 }), GP, .off = 3, .moved = true },
    { "load into the hole",     BYTES(0x48, 0x8B, 0x03), REGS({ B, HOLE - 4 }), GP },
    { "store into the hole",    BYTES(0x48, 0x89, 0x03), REGS({ B, HOLE - 4 }), GP },
    { "load out of the hole",   BYTES(0x48, 0x8B, 0x03), REGS({ B, HIGH - 4 }), GP },
    { "store out of the hole",  BYTES(0x48, 0x89, 0x03), REGS({ B, HIGH - 4 }), GP },
    { "load of the last bytes below", BYTES(0x48, 0x8B, 0x03), REGS({ B, HOLE - 8 }), NONE_, .moved = true },
    { "load of the first bytes above", BYTES(0x48, 0x8B, 0x03), REGS({ B, HIGH }), NONE_, .moved = true },
    { "load from the last page over to 0", BYTES(0x48, 0x8B, 0x03), REGS({ B, TOP + 0xFFC }), NONE_, .moved = true },
    { "load at 32 bits of address", BYTES(0x67, 0x48, 0x8B, 0x03), REGS({ B, HOLE + FRAMES }), NONE_, .moved = true },
    { "lea",                    BYTES(0x48, 0x8D, 0x03), REGS({ B, HOLE }), NONE_, .moved = true },
    { "invlpg",                 BYTES(0x0F, 0x01, 0x3B), REGS({ B, HOLE }), NONE_ },
    { "prefetch",               BYTES(0x0F, 0x18, 0x0B), REGS({ B, HOLE }), NONE_ },
    { "load at CPL 3",          BYTES(0x48, 0x8B, 0x03), REGS({ B, HOLE + 8 }), GP, .user = true },
    { "load at CPL 3, a kernel's address cut", BYTES(0x48, 0x8B, 0x03), REGS({ B, HOLEEND }), GP, .user = true },
    /* operands of the stack segment, and not */
    { "[rbp]",                  BYTES(0x48, 0x8B, 0x45, 0x00), REGS({ BP, HOLE }), SS },
    { "[rsp]",                  BYTES(0x48, 0x8B, 0x04, 0x24), REGS({ SP, HOLE }), SS },
    { "store to [rsp + 8]",     BYTES(0x48, 0x89, 0x44, 0x24, 0x08), REGS({ SP, HOLE - 8 }), SS },
    { "[r13]",                  BYTES(0x49, 0x8B, 0x45, 0x00), REGS({ 13, HOLE }), GP },
    { "[r12]",                  BYTES(0x49, 0x8B, 0x04, 0x24), REGS({ 12, HOLE }), GP },
    { "[rbx + rbp]",            BYTES(0x48, 0x8B, 0x04, 0x2B), REGS({ B, HOLE }, { BP, 8 }), GP },
    { "ds:[rbp], the override ignored", BYTES(0x3E, 0x48, 0x8B, 0x45, 0x00), REGS({ BP, HOLE }), SS },
    { "ss:[rbx], the override ignored", BYTES(0x36, 0x48, 0x8B, 0x03), REGS({ B, HOLE }), GP },
    { "fs:[rbp]",               BYTES(0x64, 0x48, 0x8B, 0x45, 0x00), REGS({ BP, HOLE }), GP },
    { "gs:[rbx], base and offset canonical", BYTES(0xB9, 0x01, 0x01, 0x00, 0xC0, 0x31, 0xC0, 0xBA, 0xFF, 0x7F, 0, 0,
        0x0F, 0x30, 0x65, 0x48, 0x8B, 0x03), REGS({ B, UINT64_C(1) << 32 }), GP, .off = 14, .moved = true },
    { "push",                   BYTES(0x50), REGS({ SP, HOLE + 0x10 }), SS },
    { "push below the upper half", BYTES(0x50), REGS({ SP, HIGH }), SS },
    { "push across the edge",   BYTES(0x50), REGS({ SP, HOLE + 4 }), SS },
    { "push of a constant",     BYTES(0x6A, 0x01), REGS({ SP, HIGH }), SS },
    { "push fs",                BYTES(0x0F, 0xA0), REGS({ SP, HIGH }), SS },
    { "pop",                    BYTES(0x58), REGS({ SP, HOLE }), SS },
    { "pop fs",                 BYTES(0x0F, 0xA1), REGS({ SP, HOLE }), SS },
    { "pushf",                  BYTES(0x9C), REGS({ SP, HIGH }), SS },
    { "popf",                   BYTES(0x9D), REGS({ SP, HOLE }), SS },
    { "enter",                  BYTES(0xC8, 0x10, 0, 0), REGS({ SP, HIGH }), SS },
    { "leave",                  BYTES(0xC9), REGS({ BP, HOLE }), SS },
    { "push [rbx]",             BYTES(0xFF, 0x33), REGS({ B, HOLE }), GP },
    { "push [rbx], the stack",  BYTES(0xFF, 0x33), REGS({ B, HIGH }, { SP, HOLE + 0x10 }), SS },
    { "push [rbp]",             BYTES(0xFF, 0x75, 0x00), REGS({ BP, HOLE }), SS },
    { "pop [rbx]",              BYTES(0x8F, 0x03), REGS({ B, HOLE }), GP },
    { "pop [rbx], the stack",   BYTES(0x8F, 0x03), REGS({ B, HIGH }, { SP, HOLE }), SS },
    { "call, the stack",        BYTES(0xE8, 0, 0, 0, 0), REGS({ SP, HIGH }), SS },
    { "call rax, the stack",    BYTES(0xFF, 0xD0), REGS({ A, OKAY }, { SP, HIGH }), SS },
    { "ret, the stack",         BYTES(0xC3), REGS({ SP, HOLE }), SS },
    { "push at CPL 3",          BYTES(0x50), REGS({ SP, HIGH }), SS, .user = true },
    /* operands of helpers */
    { "movups load",            BYTES(0x0F, 0x10, 0x03), REGS({ B, HOLE }), GP },
    { "movaps store to the stack", BYTES(0x0F, 0x29, 0x04, 0x24), REGS({ SP, HOLE }), SS },
    { "pshufd",                 BYTES(0x66, 0x0F, 0x70, 0x03, 0x1B), REGS({ B, HOLE }), GP },
    { "pshufd of [rbp]",        BYTES(0x66, 0x0F, 0x70, 0x45, 0x00, 0x1B), REGS({ BP, HOLE }), SS },
    { "fld qword",              BYTES(0xDD, 0x03), REGS({ B, HOLE }), GP },
    { "fld qword of [rbp]",     BYTES(0xDD, 0x45, 0x00), REGS({ BP, HOLE }), SS },
    { "fxsave",                 BYTES(0x0F, 0xAE, 0x03), REGS({ B, HOLE }), GP },
    { "fxsave to the stack",    BYTES(0x0F, 0xAE, 0x04, 0x24), REGS({ SP, HOLE }), SS },
    { "fxrstor",                BYTES(0x0F, 0xAE, 0x0B), REGS({ B, HOLE }), GP },
    { "fxrstor from the stack", BYTES(0x0F, 0xAE, 0x4D, 0x00), REGS({ BP, HOLE }), SS },
    { "cmpxchg8b",              BYTES(0x0F, 0xC7, 0x0B), REGS({ B, HOLE }), GP },
    { "mov ds, [rbp]",          BYTES(0x8E, 0x5D, 0x00), REGS({ BP, HOLE }), SS },
    { "lgdt's operand",         BYTES(0x0F, 0x01, 0x13), REGS({ B, HOLE }), GP },
    /* strings: RCX, RSI and RDI at the element that faults */
    { "lodsq",                  BYTES(0x48, 0xAD), REGS({ SI, HOLE }), GP },
    { "stosq",                  BYTES(0x48, 0xAB), REGS({ DI, HOLE }), GP },
    { "scasb",                  BYTES(0xAE), REGS({ DI, HOLE }), GP },
    { "cmpsb, the second",      BYTES(0xA6), REGS({ SI, HIGH }, { DI, HOLE }), GP },
    { "movsb, the source",      BYTES(0xA4), REGS({ SI, HOLE }, { DI, HIGH }), GP },
    { "movsb, the destination", BYTES(0xA4), REGS({ SI, HIGH }, { DI, HOLE }), GP },
    { "rep stosq up to the hole", BYTES(0xF3, 0x48, 0xAB), REGS({ DI, HOLE - 0x18 }, { C, 8 }), GP, .moved = true },
    { "rep movsb up to the hole", BYTES(0xF3, 0xA4), REGS({ SI, HOLE - 3 }, { DI, HIGH + 0x80 }, { C, 8 }), GP,
      .moved = true },
    /* near control transfers */
    { "jmp rax",                BYTES(0xFF, 0xE0), REGS({ A, HOLE }), GP },
    { "jmp rax, bit 48",        BYTES(0xFF, 0xE0), REGS({ A, ODD + OKAY }), GP },
    { "jmp rax, bit 63 clear",  BYTES(0xFF, 0xE0), REGS({ A, HIGH & ~(UINT64_C(1) << 63) }), GP },
    { "jmp [rbx]",              BYTES(0xFF, 0x23), REGS({ B, PTRS }), GP },
    { "jmp [rbx], the pointer's place", BYTES(0xFF, 0x23), REGS({ B, HOLE }), GP },
    { "call rax",               BYTES(0xFF, 0xD0), REGS({ A, HOLE }), GP },
    { "call [rbx]",             BYTES(0xFF, 0x13), REGS({ B, PTRS }), GP },
    { "call rax, its stack too", BYTES(0xFF, 0xD0), REGS({ A, HOLE }, { SP, HIGH }), GP },
    { "ret",                    BYTES(0xC3), REGS({ SP, PTRS }), GP },
    { "ret 16",                 BYTES(0xC2, 0x10, 0x00), REGS({ SP, PTRS }), GP },
    { "ret at CPL 3",           BYTES(0xC3), REGS({ SP, PTRS }), GP, .user = true },
    { "jmp rax, the lower half's end", BYTES(0xFF, 0xE0), REGS({ A, LOWEND }), NONE_, .end = LOWEND },
    { "jmp rax, the upper half's start", BYTES(0xFF, 0xE0), REGS({ A, HIGH }), NONE_, .end = HIGH },
    { "jmp over the edge",      BYTES(0xE9, 0x00, 0x10, 0, 0), .vec = GP, .at = LOWEND + 0x800 },
    { "jmp short over the edge", BYTES(0xEB, 0x70), .vec = GP, .at = LOWEND + 0xFC0 },
    { "call over the edge",     BYTES(0xE8, 0x00, 0x10, 0, 0), .vec = GP, .at = LOWEND + 0x800 },
    { "jc over the edge, taken", BYTES(0x72, 0x70), .vec = GP, .at = LOWEND + 0xFC0 },
    { "jnc over the edge, not taken", BYTES(0x73, 0x70), .vec = NONE_, .at = LOWEND + 0xFC0 },
    { "loop over the edge, taken", BYTES(0xE2, 0x70), REGS({ C, 2 }), GP, .at = LOWEND + 0xFC0 },
    { "loop over the edge, not taken", BYTES(0xE2, 0x70), REGS({ C, 1 }), NONE_, .at = LOWEND + 0xFC0, .moved = true },
    { "jrcxz over the edge",    BYTES(0xE3, 0x70), REGS({ C, 0 }), GP, .at = LOWEND + 0xFC0 },
    { "jmp back below the upper half", BYTES(0xEB, 0x80), .vec = GP, .at = HIGH + 0x10 },
    { "code up to the edge",    BYTES(0x90, 0x90), .vec = GP, .off = ~0u, .end = HOLE, .at = HOLE - 2 },
    { "an instruction across the edge", BYTES(0x90, 0x48, 0x8B), .vec = GP, .off = 1, .at = HOLE - 3 },
    /* far ones */
    { "jmp far m16:64",         BYTES(0x48, 0xFF, 0x2B), REGS({ B, PTRS + 0x10 }), GP },
    { "call far m16:64",        BYTES(0x48, 0xFF, 0x1B), REGS({ B, PTRS + 0x10 }), GP },
    { "call far m16:64, the stack", BYTES(0x48, 0xFF, 0x1B), REGS({ B, PTRS + 0x20 }, { SP, HIGH }), SS },
    { "jmp through a gate",     BYTES(0xFF, 0x2B), REGS({ B, PTRS + 0x30 }), GP },
    { "call through a gate",    BYTES(0xFF, 0x1B), REGS({ B, PTRS + 0x30 }), GP },
    { "retf",                   BYTES(0x48, 0xCB), REGS({ SP, PTRS + 0x40 }), GP },
    { "retf, the stack",        BYTES(0x48, 0xCB), REGS({ SP, HOLE }), SS },
    { "retf to CPL 3",          BYTES(0x48, 0xCB), REGS({ SP, PTRS + 0x80 }), GP },
    { "iretq",                  BYTES(0x48, 0xCF), REGS({ SP, PTRS + 0xC0 }), GP },
    { "iretq to CPL 3",         BYTES(0x48, 0xCF), REGS({ SP, PTRS + 0x100 }), GP },
    { "iretq, the stack",       BYTES(0x48, 0xCF), REGS({ SP, HOLE - 0x10 }), SS },
    { "iretq to a stack in the hole", BYTES(0x48, 0xCF), REGS({ SP, PTRS + 0x140 }), NONE_, .end = OKAY, .moved = true },
    { "sysretq",                BYTES(0x48, 0x0F, 0x07), REGS({ C, HOLE }, { 11, 2 }), GP },
    { "sysretl",                BYTES(0x0F, 0x07), REGS({ C, HOLE + OKAY }, { 11, 2 }), NONE_, .end = OKAY, .moved = true },
    { "syscall at the edge",    BYTES(0x0F, 0x05), .vec = NONE_, .end = OKAY, .at = HOLE - 2, .moved = true },
    /* addresses loaded for later */
    { "wrmsr FS_BASE",          BYTES(0x0F, 0x30), REGS({ C, MSR_FS_BASE }, { D, 0x8000 }), GP },
    { "wrmsr GS_BASE",          BYTES(0x0F, 0x30), REGS({ C, MSR_GS_BASE }, { D, 0x8000 }), GP },
    { "wrmsr KERNEL_GS_BASE",   BYTES(0x0F, 0x30), REGS({ C, MSR_KERNEL_GS_BASE }, { D, 0x8000 }), GP },
    { "wrmsr LSTAR",            BYTES(0x0F, 0x30), REGS({ C, MSR_LSTAR }, { D, 0x8000 }), GP },
    { "wrmsr CSTAR",            BYTES(0x0F, 0x30), REGS({ C, MSR_CSTAR }, { D, 0x8000 }), GP },
    { "wrmsr SYSENTER_ESP",     BYTES(0x0F, 0x30), REGS({ C, MSR_SYSENTER_ESP }, { D, 0x8000 }), GP },
    { "wrmsr SYSENTER_EIP",     BYTES(0x0F, 0x30), REGS({ C, MSR_SYSENTER_EIP }, { D, 0x8000 }), GP },
    { "wrmsr GS_BASE, the upper half", BYTES(0x0F, 0x30), REGS({ C, MSR_GS_BASE }, { D, 0xFFFF8000u }), NONE_ },
    { "lgdt",                   BYTES(0x0F, 0x01, 0x13), REGS({ B, PTRS + 0x180 }), GP },
    { "lidt",                   BYTES(0x0F, 0x01, 0x1B), REGS({ B, PTRS + 0x180 }), GP },
    { "lldt",                   BYTES(0x0F, 0x00, 0xD0), REGS({ A, BADLDT }), GP, .err = BADLDT },
    { "ltr",                    BYTES(0x0F, 0x00, 0xD8), REGS({ A, BADTSS }), GP, .err = BADTSS },
    { "ltr, the upper half",    BYTES(0x0F, 0x00, 0xD8), REGS({ A, GOODTSS }), NONE_ },
    /* deliveries */
    { "int, the gate's offset", BYTES(0xCD, 0x20), .vec = GP },
    { "int, the gate's offset, at CPL 3", BYTES(0xCD, 0x20), .vec = GP, .user = true },
    { "int, the gate's stack",  BYTES(0xCD, 0x21), .vec = SS },
    { "int, the stack's third push", BYTES(0xCD, 0x22), .vec = SS, .moved = true },
    { "int, the stack's third push, at CPL 3", BYTES(0xCD, 0x22), .vec = SS, .user = true, .moved = true },
    { "int, the gate's offset and stack", BYTES(0xCD, 0x23), .vec = GP },
};

static void frame(uam_machine *m, uint64_t a, uint64_t ip, uint64_t cs, uint64_t v2, uint64_t v3, uint64_t v4)
{
    const uint64_t v[] = { ip, cs, v2, v3, v4 };
    for (unsigned i = 0; i < 5; i++)
        wr(m, a + 8 * i, 8, v[i]);
}

static uam_machine *place(const tcase *t, bool jit)
{
    uam_machine *m = machine(jit);
    uam_cpu *c = cpu_of(m);
    wr(m, PTRS, 8, HOLE);
    wr(m, PTRS + 0x10, 8, HOLE);
    wr(m, PTRS + 0x18, 2, CS64);
    wr(m, PTRS + 0x20, 8, OKAY);
    wr(m, PTRS + 0x28, 2, CS64);
    wr(m, PTRS + 0x30, 4, 0);
    wr(m, PTRS + 0x34, 2, BADGATE);
    frame(m, PTRS + 0x40, HOLE, CS64, 0, 0, 0);
    frame(m, PTRS + 0x80, HOLE, UCS64, STACK, UDS, 0);
    frame(m, PTRS + 0xC0, HOLE, CS64, 2, STACK, DS32);
    frame(m, PTRS + 0x100, HOLE, UCS64, 2, STACK, UDS);
    frame(m, PTRS + 0x140, OKAY, CS64, 2, HOLE, DS32);
    wr(m, PTRS + 0x180, 2, 0xFFF);
    wr(m, PTRS + 0x182, 8, HOLE);
    wr(m, FRAMES, 2, 0xFEEB);                   /* the first bytes of the two halves' pages */
    wr(m, FRAMES + 0x1000, 2, 0xFEEB);
    const uint64_t at = t->at ? t->at : CODE;
    /* (a physical write: the case's own page) */
    const uint64_t pa = at < RAM_SIZE ? at : FRAMES + (at >= HIGH ? 0x1000 : 0) + (at & 0xFFF);
    for (unsigned i = 0; i < t->len; i++)
        wr(m, pa + i, 1, t->code[i]);
    if (at < RAM_SIZE || (pa & 0xFFF) + t->len <= 0xFFE)
        wr(m, pa + t->len, 2, 0xFEEB);
    for (unsigned r = 0; r < X86_NGPR; r++)
        x86_set_gpr(c, r, UINT64_C(0x0101010101010101) * (r + 1));
    x86_set_gpr(c, X86_RSP, STACK);
    for (unsigned i = 0; i < UAM_ARRAY_LEN(t->reg); i++)
        if (t->reg[i].r || t->reg[i].v)
            x86_set_gpr(c, t->reg[i].r, t->reg[i].v);
    if (t->user)
        CHECK(x86_load_seg_nocheck(c, X86_SEG_CS, UCS64) == UAM_OK
              && x86_load_seg_nocheck(c, X86_SEG_SS, UDS) == UAM_OK, "CPL 3");
    c->pc = at;
    return m;
}

static uint64_t digest(uam_machine *m)
{
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take: %s", uam_snapshot_error());
    const uint64_t d = s ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    return d;
}

typedef struct before {
    uint64_t gpr[X86_NGPR], frames[0x3000 / 8], gdt, idt, pc;
    uint32_t flags;
    uint16_t ss, cs, tr, ldtr;
} before;

static void note(uam_machine *m, before *b)
{
    for (unsigned r = 0; r < X86_NGPR; r++)
        b->gpr[r] = x86_gpr(cpu_of(m), r);
    for (unsigned i = 0; i < 0x3000 / 8; i++)
        b->frames[i] = rd(m, FRAMES + 8 * i, 8);
    b->flags = x86_get_rflags(cpu_of(m));
    b->ss = x86_seg_sel(cpu_of(m), X86_SEG_SS);
    b->cs = x86_seg_sel(cpu_of(m), X86_SEG_CS);
    b->gdt = x86_st(cpu_of(m))->gdtr.base;
    b->idt = x86_st(cpu_of(m))->idtr.base;
    b->tr = x86_st(cpu_of(m))->tr.sel;
    b->ldtr = x86_st(cpu_of(m))->ldtr.sel;
    b->pc = cpu_of(m)->pc;
}

#define STEPS 24

static uint64_t run_case(const tcase *t, bool jit)
{
    static before b, a;
    uam_machine *m = place(t, jit);
    uam_cpu *c = cpu_of(m);
    const char *on = jit ? "JIT" : "interpreter";
    note(m, &b);
    uam_machine_run(m, STEPS);
    note(m, &a);

    /* what happened: an exception's handler spins at its own address */
    int vec = NONE_;
    for (unsigned v = 0; v < 64; v++)
        if (c->pc == handler(v))
            vec = (int)v;
    const uint64_t at = t->at ? t->at : CODE, sp = x86_gpr(c, X86_RSP);
    const bool has_err = vec == 8 || (vec >= 10 && vec <= 14);
    const uint64_t err = vec >= 0 && has_err ? rd(m, sp, 8) : 0, f = sp + (has_err ? 8 : 0);
    if (table) {
        if (vec == NONE_)
            printf("%-42s %-11s completes, pc=%#llx\n", t->what, on, (unsigned long long)c->pc);
        else
            printf("%-42s %-11s vector %d, code %#llx, at %+lld, RSP %+lld, CR2 %#llx\n", t->what, on, vec,
                   (unsigned long long)err, (long long)(rd(m, f, 8) - at),
                   (long long)(rd(m, f + 24, 8) - b.gpr[X86_RSP]), (unsigned long long)x86_st(c)->cr2);
    }
    const uint64_t d = digest(m);
    if (table) {
        tm_free(m);
        return d;
    }
    CHECK(x86_st(c)->cr2 == 0xC2C2, "%s, %s: CR2 is %#llx", t->what, on, (unsigned long long)x86_st(c)->cr2);
    CHECK(vec == t->vec, "%s, %s: vector %d, not %d (pc %#llx)", t->what, on, vec, t->vec, (unsigned long long)c->pc);
    if (vec == t->vec && vec == NONE_) {
        const uint64_t end = t->end ? t->end : at + t->len;
        CHECK(c->pc == end, "%s, %s: at %#llx, not %#llx", t->what, on, (unsigned long long)c->pc, (unsigned long long)end);
    } else if (vec == t->vec) {
        const uint64_t want = t->off == ~0u ? t->end : at + t->off;
        CHECK(err == t->err, "%s, %s: error code %#llx", t->what, on, (unsigned long long)err);
        CHECK(rd(m, f, 8) == want, "%s, %s: RIP %#llx, not %#llx", t->what, on, (unsigned long long)rd(m, f, 8),
              (unsigned long long)want);
        CHECK(rd(m, f + 8, 8) == b.cs && rd(m, f + 32, 8) == b.ss, "%s, %s: CS:SS %#llx:%#llx", t->what, on,
              (unsigned long long)rd(m, f + 8, 8), (unsigned long long)rd(m, f + 32, 8));
        CHECK(rd(m, f + 24, 8) == b.gpr[X86_RSP], "%s, %s: RSP %#llx, not %#llx", t->what, on,
              (unsigned long long)rd(m, f + 24, 8), (unsigned long long)b.gpr[X86_RSP]);
        CHECK(a.gdt == b.gdt && a.idt == b.idt && a.tr == b.tr && a.ldtr == b.ldtr, "%s, %s: a system register changed",
              t->what, on);
        if (!t->moved) {
            CHECK(rd(m, f + 16, 8) == b.flags, "%s, %s: RFLAGS %#llx, not %#x", t->what, on,
                  (unsigned long long)rd(m, f + 16, 8), b.flags);
            for (unsigned r = 0; r < X86_NGPR; r++)
                CHECK(r == X86_RSP || a.gpr[r] == b.gpr[r], "%s, %s: register %u changed", t->what, on, r);
            CHECK(!memcmp(a.frames, b.frames, sizeof(a.frames)), "%s, %s: memory changed", t->what, on);
        }
    }
    if (!strcmp(t->what, "rep stosq up to the hole"))
        CHECK(a.gpr[X86_RDI] == HOLE && a.gpr[X86_RCX] == 5 && a.frames[0xFF8 / 8] == b.gpr[X86_RAX]
              && a.frames[0x1000 / 8] == b.frames[0x1000 / 8], "%s, %s: RDI %#llx, RCX %llu", t->what, on,
              (unsigned long long)a.gpr[X86_RDI], (unsigned long long)a.gpr[X86_RCX]);
    if (!strcmp(t->what, "rep movsb up to the hole"))
        CHECK(a.gpr[X86_RSI] == HOLE && a.gpr[X86_RDI] == HIGH + 0x83 && a.gpr[X86_RCX] == 5, "%s, %s: RSI %#llx, RCX %llu",
              t->what, on, (unsigned long long)a.gpr[X86_RSI], (unsigned long long)a.gpr[X86_RCX]);
    if (!strcmp(t->what, "syscall at the edge"))
        CHECK(a.gpr[X86_RCX] == HOLE, "%s, %s: RCX %#llx", t->what, on, (unsigned long long)a.gpr[X86_RCX]);
    tm_free(m);

    /* cut at every instruction, and on with it on a machine that has run nothing */
    for (unsigned k = 0; k < 10; k++) {
        uam_machine *p = place(t, jit), *q = machine(jit);
        uam_snapshot *s = NULL;
        if (k)
            uam_machine_run(p, k);
        CHECK(uam_snapshot_take(p, &s) == UAM_OK && uam_snapshot_restore(q, s) == UAM_OK, "%s, %s: a snapshot at %u: %s",
              t->what, on, k, uam_snapshot_error());
        uam_snapshot_free(s);
        uam_machine_run(q, STEPS - k);
        CHECK(digest(q) == d, "%s, %s: cut at %u it ends elsewhere (pc %#llx)", t->what, on, k,
              (unsigned long long)cpu_of(q)->pc);
        tm_free(p);
        tm_free(q);
    }
    return d;
}

/* A page fault whose handler is in the hole is a double fault; where the double fault's is
 * too, the hart shuts down. */
static void test_double(bool jit)
{
    for (unsigned k = 0; k < 2; k++) {
        uam_machine *m = machine(jit);
        uam_cpu *c = cpu_of(m);
        gate(m, 14, HOLE, 1);
        if (k)
            gate(m, 8, HOLE, 1);
        wr(m, CODE, 4, 0xFEEB038B);              /* mov eax, [rbx]; jmp $ */
        x86_set_gpr(c, X86_RBX, 0x40000000);
        x86_set_gpr(c, X86_RSP, STACK);
        uam_machine_run(m, 10);
        if (k)
            CHECK(x86_st(c)->shutdown, "no #PF, #GP or #DF handler: shut down");
        else
            CHECK(c->pc == handler(DF) && rd(m, x86_gpr(c, X86_RSP) + 8, 8) == CODE, "a double fault at the load (pc %#llx)",
                  (unsigned long long)c->pc);
        tm_free(m);
    }
}

/* Outside 64-bit mode nothing is out of the hole's way: 32-bit code of IA-32e mode cuts its
 * linear addresses, and WRMSR has its rule in every mode. */
static void test_compat(bool jit)
{
    uam_machine *m = machine(jit);
    uam_cpu *c = cpu_of(m);
    CHECK(x86_load_seg_nocheck(c, X86_SEG_CS, CS32) == UAM_OK && x86_load_seg_nocheck(c, X86_SEG_SS, DS32) == UAM_OK,
          "32-bit code");
    wr(m, CODE, 8, UINT64_C(0xFEEB00000010838B));   /* mov eax, [ebx + 0x10]; jmp $ */
    x86_set_gpr(c, X86_RBX, 0xFFFFFFFF00200000u);
    uam_machine_run(m, 10);
    CHECK(c->pc == CODE + 6 && x86_gpr(c, X86_RAX) == rd(m, FRAMES + 0x10, 4), "a load of 32-bit code");
    CHECK(x86_wrmsr(c, MSR_LSTAR, HOLE) != UAM_OK && x86_st(c)->lstar == OKAY, "WRMSR in 32-bit code");
    tm_free(m);
}

int main(int argc, char **argv)
{
    table = argc > 1 && !strcmp(argv[1], "table");
    for (unsigned k = 0; k < (table ? 1 : 2); k++) {
        kept = k;
        for (unsigned i = 0; i < UAM_ARRAY_LEN(cases); i++) {
            const uint64_t x = run_case(&cases[i], false), y = run_case(&cases[i], true);
            CHECK(table || x == y, "%s: the backends end apart", cases[i].what);
        }
        for (int jit = 0; !table && jit < 2; jit++) {
            test_double(jit);
            test_compat(jit);
        }
    }
    if (table)
        return 0;
    printf("test_canonical: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed != 0;
}
