/*
 * test_world.c - The world (uam/world.h): machines made in it and found by path, their
 * names, harts placed alike and the refusals that guard them, the default address space
 * and clock placed once, devices created in their machine (uam_device_new), and a world
 * freed with its machines (run under AddressSanitizer by the sanitizer build) while
 * devices hold armed timers.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/boards.h"
#include "uam/dev/clint.h"
#include "uam/dev/uart16550.h"
#include "uam/fuzz.h"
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

/* ---- machines and paths ----------------------------------------------------------------- */

static char freed[8];   /* the machines' names, in the order their board data was freed */

static void note_fini(uam_machine *m)
{
    strncat(freed, uam_machine_name(m), sizeof(freed) - strlen(freed) - 1);
}

static void test_machines(void)
{
    uam_world *w = uam_world_new();
    CHECK(w && uam_world_nmachines(w) == 0, "an empty world");
    uam_machine *a = uam_machine_new(w, "a");
    uam_machine *b = uam_machine_new(w, "b");
    CHECK(a && b && a != b, "two machines");
    CHECK(uam_world_nmachines(w) == 2 && uam_world_machine(w, 0) == a
          && uam_world_machine(w, 1) == b && !uam_world_machine(w, 2), "in the order created");
    CHECK(uam_machine_world(a) == w && uam_machine_world(b) == w, "each knows its world");
    CHECK(!strcmp(uam_machine_name(a), "a") && !strcmp(uam_machine_name(b), "b"), "named");
    CHECK(uam_machine_add_hart(a, "hart0", &uam_isa_rv32), "a's hart");
    CHECK(uam_machine_add_hart(b, "hart0", &uam_isa_mips32be), "b's hart, of another ISA");
    uam_device *ua = uam_uart16550_create(a, "uart0", NULL);
    uam_device *ub = uam_uart16550_create(b, "uart0", NULL);
    CHECK(ua && ub, "one uart0 in each: names are the machine's");

    CHECK(uam_world_find(w, "a/uart0") == &ua->brick, "a/uart0");
    CHECK(uam_world_find(w, "b/uart0") == &ub->brick, "b/uart0");
    CHECK(uam_world_find(w, "b/hart0") == &uam_machine_hart(b, 0)->brick, "b/hart0");
    CHECK(uam_world_find(w, "a/bus") == &uam_machine_space(a)->brick, "a/bus");
    CHECK(!uam_world_find(w, "c/uart0") && !uam_world_find(w, "a/uart1")
          && !uam_world_find(w, "a/") && !uam_world_find(w, "/uart0"), "no such machine or brick");
    CHECK(!uam_world_find(w, "uart0"), "a bare name is ambiguous with two machines");

    /* A name taken, and names that are not names. */
    log_capture();
    uam_machine *again = uam_machine_new(w, "a");
    const char *log = log_release();
    CHECK(!again && strstr(log, "\"a\"") && strstr(log, "already"), "a second machine a: %s", log);
    static const char *const bad[] = { "A", "a/b", "m:1", "", "two words" };
    for (size_t i = 0; i < UAM_ARRAY_LEN(bad); i++) {
        log_capture();
        uam_machine *x = uam_machine_new(w, bad[i]);
        log = log_release();
        CHECK(!x && strstr(log, "[a-z0-9_.-]+"), "machine name \"%s\" refused: %s", bad[i], log);
    }
    CHECK(!uam_machine_new(w, NULL), "no name");
    CHECK(uam_world_nmachines(w) == 2, "still two machines");

    /* A tool that takes one machine refuses a world of two. */
    char err[160];
    const uam_fuzz_config fcfg = { 0 };
    uam_fuzz *f = uam_fuzz_create(a, &fcfg, err, sizeof(err));
    CHECK(!f && strstr(err, "2 machines"), "the fuzz harness refuses: %s", err);

    /* Freed in the reverse order of creation. */
    freed[0] = 0;
    uam_machine_set_board_data(a, NULL, note_fini);
    uam_machine_set_board_data(b, NULL, note_fini);
    uam_world_free(w);
    CHECK(!strcmp(freed, "ba"), "b freed before a: %s", freed);
    uam_world_free(NULL);

    /* One machine: a bare name is its brick's. */
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m && !strcmp(uam_machine_name(m), "main"), "tm_new: a world of one machine, main");
    w = uam_machine_world(m);
    CHECK(uam_world_find(w, "hart0") == uam_world_find(w, "main/hart0")
          && uam_world_find(w, "hart0") != NULL, "hart0 and main/hart0");
    tm_free(m);
}

/* ---- harts --------------------------------------------------------------------------------- */

static void test_harts(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = uam_machine_new(w, "main");
    CHECK(uam_machine_nharts(m) == 0 && !uam_machine_hart(m, 0), "no hart yet");
    CHECK(!uam_machine_find(m, "bus") && !uam_machine_find(m, "clock"),
          "no space or clock is placed before something asks");
    uam_hart *boot = uam_machine_add_hart(m, "boot", &uam_isa_rv32);
    CHECK(boot && uam_machine_hart(m, 0) == boot, "a hart by name");
    CHECK(uam_machine_find(m, "boot") == uam_hart_brick(boot), "found by its name");
    CHECK(uam_hart_index(boot) == 0, "its index: the architectural id");
    CHECK(uam_machine_add_harts(m, &uam_isa_rv32, 2) == UAM_OK, "two more");
    CHECK(uam_machine_nharts(m) == 3 && uam_machine_find(m, "hart1") && uam_machine_find(m, "hart2")
          && !uam_machine_find(m, "hart0"), "named from the number placed so far: hart1, hart2");
    CHECK(uam_hart_index(uam_machine_hart(m, 2)) == 2, "hart 2's index");

    /* The order placed: the first hart, then the space and clock it asked for, the rest. */
    static const char *const order[] = { "boot", "bus", "clock", "hart1", "hart2" };
    uam_brick *b = NULL;
    for (size_t i = 0; i < UAM_ARRAY_LEN(order); i++) {
        b = uam_machine_next(m, b);
        CHECK(b && !strcmp(uam_brick_name(b), order[i]), "brick %zu is %s", i, order[i]);
    }
    CHECK(!uam_machine_next(m, b), "and no more");

    /* Refused: a name taken, another ISA, no ISA. */
    log_capture();
    uam_hart *h = uam_machine_add_hart(m, "hart1", &uam_isa_rv32);
    const char *log = log_release();
    CHECK(!h && strstr(log, "\"hart1\"") && strstr(log, "taken by hart"), "hart1 again: %s", log);
    log_capture();
    h = uam_machine_add_hart(m, "dsp", &uam_isa_mips32be);
    log = log_release();
    CHECK(!h && strstr(log, uam_isa_mips32be.name) && strstr(log, uam_isa_rv32.name)
          && strstr(log, "\"dsp\"") && strstr(log, "\"boot\""),
          "a hart of another ISA, naming both: %s", log);
    CHECK(!uam_machine_find(m, "dsp"), "not placed");
    CHECK(!uam_machine_add_hart(m, "none", NULL), "no ISA");
    CHECK(uam_machine_nharts(m) == 3, "still three harts");

    /* After the first run: refused, and the machine runs on as it was. */
    uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x1000);
    uam_machine_reset(m, 0);
    uam_machine_run(m, 10);
    log_capture();
    h = uam_machine_add_hart(m, "late", &uam_isa_rv32);
    log = log_release();
    CHECK(!h && strstr(log, "has run"), "a hart after the first run: %s", log);
    CHECK(uam_machine_add_harts(m, &uam_isa_rv32, 1) != UAM_OK, "add_harts too");
    CHECK(uam_machine_nharts(m) == 3 && !uam_machine_find(m, "late"), "nothing placed");
    uam_world_free(w);
}

/* ---- the default space and clock ----------------------------------------------------------- */

static void test_defaults(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = uam_machine_new(w, "main");
    uam_space *s = uam_machine_space(m);
    CHECK(s && uam_machine_find(m, "bus") == &s->brick, "asking for the space places it");
    CHECK(uam_machine_space(m) == s, "asking again returns the same");
    CHECK(!uam_machine_find(m, "clock"), "the clock is not placed with it");
    uam_clock *c = uam_machine_clock(m);
    CHECK(c && uam_machine_clock(m) == c && uam_machine_find(m, "clock") == &c->brick, "the clock");
    CHECK(uam_clock_now(c) == 0, "a clock without a hart stands at 0");
    CHECK(uam_machine_add_hart(m, "hart0", &uam_isa_rv32), "a hart after them");
    unsigned spaces = 0, clocks = 0, n = 0;
    for (uam_brick *b = uam_machine_next(m, NULL); b; b = uam_machine_next(m, b), n++) {
        spaces += uam_brick_kind(b) == UAM_KIND_SPACE;
        clocks += uam_brick_kind(b) == UAM_KIND_CLOCK;
    }
    CHECK(n == 3 && spaces == 1 && clocks == 1, "one space, one clock (%u bricks)", n);
    CHECK(uam_machine_space(m) == s && uam_machine_clock(m) == c, "the hart took those");
    uam_world_free(w);

    /* A device of the default's name first: the space cannot be placed. */
    w = uam_world_new();
    m = uam_machine_new(w, "main");
    CHECK(uam_uart16550_create(m, "bus", NULL) != NULL, "a device called bus");
    log_capture();
    uam_hart *h = uam_machine_add_hart(m, "hart0", &uam_isa_rv32);
    const char *log = log_release();
    CHECK(!h && strstr(log, "\"bus\""), "then no hart, for want of a space: %s", log);
    CHECK(uam_machine_nharts(m) == 0 && !uam_machine_find(m, "hart0"), "nothing left placed");
    uam_world_free(w);
}

/* ---- devices created in their machine -------------------------------------------------------- */

typedef struct probe {
    uam_device dev;
    int        tag;
} probe;

static const uam_device_ops probe_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-probe", .flags = UAM_BRICK_STATELESS,
               .destroy = NULL },
};

static void probe_destroy(uam_brick *b) { free(uam_device_of(b)); }

static const uam_device_ops probe_owned_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-probe", .flags = UAM_BRICK_STATELESS,
               .destroy = probe_destroy },
};

static const uam_brick_type not_a_device = { .kind = UAM_KIND_HART, .type = "x" };

static void test_devices(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    char name[] = "probe0";
    probe *p = uam_device_new(m, name, sizeof(probe), &probe_owned_ops);
    CHECK(p && p->tag == 0, "a device, zeroed");
    name[0] = 'X';   /* the name is the device's own copy */
    CHECK(p && !strcmp(uam_brick_name(&p->dev.brick), "probe0"), "its name copied");
    CHECK(p && uam_brick_machine(&p->dev.brick) == m && uam_machine_find(m, "probe0") == &p->dev.brick,
          "placed in its machine");

    log_capture();
    probe *q = uam_device_new(m, "probe0", sizeof(probe), &probe_ops);
    const char *log = log_release();
    CHECK(!q && strstr(log, "\"probe0\"") && strstr(log, "taken by device test-probe"),
          "a second probe0, naming both: %s", log);
    log_capture();
    q = uam_device_new(m, "Probe", sizeof(probe), &probe_ops);
    log = log_release();
    CHECK(!q && strstr(log, "[a-z0-9_.-]+"), "not a name: %s", log);
    log_capture();
    q = uam_device_new(m, "h", sizeof(probe), (const uam_device_ops *)(const void *)&not_a_device);
    log = log_release();
    CHECK(!q && strstr(log, "not a device"), "a type of another kind: %s", log);

    /* Several, in the order created: the order they reset and save in. */
    CHECK(uam_uart16550_create(m, "uart0", NULL) && uam_uart16550_create(m, "uart1", NULL), "two uarts");
    uam_brick *b = uam_machine_find(m, "probe0");
    CHECK(b && !strcmp(uam_brick_name(b->next), "uart0") && !strcmp(uam_brick_name(b->next->next), "uart1"),
          "in the order created");
    tm_free(m);
}

/* ---- freeing a world whose devices hold armed timers ------------------------------------------ */

static void test_free_with_timers(void)
{
    uam_world *w = uam_world_new();
    for (int k = 0; k < 2; k++) {
        uam_machine *m = uam_machine_new(w, k ? "b" : "a");
        CHECK(m && uam_machine_add_harts(m, &uam_isa_rv32, 2) == UAM_OK, "two harts");
        uam_device *c = uam_clint_create(m, "clint", 2);
        CHECK(c != NULL, "a CLINT");
        uam_machine_reset(m, 0);
        /* both harts' mtimecmp a little ahead: two timers armed */
        CHECK(uam_device_ops_of(c)->write(c, 0x4000, 8, 100) == UAM_OK
              && uam_device_ops_of(c)->write(c, 0x4008, 8, 200) == UAM_OK, "program it");
        CHECK(uam_clock_next(uam_machine_clock(m)) == 100, "a timer armed");
    }
    uam_world_free(w);   /* AddressSanitizer: nothing armed points into a freed device */
    CHECK(true, "freed");
}

/* ---- a board fills a world ------------------------------------------------------------------- */

static void test_board(void)
{
    const uam_board_option opt[] = { { "cpus", "3" } };
    const uam_board_config cfg = { .options = opt, .n_options = 1 };
    uam_world *w = uam_world_new();
    CHECK(uam_board_rv32_ref.build(w, &cfg) == UAM_OK, "rv32-ref builds");
    CHECK(uam_world_nmachines(w) == 1, "one machine");
    uam_machine *m = uam_world_machine(w, 0);
    CHECK(m && !strcmp(uam_machine_name(m), "main"), "named main");
    CHECK(uam_machine_nharts(m) == 3, "three harts");
    CHECK(uam_world_find(w, "main/uart0") && uam_world_find(w, "plic") && uam_world_find(w, "hart2"),
          "its bricks by path");
    uam_world_free(w);

    /* A failed build: the caller frees the world all the same. */
    const uam_board_option bad[] = { { "cpus", "99" } };
    const uam_board_config bcfg = { .options = bad, .n_options = 1 };
    w = uam_world_new();
    log_capture();
    uam_status st = uam_board_rv32_ref.build(w, &bcfg);
    log_release();
    CHECK(st != UAM_OK, "cpus=99 refused");
    uam_world_free(w);
}

int main(void)
{
    test_machines();
    test_harts();
    test_defaults();
    test_devices();
    test_free_with_timers();
    test_board();
    printf("test_world: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
