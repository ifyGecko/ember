/*
 * test_mcs51.c - The 8051 module's parts the self-test firmware cannot reach on
 * mcs51-ref: interrupt entry (vectors, the return address on the stack, the levels in
 * progress and RETI, extended sources, four levels, EA and the wake rule), the
 * instruction after an IE write, SFR page saving on interrupts, code banking's mapping,
 * the register-bank and data-pointer state translated code depends on, the CPU models
 * (uam_mcs51_configure), and the timer block and serial port devices.
 *
 * Each test runs on a bare machine: code as RAM at 0, external data RAM, and RAM over
 * the whole SFR space (16 pages) so peripheral SFRs read back what was written.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/chardev.h"
#include "uam/dev/mcs51_serial.h"
#include "uam/dev/mcs51_port.h"
#include "uam/dev/mcs51_timer.h"
#include "uam/isa/mcs51.h"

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

/* The module's register file (isa/mcs51/mcs51.h). */
#define REG_SP      262u
#define REG_SFRPAGE 268u

enum { NOP = 0x00, RETI = 0x32, SJMP = 0x80 };

static void code(uam_machine *m, uint32_t a, const uint8_t *b, size_t n)
{
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, n) == UAM_OK, "load at 0x%x", (unsigned)a);
}

static void sysw(uam_machine *m, uint32_t id, uint32_t v)
{
    uam_cpu *c = uam_machine_cpu(m, 0);
    CHECK(c->isa->sysreg_write(c, id, v) == UAM_OK, "write SFR 0x%x", (unsigned)id);
}
static void line(uam_machine *m, unsigned n, int level) { uam_cpu_irq_sink(uam_machine_hart(m, 0), n, level); }
static bool take(uam_machine *m) { uam_cpu *c = uam_machine_cpu(m, 0); return c->isa->irq_take(c); }
static bool wake(uam_machine *m) { uam_cpu *c = uam_machine_cpu(m, 0); return c->isa->irq_wakeup(c); }
static void step(uam_machine *m, uint64_t n) { uam_machine_run(m, n); }
static uint8_t sp(uam_machine *m) { return uam_machine_cpu(m, 0)->regfile[REG_SP]; }

static unsigned acked[8], n_acked;
static void ack(void *ctx, uint64_t source)
{
    (void)ctx;
    if (n_acked < 8)
        acked[n_acked++] = (unsigned)source;
}

static const uam_port_notify_ops ack_ops = { .notify = ack };

/* A machine of model cfg before sealing: every vector slot holds RETI, and the code at
 * 0x400 spins. */
static uam_machine *machine_open(const uam_mcs51_config *cfg)
{
    uam_machine *m = tm_new(&uam_isa_mcs51);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    CHECK(uam_mcs51_configure(uam_machine_hart(m, 0), cfg) == UAM_OK, "%s: configure", cfg->name);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "code", 0, 0x40000) == UAM_OK, "map code");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "xram", UAM_MCS51_XDATA_BASE, 0x10000) == UAM_OK, "map external data");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "sfr", UAM_MCS51_SFR_BASE, 0x1000) == UAM_OK, "map the SFR pages");
    for (unsigned n = 0; n < UAM_MCS51_SOURCES; n++) {
        const uint8_t r = RETI;
        code(m, 3 + 8 * n, &r, 1);
    }
    const uint8_t spin[] = { SJMP, 0xFE };
    code(m, 0x400, spin, sizeof(spin));
    n_acked = 0;
    /* every source's acknowledge to one offer, which records the sources taken */
    uam_brick *acks = tm_receiver(m, "acks", NULL, NULL, 0);
    uam_port_offer_notify(acks, "ack", &ack_ops, NULL);
    for (unsigned n = 0; n < UAM_MCS51_SOURCES; n++) {
        char name[8];
        snprintf(name, sizeof(name), "ack%u", n);
        CHECK(uam_port_join(uam_port_of(uam_hart_brick(uam_machine_hart(m, 0)), name),
                            uam_port_of(acks, "ack")) == UAM_OK, "join %s", name);
    }
    return m;
}

/* The same machine sealed: reset at 0x400. */
static uam_machine *machine(const uam_mcs51_config *cfg)
{
    return tm_seal_at(machine_open(cfg), 0x400);
}

static void test_entry(void)
{
    uam_machine *m = machine(&uam_mcs51_8051_ref);
    EQ64(sp(m), 0x07, "SP after reset");
    uam_machine_cpu(m, 0)->pc = 0x1234;
    line(m, 1, 1);
    CHECK(!take(m), "nothing taken while IE is 0");
    CHECK(!wake(m), "nor does a disabled source wake");
    sysw(m, UAM_MCS51_SFR_IE, 0x02);
    CHECK(!take(m), "nothing taken without EA");
    CHECK(wake(m), "an enabled source wakes the core without EA");
    sysw(m, UAM_MCS51_SFR_IE, 0x82);
    CHECK(take(m), "Timer 0 taken");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x000B, "source 1's vector");
    EQ64(sp(m), 0x09, "two bytes pushed");
    EQ64(uam_mcs51_iram_read(uam_machine_hart(m, 0), 0x08), 0x34, "the pc's low byte first");
    EQ64(uam_mcs51_iram_read(uam_machine_hart(m, 0), 0x09), 0x12, "then its high byte");
    EQ64(n_acked, 1, "acknowledged once");
    EQ64(acked[0], 1, "source 1 acknowledged");
    CHECK(!take(m), "a source at the level in progress waits");
    line(m, 1, 0);
    step(m, 1);                                          /* RETI */
    EQ64(uam_machine_cpu(m, 0)->pc, 0x1234, "RETI returns");
    EQ64(sp(m), 0x07, "and pops two bytes");
    line(m, 3, 1);
    line(m, 0, 1);
    sysw(m, UAM_MCS51_SFR_IE, 0x8F);
    CHECK(take(m), "taken after RETI");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x0003, "the lowest source first (INT0 over Timer 1)");
    /* a high-priority source preempts; the low one cannot preempt it */
    sysw(m, UAM_MCS51_SFR_IP, 0x08);
    CHECK(take(m), "PT1 preempts INT0's handler");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x001B, "Timer 1's vector");
    line(m, 3, 0);
    line(m, 2, 1);
    CHECK(!take(m), "INT1 (low) waits while a high level runs");
    tm_free(m);
}

static void test_levels(void)
{
    /* 8052: IPH makes four levels */
    uam_machine *m = machine(&uam_mcs51_8052_ref);
    uam_machine_cpu(m, 0)->pc = 0x400;
    sysw(m, UAM_MCS51_SFR_IE, 0x8F);
    sysw(m, UAM_MCS51_SFR_IP, 0x02);                    /* Timer 0: level 1 */
    sysw(m, 0xB7, 0x08);                                /* Timer 1: level 2 (IPH) */
    sysw(m, 0xB7, 0x08);
    line(m, 1, 1);
    CHECK(take(m), "Timer 0 at level 1");
    line(m, 1, 0);
    line(m, 0, 1);
    CHECK(!take(m), "INT0 at level 0 waits");
    line(m, 3, 1);
    CHECK(take(m), "level 2 preempts level 1");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x001B, "Timer 1's vector");
    sysw(m, 0xB7, 0x0A);                                /* Timer 0's source: level 3 */
    line(m, 3, 0);
    line(m, 1, 1);
    CHECK(take(m), "level 3 preempts level 2");
    tm_free(m);

    /* CIP-51: sources past 6 have their enables and priorities in EIE1/EIP1 */
    m = machine(&uam_mcs51_cip51_ref);
    uam_machine_cpu(m, 0)->pc = 0x400;
    sysw(m, UAM_MCS51_SFR_IE, 0x80);
    line(m, 7, 1);
    line(m, 9, 1);
    CHECK(!take(m), "source 7 is not enabled");
    sysw(m, 0xE6, 0x05);                                /* EIE1: sources 7 and 9 */
    sysw(m, 0xF6, 0x04);                                /* EIP1: source 9 high */
    CHECK(take(m), "an extended source");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x0003 + 8 * 9, "the high-priority one first: source 9's vector");
    line(m, 9, 0);
    line(m, 22, 1);
    sysw(m, 0xE7, 0x80);                                /* EIE2 bit 7: source 22 */
    CHECK(!take(m), "a low source cannot preempt");
    tm_free(m);
}

/* After a write to IE the next instruction runs before the interrupt. */
static void test_ie_shadow(void)
{
    uam_machine *m = machine(&uam_mcs51_8051_ref);
    const uint8_t prog[] = { 0x75, 0xA8, 0x82,          /* 0x200 MOV IE, #0x82 */
                             NOP,                       /* 0x203 */
                             NOP,                       /* 0x204 */
                             SJMP, 0xFE };              /* 0x205 */
    code(m, 0x200, prog, sizeof(prog));
    uam_machine_cpu(m, 0)->pc = 0x200;
    line(m, 1, 1);
    step(m, 3);                                          /* MOV, NOP, then the entry */
    EQ64(uam_mcs51_iram_read(uam_machine_hart(m, 0), 0x08), 0x04, "the return address is the second NOP");
    tm_free(m);

    /* the IE write as a full block's last instruction still takes the next one along */
    m = machine(&uam_mcs51_8051_ref);
    uint8_t late[31 + 6];
    memset(late, NOP, 31);
    memcpy(late + 31, (const uint8_t[]){ 0x75, 0xA8, 0x82, NOP, SJMP, 0xFE }, 6);
    code(m, 0x200, late, sizeof(late));
    uam_machine_cpu(m, 0)->pc = 0x200;
    line(m, 1, 1);
    EQ64(uam_machine_run(m, 34), UAM_STOP_INSN_LIMIT, "an IE write in the last slot is not an error");
    EQ64(uam_mcs51_iram_read(uam_machine_hart(m, 0), 0x08), 0x23, "the return address is after the NOP behind it");
    tm_free(m);
}

static unsigned hook_hits;
static uam_hook_action count_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx; (void)cpu; (void)pc;
    hook_hits++;
    return UAM_HOOK_CONTINUE;
}

/* The instruction after an IE write runs before any interrupt, in the same block: a pc
 * hook there could never fire, so translation fails with an error instead. */
static void test_hook_after_ie(void)
{
    uam_machine *m = machine(&uam_mcs51_8051_ref);
    const uint8_t prog[] = { 0x75, 0xA8, 0x82, NOP, SJMP, 0xFE };   /* MOV IE, #0x82; NOP */
    code(m, 0x200, prog, sizeof(prog));
    uam_machine_cpu(m, 0)->pc = 0x200;
    hook_hits = 0;
    CHECK(uam_machine_add_pc_hook(m, 0x203, count_hook, NULL) == UAM_OK, "add");
    EQ64(uam_machine_run(m, 10), UAM_STOP_ERROR, "a hook after an IE write is an error");
    EQ64(hook_hits, 0, "it never fired");
    EQ64(uam_machine_cpu(m, 0)->pc, 0x200, "nothing ran");
    tm_free(m);
}

static void test_sfr_pages(void)
{
    uam_machine *m = machine(&uam_mcs51_cip51_ref);
    uam_machine_cpu(m, 0)->pc = 0x400;
    uam_machine_cpu(m, 0)->regfile[REG_SFRPAGE] = 2;
    uam_mcs51_set_sfr_autopage(uam_machine_hart(m, 0), true);
    CHECK(uam_mcs51_set_irq_sfrpage(uam_machine_hart(m, 0), 3, 0x0F) == UAM_OK, "page of source 3");
    CHECK(uam_mcs51_set_irq_sfrpage(uam_machine_hart(m, 0), 32, 0) == UAM_ERR_INVALID, "no source 32");
    sysw(m, UAM_MCS51_SFR_IE, 0x88);
    line(m, 3, 1);
    CHECK(take(m), "Timer 1 taken");
    EQ64(uam_machine_cpu(m, 0)->regfile[REG_SFRPAGE], 0x0F, "its page selected");
    line(m, 3, 0);
    step(m, 1);                                          /* RETI */
    EQ64(uam_machine_cpu(m, 0)->regfile[REG_SFRPAGE], 2, "RETI restores the page");
    /* a peripheral SFR access goes to the page selected */
    const uint8_t prog[] = { 0x75, 0x84, 0x05,          /* MOV SFRPAGE, #5 */
                             0x75, 0x99, 0x5A,          /* MOV 0x99, #0x5A */
                             SJMP, 0xFE };
    code(m, 0x300, prog, sizeof(prog));
    uam_machine_cpu(m, 0)->pc = 0x300;
    sysw(m, UAM_MCS51_SFR_IE, 0x00);
    step(m, 2);
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(m), UAM_MCS51_SFR_BASE + 5 * 0x100 + 0x99, 1, UAM_ACC_LE, &v);
    EQ64(v, 0x5A, "page 5's SFR 0x99");
    tm_free(m);
}

static void test_banks(void)
{
    uam_machine *m = machine(&uam_mcs51_cip51_ref);
    uam_xlate x;
    uam_cpu *c = uam_machine_cpu(m, 0);
    const uam_isa *isa = c->isa;
    isa->translate(c, 0x8123, UAM_XLATE_FETCH, &x);
    EQ64(x.paddr, 0x8123, "block 1 after reset: the window's own addresses");
    CHECK(!x.fixed, "a banked mapping can change");
    isa->translate(c, 0x7FFF, UAM_XLATE_FETCH, &x);
    CHECK(x.paddr == 0x7FFF && x.fixed, "the common area is fixed");
    uam_mcs51_set_code_bank(uam_machine_hart(m, 0), 3, 0);
    isa->translate(c, 0x8123, UAM_XLATE_FETCH, &x);
    EQ64(x.paddr, 0x18123, "fetch from block 3");
    isa->translate(c, 0x8123, UAM_XLATE_LOAD, &x);
    EQ64(x.paddr, 0x0123, "MOVC from block 0 (the common area)");
    isa->translate(c, 0x8123, UAM_XLATE_DEBUG, &x);
    EQ64(x.paddr, 0x8123, "a debugger sees bus addresses");
    isa->translate(c, UAM_MCS51_XDATA_BASE + 0x8123, UAM_XLATE_LOAD, &x);
    EQ64(x.paddr, UAM_MCS51_XDATA_BASE + 0x8123, "external data is not banked");
    uam_machine_reset(m, 0);
    isa->translate(c, 0x8000, UAM_XLATE_FETCH, &x);
    EQ64(x.paddr, 0x8000, "reset selects block 1 again");
    tm_free(m);
}

static void test_priv(void)
{
    uam_machine *m = machine(&uam_mcs51_8052_ref);
    EQ64(uam_machine_cpu(m, 0)->priv, 0, "bank 0, DPTR0");
    sysw(m, UAM_MCS51_SFR_PSW, 0x18);
    EQ64(uam_machine_cpu(m, 0)->priv, 3, "PSW.RS = 3");
    sysw(m, 0xA2, 0x01);
    EQ64(uam_machine_cpu(m, 0)->priv, 3 | 4, "DPS = 1");
    /* the same code runs on the bank it finds */
    const uint8_t prog[] = { 0x7A, 0x11,                /* MOV R2, #0x11 */
                             0x75, 0xD0, 0x08,          /* MOV PSW, #0x08 */
                             0x7A, 0x22,                /* MOV R2, #0x22 */
                             SJMP, 0xFE };
    code(m, 0x300, prog, sizeof(prog));
    sysw(m, UAM_MCS51_SFR_PSW, 0x00);
    uam_machine_cpu(m, 0)->pc = 0x300;
    step(m, 3);
    EQ64(uam_mcs51_iram_read(uam_machine_hart(m, 0), 0x02), 0x11, "bank 0's R2");
    EQ64(uam_mcs51_iram_read(uam_machine_hart(m, 0), 0x0A), 0x22, "bank 1's R2, same block");
    tm_free(m);
}

static void test_configure(void)
{
    uam_machine *m = machine_open(&uam_mcs51_8051_ref);
    uam_mcs51_config c = uam_mcs51_8052_ref;
    c.iram_size = 64;
    CHECK(uam_mcs51_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "64 bytes of RAM");
    c = uam_mcs51_8052_ref;
    c.n_sources = 33;
    CHECK(uam_mcs51_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "33 sources");
    c = uam_mcs51_8052_ref;
    c.dps = 0;
    c.dpl1 = 0x84;
    CHECK(uam_mcs51_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "DPTR1 without DPS");
    c = uam_mcs51_cip51_ref;
    c.bank_from = 0x9000;
    CHECK(uam_mcs51_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "a window not dividing its start");
    c.bank_from = 0xC000;
    CHECK(uam_mcs51_configure(uam_machine_hart(m, 0), &c) == UAM_OK, "a 16 KiB window");
    c.iph = 0x40;
    CHECK(uam_mcs51_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "an SFR below 0x80");
    c.iph = 0;
    c.timing = UAM_MCS51_TIMING__COUNT;
    CHECK(uam_mcs51_configure(uam_machine_hart(m, 0), &c) == UAM_ERR_INVALID, "no such timing column");
    EQ64(uam_mcs51_osc_per_cycle(&uam_mcs51_8051_ref), 12, "the classic column's divider");
    EQ64(uam_mcs51_osc_per_cycle(&uam_mcs51_cip51_ref), 1, "the CIP-51 column's divider: none");
    c.timing = UAM_MCS51_TIMING_NONE;
    EQ64(uam_mcs51_osc_per_cycle(&c), 0, "no column, no divider");
    EQ64(uam_mcs51_config_of(uam_machine_hart(m, 0))->bank_from, 0xC000, "the last valid model stays");
    CHECK(uam_mcs51_config_of(NULL) == NULL, "no cpu");
    tm_free(m);
}

/* ---- devices -------------------------------------------------------------------- */

static unsigned lv[5];
static void sink(void *ctx, unsigned input, int level)
{
    (void)ctx;
    if (input < 5)
        lv[input] = (unsigned)level;
}

/* A register access straight through the ops, as the address space makes it: a device
 * with a sync op is brought up to the time of the access first. */
static void sync_now(uam_device *d)
{
    if (uam_device_ops_of(d)->sync)
        uam_device_ops_of(d)->sync(d, uam_device_now(d));
}
static uint8_t rd(uam_device *d, unsigned off)
{
    uint64_t v = 0;
    sync_now(d);
    uam_device_ops_of(d)->read(d, off, 1, &v);
    return (uint8_t)v;
}
static void wr(uam_device *d, unsigned off, uint8_t v)
{
    sync_now(d);
    uam_device_ops_of(d)->write(d, off, 1, v);
}

enum { TCON = 0, TMOD, TL0, TL1, TH0, TH1 };

static void test_timer(void)
{
    uam_machine *m = machine_open(&uam_mcs51_8051_ref);
    uam_device *t = uam_mcs51_timer_create(m, "timer");
    CHECK(t != NULL, "create");
    CHECK(t && uam_machine_find(m, "timer") == &t->brick, "placed in the machine");
    memset(lv, 0, sizeof(lv));
    uam_brick *rx = tm_receiver(m, "rx", sink, NULL, 5);
    static const char *const out[4] = { "ie0", "tf0", "ie1", "tf1" };   /* sources 0 .. 3 */
    uam_port_notify_ref take[4];   /* the core's side of each acknowledge */
    for (unsigned k = 0; t && rx && k < 4; k++) {
        uam_wire(uam_line_of(&t->brick, out[k]), uam_brick_line_at(rx, k));
        char name[8];
        snprintf(name, sizeof(name), "take%u", k);
        uam_port_need_notify(rx, name, &take[k], 0);
        CHECK(uam_port_join(uam_port_of(rx, name), uam_port_of(&t->brick, out[k])) == UAM_OK,
              "join %s's acknowledge", out[k]);
    }
    tm_seal_at(m, 0x400);   /* its reset resets the timer */
    /* mode 0: 13 bits, TL0's low five */
    wr(t, TMOD, 0x00);
    wr(t, TH0, 0xFF);
    wr(t, TL0, 0x1C);
    wr(t, TCON, 0x10);                                   /* TR0 */
    step(m, 3);
    EQ64(rd(t, TL0) & 0x1F, 0x1F, "three ticks");
    EQ64(lv[1], 0, "no overflow yet");
    step(m, 1);
    CHECK((rd(t, TCON) & 0x20) != 0, "TF0 at 0x2000 (a read brings the count up to date)");
    EQ64(lv[1], 1, "TF0 raises its line");
    EQ64(rd(t, TH0), 0x00, "TH0 wrapped");
    uam_port_call_notify(&take[1], 1);
    EQ64(lv[1], 0, "taking the vector clears TF0");
    /* mode 2: reload */
    wr(t, TCON, 0x00);
    wr(t, TMOD, 0x20);
    wr(t, TH1, 0xF0);
    wr(t, TL1, 0xFE);
    wr(t, TCON, 0x40);                                   /* TR1 */
    step(m, 2 + 16 * 3 + 5);
    EQ64(lv[3], 1, "the scheduled overflow raised TF1's line");
    EQ64(rd(t, TL1), 0xF5, "reloaded from TH1 each 16 ticks");
    CHECK((rd(t, TCON) & 0x80) != 0, "TF1");
    /* GATE: Timer 1 counts only while INT1 is high */
    wr(t, TCON, 0x40);
    wr(t, TMOD, 0xA0);                                   /* GATE, mode 2 */
    wr(t, TL1, 0x00);
    uam_mcs51_timer_int_pin(t, 1, 0);
    step(m, 10);
    EQ64(rd(t, TL1), 0x00, "stopped with INT1 low");
    uam_mcs51_timer_int_pin(t, 1, 1);
    step(m, 10);
    EQ64(rd(t, TL1), 10, "counting with INT1 high");
    /* INT0: edge-triggered sets IE0, which the acknowledge clears; level follows the pin */
    wr(t, TCON, 0x01);                                   /* IT0 */
    uam_mcs51_timer_int_pin(t, 0, 0);
    EQ64(lv[0], 1, "a falling edge sets IE0");
    uam_mcs51_timer_int_pin(t, 0, 1);
    EQ64(lv[0], 1, "and it stays set");
    uam_port_call_notify(&take[0], 0);
    EQ64(lv[0], 0, "the acknowledge clears an edge");
    wr(t, TCON, 0x00);                                   /* level-triggered */
    uam_mcs51_timer_int_pin(t, 0, 0);
    EQ64(lv[0], 1, "IE0 follows a low pin");
    uam_port_call_notify(&take[0], 0);
    EQ64(lv[0], 1, "the acknowledge leaves a level alone");
    uam_mcs51_timer_int_pin(t, 0, 1);
    EQ64(lv[0], 0, "and the pin going high clears it");
    tm_free(m);
}

typedef struct sink_cd {
    uam_chardev cd;
    char        out[64];
    size_t      n;
} sink_cd;

static size_t cd_write(uam_chardev *cd, const void *buf, size_t len)
{
    sink_cd *s = (sink_cd *)cd;
    for (size_t i = 0; i < len && s->n < sizeof(s->out) - 1; i++)
        s->out[s->n++] = ((const char *)buf)[i];
    return len;
}
static const uam_chardev_ops sink_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "chardev-test" } },
    .write = cd_write,
};

static void test_serial(void)
{
    uam_machine *m = tm_new(&uam_isa_mcs51);
    sink_cd *sc = uam_chardev_new(uam_machine_world(m), "console", sizeof(*sc), &sink_ops);
    CHECK(sc != NULL, "a console");
    if (!sc)
        return;
    uam_device *s = uam_mcs51_serial_create(m, "serial0", &sc->cd);
    CHECK(s != NULL, "create");
    memset(lv, 0, sizeof(lv));
    uam_brick *rx = tm_receiver(m, "rx", sink, NULL, 5);
    if (s && rx)
        uam_wire(uam_line_of(&s->brick, "irq"), uam_line_of(rx, "in4"));
    tm_sealed(m);
    wr(s, 1, 'h');
    EQ64(sc->n, 1, "a byte out");
    EQ64(rd(s, 0) & 0x02, 0x02, "TI");
    EQ64(lv[4], 1, "TI raises the line");
    wr(s, 0, 0x00);
    EQ64(lv[4], 0, "clearing TI lowers it");
    uam_stream_input(&sc->cd.backend, 0, "ab", 2);
    EQ64(rd(s, 0) & 0x01, 0, "nothing received with REN clear");
    wr(s, 0, 0x50);                                      /* mode 1, REN */
    EQ64(rd(s, 0) & 0x05, 0x05, "RI and RB8");
    EQ64(rd(s, 1), 'a', "the first byte");
    EQ64(rd(s, 1), 'a', "reading SBUF does not take the next");
    wr(s, 0, 0x50);                                      /* clear RI */
    EQ64(rd(s, 1), 'b', "the second byte once RI is cleared");
    EQ64(uam_mcs51_serial_feed(s, "xyz", 3), 3, "feed");
    tm_free(m);   /* the console with it */
}

/* A bank-select register joined to the hart's "code-bank": each value written sets the
 * banks, fetch from bits 1:0, MOVC from bits 5:4. */
static void test_code_bank_port(void)
{
    uam_machine *m = machine_open(&uam_mcs51_cip51_ref);
    uam_device *bank = uam_mcs51_reg_create(m, "bank", 0x12);
    CHECK(bank && uam_port_join_named(m, "bank:value", "hart0:code-bank") == UAM_OK, "join");
    tm_seal_at(m, 0x400);
    uam_xlate x;
    uam_cpu *c = uam_machine_cpu(m, 0);
    uam_device_ops_of(bank)->write(bank, 0, 1, 0xE3);
    c->isa->translate(c, 0x8123, UAM_XLATE_FETCH, &x);
    EQ64(x.paddr, 0x18123, "a write: fetch from block 3");
    c->isa->translate(c, 0x8123, UAM_XLATE_LOAD, &x);
    EQ64(x.paddr, 0x10123, "MOVC from block 2 (bits 7:6 ignored)");
    tm_free(m);
}

int main(void)
{
    test_entry();
    test_levels();
    test_ie_shadow();
    test_hook_after_ie();
    test_sfr_pages();
    test_banks();
    test_code_bank_port();
    test_priv();
    test_configure();
    test_timer();
    test_serial();
    printf("test_mcs51: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
