/*
 * viewtest.c - Copiers behind the processor's TLB (tests/view/view_test.h), MIPS32, for
 * mips-view-test: the image in kseg0, the slots at 0x00400000 in eight entries written in place.
 * The segments alone tell the supervisor from the user here, so a slot is theirs alike.
 */
#include <stdint.h>

#define VBASE     0x00400000u
#define WINDOW(p) ((volatile uint8_t *)(0x80000000u + (p)))
#define COPIER    ((volatile uint32_t *)0xBFD02000u)
#define UART0     ((volatile uint8_t *)0xBFD003F8u)
#define FINISHER  ((volatile uint32_t *)0xBFD00010u)
#define DEV32(v)  (v)

#include "../view/view_test.h"

typedef struct frame_ { uint32_t x[32], hi, lo; } frame_;

uint32_t trap_handler(frame_ *f);
uint32_t trap_handler(frame_ *f)
{
    uint32_t cause, epc;
    (void)f;
    __asm__ volatile("mfc0 %0, $13; mfc0 %1, $14" : "=r"(cause), "=r"(epc));
    hold((cause >> 2 & 31) == 8, "an exception", cause, epc);   /* syscall */
    for (volatile unsigned i = 0; i < 5; i++) {}
    return epc + 4;
}

static void arch_trap(void) { __asm__ volatile("syscall" ::: "memory"); }

static uint32_t lo[SLOTS];

static void arch_map(unsigned slot, uint32_t pa, unsigned h)
{
    lo[slot] = h == CLOSED ? 1u : pa >> 12 << 6 | 3u << 3 | (h == READ_ONLY ? 0 : 4u) | 2u | 1u;
    __asm__ volatile("mtc0 %0, $10; mtc0 %1, $0; mtc0 $zero, $5; mtc0 %2, $2; mtc0 %3, $3; ehb; tlbwi; ehb"
                     :: "r"(VBASE + (slot & ~1u) * PAGE), "r"(slot / 2), "r"(lo[slot & ~1u]), "r"(lo[slot | 1u]) : "memory");
}

static int arch_allows(unsigned h, int user, int write)
{
    (void)user;
    return h != CLOSED && !(h == READ_ONLY && write);
}

static void arch_init(void) {}

/* start.S takes the whole of the stack for a trap: the test is on one of its own. */
static uint8_t stack[8192] __attribute__((aligned(16)));

int main(void);
int main(void)
{
    __asm__ volatile("move $sp, %0; jal view_test; nop" :: "r"(stack + sizeof(stack) - 32) : "memory");
    for (;;) {}
}
