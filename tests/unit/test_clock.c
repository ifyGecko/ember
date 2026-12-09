/*
 * test_clock.c - A clock's rate and the time of an access (uam/clock.h, uam/device.h): the
 * rate a machine's clock has unless its board sets one, set before sealing and refused
 * after it, read by a device in its seal op and by a link node bound at sealing; the
 * conversions to a device's own rate; a hart's clock; a device's sync op called by the
 * address space before a read and a write with the time of the access, and not before a
 * peek nor for a device without one; and a stall inside an access that leaves time, the
 * instruction count and the guest state where they were under the instruction clock.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/dev/clock.h"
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
    buf[n] = '\0';
    fclose(log_file);
    return buf;
}

/* ---- a device that notes what it is asked ---------------------------------------------- */

typedef struct tdev {
    uam_device dev;
    uint64_t   hz;          /* its clock's rate, read in its seal op */
} tdev;

static char     events[512];
static bool     stall_on;

static void note(const char *fmt, unsigned long long v)
{
    size_t n = strlen(events);
    snprintf(events + n, sizeof(events) - n, fmt, v);
}

static uam_status t_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    note("read@%llu ", (unsigned long long)uam_device_now(d));
    if (stall_on)
        uam_device_stall(d, 1000);
    *val = 7;
    return UAM_OK;
}

static uam_status t_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)off; (void)size; (void)val;
    note("write@%llu ", (unsigned long long)uam_device_now(d));
    return UAM_OK;
}

static uam_status t_write_masked(uam_device *d, uint64_t off, unsigned size, uint64_t val,
                                 uint64_t mask)
{
    (void)off; (void)size; (void)val; (void)mask;
    note("masked@%llu ", (unsigned long long)uam_device_now(d));
    return UAM_OK;
}

static uam_status t_peek(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size;
    note("peek%llu ", 0);
    *val = 7;
    return UAM_OK;
}

static void t_sync(uam_device *d, uint64_t time)
{
    (void)d;
    note("sync@%llu ", (unsigned long long)time);
}

static void t_seal(uam_brick *b)
{
    tdev *t = UAM_CONTAINER_OF(uam_device_of(b), tdev, dev);
    t->hz = uam_clock_hz(uam_device_clock(&t->dev));
}

static const uam_device_ops sync_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,sync", .flags = UAM_BRICK_STATELESS,
               .seal = t_seal },
    .impl_min = 4, .impl_max = 4,
    .read = t_read, .write = t_write, .write_masked = t_write_masked, .peek = t_peek,
    .sync = t_sync,
};

static const uam_device_ops plain_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,plain", .flags = UAM_BRICK_STATELESS,
               .seal = t_seal },
    .read = t_read, .write = t_write, .peek = t_peek,
};

/* ---- the rate ---------------------------------------------------------------------------- */

static void test_rate(void)
{
    /* A board that sets no rate: 100 M, and a device reads it. */
    uam_machine *m = tm_new(&uam_isa_rv32);
    tdev *d = uam_device_new(m, "dev", sizeof(*d), &plain_ops);
    CHECK(uam_clock_hz(uam_machine_clock(m)) == UINT64_C(100000000), "100 M by default");
    tm_sealed(m);
    CHECK(d && d->hz == UINT64_C(100000000), "a device reads the default rate: %llu",
          d ? (unsigned long long)d->hz : 0ull);
    CHECK(uam_hart_clock(uam_machine_hart(m, 0)) == uam_machine_clock(m),
          "a hart counts on its machine's clock");
    tm_free(m);

    /* A board that sets one: the device and the link node read it. */
    m = tm_new(&uam_isa_rv32);
    uam_clock *c = uam_machine_clock(m);
    log_capture();
    uam_status st = uam_clock_set_hz(c, 0);
    const char *log = log_release();
    CHECK(st == UAM_ERR_INVALID && strstr(log, "rate"), "a rate of 0 is refused: %s", log);
    CHECK(uam_clock_set_hz(c, UINT64_C(1000000000)) == UAM_OK, "set the rate");
    d = uam_device_new(m, "dev", sizeof(*d), &plain_ops);
    uam_link_port *p = uam_machine_add_link_port(m, "p0", "wire", 0);
    CHECK(p != NULL, "a link port");
    tm_sealed(m);
    CHECK(d && d->hz == UINT64_C(1000000000), "a device reads its clock's rate");
    CHECK(uam_link_node_to_ticks(uam_machine_link_node(m), UINT64_C(1000000)) == 1000,
          "the link node is bound at the clock's rate (1 us is 1000 ticks): %llu",
          (unsigned long long)uam_link_node_to_ticks(uam_machine_link_node(m),
                                                     UINT64_C(1000000)));
    /* Conversions through the clock. */
    CHECK(uam_clock_cycles(c, UINT64_C(1000000000), 1193182) == 1193182, "a second of cycles");
    CHECK(uam_clock_cycles(c, 999, 1000000) == 0, "cycles round down");
    CHECK(uam_clock_ticks(c, 1, 3) == 333333334, "ticks round up");
    CHECK(uam_clock_ticks(c, UINT64_MAX, 1) == UINT64_MAX, "ticks saturate");
    /* After sealing: refused, the line naming the clock, the rate kept. */
    log_capture();
    st = uam_clock_set_hz(c, 5);
    log = log_release();
    CHECK(st == UAM_ERR_SEALED && strstr(log, "main/clock") && strstr(log, "sealed"),
          "the rate is refused after sealing: %s", log);
    CHECK(uam_clock_hz(c) == UINT64_C(1000000000), "and kept");
    tm_free(m);
}

/* ---- sync -------------------------------------------------------------------------------- */

static void test_sync(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    tdev *s = uam_device_new(m, "s", sizeof(*s), &sync_ops);
    tdev *p = uam_device_new(m, "p", sizeof(*p), &plain_ops);
    uam_space *sp = uam_machine_space(m);
    CHECK(s && p && uam_space_map_device(sp, &s->dev, 0x10000, 0x100, NULL) == UAM_OK
          && uam_space_map_device(sp, &p->dev, 0x20000, 0x100, NULL) == UAM_OK, "map");
    tm_sealed(m);
    uam_bus *bus = uam_machine_bus(m);
    uam_machine_cpu(m, 0)->icount += 123;   /* the clock counts hart 0's */
    const uint64_t now = uam_clock_now(uam_machine_clock(m));
    CHECK(uam_device_now(&s->dev) == now, "outside an access, a device's now is its clock's");
    char want[128];
    uint64_t v;

    events[0] = '\0';
    CHECK(uam_bus_read(bus, 0x10000, 4, 0, &v) == UAM_OK && v == 7, "read");
    snprintf(want, sizeof(want), "sync@%llu read@%llu ", (unsigned long long)now,
             (unsigned long long)now);
    CHECK(!strcmp(events, want), "sync with the clock's now, then read: %s", events);

    events[0] = '\0';
    CHECK(uam_bus_write(bus, 0x10004, 4, 0, 1) == UAM_OK, "write");
    snprintf(want, sizeof(want), "sync@%llu write@%llu ", (unsigned long long)now,
             (unsigned long long)now);
    CHECK(!strcmp(events, want), "sync, then write: %s", events);

    events[0] = '\0';
    CHECK(uam_bus_write(bus, 0x10009, 1, 0, 1) == UAM_OK, "a byte write");
    snprintf(want, sizeof(want), "sync@%llu masked@%llu ", (unsigned long long)now,
             (unsigned long long)now);
    CHECK(!strcmp(events, want), "one sync, then write_masked: %s", events);

    events[0] = '\0';
    CHECK(uam_bus_read(bus, 0x10000, 4, UAM_ACC_DEBUG, &v) == UAM_OK, "a debugger's read");
    CHECK(!strcmp(events, "peek0 "), "a peek is not synced: %s", events);

    events[0] = '\0';
    CHECK(uam_bus_read(bus, 0x20000, 4, 0, &v) == UAM_OK
          && uam_bus_write(bus, 0x20000, 4, 0, 1) == UAM_OK, "a device without sync");
    snprintf(want, sizeof(want), "read@%llu write@%llu ", (unsigned long long)now,
             (unsigned long long)now);
    CHECK(!strcmp(events, want), "is called as it is: %s", events);
    tm_free(m);
}

/* ---- stall ------------------------------------------------------------------------------- */

typedef struct run_end {
    uint64_t now, icount, digest;
} run_end;

/* A guest that loads from the device in a loop, run for a while. */
static run_end run_loads(bool stall)
{
    static const uint32_t prog[] = {
        0x10000537,   /* lui  a0, 0x10000 */
        0x00052583,   /* lw   a1, 0(a0) */
        0xffdff06f,   /* j    .-4 */
    };
    run_end e = { 0 };
    uam_machine *m = tm_new(&uam_isa_rv32);
    tdev *d = uam_device_new(m, "dev", sizeof(*d), &sync_ops);
    uam_space *sp = uam_machine_space(m);
    CHECK(d && uam_space_map_ram(sp, "ram", 0, 0x10000) == UAM_OK
          && uam_space_map_device(sp, &d->dev, 0x10000000, 0x100, NULL) == UAM_OK, "map");
    memcpy(uam_bus_region(uam_machine_bus(m), "ram")->host + 0x1000, prog, sizeof(prog));
    uam_machine_set_reset_pc(m, 0x1000);
    tm_sealed(m);
    stall_on = stall;
    uam_machine_run(m, 1000);
    stall_on = false;
    e.now = uam_clock_now(uam_machine_clock(m));
    e.icount = uam_hart_icount(uam_machine_hart(m, 0));
    uam_snapshot *snap = NULL;
    CHECK(uam_snapshot_take(m, &snap) == UAM_OK, "a snapshot");
    e.digest = snap ? uam_snapshot_digest(snap) : 0;
    uam_snapshot_free(snap);
    tm_free(m);
    return e;
}

static void test_stall(void)
{
    events[0] = '\0';
    const run_end a = run_loads(false);
    events[0] = '\0';
    const run_end b = run_loads(true);
    CHECK(a.icount == 1000 && b.icount == a.icount, "the instruction count: %llu, %llu",
          (unsigned long long)a.icount, (unsigned long long)b.icount);
    CHECK(b.now == a.now, "the clock: %llu, %llu", (unsigned long long)a.now,
          (unsigned long long)b.now);
    CHECK(a.digest && b.digest == a.digest, "the state digest");
}

int main(void)
{
    test_rate();
    test_sync();
    test_stall();
    printf("test_clock: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
