/*
 * test_bricks.c - The common base and the machine's namespace (uam/brick.h): every brick
 * of a built machine found by name and by walking, kinds and types, refused names and
 * clashes (the error naming both bricks), and a test device whose base ops the machine
 * calls (reset, save, restore, destroy).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/boards.h"
#include "uam/dev/test_finisher.h"
#include "uam/dev/uart16550.h"
#include "uam/device.h"
#include "uam/isa/riscv.h"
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

/* ---- what the log said ---------------------------------------------------------------- */

static FILE *log_file;
static int   saved_stderr = -1;

static void log_capture(void)
{
    fflush(stderr);
    log_file = tmpfile();
    saved_stderr = dup(2);
    dup2(fileno(log_file), 2);
}

/* The text logged since log_capture (static buffer). */
static const char *log_release(void)
{
    static char buf[4096];
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    size_t n = fread(buf, 1, sizeof(buf) - 1, log_file);
    buf[n] = 0;
    fclose(log_file);
    return buf;
}

/* ---- a device of the test's own ------------------------------------------------------- */

typedef struct probe {
    uam_device dev;
    unsigned   resets, saves, restores;
    uam_reset_kind last_kind;
    uint32_t   value;
    unsigned  *destroyed;   /* counted here when the machine destroys it */
} probe;

static probe *to_probe(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), probe, dev); }

static uam_status probe_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    *val = UAM_CONTAINER_OF(d, probe, dev)->value;
    return UAM_OK;
}

static uam_status probe_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)off; (void)size;
    UAM_CONTAINER_OF(d, probe, dev)->value = (uint32_t)val;
    return UAM_OK;
}

static void probe_reset(uam_brick *b, uam_reset_kind kind)
{
    probe *p = to_probe(b);
    p->resets++;
    p->last_kind = kind;
    p->value = 0;
}

static void probe_save(uam_brick *b, uam_state_writer *w)
{
    probe *p = to_probe(b);
    p->saves++;
    uam_state_put_u32(w, p->value);
}

static void probe_restore(uam_brick *b, uam_state_reader *r)
{
    probe *p = to_probe(b);
    p->restores++;
    p->value = uam_state_get_u32(r);
}

static void probe_destroy(uam_brick *b)
{
    probe *p = to_probe(b);
    if (p->destroyed)
        (*p->destroyed)++;
}

static const uam_device_ops probe_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-probe", .reset = probe_reset,
               .save = probe_save, .restore = probe_restore, .destroy = probe_destroy },
    .read = probe_read, .write = probe_write,
};

/* A device whose type says it is a hart. */
static const uam_device_ops not_a_device_ops = {
    .brick = { .kind = UAM_KIND_HART, .type = "test-impostor", .destroy = probe_destroy },
    .read = probe_read, .write = probe_write,
};

/* A probe created in m (NULL: refused, with the reason logged). */
static probe *probe_new(uam_machine *m, const char *name, const uam_device_ops *ops,
                        unsigned *destroyed)
{
    probe *p = uam_device_new(m, name, sizeof(*p), ops);
    if (p)
        p->destroyed = destroyed;
    return p;
}

/* ---- the tests ------------------------------------------------------------------------ */

#define RAM 0x80000000u

/* An rv32 machine of three harts, RAM, a UART, a finisher and a probe. */
static uam_machine *build(unsigned *destroyed)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m, "init");
    if (!m)
        exit(1);
    uam_machine_set_board_name(m, "bricks-test");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", RAM, 1 << 16) == UAM_OK, "ram");
    CHECK(uam_machine_add_harts(m, &uam_isa_rv32, 2) == UAM_OK, "two more harts");
    CHECK(uam_uart16550_create(m, "uart0", NULL), "place uart0");
    CHECK(uam_test_finisher_create(m, "test"), "place test");
    probe *p = probe_new(m, "probe", &probe_ops, destroyed);
    CHECK(p, "place probe");
    if (!p)
        exit(1);
    CHECK(uam_space_map_device(uam_machine_space(m), &p->dev, 0x10000000, 0x10, NULL) == UAM_OK,
          "map probe");
    return m;
}

static void test_names_and_walk(void)
{
    uam_machine *m = build(NULL);
    CHECK(!strcmp(uam_machine_name(m), "main"), "a machine is called main");

    static const struct { const char *name, *type; uam_kind kind; } want[] = {
        { "hart0", "rv32imac", UAM_KIND_HART },
        { "bus", "bus", UAM_KIND_SPACE },
        { "clock", "instruction-clock", UAM_KIND_CLOCK },
        { "hart1", "rv32imac", UAM_KIND_HART },
        { "hart2", "rv32imac", UAM_KIND_HART },
        { "uart0", "16550a-uart", UAM_KIND_DEVICE },
        { "test", "uam,test-finisher", UAM_KIND_DEVICE },
        { "probe", "test-probe", UAM_KIND_DEVICE },
    };
    size_t i = 0;
    for (uam_brick *b = uam_machine_next(m, NULL); b; b = uam_machine_next(m, b), i++) {
        if (i >= UAM_ARRAY_LEN(want)) {
            CHECK(false, "an extra brick %s", uam_brick_name(b));
            break;
        }
        CHECK(!strcmp(uam_brick_name(b), want[i].name), "brick %zu is %s, not %s", i,
              uam_brick_name(b), want[i].name);
        CHECK(!strcmp(uam_brick_type_name(b), want[i].type), "%s is of type %s, not %s",
              want[i].name, uam_brick_type_name(b), want[i].type);
        CHECK(uam_brick_kind(b) == want[i].kind, "%s's kind", want[i].name);
        CHECK(uam_brick_machine(b) == m, "%s's machine", want[i].name);
        CHECK(uam_machine_find(m, want[i].name) == b, "%s is found by its name", want[i].name);
    }
    CHECK(i == UAM_ARRAY_LEN(want), "%zu bricks walked", i);
    CHECK(uam_machine_find(m, "nosuch") == NULL && uam_machine_find(m, NULL) == NULL,
          "no brick of an unknown name");

    /* The per-kind casts: the brick as what it is, NULL as anything else. */
    for (unsigned h = 0; h < 3; h++) {
        char name[8];
        snprintf(name, sizeof(name), "hart%u", h);
        uam_hart *hart = uam_brick_hart(uam_machine_find(m, name));
        CHECK(hart && hart->cpu == uam_machine_cpu(m, h) && hart->exec == uam_machine_exec(m, h)
              && hart->cpu->hartid == h, "%s is processor %u", name, h);
    }
    uam_space *bus = uam_brick_space(uam_machine_find(m, "bus"));
    uam_clock *clk = uam_brick_clock(uam_machine_find(m, "clock"));
    CHECK(bus && bus->bus == uam_machine_bus(m), "the space is the machine's bus");
    CHECK(clk && clk->sched == uam_machine_sched(m), "the clock is the machine's scheduler");
    uam_brick *ub = uam_machine_find(m, "uart0");
    CHECK(uam_brick_device(ub) == (uam_device *)ub && uam_brick_hart(ub) == NULL
          && uam_brick_space(ub) == NULL && uam_brick_clock(ub) == NULL, "uart0 is a device only");
    CHECK(uam_brick_device(uam_machine_find(m, "hart0")) == NULL, "a hart is not a device");
    CHECK(uam_brick_device(NULL) == NULL && uam_brick_hart(NULL) == NULL, "casts of NULL");
    CHECK(!strcmp(uam_kind_name(UAM_KIND_DEVICE), "device")
          && !strcmp(uam_kind_name(UAM_KIND_SPACE), "space"), "kind names");
    tm_free(m);
}

static void test_clashes(void)
{
    unsigned destroyed = 0;
    uam_machine *m = build(&destroyed);

    /* A second device of a name: refused, the line names both. */
    log_capture();
    probe *p = probe_new(m, "uart0", &probe_ops, &destroyed);
    const char *log = log_release();
    CHECK(!p && strstr(log, "the name is taken"), "a second uart0 is refused: %s", log);
    CHECK(strstr(log, "device test-probe \"uart0\"") && strstr(log, "device 16550a-uart"),
          "the refusal names both bricks: %s", log);
    CHECK(!strcmp(uam_brick_type_name(uam_machine_find(m, "uart0")), "16550a-uart"),
          "uart0 is still the UART");

    /* A device of a hart's name, and of the clock's. */
    log_capture();
    p = probe_new(m, "hart1", &probe_ops, &destroyed);
    log = log_release();
    CHECK(!p && strstr(log, "hart rv32imac"), "a device called hart1: %s", log);
    log_capture();
    p = probe_new(m, "clock", &probe_ops, &destroyed);
    log = log_release();
    CHECK(!p && strstr(log, "clock instruction-clock"), "a device called clock: %s", log);

    /* A hart of a device's name: hart3 is taken, so adding a processor is refused. */
    CHECK(probe_new(m, "hart3", &probe_ops, &destroyed), "a device may be called hart3");
    log_capture();
    uam_status st = uam_machine_add_harts(m, &uam_isa_rv32, 1);
    log = log_release();
    CHECK(st == UAM_ERR_EXISTS && strstr(log, "hart rv32imac \"hart3\"")
          && strstr(log, "device test-probe"), "a fourth hart clashes with the device: %s", log);
    CHECK(uam_machine_ncpus(m) == 3, "and is not added");

    /* Names that are not names. */
    static const char *const bad[] = { "Uart0", "a/b", "main:x", "", "two words", "\xc3\xa9" };
    for (size_t i = 0; i < UAM_ARRAY_LEN(bad); i++) {
        log_capture();
        probe *q = probe_new(m, bad[i], &probe_ops, &destroyed);
        log = log_release();
        CHECK(!q && strstr(log, "[a-z0-9_.-]+"), "the name \"%s\" is refused", bad[i]);
    }
    CHECK(probe_new(m, "a-b_c.9", &probe_ops, &destroyed), "a-b_c.9 is a name");

    /* A brick of another kind is not placed as a device. */
    log_capture();
    probe *imp = probe_new(m, "impostor", &not_a_device_ops, &destroyed);
    log = log_release();
    CHECK(!imp && strstr(log, "\"impostor\" (test-impostor)") && strstr(log, "not a device"),
          "a hart's type as a device: %s", log);

    /* The refused probes were never the machine's; the placed ones are destroyed with it. */
    unsigned before = destroyed;
    tm_free(m);
    CHECK(destroyed == before + 3, "fini destroyed the three probes it holds (%u)",
          destroyed - before);
}

static void test_base_ops(void)
{
    uam_machine *m = build(NULL);
    probe *p = to_probe(uam_machine_find(m, "probe"));
    tm_seal_at(m, RAM);
    p->resets = 0;
    uam_machine_reset(m, RAM);
    CHECK(p->resets == 1 && p->last_kind == UAM_RESET_SYSTEM, "a machine reset reaches the probe");

    /* Through the bus, then a snapshot: save and restore reach it. */
    uint64_t v = 0;
    CHECK(uam_bus_write(uam_machine_bus(m), 0x10000000, 4, UAM_ACC_LE, 0x1234) == UAM_OK, "write it");
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "snapshot");
    CHECK(p->saves == 1, "save reached it");
    CHECK(uam_bus_write(uam_machine_bus(m), 0x10000000, 4, UAM_ACC_LE, 0x9999) == UAM_OK, "write again");
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore");
    CHECK(p->restores == 1, "restore reached it");
    CHECK(uam_bus_read(uam_machine_bus(m), 0x10000000, 4, UAM_ACC_LE, &v) == UAM_OK && v == 0x1234,
          "its state came back (0x%llx)", (unsigned long long)v);
    uam_snapshot_free(s);

    /* A CPU-only reset resets no device. */
    p->resets = 0;
    uam_exec_request_reset(uam_machine_exec(m, 0), UAM_RESET_CPU);
    uam_exec_run(uam_machine_exec(m, 0), 1);
    CHECK(p->resets == 0, "a reset of the harts alone leaves the devices");

    unsigned destroyed = 0;
    p->destroyed = &destroyed;
    tm_free(m);
    CHECK(destroyed == 1, "destroy reached it");
}

/* A stock board: its bricks are all found, names valid and unique by construction. */
static void test_stock_board(void)
{
    uam_board_config cfg = { 0 };
    uam_world *w = uam_world_new();
    uam_machine *m = w && uam_board_x86_64_ref.build(w, &cfg) == UAM_OK
                     && uam_world_seal(w) == UAM_OK ? uam_world_machine(w, 0) : NULL;
    CHECK(m, "build and seal x86_64-ref");
    if (!m) {
        uam_world_free(w);
        return;
    }
    unsigned n = 0, devices = 0, wires = 0;
    for (uam_brick *b = uam_machine_next(m, NULL); b; b = uam_machine_next(m, b)) {
        n++;
        devices += uam_brick_device(b) != NULL;
        wires += uam_brick_kind(b) == UAM_KIND_WIRE;
        CHECK(uam_machine_find(m, uam_brick_name(b)) == b, "%s found", uam_brick_name(b));
    }
    /* hart0, its space "bus", the clock, hart0's MSRs ("hart0.msr"), the machine's resets
     * ("reset") and stop ("stop"), the devices and the wire bricks (an OR per I/O APIC pin
     * among them) */
    CHECK(n == devices + wires + 6 && devices > 10 && wires > 24,
          "x86_64-ref: %u bricks, %u devices, %u wires", n, devices, wires);
    CHECK(uam_brick_kind(uam_machine_find(m, "reset")) == UAM_KIND_MACHINE,
          "x86_64-ref's machine resets");
    CHECK(uam_brick_kind(uam_machine_find(m, "hart0.msr")) == UAM_KIND_SPACE,
          "x86_64-ref's processor has its msr space");
    CHECK(uam_brick_device(uam_machine_find(m, "com1")) != NULL, "x86_64-ref has com1");
    tm_free(m);
}

int main(void)
{
    test_names_and_walk();
    test_clashes();
    test_base_ops();
    test_stock_board();
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed != 0;
}
