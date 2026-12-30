/*
 * regbench.c - What a device register access, a save and a restore cost, per device type.
 *
 * Every stock device type that has a register decode of its own (the 27 types of the
 * devices with registers other than the hand-written ones) is placed on a small sealed
 * machine of its own, as the device pins place it, and timed:
 *
 *   - for one register of each kind the type has (plain storage, a callback, an overlay
 *     chosen by another register, a window behind an index, an array, an alias), a read
 *     and a write, each two ways: `bus`, through uam_bus_read / uam_bus_write as a guest
 *     access arrives after the JIT's bridge, and `op`, the device's own read or write op
 *     called directly (the decode alone);
 *   - for an index/data window a driver goes through (the I/O APIC's, the VGA CRT
 *     controller's), the index write and the data access as one `pair`, through the bus;
 *   - `save`: one record into a new writer;
 *   - `restore`: as the fuzz harness restores each execution: a reader over the record on
 *     the machine's scheduler with a fixed id, every timer cancelled, the record read, the
 *     timers armed again, the reader freed. The record is taken once, after a scenario
 *     left the device busy (bytes in a FIFO, a timer armed).
 *
 * First the three headlines: the 16550's receive path under fuzzing (4096 bytes put into
 * its FIFO outside the timed loop, then LSR and RBR read per byte, the pair timed), the
 * PLIC's claim and complete with a level source held high, and one execution's device
 * restore on rv32-ref (its 16550 holding a seed's bytes, its CLINT and its PLIC).
 *
 * Then the hand-written families, whose accesses no table serves (their register names
 * are names-only tables for tools): the local APIC's EOI and TPR, the 8259's command and
 * mask ports, the 8254's counter and control word, PCI's CONFIG_ADDRESS and CONFIG_DATA.
 *
 * Last, the library against hand-written code: the UART in miniature of test_regs.c
 * (tests/unit/regs_mini_uart.h) as a table and as a switch, its LSR+RBR pair and a THR
 * write through the bus, without and with a slot shift (`table` and `hand` rows).
 *
 * Before the last, the I2C bus (uam/i2c.h; REDESIGN 25.11's bar): a byte of a transaction, each a
 * command written to the test controller's register (boards/i2c_dev.h) and made inside the
 * write, over the bus (`bus`, with 1 and with 8 positions taken) and with the same memory built
 * into the controller (`built-in`); a byte read, one written, and a start, which every target
 * is offered. Then the SPI bus (uam/spi.h) likewise: words of 8 and 32 bits read, a byte
 * written, and a select put up and down again. Then the media base (uam/media.h) at latency 0: a
 * request of one sector and of four to a store in host memory, made inside the write of the test
 * disk's command register (boards/disk.h), through the base (`base`), and by the device's own
 * calls of the store, by way of a buffer (`own, buffer`) or into its window at once
 * (`own, straight`). Then the floppy controller over it: a sector's whole command, its bytes
 * through the DMA controller or through the FIFO.
 *
 * Then the SPU's memory flow controller (uam/dev/spu_mfc.h; REDESIGN 26.9's bar): a get and a put of
 * 16, 128, 4096 and 16384 bytes between the local store and main storage, both RAM, given as a
 * proxy command and, at delay 0, completed inside the call; and again with its addresses translated
 * by a table of 4 KiB pages (uam/dma_map.h), no two of which follow each other.
 *
 * Then a guest's calls (uam/calls.h; the same bar): one RV32 hart in RAM looping over
 * `addi s0,s0,1; ecall; j`, by the interpreter and by the JIT, a whole loop timed, with the call
 * served by an instrument that answers it (`answered`), by a pc hook at the ecall (`pc hook`), by an
 * exception observer that stops the run for this program to serve it (`observer`) - each sets a0
 * and goes on behind the call - and by the guest's own vector (`vector`).
 * After them the calls that raise no exception, x86-64's syscall, the 6502's brk and the Z80's rst
 * (REDESIGN 26.16, S2), in the same loop, answered or served by a pc hook.
 *
 * Each measure is a batch whose size is chosen once (doubled until a batch takes 20 ms),
 * then timed --runs times; the best run is printed in nanoseconds per operation, and the
 * spread (worst minus best, in percent of the best) beside it. One line per measure,
 * tab-separated, in a fixed order, so that two outputs compare by their first five fields
 * (`join`, `paste`). Nothing else is printed and no file is written.
 *
 *   taskset -c 4 build/tests/regbench [--runs N] [--filter TEXT]
 *
 * To compare two builds, run each on the same core, in the same hour, interleaved, the
 * best of ten each; a difference within the spread is no difference. The program sets no
 * CPU affinity itself (the command line does).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "uam/host.h"
#include "uam/machine_core.h"
#include "uam/bus.h"
#include "uam/calls.h"
#include "uam/sched.h"
#include "uam/isa/avr32.h"
#include "uam/isa/mcs51.h"
#include "uam/isa/mips32.h"
#include "uam/isa/riscv.h"
#include "uam/isa/spu.h"
#include "uam/isa/x86.h"
#include "uam/isa/xtensa.h"
#include "uam/dev/acpi_pm.h"
#include "uam/dev/ahci.h"
#include "uam/dev/apic.h"
#include "uam/dev/avr32_intc.h"
#include "uam/dev/clint.h"
#include "uam/dev/fdc.h"
#include "uam/dev/gptimer.h"
#include "uam/dev/hpet.h"
#include "uam/dev/i8237.h"
#include "uam/dev/ipi.h"
#include "uam/dev/lpt.h"
#include "uam/dev/mc146818.h"
#include "uam/dev/mcs51_port.h"
#include "uam/dev/mcs51_serial.h"
#include "uam/dev/nvme.h"
#include "uam/dev/pc_misc.h"
#include "uam/dev/pci.h"
#include "uam/dev/i8254.h"
#include "uam/dev/i8259.h"
#include "uam/dev/pic32_intc.h"
#include "uam/dev/plic.h"
#include "uam/dev/spu_mfc.h"
#include "uam/dma_map.h"
#include "uam/dev/uart16550.h"
#include "uam/dev/vga.h"
#include "uam/dev/virtio_net.h"
#include "uam/regs.h"

#include "../boards/i2c_dev.h"
#include "../boards/disk.h"
#include "../boards/spi_dev.h"
#include "../unit/regs_mini_uart.h"
#include "../../isa/m6502/m6502.h"
#include "../../isa/x86/x86.h"
#include "../../isa/z80/z80.h"

static unsigned    runs = 10;
static const char *filter;

/* ---- timing ------------------------------------------------------------------------- */

static uint64_t ns_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

/* n operations; the nanoseconds they took (what a measure prepares is not counted). */
typedef uint64_t (*bench_fn)(void *ctx, uint64_t n);

static void measure(const char *label, bench_fn fn, void *ctx)
{
    if (filter && !strstr(label, filter))
        return;
    uint64_t n = 1;
    while (fn(ctx, n) < UINT64_C(20000000) && n < (UINT64_C(1) << 40))
        n *= 2;
    uint64_t best = UINT64_MAX, worst = 0;
    for (unsigned r = 0; r < runs; r++) {
        uint64_t ps = fn(ctx, n) * 1000 / n;   /* picoseconds per operation */
        best = ps < best ? ps : best;
        worst = ps > worst ? ps : worst;
    }
    uint64_t spread = best ? (worst - best) * 1000 / best : 0;   /* tenths of a percent */
    printf("%s\t%llu.%llu\t%llu.%llu\n", label, (unsigned long long)(best / 1000),
           (unsigned long long)(best % 1000 / 100), (unsigned long long)(spread / 10),
           (unsigned long long)(spread % 10));
    fflush(stdout);
}

/* ---- machines ----------------------------------------------------------------------- */

typedef struct bm {
    uam_machine *m;
    uam_bus     *bus;
    uam_sched   *sched;
} bm;

static void fail(const char *what)
{
    fprintf(stderr, "regbench: %s\n", what);
    exit(1);
}

static void bm_new(bm *b, const uam_isa *isa)
{
    uam_world *w = uam_world_new();
    b->m = w ? uam_machine_new(w, "main") : NULL;
    if (!b->m || !uam_machine_add_hart(b->m, "hart0", isa))
        fail("no machine");
}

static void bm_map(bm *b, uam_device *d, uint64_t base, uint64_t size, const char *name)
{
    uam_map_attrs at = { .name = name };
    if (!d || uam_space_map_device(uam_machine_space(b->m), d, base, size, &at) != UAM_OK)
        fail("mapping a device");
}

static void bm_seal(bm *b)
{
    if (uam_world_seal(uam_machine_world(b->m)) != UAM_OK)
        fail("sealing");
    b->bus = uam_machine_bus(b->m);
    b->sched = uam_clock_sched(uam_machine_clock(b->m));
}

static void bm_free(bm *b)
{
    uam_world_free(uam_machine_world(b->m));
}

static uam_chardev *bm_cd(bm *b, const char *name)
{
    uam_chardev *cd = uam_chardev_null_create(uam_machine_world(b->m), name);
    if (!cd)
        fail("chardev");
    return cd;
}

#define BASE(i) (UINT64_C(0x40000000) + (uint64_t)(i) * UINT64_C(0x01000000))

static unsigned order_of(const uam_device *d)
{
    return uam_device_ops_of(d)->endian == UAM_ACC_BE ? UAM_ACC_BE : UAM_ACC_LE;
}

static void bus_wr(bm *b, uint64_t addr, unsigned size, unsigned order, uint64_t v)
{
    if (uam_bus_write(b->bus, addr, size, order, v) != UAM_OK)
        fail("a setup write");
}

/* ---- one register ------------------------------------------------------------------- */

typedef struct acc {
    bm         *b;
    uam_device *dev;
    uint64_t    addr, off, val;
    unsigned    size, order;
} acc;

static uint64_t bus_read_n(void *ctx, uint64_t n)
{
    acc *a = ctx;
    uint64_t v, t = ns_now();
    for (uint64_t i = 0; i < n; i++)
        uam_bus_read(a->b->bus, a->addr, a->size, a->order, &v);
    return ns_now() - t;
}

static uint64_t bus_write_n(void *ctx, uint64_t n)
{
    acc *a = ctx;
    uint64_t t = ns_now();
    for (uint64_t i = 0; i < n; i++)
        uam_bus_write(a->b->bus, a->addr, a->size, a->order, a->val);
    return ns_now() - t;
}

static uint64_t op_read_n(void *ctx, uint64_t n)
{
    acc *a = ctx;
    const uam_device_ops *o = uam_device_ops_of(a->dev);
    uint64_t v, t = ns_now();
    for (uint64_t i = 0; i < n; i++)
        o->read(a->dev, a->off, a->size, &v);
    return ns_now() - t;
}

static uint64_t op_write_n(void *ctx, uint64_t n)
{
    acc *a = ctx;
    const uam_device_ops *o = uam_device_ops_of(a->dev);
    uint64_t t = ns_now();
    for (uint64_t i = 0; i < n; i++)
        o->write(a->dev, a->off, a->size, a->val);
    return ns_now() - t;
}

/* A register: its name, its kind, where it is; `sel` writes its index first (a window),
 * once, before the timed loops. */
typedef struct breg {
    const char *name, *kind;
    uint64_t    off;
    unsigned    size;
    uint64_t    val;                /* what the writes write */
    bool        sel;
    uint64_t    sel_off, sel_val;
    unsigned    sel_size;
} breg;

static void time_reg(bm *b, uam_device *d, uint64_t base, const char *type, const breg *r)
{
    acc a = { .b = b, .dev = d, .addr = base + r->off, .off = r->off, .val = r->val,
              .size = r->size, .order = order_of(d) };
    char label[160];
    static const struct { const char *dir, *how; bench_fn fn; } ways[] = {
        { "read", "bus", bus_read_n }, { "read", "op", op_read_n },
        { "write", "bus", bus_write_n }, { "write", "op", op_write_n },
    };
    for (unsigned k = 0; k < 4; k++) {
        if (r->sel)
            bus_wr(b, base + r->sel_off, r->sel_size, a.order, r->sel_val);
        snprintf(label, sizeof(label), "%s\t%s\t%s\t%s\t%s", type, r->name, r->kind,
                 ways[k].dir, ways[k].how);
        measure(label, ways[k].fn, &a);
    }
}

/* ---- save and restore --------------------------------------------------------------- */

typedef struct rec {
    bm        *b;
    uam_brick *br[3];
    unsigned   n;
    uint8_t   *data;
    size_t     len;
} rec;

static void rec_take(rec *r)
{
    uam_state_writer *w = uam_state_writer_new(r->b->sched);
    for (unsigned i = 0; i < r->n; i++) {
        char name[80];
        snprintf(name, sizeof(name), "dev/%s", r->br[i]->name);
        uam_state_begin(w, name);
        r->br[i]->type->save(r->br[i], w);
        uam_state_end(w);
    }
    const uint8_t *d = uam_state_writer_data(w, &r->len);
    r->data = malloc(r->len);
    if (!r->data || !uam_state_writer_ok(w))
        fail("a record");
    memcpy(r->data, d, r->len);
    uam_state_writer_free(w);
}

static uint64_t save_n(void *ctx, uint64_t n)
{
    rec *r = ctx;
    char name[80];
    snprintf(name, sizeof(name), "dev/%s", r->br[0]->name);
    uint64_t t = ns_now();
    for (uint64_t i = 0; i < n; i++) {
        uam_state_writer *w = uam_state_writer_new(r->b->sched);
        uam_state_begin(w, name);
        r->br[0]->type->save(r->br[0], w);
        uam_state_end(w);
        uam_state_writer_free(w);
    }
    return ns_now() - t;
}

/* One reader per restore, as the fuzz harness opens one per execution. */
static uint64_t restore_n(void *ctx, uint64_t n)
{
    rec *r = ctx;
    uint64_t t = ns_now();
    for (uint64_t i = 0; i < n; i++) {
        uam_state_reader *rd = uam_state_reader_new(r->data, r->len, r->b->sched);
        uam_state_reader_set_id(rd, 1);
        uam_sched_cancel_all(r->b->sched);
        for (unsigned k = 0; k < r->n; k++) {
            uam_state_next(rd);
            r->br[k]->type->restore(r->br[k], rd);
            uam_state_leave(rd, r->br[k]->name);
        }
        uam_state_arm_timers(rd);
        if (!uam_state_ok(rd))
            fail(uam_state_error(rd));
        uam_state_reader_free(rd);
    }
    return ns_now() - t;
}

static void time_state(bm *b, uam_device *d, const char *type)
{
    uam_brick *br = &d->brick;
    if (!br->type->save || (br->type->flags & UAM_BRICK_STATELESS))
        return;   /* a view: its owner saves */
    rec r = { .b = b, .br = { br }, .n = 1 };
    rec_take(&r);
    char label[160];
    snprintf(label, sizeof(label), "%s\t-\t-\tsave\t-", type);
    measure(label, save_n, &r);
    snprintf(label, sizeof(label), "%s\t-\t-\trestore\t-", type);
    measure(label, restore_n, &r);
    free(r.data);
}

/* ---- the headlines ------------------------------------------------------------------ */

typedef struct rxpath {
    bm         *b;
    uam_device *uart;
    uint64_t    base;
} rxpath;

static uint64_t rx_n(void *ctx, uint64_t n)
{
    rxpath *x = ctx;
    uint8_t in[4096];
    uint64_t v, spent = 0;
    for (unsigned i = 0; i < sizeof(in); i++)
        in[i] = (uint8_t)(i * 31 + 7);
    for (uint64_t done = 0; done < n;) {
        uint64_t k = n - done < sizeof(in) ? n - done : sizeof(in);
        uam_uart16550_feed(x->uart, in, (size_t)k);
        uint64_t t = ns_now();
        for (uint64_t i = 0; i < k; i++) {
            uam_bus_read(x->b->bus, x->base + 5, 1, UAM_ACC_LE, &v);   /* LSR */
            uam_bus_read(x->b->bus, x->base + 0, 1, UAM_ACC_LE, &v);   /* RBR */
        }
        spent += ns_now() - t;
        done += k;
    }
    return spent;
}

typedef struct claimpath {
    bm      *b;
    uint64_t base;
} claimpath;

static uint64_t claim_n(void *ctx, uint64_t n)
{
    claimpath *x = ctx;
    uint64_t id, t = ns_now();
    for (uint64_t i = 0; i < n; i++) {
        uam_bus_read(x->b->bus, x->base + 0x200004, 4, UAM_ACC_LE, &id);
        uam_bus_write(x->b->bus, x->base + 0x200004, 4, UAM_ACC_LE, id);
    }
    return ns_now() - t;
}

static void headlines(void)
{
    bm b;
    bm_new(&b, &uam_isa_rv32);
    uam_device *uart = uam_uart16550_create(b.m, "uart0", bm_cd(&b, "console"));
    uam_device *clint = uam_clint_create(b.m, "clint", 1);
    uam_device *plic = uam_plic_create(b.m, "plic", 96, 2);
    bm_map(&b, uart, BASE(0), UAM_UART16550_SIZE, NULL);
    bm_map(&b, clint, BASE(1), UAM_CLINT_SIZE, NULL);
    bm_map(&b, plic, BASE(2), UAM_PLIC_SIZE, NULL);
    bm_seal(&b);

    rxpath x = { .b = &b, .uart = uart, .base = BASE(0) };
    measure("headline\t16550\tLSR+RBR\tbus", rx_n, &x);

    uam_plic_input(plic, 7, 1);                              /* a level source, held high */
    bus_wr(&b, BASE(2) + 4 * 7, 4, UAM_ACC_LE, 1);           /* its priority */
    bus_wr(&b, BASE(2) + 0x2000, 4, UAM_ACC_LE, 1u << 7);    /* enabled on context 0 */
    bus_wr(&b, BASE(2) + 0x200000, 4, UAM_ACC_LE, 0);        /* threshold */
    claimpath cp = { .b = &b, .base = BASE(2) };
    measure("headline\triscv,plic0\tclaim+complete\tbus", claim_n, &cp);

    /* One execution's restore: the seed's bytes in the FIFO, the timer compare armed,
     * a source pending. */
    uint8_t seed[64];
    for (unsigned i = 0; i < sizeof(seed); i++)
        seed[i] = (uint8_t)(0x41 + i % 26);
    uam_uart16550_feed(uart, seed, sizeof(seed));
    bus_wr(&b, BASE(0) + 1, 1, UAM_ACC_LE, 0x01);
    bus_wr(&b, BASE(1) + 0x4000, 8, UAM_ACC_LE, 100000);
    rec r = { .b = &b, .br = { &uart->brick, &clint->brick, &plic->brick }, .n = 3 };
    rec_take(&r);
    measure("headline\trv32-ref\trestore\t-", restore_n, &r);
    free(r.data);
    bm_free(&b);
}

/* ---- the types ---------------------------------------------------------------------- */

/* A type of a machine of its own: the device timed, where it is, its registers. */
typedef struct btype {
    const char *type;
    uam_device *dev;
    uint64_t    base;
    const breg *regs;
    unsigned    nregs;
} btype;

#define NB(a) (sizeof(a) / sizeof((a)[0]))

/* The type's registers, then its save and restore (none for a view: its owner saves). */
static void run_type(bm *b, const btype *t)
{
    for (unsigned k = 0; k < t->nregs; k++)
        time_reg(b, t->dev, t->base, t->type, &t->regs[k]);
    time_state(b, t->dev, t->type);
}

/* The registers alone: the type's state is timed after a scenario of its own. */
static void run_regs(bm *b, const btype *t)
{
    for (unsigned k = 0; k < t->nregs; k++)
        time_reg(b, t->dev, t->base, t->type, &t->regs[k]);
}

static void type_ipi(void)
{
    static const breg regs[] = { { "DOORBELL[]", "array", 0x4, 4, 0, false, 0, 0, 0 } };
    bm b;
    bm_new(&b, &uam_isa_mips32);
    uam_device *d = uam_ipi_create(b.m, "ipi", 4);
    bm_map(&b, d, BASE(0), UAM_IPI_SIZE, NULL);
    bm_seal(&b);
    bus_wr(&b, BASE(0) + 8, 4, UAM_ACC_LE, 1);
    run_type(&b, &(btype){ "uam,ipi", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_gptimer(void)
{
    static const breg regs[] = {
        { "STATUS", "plain", 0x4, 4, 0, false, 0, 0, 0 },
        { "LOAD", "callback", 0x8, 4, 100000, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_xtensa);
    uam_device *d = uam_gptimer_create(b.m, "timer");
    bm_map(&b, d, BASE(0), UAM_GPTIMER_SIZE, NULL);
    bm_seal(&b);
    bus_wr(&b, BASE(0) + 0x8, 4, UAM_ACC_LE, 100000);
    bus_wr(&b, BASE(0) + 0x0, 4, UAM_ACC_LE, 7);             /* counting, periodic */
    run_type(&b, &(btype){ "uam,gptimer", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_uart(void)
{
    static const breg regs[] = {
        { "RBR/THR", "overlay", 0x0, 1, 0x41, false, 0, 0, 0 },
        { "LSR", "callback", 0x5, 1, 0, false, 0, 0, 0 },
        { "SCR", "plain", 0x7, 1, 0x5A, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_rv32);
    uam_device *d = uam_uart16550_create(b.m, "uart0", bm_cd(&b, "console"));
    bm_map(&b, d, BASE(0), UAM_UART16550_SIZE, NULL);
    bm_seal(&b);
    bus_wr(&b, BASE(0) + 3, 1, UAM_ACC_LE, 0x03);
    run_regs(&b, &(btype){ "16550a-uart", d, BASE(0), regs, NB(regs) });
    uint8_t seed[64];
    memset(seed, 0x55, sizeof(seed));
    uam_uart16550_feed(d, seed, sizeof(seed));                /* busy: bytes in the FIFO */
    time_state(&b, d, "16550a-uart");
    bm_free(&b);
}

static void type_plic(void)
{
    static const breg regs[] = {
        { "PRIORITY[]", "array", 0x1C, 4, 1, false, 0, 0, 0 },
        { "CLAIM0/COMPLETE0", "callback", 0x200004, 4, 0, false, 0, 0, 0 },
        { "THRESHOLD0", "plain", 0x200000, 4, 0, false, 0, 0, 0 },
        { "ENABLE0[]", "array", 0x2000, 4, 1u << 9, false, 0, 0, 0 },
        { "PENDING[]", "array", 0x1000, 4, 0, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_rv32);
    uam_device *d = uam_plic_create(b.m, "plic", 96, 2);
    bm_map(&b, d, BASE(0), UAM_PLIC_SIZE, NULL);
    bm_seal(&b);
    uam_plic_input(d, 9, 1);
    bus_wr(&b, BASE(0) + 4 * 9, 4, UAM_ACC_LE, 2);
    run_type(&b, &(btype){ "riscv,plic0", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

/* An index register written, then the data register behind it read or written. */
typedef struct selpair {
    bm      *b;
    uint64_t sel, data, idx, val;
    bool     write;
    unsigned size;      /* of both accesses; 0: 4 */
} selpair;

static uint64_t selpair_n(void *ctx, uint64_t n)
{
    selpair *x = ctx;
    const unsigned sz = x->size ? x->size : 4;
    uint64_t v, t = ns_now();
    for (uint64_t i = 0; i < n; i++) {
        uam_bus_write(x->b->bus, x->sel, sz, UAM_ACC_LE, x->idx);
        if (x->write)
            uam_bus_write(x->b->bus, x->data, sz, UAM_ACC_LE, x->val);
        else
            uam_bus_read(x->b->bus, x->data, sz, UAM_ACC_LE, &v);
    }
    return ns_now() - t;
}

static void type_ioapic(void)
{
    static const breg regs[] = {
        { "IOREGSEL", "plain", 0x00, 4, 0x10, false, 0, 0, 0 },
        { "IOWIN:RTE[0].lo", "window", 0x10, 4, 0x10030, true, 0x00, 0x10, 4 },
        { "EOI", "callback", 0x40, 4, 0x30, false, 0, 0, 0 },
        { "IOWIN:RTE[5].hi", "window", 0x10, 4, 0x01000000, true, 0x00, 0x1B, 4 },
    };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_device *d = uam_ioapic_create(b.m, "ioapic", 0);
    bm_map(&b, d, BASE(0), UAM_IOAPIC_SIZE, NULL);
    bm_seal(&b);
    run_type(&b, &(btype){ "x86,ioapic", d, BASE(0), regs, NB(regs) });
    /* A driver's whole access to a redirection entry: the index, then the data. */
    selpair rp = { .b = &b, .sel = BASE(0), .data = BASE(0) + 0x10, .idx = 0x1A,
                   .val = 0x10035, .write = false };
    measure("x86,ioapic\tIOREGSEL+IOWIN:RTE[5].lo\tpair\tread\tbus", selpair_n, &rp);
    selpair wp = rp;
    wp.write = true;
    measure("x86,ioapic\tIOREGSEL+IOWIN:RTE[5].lo\tpair\twrite\tbus", selpair_n, &wp);
    bm_free(&b);
}

static void type_byte(const char *type, uam_device *(*mk)(bm *b), const char *name,
                      const char *kind, uint64_t val)
{
    const breg regs[] = { { name, kind, 0, 1, val, false, 0, 0, 0 } };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_device *d = mk(&b);
    bm_map(&b, d, BASE(0), 1, NULL);
    bm_seal(&b);
    run_type(&b, &(btype){ type, d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static uam_device *mk_port92(bm *b) { return uam_pc_sysctl_create(b->m, "port92"); }
static uam_device *mk_postcode(bm *b) { return uam_postcode_create(b->m, "postcode"); }
static uam_device *mk_smi(bm *b) { return uam_smi_port_create(b->m, "smi"); }
static uam_device *mk_debugcon(bm *b)
{
    return uam_debugcon_create(b->m, "debugcon", bm_cd(b, "debug"), 0xE9);
}

static void type_lpt(void)
{
    static const breg regs[] = {
        { "DATA", "plain", 0x0, 1, 0x41, false, 0, 0, 0 },
        { "STATUS", "plain", 0x1, 1, 0x00, false, 0, 0, 0 },
        { "CONTROL", "callback", 0x2, 1, 0x0C, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_device *d = uam_lpt_create(b.m, "lpt", bm_cd(&b, "printer"));
    bm_map(&b, d, BASE(0), 3, NULL);
    bm_seal(&b);
    run_type(&b, &(btype){ "pc,parallel", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_i8237(void)
{
    static const breg dma1[] = {
        { "ADDR0", "array", 0x0, 1, 0x12, false, 0, 0, 0 },
        { "MODE", "plain", 0xB, 1, 0x46, false, 0, 0, 0 },
        { "STATUS/COMMAND", "callback", 0x8, 1, 0x00, false, 0, 0, 0 },
        { "SINGLE_MASK", "callback", 0xA, 1, 0x02, false, 0, 0, 0 },
    };
    static const breg dma2[] = {
        { "ADDR5", "array", 0x4, 1, 0x12, false, 0, 0, 0 },
        { "STATUS/COMMAND.2", "callback", 0x10, 1, 0x00, false, 0, 0, 0 },
    };
    static const breg page[] = { { "PAGE[]", "array", 0x1, 1, 0x03, false, 0, 0, 0 } };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    if (uam_space_map_ram(uam_machine_space(b.m), "ram", 0, 0x10000) != UAM_OK)
        fail("RAM");
    uam_device *d = uam_i8237_create(b.m, "dma", uam_machine_space(b.m));
    bm_map(&b, d, BASE(0), 16, NULL);
    bm_map(&b, uam_i8237_dma2(d), BASE(1), 32, "dma2");
    bm_map(&b, uam_i8237_page(d), BASE(2), 15, "dma-page");
    bm_seal(&b);
    bus_wr(&b, BASE(0) + 0xB, 1, UAM_ACC_LE, 0x46);          /* channel 2: single, write */
    bus_wr(&b, BASE(0) + 0x5, 1, UAM_ACC_LE, 0xFF);
    run_type(&b, &(btype){ "pc,8237-dma", d, BASE(0), dma1, NB(dma1) });
    run_type(&b, &(btype){ "pc,8237-dma2", uam_i8237_dma2(d), BASE(1), dma2, NB(dma2) });
    run_type(&b, &(btype){ "pc,dma-page", uam_i8237_page(d), BASE(2), page, NB(page) });
    bm_free(&b);
}

static void type_rtc(void)
{
    static const breg bank0[] = {
        { "INDEX", "plain", 0x0, 1, 0x0E, false, 0, 0, 0 },
        { "DATA:RAM[0x0E]", "window", 0x1, 1, 0x5A, true, 0x0, 0x0E, 1 },
        { "DATA:SEC", "callback", 0x1, 1, 0x30, true, 0x0, 0x00, 1 },
        { "DATA:A", "callback", 0x1, 1, 0x26, true, 0x0, 0x0A, 1 },
        { "DATA:C", "callback", 0x1, 1, 0x00, true, 0x0, 0x0C, 1 },
    };
    static const breg bank1[] = {
        { "DATA1:RAM[0x10]", "window", 0x1, 1, 0x5A, true, 0x0, 0x10, 1 },
    };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_device *d = uam_mc146818_create(b.m, "rtc", UINT64_C(1767225600));
    bm_map(&b, d, BASE(0), 2, NULL);
    bm_map(&b, uam_mc146818_bank1(d), BASE(1), 2, "rtc-bank1");
    bm_seal(&b);
    bus_wr(&b, BASE(0), 1, UAM_ACC_LE, 0x0B);
    bus_wr(&b, BASE(0) + 1, 1, UAM_ACC_LE, 0x42);            /* periodic interrupt on */
    run_type(&b, &(btype){ "pc,rtc-cmos", d, BASE(0), bank0, NB(bank0) });
    run_type(&b, &(btype){ "pc,rtc-cmos-bank1", uam_mc146818_bank1(d), BASE(1), bank1,
                           NB(bank1) });
    bm_free(&b);
}

static void type_hpet(void)
{
    static const breg regs[] = {
        { "GEN_CONF", "plain", 0x010, 8, 1, false, 0, 0, 0 },
        { "MAIN_CNT", "callback", 0x0F0, 8, 0, false, 0, 0, 0 },
        { "TIMn_COMP[]", "array", 0x108, 8, 1000000, false, 0, 0, 0 },
        { "GEN_INT_STS", "callback", 0x020, 8, 1, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_device *d = uam_hpet_create(b.m, "hpet");
    bm_map(&b, d, BASE(0), UAM_HPET_SIZE, NULL);
    bm_seal(&b);
    bus_wr(&b, BASE(0) + 0x100, 8, UAM_ACC_LE, 0x4C);        /* timer 0 periodic, enabled */
    bus_wr(&b, BASE(0) + 0x108, 8, UAM_ACC_LE, 1000000);
    bus_wr(&b, BASE(0) + 0x010, 8, UAM_ACC_LE, 1);
    run_type(&b, &(btype){ "ia-pc,hpet", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_acpi_pm(void)
{
    static const breg regs[] = {
        { "PM1_EN", "plain", 0x02, 2, 0x0121, false, 0, 0, 0 },
        { "PM_TMR", "callback", 0x08, 4, 0, false, 0, 0, 0 },
        { "PM1_STS", "callback", 0x00, 2, 0x0001, false, 0, 0, 0 },
        { "GPE0_STS[]", "array", 0x20, 1, 0xFF, false, 0, 0, 0 },
    };
    const uam_acpi_pm_layout lay = { .size = 0x80, .pm1_evt = 0x00, .pm1_cnt = 0x04,
                                     .pm_tmr = 0x08, .gpe0 = 0x20, .gpe0_len = 16,
                                     .tmr_32bit = false };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_device *d = uam_acpi_pm_create(b.m, "pm", &lay, NULL);
    bm_map(&b, d, BASE(0), lay.size, NULL);
    bm_seal(&b);
    bus_wr(&b, BASE(0) + 0x02, 2, UAM_ACC_LE, 0x0001);       /* the timer's interrupt on */
    run_type(&b, &(btype){ "acpi,pm-registers", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

/* A PCI function's BAR placed by configuration writes, as firmware places it. */
static uam_pci_bus *pci_bus(bm *b)
{
    uam_pci_bus *pb = uam_pci_bus_create(b->m, "pci", uam_machine_space(b->m),
                                          UINT64_C(0x60000000));
    if (!pb)
        fail("PCI bus");
    return pb;
}

static void pci_place(uam_pci_bus *pb, unsigned bar, uint64_t base)
{
    uam_pci_cfg_write(pb, 0, 1u << 3, UAM_PCI_BAR0 + 4 * bar, 4, (uint32_t)base);
    uam_pci_cfg_write(pb, 0, 1u << 3, UAM_PCI_COMMAND, 2,
                      UAM_PCI_CMD_MEM | UAM_PCI_CMD_MASTER);
}

static void type_ahci(void)
{
    static const breg regs[] = {
        { "CCC_CTL", "plain", 0x14, 4, 0, false, 0, 0, 0 },
        { "P_CLB[]", "array", 0x100, 4, 0x1000, false, 0, 0, 0 },
        { "P_CMD[]", "callback", 0x118, 4, 0x10, false, 0, 0, 0 },
        { "P_IS[]", "callback", 0x110, 4, 0xFFFFFFFF, false, 0, 0, 0 },
        { "P_CI[]", "callback", 0x138, 4, 0x1, false, 0, 0, 0 },
        { "IS", "callback", 0x08, 4, 0x1, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_pci_bus *pb = pci_bus(&b);
    uam_device *d = uam_ahci_create(b.m, "ahci", 2, 0xFFFE, 0x0001, 0);
    if (!d || uam_pci_register(pb, uam_ahci_func(d), 1, 0) != UAM_OK)
        fail("ahci");
    bm_seal(&b);
    pci_place(pb, 5, BASE(1));
    run_type(&b, &(btype){ "ahci", d, BASE(1), regs, NB(regs) });
    bm_free(&b);
}

static void type_nvme(void)
{
    static const breg regs[] = {
        { "AQA", "plain", 0x24, 4, 0x001F001F, false, 0, 0, 0 },
        { "INTMS", "alias", 0x0C, 4, 1, false, 0, 0, 0 },
        { "DBL[]", "array", 0x1000, 4, 0, false, 0, 0, 0 },
        { "CSTS", "callback", 0x1C, 4, 0, false, 0, 0, 0 },
        { "CQ_HDBL[]", "array", 0x1004, 4, 0, false, 0, 0, 0 },
        { "INTMC", "alias", 0x10, 4, 1, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_pci_bus *pb = pci_bus(&b);
    uam_device *d = uam_nvme_create(b.m, "nvme", 0xFFFE, 0x0002, 0);
    if (!d || uam_pci_register(pb, uam_nvme_func(d), 1, 0) != UAM_OK)
        fail("nvme");
    bm_seal(&b);
    pci_place(pb, 0, BASE(1));
    run_type(&b, &(btype){ "nvme", d, BASE(1), regs, NB(regs) });
    bm_free(&b);
}

static void type_virtio(void)
{
    static const breg regs[] = {
        { "QueueSel", "plain", 0x30, 4, 0, false, 0, 0, 0 },
        { "QueueNum[q]", "window", 0x38, 4, 64, true, 0x30, 0, 4 },
        { "Status", "callback", 0x70, 4, 0x3, false, 0, 0, 0 },
        { "InterruptStatus", "plain", 0x60, 4, 0, false, 0, 0, 0 },
        { "InterruptACK", "alias", 0x64, 4, 0x1, false, 0, 0, 0 },
        { "QueueNotify", "callback", 0x50, 4, 0x1, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_rv32);
    uam_netdev *na = NULL, *nb = NULL;
    if (uam_space_map_ram(uam_machine_space(b.m), "ram", 0, 0x100000) != UAM_OK ||
        uam_netdev_pair_create(uam_machine_world(b.m), "net-a", "net-b", &na, &nb) != UAM_OK)
        fail("virtio partners");
    uam_device *d = uam_virtio_net_create(b.m, "net", uam_machine_space(b.m), na, NULL);
    bm_map(&b, d, BASE(0), UAM_VIRTIO_MMIO_SIZE, NULL);
    bm_seal(&b);
    run_type(&b, &(btype){ "virtio-net-mmio", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_clint(void)
{
    static const breg regs[] = {
        { "MSIP[]", "array", 0x0, 4, 0, false, 0, 0, 0 },
        { "MTIMECMP[]", "array", 0x4000, 8, 100000000, false, 0, 0, 0 },
        { "MTIME", "callback", 0xBFF8, 8, 0, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_rv32);
    uam_device *d = uam_clint_create(b.m, "clint", 1);
    bm_map(&b, d, BASE(0), UAM_CLINT_SIZE, NULL);
    bm_seal(&b);
    run_type(&b, &(btype){ "riscv,aclint", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_avr32(void)
{
    static const breg regs[] = {
        { "IPR[]", "array", 0x4, 4, 0x40000010, false, 0, 0, 0 },
        { "ICR0", "callback", 0x20C, 4, 0, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_avr32);
    uam_device *d = uam_avr32_intc_create(b.m, "intc", 32);
    bm_map(&b, d, BASE(0), UAM_AVR32_INTC_SIZE, NULL);
    bm_seal(&b);
    uam_avr32_intc_input(d, 33, 1);
    run_type(&b, &(btype){ "avr32,intc", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_pic32(void)
{
    static const breg regs[] = {
        { "INTCON", "plain", 0x000, 4, 0x1000, false, 0, 0, 0 },
        { "IFSSET[]", "alias", 0x038, 4, 0, false, 0, 0, 0 },
        { "IPC[]", "array", 0x0A0, 4, 0x04040404, false, 0, 0, 0 },
        { "INTSTAT", "callback", 0x010, 4, 0, false, 0, 0, 0 },
        { "IFSCLR[]", "alias", 0x034, 4, 0x1, false, 0, 0, 0 },
        { "IECSET[]", "alias", 0x068, 4, 0x1, false, 0, 0, 0 },
    };
    const uam_pic32_intc_config cfg = { .n_irqs = 96, .n_vectors = 64, .srs_priority = 7 };
    bm b;
    bm_new(&b, &uam_isa_mips32);
    uam_device *d = uam_pic32_intc_create(b.m, "intc", &cfg);
    bm_map(&b, d, BASE(0), UAM_PIC32_INTC_SIZE, NULL);
    bm_seal(&b);
    run_type(&b, &(btype){ "pic32,intc", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_sfr(void)
{
    static const breg regs[] = { { "SFR", "callback", 0x0, 1, 0x3C, false, 0, 0, 0 } };
    bm b;
    bm_new(&b, &uam_isa_mcs51);
    uam_device *d = uam_mcs51_port_create(b.m, "p1");
    bm_map(&b, d, BASE(0), 1, NULL);
    bm_seal(&b);
    uam_mcs51_port_set_pins(d, 0xA5);
    run_type(&b, &(btype){ "uam,mcs51-sfr-byte", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_serial(void)
{
    static const breg regs[] = {
        { "SCON", "plain", 0x0, 1, 0x50, false, 0, 0, 0 },
        { "SBUF", "callback", 0x1, 1, 0x41, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_mcs51);
    uam_device *d = uam_mcs51_serial_create(b.m, "serial0", bm_cd(&b, "console"));
    bm_map(&b, d, BASE(0), UAM_MCS51_SERIAL_SIZE, NULL);
    bm_seal(&b);
    run_regs(&b, &(btype){ "uam,mcs51-serial", d, BASE(0), regs, NB(regs) });
    uint8_t in[16];
    memset(in, 0x33, sizeof(in));
    uam_mcs51_serial_feed(d, in, sizeof(in));                 /* busy: bytes in the FIFO */
    time_state(&b, d, "uam,mcs51-serial");
    bm_free(&b);
}

static void type_vga(void)
{
    static const breg io[] = {
        { "MISC-WRITE", "plain", 0x12, 1, 0x67, false, 0, 0, 0 },
        { "CRTC-DATA", "overlay", 0x25, 1, 0x50, true, 0x24, 0x0E, 1 },
        { "SEQ[2]", "window", 0x15, 1, 0x0F, true, 0x14, 0x02, 1 },
        { "DAC-DATA", "callback", 0x19, 1, 0x20, true, 0x18, 0x00, 1 },
        { "INPUT-STATUS-1", "callback", 0x2A, 1, 0x00, false, 0, 0, 0 },
    };
    static const breg mem[] = { { "VRAM[]", "callback", 0x18000, 1, 0x41, false, 0, 0, 0 } };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_pci_bus *pb = pci_bus(&b);
    uam_device *v = uam_vga_create(b.m, "vga", 0xFFFE, 0x0004, 0);
    if (!v || uam_pci_register(pb, uam_vga_func(v), 1, 0) != UAM_OK)
        fail("vga");
    bm_map(&b, uam_vga_io(v), BASE(0), UAM_VGA_IO_SIZE, "vga-io");
    bm_map(&b, uam_vga_mem(v), BASE(1), UAM_VGA_MEM_SIZE, "vga-mem");
    bm_seal(&b);
    bus_wr(&b, BASE(0) + 0x12, 1, UAM_ACC_LE, 0x67);         /* colour: CRTC at 0x3D4 */
    run_regs(&b, &(btype){ "vga", uam_vga_io(v), BASE(0), io, NB(io) });
    /* A driver's CRTC update: the index, then the data (the cursor location). */
    selpair cp = { .b = &b, .sel = BASE(0) + 0x24, .data = BASE(0) + 0x25, .idx = 0x0F,
                   .val = 0x50, .write = true, .size = 1 };
    measure("vga\tCRTC-INDEX+CRTC-DATA\tpair\twrite\tbus", selpair_n, &cp);
    time_state(&b, v, "vga");
    run_regs(&b, &(btype){ "vga-memory", uam_vga_mem(v), BASE(1), mem, NB(mem) });
    bm_free(&b);
}

/* ---- the mini-UART: a table against its hand-written twin --------------------------- */

/* The UART in miniature of test_regs.c (regs_mini_uart.h), placed twice on one machine:
 * as a register table and as a switch over the same state. RBR sits in a chain of three
 * at offset 0 (DLL under LCR.DLAB, RBR read, THR write); LSR is a pure read callback
 * alone. The pair: LSR and RBR read per byte, the FIFO set full again (one store) every
 * 16 pairs inside the timed loop, the same for both. THR: a write at offset 0. Without a
 * slot shift (`mini-uart`) and with registers 4 bytes apart (`mini-uart-shift2`). */
typedef struct mupath {
    bm      *b;
    mu      *u;
    uint64_t base;
    unsigned shift;
} mupath;

static uint64_t mu_rx_n(void *ctx, uint64_t n)
{
    mupath *x = ctx;
    const uint64_t lsr = x->base + (UINT64_C(5) << x->shift), rbr = x->base;
    uint64_t v, t = ns_now();
    for (uint64_t i = 0; i < n; i++) {
        if (!(i & 15))
            x->u->n = 16;
        uam_bus_read(x->b->bus, lsr, 1, UAM_ACC_LE, &v);
        uam_bus_read(x->b->bus, rbr, 1, UAM_ACC_LE, &v);
    }
    return ns_now() - t;
}

static uint64_t mu_thr_n(void *ctx, uint64_t n)
{
    mupath *x = ctx;
    uint64_t t = ns_now();
    for (uint64_t i = 0; i < n; i++)
        uam_bus_write(x->b->bus, x->base, 1, UAM_ACC_LE, 0x41);
    return ns_now() - t;
}

static void mini_uart(unsigned shift)
{
    bm b;
    bm_new(&b, &uam_isa_rv32);
    mu *t = uam_reg_device_new(b.m, "ut", sizeof(mu), &mt_ops_le, &mt_table);
    mu *h = uam_device_new(b.m, "uh", sizeof(mu), &mh_ops_le);
    if (!t || !h)
        fail("mini-uart");
    uam_reg_device_set_slots(&t->rd, shift);
    h->shift = shift;
    uam_line_out(&t->rd.dev.brick, "irq", &t->irq);
    uam_line_out(&h->rd.dev.brick, "irq", &h->irq);
    bm_map(&b, &t->rd.dev, BASE(0), UINT64_C(8) << shift, NULL);
    bm_map(&b, &h->rd.dev, BASE(1), UINT64_C(8) << shift, NULL);
    bm_seal(&b);
    for (unsigned k = 0; k < 16; k++)
        t->fifo[k] = h->fifo[k] = (uint8_t)(0x41 + k);
    const char *type = shift ? "mini-uart-shift2" : "mini-uart";
    char label[160];
    static const struct { const char *reg, *dir; bench_fn fn; } ways[] = {
        { "LSR+RBR", "read", mu_rx_n }, { "THR", "write", mu_thr_n },
    };
    for (unsigned k = 0; k < 2; k++) {
        mupath xt = { .b = &b, .u = t, .base = BASE(0), .shift = shift };
        mupath xh = { .b = &b, .u = h, .base = BASE(1), .shift = shift };
        snprintf(label, sizeof(label), "%s\t%s\ttable\t%s\tbus", type, ways[k].reg, ways[k].dir);
        measure(label, ways[k].fn, &xt);
        snprintf(label, sizeof(label), "%s\t%s\thand\t%s\tbus", type, ways[k].reg, ways[k].dir);
        measure(label, ways[k].fn, &xh);
    }
    bm_free(&b);
}

/* ---- the hand-written families -------------------------------------------------------- */

static void type_lapic(void)
{
    static const breg regs[] = {
        { "EOI", "callback", 0xB0, 4, 0, false, 0, 0, 0 },
        { "TPR", "callback", 0x80, 4, 0x10, false, 0, 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_device *d = uam_lapic_create(b.m, "lapic", 100000000u, 0);
    bm_map(&b, d, BASE(0), UAM_LAPIC_SIZE, NULL);
    bm_seal(&b);
    uam_lapic_set_enabled(d, true);
    bus_wr(&b, BASE(0) + 0xF0, 4, UAM_ACC_LE, 0x1FF);        /* SVR: software enabled */
    run_type(&b, &(btype){ "lapic", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_i8259(void)
{
    static const breg regs[] = {
        { "IMR", "callback", 0x1, 1, 0xFB, false, 0, 0, 0 },
        { "IRR/OCW2", "callback", 0x0, 1, 0x20, false, 0, 0, 0 },   /* a write: EOI */
    };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_device *d = uam_i8259_create(b.m, "pic");
    bm_map(&b, d, BASE(0), 2, NULL);
    bm_map(&b, uam_i8259_slave(d), BASE(1), 2, NULL);
    bm_seal(&b);
    /* ICW1..ICW4, as firmware initialises the master: vectors at 0x20, cascade on 2 */
    bus_wr(&b, BASE(0), 1, UAM_ACC_LE, 0x11);
    bus_wr(&b, BASE(0) + 1, 1, UAM_ACC_LE, 0x20);
    bus_wr(&b, BASE(0) + 1, 1, UAM_ACC_LE, 0x04);
    bus_wr(&b, BASE(0) + 1, 1, UAM_ACC_LE, 0x01);
    run_type(&b, &(btype){ "pc,8259-pic", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_i8254(void)
{
    static const breg regs[] = {
        { "COUNTER[0]", "callback", 0x0, 1, 0x00, false, 0, 0, 0 },
        { "CONTROL_WORD", "callback", 0x3, 1, 0x00, false, 0, 0, 0 },   /* a latch command */
    };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_device *d = uam_i8254_create(b.m, "pit");
    bm_map(&b, d, BASE(0), 4, NULL);
    bm_seal(&b);
    bus_wr(&b, BASE(0) + 3, 1, UAM_ACC_LE, 0x34);   /* counter 0: rate generator, lo/hi */
    bus_wr(&b, BASE(0), 1, UAM_ACC_LE, 0x00);
    bus_wr(&b, BASE(0), 1, UAM_ACC_LE, 0x10);
    run_type(&b, &(btype){ "pc,8254-pit", d, BASE(0), regs, NB(regs) });
    bm_free(&b);
}

static void type_pci_cam(void)
{
    static const breg regs[] = {
        { "CONFIG_ADDRESS", "callback", 0x0, 4, 0x8000083C, false, 0, 0, 0 },
        /* 00:01.0 +0x3C (INT_LINE): selected once, then read and written */
        { "CONFIG_DATA", "callback", 0x4, 4, 0x0B, true, 0x0, 0x8000083C, 4 },
    };
    bm b;
    bm_new(&b, &uam_isa_x86_64);
    uam_pci_bus *pb = pci_bus(&b);
    uam_device *d = uam_ahci_create(b.m, "ahci", 2, 0xFFFE, 0x0001, 0);
    if (!d || uam_pci_register(pb, uam_ahci_func(d), 1, 0) != UAM_OK)
        fail("ahci");
    bm_map(&b, uam_pci_cam(pb), BASE(0), 8, NULL);
    bm_seal(&b);
    run_type(&b, &(btype){ "pci,host-cam", uam_pci_cam(pb), BASE(0), regs, NB(regs) });
    bm_free(&b);
}

/* ---- the I2C bus -------------------------------------------------------------------------- */

#define I2C_RUN 200u        /* bytes written behind one pointer (the memory takes 240) */

typedef struct i2cb {
    bm      *b;
    uint32_t cmd;           /* repeated; WRITE: a new pointer every I2C_RUN bytes */
} i2cb;

static void i2c_wr(bm *b, uint32_t off, uint32_t v) { bus_wr(b, BASE(0) + off, 4, UAM_ACC_LE, v); }

static uint64_t i2c_n(void *ctx, uint64_t n)
{
    const i2cb *x = ctx;
    const bool wr = x->cmd == TEST_I2C_WRITE;
    i2c_wr(x->b, TEST_I2CCTL_ADDR, wr || x->cmd == TEST_I2C_START ? 0x50 : 0xD0);
    i2c_wr(x->b, TEST_I2CCTL_DATA, 0);
    i2c_wr(x->b, TEST_I2CCTL_CMD, TEST_I2C_START);
    const uint64_t t = ns_now();
    for (uint64_t i = 0; i < n; i++) {
        if (wr && i % I2C_RUN == 0)
            uam_bus_write(x->b->bus, BASE(0) + TEST_I2CCTL_CMD, 4, UAM_ACC_LE,
                          TEST_I2C_START | TEST_I2C_WRITE);
        uam_bus_write(x->b->bus, BASE(0) + TEST_I2CCTL_CMD, 4, UAM_ACC_LE, x->cmd);
    }
    return ns_now() - t;
}

/* targets 0: the memory built into the controller. */
static void i2c_bus(unsigned targets)
{
    static const struct { const char *name; uint32_t cmd; } cmds[] = {
        { "read a byte", TEST_I2C_READ }, { "write a byte", TEST_I2C_WRITE },
        { "start", TEST_I2C_START },
    };
    bm b;
    bm_new(&b, &uam_isa_rv32);
    uam_device *c = test_i2cctl_create(b.m, "ctl");
    if (!c || !uam_i2c_bus_create(b.m, "i2c0", 8)
        || uam_port_join_named(b.m, "ctl:bus", "i2c0:bus") != UAM_OK)
        fail("an I2C bus");
    for (unsigned k = 0; k < (targets ? targets : 1); k++) {
        char name[8], need[16], offer[16];
        snprintf(name, sizeof(name), "mem%u", k);
        snprintf(need, sizeof(need), "i2c0:t%u", k);
        snprintf(offer, sizeof(offer), "%s:i2c", name);
        uam_device *t = test_i2cmem_create(b.m, name, (uint8_t)(0x50 + k), 0);
        if (!t || uam_port_join_named(b.m, need, offer) != UAM_OK)
            fail("an I2C target");
        if (!targets)
            test_i2cctl_builtin(c, t);
    }
    bm_map(&b, c, BASE(0), TEST_I2CCTL_SIZE, NULL);
    bm_seal(&b);
    i2c_wr(&b, TEST_I2CCTL_TIME, 0);
    for (unsigned k = 0; k < NB(cmds); k++) {
        char label[120], how[24] = "built-in";
        if (targets)
            snprintf(how, sizeof(how), "bus, %u target%s", targets, targets > 1 ? "s" : "");
        snprintf(label, sizeof(label), "test,i2c-ctl\ttransfer\t%s\t%s\tbus", cmds[k].name, how);
        measure(label, i2c_n, &(i2cb){ .b = &b, .cmd = cmds[k].cmd });
    }
    bm_free(&b);
}

/* ---- the SPI bus -------------------------------------------------------------------------- */

typedef struct spib {
    bm      *b;
    uint32_t cmd, bits;     /* cmd 0: the select, up and down */
} spib;

static void spi_wr(bm *b, uint32_t off, uint32_t v) { bus_wr(b, BASE(0) + off, 4, UAM_ACC_LE, v); }

static uint64_t spi_n(void *ctx, uint64_t n)
{
    const spib *x = ctx;
    spi_wr(x->b, TEST_SPICTL_SELECT, 0);
    if (x->cmd) {
        spi_wr(x->b, TEST_SPICTL_SELECT, 1);
        spi_wr(x->b, TEST_SPICTL_CTRL, TEST_SPI_CTRL(16, 0, 0));
        spi_wr(x->b, TEST_SPICTL_DATA, x->cmd << 8);
        spi_wr(x->b, TEST_SPICTL_CTRL, TEST_SPI_CTRL(x->bits, 0, 0));
    }
    const uint64_t t = ns_now();
    for (uint64_t i = 0; i < n; i++) {
        if (x->cmd) {
            uam_bus_write(x->b->bus, BASE(0) + TEST_SPICTL_DATA, 4, UAM_ACC_LE, i);
        } else {
            uam_bus_write(x->b->bus, BASE(0) + TEST_SPICTL_SELECT, 4, UAM_ACC_LE, 1);
            uam_bus_write(x->b->bus, BASE(0) + TEST_SPICTL_SELECT, 4, UAM_ACC_LE, 0);
        }
    }
    return ns_now() - t;
}

/* targets 0: the memory built into the controller. */
static void spi_bus(unsigned targets)
{
    static const struct { const char *name; uint32_t cmd, bits; } cmds[] = {
        { "read a byte", TEST_SPI_READ, 8 }, { "read 32 bits", TEST_SPI_READ, 32 },
        { "write a byte", TEST_SPI_WRITE, 8 }, { "select, up and down", 0, 0 },
    };
    bm b;
    bm_new(&b, &uam_isa_rv32);
    uam_device *c = test_spictl_create(b.m, "ctl");
    if (!c || !uam_spi_bus_create(b.m, "spi0", 8)
        || uam_port_join_named(b.m, "ctl:bus", "spi0:bus") != UAM_OK
        || (targets && uam_wire_named(b.m, "ctl:select0", "spi0:select0") != UAM_OK))
        fail("an SPI bus");
    for (unsigned k = 0; k < (targets ? targets : 1); k++) {
        char name[8], need[16], offer[16];
        snprintf(name, sizeof(name), "mem%u", k);
        snprintf(need, sizeof(need), "spi0:t%u", k);
        snprintf(offer, sizeof(offer), "%s:spi", name);
        uam_device *t = test_spimem_create(b.m, name, 0);
        if (!t || uam_port_join_named(b.m, need, offer) != UAM_OK)
            fail("an SPI target");
        if (!targets)
            test_spictl_builtin(c, t);
    }
    bm_map(&b, c, BASE(0), TEST_SPICTL_SIZE, NULL);
    bm_seal(&b);
    spi_wr(&b, TEST_SPICTL_TIME, 0);
    for (unsigned k = 0; k < NB(cmds); k++) {
        char label[120], how[24] = "built-in";
        if (targets)
            snprintf(how, sizeof(how), "bus, %u target%s", targets, targets > 1 ? "s" : "");
        snprintf(label, sizeof(label), "test,spi-ctl\ttransfer\t%s\t%s\tbus", cmds[k].name, how);
        measure(label, spi_n, &(spib){ .b = &b, .cmd = cmds[k].cmd, .bits = cmds[k].bits });
    }
    bm_free(&b);
}

/* ---- the media base ------------------------------------------------------------------------ */

typedef struct diskb {
    bm      *b;
    uint32_t op, sectors;
} diskb;

static uint64_t disk_n(void *ctx, uint64_t n)
{
    const diskb *x = ctx;
    bus_wr(x->b, BASE(0) + TEST_DISK_COUNT, 4, UAM_ACC_LE, x->sectors);
    const uint64_t t = ns_now();
    for (uint64_t i = 0; i < n; i++)
        uam_bus_write(x->b->bus, BASE(0) + TEST_DISK_CMD, 4, UAM_ACC_LE, x->op);
    return ns_now() - t;
}

/* own 0: through the base; 1: the device's own calls, by way of a buffer; 2: at once. */
static void media_base(unsigned own)
{
    static const char *const how[] = { "base", "own, buffer", "own, straight" };
    static const struct { const char *name; uint32_t op, sectors; } cmds[] = {
        { "read a sector", TEST_DISK_READ, 1 }, { "read four sectors", TEST_DISK_READ, 4 },
        { "write a sector", TEST_DISK_WRITE, 1 }, { "write four sectors", TEST_DISK_WRITE, 4 },
    };
    bm b;
    bm_new(&b, &uam_isa_rv32);
    uam_device *d = test_disk_create(b.m, "disk", 0, 0);
    uam_blockdev *bd = uam_blockdev_create_memory(uam_machine_world(b.m), "store", 64,
                                                  TEST_DISK_SECTOR);
    static const uint8_t some[8 * TEST_DISK_SECTOR] = { 1 };
    if (!d || !bd || uam_media_declare(test_disk_drive(d), bd, true) != UAM_OK
        || uam_blockdev_write(bd, 0, some, 8) != UAM_OK)
        fail("a disk");
    if (own)
        test_disk_direct(d, own == 2);
    bm_map(&b, d, BASE(0), TEST_DISK_SIZE, NULL);
    bm_seal(&b);
    for (unsigned k = 0; k < NB(cmds); k++) {
        char label[120];
        snprintf(label, sizeof(label), "test,disk\trequest\t%s\t%s\tbus", cmds[k].name, how[own]);
        measure(label, disk_n, &(diskb){ .b = &b, .op = cmds[k].op, .sectors = cmds[k].sectors });
    }
    bm_free(&b);
}

/* ---- the floppy controller ----------------------------------------------------------------- */

typedef struct fdcb {
    bm     *b;
    uint8_t op;
    bool    pio;
} fdcb;

static void fdc_out(bm *b, unsigned at, uint8_t v) { bus_wr(b, BASE(0) + at, 1, UAM_ACC_LE, v); }

/* n commands of one sector, status bytes read: a driver's whole path but for its waits. */
static uint64_t floppy_n(void *ctx, uint64_t n)
{
    const fdcb *x = ctx;
    bm *b = x->b;
    const uint8_t cmd[9] = { x->op, 0, 0, 0, 1, 2, 18, 0x1B, 0xFF };
    const uint8_t mode = x->op == 0x46 ? 0x56 : 0x5A;   /* channel 2, reloading itself */
    fdc_out(b, 2, 0x0C);
    fdc_out(b, 5, 0x03), fdc_out(b, 5, 0xDF), fdc_out(b, 5, x->pio ? 3 : 2);
    static const struct { uint8_t at, v; } dma[] = {
        { 0xC, 0 }, { 4, 0 }, { 4, 0x80 }, { 5, 0xFF }, { 5, 1 }, { 0xA, 2 },
    };
    for (unsigned k = 0; k < NB(dma); k++)
        bus_wr(b, BASE(1) + dma[k].at, 1, UAM_ACC_LE, dma[k].v);
    bus_wr(b, BASE(1) + 0xB, 1, UAM_ACC_LE, mode);
    uint64_t v = 0;
    const uint64_t t = ns_now();
    for (uint64_t i = 0; i < n; i++) {
        for (unsigned k = 0; k < 9; k++)
            uam_bus_write(b->bus, BASE(0) + 5, 1, UAM_ACC_LE, k == 6 && x->pio ? 1 : cmd[k]);
        for (unsigned k = 0; x->pio && k < 512; k++)
            if (x->op == 0x46)
                uam_bus_read(b->bus, BASE(0) + 5, 1, UAM_ACC_LE, &v);
            else
                uam_bus_write(b->bus, BASE(0) + 5, 1, UAM_ACC_LE, k);
        for (unsigned k = 0; k < 7; k++) {
            uam_bus_read(b->bus, BASE(0) + 5, 1, UAM_ACC_LE, &v);
            if (!k && (v & 0xC0) != (x->pio ? 0x40u : 0))
                fail("a floppy command");
        }
    }
    return ns_now() - t;
}

static void floppy(void)
{
    static const struct { const char *name; uint8_t op; bool pio; } cmds[] = {
        { "read a sector\tDMA", 0x46, false }, { "write a sector\tDMA", 0x45, false },
        { "read a sector\tFIFO", 0x46, true }, { "write a sector\tFIFO", 0x45, true },
    };
    bm b;
    bm_new(&b, &uam_isa_rv32);
    uam_device *dma = uam_i8237_create(b.m, "dma", uam_machine_space(b.m));
    uam_device *d = uam_fdc_create(b.m, "fdc");
    uam_blockdev *bd = uam_blockdev_create_memory(uam_machine_world(b.m), "store", 2880, 512);
    if (!dma || !d || !bd || uam_port_join_named(b.m, "fdc:dma", "dma:ch2") != UAM_OK
        || uam_fdc_declare(d, 0, bd, true) != UAM_OK
        || uam_space_map_ram(uam_machine_space(b.m), "ram", 0, 0x10000) != UAM_OK)
        fail("a floppy controller");
    bm_map(&b, d, BASE(0), 6, NULL);
    bm_map(&b, dma, BASE(1), 16, NULL);
    bm_seal(&b);
    for (unsigned k = 0; k < NB(cmds); k++) {
        char label[120];
        snprintf(label, sizeof(label), "pc,82077-fdc\tcommand\t%s\tbus", cmds[k].name);
        measure(label, floppy_n, &(fdcb){ .b = &b, .op = cmds[k].op, .pio = cmds[k].pio });
    }
    bm_free(&b);
}

/* ---- the memory flow controller ------------------------------------------------------------ */

typedef struct mfcb {
    uam_device         *mfc;
    uam_spu_mfc_command cmd;
} mfcb;

static uint64_t mfc_n(void *ctx, uint64_t n)
{
    const mfcb *x = ctx;
    const uint64_t t = ns_now();
    for (uint64_t i = 0; i < n; i++)
        uam_spu_mfc_proxy(x->mfc, &x->cmd);
    const uint64_t took = ns_now() - t;
    if (uam_spu_mfc_proxy_tags(x->mfc) || uam_spu_mfc_fault_of(x->mfc).error != UAM_SPU_MFC_OK)
        fail("a transfer that did not complete");
    return took;
}

/* A table of 4 KiB pages, no two of which follow each other: each is an answer of its own. */
static bool mfc_map(void *ctx, const uam_dma_ask *ask, uam_dma_answer *out)
{
    const uint8_t *frame = ctx;
    const uint32_t room = 0x1000 - (uint32_t)(ask->addr & 0xFFF);
    *out = (uam_dma_answer){ .paddr = (uint64_t)frame[ask->addr >> 12 & 63] << 12 | (ask->addr & 0xFFF),
                             .len = ask->len < room ? ask->len : room };
    return true;
}
static const uam_port_dma_map_ops mfc_map_ops = { mfc_map };
static const uam_device_ops mfc_map_dev = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "bench-map", .flags = UAM_BRICK_STATELESS },
};

static void spu_mfc_on(bool joined)
{
    static const struct { const char *name; uint16_t opcode; } ops[] = { { "get", 0x40 }, { "put", 0x20 } };
    static const uint32_t sizes[] = { 16, 128, 4096, 16384 };
    bm b;
    bm_new(&b, &uam_isa_spu);
    uam_space *ls = uam_machine_space(b.m), *mem = uam_space_new(b.m, "memory");
    if (!mem || uam_space_map_ram(ls, "ls", 0, 0x40000) != UAM_OK
        || uam_space_map_ram(mem, "ram", 0, 0x40000) != UAM_OK)
        fail("the controller's memories");
    const uam_spu_mfc_config cfg = { .local = ls, .main = mem };
    uam_device *mfc = uam_spu_mfc_create(b.m, "mfc", &cfg);
    if (!mfc || uam_port_join_named(b.m, "hart0:mfc", "mfc:mfc") != UAM_OK
        || uam_port_join_named(b.m, "mfc:events", "hart0:events") != UAM_OK)
        fail("a memory flow controller");
    uint8_t frame[64];
    for (unsigned i = 0; i < 64; i++)
        frame[i] = (uint8_t)(i ^ 1);
    if (joined) {
        uam_device *d = uam_device_new(b.m, "table", sizeof(*d), &mfc_map_dev);
        if (!d)
            fail("a table of pages");
        uam_port_offer_dma_map(&d->brick, "dma-map", &mfc_map_ops, frame);
        if (uam_port_join_named(b.m, "mfc:map", "table:dma-map") != UAM_OK)
            fail("a table of pages");
    }
    bm_seal(&b);
    for (unsigned o = 0; o < NB(ops); o++)
        for (unsigned k = 0; k < NB(sizes); k++) {
            char label[120];
            snprintf(label, sizeof(label), "spu-mfc\ttransfer\t%u bytes%s\t%s\tproxy",
                     (unsigned)sizes[k], joined ? ", translated" : "", ops[o].name);
            measure(label, mfc_n, &(mfcb){ .mfc = mfc, .cmd = { .opcode = ops[o].opcode, .tag = 1,
                    .size = sizes[k], .lsa = 0x10000, .ea = 0x20000 } });
        }
    bm_free(&b);
}

static void spu_mfc(void)
{
    spu_mfc_on(false);
    spu_mfc_on(true);
}

/* ---- calls -------------------------------------------------------------------------- */

#define CALL_AT 0x1004u

enum { SERVE_ANSWERED, SERVE_HOOK, SERVE_OBSERVER, SERVE_VECTOR, SERVE_WAYS };

typedef struct callb {
    bm       b;
    unsigned how;
} callb;

static inline void call_serve(uam_cpu *cpu)
{
    uam_cpu_reg_write(cpu, 4 * 10, 32, 7);
}

static uam_call_verdict call_answer(void *ctx, uam_hart *h, uam_call *c)
{
    (void)ctx;
    (void)c;
    call_serve(uam_hart_cpu(h));
    return UAM_CALL_ANSWERED;
}

static uam_hook_action call_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx;
    call_serve(cpu);
    uam_cpu_set_pc(cpu, pc + 4);
    return UAM_HOOK_CONTINUE;
}

static uam_hook_action call_stop(void *ctx, uam_cpu *cpu, const uam_exception *exc)
{
    (void)ctx;
    (void)cpu;
    (void)exc;
    return UAM_HOOK_STOP;
}

/* At least n loops: the time of one (as measure divides by n), over those s0 counted. */
static uint64_t call_n(void *ctx, uint64_t n)
{
    callb *x = ctx;
    uam_cpu *cpu = uam_hart_cpu(uam_machine_hart(x->b.m, 0));
    const uint32_t s0 = 4 * 8;
    const uint64_t each = x->how == SERVE_HOOK ? 2 : x->how == SERVE_VECTOR ? 7 : 3;
    const uint32_t first = (uint32_t)uam_cpu_reg_read(cpu, s0, 32);
    const uint64_t t = ns_now();
    if (x->how == SERVE_OBSERVER) {
        for (uint64_t i = 0; i < n; i++) {
            if (uam_machine_run(x->b.m, 1u << 20) != UAM_STOP_EXC_HOOK)
                fail("a run that did not stop at its call");
            call_serve(cpu);
            uam_cpu_set_pc(cpu, CALL_AT + 4);
        }
    } else if (uam_machine_run(x->b.m, n * each) != UAM_STOP_INSN_LIMIT) {
        fail("a run of calls that ended");
    }
    const uint64_t took = ns_now() - t;
    const uint32_t loops = (uint32_t)uam_cpu_reg_read(cpu, s0, 32) - first;
    return loops ? (uint64_t)((double)took * (double)n / loops) : took;
}

/* The calls that raise no exception (SYSCALL, BRK, RST), answered and beside them a pc hook that
 * does the same and goes on behind the instruction. */
static const struct lifted {
    const char    *name;
    const uam_isa *isa;
    uint32_t       reg, bits;     /* where the handler's result goes */
    uint8_t        at, len;       /* the call's in the loop at 0x1000, and its length */
    uint8_t        code[8];       /* an increment, the call, a jump back */
} lifted[] = {
    { "syscall", &uam_isa_x86_64, X86_OFF_GPR(X86_RBX), 64, 3, 2,
      { 0x48, 0xFF, 0xC0, 0x0F, 0x05, 0xEB, 0xF9 } },
    { "brk", &uam_isa_m6502, M6502_A, 8, 1, 2, { 0xE8, 0x00, 0x42, 0x4C, 0x00, 0x10 } },
    { "rst", &uam_isa_z80, Z80_A, 8, 1, 1, { 0x04, 0xD7, 0xC3, 0x00, 0x10 } },
};
static const struct lifted *lifted_now;

static uam_call_verdict lifted_answer(void *ctx, uam_hart *h, uam_call *c)
{
    (void)ctx;
    (void)c;
    uam_cpu_reg_write(uam_hart_cpu(h), lifted_now->reg, lifted_now->bits, 7);
    return UAM_CALL_ANSWERED;
}

static uam_hook_action lifted_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)ctx;
    uam_cpu_reg_write(cpu, lifted_now->reg, lifted_now->bits, 7);
    uam_cpu_set_pc(cpu, pc + lifted_now->len);
    return UAM_HOOK_CONTINUE;
}

/* n loops, of 3 instructions, or of 2 and the hook's. */
static uint64_t lifted_n(void *ctx, uint64_t n)
{
    callb *x = ctx;
    const uint64_t t = ns_now();
    if (uam_machine_run(x->b.m, n * (x->how == SERVE_HOOK ? 2 : 3)) != UAM_STOP_INSN_LIMIT)
        fail("a run of calls that ended");
    return ns_now() - t;
}

/* 64-bit mode with SYSCALL on, the first 2 MiB mapped as they are. */
static void lifted_long_mode(uam_machine *m)
{
    static const uint64_t gdt[] = { 0, 0x00AF9A000000FFFFull, 0x00CF92000000FFFFull };
    uam_space *sp = uam_machine_space(m);
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    for (unsigned i = 0; i < NB(gdt); i++)
        uam_space_write(sp, 0x8000 + 8 * i, 8, UAM_ACC_LE, gdt[i]);
    uam_space_write(sp, 0x9000, 8, UAM_ACC_LE, 0xA007);
    uam_space_write(sp, 0xA000, 8, UAM_ACC_LE, 0xB007);
    uam_space_write(sp, 0xB000, 8, UAM_ACC_LE, 0x87);
    if (cpu->isa->sysreg_write(cpu, X86_SR_GDTR_BASE, 0x8000) != UAM_OK
        || cpu->isa->sysreg_write(cpu, X86_SR_GDTR_LIMIT, sizeof(gdt) - 1) != UAM_OK
        || cpu->isa->sysreg_write(cpu, X86_SR_CR4, CR4_PAE) != UAM_OK
        || cpu->isa->sysreg_write(cpu, X86_SR_CR3, 0x9000) != UAM_OK
        || x86_wrmsr(cpu, MSR_EFER, EFER_LME | EFER_SCE) != UAM_OK
        || cpu->isa->sysreg_write(cpu, X86_SR_CR0, CR0_ET | CR0_PE | CR0_PG) != UAM_OK
        || x86_load_seg_nocheck(cpu, X86_SEG_CS, 0x08) != UAM_OK
        || x86_load_seg_nocheck(cpu, X86_SEG_SS, 0x10) != UAM_OK)
        fail("64-bit mode");
}

static void calls_lifted(void)
{
    for (unsigned i = 0; i < NB(lifted); i++)
        for (unsigned jit = 0; jit < 2; jit++)
            for (unsigned how = 0; how <= SERVE_HOOK; how++) {
                const struct lifted *l = lifted_now = &lifted[i];
                char label[120];
                snprintf(label, sizeof(label), "calls\t%s\tloop\t%s\t%s", l->name,
                         how == SERVE_HOOK ? "pc hook" : "answered", jit ? "jit" : "interp");
                if (filter && !strstr(label, filter))
                    continue;
                callb x = { .how = how };
                bm_new(&x.b, l->isa);
                uam_machine *m = x.b.m;
                uam_hart *h = uam_machine_hart(m, 0);
                if (uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x10000) != UAM_OK)
                    fail("ram");
                uam_machine_set_reset_pc(m, 0x1000);
                if (how == SERVE_ANSWERED
                    && !uam_calls_create(m, "calls0", NULL, &(uam_calls_config){ .fn = lifted_answer }))
                    fail("the instrument");
                bm_seal(&x.b);
                for (unsigned k = 0; k < sizeof(l->code); k++)
                    bus_wr(&x.b, 0x1000 + k, 1, UAM_ACC_LE, l->code[k]);
                if ((jit && !uam_machine_set_jit(m, true))
                    || uam_machine_reset(m, 0x1000) != UAM_OK)
                    fail("a hart that calls");
                if (l->isa == &uam_isa_x86_64)
                    lifted_long_mode(m);
                uam_hart_set_pc(h, 0x1000);   /* (a 6502 was reset through its vector) */
                if (how == SERVE_HOOK
                    && uam_hart_add_pc_hook(h, 0x1000 + l->at, lifted_hook, NULL) != UAM_OK)
                    fail("a hook");
                lifted_n(&x, 10000);   /* warm */
                measure(label, lifted_n, &x);
                bm_free(&x.b);
            }
}

static void calls(void)
{
    static const char *const ways[] = { "answered", "pc hook", "observer", "vector" };
    /* 0xFF8: lui t0,2; csrw mtvec,t0; 0x1000: addi s0,s0,1; ecall; j 0x1000.
     * 0x2000: csrr t0,mepc; addi t0,t0,4; csrw mepc,t0; mret */
    static const uint32_t loop[] = { 0x000022B7, 0x30529073, 0x00140413, 0x00000073, 0xFF9FF06F },
                          vector[] = { 0x341022F3, 0x00428293, 0x34129073, 0x30200073 };
    for (unsigned jit = 0; jit < 2; jit++)
        for (unsigned how = 0; how < SERVE_WAYS; how++) {
            char label[120];
            snprintf(label, sizeof(label), "calls\tecall\tloop\t%s\t%s", ways[how],
                     jit ? "jit" : "interp");
            if (filter && !strstr(label, filter))
                continue;
            callb x = { .how = how };
            bm_new(&x.b, &uam_isa_rv32);
            uam_machine *m = x.b.m;
            uam_hart *h = uam_machine_hart(m, 0);
            if (uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x10000) != UAM_OK)
                fail("ram");
            uam_machine_set_reset_pc(m, 0xFF8);
            if (how == SERVE_ANSWERED
                && !uam_calls_create(m, "calls0", NULL, &(uam_calls_config){ .fn = call_answer }))
                fail("the instrument");
            bm_seal(&x.b);
            if (how == SERVE_HOOK && uam_hart_add_pc_hook(h, CALL_AT, call_hook, NULL) != UAM_OK)
                fail("a hook");
            if (how == SERVE_OBSERVER)
                uam_hart_add_exc_hook(h, call_stop, NULL);
            for (unsigned i = 0; i < NB(loop); i++)
                bus_wr(&x.b, 0xFF8 + 4 * i, 4, UAM_ACC_LE, loop[i]);
            for (unsigned i = 0; i < NB(vector); i++)
                bus_wr(&x.b, 0x2000 + 4 * i, 4, UAM_ACC_LE, vector[i]);
            if ((jit && !uam_machine_set_jit(m, true)) || uam_machine_reset(m, 0xFF8) != UAM_OK)
                fail("a hart that calls");
            call_n(&x, 10000);   /* warm */
            measure(label, call_n, &x);
            bm_free(&x.b);
        }
    calls_lifted();
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--runs") && i + 1 < argc) {
            runs = (unsigned)strtoul(argv[++i], NULL, 10);
        } else if (!strcmp(argv[i], "--filter") && i + 1 < argc) {
            filter = argv[++i];
        } else {
            fprintf(stderr, "usage: %s [--runs N] [--filter TEXT]\n", argv[0]);
            return 2;
        }
    }
    if (!runs)
        runs = 1;
    uam_log_set_threshold(UAM_LOG_ERROR);
#if defined(__x86_64__)
    const char *host = "x86_64";
#elif defined(__aarch64__)
    const char *host = "aarch64";
#else
    const char *host = "other";
#endif
    printf("# regbench: host %s, runs %u; ns per operation, best of runs, spread %%\n", host,
           runs);
    headlines();
    type_ipi();
    type_gptimer();
    type_uart();
    type_plic();
    type_ioapic();
    type_byte("pc,port92", mk_port92, "PORT92", "callback", 0x02);
    type_byte("pc,postcode", mk_postcode, "POST", "callback", 0x55);
    type_byte("pc,smi-port", mk_smi, "APM_CNT", "callback", 0x00);
    type_byte("debug-console", mk_debugcon, "DATA", "callback", 0x2E);
    type_lpt();
    type_i8237();
    type_rtc();
    type_hpet();
    type_acpi_pm();
    type_ahci();
    type_nvme();
    type_virtio();
    type_clint();
    type_avr32();
    type_pic32();
    type_sfr();
    type_serial();
    type_vga();
    type_lapic();
    type_i8259();
    type_i8254();
    type_pci_cam();
    i2c_bus(0);
    i2c_bus(1);
    i2c_bus(8);
    spi_bus(0);
    spi_bus(1);
    spi_bus(8);
    for (unsigned own = 0; own < 3; own++)
        media_base(own);
    floppy();
    spu_mfc();
    calls();
    mini_uart(0);
    mini_uart(2);
    return 0;
}
