/*
 * test_calls.c - Calls answered (uam/calls.h, REDESIGN 26.3).
 *
 * Every call instruction of every ISA that has some, in each encoding and byte order, on the
 * interpreter and the JIT:
 *   - answered: the handler sees its class, number, pc and next, once; the hart stands at the
 *     next instruction with the instruction counted and nothing else done; no observer, no
 *     count and no history entry of an exception;
 *   - declined, or of a class not asked for: the hart ends exactly as one with no instrument;
 *   - a trap that is no call, or a breakpoint the hart's state masks: not offered.
 * What an instruction leaves beside the pc: an IT block goes on (ARM), a loop the hardware
 * closes behind the call goes round (Xtensa); both also where the handler moves the hart
 * elsewhere, and across a snapshot at that boundary.
 * The calls that raise no exception (x86's SYSCALL, the 6502's BRK, the Z80's RST; REDESIGN
 * 26.16, S2) are offered by their ISA's helper: the same, declined they enter the guest's
 * software with no exception; placing and removing the instrument, and the trace, in the middle
 * of a run translate the code anew. The cuts, the records and the charges below run on each of
 * the three too, on both clocks and bus-timed where the ISA is.
 * Then, on RISC-V: the refusals of REDESIGN 26.7 and those of calls.h; instruments in their
 * order, removed inside a handler, stops asked for by one; a program that is calls and little
 * else, whose handler keeps state, cut and restored at every instruction; recorded and
 * replayed; the time a call charges, at every time limit, with a timer inside the charge; a
 * machine of harts with and without calls; the trace.
 *
 * Call numbers and handlers are this test's own.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../isa/x86/x86.h"
#include "test_machine.h"
#include "uam/calls.h"
#include "uam/clock.h"
#include "uam/exec.h"
#include "uam/isa/arm.h"
#include "uam/isa/avr.h"
#include "uam/isa/avr32.h"
#include "uam/isa/m6502.h"
#include "uam/isa/mips32.h"
#include "uam/isa/ppc.h"
#include "uam/isa/riscv.h"
#include "uam/isa/x86.h"
#include "uam/isa/xtensa.h"
#include "uam/isa/z80.h"
#include "uam/record.h"
#include "uam/snapshot.h"
#include "uam/state.h"
#include "uam/world.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)
#define ULL(x) ((unsigned long long)(x))

static FILE *log_file;
static int   saved_stderr = -1;

static void log_capture(void)
{
    fflush(stderr);
    log_file = tmpfile();
    saved_stderr = dup(2);
    dup2(fileno(log_file), 2);
}

static const char *log_release(void)
{
    static char buf[16384];
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    size_t n = fread(buf, 1, sizeof(buf) - 1, log_file);
    buf[n] = 0;
    fclose(log_file);
    return buf;
}

/* `expr` is true, and what it logged holds `line`. */
#define REFUSED(expr, line) do {                                           \
        log_capture();                                                     \
        const bool r_ = (expr);                                            \
        const char *l_ = log_release();                                    \
        CHECK(r_ && strstr(l_, line), "%s: %s; wanted \"%s\", logged:\n%s", #expr, \
              r_ ? "refused" : "not refused", line, l_);                   \
    } while (0)

/* n instructions (uam_machine_run's 0 is without end). */
static void run(uam_machine *m, uint64_t n)
{
    if (n)
        uam_machine_run(m, n);
}

static uint64_t digest(uam_machine *m)
{
    uam_snapshot *s = NULL;
    if (uam_snapshot_take(m, &s) != UAM_OK || !s) {
        CHECK(false, "a snapshot for the digest");
        return 0;
    }
    const uint64_t d = uam_snapshot_digest(s);
    uam_snapshot_free(s);
    return d;
}

static uint64_t exceptions(uam_machine *m, unsigned hart)
{
    uam_exec_stats st;
    uam_hart_get_stats(uam_machine_hart(m, hart), &st);
    return st.exceptions;
}

static uint64_t reg(uam_machine *m, const char *name)
{
    uint64_t v = 0;
    CHECK(uam_hart_reg_read(uam_machine_hart(m, 0), name, &v) == UAM_OK, "read %s", name);
    return v;
}

static void set_reg(uam_machine *m, const char *name, uint64_t v)
{
    CHECK(uam_hart_reg_write(uam_machine_hart(m, 0), name, v) == UAM_OK, "write %s", name);
}

static uam_hook_action count_exc(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    (void)cpu;
    (void)e;
    ++*(unsigned *)ctx;
    return UAM_HOOK_CONTINUE;
}

/* ---- every ISA's calls ----------------------------------------------------------------- */

#define ALL (UAM_CALL_SYSTEM | UAM_CALL_BREAK | UAM_CALL_TRAP)
#define SYS UAM_CALL_SYSTEM
#define BRK UAM_CALL_BREAK
#define TRP UAM_CALL_TRAP

typedef enum kind { RV, MIPS, M16, UMIPS, PPC, PPC_BOOKE, PPC64, ARM, AVR32, XT, X86, X64, M65, Z80 } kind;

typedef struct call_case {
    const char *name;
    kind        k;
    bool        big;
    unsigned    pre;         /* instructions before the call */
    unsigned    n;           /* the program's bytes, as they lie in memory */
    uint8_t     code[20];
    unsigned    cls;         /* 0: not offered */
    uint64_t    number;
    unsigned    at, next;    /* offsets from the program's start */
    bool        slot;        /* next unknown */
} call_case;

static const call_case cases[] = {
    { "riscv ecall", RV, false, 0, 4, { 0x73, 0, 0, 0 }, SYS, 0, 0, 4, false },
    { "riscv ebreak", RV, false, 1, 8, { 0x13, 0, 0, 0, 0x73, 0, 0x10, 0 }, BRK, 0, 4, 8, false },
    { "riscv c.ebreak", RV, false, 0, 2, { 0x02, 0x90 }, BRK, 0, 0, 2, false },
    { "riscv illegal", RV, false, 0, 4, { 0xFF, 0xFF, 0xFF, 0xFF }, 0, 0, 0, 0, false },

    { "mips syscall be", MIPS, true, 0, 4, { 0x00, 0x48, 0xD1, 0x4C }, SYS, 0x12345, 0, 4, false },
    { "mips syscall le", MIPS, false, 0, 4, { 0x4C, 0xD1, 0x48, 0x00 }, SYS, 0x12345, 0, 4, false },
    { "mips break", MIPS, true, 0, 4, { 0x00, 0x00, 0x55, 0x4D }, BRK, 0x155, 0, 4, false },
    { "mips teq", MIPS, true, 0, 4, { 0x00, 0x00, 0x0A, 0xB4 }, TRP, 0x2A, 0, 4, false },
    { "mips teqi", MIPS, true, 0, 4, { 0x04, 0x0C, 0x00, 0x00 }, TRP, 0, 0, 4, false },
    { "mips slot", MIPS, true, 1, 8, { 0x10, 0x00, 0x00, 0x04, 0x00, 0x00, 0x01, 0xCC }, SYS, 7,
      4, 0, true },
    { "mips reserved", MIPS, true, 0, 4, { 0x70, 0, 0, 0x3F }, 0, 0, 0, 0, false },   /* sdbbp */
    { "mips16 break be", M16, true, 0, 2, { 0xED, 0x45 }, BRK, 0x2A, 0, 2, false },
    { "mips16 break le", M16, false, 0, 2, { 0x45, 0xED }, BRK, 0x2A, 0, 2, false },
    { "mips16 slot", M16, true, 1, 4, { 0xE8, 0x20, 0xED, 0x45 }, BRK, 0x2A, 2, 0, true },
    { "micromips syscall be", UMIPS, true, 0, 4, { 0x01, 0x23, 0x8B, 0x7C }, SYS, 0x123, 0, 4, false },
    { "micromips syscall le", UMIPS, false, 0, 4, { 0x23, 0x01, 0x7C, 0x8B }, SYS, 0x123, 0, 4, false },
    { "micromips break", UMIPS, false, 0, 4, { 0x55, 0x01, 0x07, 0x00 }, BRK, 0x155, 0, 4, false },
    { "micromips break16", UMIPS, false, 0, 2, { 0x89, 0x46 }, BRK, 9, 0, 2, false },
    { "micromips teq", UMIPS, false, 0, 4, { 0x00, 0x00, 0x3C, 0xB0 }, TRP, 0xB, 0, 4, false },

    { "ppc sc", PPC, true, 0, 4, { 0x44, 0, 0, 0x02 }, SYS, 0, 0, 4, false },
    { "ppc twi", PPC, true, 0, 4, { 0x0F, 0xE0, 0x12, 0x34 }, TRP, 0x1234, 0, 4, false },
    { "ppc tweq", PPC, true, 0, 4, { 0x7C, 0x80, 0x00, 0x08 }, TRP, 0, 0, 4, false },
    { "ppc illegal", PPC, true, 0, 4, { 0, 0, 0, 0 }, 0, 0, 0, 0, false },
    { "booke sc", PPC_BOOKE, true, 0, 4, { 0x44, 0, 0, 0x02 }, SYS, 0, 0, 4, false },
    { "booke tw", PPC_BOOKE, true, 0, 4, { 0x7F, 0xE0, 0x00, 0x08 }, TRP, 0, 0, 4, false },
    { "ppc64 sc", PPC64, true, 0, 4, { 0x44, 0, 0, 0x02 }, SYS, 0, 0, 4, false },
    { "ppc64 sc 1", PPC64, true, 0, 4, { 0x44, 0, 0, 0x22 }, SYS, 1, 0, 4, false },
    { "ppc64 td", PPC64, true, 0, 4, { 0x7F, 0xE0, 0x00, 0x88 }, TRP, 0, 0, 4, false },
    { "ppc64 tdi", PPC64, true, 0, 4, { 0x0B, 0xE0, 0x00, 0x77 }, TRP, 0x77, 0, 4, false },

    { "arm svc", ARM, false, 0, 4, { 0x56, 0x34, 0x12, 0xEF }, SYS, 0x123456, 0, 4, false },
    { "arm bkpt", ARM, false, 0, 4, { 0x7D, 0xBC, 0x2A, 0xE1 }, BRK, 0xABCD, 0, 4, false },
    { "arm svc, big-endian data", ARM, true, 0, 4, { 0x56, 0x34, 0x12, 0xEF }, SYS, 0x123456, 0, 4, false },
    { "thumb svc", ARM, false, 0, 3, { 0x42, 0xDF, 0 }, SYS, 0x42, 0, 2, false },
    { "thumb bkpt", ARM, false, 0, 3, { 0x17, 0xBE, 0 }, BRK, 0x17, 0, 2, false },
    { "arm undefined", ARM, false, 0, 4, { 0xF0, 0, 0xF0, 0xE7 }, 0, 0, 0, 0, false },

    { "avr32 scall", AVR32, true, 0, 2, { 0xD7, 0x33 }, SYS, 0, 0, 2, false },
    { "avr32 breakpoint", AVR32, true, 0, 2, { 0xD6, 0x73 }, BRK, 0, 0, 2, false },

    { "xtensa syscall", XT, false, 0, 3, { 0x00, 0x50, 0x00 }, SYS, 0, 0, 3, false },
    { "xtensa break", XT, false, 0, 3, { 0x30, 0x4A, 0x00 }, BRK, 0xA3, 0, 3, false },
    { "xtensa break.n", XT, false, 0, 2, { 0x2D, 0xF6 }, BRK, 0x60, 0, 2, false },
    { "xtensa syscall be", XT, true, 0, 3, { 0x00, 0x05, 0x00 }, SYS, 0, 0, 3, false },
    { "xtensa break be", XT, true, 0, 3, { 0x03, 0xA4, 0x00 }, BRK, 0xA3, 0, 3, false },
    { "xtensa break.n be", XT, true, 0, 2, { 0xD2, 0x6F }, BRK, 0x60, 0, 2, false },
    { "xtensa illegal", XT, false, 0, 3, { 0, 0, 0 }, 0, 0, 0, 0, false },

    { "x86 int n", X86, false, 0, 2, { 0xCD, 0x42 }, SYS, 0x42, 0, 2, false },
    { "x86 int n, prefixed", X86, false, 0, 4, { 0x66, 0x2E, 0xCD, 0x42 }, SYS, 0x42, 0, 4, false },
    { "x86 int3", X86, false, 0, 1, { 0xCC }, BRK, 3, 0, 1, false },
    { "x86 int1", X86, false, 0, 1, { 0xF1 }, BRK, 1, 0, 1, false },
    { "x86 into", X86, false, 2, 5, { 0xB0, 0x7F, 0x04, 0x01, 0xCE }, TRP, 4, 4, 5, false },
    { "x86 sti; int n", X86, false, 1, 3, { 0xFB, 0xCD, 0x21 }, SYS, 0x21, 1, 3, false },
    { "x86 ud2", X86, false, 0, 2, { 0x0F, 0x0B }, 0, 0, 0, 0, false },

    { "x86 syscall", X64, false, 0, 2, { 0x0F, 0x05 }, SYS, 0, 0, 2, false },
    { "x86 syscall, prefixed", X64, false, 1, 4, { 0x90, 0x48, 0x0F, 0x05 }, SYS, 0, 1, 4, false },
    { "x86 sti; syscall", X64, false, 1, 3, { 0xFB, 0x0F, 0x05 }, SYS, 0, 1, 3, false },
    { "x86 64-bit int n", X64, false, 0, 2, { 0xCD, 0x42 }, SYS, 0x42, 0, 2, false },
    { "x86 32-bit syscall", X86, false, 0, 2, { 0x0F, 0x05 }, 0, 0, 0, 0, false },   /* #UD */
    { "x86 sysenter", X64, false, 0, 2, { 0x0F, 0x34 }, 0, 0, 0, 0, false },         /* #UD */

    { "6502 brk", M65, false, 0, 2, { 0x00, 0x42 }, SYS, 0x42, 0, 2, false },
    { "6502 brk behind", M65, false, 2, 4, { 0xE8, 0xC8, 0x00, 0xFF }, SYS, 0xFF, 2, 4, false },
    { "z80 rst 00", Z80, false, 0, 1, { 0xC7 }, SYS, 0x00, 0, 1, false },
    { "z80 rst 08", Z80, false, 0, 1, { 0xCF }, SYS, 0x08, 0, 1, false },
    { "z80 rst 10", Z80, false, 0, 1, { 0xD7 }, SYS, 0x10, 0, 1, false },
    { "z80 rst 18", Z80, false, 0, 1, { 0xDF }, SYS, 0x18, 0, 1, false },
    { "z80 rst 20", Z80, false, 0, 1, { 0xE7 }, SYS, 0x20, 0, 1, false },
    { "z80 rst 28", Z80, false, 0, 1, { 0xEF }, SYS, 0x28, 0, 1, false },
    { "z80 rst 30", Z80, false, 0, 1, { 0xF7 }, SYS, 0x30, 0, 1, false },
    { "z80 rst 38", Z80, false, 0, 1, { 0xFF }, SYS, 0x38, 0, 1, false },
    { "z80 rst, prefixed", Z80, false, 0, 2, { 0xFD, 0xD7 }, SYS, 0x10, 0, 2, false },
    { "z80 ei; rst", Z80, false, 1, 2, { 0xFB, 0xE7 }, SYS, 0x20, 1, 2, false },
};

/* A call that raises no exception: its lifter offers it. */
static bool lifted(const call_case *c)
{
    return c->k == M65 || c->k == Z80 || (c->k == X64 && c->cls && !c->number);
}
static bool thumb(const call_case *c) { return c->k == ARM && c->n == 3; }

/* The x86 hart in 64-bit mode at CPL 0, SYSCALL enabled and going to `entry`: 2 MiB of memory
 * mapped as it is, the tables from 0x8000 on. */
static void long_mode(uam_machine *m, uint64_t entry)
{
    static const uint64_t gdt[] = { 0, 0x00AF9A000000FFFFull, 0x00CF92000000FFFFull, 0x00CFF2000000FFFFull,
                                    0x00AFFA000000FFFFull };
    uam_space *sp = uam_machine_space(m);
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    uam_status st = UAM_OK;
    for (unsigned i = 0; i < UAM_ARRAY_LEN(gdt); i++)
        uam_space_write(sp, 0x8000 + 8 * i, 8, UAM_ACC_LE, gdt[i]);
    uam_space_write(sp, 0x9000, 8, UAM_ACC_LE, 0xA007);
    uam_space_write(sp, 0xA000, 8, UAM_ACC_LE, 0xB007);
    uam_space_write(sp, 0xB000, 8, UAM_ACC_LE, 0x87);
#define SET(id, v) do { if (st == UAM_OK) st = cpu->isa->sysreg_write(cpu, id, v); } while (0)
    SET(X86_SR_GDTR_BASE, 0x8000);
    SET(X86_SR_GDTR_LIMIT, sizeof gdt - 1);
    SET(X86_SR_CR4, CR4_PAE);
    SET(X86_SR_CR3, 0x9000);
    if (st == UAM_OK) st = x86_wrmsr(cpu, MSR_EFER, EFER_LME | EFER_SCE);
    SET(X86_SR_CR0, CR0_ET | CR0_PE | CR0_PG);
#undef SET
    if (st == UAM_OK) st = x86_wrmsr(cpu, MSR_STAR, UINT64_C(0x0010000800000000));   /* 08/10; 23/2B and 1B */
    if (st == UAM_OK) st = x86_wrmsr(cpu, MSR_LSTAR, entry);
    if (st == UAM_OK) st = x86_load_seg_nocheck(cpu, X86_SEG_CS, 0x08);
    if (st == UAM_OK) st = x86_load_seg_nocheck(cpu, X86_SEG_SS, 0x10);
    CHECK(st == UAM_OK && x86_priv_code(cpu->priv) == X86_CODE64, "64-bit mode");
}

/* A sealed machine at the program's start (*at, with its instruction-set bits); a spin after
 * the program where the hart may run on. */
static uam_machine *make(const call_case *c, bool jit, uint64_t *at)
{
    static const uam_isa *const isas[] = {
        &uam_isa_rv32, &uam_isa_mips32, &uam_isa_mips32, &uam_isa_mips32, &uam_isa_ppc32,
        &uam_isa_ppc32, &uam_isa_ppc64, &uam_isa_arm, &uam_isa_avr32, &uam_isa_xtensa,
        &uam_isa_x86_64, &uam_isa_x86_64, &uam_isa_m6502, &uam_isa_z80,
    };
    uint64_t pc = 0x1000, pa = 0x1000, base = 0;
    uam_machine *m = c->k == MIPS || c->k == M16 || c->k == UMIPS || c->k == ARM || c->k == XT
                     ? tm_new_order(isas[c->k], c->big) : tm_new(isas[c->k]);
    if (!m)
        exit(1);
    uam_hart *h = uam_machine_hart(m, 0);
    uam_space *sp = uam_machine_space(m);
    uam_status st = UAM_OK;
    switch (c->k) {
    case MIPS: pc = 0x80001000u; break;
    case M16: pc = 0x80001001u; st = uam_mips_configure(h, &uam_mips_m16_ref); break;
    case UMIPS: pc = 0x80001001u; st = uam_mips_configure(h, &uam_mips_mz_ref); break;
    case PPC_BOOKE: pc = pa = 0xFFFFF000u; st = uam_ppc_configure(h, &uam_ppc_booke_ref); break;
    case ARM: pc |= thumb(c); break;
    case XT: base = 0x40000000u; pc = pa = 0x40001000u; st = uam_xtensa_configure(h, &uam_xtensa_lx6); break;
    default: break;
    }
    CHECK(st == UAM_OK, "%s: the model", c->name);
    CHECK(uam_space_map_ram(sp, "ram", base, 0x100000) == UAM_OK, "RAM");
    if (c->k == PPC || c->k == PPC_BOOKE || c->k == X86 || c->k == X64)
        CHECK(uam_space_map_ram(sp, "high", 0xFFF00000u, 0x100000) == UAM_OK, "high RAM");
    if (c->k == MIPS || c->k == M16 || c->k == UMIPS)
        CHECK(uam_space_map_ram(sp, "boot", 0x1FC00000u, 0x1000) == UAM_OK, "boot RAM");
    tm_seal_at(m, pc);
    CHECK(uam_machine_set_jit(m, jit) == jit, "%s: the JIT", c->name);
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, c->code, c->n) == UAM_OK, "the program");
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    if (c->k == XT)       /* PS.WOE: interrupt level 0, so that a break is taken */
        CHECK(cpu->isa->sysreg_write(cpu, 230, 1u << 18) == UAM_OK, "PS");
    if (c->k == AVR32)    /* SR: supervisor mode, debug events not masked */
        CHECK(cpu->isa->sysreg_write(cpu, 0, 1u << 22) == UAM_OK, "SR");
    if (c->k == X64)
        long_mode(m, 0x2000);
    if (c->k == M65)      /* (it was reset through its vector) */
        uam_hart_set_pc(h, pc);
    *at = pc;
    return m;
}

typedef struct seen {
    unsigned         n;
    uam_call         c;
    uam_call_verdict v;
    uint64_t         next;       /* set, if not 0 */
    uint64_t         pc, now;    /* the hart's and the clock's inside the handler */
} seen;

static uam_call_verdict look(void *ctx, uam_hart *h, uam_call *c)
{
    seen *s = ctx;
    s->n++;
    s->c = *c;
    s->pc = uam_hart_pc(h);
    s->now = uam_clock_now(uam_machine_clock(uam_hart_brick(h)->machine));
    if (s->next)
        c->next = s->next;
    return s->v;
}

static void test_isa(const call_case *c, bool jit)
{
    const char *how = jit ? "jit" : "interp";
    uint64_t at;
    seen s = { .v = UAM_CALL_ANSWERED };
    unsigned observed = 0;
    uam_machine *m = make(c, jit, &at);
    const uint64_t to = c->slot ? at + 0x40 : at + c->next;
    if (c->slot)
        s.next = to;
    CHECK(uam_calls_create(m, "sys0", uam_hart_brick(uam_machine_hart(m, 0)),
                           &(uam_calls_config){ .classes = ALL, .fn = look, .ctx = &s }) != NULL,
          "%s: place", c->name);
    uam_hart_add_exc_hook(uam_machine_hart(m, 0), count_exc, &observed);
    uam_instrument *hist = uam_history_create(m, "history", NULL, 16);
    uam_machine_run(m, c->pre + 1);
    if (!c->cls) {
        CHECK(!s.n && observed == 1, "%s %s: no call: offered %u times, observed %u", c->name, how,
              s.n, observed);
        tm_free(m);
        return;
    }
    CHECK(s.n == 1 && (unsigned)s.c.cls == c->cls && s.c.number == c->number
              && s.c.pc == at + c->at && s.pc == s.c.pc && s.c.next_known == !c->slot
              && s.c.next == (c->slot ? UAM_CALL_NO_NEXT : at + c->next) && !s.c.cycles,
          "%s %s: seen %u times, class %u number 0x%llx pc 0x%llx (hart 0x%llx) next 0x%llx known %d",
          c->name, how, s.n, (unsigned)s.c.cls, ULL(s.c.number), ULL(s.c.pc), ULL(s.pc),
          ULL(s.c.next), s.c.next_known);
    CHECK(uam_hart_pc(uam_machine_hart(m, 0)) == to
              && uam_hart_icount(uam_machine_hart(m, 0)) == c->pre + 1,
          "%s %s: the hart at 0x%llx after %llu instructions, want 0x%llx after %u", c->name, how,
          ULL(uam_hart_pc(uam_machine_hart(m, 0))), ULL(uam_hart_icount(uam_machine_hart(m, 0))),
          ULL(to), c->pre + 1);
    CHECK(s.now == c->pre + 1, "%s %s: the clock at %llu in the handler", c->name, how, ULL(s.now));
    uam_hist_entry he[16];
    const size_t nh = uam_hart_history(uam_machine_hart(m, 0), he, 16);
    bool in_history = false;
    for (size_t i = 0; i < nh; i++)
        in_history |= he[i].kind == UAM_HIST_EXC;
    CHECK(!observed && !exceptions(m, 0) && !in_history,
          "%s %s: an exception: observed %u, counted %llu, in the history %d", c->name, how,
          observed, ULL(exceptions(m, 0)), in_history);
    CHECK(uam_calls_answered(uam_machine_find_instrument(m, "sys0")) == 1, "%s: answered", c->name);
    uam_instrument_remove(hist);
    tm_free(m);

    /* declined, and of a class not asked for, beside no instrument */
    uint64_t end[3], pc[3], count[3];
    for (unsigned k = 0; k < 3; k++) {
        seen d = { .v = UAM_CALL_DECLINED };
        m = make(c, jit, &at);
        const uam_calls_config cfg = { .classes = k == 1 ? ALL : ALL & ~c->cls, .fn = look, .ctx = &d };
        if (k)
            CHECK(uam_calls_create(m, "sys0", NULL, &cfg) != NULL, "%s: place", c->name);
        uam_machine_run(m, c->pre + 1);
        CHECK(d.n == (k == 1), "%s %s: offered %u times", c->name, how, d.n);
        end[k] = digest(m);
        pc[k] = uam_hart_pc(uam_machine_hart(m, 0));
        count[k] = exceptions(m, 0);
        tm_free(m);
    }
    for (unsigned k = 1; k < 3; k++)
        CHECK(end[k] == end[0] && pc[k] == pc[0] && count[k] == count[0] && count[0] == !lifted(c)
                  && (!lifted(c) || pc[0] != at + c->next),
              "%s %s: %s, the hart is at 0x%llx after %llu exceptions; with no instrument 0x%llx, %llu",
              c->name, how, k == 1 ? "declined" : "of another class", ULL(pc[k]), ULL(count[k]),
              ULL(pc[0]), ULL(count[0]));
}

/* A breakpoint that is a no-op in the hart's state is no call. */
static void test_masked(bool jit)
{
    static const struct { const char *name; unsigned sysreg; uint64_t v; } off[] = {
        { "avr32 breakpoint", 0, 1u << 22 | 1u << 27 },        /* SR.DM */
        { "xtensa break", 230, 1u << 18 | 6 },                 /* PS.INTLEVEL at the debug level */
    };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(off); k++)
        for (unsigned i = 0; i < UAM_ARRAY_LEN(cases); i++) {
            const call_case *c = &cases[i];
            if (strcmp(c->name, off[k].name))
                continue;
            uint64_t at;
            seen s = { .v = UAM_CALL_ANSWERED };
            uam_machine *m = make(c, jit, &at);
            uam_cpu *cpu = uam_machine_cpu(m, 0);
            CHECK(cpu->isa->sysreg_write(cpu, off[k].sysreg, off[k].v) == UAM_OK, "mask it");
            uam_calls_create(m, "sys0", NULL, &(uam_calls_config){ .classes = ALL, .fn = look, .ctx = &s });
            uam_machine_run(m, 1);
            CHECK(!s.n && uam_hart_pc(uam_machine_hart(m, 0)) == at + c->n,
                  "%s, masked: offered %u times, at 0x%llx", c->name, s.n,
                  ULL(uam_hart_pc(uam_machine_hart(m, 0))));
            tm_free(m);
        }
}

/* ---- what an instruction leaves beside the pc ------------------------------------------- */

/* movs r0, #0; cmp r0, #0; itte eq; svceq #1; moveq r1, #1; movne r2, #2; movs r3, #3; b . */
static const call_case it_block = {
    "it block", ARM, false, 0, 16,
    { 0x00, 0x20, 0x00, 0x28, 0x06, 0xBF, 0x01, 0xDF, 0x01, 0x21, 0x02, 0x22, 0x03, 0x23, 0xFE, 0xE7 },
    SYS, 1, 6, 8, false
};
/* movi.n a2, 5; movi.n a3, 0; loop a2, +7: { addi.n a3, a3, 1; syscall }; movi.n a4, 9; j . */
static const call_case loop_end = {
    "loop end", XT, false, 0, 17,
    { 0x0C, 0x52, 0x0C, 0x03, 0x76, 0x82, 0x04, 0x1B, 0x33, 0x00, 0x50, 0x00, 0x0C, 0x94, 0x06,
      0xFF, 0xFF }, SYS, 0, 9, 12, false
};

static void test_it(bool jit)
{
    for (unsigned way = 0; way < 3; way++) {   /* on; on across a snapshot; elsewhere */
        uint64_t at;
        seen s = { .v = UAM_CALL_ANSWERED };
        uam_machine *m = make(&it_block, jit, &at);
        /* make's Thumb rule is the program's length of 3: this one is Thumb too */
        uam_hart_set_pc(uam_machine_hart(m, 0), at | 1);
        at |= 1;
        if (way == 2)
            s.next = at + 10;           /* the movne alone, outside any block: it runs */
        uam_calls_create(m, "sys0", NULL, &(uam_calls_config){ .fn = look, .ctx = &s });
        set_reg(m, "r1", 0x55);
        set_reg(m, "r2", 0x66);
        uam_machine_run(m, 4);
        CHECK(s.n == 1 && s.c.next == at + 8, "svc in an IT block: next 0x%llx", ULL(s.c.next));
        if (way == 1) {
            uam_snapshot *snap = NULL;
            CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "a snapshot inside the IT block");
            uam_machine_run(m, 3);
            CHECK(uam_snapshot_restore(m, snap) == UAM_OK, "back into the IT block");
            uam_snapshot_free(snap);
        }
        uam_machine_run(m, 5);
        CHECK(reg(m, "r1") == (way == 2 ? 0x55 : 1) && reg(m, "r2") == (way == 2 ? 2 : 0x66)
                  && reg(m, "r3") == 3, "%s, way %u: r1 %llx r2 %llx r3 %llx after an IT block",
              jit ? "jit" : "interp", way, ULL(reg(m, "r1")), ULL(reg(m, "r2")), ULL(reg(m, "r3")));
        tm_free(m);
    }
}

static void test_loop_end(bool jit)
{
    uint64_t at;
    seen s = { .v = UAM_CALL_ANSWERED };
    uam_machine *m = make(&loop_end, jit, &at);
    uam_calls_create(m, "sys0", NULL, &(uam_calls_config){ .fn = look, .ctx = &s });
    uam_machine_run(m, 5);
    CHECK(s.n == 1 && s.c.next == at + 7 && uam_hart_pc(uam_machine_hart(m, 0)) == at + 7
              && reg(m, "lcount") == 3, "a syscall at LEND goes round: next 0x%llx, LCOUNT %llu",
          ULL(s.c.next), ULL(reg(m, "lcount")));
    uam_machine_run(m, 20);
    CHECK(s.n == 5 && reg(m, "a3") == 5 && reg(m, "a4") == 9 && !reg(m, "lcount")
              && s.c.next == at + 12,
          "%s: the loop ran %u calls, a3 %llu, a4 %llu, LCOUNT %llu", jit ? "jit" : "interp", s.n,
          ULL(reg(m, "a3")), ULL(reg(m, "a4")), ULL(reg(m, "lcount")));
    tm_free(m);

    /* elsewhere: the loop is not closed */
    s = (seen){ .v = UAM_CALL_ANSWERED };
    m = make(&loop_end, jit, &at);
    s.next = at + 12;
    uam_calls_create(m, "sys0", NULL, &(uam_calls_config){ .fn = look, .ctx = &s });
    uam_machine_run(m, 6);
    CHECK(s.n == 1 && reg(m, "a4") == 9 && reg(m, "lcount") == 4, "out of the loop: LCOUNT %llu",
          ULL(reg(m, "lcount")));
    tm_free(m);
}

/* An observer stops the run at a call a handler declined: the hart stands at the instruction,
 * and going on offers it again. And a call answered under x86's single-step flag leaves the
 * flag and owes no trap: the one of the instruction before it is the only kind there is, and
 * ember raises none (REDESIGN 26.16). */
static uam_hook_action stop_exc(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    (void)ctx;
    (void)cpu;
    (void)e;
    return UAM_HOOK_STOP;
}
static void test_observer(bool jit)
{
    uint64_t at;
    seen s = { .v = UAM_CALL_DECLINED };
    uam_machine *m = make(&cases[0], jit, &at);
    uam_hart *h = uam_machine_hart(m, 0);
    uam_calls_create(m, "sys0", NULL, &(uam_calls_config){ .fn = look, .ctx = &s });
    uam_hart_add_exc_hook(h, stop_exc, NULL);
    for (unsigned k = 1; k < 4; k++)
        CHECK(uam_machine_run(m, 5) == UAM_STOP_EXC_HOOK && uam_hart_pc(h) == at && s.n == k,
              "stopped at the call, offered %u times of %u", s.n, k);
    s.v = UAM_CALL_ANSWERED;
    const uint64_t before = uam_hart_icount(h);
    CHECK(uam_machine_run(m, 1) == UAM_STOP_INSN_LIMIT && uam_hart_pc(h) == at + 4
              && uam_hart_icount(h) == before + 1, "answered the fourth time");
    tm_free(m);

    static const call_case tf = { "x86 int n under TF", X86, false, 5, 8,
        { 0x9C, 0x58, 0x80, 0xCC, 0x01, 0x50, 0x9D, 0xCD }, SYS, 0, 7, 9, false };
    s = (seen){ .v = UAM_CALL_ANSWERED };
    unsigned observed = 0;
    m = make(&tf, jit, &at);   /* pushf; pop ax; or ah, 1; push ax; popf; int 0 */
    set_reg(m, "rsp", 0x8000);
    uam_hart_add_exc_hook(uam_machine_hart(m, 0), count_exc, &observed);
    uam_calls_create(m, "sys0", NULL, &(uam_calls_config){ .fn = look, .ctx = &s });
    uam_machine_run(m, 6);
    CHECK(s.n == 1 && !observed && uam_hart_pc(uam_machine_hart(m, 0)) == at + 9
              && (reg(m, "eflags") & 0x100), "int n under TF: offered %u, %u exceptions, at 0x%llx, "
          "eflags 0x%llx", s.n, observed, ULL(uam_hart_pc(uam_machine_hart(m, 0))), ULL(reg(m, "eflags")));
    tm_free(m);
}

/* ---- the rig ---------------------------------------------------------------------------- */

/* The program, on RISC-V but where a part of main says otherwise: a loop of four instructions,
 * the second a call; the register it counts in, which the handler reads, and one the handler
 * writes and the loop uses. */
static kind rig_kind = RV;
static bool rig_bus;       /* on a cycle clock, bus-timed too */
static uint32_t rig_div = 1;   /* the machine's ticks a cycle of the hart takes */

static const uam_isa *rig_isa(void)
{
    return rig_kind == RV ? &uam_isa_rv32 : rig_kind == X64 ? &uam_isa_x86_64
         : rig_kind == M65 ? &uam_isa_m6502 : &uam_isa_z80;
}
static const char *rig_in(void)
{
    return rig_kind == RV ? "a0" : rig_kind == X64 ? "rax" : rig_kind == M65 ? "x" : "bc";
}
static const char *rig_out(void)
{
    return rig_kind == RV ? "a1" : rig_kind == X64 ? "rdx" : rig_kind == M65 ? "a" : "hl";
}
static uint32_t rig_outv(uint64_t v)
{
    return (uint32_t)(rig_kind == M65 ? v & 0xFF : rig_kind == Z80 ? 0x4000 | (v & 0xFFF) : v);
}

/* addi a0, a0, 1; ecall; add a2, a2, a1; j the first */
static const uint32_t rv_loop[] = { 0x00150513, 0x00000073, 0x00B60633, 0xFF5FF06F };
#define RV_CODE 0x1000u

typedef struct rig {
    uam_machine    *m;
    uam_hart       *h;
    uam_instrument *i;
    uint64_t        kept;        /* the handler's state */
    uint64_t        calls;       /* how often it ran (this object, never restored) */
    uint64_t        now;         /* the clock in the last one */
    uint32_t        charge;
    unsigned        decline;     /* declines every decline-th call (0: none) */
    uint64_t        fired;       /* the timer's tick */
    uam_timer       t;
} rig;

/* Folds a0 and the time into its state and gives the guest what it holds. */
static uam_call_verdict keep(void *ctx, uam_hart *h, uam_call *c)
{
    rig *g = ctx;
    uint64_t a0;
    if (uam_hart_reg_read(h, rig_in(), &a0) != UAM_OK)
        abort();
    g->calls++;
    if (g->decline && a0 % g->decline == 0)
        return UAM_CALL_DECLINED;
    g->now = uam_clock_now(uam_machine_clock(g->m));
    g->kept = g->kept * 31 + a0 + g->now;
    uam_hart_reg_write(h, rig_out(), rig_outv(g->kept));
    c->cycles = g->charge ? (uint32_t)(a0 % (g->charge + 1)) : 0;
    return UAM_CALL_ANSWERED;
}
static void keep_save(void *ctx, uam_state_writer *w) { uam_state_put_u64(w, ((rig *)ctx)->kept); }
static void keep_restore(void *ctx, uam_state_reader *r) { ((rig *)ctx)->kept = uam_state_get_u64(r); }

static void fire(void *ctx)
{
    rig *g = ctx;
    g->fired = uam_clock_now(uam_machine_clock(g->m));
}

/* Before sealing: a hart (on a cycle clock if so) with the loop at its reset pc and a vector
 * that skips the instruction (csrr t0, mepc; addi t0, t0, 4; csrw mepc, t0; mret). */
static void rig_new(rig *g, uam_world *w, bool cycles)
{
    *g = (rig){ 0 };
    g->m = uam_machine_new(w, "main");
    g->h = g->m ? uam_machine_add_hart(g->m, "hart0", rig_isa()) : NULL;
    if (!g->h)
        exit(1);
    CHECK(uam_space_map_ram(uam_machine_space(g->m), "ram", 0, rig_kind == RV ? 0x4000 : 0x10000) == UAM_OK, "RAM");
    if (rig_kind == X64)
        CHECK(uam_space_map_ram(uam_machine_space(g->m), "high", 0xFFF00000u, 0x100000) == UAM_OK, "high RAM");
    if (cycles) {
        uam_clock *hc = uam_cycle_clock(g->m, "hart0.clock", uam_machine_clock(g->m), 1, rig_div);
        CHECK(hc && uam_hart_set_clock(g->h, hc) == UAM_OK
                  && uam_hart_set_unit_cost(g->h, false) == UAM_OK
                  && uam_hart_set_bus_timing(g->h, rig_bus) == UAM_OK, "a cycle clock");
    }
    uam_timer_init(&g->t, fire, g);
    uam_machine_set_reset_pc(g->m, RV_CODE);
}

static void rig_load(rig *g, bool jit)
{
    static const uint32_t vec[] = { 0x341022F3, 0x00428293, 0x34129073, 0x30200073 };
    /* inx; brk 42; sta $10; jmp 1000 */
    static const uint8_t m65[] = { 0xE8, 0x00, 0x42, 0x85, 0x10, 0x4C, 0x00, 0x10 };
    /* inc bc; rst 10; ld (hl),c; jr 1000 */
    static const uint8_t z80[] = { 0x03, 0xD7, 0x71, 0x18, 0xFB };
    /* inc eax; syscall; add ebx, edx; jmp 1000 */
    static const uint8_t x64[] = { 0xFF, 0xC0, 0x0F, 0x05, 0x01, 0xD3, 0xEB, 0xF8 };
    uam_space *sp = uam_machine_space(g->m);
    CHECK(uam_machine_set_jit(g->m, jit) == jit, "the JIT");
    if (rig_kind == M65) {
        uam_space_load_bytes(sp, RV_CODE, m65, sizeof m65);
        uam_space_write(sp, 0xFFFE, 2, UAM_ACC_LE, 0x2000);
        uam_space_write(sp, 0x2000, 1, UAM_ACC_LE, 0x40);        /* rti */
        CHECK(uam_hart_reg_write(g->h, "x", 0) == UAM_OK, "x");
        uam_hart_set_pc(g->h, RV_CODE);   /* (it was reset through its vector) */
        return;
    }
    if (rig_kind == Z80) {
        uam_space_load_bytes(sp, RV_CODE, z80, sizeof z80);
        uam_space_write(sp, 0x10, 1, UAM_ACC_LE, 0xC9);          /* ret */
        CHECK(uam_hart_reg_write(g->h, "bc", 0) == UAM_OK && uam_hart_reg_write(g->h, "hl", 0x4000) == UAM_OK
                  && uam_hart_reg_write(g->h, "sp", 0x5000) == UAM_OK, "bc, hl, sp");
        return;
    }
    if (rig_kind == X64) {
        uam_space_load_bytes(sp, RV_CODE, x64, sizeof x64);
        uam_space_write(sp, 0x2000, 4, UAM_ACC_LE, 0x070F48);    /* sysretq */
        long_mode(g->m, 0x2000);
        return;
    }
    for (unsigned k = 0; k < UAM_ARRAY_LEN(rv_loop); k++)
        uam_space_write(sp, RV_CODE + 4 * k, 4, UAM_ACC_LE, rv_loop[k]);
    for (unsigned k = 0; k < UAM_ARRAY_LEN(vec); k++)
        uam_space_write(sp, 0x2000 + 4 * k, 4, UAM_ACC_LE, vec[k]);
    uam_cpu *cpu = uam_machine_cpu(g->m, 0);
    CHECK(cpu->isa->sysreg_write(cpu, 0x305, 0x2000) == UAM_OK, "mtvec");
}

static bool rig_place(rig *g, uint32_t max)
{
    g->i = uam_calls_create(g->m, "sys0", NULL, &(uam_calls_config){
        .fn = keep, .ctx = g, .max_cycles = max, .save = keep_save, .restore = keep_restore });
    return g->i && uam_instrument_save_as(g->i, "sys0") == UAM_OK;
}

static void rig_make(rig *g, bool jit, bool cycles, uint32_t max)
{
    rig_new(g, uam_world_new(), cycles);
    CHECK(rig_place(g, max), "place the instrument");
    tm_sealed(g->m);
    rig_load(g, jit);
}

/* ---- refusals --------------------------------------------------------------------------- */

typedef struct bad { uam_machine *m; int what; uam_snapshot *s; uam_status st; uam_stop_reason r; } bad;
enum { B_CHARGE, B_RESTORE, B_SNAPSHOT, B_RUN, B_STOP, B_STEALS };

static uam_call_verdict misuse(void *ctx, uam_hart *h, uam_call *c)
{
    bad *b = ctx;
    switch (b->what) {
    case B_CHARGE:   c->cycles = 900; break;
    case B_RESTORE:  b->st = uam_snapshot_restore(b->m, b->s); break;
    case B_SNAPSHOT: { uam_snapshot *s = NULL; b->st = uam_snapshot_take(b->m, &s); break; }
    case B_RUN:      b->r = uam_machine_run(b->m, 1); break;
    case B_STOP:     uam_machine_stop(b->m, 42); break;
    case B_STEALS:
        c->cycles = 1;
        for (unsigned k = 0; k < UAM_HART_STEALS; k++)
            uam_hart_steal(h, uam_clock_now(uam_machine_clock(b->m)) + 100 + k, 1);
        break;
    }
    return UAM_CALL_ANSWERED;
}

static uam_call_verdict yes(void *ctx, uam_hart *h, uam_call *c)
{
    (void)ctx; (void)h; (void)c;
    return UAM_CALL_ANSWERED;
}

static void test_refusals(bool jit)
{
    const uam_calls_config ok = { .fn = yes };
    uam_machine *m = tm_new(&uam_isa_avr);
    REFUSED(!uam_calls_create(m, "sys0", uam_hart_brick(uam_machine_hart(m, 0)), &ok),
            "calls sys0: hart0 (avr): its ISA has no call instruction");
    REFUSED(!uam_calls_create(m, "sys0", NULL, &ok),
            "calls sys0: machine main has no hart whose ISA has a call instruction");
    tm_free(m);

    m = tm_new(&uam_isa_rv32);
    REFUSED(!uam_calls_create(m, "sys0", NULL, &(uam_calls_config){ 0 }), "calls sys0: no handler");
    REFUSED(!uam_calls_create(m, "sys0", NULL, NULL), "calls sys0: no handler");
    REFUSED(!uam_calls_create(m, "sys0", NULL, &(uam_calls_config){ .fn = yes, .classes = 8 }),
            "calls sys0: a class of calls that does not exist");
    REFUSED(!uam_calls_create(m, "sys0", NULL, &(uam_calls_config){ .fn = yes, .save = keep_save }),
            "calls sys0: save and restore go together");
    REFUSED(!uam_calls_create(m, "sys0", &uam_machine_space(m)->brick, &ok),
            "calls sys0: no machine, or a target that is not a hart of it");
    REFUSED(!uam_calls_create(m, "hart0", NULL, &ok), "the name is taken");
    uam_instrument *i = uam_calls_create(m, "sys0", NULL, &ok);
    CHECK(i && !strcmp(uam_brick_type_name(&i->brick), "calls"), "its type is calls");
    REFUSED(uam_instrument_save_as(i, "sys0") != UAM_OK, "no save and restore ops");
    CHECK(!uam_calls_answered(NULL), "answered of nothing");
    uam_instrument *trace = uam_trace_create(m, "trace", NULL, UAM_TRACE_EXC);
    CHECK(!uam_calls_answered(trace), "answered of an instrument of another type");
    tm_free(m);

    /* a handler that breaks its contract: the run stops at the call */
    for (int what = 0; what <= B_STEALS; what++) {
        rig g;
        rig_new(&g, uam_world_new(), true);
        bad b = { .m = g.m, .what = what };
        uam_calls_create(g.m, "sys0", NULL, &(uam_calls_config){ .fn = misuse, .ctx = &b, .max_cycles = 200 });
        tm_sealed(g.m);
        rig_load(&g, jit);
        CHECK(uam_snapshot_take(g.m, &b.s) == UAM_OK, "a snapshot");
        static const char *const line[] = {
            "calls sys0: hart0 pc 0x1004: the handler charged 900 cycles, max_cycles is 200",
            "calls sys0: hart0 pc 0x1004: the handler restored a snapshot",
            "machine main is inside the handler of a call",
            "the handler of a call runs its machine",
            "",
            "calls sys0: hart0 pc 0x1004: no room for the 1 cycles it charged",
        };
        uam_stop_reason r = UAM_STOP_NONE;
        REFUSED((r = uam_machine_run(g.m, 3), true), line[what]);
        const uint64_t pc = uam_hart_pc(g.h);
        switch (what) {
        case B_CHARGE: case B_RESTORE: case B_STEALS:
            CHECK(r == UAM_STOP_ERROR && pc == 0x1004, "misuse %d: stopped %d at 0x%llx", what, r, ULL(pc));
            break;
        case B_SNAPSHOT: CHECK(b.st == UAM_ERR_INVALID && r == UAM_STOP_INSN_LIMIT, "a snapshot in a call"); break;
        case B_RUN: CHECK(b.r == UAM_STOP_ERROR && r == UAM_STOP_INSN_LIMIT, "a run in a call"); break;
        case B_STOP:
            CHECK(r == UAM_STOP_REQUEST && pc == 0x1008, "a stop asked for: %d at 0x%llx", r, ULL(pc));
            break;
        }
        /* and the machine is as good as ever */
        CHECK(uam_snapshot_restore(g.m, b.s) == UAM_OK, "restore after it");
        uam_instrument_remove(uam_machine_find_instrument(g.m, "sys0"));
        CHECK(uam_machine_run(g.m, 40) == UAM_STOP_INSN_LIMIT && exceptions(g.m, 0) > 0,
              "misuse %d: the machine runs on with its own vector", what);
        uam_snapshot_free(b.s);
        tm_free(g.m);
    }

    /* a call in a delay slot, answered without saying where to go on */
    for (unsigned k = 0; k < UAM_ARRAY_LEN(cases); k++) {
        if (!cases[k].slot)
            continue;
        uint64_t at;
        char want[160];
        m = make(&cases[k], jit, &at);
        uam_calls_create(m, "sys0", NULL, &(uam_calls_config){ .classes = ALL, .fn = yes });
        snprintf(want, sizeof(want), "calls sys0: hart0 pc 0x%llx: a call in a delay slot was "
                 "answered without saying where to go on", ULL(at + cases[k].at));
        uam_stop_reason r = UAM_STOP_NONE;
        REFUSED((r = uam_machine_run(m, 9), true), want);
        CHECK(r == UAM_STOP_ERROR && uam_hart_pc(uam_machine_hart(m, 0)) == at && !exceptions(m, 0),
              "%s: stopped %d at 0x%llx, the branch", cases[k].name, r,
              ULL(uam_hart_pc(uam_machine_hart(m, 0))));
        tm_free(m);
    }

    /* one that consults the host: no tool that needs a run to repeat takes it */
    for (unsigned k = 0; k < 3; k++) {
        char path[64];
        snprintf(path, sizeof(path), "/tmp/uam-test-calls-%d.rec", (int)getpid());
        rig g;
        rig_new(&g, uam_world_new(), false);
        uam_world *w = uam_machine_world(g.m);
        uam_instrument *host = uam_calls_create(g.m, "sys0", NULL,
                                                &(uam_calls_config){ .fn = yes, .uses_host = true });
        CHECK(host && !strcmp(uam_brick_type_name(&host->brick), "calls-host"), "calls-host");
        const char *line = "main/sys0 (calls-host)";
        if (k == 0) {
            REFUSED((uam_world_require(w, UAM_NEED_DETERMINISTIC, "fuzzing"),
                     uam_world_seal(w) != UAM_OK), line);
        } else if (k == 1) {
            uam_world_add_recorder(w, "recorder", path);
            REFUSED(uam_world_seal(w) != UAM_OK, line);
        } else {   /* placed after sealing: at begin */
            uam_instrument_remove(host);
            uam_recorder *rec = uam_world_add_recorder(w, "recorder", path);
            tm_sealed(g.m);
            uam_calls_create(g.m, "sys0", NULL, &(uam_calls_config){ .fn = yes, .uses_host = true });
            REFUSED(uam_recorder_begin(rec, UAM_RECORD_POWER_ON) != UAM_OK, line);
        }
        uam_world_free(w);
        unlink(path);
    }
}

/* ---- several instruments ---------------------------------------------------------------- */

typedef struct multi { uam_instrument *me, *other; char *log; char name; uam_call_verdict v; int act; } multi;
static uam_call_verdict turn(void *ctx, uam_hart *h, uam_call *c)
{
    multi *k = ctx;
    (void)h;
    size_t n = strlen(k->log);
    k->log[n] = k->name;
    k->log[n + 1] = 0;
    c->next = 0xDEAD0000;   /* what a handler that declines leaves in the record is nobody's */
    c->cycles = 5;
    if (k->v == UAM_CALL_ANSWERED)
        c->next = c->pc + 4, c->cycles = 0;
    if (k->act == 1) {      /* takes itself off */
        uam_instrument *me = k->me;
        k->me = NULL;
        uam_instrument_remove(me);
    } else if (k->act == 2) {   /* takes the next one off */
        uam_instrument_remove(k->other);
        k->act = 0;
    }
    return k->v;
}

static void test_order(bool jit)
{
    char log[32] = "";
    rig g;
    rig_new(&g, uam_world_new(), false);
    tm_sealed(g.m);
    rig_load(&g, jit);
    multi a = { .log = log, .name = 'a', .v = UAM_CALL_DECLINED };
    multi b = { .log = log, .name = 'b', .v = UAM_CALL_ANSWERED };
    multi c = { .log = log, .name = 'c', .v = UAM_CALL_ANSWERED };
    a.me = uam_calls_create(g.m, "a", NULL, &(uam_calls_config){ .fn = turn, .ctx = &a });
    b.me = a.other = uam_calls_create(g.m, "b", NULL, &(uam_calls_config){ .fn = turn, .ctx = &b });
    c.me = uam_calls_create(g.m, "c", NULL, &(uam_calls_config){ .fn = turn, .ctx = &c });
    uam_machine_run(g.m, 4);
    CHECK(!strcmp(log, "ab") && uam_calls_answered(b.me) == 1 && !uam_calls_answered(a.me)
              && !uam_calls_answered(c.me), "in the order placed, the first answer: %s", log);
    log[0] = 0;
    a.act = 2;
    uam_machine_run(g.m, 4);
    CHECK(!strcmp(log, "ac"), "one removed inside the round is not asked: %s", log);
    log[0] = 0;
    c.act = 1;
    uam_machine_run(g.m, 8);
    CHECK(!strcmp(log, "aca") && exceptions(g.m, 0) == 1, "one that takes itself off answers its "
          "last call: %s, %llu exceptions", log, ULL(exceptions(g.m, 0)));
    uam_instrument_remove(a.me);
    log[0] = 0;
    uam_machine_run(g.m, 40);
    CHECK(!log[0] && !uam_machine_exec(g.m, 0)->call_on, "none left");
    tm_free(g.m);
}

/* ---- snapshots, records --------------------------------------------------------------- */

#define N_CUT 60u

static void test_snapshots(bool jit, bool cycles)
{
    const char *how = jit ? "jit" : "interp";
    rig ref;
    rig_make(&ref, jit, cycles, cycles ? 5 : 0);
    ref.charge = cycles ? 5 : 0;
    ref.decline = 4;
    uam_machine_run(ref.m, N_CUT);
    const uint64_t want = digest(ref.m);
    CHECK(ref.calls > 5 && uam_calls_answered(ref.i) + 1 < ref.calls && (exceptions(ref.m, 0) > 1) == (rig_kind == RV),
          "the loop makes calls, some declined");
    tm_free(ref.m);
    for (unsigned cut = 0; cut <= N_CUT; cut++) {
        rig g, o;
        rig_make(&g, jit, cycles, cycles ? 5 : 0);
        rig_make(&o, !jit, cycles, cycles ? 5 : 0);
        g.charge = o.charge = cycles ? 5 : 0;
        g.decline = o.decline = 4;
        run(g.m, cut);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(g.m, &s) == UAM_OK, "a snapshot at %u", cut);
        const uint64_t before = digest(g.m);
        for (unsigned again = 0; again < 2; again++) {
            run(g.m, N_CUT - cut);
            CHECK(digest(g.m) == want, "%s: cut at %u, run %u: another end", how, cut, again);
            CHECK(uam_snapshot_restore(g.m, s) == UAM_OK && digest(g.m) == before, "%s: back to %u",
                  how, cut);
        }
        CHECK(uam_snapshot_restore(o.m, s) == UAM_OK, "into the other backend");
        run(o.m, N_CUT - cut);
        CHECK(digest(o.m) == want, "%s: cut at %u, on the other backend: another end", how, cut);
        uam_snapshot_free(s);
        tm_free(g.m);
        tm_free(o.m);
    }

    /* the instrument is part of what the snapshot was taken with, both ways */
    rig with, without;
    rig_make(&with, jit, cycles, 0);
    rig_new(&without, uam_world_new(), cycles);
    tm_sealed(without.m);
    rig_load(&without, jit);
    uam_snapshot *a = NULL, *b = NULL;
    CHECK(uam_snapshot_take(with.m, &a) == UAM_OK && uam_snapshot_take(without.m, &b) == UAM_OK, "take");
    REFUSED(uam_snapshot_restore(without.m, a) != UAM_OK, "sys0");
    REFUSED(uam_snapshot_restore(with.m, b) != UAM_OK, "sys0");
    uam_snapshot_free(a);
    uam_snapshot_free(b);
    tm_free(with.m);
    tm_free(without.m);
}

static void test_record(bool jit, bool cycles)
{
    char path[64], why[600];
    snprintf(path, sizeof(path), "/tmp/uam-test-calls-%d.rec", (int)getpid());
    rig g;
    rig_new(&g, uam_world_new(), cycles);
    rig_place(&g, cycles ? 5 : 0);
    uam_recorder *rec = uam_world_add_recorder(uam_machine_world(g.m), "recorder", path);
    tm_sealed(g.m);
    rig_load(&g, jit);
    g.charge = cycles ? 5 : 0;
    g.decline = 7;
    CHECK(rec && uam_recorder_begin(rec, UAM_RECORD_POWER_ON) == UAM_OK, "record");
    uam_machine_run(g.m, 1000);
    CHECK(uam_recorder_end(rec) == UAM_OK, "the log");
    const uint64_t want = digest(g.m), calls = g.calls, kept = g.kept;
    tm_free(g.m);
    for (unsigned k = 0; k < 3; k++) {   /* the same backend, the other, without the instrument */
        rig p;
        rig_new(&p, uam_world_new(), cycles);
        if (k < 2)
            rig_place(&p, cycles ? 5 : 0);
        uam_replayer *rp = uam_world_add_replayer(uam_machine_world(p.m), "replayer", path);
        tm_sealed(p.m);
        rig_load(&p, k == 1 ? !jit : jit);
        p.charge = cycles ? 5 : 0;
        p.decline = 7;
        log_capture();
        const uam_status st = rp ? uam_replayer_begin(rp, UAM_RECORD_POWER_ON, why, sizeof(why))
                                 : UAM_ERR_INVALID;
        log_release();
        if (k == 2) {
            CHECK(st != UAM_OK && strstr(why, "altering instruments differ from the log's (1 in the log, 0 in the world)"),
                  "a replay without it is refused: %s", why);
            tm_free(p.m);
            continue;
        }
        CHECK(st == UAM_OK, "replay: %s", why);
        uam_machine_run(p.m, 0);
        uam_replay_result res;
        uam_replayer_result(rp, &res);
        CHECK(res.agree && digest(p.m) == want && p.calls == calls && p.kept == kept,
              "the replay runs the handler again: %llu calls of %llu, %s", ULL(p.calls), ULL(calls),
              res.why);
        tm_free(p.m);
    }
    unlink(path);
}

/* ---- time ------------------------------------------------------------------------------- */

static void test_charge(bool jit)
{
    enum { MAX = 9, INSNS = 80 };
    rig ref;
    rig_make(&ref, jit, true, MAX);
    ref.charge = MAX;
    uam_machine_run(ref.m, INSNS);
    uint64_t extra = 0;
    for (uint64_t a = 1; a <= ref.calls; a++)
        extra += a % (MAX + 1);
    const uint64_t end = uam_hart_cycles(ref.h), want = digest(ref.m);
    /* what one pass costs beside the charge: inx 2, brk 7, sta 3, jmp 3; inc bc 6, rst 11,
     * ld (hl),c 7, jr 12; one an instruction elsewhere */
    const uint64_t pass = rig_kind == M65 ? 15 : rig_kind == Z80 ? 36 : 4;
    CHECK(end == INSNS / 4 * pass + extra && ref.calls == INSNS / 4, "%llu instructions and %llu charged: %llu "
          "cycles", (unsigned long long)INSNS, ULL(extra), ULL(end));
    tm_free(ref.m);

    /* cut at every tick: never past the limit, and on to the same end */
    for (uint64_t t = 1; t < end; t++) {
        rig g;
        rig_make(&g, jit, true, MAX);
        g.charge = MAX;
        uam_machine_set_max_time(g.m, t);
        const uam_stop_reason r = uam_machine_run(g.m, 0);
        CHECK(r == UAM_STOP_TIME_LIMIT && uam_hart_cycles(g.h) <= t, "limit %llu: %d at cycle %llu",
              ULL(t), r, ULL(uam_hart_cycles(g.h)));
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(g.m, &s) == UAM_OK, "a snapshot at the limit");
        rig o;
        rig_make(&o, !jit, true, MAX);
        o.charge = MAX;
        CHECK(uam_snapshot_restore(o.m, s) == UAM_OK, "restored elsewhere");
        uam_snapshot_free(s);
        uam_machine_set_max_time(g.m, 0);
        run(g.m, INSNS - uam_hart_icount(g.h));
        run(o.m, INSNS - uam_hart_icount(o.h));
        CHECK(digest(g.m) == want && digest(o.m) == want, "cut at %llu: another end", ULL(t));
        tm_free(g.m);
        tm_free(o.m);
    }

    /* the charge is ignored on the instruction clock, its bound is not */
    rig g;
    rig_make(&g, jit, false, MAX);
    g.charge = MAX;
    uam_machine_run(g.m, INSNS);
    CHECK(uam_clock_now(uam_machine_clock(g.m)) == INSNS, "the instruction clock counts instructions");
    tm_free(g.m);
    rig_make(&g, jit, false, 0);
    g.charge = MAX;
    REFUSED(uam_machine_run(g.m, INSNS) == UAM_STOP_ERROR, "the handler charged 1 cycles, max_cycles is 0");
    tm_free(g.m);

    if (rig_kind != RV)
        return;
    /* a timer due inside a charge fires at the boundary behind it, before the next
     * instruction, as inside a steal: call 9 charges 9 cycles from cycle 34 + 36 on */
    rig_make(&g, jit, true, MAX);
    g.charge = MAX;
    uam_clock_arm(uam_machine_clock(g.m), &g.t, 75);
    uam_machine_run(g.m, 35);
    CHECK(g.now == 70 && g.fired == 79, "called at %llu, the timer at %llu", ULL(g.now), ULL(g.fired));
    uam_clock_cancel(uam_machine_clock(g.m), &g.t);
    tm_free(g.m);
}

/* ---- several harts, the trace ------------------------------------------------------------ */

static void test_harts(bool jit)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    seen s = { .v = UAM_CALL_ANSWERED };
    uam_hart *h1 = uam_machine_add_hart(m, "hart1", &uam_isa_rv32);
    CHECK(h1 && uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x4000) == UAM_OK, "two harts");
    tm_seal_at(m, RV_CODE);
    uam_machine_set_quantum(m, 4);
    for (unsigned k = 0; k < UAM_ARRAY_LEN(rv_loop); k++)
        uam_space_write(uam_machine_space(m), RV_CODE + 4 * k, 4, UAM_ACC_LE, rv_loop[k]);
    uam_machine_set_jit(m, jit);
    uam_instrument *i = uam_calls_create(m, "sys1", uam_hart_brick(h1), &(uam_calls_config){ .fn = look, .ctx = &s });
    FILE *out = tmpfile();
    uam_hart_set_trace_out(uam_machine_hart(m, 0), out);
    uam_hart_set_trace_out(h1, out);
    uam_instrument *trace = uam_trace_create(m, "trace", NULL, UAM_TRACE_CALL);
    CHECK(trace && uam_trace_flags(trace) == UAM_TRACE_CALL, "the trace");
    uam_machine_run(m, 8);
    CHECK(s.n >= 1 && !exceptions(m, 1) && exceptions(m, 0) >= 1, "hart1's calls are answered, "
          "hart0's are not: %u, %llu, %llu", s.n, ULL(exceptions(m, 1)), ULL(exceptions(m, 0)));
    char text[4096];
    rewind(out);
    text[fread(text, 1, sizeof(text) - 1, out)] = 0;
    CHECK(strstr(text, "call: system number=0 pc=0x1004 not offered icount=2\n")
              && strstr(text, "call: system number=0 pc=0x1004 answered by sys1 icount=2 hart=hart1\n"),
          "the trace:\n%s", text);
    uam_trace_set_flags(trace, 0);
    CHECK(!uam_machine_exec(m, 0)->call_on && uam_machine_exec(m, 1)->call_on, "off with the trace");
    uam_instrument_remove(i);
    CHECK(!uam_machine_exec(m, 1)->call_on, "off with the instrument");
    fclose(out);
    tm_free(m);
}

/* Placing, removing and tracing in the middle of a run, on code translated before: the next
 * call is offered, or is not, wherever the change comes; the run without any ends as one that
 * never had the instrument, and code that holds offers behaves as code that holds none. */
static void test_mid_run(bool jit, bool cycles)
{
    const char *how = jit ? "jit" : "interp";
    rig plain, g;
    rig_new(&plain, uam_world_new(), cycles);
    tm_sealed(plain.m);
    rig_load(&plain, jit);
    rig_new(&g, uam_world_new(), cycles);
    tm_sealed(g.m);
    rig_load(&g, jit);
    CHECK(!uam_machine_exec(g.m, 0)->call_on, "nobody listens");
    uint64_t want = 0;
    for (unsigned k = 0; k < 24; k++) {
        /* on for a while beside one that is not: a handler that declines all changes nothing */
        seen d = { .v = UAM_CALL_DECLINED };
        uam_machine_run(plain.m, 97 + k);
        uam_machine_run(g.m, 40 + k);
        uam_instrument *i = uam_calls_create(g.m, "sys0", NULL, &(uam_calls_config){ .fn = look, .ctx = &d });
        uam_machine_run(g.m, 57);
        CHECK(d.n >= 10, "%s: placed at round %u: offered %u calls", how, k, d.n);
        want = d.n;
        uam_instrument_remove(i);
        CHECK(digest(g.m) == digest(plain.m) && uam_hart_pc(g.h) == uam_hart_pc(plain.h)
                  && uam_hart_cycles(g.h) == uam_hart_cycles(plain.h),
              "%s: round %u: another state than with no instrument", how, k);
    }
    /* removed: none is offered; answered calls then not (the guest's vector entered) */
    seen a = { .v = UAM_CALL_ANSWERED };
    uam_instrument *i = uam_calls_create(g.m, "sys0", NULL, &(uam_calls_config){ .fn = look, .ctx = &a });
    uam_machine_run(g.m, 100);
    CHECK(a.n >= 24 && a.n <= 26, "%s: %u of a hundred instructions answered calls", how, a.n);
    uam_instrument_remove(i);
    const unsigned n = a.n;
    uam_machine_run(g.m, 100);
    CHECK(a.n == n && want, "%s: removed, and still asked", how);
    /* the trace alone: the calls it cannot answer */
    FILE *out = tmpfile();
    uam_hart_set_trace_out(g.h, out);
    uam_instrument *trace = uam_trace_create(g.m, "trace", NULL, UAM_TRACE_CALL);
    uam_machine_run(g.m, 50);
    uam_trace_set_flags(trace, 0);
    const long len = ftell(out);
    uam_machine_run(g.m, 50);
    char text[8192];
    fflush(out);
    CHECK(len > 0 && ftell(out) == len, "%s: the trace ends with its flag", how);
    rewind(out);
    text[fread(text, 1, sizeof(text) - 1, out)] = 0;
    unsigned lines = 0;
    for (const char *q = text; (q = strstr(q, " not offered icount=")); q++)
        lines++;
    CHECK(lines == 10 && strstr(text, rig_kind == M65 ? "call: system number=66 pc=0x1001 not offered"
                                    : rig_kind == Z80 ? "call: system number=16 pc=0x1001 not offered"
                                                      : "call: system number=0 pc=0x1002 not offered"),
          "%s: the trace, %u lines:\n%s", how, lines, text);
    fclose(out);
    tm_free(g.m);
    tm_free(plain.m);
}

/* What a handler writes into a register that blocks are translated under (the 6502's D, set and
 * cleared from call to call) holds from the next instruction on. */
static uam_call_verdict set_d(void *ctx, uam_hart *h, uam_call *c)
{
    (void)c;
    return uam_hart_reg_write(h, "p", (*(unsigned *)ctx)++ & 1 ? 0x24 : 0x2C) == UAM_OK ? UAM_CALL_ANSWERED
                                                                                        : UAM_CALL_DECLINED;
}
static void test_keys(bool jit)
{
    /* brk 00; lda #9; adc #1; jmp 1000 */
    static const uint8_t code[] = { 0x00, 0x00, 0xA9, 0x09, 0x69, 0x01, 0x4C, 0x00, 0x10 };
    rig_kind = M65;
    rig g;
    unsigned n = 0;
    rig_new(&g, uam_world_new(), false);
    uam_calls_create(g.m, "sys0", NULL, &(uam_calls_config){ .fn = set_d, .ctx = &n });
    tm_sealed(g.m);
    rig_load(&g, jit);
    uam_space_load_bytes(uam_machine_space(g.m), RV_CODE, code, sizeof code);
    for (unsigned k = 0; k < 12; k++) {
        uam_machine_run(g.m, 3);
        const uint64_t a = reg(g.m, "a");
        CHECK(n == k + 1 && a == (k & 1 ? 0x0A : 0x10), "%s: D written by call %u: 9 + 1 is %02llx",
              jit ? "jit" : "interp", k, ULL(a));
        uam_machine_run(g.m, 1);
    }
    tm_free(g.m);
    rig_kind = RV;
}

/* A BRK's number is the byte behind it as it is mapped and stands when the call is made: in the
 * next page, of two regions one over the other, written over between two calls. */
static uam_call_verdict note(void *ctx, uam_hart *h, uam_call *c)
{
    uint64_t *seen_of = ctx;
    (void)h;
    seen_of[c->pc == 0x1FFF] = c->number;
    return UAM_CALL_ANSWERED;
}
static void test_signature(bool jit, bool alone)
{
    /* brk 11 (alone: sty 11); nop; jmp 1fff */
    const uint8_t low[] = { alone ? 0x84 : 0x00, 0x11, 0xEA, 0x4C, 0xFF, 0x1F };
    static const uint8_t tail[][5] = { { 0x42, 0x4C, 0xF0, 0x1F }, { 0x24, 0x4C, 0xF0, 0x1F } };
    uint64_t n[2] = { alone ? 0x11 : 0, 0 };
    rig_kind = M65;
    rig g;
    rig_new(&g, uam_world_new(), false);
    uam_space *sp = uam_machine_space(g.m);
    CHECK(uam_space_map_ram_ex(sp, "bank", 0x2000, 0x1000, &(uam_map_attrs){ .prio = 1 }, NULL) == UAM_OK, "a bank");
    uam_calls_create(g.m, "sys0", NULL, &(uam_calls_config){ .fn = note, .ctx = n });
    tm_sealed(g.m);
    rig_load(&g, jit);
    uam_region *bank = uam_space_region(sp, "bank");
    uam_space_load_bytes(sp, 0x1FF0, low, sizeof low);
    uam_space_write(sp, 0x1FFF, 1, UAM_ACC_LE, 0);
    uam_space_load_bytes(sp, 0x2000, tail[1], 4);
    CHECK(uam_space_region_enable(sp, bank, false) == UAM_OK, "the bank off");
    uam_space_load_bytes(sp, 0x2000, tail[0], 4);
    uam_hart_set_pc(g.h, 0x1FF0);
    for (unsigned k = 0; k < 12; k++) {
        const bool on = k & 1, over = k >= 8;
        CHECK(uam_space_region_enable(sp, bank, on) == UAM_OK, "the bank");
        if (over)
            uam_space_write(sp, 0x2000, 1, UAM_ACC_LE, 0x60 + k);
        uam_machine_run(g.m, 5);
        const uint64_t want = over ? 0x60 + k : on ? 0x24 : 0x42;
        CHECK(n[0] == 0x11 && n[1] == want, "%s: round %u: numbers %02llx and %02llx, not 11 and %02llx",
              jit ? "jit" : "interp", k, ULL(n[0]), ULL(n[1]), ULL(want));
    }
    tm_free(g.m);
    rig_kind = RV;
}

/* An answered RST sets no flags: SCF behind it takes bits 5 and 3 from F and A, as behind any
 * instruction that sets none, and not from A alone, as behind the CP in front of it. */
static void test_q(bool jit)
{
    /* xor a; cp 28; rst 10; scf */
    static const uint8_t code[] = { 0xAF, 0xFE, 0x28, 0xD7, 0x37 };
    rig_kind = Z80;
    rig g;
    seen a = { .v = UAM_CALL_ANSWERED };
    rig_new(&g, uam_world_new(), false);
    uam_calls_create(g.m, "sys0", NULL, &(uam_calls_config){ .fn = look, .ctx = &a });
    tm_sealed(g.m);
    rig_load(&g, jit);
    uam_space_load_bytes(uam_machine_space(g.m), RV_CODE, code, sizeof code);
    uam_machine_run(g.m, 4);
    CHECK(a.n == 1 && (reg(g.m, "af") & 0x29) == 0x29, "%s: scf behind an answered rst: af %04llx",
          jit ? "jit" : "interp", ULL(reg(g.m, "af")));
    tm_free(g.m);
    rig_kind = RV;
}

/* On a hart slower than its machine's clock, which then follows the hart's cycles from the outside:
 * the time a handler reads there is the end of the call. */
static void test_slow_clock(bool jit)
{
    rig_div = 3;
    rig g;
    rig_make(&g, jit, true, 0);
    /* what the first two instructions of a pass cost, and a pass (test_charge) */
    const uint64_t call = rig_kind == M65 ? 9 : rig_kind == Z80 ? 17 : 2,
                   pass = rig_kind == M65 ? 15 : rig_kind == Z80 ? 36 : 4;
    for (uint64_t k = 0; k < 20; k++) {
        uam_machine_run(g.m, k % 3 ? 4 : 2);
        if (k % 3 == 0)
            uam_machine_run(g.m, 2);
        CHECK(g.calls == k + 1 && g.now == 3 * (k * pass + call), "%s, %s: call %llu at tick %llu, not %llu",
              rig_isa()->name, jit ? "jit" : "interp", ULL(g.calls), ULL(g.now), ULL(3 * (k * pass + call)));
    }
    tm_free(g.m);
    rig_div = 1;
}

/* A SYSCALL while EFER.SCE is off is #UD, and no call. */
static void test_no_sce(bool jit)
{
    rig_kind = X64;
    rig g;
    rig_make(&g, jit, false, 0);
    unsigned observed = 0;
    uam_hart_add_exc_hook(g.h, count_exc, &observed);
    CHECK(x86_wrmsr(uam_machine_cpu(g.m, 0), MSR_EFER, EFER_LME) == UAM_OK, "EFER");
    uam_machine_run(g.m, 2);
    CHECK(!g.calls && observed >= 1, "syscall without SCE: offered %llu, observed %u", ULL(g.calls), observed);
    tm_free(g.m);
    rig_kind = RV;
}

/* A handler of a lifted call that breaks its contract: the run stops at the call itself, also
 * behind an instruction it is one block with, and goes on from there. */
static void test_lifted_misuse(bool jit)
{
    static const kind ks[] = { X64, M65, Z80 };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(ks); k++)
        for (int what = 0; what <= B_STEALS; what++) {
            rig_kind = ks[k];
            const uint64_t at = ks[k] == X64 ? 0x1002 : 0x1001, behind = at + (ks[k] == Z80 ? 1 : 2);
            rig g;
            rig_new(&g, uam_world_new(), true);
            bad b = { .m = g.m, .what = what };
            uam_instrument *i = uam_calls_create(g.m, "sys0", NULL,
                                                 &(uam_calls_config){ .fn = misuse, .ctx = &b, .max_cycles = 200 });
            tm_sealed(g.m);
            rig_load(&g, jit);
            CHECK(uam_snapshot_take(g.m, &b.s) == UAM_OK, "a snapshot");
            log_capture();
            const uam_stop_reason r = uam_machine_run(g.m, 2);
            log_release();
            const uint64_t pc = uam_hart_pc(g.h);
            const bool stops = what == B_CHARGE || what == B_RESTORE || what == B_STEALS;
            CHECK(stops ? r == UAM_STOP_ERROR && pc == at
                        : r == (what == B_STOP ? UAM_STOP_REQUEST : UAM_STOP_INSN_LIMIT) && pc == behind,
                  "misuse %d of a lifted call on %s: stopped %d at 0x%llx", what, rig_isa()->name, r, ULL(pc));
            uam_instrument_remove(i);
            CHECK(uam_snapshot_restore(g.m, b.s) != UAM_OK, "the instrument was the snapshot's");
            CHECK(what == B_STOP || uam_machine_run(g.m, 40) == UAM_STOP_INSN_LIMIT, "and the machine runs on");
            uam_snapshot_free(b.s);
            tm_free(g.m);
        }
    rig_kind = RV;
}

int main(void)
{
    for (unsigned jit = 0; jit < 2; jit++) {
        for (unsigned i = 0; i < UAM_ARRAY_LEN(cases); i++)
            test_isa(&cases[i], jit);
        test_masked(jit);
        test_it(jit);
        test_loop_end(jit);
        test_observer(jit);
        test_refusals(jit);
        test_order(jit);
        for (unsigned cycles = 0; cycles < 2; cycles++) {
            test_snapshots(jit, cycles);
            test_record(jit, cycles);
        }
        test_charge(jit);
        test_slow_clock(jit);
        test_harts(jit);
        static const kind ks[] = { X64, M65, Z80 };
        for (unsigned k = 0; k < UAM_ARRAY_LEN(ks); k++)
            for (unsigned mode = 0; mode < (ks[k] == X64 ? 2u : 3u); mode++) {   /* 2: bus-timed */
                rig_kind = ks[k];
                rig_bus = mode == 2;
                test_snapshots(jit, mode > 0);
                test_record(jit, mode > 0);
                test_mid_run(jit, mode > 0);
                if (mode) {
                    test_charge(jit);
                    test_slow_clock(jit);
                }
            }
        rig_kind = RV;
        rig_bus = false;
        test_no_sce(jit);
        test_keys(jit);
        test_signature(jit, false);
        test_signature(jit, true);
        test_q(jit);
        test_lifted_misuse(jit);
    }
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed != 0;
}
