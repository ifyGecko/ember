/*
 * test_ppc.c - The 32-bit PowerPC module's board-facing parts that the self-test
 * firmware cannot reach on ppc-ref: the soft-reset and machine-check pins (and
 * checkstop), the wired-OR external interrupt sources, the decrementer while
 * MSR[EE] is clear, the implementation SPRs (a device in the hart's "spr" register space;
 * the space's refusals), the access state a device sees (problem state is UAM_ACC_USER),
 * and the
 * CPU model (uam_ppc_configure: no FPU, eight BAT pairs, the cache block size, the
 * time base rate, the exception prefix at reset, the PVR), and for the Book E model:
 * the watchdog's reset sink and TSR[WRS], the extended timer period select, the
 * critical input, machine checks through CSRR0/1, the DCRs (the "dcr" space), the TLB
 * handlers and the
 * TLB entry API; and changes of MSR[IR], [DR] and [PR], which keep every translation.
 *
 * Each test runs tiny hand-encoded programs on a bare machine (RAM at 0).
 */
#include <stdio.h>
#include <string.h>

#include "test_machine.h"
#include "uam/isa/mips32.h"
#include "uam/isa/ppc.h"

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

#define EQ64(got, want, what) do {                                         \
        uint64_t g_ = (got), w_ = (want);                                  \
        CHECK(g_ == w_, "%s: got 0x%llx want 0x%llx", what,                \
              (unsigned long long)g_, (unsigned long long)w_);             \
    } while (0)

/* System register ids of the module (isa/ppc32/ppc.h): SPR numbers, and the MSR. */
#define SR_MSR  0x1000u
#define SPR_DEC 22u
#define SPR_SRR0 26u
#define SPR_SRR1 27u
#define SPR_PVR 287u

#define MSR_EE 0x8000u
#define MSR_FP 0x2000u
#define MSR_ME 0x1000u
#define MSR_IP 0x0040u
#define MSR_DR 0x0010u
#define MSR_PR 0x4000u

#define B_SELF 0x48000000u
static uint32_t MFSPR(unsigned rd, unsigned n) { return 0x7C0002A6u | rd << 21 | (n & 31) << 16 | (n >> 5) << 11; }
static uint32_t MTSPR(unsigned n, unsigned rs) { return 0x7C0003A6u | rs << 21 | (n & 31) << 16 | (n >> 5) << 11; }

static void put32(uam_machine *m, uint64_t pa, uint32_t w)
{
    uint8_t b[4] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, b, 4) == UAM_OK, "load word at 0x%llx", (unsigned long long)pa);
}

static uint32_t gpr(uam_machine *m, unsigned r) { return (uint32_t)uam_cpu_reg_read(uam_machine_cpu(m, 0), r * 4, 32); }
static void sysw(uam_machine *m, uint32_t id, uint32_t v) { uam_machine_cpu(m, 0)->isa->sysreg_write(uam_machine_cpu(m, 0), id, v); }
static uint32_t sysr(uam_machine *m, uint32_t id)
{
    uint64_t v = 0;
    uam_machine_cpu(m, 0)->isa->sysreg_read(uam_machine_cpu(m, 0), id, &v);
    return (uint32_t)v;
}

/* Called by the machine builders below just before sealing (NULL: nothing): what a test
 * places or maps in the machine. */
static void (*pre_seal)(uam_machine *m);

/* RAM at 0, a spin at every vector this test takes and at 0x1000 (the program). With
 * `cfg`, the CPU model is set before the reset. MSR = msr afterwards. */
static uam_machine *ppc_machine(const uam_ppc_config *cfg, uint32_t msr)
{
    uam_machine *m = tm_new(&uam_isa_ppc32);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 20) == UAM_OK, "map ram");
    if (cfg)
        CHECK(uam_ppc_configure(uam_machine_hart(m, 0), cfg) == UAM_OK, "configure");
    for (uint32_t v = 0x100; v <= 0xD00; v += 0x100)
        put32(m, v, B_SELF);
    put32(m, 0x1000, B_SELF);
    if (pre_seal)
        pre_seal(m);
    tm_seal_at(m, 0x1000);
    sysw(m, SR_MSR, msr);
    return m;
}

static uam_stop_reason run(uam_machine *m, uint64_t n) { return uam_exec_run(uam_machine_exec(m, 0), n); }

/* ---- pins ------------------------------------------------------------------ */

static void test_pins(void)
{
    uam_machine *m = ppc_machine(NULL, MSR_ME);
    run(m, 10);
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_SRESET, 1);
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x100, "soft reset vector");
    EQ64(sysr(m, SPR_SRR0), 0x1000, "srr0");
    EQ64(sysr(m, SR_MSR), MSR_ME, "msr after the interrupt");
    uam_machine_cpu(m, 0)->pc = 0x1000;
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x1000, "a held pin does not interrupt again");
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_SRESET, 0);
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_SRESET, 1);
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x100, "a new edge does");

    uam_machine_cpu(m, 0)->pc = 0x1000;
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_MCP, 1);
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x200, "machine check vector");
    EQ64(sysr(m, SR_MSR) & MSR_ME, 0, "ME cleared");
    EQ64(sysr(m, SPR_SRR1) & MSR_ME, MSR_ME, "srr1 keeps ME");
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_MCP, 0);
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_MCP, 1);   /* again, with ME = 0: checkstop */
    uam_stop_reason why = run(m, 1000);
    EQ64(why, UAM_STOP_DEADLOCK, "checkstop: nothing runs again");
    tm_free(m);

    /* A bus error with ME = 0 checkstops too. */
    m = ppc_machine(NULL, 0);
    put32(m, 0x1000, 0x3C80F000u);   /* lis r4,0xf000 */
    put32(m, 0x1004, 0x80640000u);   /* lwz r3,0(r4): nothing there */
    put32(m, 0x1008, B_SELF);
    why = run(m, 1000);
    EQ64(why, UAM_STOP_DEADLOCK, "bus error without ME");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x1004, "stopped at the access");
    tm_free(m);
}

/* ---- the external interrupt -------------------------------------------------- */

static void test_external(void)
{
    uam_machine *m = ppc_machine(NULL, MSR_ME);
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_INT(0), 1);
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_INT(3), 1);
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x1000, "masked while EE = 0");
    sysw(m, SR_MSR, MSR_ME | MSR_EE);
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x500, "external vector");
    EQ64(uam_machine_cpu(m, 0)->isa->irq_lines(uam_machine_cpu(m, 0)), 0x9, "both sources reported");
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_INT(0), 0);
    uam_machine_cpu(m, 0)->pc = 0x1000;
    sysw(m, SR_MSR, MSR_ME | MSR_EE);
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x500, "wired-OR: one source still high");
    EQ64(uam_machine_cpu(m, 0)->isa->irq_lines(uam_machine_cpu(m, 0)), 0x8, "that one");
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_INT(3), 0);
    uam_machine_cpu(m, 0)->pc = 0x1000;
    sysw(m, SR_MSR, MSR_ME | MSR_EE);
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x1000, "all low: nothing taken");
    tm_free(m);
}

/* ---- the decrementer --------------------------------------------------------- */

static void test_decrementer(void)
{
    uam_machine *m = ppc_machine(NULL, MSR_ME);
    EQ64(uam_sched_count(uam_machine_sched(m)), 0, "no timer while EE = 0");
    sysw(m, SPR_DEC, 10);
    EQ64(uam_sched_count(uam_machine_sched(m)), 0, "still none after a DEC write");
    run(m, 100);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x1000, "not taken while EE = 0");
    CHECK(sysr(m, SPR_DEC) > 0x80000000u, "DEC went negative: 0x%x", sysr(m, SPR_DEC));
    sysw(m, SR_MSR, MSR_ME | MSR_EE);
    run(m, 1);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x900, "latched, taken once enabled");
    EQ64(uam_sched_count(uam_machine_sched(m)), 0, "the handler runs with EE = 0");
    uam_machine_cpu(m, 0)->pc = 0x1000;
    sysw(m, SR_MSR, MSR_ME | MSR_EE);
    EQ64(uam_sched_count(uam_machine_sched(m)), 1, "EE = 1: the next transition is timed");
    run(m, 100);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x1000, "taking it cancelled the request");
    sysw(m, SPR_DEC, 50);
    uam_stop_reason why = run(m, 40);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x1000, "not yet");
    why = run(m, 20);
    (void)why;
    EQ64(uam_machine_cpu(m, 0)->pc, 0x900, "at 0 -> -1");

    /* MSR[POW] with EE = 0 sleeps until a reset or machine check only. */
    uam_machine_reset(m, 0x1000);
    sysw(m, SR_MSR, MSR_ME);
    put32(m, 0x1000, 0x3C600004u);   /* lis r3,4: POW */
    put32(m, 0x1004, 0x7C600124u);   /* mtmsr r3 */
    put32(m, 0x1008, B_SELF);
    sysw(m, SPR_DEC, 5);
    why = run(m, 1000);
    EQ64(why, UAM_STOP_DEADLOCK, "asleep with interrupts off: deadlock");
    tm_free(m);
}

/* ---- implementation SPRs ----------------------------------------------------- */

/* A board's implementation SPRs: a device over SPRs 1008 to 1010 of the "spr" space.
 * HID0 (1008) is its own, 1009 it leaves to the default, 1010 does not exist. */
typedef struct hooks {
    uam_device dev;
    uint32_t   hid0, writes;
    bool       hart_master;   /* every access named hart0, in supervisor state */
    uam_hart  *hart;
} hooks;

static hooks the_hooks;

static void spr_seen(hooks *h, uam_device *d)
{
    const uam_access *a = uam_device_access(d);
    if (!a || !a->master || a->master != uam_hart_brick(h->hart) || (a->attrs & UAM_ACC_USER))
        h->hart_master = false;
}

static uam_status spr_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    hooks *h = UAM_CONTAINER_OF(d, hooks, dev);
    spr_seen(h, d);
    unsigned spr = 1008 + (unsigned)(off / 4);
    if (spr == 1008) { *val = h->hid0 | 0x1; return UAM_OK; }
    if (spr == 1010) return UAM_ERR_ILLEGAL;
    return UAM_ERR_INVALID;
}

static uam_status spr_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    hooks *h = UAM_CONTAINER_OF(d, hooks, dev);
    spr_seen(h, d);
    unsigned spr = 1008 + (unsigned)(off / 4);
    if (spr == 1008) { h->hid0 = (uint32_t)val; h->writes++; return UAM_OK; }
    if (spr == 1010) return UAM_ERR_ILLEGAL;
    return UAM_ERR_INVALID;
}

static const uam_device_ops spr_dev_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-sprs", .flags = UAM_BRICK_STATELESS },
    .impl_min = 4, .impl_max = 4, .read = spr_read, .write = spr_write,
};

static void map_sprs(uam_machine *m)
{
    uam_device_init(&the_hooks.dev, &spr_dev_ops, "sprs");
    the_hooks.hart = uam_machine_hart(m, 0);
    uam_space *spr = uam_hart_reg_space(uam_machine_hart(m, 0), "spr");
    CHECK(spr && !strcmp(uam_brick_name(&spr->brick), "hart0.spr"), "the spr space, hart0.spr");
    CHECK(uam_hart_reg_space(uam_machine_hart(m, 0), "spr") == spr, "asked again: the same space");
    CHECK(uam_space_map_device(spr, &the_hooks.dev, 4 * 1008, 4 * 3, NULL) == UAM_OK, "map the SPRs");
    CHECK(uam_space_map_ram(spr, "ram", 0, 0x1000) == UAM_ERR_INVALID, "no RAM in a register space");
    CHECK(uam_hart_set_space(uam_machine_hart(m, 0), spr) == UAM_ERR_INVALID,
          "no hart executes in a register space");
    CHECK(uam_hart_reg_space(uam_machine_hart(m, 0), "msr") == NULL, "no msr space on PowerPC");
}

static void test_spr_ops(void)
{
    the_hooks = (hooks){ .hart_master = true };
    pre_seal = map_sprs;
    uam_machine *m = ppc_machine(NULL, MSR_ME);
    pre_seal = NULL;
    hooks *h = &the_hooks;
    CHECK(uam_hart_reg_space(uam_machine_hart(m, 0), "dcr") == NULL, "after sealing a new space is refused");
    CHECK(uam_hart_reg_space(uam_machine_hart(m, 0), "spr") != NULL, "one placed before is still there");
    uam_cpu_reg_write(uam_machine_cpu(m, 0), 4 * 4, 32, 0x80000000u);
    put32(m, 0x1000, MTSPR(1008, 4));   /* HID0 = r4: the board's */
    put32(m, 0x1004, MFSPR(3, 1008));
    put32(m, 0x1008, MTSPR(1011, 4));   /* nobody's: storage */
    put32(m, 0x100C, MFSPR(5, 1011));
    put32(m, 0x1010, MTSPR(1009, 4));   /* the device leaves it: storage */
    put32(m, 0x1014, MFSPR(7, 1009));
    put32(m, 0x1018, MFSPR(6, 1010));   /* does not exist */
    put32(m, 0x101C, B_SELF);
    run(m, 20);
    EQ64(h->hid0, 0x80000000u, "the board saw the write"); EQ64(h->writes, 1, "once");
    EQ64(gpr(m, 3), 0x80000001u, "and answered the read");
    EQ64(gpr(m, 5), 0x80000000u, "unmapped: reads back");
    EQ64(gpr(m, 7), 0x80000000u, "declined: reads back");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x700, "missing SPR: program exception");
    EQ64(sysr(m, SPR_SRR0), 0x1018, "at the mfspr");
    EQ64(sysr(m, SPR_SRR1) & 0xFFFF0000u, 0x00080000u, "illegal instruction");
    CHECK(h->hart_master, "the device saw hart0 as master, in supervisor state");
    tm_free(m);

    uam_machine *mm = tm_new(&uam_isa_mips32be);
    CHECK(mm, "mips init");
    CHECK(uam_hart_reg_space(uam_machine_hart(mm, 0), "spr") == NULL, "not a PowerPC hart: no spr space");
    uam_ppc_config c = uam_ppc_ref;
    CHECK(uam_ppc_configure(uam_machine_hart(mm, 0), &c) == UAM_ERR_INVALID, "configure: not a PowerPC hart");
    tm_free(mm);
}

/* ---- the access state a device sees ------------------------------------------- */

typedef struct seen_dev {
    uam_device dev;
    unsigned   n;
    bool       user, master;   /* the last access's */
} seen_dev;

static seen_dev the_seen;

static uam_status seen_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    seen_dev *s = UAM_CONTAINER_OF(d, seen_dev, dev);
    const uam_access *a = uam_device_access(d);
    s->n++;
    s->user = a && (a->attrs & UAM_ACC_USER);
    s->master = a && a->master && uam_brick_kind(a->master) == UAM_KIND_HART;
    *val = 0x5EE;
    return UAM_OK;
}

static uam_status seen_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)val;
    uint64_t v;
    return seen_read(d, off, size, &v);
}

static const uam_device_ops seen_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-seen", .flags = UAM_BRICK_STATELESS },
    .endian = UAM_ACC_BE, .impl_min = 4, .impl_max = 4, .read = seen_read, .write = seen_write,
};

static void map_seen(uam_machine *m)
{
    uam_device_init(&the_seen.dev, &seen_ops, "seen");
    CHECK(uam_space_map_device(uam_machine_space(m), &the_seen.dev, 0xF0000000u, 0x100, NULL) == UAM_OK,
          "map the device");
}

/* A load from a device in supervisor state, then in problem state (real mode). */
static void test_access_state(bool jit)
{
    the_seen = (seen_dev){ 0 };
    pre_seal = map_seen;
    uam_machine *m = ppc_machine(NULL, MSR_ME);
    pre_seal = NULL;
    if (jit)
        CHECK(uam_exec_enable_jit(uam_machine_exec(m, 0)), "JIT");
    uam_cpu_reg_write(uam_machine_cpu(m, 0), 4 * 4, 32, 0xF0000000u);
    put32(m, 0x1000, 0x80640000u);   /* lwz r3,0(r4) */
    put32(m, 0x1004, B_SELF);
    run(m, 5);
    CHECK(the_seen.n == 1 && the_seen.master && !the_seen.user && gpr(m, 3) == 0x5EE,
          "supervisor state: the hart, not user (n %u)", the_seen.n);
    sysw(m, SR_MSR, MSR_ME | MSR_PR);
    uam_machine_cpu(m, 0)->pc = 0x1000;
    run(m, 5);
    CHECK(the_seen.n == 2 && the_seen.master && the_seen.user, "problem state: UAM_ACC_USER (n %u)",
          the_seen.n);
    uint64_t v;
    uam_space_read(uam_machine_space(m), 0xF0000000u, 4, UAM_ACC_BE, &v);
    CHECK(the_seen.n == 3 && !the_seen.master && !the_seen.user, "a tool's access: no master, no state");
    tm_free(m);
}

/* ---- the CPU model ------------------------------------------------------------- */

static void test_config(void)
{
    uam_ppc_config c = uam_ppc_ref;

    uam_machine *m = tm_new(&uam_isa_ppc32);

    CHECK(m, "init");
    c.cache_block = 24;
    CHECK(uam_ppc_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "cache block not a power of two");
    c = uam_ppc_ref;
    c.bat_pairs = 6;
    CHECK(uam_ppc_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "6 BAT pairs");
    c = uam_ppc_ref;
    c.tb_div = 0;
    CHECK(uam_ppc_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "tb_div 0");
    tm_free(m);

    /* No FPU: FP instructions are illegal, MSR[FP] stays clear. */
    c = uam_ppc_ref;
    c.fpu = false;
    c.pvr = 0x12340101u;
    m = ppc_machine(&c, MSR_ME | MSR_FP);
    EQ64(sysr(m, SR_MSR) & MSR_FP, 0, "no FP bit without an FPU");
    EQ64(sysr(m, SPR_PVR), 0x12340101u, "pvr");
    put32(m, 0x1000, 0xFC22182Au);   /* fadd f1,f2,f3 */
    run(m, 5);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x700, "no FPU: program exception");
    EQ64(sysr(m, SPR_SRR1) & 0xFFFF0000u, 0x00080000u, "illegal");
    tm_free(m);

    /* With an FPU but MSR[FP] = 0: FP unavailable. */
    m = ppc_machine(NULL, MSR_ME);
    put32(m, 0x1000, 0xFC22182Au);
    run(m, 5);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x800, "FP unavailable");
    tm_free(m);

    /* Eight BAT pairs: DBAT4 (SPRs 568/569) translates; with four they are plain SPRs. */
    for (unsigned pairs = 4; pairs <= 8; pairs += 4) {
        c = uam_ppc_ref;
        c.bat_pairs = pairs;
        m = ppc_machine(&c, MSR_ME);
        put32(m, 0x2000, 0x12345678u);
        sysw(m, 568, 0x40000000u | 0x2u);       /* DBAT4U: 0x40000000, 128 KiB, Vs */
        sysw(m, 569, 0x00000002u);              /* DBAT4L: -> 0, read/write */
        sysw(m, SR_MSR, MSR_ME | MSR_DR);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 4 * 4, 32, 0x40002000u);
        put32(m, 0x1000, 0x80640000u);          /* lwz r3,0(r4) */
        put32(m, 0x1004, B_SELF);
        run(m, 5);
        if (pairs == 8) {
            EQ64(gpr(m, 3), 0x12345678u, "DBAT4 maps the load");
            EQ64(uam_machine_cpu(m, 0)->pc, 0x1004, "no fault");
        } else {
            EQ64(uam_machine_cpu(m, 0)->pc, 0x300, "four pairs: DSI");
            EQ64(sysr(m, 568), 0x40000002u, "and SPR 568 is plain storage");
        }
        tm_free(m);
    }

    /* A 64-byte cache block. */
    c = uam_ppc_ref;
    c.cache_block = 64;
    m = ppc_machine(&c, MSR_ME);
    for (uint32_t a = 0x3000; a < 0x3100; a += 4)
        put32(m, a, 0xFFFFFFFFu);
    uam_cpu_reg_write(uam_machine_cpu(m, 0), 4 * 4, 32, 0x3048u);
    put32(m, 0x1000, 0x7C0027ECu);   /* dcbz 0,r4 */
    put32(m, 0x1004, B_SELF);
    run(m, 5);
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(m), 0x303C, 4, UAM_ACC_BE, &v); EQ64(v, 0xFFFFFFFFu, "below the block");
    uam_bus_read(uam_machine_bus(m), 0x3040, 4, UAM_ACC_BE, &v); EQ64(v, 0, "block start");
    uam_bus_read(uam_machine_bus(m), 0x307C, 4, UAM_ACC_BE, &v); EQ64(v, 0, "block end");
    uam_bus_read(uam_machine_bus(m), 0x3080, 4, UAM_ACC_BE, &v); EQ64(v, 0xFFFFFFFFu, "past the block");
    tm_free(m);

    /* The time base at a quarter of the tick rate; vectors low from reset. */
    c = uam_ppc_ref;
    c.tb_div = 4;
    c.reset_ip = false;
    m = tm_new(&uam_isa_ppc32);
    CHECK(m, "init");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 20) == UAM_OK, "ram");
    CHECK(uam_ppc_configure(uam_machine_hart(m, 0), &c) == UAM_OK, "configure");
    put32(m, 0x1000, B_SELF);
    tm_seal_at(m, 0x1000);
    EQ64(sysr(m, SR_MSR) & MSR_IP, 0, "reset_ip = false");
    run(m, 400);
    uint32_t tb = sysr(m, 268);
    CHECK(tb >= 99 && tb <= 101, "tb at a quarter rate: %u", tb);
    tm_free(m);

    c = uam_ppc_ref;
    m = ppc_machine(NULL, MSR_ME);
    uam_machine_reset(m, 0x1000);
    EQ64(sysr(m, SR_MSR), MSR_IP, "reference: vectors high from reset");
    EQ64(sysr(m, SPR_PVR), uam_ppc_ref.pvr, "reference pvr");
    tm_free(m);
}

/* ---- Book E -------------------------------------------------------------------- */

#define IVPR 63u
#define IVOR(n) (400u + (n))
#define TCR 340u
#define TSR 336u
#define CSRR0 58u
#define MSR_CE 0x20000u

/* A Book E hart (cfg, else the reference identity) with RAM mapped by TLB1 entry 1
 * (1 MiB at 0, every permission), IVOR n at 0x100 * (n + 1) (each a spin), and the
 * program at 0x2000. */
static uam_machine *booke_machine(const uam_ppc_config *cfg, uint32_t msr)
{
    uam_machine *m = tm_new(&uam_isa_ppc32);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 20) == UAM_OK, "map ram");
    CHECK(uam_ppc_configure(uam_machine_hart(m, 0), cfg ? cfg : &uam_ppc_booke_ref) == UAM_OK, "configure");
    for (uint32_t v = 0x100; v <= 0x1000; v += 0x100)
        put32(m, v, B_SELF);
    put32(m, 0x2000, B_SELF);
    if (pre_seal)
        pre_seal(m);
    tm_seal_at(m, 0x2000);
    const uam_ppc_tlbe ram = { .valid = true, .size_log2 = 20, .epn = 0, .rpn = 0, .perm = 0x3F };
    CHECK(uam_ppc_tlb_write(uam_machine_hart(m, 0), 1, 1, &ram) == UAM_OK, "map RAM");
    sysw(m, IVPR, 0);
    for (unsigned n = 0; n < 16; n++)
        sysw(m, IVOR(n), 0x100 * (n + 1));
    sysw(m, SR_MSR, msr);
    return m;
}

typedef struct resets { unsigned n, kind, port; } resets;
static resets r;

/* The watchdog's three resets, each to an offer of the test's that records it. */
static void on_reset(void *ctx, uint64_t kind)
{
    r.n++;
    r.kind = (unsigned)kind;
    r.port = (unsigned)(uintptr_t)ctx;
}

static const uam_port_notify_ops on_reset_ops = { .notify = on_reset };

static void join_resets(uam_machine *m)
{
    static const char *const names[3] = { "reset-core", "reset-chip", "reset-system" };
    uam_brick *board = tm_receiver(m, "board", NULL, NULL, 0);
    for (unsigned k = 0; k < 3; k++) {
        uam_port_offer_notify(board, names[k], &on_reset_ops, (void *)(uintptr_t)(k + 1));
        CHECK(uam_port_join(uam_port_of(uam_hart_brick(uam_machine_hart(m, 0)), names[k]),
                            uam_port_of(board, names[k])) == UAM_OK, "join %s", names[k]);
    }
}

static void test_booke_timers(void)
{
    r = (resets){ 0 };
    pre_seal = join_resets;
    uam_machine *m = booke_machine(NULL, MSR_ME);
    pre_seal = NULL;
    sysw(m, TCR, 2u << 28);                 /* WRC = 2, WP = 0: time-base bit 16 */
    EQ64(uam_sched_count(uam_machine_sched(m)), 1, "a reset can happen: the watchdog is timed");
    run(m, 1u << 16);
    EQ64(r.n, 0, "first time-out: not yet");
    EQ64(sysr(m, TSR) >> 30, 0x2, "TSR[ENW]");
    run(m, 1u << 17);
    EQ64(sysr(m, TSR) >> 30, 0x3, "second: WIS");
    run(m, (1u << 17) + 100);
    EQ64(r.n, 1, "third: the reset");
    EQ64(r.kind, 2, "of the kind WRC says");
    EQ64(r.port, 2, "through the port of that kind (reset-chip)");
    EQ64((sysr(m, TSR) >> 28) & 3, 2, "TSR[WRS]");
    sysw(m, TCR, 0);
    EQ64((sysr(m, TCR) >> 28) & 3, 2, "WRC stays set until reset");
    uam_machine_reset(m, 0x2000);
    EQ64((sysr(m, TSR) >> 28) & 3, 2, "WRS survives the reset");
    EQ64((sysr(m, TCR) >> 28) & 3, 0, "WRC does not");
    tm_free(m);

    /* The extended period select: time-base bit 63 - (WPEXT || WP). */
    uam_ppc_config c = uam_ppc_booke_ref;
    c.booke.period_ext = true;
    m = booke_machine(&c, MSR_ME | MSR_CE);
    unsigned sel = 63 - 9;                   /* bit 9: a rise every 1024 ticks */
    sysw(m, TSR, 0xFFFFFFFFu);
    sysw(m, TCR, (sel & 3) << 30 | (sel >> 2) << 17 | 1u << 27);   /* WP, WPEXT, WIE */
    run(m, 3000);
    EQ64(uam_machine_cpu(m, 0)->pc, 0xD00, "watchdog interrupt (IVOR12) after two rises");
    EQ64(sysr(m, CSRR0), 0x2000, "critical class: CSRR0");
    tm_free(m);

    /* Enabling an interrupt whose TSR bit is already latched asks for an exit: the
     * run loop (and chained native code) takes it now. */
    m = booke_machine(NULL, MSR_ME);
    sysw(m, TSR, 0xFFFFFFFFu);
    sysw(m, 22 /* DEC */, 5);
    run(m, 100);
    CHECK(sysr(m, TSR) & 1u << 27, "the decrementer latched TSR[DIS] with DIE clear");
    uam_machine_cpu(m, 0)->exit_request = false;
    sysw(m, TCR, 1u << 26);                 /* DIE */
    CHECK(uam_machine_cpu(m, 0)->exit_request, "a TCR write that enables a latched interrupt requests an exit");
    tm_free(m);
}

static void test_booke_inputs(void)
{
    uam_machine *m = booke_machine(NULL, MSR_ME);
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_CINT, 1);
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x2000, "critical input masked by CE");
    sysw(m, SR_MSR, MSR_ME | MSR_CE);
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x100, "critical input (IVOR0)");
    EQ64(sysr(m, CSRR0), 0x2000, "CSRR0");
    EQ64(sysr(m, SR_MSR) & (MSR_CE | MSR_ME), MSR_ME, "CE cleared, ME kept");
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_CINT, 0);
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_SRESET, 1);
    uam_machine_cpu(m, 0)->pc = 0x2000;
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x2000, "no soft-reset interrupt in Book E");
    tm_free(m);

    /* Machine checks through MCSRR0/1 (reference) or the critical pair. */
    for (int mcsrr = 1; mcsrr >= 0; mcsrr--) {
        uam_ppc_config c = uam_ppc_booke_ref;
        c.booke.mcheck_mcsrr = mcsrr;
        m = booke_machine(&c, MSR_ME);
        uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_PPC_IRQ_MCP, 1);
        run(m, 10);
        EQ64(uam_machine_cpu(m, 0)->pc, 0x200, "machine check (IVOR1)");
        EQ64(sysr(m, mcsrr ? 570u : CSRR0), 0x2000, mcsrr ? "MCSRR0" : "CSRR0");
        uint64_t v = 0;
        EQ64(uam_machine_cpu(m, 0)->isa->sysreg_read(uam_machine_cpu(m, 0), 570, &v) == UAM_OK && v == 0x2000, mcsrr,
             "MCSRR0 only with mcheck_mcsrr");
        tm_free(m);
    }
}

/* A board's DCRs: a device over DCRs 0x10 and 0x11 of the "dcr" space; 0x11 refuses. */
typedef struct dcrs {
    uam_device dev;
    uint32_t   written;
} dcrs;

static dcrs the_dcrs;

static uam_status dcr_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)size;
    if (off != 0)
        return UAM_ERR_FAULT;
    *val = 0xD0D0;
    return UAM_OK;
}

static uam_status dcr_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)size;
    UAM_CONTAINER_OF(d, dcrs, dev)->written = (uint32_t)(0x10 + off / 4) << 16 | (val & 0xFFFF);
    return UAM_OK;
}

static const uam_device_ops dcr_dev_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-dcrs", .flags = UAM_BRICK_STATELESS },
    .impl_min = 4, .impl_max = 4, .read = dcr_read, .write = dcr_write,
};

static void map_dcrs(uam_machine *m)
{
    uam_device_init(&the_dcrs.dev, &dcr_dev_ops, "dcrs");
    CHECK(uam_space_map_device(uam_hart_reg_space(uam_machine_hart(m, 0), "dcr"), &the_dcrs.dev,
                               4 * 0x10, 4 * 2, NULL) == UAM_OK, "map the DCRs");
}

/* A board's own tlbwe: rS holds an EPN, rA an index into TLB1 (the API underneath). */
static uam_status my_tlbwe(void *ctx, uam_hart *hart, uint32_t insn)
{
    (void)ctx;
    uam_ppc_tlbe e = { .valid = true, .size_log2 = 12, .epn = uam_ppc_gpr(hart, (insn >> 21) & 31),
                       .rpn = 0x3000, .perm = UAM_PPC_TLB_SR };
    return uam_ppc_tlb_write(hart, 1, uam_ppc_gpr(hart, (insn >> 16) & 31), &e);
}

static const uam_ppc_tlb_ops tlb_ops = { .tlbwe = my_tlbwe };

/* Before sealing: the DCR devices, and the board's TLB interface on the hart's "tlb". */
static void map_dcrs_and_tlb(uam_machine *m)
{
    map_dcrs(m);
    uam_brick *board = tm_receiver(m, "tlbif", NULL, NULL, 0);
    uam_ppc_offer_tlb(board, "tlb", &tlb_ops, NULL);
    CHECK(uam_port_join_named(m, "hart0:tlb", "tlbif:tlb") == UAM_OK, "join tlb");
}

static void test_booke_board(void)
{
    the_dcrs = (dcrs){ 0 };
    pre_seal = map_dcrs;
    uam_machine *m = booke_machine(NULL, MSR_ME);
    pre_seal = NULL;
    uam_cpu_reg_write(uam_machine_cpu(m, 0), 4 * 4, 32, 0x1234);
    put32(m, 0x2000, 0x7C700286u);   /* mfdcr r3,0x10 */
    put32(m, 0x2004, 0x7C900386u);   /* mtdcr 0x10,r4 */
    put32(m, 0x2008, 0x7CB10286u);   /* mfdcr r5,0x11: refused */
    put32(m, 0x200C, B_SELF);
    run(m, 10);
    EQ64(gpr(m, 3), 0xD0D0, "mfdcr");
    EQ64(the_dcrs.written, 0x101234, "mtdcr");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x700, "a refused DCR: program interrupt");
    tm_free(m);

    pre_seal = map_dcrs;
    m = booke_machine(NULL, MSR_ME);
    pre_seal = NULL;
    put32(m, 0x2000, 0x7C720286u);   /* mfdcr r3,0x12: nothing mapped */
    put32(m, 0x2004, B_SELF);
    run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0x700, "an unmapped DCR: program interrupt");
    tm_free(m);

    pre_seal = map_dcrs_and_tlb;
    m = booke_machine(NULL, MSR_ME);
    pre_seal = NULL;
    put32(m, 0x3000, 0xCAFEF00Du);
    uam_cpu_reg_write(uam_machine_cpu(m, 0), 5 * 4, 32, 0x40000000u);   /* EPN */
    uam_cpu_reg_write(uam_machine_cpu(m, 0), 6 * 4, 32, 7);             /* index */
    uam_cpu_reg_write(uam_machine_cpu(m, 0), 4 * 4, 32, 0x40000000u);
    put32(m, 0x2000, 0x7CA607A4u);   /* tlbwe r5,r6 (the board's form) */
    put32(m, 0x2004, 0x80640000u);   /* lwz r3,0(r4) */
    put32(m, 0x2008, B_SELF);
    run(m, 10);
    EQ64(gpr(m, 3), 0xCAFEF00Du, "the board's tlbwe mapped the page");
    unsigned a = 9, k = 9;
    CHECK(uam_ppc_tlb_find(uam_machine_hart(m, 0), 0x40000123u, 0, 0, &a, &k) == UAM_OK && a == 1 && k == 7,
          "tlb_find: TLB1 entry 7");
    uam_ppc_tlbe e;
    CHECK(uam_ppc_tlb_read(uam_machine_hart(m, 0), 1, 7, &e) == UAM_OK && e.epn == 0x40000000u && e.rpn == 0x3000,
          "tlb_read");
    CHECK(uam_ppc_tlb_find(uam_machine_hart(m, 0), 0x50000000u, 0, 0, &a, &k) == UAM_ERR_XLATE, "nothing there");
    CHECK(uam_ppc_tlb_read(uam_machine_hart(m, 0), 1, 16, &e) == UAM_ERR_INVALID, "past TLB1");
    CHECK(uam_ppc_tlb_read(uam_machine_hart(m, 0), 0, 0, &e) == UAM_OK, "TLB0 entry 0");
    tm_free(m);

    /* Without an override, tlbwe is the MAS registers' (and a classic hart has no TLB API). */
    m = ppc_machine(NULL, MSR_ME);
    CHECK(uam_ppc_tlb_read(uam_machine_hart(m, 0), 0, 0, &e) == UAM_ERR_INVALID, "classic: no TLB arrays");
    tm_free(m);

    /* Book E configurations that make no sense. */
    m = tm_new(&uam_isa_ppc32);
    CHECK(m, "init");
    uam_ppc_config c = uam_ppc_booke_ref;
    c.booke.tlb[0].ways = 3;
    CHECK(uam_ppc_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "512 entries in 3 ways");
    c = uam_ppc_booke_ref;
    c.booke.pids = 2;
    CHECK(uam_ppc_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "2 PIDs");
    c = uam_ppc_booke_ref;
    c.booke.tlb[1].page_sizes = 1u << 10;
    CHECK(uam_ppc_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "1 KiB pages");
    c = uam_ppc_booke_ref;
    c.model = (uam_ppc_model)7;
    CHECK(uam_ppc_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "unknown model");
    tm_free(m);
}

/* ---- mode changes that keep the mappings ------------------------------------ */

#define MSR_PR 0x4000u
#define MSR_IR 0x0020u
#define SPR_DAR 19u
static uint32_t MTMSR(unsigned rs) { return 0x7C000124u | rs << 21; }
static uint32_t LWZ(unsigned rd, unsigned ra) { return 0x80000000u | rd << 21 | ra << 16; }
static uint32_t LI(unsigned rd, unsigned v) { return 0x38000000u | rd << 21 | (v & 0xFFFF); }

/* MSR[DR], MSR[IR] and MSR[PR] choose among translations that stay: a change of them
 * alone moves no translation generation, drops no translated block and flushes no
 * data-TLB set, yet every access sees the mapping and protection of the new state
 * (the software TLB's entries are kept apart by problem state). */
static void test_mode_switch(bool jit)
{
    uam_machine *m = tm_new(&uam_isa_ppc32);
    CHECK(m, "machine init");
    if (jit)
        CHECK(uam_exec_enable_jit(uam_machine_exec(m, 0)), "JIT");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 20) == UAM_OK, "map ram");
    for (uint32_t v = 0x100; v <= 0xD00; v += 0x100)
        put32(m, v, B_SELF);
    tm_seal_at(m, 0x1000);
    sysw(m, 536, 0x00040000u | 0x3u);   /* DBAT0: EA 0x40000 (128 KiB), Vs and Vp ... */
    sysw(m, 537, 0x00080000u | 0x2u);   /* ... -> 0x80000, read/write */
    sysw(m, 538, 0x00060000u | 0x2u);   /* DBAT1: EA 0x60000, Vs only, identity, read/write */
    sysw(m, 539, 0x00060000u | 0x2u);
    sysw(m, 528, 0x00020000u | 0x3u);   /* IBAT0: EA 0x20000 -> 0 */
    sysw(m, 529, 0x00000000u | 0x2u);
    put32(m, 0x40100, 0xAAAAu);
    put32(m, 0x80100, 0xBBBBu);
    put32(m, 0x60100, 0xCCCCu);

    /* DR off and on again from the program: the same address, two mappings */
    const uint32_t a[] = { LWZ(3, 4), MTMSR(5), LWZ(6, 4), MTMSR(7), LWZ(8, 4), B_SELF };
    for (unsigned k = 0; k < 6; k++)
        put32(m, 0x1000 + 4 * k, a[k]);
    /* the supervisor reads a page of a supervisor-only BAT, then problem state's read
     * of it goes to the page table (empty): a DSI */
    const uint32_t b[] = { LWZ(3, 4), MTMSR(5), LWZ(6, 4), B_SELF };
    for (unsigned k = 0; k < 4; k++)
        put32(m, 0x1100 + 4 * k, b[k]);
    /* the same fetch address with IR on (through IBAT0: 0x1200) and off (0x21200) */
    put32(m, 0x1200, LI(9, 1));
    put32(m, 0x1204, B_SELF);
    put32(m, 0x21200, LI(9, 2));
    put32(m, 0x21204, B_SELF);

    uint32_t gen = 0;
    uint64_t dropped = 0, flushes = 0;
    for (unsigned round = 0; round < 4; round++) {
        if (round == 1) {   /* warmed up: from here on nothing moves */
            gen = uam_machine_cpu(m, 0)->xlate_gen;
            dropped = uam_machine_exec(m, 0)->tc.dropped;
            flushes = uam_machine_cpu(m, 0)->dtlb_flushes;
        }
        sysw(m, SR_MSR, MSR_ME | MSR_DR);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 4 * 4, 32, 0x40100u);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 5 * 4, 32, MSR_ME);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 7 * 4, 32, MSR_ME | MSR_DR);
        uam_machine_cpu(m, 0)->pc = 0x1000;
        run(m, 20);
        EQ64(uam_machine_cpu(m, 0)->pc, 0x1014, "the DR program ran");
        EQ64(gpr(m, 3), 0xBBBBu, "DR on: through DBAT0");
        EQ64(gpr(m, 6), 0xAAAAu, "DR off: the real address");
        EQ64(gpr(m, 8), 0xBBBBu, "DR on again: through DBAT0");

        sysw(m, SR_MSR, MSR_ME | MSR_DR);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 4 * 4, 32, 0x60100u);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 5 * 4, 32, MSR_ME | MSR_DR | MSR_PR);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 6 * 4, 32, 0x5555u);
        uam_machine_cpu(m, 0)->pc = 0x1100;
        run(m, 20);
        EQ64(gpr(m, 3), 0xCCCCu, "the supervisor reads through DBAT1");
        EQ64(uam_machine_cpu(m, 0)->pc, 0x300, "problem state's read: DSI");
        EQ64(sysr(m, SPR_DAR), 0x60100u, "at the address");
        EQ64(gpr(m, 6), 0x5555u, "the read did not complete");
    }
    EQ64(uam_machine_cpu(m, 0)->xlate_gen, gen, "no translation change");
    EQ64(uam_machine_exec(m, 0)->tc.dropped, dropped, "no block dropped");
    EQ64(uam_machine_cpu(m, 0)->dtlb_flushes, flushes, "no data-TLB flush");

    /* One address fetched with IR on and off: each run sees its own code (the block of
     * the other state is translated again, the cache holding one per address). */
    for (unsigned round = 0; round < 4; round++) {
        const unsigned ir = round & 1;
        sysw(m, SR_MSR, MSR_ME | (ir ? MSR_IR : 0));
        uam_machine_cpu(m, 0)->pc = 0x21200;
        run(m, 10);
        EQ64(uam_machine_cpu(m, 0)->pc, 0x21204, "the fetch program ran");
        EQ64(gpr(m, 9), ir ? 1 : 2, ir ? "IR on: through IBAT0" : "IR off: the real address");
    }
    EQ64(uam_machine_cpu(m, 0)->xlate_gen, gen, "still no translation change");
    tm_free(m);
}

/* Book E: MSR[DS] and MSR[PR] choose among the TLB's entries without changing any, as
 * above (DS on: a TS 1 entry; a supervisor-only page refused to problem state). */
static void test_booke_mode_switch(bool jit)
{
    uam_machine *m = tm_new(&uam_isa_ppc32);
    CHECK(m, "machine init");
    if (jit)
        CHECK(uam_exec_enable_jit(uam_machine_exec(m, 0)), "JIT");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 20) == UAM_OK, "map ram");
    CHECK(uam_ppc_configure(uam_machine_hart(m, 0), &uam_ppc_booke_ref) == UAM_OK, "configure");
    for (uint32_t v = 0x100; v <= 0x1000; v += 0x100)
        put32(m, v, B_SELF);
    tm_seal_at(m, 0x2000);
    const uam_ppc_tlbe ram = { .valid = true, .size_log2 = 20, .epn = 0, .rpn = 0, .perm = 0x3F };
    const uam_ppc_tlbe ds1 = { .valid = true, .ts = 1, .size_log2 = 12, .epn = 0x40000,
                               .rpn = 0x80000, .perm = 0x3F };
    const uam_ppc_tlbe sup = { .valid = true, .size_log2 = 12, .epn = 0x100000, .rpn = 0x60000,
                               .perm = UAM_PPC_TLB_SR | UAM_PPC_TLB_SW };
    CHECK(uam_ppc_tlb_write(uam_machine_hart(m, 0), 1, 1, &ram) == UAM_OK, "map RAM");
    CHECK(uam_ppc_tlb_write(uam_machine_hart(m, 0), 1, 2, &ds1) == UAM_OK, "map TS 1");
    CHECK(uam_ppc_tlb_write(uam_machine_hart(m, 0), 1, 3, &sup) == UAM_OK, "map the supervisor page");
    sysw(m, IVPR, 0);
    for (unsigned n = 0; n < 16; n++)
        sysw(m, IVOR(n), 0x100 * (n + 1));
    put32(m, 0x40100, 0xAAAAu);
    put32(m, 0x80100, 0xBBBBu);
    put32(m, 0x60100, 0xCCCCu);
    const uint32_t a[] = { LWZ(3, 4), MTMSR(5), LWZ(6, 4), MTMSR(7), LWZ(8, 4), B_SELF };
    for (unsigned k = 0; k < 6; k++)
        put32(m, 0x2000 + 4 * k, a[k]);
    const uint32_t b[] = { LWZ(3, 4), MTMSR(5), LWZ(6, 4), B_SELF };
    for (unsigned k = 0; k < 4; k++)
        put32(m, 0x2100 + 4 * k, b[k]);

    uint32_t gen = 0;
    uint64_t dropped = 0, flushes = 0;
    for (unsigned round = 0; round < 4; round++) {
        if (round == 1) {
            gen = uam_machine_cpu(m, 0)->xlate_gen;
            dropped = uam_machine_exec(m, 0)->tc.dropped;
            flushes = uam_machine_cpu(m, 0)->dtlb_flushes;
        }
        sysw(m, SR_MSR, MSR_ME | MSR_DR);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 4 * 4, 32, 0x40100u);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 5 * 4, 32, MSR_ME);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 7 * 4, 32, MSR_ME | MSR_DR);
        uam_machine_cpu(m, 0)->pc = 0x2000;
        run(m, 20);
        EQ64(uam_machine_cpu(m, 0)->pc, 0x2014, "the DS program ran");
        EQ64(gpr(m, 3), 0xBBBBu, "DS on: the TS 1 entry");
        EQ64(gpr(m, 6), 0xAAAAu, "DS off: the TS 0 entry");
        EQ64(gpr(m, 8), 0xBBBBu, "DS on again: the TS 1 entry");

        sysw(m, SR_MSR, MSR_ME);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 4 * 4, 32, 0x100100u);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 5 * 4, 32, MSR_ME | MSR_PR);
        uam_cpu_reg_write(uam_machine_cpu(m, 0), 6 * 4, 32, 0x5555u);
        uam_machine_cpu(m, 0)->pc = 0x2100;
        run(m, 20);
        EQ64(gpr(m, 3), 0xCCCCu, "the supervisor reads its page");
        EQ64(uam_machine_cpu(m, 0)->pc, 0x300, "problem state's read: data storage");
        EQ64(gpr(m, 6), 0x5555u, "the read did not complete");
    }
    EQ64(uam_machine_cpu(m, 0)->xlate_gen, gen, "no translation change");
    EQ64(uam_machine_exec(m, 0)->tc.dropped, dropped, "no block dropped");
    EQ64(uam_machine_cpu(m, 0)->dtlb_flushes, flushes, "no data-TLB flush");
    tm_free(m);
}

int main(void)
{
    test_mode_switch(false);
    test_mode_switch(true);
    test_booke_mode_switch(false);
    test_booke_mode_switch(true);
    test_pins();
    test_external();
    test_decrementer();
    test_spr_ops();
    test_access_state(false);
    test_access_state(true);
    test_config();
    test_booke_timers();
    test_booke_inputs();
    test_booke_board();
    printf("test_ppc: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
