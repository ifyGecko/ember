/*
 * test_port.c - Ports (uam/port.h): a brick's named, typed ends; a join recorded and
 * carried out at sealing, after the wires, filling the needing end's reference with the
 * offer's functions and context; the three types ember ships, called through their typed
 * helpers; an optional end left open reads NULL; an offering end of a UAM_PORT_MANY type
 * takes several needs; every refusal (a duplicate or invalid end, declaring after sealing,
 * unlike types, a need joined twice, an offer joined twice, a required end left open, ends
 * of two machines, a join the wrong way round, a join after sealing) with both ends named;
 * listing ends and their peers; a device removed (the references into its offers read
 * NULL; the sanitizer build checks nothing points into it); what the machine offers (its
 * reset brick's "system" and "cpu", its stop brick's "status"); fit's "joined".
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/isa/riscv.h"
#include "uam/port.h"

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
    static char buf[16384];
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    size_t n = fread(buf, 1, sizeof(buf) - 1, log_file);
    buf[n] = 0;
    fclose(log_file);
    return buf;
}

/* The log has a line containing every one of the strings (NULL-terminated). */
static bool has_line(const char *log, const char *const *parts)
{
    for (const char *line = log; line && *line;) {
        const char *end = strchr(line, '\n');
        size_t len = end ? (size_t)(end - line) : strlen(line);
        bool all = true;
        for (const char *const *p = parts; *p && all; p++) {
            const char *hit = strstr(line, *p);
            all = hit && hit + strlen(*p) <= line + len;
        }
        if (all)
            return true;
        line = end ? end + 1 : NULL;
    }
    return false;
}
#define HAS_LINE(log, ...) has_line((log), (const char *const[]){ __VA_ARGS__, NULL })

/* ---- test devices ----------------------------------------------------------------------- */

/* What the offers were called with, in order: "NAME.FN(ARG);". */
static char calls[2048];

static void note(const char *name, const char *fn, uint64_t arg)
{
    size_t n = strlen(calls);
    snprintf(calls + n, sizeof(calls) - n, "%s.%s(%llu);", name, fn, (unsigned long long)arg);
}

/* A server: offers "ack" (irq-ack), "tell" (notify), "count" (value) and "own" (the test's
 * own type). */
typedef struct server {
    uam_device dev;
    uint64_t   count;
    bool       joined_client;  /* its fit op: uam_fit_joined with the brick "c" */
} server;

/* A client: needs "ack", "tell", "count" (optional) and "must" (required, irq-ack). */
typedef struct client {
    uam_device           dev;
    uam_port_irq_ack_ref ack, must;
    uam_port_notify_ref  tell;
    uam_port_value_ref   count;
} client;

/* A type of the test's own, whose name is a shipped type's: types are told apart by
 * address. */
typedef struct own_ops { int (*twice)(void *ctx, int v); } own_ops;
static const uam_port_type own_type = { .name = "notify" };

static uint32_t srv_ack(void *ctx, unsigned arg)
{
    server *s = ctx;
    note(s->dev.brick.name, "ack", arg);
    return 0x40 + arg;
}

static void srv_tell(void *ctx, uint64_t arg)
{
    server *s = ctx;
    note(s->dev.brick.name, "tell", arg);
}

static uint64_t srv_count(void *ctx)
{
    server *s = ctx;
    return ++s->count;
}

static int srv_twice(void *ctx, int v)
{
    (void)ctx;
    return 2 * v;
}

static const uam_port_irq_ack_ops srv_ack_ops = { .ack = srv_ack };
static const uam_port_notify_ops srv_tell_ops = { .notify = srv_tell };
static const uam_port_value_ops srv_count_ops = { .read = srv_count };
static const own_ops srv_own_ops = { .twice = srv_twice };

static void srv_fit(uam_brick *b, uam_fit *f)
{
    server *s = (server *)uam_device_of(b);
    uam_brick *c = NULL;
    for (uam_brick *x = uam_fit_next(f, NULL, UAM_KIND_DEVICE); x; x = uam_fit_next(f, x, UAM_KIND_DEVICE))
        if (!strcmp(x->name, "c"))
            c = x;
    s->joined_client = c && uam_fit_joined(f, b, c);
}

static const uam_device_ops server_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-server", .flags = UAM_BRICK_STATELESS,
               .fit = srv_fit },
};
static const uam_device_ops client_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-client", .flags = UAM_BRICK_STATELESS },
};

static server *server_new(uam_machine *m, const char *name)
{
    server *s = uam_device_new(m, name, sizeof(*s), &server_ops);
    if (s) {
        uam_port_offer_irq_ack(&s->dev.brick, "ack", &srv_ack_ops, s);
        uam_port_offer_notify(&s->dev.brick, "tell", &srv_tell_ops, s);
        uam_port_offer_value(&s->dev.brick, "count", &srv_count_ops, s);
        uam_port_offer(&s->dev.brick, "own", &own_type, &srv_own_ops, s);
    }
    return s;
}

/* A client; with `must`, its required end "must" too. */
static client *client_new(uam_machine *m, const char *name, bool must)
{
    client *c = uam_device_new(m, name, sizeof(*c), &client_ops);
    if (c) {
        uam_port_need_irq_ack(&c->dev.brick, "ack", &c->ack, 0);
        uam_port_need_notify(&c->dev.brick, "tell", &c->tell, 0);
        uam_port_need_value(&c->dev.brick, "count", &c->count, 0);
        if (must)
            uam_port_need_irq_ack(&c->dev.brick, "must", &c->must, UAM_PORT_REQUIRED);
    }
    return c;
}

static uam_port *end(void *dev, const char *name)
{
    return uam_port_of(&((uam_device *)dev)->brick, name);
}

static uam_machine *machine(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    if (m)
        uam_space_map_ram(uam_machine_space(m), "ram", 0x80000000u, 0x1000);
    return m;
}

/* ---- declaring and listing ---------------------------------------------------------------- */

static void test_declare(void)
{
    uam_machine *m = machine();
    server *s = server_new(m, "s");
    client *c = client_new(m, "c", true);
    CHECK(s && c, "devices placed");
    const uam_brick *sb = &s->dev.brick, *cb = &c->dev.brick;
    CHECK(uam_brick_nports(sb) == 4 && uam_brick_nports(cb) == 4, "4 ends each (%u, %u)",
          uam_brick_nports(sb), uam_brick_nports(cb));
    uam_port *p = uam_brick_port_at(sb, 1);
    char path[64];
    CHECK(p && !strcmp(uam_port_name(p), "tell") && uam_port_is_offer(p)
          && uam_port_type_of(p) == &uam_port_notify && uam_port_brick(p) == sb
          && !strcmp(uam_port_path(p, path, sizeof(path)), "s:tell"),
          "s's second end is the notify offer s:tell");
    CHECK(!uam_brick_port_at(sb, 4), "nothing beyond the last end");
    p = uam_port_of(&c->dev.brick, "must");
    CHECK(p && !uam_port_is_offer(p) && uam_port_required(p) && uam_port_npeers(p) == 0
          && uam_port_type_of(p) == &uam_port_irq_ack, "c:must is a required irq-ack need");
    CHECK(!uam_port_required(uam_port_of(&c->dev.brick, "ack")), "c:ack is optional");
    CHECK(!strcmp(uam_port_irq_ack.name, "irq-ack") && !strcmp(uam_port_notify.name, "notify")
          && !strcmp(uam_port_value.name, "value") && !(uam_port_irq_ack.flags & UAM_PORT_MANY)
          && uam_port_notify.flags & UAM_PORT_MANY && uam_port_value.flags & UAM_PORT_MANY,
          "the shipped types: names, and which take several needs");
    CHECK(uam_brick_nlines(sb) == 0, "ports are not lines");

    log_capture();
    uam_port_offer_notify(&s->dev.brick, "tell", &srv_tell_ops, s);
    uam_port_offer_notify(&s->dev.brick, "Bad:name", &srv_tell_ops, s);
    uam_port_offer(&s->dev.brick, "typeless", NULL, &srv_tell_ops, s);
    uam_port *none = uam_port_of(&s->dev.brick, "nine");
    const char *log = log_release();
    CHECK(uam_brick_nports(sb) == 4, "a duplicate, an invalid name and no type are refused");
    CHECK(HAS_LINE(log, "\"tell\"", "main/s", "it has a port of that name"), "duplicate:\n%s", log);
    CHECK(HAS_LINE(log, "\"Bad:name\"", "main/s"), "invalid name:\n%s", log);
    CHECK(HAS_LINE(log, "\"typeless\"", "main/s", "no type"), "no type:\n%s", log);
    CHECK(!none && HAS_LINE(log, "main/s has no port \"nine\""), "an unknown end: NULL, logged:\n%s",
          log);

    /* A port and a line may share a name: two namespaces. */
    uam_signal sig;
    uam_signal_init(&sig);
    uam_line_out(&s->dev.brick, "tell", &sig);
    CHECK(uam_brick_nlines(sb) == 1 && uam_line_of(&s->dev.brick, "tell"), "a line \"tell\" beside the port");

    /* A register view, placed in no machine, declares nothing, and its reference reads NULL. */
    uam_device view;
    uam_device_init(&view, &client_ops, "view");
    uam_port_notify_ref r = { { &srv_tell_ops, s } };
    uam_port_need_notify(&view.brick, "tell", &r, 0);
    CHECK(uam_brick_nports(&view.brick) == 0 && !view.brick.ports && !uam_port_joined(&r.ref),
          "a view declares nothing");

    uam_port_join(end(c, "must"), end(s, "ack"));
    tm_sealed(m);
    log_capture();
    uam_port_offer_notify(&s->dev.brick, "late", &srv_tell_ops, s);
    log = log_release();
    CHECK(uam_brick_nports(sb) == 4 && HAS_LINE(log, "\"late\"", "main/s", "sealed"),
          "declaring after sealing is refused:\n%s", log);
    tm_free(m);
}

/* ---- joins carried out ------------------------------------------------------------------- */

static void test_join(void)
{
    uam_machine *m = machine();
    server *s = server_new(m, "s");
    client *c = client_new(m, "c", false), *d = client_new(m, "d", false);
    CHECK(uam_port_join(end(c, "ack"), end(s, "ack")) == UAM_OK
          && uam_port_join_named(m, "c:tell", "s:tell") == UAM_OK
          && uam_port_join_named(m, "d:tell", "main/s:tell") == UAM_OK
          && uam_port_join_named(m, "c:count", "s:count") == UAM_OK, "joins recorded");
    CHECK(!uam_port_joined(&c->ack.ref), "not filled before sealing");
    CHECK(uam_port_npeers(end(s, "tell")) == 2 && uam_port_peer(end(s, "tell"), 0) == end(c, "tell")
          && uam_port_peer(end(s, "tell"), 1) == end(d, "tell") && !uam_port_peer(end(s, "tell"), 2),
          "s:tell lists c:tell then d:tell, before sealing too");
    CHECK(uam_port_npeers(end(c, "ack")) == 1 && uam_port_peer(end(c, "ack"), 0) == end(s, "ack"),
          "c:ack lists s:ack");

    log_capture();
    CHECK(uam_port_join_named(m, "c:nothing", "s:ack") == UAM_ERR_INVALID
          && uam_port_join_named(m, "c", "s:ack") == UAM_ERR_INVALID
          && uam_port_join_named(m, "x:ack", "s:ack") == UAM_ERR_INVALID
          && uam_port_join(NULL, end(s, "ack")) == UAM_ERR_INVALID, "bad paths refused");
    const char *log = log_release();
    CHECK(HAS_LINE(log, "main/c has no port \"nothing\"") && HAS_LINE(log, "\"c\" is not a port's path")
          && HAS_LINE(log, "no brick \"x\""), "and logged:\n%s", log);

    tm_sealed(m);
    CHECK(c->ack.ref.ops == &srv_ack_ops && c->ack.ref.ctx == s, "c:ack holds s's functions");
    CHECK(c->tell.ref.ops == &srv_tell_ops && d->tell.ref.ops == &srv_tell_ops,
          "a notify offer serves two needs");
    CHECK(!uam_port_joined(&d->ack.ref) && !uam_port_joined(&d->count.ref),
          "an optional end left open reads NULL");
    calls[0] = 0;
    CHECK(uam_port_call_ack(&c->ack, 3) == 0x43, "ack(3) answers 0x43");
    uam_port_call_notify(&c->tell, 7);
    uam_port_call_notify(&d->tell, UINT64_MAX);
    CHECK(!strcmp(calls, "s.ack(3);s.tell(7);s.tell(18446744073709551615);"), "calls: %s", calls);
    CHECK(uam_port_call_read(&c->count) == 1 && uam_port_call_read(&c->count) == 2, "value reads");
    CHECK(s->joined_client, "a port joins s and c for fit");

    log_capture();
    CHECK(uam_port_join_named(m, "d:ack", "s:ack") == UAM_ERR_SEALED, "a join after sealing is refused");
    log = log_release();
    CHECK(HAS_LINE(log, "joining port main/d:ack to main/s:ack", "sealed"), "and logged:\n%s", log);
    CHECK(!uam_port_joined(&d->ack.ref), "and does nothing");
    tm_free(m);
}

static void no_sink(void *ctx, unsigned input, int level) { (void)ctx, (void)input, (void)level; }

/* A join is carried out after the wires, whatever order they were recorded in. */
static void test_order(void)
{
    uam_machine *m = machine();
    server *s = server_new(m, "s");
    client *c = client_new(m, "c", false);
    uam_port_join_named(m, "c:ack", "s:ack");
    uam_signal sig;
    uam_signal_init(&sig);
    uam_line_out(&s->dev.brick, "irq", &sig);
    uam_brick *rx = tm_receiver(m, "rx", no_sink, NULL, 1);
    uam_wire_named(m, "s:irq", "rx:in0");
    const uam_machine *mm = m;
    uint32_t line_k = 0, port_k = 0;
    for (uint32_t k = 0; k < mm->n_joins; k++) {
        if (mm->joins[k].kind == UAM_JOIN_LINE)
            line_k = k;
        if (mm->joins[k].kind == UAM_JOIN_PORT)
            port_k = k;
    }
    CHECK(rx && port_k < line_k && UAM_JOIN_PORT > UAM_JOIN_LINE,
          "the port was recorded first and is carried out after the wire (its kind's place)");
    tm_sealed(m);
    CHECK(uam_port_joined(&c->ack.ref), "joined");
    tm_free(m);
}

/* ---- refusals -------------------------------------------------------------------------- */

/* Seal a world whose joins are refused: the refusal line names both ends. */
static void refused(uam_machine *m, const char *what, const char *a, const char *b,
                    const char *reason)
{
    log_capture();
    uam_status st = uam_world_seal(uam_machine_world(m));
    const char *log = log_release();
    CHECK(st != UAM_OK, "%s: sealing refused", what);
    CHECK(HAS_LINE(log, "fit: ", a, b, reason), "%s: the refusal names %s and %s (%s):\n%s",
          what, a, b, reason, log);
    tm_free(m);
}

static void test_refusals(void)
{
    uam_machine *m = machine();
    server *s = server_new(m, "s");
    client *c = client_new(m, "c", false);
    uam_port_join_named(m, "c:ack", "s:tell");
    refused(m, "unlike types", "main/c:ack and main/s:tell", "",
            "the ends are of unlike types (irq-ack and notify)");

    m = machine();
    s = server_new(m, "s");
    c = client_new(m, "c", false);
    uam_port_join_named(m, "c:tell", "s:own");
    refused(m, "one name, two types", "main/c:tell and main/s:own", "",
            "the ends are of unlike types (notify and notify)");

    m = machine();
    s = server_new(m, "s");
    server *t = server_new(m, "t");
    c = client_new(m, "c", false);
    uam_port_join_named(m, "c:tell", "s:tell");
    uam_port_join_named(m, "c:tell", "t:tell");
    refused(m, "need twice", "main/c:tell and main/t:tell", "",
            "the needing end is joined twice (also to main/s:tell)");

    m = machine();
    s = server_new(m, "s");
    c = client_new(m, "c", false);
    client *d = client_new(m, "d", false);
    uam_port_join_named(m, "c:ack", "s:ack");
    uam_port_join_named(m, "d:ack", "s:ack");
    refused(m, "offer twice", "main/d:ack and main/s:ack", "",
            "the offering end is joined twice (also from main/c:ack); its type, irq-ack, takes one need");

    m = machine();
    s = server_new(m, "s");
    c = client_new(m, "c", true);
    refused(m, "required open", "main/c:must", "", "a required irq-ack port is left open");

    m = machine();
    s = server_new(m, "s");
    c = client_new(m, "c", false);
    uam_port_join_named(m, "s:ack", "c:ack");
    refused(m, "swapped", "main/s:ack and main/c:ack", "", "these ends are the other way round");

    m = machine();
    s = server_new(m, "s");
    t = server_new(m, "t");
    uam_port_join_named(m, "s:ack", "t:ack");
    refused(m, "two offers", "main/s:ack and main/t:ack", "", "the first offers");

    m = machine();
    c = client_new(m, "c", false);
    d = client_new(m, "d", false);
    uam_port_join_named(m, "c:ack", "d:ack");
    refused(m, "two needs", "main/c:ack and main/d:ack", "", "the second needs");

    m = machine();
    uam_machine *m2 = uam_machine_new(uam_machine_world(m), "other");
    uam_machine_add_hart(m2, "hart0", &uam_isa_rv32);
    c = client_new(m, "c", false);
    s = server_new(m2, "s");
    uam_port_join_named(m, "c:ack", "other/s:ack");
    refused(m, "two machines", "main/c:ack and other/s:ack", "", "a port joins two ends of one machine");
    (void)s, (void)t, (void)c, (void)d;
}

/* ---- removal ------------------------------------------------------------------------------ */

/* A server removed: the references joined to its offers read NULL and its joins go; a
 * client removed: its joins go from the server's peers. The sanitizer build checks that
 * nothing points into a freed device. */
static void test_remove(void)
{
    uam_machine *m = machine();
    server *s = server_new(m, "s"), *t = server_new(m, "t");
    client *c = client_new(m, "c", false), *d = client_new(m, "d", false);
    uam_port_join_named(m, "c:ack", "s:ack");
    uam_port_join_named(m, "c:tell", "t:tell");
    uam_port_join_named(m, "d:tell", "t:tell");
    uam_port_join_named(m, "d:count", "s:count");
    tm_sealed(m);
    CHECK(uam_port_joined(&c->ack.ref) && uam_port_joined(&d->count.ref), "joined");
    CHECK(uam_machine_remove_device(m, &s->dev) == UAM_OK, "remove s");
    CHECK(!uam_port_joined(&c->ack.ref) && !uam_port_joined(&d->count.ref),
          "the references into s read NULL");
    CHECK(c->tell.ref.ops == &srv_tell_ops && c->tell.ref.ctx == t, "the others stay");
    CHECK(uam_machine_remove_device(m, &c->dev) == UAM_OK, "remove c");
    uam_port *tell = end(t, "tell");
    CHECK(uam_port_npeers(tell) == 1 && uam_port_peer(tell, 0) == end(d, "tell"),
          "t:tell is joined to d:tell alone");
    calls[0] = 0;
    uam_port_call_notify(&d->tell, 1);
    CHECK(!strcmp(calls, "t.tell(1);"), "d still calls t (%s)", calls);
    tm_free(m);

    /* Before sealing: joins of a removed device, either end, go unrecorded. */
    m = machine();
    s = server_new(m, "s");
    c = client_new(m, "c", false);
    d = client_new(m, "d", false);
    uam_port_join_named(m, "c:ack", "s:ack");
    uam_port_join_named(m, "d:tell", "s:tell");
    CHECK(uam_machine_remove_device(m, &s->dev) == UAM_OK, "remove s before sealing");
    CHECK(uam_port_npeers(end(c, "ack")) == 0 && uam_port_npeers(end(d, "tell")) == 0,
          "its joins are gone");
    tm_sealed(m);
    CHECK(!uam_port_joined(&c->ack.ref) && !uam_port_joined(&d->tell.ref), "nothing joined");
    tm_free(m);
}

/* ---- what the machine offers ---------------------------------------------------------- */

static void test_machine_offers(void)
{
    uam_machine *m = machine();
    client *c = client_new(m, "c", false), *d = client_new(m, "d", false);
    uam_brick *r = uam_machine_resets(m), *st = uam_machine_stops(m);
    CHECK(r && st && st == uam_machine_stops(m) && uam_machine_find(m, "stop") == st
          && st->type->kind == UAM_KIND_MACHINE && !strcmp(st->type->type, "machine-stop"),
          "one stop brick, placed once");
    CHECK(uam_brick_nports(r) == 2 && uam_port_type_of(uam_port_of(r, "system")) == &uam_port_notify
          && uam_port_is_offer(uam_port_of(r, "cpu")) && uam_brick_nlines(r) == 2,
          "the reset brick offers system and cpu beside its lines");
    CHECK(uam_brick_nports(st) == 1 && uam_port_type_of(uam_port_of(st, "status")) == &uam_port_notify,
          "the stop brick offers status");
    CHECK(uam_port_join_named(m, "c:tell", "reset:cpu") == UAM_OK
          && uam_port_join_named(m, "d:tell", "stop:status") == UAM_OK, "joined");
    tm_sealed(m);
    uam_exec *x = uam_hart_exec(uam_machine_hart(m, 0));
    CHECK(!x->reset_request, "no reset asked");
    uam_port_call_notify(&c->tell, 0);
    CHECK(x->reset_request && x->reset_kind == UAM_RESET_CPU, "a cpu reset requested");
    CHECK(!uam_machine_stop_pending(m), "no stop asked");
    uam_port_call_notify(&d->tell, (uint64_t)(int64_t)-3);
    CHECK(uam_machine_stop_pending(m) && uam_machine_stop_status(m) == -3,
          "a stop requested with status -3 (%lld)", (long long)uam_machine_stop_status(m));
    tm_free(m);

    m = machine();
    CHECK(client_new(m, "stop", false), "a device named stop");
    log_capture();
    uam_brick *none = uam_machine_stops(m);
    const char *log = log_release();
    CHECK(!none && HAS_LINE(log, "\"stop\"", "taken"), "the name taken: NULL, logged:\n%s", log);
    tm_free(m);
}

int main(void)
{
    uam_log_threshold = UAM_LOG_WARN;
    test_declare();
    test_join();
    test_order();
    test_refusals();
    test_remove();
    test_machine_offers();
    printf("test_port: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
