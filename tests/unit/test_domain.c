/*
 * test_domain.c - Reset domains (uam/machine.h): a domain resets the devices and harts under
 * it, its nested domains' too, in the order placed, with UAM_RESET_DOMAIN, a hart at its
 * own reset pc, and nothing else; a rising edge on its line and a pulse request it, and the
 * request is performed between blocks; requests made together (nested domains, a CPU or a
 * system reset beside them); the reset hooks told the kind and the domain; a request
 * pending through a snapshot; the joins refused at sealing (a brick under two domains, one
 * of another machine, a cycle), and the ones refused at once; a removed device leaves its
 * domain; a system reset unchanged.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/isa/riscv.h"
#include "uam/snapshot.h"
#include "uam/state.h"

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

static const char *log_release(void)
{
    static char buf[8192];
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    size_t n = fread(buf, 1, sizeof(buf) - 1, log_file);
    buf[n] = 0;
    fclose(log_file);
    return buf;
}

/* ---- what happened, in order ----------------------------------------------------------- */

static char events[2048];

static void note(const char *fmt, const char *a, const char *b)
{
    size_t n = strlen(events);
    snprintf(events + n, sizeof(events) - n, fmt, a, b);
}

static const char *kind_name(uam_reset_kind k)
{
    return k == UAM_RESET_SYSTEM ? "system" : k == UAM_RESET_CPU ? "cpu" : "domain";
}

/* A device that notes each reset with its kind, and has a line to pulse a domain with. */
typedef struct probe {
    uam_device dev;
    uam_signal line;
    uint32_t   reg;
} probe;

static void probe_reset(uam_brick *b, uam_reset_kind kind)
{
    ((probe *)uam_device_of(b))->reg = 0;
    note("%s:%s;", b->name, kind_name(kind));
}

static void probe_save(uam_brick *b, uam_state_writer *w)
{
    uam_state_put_u32(w, ((probe *)uam_device_of(b))->reg);
}

static void probe_restore(uam_brick *b, uam_state_reader *r)
{
    ((probe *)uam_device_of(b))->reg = uam_state_get_u32(r);
}

/* A write pulses its line. */
static uam_status probe_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)off, (void)size, (void)v;
    probe *p = (probe *)d;
    uam_signal_set(&p->line, 1);
    uam_signal_set(&p->line, 0);
    return UAM_OK;
}

static uam_status probe_read(uam_device *d, uint64_t off, unsigned size, uint64_t *v)
{
    (void)off, (void)size;
    *v = ((probe *)d)->reg;
    return UAM_OK;
}

static const uam_device_ops probe_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-probe", .reset = probe_reset,
               .save = probe_save, .restore = probe_restore },
    .read = probe_read, .write = probe_write,
};

static probe *probe_new(uam_machine *m, const char *name)
{
    probe *p = uam_device_new(m, name, sizeof(*p), &probe_ops);
    if (p)
        uam_line_out(&p->dev.brick, "line", &p->line);
    return p;
}

static void hook(uam_machine *m, uam_reset_kind kind, uam_brick *domain, void *ctx)
{
    (void)m, (void)ctx;
    note("hook %s %s;", kind_name(kind), domain ? domain->name : "-");
}

/* ---- the machine ------------------------------------------------------------------------ */

#define RAM   0x80000000u
#define PROBE 0x10000000u   /* + 0x100 * i */
#define HART1_RESET (RAM + 0x200u)

/*
 * Two RV32 harts and four probes: p0 and hart0 under no domain, p1 and hart1 under "d",
 * p2 under "e" (inside d), p3 under none, placed in the order p0 p1 p2 p3; p0's line pulses
 * d, p3's e. Every word of RAM is `j .`. hart1 resets at HART1_RESET.
 */
typedef struct rig {
    uam_machine *m;
    probe       *p[4];
    uam_brick   *d, *e;
} rig;

static rig rig_new(void)
{
    rig r = { 0 };
    r.m = tm_new(&uam_isa_rv32);
    uam_hart *h1 = uam_machine_add_hart(r.m, "hart1", &uam_isa_rv32);
    CHECK(h1, "a second hart");
    CHECK(uam_bus_map_ram(uam_machine_bus(r.m), "ram", RAM, 0x1000) == UAM_OK, "RAM");
    for (uint32_t a = 0; a < 0x1000; a += 4)
        uam_bus_write(uam_machine_bus(r.m), RAM + a, 4, UAM_ACC_LE, 0x0000006f);   /* j . */
    for (unsigned i = 0; i < 4; i++) {
        char name[4] = { 'p', (char)('0' + i), 0 };
        r.p[i] = probe_new(r.m, name);
        CHECK(r.p[i] && uam_space_map_device(uam_machine_space(r.m), &r.p[i]->dev,
                                             PROBE + 0x100 * i, 0x100, NULL) == UAM_OK, "%s", name);
    }
    r.d = uam_reset_domain(r.m, "d", NULL);
    r.e = uam_reset_domain(r.m, "e", r.d);
    CHECK(r.d && r.e, "two domains");
    CHECK(uam_reset_domain_add(r.d, uam_hart_brick(h1)) == UAM_OK
          && uam_reset_domain_add(r.d, &r.p[1]->dev.brick) == UAM_OK
          && uam_reset_domain_add(r.e, &r.p[2]->dev.brick) == UAM_OK, "members recorded");
    CHECK(uam_wire_named(r.m, "p0:line", "d:reset") == UAM_OK
          && uam_wire_named(r.m, "p3:line", "e:reset") == UAM_OK, "the pulsing lines");
    uam_hart_set_reset_pc(h1, HART1_RESET);
    uam_machine_add_reset_hook(r.m, hook, NULL);
    tm_seal_at(r.m, RAM);
    for (unsigned i = 0; i < 4; i++)
        r.p[i]->reg = 0x10 + i;
    events[0] = 0;
    return r;
}

static uam_hart *hart(const rig *r, unsigned i) { return uam_machine_hart(r->m, i); }

/* Move both harts off their reset pcs. */
static void move_harts(const rig *r)
{
    uam_hart_set_pc(hart(r, 0), RAM + 0x40);
    uam_hart_set_pc(hart(r, 1), RAM + 0x80);
}

static void test_members(void)
{
    rig r = rig_new();
    CHECK(uam_brick_is_reset_domain(r.d) && !uam_brick_is_reset_domain(&r.p[0]->dev.brick),
          "a domain is one");
    CHECK(!strcmp(uam_brick_type_name(r.d), "reset-domain") && uam_brick_kind(r.d) == UAM_KIND_MACHINE,
          "kind machine, type reset-domain");
    CHECK(uam_machine_find(r.m, "d") == r.d && uam_line_of(r.d, "reset"), "found by name, its line");
    CHECK(uam_reset_domain_member(r.d, 0) == uam_hart_brick(hart(&r, 1))
          && uam_reset_domain_member(r.d, 1) == &r.p[1]->dev.brick
          && uam_reset_domain_member(r.d, 2) == r.e && !uam_reset_domain_member(r.d, 3),
          "d's members in the order placed");
    CHECK(uam_reset_domain_of(r.e) == r.d && !uam_reset_domain_of(r.d)
          && !uam_reset_domain_of(&r.p[0]->dev.brick), "what each is under");
    tm_free(r.m);
}

static void test_perform(void)
{
    rig r = rig_new();
    move_harts(&r);
    CHECK(uam_machine_perform_reset(r.m, UAM_RESET_DOMAIN, r.d) == UAM_OK, "perform d");
    CHECK(!strcmp(events, "hook domain d;p1:domain;p2:domain;"), "d's devices, nested too: %s", events);
    CHECK(r.p[0]->reg == 0x10 && r.p[1]->reg == 0 && r.p[2]->reg == 0 && r.p[3]->reg == 0x13,
          "the others keep their state");
    CHECK(uam_hart_pc(hart(&r, 1)) == HART1_RESET && uam_hart_pc(hart(&r, 0)) == RAM + 0x40,
          "hart1 at its reset pc, hart0 untouched (0x%llx)", (unsigned long long)uam_hart_pc(hart(&r, 1)));
    events[0] = 0;
    move_harts(&r);
    CHECK(uam_machine_perform_reset(r.m, UAM_RESET_DOMAIN, r.e) == UAM_OK, "perform e");
    CHECK(!strcmp(events, "hook domain e;p2:domain;") && uam_hart_pc(hart(&r, 1)) == RAM + 0x80,
          "e: p2 alone: %s", events);
    log_capture();
    uam_status st = uam_machine_perform_reset(r.m, UAM_RESET_DOMAIN, &r.p[0]->dev.brick);
    const char *log = log_release();
    CHECK(st == UAM_ERR_INVALID && strstr(log, "p0 is not one"), "a device is no domain: %s", log);
    tm_free(r.m);
}

static void test_requests(void)
{
    /* A guest write pulses d through p0's line: performed between blocks. */
    rig r = rig_new();
    move_harts(&r);
    CHECK(uam_bus_write(uam_machine_bus(r.m), PROBE, 4, UAM_ACC_LE, 1) == UAM_OK, "write p0");
    CHECK(!strcmp(events, ""), "nothing yet, inside the access: %s", events);
    uam_machine_run(r.m, 1);
    CHECK(!strcmp(events, "hook domain d;p1:domain;p2:domain;")
          && uam_hart_pc(hart(&r, 1)) == HART1_RESET, "performed at the next block: %s", events);

    /* Both domains requested: d alone, which holds e. */
    events[0] = 0;
    uam_reset_domain_pulse(r.e);
    uam_reset_domain_pulse(r.d);
    uam_machine_run(r.m, 1);
    CHECK(!strcmp(events, "hook domain d;p1:domain;p2:domain;"), "e inside d: once: %s", events);

    /* A CPU reset beside a domain: the CPU reset, then the domain. */
    events[0] = 0;
    uam_reset_domain_pulse(r.e);
    uam_run_request_reset(uam_machine_run_state(r.m), UAM_RESET_CPU);
    uam_machine_run(r.m, 1);
    CHECK(!strcmp(events, "hook cpu -;hook domain e;p2:domain;"), "cpu and e: %s", events);
    events[0] = 0;
    uam_run_request_reset(uam_machine_run_state(r.m), UAM_RESET_CPU);
    uam_reset_domain_pulse(r.e);
    uam_machine_run(r.m, 1);
    CHECK(!strcmp(events, "hook cpu -;hook domain e;p2:domain;"), "e and cpu: %s", events);

    /* A system reset beside a domain: the system reset alone. */
    events[0] = 0;
    uam_reset_domain_pulse(r.d);
    uam_run_request_reset(uam_machine_run_state(r.m), UAM_RESET_SYSTEM);
    uam_machine_run(r.m, 1);
    CHECK(!strcmp(events, "hook system -;p0:system;p1:system;p2:system;p3:system;"),
          "system and d: %s", events);
    events[0] = 0;
    uam_machine_run(r.m, 1);
    CHECK(!strcmp(events, ""), "nothing left pending: %s", events);
    tm_free(r.m);
}

static void test_snapshot(void)
{
    /* A request pending is the domain's state. */
    rig r = rig_new();
    uam_snapshot *idle = NULL, *pending = NULL;
    CHECK(uam_snapshot_take(r.m, &idle) == UAM_OK, "snapshot, nothing requested");
    uam_reset_domain_pulse(r.e);
    CHECK(uam_snapshot_take(r.m, &pending) == UAM_OK, "snapshot, e requested");
    uam_machine_run(r.m, 1);
    CHECK(!strcmp(events, "hook domain e;p2:domain;"), "performed: %s", events);
    events[0] = 0;
    CHECK(uam_snapshot_restore(r.m, pending) == UAM_OK, "restore the request");
    uam_machine_run(r.m, 1);
    CHECK(!strcmp(events, "hook domain e;p2:domain;"), "performed again: %s", events);
    events[0] = 0;
    uam_reset_domain_pulse(r.d);
    CHECK(uam_snapshot_restore(r.m, idle) == UAM_OK, "restore none");
    uam_machine_run(r.m, 1);
    CHECK(!strcmp(events, ""), "the restore took the request away: %s", events);
    uam_snapshot_free(idle);
    uam_snapshot_free(pending);
    tm_free(r.m);
}

static void test_system(void)
{
    /* A system reset reaches every brick in the order placed, whatever its domain. */
    rig r = rig_new();
    CHECK(uam_machine_reset(r.m, RAM) == UAM_OK, "system reset");
    CHECK(!strcmp(events, "p0:system;p1:system;p2:system;p3:system;"), "every probe: %s", events);
    CHECK(uam_hart_pc(hart(&r, 1)) == HART1_RESET, "hart1 at its reset pc");

    /* A removed device leaves its domain. */
    CHECK(uam_machine_remove_device(r.m, &r.p[1]->dev) == UAM_OK, "remove p1");
    CHECK(uam_reset_domain_member(r.d, 0) == uam_hart_brick(hart(&r, 1))
          && uam_reset_domain_member(r.d, 1) == r.e, "d without p1");
    events[0] = 0;
    uam_machine_perform_reset(r.m, UAM_RESET_DOMAIN, r.d);
    CHECK(!strcmp(events, "hook domain d;p2:domain;"), "d resets what is left: %s", events);
    tm_free(r.m);
}

static void test_refusals(void)
{
    /* At once: a member that is no device, hart or domain; a parent that is no domain. */
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_brick *d = uam_reset_domain(m, "d", NULL);
    log_capture();
    uam_status st = uam_reset_domain_add(d, uam_machine_find(m, "bus"));
    uam_brick *bad = uam_reset_domain(m, "x", uam_machine_find(m, "hart0"));
    uam_status st2 = uam_reset_domain_add(uam_machine_find(m, "hart0"), d);
    const char *log = log_release();
    CHECK(st == UAM_ERR_INVALID && strstr(log, "main/bus under reset domain main/d")
          && strstr(log, "not a space"), "a space is refused: %s", log);
    CHECK(!bad && strstr(log, "its parent hart0 is a rv32imac, not a reset domain"), "%s", log);
    CHECK(st2 == UAM_ERR_INVALID && strstr(log, ": main/hart0 is not a reset domain"), "%s", log);
    tm_free(m);

    /* At sealing, each naming both bricks: under two domains, a cycle. */
    m = tm_new(&uam_isa_rv32);
    probe *p = probe_new(m, "p");
    uam_brick *a = uam_reset_domain(m, "a", NULL), *b = uam_reset_domain(m, "b", a);
    uam_brick *c = uam_reset_domain(m, "c", NULL);
    CHECK(uam_reset_domain_add(a, &p->dev.brick) == UAM_OK
          && uam_reset_domain_add(c, &p->dev.brick) == UAM_OK, "p under a and c, recorded");
    CHECK(uam_reset_domain_add(b, a) == UAM_OK, "a under b, recorded");
    log_capture();
    st = uam_world_seal(uam_machine_world(m));
    log = log_release();
    CHECK(st == UAM_ERR_INVALID, "refused");
    CHECK(strstr(log, "fit: main/p (test-probe) and main/c (reset-domain): a brick is under one "
                      "reset domain; it is put under main/a too"), "two domains: %s", log);
    CHECK(strstr(log, "fit: main/a (reset-domain) and main/b (reset-domain): reset domains nest "
                      "in a cycle"), "a cycle: %s", log);
    tm_free(m);

    /* A brick of another machine. */
    uam_world *w = uam_world_new();
    uam_machine *x = uam_machine_new(w, "x"), *y = uam_machine_new(w, "y");
    uam_machine_add_hart(x, "hart0", &uam_isa_rv32);
    uam_machine_add_hart(y, "hart0", &uam_isa_rv32);
    d = uam_reset_domain(x, "d", NULL);
    CHECK(uam_reset_domain_add(d, uam_hart_brick(uam_machine_hart(y, 0))) == UAM_OK, "recorded");
    log_capture();
    st = uam_world_seal(w);
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && strstr(log, "fit: y/hart0 (rv32imac) and x/d (reset-domain): a reset "
                                          "domain holds bricks of its own machine"), "%s", log);
    uam_world_free(w);

    /* After sealing. */
    m = tm_new(&uam_isa_rv32);
    d = uam_reset_domain(m, "d", NULL);
    tm_seal_at(m, RAM);
    log_capture();
    st = uam_reset_domain_add(d, uam_hart_brick(uam_machine_hart(m, 0)));
    uam_brick *late = uam_reset_domain(m, "late", NULL);
    log = log_release();
    CHECK(st == UAM_ERR_SEALED && !late, "refused after sealing: %s", log);
    tm_free(m);
}

int main(void)
{
    test_members();
    test_perform();
    test_requests();
    test_snapshot();
    test_system();
    test_refusals();
    printf("test_domain: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
