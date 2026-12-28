/*
 * test_world.c - The world (uam/world.h): machines made in it and found by path, their
 * names, harts placed alike and the refusals that guard them, the default address space
 * and clock placed once, devices created in their machine (uam_device_new), and a world
 * freed with its machines (run under AddressSanitizer by the sanitizer build) while
 * devices hold armed timers, two machines exchanging frames over the world's hub, and the
 * world's backends (uam/backend.h): opened, found, listed, refused by name, freed after the
 * machines, taken by devices, live streams and persistent stores against a tool's needs.
 * The world's runner keeping time (uam_world_run): grants from the lookahead graph, ties in
 * the order created, a machine with no edge running to the bound in one turn, a machine that
 * stops holding nobody back, a waiting machine passing a message on in time, the run's
 * ends (uam_world_stop, UAM_WORLD_END_FIRST), world time, sixteen machines under a bound.
 * Sealing itself: test_seal.c; two machines exchanging words, cut runs and the turn state
 * through snapshots: test_link.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "queued.h"   /* the -queued build: crossing queues (tests/unit/queued.h) */
#include "test_machine.h"
#include "uam/backend.h"
#include "uam/boards.h"
#include "uam/dev/ahci.h"
#include "uam/dev/clint.h"
#include "uam/dev/uart16550.h"
#include "uam/fuzz.h"
#include "uam/host.h"
#include "uam/isa/mips32.h"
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
    CHECK(uam_machine_add_hart(b, "hart0", &uam_isa_mips32), "b's hart, of another ISA");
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

    /* The fuzz harness takes a machine of a world of two (REDESIGN 21.8: the machine under
     * test, the other beside it; tests/unit/test_world_fuzz.c). */
    char err[160] = "";
    const uam_fuzz_config fcfg = { 0 };
    uam_fuzz *f = uam_fuzz_create(a, &fcfg, err, sizeof(err));
    CHECK(f && uam_fuzz_machine(f) == a && !strstr(err, "machines"),
          "the fuzz harness takes machine a: %s", err);
    uam_fuzz_destroy(f);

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

    /* Refused: a name taken, no ISA. */
    log_capture();
    uam_hart *h = uam_machine_add_hart(m, "hart1", &uam_isa_rv32);
    const char *log = log_release();
    CHECK(!h && strstr(log, "\"hart1\"") && strstr(log, "taken by hart"), "hart1 again: %s", log);
    CHECK(!uam_machine_add_hart(m, "none", NULL), "no ISA");
    CHECK(uam_machine_nharts(m) == 3, "still three harts");

    /* After sealing: refused, and the machine runs on as it was. */
    uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x1000);
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    uam_machine_run(m, 10);
    log_capture();
    h = uam_machine_add_hart(m, "late", &uam_isa_rv32);
    log = log_release();
    CHECK(!h && strstr(log, "\"late\"") && strstr(log, "sealed"), "a hart after sealing: %s", log);
    CHECK(uam_machine_add_harts(m, &uam_isa_rv32, 1) == UAM_ERR_SEALED, "add_harts too");
    CHECK(uam_machine_nharts(m) == 3 && !uam_machine_find(m, "late"), "nothing placed");
    uam_world_free(w);

    /* A hart of another ISA is placed and sealed; each hart's type is its ISA's name. */
    w = uam_world_new();
    m = uam_machine_new(w, "main");
    CHECK(uam_machine_add_hart(m, "boot", &uam_isa_rv32), "a hart");
    CHECK(uam_machine_add_hart(m, "dsp", &uam_isa_mips32), "a hart of another ISA");
    CHECK(uam_world_seal(w) == UAM_OK, "harts of two ISAs seal");
    CHECK(!strcmp(uam_brick_type_name(uam_machine_find(m, "boot")), uam_isa_rv32.name)
          && !strcmp(uam_brick_type_name(uam_machine_find(m, "dsp")), uam_isa_mips32.name),
          "each hart's type is its ISA");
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

/* ---- the runner ------------------------------------------------------------------------------ */

/* The world's runner is a brick of the world: listed by uam_world_next, in no machine's list,
 * made by sealing where none was placed; a second one is refused. */
static void test_runner(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = uam_machine_new(w, "main");
    CHECK(uam_machine_add_hart(m, "hart0", &uam_isa_rv32), "a hart");
    CHECK(!uam_world_runner(w) && !uam_world_next(w, NULL), "no runner before sealing");
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    uam_brick *r = uam_world_runner(w);
#ifdef UAM_TEST_THREADED   /* (tests/unit/threaded.h placed it) */
    const char *runner_type = "threaded-runner";
#else
    const char *runner_type = "turn-runner";
#endif
    CHECK(r && uam_brick_kind(r) == UAM_KIND_RUNNER && !strcmp(uam_brick_type_name(r), runner_type)
          && !strcmp(uam_brick_name(r), "runner") && !uam_brick_machine(r),
          "sealing made the turn runner, of no machine");
    CHECK(uam_world_next(w, NULL) == r && !uam_world_next(w, r), "the world lists it, alone");
    bool in_machine = false;
    for (uam_brick *b = uam_machine_next(m, NULL); b; b = uam_machine_next(m, b))
        in_machine |= uam_brick_kind(b) == UAM_KIND_RUNNER;
    CHECK(!in_machine && !uam_machine_find(m, "runner"), "in no machine's list");
    log_capture();
    uam_brick *late = uam_world_add_turn_runner(w, "late");
    const char *log = log_release();
    CHECK(!late && strstr(log, "\"runner\""), "a runner placed after sealing is refused: %s", log);
    CHECK(uam_machine_run(m, 10) != UAM_STOP_ERROR, "it runs the machine");
    uam_world_free(w);

    /* Placed by the caller: sealing keeps it; a second one is refused, naming both. */
    w = uam_world_new();
    m = uam_machine_new(w, "main");
    CHECK(uam_machine_add_hart(m, "hart0", &uam_isa_rv32), "a hart");
    r = uam_world_add_turn_runner(w, "turns");
    CHECK(r && uam_world_runner(w) == r && uam_world_next(w, NULL) == r, "placed and listed");
    log_capture();
    uam_brick *second = uam_world_add_turn_runner(w, "again");
    log = log_release();
    CHECK(!second && strstr(log, "\"again\"") && strstr(log, "\"turns\""),
          "a second runner is refused, naming both: %s", log);
    log_capture();
    CHECK(!uam_world_add_turn_runner(w, "No/Name"), "a name that is not one is refused");
    log_release();
    CHECK(uam_world_seal(w) == UAM_OK && uam_world_runner(w) == r
          && !strcmp(uam_brick_name(uam_world_runner(w)), "turns"), "sealing keeps the one placed");
    uam_world_free(w);
}

/* ---- backends -------------------------------------------------------------------------------- */

/* A chardev that notes, when the world closes it, whether its taker had let go of it. */
static char closed[64];
static void probe_destroy(uam_brick *b)
{
    const uam_backend *be = uam_brick_backend(b);
    strncat(closed, uam_backend_taker(be) ? "!" : "", sizeof(closed) - strlen(closed) - 1);
    strncat(closed, uam_brick_name(b), sizeof(closed) - strlen(closed) - 1);
    strncat(closed, " ", sizeof(closed) - strlen(closed) - 1);
}
static const uam_chardev_ops probe_cd_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "chardev-probe",
                            .destroy = probe_destroy } },
};

/* Bricks of the world: opened under a name before and after sealing, found as "/name",
 * listed in the order opened (the runner among them where sealing placed it), a name clash
 * refused naming the holder, closed early, and freed after the machines, the last first. */
static void test_backends(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = uam_machine_new(w, "main");
    CHECK(uam_machine_add_hart(m, "hart0", &uam_isa_rv32), "a hart");
    uam_chardev *con = uam_chardev_new(w, "console", sizeof(uam_chardev), &probe_cd_ops);
    uam_netdev *eth = uam_netdev_null_create(w, "eth0");
    CHECK(con && eth, "a chardev and a netdev, before the machine is built");
    uam_brick *cb = con ? &con->backend.brick : NULL, *eb = eth ? &eth->backend.brick : NULL;
    CHECK(cb && uam_brick_kind(cb) == UAM_KIND_BACKEND && !uam_brick_machine(cb)
          && !strcmp(uam_brick_type_name(cb), "chardev-probe")
          && !strcmp(uam_brick_type_name(eb), "netdev-null"), "bricks of kind backend, of no machine");
    CHECK(uam_world_find(w, "/console") == cb && uam_world_find(w, "/eth0") == eb
          && !uam_world_find(w, "/nosuch") && !uam_world_find(w, "console"),
          "found by \"/name\" only");
    CHECK(uam_brick_chardev(cb) == con && !uam_brick_netdev(cb) && uam_brick_netdev(eb) == eth
          && !uam_brick_blockdev(eb), "cast by class");
    CHECK(uam_world_next(w, NULL) == cb && uam_world_next(w, cb) == eb && !uam_world_next(w, eb),
          "listed in the order opened");
    log_capture();
    uam_chardev *again = uam_chardev_null_create(w, "console");
    const char *log = log_release();
    CHECK(!again && strstr(log, "\"console\" (chardev-null)") && strstr(log, "\"/console\" (chardev-probe)"),
          "a name taken is refused, naming the holder: %s", log);
    log_capture();
    uam_brick *clash = uam_world_add_turn_runner(w, "eth0");
    log = log_release();
    CHECK(!clash && strstr(log, "\"/eth0\" (netdev-null)"),
          "a runner of a backend's name is refused, naming it: %s", log);
    log_capture();
    CHECK(!uam_chardev_null_create(w, "Bad/Name"), "a name that is not one is refused");
    log_release();

    uam_device *uart = uam_uart16550_create(m, "uart0", con);
    CHECK(uart && uam_world_seal(w) == UAM_OK, "sealed");
    CHECK(uam_backend_taker(&con->backend) == &uart->brick, "the UART took it in its seal op");
    CHECK(!uam_backend_taker(&eth->backend), "nothing took the netdev");
    bool listed = false;
    for (uam_brick *b = uam_machine_next(m, NULL); b; b = uam_machine_next(m, b))
        listed |= uam_brick_kind(b) == UAM_KIND_BACKEND;
    CHECK(!listed && !uam_machine_find(m, "console"), "in no machine's list");
    uam_brick *r = uam_world_runner(w);
    CHECK(uam_world_next(w, eb) == r && !uam_world_next(w, r), "the runner after them, placed last");
    uam_chardev *late = uam_chardev_new(w, "late", sizeof(uam_chardev), &probe_cd_ops);
    CHECK(late && uam_world_next(w, r) == &late->backend.brick, "opened after sealing, listed last");
    uam_backend_close(&eth->backend);
    CHECK(uam_world_next(w, cb) == r && !uam_world_find(w, "/eth0"), "closed early: gone");
    CHECK(uam_world_find(w, "/runner") == r, "the runner is \"/runner\"");
    closed[0] = 0;
    uam_world_free(w);
    CHECK(!strcmp(closed, "late console "), "freed after the machine let go, the last opened "
          "first (%s)", closed);
}

/* What a tool needs of the world's backends: a live stream a device took is refused under
 * UAM_NEED_DETERMINISTIC, held or opened for output only it is not; a persistent store a
 * device took is refused under UAM_NEED_RESTORABLE with no call of the board's. */
static void test_backend_needs(void)
{
    char sock[64];
    snprintf(sock, sizeof(sock), "unix:/tmp/uam-test-world-%d.sock", (int)getpid());
    uam_world *w = uam_world_new();
#ifdef UAM_TEST_THREADED
    uam_world_add_turn_runner(w, "runner");   /* a live backend is the turn runner's */
#endif
    uam_machine *m = uam_machine_new(w, "main");
    CHECK(uam_machine_add_hart(m, "hart0", &uam_isa_rv32), "a hart");
    log_capture();
    uam_chardev *live = uam_chardev_open(w, "sock", sock);
    uam_chardev *out = uam_chardev_open(w, "out", "stdout");
    uam_chardev *idle = uam_chardev_open(w, "idle", "string:x");
    log_release();
    CHECK(live && out && idle, "a socket, stdout for output only, a string");
    CHECK(live && uam_backend_live(&live->backend) && !uam_backend_live(&out->backend)
          && !uam_backend_live(&idle->backend), "the socket is live, the others are not");
    uam_device *u0 = uam_uart16550_create(m, "uart0", live);
    uam_device *u1 = uam_uart16550_create(m, "uart1", out);
    uam_device *u2 = uam_uart16550_create(m, "uart2", idle);
    CHECK(u0 && u1 && u2 && uam_world_seal(w) == UAM_OK, "sealed");
    log_capture();
    uam_status st = uam_world_require(w, UAM_NEED_DETERMINISTIC, "the test tool");
    const char *log = log_release();
    const char *why = uam_world_fit_error(w);
    CHECK(st == UAM_ERR_INVALID && why && strstr(why, "/sock (chardev-socket)")
          && strstr(why, "main/uart0") && strstr(why, "the test tool") && strstr(log, "fit: ")
          && !strstr(log, "/out") && !strstr(log, "/idle"),
          "a live stream a device took is refused, naming it and its taker: %s", log);
    uam_chardev_hold(live, true);
    CHECK(!uam_backend_live(&live->backend)
          && uam_world_require(w, UAM_NEED_DETERMINISTIC, "the test tool") == UAM_OK,
          "held, it is not live");
    uam_chardev_hold(live, false);
    log_capture();
    uam_chardev *loose = uam_chardev_open(w, "loose", "stdio");
    log_release();
    CHECK(loose && uam_backend_live(&loose->backend) && !uam_backend_taker(&loose->backend),
          "a live stream opened after sealing, taken by nothing");
    uam_chardev_hold(live, true);
    CHECK(uam_world_require(w, UAM_NEED_DETERMINISTIC, "the test tool") == UAM_OK,
          "a live stream no device took is no part of it");
    uam_world_free(w);
    unlink(sock + 5);

    /* Stores. */
    char path[] = "/tmp/uam-test-world-disk-XXXXXX";
    int fd = mkstemp(path);
    static uint8_t img[4096];
    CHECK(fd >= 0 && write(fd, img, sizeof(img)) == (ssize_t)sizeof(img), "a disk image");
    if (fd >= 0)
        close(fd);
    static const struct { unsigned flags; uam_store_mode mode; bool refused; } kinds[] = {
        { UAM_BLK_WRITE_THROUGH, UAM_STORE_PERSISTENT, true },
        { 0, UAM_STORE_VOLATILE, false },
        { UAM_BLK_READONLY, UAM_STORE_READ_ONLY, false },
    };
    for (unsigned k = 0; k < UAM_ARRAY_LEN(kinds); k++) {
        w = uam_world_new();
        m = uam_machine_new(w, "main");
        CHECK(uam_machine_add_hart(m, "hart0", &uam_isa_rv32), "a hart");
        uam_blockdev *bd = uam_blockdev_open_file(w, "disk", path, 512, kinds[k].flags);
        CHECK(bd && uam_backend_is_store(&bd->backend)
              && uam_backend_store_mode(&bd->backend) == kinds[k].mode,
              "a %s store", uam_store_mode_name(kinds[k].mode));
        uam_blockdev *spare = uam_blockdev_open_file(w, "spare", path, 512,
                                                     UAM_BLK_WRITE_THROUGH);
        CHECK(uam_machine_n_unrestorable(m) == 0, "opened, a store notes nothing");
        uam_device *ahci = uam_ahci_create(m, "ahci", 1, 0xFFFE, 1, 0);
        CHECK(ahci && bd && uam_ahci_attach(ahci, 0, bd, false) == UAM_OK, "attached");
        CHECK(uam_world_seal(w) == UAM_OK, "sealed");
        log_capture();
        st = uam_world_require(w, UAM_NEED_RESTORABLE, "the test tool");
        log = log_release();
        why = uam_world_fit_error(w);
        CHECK(spare && !strstr(log, "/spare"), "a persistent store no device took is restorable");
        CHECK(kinds[k].refused ? st == UAM_ERR_INVALID && why && strstr(why, "/disk (blockdev-file)")
                                     && strstr(why, "main/ahci")
                               : st == UAM_OK,
              "%s, taken: %s (%s)", uam_store_mode_name(kinds[k].mode),
              kinds[k].refused ? "refused" : "accepted", why ? why : "");
        uam_world_free(w);
    }
    unlink(path);
}

/* ---- devices created in their machine -------------------------------------------------------- */

typedef struct probe {
    uam_device dev;
    int        tag;
} probe;

static const uam_device_ops probe_ops = {   /* no destroy: its machine frees it */
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-probe", .flags = UAM_BRICK_STATELESS },
};

static const uam_brick_type not_a_device = { .kind = UAM_KIND_HART, .type = "x" };

static void test_devices(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    char name[] = "probe0";
    probe *p = uam_device_new(m, name, sizeof(probe), &probe_ops);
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
    uam_device *clint[2];
    uam_world *w = uam_world_new();
    for (int k = 0; k < 2; k++) {
        uam_machine *m = uam_machine_new(w, k ? "b" : "a");
        CHECK(m && uam_machine_add_harts(m, &uam_isa_rv32, 2) == UAM_OK, "two harts");
        clint[k] = uam_clint_create(m, "clint", 2);
        CHECK(clint[k] != NULL, "a CLINT");
    }
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    for (int k = 0; k < 2; k++) {
        uam_device *c = clint[k];
        /* both harts' mtimecmp a little ahead: two timers armed */
        CHECK(uam_device_ops_of(c)->write(c, 0x4000, 8, 100) == UAM_OK
              && uam_device_ops_of(c)->write(c, 0x4008, 8, 200) == UAM_OK, "program it");
        CHECK(uam_clock_next(uam_machine_clock(uam_world_machine(w, (unsigned)k))) == 100,
              "a timer armed");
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
    CHECK(!uam_space_region(uam_machine_space(m), "uart0"), "its devices are mapped at sealing");
    CHECK(uam_world_seal(w) == UAM_OK && uam_space_region(uam_machine_space(m), "uart0"),
          "sealed: mapped");
    CHECK(uam_hart_pc(uam_machine_hart(m, 2)) == 0x80000000u, "and reset at the reset address");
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

/* ---- a board of each byte order ------------------------------------------------------ */

/* The boards of one ISA in its two byte orders: their harts are of one type, the ISA's,
 * and differ in order; their state stream is alike in shape, and what tells a snapshot of
 * one from the other is the board's name in its header, on which restoring refuses. */
static void test_board_orders(void)
{
    static const struct { const uam_board *le, *be; } pairs[] = {
        { &uam_board_mipsel_ref, &uam_board_mips_ref },
        { &uam_board_arm_ref, &uam_board_armeb_ref },
        { &uam_board_xtensa_ref, &uam_board_xtensaeb_ref },
    };
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); i++) {
        const uam_board_config cfg = { 0 };
        uam_world *w[2] = { uam_world_new(), uam_world_new() };
        const uam_board *b[2] = { pairs[i].le, pairs[i].be };
        uam_machine *m[2] = { NULL, NULL };
        for (int k = 0; k < 2; k++)
            if (w[k] && b[k]->build(w[k], &cfg) == UAM_OK && uam_world_seal(w[k]) == UAM_OK)
                m[k] = uam_world_machine(w[k], 0);
        CHECK(m[0] && m[1], "%s and %s build", b[0]->name, b[1]->name);
        if (m[0] && m[1]) {
            uam_hart *h0 = uam_machine_hart(m[0], 0), *h1 = uam_machine_hart(m[1], 0);
            CHECK(!uam_hart_big_endian(h0) && uam_hart_big_endian(h1), "%s little-endian, %s big",
                  b[0]->name, b[1]->name);
            CHECK(!strcmp(uam_brick_type_name(uam_hart_brick(h0)), uam_brick_type_name(uam_hart_brick(h1))),
                  "%s: one hart type on both boards (%s)", b[0]->name,
                  uam_brick_type_name(uam_hart_brick(h0)));
            for (int k = 0; k < 2; k++) {
                uam_snapshot *s = NULL;
                CHECK(uam_snapshot_take(m[k], &s) == UAM_OK, "%s: a snapshot", b[k]->name);
                if (!s)
                    continue;
                log_capture();
                uam_status st = uam_snapshot_restore(m[!k], s);
                const char *log = log_release();
                char want[96];
                snprintf(want, sizeof(want), "of board '%s', the machine is '%s'", b[k]->name,
                         b[!k]->name);
                CHECK(st != UAM_OK && strstr(log, want),
                      "a snapshot of %s on %s is refused by the board's name: %s", b[k]->name,
                      b[!k]->name, log);
                CHECK(uam_snapshot_restore(m[k], s) == UAM_OK, "and restores on %s", b[k]->name);
                uam_snapshot_free(s);
            }
        }
        uam_world_free(w[0]);
        uam_world_free(w[1]);
    }
}

/* ---- machines that talk over the world's hub ------------------------------------------- */

/* A device that sends BEACON_FRAMES frames over its link port, one every `period` ticks,
 * logs what it receives with the tick it arrived at, and stops its machine once it has
 * sent and received them all. */
#define BEACON_FRAMES 8u

typedef struct beacon {
    uam_device     dev;
    uam_machine   *m;
    uam_clock     *clock;
    uam_link_port *port;
    uam_timer      t;
    uint64_t       period;
    unsigned       id, sent, got;
    struct { uint64_t tick; uint8_t from, seq; } log[BEACON_FRAMES];
} beacon;

static void beacon_done(beacon *b)
{
    if (b->sent == BEACON_FRAMES && b->got == BEACON_FRAMES)
        uam_machine_stop(b->m, 0);
}

static void beacon_tick(void *ctx)
{
    beacon *b = ctx;
    const uint8_t frame[2] = { (uint8_t)b->id, (uint8_t)b->sent };
    uam_link_send(b->port, b->sent, 0, UAM_LINK_DATA, frame, sizeof(frame));
    if (++b->sent < BEACON_FRAMES)
        uam_clock_arm(b->clock, &b->t, uam_clock_now(b->clock) + b->period);
    beacon_done(b);
}

static bool beacon_can(void *ctx) { (void)ctx; return true; }

static void beacon_rx(void *ctx, const uam_link_msg *msg)
{
    beacon *b = ctx;
    if (b->got < BEACON_FRAMES && msg->len == 2) {
        b->log[b->got].tick = uam_clock_now(b->clock);
        b->log[b->got].from = msg->data[0];
        b->log[b->got].seq = msg->data[1];
    }
    b->got++;
    beacon_done(b);
}

static void beacon_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    beacon *b = UAM_CONTAINER_OF(uam_device_of(brick), beacon, dev);
    uam_clock_arm(b->clock, &b->t, uam_clock_now(b->clock) + b->period);
}

static void beacon_destroy(uam_brick *brick)
{
    beacon *b = UAM_CONTAINER_OF(uam_device_of(brick), beacon, dev);
    uam_clock_cancel(b->clock, &b->t);
}

static const uam_device_ops beacon_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-beacon", .flags = UAM_BRICK_STATELESS,
               .reset = beacon_reset, .destroy = beacon_destroy },
};

/* Machine `name` of w: one rv32 hart spinning in place, and a beacon on link port "net"
 * of bus "wire". */
static beacon *beacon_machine(uam_world *w, const char *name, unsigned id, uint64_t period)
{
    uam_machine *m = uam_machine_new(w, name);
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32)
        || uam_space_map_ram(uam_machine_space(m), "ram", 0, 1u << 16) != UAM_OK)
        return NULL;
    static const uint8_t spin[4] = { 0x6F, 0, 0, 0 };   /* j . */
    memcpy(uam_bus_region(uam_machine_bus(m), "ram")->host + 0x1000, spin, sizeof(spin));
    beacon *b = uam_device_new(m, "beacon", sizeof(*b), &beacon_ops);
    if (!b)
        return NULL;
    b->m = m;
    b->clock = uam_machine_clock(m);
    b->period = period;
    b->id = id;
    uam_timer_init(&b->t, beacon_tick, b);
    if (!(b->port = uam_machine_add_link_port(m, "net", "wire", 50000)))   /* 50 ns */
        return NULL;
    uam_link_port_set_frontend(b->port, beacon_can, beacon_rx, NULL, b);
    if (uam_clock_set_hz(uam_machine_clock(m), 1000000000u) != UAM_OK)     /* 1 ns ticks */
        return NULL;
    uam_machine_set_reset_pc(m, 0x1000);                                    /* sealing resets */
    return b;
}

/* Two machines exchange frames over the world's hub, keeping exact time: every frame
 * arrives one latency after it was sent, and a second world does all of it again. */
static void exchange(beacon *out_a, beacon *out_b, bool refusals)
{
    uam_world *w = uam_world_new();
    CHECK(uam_link_hub_set_config(uam_world_link_hub(w),
                                  &(uam_link_hub_config){ .sync = UAM_LINK_EXACT }) == UAM_OK,
          "the hub keeps exact time");
    beacon *a = beacon_machine(w, "a", 0, 1000), *b = beacon_machine(w, "b", 1, 1300);
    CHECK(a && b, "two machines with a beacon each");
    if (!a || !b)
        exit(1);
    CHECK(uam_machine_link_node(a->m) && !strcmp(uam_link_node_name(uam_machine_link_node(a->m)), "a"),
          "the node is named after its machine");
    if (refusals) {
        log_capture();
        bool ran = uam_world_run(w, UAM_LINK_NEVER);
        const char *log = log_release();
        CHECK(ran && strstr(log, "not sealed"), "a world not sealed does not run: %s", log);
    }
    CHECK(uam_world_seal(w) == UAM_OK, "seal: the links are bound");
    if (refusals) {
        log_capture();
        uam_link_port *late = uam_machine_add_link_port(a->m, "late", "wire", 50000);
        const char *log = log_release();
        CHECK(!late && strstr(log, "sealed"), "a port after sealing is refused: %s", log);
        log_capture();
        CHECK(uam_world_seal(w) == UAM_ERR_SEALED, "sealing twice is refused");
        log_release();
        CHECK(uam_link_hub_set_config(uam_world_link_hub(w), NULL) != UAM_OK,
              "the hub's configuration is fixed once nodes joined");
    }
    CHECK(uam_world_run(w, UAM_LINK_NEVER), "both ran to the end");
    CHECK(uam_world_reason(w, 0) == UAM_STOP_REQUEST && uam_world_reason(w, 1) == UAM_STOP_REQUEST,
          "both stopped themselves");
    *out_a = *a;
    *out_b = *b;
    uam_world_free(w);
}

static void test_links(void)
{
    static beacon a0, b0, a1, b1;
    exchange(&a0, &b0, true);
    CHECK(a0.got == BEACON_FRAMES && b0.got == BEACON_FRAMES, "every frame arrived: %u, %u",
          a0.got, b0.got);
    bool in_order = true;
    for (unsigned i = 0; i < BEACON_FRAMES; i++)
        in_order &= a0.log[i].from == 1 && a0.log[i].seq == i && b0.log[i].from == 0
                    && b0.log[i].seq == i;
    CHECK(in_order, "from the other machine, in the order sent");
    CHECK(b0.log[0].tick >= 1050 && b0.log[0].tick < 1060 && a0.log[0].tick >= 1350
          && a0.log[0].tick < 1360, "one latency after it was sent: ticks %llu, %llu",
          (unsigned long long)b0.log[0].tick, (unsigned long long)a0.log[0].tick);
    exchange(&a1, &b1, false);
    CHECK(!memcmp(a0.log, a1.log, sizeof(a0.log)) && !memcmp(b0.log, b1.log, sizeof(b0.log)),
          "a second world received the same frames at the same ticks");

    /* A machine with no link port takes part: it runs to the bound, as the other does. */
    uam_world *w = uam_world_new();
    beacon *a = beacon_machine(w, "a", 0, 1000);
    uam_machine *lone = uam_machine_new(w, "lone");
    CHECK(a && lone && uam_machine_add_hart(lone, "hart0", &uam_isa_rv32)
          && uam_space_map_ram(uam_machine_space(lone), "ram", 0, 1u << 16) == UAM_OK,
          "a machine without a port");
    static const uint8_t spin[4] = { 0x6F, 0, 0, 0 };   /* j . */
    if (lone)
        uam_machine_set_reset_pc(lone, 0x1000);
    CHECK(uam_world_seal(w) == UAM_OK, "binding skips it");
    memcpy(uam_bus_region(uam_machine_bus(lone), "ram")->host + 0x1000, spin, sizeof(spin));
    CHECK(!uam_world_run(w, 5000000), "both ran to the bound");
    CHECK(uam_machine_world_time(a->m) == 5000000 && uam_machine_world_time(lone) == 5000000
          && uam_machine_icount(lone) > 0, "both at 5 us, the lone machine having run");
    CHECK(a->sent == 4 && a->got == 0, "a's beacon sent to nobody: %u", a->sent);
    uam_world_free(w);
}

/* ---- the world's runner keeping time ---------------------------------------------------- */

/* A probe on a machine of a world: every `period` ticks it notes how far its machine stands
 * ahead of every other in world time (the most seen), and how many times it saw machine 0's
 * time move; it may send a frame on `out` once at tick `send_at`, pass what arrives on `in`
 * on to `out`, stop its machine at `stop_at`, or stop the world at `wstop_at`. */
#define TP_MAX 16

typedef struct tprobe {
    uam_device     dev;
    uam_world     *w;
    uam_machine   *m;
    uam_clock     *clock;
    uam_timer      t;
    unsigned       id;
    uint64_t       period, send_at, stop_at, wstop_at;
    uam_link_port *in, *out;
    bool           forward, fired;
    int64_t        ahead[TP_MAX];      /* the most this machine stood ahead of each, in ps */
    uint64_t       last0;
    unsigned       moves0;
    struct { uint64_t tick; uint32_t flags; } rx[8];
    unsigned       n_rx;
} tprobe;

static char first_fired[TP_MAX + 1];   /* machines' names' first letters, as each fired first */

/* What each machine published (uam_world_published, REDESIGN 22.3), looked at by every
 * probe's tick and after runs: a machine not running publishes its world time, or
 * UAM_LINK_NEVER once stopped, and parked when it waits; the one running published no
 * later than where it stands. */
static unsigned pub_looks, pub_wrong;

static void pub_check(uam_world *w, const uam_machine *running)
{
    for (unsigned j = 0; j < uam_world_nmachines(w); j++) {
        const uam_machine *m = uam_world_machine(w, j);
        bool parked;
        const uint64_t pub = uam_world_published(w, j, &parked);
        const uint64_t t = uam_machine_world_time(m);
        bool ok;
        if (m == running)
            ok = pub <= t && !parked;
        else if (uam_world_reason(w, j) != UAM_STOP_NONE)
            ok = pub == UAM_LINK_NEVER;
        else
            ok = pub == t;
        pub_looks++;
        if (!ok && pub_wrong++ < 5)
            fprintf(stderr, "published: machine %s at %llu published %llu%s (%s)\n",
                    uam_machine_name(m), (unsigned long long)t, (unsigned long long)pub,
                    parked ? " parked" : "", m == running ? "running" : "not running");
    }
}

static void tp_tick(void *ctx)
{
    tprobe *p = ctx;
    uint64_t now = uam_clock_now(p->clock);
#ifndef UAM_TEST_THREADED   /* (other machines run on other threads: their times not read) */
    if (!p->fired) {
        p->fired = true;
        size_t l = strlen(first_fired);
        if (l < TP_MAX)
            first_fired[l] = uam_machine_name(p->m)[0];
    }
    int64_t mine = (int64_t)uam_machine_world_time(p->m);
    for (unsigned j = 0; j < uam_world_nmachines(p->w) && j < TP_MAX; j++) {
        int64_t d = mine - (int64_t)uam_machine_world_time(uam_world_machine(p->w, j));
        if (d > p->ahead[j])
            p->ahead[j] = d;
    }
    pub_check(p->w, p->m);
    uint64_t t0 = uam_machine_world_time(uam_world_machine(p->w, 0));
    if (p->last0 != UINT64_MAX && t0 != p->last0)
        p->moves0++;
    p->last0 = t0;
#endif
    if (p->send_at && now >= p->send_at && p->out) {
        const uint8_t f[2] = { (uint8_t)p->id, 1 };
        uam_link_send(p->out, 0, 0, UAM_LINK_DATA, f, sizeof(f));
        p->send_at = 0;
    }
    if (p->stop_at && now >= p->stop_at) {
        p->stop_at = 0;
        uam_machine_stop(p->m, 0);
    }
    if (p->wstop_at && now >= p->wstop_at) {
        p->wstop_at = 0;
        uam_world_stop(p->w, 7);
    }
    if (p->period)
        uam_clock_arm(p->clock, &p->t, now + p->period);
}

static bool tp_can(void *ctx) { (void)ctx; return true; }

static void tp_rx(void *ctx, const uam_link_msg *msg)
{
    tprobe *p = ctx;
    if (p->n_rx < 8) {
        p->rx[p->n_rx].tick = uam_clock_now(p->clock);
        p->rx[p->n_rx].flags = msg->flags;
    }
    p->n_rx++;
    if (p->forward && p->out)
        uam_link_send(p->out, 0, 0, UAM_LINK_DATA, msg->data, msg->len);
}

static void tp_reset(uam_brick *brick, uam_reset_kind kind)
{
    (void)kind;
    tprobe *p = UAM_CONTAINER_OF(uam_device_of(brick), tprobe, dev);
    uam_clock_arm(p->clock, &p->t, uam_clock_now(p->clock) + (p->period ? p->period : 1));
}

static void tp_destroy(uam_brick *brick)
{
    tprobe *p = UAM_CONTAINER_OF(uam_device_of(brick), tprobe, dev);
    uam_clock_cancel(p->clock, &p->t);
}

static const uam_device_ops tp_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-turn-probe", .flags = UAM_BRICK_STATELESS,
               .reset = tp_reset, .destroy = tp_destroy },
};

/* Machine `name` of w at `hz`: one rv32 hart spinning in place (`wait`: asleep in wfi, so
 * that the machine waits), and a probe checking every `period` ticks. */
static tprobe *tp_machine(uam_world *w, const char *name, uint64_t hz, uint64_t period, bool wait)
{
    uam_machine *m = uam_machine_new(w, name);
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32)
        || uam_space_map_ram(uam_machine_space(m), "ram", 0, 1u << 16) != UAM_OK)
        return NULL;
    static const uint32_t spin[1] = { 0x0000006Fu };                      /* j . */
    static const uint32_t sleep[2] = { 0x10500073u, 0xFFDFF06Fu };        /* wfi; j .-4 */
    memcpy(uam_bus_region(uam_machine_bus(m), "ram")->host + 0x1000, wait ? (const void *)sleep
           : (const void *)spin, wait ? sizeof(sleep) : sizeof(spin));
    tprobe *p = uam_device_new(m, "probe", sizeof(*p), &tp_ops);
    if (!p)
        return NULL;
    p->w = w;
    p->m = m;
    p->clock = uam_machine_clock(m);
    p->period = period;
    p->id = uam_world_nmachines(w) - 1;
    for (unsigned j = 0; j < TP_MAX; j++)
        p->ahead[j] = INT64_MIN;
    p->last0 = UINT64_MAX;
    uam_timer_init(&p->t, tp_tick, p);
    if (uam_clock_set_hz(uam_machine_clock(m), hz) != UAM_OK)
        return NULL;
    uam_machine_set_reset_pc(m, 0x1000);
    return p;
}

static uam_link_port *tp_port(tprobe *p, const char *name, const char *bus, uint64_t latency_ps)
{
    uam_link_port *port = p ? uam_machine_add_link_port(p->m, name, bus, latency_ps) : NULL;
    if (port)
        uam_link_port_set_frontend(port, tp_can, tp_rx, NULL, p);
    return port;
}

/* Grants from the lookahead graph: a and b on bus x (a's port 100 ns, b's 300 ns), b and c
 * on bus y (1 us each), d on no bus. Each machine stays within the latency of every
 * machine it hears from, and reaches it; d hears from nobody and runs to the bound in one
 * turn. */
static void test_grants(void)
{
    uam_world *w = uam_world_new();
    tprobe *a = tp_machine(w, "a", 1000000000u, 10, false);
    tprobe *b = tp_machine(w, "b", 1000000000u, 10, false);
    tprobe *c = tp_machine(w, "c", 1000000000u, 10, false);
    tprobe *d = tp_machine(w, "d", 1000000000u, 10, false);
    CHECK(a && b && c && d, "four machines");
    CHECK(tp_port(a, "x", "x", 100000) && tp_port(b, "x", "x", 300000)
          && tp_port(b, "y", "y", 1000000) && tp_port(c, "y", "y", 1000000), "their ports");
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    CHECK(!uam_world_run(w, 20000000), "all ran to 20 us");
    for (unsigned i = 0; i < 4; i++)
        CHECK(uam_machine_world_time(uam_world_machine(w, i)) == 20000000, "machine %u at 20 us", i);
    CHECK(uam_world_time(w) == 20000000, "and so the world");
    /* The most each stood ahead of a machine it hears from, seen by a probe every 10 ns:
     * within the latency, and within a probe period of it. (How the turns went: the
     * threaded runner's are its own, its results the same.) */
#ifndef UAM_TEST_THREADED
    CHECK(b->ahead[0] <= 100000 && b->ahead[0] >= 90000, "b ahead of a: %lld ps", (long long)b->ahead[0]);
    CHECK(a->ahead[1] <= 300000 && a->ahead[1] >= 290000, "a ahead of b: %lld ps", (long long)a->ahead[1]);
    CHECK(c->ahead[1] <= 1000000 && c->ahead[1] >= 990000, "c ahead of b: %lld ps",
          (long long)c->ahead[1]);
    CHECK(b->ahead[2] <= 1000000, "b ahead of c: %lld ps", (long long)b->ahead[2]);
    CHECK(a->ahead[2] <= 1300000 && c->ahead[0] <= 1100000, "a and c through b: %lld, %lld ps",
          (long long)a->ahead[2], (long long)c->ahead[0]);
    CHECK(d->ahead[0] > 10000000 && d->moves0 == 0,
          "d ran ahead of everyone (%lld ps), in one turn", (long long)d->ahead[0]);
#endif
    pub_check(w, NULL);
    uam_world_free(w);

    /* Ties go to the machine created first, whatever its name. */
    for (int order = 0; order < 2; order++) {
        memset(first_fired, 0, sizeof(first_fired));
        w = uam_world_new();
        tprobe *p = tp_machine(w, order ? "a" : "z", 1000000000u, 10, false);
        tprobe *q = tp_machine(w, order ? "z" : "a", 1000000000u, 10, false);
        CHECK(tp_port(p, "x", "x", 100000) && tp_port(q, "x", "x", 100000), "ports");
        CHECK(uam_world_seal(w) == UAM_OK, "sealed");
        uam_world_run(w, 1000000);
#ifndef UAM_TEST_THREADED
        CHECK(!strcmp(first_fired, order ? "az" : "za"), "the first created ran first: %s",
              first_fired);
#endif
        pub_check(w, NULL);
    uam_world_free(w);
    }
}

/* A machine that stops holds nobody back; under UAM_WORLD_END_FIRST it ends the run. */
static void test_stops(void)
{
    for (int first = 0; first < 2; first++) {
        uam_world *w = uam_world_new();
        tprobe *a = tp_machine(w, "a", 1000000000u, 10, false);
        tprobe *b = tp_machine(w, "b", 1000000000u, 10, false);
        CHECK(tp_port(a, "x", "x", 100000) && tp_port(b, "x", "x", 100000), "ports");
        a->stop_at = 1000;
        CHECK(uam_world_seal(w) == UAM_OK, "sealed");
        if (first)
            uam_world_set_end(w, UAM_WORLD_END_FIRST);
        bool ended = uam_world_run(w, 20000000);
        CHECK(uam_world_reason(w, 0) == UAM_STOP_REQUEST && uam_world_reason(w, 1) == UAM_STOP_NONE,
              "a stopped, b did not");
        if (!first) {
            CHECK(!ended && uam_world_ended_by(w) == -1, "b ran on to the bound");
            CHECK(uam_machine_world_time(b->m) == 20000000, "b at 20 us: %llu",
                  (unsigned long long)uam_machine_world_time(b->m));
        } else {
            CHECK(ended && uam_world_ended_by(w) == 0, "the first stop ended the run");
            CHECK(uam_machine_world_time(b->m) <= 1100000 + 10000
#ifdef UAM_TEST_THREADED
                  || uam_world_ahead(w, 1)   /* where host timing left it, marked */
#endif
                  , "b stands where its turn left it: %llu",
                  (unsigned long long)uam_machine_world_time(b->m));
            CHECK(!uam_world_run(w, 20000000) && uam_world_ended_by(w) == -1
                  && uam_machine_world_time(b->m) == 20000000,
                  "run again, a stays stopped and b runs on to the bound");
        }
        pub_check(w, NULL);
    uam_world_free(w);
    }

    /* The first stop in world time ends the run, not the first in turn order: a runs first
     * (created first) to its grant, 1 us ahead of b, and stops at 800 ns; b, behind it, runs
     * up to there and stops at 500 ns, first. With b's stop after a's, a's is the first and
     * b stands at a's stop. */
    for (int later = 0; later < 2; later++) {
        uam_world *w = uam_world_new();
        tprobe *a = tp_machine(w, "a", 1000000000u, 10, false);
        tprobe *b = tp_machine(w, "b", 1000000000u, 10, false);
        CHECK(tp_port(a, "x", "x", 1000000) && tp_port(b, "x", "x", 1000000), "ports");
        a->stop_at = 800;
        b->stop_at = later ? 900 : 500;
        CHECK(uam_world_seal(w) == UAM_OK, "sealed");
        uam_world_set_end(w, UAM_WORLD_END_FIRST);
        CHECK(uam_world_run(w, 20000000), "the run ended");
        if (!later) {
            CHECK(uam_world_ended_by(w) == 1 && uam_world_reason(w, 1) == UAM_STOP_REQUEST
                  && uam_machine_world_time(b->m) >= 500000 && uam_machine_world_time(b->m) <= 510000,
                  "b's stop at 500 ns, before a's in world time, is the first: ended by %d, b "
                  "at %llu", uam_world_ended_by(w), (unsigned long long)uam_machine_world_time(b->m));
#ifndef UAM_TEST_THREADED
            CHECK(uam_world_reason(w, 0) == UAM_STOP_REQUEST
                  && uam_machine_world_time(a->m) >= 800000 && uam_machine_world_time(a->m) <= 810000,
                  "a stopped too, at its 800 ns: %llu", (unsigned long long)uam_machine_world_time(a->m));
#else       /* a ran on beside b as host timing had it (REDESIGN 22.6, decision 5): stopped
             * at its 800 ns, or not stopped at or past b's stop, ahead if past it */
            const uint64_t ta = uam_machine_world_time(a->m), tb = uam_machine_world_time(b->m);
            CHECK(uam_world_reason(w, 0) == UAM_STOP_REQUEST ? ta >= 800000 && ta <= 810000
                                                             : ta >= tb && uam_world_ahead(w, 0) == (ta > tb),
                  "a stopped at its 800 ns, or stands at or ahead of b's stop: %llu", (unsigned long long)ta);
#endif
        } else {
#ifndef UAM_TEST_THREADED
            CHECK(uam_world_ended_by(w) == 0 && uam_world_reason(w, 1) == UAM_STOP_NONE
                  && uam_machine_world_time(b->m) == uam_machine_world_time(a->m),
                  "a's stop is the first; b ran up to it and stands there: ended by %d, b at %llu",
                  uam_world_ended_by(w), (unsigned long long)uam_machine_world_time(b->m));
#else       /* b ran up to a's stop, or past it as host timing had it (stopped at its 900 ns or
             * not), standing ahead */
            const uint64_t ta = uam_machine_world_time(a->m), tb = uam_machine_world_time(b->m);
            CHECK(uam_world_ended_by(w) == 0
                  && (tb == ta ? uam_world_reason(w, 1) == UAM_STOP_NONE && !uam_world_ahead(w, 1)
                               : tb > ta && uam_world_ahead(w, 1)),
                  "a's stop is the first; b stands at it or ahead of it: ended by %d, b at %llu",
                  uam_world_ended_by(w), (unsigned long long)tb);
#endif
        }
        pub_check(w, NULL);
    uam_world_free(w);
    }

    /* The world stopped from a device in a turn, and between runs. */
    uam_world *w = uam_world_new();
    tprobe *a = tp_machine(w, "a", 1000000000u, 10, false);
    tprobe *b = tp_machine(w, "b", 500000000u, 10, false);
    CHECK(tp_port(a, "x", "x", 100000) && tp_port(b, "x", "x", 100000), "ports");
    b->wstop_at = 250;                                     /* 500 ns at 500 MHz */
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    int64_t status = 0;
    CHECK(uam_world_run(w, 20000000) && uam_world_stopped(w, &status) && status == 7,
          "uam_world_stop ended the run, its status given: %lld", (long long)status);
    CHECK(uam_world_reason(w, 1) == UAM_STOP_NONE && !uam_machine_stop_pending(b->m),
          "b does not count as stopped, and no stop stands on it");
    uint64_t tb = uam_machine_world_time(b->m);
    CHECK(tb >= 500000 && tb <= 520000, "b stopped within its turn, at %llu ps",
          (unsigned long long)tb);
    uam_world_stop(w, 3);
    CHECK(uam_world_run(w, 20000000) && uam_world_stopped(w, &status) && status == 3
          && uam_machine_world_time(b->m) == tb, "stopped between runs: the next returns at once");
    CHECK(!uam_world_run(w, 20000000) && !uam_world_stopped(w, NULL)
          && uam_world_time(w) == 20000000, "and the one after runs to the bound");
    CHECK(uam_machine_world_time(b->m) == 20000000 && uam_clock_now(b->clock) == 10000,
          "b at 500 MHz: 20 us is tick 10000");
    pub_check(w, NULL);
    uam_world_free(w);
}

/* A waiting machine holds back what hears from it by when a message could wake it: a sends
 * to p (asleep in wfi) at 1 us with 100 ns of latency; p passes it on to c with 50 ns; c,
 * busy, gets it at 1.15 us, not late. */
static void test_waiting(void)
{
    uam_world *w = uam_world_new();
    tprobe *a = tp_machine(w, "a", 1000000000u, 10, false);
    tprobe *p = tp_machine(w, "p", 1000000000u, 0, true);
    tprobe *c = tp_machine(w, "c", 1000000000u, 10, false);
    CHECK(a && p && c, "three machines");
    a->out = tp_port(a, "x", "x", 100000);
    a->send_at = 1000;
    p->in = tp_port(p, "in", "x", 100000);
    p->out = tp_port(p, "out", "y", 50000);
    p->forward = true;
    CHECK(tp_port(c, "y", "y", 50000) && a->out && p->in && p->out, "ports");
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    CHECK(!uam_world_run(w, 5000000), "a and c ran to 5 us");
    CHECK(p->n_rx == 1 && p->rx[0].tick == 1100 && !(p->rx[0].flags & UAM_LINK_F_LATE),
          "p woke for the frame at tick %llu", (unsigned long long)p->rx[0].tick);
    CHECK(c->n_rx == 1 && c->rx[0].tick == 1150 && !(c->rx[0].flags & UAM_LINK_F_LATE),
          "c got it at tick %llu, %s", (unsigned long long)c->rx[0].tick,
          c->rx[0].flags & UAM_LINK_F_LATE ? "late" : "in time");
    CHECK(uam_machine_icount(p->m) < 10 && uam_world_reason(w, 1) == UAM_STOP_NONE,
          "p waited (%llu instructions), and did not stop",
          (unsigned long long)uam_machine_icount(p->m));
    pub_check(w, NULL);
    uam_world_free(w);
}

/* Sixteen machines on one bus at two rates, under a bound: the same twice. */
static uint64_t sixteen_once(void)
{
    uam_world *w = uam_world_new();
    tprobe *p[16];
    for (unsigned i = 0; i < 16; i++) {
        char name[8];
        snprintf(name, sizeof(name), "m%u", i);
        p[i] = tp_machine(w, name, i & 1 ? 500000000u : 1000000000u, 37 + i, false);
        if (!p[i] || !(p[i]->out = tp_port(p[i], "x", "x", 20000 + 1000 * i)))
            return 0;
        p[i]->send_at = 100 + 50 * i;
    }
    uint64_t h = 1469598103934665603u;
    if (uam_world_seal(w) == UAM_OK && !uam_world_run(w, 200000000)) {
        for (unsigned i = 0; i < 16; i++) {
            h = (h ^ uam_machine_icount(p[i]->m)) * 1099511628211u;
            h = (h ^ p[i]->n_rx) * 1099511628211u;
            for (unsigned k = 0; k < p[i]->n_rx && k < 8; k++)
                h = (h ^ p[i]->rx[k].tick ^ (uint64_t)p[i]->rx[k].flags << 60) * 1099511628211u;
            if (uam_machine_world_time(p[i]->m) != 200000000)
                h = 0;
        }
    } else {
        h = 0;
    }
    uam_world_free(w);
    return h;
}

static void test_sixteen(void)
{
    uint64_t h1 = sixteen_once(), h2 = sixteen_once();
    CHECK(h1 && h1 == h2, "sixteen machines to 200 us, twice alike: %016llx %016llx",
          (unsigned long long)h1, (unsigned long long)h2);
}

/* No machine joins a sealed world. */
static void test_new_after_seal(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m = uam_machine_new(w, "a");
    CHECK(m && uam_machine_add_hart(m, "hart0", &uam_isa_rv32), "a machine");
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    log_capture();
    uam_machine *late = uam_machine_new(w, "late");
    const char *log = log_release();
    CHECK(!late && strstr(log, "\"late\"") && strstr(log, "sealed"),
          "a machine after sealing is refused: %s", log);
    CHECK(uam_world_nmachines(w) == 1, "still one machine");
    uam_world_free(w);
}

int main(void)
{
    test_machines();
    test_harts();
    test_defaults();
    test_runner();
    test_backends();
    test_backend_needs();
    test_devices();
    test_free_with_timers();
    test_board();
    test_board_orders();
    test_links();
    test_grants();
    test_stops();
    test_waiting();
    test_sixteen();
    test_new_after_seal();
#ifdef UAM_TEST_THREADED
    CHECK(pub_looks > 10 && !pub_wrong, "published times: %u looks, %u wrong", pub_looks,
          pub_wrong);
#else
    CHECK(pub_looks > 1000 && !pub_wrong, "published times: %u looks, %u wrong", pub_looks,
          pub_wrong);
#endif
    printf("test_world: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
