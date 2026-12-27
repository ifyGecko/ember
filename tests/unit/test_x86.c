/*
 * test_x86.c - The x86-64 module's parts the self-test firmware cannot reach on
 * x86_64-ref: the reset state (CS F000 with the hidden base FFFF0000 until the first far
 * jump, CR0, EFLAGS, EDX, the descriptor-table registers, DR6/DR7, the MSRs' reset values)
 * and what reset and INIT keep, wait-for-SIPI and the startup IPI, INIT, the interrupt
 * lines through the board's API (INTR and the acknowledge hook, IF, NMI edges and the NMI
 * block until IRET, the lines reported), the interrupt shadow after STI and MOV SS, HLT
 * waiting and what wakes it, exception entry in each mode (the real-mode IVT at IDTR, its
 * frame without an error code; the protected- and long-mode frames, error codes, IDT limit
 * and not-present gates, interrupt and trap gates, the double-fault rules and the triple
 * fault; #PF error codes and CR2; the stack switch from ring 3 and IST, the 16-byte
 * alignment of a 64-bit frame), SMM (entry state, the Intel 64 and AMD64 save-state maps
 * field by field, the SMI and NMI held in SMM, SMBASE relocation, auto-HALT restart,
 * SMIACT#), the MSRs' rules and policy, the "msr" register space (RDMSR and WRMSR reach a
 * device mapped there, the hart as master; what nothing maps takes the policy; the space's
 * refusals), the access state a device sees (system-management mode is UAM_ACC_SECURE,
 * ring 3 UAM_ACC_USER), CPUID, the I/O-port aperture, A20M#, the debugger view, the dump
 * and a snapshot of the ISA state.
 *
 * Each test runs on a bare machine: RAM over the first 4 MiB, at the reset vector and over
 * the I/O-port aperture (ports read back what was written); every vector's handler is a
 * jump to itself, so an exception or interrupt leaves the hart spinning where it was
 * delivered. The tests that execute code run interpreted and under the JIT.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../isa/x86/x86.h"
#include "test_machine.h"
#include "uam/boards.h"
#include "uam/guard.h"
#include "uam/isa/x86.h"
#include "uam/snapshot.h"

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

#define RAM_SIZE 0x00400000u
#define ROM      0xFFFF0000u
#define CODE     0x1000u
#define HANDLERS 0x3000u       /* vector v's handler at HANDLERS + 16 v */
#define GDT      0x5000u
#define IDT      0x6000u
#define TSS      0x7000u
#define STACK    0x9000u       /* ring 0 (TSS.RSP0) */
#define USTACK   0xA000u       /* ring 3 */
#define ISTACK   0xB000u       /* TSS.IST1 */
#define PT       0x10000u      /* page tables */
#define SMBASE   0x30000u      /* the reset SMBASE */

/* GDT selectors */
enum { CS32 = 0x08, DS32 = 0x10, CS64 = 0x18, UCS64 = 0x23, UDS = 0x2B, TSSSEL = 0x30 };
#define GDT_LIMIT 0x3Fu

static uint32_t handler(unsigned v) { return HANDLERS + 16 * v; }

/* ---- the machine ----------------------------------------------------------------- */

static uint64_t put_bytes(uam_machine *m, uint64_t a, const uint8_t *b, size_t n)
{
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, n) == UAM_OK, "load at 0x%llx", (unsigned long long)a);
    return a + n;
}
/* Put instruction bytes at a; returns the address after them. */
#define PUT(m, a, ...) put_bytes((m), (a), (const uint8_t[]){ __VA_ARGS__ }, \
                                 sizeof((const uint8_t[]){ __VA_ARGS__ }))
#define SPIN 0xEB, 0xFE   /* jmp $ */

static uint64_t rd(uam_machine *m, uint64_t a, unsigned size)
{
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(m), a, size, UAM_ACC_LE, &v);
    return v;
}
static void wr(uam_machine *m, uint64_t a, unsigned size, uint64_t v) { uam_bus_write(uam_machine_bus(m), a, size, UAM_ACC_LE, v); }
static uint64_t gpr(uam_machine *m, unsigned r) { return x86_gpr(uam_machine_cpu(m, 0), r); }
static void setgpr(uam_machine *m, unsigned r, uint64_t v) { x86_set_gpr(uam_machine_cpu(m, 0), r, v); }
static x86_state *st(uam_machine *m) { return x86_st(uam_machine_cpu(m, 0)); }
static void sysw(uam_machine *m, uint32_t id, uint64_t v)
{
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_write(uam_machine_cpu(m, 0), id, v) == UAM_OK, "write sysreg %u", (unsigned)id);
}
static uint64_t sysr(uam_machine *m, uint32_t id)
{
    uint64_t v = 0;
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_read(uam_machine_cpu(m, 0), id, &v) == UAM_OK, "read sysreg %u", (unsigned)id);
    return v;
}
static uint64_t msr(uam_machine *m, uint32_t n)
{
    uint64_t v = 0;
    CHECK(x86_rdmsr(uam_machine_cpu(m, 0), n, &v) == UAM_OK, "rdmsr 0x%x", (unsigned)n);
    return v;
}
static void line(uam_machine *m, unsigned n, int level) { uam_cpu_irq_sink(uam_machine_hart(m, 0), n, level); }
static bool take(uam_machine *m) { return uam_machine_cpu(m, 0)->isa->irq_take(uam_machine_cpu(m, 0)); }
static bool wake(uam_machine *m) { return uam_machine_cpu(m, 0)->isa->irq_wakeup(uam_machine_cpu(m, 0)); }
static void run(uam_machine *m, uint64_t pc, uint64_t n)
{
    uam_machine_cpu(m, 0)->pc = pc;
    uam_machine_run(m, n);
}
static uint32_t flags(uam_machine *m) { return x86_get_rflags(uam_machine_cpu(m, 0)); }
static uint64_t sp(uam_machine *m) { return gpr(m, X86_RSP); }

/* The board's side: the interrupt acknowledge, MSRs (a device in the hart's "msr" space,
 * over MSRs 0 to PLAT_MSRS - 1), SMIACT#. */
#define PLAT_MSRS 0xC0DFu
typedef struct plat {
    uam_device msrs;
    int      vector;          /* what INTA answers */
    unsigned inta, smm_on, smm_off;
    uint64_t wr_val;
    uint64_t mtrrcap;         /* nonzero: the board answers MTRRCAP */
    uint32_t leaf7_ebx;       /* CPUID.7.0:EBX the board adds */
    uam_hart *hart;
    unsigned  msr_accesses;   /* the device served (or declined) */
    bool      msr_by_hart;    /* each of them named the hart as master */
} plat;
static uint32_t p_inta(void *c, unsigned arg) { (void)arg; ((plat *)c)->inta++; return (uint32_t)((plat *)c)->vector; }
static void p_smm(void *c, uint64_t on) { if (on) ((plat *)c)->smm_on++; else ((plat *)c)->smm_off++; }
static uam_status p_rdmsr(uam_device *d, uint64_t off, unsigned size, uint64_t *v)
{
    plat *c = UAM_CONTAINER_OF(d, plat, msrs);
    uint64_t n = off / 8;
    (void)size;
    const uam_access *a = uam_device_access(d);
    c->msr_accesses++;
    c->msr_by_hart &= a && a->master == uam_hart_brick(c->hart);
    if (n == MSR_MTRRCAP && c->mtrrcap) { *v = c->mtrrcap; return UAM_OK; }
    if (n != 0xC0DE) return UAM_ERR_INVALID;   /* declined: the MSR policy's */
    *v = 0xFEED;
    return UAM_OK;
}
static void p_cpuid(void *c, uint32_t leaf, uint32_t sub, uint32_t r[4])
{
    if (leaf == 7 && sub == 0)
        r[1] |= ((plat *)c)->leaf7_ebx;
}
static uam_status p_wrmsr(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    plat *c = UAM_CONTAINER_OF(d, plat, msrs);
    uint64_t n = off / 8;
    (void)size;
    const uam_access *a = uam_device_access(d);
    c->msr_accesses++;
    c->msr_by_hart &= a && a->master == uam_hart_brick(c->hart);
    if (n != 0xC0DE && n != MSR_APIC_BASE) return UAM_ERR_INVALID;
    c->wr_val = v;
    return UAM_OK;
}
static const uam_port_irq_ack_ops p_inta_ops = { .ack = p_inta };
static const uam_port_notify_ops p_smm_ops = { .notify = p_smm };
static const uam_x86_port_cpuid_ops p_cpuid_ops = { .cpuid = p_cpuid };
static const uam_device_ops p_msr_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-msrs", .flags = UAM_BRICK_STATELESS },
    .impl_min = 8, .impl_max = 8, .read = p_rdmsr, .write = p_wrmsr,
};

/* Called by machine() just before sealing (NULL: nothing): what a test maps. */
static void (*pre_seal)(uam_machine *m);

/* RAM at 0, at the reset vector and over the ports; real mode at CODE, the IVT pointing
 * at the spinning handlers, SP at STACK. */
static uam_machine *machine(plat *p, bool jit)
{
    uam_machine *m = tm_new(&uam_isa_x86_64);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, RAM_SIZE) == UAM_OK, "map RAM");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "rom", ROM, 0x10000) == UAM_OK, "map the reset vector");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ports", UAM_X86_PIO_BASE, UAM_X86_PIO_SIZE) == UAM_OK, "map ports");
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    if (p) {
        memset(p, 0, sizeof(*p));
        p->vector = -1;
        p->hart = uam_machine_hart(m, 0);
        p->msr_by_hart = true;
        /* the board's ports: the acknowledge, SMIACT#, CPUID */
        uam_brick *pb = tm_receiver(m, "plat", NULL, NULL, 0);
        uam_port_offer_irq_ack(pb, "inta", &p_inta_ops, p);
        uam_port_offer_notify(pb, "smm", &p_smm_ops, p);
        uam_x86_offer_cpuid(pb, "cpuid", &p_cpuid_ops, p);
        CHECK(uam_port_join_named(m, "hart0:inta", "plat:inta") == UAM_OK
              && uam_port_join_named(m, "hart0:smm", "plat:smm") == UAM_OK
              && uam_port_join_named(m, "hart0:cpuid", "plat:cpuid") == UAM_OK, "join the board's ports");
        uam_device_init(&p->msrs, &p_msr_ops, "msrs");
        CHECK(uam_space_map_device(uam_hart_reg_space(uam_machine_hart(m, 0), "msr"), &p->msrs, 0,
                                   8 * PLAT_MSRS, NULL) == UAM_OK, "map the board's MSRs");
    }
    if (pre_seal)
        pre_seal(m);
    tm_seal_at(m, CODE);
    for (unsigned v = 0; v < 256; v++) {
        wr(m, handler(v), 2, 0xFEEB);            /* jmp $ */
        wr(m, 4 * v, 4, handler(v));            /* IVT: 0000:handler */
    }
    setgpr(m, X86_RSP, STACK);
    return m;
}

static void gate32(uam_machine *m, unsigned v, uint16_t sel, uint32_t off, unsigned type, bool present)
{
    wr(m, IDT + 8 * v, 8, (off & 0xFFFF) | (uint64_t)sel << 16 |
                          (uint64_t)((present ? 0x80 : 0) | type) << 40 | (uint64_t)(off >> 16) << 48);
}
static void gate64(uam_machine *m, unsigned v, uint32_t off, unsigned dpl, unsigned ist)
{
    wr(m, IDT + 16 * v, 8, (off & 0xFFFF) | (uint64_t)CS64 << 16 | (uint64_t)ist << 32 |
                           (uint64_t)(0x8E | dpl << 5) << 40 | (uint64_t)(off >> 16) << 48);
    wr(m, IDT + 16 * v + 8, 8, 0);
}
static void load(uam_machine *m, unsigned seg, uint16_t sel)
{
    CHECK(x86_load_seg_nocheck(uam_machine_cpu(m, 0), seg, sel) == UAM_OK, "load segment %u with 0x%x", seg, sel);
}
static void gdt(uam_machine *m)
{
    static const uint64_t d[] = { 0, 0x00CF9A000000FFFFull, 0x00CF92000000FFFFull, 0x00AF9A000000FFFFull,
                                  0x00AFFA000000FFFFull, 0x00CFF2000000FFFFull,
                                  0x0000890000000067ull | (uint64_t)TSS << 16, 0 };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(d); i++)
        wr(m, GDT + 8 * i, 8, d[i]);
    sysw(m, X86_SR_GDTR_BASE, GDT);
    sysw(m, X86_SR_GDTR_LIMIT, GDT_LIMIT);
}

/* 32-bit protected mode, flat, every vector an interrupt gate to its handler. */
static void prot32(uam_machine *m)
{
    gdt(m);
    for (unsigned v = 0; v < 256; v++)
        gate32(m, v, CS32, handler(v), 0xE, true);
    sysw(m, X86_SR_IDTR_BASE, IDT);
    sysw(m, X86_SR_IDTR_LIMIT, 256 * 8 - 1);
    sysw(m, X86_SR_CR0, sysr(m, X86_SR_CR0) | CR0_PE);
    load(m, X86_SEG_CS, CS32);
    load(m, X86_SEG_SS, DS32);
    load(m, X86_SEG_DS, DS32);
    load(m, X86_SEG_ES, DS32);
}

/* 32-bit paging over the first 4 MiB: 0x300000 not present, 0x301000 read-only. */
static void paging32(uam_machine *m)
{
    wr(m, PT, 4, (PT + 0x1000) | 3);
    for (uint32_t i = 0; i < 1024; i++)
        wr(m, PT + 0x1000 + 4 * i, 4, i == 0x300 ? 0 : i == 0x301 ? (i << 12 | 1) : (i << 12 | 3));
    sysw(m, X86_SR_CR3, PT);
    sysw(m, X86_SR_CR0, sysr(m, X86_SR_CR0) | CR0_PG | CR0_WP);
}

/* 64-bit mode: 0-2 MiB a user page, 2-4 MiB supervisor and not executable, nothing at
 * 1 GiB; the TSS's RSP0 = STACK and IST1 = ISTACK. */
static void long64(uam_machine *m)
{
    gdt(m);
    for (unsigned v = 0; v < 256; v++)
        gate64(m, v, handler(v), 0, 0);
    sysw(m, X86_SR_IDTR_BASE, IDT);
    sysw(m, X86_SR_IDTR_LIMIT, 256 * 16 - 1);
    wr(m, PT, 8, (PT + 0x1000) | 7);
    wr(m, PT + 0x1000, 8, (PT + 0x2000) | 7);
    wr(m, PT + 0x2000, 8, 0x000000 | 0x87);
    wr(m, PT + 0x2008, 8, 0x200000 | 0x83 | 1ull << 63);
    wr(m, TSS + 4, 8, STACK);
    wr(m, TSS + 0x24, 8, ISTACK);
    sysw(m, X86_SR_CR4, CR4_PAE);
    sysw(m, X86_SR_CR3, PT);
    CHECK(x86_wrmsr(uam_machine_cpu(m, 0), MSR_EFER, EFER_LME | EFER_NXE) == UAM_OK, "EFER.LME");
    sysw(m, X86_SR_CR0, sysr(m, X86_SR_CR0) | CR0_PE | CR0_PG);
    CHECK(st(m)->efer & EFER_LMA, "long mode active");
    load(m, X86_SEG_CS, CS64);
    load(m, X86_SEG_SS, DS32);
    load(m, X86_SEG_DS, DS32);
    CHECK(x86_ltr(uam_machine_cpu(m, 0), TSSSEL) == UAM_OK, "ltr");
    EQ64(x86_priv_code(uam_machine_cpu(m, 0)->priv), X86_CODE64, "64-bit code");
}

/* ---- reset, INIT and the startup IPI ---------------------------------------------- */

static void test_reset(bool jit)
{
    uam_machine *m = machine(NULL, jit);
    uam_x86_cpuid_info id;
    uam_x86_get_cpuid(uam_machine_hart(m, 0), &id);
    id.signature = 0x000906EA;
    uam_x86_set_cpuid(uam_machine_hart(m, 0), &id);
    uam_x86_set_smm_map(uam_machine_hart(m, 0), UAM_X86_SMM_MAP_AMD64);
    setgpr(m, X86_RAX, 0x1234);
    uam_machine_reset(m, 0xFFFFFFF0u);
    EQ64(uam_machine_cpu(m, 0)->pc, 0xFFFFFFF0u, "the first fetch is at FFFFFFF0");
    EQ64(x86_seg_sel(uam_machine_cpu(m, 0), X86_SEG_CS), 0xF000, "CS F000");
    EQ64(x86_seg_base(uam_machine_cpu(m, 0), X86_SEG_CS), 0xFFFF0000u, "CS base FFFF0000");
    EQ64(x86_rip(uam_machine_cpu(m, 0)), 0xFFF0, "IP FFF0");
    EQ64(x86_seg_attr(uam_machine_cpu(m, 0), X86_SEG_CS), 0x9B, "CS: present code, accessed");
    for (unsigned s = 0; s < X86_NSEG; s++) {
        EQ64(uam_cpu_reg_read(uam_machine_cpu(m, 0), X86_OFF_SEG_LIMIT(s), 32), 0xFFFF, "segment limit FFFF");
        if (s != X86_SEG_CS)
            CHECK(x86_seg_sel(uam_machine_cpu(m, 0), s) == 0 && x86_seg_base(uam_machine_cpu(m, 0), s) == 0 &&
                  x86_seg_attr(uam_machine_cpu(m, 0), s) == 0x93, "data segment %u: 0, base 0, data RW", s);
    }
    EQ64(sysr(m, X86_SR_CR0), 0x60000010u, "CR0: CD NW ET");
    CHECK(sysr(m, X86_SR_CR2) == 0 && sysr(m, X86_SR_CR3) == 0 && sysr(m, X86_SR_CR4) == 0, "CR2-CR4 0");
    EQ64(flags(m), 2, "EFLAGS 2");
    EQ64(gpr(m, X86_RDX), 0x000906EA, "EDX: the processor signature");
    EQ64(gpr(m, X86_RAX), 0, "EAX 0");
    CHECK(sysr(m, X86_SR_GDTR_BASE) == 0 && sysr(m, X86_SR_GDTR_LIMIT) == 0xFFFF &&
          sysr(m, X86_SR_IDTR_BASE) == 0 && sysr(m, X86_SR_IDTR_LIMIT) == 0xFFFF, "GDTR, IDTR 0/FFFF");
    EQ64(sysr(m, X86_SR_DR6), 0xFFFF0FF0u, "DR6");
    EQ64(sysr(m, X86_SR_DR7), 0x400, "DR7");
    EQ64(sysr(m, X86_SR_XCR0), 1, "XCR0: x87");
    EQ64(uam_cpu_reg_read(uam_machine_cpu(m, 0), X86_OFF_MXCSR, 32), 0x1F80, "MXCSR");
    EQ64(uam_cpu_reg_read(uam_machine_cpu(m, 0), X86_OFF_FCW, 16), 0x37F, "FCW");
    EQ64(x86_priv_mode(uam_machine_cpu(m, 0)->priv), X86_MODE_REAL, "real mode");
    CHECK(x86_priv_code(uam_machine_cpu(m, 0)->priv) == X86_CODE16 && x86_priv_cpl(uam_machine_cpu(m, 0)->priv) == 0 &&
          !x86_priv_smm(uam_machine_cpu(m, 0)->priv), "16-bit code, CPL 0, not SMM");
    EQ64(msr(m, MSR_APIC_BASE), 0xFEE00900u, "IA32_APIC_BASE: FEE00000, enabled, BSP");
    EQ64(msr(m, MSR_EFER), 0, "EFER 0");
    EQ64(msr(m, MSR_PAT), 0x0007040600070406ull, "PAT");
    EQ64(msr(m, MSR_AMD_SMM_BASE), SMBASE, "SMBASE 30000; the AMD64 map outlives the reset");
    uam_x86_get_cpuid(uam_machine_hart(m, 0), &id);
    EQ64(id.signature, 0x000906EA, "the identity outlives the reset");

    /* the hidden base holds until CS is loaded */
    PUT(m, 0xFFFFFFF0u, 0xE8, 0x00, 0x00,                  /* call $+3 */
                         0xEA, 0x5B, 0xE0, 0x00, 0xF0);     /* jmp far F000:E05B */
    PUT(m, 0xFE05B, SPIN);
    uam_machine_run(m, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, 0xFE05B, "the far jump lands at FE05B");
    EQ64(x86_seg_base(uam_machine_cpu(m, 0), X86_SEG_CS), 0xF0000, "CS base F0000 after it");
    EQ64(sp(m), 0xFFFE, "SP wrapped from 0");
    EQ64(rd(m, 0xFFFE, 2), 0xFFF3, "CALL pushed IP FFF3");
    tm_free(m);
}

static void test_init_sipi(void)
{
    uam_machine *m = machine(NULL, false);
    /* an application processor leaves reset waiting for a startup IPI */
    uam_machine_hart(m, 0)->arch_id = 1;   /* as an application processor reads it */
    uam_machine_reset(m, 0xFFFFFFF0u);
    CHECK(uam_machine_cpu(m, 0)->waiting && st(m)->wait_sipi, "AP: waiting for SIPI");
    EQ64(msr(m, MSR_APIC_BASE), 0xFEE00800u, "AP: no BSP flag");
    line(m, UAM_X86_IRQ_NMI, 1);
    line(m, UAM_X86_IRQ_INTR, 1);
    CHECK(!wake(m) && !take(m), "AP: NMI and INTR are not recognised");
    uam_x86_sipi(uam_machine_hart(m, 0), 0x12);
    CHECK(wake(m), "AP: the SIPI wakes it");
    CHECK(take(m), "AP: and starts it");
    CHECK(!uam_machine_cpu(m, 0)->waiting && !st(m)->wait_sipi, "AP: running");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x12000, "AP: at vector << 12");
    CHECK(x86_seg_sel(uam_machine_cpu(m, 0), X86_SEG_CS) == 0x1200 && x86_seg_base(uam_machine_cpu(m, 0), X86_SEG_CS) == 0x12000,
          "AP: CS 1200, base 12000");
    uam_x86_sipi(uam_machine_hart(m, 0), 0x34);
    CHECK(!st(m)->sipi_pending, "a running processor ignores a SIPI");
    line(m, UAM_X86_IRQ_NMI, 0);
    line(m, UAM_X86_IRQ_INTR, 0);

    /* an SMI is held while the AP waits for its startup IPI, then taken before its first
     * instruction */
    uam_machine_reset(m, 0xFFFFFFF0u);
    line(m, UAM_X86_IRQ_SMI, 1);
    CHECK(!wake(m) && !take(m), "AP: the SMI does not wake it");
    CHECK(st(m)->wait_sipi && st(m)->smi_pending && !st(m)->in_smm, "AP: still waiting, the SMI held");
    uam_x86_sipi(uam_machine_hart(m, 0), 0x12);
    CHECK(take(m) && st(m)->in_smm && uam_machine_cpu(m, 0)->pc == SMBASE + 0x8000, "AP: the SIPI, then the SMI at once");
    EQ64(rd(m, SMBASE + 0xFFD8, 8), 0, "save: RIP 0, the SIPI's start");
    EQ64(rd(m, SMBASE + 0xFFAC, 4), 0x1200, "save: CS 1200");
    line(m, UAM_X86_IRQ_SMI, 0);

    /* INIT on the BSP in protected mode: back to the reset state, waiting for a SIPI;
     * SMBASE, the APIC base and the BSP flag stay */
    uam_machine_hart(m, 0)->arch_id = 0;
    uam_machine_reset(m, CODE);
    prot32(m);
    st(m)->smbase = 0x50000;
    line(m, UAM_X86_IRQ_INIT, 1);
    line(m, UAM_X86_IRQ_INIT, 0);
    CHECK(wake(m), "INIT wakes");
    CHECK(!take(m), "INIT starts nothing");
    CHECK(uam_machine_cpu(m, 0)->waiting && st(m)->wait_sipi, "BSP after INIT: waiting for SIPI");
    EQ64(sysr(m, X86_SR_CR0), 0x60000010u, "INIT: CR0 as at reset");
    EQ64(x86_priv_mode(uam_machine_cpu(m, 0)->priv), X86_MODE_REAL, "INIT: real mode");
    EQ64(st(m)->smbase, 0x50000, "INIT keeps SMBASE");
    EQ64(msr(m, MSR_APIC_BASE), 0xFEE00900u, "INIT keeps the BSP flag");
    uam_x86_sipi(uam_machine_hart(m, 0), 0x20);
    CHECK(take(m) && uam_machine_cpu(m, 0)->pc == 0x20000, "the SIPI starts the BSP at 20000");
    tm_free(m);
}

/* ---- interrupt lines, NMI, the interrupt shadow, HLT ------------------------------- */

static void test_intr(void)
{
    plat p;
    uam_machine *m = machine(&p, false);
    PUT(m, CODE, SPIN);
    p.vector = 0x21;
    line(m, UAM_X86_IRQ_INTR, 1);
    line(m, UAM_X86_IRQ_A20M, 1);
    EQ64(uam_machine_cpu(m, 0)->isa->irq_lines(uam_machine_cpu(m, 0)), 1u << UAM_X86_IRQ_INTR | 1u << UAM_X86_IRQ_A20M, "the lines reported");
    line(m, UAM_X86_IRQ_A20M, 0);
    CHECK(!wake(m) && !take(m), "IF clear: INTR neither wakes nor is taken");
    EQ64(p.inta, 0, "no acknowledge with IF clear");
    x86_set_rflags(uam_machine_cpu(m, 0), RFLAGS_IF | 2);
    p.vector = -1;
    CHECK(wake(m), "IF set: INTR wakes");
    CHECK(!take(m) && uam_machine_cpu(m, 0)->pc == CODE, "withdrawn at the acknowledge: nothing taken");
    p.vector = 0x21;
    CHECK(take(m), "INTR taken");
    EQ64(p.inta, 2, "one acknowledge per attempt");
    EQ64(uam_machine_cpu(m, 0)->pc, handler(0x21), "through IVT entry 0x21");
    CHECK(!(flags(m) & RFLAGS_IF), "IF cleared on entry");
    EQ64(rd(m, sp(m), 2), CODE, "the return IP");
    EQ64(rd(m, sp(m) + 4, 2), RFLAGS_IF | 2, "FLAGS pushed with IF");
    line(m, UAM_X86_IRQ_INTR, 0);

    /* the IVT is where IDTR says */
    sysw(m, X86_SR_IDTR_BASE, 0x2000);
    wr(m, 0x2000 + 4 * 0x21, 4, handler(0x77));
    x86_set_rflags(uam_machine_cpu(m, 0), RFLAGS_IF | 2);
    line(m, UAM_X86_IRQ_INTR, 1);
    CHECK(take(m) && uam_machine_cpu(m, 0)->pc == handler(0x77), "the IVT at IDTR.base");
    tm_free(m);
}

static void test_nmi(bool jit)
{
    uam_machine *m = machine(NULL, jit);
    PUT(m, CODE, SPIN);
    PUT(m, handler(2), 0x46, 0xCF, SPIN);   /* inc si; iret */
    line(m, UAM_X86_IRQ_NMI, 1);
    CHECK(wake(m), "an NMI wakes with IF clear");
    CHECK(take(m) && uam_machine_cpu(m, 0)->pc == handler(2), "and is taken, vector 2");
    line(m, UAM_X86_IRQ_NMI, 1);
    CHECK(!st(m)->nmi_pending, "a line held high is one edge");
    line(m, UAM_X86_IRQ_NMI, 0);
    line(m, UAM_X86_IRQ_NMI, 1);
    CHECK(!wake(m) && !take(m), "a second NMI waits for the handler's IRET");
    uam_machine_run(m, 2);
    EQ64(uam_machine_cpu(m, 0)->pc, CODE, "IRET back");
    EQ64(gpr(m, X86_RSI), 1, "the handler ran once");
    CHECK(take(m) && uam_machine_cpu(m, 0)->pc == handler(2), "after IRET the held NMI is taken");
    tm_free(m);
}

static void test_shadow(bool jit)
{
    plat p;
    uam_machine *m = machine(&p, jit);
    /* STI: an interrupt pending all along is taken after the next instruction */
    PUT(m, CODE, 0xFB, 0x40, 0x43, SPIN);   /* sti; inc ax; inc bx */
    p.vector = 0x20;
    line(m, UAM_X86_IRQ_INTR, 1);
    run(m, CODE, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, handler(0x20), "the interrupt after STI");
    EQ64(gpr(m, X86_RAX), 1, "STI's shadow: the next instruction ran");
    EQ64(gpr(m, X86_RBX), 0, "but no further");
    EQ64(rd(m, sp(m), 2), CODE + 2, "the return IP after the shadowed instruction");
    line(m, UAM_X86_IRQ_INTR, 0);

    /* MOV SS retires with the next instruction */
    PUT(m, CODE, 0x8E, 0xD0, 0x40, 0x43, SPIN);   /* mov ss, ax; inc ax; inc bx */
    setgpr(m, X86_RAX, 0);
    setgpr(m, X86_RBX, 0);
    run(m, CODE, 1);
    EQ64(uam_machine_cpu(m, 0)->pc, CODE + 3, "MOV SS: stopped after the shadowed instruction");
    EQ64(gpr(m, X86_RAX), 1, "MOV SS: the next instruction ran with it");

    /* a run of STIs longer than a block: each opens a shadow over the next */
    uint8_t stis[70];
    memset(stis, 0xFB, sizeof(stis));
    put_bytes(m, CODE, stis, sizeof(stis));
    PUT(m, CODE + sizeof(stis), 0x40, 0x43, SPIN);   /* inc ax; inc bx */
    setgpr(m, X86_RAX, 0);
    setgpr(m, X86_RBX, 0);
    uam_machine_cpu(m, 0)->pc = CODE;
    EQ64(uam_machine_run(m, sizeof(stis) + 1), UAM_STOP_INSN_LIMIT, "a run of STIs is not an error");
    EQ64(uam_machine_cpu(m, 0)->pc, CODE + sizeof(stis) + 1, "it ran to its end and one instruction on");
    EQ64(gpr(m, X86_RAX), 1, "and no further");
    EQ64(gpr(m, X86_RBX), 0, "and no further (bx)");
    tm_free(m);
}

/* The shadow when MOV SS / POP SS end a block (protected mode re-keys the stack width),
 * and a fault in the shadowed instruction: reported at that instruction. */
static void test_shadow_cross(bool jit)
{
    uam_machine *m;
    plat p;
    /* protected mode: INTR and NMI wait for the instruction after MOV SS / POP SS */
    for (int k = 0; k < 3; k++) {
        m = machine(&p, jit);
        prot32(m);
        x86_set_rflags(uam_machine_cpu(m, 0), RFLAGS_IF | 2);
        if (k < 2)
            PUT(m, CODE, 0x8E, 0xD0, 0x40, 0x43, SPIN);         /* mov ss, ax; inc eax; inc ebx */
        else
            PUT(m, CODE, 0x17, 0x90, 0x40, 0x43, SPIN);         /* pop ss; nop; inc eax; inc ebx */
        wr(m, STACK, 4, DS32);
        setgpr(m, X86_RAX, DS32);
        setgpr(m, X86_RBX, 0);
        const char *what = k == 0 ? "INTR after MOV SS" : k == 1 ? "NMI after MOV SS" : "INTR after POP SS";
        run(m, CODE, 1);
        CHECK(uam_machine_cpu(m, 0)->pc == CODE + (k < 2 ? 2 : 1), "%s: the SS load ran (pc 0x%llx)", what,
              (unsigned long long)uam_machine_cpu(m, 0)->pc);
        CHECK(uam_machine_cpu(m, 0)->priv & X86_PRIV_SHADOW, "%s: the shadow carried to the next block", what);
        p.vector = 0x20;
        line(m, k == 1 ? UAM_X86_IRQ_NMI : UAM_X86_IRQ_INTR, 1);
        CHECK(!take(m), "%s: not taken before the next instruction", what);
        run(m, uam_machine_cpu(m, 0)->pc, 10);
        const unsigned vec = k == 1 ? 2 : 0x20;
        CHECK(uam_machine_cpu(m, 0)->pc == handler(vec), "%s: then taken (pc 0x%llx)", what, (unsigned long long)uam_machine_cpu(m, 0)->pc);
        const uint32_t after = k < 2 ? CODE + 3 : CODE + 2;
        CHECK(rd(m, sp(m), 4) == after, "%s: EIP 0x%x, after the shadowed instruction", what,
              (unsigned)rd(m, sp(m), 4));
        EQ64(gpr(m, X86_RBX), 0, "no further");
        CHECK(!(uam_machine_cpu(m, 0)->priv & X86_PRIV_SHADOW), "%s: the shadow is over", what);
        tm_free(m);
    }
    /* a fault in the shadowed instruction: its own address, the one before it done */
    static const struct { bool prot; uint8_t b[3]; unsigned len; uint32_t ip; int32_t dsp; const char *what; } f[] = {
        { false, { 0xFB, 0x0F, 0x0B }, 3, CODE + 1, -6, "real mode, sti; ud2" },
        { false, { 0x17, 0x0F, 0x0B }, 3, CODE + 1, 2 - 6, "real mode, pop ss; ud2 (popped once)" },
        { true,  { 0xFB, 0x0F, 0x0B }, 3, CODE + 1, -12, "protected mode, sti; ud2" },
        { true,  { 0x8E, 0xD0, 0x0F }, 3, CODE + 2, -12, "protected mode, mov ss, ax; ud2" },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(f); i++) {
        m = machine(NULL, jit);
        if (f[i].prot)
            prot32(m);
        put_bytes(m, CODE, f[i].b, f[i].len);
        if (f[i].len == 3 && f[i].b[0] == 0x8E)
            PUT(m, CODE + 3, 0x0B);
        wr(m, STACK, 4, f[i].prot ? DS32 : 0);
        setgpr(m, X86_RAX, DS32);
        run(m, CODE, 10);
        CHECK(uam_machine_cpu(m, 0)->pc == handler(6), "%s: #UD (pc 0x%llx)", f[i].what, (unsigned long long)uam_machine_cpu(m, 0)->pc);
        EQ64(sp(m), (uint64_t)(STACK + f[i].dsp), f[i].what);
        CHECK(rd(m, sp(m), f[i].prot ? 4 : 2) == f[i].ip, "%s: return IP 0x%x want 0x%x", f[i].what,
              (unsigned)rd(m, sp(m), f[i].prot ? 4 : 2), (unsigned)f[i].ip);
        CHECK(!(uam_machine_cpu(m, 0)->priv & X86_PRIV_SHADOW), "%s: no shadow left", f[i].what);
        tm_free(m);
    }
}

/* STI as the last instruction of a page whose next page is not present, an interrupt
 * pending: the fetch of the shadowed instruction faults, and the #PF comes before the
 * interrupt the shadow holds off (an exception is no instruction boundary). */
static void test_shadow_fetch_fault(bool jit)
{
    plat p;
    uam_machine *m = machine(&p, jit);
    prot32(m);
    paging32(m);
    PUT(m, CODE, 0xE9);                                   /* jmp 0x2FFFFE */
    wr(m, CODE + 1, 4, 0x2FFFFEu - (CODE + 5));
    PUT(m, 0x2FFFFEu, 0x40, 0xFB);                        /* inc eax; sti | not present */
    setgpr(m, X86_RAX, 0);
    p.vector = 0x20;
    line(m, UAM_X86_IRQ_INTR, 1);
    run(m, CODE, 10);
    const char *what = jit ? "jit: sti; fetch fault" : "interp: sti; fetch fault";
    CHECK(uam_machine_cpu(m, 0)->pc == handler(14), "%s: #PF first (pc 0x%llx)", what,
          (unsigned long long)uam_machine_cpu(m, 0)->pc);
    EQ64(sysr(m, X86_SR_CR2), 0x300000u, what);
    EQ64(rd(m, sp(m) + 4, 4), 0x300000u, what);           /* the error code, then EIP */
    EQ64(gpr(m, X86_RAX), 1, what);
    CHECK(!(uam_machine_cpu(m, 0)->priv & X86_PRIV_SHADOW), "%s: no shadow left", what);
    tm_free(m);
}

/* ---- packed BCD: FBLD, FBSTP --------------------------------------------------- */

/* An 18-digit packed BCD integer: bytes 0..8 two digits each (the low nibble the less
 * significant), byte 9's bit 7 the sign. */
static void bcd(uint8_t b[10], uint64_t mag, bool neg)
{
    for (unsigned i = 0; i < 9; i++, mag /= 100)
        b[i] = (uint8_t)((mag % 10) | (mag / 10 % 10) << 4);
    b[9] = neg ? 0x80 : 0;
}

static void test_bcd(bool jit)
{
    const char *be = jit ? "jit" : "interp";
    /* FBLD: the integer, exactly; FBSTP of it gives the same ten bytes, nothing raised */
    static const struct { uint64_t mag; bool neg; } ld[] = {
        { 123456789012345678ull, false }, { 987654321, true }, { 999999999999999999ull, false },
        { 0, false }, { 0, true },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(ld); i++) {
        uam_machine *m = machine(NULL, jit);
        uint8_t b[10], out[10];
        bcd(b, ld[i].mag, ld[i].neg);
        put_bytes(m, 0x8000, b, 10);
        PUT(m, CODE, 0xDB, 0xE3,                 /* fninit */
                     0xDF, 0x26, 0x00, 0x80,     /* fbld [0x8000] */
                     0xDF, 0x3E, 0x20, 0x80,     /* fistp qword [0x8020] */
                     0xDF, 0x26, 0x00, 0x80,     /* fbld [0x8000] */
                     0xDD, 0x16, 0x40, 0x80,     /* fst qword [0x8040] */
                     0xDF, 0x36, 0x10, 0x80,     /* fbstp [0x8010] */
                     0xDD, 0x3E, 0x30, 0x80,     /* fnstsw [0x8030] */
                     SPIN);
        run(m, CODE, 7);
        char what[96];
        snprintf(what, sizeof(what), "%s: fbld %s%llu", be, ld[i].neg ? "-" : "", (unsigned long long)ld[i].mag);
        CHECK(uam_machine_cpu(m, 0)->pc == CODE + 26, "%s: ran to the end (pc 0x%llx)", what,
              (unsigned long long)uam_machine_cpu(m, 0)->pc);
        EQ64(rd(m, 0x8020, 8), ld[i].neg ? (uint64_t)-(int64_t)ld[i].mag : ld[i].mag, what);
        if (!ld[i].mag)
            EQ64(rd(m, 0x8040, 8), ld[i].neg ? 0x8000000000000000ull : 0, what);   /* the zero's sign */
        for (unsigned k = 0; k < 10; k++)
            out[k] = (uint8_t)rd(m, 0x8010 + k, 1);
        CHECK(!memcmp(out, b, 10), "%s: fbstp gives the bytes back", what);
        EQ64(rd(m, 0x8030, 2) & ~0x0220u, 0, what);   /* nothing raised (but FST's PE, C1), the stack empty */
        tm_free(m);
    }
    /* FBSTP rounds in FCW.RC (round to nearest here) and raises PE (C1 when rounded up); a
     * NaN, an infinity or a value of more than 18 digits is invalid: IE, the indefinite */
    static const struct { uint64_t d; uint64_t mag; bool neg, indef; uint16_t fsw; } stp[] = {
        { 0x4004000000000000ull, 2, false, false, 0x0020 },              /* 2.5 */
        { 0x400C000000000000ull, 4, false, false, 0x0220 },              /* 3.5 */
        { 0xC01C000000000000ull, 7, true, false, 0x0000 },               /* -7 */
        { 0x43ABC16D674EC7FFull, 999999999999999872ull, false, false, 0 },
        { 0x43ABC16D674EC800ull, 0, false, true, 0x0001 },               /* 1e18 */
        { 0x7FF8000000000000ull, 0, false, true, 0x0001 },               /* a NaN */
        { 0xFFF0000000000000ull, 0, false, true, 0x0001 },               /* -infinity */
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(stp); i++) {
        uam_machine *m = machine(NULL, jit);
        uint8_t want[10] = { 0, 0, 0, 0, 0, 0, 0, 0xC0, 0xFF, 0xFF }, out[10];
        if (!stp[i].indef)
            bcd(want, stp[i].mag, stp[i].neg);
        wr(m, 0x8040, 8, stp[i].d);
        PUT(m, CODE, 0xDB, 0xE3,                 /* fninit */
                     0xDD, 0x06, 0x40, 0x80,     /* fld qword [0x8040] */
                     0xDF, 0x36, 0x10, 0x80,     /* fbstp [0x8010] */
                     0xDD, 0x3E, 0x30, 0x80,     /* fnstsw [0x8030] */
                     SPIN);
        run(m, CODE, 4);
        char what[96];
        snprintf(what, sizeof(what), "%s: fbstp of 0x%016llx", be, (unsigned long long)stp[i].d);
        CHECK(uam_machine_cpu(m, 0)->pc == CODE + 14, "%s: ran to the end (pc 0x%llx)", what,
              (unsigned long long)uam_machine_cpu(m, 0)->pc);
        for (unsigned k = 0; k < 10; k++)
            out[k] = (uint8_t)rd(m, 0x8010 + k, 1);
        CHECK(!memcmp(out, want, 10), "%s: the bytes stored", what);
        EQ64(rd(m, 0x8030, 2), stp[i].fsw, what);   /* popped: TOP 0 */
        tm_free(m);
    }
    /* FBSTP of an empty ST(0): stack underflow, the indefinite stored */
    uam_machine *m = machine(NULL, jit);
    PUT(m, CODE, 0xDB, 0xE3, 0xDF, 0x36, 0x10, 0x80, 0xDD, 0x3E, 0x30, 0x80, SPIN);
    run(m, CODE, 3);
    EQ64(rd(m, 0x8010, 8), 0xC000000000000000ull, "fbstp of an empty register: the indefinite");
    EQ64(rd(m, 0x8018, 2), 0xFFFF, "fbstp of an empty register: the indefinite (sign, top)");
    EQ64(rd(m, 0x8030, 2) & 0x41, 0x41, "fbstp of an empty register: IE and SF");
    tm_free(m);
}

/* LDMXCSR and FXRSTOR with a reserved MXCSR bit (31:16) set: #GP(0), MXCSR unchanged. */
static void test_mxcsr_reserved(bool jit)
{
    const char *be = jit ? "jit" : "interp";
    static const uint32_t v[] = { 0x1FC0, 0x00011F80, 0x80001F80, 0xFFFF0000 };
    for (unsigned fx = 0; fx < 2; fx++)
        for (size_t i = 0; i < UAM_ARRAY_LEN(v); i++) {
            uam_machine *m = machine(NULL, jit);
            sysw(m, X86_SR_CR4, CR4_OSFXSR);
            wr(m, 0x8000, 4, v[i]);
            wr(m, 0x8218, 4, v[i]);          /* FXRSTOR's image at 0x8200: MXCSR at +24 */
            if (fx)
                PUT(m, CODE, 0x0F, 0xAE, 0x0E, 0x00, 0x82,     /* fxrstor [0x8200] */
                             0x0F, 0xAE, 0x1E, 0x04, 0x80, SPIN); /* stmxcsr [0x8004] */
            else
                PUT(m, CODE, 0x0F, 0xAE, 0x16, 0x00, 0x80,     /* ldmxcsr [0x8000] */
                             0x0F, 0xAE, 0x1E, 0x04, 0x80, SPIN); /* stmxcsr [0x8004] */
            run(m, CODE, 3);
            char what[96];
            snprintf(what, sizeof(what), "%s: %s 0x%x", be, fx ? "fxrstor" : "ldmxcsr", (unsigned)v[i]);
            if (!(v[i] >> 16)) {
                CHECK(uam_machine_cpu(m, 0)->pc == CODE + 10, "%s: runs (pc 0x%llx)", what,
                      (unsigned long long)uam_machine_cpu(m, 0)->pc);
                EQ64(rd(m, 0x8004, 4), v[i], what);
            } else {
                CHECK(uam_machine_cpu(m, 0)->pc == handler(13), "%s: #GP (pc 0x%llx)", what,
                      (unsigned long long)uam_machine_cpu(m, 0)->pc);
                EQ64(rd(m, sp(m), 2), CODE, what);                  /* at the instruction */
                EQ64(uam_cpu_reg_read(uam_machine_cpu(m, 0), X86_OFF_MXCSR, 32), 0x1F80, what);
            }
            tm_free(m);
        }
}

/* ---- x86_64-ref: the APIC's window across a reset ------------------------------- */

/* x86_64-ref with `cpus` processors, sealed, the JIT if asked for. */
static uam_machine *ref_board(unsigned cpus, bool jit)
{
    char n[4];
    snprintf(n, sizeof(n), "%u", cpus);
    const uam_board_option opt[] = { { "cpus", n } };
    uam_board_config cfg = { .options = opt, .n_options = 1 };
    uam_world *w = uam_world_new();
    uam_machine *m = w && uam_board_x86_64_ref.build(w, &cfg) == UAM_OK ? uam_world_machine(w, 0) : NULL;
    CHECK(m, "build x86_64-ref");
    if (!m) {
        uam_world_free(w);
        exit(1);
    }
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    return tm_sealed(m);
}

/* Where the local APIC's register page decodes: its region's name at addr, or "". */
static const char *at(uam_machine *m, uint64_t addr)
{
    const uam_region *r = uam_space_find(uam_machine_space(m), addr);
    return r ? uam_region_info_of(r).name : "";
}

/* The guest moves its APIC (IA32_APIC_BASE = 0xFEA00800) or disables it (0xFEE00000);
 * after a reset of the machine IA32_APIC_BASE is the reset value and the register page is
 * back at 0xFEE00000, enabled. */
static void test_ref_apic_reset(bool jit)
{
    static const struct { unsigned cpus; uint32_t eax; const char *what; } c[] = {
        { 1, 0xFEA00800u, "relocated" }, { 1, 0xFEE00000u, "disabled" }, { 2, 0xFEA00800u, "relocated, 2 cpus" },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(c); i++) {
        uam_machine *m = ref_board(c[i].cpus, jit);
        char what[96];
        snprintf(what, sizeof(what), "%s: %s", jit ? "jit" : "interp", c[i].what);
        const uint8_t code[] = { 0x66, 0xB9, 0x1B, 0x00, 0x00, 0x00,     /* mov ecx, IA32_APIC_BASE */
                                 0x66, 0xB8, (uint8_t)c[i].eax, (uint8_t)(c[i].eax >> 8),
                                 (uint8_t)(c[i].eax >> 16), (uint8_t)(c[i].eax >> 24),
                                 0x66, 0x31, 0xD2, 0x0F, 0x30, SPIN };    /* xor edx, edx; wrmsr */
        put_bytes(m, 0x1000, code, sizeof(code));
        uam_machine_reset(m, 0x1000);
        CHECK(!strcmp(at(m, 0xFEE00030), "lapic"), "%s: the APIC at 0xFEE00000 first", what);
        uam_machine_run(m, 5);
        EQ64(msr(m, MSR_APIC_BASE) & ~0x100ull, c[i].eax, what);
        if (c[i].eax == 0xFEA00800u)
            CHECK(!strcmp(at(m, 0xFEA00030), "lapic"), "%s: moved", what);
        CHECK(c[i].cpus > 1 || strcmp(at(m, 0xFEE00030), "lapic"), "%s: gone from 0xFEE00000", what);
        uam_machine_reset(m, 0x1000);
        EQ64(msr(m, MSR_APIC_BASE), 0xFEE00900u, what);
        CHECK(!strcmp(at(m, 0xFEE00030), "lapic"), "%s: after the reset at 0xFEE00000 again (\"%s\")", what,
              at(m, 0xFEE00030));
        CHECK(strcmp(at(m, 0xFEA00030), "lapic"), "%s: and not at 0xFEA00000", what);
        tm_free(m);
    }
}

/* In x2APIC mode a processor's accesses to the xAPIC window do not reach its APIC: they
 * go where an access nothing decodes goes (x86_64-ref: the master abort, all ones), with
 * one processor (the board disables the window) and with several (one window for all). */
static void test_ref_x2apic_window(bool jit)
{
    for (unsigned cpus = 1; cpus <= 2; cpus++) {
        uam_machine *m = ref_board(cpus, jit);
        char what[96];
        snprintf(what, sizeof(what), "%s: %u cpus", jit ? "jit" : "interp", cpus);
        PUT(m, 0x1000, 0xA1, 0x30, 0x00, 0xE0, 0xFE,       /* mov eax, [0xFEE00030] (version) */
                       0xA3, 0x04, 0x80, 0x00, 0x00,       /* mov [0x8004], eax */
                       0xB9, 0x1B, 0x00, 0x00, 0x00,       /* mov ecx, IA32_APIC_BASE */
                       0xB8, 0x00, 0x0C, 0xE0, 0xFE,       /* mov eax, 0xFEE00C00: EN, EXTD */
                       0x31, 0xD2, 0x0F, 0x30,             /* xor edx, edx; wrmsr */
                       0xA1, 0x30, 0x00, 0xE0, 0xFE,       /* mov eax, [0xFEE00030] */
                       0xA3, 0x00, 0x80, 0x00, 0x00,       /* mov [0x8000], eax */
                       0xB8, 0x55, 0x00, 0x00, 0x00,       /* mov eax, 0x55 */
                       0xA3, 0x80, 0x00, 0xE0, 0xFE,       /* mov [0xFEE00080], eax (TPR) */
                       0xB9, 0x08, 0x08, 0x00, 0x00,       /* mov ecx, 0x808 (x2APIC TPR) */
                       0x0F, 0x32,                         /* rdmsr */
                       0xA3, 0x08, 0x80, 0x00, 0x00,       /* mov [0x8008], eax */
                       SPIN);
        uam_machine_reset(m, 0x1000);
        prot32(m);
        uam_machine_run(m, 13);
        CHECK(uam_machine_cpu(m, 0)->pc == 0x1038, "%s: ran to the end (pc 0x%llx)", what,
              (unsigned long long)uam_machine_cpu(m, 0)->pc);
        CHECK((rd(m, 0x8004, 4) & 0xFF) != 0xFF, "%s: xAPIC mode: the window reads the version (0x%x)", what,
              (unsigned)rd(m, 0x8004, 4));
        EQ64(rd(m, 0x8000, 4), 0xFFFFFFFFu, what);          /* x2APIC: not the APIC */
        EQ64(rd(m, 0x8008, 4), 0, what);                    /* the window's write did not reach TPR */
        tm_free(m);
    }
}

static unsigned hook_hits;
static uint64_t hook_ax;
static uam_hook_action count_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx; (void)pc;
    hook_hits++;
    hook_ax = x86_gpr(cpu, X86_RAX);
    return UAM_HOOK_CONTINUE;
}

/* A pc hook on the instruction in a shadow (after STI, MOV SS): the block ends before it
 * and carries the shadow, so the hook fires there and the interrupt still waits for it. */
static void test_shadow_hook(bool jit)
{
    plat p;
    uam_machine *m = machine(&p, jit);
    PUT(m, CODE, 0xFB, 0x40, 0x43, SPIN);   /* sti; inc ax; inc bx */
    p.vector = 0x20;
    hook_hits = 0;
    CHECK(uam_machine_add_pc_hook(m, CODE + 1, count_hook, NULL) == UAM_OK, "add");
    line(m, UAM_X86_IRQ_INTR, 1);
    run(m, CODE, 10);
    EQ64(hook_hits, 1, "sti: the hook on the shadowed instruction fired");
    EQ64(hook_ax, 0, "before it ran");
    EQ64(uam_machine_cpu(m, 0)->pc, handler(0x20), "sti: the interrupt still came after it");
    EQ64(gpr(m, X86_RAX), 1, "sti: the shadowed instruction ran");
    EQ64(gpr(m, X86_RBX), 0, "but no further");
    EQ64(rd(m, sp(m), 2), CODE + 2, "the return IP after the shadowed instruction");
    line(m, UAM_X86_IRQ_INTR, 0);
    tm_free(m);

    m = machine(&p, jit);
    PUT(m, CODE, 0x8E, 0xD0, 0x40, 0x43, SPIN);   /* mov ss, ax; inc ax; inc bx */
    hook_hits = 0;
    CHECK(uam_machine_add_pc_hook(m, CODE + 2, count_hook, NULL) == UAM_OK, "add");
    run(m, CODE, 3);
    EQ64(hook_hits, 1, "mov ss: the hook fired");
    EQ64(gpr(m, X86_RAX), 1, "mov ss: the shadowed instruction ran");
    EQ64(gpr(m, X86_RBX), 1, "and the next");
    CHECK(!(uam_machine_cpu(m, 0)->priv & X86_PRIV_SHADOW), "no shadow left");
    tm_free(m);

    /* the same carry without a hook: MOV SS after STI in a block's last slot (it writes a
     * register, so the shadow must not be carried by a write that may fault) */
    m = machine(&p, jit);
    uint8_t nops[30];
    memset(nops, 0x90, sizeof(nops));
    put_bytes(m, CODE, nops, sizeof(nops));
    PUT(m, CODE + 30, 0xFB, 0x8E, 0xD0, 0x40, 0x43, SPIN);   /* sti; mov ss, ax; inc ax; inc bx */
    setgpr(m, X86_RAX, 0);
    uam_machine_cpu(m, 0)->pc = CODE;
    EQ64(uam_machine_run(m, 34), UAM_STOP_INSN_LIMIT, "mov ss in the last slot after sti");
    EQ64(gpr(m, X86_RAX), 1, "the instruction after it ran");
    EQ64(gpr(m, X86_RBX), 1, "and the next");
    tm_free(m);
}

static void test_hlt(bool jit)
{
    plat p;
    uam_machine *m = machine(&p, jit);
    PUT(m, CODE, 0xF4, 0x40, SPIN);   /* hlt; inc ax */
    run(m, CODE, 10);
    CHECK(uam_machine_cpu(m, 0)->waiting, "HLT waits");
    EQ64(uam_machine_cpu(m, 0)->pc, CODE + 1, "after the HLT");
    p.vector = 0x22;
    line(m, UAM_X86_IRQ_INTR, 1);
    CHECK(!wake(m), "INTR with IF clear does not wake it");
    line(m, UAM_X86_IRQ_NMI, 1);
    CHECK(wake(m), "an NMI does");
    uam_machine_run(m, 1);
    CHECK(!uam_machine_cpu(m, 0)->waiting, "no longer waiting");
    EQ64(uam_machine_cpu(m, 0)->pc, handler(2), "the NMI handler");
    EQ64(rd(m, sp(m), 2), CODE + 1, "returning after the HLT");
    EQ64(gpr(m, X86_RAX), 0, "nothing after the HLT ran");

    setgpr(m, X86_RSP, STACK);
    x86_set_rflags(uam_machine_cpu(m, 0), RFLAGS_IF | 2);
    st(m)->nmi_blocked = false;
    line(m, UAM_X86_IRQ_INTR, 0);
    run(m, CODE, 10);
    CHECK(uam_machine_cpu(m, 0)->waiting && uam_machine_cpu(m, 0)->pc == CODE + 1, "HLT with IF set");
    line(m, UAM_X86_IRQ_INTR, 1);
    CHECK(wake(m), "INTR wakes it");
    uam_machine_run(m, 1);
    EQ64(uam_machine_cpu(m, 0)->pc, handler(0x22), "IF set: INTR ends the HLT");
    EQ64(rd(m, sp(m), 2), CODE + 1, "returning after the HLT");
    tm_free(m);
}

/* One linear address reached under two CS bases: a relative jump there wraps IP at 64 KiB
 * under one base and not under the other, so the code translated under the first must not
 * run under the second. */
static void test_cs_base_key(bool jit)
{
    uam_machine *m = machine(NULL, jit);
    PUT(m, CODE, 0xEA, 0xF0, 0xFF, 0x00, 0x10);      /* jmp far 1000:FFF0 (linear 1FFF0) */
    PUT(m, 0x1FFF0, 0xEB, 0x20);                     /* jmp short +0x20 */
    /* 1000:FFF0: IP FFF2 + 20 wraps to 0012, linear 10012 */
    PUT(m, 0x10012, 0x43, 0xEA, 0x00, 0x00, 0xFF, 0x1F);   /* inc bx; jmp far 1FFF:0000 */
    /* 1FFF:0000 is linear 1FFF0 again: IP 0002 + 20 = 0022, linear 20012 */
    PUT(m, 0x20012, 0x41, SPIN);                     /* inc cx; jmp $ */
    run(m, CODE, 50);
    EQ64(gpr(m, X86_RBX), 1, "1000:FFF0 jumped to 1000:0012 once");
    EQ64(gpr(m, X86_RCX), 1, "1FFF:0000 jumped to 1FFF:0022");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x20013, "spinning at 1FFF:0023");
    tm_free(m);
}

/* ---- exceptions ------------------------------------------------------------------ */

static void test_real_exceptions(bool jit)
{
    uam_machine *m = machine(NULL, jit);
    PUT(m, CODE, 0xF6, 0xF3);   /* div bl */
    x86_set_rflags(uam_machine_cpu(m, 0), RFLAGS_IF | 2);
    run(m, CODE, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, handler(0), "#DE through IVT entry 0");
    EQ64(sp(m), STACK - 6, "IP, CS, FLAGS: no error code in real mode");
    EQ64(rd(m, sp(m), 2), CODE, "the faulting instruction's IP");
    EQ64(rd(m, sp(m) + 2, 2), 0, "CS");
    EQ64(rd(m, sp(m) + 4, 2), RFLAGS_IF | 2, "FLAGS");
    CHECK(!(flags(m) & RFLAGS_IF), "IF cleared");

    /* #GP from RDMSR of a missing MSR under the #GP policy: still no error code */
    uam_x86_set_msr_policy(uam_machine_hart(m, 0), UAM_X86_MSR_GP, false);
    PUT(m, CODE, 0x0F, 0x32);
    setgpr(m, X86_RCX, 0x1234);
    setgpr(m, X86_RSP, STACK);
    run(m, CODE, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, handler(13), "#GP: missing MSR");
    EQ64(sp(m), STACK - 6, "#GP in real mode pushes no error code");
    EQ64(rd(m, sp(m), 2), CODE, "at the RDMSR");

    /* RSM outside SMM */
    PUT(m, CODE, 0x0F, 0xAA);
    run(m, CODE, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, handler(6), "RSM outside SMM is #UD");

    /* triple fault: nothing in the IVT is reachable */
    sysw(m, X86_SR_IDTR_LIMIT, 0);
    PUT(m, CODE, 0x0F, 0x0B);   /* ud2 */
    run(m, CODE, 10);
    CHECK(st(m)->shutdown && uam_machine_cpu(m, 0)->waiting, "triple fault: shut down");
    EQ64(uam_machine_cpu(m, 0)->pc, CODE, "shut down at the faulting instruction");
    /* NMI, SMI, INIT and RESET end the shutdown state (SDM vol. 3, interrupt 8); INTR does not */
    st(m)->irq_lines |= 1u << UAM_X86_IRQ_INTR;
    x86_set_rflags(uam_machine_cpu(m, 0), RFLAGS_IF | 2);
    CHECK(!wake(m), "INTR does not wake a shut-down hart");
    st(m)->irq_lines &= ~(1u << UAM_X86_IRQ_INTR);
    line(m, UAM_X86_IRQ_NMI, 1);
    CHECK(wake(m) && take(m), "an NMI does");
    CHECK(st(m)->shutdown && st(m)->nmi_blocked, "its delivery (no IVT) shuts the hart down again");
    line(m, UAM_X86_IRQ_NMI, 0);
    line(m, UAM_X86_IRQ_NMI, 1);
    CHECK(!wake(m), "a second NMI: blocked by the first");
    PUT(m, SMBASE + 0x8000, 0x0F, 0xAA);   /* rsm */
    line(m, UAM_X86_IRQ_SMI, 1);
    CHECK(wake(m) && take(m), "an SMI does");
    CHECK(!st(m)->shutdown && st(m)->in_smm && uam_machine_cpu(m, 0)->pc == SMBASE + 0x8000, "in SMM, out of shutdown");
    EQ64(rd(m, SMBASE + 0xFFD8, 8), CODE, "save: RIP at the instruction that shut the hart down");
    EQ64(rd(m, SMBASE + 0xFF02, 2), 0, "save: no auto-HALT");
    uam_machine_run(m, 2);
    CHECK(st(m)->shutdown && !st(m)->in_smm && uam_machine_cpu(m, 0)->pc == CODE, "RSM resumes there: the UD2 shuts it down again");
    line(m, UAM_X86_IRQ_INIT, 1);
    CHECK(wake(m), "INIT does");
    tm_free(m);
}

static void test_prot_exceptions(bool jit)
{
    uam_machine *m = machine(NULL, jit);
    prot32(m);
    x86_set_rflags(uam_machine_cpu(m, 0), RFLAGS_IF | 2);
    PUT(m, CODE, 0x0F, 0x0B);   /* ud2 */
    run(m, CODE, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, handler(6), "#UD");
    EQ64(sp(m), STACK - 12, "EIP, CS, EFLAGS");
    EQ64(rd(m, sp(m), 4), CODE, "EIP: the UD2");
    EQ64(rd(m, sp(m) + 4, 4), CS32, "CS");
    EQ64(rd(m, sp(m) + 8, 4), RFLAGS_IF | 2, "EFLAGS");
    CHECK(!(flags(m) & RFLAGS_IF), "an interrupt gate clears IF");
    gate32(m, 6, CS32, handler(6), 0xF, true);
    x86_set_rflags(uam_machine_cpu(m, 0), RFLAGS_IF | 2);
    setgpr(m, X86_RSP, STACK);
    run(m, CODE, 10);
    CHECK(uam_machine_cpu(m, 0)->pc == handler(6) && (flags(m) & RFLAGS_IF), "a trap gate keeps IF");

    struct { const char *what; uint8_t b0, b1; unsigned vec; uint32_t err; } cases[] = {
        { "INT 40h beyond the IDT limit: #GP(IDT 40h)", 0xCD, 0x40, 13, 0x40 * 8 + 2 },
        { "INT 30h through a not-present gate: #NP(IDT 30h)", 0xCD, 0x30, 11, 0x30 * 8 + 2 },
        { "a gate's CS beyond the GDT: #GP(sel)", 0xCD, 0x31, 13, 0x40 },
        { "#UD through a not-present gate: #NP, not #DF", 0x0F, 0x0B, 11, 6 * 8 + 2 },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(cases); i++) {
        for (unsigned v = 0; v < 256; v++)
            gate32(m, v, CS32, handler(v), 0xE, true);
        sysw(m, X86_SR_IDTR_LIMIT, i == 0 ? 0x40 * 8 - 1 : 256 * 8 - 1);
        gate32(m, 0x30, CS32, handler(0x30), 0xE, false);
        gate32(m, 6, CS32, handler(6), 0xE, false);
        gate32(m, 0x31, 0x40, handler(0x31), 0xE, true);
        PUT(m, CODE, cases[i].b0, cases[i].b1);
        setgpr(m, X86_RSP, STACK);
        run(m, CODE, 10);
        CHECK(uam_machine_cpu(m, 0)->pc == handler(cases[i].vec), "%s: vector (pc 0x%llx)", cases[i].what,
              (unsigned long long)uam_machine_cpu(m, 0)->pc);
        CHECK(sp(m) == STACK - 16 && rd(m, sp(m), 4) == cases[i].err, "%s: error code 0x%x",
              cases[i].what, (unsigned)rd(m, sp(m), 4));
        EQ64(rd(m, sp(m) + 4, 4), CODE, cases[i].what);
    }
    sysw(m, X86_SR_IDTR_LIMIT, 256 * 8 - 1);
    gate32(m, 6, CS32, handler(6), 0xE, true);

    /* the double-fault rules */
    gate32(m, 11, CS32, handler(11), 0xE, false);
    PUT(m, CODE, 0xCD, 0x30);
    setgpr(m, X86_RSP, STACK);
    run(m, CODE, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, handler(8), "#NP while delivering #NP: #DF");
    CHECK(sp(m) == STACK - 16 && rd(m, sp(m), 4) == 0, "#DF error code 0");
    EQ64(rd(m, sp(m) + 4, 4), CODE, "#DF at the INT");
    gate32(m, 11, CS32, handler(11), 0xE, true);

    paging32(m);
    gate32(m, 14, 0x40, handler(14), 0xE, true);
    PUT(m, CODE, 0x89, 0x05, 0x23, 0x01, 0x30, 0x00);   /* mov [0x300123], eax */
    setgpr(m, X86_RSP, STACK);
    run(m, CODE, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, handler(8), "#GP while delivering #PF: #DF");
    gate32(m, 14, CS32, handler(14), 0xE, true);

    /* #PF: error code and CR2 */
    struct { const char *what; uint8_t op; uint32_t addr, err; bool wp; } pf[] = {
        { "store to a not-present page", 0x89, 0x300123, PFEC_W, true },
        { "load from a not-present page", 0x8B, 0x300FFC, 0, true },
        { "store to a read-only page, CR0.WP", 0x89, 0x301040, PFEC_P | PFEC_W, true },
        { "load from a read-only page", 0x8B, 0x301040, ~0u, true },
        { "store to a read-only page, no CR0.WP", 0x89, 0x301044, ~0u, false },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(pf); i++) {
        uint32_t a = pf[i].addr;
        uint64_t cr0 = sysr(m, X86_SR_CR0);
        sysw(m, X86_SR_CR0, pf[i].wp ? cr0 | CR0_WP : cr0 & ~(uint64_t)CR0_WP);
        PUT(m, PUT(m, CODE, pf[i].op, 0x05, a & 0xFF, a >> 8 & 0xFF, a >> 16 & 0xFF, a >> 24), SPIN);
        sysw(m, X86_SR_CR2, 0);
        setgpr(m, X86_RSP, STACK);
        run(m, CODE, 10);
        if (pf[i].err == ~0u) {
            CHECK(uam_machine_cpu(m, 0)->pc == CODE + 6, "%s: no fault (pc 0x%llx)", pf[i].what, (unsigned long long)uam_machine_cpu(m, 0)->pc);
            continue;
        }
        CHECK(uam_machine_cpu(m, 0)->pc == handler(14), "%s: #PF (pc 0x%llx)", pf[i].what, (unsigned long long)uam_machine_cpu(m, 0)->pc);
        CHECK(rd(m, sp(m), 4) == pf[i].err, "%s: error code 0x%x", pf[i].what, (unsigned)rd(m, sp(m), 4));
        EQ64(rd(m, sp(m) + 4, 4), CODE, pf[i].what);
        EQ64(sysr(m, X86_SR_CR2), a, "CR2: the faulting linear address");
    }

    /* triple fault in protected mode */
    gate32(m, 0x30, CS32, handler(0x30), 0xE, false);
    gate32(m, 11, CS32, handler(11), 0xE, false);
    gate32(m, 8, CS32, handler(8), 0xE, false);
    PUT(m, CODE, 0xCD, 0x30);
    run(m, CODE, 10);
    CHECK(st(m)->shutdown, "#NP, #NP, then #DF undeliverable: shut down");
    tm_free(m);
}

static void test_long_exceptions(bool jit)
{
    uam_machine *m = machine(NULL, jit);
    long64(m);
    /* a 64-bit frame: aligned to 16, SS:RSP always */
    PUT(m, CODE, 0x0F, 0x0B);
    setgpr(m, X86_RSP, STACK - 8);
    run(m, CODE, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, handler(6), "#UD in 64-bit mode");
    EQ64(sp(m), STACK - 16 - 40, "the frame aligned to 16");
    EQ64(rd(m, sp(m), 8), CODE, "RIP");
    EQ64(rd(m, sp(m) + 8, 8), CS64, "CS");
    EQ64(rd(m, sp(m) + 24, 8), STACK - 8, "RSP");
    EQ64(rd(m, sp(m) + 32, 8), DS32, "SS");

    /* #PF: not present at 1 GiB; an instruction fetch from a no-execute page */
    PUT(m, CODE, 0x8B, 0x04, 0x25, 0x56, 0x04, 0x00, 0x40);   /* mov eax, [0x40000456] */
    setgpr(m, X86_RSP, STACK);
    run(m, CODE, 10);
    CHECK(uam_machine_cpu(m, 0)->pc == handler(14) && rd(m, sp(m), 8) == 0, "#PF not present, a supervisor read: 0");
    EQ64(sysr(m, X86_SR_CR2), 0x40000456, "CR2");
    EQ64(rd(m, sp(m) + 8, 8), CODE, "at the load");
    PUT(m, CODE, 0xFF, 0xE0);                                 /* jmp rax */
    setgpr(m, X86_RAX, 0x200000);
    setgpr(m, X86_RSP, STACK);
    run(m, CODE, 10);
    CHECK(uam_machine_cpu(m, 0)->pc == handler(14) && rd(m, sp(m), 8) == (PFEC_P | PFEC_I), "#PF fetch from NX: P|I (0x%x)",
          (unsigned)rd(m, sp(m), 8));
    EQ64(sysr(m, X86_SR_CR2), 0x200000, "CR2 the fetch address");
    EQ64(rd(m, sp(m) + 8, 8), 0x200000, "RIP the fetch address");

    /* IST: the NMI on its own stack */
    gate64(m, 2, handler(2), 0, 1);
    PUT(m, CODE, SPIN);
    uam_machine_cpu(m, 0)->pc = CODE;
    setgpr(m, X86_RSP, STACK);
    line(m, UAM_X86_IRQ_NMI, 1);
    CHECK(take(m) && uam_machine_cpu(m, 0)->pc == handler(2), "NMI");
    EQ64(sp(m), ISTACK - 40, "on the IST1 stack");
    EQ64(rd(m, sp(m) + 24, 8), STACK, "the old RSP");
    tm_free(m);

    /* from ring 3: the stack switch to RSP0, the gate DPL, user/supervisor pages, HLT */
    struct { const char *what; uint8_t b[2]; unsigned dpl, vec; uint32_t err; } u[] = {
        { "INT 21h, DPL 0 gate", { 0xCD, 0x21 }, 0, 13, 0x21 * 8 + 2 },
        { "INT 21h, DPL 3 gate", { 0xCD, 0x21 }, 3, 0x21, ~0u },
        { "read of a supervisor page", { 0x8B, 0x03 }, 0, 14, PFEC_P | PFEC_U },
        { "write of a supervisor page", { 0x89, 0x03 }, 0, 14, PFEC_P | PFEC_W | PFEC_U },
        { "HLT", { 0xF4, 0x90 }, 0, 13, 0 },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(u); i++) {
        m = machine(NULL, jit);
        long64(m);
        gate64(m, 0x21, handler(0x21), u[i].dpl, 0);
        PUT(m, CODE, u[i].b[0], u[i].b[1]);
        load(m, X86_SEG_CS, UCS64);
        load(m, X86_SEG_SS, UDS);
        EQ64(x86_priv_cpl(uam_machine_cpu(m, 0)->priv), 3, "ring 3");
        setgpr(m, X86_RSP, USTACK);
        setgpr(m, X86_RBX, 0x200100);
        run(m, CODE, 10);
        CHECK(uam_machine_cpu(m, 0)->pc == handler(u[i].vec), "ring 3 %s: vector %u (pc 0x%llx)", u[i].what, u[i].vec,
              (unsigned long long)uam_machine_cpu(m, 0)->pc);
        const unsigned e = u[i].err != ~0u;
        EQ64(sp(m), STACK - 40 - 8 * e, u[i].what);
        if (e)
            CHECK(rd(m, sp(m), 8) == u[i].err, "ring 3 %s: error code 0x%x", u[i].what,
                  (unsigned)rd(m, sp(m), 8));
        EQ64(rd(m, sp(m) + 8 * e, 8), e ? CODE : CODE + 2, "RIP");
        EQ64(rd(m, sp(m) + 8 * e + 8, 8), UCS64, "the user CS");
        EQ64(rd(m, sp(m) + 8 * e + 24, 8), USTACK, "the user RSP");
        EQ64(rd(m, sp(m) + 8 * e + 32, 8), UDS, "the user SS");
        CHECK(x86_seg_sel(uam_machine_cpu(m, 0), X86_SEG_CS) == CS64 && x86_seg_sel(uam_machine_cpu(m, 0), X86_SEG_SS) == 0, "ring 0, SS null");
        if (u[i].vec == 14)
            EQ64(sysr(m, X86_SR_CR2), 0x200100, "CR2");
        tm_free(m);
    }
}

/* Ring 0 and ring 3 alternate over the same code and a supervisor page: ring 0's loads
 * and stores fill its data-TLB entries under the JIT, which stay in place across ring 3's
 * turns and must never serve ring 3 (a #PF every time), nor be lost to ring 0. Then a
 * page both may read and neither may write (CR0.WP). */
static void test_priv_data(bool jit)
{
    uam_machine *m = machine(NULL, jit);
    long64(m);
    PUT(m, CODE, 0x8B, 0x03, 0x89, 0x43, 0x08, SPIN);   /* mov eax, [rbx]; mov [rbx+8], eax */
    for (unsigned round = 0; round < 4; round++) {
        wr(m, 0x200100, 4, 0x1000 + round);
        load(m, X86_SEG_CS, CS64);
        load(m, X86_SEG_SS, DS32);
        setgpr(m, X86_RSP, STACK);
        setgpr(m, X86_RBX, 0x200100);
        run(m, CODE, 10);
        CHECK(uam_machine_cpu(m, 0)->pc == CODE + 5 && rd(m, 0x200108, 4) == 0x1000 + round,
              "round %u: ring 0 reads and writes the supervisor page (pc 0x%llx)", round,
              (unsigned long long)uam_machine_cpu(m, 0)->pc);
        load(m, X86_SEG_CS, UCS64);
        load(m, X86_SEG_SS, UDS);
        setgpr(m, X86_RSP, USTACK);
        setgpr(m, X86_RAX, 0);
        run(m, CODE, 10);
        CHECK(uam_machine_cpu(m, 0)->pc == handler(14) && rd(m, sp(m), 8) == (PFEC_P | PFEC_U),
              "round %u: ring 3's read of the supervisor page: #PF (pc 0x%llx)", round,
              (unsigned long long)uam_machine_cpu(m, 0)->pc);
        EQ64(gpr(m, X86_RAX), 0, "the read did not complete");
    }

    /* 4-6 MiB a user page, read-only (physical 2-4 MiB), CR0.WP: ring 3 and ring 0 read
     * it (filling both read sets), then ring 0's write still faults */
    wr(m, PT + 0x2010, 8, 0x200000 | 0x85);
    sysw(m, X86_SR_CR3, PT);
    sysw(m, X86_SR_CR0, sysr(m, X86_SR_CR0) | CR0_WP);
    wr(m, 0x200100, 4, 0x2000);
    PUT(m, CODE + 0x10, 0x8B, 0x03, SPIN);                 /* mov eax, [rbx] */
    PUT(m, CODE + 0x20, 0x8B, 0x03, 0x89, 0x03, SPIN);     /* mov eax, [rbx]; mov [rbx], eax */
    for (unsigned round = 0; round < 2; round++) {
        load(m, X86_SEG_CS, UCS64);
        load(m, X86_SEG_SS, UDS);
        setgpr(m, X86_RSP, USTACK);
        setgpr(m, X86_RBX, 0x400100);
        run(m, CODE + 0x10, 10);
        CHECK(uam_machine_cpu(m, 0)->pc == CODE + 0x12 && gpr(m, X86_RAX) == 0x2000,
              "round %u: ring 3 reads the read-only page (pc 0x%llx)", round, (unsigned long long)uam_machine_cpu(m, 0)->pc);
        load(m, X86_SEG_CS, CS64);
        load(m, X86_SEG_SS, DS32);
        setgpr(m, X86_RSP, STACK);
        run(m, CODE + 0x20, 10);
        CHECK(uam_machine_cpu(m, 0)->pc == handler(14) && rd(m, sp(m), 8) == (PFEC_P | PFEC_W),
              "round %u: ring 0's write of a read-only page with CR0.WP: #PF (pc 0x%llx)", round,
              (unsigned long long)uam_machine_cpu(m, 0)->pc);
        EQ64(rd(m, sp(m) + 8, 8), CODE + 0x22, "at the write");
    }
    tm_free(m);
}

/* INVLPG after a PTE change: the page's new frame is read, the page beside it keeps its
 * data-TLB entry (one fill), with no flush and translated code kept. Then a 2 MiB page
 * remapped and invalidated through one address: every page of it moves. */
static void test_invlpg_page(bool jit)
{
    uam_machine *m = machine(NULL, jit);
    long64(m);
    /* 2-4 MiB through a page table at PT + 0x3000, identity; 4-6 MiB a 2 MiB page at 0 */
    wr(m, PT + 0x2008, 8, (PT + 0x3000) | 3);
    for (uint32_t i = 0; i < 512; i++)
        wr(m, PT + 0x3000 + 8 * i, 8, (0x200000 + 0x1000 * i) | 3);
    wr(m, PT + 0x2010, 8, 0x000000 | 0x83);
    sysw(m, X86_SR_CR3, PT);
    wr(m, 0x200100, 4, 0x11);
    wr(m, 0x201100, 4, 0x22);
    wr(m, 0x205100, 4, 0x33);
    PUT(m, CODE, 0x8B, 0x03, 0x8B, 0x8B, 0x00, 0x10, 0x00, 0x00, SPIN);  /* mov eax,[rbx]; mov ecx,[rbx+0x1000] */
    PUT(m, CODE + 0x20, 0x0F, 0x01, 0x3B,                                /* invlpg [rbx] */
        0x8B, 0x03, 0x8B, 0x8B, 0x00, 0x10, 0x00, 0x00, SPIN);
    setgpr(m, X86_RBX, 0x200100);
    for (int k = 0; k < 2; k++) {
        run(m, CODE, 10);
        EQ64(uam_machine_cpu(m, 0)->pc, CODE + 8, "the loads ran");
    }
    EQ64(gpr(m, X86_RAX), 0x11, "the page");
    const uint64_t flushes = uam_machine_cpu(m, 0)->dtlb_flushes, fills = uam_machine_exec(m, 0)->stats.jit_dtlb_fills;
    const uint32_t xgen = uam_machine_cpu(m, 0)->xlate_gen;
    wr(m, PT + 0x3000, 8, 0x205000 | 3);
    run(m, CODE + 0x20, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, CODE + 0x2B, "INVLPG and the loads ran");
    EQ64(gpr(m, X86_RAX), 0x33, "the page: its new frame");
    EQ64(gpr(m, X86_RCX), 0x22, "the page beside it as it was");
    EQ64(uam_machine_cpu(m, 0)->dtlb_flushes, flushes, "no data-TLB flush");
    EQ64(uam_machine_cpu(m, 0)->xlate_gen, xgen, "translated code kept");
    EQ64(uam_machine_exec(m, 0)->stats.jit_dtlb_fills, fills + (jit ? 1 : 0), "one fill: the page's");

    /* the 2 MiB page at 4 MiB: frame 0, then frame 2 MiB; INVLPG names its first page */
    setgpr(m, X86_RBX, 0x400100);
    for (int k = 0; k < 2; k++)
        run(m, CODE, 10);
    EQ64(gpr(m, X86_RAX), rd(m, 0x100, 4), "the first page of the 2 MiB page");
    EQ64(gpr(m, X86_RCX), rd(m, 0x1100, 4), "its second page");
    wr(m, PT + 0x2010, 8, 0x200000 | 0x83);
    run(m, CODE + 0x20, 10);
    EQ64(gpr(m, X86_RAX), 0x11, "its first page moved");
    EQ64(gpr(m, X86_RCX), 0x22, "its second page moved too");
    tm_free(m);
}

/* ---- SMM ------------------------------------------------------------------------- */

static void test_smm_intel(bool jit)
{
    plat p;
    uam_machine *m = machine(&p, jit);
    prot32(m);
    CHECK(x86_ltr(uam_machine_cpu(m, 0), TSSSEL) == UAM_OK, "ltr");
    PUT(m, CODE, SPIN);
    PUT(m, SMBASE + 0x8000, 0x0F, 0xAA);              /* rsm */
    for (unsigned r = 0; r < 16; r++)
        setgpr(m, r, 0x1111111111111111ull * (r + 1));
    setgpr(m, X86_RSP, STACK);
    x86_set_rflags(uam_machine_cpu(m, 0), RFLAGS_IF | RFLAGS_CF | 2);
    sysw(m, X86_SR_CR3, 0x12345000);
    sysw(m, X86_SR_CR4, CR4_OSFXSR);
    sysw(m, X86_SR_DR7, 0x401);
    const uint16_t cs_attr = x86_seg_attr(uam_machine_cpu(m, 0), X86_SEG_CS);
    const uint64_t cr0 = sysr(m, X86_SR_CR0);
    uam_machine_cpu(m, 0)->pc = CODE;
    wr(m, SMBASE + 0xFED8, 8, ~0ull);   /* stale contents */
    wr(m, SMBASE + 0xFEE0, 4, ~0u);
    line(m, UAM_X86_IRQ_SMI, 1);
    CHECK(wake(m) && take(m), "SMI taken");
    CHECK(rd(m, SMBASE + 0xFED8, 8) == 0 && rd(m, SMBASE + 0xFEE0, 4) == 0, "save: EPT/VMX control 0 (no VMX)");
    EQ64(p.smm_on, 1, "SMIACT# on");
    EQ64(uam_machine_cpu(m, 0)->pc, SMBASE + 0x8000, "at SMBASE + 8000");
    CHECK(x86_priv_smm(uam_machine_cpu(m, 0)->priv) && x86_priv_mode(uam_machine_cpu(m, 0)->priv) == X86_MODE_REAL, "SMM, real-address mode");
    CHECK(x86_seg_sel(uam_machine_cpu(m, 0), X86_SEG_CS) == SMBASE >> 4 && x86_seg_base(uam_machine_cpu(m, 0), X86_SEG_CS) == SMBASE,
          "CS = SMBASE >> 4, base SMBASE");
    EQ64(uam_cpu_reg_read(uam_machine_cpu(m, 0), X86_OFF_SEG_LIMIT(X86_SEG_DS), 32), 0xFFFFFFFFu, "4 GiB limits");
    EQ64(flags(m), 2, "EFLAGS 2");
    CHECK(!(sysr(m, X86_SR_CR0) & (CR0_PE | CR0_PG)) && sysr(m, X86_SR_CR4) == 0, "CR0.PE/PG and CR4 clear");
    EQ64(sysr(m, X86_SR_DR7), 0x400, "DR7");
    EQ64(msr(m, MSR_SMBASE), SMBASE, "IA32_SMBASE in SMM");
    /* the save state */
    const uint64_t ss = SMBASE + 0x8000;
    EQ64(rd(m, ss + 0x7EF8, 4), SMBASE, "save: SMBASE");
    EQ64(rd(m, ss + 0x7EFC, 4), 0x30064, "save: revision");
    EQ64(rd(m, ss + 0x7FD8, 8), CODE, "save: RIP");
    EQ64(rd(m, ss + 0x7F5C, 8), 0x1111111111111111ull, "save: RAX");
    EQ64(rd(m, ss + 0x7F94, 8), 0x8888888888888888ull, "save: RDI");
    EQ64(rd(m, ss + 0x7F7C, 8), STACK, "save: RSP");
    EQ64(rd(m, ss + 0x7F1C, 8), 0x1111111111111111ull * 16, "save: R15");
    EQ64(rd(m, ss + 0x7F54, 8), 0x9999999999999999ull, "save: R8");
    EQ64(rd(m, ss + 0x7FE8, 8), RFLAGS_IF | RFLAGS_CF | 2, "save: RFLAGS");
    EQ64(rd(m, ss + 0x7FF8, 8), cr0, "save: CR0");
    EQ64(rd(m, ss + 0x7FF0, 8), 0x12345000, "save: CR3");
    EQ64(rd(m, ss + 0x7E40, 4), CR4_OSFXSR, "save: CR4");
    EQ64(rd(m, ss + 0x7FC8, 8), 0x401, "save: DR7");
    EQ64(rd(m, ss + 0x7FAC, 4), CS32, "save: CS selector");
    EQ64(rd(m, ss + 0x7FB0, 4), DS32, "save: SS selector");
    EQ64(rd(m, ss + 0x7FC4, 4), TSSSEL, "save: TR selector");
    EQ64(rd(m, ss + 0x7E8C, 4), GDT, "save: GDT base");
    EQ64(rd(m, ss + 0x7E94, 4), IDT, "save: IDT base");
    EQ64(rd(m, ss + 0x7F02, 2), 0, "save: no auto-HALT");
    EQ64(rd(m, ss + 0x7FA4, 4), 0, "save: IOMisc, no I/O");

    /* held in SMM: an NMI and a second SMI; INIT */
    line(m, UAM_X86_IRQ_NMI, 1);
    line(m, UAM_X86_IRQ_SMI, 0);
    line(m, UAM_X86_IRQ_SMI, 1);
    line(m, UAM_X86_IRQ_INIT, 1);
    CHECK(!take(m), "NMI, SMI and INIT are held in SMM");
    EQ64(uam_machine_cpu(m, 0)->pc, SMBASE + 0x8000, "still in the handler");
    line(m, UAM_X86_IRQ_INIT, 0);
    st(m)->init_pending = false;

    /* the handler changes RAX and relocates SMBASE; RSM */
    wr(m, ss + 0x7F5C, 8, 0xABCD);
    wr(m, ss + 0x7EF8, 4, 0x40000);
    PUT(m, 0x48000, 0x0F, 0xAA);
    uam_machine_run(m, 1);
    EQ64(p.smm_off, 1, "SMIACT# off");
    CHECK(!x86_priv_smm(uam_machine_cpu(m, 0)->priv) && x86_priv_mode(uam_machine_cpu(m, 0)->priv) == X86_MODE_PROT, "RSM: protected mode again");
    EQ64(uam_machine_cpu(m, 0)->pc, CODE, "RSM: back at the RIP");
    EQ64(gpr(m, X86_RAX), 0xABCD, "RSM: RAX from the save state");
    EQ64(gpr(m, X86_R15), 0x1111111111111111ull * 16, "RSM: R15");
    CHECK(sysr(m, X86_SR_CR0) == cr0 && sysr(m, X86_SR_CR3) == 0x12345000 && sysr(m, X86_SR_CR4) == CR4_OSFXSR,
          "RSM: CR0, CR3, CR4");
    EQ64(x86_seg_attr(uam_machine_cpu(m, 0), X86_SEG_CS), cs_attr, "RSM: the hidden CS attributes");
    EQ64(flags(m), RFLAGS_IF | RFLAGS_CF | 2, "RSM: RFLAGS");
    CHECK(take(m) && uam_machine_cpu(m, 0)->pc == 0x48000, "the held SMI, at the relocated SMBASE + 8000");
    uam_machine_run(m, 1);
    EQ64(uam_machine_cpu(m, 0)->pc, CODE, "RSM again");
    CHECK(take(m) && uam_machine_cpu(m, 0)->pc == handler(2), "then the held NMI");

    /* auto-HALT restart */
    PUT(m, CODE, 0xF4, SPIN);
    setgpr(m, X86_RSP, STACK);
    st(m)->nmi_blocked = false;
    run(m, CODE, 5);
    CHECK(uam_machine_cpu(m, 0)->waiting, "HLT");
    line(m, UAM_X86_IRQ_SMI, 0);
    line(m, UAM_X86_IRQ_SMI, 1);
    CHECK(wake(m) && take(m) && uam_machine_cpu(m, 0)->pc == 0x48000, "the SMI ends the HLT");
    EQ64(rd(m, 0x40000 + 0xFF02, 2), 1, "save: auto-HALT");
    EQ64(rd(m, 0x40000 + 0xFFD8, 8), CODE + 1, "save: RIP after the HLT");
    uam_machine_run(m, 1);
    EQ64(uam_machine_cpu(m, 0)->pc, CODE, "auto-HALT left set: back to the HLT");
    uam_machine_run(m, 5);
    CHECK(uam_machine_cpu(m, 0)->waiting && uam_machine_cpu(m, 0)->pc == CODE + 1, "halted again");
    line(m, UAM_X86_IRQ_SMI, 0);
    line(m, UAM_X86_IRQ_SMI, 1);
    CHECK(take(m), "SMI");
    wr(m, 0x40000 + 0xFF02, 2, 0);
    uam_machine_run(m, 1);
    CHECK(uam_machine_cpu(m, 0)->pc == CODE + 1 && !uam_machine_cpu(m, 0)->waiting, "auto-HALT cleared: on after the HLT");
    tm_free(m);
}

static void test_smm_amd(bool jit)
{
    uam_machine *m = machine(NULL, jit);
    uam_x86_set_smm_map(uam_machine_hart(m, 0), UAM_X86_SMM_MAP_AMD64);
    prot32(m);
    PUT(m, CODE, SPIN);
    PUT(m, SMBASE + 0x8000, 0x0F, 0xAA);
    for (unsigned r = 0; r < 16; r++)
        setgpr(m, r, 0x0101010101010101ull * (r + 1));
    setgpr(m, X86_RSP, STACK);
    x86_set_rflags(uam_machine_cpu(m, 0), RFLAGS_ZF | 2);
    sysw(m, X86_SR_CR3, 0x7000);
    sysw(m, X86_SR_CR4, CR4_PSE);
    st(m)->nmi_blocked = true;
    const uint64_t cr0 = sysr(m, X86_SR_CR0);
    const uint16_t cs_attr = x86_seg_attr(uam_machine_cpu(m, 0), X86_SEG_CS);
    uam_machine_cpu(m, 0)->pc = CODE;
    wr(m, SMBASE + 0xFEC4, 4, 0xFFFFFFFF);   /* stale contents */
    line(m, UAM_X86_IRQ_SMI, 1);
    CHECK(take(m) && uam_machine_cpu(m, 0)->pc == SMBASE + 0x8000, "AMD64: SMI");
    const uint64_t b = SMBASE;
    EQ64(rd(m, b + 0xFEC4, 4), 0, "AMD save: Local SMI Status written");
    EQ64(rd(m, b + 0xFF00, 4), SMBASE, "AMD save: SMBASE");
    EQ64(rd(m, b + 0xFEFC, 4), 0x30064, "AMD save: revision");
    EQ64(rd(m, b + 0xFF78, 8), CODE, "AMD save: RIP");
    EQ64(rd(m, b + 0xFF70, 8), RFLAGS_ZF | 2, "AMD save: RFLAGS");
    EQ64(rd(m, b + 0xFFF8, 8), 0x0101010101010101ull, "AMD save: RAX");
    EQ64(rd(m, b + 0xFFF0, 8), 0x0202020202020202ull, "AMD save: RCX");
    EQ64(rd(m, b + 0xFFD8, 8), STACK, "AMD save: RSP");
    EQ64(rd(m, b + 0xFF80, 8), 0x1010101010101010ull, "AMD save: R15");
    EQ64(rd(m, b + 0xFF58, 8), cr0, "AMD save: CR0");
    EQ64(rd(m, b + 0xFF50, 8), 0x7000, "AMD save: CR3");
    EQ64(rd(m, b + 0xFF48, 8), CR4_PSE, "AMD save: CR4");
    EQ64(rd(m, b + 0xFED0, 8), 0, "AMD save: EFER");
    EQ64(rd(m, b + 0xFE10, 2), CS32, "AMD save: CS selector");
    EQ64(rd(m, b + 0xFE12, 2), (cs_attr & 0xFFu) | (cs_attr >> 4 & 0xF00u), "AMD save: CS attributes, AMD's packing");
    EQ64(rd(m, b + 0xFE14, 4), 0xFFFFFFFFu, "AMD save: CS limit");
    EQ64(rd(m, b + 0xFE68, 8), GDT, "AMD save: GDTR base");
    EQ64(rd(m, b + 0xFE64, 4), GDT_LIMIT, "AMD save: GDTR limit");
    EQ64(rd(m, b + 0xFE88, 8), IDT, "AMD save: IDTR base");
    EQ64(rd(m, b + 0xFECA, 1), 1, "AMD save: NMIs were blocked");
    EQ64(rd(m, b + 0xFEC9, 1), 0, "AMD save: no auto-HALT");
    EQ64(msr(m, MSR_AMD_SMM_BASE), SMBASE, "SMM_BASE MSR");
    wr(m, b + 0xFFF0, 8, 0x5150);
    wr(m, b + 0xFF00, 4, 0x60000);
    wr(m, b + 0xFECA, 1, 0);
    uam_machine_run(m, 1);
    EQ64(uam_machine_cpu(m, 0)->pc, CODE, "AMD RSM: back");
    CHECK(x86_priv_mode(uam_machine_cpu(m, 0)->priv) == X86_MODE_PROT && x86_seg_attr(uam_machine_cpu(m, 0), X86_SEG_CS) == cs_attr,
          "AMD RSM: protected mode, CS attributes unpacked (0x%x)", x86_seg_attr(uam_machine_cpu(m, 0), X86_SEG_CS));
    EQ64(gpr(m, X86_RCX), 0x5150, "AMD RSM: RCX from the save state");
    EQ64(sysr(m, X86_SR_CR3), 0x7000, "AMD RSM: CR3");
    CHECK(!st(m)->nmi_blocked, "AMD RSM: the NMI mask from the save state");
    EQ64(msr(m, MSR_AMD_SMM_BASE), 0x60000, "the relocated SMBASE");
    tm_free(m);
}

/* ---- MSRs and CPUID --------------------------------------------------------------- */

static bool gp(uam_machine *m, uam_status s)
{
    bool r = s == UAM_ERR_FAULT && st(m)->pend_valid && st(m)->pend_vec == X86_EXC_GP;
    st(m)->pend_valid = false;
    return r;
}

static void test_msr(void)
{
    plat p;
    uam_machine *m = machine(&p, false);
    uam_cpu *c = uam_machine_cpu(m, 0);
    uint64_t v = 0;
    /* EFER */
    CHECK(gp(m, x86_wrmsr(c, MSR_EFER, 1u << 2)), "EFER: a reserved bit is #GP");
    CHECK(x86_wrmsr(c, MSR_EFER, EFER_LMA | EFER_SCE) == UAM_OK && msr(m, MSR_EFER) == EFER_SCE,
          "EFER.LMA is read-only");
    /* IA32_APIC_BASE */
    CHECK(x86_wrmsr(c, MSR_APIC_BASE, 0xFED00800u) == UAM_OK, "move the APIC");
    EQ64(msr(m, MSR_APIC_BASE), 0xFED00900u, "the BSP flag stays");
    EQ64(p.wr_val, 0xFED00900u, "the platform sees the APIC move");
    CHECK(gp(m, x86_wrmsr(c, MSR_APIC_BASE, 0xFEE00C00u)), "EXTD without x2APIC: #GP");
    CHECK(gp(m, x86_rdmsr(c, 0x802, &v)), "x2APIC MSR outside x2APIC mode: #GP");
    uam_x86_cpuid_info id;
    uam_x86_get_cpuid(uam_cpu_hart(c), &id);
    id.features = UAM_X86_FEAT_X2APIC;
    uam_x86_set_cpuid(uam_cpu_hart(c), &id);
    CHECK(gp(m, x86_wrmsr(c, MSR_APIC_BASE, 0xFEE00400u)), "EXTD without EN: #GP");
    CHECK(x86_wrmsr(c, MSR_APIC_BASE, 0xFEE00C00u) == UAM_OK, "x2APIC mode");
    CHECK(gp(m, x86_wrmsr(c, MSR_APIC_BASE, 0xFEE00800u)), "x2APIC to xAPIC directly: #GP");
    CHECK(x86_wrmsr(c, MSR_APIC_BASE, 0xFEE00000u) == UAM_OK, "x2APIC to disabled");
    /* TSC */
    CHECK(x86_wrmsr(c, MSR_TSC, 1000) == UAM_OK, "write TSC");
    uam_machine_sched(m)->idle += 25;
    EQ64(msr(m, MSR_TSC), 1025, "the TSC counts virtual time, idle included");
    EQ64(uam_x86_read_tsc(uam_cpu_hart(c)), 1025, "uam_x86_read_tsc");
    EQ64(sysr(m, X86_SR_TSC), 1025, "RDTSC");
    EQ64(msr(m, MSR_TSC_ADJUST), 1000 - uam_sched_now(uam_machine_sched(m)) + 25, "IA32_TSC_ADJUST: the offset");
    /* lock, read-only, SMM-only */
    CHECK(x86_wrmsr(c, MSR_FEATURE_CONTROL, 5) == UAM_OK, "FEATURE_CONTROL, locked");
    CHECK(gp(m, x86_wrmsr(c, MSR_FEATURE_CONTROL, 0)), "FEATURE_CONTROL locked: #GP");
    EQ64(msr(m, MSR_MTRRCAP), 0xD08, "MTRRCAP");
    CHECK(gp(m, x86_wrmsr(c, MSR_MTRRCAP, 0)), "MTRRCAP is read-only");
    CHECK(gp(m, x86_rdmsr(c, MSR_SMRR_PHYSBASE, &v)), "SMRR outside SMM: #GP");
    CHECK(gp(m, x86_wrmsr(c, MSR_SMRR_PHYSMASK, 0x800)), "SMRR write outside SMM: #GP");
    st(m)->in_smm = true;
    CHECK(x86_wrmsr(c, MSR_SMRR_PHYSBASE, 0xFFFFFFFFFFFFFFFFull) == UAM_OK, "SMRR in SMM");
    EQ64(msr(m, MSR_SMRR_PHYSBASE), 0x000FFFFFFFFFF0FFull, "SMRR_PHYSBASE: the defined bits");
    st(m)->in_smm = false;
    /* segment-base aliases */
    CHECK(x86_wrmsr(c, MSR_GS_BASE, 0xFFFF800000001000ull) == UAM_OK, "GS_BASE");
    EQ64(x86_seg_base(c, X86_SEG_GS), 0xFFFF800000001000ull, "GS_BASE is GS's base");
    /* the platform, then the policy */
    EQ64(msr(m, 0xC0DE), 0xFEED, "an MSR the platform answers");
    CHECK(x86_wrmsr(c, 0xC0DE, 7) == UAM_OK && p.wr_val == 7, "and takes");
    CHECK(x86_wrmsr(c, 0x1234, 0x55) == UAM_OK && msr(m, 0x1234) == 0x55, "store policy: read back");
    EQ64(msr(m, 0x1235), 0, "store policy: unwritten reads 0");
    CHECK(x86_wrmsr(c, MSR_EFER, EFER_SCE) == UAM_OK && msr(m, MSR_EFER) == EFER_SCE, "EFER is the core's");
    uam_x86_set_msr_policy(uam_cpu_hart(c), UAM_X86_MSR_GP, false);
    CHECK(gp(m, x86_rdmsr(c, 0x1235, &v)), "#GP policy: a missing MSR");
    CHECK(gp(m, x86_wrmsr(c, 0x1236, 1)), "#GP policy: a missing MSR written");
    EQ64(msr(m, 0x1234), 0x55, "#GP policy: one stored before still reads");
    CHECK(x86_wrmsr(c, MSR_MTRR_PHYSBASE0 + 3, 0x66) == UAM_OK && msr(m, MSR_MTRR_PHYSBASE0 + 3) == 0x66,
          "#GP policy: MTRRs are storage");
    CHECK(gp(m, x86_rdmsr(c, MSR_AMD_SMM_BASE, &v)), "the AMD SMM_BASE MSR is missing with the Intel map");
    CHECK(gp(m, x86_rdmsr(c, MSR_SMBASE, &v)), "IA32_SMBASE is missing outside SMM");
    /* IA32_SMBASE: read-only, also in SMM; RSM takes SMBASE from the save state */
    st(m)->in_smm = true;
    CHECK(gp(m, x86_wrmsr(c, MSR_SMBASE, 0x50000)), "IA32_SMBASE write: #GP");
    EQ64(msr(m, MSR_SMBASE), SMBASE, "IA32_SMBASE unchanged");
    st(m)->in_smm = false;
    /* MTRRCAP: the board may answer; with the AMD64 map no SMRR, and the SMRR MSRs are not the core's */
    p.mtrrcap = 0x50A;
    EQ64(msr(m, MSR_MTRRCAP), 0x50A, "MTRRCAP: the board's");
    p.mtrrcap = 0;
    uam_x86_set_smm_map(uam_cpu_hart(c), UAM_X86_SMM_MAP_AMD64);
    EQ64(msr(m, MSR_MTRRCAP), 0x508, "AMD64 map: MTRRCAP without SMRR");
    st(m)->in_smm = true;
    CHECK(gp(m, x86_rdmsr(c, MSR_SMRR_PHYSBASE, &v)), "AMD64 map: no SMRR MSRs (the #GP policy)");
    CHECK(gp(m, x86_rdmsr(c, MSR_SMBASE, &v)), "AMD64 map: no IA32_SMBASE (the #GP policy)");
    st(m)->in_smm = false;
    tm_free(m);
}

/* ---- SMRAM protection: AMD's TSeg and SMMLOCK, the SMM code-fetch check, RSM's checks -- */

static uint64_t xl(uam_machine *m, uint64_t va, uam_xlate_kind k)
{
    uam_xlate x = { 0 };
    CHECK(x86_translate(uam_machine_cpu(m, 0), va, k, &x) == UAM_OK, "translate 0x%llx", (unsigned long long)va);
    return x.paddr;
}

#define TSEG      0x200000u
#define TSEG_MASK 0x000FFFFFFFF00000ull   /* 1 MiB */

static void test_amd_smram(void)
{
    uam_machine *m = machine(NULL, false);
    uam_cpu *c = uam_machine_cpu(m, 0);
    uint64_t v = 0;
    /* with the Intel map these are not the core's: the store policy keeps them */
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_MASK, SMMMASK_TVALID) == UAM_OK, "Intel map: SMM_MASK is storage");
    EQ64(xl(m, TSEG + 0x10, UAM_XLATE_LOAD), TSEG + 0x10, "Intel map: no TSeg");
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_MASK, 0) == UAM_OK, "SMM_MASK back to 0");

    uam_x86_set_smm_map(uam_cpu_hart(c), UAM_X86_SMM_MAP_AMD64);
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_ADDR, TSEG | 0x1FFFF) == UAM_OK, "SMM_ADDR");
    EQ64(msr(m, MSR_AMD_SMM_ADDR), TSEG, "SMM_ADDR: bits 51:17");
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_MASK, TSEG_MASK | SMMMASK_TVALID | 0x6000) == UAM_OK, "SMM_MASK");
    EQ64(msr(m, MSR_AMD_SMM_MASK), TSEG_MASK | SMMMASK_TVALID | 0x6000, "SMM_MASK reads back");
    /* outside SMM the TSeg goes to the sink, for data and code; the ASeg is the chipset's */
    EQ64(xl(m, TSEG + 0x10, UAM_XLATE_LOAD), UAM_X86_SMRR_SINK + 0x10, "TSeg load outside SMM: the sink");
    EQ64(xl(m, TSEG + 0xFFFFF, UAM_XLATE_STORE), UAM_X86_SMRR_SINK + 0xFFFFF, "TSeg store: the sink");
    EQ64(xl(m, TSEG + 0x20, UAM_XLATE_FETCH), UAM_X86_SMRR_SINK + 0x20, "TSeg fetch: the sink");
    EQ64(xl(m, TSEG + 0x100000, UAM_XLATE_LOAD), TSEG + 0x100000, "past the TSeg: memory");
    EQ64(xl(m, TSEG - 1, UAM_XLATE_LOAD), TSEG - 1, "before the TSeg: memory");
    st(m)->in_smm = true;
    EQ64(xl(m, TSEG + 0x10, UAM_XLATE_LOAD), TSEG + 0x10, "TSeg in SMM: memory");
    /* TClose: SMM data accesses go where non-SMM ones do, fetches stay in SMRAM */
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_MASK, TSEG_MASK | SMMMASK_TVALID | SMMMASK_TCLOSE) == UAM_OK, "TClose");
    EQ64(xl(m, TSEG + 0x10, UAM_XLATE_LOAD), UAM_X86_SMRR_SINK + 0x10, "TClose: an SMM load, the sink");
    EQ64(xl(m, TSEG + 0x10, UAM_XLATE_FETCH), TSEG + 0x10, "TClose: an SMM fetch, SMRAM");
    CHECK(x86_lin_read(c, TSEG + 0x10, 4, &v, true) == UAM_ERR_FAULT && st(m)->pend_vec == X86_EXC_GP,
          "TClose: a C-side read goes to the (unmapped) sink too");
    st(m)->pend_valid = false;
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_MASK, TSEG_MASK | SMMMASK_TVALID) == UAM_OK, "TClose off");
    st(m)->in_smm = false;
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_MASK, TSEG_MASK) == UAM_OK, "TValid clear");
    EQ64(xl(m, TSEG + 0x10, UAM_XLATE_LOAD), TSEG + 0x10, "TValid clear: no TSeg");
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_MASK, TSEG_MASK | SMMMASK_TVALID) == UAM_OK, "TValid again");

    /* HWCR.SMMLOCK: write-once; SMM_BASE, SMM_ADDR and SMM_MASK become read-only */
    CHECK(x86_wrmsr(c, MSR_AMD_HWCR, 0x40000) == UAM_OK && msr(m, MSR_AMD_HWCR) == 0x40000, "HWCR is storage");
    CHECK(x86_wrmsr(c, MSR_AMD_HWCR, HWCR_SMMLOCK) == UAM_OK, "SMMLOCK");
    CHECK(x86_wrmsr(c, MSR_AMD_HWCR, 0x2) == UAM_OK && msr(m, MSR_AMD_HWCR) == (0x2 | HWCR_SMMLOCK),
          "SMMLOCK stays set; the other bits are written");
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_MASK, 0) == UAM_OK && msr(m, MSR_AMD_SMM_MASK) == (TSEG_MASK | SMMMASK_TVALID),
          "locked: an SMM_MASK write is ignored");
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_ADDR, 0x400000) == UAM_OK && msr(m, MSR_AMD_SMM_ADDR) == TSEG,
          "locked: an SMM_ADDR write is ignored");
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_BASE, 0x50000) == UAM_OK && msr(m, MSR_AMD_SMM_BASE) == SMBASE,
          "locked: an SMM_BASE write is ignored");
    /* INIT keeps all of it; RESET clears it */
    line(m, UAM_X86_IRQ_INIT, 1);
    take(m);
    line(m, UAM_X86_IRQ_INIT, 0);
    CHECK(msr(m, MSR_AMD_HWCR) & HWCR_SMMLOCK, "INIT keeps SMMLOCK");
    EQ64(msr(m, MSR_AMD_SMM_MASK), TSEG_MASK | SMMMASK_TVALID, "INIT keeps SMM_MASK");
    uam_machine_reset(m, CODE);
    EQ64(msr(m, MSR_AMD_HWCR), 0, "RESET clears HWCR");
    EQ64(msr(m, MSR_AMD_SMM_MASK), 0, "RESET clears SMM_MASK");
    /* a preset (the security processor's configuration) is what RESET loads */
    uam_x86_preset_amd_smm(uam_cpu_hart(c), 0x300000, TSEG_MASK | SMMMASK_TVALID, true);
    EQ64(xl(m, 0x300040, UAM_XLATE_LOAD), UAM_X86_SMRR_SINK + 0x40, "the preset applies at once");
    CHECK(x86_wrmsr(c, MSR_AMD_SMM_ADDR, 0) == UAM_OK && msr(m, MSR_AMD_SMM_ADDR) == 0x300000,
          "the preset is locked");
    uam_machine_reset(m, CODE);
    CHECK(msr(m, MSR_AMD_SMM_ADDR) == 0x300000 && (msr(m, MSR_AMD_HWCR) & HWCR_SMMLOCK),
          "RESET loads the preset");
    tm_free(m);
}

/* ---- the SMM view: SMRAM decode by the accessing processor's SMM state ------------ */

#define VIEW UAM_X86_SMM_VIEW

static void test_smm_view(bool jit)
{
    plat p;
    uam_machine *m = machine(&p, jit);
    /* SMRAM over the default SMBASE, in the SMM view only: the normal decode at the same
     * addresses is ordinary RAM with other contents */
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "smram", VIEW + SMBASE, 0x10000) == UAM_OK, "SMRAM in the SMM view");
    uam_x86_set_smram_window(uam_machine_hart(m, 0), 0, SMBASE, 0x10000, 0);
    /* the handler, only in SMRAM: guest loads and stores to SMRAM, then RSM */
    PUT(m, VIEW + SMBASE + 0x8000,
        0x66, 0xB8, 0xEF, 0xBE, 0xAD, 0xDE,                   /* mov eax, 0xDEADBEEF */
        0x67, 0x66, 0xA3, 0x20, 0x00, 0x03, 0x00,             /* mov [0x30020], eax */
        0x67, 0x66, 0x8B, 0x1D, 0x10, 0x00, 0x03, 0x00,       /* mov ebx, [0x30010] */
        0x67, 0x66, 0x89, 0x1D, 0x24, 0x00, 0x03, 0x00,       /* mov [0x30024], ebx */
        0x0F, 0xAA);                                          /* rsm */
    wr(m, VIEW + SMBASE + 0x10, 4, 0xCAFEF00D);
    wr(m, SMBASE + 0x10, 4, 0x11111111);
    PUT(m, SMBASE + 0x8000, SPIN);                /* the normal decode */
    wr(m, SMBASE + 0xFFD8, 8, 0x1234);
    PUT(m, CODE, SPIN);
    EQ64(xl(m, SMBASE + 0x10, UAM_XLATE_LOAD), SMBASE + 0x10, "outside SMM: the normal decode");
    EQ64(xl(m, SMBASE + 0x10, UAM_XLATE_FETCH), SMBASE + 0x10, "outside SMM: fetch, the normal decode");
    uam_machine_cpu(m, 0)->pc = CODE;
    line(m, UAM_X86_IRQ_SMI, 1);
    CHECK(take(m), "SMI");
    line(m, UAM_X86_IRQ_SMI, 0);
    EQ64(xl(m, SMBASE + 0x10, UAM_XLATE_LOAD), VIEW + SMBASE + 0x10, "in SMM: the SMM view");
    EQ64(xl(m, SMBASE + 0xFFFF, UAM_XLATE_STORE), VIEW + SMBASE + 0xFFFF, "in SMM: a store, the SMM view");
    EQ64(xl(m, SMBASE - 1, UAM_XLATE_LOAD), SMBASE - 1, "below the window: the normal decode");
    EQ64(xl(m, SMBASE + 0x10000, UAM_XLATE_LOAD), SMBASE + 0x10000, "above it: the normal decode");
    EQ64(rd(m, VIEW + SMBASE + 0xFFD8, 8), CODE, "the save state is written to SMRAM");
    EQ64(rd(m, SMBASE + 0xFFD8, 8), 0x1234, "not to the normal decode");
    /* closed for data (Intel D_CLS): data uses the normal decode, fetches stay SMRAM */
    uam_x86_set_smram_window(uam_machine_hart(m, 0), 0, SMBASE, 0x10000, UAM_X86_SMRAM_DATA_CLOSED);
    EQ64(xl(m, SMBASE + 0x10, UAM_XLATE_LOAD), SMBASE + 0x10, "closed for data: a load, the normal decode");
    EQ64(xl(m, SMBASE + 0x10, UAM_XLATE_FETCH), VIEW + SMBASE + 0x10, "closed for data: a fetch, SMRAM");
    uam_x86_set_smram_window(uam_machine_hart(m, 0), 0, SMBASE, 0x10000, 0);
    /* the handler (fetched from SMRAM) loads and stores SMRAM; RSM reads its save state */
    wr(m, VIEW + SMBASE + 0xFF5C, 8, 0xABC);        /* the saved RAX */
    uam_machine_run(m, 5);
    CHECK(!st(m)->in_smm && uam_machine_cpu(m, 0)->pc == CODE, "RSM from SMRAM: back at CODE");
    EQ64(gpr(m, X86_RAX), 0xABC, "RAX from SMRAM's save state");
    EQ64(rd(m, VIEW + SMBASE + 0x20, 4), 0xDEADBEEF, "the handler's store went to SMRAM");
    EQ64(rd(m, VIEW + SMBASE + 0x24, 4), 0xCAFEF00D, "its load came from SMRAM");
    CHECK(rd(m, SMBASE + 0x20, 4) == 0 && rd(m, SMBASE + 0x24, 4) == 0, "the normal decode untouched");
    EQ64(xl(m, SMBASE + 0x10, UAM_XLATE_LOAD), SMBASE + 0x10, "after RSM: the normal decode");
    /* removed: no view in SMM either */
    uam_x86_set_smram_window(uam_machine_hart(m, 0), 0, 0, 0, 0);
    st(m)->in_smm = true;
    EQ64(xl(m, SMBASE + 0x10, UAM_XLATE_LOAD), SMBASE + 0x10, "no window: the normal decode in SMM");
    st(m)->in_smm = false;
    tm_free(m);
}

/* Two processors on one bus: the one in SMM sees SMRAM, the other the normal decode. */
static void test_smm_view_smp(void)
{
    uam_machine *m = tm_new(&uam_isa_x86_64);
    CHECK(m, "machine init");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, RAM_SIZE) == UAM_OK, "RAM");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "smram", VIEW + 0x200000, 0x100000) == UAM_OK, "SMRAM in the view");
    CHECK(uam_machine_add_harts(m, &uam_isa_x86_64, 1) == UAM_OK, "a second processor");
    tm_seal_at(m, CODE);
    uam_cpu *c0 = uam_machine_cpu(m, 0), *c1 = uam_machine_cpu(m, 1);
    CHECK(c0 && c1, "two processors");
    uam_x86_set_smram_window(uam_cpu_hart(c0), 1, 0x200000, 0x100000, 0);
    uam_x86_set_smram_window(uam_cpu_hart(c1), 1, 0x200000, 0x100000, 0);
    x86_st(c0)->in_smm = true;
    uam_xlate x0 = { 0 }, x1 = { 0 };
    CHECK(x86_translate(c0, 0x200040, UAM_XLATE_LOAD, &x0) == UAM_OK &&
          x86_translate(c1, 0x200040, UAM_XLATE_LOAD, &x1) == UAM_OK, "translate on both");
    EQ64(x0.paddr, VIEW + 0x200040, "processor 0, in SMM: SMRAM");
    EQ64(x1.paddr, 0x200040, "processor 1, not in SMM: the normal decode, at the same time");
    x86_st(c0)->in_smm = false;
    tm_free(m);
}

/* AMD's ASeg: an SMM-view window while AValid; AClose closes it for data. */
static void test_amd_aseg(void)
{
    uam_machine *m = machine(NULL, false);
    uam_x86_set_smm_map(uam_machine_hart(m, 0), UAM_X86_SMM_MAP_AMD64);
    st(m)->in_smm = true;
    EQ64(xl(m, 0xA0010, UAM_XLATE_LOAD), 0xA0010, "AValid clear: in SMM the ASeg is MMIO (VGA)");
    CHECK(x86_wrmsr(uam_machine_cpu(m, 0), MSR_AMD_SMM_MASK, SMMMASK_AVALID) == UAM_OK, "AValid");
    EQ64(xl(m, 0xA0010, UAM_XLATE_LOAD), VIEW + 0xA0010, "AValid: an SMM load, SMRAM");
    EQ64(xl(m, 0xBFFFF, UAM_XLATE_FETCH), VIEW + 0xBFFFF, "AValid: an SMM fetch, SMRAM");
    EQ64(xl(m, 0xC0000, UAM_XLATE_LOAD), 0xC0000, "past the ASeg: the normal decode");
    CHECK(x86_wrmsr(uam_machine_cpu(m, 0), MSR_AMD_SMM_MASK, SMMMASK_AVALID | SMMMASK_ACLOSE) == UAM_OK, "AClose");
    EQ64(xl(m, 0xA0010, UAM_XLATE_LOAD), 0xA0010, "AClose: an SMM load goes to MMIO");
    EQ64(xl(m, 0xA0010, UAM_XLATE_FETCH), VIEW + 0xA0010, "AClose: an SMM fetch stays SMRAM");
    st(m)->in_smm = false;
    EQ64(xl(m, 0xA0010, UAM_XLATE_FETCH), 0xA0010, "outside SMM: MMIO");
    uam_x86_set_smm_map(uam_machine_hart(m, 0), UAM_X86_SMM_MAP_INTEL64);
    st(m)->in_smm = true;
    EQ64(xl(m, 0xA0010, UAM_XLATE_LOAD), 0xA0010, "the Intel map has no ASeg of its own");
    st(m)->in_smm = false;
    tm_free(m);
}

/* The exception the code-fetch check raises, as an exception hook sees it. */
typedef struct seen_exc { unsigned n; uam_exception e; } seen_exc;
static uam_hook_action on_exc(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    (void)cpu;
    seen_exc *s = ctx;
    s->n++;
    s->e = *e;
    return UAM_HOOK_CONTINUE;
}

/* An SMI whose handler at SMBASE + 8000 far-jumps to CODE, outside SMRAM. */
static void smi_to_code(uam_machine *m)
{
    PUT(m, SMBASE + 0x8000, 0xEA, CODE & 0xFF, CODE >> 8, 0x00, 0x00);   /* jmp 0000:CODE */
    PUT(m, CODE, SPIN);
    uam_machine_cpu(m, 0)->pc = CODE;
    line(m, UAM_X86_IRQ_SMI, 1);
    CHECK(take(m) && uam_machine_cpu(m, 0)->pc == SMBASE + 0x8000, "SMI");
    line(m, UAM_X86_IRQ_SMI, 0);
}

static void smrr_over_smbase(uam_machine *m)
{
    CHECK(x86_wrmsr(uam_machine_cpu(m, 0), MSR_SMRR_PHYSBASE, SMBASE | 6) == UAM_OK, "SMRR base");
    CHECK(x86_wrmsr(uam_machine_cpu(m, 0), MSR_SMRR_PHYSMASK, 0x000FFFFFFFFF0000ull | 0x800) == UAM_OK, "SMRR mask, valid");
}

static void test_smm_code_chk(bool jit)
{
    seen_exc seen = { 0 };
    uint64_t v = 0;
    /* without the feature the MSRs are not the core's */
    uam_machine *m = machine(NULL, jit);
    CHECK(x86_rdmsr(uam_machine_cpu(m, 0), MSR_SMM_MCA_CAP, &v) == UAM_OK && v == 0, "no feature: 17Dh is storage");
    tm_free(m);

    /* Intel's check: a fetch outside SMRR in SMM, CR4.MCE clear: shutdown */
    m = machine(NULL, jit);
    uam_exec_add_exc_hook(uam_machine_exec(m, 0), on_exc, &seen);
    uam_x86_cpuid_info id;
    uam_x86_get_cpuid(uam_machine_hart(m, 0), &id);
    id.features |= UAM_X86_FEAT_SMM_CODE_CHK;
    uam_x86_set_cpuid(uam_machine_hart(m, 0), &id);
    CHECK(gp(m, x86_rdmsr(uam_machine_cpu(m, 0), MSR_SMM_MCA_CAP, &v)), "MSR_SMM_MCA_CAP outside SMM: #GP");
    CHECK(gp(m, x86_wrmsr(uam_machine_cpu(m, 0), MSR_SMM_FEATURE_CONTROL, 4)), "MSR_SMM_FEATURE_CONTROL outside SMM: #GP");
    smi_to_code(m);
    EQ64(msr(m, MSR_SMM_MCA_CAP), 1ull << 58, "SMM_Code_Access_Chk reported");
    CHECK(gp(m, x86_wrmsr(uam_machine_cpu(m, 0), MSR_SMM_MCA_CAP, 0)), "MSR_SMM_MCA_CAP is read-only");
    smrr_over_smbase(m);
    CHECK(gp(m, x86_wrmsr(uam_machine_cpu(m, 0), MSR_SMM_FEATURE_CONTROL, 2)), "a reserved bit: #GP");
    CHECK(x86_wrmsr(uam_machine_cpu(m, 0), MSR_SMM_FEATURE_CONTROL, SMM_FC_CODE_CHK_EN | SMM_FC_LOCK) == UAM_OK,
          "SMM_Code_Chk_En, locked");
    CHECK(gp(m, x86_wrmsr(uam_machine_cpu(m, 0), MSR_SMM_FEATURE_CONTROL, 0)), "locked: #GP");
    CHECK(uam_machine_cpu(m, 0)->priv & X86_PRIV_SMMCHK, "the check re-keys SMM code");
    uam_machine_run(m, 10);
    CHECK(st(m)->shutdown && uam_machine_cpu(m, 0)->waiting, "the fetch at CODE: a machine check, CR4.MCE clear: shutdown");
    EQ64(uam_machine_cpu(m, 0)->pc, CODE, "at the fetch outside SMRAM");
    CHECK(seen.n == 1 && seen.e.kind == UAM_EXC_FETCH_FAULT && seen.e.cause == X86_XF_SMM_CODE &&
          seen.e.pc == CODE, "the hook sees a FETCH_FAULT with the SMM-code cause (n=%u kind=%d)",
          seen.n, (int)seen.e.kind);
    tm_free(m);

    /* ... CR4.MCE set: #MC, through a vector inside SMRAM; a second one shuts down */
    m = machine(NULL, jit);
    uam_x86_get_cpuid(uam_machine_hart(m, 0), &id);
    id.features |= UAM_X86_FEAT_SMM_CODE_CHK;
    uam_x86_set_cpuid(uam_machine_hart(m, 0), &id);
    smi_to_code(m);
    smrr_over_smbase(m);
    CHECK(x86_wrmsr(uam_machine_cpu(m, 0), MSR_SMM_FEATURE_CONTROL, SMM_FC_CODE_CHK_EN) == UAM_OK, "SMM_Code_Chk_En");
    sysw(m, X86_SR_CR4, CR4_MCE);
    wr(m, 4 * X86_EXC_MC, 4, (SMBASE >> 4) << 16 | 0x9000);   /* IVT: SMBASE>>4 : 9000 */
    PUT(m, SMBASE + 0x9000, SPIN);
    setgpr(m, X86_RSP, 0x8000);
    uam_machine_run(m, 10);
    CHECK(!st(m)->shutdown, "CR4.MCE: no shutdown");
    EQ64(uam_machine_cpu(m, 0)->pc, SMBASE + 0x9000, "#MC delivered (to the handler in SMRAM)");
    EQ64(msr(m, MSR_MCG_STATUS), MCG_MCIP | MCG_EIPV, "MCG_STATUS: MCIP, EIPV, not restartable");
    wr(m, 4 * X86_EXC_MC, 4, handler(X86_EXC_MC));      /* the next #MC's handler is outside */
    PUT(m, SMBASE + 0x9000, 0xEA, CODE & 0xFF, CODE >> 8, 0x00, 0x00);
    uam_cpu_xlate_changed(uam_machine_cpu(m, 0));
    uam_machine_cpu(m, 0)->pc = SMBASE + 0x9000;
    uam_machine_run(m, 10);
    CHECK(st(m)->shutdown, "a machine check during MCIP: shutdown");
    tm_free(m);

    /* the board's confinement (AMD map, no hardware check): SMRAM = TSeg */
    m = machine(NULL, jit);
    seen = (seen_exc){ 0 };
    uam_exec_add_exc_hook(uam_machine_exec(m, 0), on_exc, &seen);
    uam_x86_set_smm_map(uam_machine_hart(m, 0), UAM_X86_SMM_MAP_AMD64);
    uam_x86_set_smm_confine(uam_machine_hart(m, 0), true);
    smi_to_code(m);
    uam_machine_run(m, 10);
    CHECK(!st(m)->shutdown && uam_machine_cpu(m, 0)->pc == CODE && seen.n == 0,
          "confinement without a TSeg/SMRR: nothing to check against");
    tm_free(m);

    m = machine(NULL, jit);
    seen = (seen_exc){ 0 };
    uam_exec_add_exc_hook(uam_machine_exec(m, 0), on_exc, &seen);
    uam_x86_set_smm_map(uam_machine_hart(m, 0), UAM_X86_SMM_MAP_AMD64);
    uam_x86_set_smm_confine(uam_machine_hart(m, 0), true);
    CHECK(x86_wrmsr(uam_machine_cpu(m, 0), MSR_AMD_SMM_ADDR, SMBASE & ~0x1FFFFull) == UAM_OK, "TSeg base");
    CHECK(x86_wrmsr(uam_machine_cpu(m, 0), MSR_AMD_SMM_MASK, 0x000FFFFFFFFE0000ull | SMMMASK_TVALID) == UAM_OK, "TSeg 128 KiB");
    smi_to_code(m);
    CHECK(uam_machine_cpu(m, 0)->priv & X86_PRIV_SMMCHK, "confinement: SMM code re-keyed");
    uam_machine_run(m, 10);
    CHECK(st(m)->shutdown && uam_machine_cpu(m, 0)->pc == CODE, "confinement: the fetch at CODE shuts the hart down");
    CHECK(seen.n == 1 && seen.e.kind == UAM_EXC_FETCH_FAULT && seen.e.cause == X86_XF_SMM_CODE,
          "confinement: the hook sees it");
    tm_free(m);
}

/* RSM with a saved state no processor could be in: shutdown, nothing restored.
 * Each field is { offset from SMBASE, size, value }. */
typedef struct ss_field { unsigned off, size; uint64_t val; } ss_field;
#define FIELDS(...) (const ss_field[]){ __VA_ARGS__ }, sizeof((const ss_field[]){ __VA_ARGS__ }) / sizeof(ss_field)

static void rsm_bad(bool jit, uam_x86_smm_map map, const ss_field *f, size_t n, const char *what)
{
    plat p;
    uam_machine *m = machine(&p, jit);
    uam_x86_set_smm_map(uam_machine_hart(m, 0), map);
    prot32(m);
    PUT(m, CODE, SPIN);
    PUT(m, SMBASE + 0x8000, 0x0F, 0xAA);   /* rsm */
    setgpr(m, X86_RAX, 0x1234);
    uam_machine_cpu(m, 0)->pc = CODE;
    line(m, UAM_X86_IRQ_SMI, 1);
    CHECK(take(m), "%s: SMI", what);
    for (size_t i = 0; i < n; i++)
        wr(m, SMBASE + f[i].off, f[i].size, f[i].val);
    wr(m, SMBASE + (map == UAM_X86_SMM_MAP_AMD64 ? 0xFFF8 : 0xFF5C), 8, 0x5678);   /* saved RAX */
    uam_machine_run(m, 1);
    CHECK(st(m)->shutdown && uam_machine_cpu(m, 0)->waiting, "%s: RSM shuts down", what);
    CHECK(st(m)->in_smm && p.smm_off == 0, "%s: still in SMM, SMIACT# on", what);
    EQ64(uam_machine_cpu(m, 0)->pc, SMBASE + 0x8000, "the hart stays at the RSM");
    EQ64(gpr(m, X86_RAX), 0x1234, "nothing restored");
    tm_free(m);
}

static void test_rsm_checks(bool jit)
{
    const uam_x86_smm_map I = UAM_X86_SMM_MAP_INTEL64, A = UAM_X86_SMM_MAP_AMD64;
    const uint64_t pe = CR0_ET | CR0_PE, lm = EFER_LME | EFER_LMA;
    /* Intel offsets: CR0 FFF8, CR4 FE40, EFER FFE0, CS's hidden attributes FC1C (core layout) */
    rsm_bad(jit, I, FIELDS({ 0xFFF8, 8, CR0_ET | CR0_PG }), "Intel: CR0.PG without PE");
    rsm_bad(jit, I, FIELDS({ 0xFFF8, 8, pe | CR0_NW }), "Intel: CR0.NW without CD");
    rsm_bad(jit, I, FIELDS({ 0xFFF8, 8, pe | 1ull << 32 }), "Intel: CR0 upper bits");
    rsm_bad(jit, I, FIELDS({ 0xFE40, 4, 1u << 15 }), "Intel: reserved CR4 bit 15");
    rsm_bad(jit, I, FIELDS({ 0xFE40, 4, 1u << 26 }), "Intel: reserved CR4 bit 26");
    rsm_bad(jit, I, FIELDS({ 0xFE40, 4, CR4_VME }), "Intel: CR4.VME, which CPUID does not report");
    rsm_bad(jit, A, FIELDS({ 0xFF48, 8, CR4_OSXSAVE }), "AMD: CR4.OSXSAVE without XSAVE");
    rsm_bad(jit, I, FIELDS({ 0xFFE0, 8, EFER_LMA }), "Intel: EFER.LMA without LME and PG");
    rsm_bad(jit, I, FIELDS({ 0xFFE0, 8, 1u << 2 }), "Intel: a reserved EFER bit");
    rsm_bad(jit, I, FIELDS({ 0xFFF8, 8, pe | CR0_PG }, { 0xFFE0, 8, lm }, { 0xFE40, 4, 0 }),
            "Intel: long mode without CR4.PAE");
    rsm_bad(jit, I, FIELDS({ 0xFFF8, 8, pe | CR0_PG }, { 0xFFE0, 8, EFER_LME }, { 0xFE40, 4, CR4_PAE }),
            "Intel: LME and PG without LMA");
    rsm_bad(jit, I, FIELDS({ 0xFFF8, 8, pe | CR0_PG }, { 0xFFE0, 8, lm }, { 0xFE40, 4, CR4_PAE },
                           { 0xFC1C, 2, SEGA_P | SEGA_S | 0xB | SEGA_L | SEGA_DB }),
            "Intel: CS.L and CS.D in long mode");
    /* AMD offsets: CR0 FF58, CR4 FF48, EFER FED0, CS attributes FE12 (AMD's packing: L 9, D 10) */
    rsm_bad(jit, A, FIELDS({ 0xFF58, 8, CR0_ET | CR0_PG }), "AMD: CR0.PG without PE");
    rsm_bad(jit, A, FIELDS({ 0xFF48, 8, 1ull << 40 }), "AMD: reserved CR4 bit 40");
    rsm_bad(jit, A, FIELDS({ 0xFED0, 8, lm }), "AMD: EFER.LMA with CR0.PG clear");
    rsm_bad(jit, A, FIELDS({ 0xFF58, 8, pe | CR0_PG }, { 0xFED0, 8, lm }, { 0xFF48, 8, CR4_PSE }),
            "AMD: long mode without CR4.PAE");
    rsm_bad(jit, A, FIELDS({ 0xFF58, 8, pe | CR0_PG }, { 0xFED0, 8, lm }, { 0xFF48, 8, CR4_PAE },
                           { 0xFE12, 2, 0x9B | 0x600 }),
            "AMD: CS.L and CS.D in long mode");
}

/* MSR_SMM_BLOCKED / MSR_SMM_DELAYED: the package's processors that hold an SMI. */
static void test_smm_blocked(void)
{
    uint64_t v = 0;
    uam_machine *m0 = machine(NULL, false);
    uam_machine *m1 = machine(NULL, false);
    uam_hart *const pkg[] = { uam_machine_hart(m0, 0), uam_machine_hart(m1, 0) };
    CHECK(uam_x86_set_package(pkg, 2) == UAM_OK, "a package of two");
    uam_machine_hart(m1, 0)->arch_id = 1;
    uam_machine_reset(m1, 0xFFFFFFF0u);        /* processor 1 waits for a startup IPI */
    st(m0)->in_smm = true;
    CHECK(x86_rdmsr(uam_machine_cpu(m0, 0), MSR_SMM_BLOCKED, &v) == UAM_OK && v == 0, "no feature: 4E3h is storage");
    uam_x86_cpuid_info id;
    uam_x86_get_cpuid(uam_machine_hart(m0, 0), &id);
    id.features |= UAM_X86_FEAT_SMM_BLOCKED;
    uam_x86_set_cpuid(uam_machine_hart(m0, 0), &id);
    EQ64(msr(m0, MSR_SMM_BLOCKED), 2, "processor 1 blocks SMIs");
    EQ64(msr(m0, MSR_SMM_DELAYED), 0, "none delayed");
    EQ64(msr(m0, MSR_SMM_MCA_CAP), 1ull << 59, "LONG_FLOW_INDICATION, no code check");
    CHECK(gp(m0, x86_wrmsr(uam_machine_cpu(m0, 0), MSR_SMM_BLOCKED, 0)), "read-only");
    uam_x86_sipi(uam_machine_hart(m1, 0), 0x10);
    CHECK(take(m1), "processor 1 started");
    EQ64(msr(m0, MSR_SMM_BLOCKED), 0, "then none blocks");
    st(m0)->in_smm = false;
    CHECK(gp(m0, x86_rdmsr(uam_machine_cpu(m0, 0), MSR_SMM_BLOCKED, &v)), "outside SMM: #GP");
    uam_machine_reset(m0, CODE);
    st(m0)->in_smm = true;
    EQ64(msr(m0, MSR_SMM_BLOCKED), 0, "the package survives RESET");
    st(m0)->in_smm = false;
    tm_free(m1);
    tm_free(m0);
}

/* CR4's bits follow CPUID: a feature's bit is reserved when CPUID does not report it.
 * CR4.DE: DR4/DR5 are #UD instead of aliases of DR6/DR7. */
static void test_cr4_valid(void)
{
    plat p;
    uam_machine *m = machine(&p, false);
    uam_cpu *c = uam_machine_cpu(m, 0);
    uint32_t r[4];
    uint64_t v = 0;
    x86_cpuid(c, 1, 0, r);
    CHECK((r[3] & (1u << 2 | 1u << 7)) == (1u << 2 | 1u << 7) && !(r[3] & 1u << 1), "CPUID: DE and MCE, no VME");
    EQ64(x86_cr4_valid(c), CR4_TSD | CR4_DE | CR4_PSE | CR4_PAE | CR4_MCE | CR4_PGE | CR4_PCE |
                           CR4_OSFXSR | CR4_OSXMMEXCPT, "the reference processor's CR4 bits");
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_write(c, X86_SR_CR4, CR4_DE | CR4_PAE | CR4_MCE | CR4_OSFXSR | CR4_OSXMMEXCPT) == UAM_OK,
          "CR4 = 0x668, as AMD firmware sets it");
    CHECK(gp(m, uam_machine_cpu(m, 0)->isa->sysreg_write(c, X86_SR_CR4, CR4_VME)), "CR4.VME without VME: #GP");
    CHECK(gp(m, uam_machine_cpu(m, 0)->isa->sysreg_write(c, X86_SR_CR4, CR4_OSXSAVE)), "CR4.OSXSAVE without XSAVE: #GP");
    CHECK(gp(m, uam_machine_cpu(m, 0)->isa->sysreg_write(c, X86_SR_CR4, 1u << 15)), "CR4 bit 15: #GP");
    CHECK(gp(m, uam_machine_cpu(m, 0)->isa->sysreg_write(c, X86_SR_CR4, CR4_SMEP)), "CR4.SMEP without SMEP: #GP");
    EQ64(sysr(m, X86_SR_CR4), CR4_DE | CR4_PAE | CR4_MCE | CR4_OSFXSR | CR4_OSXMMEXCPT, "CR4 unchanged by them");
    p.leaf7_ebx = 1u << 7;   /* the board reports SMEP */
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_write(c, X86_SR_CR4, CR4_SMEP) == UAM_OK, "the board's CPUID adds SMEP: allowed");
    /* CR4.DE */
    sysw(m, X86_SR_CR4, 0);
    sysw(m, X86_SR_DR5, 0x455);
    EQ64(sysr(m, X86_SR_DR7), 0x455, "DE clear: DR5 is DR7");
    sysw(m, X86_SR_DR6, 0xFFFF0FF1);
    EQ64(sysr(m, X86_SR_DR4), 0xFFFF0FF1, "DE clear: DR4 is DR6");
    sysw(m, X86_SR_CR4, CR4_DE);
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_read(c, X86_SR_DR4, &v) == UAM_ERR_FAULT && st(m)->pend_vec == X86_EXC_UD,
          "DE set: DR4 is #UD");
    st(m)->pend_valid = false;
    CHECK(uam_machine_cpu(m, 0)->isa->sysreg_write(c, X86_SR_DR5, 1) == UAM_ERR_FAULT && st(m)->pend_vec == X86_EXC_UD,
          "DE set: DR5 is #UD");
    st(m)->pend_valid = false;
    tm_free(m);
}

static void test_cpuid(void)
{
    uam_machine *m = machine(NULL, false);
    uint32_t r[4];
    char s[13] = { 0 };
    x86_cpuid(uam_machine_cpu(m, 0), 0, 0, r);
    memcpy(s, &r[1], 4); memcpy(s + 4, &r[3], 4); memcpy(s + 8, &r[2], 4);
    CHECK(strcmp(s, "UAMx86RefCPU") == 0, "default vendor: %s", s);
    EQ64(r[0], 0xB, "max leaf");
    x86_cpuid(uam_machine_cpu(m, 0), 1, 0, r);
    EQ64(r[0], 0x600, "default signature: family 6");
    CHECK(!(r[3] & 1u << 28) && !(r[2] & 1u << 21), "one processor: no HTT, no x2APIC");
    CHECK((r[3] & (1u << 25 | 1u << 26)) == (1u << 25 | 1u << 26) && (r[2] & 1u << 30), "SSE SSE2 RDRAND");
    x86_cpuid(uam_machine_cpu(m, 0), 0x80000008, 0, r);
    EQ64(r[0], 39 | 48u << 8, "39 physical, 48 linear address bits");
    x86_cpuid(uam_machine_cpu(m, 0), 0x80000001, 0, r);
    EQ64(r[3] & (1u << 29 | 1u << 20), 1u << 29 | 1u << 20, "LM and NX");

    uam_x86_cpuid_info id = { .signature = 0x00A20F10, .logical_cpus = 6, .phys_addr_bits = 48,
                              .initial_apic_id = 5, .features = UAM_X86_FEAT_X2APIC | UAM_X86_FEAT_TSC_DEADLINE };
    memcpy(id.vendor, "AuthenticAMDxxxx", 12);
    strcpy(id.brand, "A brand string of more than sixteen characters");
    uam_x86_set_cpuid(uam_machine_hart(m, 0), &id);
    x86_cpuid(uam_machine_cpu(m, 0), 0, 0, r);
    memcpy(s, &r[1], 4); memcpy(s + 4, &r[3], 4); memcpy(s + 8, &r[2], 4);
    CHECK(strcmp(s, "AuthenticAMD") == 0, "the board's vendor: %s", s);
    x86_cpuid(uam_machine_cpu(m, 0), 1, 0, r);
    EQ64(r[0], 0x00A20F10, "the board's signature");
    EQ64(r[1] >> 16, 5u << 8 | 6, "EBX: initial APIC id 5, 6 logical processors");
    CHECK((r[3] & 1u << 28) && (r[2] & 1u << 21) && (r[2] & 1u << 24), "HTT, x2APIC, TSC-deadline");
    x86_cpuid(uam_machine_cpu(m, 0), 0xB, 1, r);
    CHECK(r[0] == 3 && r[1] == 6 && r[3] == 5, "leaf B level 1: shift 3, 6 processors, x2APIC id 5");
    x86_cpuid(uam_machine_cpu(m, 0), 0x80000003, 0, r);
    CHECK(memcmp(r, "f more than sixt", 16) == 0, "brand, the second 16 characters");
    x86_cpuid(uam_machine_cpu(m, 0), 0x80000008, 0, r);
    EQ64(r[0] & 0xFF, 48, "the board's physical address width");
    tm_free(m);
}

/* ---- ports and A20M# ---------------------------------------------------------------- */

static void test_ports_a20(bool jit)
{
    uam_machine *m = machine(NULL, jit);
    wr(m, uam_x86_pio(0x3F8), 1, 0xA5);
    PUT(m, CODE, 0xB0, 0x5A, 0xE6, 0x80,              /* mov al, 5Ah; out 80h, al */
                  0xBA, 0xF8, 0x03, 0xEC, SPIN);        /* mov dx, 3F8h; in al, dx */
    run(m, CODE, 10);
    EQ64(rd(m, uam_x86_pio(0x80), 1), 0x5A, "OUT 80h: the aperture + 80h");
    EQ64(gpr(m, X86_RAX) & 0xFF, 0xA5, "IN from 3F8h");

    /* A20M# */
    wr(m, 0x000010, 1, 0x11);
    wr(m, 0x100010, 1, 0x22);
    PUT(m, CODE, 0xB8, 0xFF, 0xFF, 0x8E, 0xD8, 0xA0, 0x20, 0x00, SPIN);   /* mov ds, FFFFh; mov al, [20h] */
    run(m, CODE, 10);
    EQ64(gpr(m, X86_RAX) & 0xFF, 0x22, "FFFF:0020 is 100010h");
    line(m, UAM_X86_IRQ_A20M, 1);
    run(m, CODE, 10);
    EQ64(gpr(m, X86_RAX) & 0xFF, 0x11, "with A20M#, 000010h");
    st(m)->in_smm = true;
    x86_update_priv(uam_machine_cpu(m, 0));
    CHECK(!(uam_machine_cpu(m, 0)->priv & X86_PRIV_A20M), "A20M# is ignored in SMM");
    st(m)->in_smm = false;
    line(m, UAM_X86_IRQ_A20M, 0);
    x86_update_priv(uam_machine_cpu(m, 0));
    tm_free(m);

    /* in 64-bit mode with paging the ports are still physical */
    m = machine(NULL, jit);
    long64(m);
    PUT(m, CODE, 0xB0, 0x77, 0xE6, 0x81, SPIN);
    run(m, CODE, 10);
    EQ64(rd(m, uam_x86_pio(0x81), 1), 0x77, "64-bit OUT 81h, paging on");
    tm_free(m);
}

/* ---- the "msr" register space ------------------------------------------------------- */

/* RDMSR and WRMSR reach the board's device in the hart's "msr" space; an MSR nothing maps
 * takes the policy (store, then #GP); the space is refused after sealing and under
 * another name, and holds no memory. */
static void test_msr_space(bool jit)
{
    plat p;
    uam_machine *m = machine(&p, jit);
    uam_hart *h = uam_machine_hart(m, 0);
    uam_space *msr = uam_hart_reg_space(h, "msr");
    CHECK(msr && !strcmp(uam_brick_name(&msr->brick), "hart0.msr"), "the msr space is hart0.msr");
    CHECK(uam_hart_reg_space(h, "spr") == NULL, "x86 has no spr space");
    CHECK(uam_space_map_ram(msr, "ram", 0, 0x1000) == UAM_ERR_INVALID, "no RAM in a register space");
    PUT(m, CODE, 0x0F, 0x32,                 /* rdmsr */
                 0x0F, 0x30, SPIN);          /* wrmsr (EAX, EDX as read) */
    setgpr(m, X86_RCX, 0xC0DE);
    run(m, CODE, 10);
    EQ64(gpr(m, X86_RAX), 0xFEED, "RDMSR: the device's value in EAX");
    EQ64(gpr(m, X86_RDX), 0, "and EDX");
    EQ64(p.wr_val, 0xFEED, "WRMSR: the device took EDX:EAX");
    CHECK(p.msr_accesses == 2 && p.msr_by_hart, "two accesses, each by hart0 (%u)", p.msr_accesses);

    /* past the device: nothing mapped, the store policy, then #GP */
    PUT(m, CODE, 0x0F, 0x30,                 /* wrmsr */
                 0x31, 0xC0,                 /* xor eax, eax */
                 0x0F, 0x32, SPIN);          /* rdmsr */
    setgpr(m, X86_RCX, 0x10000);
    setgpr(m, X86_RAX, 0x55);
    setgpr(m, X86_RDX, 0);
    run(m, CODE, 10);
    EQ64(gpr(m, X86_RAX), 0x55, "an unmapped MSR is stored and read back");
    EQ64(p.msr_accesses, 2, "the device was not asked");
    uam_x86_set_msr_policy(h, UAM_X86_MSR_GP, false);
    PUT(m, CODE, 0x0F, 0x32, SPIN);
    setgpr(m, X86_RCX, 0x10001);
    run(m, CODE, 10);
    EQ64(uam_machine_cpu(m, 0)->pc, handler(13), "the #GP policy: an unmapped MSR faults");

    /* A watch on the msr space (physical: MSR n at 8 n) sees the hart's RDMSR and WRMSR. */
    char gerr[160];
    uam_machine_set_guard_log(m, NULL);
    uam_guard_spec gs = { .addr = 0xC0DE * 8, .len = 8, .phys = true, .dir = UAM_GUARD_RW,
                          .action = UAM_GUARD_LOG };
    uam_instrument *msr_guards = uam_guard_set_create(m, "msr-guards", uam_space_brick(msr));
    CHECK(uam_guard_add(msr_guards, &gs, gerr, sizeof(gerr)) > 0, "a watch on the msr space: %s",
          gerr);
    gs.phys = false;
    CHECK(uam_guard_add(msr_guards, &gs, gerr, sizeof(gerr)) < 0,
          "a virtual range on a register space is refused");
    const uint64_t hits0 = uam_machine_guard_hits(m);
    PUT(m, CODE, 0x0F, 0x32, 0x0F, 0x30, SPIN);   /* rdmsr ; wrmsr */
    setgpr(m, X86_RCX, 0xC0DE);
    run(m, CODE, 10);
    const uam_guard_hit *gh = uam_machine_guard_last_hit(m);
    CHECK(uam_machine_guard_hits(m) - hits0 == 2 && gh && gh->is_write && gh->paddr == 0xC0DE * 8,
          "the watch saw both (%llu)", (unsigned long long)(uam_machine_guard_hits(m) - hits0));
    uam_instrument_remove(msr_guards);
    tm_free(m);

    m = machine(NULL, jit);
    CHECK(uam_hart_reg_space(uam_machine_hart(m, 0), "msr") == NULL, "after sealing a new space is refused");
    PUT(m, CODE, 0x0F, 0x30, 0x0F, 0x32, SPIN);
    setgpr(m, X86_RCX, 0xC0DE);
    setgpr(m, X86_RAX, 9);
    run(m, CODE, 10);
    EQ64(gpr(m, X86_RAX), 9, "no msr space: the policy alone");
    tm_free(m);
}

/* ---- the access state a device sees ------------------------------------------------- */

typedef struct seen_dev {
    uam_device dev;
    unsigned   n;
    unsigned   attrs;     /* the last access's */
    bool       by_hart;
} seen_dev;

static seen_dev the_seen;

static uam_status seen_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    const uam_access *a = uam_device_access(d);
    the_seen.n++;
    the_seen.attrs = a ? a->attrs : 0;
    the_seen.by_hart = a && a->master && uam_brick_kind(a->master) == UAM_KIND_HART;
    *val = 0x5E;
    return UAM_OK;
}

static const uam_device_ops seen_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-seen", .flags = UAM_BRICK_STATELESS },
    .impl_min = 1, .impl_max = 1, .read = seen_read,
};

#define SEEN_PORT 0x90

static void map_seen(uam_machine *m)
{
    uam_device_init(&the_seen.dev, &seen_ops, "seen");
    CHECK(uam_space_map_device(uam_machine_space(m), &the_seen.dev, uam_x86_pio(SEEN_PORT), 1,
                               &(uam_map_attrs){ .prio = 1 }) == UAM_OK, "map the device over port 90h");
}

/* IN from a device outside SMM and in SMM: UAM_ACC_SECURE only in SMM; then from ring 0
 * and from ring 3: UAM_ACC_USER only in ring 3. */
static void test_access_state(bool jit)
{
    plat p;
    the_seen = (seen_dev){ 0 };
    pre_seal = map_seen;
    uam_machine *m = machine(&p, jit);
    pre_seal = NULL;
    PUT(m, CODE, 0xE4, SEEN_PORT, SPIN);                  /* in al, 90h */
    PUT(m, SMBASE + 0x8000, 0xE4, SEEN_PORT, SPIN);
    run(m, CODE, 10);
    CHECK(the_seen.n == 1 && the_seen.by_hart && !(the_seen.attrs & (UAM_ACC_SECURE | UAM_ACC_USER)),
          "outside SMM: the hart, neither secure nor user (n %u attrs %#x)", the_seen.n, the_seen.attrs);
    EQ64(gpr(m, X86_RAX) & 0xFF, 0x5E, "IN read the device");
    line(m, UAM_X86_IRQ_SMI, 1);
    CHECK(wake(m) && take(m), "SMI taken");
    uam_machine_run(m, 10);
    CHECK(the_seen.n == 2 && the_seen.by_hart && (the_seen.attrs & UAM_ACC_SECURE)
          && !(the_seen.attrs & UAM_ACC_USER), "in SMM: UAM_ACC_SECURE (n %u attrs %#x)", the_seen.n,
          the_seen.attrs);
    tm_free(m);

    /* 64-bit mode with IOPL 3: the same IN from ring 0, then from ring 3 */
    the_seen = (seen_dev){ 0 };
    pre_seal = map_seen;
    m = machine(NULL, jit);
    pre_seal = NULL;
    long64(m);
    PUT(m, CODE, 0xE4, SEEN_PORT, SPIN);                  /* in al, 90h (IOPL 3) */
    x86_set_rflags(uam_machine_cpu(m, 0), x86_get_rflags(uam_machine_cpu(m, 0)) | 3u << 12);
    load(m, X86_SEG_CS, CS64);
    load(m, X86_SEG_SS, DS32);
    run(m, CODE, 10);
    CHECK(the_seen.n == 1 && !(the_seen.attrs & UAM_ACC_USER), "ring 0: not user (attrs %#x)",
          the_seen.attrs);
    load(m, X86_SEG_CS, UCS64);
    load(m, X86_SEG_SS, UDS);
    setgpr(m, X86_RSP, USTACK);
    run(m, CODE, 10);
    CHECK(the_seen.n == 2 && the_seen.by_hart && (the_seen.attrs & UAM_ACC_USER)
          && !(the_seen.attrs & UAM_ACC_SECURE), "ring 3: UAM_ACC_USER (n %u attrs %#x)", the_seen.n,
          the_seen.attrs);
    tm_free(m);
}

/* ---- the debugger view, the dump, snapshots ----------------------------------------- */

static void test_gdb(void)
{
    uam_machine *m = machine(NULL, false);
    const uam_gdb_arch *g = uam_machine_cpu(m, 0)->isa->gdb;
    CHECK(g && g->n_regs == 40 && g->reg_bytes == 8, "40 registers of 8 bytes");
    CHECK(strstr(g->target_xml, "<architecture>i386:x86-64</architecture>"), "target description");
    uint64_t v = 0;
    setgpr(m, X86_RBX, 0xB0B0);
    setgpr(m, X86_RSP, 0x5555);
    setgpr(m, X86_R13, 0x1313);
    CHECK(g->read_reg(uam_machine_cpu(m, 0), 1, &v) && v == 0xB0B0, "gdb 1 is rbx");
    CHECK(g->read_reg(uam_machine_cpu(m, 0), 7, &v) && v == 0x5555, "gdb 7 is rsp");
    CHECK(g->read_reg(uam_machine_cpu(m, 0), 13, &v) && v == 0x1313, "gdb 13 is r13");
    x86_seg_set_real(uam_machine_cpu(m, 0), X86_SEG_CS, 0x1000);
    uam_machine_cpu(m, 0)->pc = 0x10123;
    CHECK(g->read_reg(uam_machine_cpu(m, 0), 16, &v) && v == 0x10123, "gdb rip is the linear pc");
    CHECK(g->read_reg(uam_machine_cpu(m, 0), 18, &v) && v == 0x1000, "gdb 18 is cs");
    CHECK(g->read_reg(uam_machine_cpu(m, 0), 17, &v) && v == 2, "eflags");
    CHECK(g->read_reg(uam_machine_cpu(m, 0), 32, &v) && v == 0x37F, "fctrl");
    CHECK(!g->read_reg(uam_machine_cpu(m, 0), 40, &v), "no register 40");
    CHECK(g->write_reg(uam_machine_cpu(m, 0), 3, 0xD0D0) && gpr(m, X86_RDX) == 0xD0D0, "gdb write rdx");
    CHECK(g->write_reg(uam_machine_cpu(m, 0), 17, 0x246) && flags(m) == 0x246, "gdb write eflags");
    CHECK(!g->write_reg(uam_machine_cpu(m, 0), 18, 0x2000), "selectors are not written");
    /* st(i) is relative to TOP */
    uam_cpu_reg_write(uam_machine_cpu(m, 0), X86_OFF_FSW, 16, 3u << 11);
    static const uint8_t one[10] = { 0, 0, 0, 0, 0, 0, 0, 0x80, 0xFF, 0x3F };   /* 1.0 */
    uint8_t buf[10];
    CHECK(g->write_wide(uam_machine_cpu(m, 0), 24 + 1, one), "write st1");
    CHECK(st(m)->fpr[4].m == 1ull << 63 && st(m)->fpr[4].se == 0x3FFF, "st1 is physical register 4");
    CHECK(g->read_wide(uam_machine_cpu(m, 0), 24 + 1, buf) && memcmp(buf, one, 10) == 0, "read st1");
    CHECK(!g->read_wide(uam_machine_cpu(m, 0), 32, buf), "fctrl is not wide");

    char *out = NULL;
    size_t len = 0;
    FILE *f = open_memstream(&out, &len);
    uam_machine_cpu(m, 0)->isa->dump_state(uam_machine_cpu(m, 0), f);
    st(m)->in_smm = true;
    uam_machine_cpu(m, 0)->isa->dump_state(uam_machine_cpu(m, 0), f);
    st(m)->in_smm = false;
    fclose(f);
    CHECK(out && strstr(out, "rip=0000000000000123") && strstr(out, "cs=1000 base=0000000000010000"),
          "dump: rip and CS");
    CHECK(out && strstr(out, "cr0=60000010"), "dump: CR0");
    CHECK(out && strstr(out, " SMM\n"), "dump: SMM");
    free(out);
    tm_free(m);
}

static void test_snapshot(void)
{
    uam_machine *m = machine(NULL, false);
    prot32(m);
    uam_cpu *c = uam_machine_cpu(m, 0);
    sysw(m, X86_SR_CR3, 0x55000);
    sysw(m, X86_SR_CR4, CR4_PSE | CR4_OSFXSR);
    sysw(m, X86_SR_CR2, 0xDEAD0000);
    sysw(m, X86_SR_CR8, 9);
    sysw(m, X86_SR_DR0, 0x4444);
    CHECK(x86_wrmsr(c, MSR_EFER, EFER_SCE | EFER_NXE) == UAM_OK, "EFER");
    CHECK(x86_wrmsr(c, MSR_LSTAR, 0xFFFF800012345678ull) == UAM_OK, "LSTAR");
    CHECK(x86_wrmsr(c, MSR_TSC_AUX, 3) == UAM_OK, "TSC_AUX");
    CHECK(x86_wrmsr(c, MSR_TSC, 77777) == UAM_OK, "TSC");
    CHECK(x86_wrmsr(c, 0x4321, 0x99) == UAM_OK, "a stored MSR");
    CHECK(x86_ltr(c, TSSSEL) == UAM_OK, "ltr");
    st(m)->smbase = 0x70000;
    st(m)->smm_addr = 0x200000;                                 /* SMRAM protection */
    st(m)->smm_mask = TSEG_MASK | SMMMASK_TVALID;
    st(m)->hwcr = HWCR_SMMLOCK;
    st(m)->smm_fc = SMM_FC_LOCK;
    st(m)->mcg_status = MCG_MCIP;
    uam_x86_set_smram_window(uam_cpu_hart(c), 3, 0x200000, 0x100000, UAM_X86_SMRAM_DATA_CLOSED);
    st(m)->fpr[5] = uam_fp_x80(0x4000, 0xC000000000000000ull);
    st(m)->fpu_ip = 0x1234;                                     /* FNSTENV's FIP, FDP, FOP */
    st(m)->fpu_dp = 0x5678;
    st(m)->fpu_op = 0x5D9;
    line(m, UAM_X86_IRQ_A20M, 1);
    line(m, UAM_X86_IRQ_NMI, 1);
    const unsigned priv = uam_machine_cpu(m, 0)->priv;
    const uint64_t tsc = msr(m, MSR_TSC);

    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "take");

    uam_machine_reset(m, CODE);
    CHECK(x86_wrmsr(c, 0x4321, 0) == UAM_OK, "clobber the stored MSR");
    CHECK(x86_wrmsr(c, 0x4322, 1) == UAM_OK, "and store another");
    line(m, UAM_X86_IRQ_A20M, 0);
    line(m, UAM_X86_IRQ_NMI, 0);
    st(m)->nmi_pending = false;
    uam_x86_set_smram_window(uam_cpu_hart(c), 3, 0, 0, 0);
    uam_machine_sched(m)->idle += 1000;

    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore");
    EQ64(uam_machine_cpu(m, 0)->priv, priv, "the mode recomputed: protected, A20M#");
    EQ64(sysr(m, X86_SR_CR3), 0x55000, "CR3");
    EQ64(sysr(m, X86_SR_CR4), CR4_PSE | CR4_OSFXSR, "CR4");
    EQ64(sysr(m, X86_SR_CR2), 0xDEAD0000, "CR2");
    EQ64(sysr(m, X86_SR_CR8), 9, "CR8");
    EQ64(sysr(m, X86_SR_DR0), 0x4444, "DR0");
    CHECK(sysr(m, X86_SR_GDTR_BASE) == GDT && sysr(m, X86_SR_GDTR_LIMIT) == GDT_LIMIT, "GDTR");
    CHECK(sysr(m, X86_SR_IDTR_BASE) == IDT && sysr(m, X86_SR_IDTR_LIMIT) == 256 * 8 - 1, "IDTR");
    CHECK(sysr(m, X86_SR_TR) == TSSSEL && st(m)->tr.base == TSS && st(m)->tr.limit == 0x67, "TR");
    EQ64(msr(m, MSR_EFER), EFER_SCE | EFER_NXE, "EFER");
    EQ64(msr(m, MSR_LSTAR), 0xFFFF800012345678ull, "LSTAR");
    EQ64(msr(m, MSR_TSC_AUX), 3, "TSC_AUX");
    EQ64(msr(m, MSR_TSC), tsc, "the TSC: the snapshot's time and offset");
    EQ64(msr(m, 0x4321), 0x99, "the stored MSR");
    EQ64(msr(m, 0x4322), 0, "the one stored after is gone");
    EQ64(st(m)->smbase, 0x70000, "SMBASE");
    CHECK(st(m)->smm_addr == 0x200000 && st(m)->smm_mask == (TSEG_MASK | SMMMASK_TVALID) &&
          st(m)->hwcr == HWCR_SMMLOCK && st(m)->smm_fc == SMM_FC_LOCK && st(m)->mcg_status == MCG_MCIP,
          "SMM_ADDR, SMM_MASK, HWCR, SMM feature control, MCG_STATUS");
    CHECK(st(m)->smram_win[3].base == 0x200000 && st(m)->smram_win[3].size == 0x100000 &&
          st(m)->smram_win[3].flags == UAM_X86_SMRAM_DATA_CLOSED, "an SMRAM window");
    CHECK(st(m)->fpr[5].m == 0xC000000000000000ull && st(m)->fpr[5].se == 0x4000, "x87 register 5");
    EQ64(st(m)->fpu_ip, 0x1234, "the x87 last instruction pointer");
    EQ64(st(m)->fpu_dp, 0x5678, "the x87 last operand pointer");
    EQ64(st(m)->fpu_op, 0x5D9, "the x87 last opcode");
    EQ64(uam_machine_cpu(m, 0)->isa->irq_lines(c), 1u << UAM_X86_IRQ_A20M | 1u << UAM_X86_IRQ_NMI, "the line levels");
    CHECK(take(m) && uam_machine_cpu(m, 0)->pc == handler(2), "the pending NMI, through the restored IDT");
    uam_snapshot_free(s);
    tm_free(m);
}

/* What the platform follows of the processor and no snapshot holds (the APIC's register
 * page, where IA32_APIC_BASE puts it; SMIACT#): told again by a restore that changed it,
 * as WRMSR and an SMI or RSM tell it; a restore that changed neither tells nothing. */
static void test_snapshot_platform(void)
{
    plat p;
    uam_machine *m = machine(&p, false);
    uam_cpu *c = uam_machine_cpu(m, 0);
    const uint64_t base = st(m)->apic_base;
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "take");

    CHECK(x86_wrmsr(c, MSR_APIC_BASE, 0xFED00000u | (1u << 11)) == UAM_OK, "move the APIC");
    EQ64(p.wr_val, 0xFED00000u | (1u << 11) | (base & (1u << 8)), "the board told the new base");
    st(m)->in_smm = true;   /* as an SMI leaves it (the board was not told: below) */
    const unsigned off = p.smm_off, on = p.smm_on;
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore");
    EQ64(st(m)->apic_base, base, "IA32_APIC_BASE restored");
    EQ64(p.wr_val, base, "the board told the restored base");
    CHECK(p.smm_off == off + 1 && p.smm_on == on, "SMIACT# off, as the snapshot has it");

    const unsigned n = p.msr_accesses;
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore again");
    CHECK(p.msr_accesses == n && p.smm_off == off + 1 && p.smm_on == on,
          "nothing changed: nothing told");
    uam_snapshot_free(s);
    tm_free(m);
}

int main(void)
{
    test_init_sipi();
    test_intr();
    test_msr();
    test_amd_smram();
    test_smm_blocked();
    test_cr4_valid();
    test_smm_view_smp();
    test_amd_aseg();
    test_cpuid();
    test_gdb();
    test_snapshot();
    test_snapshot_platform();
    for (int jit = 0; jit < 2; jit++) {
        test_reset(jit);
        test_nmi(jit);
        test_shadow(jit);
        test_shadow_cross(jit);
        test_shadow_fetch_fault(jit);
        test_bcd(jit);
        test_mxcsr_reserved(jit);
        test_ref_apic_reset(jit);
        test_ref_x2apic_window(jit);
        test_shadow_hook(jit);
        test_hlt(jit);
        test_cs_base_key(jit);
        test_real_exceptions(jit);
        test_prot_exceptions(jit);
        test_long_exceptions(jit);
        test_priv_data(jit);
        test_invlpg_page(jit);
        test_smm_intel(jit);
        test_smm_amd(jit);
        test_smm_code_chk(jit);
        test_smm_view(jit);
        test_rsm_checks(jit);
        test_ports_a20(jit);
        test_msr_space(jit);
        test_access_state(jit);
    }
    printf("test_x86: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
