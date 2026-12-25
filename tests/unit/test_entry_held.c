/*
 * test_entry_held.c - Entries and the time limit (REDESIGN 23.18): a hart on a cost table
 * (a cycle clock, not unit cost) whose machine declares stalls never ends past its time
 * limit, or a world's grant, entering an exception or an interrupt, and a run cut anywhere
 * ends as the run that was not cut.
 *
 * Every case: a hart on a cycle clock with its ISA's costs (an ISA without a cost table
 * costs a cycle an instruction), its stack, or the registers an instruction reaches, in a
 * logging device that stalls every access a cycle (boards/busram.c, the only device that
 * declares a stall: the allowance is 1, so that what an entry is foreseen to need is its
 * accesses alone and an ISA that declared one access fewer is caught), NOPs, then an
 * instruction that raises an exception (or the device's line raised for an interrupt),
 * then the handler spinning:
 *
 *   x86 (real mode)  #DE of a register divide, #DE of a divide whose operand is in the
 *                    device (an access before the fault), INT3, UD2, and an NMI: the entry
 *                    pushes FLAGS, CS and IP into the device (3 stalls);
 *   AVR32A           a misaligned LD.W's address exception, SCALL and a fetch from nothing
 *                    (the NOPs run on to an address nothing maps: the fault is the run
 *                    loop's, at a block's start) push the return address and SR (2 stalls),
 *                    and INT0 (8 pushes);
 *   Xtensa           RER of an external register the device serves (a helper's access,
 *                    ir.h uam_helper_desc.accesses: no exception, no stack).
 *
 * Each on the interpreter and the JIT, cut at every limit from 1 to W - 1 and run on to W:
 * the hart never past the limit at the cut, and the run that goes on ends as the run that
 * was not cut (cycles, count, pc, the state's digest, every device access and its cycle,
 * the exceptions and interrupts taken). The entries held at a cut are counted. And the same
 * in a world, the machine linked on exact time to a second one (grants of a few ticks), on
 * the turn runner and the threaded runner: every interrupt taken (its hook, after the
 * entry) and every exception's handler reached (a pc hook) with the machine's time at or
 * before the grant in force when the entry began, and the run ends as the run alone (RER
 * makes no entry: the end alone).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "busram.h"
#include "test_machine.h"
#include "uam/isa/avr32.h"
#include "uam/isa/riscv.h"
#include "uam/isa/x86.h"
#include "uam/isa/xtensa.h"
#include "uam/link.h"
#include "uam/snapshot.h"
#include "uam/wire.h"
#include "uam/world.h"

#include "../../isa/x86/x86.h"
#include "../../isa/xtensa/xtensa.h"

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

/* ---- the cases ----------------------------------------------------------------------- */

enum {
    C_X86_DE, C_X86_DE_MEM, C_X86_INT3, C_X86_UD2, C_X86_NMI,
    C_A32_ADDR, C_A32_SCALL, C_A32_FETCH, C_A32_INT0,
    C_XT_RER,
    N_CASES
};
static const char *const case_name[N_CASES] = {
    "x86 #DE", "x86 #DE (operand in the device)", "x86 INT3", "x86 UD2", "x86 NMI",
    "AVR32A address exception", "AVR32A SCALL", "AVR32A fetch fault", "AVR32A INT0",
    "Xtensa RER",
};
/* The limits cut at: 1 .. W - 1. The x86 hart foresees an entry of 544 accesses (isa/x86,
 * x86_entry_accesses): W leaves room for one after the NOPs. */
static uint64_t case_w(int c) { return c <= C_X86_NMI ? 600 : 40; }
static bool is_irq(int c) { return c == C_X86_NMI || c == C_A32_INT0; }

#define NOPS 5        /* NOPs before the instruction */
#define RAISE 3       /* an interrupt's line raised at cycle 3, inside the NOPs */

/* x86: real mode at CODE, the IVT at 0 to handlers at HANDLERS + 16 v (jmp $), SS:SP 0:9000
 * into the device at 8000-8FFF, DS:SI 0:8100 (a 0 byte in the device). */
#define X_CODE     0x1000u
#define X_HANDLERS 0x3000u
#define X_DEV      0x8000u
#define X_STACK    0x9000u
#define X_RAM      0x00400000u
/* AVR32A: code at 0x1000 (the fetch fault's at DFF6, running on to E000, where nothing is
 * mapped up to the device), the event table at 0x4000 (each rjmp .), the system stack at
 * 0x10000 into the device at F000-FFFF. */
#define A_CODE  0x1000u
#define A_HOLE  0xE000u
#define A_EVBA  0x4000u
#define A_DATA  0x8000u
#define A_DEV   0xF000u
#define A_STACK 0x10000u
#define A_RAM   0x00100000u
/* Xtensa: RAM at 0x40000000, the external registers' device at 0x3FF00000 of "eri". */
#define XT_RAM   0x40000000u
#define XT_CODE  0x40001000u
#define XT_STACK 0x40080000u
#define XT_ERI   0x3FF00000u

typedef struct rig {
    uam_machine *m;
    uam_hart    *h;
    uam_device  *dev;
    uint64_t     handler;   /* where the entry goes (a pc hook) */
} rig;

/* The world's case (before sealing, see test_world): a second machine on exact time. */
static bool g_world, g_threaded;
static void world_before(uam_machine *m)
{
    uam_world *w = uam_machine_world(m);
    CHECK(uam_link_hub_set_config(uam_world_link_hub(w), &(uam_link_hub_config){ .sync = UAM_LINK_EXACT })
              == UAM_OK, "the hub keeps exact time");
    CHECK(uam_machine_add_link_port(m, "net", "wire", 1000000) != NULL, "the rig's port");
    uam_machine *b = uam_machine_new(w, "b");
    CHECK(b && uam_machine_add_hart(b, "hart0", &uam_isa_rv32)
              && uam_space_map_ram(uam_machine_space(b), "ram", 0, 0x2000) == UAM_OK
              && uam_machine_add_link_port(b, "net", "wire", 1000000) != NULL
              && uam_clock_set_hz(uam_machine_clock(b), 1000000000u) == UAM_OK, "machine b");
    uam_space_write(uam_machine_space(b), 0x1000, 4, UAM_ACC_LE, 0x6F);   /* j . */
    uam_machine_set_reset_pc(b, 0x1000);
    if (g_threaded)
        CHECK(uam_world_add_threaded_runner(w, "threads", &(uam_threaded_runner_config){ .threads = 2 }) != NULL,
              "the threaded runner");
}

/* The hart on a cycle clock with costs, the device on its clock stalling every access. */
static void on_cost_table(rig *g)
{
    uam_clock *root = uam_machine_clock(g->m);
    uam_clock *hc = uam_cycle_clock(g->m, "hart0.clock", root, 1, 1);
    CHECK(uam_clock_set_hz(root, 1000000) == UAM_OK && hc && uam_hart_set_clock(g->h, hc) == UAM_OK
              && uam_hart_set_unit_cost(g->h, false) == UAM_OK && uam_device_set_clock(g->dev, hc) == UAM_OK
              && test_busram_set_stall(g->dev, 1) == UAM_OK, "a hart on a cost table, the device stalling");
}

static void seal(rig *g, uint64_t entry, bool jit)
{
    if (g_world)
        world_before(g->m);
    tm_seal_at(g->m, entry);
    if (jit)
        CHECK(uam_machine_set_jit(g->m, true), "the JIT");
}

static void load(uam_machine *m, uint64_t a, const uint8_t *b, size_t n)
{
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, n) == UAM_OK, "load at 0x%llx", ULL(a));
}

static void make_x86(rig *g, int c, bool jit)
{
    g->m = tm_new(&uam_isa_x86_64);
    if (!g->m)
        exit(1);
    g->h = uam_machine_hart(g->m, 0);
    uam_bus *bus = uam_machine_bus(g->m);
    g->dev = test_busram_create(g->m, "dev", X_DEV, 0x1000);
    CHECK(uam_bus_map_ram(bus, "ram", 0, X_DEV) == UAM_OK
              && uam_bus_map_ram(bus, "ram2", X_DEV + 0x1000, X_RAM - X_DEV - 0x1000) == UAM_OK
              && uam_bus_map_ram(bus, "rom", 0xFFFF0000u, 0x10000) == UAM_OK
              && uam_bus_map_ram(bus, "ports", UAM_X86_PIO_BASE, UAM_X86_PIO_SIZE) == UAM_OK && g->dev
              && uam_space_map_device(uam_machine_space(g->m), g->dev, X_DEV, 0x1000, NULL) == UAM_OK,
          "x86: the memory");
    on_cost_table(g);
    if (c == C_X86_NMI)
        CHECK(uam_wire_named(g->m, "dev:irq", "hart0:nmi") == UAM_OK, "x86: the NMI");
    seal(g, X_CODE, jit);
    static uint8_t ivt[1024], handlers[16 * 256];
    for (unsigned v = 0; v < 256; v++) {
        const uint32_t hv = X_HANDLERS + 16 * v;
        ivt[4 * v] = (uint8_t)hv;
        ivt[4 * v + 1] = (uint8_t)(hv >> 8);
        handlers[16 * v] = 0xEB;   /* jmp $ */
        handlers[16 * v + 1] = 0xFE;
    }
    load(g->m, 0, ivt, sizeof(ivt));
    load(g->m, X_HANDLERS, handlers, sizeof(handlers));
    uint8_t code[16];
    size_t n = 0;
    for (unsigned i = 0; i < NOPS; i++)
        code[n++] = 0x90;
    unsigned vec = 2;
    switch (c) {
    case C_X86_DE:     code[n++] = 0xF6; code[n++] = 0xF3; vec = 0; break;   /* div bl */
    case C_X86_DE_MEM: code[n++] = 0xF6; code[n++] = 0x34; vec = 0; break;   /* div byte [si] */
    case C_X86_INT3:   code[n++] = 0xCC; vec = 3; break;
    case C_X86_UD2:    code[n++] = 0x0F; code[n++] = 0x0B; vec = 6; break;
    default:           code[n++] = 0x90; break;
    }
    code[n++] = 0xEB;   /* jmp $ */
    code[n++] = 0xFE;
    load(g->m, X_CODE, code, n);
    uam_cpu *cpu = uam_machine_cpu(g->m, 0);
    x86_set_gpr(cpu, X86_RSP, X_STACK);
    x86_set_gpr(cpu, X86_RAX, 0x1234);
    x86_set_gpr(cpu, X86_RBX, 0);
    x86_set_gpr(cpu, X86_RSI, X_DEV + 0x100);
    g->handler = X_HANDLERS + 16 * vec;
}

/* AVR32's system registers and SR's fields (Architecture Manual, chapter 2). */
#define A32_SR    0u
#define A32_EVBA  4u
#define A32_MODE_SUP (1u << 22)

static void a32_sysw(uam_machine *m, uint32_t a, uint32_t v)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    CHECK(c->isa->sysreg_write(c, a / 4, v) == UAM_OK, "AVR32: write sysreg %u", (unsigned)a);
}

static uint32_t autovector(void *ctx, unsigned level)
{
    (void)ctx;
    return (0x200u + 0x10u * level) | 0xC000u;
}
static const uam_port_irq_ack_ops autovector_ops = { .ack = autovector };

static void make_avr32(rig *g, int c, bool jit)
{
    g->m = tm_new(&uam_isa_avr32);
    if (!g->m)
        exit(1);
    g->h = uam_machine_hart(g->m, 0);
    CHECK(uam_avr32_configure(g->h, &uam_avr32a_ref) == UAM_OK, "AVR32A: configure");
    uam_bus *bus = uam_machine_bus(g->m);
    g->dev = test_busram_create(g->m, "dev", A_DEV, 0x1000);
    CHECK(uam_bus_map_ram(bus, "ram", 0, A_HOLE) == UAM_OK
              && uam_bus_map_ram(bus, "ram2", A_STACK, A_RAM - A_STACK) == UAM_OK && g->dev
              && uam_space_map_device(uam_machine_space(g->m), g->dev, A_DEV, 0x1000, NULL) == UAM_OK,
          "AVR32A: the memory");
    uam_brick *intc = tm_receiver(g->m, "intc", NULL, NULL, 0);
    uam_port_offer_irq_ack(intc, "autovector", &autovector_ops, NULL);
    CHECK(uam_port_join_named(g->m, "hart0:autovector", "intc:autovector") == UAM_OK, "AVR32A: the autovector");
    on_cost_table(g);
    if (c == C_A32_INT0)
        CHECK(uam_wire_named(g->m, "dev:irq", "hart0:int0") == UAM_OK, "AVR32A: INT0");
    const uint32_t at = c == C_A32_FETCH ? A_HOLE - 2 * NOPS : A_CODE;
    seal(g, at, jit);
    static uint8_t table[0x400];
    for (size_t i = 0; i < sizeof(table); i += 2) {
        table[i] = 0xC0;   /* rjmp . */
        table[i + 1] = 0x08;
    }
    load(g->m, A_EVBA, table, sizeof(table));
    a32_sysw(g->m, A32_EVBA, A_EVBA);
    a32_sysw(g->m, A32_SR, A32_MODE_SUP);   /* GM, EM and the levels' masks clear */
    uint8_t code[32];
    size_t n = 0;
    for (unsigned i = 0; i < NOPS; i++) {
        code[n++] = 0xD7;   /* nop */
        code[n++] = 0x03;
    }
    switch (c) {
    case C_A32_ADDR:  code[n++] = 0x62; code[n++] = 0x00; g->handler = A_EVBA + 0x34; break;   /* ld.w r0, r1[0] */
    case C_A32_SCALL: code[n++] = 0xD7; code[n++] = 0x33; g->handler = A_EVBA + 0x100; break; /* scall */
    case C_A32_FETCH: g->handler = A_EVBA + 0x0C; break;   /* (nothing more: E000 is unmapped) */
    default:          code[n++] = 0xD7; code[n++] = 0x03; g->handler = A_EVBA + 0x200; break;
    }
    if (c != C_A32_FETCH) {
        code[n++] = 0xC0;   /* rjmp . */
        code[n++] = 0x08;
    }
    load(g->m, at, code, n);
    uam_cpu *cpu = uam_machine_cpu(g->m, 0);
    uam_cpu_reg_write(cpu, 4 * 1, 32, A_DATA + 2);   /* r1: a misaligned word */
    uam_cpu_reg_write(cpu, 4 * 13, 32, A_STACK);     /* SP */
}

static void make_xtensa(rig *g, int c, bool jit)
{
    (void)c;
    g->m = tm_new_order(&uam_isa_xtensa, false);
    if (!g->m)
        exit(1);
    g->h = uam_machine_hart(g->m, 0);
    CHECK(uam_xtensa_configure(g->h, &uam_xtensa_lx6) == UAM_OK, "Xtensa: configure");
    CHECK(uam_bus_map_ram(uam_machine_bus(g->m), "ram", XT_RAM, 0x00100000u) == UAM_OK, "Xtensa: RAM");
    g->dev = test_busram_create(g->m, "dev", XT_ERI, 0x1000);
    uam_space *eri = uam_hart_reg_space(g->h, "eri");
    CHECK(eri && g->dev && uam_space_map_device(eri, g->dev, XT_ERI, 0x1000, NULL) == UAM_OK,
          "Xtensa: the external registers");
    on_cost_table(g);
    seal(g, XT_CODE, jit);
    uint8_t code[32];
    size_t n = 0;
    for (unsigned i = 0; i < NOPS; i++) {   /* nop */
        code[n++] = 0xF0;
        code[n++] = 0x20;
        code[n++] = 0x00;
    }
    code[n++] = 0x30;   /* rer a3, a2 */
    code[n++] = 0x62;
    code[n++] = 0x40;
    const uint32_t spin = XT_CODE + (uint32_t)n;
    const uint32_t j = (0x3FFFFu & (uint32_t)-4) << 6 | 0x06;   /* j . */
    code[n++] = (uint8_t)j;
    code[n++] = (uint8_t)(j >> 8);
    code[n++] = (uint8_t)(j >> 16);
    load(g->m, XT_CODE, code, n);
    uam_cpu *cpu = uam_machine_cpu(g->m, 0);
    CHECK(cpu->isa->sysreg_write(cpu, 230, PS_WOE) == UAM_OK, "Xtensa: PS");
    xt_set_reg(cpu, XT_A(1), XT_STACK);
    xt_set_reg(cpu, XT_A(2), XT_ERI + 0x10);
    g->handler = spin;
}

static void make(rig *g, int c, bool jit)
{
    *g = (rig){ 0 };
    if (c <= C_X86_NMI)
        make_x86(g, c, jit);
    else if (c <= C_A32_INT0)
        make_avr32(g, c, jit);
    else
        make_xtensa(g, c, jit);
}

/* ---- one run --------------------------------------------------------------------------- */

typedef struct ends {
    uint64_t at, ic, entries;                 /* at the cut */
    uint64_t cycles, icount, pc, digest, logs, n, entries_end, entry_at;
} ends;

/* What the hooks count: exceptions and interrupts taken, the first one's instruction, and
 * (a world) the entries checked against the machine's limit (its grant inside a turn) and
 * those that ended past it: an interrupt's in its hook (after the entry), an exception's at
 * the handler's arrival against the limit in force when it was raised (its hook comes
 * before the entry). */
static uint64_t n_entries, entry_at, i0_now, n_arrivals, n_past, exc_grant;
static bool exc_armed;
static rig *cur;
static void past_check(uint64_t limit)
{
    n_arrivals++;
    n_past += limit && uam_clock_now(uam_machine_clock(cur->m)) > limit;
}
static uam_hook_action on_exc(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    (void)ctx;
    (void)e;
    if (!n_entries++)
        entry_at = cpu->icount - i0_now;
    exc_grant = uam_machine_max_time(cur->m);
    exc_armed = true;
    return UAM_HOOK_CONTINUE;
}
static uam_hook_action on_irq(void *ctx, uam_cpu *cpu, const uam_interrupt *irq)
{
    (void)ctx;
    (void)irq;
    if (!n_entries++)
        entry_at = cpu->icount - i0_now;
    past_check(uam_machine_max_time(cur->m));
    return UAM_HOOK_CONTINUE;
}
static uam_hook_action on_handler(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx;
    (void)cpu;
    (void)pc;
    if (exc_armed)
        past_check(exc_grant);
    exc_armed = false;
    return UAM_HOOK_CONTINUE;
}

static void run_one(int c, bool jit, uint64_t k, uint64_t w, ends *o)
{
    rig g;
    make(&g, c, jit);
    cur = &g;
    const uint64_t c0 = uam_hart_cycles(g.h), i0 = uam_hart_icount(g.h);
    i0_now = i0;
    n_entries = 0;
    entry_at = UINT64_MAX;
    exc_armed = false;
    uam_hart_add_exc_hook(g.h, on_exc, NULL);
    uam_hart_add_irq_hook(g.h, on_irq, NULL);
    CHECK(uam_hart_add_pc_hook(g.h, g.handler, on_handler, NULL) == UAM_OK, "the handler's hook");
    if (is_irq(c))
        test_busram_raise_at(g.dev, c0 + RAISE);
    *o = (ends){ 0 };
    if (k) {
        uam_machine_set_max_time(g.m, c0 + k);
        uam_machine_run(g.m, 0);
        o->at = uam_hart_cycles(g.h) - c0;
        o->ic = uam_hart_icount(g.h) - i0;
        o->entries = n_entries;
    }
    if (g_world) {
        uam_world *wd = uam_machine_world(g.m);
        CHECK(!uam_world_run(wd, uam_machine_world_span(g.m, c0 + w)), "%s: the world's run ends at its span",
              case_name[c]);
    } else {
        uam_machine_set_max_time(g.m, c0 + w);
        uam_machine_run(g.m, 0);
    }
    o->cycles = uam_hart_cycles(g.h) - c0;
    o->icount = uam_hart_icount(g.h) - i0;
    o->pc = uam_hart_pc(g.h);
    o->entries_end = n_entries;
    o->entry_at = entry_at;
    if (!g_world) {   /* (the world's machine has a port: another digest) */
        uam_snapshot *snap = NULL;
        CHECK(uam_snapshot_take(g.m, &snap) == UAM_OK, "a snapshot");
        o->digest = snap ? uam_snapshot_digest(snap) : 0;
        uam_snapshot_free(snap);
    }
    size_t n;
    const test_busram_entry *l = test_busram_log(g.dev, &n, &o->n);
    uint64_t h = UINT64_C(0xcbf29ce484222325);
    for (size_t i = 0; i < n; i++)
        h = (h ^ (l[i].time * 31 + l[i].addr * 7 + l[i].value * 3 + l[i].write)) * UINT64_C(0x100000001b3);
    o->logs = h;
    cur = NULL;
    tm_free(g.m);
}

static bool same_end(const ends *a, const ends *b, bool digest)
{
    return a->cycles == b->cycles && a->icount == b->icount && a->pc == b->pc && (!digest || a->digest == b->digest)
        && a->logs == b->logs && a->n == b->n && a->entries_end == b->entries_end && a->entry_at == b->entry_at;
}

/* ---- the tests ------------------------------------------------------------------------- */

static uint64_t n_cuts, n_held[N_CASES];

static void test_cuts(int c, bool jit)
{
    const uint64_t W = case_w(c);
    const char x = jit ? 'J' : 'I';
    ends whole;
    run_one(c, jit, 0, W, &whole);
    CHECK((whole.entries_end >= 1 || c == C_XT_RER) && whole.n >= 1 && whole.cycles <= W,
          "%s (%c): the run not cut makes the entry (%llu), the device reached (%llu), at %llu <= %llu", case_name[c],
          x, ULL(whole.entries_end), ULL(whole.n), ULL(whole.cycles), ULL(W));
    for (uint64_t k = 1; k < W; k++) {
        ends r;
        run_one(c, jit, k, W, &r);
        CHECK(r.at <= k, "%s (%c): cut at %llu: the hart not past it (%llu)", case_name[c], x, ULL(k), ULL(r.at));
        n_held[c] += !r.entries && r.at < k && r.ic >= (is_irq(c) ? RAISE : NOPS);   /* short, before the entry */
        CHECK(same_end(&r, &whole, true),
              "%s (%c): cut at %llu and run on: the whole run's end (cycles %llu/%llu, count %llu/%llu, entries "
              "%llu/%llu at %llu/%llu, device accesses %llu/%llu)",
              case_name[c], x, ULL(k), ULL(r.cycles), ULL(whole.cycles), ULL(r.icount), ULL(whole.icount),
              ULL(r.entries_end), ULL(whole.entries_end), ULL(r.entry_at), ULL(whole.entry_at), ULL(r.n),
              ULL(whole.n));
        n_cuts++;
    }
}

static void test_world(int c, bool jit, bool threaded)
{
    const uint64_t W = case_w(c);
    ends whole;
    run_one(c, jit, 0, W, &whole);
    g_world = true;
    g_threaded = threaded;
    const uint64_t a0 = n_arrivals, p0 = n_past;
    ends r;
    run_one(c, jit, 0, W, &r);
    g_world = g_threaded = false;
    CHECK((n_arrivals > a0 || c == C_XT_RER) && n_past == p0, "%s (%c, %s runner): every entry inside its grant (%llu, %llu past)",
          case_name[c], jit ? 'J' : 'I', threaded ? "threaded" : "turn", ULL(n_arrivals - a0), ULL(n_past - p0));
    CHECK(same_end(&r, &whole, false), "%s (%c, %s runner): the world's run ends as the run alone (cycles %llu/%llu)",
          case_name[c], jit ? 'J' : 'I', threaded ? "threaded" : "turn", ULL(r.cycles), ULL(whole.cycles));
}

int main(void)
{
    for (int c = 0; c < N_CASES; c++)
        for (int j = 0; j < 2; j++)
            test_cuts(c, j);
    for (int c = 0; c < N_CASES; c++) {
        CHECK(n_held[c] >= 2, "%s: entries held at a limit (%llu)", case_name[c], ULL(n_held[c]));
        for (int j = 0; j < 2; j++)
            for (int t = 0; t < 2; t++)
                test_world(c, j, t);
    }
    printf("test_entry_held: %d checks, %d failed (%llu cuts)\n", n_checks, n_failed, ULL(n_cuts));
    return n_failed ? 1 : 0;
}
