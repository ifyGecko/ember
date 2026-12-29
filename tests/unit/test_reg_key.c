/*
 * test_reg_key.c - A register written from outside the guest leaves the hart's keys
 * (cpu->priv, cpu->code_key: what translated code is made for) as the guest's own write of
 * it would. Each case runs a loop whose head is hooked; once the loop's block has run (and
 * is hot enough for the JIT), the hook writes a register through the register file
 * (uam_cpu_reg_write, by the ISA's register name where it has one, as a board's HLE does),
 * and the loop's next pass must run code made for the new state:
 *
 *   mips-fcsr     FCSR's Invalid Enable set: 0/0 in DIV.S raises the FP exception
 *   ppc-fpscr     the FPSCR's VE set (MSR FE0/FE1 precise): 0/0 in fdiv raises the
 *                 program exception
 *   x86-cs-base   real mode, CS (selector and base) moved under the pc: a short jump
 *                 that wrapped at IP 0xFFFF under the old base does not under the new
 *   6502-d        P's D set: ADC adds in decimal
 *   8051-bank     PSW's RS0 set: MOV R0 writes bank 1's R0
 *
 * and the same through the debugger's register view between two runs (uam_debug_reg_write,
 * the route of gdb and the monitor; the rules engine's is the view's write too) where the
 * view has the register: mips-fcsr-debug, ppc-fpscr-debug, 6502-d-debug, 8051-bank-debug;
 * and a board's write between runs followed by uam_cpu_regs_written: x86-cs-base-between.
 * Every case on the interpreter and on the JIT. (x86's MXCSR is in the code key too, but
 * the code made for its masks gives what the other gives: no case can tell them apart.)
 *
 * `test_reg_key -v` prints each case's result.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../isa/mips32/mips.h"
#include "test_machine.h"
#include "uam/debug.h"
#include "uam/isa/m6502.h"
#include "uam/isa/mcs51.h"
#include "uam/isa/mips32.h"
#include "uam/isa/ppc.h"
#include "uam/isa/x86.h"

static int n_checks, n_failed;
static bool verbose;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

enum route { IN_HOOK, DEBUG_VIEW, BETWEEN };

/* The hooked loop: the write is made at the WRITE_AT-th arrival at the loop's head. */
#define WRITE_AT 40u

typedef struct kcase {
    const char *name;
    uam_machine *m;
    void (*write)(struct kcase *k, uam_cpu *cpu);   /* the outside write */
    unsigned arrivals;
    unsigned n_exc;                                 /* exceptions seen (stopped there) */
    unsigned n_exc_before;                          /* ... before the write */
    bool written;
} kcase;

static uam_hook_action head_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    kcase *k = ctx;
    (void)pc;
    if (++k->arrivals == WRITE_AT && k->write) {
        k->n_exc_before = k->n_exc;
        k->write(k, cpu);
        k->written = true;
    }
    return UAM_HOOK_CONTINUE;
}

static uam_hook_action exc_hook(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    kcase *k = ctx;
    (void)cpu;
    (void)e;
    k->n_exc++;
    return UAM_HOOK_STOP;
}

/* A register by the name the ISA's register descriptors give it, as a board finds it. */
static const uam_regdesc *reg(uam_cpu *cpu, const char *name)
{
    for (size_t i = 0; i < cpu->isa->n_regs; i++)
        if (!strcmp(cpu->isa->regs[i].name, name))
            return &cpu->isa->regs[i];
    fprintf(stderr, "no register %s in %s\n", name, cpu->isa->name);
    exit(1);
}

static void raw_set(uam_cpu *cpu, const char *name, uint64_t v)
{
    const uam_regdesc *r = reg(cpu, name);
    uam_cpu_reg_write(cpu, r->offset, r->width, v);
}

static uint64_t raw_get(uam_cpu *cpu, const char *name)
{
    const uam_regdesc *r = reg(cpu, name);
    return uam_cpu_reg_read(cpu, r->offset, r->width);
}

/* Through the debugger's register view, by its name for the register. */
static void debug_set(uam_cpu *cpu, const char *name, uint64_t v)
{
    unsigned regno;
    CHECK(uam_isa_reg_by_name(cpu->isa, name, &regno), "%s: no register %s", cpu->isa->name, name);
    CHECK(uam_debug_reg_write(cpu, regno, v, NULL), "%s: writing %s", cpu->isa->name, name);
}

static uint64_t debug_get(uam_cpu *cpu, const char *name)
{
    unsigned regno;
    uint64_t v = 0;
    CHECK(uam_isa_reg_by_name(cpu->isa, name, &regno) && uam_debug_reg_read(cpu, regno, &v, NULL),
          "%s: reading %s", cpu->isa->name, name);
    return v;
}

static void load(uam_machine *m, uint64_t a, const void *b, size_t n)
{
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, n) == UAM_OK, "load at 0x%llx",
          (unsigned long long)a);
}

static uint8_t peek8(uam_machine *m, uint64_t a)
{
    uint64_t v = 0;
    CHECK(uam_bus_read(uam_machine_bus(m), a, 1, UAM_ACC_LE | UAM_ACC_PHYS | UAM_ACC_DEBUG, &v)
          == UAM_OK, "read at 0x%llx", (unsigned long long)a);
    return (uint8_t)v;
}

/* Seal at entry on the backend asked for, hook the loop's head, watch exceptions. */
static uam_cpu *start(kcase *k, uam_machine *m, uint64_t entry, uint64_t head, bool jit)
{
    k->m = m;
    tm_seal_at(m, entry);
    CHECK(uam_machine_set_jit(m, jit) || !jit, "the JIT");
    CHECK(uam_hart_add_pc_hook(uam_machine_hart(m, 0), head, head_hook, k) == UAM_OK, "hook");
    CHECK(uam_machine_add_exc_hook(m, exc_hook, k) >= 0, "exception observer");
    return uam_machine_cpu(m, 0);
}

/* Run in the hook's route, or, for the other routes, up to the write's arrival, write,
 * and on. */
static void run(kcase *k, enum route how, void (*between)(kcase *k, uam_cpu *cpu))
{
    if (how != IN_HOOK) {
        k->write = NULL;
        uam_machine_run(k->m, 20 * WRITE_AT);   /* the loop's block run and hot */
        k->n_exc_before = k->n_exc;
        between(k, uam_machine_cpu(k->m, 0));
        k->written = true;
    }
    uam_machine_run(k->m, 40 * WRITE_AT);
}

static const char *backend(bool jit) { return jit ? "jit" : "interp"; }

/* ---- MIPS: FCSR's Invalid Enable ------------------------------------------------------ */

static void mips_fcsr_raw(kcase *k, uam_cpu *cpu)
{
    (void)k;
    uam_cpu_reg_write(cpu, MIPS_FCSR_OFF, 32, 1u << 11);   /* Enable V */
}

static void mips_fcsr_debug(kcase *k, uam_cpu *cpu)
{
    (void)k;
    debug_set(cpu, "fcsr", 1u << 11);
}

static void test_mips(bool jit, enum route how)
{
    kcase k = { .name = how == IN_HOOK ? "mips-fcsr" : "mips-fcsr-debug", .write = mips_fcsr_raw };
    uam_machine *m = tm_new(&uam_isa_mips32);
    CHECK(m && uam_mips_configure(uam_machine_hart(m, 0), &uam_mips_mz_ref) == UAM_OK, "MIPS");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x10000) == UAM_OK, "RAM");
    static const uint32_t code[] = {
        0x40086000u,   /* mfc0  t0, Status */
        0x3C092000u,   /* lui   t1, 0x2000 (CU1) */
        0x01094025u,   /* or    t0, t0, t1 */
        0x40886000u,   /* mtc0  t0, Status */
        0x000000C0u,   /* ehb */
        0x44800800u,   /* mtc1  zero, f1 */
        0x44801000u,   /* mtc1  zero, f2 */
        0x46020803u,   /* loop: div.s f0, f1, f2 (0/0) */
        0x1000FFFEu,   /* b     loop */
        0x00000000u,   /* nop */
    };
    load(m, 0x1000, code, sizeof code);
    uam_cpu *cpu = start(&k, m, 0x1000, 0x101C, jit);
    run(&k, how, mips_fcsr_debug);
    CHECK(k.written && k.n_exc_before == 0, "%s %s: no exception before the write", k.name, backend(jit));
    CHECK(k.n_exc == 1, "%s %s: the FP exception after the write (%u exceptions)", k.name,
          backend(jit), k.n_exc);
    if (verbose)
        printf("%s %s: %u exceptions, pc 0x%llx\n", k.name, backend(jit), k.n_exc,
               (unsigned long long)cpu->pc);
    tm_free(m);
}

/* ---- PowerPC: the FPSCR's VE ---------------------------------------------------------- */

static void ppc_fpscr_raw(kcase *k, uam_cpu *cpu)
{
    (void)k;
    raw_set(cpu, "fpscr", 0x80);   /* VE */
}

static void ppc_fpscr_debug(kcase *k, uam_cpu *cpu)
{
    (void)k;
    debug_set(cpu, "fpscr", 0x80);
}

static void test_ppc(bool jit, enum route how, const uam_isa *isa)
{
    const bool wide = isa == &uam_isa_ppc64;
    kcase k = { .name = how == IN_HOOK ? wide ? "ppc64-fpscr" : "ppc-fpscr"
                                       : wide ? "ppc64-fpscr-debug" : "ppc-fpscr-debug", .write = ppc_fpscr_raw };
    uam_machine *m = tm_new(isa);
    CHECK(m && uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x10000) == UAM_OK, "PowerPC");
    static const uint32_t code[] = {
        0x38602900u,   /* li    r3, 0x2900 (FP, FE0, FE1) */
        0x7C600124u,   /* mtmsr r3 */
        0x4C00012Cu,   /* isync */
        0xFC011024u,   /* loop: fdiv f0, f1, f2 (0/0) */
        0x4BFFFFFCu,   /* b     loop */
    };
    uint8_t be[sizeof code];
    for (size_t i = 0; i < sizeof code / 4; i++)
        for (unsigned b = 0; b < 4; b++)
            be[4 * i + b] = (uint8_t)(code[i] >> (24 - 8 * b));
    load(m, 0x1000, be, sizeof be);
    uam_cpu *cpu = start(&k, m, 0x1000, 0x100C, jit);
    run(&k, how, ppc_fpscr_debug);
    CHECK(k.written && k.n_exc_before == 0, "%s %s: no exception before the write", k.name, backend(jit));
    CHECK(k.n_exc == 1, "%s %s: the program exception after the write (%u exceptions)", k.name,
          backend(jit), k.n_exc);
    if (verbose)
        printf("%s %s: %u exceptions, pc 0x%llx\n", k.name, backend(jit), k.n_exc,
               (unsigned long long)cpu->pc);
    tm_free(m);
}

/* ---- x86: CS under the pc ------------------------------------------------------------- */

/* Real mode, CS 0x1000 (base 0x10000) at IP 0xFFF0, where a short jump forward wraps to
 * IP 0x0012; CS made 0x1002, base 0x10020, the pc (linear) staying, the IP is 0xFFD0 and
 * the same jump does not wrap: it reaches 0x20012, a UD2. */
static void x86_cs_raw(kcase *k, uam_cpu *cpu)
{
    (void)k;
    raw_set(cpu, "cs", 0x1002);
    raw_set(cpu, "cs.base", 0x10020);
}

static void x86_cs_between(kcase *k, uam_cpu *cpu)
{
    x86_cs_raw(k, cpu);
    uam_cpu_regs_written(cpu);
}

static void test_x86_cs(bool jit, enum route how)
{
    kcase k = { .name = how == IN_HOOK ? "x86-cs-base" : "x86-cs-base-between", .write = x86_cs_raw };
    uam_machine *m = tm_new(&uam_isa_x86_64);
    CHECK(m && uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x30000) == UAM_OK, "x86");
    static const uint8_t entry[] = { 0xEA, 0xF0, 0xFF, 0x00, 0x10 };   /* jmp 0x1000:0xFFF0 */
    static const uint8_t loop[] = { 0xEB, 0x20 };                       /* jmp short +0x20 */
    static const uint8_t back[] = { 0xE9, 0xDB, 0xFF };                 /* 0x10012: jmp 0xFFF0 */
    static const uint8_t ud2[] = { 0x0F, 0x0B };                        /* 0x20012 */
    load(m, 0x1000, entry, sizeof entry);
    load(m, 0x1FFF0, loop, sizeof loop);
    load(m, 0x10012, back, sizeof back);
    load(m, 0x20012, ud2, sizeof ud2);
    uam_cpu *cpu = start(&k, m, 0x1000, 0x1FFF0, jit);
    run(&k, how, x86_cs_between);
    CHECK(k.written && k.n_exc_before == 0, "%s %s: no exception before the write", k.name, backend(jit));
    CHECK(k.n_exc == 1 && cpu->pc == 0x20012, "%s %s: the jump reached the UD2 at 0x20012 "
          "(%u exceptions, pc 0x%llx)", k.name, backend(jit), k.n_exc, (unsigned long long)cpu->pc);
    if (verbose)
        printf("%s %s: %u exceptions, pc 0x%llx\n", k.name, backend(jit), k.n_exc,
               (unsigned long long)cpu->pc);
    tm_free(m);
}

/* ---- 6502: P's D ---------------------------------------------------------------------- */

static void m6502_d_raw(kcase *k, uam_cpu *cpu)
{
    (void)k;
    raw_set(cpu, "px", raw_get(cpu, "px") | UAM_M6502_P_D);
}

static void m6502_d_debug(kcase *k, uam_cpu *cpu)
{
    (void)k;
    debug_set(cpu, "p", debug_get(cpu, "p") | UAM_M6502_P_D);
}

static void test_6502(bool jit, enum route how)
{
    kcase k = { .name = how == IN_HOOK ? "6502-d" : "6502-d-debug", .write = m6502_d_raw };
    uam_machine *m = tm_new(&uam_isa_m6502);
    CHECK(m && uam_m6502_configure(uam_machine_hart(m, 0), &uam_m6502_nmos) == UAM_OK
          && uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x10000) == UAM_OK, "6502");
    static const uint8_t code[] = {
        0xA9, 0x09,         /* loop: lda #$09 */
        0x18,               /* clc */
        0x69, 0x01,         /* adc #$01 */
        0x85, 0x10,         /* sta $10 */
        0x4C, 0x00, 0x02,   /* jmp loop */
    };
    static const uint8_t vec[] = { 0x00, 0x02 };   /* the reset vector: 0x0200 */
    load(m, 0x200, code, sizeof code);
    load(m, 0xFFFC, vec, sizeof vec);
    uam_cpu *cpu = start(&k, m, 0x200, 0x200, jit);
    run(&k, how, m6502_d_debug);
    const uint8_t sum = peek8(m, 0x10);
    CHECK(k.written && k.n_exc == 0, "%s %s: no exception (%u)", k.name, backend(jit), k.n_exc);
    CHECK(sum == 0x10, "%s %s: 9 + 1 gave 0x%02x, want 0x10 (decimal)", k.name, backend(jit), sum);
    if (verbose)
        printf("%s %s: 9 + 1 = 0x%02x, pc 0x%llx\n", k.name, backend(jit), sum,
               (unsigned long long)cpu->pc);
    tm_free(m);
}

/* ---- 8051: PSW's register bank -------------------------------------------------------- */

static void mcs51_bank_raw(kcase *k, uam_cpu *cpu)
{
    (void)k;
    raw_set(cpu, "pswx", raw_get(cpu, "pswx") | 0x08);   /* RS0: bank 1 */
}

static void mcs51_bank_debug(kcase *k, uam_cpu *cpu)
{
    (void)k;
    debug_set(cpu, "psw", debug_get(cpu, "psw") | 0x08);
}

static void test_8051(bool jit, enum route how)
{
    kcase k = { .name = how == IN_HOOK ? "8051-bank" : "8051-bank-debug", .write = mcs51_bank_raw };
    uam_machine *m = tm_new(&uam_isa_mcs51);
    CHECK(m && uam_bus_map_ram(uam_machine_bus(m), "code", 0, 0x40000) == UAM_OK
          && uam_bus_map_ram(uam_machine_bus(m), "xram", UAM_MCS51_XDATA_BASE, 0x10000) == UAM_OK
          && uam_bus_map_ram(uam_machine_bus(m), "sfr", UAM_MCS51_SFR_BASE, 0x1000) == UAM_OK, "8051");
    static const uint8_t code[] = {
        0x78, 0x55,   /* loop: mov r0, #0x55 */
        0x80, 0xFC,   /* sjmp loop */
    };
    load(m, 0x200, code, sizeof code);
    uam_cpu *cpu = start(&k, m, 0x200, 0x200, jit);
    run(&k, how, mcs51_bank_debug);
    CHECK(k.written && k.n_exc == 0, "%s %s: no exception (%u)", k.name, backend(jit), k.n_exc);
    const uint64_t r0 = debug_get(cpu, "r0");   /* bank 1's, the bank PSW selects */
    CHECK(r0 == 0x55, "%s %s: bank 1's R0 is 0x%llx, want 0x55", k.name, backend(jit),
          (unsigned long long)r0);
    if (verbose)
        printf("%s %s: bank 1 R0 0x%llx, pc 0x%llx\n", k.name, backend(jit),
               (unsigned long long)r0, (unsigned long long)cpu->pc);
    tm_free(m);
}

int main(int argc, char **argv)
{
    verbose = argc > 1 && !strcmp(argv[1], "-v");
    for (int jit = 0; jit < 2; jit++) {
        test_mips(jit, IN_HOOK);
        test_mips(jit, DEBUG_VIEW);
        test_ppc(jit, IN_HOOK, &uam_isa_ppc32);
        test_ppc(jit, IN_HOOK, &uam_isa_ppc64);
        test_ppc(jit, DEBUG_VIEW, &uam_isa_ppc32);
        test_ppc(jit, DEBUG_VIEW, &uam_isa_ppc64);
        test_x86_cs(jit, IN_HOOK);
        test_x86_cs(jit, BETWEEN);
        test_6502(jit, IN_HOOK);
        test_6502(jit, DEBUG_VIEW);
        test_8051(jit, IN_HOOK);
        test_8051(jit, DEBUG_VIEW);
    }
    printf("test_reg_key: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
