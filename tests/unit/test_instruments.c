/*
 * test_instruments.c - Instrument slots as subscriber lists (common.h), and the origin
 * provider per host thread.
 *
 * Every slot an instrument takes - the bus's device and DMA observers, a processor's
 * observers, the exception and interrupt observers - holds any number of subscribers:
 * each one gets every event, in the order added; removing one leaves the others; removal
 * from inside a callback is safe; the exception and interrupt observers' verdicts combine
 * (a stop from any stops the run). The fuzz harness, started and stopped on a machine
 * that already has an exception observer, leaves that observer installed and called.
 * The places that were one owner's are lists alike: the guard observers, a chardev's taps,
 * a netdev's taps, the host's ticks and the machine's reset hooks each take two
 * subscribers, called in the order added, and one removed by the other inside a call
 * round is not called in it. Each machine-wide exception and interrupt hook, cpu observer
 * and pass has a form on one hart.
 * Two host threads, each with its own origin provider, each read their own.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/device.h"
#include "uam/fuzz.h"
#include "uam/guard.h"
#include "uam/host.h"
#include "uam/isa/mips32.h"
#include "uam/isa/riscv.h"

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

#define VECTOR 0x80000180u   /* the general exception and interrupt vector (BEV = 0) */

static void put32(uam_machine *m, uint64_t pa, uint32_t w)
{
    uint8_t b[4] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, b, 4) == UAM_OK, "load word at 0x%llx",
          (unsigned long long)pa);
}

/* MIPS32 BE: a load bus fault at 0x80000004, then a spin; the vector spins too.
 * Status = IE | IM2: BEV and ERL clear, so an exception or interrupt goes to VECTOR. */
static uam_machine *mips_machine(void)
{
    uam_machine *m = tm_new_order(&uam_isa_mips32, true);
    CHECK(m, "init");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1 << 20) == UAM_OK, "ram");
    put32(m, 0x00, 0x3C08BF00u);   /* lui t0, 0xbf00 */
    put32(m, 0x04, 0x8D090000u);   /* lw  t1, 0(t0): unmapped, a load bus fault */
    put32(m, 0x08, 0x1000FFFFu);   /* b . */
    put32(m, 0x0c, 0);
    put32(m, 0x180, 0x1000FFFFu);  /* b . */
    put32(m, 0x184, 0);
    tm_seal_at(m, 0x80000000u);
    uam_cpu *c = uam_machine_cpu(m, 0);
    c->isa->sysreg_write(c, 12 * 8, 1u | (1u << (8 + UAM_MIPS_IRQ_HW0)));
    return m;
}

/* ---- a log of calls, shared by every subscriber ----------------------------------- */

#define LOG_MAX 64
static char log_buf[LOG_MAX + 1];
static unsigned log_n;

static void log_clear(void)
{
    log_n = 0;
    log_buf[0] = 0;
}

static void log_put(char c)
{
    if (log_n < LOG_MAX) {
        log_buf[log_n++] = c;
        log_buf[log_n] = 0;
    }
}

/* ---- the generic list, through the DMA observers ---------------------------------- */

typedef struct dma_sub {
    char      name;
    uam_bus  *bus;
    int       remove_id[2];   /* ids it removes when called (-1: none) */
    struct dma_sub *add;      /* a subscriber it adds when called */
    int       added_id;
    bool      nest;           /* it makes a DMA transfer of its own (once) */
} dma_sub;

static void on_dma(void *ctx, const uam_access *acc, const struct uam_region *r, uint64_t addr,
                   size_t len, bool write, uam_status st)
{
    (void)acc; (void)r; (void)addr; (void)len; (void)write; (void)st;
    dma_sub *s = ctx;
    log_put(s->name);
    if (s->nest) {
        s->nest = false;
        uint8_t b[4];
        log_put('(');
        uam_bus_dma_read(s->bus, NULL, 0x100, b, 4);
        log_put(')');
    }
    for (int i = 0; i < 2; i++)
        if (s->remove_id[i] >= 0) {
            uam_bus_remove_dma_observer(s->bus, s->remove_id[i]);
            s->remove_id[i] = -1;
        }
    if (s->add) {
        s->added_id = uam_bus_add_dma_observer(s->bus, on_dma, s->add);
        s->add = NULL;
    }
}

static void dma_once(uam_bus *bus)
{
    uint8_t z[4] = { 0 };
    log_put('|');
    uam_bus_dma_write(bus, NULL, 0x100, z, 4);
}

static void test_list(void)
{
    uam_machine *m = mips_machine();
    uam_bus *bus = uam_machine_bus(m);
    dma_sub a = { .name = 'a', .bus = bus, .remove_id = { -1, -1 } };
    dma_sub b = { .name = 'b', .bus = bus, .remove_id = { -1, -1 } };
    dma_sub c = { .name = 'c', .bus = bus, .remove_id = { -1, -1 } };
    dma_sub d = { .name = 'd', .bus = bus, .remove_id = { -1, -1 } };

    /* Two subscribers both get every event, in the order added. */
    log_clear();
    int ia = uam_bus_add_dma_observer(bus, on_dma, &a);
    int ib = uam_bus_add_dma_observer(bus, on_dma, &b);
    CHECK(ia >= 0 && ib >= 0 && ia != ib, "two ids (%d, %d)", ia, ib);
    CHECK(uam_bus_add_dma_observer(bus, NULL, &c) < 0, "no callback: refused");
    dma_once(bus);
    dma_once(bus);
    CHECK(!strcmp(log_buf, "|ab|ab"), "both, in order: %s", log_buf);

    /* Removing one leaves the other; removing it again or an unknown id does nothing. */
    log_clear();
    uam_bus_remove_dma_observer(bus, ia);
    uam_bus_remove_dma_observer(bus, ia);
    uam_bus_remove_dma_observer(bus, 1000);
    uam_bus_remove_dma_observer(bus, -1);
    dma_once(bus);
    CHECK(!strcmp(log_buf, "|b"), "the other stays: %s", log_buf);
    CHECK(bus->dma_obs.live == 1 && bus->dma_obs.n == 1, "one entry left");

    /* Order of the rest is kept after a removal in the middle. */
    ia = uam_bus_add_dma_observer(bus, on_dma, &a);
    int ic = uam_bus_add_dma_observer(bus, on_dma, &c);
    uam_bus_remove_dma_observer(bus, ia);
    log_clear();
    dma_once(bus);
    CHECK(!strcmp(log_buf, "|bc"), "order kept: %s", log_buf);
    CHECK(ic > ia && ia > ib, "ids are not reused (%d %d %d)", ib, ia, ic);

    /* From inside a callback: b removes itself and c (which comes after it), and adds d.
     * c is not called in that round; d is called from the next round on. */
    b.remove_id[0] = ib;
    b.remove_id[1] = ic;
    b.add = &d;
    log_clear();
    dma_once(bus);
    CHECK(!strcmp(log_buf, "|b"), "removed ones not called, the added one not yet: %s", log_buf);
    CHECK(bus->dma_obs.live == 1 && bus->dma_obs.n == 1 && bus->dma_obs.depth == 0,
          "reclaimed after the round (live %u, n %u)", bus->dma_obs.live, bus->dma_obs.n);
    log_clear();
    dma_once(bus);
    CHECK(!strcmp(log_buf, "|d"), "the added one from the next round: %s", log_buf);
    const int id_d = b.added_id;

    /* Nested rounds: a's callback makes a transfer of its own; inside it, c removes a.
     * The entry is reclaimed only when the outermost round ends, and the outer round goes
     * on with c. */
    a = (dma_sub){ .name = 'a', .bus = bus, .remove_id = { -1, -1 }, .nest = true };
    ia = uam_bus_add_dma_observer(bus, on_dma, &a);
    c = (dma_sub){ .name = 'c', .bus = bus, .remove_id = { ia, -1 } };
    ic = uam_bus_add_dma_observer(bus, on_dma, &c);
    log_clear();
    dma_once(bus);
    /* outer: d, a -> (nested: d, a, c removes a) -> outer goes on: c */
    CHECK(!strcmp(log_buf, "|da(dac)c"), "nested round: %s", log_buf);
    CHECK(bus->dma_obs.live == 2, "a removed");
    CHECK(bus->dma_obs.live == 2 && bus->dma_obs.n == 2, "a reclaimed after the outer round");
    log_clear();
    dma_once(bus);
    CHECK(!strcmp(log_buf, "|dc"), "afterwards: %s", log_buf);
    uam_bus_remove_dma_observer(bus, id_d);
    uam_bus_remove_dma_observer(bus, ic);
    CHECK(bus->dma_obs.live == 0, "empty");

    /* The generic list: ids chosen by the caller. */
    uam_subs s = { 0 };
    CHECK(uam_subs_add_id(&s, 5, NULL, &s, NULL) == 5, "chosen id");
    CHECK(uam_subs_add_id(&s, 5, NULL, &s, NULL) < 0, "an id in use is refused");
    CHECK(uam_subs_add_id(&s, -2, NULL, &s, NULL) < 0, "a negative id is refused");
    CHECK(uam_subs_add(&s, NULL, &s, NULL) == 6, "the next id follows the highest");
    CHECK(uam_subs_remove(&s, 5) && !uam_subs_remove(&s, 5), "removed once");
    uam_subs_free(&s);
    tm_free(m);
}

/* ---- device observers -------------------------------------------------------------- */

static uam_status dev_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size;
    *val = 0x5a;
    return UAM_OK;
}

static uam_status dev_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_OK;
}

static const uam_device_ops dev_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test", .flags = UAM_BRICK_STATELESS },
    .read = dev_read, .write = dev_write,
};

typedef struct dev_seen {
    char     name;
    unsigned reads, writes;
    uint64_t last;
} dev_seen;

static void on_dev(void *ctx, const uam_region *r, uint64_t addr, unsigned size, bool write,
                   uint64_t val, uam_status st)
{
    (void)r; (void)addr; (void)size; (void)st;
    dev_seen *s = ctx;
    log_put(s->name);
    if (write)
        s->writes++;
    else
        s->reads++;
    s->last = val;
}

static void test_dev_observers(void)
{
    uam_machine *m = mips_machine();
    uam_device dev;
    uam_device_init(&dev, &dev_ops, "test");
    CHECK(uam_bus_map_mmio(uam_machine_bus(m), "test", 0x200000, 0x1000, &dev) == UAM_OK, "map");
    dev_seen a = { .name = 'a' }, b = { .name = 'b' };
    int ia = uam_bus_add_dev_observer(uam_machine_bus(m), on_dev, &a);
    int ib = uam_bus_add_dev_observer(uam_machine_bus(m), on_dev, &b);
    uint64_t v;
    log_clear();
    CHECK(uam_bus_read(uam_machine_bus(m), 0x200004, 4, 0, &v) == UAM_OK && v == 0x5a, "read");
    CHECK(uam_bus_write(uam_machine_bus(m), 0x200008, 4, 0, 0x77) == UAM_OK, "write");
    CHECK(!strcmp(log_buf, "abab"), "both observers, in order: %s", log_buf);
    CHECK(a.reads == 1 && a.writes == 1 && b.reads == 1 && b.writes == 1 && b.last == 0x77,
          "each sees the read and the write");
    uam_bus_remove_dev_observer(uam_machine_bus(m), ia);
    log_clear();
    uam_bus_read(uam_machine_bus(m), 0x200004, 4, 0, &v);
    CHECK(!strcmp(log_buf, "b"), "removing one leaves the other: %s", log_buf);
    uam_bus_remove_dev_observer(uam_machine_bus(m), ib);
    tm_free(m);
}

/* ---- cpu observers ----------------------------------------------------------------- */

typedef struct cpu_seen {
    uam_cpu_observer obs;
    char     name;
    unsigned irq_inputs, exceptions, interrupts;
} cpu_seen;

static void on_irq_input(void *ctx, uam_cpu *cpu, unsigned line, int level)
{
    (void)cpu; (void)line; (void)level;
    cpu_seen *s = ctx;
    log_put(s->name);
    s->irq_inputs++;
}

static void on_exception(void *ctx, uam_cpu *cpu, const struct uam_exception *e)
{
    (void)cpu; (void)e;
    cpu_seen *s = ctx;
    log_put(s->name);
    s->exceptions++;
}

static void on_interrupt(void *ctx, uam_cpu *cpu, uint64_t from, uint64_t handler, uint64_t lines)
{
    (void)cpu; (void)from; (void)handler; (void)lines;
    cpu_seen *s = ctx;
    log_put(s->name);
    s->interrupts++;
}

static void test_cpu_observers(void)
{
    uam_machine *m = mips_machine();
    cpu_seen a = { .name = 'a' }, b = { .name = 'b' };
    a.obs = (uam_cpu_observer){ .irq_input = on_irq_input, .exception = on_exception,
                                .interrupt = on_interrupt, .ctx = &a };
    b.obs = (uam_cpu_observer){ .irq_input = on_irq_input, .ctx = &b };   /* inputs only */
    int ia = uam_machine_add_cpu_observer(m, &a.obs);
    int ib = uam_exec_add_cpu_observer(uam_machine_exec(m, 0), &b.obs);
    CHECK(ia >= 0 && ib >= 0 && ia != ib, "ids");
    log_clear();
    uam_machine_run(m, 3);   /* the load fault is delivered (no exception hook) */
    CHECK(a.exceptions == 1 && uam_machine_cpu(m, 0)->pc == VECTOR, "a sees the exception (%u), pc 0x%llx",
          a.exceptions, (unsigned long long)uam_machine_cpu(m, 0)->pc);
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_MIPS_IRQ_HW0, 1);
    CHECK(!strcmp(log_buf, "aab"), "exception to a; the input to both, in order: %s", log_buf);
    uam_machine_remove_cpu_observer(m, ia);
    log_clear();
    uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_MIPS_IRQ_HW0, 0);
    CHECK(!strcmp(log_buf, "b"), "removing one leaves the other: %s", log_buf);
    uam_exec_remove_cpu_observer(uam_machine_exec(m, 0), ib);
    CHECK(!uam_machine_cpu(m, 0)->obs.live, "none left");
    tm_free(m);
}

/* ---- exception and interrupt observers: verdicts ---------------------------------- */

typedef struct hook {
    char            name;
    uam_hook_action verdict;
    unsigned        calls;
    uint64_t        pc_seen;
    uint64_t        set_pc;      /* nonzero: move cpu->pc there (the next sees it) */
    uam_exec       *x;
    int             remove_id;   /* id it removes when called (-1: none) */
} hook;

static uam_hook_action exc_fn(void *ctx, uam_cpu *cpu, const uam_exception *e)
{
    (void)e;
    hook *h = ctx;
    log_put(h->name);
    h->calls++;
    h->pc_seen = cpu->pc;
    if (h->set_pc)
        cpu->pc = h->set_pc;
    if (h->remove_id >= 0) {
        uam_exec_remove_exc_hook(h->x, h->remove_id);
        h->remove_id = -1;
    }
    return h->verdict;
}

static uam_hook_action irq_fn(void *ctx, uam_cpu *cpu, const uam_interrupt *irq)
{
    (void)irq;
    hook *h = ctx;
    log_put(h->name);
    h->calls++;
    h->pc_seen = cpu->pc;
    return h->verdict;
}

static void test_exc_verdicts(void)
{
    static const struct { uam_hook_action a, b; uam_stop_reason stop; } cases[] = {
        { UAM_HOOK_CONTINUE, UAM_HOOK_CONTINUE, UAM_STOP_INSN_LIMIT },
        { UAM_HOOK_STOP,     UAM_HOOK_CONTINUE, UAM_STOP_EXC_HOOK },
        { UAM_HOOK_CONTINUE, UAM_HOOK_STOP,     UAM_STOP_EXC_HOOK },
        { UAM_HOOK_STOP,     UAM_HOOK_STOP,     UAM_STOP_EXC_HOOK },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uam_machine *m = mips_machine();
        hook a = { .name = 'a', .verdict = cases[i].a, .remove_id = -1 };
        hook b = { .name = 'b', .verdict = cases[i].b, .remove_id = -1 };
        uam_exec_add_exc_hook(uam_machine_exec(m, 0), exc_fn, &a);
        uam_machine_add_exc_hook(m, exc_fn, &b);
        log_clear();
        uam_stop_reason r = uam_machine_run(m, 3);
        CHECK(r == cases[i].stop, "case %u: stop %d", i, r);
        CHECK(!strcmp(log_buf, "ab"), "case %u: both called, in order: %s", i, log_buf);
        if (cases[i].stop == UAM_STOP_EXC_HOOK)
            CHECK(uam_machine_cpu(m, 0)->pc == 0x80000004u && uam_machine_exec(m, 0)->stats.exceptions == 0,
                  "case %u: not delivered, pc at the load", i);
        else
            CHECK(uam_machine_cpu(m, 0)->pc == VECTOR && uam_machine_exec(m, 0)->stats.exceptions == 1,
                  "case %u: delivered", i);
        tm_free(m);
    }

    /* Each sees the state the earlier ones left. */
    uam_machine *m = mips_machine();
    hook a = { .name = 'a', .verdict = UAM_HOOK_STOP, .set_pc = 0x80000008u, .remove_id = -1 };
    hook b = { .name = 'b', .verdict = UAM_HOOK_CONTINUE, .remove_id = -1 };
    uam_exec_add_exc_hook(uam_machine_exec(m, 0), exc_fn, &a);
    uam_exec_add_exc_hook(uam_machine_exec(m, 0), exc_fn, &b);
    uam_machine_run(m, 3);
    CHECK(a.pc_seen == 0x80000004u && b.pc_seen == 0x80000008u, "b sees what a left (0x%llx)",
          (unsigned long long)b.pc_seen);
    tm_free(m);

    /* An observer removing itself from inside the call: the next is still called in that
     * round (and stops the run); the re-run reaches only the next. */
    m = mips_machine();
    a = (hook){ .name = 'a', .verdict = UAM_HOOK_CONTINUE, .x = uam_machine_exec(m, 0) };
    b = (hook){ .name = 'b', .verdict = UAM_HOOK_STOP, .remove_id = -1 };
    int ia = uam_exec_add_exc_hook(uam_machine_exec(m, 0), exc_fn, &a);
    uam_exec_add_exc_hook(uam_machine_exec(m, 0), exc_fn, &b);
    a.remove_id = ia;
    log_clear();
    uam_stop_reason r = uam_machine_run(m, 3);
    CHECK(!strcmp(log_buf, "ab") && r == UAM_STOP_EXC_HOOK, "b, after a, still called: %s", log_buf);
    CHECK(uam_machine_exec(m, 0)->exc_hooks.live == 1 && uam_machine_exec(m, 0)->exc_hooks.n == 1,
          "a reclaimed after the round");
    r = uam_machine_run(m, 3);
    CHECK(!strcmp(log_buf, "abb") && r == UAM_STOP_EXC_HOOK, "the re-run: b only: %s", log_buf);
    tm_free(m);
}

static void test_irq_verdicts(void)
{
    static const struct { uam_hook_action a, b; uam_stop_reason stop; } cases[] = {
        { UAM_HOOK_CONTINUE, UAM_HOOK_CONTINUE, UAM_STOP_INSN_LIMIT },
        { UAM_HOOK_STOP,     UAM_HOOK_CONTINUE, UAM_STOP_IRQ_HOOK },
        { UAM_HOOK_CONTINUE, UAM_HOOK_STOP,     UAM_STOP_IRQ_HOOK },
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        uam_machine *m = mips_machine();
        uam_machine_cpu(m, 0)->pc = 0x80000008u;   /* the spin: no exception */
        hook a = { .name = 'a', .verdict = cases[i].a, .remove_id = -1 };
        hook b = { .name = 'b', .verdict = cases[i].b, .remove_id = -1 };
        int ia = uam_machine_add_irq_hook(m, irq_fn, &a);
        int ib = uam_exec_add_irq_hook(uam_machine_exec(m, 0), irq_fn, &b);
        uam_cpu_irq_sink(uam_machine_hart(m, 0), UAM_MIPS_IRQ_HW0, 1);
        log_clear();
        uam_stop_reason r = uam_machine_run(m, 10);
        CHECK(r == cases[i].stop, "case %u: stop %d", i, r);
        CHECK(!strcmp(log_buf, "ab"), "case %u: both called once, in order: %s", i, log_buf);
        CHECK(a.pc_seen == VECTOR && b.pc_seen == VECTOR, "case %u: at the handler", i);
        uam_machine_remove_irq_hook(m, ia);
        uam_exec_remove_irq_hook(uam_machine_exec(m, 0), ib);
        CHECK(!uam_machine_exec(m, 0)->irq_hooks.live, "case %u: removed", i);
        tm_free(m);
    }
}

/* ---- machine-level ids on several processors --------------------------------------- */

static void test_machine_ids(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m, "rv32 init");
    CHECK(uam_machine_add_harts(m, &uam_isa_rv32, 1) == UAM_OK, "a second processor");
    uam_exec *x0 = uam_machine_exec(m, 0), *x1 = uam_machine_exec(m, 1);
    hook h = { .name = 'h', .remove_id = -1 };
    int own0 = uam_exec_add_exc_hook(x0, exc_fn, &h);
    int all = uam_machine_add_exc_hook(m, exc_fn, &h);
    int own1 = uam_exec_add_exc_hook(x1, exc_fn, &h);
    CHECK(own0 >= 0 && all > own0 && own1 > all, "one id free on every processor (%d %d %d)",
          own0, all, own1);
    CHECK(x0->exc_hooks.live == 2 && x1->exc_hooks.live == 2, "two on each");
    uam_machine_remove_exc_hook(m, all);
    CHECK(x0->exc_hooks.live == 1 && x0->exc_hooks.v[0].id == own0
          && x1->exc_hooks.live == 1 && x1->exc_hooks.v[0].id == own1,
          "the machine's subscription is gone from both, the processors' own stay");
    tm_free(m);
}

/* ---- the fuzz harness beside a board's exception observer -------------------------- */

static void test_fuzz_beside_board(void)
{
    uam_machine *m = mips_machine();
    hook board = { .name = 'B', .verdict = UAM_HOOK_STOP, .remove_id = -1 };
    int id = uam_machine_add_exc_hook(m, exc_fn, &board);
    uam_fuzz_config cfg = { .begin_pc = 0x80000008u, .boot_insns = 100, .iter_insns = 100 };
    char err[256];
    uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
    CHECK(f, "create: %s", err);
    CHECK(uam_machine_exec(m, 0)->exc_hooks.live == 2, "the harness's observer is added beside the board's");
    uam_stop_reason r = uam_machine_run(m, 10);
    CHECK(r == UAM_STOP_EXC_HOOK && board.calls == 1,
          "the board's observer is called while the harness exists (stop %d, calls %u)", r,
          board.calls);
    uam_fuzz_destroy(f);
    CHECK(uam_machine_exec(m, 0)->exc_hooks.live == 1 && uam_machine_exec(m, 0)->exc_hooks.v[0].id == id,
          "destroy removes only the harness's own");
    r = uam_machine_run(m, 10);
    CHECK(r == UAM_STOP_EXC_HOOK && board.calls == 2,
          "and the board's is still called afterwards (stop %d, calls %u)", r, board.calls);
    uam_machine_remove_exc_hook(m, id);
    tm_free(m);
}

/* ---- the per-hart forms beside the machine-wide ones --------------------------------- */

static uam_status pass_run(void *ctx, uam_block *blk)
{
    (void)ctx; (void)blk;
    return UAM_OK;
}

static void irq_noop(void *ctx, uam_cpu *cpu, unsigned line, int level)
{
    (void)ctx; (void)cpu; (void)line; (void)level;
}

static void test_hart_places(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m && uam_machine_add_harts(m, &uam_isa_rv32, 1) == UAM_OK, "two harts");
    uam_hart *h1 = uam_machine_hart(m, 1);
    uam_exec *x0 = uam_machine_exec(m, 0), *x1 = uam_machine_exec(m, 1);
    hook h = { .name = 'h', .remove_id = -1 };
    int e = uam_hart_add_exc_hook(h1, exc_fn, &h);
    int all = uam_machine_add_exc_hook(m, exc_fn, &h);
    int q = uam_hart_add_irq_hook(h1, irq_fn, &h);
    static const uam_cpu_observer obs = { .irq_input = irq_noop };
    int o = uam_hart_add_cpu_observer(h1, &obs);
    static const uam_pass p = { .name = "noop", .run = pass_run };
    CHECK(e >= 0 && all >= 0 && q >= 0 && o >= 0 && uam_hart_add_pass(h1, &p) == UAM_OK,
          "an exception, interrupt and cpu observer and a pass on hart1");
    CHECK(x0->exc_hooks.live == 1 && x1->exc_hooks.live == 2 && !x0->irq_hooks.live
          && x1->irq_hooks.live == 1 && !x0->cpu->obs.live && x1->cpu->obs.live == 1
          && !x0->n_passes && x1->n_passes == 1, "on hart1 alone, beside the machine's");
    CHECK(uam_hart_add_pass(h1, &p) == UAM_ERR_INVALID, "the same pass twice is refused");
    uam_hart_remove_exc_hook(h1, e);
    uam_hart_remove_irq_hook(h1, q);
    uam_hart_remove_cpu_observer(h1, o);
    CHECK(uam_hart_remove_pass(h1, &p) && !uam_hart_remove_pass(h1, &p), "the pass removed once");
    CHECK(x1->exc_hooks.live == 1 && !x1->irq_hooks.live && !x1->cpu->obs.live && !x1->n_passes,
          "removed by their ids; the machine's stays");
    uam_machine_remove_exc_hook(m, all);
    tm_free(m);
}

/* ---- the shared places: two subscribers, one removing the other in a round ------------ */

/* A subscriber of any of the places: logs its name; once armed, removes `victim`. */
typedef struct psub {
    char  name;
    int   id;
    int   victim;          /* an id it removes when called (-1: none) */
    void (*remove)(void *owner, int id);
    void *owner;
} psub;

static void psub_called(psub *p)
{
    log_put(p->name);
    if (p->victim >= 0) {
        p->remove(p->owner, p->victim);
        p->victim = -1;
    }
}

/* Three rounds of a place with subscribers a and b added in that order: both called, in
 * order; a removes b inside the next round, which then calls a alone; then a alone. */
static void three_rounds(const char *place, psub *a, psub *b, void (*round)(void *owner))
{
    log_clear();
    round(a->owner);
    a->victim = b->id;
    round(a->owner);
    round(a->owner);
    CHECK(!strcmp(log_buf, "ABAA"),
          "%s: both in the order added, then the one removed inside a round is not called "
          "(log %s)", place, log_buf);
    a->remove(a->owner, a->id);
    log_clear();
    round(a->owner);
    CHECK(!log_buf[0], "%s: none left (log %s)", place, log_buf);
}

static void on_guard_hit(void *ctx, uam_machine *m, const uam_guard_hit *h)
{
    (void)m; (void)h;
    psub_called(ctx);
}
static void guard_remove(void *owner, int id) { uam_machine_remove_guard_observer(owner, id); }
static void guard_round(void *owner)
{
    const uam_guard_hit hit = { .kind = UAM_GUARD_ACCESS, .action = UAM_GUARD_LOG, .name = "g" };
    uam_machine_guard_report(owner, &hit, false);
}

static void on_tap(void *ctx, const uint8_t *buf, size_t len)
{
    (void)buf; (void)len;
    psub_called(ctx);
}
static void tap_remove(void *owner, int id) { uam_chardev_remove_tap(owner, id); }
static void tap_round(void *owner) { uam_chardev_write(owner, "x", 1); }

static unsigned releases;
static void on_frame(void *ctx, const uint8_t *frame, size_t len, bool to_host)
{
    (void)frame; (void)len; (void)to_host;
    psub_called(ctx);
}
static void on_release(void *ctx) { (void)ctx; releases++; }
static const uam_netdev_tap frame_tap = { .frame = on_frame, .release = on_release };
static void ntap_remove(void *owner, int id) { uam_netdev_remove_tap(owner, id); }
static void ntap_round(void *owner)
{
    static const uint8_t f[UAM_NETDEV_MIN_FRAME];
    uam_netdev_send(owner, f, sizeof(f));
}

static void on_tick(void *ctx) { psub_called(ctx); }
static void tick_remove(void *owner, int id) { uam_host_remove_tick(owner, id); }
static void tick_round(void *owner) { uam_host_poll(owner, 0); }

static void on_reset_hook(uam_machine *m, uam_reset_kind kind, uam_brick *domain, void *ctx)
{
    (void)m; (void)kind; (void)domain;
    psub_called(ctx);
}
static void reset_remove(void *owner, int id) { uam_machine_remove_reset_hook(owner, id); }
static void reset_round(void *owner) { uam_machine_perform_reset(owner, UAM_RESET_CPU, NULL); }

static void test_shared_places(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m && uam_bus_map_ram(uam_machine_bus(m), "ram", 0x80000000u, 1 << 16) == UAM_OK,
          "a machine");
    tm_seal_at(m, 0x80000000u);

    /* The guard observers. */
    uam_machine_set_guard_log(m, NULL);
    psub a = { 'A', -1, -1, guard_remove, m }, b = { 'B', -1, -1, guard_remove, m };
    a.id = uam_machine_add_guard_observer(m, on_guard_hit, &a);
    b.id = uam_machine_add_guard_observer(m, on_guard_hit, &b);
    CHECK(a.id >= 0 && b.id >= 0 && a.id != b.id, "two guard observers");
    three_rounds("guard observers", &a, &b, guard_round);

    /* A chardev's taps. */
    static const uam_chardev_ops cd_ops = {
        .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "chardev-test" } } };
    uam_chardev *cd = uam_chardev_new(uam_machine_world(m), "taps-cd", sizeof(*cd), &cd_ops);
    CHECK(cd, "a chardev");
    a = (psub){ 'A', -1, -1, tap_remove, cd };
    b = (psub){ 'B', -1, -1, tap_remove, cd };
    a.id = uam_chardev_add_tap(cd, on_tap, &a);
    b.id = uam_chardev_add_tap(cd, on_tap, &b);
    CHECK(a.id >= 0 && b.id >= 0 && a.id != b.id, "two chardev taps");
    three_rounds("chardev taps", &a, &b, tap_round);
    uam_backend_close(&cd->backend);

    /* A netdev's taps: each released once, when removed or when the netdev goes. */
    static const uam_netdev_ops nd_ops = {
        .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "netdev-test" } } };
    uam_netdev *nd = uam_netdev_new(uam_machine_world(m), "taps-nd", sizeof(*nd), &nd_ops);
    CHECK(nd, "a netdev");
    a = (psub){ 'A', -1, -1, ntap_remove, nd };
    b = (psub){ 'B', -1, -1, ntap_remove, nd };
    a.id = uam_netdev_add_tap(nd, &frame_tap, &a);
    b.id = uam_netdev_add_tap(nd, &frame_tap, &b);
    CHECK(a.id >= 0 && b.id >= 0 && a.id != b.id, "two netdev taps");
    releases = 0;
    three_rounds("netdev taps", &a, &b, ntap_round);
    CHECK(releases == 2, "each tap released once as it is removed (%u)", releases);
    int c = uam_netdev_add_tap(nd, &frame_tap, &a);
    CHECK(c >= 0, "a third tap");
    uam_backend_close(&nd->backend);
    CHECK(releases == 3, "the one left is released with the netdev (%u)", releases);

    /* The host's ticks. */
    uam_host *h = uam_host_create();
    CHECK(h, "a host loop");
    a = (psub){ 'A', -1, -1, tick_remove, h };
    b = (psub){ 'B', -1, -1, tick_remove, h };
    a.id = uam_host_add_tick(h, on_tick, &a);
    b.id = uam_host_add_tick(h, on_tick, &b);
    CHECK(a.id >= 0 && b.id >= 0 && a.id != b.id, "two ticks");
    three_rounds("host ticks", &a, &b, tick_round);
    uam_host_destroy(h);

    /* The machine's reset hooks. */
    a = (psub){ 'A', -1, -1, reset_remove, m };
    b = (psub){ 'B', -1, -1, reset_remove, m };
    a.id = uam_machine_add_reset_hook(m, on_reset_hook, &a);
    b.id = uam_machine_add_reset_hook(m, on_reset_hook, &b);
    CHECK(a.id >= 0 && b.id >= 0 && a.id != b.id, "two reset hooks");
    three_rounds("reset hooks", &a, &b, reset_round);
    tm_free(m);
}

/* ---- the origin provider per host thread ------------------------------------------- */

static pthread_barrier_t bar;

static bool provider(void *ctx, uam_origin *o)
{
    o->cpu = 0;
    o->pc = (uint64_t)(uintptr_t)ctx;
    o->icount = 0;
    return true;
}

/* Install a provider (arg != 0), wait until the other thread has installed its own, then
 * read: each must see its own (or none). */
static void *origin_thread(void *arg)
{
    if (arg)
        uam_origin_set_provider(provider, arg, NULL, NULL);
    pthread_barrier_wait(&bar);
    uam_origin o = { 0 };
    bool ok = uam_origin_get(&o);
    char buf[64];
    uam_origin_format(buf, sizeof(buf));
    pthread_barrier_wait(&bar);
    if (arg)
        uam_origin_set_provider(NULL, NULL, NULL, NULL);
    bool right = arg ? ok && o.pc == (uint64_t)(uintptr_t)arg && strstr(buf, "pc=0x") : !ok && !buf[0];
    return right ? arg ? arg : (void *)1 : NULL;
}

static void test_origin_threads(void)
{
    pthread_t t[3];
    void *arg[3] = { (void *)(uintptr_t)0x1111, (void *)(uintptr_t)0x2222, NULL };
    CHECK(pthread_barrier_init(&bar, NULL, 3) == 0, "barrier");
    for (int i = 0; i < 3; i++)
        CHECK(pthread_create(&t[i], NULL, origin_thread, arg[i]) == 0, "thread %d", i);
    for (int i = 0; i < 3; i++) {
        void *res;
        pthread_join(t[i], &res);
        CHECK(res != NULL, "thread %d reads its own origin provider (none for the third)", i);
    }
    pthread_barrier_destroy(&bar);
    uam_origin o;
    CHECK(!uam_origin_get(&o), "the main thread has none");
}

/* ---- the origin names the machine and the hart ---------------------------------------- */

typedef struct origin_seen {
    bool       got;
    uam_origin o;
    char       fmt[96];
    char       stamp[96];
} origin_seen;

/* On the second hart's first arrival: what the origin says, as a record, as
 * uam_origin_format writes it, and as a stamped log line starts. */
static uam_hook_action origin_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    origin_seen *s = ctx;
    (void)pc;
    if (cpu->index != 1 || s->got)
        return UAM_HOOK_CONTINUE;
    s->got = uam_origin_get(&s->o);
    uam_origin_format(s->fmt, sizeof(s->fmt));
    FILE *tmp = tmpfile();
    if (tmp) {
        fflush(stderr);
        const int saved = dup(2);
        dup2(fileno(tmp), 2);
        const bool was = uam_log_get_stamp();
        const uam_log_level lvl = uam_log_get_threshold();
        uam_log_set_stamp(true);
        uam_log_set_threshold(UAM_LOG_INFO);
        uam_log(UAM_LOG_INFO, "test", "stamped");
        uam_log_set_stamp(was);
        uam_log_set_threshold(lvl);
        fflush(stderr);
        dup2(saved, 2);
        close(saved);
        rewind(tmp);
        if (!fgets(s->stamp, sizeof(s->stamp), tmp))
            s->stamp[0] = '\0';
        fclose(tmp);
    }
    return UAM_HOOK_CONTINUE;
}

static void test_origin_names(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m && uam_machine_add_hart(m, "dsp", &uam_isa_rv32), "two harts, the second \"dsp\"");
    CHECK(uam_space_map_ram(uam_machine_space(m), "ram", 0x80000000u, 1 << 16) == UAM_OK, "ram");
    const uint8_t spin[4] = { 0x6f, 0, 0, 0 };   /* jal x0, 0 */
    CHECK(uam_space_load_bytes(uam_machine_space(m), 0x80000000u, spin, 4) == UAM_OK, "a spin");
    tm_seal_at(m, 0x80000000u);
    origin_seen s = { 0 };
    CHECK(uam_machine_add_pc_hook(m, 0x80000000u, origin_hook, &s) == UAM_OK, "hook");
    uam_machine_set_quantum(m, 10);
    uam_machine_run(m, 100);
    CHECK(s.got && s.o.cpu == 1 && s.o.hart && !strcmp(s.o.hart, "dsp") && s.o.machine
          && !strcmp(s.o.machine, "main"), "the origin names main and dsp (%s, %s)",
          s.o.machine ? s.o.machine : "-", s.o.hart ? s.o.hart : "-");
    CHECK(strstr(s.fmt, " hart=dsp"), "uam_origin_format names the hart: '%s'", s.fmt);
    CHECK(s.stamp[0] == '@' && strstr(s.stamp, ":dsp [info] test: stamped"),
          "the log stamp names the hart: '%s'", s.stamp);
    tm_free(m);
}

int main(void)
{
    test_list();
    test_dev_observers();
    test_cpu_observers();
    test_exc_verdicts();
    test_irq_verdicts();
    test_machine_ids();
    test_fuzz_beside_board();
    test_hart_places();
    test_shared_places();
    test_origin_threads();
    test_origin_names();
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed != 0;
}
