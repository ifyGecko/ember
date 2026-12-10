/*
 * test_avr.c - The 8-bit AVR module's parts the self-test firmware cannot reach on
 * avr-ref: interrupt entry on each core family (the vector taken, the return address on
 * the stack, SREG.I, the vector size, the hardware acknowledge), the AVRxm PMIC (levels
 * and their enables, preemption, NMI, round robin, IVSEL, RETI ending the highest level)
 * and the AVRxt CPUINT (LVL1VEC, the compact vector table), the wake rule, the CPU
 * models (uam_avr_configure), the general-purpose timer (uam/dev/gptimer.h), and guards
 * at data-space addresses.
 *
 * Each test runs on a bare machine: program memory as RAM at 0, the data space at
 * UAM_AVR_DATA_BASE.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/dev/gptimer.h"
#include "uam/guard.h"
#include "uam/isa/avr.h"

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

/* The module's register file and system register ids (isa/avr8/avr.h). */
#define REG_I     39u          /* SREG.I's byte */
#define REG_SP    40u
#define SYS_SET_I 0x10000u
#define PMIC_STATUS 0xA0u
#define PMIC_INTPRI 0xA1u
#define PMIC_CTRL   0xA2u
#define CPUINT_CTRLA   0x110u
#define CPUINT_STATUS  0x111u
#define CPUINT_LVL1VEC 0x113u

#define RETI    0x9518u
#define RJMP_SELF 0xCFFFu
#define NOP     0x0000u

static void put16(uam_machine *m, uint64_t pa, uint16_t w)
{
    uint8_t b[2] = { (uint8_t)w, (uint8_t)(w >> 8) };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, b, 2) == UAM_OK, "load at 0x%llx", (unsigned long long)pa);
}

static uint8_t data(uam_machine *m, uint32_t a)
{
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(m), UAM_AVR_DATA_BASE + a, 1, UAM_ACC_LE, &v);
    return (uint8_t)v;
}

static void sysw(uam_machine *m, uint32_t id, uint32_t v)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    c->isa->sysreg_write(c, id, v);
}
static uint32_t sysr(uam_machine *m, uint32_t id)
{
    uint64_t v = 0;
    uam_cpu *c = uam_machine_cpu(m, 0);
    c->isa->sysreg_read(c, id, &v);
    return (uint32_t)v;
}
static void line(uam_machine *m, unsigned n, int level) { uam_cpu_irq_sink(uam_machine_hart(m, 0), n, level); }
static bool take(uam_machine *m) { uam_cpu *c = uam_machine_cpu(m, 0); return c->isa->irq_take(c); }

static unsigned acked[8], n_acked;
static void ack(void *ctx, uint64_t vector)
{
    (void)ctx;
    if (n_acked < 8)
        acked[n_acked++] = (unsigned)vector;
}

static const uam_port_notify_ops ack_ops = { .notify = ack };

/* A machine of model cfg before sealing: every vector slot of program memory holds RETI,
 * and the code at 0x400 spins. */
static uam_machine *machine_open(const uam_avr_config *cfg)
{
    uam_machine *m = tm_new(&uam_isa_avr);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    CHECK(uam_avr_configure(uam_machine_hart(m, 0), cfg) == UAM_OK, "%s: configure", cfg->name);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "flash", 0, 0x40000) == UAM_OK, "map program memory");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "data", UAM_AVR_DATA_BASE, 0x10000) == UAM_OK, "map the data space");
    for (unsigned a = 0; a < 0x400; a += 2)
        put16(m, a, cfg->vector_size == 4 && (a & 2) ? NOP : RETI);
    for (unsigned a = 0x20000; a < 0x20400; a += 2)
        put16(m, a, (a & 2) ? NOP : RETI);
    put16(m, 0x400, RJMP_SELF);
    n_acked = 0;
    /* every vector's acknowledge to one offer, which records the vectors taken */
    uam_brick *intc = tm_receiver(m, "acks", NULL, NULL, 0);
    uam_port_offer_notify(intc, "ack", &ack_ops, NULL);
    for (unsigned v = 1; v < 64; v++) {
        char name[8];
        snprintf(name, sizeof(name), "ack%u", v);
        CHECK(uam_port_join(uam_port_of(uam_hart_brick(uam_machine_hart(m, 0)), name),
                            uam_port_of(intc, "ack")) == UAM_OK, "join %s", name);
    }
    return m;
}

/* The same machine sealed: reset at 0x400. */
static uam_machine *machine(const uam_avr_config *cfg)
{
    return tm_seal_at(machine_open(cfg), 0x400);
}

/* Run n instructions from where the cpu is. */
static void step(uam_machine *m, uint64_t n) { uam_machine_run(m, n); }

static void test_classic(void)
{
    /* AVRe+: 22-bit PC, three-byte return addresses, 4-byte vectors */
    uam_machine *m = machine(&uam_avr_eplus_ref);
    uam_machine_cpu(m, 0)->pc = 0x1234;
    line(m, 5, 1);
    line(m, 3, 1);
    CHECK(!take(m), "eplus: nothing while I is clear");
    CHECK(uam_machine_cpu(m, 0)->isa->irq_wakeup(uam_machine_cpu(m, 0)), "eplus: but a pending vector wakes SLEEP");
    sysw(m, SYS_SET_I, 1);
    CHECK(take(m), "eplus: taken with I set");
    EQ64(uam_machine_cpu(m, 0)->pc, 3 * 4, "eplus: the lowest vector, 4 bytes each");
    EQ64(uam_machine_cpu(m, 0)->regfile[REG_I], 0, "eplus: I cleared");
    EQ64(uam_cpu_reg_read(uam_machine_cpu(m, 0), REG_SP, 16), 0x21FF - 3, "eplus: three bytes pushed");
    EQ64(data(m, 0x21FF), 0x1A, "eplus: PC[7:0] at the old SP");      /* word 0x00091A */
    EQ64(data(m, 0x21FE), 0x09, "eplus: PC[15:8]");
    EQ64(data(m, 0x21FD), 0x00, "eplus: PC[21:16]");
    EQ64(n_acked == 1 && acked[0] == 3, 1, "eplus: the vector was acknowledged");
    CHECK(!take(m), "eplus: I is clear in the handler");
    line(m, 3, 0);
    step(m, 1);                                                      /* RETI */
    EQ64(uam_machine_cpu(m, 0)->regfile[REG_I], 1, "eplus: RETI sets I");
    EQ64(uam_cpu_reg_read(uam_machine_cpu(m, 0), REG_SP, 16), 0x21FF, "eplus: RETI pops three bytes");
    CHECK(uam_machine_cpu(m, 0)->pc == 5 * 4 || uam_machine_cpu(m, 0)->pc == 0x1234, "eplus: back (or straight into vector 5): pc 0x%llx",
          (unsigned long long)uam_machine_cpu(m, 0)->pc);
    tm_free(m);

    /* AVRe: 16-bit PC, two bytes */
    m = machine(&uam_avr_e_ref);
    uam_machine_cpu(m, 0)->pc = 0x0400;
    sysw(m, SYS_SET_I, 1);
    line(m, 2, 1);
    CHECK(take(m), "e: taken");
    EQ64(uam_machine_cpu(m, 0)->pc, 2 * 4, "e: vector 2");
    EQ64(uam_cpu_reg_read(uam_machine_cpu(m, 0), REG_SP, 16), 0x08FF - 2, "e: two bytes pushed");
    EQ64(data(m, 0x08FF) | data(m, 0x08FE) << 8, 0x0200, "e: the word address, high byte below");
    tm_free(m);

    /* AVRrc: 2-byte vectors */
    m = machine(&uam_avr_rc_ref);
    sysw(m, SYS_SET_I, 1);
    line(m, 6, 1);
    CHECK(take(m), "rc: taken");
    EQ64(uam_machine_cpu(m, 0)->pc, 6 * 2, "rc: vector 6, 2 bytes each");
    tm_free(m);

    /* SEI as a full block's last instruction still takes the next one along */
    m = machine(&uam_avr_e_ref);
    for (unsigned k = 0; k < 31; k++)
        put16(m, 0x1000 + 2 * k, NOP);
    put16(m, 0x1000 + 62, 0x9478);                                   /* SEI */
    put16(m, 0x1000 + 64, NOP);
    put16(m, 0x1000 + 66, RJMP_SELF);
    uam_machine_cpu(m, 0)->pc = 0x1000;
    line(m, 2, 1);
    EQ64(uam_machine_run(m, 34), UAM_STOP_INSN_LIMIT, "e: SEI in the last slot is not an error");
    EQ64(data(m, 0x08FF) | data(m, 0x08FE) << 8, (0x1000 + 66) / 2, "e: the interrupt came after the instruction behind SEI");
    tm_free(m);
}

static void test_pmic(void)
{
    uam_machine *m = machine(&uam_avr_xm_ref);
    uam_avr_set_irq_level(uam_machine_hart(m, 0), 2, 1);                 /* low */
    uam_avr_set_irq_level(uam_machine_hart(m, 0), 3, 1);                 /* low */
    uam_avr_set_irq_level(uam_machine_hart(m, 0), 5, 2);                 /* medium */
    uam_avr_set_irq_level(uam_machine_hart(m, 0), 7, 3);                 /* high */
    uam_avr_set_irq_level(uam_machine_hart(m, 0), 9, UAM_AVR_LEVEL_NMI);
    sysw(m, SYS_SET_I, 1);
    line(m, 2, 1);
    CHECK(!take(m), "xm: no level enabled");
    sysw(m, PMIC_CTRL, 0x07);                           /* HI, MED, LO enabled */
    CHECK(take(m), "xm: low level taken");
    EQ64(uam_machine_cpu(m, 0)->pc, 2 * 4, "xm: vector 2");
    EQ64(sysr(m, PMIC_STATUS), 0x01, "xm: LOLVLEX");
    EQ64(uam_machine_cpu(m, 0)->regfile[REG_I], 1, "xm: I is left alone");
    line(m, 3, 1);
    CHECK(!take(m), "xm: low does not preempt low");
    line(m, 5, 1);
    CHECK(take(m), "xm: medium preempts low");
    EQ64(uam_machine_cpu(m, 0)->pc, 5 * 4, "xm: vector 5");
    line(m, 7, 1);
    CHECK(take(m), "xm: high preempts medium");
    EQ64(sysr(m, PMIC_STATUS), 0x07, "xm: three levels running");
    sysw(m, SYS_SET_I, 0);
    line(m, 9, 1);
    CHECK(take(m), "xm: NMI regardless of I and levels");
    EQ64(uam_machine_cpu(m, 0)->pc, 9 * 4, "xm: vector 9");
    EQ64(sysr(m, PMIC_STATUS), 0x87, "xm: NMIEX");
    line(m, 9, 0); line(m, 7, 0); line(m, 5, 0); line(m, 3, 0); line(m, 2, 0);
    step(m, 1);                                          /* RETI */
    EQ64(sysr(m, PMIC_STATUS), 0x07, "xm: RETI ends NMI first");
    step(m, 1);
    EQ64(sysr(m, PMIC_STATUS), 0x03, "xm: then high");
    tm_free(m);

    /* Round robin and IVSEL */
    m = machine(&uam_avr_xm_ref);
    uam_avr_set_irq_level(uam_machine_hart(m, 0), 2, 1);
    uam_avr_set_irq_level(uam_machine_hart(m, 0), 3, 1);
    sysw(m, SYS_SET_I, 1);
    sysw(m, PMIC_CTRL, 0x80 | 0x40 | 0x01);             /* RREN, IVSEL, LOLVLEN */
    line(m, 2, 1);
    line(m, 3, 1);
    CHECK(take(m), "rr: taken");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x20000 + 2 * 4, "rr: vector 2 at the boot section (IVSEL)");
    EQ64(sysr(m, PMIC_INTPRI), 2, "rr: INTPRI is the vector taken");
    step(m, 1);                                          /* RETI (takes the next one) */
    if (sysr(m, PMIC_STATUS) == 0)
        CHECK(take(m), "rr: taken again");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x20000 + 3 * 4, "rr: now vector 3 first");
    EQ64(sysr(m, PMIC_INTPRI), 3, "rr: INTPRI follows");
    tm_free(m);
}

static void test_cpuint(void)
{
    uam_machine *m = machine(&uam_avr_xt_ref);
    sysw(m, SYS_SET_I, 1);
    line(m, 4, 1);
    CHECK(take(m), "xt: level 0 taken");
    EQ64(uam_machine_cpu(m, 0)->pc, 4 * 4, "xt: vector 4");
    EQ64(sysr(m, CPUINT_STATUS), 0x01, "xt: LVL0EX");
    sysw(m, CPUINT_LVL1VEC, 6);
    line(m, 6, 1);
    CHECK(take(m), "xt: LVL1VEC preempts level 0");
    EQ64(sysr(m, CPUINT_STATUS), 0x03, "xt: LVL1EX");
    tm_free(m);

    m = machine(&uam_avr_xt_ref);
    sysw(m, SYS_SET_I, 1);
    sysw(m, CPUINT_CTRLA, 0x20);                        /* CVT */
    sysw(m, CPUINT_LVL1VEC, 8);
    line(m, 11, 1);
    CHECK(take(m), "cvt: taken");
    EQ64(uam_machine_cpu(m, 0)->pc, 3 * 4, "cvt: every level 0 vector is slot 3");
    line(m, 8, 1);
    CHECK(take(m), "cvt: level 1");
    EQ64(uam_machine_cpu(m, 0)->pc, 2 * 4, "cvt: level 1 is slot 2");
    uam_avr_set_irq_level(uam_machine_hart(m, 0), 13, UAM_AVR_LEVEL_NMI);
    line(m, 13, 1);
    CHECK(take(m), "cvt: NMI");
    EQ64(uam_machine_cpu(m, 0)->pc, 1 * 4, "cvt: NMI is slot 1");
    tm_free(m);
}

static void test_configure(void)
{
    uam_machine *m = tm_new(&uam_isa_avr);
    CHECK(m, "init");
    if (!m)
        exit(1);
    EQ64(uam_avr_config_of(uam_machine_hart(m, 0))->core, UAM_AVR_EPLUS, "the default model is AVRe+");
    uam_avr_config bad = uam_avr_e_ref;
    bad.vector_size = 3;
    EQ64(uam_avr_configure(uam_machine_hart(m, 0), &bad), UAM_ERR_INVALID, "a vector size of 3 is refused");
    EQ64(uam_avr_set_irq_level(uam_machine_hart(m, 0), 0, 1), UAM_ERR_INVALID, "vector 0 is reset, not an interrupt");
    tm_seal_at(m, 0);
    EQ64(uam_cpu_reg_read(uam_machine_cpu(m, 0), REG_SP, 16), uam_avr_eplus_ref.sp_reset, "SP after reset");
    tm_free(m);
}

static unsigned timer_level, timer_edges;
static void timer_sink(void *ctx, unsigned input, int level)
{
    (void)ctx; (void)input;
    timer_edges += level && !timer_level;
    timer_level = (unsigned)level;
}

static void test_gptimer(void)
{
    uam_machine *m = machine_open(&uam_avr_eplus_ref);
    uam_device *t = uam_gptimer_create(m, "timer");
    CHECK(t != NULL, "create");
    CHECK(t && uam_machine_find(m, "timer") == &t->brick, "placed in the machine");
    timer_level = timer_edges = 0;
    uam_brick *rx = tm_receiver(m, "rx", timer_sink, NULL, 1);
    if (t && rx)
        uam_wire(uam_line_of(&t->brick, "irq"), uam_line_of(rx, "in0"));
    uam_port_notify_ref acker;   /* a caller of the timer's acknowledge */
    uam_port_need_notify(rx, "ack", &acker, 0);
    CHECK(t && uam_port_join(uam_port_of(rx, "ack"), uam_port_of(&t->brick, "irq")) == UAM_OK,
          "join the acknowledge");
    tm_seal_at(m, 0x400);
    uam_device_ops_of(t)->write(t, 0x8, 4, 100);                       /* LOAD */
    uam_device_ops_of(t)->write(t, 0x0, 4, 0x7);                       /* EN, PERIODIC, IE */
    uint64_t c = 0;
    uam_device_ops_of(t)->read(t, 0xC, 4, &c);
    EQ64(c, 100, "COUNT starts at LOAD");
    step(m, 250);
    EQ64(timer_level, 1, "the line is up");
    uam_device_ops_of(t)->read(t, 0xC, 4, &c);
    CHECK(c > 0 && c <= 100, "COUNT counts down (%llu)", (unsigned long long)c);
    uam_device_ops_of(t)->write(t, 0x4, 4, 1);                         /* clear IF */
    EQ64(timer_level, 0, "writing 1 to IF clears it");
    step(m, 100);
    EQ64(timer_level, 1, "periodic: it fires again");
    CHECK(uam_port_joined(&acker.ref), "the acknowledge is joined");
    uam_port_call_notify(&acker, 2);
    EQ64(timer_level, 0, "the acknowledge clears IF");
    /* a byte write leaves the other bytes of a register alone */
    uam_device_ops_of(t)->write_masked(t, 0x8, 4, 0x0200, 0xFF00);
    uint64_t load = 0;
    uam_device_ops_of(t)->read(t, 0x8, 4, &load);
    EQ64(load, 0x0264, "a byte of LOAD");
    uam_device_ops_of(t)->write(t, 0x0, 4, 0x4);                       /* one-shot, stopped */
    uam_device_ops_of(t)->write(t, 0x0, 4, 0x5);                       /* one-shot, started */
    step(m, 700);
    uint64_t ctrl = 0;
    uam_device_ops_of(t)->read(t, 0x0, 4, &ctrl);
    EQ64(ctrl, 0x4, "a one-shot timer clears EN when it expires");
    tm_free(m);
}

/* A guard's address is a data-space address, as the firmware stores to it (and as the
 * fuzz harness writes a mem: route's input): it must not land in program memory. */
/* The machine's guard set "guards" on its first space, placed when first asked for. */
static uam_instrument *gset(uam_machine *m)
{
    uam_instrument *s = uam_machine_find_instrument(m, "guards");
    return s ? s : uam_guard_set_create(m, "guards", NULL);
}

static void test_guard(void)
{
    uam_machine *m = machine(&uam_avr_e_ref);
    put16(m, 0x400, 0xE50A);              /* LDI r16, 0x5A */
    put16(m, 0x402, 0x9300);              /* STS 0x0201, r16 */
    put16(m, 0x404, 0x0201);
    put16(m, 0x406, RJMP_SELF);
    char err[256] = "";
    CHECK(uam_guard_add_text(gset(m), "0x200+4:w,log", UAM_GUARD_STOP, err, sizeof(err)) > 0,
          "%s", err);
    FILE *quiet = fopen("/dev/null", "w");
    uam_machine_set_guard_log(m, quiet);
    step(m, 3);
    EQ64(uam_machine_guard_hits(m), 1, "guard: the data store hit it");
    const uam_guard_hit *h = uam_machine_guard_last_hit(m);
    CHECK(h != NULL, "guard: a hit recorded");
    if (h) {
        EQ64(h->addr, 0x201, "guard: data address");
        EQ64(h->paddr, UAM_AVR_DATA_BASE + 0x201, "guard: in the data space");
        EQ64(h->val, 0x5A, "guard: value");
    }
    EQ64(data(m, 0x201), 0x5A, "guard: a log guard lets the store happen");
    tm_free(m);
    if (quiet)
        fclose(quiet);
}

static unsigned hook_hits;
static uam_hook_action count_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx; (void)cpu; (void)pc;
    hook_hits++;
    return UAM_HOOK_CONTINUE;
}

/* The instruction after SEI runs before any interrupt, in the same block: a pc hook
 * there can never fire, so translation fails with an error instead of missing it. A hook
 * on SEI itself is an ordinary one. */
static void test_hook_after_sei(void)
{
    for (int on_sei = 0; on_sei < 2; on_sei++) {
        uam_machine *m = machine(&uam_avr_e_ref);
        put16(m, 0x400, 0x9478);              /* SEI */
        put16(m, 0x402, NOP);
        put16(m, 0x404, RJMP_SELF);
        hook_hits = 0;
        CHECK(uam_machine_add_pc_hook(m, on_sei ? 0x400 : 0x402, count_hook, NULL) == UAM_OK, "add");
        uam_stop_reason why = uam_machine_run(m, 10);
        if (on_sei) {
            EQ64(why, UAM_STOP_INSN_LIMIT, "a hook on SEI runs");
            EQ64(hook_hits, 1, "and fires");
        } else {
            EQ64(why, UAM_STOP_ERROR, "a hook on the instruction after SEI is an error");
            EQ64(hook_hits, 0, "it never fired");
            EQ64(uam_machine_cpu(m, 0)->pc, 0x400, "nothing ran");
        }
        tm_free(m);
    }
}

/* SPM hands Z (with RAMPZ) and r1:r0 to the port "spm"; left open it does nothing. */
static uint32_t spm_addr, spm_n;
static uint16_t spm_word;
static void spm_write(void *ctx, uint32_t addr, uint16_t word)
{
    (void)ctx;
    spm_addr = addr;
    spm_word = word;
    spm_n++;
}

static const uam_avr_port_spm_ops spm_ops = { .write = spm_write };

static void test_spm(void)
{
    for (int joined = 0; joined < 2; joined++) {
        uam_machine *m = machine_open(&uam_avr_eplus_ref);
        if (joined) {
            uam_brick *fc = tm_receiver(m, "flashctl", NULL, NULL, 0);
            uam_avr_offer_spm(fc, "spm", &spm_ops, NULL);
            CHECK(uam_port_join_named(m, "hart0:spm", "flashctl:spm") == UAM_OK, "join spm");
        }
        tm_seal_at(m, 0x400);
        put16(m, 0x400, 0x95E8);                                        /* SPM */
        uam_cpu *c = uam_machine_cpu(m, 0);
        c->regfile[0] = 0x34;
        c->regfile[1] = 0x12;
        c->regfile[30] = 0x00;
        c->regfile[31] = 0x21;
        c->regfile[45] = 0x01;                                          /* RAMPZ */
        spm_n = 0;
        step(m, 1);
        if (joined) {
            EQ64(spm_n, 1, "SPM calls the port once");
            EQ64(spm_addr, 0x12100, "SPM's address is RAMPZ:Z");
            EQ64(spm_word, 0x1234, "SPM's word is r1:r0");
        } else {
            EQ64(spm_n, 0, "an open spm port: SPM does nothing");
            EQ64(c->pc, 0x402, "and goes on");
        }
        tm_free(m);
    }
}

int main(void)
{
    test_classic();
    test_hook_after_sei();
    test_guard();
    test_pmic();
    test_cpuint();
    test_configure();
    test_gptimer();
    test_spm();
    printf("test_avr: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
