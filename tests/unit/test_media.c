/*
 * test_media.c - The media base (uam/media.h, REDESIGN 25.6), without a guest. A scripted
 * device with two drives notes every `done` and `changed`: requests that end inside the call
 * and by the timer, at their ticks and in their order, what a read brings and when a write
 * arrives, requests made inside `done`, what is refused at once, what is dropped; a change of
 * medium with requests waiting, by the run and from outside it, over a reset, asked for inside
 * a callback; a device in a slot, whose media change while it is out; what building refuses,
 * each with its line; snapshots with requests in flight, changes to come and media written to,
 * restored over other states, into a fresh machine, partially, refused by a drive of other
 * media; the bytes of a drive at rest. Then the test device (boards/disk.h): its registers,
 * and a script of requests and changes cut by a snapshot at every tick.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/isa/riscv.h"
#include "uam/media.h"
#include "uam/slot.h"
#include "uam/snapshot.h"

#include "../boards/disk.h"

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

/* `expr` is true, and what it logged holds `line`. */
#define REFUSED(expr, line) do {                                           \
        log_capture();                                                     \
        const bool r_ = (expr);                                            \
        const char *l_ = log_release();                                    \
        CHECK(r_ && strstr(l_, line), "%s: %s; wanted \"%s\", logged:\n%s", #expr, \
              r_ ? "refused" : "not refused", line, l_);                   \
    } while (0)

static char events[8192];

static void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void note(const char *fmt, ...)
{
    size_t n = strlen(events);
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(events + n, sizeof(events) - n, fmt, ap);
    va_end(ap);
}

/* The events since the last look are exactly `want`. */
#define SAW(want, ...) do {                                                \
        CHECK(!strcmp(events, want), __VA_ARGS__);                         \
        if (strcmp(events, want))                                          \
            fprintf(stderr, "    saw \"%s\", want \"%s\"\n", events, want); \
        events[0] = 0;                                                     \
    } while (0)

#define SS 512u

/* ---- the scripted device ------------------------------------------------------------------- */

/* Two drives, "a" and "b"; every callback a note: "a7=OK:31@120;" is request 7 of a, ended well
 * at tick 120 with a sector that begins 0x31; "a!blue@130;" a change. */
typedef struct probe {
    uam_device dev;
    uam_media  a, b;
    bool       keeps;                                   /* its detach op cancels nothing */
    void     (*then)(struct probe *p, uint32_t tag);    /* inside a's next `done` */
} probe;

static probe *probe_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), probe, dev); }
static unsigned long long tick(const probe *p)
{
    return (unsigned long long)uam_device_now(&p->dev);
}

static void done(probe *p, char d, uint32_t tag, uam_status st, const uint8_t *data, uint32_t len)
{
    note("%c%u=", d, (unsigned)tag);
    if (st != UAM_OK)
        note("%s", st == UAM_ERR_FAULT ? "FAULT" : uam_status_str(st));
    else if (len)
        note("OK:%x/%u", data[0], (unsigned)(len / SS));
    else
        note("OK");
    note("@%llu;", tick(p));
    CHECK(!data == !len && (st == UAM_OK || !data), "data and no length, or with an error");
}
static void done_a(void *ctx, uint32_t tag, uam_status st, const uint8_t *data, uint32_t len)
{
    probe *p = ctx;
    done(p, 'a', tag, st, data, len);
    void (*then)(probe *, uint32_t) = p->then;
    p->then = NULL;
    if (then)
        then(p, tag);
}
static void done_b(void *ctx, uint32_t tag, uam_status st, const uint8_t *data, uint32_t len)
{
    done(ctx, 'b', tag, st, data, len);
}
static void changed_a(void *ctx, uam_blockdev *now)
{
    const probe *p = ctx;
    CHECK(uam_media_now(&p->a) == now, "what is in, as told");
    note("a!%s@%llu;", now ? now->backend.brick.name : "-", tick(p));
}

static void p_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    uam_media_cancel(&probe_of(b)->a);
    uam_media_cancel(&probe_of(b)->b);
}
static void p_detach(uam_brick *b)
{
    if (!probe_of(b)->keeps)
        p_reset(b, UAM_RESET_SYSTEM);
}
static void p_destroy(uam_brick *b) { p_reset(b, UAM_RESET_SYSTEM); }
static void p_save(uam_brick *b, uam_state_writer *w)
{
    uam_media_save(&probe_of(b)->a, w);
    uam_media_save(&probe_of(b)->b, w);
}
static void p_restore(uam_brick *b, uam_state_reader *r)
{
    uam_media_restore(&probe_of(b)->a, r);
    uam_media_restore(&probe_of(b)->b, r);
}
static const uam_device_ops p_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-probe", .reset = p_reset, .save = p_save,
               .restore = p_restore, .detach = p_detach, .destroy = p_destroy },
};

/* A machine whose hart spins (`j .`). */
static uam_machine *machine(uam_world *w, const char *name)
{
    static const uint8_t spin[4] = { 0x6f, 0, 0, 0 };
    uam_machine *m = uam_machine_new(w, name);
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32)
        || uam_space_map_rom(uam_machine_space(m), "rom", 0x80000000u, 0x1000, spin, 4) != UAM_OK)
        exit(1);
    uam_machine_set_reset_pc(m, 0x80000000u);
    return m;
}

static probe *probe_new(uam_machine *m, const char *name, uint64_t per_request, uint64_t per_sector)
{
    probe *p = uam_device_new(m, name, sizeof(*p), &p_ops);
    if (!p)
        exit(1);
    uam_media_init(&p->a, &p->dev, "a", SS, done_a, changed_a, p);
    uam_media_init(&p->b, &p->dev, "b", SS, done_b, NULL, p);
    uam_media_set_latency(&p->a, per_request, per_sector);
    return p;
}

/* A store in memory, each byte of its sector k: base + k. */
static uam_blockdev *store(uam_world *w, const char *name, uint64_t sectors, uint8_t base)
{
    uam_blockdev *bd = uam_blockdev_create_memory(w, name, sectors, SS);
    uint8_t s[SS];
    if (!bd)
        exit(1);
    for (uint64_t k = 0; k < sectors; k++) {
        memset(s, (int)(base + k), SS);
        CHECK(uam_blockdev_write(bd, k, s, 1) == UAM_OK, "its contents");
    }
    return bd;
}

/* The device "disk" with red (0x10 on, in at power-on), blue (0x40 on) and green (0x70 on) for
 * a, and one medium for b, sealed. */
typedef struct rig {
    uam_world    *w;
    uam_machine  *m;
    probe        *p;
    uam_blockdev *red, *blue, *green, *one;
} rig;

static rig rig_add(uam_world *w, const char *name, uint64_t per_request, uint64_t per_sector)
{
    char n[4][32];
    static const char *const s[4] = { "red", "blue", "green", "one" };
    for (unsigned k = 0; k < 4; k++)   /* (a store's name is the world's) */
        snprintf(n[k], sizeof(n[k]), "%s%s", strcmp(name, "main") ? name : "", s[k]);
    rig r = { .w = w, .m = machine(w, name) };
    r.red = store(w, n[0], 16, 0x10);
    r.blue = store(w, n[1], 12, 0x40);
    r.green = store(w, n[2], 16, 0x70);
    r.one = store(w, n[3], 8, 0xA0);
    r.p = probe_new(r.m, "disk", per_request, per_sector);
    CHECK(uam_media_declare(&r.p->a, r.red, true) == UAM_OK
          && uam_media_declare(&r.p->a, r.blue, false) == UAM_OK
          && uam_media_declare(&r.p->a, r.green, false) == UAM_OK
          && uam_media_declare(&r.p->b, r.one, true) == UAM_OK, "declared");
    return r;
}

static rig rig_new(uint64_t per_request, uint64_t per_sector)
{
    rig r = rig_add(uam_world_new(), "main", per_request, per_sector);
    tm_sealed(r.m);
    events[0] = 0;
    return r;
}

static uint64_t now(const rig *r) { return uam_clock_now(uam_machine_clock(r->m)); }
static void run_to(const rig *r, uint64_t t) { uam_machine_run(r->m, t - now(r)); }

static uint64_t digest(uam_machine *m)
{
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "a snapshot: %s", uam_snapshot_error());
    const uint64_t d = uam_snapshot_digest(s);
    uam_snapshot_free(s);
    return d;
}

static uam_status rd(const rig *r, uint32_t tag, uint64_t lba, uint32_t n)
{
    return uam_media_read(&r->p->a, tag, lba, n);
}
static uam_status wrb(const rig *r, uint32_t tag, uint64_t lba, uint8_t byte)
{
    uint8_t s[SS];
    memset(s, byte, SS);   /* (gone when this returns: the base keeps its copy) */
    const uam_status st = uam_media_write(&r->p->a, tag, lba, s, 1);
    memset(s, 0xEE, SS);
    return st;
}
/* The first byte of a sector as its store has it. */
static unsigned held(uam_blockdev *bd, uint64_t lba)
{
    uint8_t s[SS] = { 0 };
    CHECK(uam_blockdev_read(bd, lba, s, 1) == UAM_OK, "a read of the store");
    return s[0];
}

/* ---- requests ------------------------------------------------------------------------------ */

static rig *g_r;

static void then_two(probe *p, uint32_t tag)
{
    (void)p;
    CHECK(rd(g_r, tag + 1, 2, 1) == UAM_OK && rd(g_r, tag + 2, 3, 1) == UAM_OK, "asked inside done");
}
static void then_cancel(probe *p, uint32_t tag)
{
    (void)tag;
    uam_media_cancel(&p->a);
}

static void test_requests(void)
{
    /* No latency: inside the call. */
    rig r = rig_new(0, 0);
    g_r = &r;
    CHECK(rd(&r, 1, 3, 2) == UAM_OK, "a read");
    SAW("a1=OK:13/2@0;", "ended in the call");
    CHECK(wrb(&r, 2, 4, 0xCC) == UAM_OK && held(r.red, 4) == 0xCC, "a write");
    SAW("a2=OK@0;", "likewise");
    r.p->then = then_two;
    CHECK(rd(&r, 5, 4, 1) == UAM_OK, "one that asks for two");
    SAW("a5=OK:cc/1@0;a6=OK:12/1@0;a7=OK:13/1@0;", "each in its call");
    CHECK(!uam_media_waiting(&r.p->a), "nothing waits");
    uam_world_free(r.w);

    /* 100 ticks a request and 10 a sector: a later short one waits for the longer before it. */
    r = rig_new(100, 10);
    run_to(&r, 50);
    CHECK(rd(&r, 1, 0, 8) == UAM_OK && uam_media_waiting(&r.p->a) == 1, "asked for at 50");
    run_to(&r, 60);
    CHECK(rd(&r, 2, 5, 1) == UAM_OK, "asked for at 60, which alone took to 170");
    run_to(&r, 90);
    CHECK(rd(&r, 3, 6, 1) == UAM_OK && uam_media_waiting(&r.p->a) == 3, "at 90, to 200");
    run_to(&r, 230);
    SAW("", "not yet");
    run_to(&r, 231);
    SAW("a1=OK:10/8@230;a2=OK:15/1@230;a3=OK:16/1@230;", "in order: none before the one before it");
    run_to(&r, 240);

    /* A write reaches the medium at its end; what is asked for after it sees it; before, not. */
    CHECK(rd(&r, 4, 7, 1) == UAM_OK && wrb(&r, 5, 7, 0xAB) == UAM_OK && rd(&r, 6, 7, 1) == UAM_OK,
          "read, write, read of a sector");
    CHECK(held(r.red, 7) == 0x17, "the write waits");
    run_to(&r, 349);
    CHECK(held(r.red, 7) == 0x17 && !events[0], "a tick early");
    run_to(&r, 351);
    CHECK(held(r.red, 7) == 0xAB, "written");
    SAW("a4=OK:17/1@350;a5=OK@350;a6=OK:ab/1@350;", "each as the medium was");

    /* Inside done; more than the line's first places. */
    r.p->then = then_two;
    g_r = &r;
    CHECK(rd(&r, 10, 1, 1) == UAM_OK, "one that asks for two");
    run_to(&r, 600);
    SAW("a10=OK:11/1@461;a11=OK:12/1@571;a12=OK:13/1@571;", "110 ticks after it");
    for (uint32_t k = 0; k < 11; k++)
        CHECK(rd(&r, k, k, 1) == UAM_OK, "eleven");
    run_to(&r, 720);
    SAW("a0=OK:10/1@710;a1=OK:11/1@710;a2=OK:12/1@710;a3=OK:13/1@710;a4=OK:14/1@710;"
        "a5=OK:15/1@710;a6=OK:16/1@710;a7=OK:ab/1@710;a8=OK:18/1@710;a9=OK:19/1@710;"
        "a10=OK:1a/1@710;", "in order");

    /* Dropped: no callback, nothing written; from inside done too. */
    CHECK(wrb(&r, 1, 9, 0x99) == UAM_OK && rd(&r, 2, 9, 1) == UAM_OK, "two");
    uam_media_cancel(&r.p->a);
    CHECK(!uam_media_waiting(&r.p->a), "dropped");
    run_to(&r, 900);
    CHECK(held(r.red, 9) == 0x19, "nothing written");
    r.p->then = then_cancel;
    CHECK(rd(&r, 3, 1, 1) == UAM_OK && wrb(&r, 4, 9, 0x99) == UAM_OK, "two");
    run_to(&r, 1100);
    CHECK(held(r.red, 9) == 0x19, "nothing written");
    SAW("a3=OK:11/1@1010;", "the first alone");
    CHECK(rd(&r, 5, 1, 1) == UAM_OK && uam_machine_reset(r.m, 0x80000000u) == UAM_OK
          && !uam_media_waiting(&r.p->a), "a reset, whose op cancels");
    uam_machine_run(r.m, 300);
    SAW("", "nothing comes");

    /* Refused at once, nothing waits. */
    CHECK(rd(&r, 1, 16, 1) == UAM_ERR_INVALID && rd(&r, 1, 15, 2) == UAM_ERR_INVALID
          && rd(&r, 1, UINT64_MAX, 1) == UAM_ERR_INVALID && rd(&r, 1, 0, 0) == UAM_ERR_INVALID
          && rd(&r, 1, 0, UINT32_MAX) == UAM_ERR_INVALID && wrb(&r, 1, 16, 1) == UAM_ERR_INVALID,
          "beyond the medium, or nothing");
    CHECK(!uam_media_waiting(&r.p->a) && !events[0], "no callback for them");
    uam_world_free(r.w);

    /* Read-only: a file. */
    char path[] = "/tmp/uam-test-media-XXXXXX";
    const int fd = mkstemp(path);
    static uint8_t img[4 * SS];
    memset(img, 0x33, sizeof(img));
    CHECK(fd >= 0 && write(fd, img, sizeof(img)) == (ssize_t)sizeof(img), "an image");
    close(fd);
    uam_world *w = uam_world_new();
    r = (rig){ .w = w, .m = machine(w, "main") };
    r.p = probe_new(r.m, "disk", 10, 0);
    uam_blockdev *ro = uam_blockdev_open_file(w, "ro", path, SS, UAM_BLK_READONLY);
    CHECK(uam_media_declare(&r.p->a, ro, true) == UAM_OK, "a read-only medium");
    CHECK(rd(&r, 1, 0, 1) == UAM_ERR_INVALID, "a request before sealing");
    tm_sealed(r.m);
    CHECK(wrb(&r, 1, 0, 1) == UAM_ERR_ILLEGAL && rd(&r, 2, 3, 1) == UAM_OK, "no write to it");
    CHECK(uam_media_read(&r.p->b, 1, 0, 1) == UAM_ERR_FAULT, "b has none");
    CHECK(truncate(path, SS) == 0, "the image cut under it");
    log_capture();
    uam_machine_run(r.m, 20);
    log_release();
    SAW("a2=FAULT@10;", "a store that fails");
    CHECK(uam_media_now(&r.p->a) == ro, "it is still in");
    uam_world_free(w);
    unlink(path);
}

/* ---- changes ------------------------------------------------------------------------------- */

static void then_change(probe *p, uint32_t tag)
{
    (void)tag;
    CHECK(uam_media_request(&p->a, g_r->green, 0) == UAM_OK, "asked for inside done");
}
static void then_ask(probe *p, uint32_t tag)
{
    CHECK(!uam_media_now(&p->a) && uam_media_read(&p->a, tag + 90, 0, 1) == UAM_ERR_FAULT,
          "while the medium goes nothing is in");
}

static void test_changes(void)
{
    rig r = rig_new(100, 0);
    g_r = &r;
    uam_media *a = &r.p->a;
    uam_blockdev *bd = NULL;
    uint64_t when = 0;
    CHECK(uam_media_now(a) == r.red && uam_media_count(a) == 3 && uam_media_at(a, 1) == r.blue
          && !uam_media_at(a, 3) && uam_media_find(a, "green") == r.green
          && !uam_media_find(a, "one") && !strcmp(uam_media_name(a), "disk.a"), "what it is");
    CHECK(uam_machine_next_media(r.m, NULL) == a && uam_machine_next_media(r.m, a) == &r.p->b
          && !uam_machine_next_media(r.m, &r.p->b) && uam_machine_find_media(r.m, "disk.b") == &r.p->b
          && !uam_machine_find_media(r.m, "disk"), "found");

    /* One waiting ended before it, two after. */
    run_to(&r, 10);
    CHECK(rd(&r, 1, 1, 1) == UAM_OK, "at 10");
    CHECK(uam_media_request(a, r.blue, 130) == UAM_OK && uam_media_pending(a, &bd, &when)
          && bd == r.blue && when == 130 && uam_media_now(a) == r.red, "to come");
    run_to(&r, 40);
    CHECK(wrb(&r, 2, 2, 0x22) == UAM_OK && rd(&r, 3, 1, 1) == UAM_OK, "at 40");
    r.p->then = NULL;
    run_to(&r, 129);
    SAW("a1=OK:11/1@110;", "the first");
    r.p->then = then_ask;
    run_to(&r, 131);
    SAW("a2=FAULT@130;a3=FAULT@130;a!blue@130;", "those waiting end, in order; then the change");
    CHECK(held(r.red, 2) == 0x12 && !uam_media_pending(a, NULL, NULL), "nothing was written");
    CHECK(rd(&r, 4, 1, 1) == UAM_OK && rd(&r, 5, 13, 1) == UAM_ERR_INVALID, "of blue, 12 sectors");
    run_to(&r, 300);
    SAW("a4=OK:41/1@231;", "blue's");

    /* Written, out, back: it is as it was left. Empty in between. */
    CHECK(wrb(&r, 1, 3, 0xBB) == UAM_OK, "a write to blue");
    run_to(&r, 450);
    uam_media_request(a, NULL, 460);
    run_to(&r, 470);
    CHECK(!uam_media_now(a) && rd(&r, 1, 0, 1) == UAM_ERR_FAULT, "empty");
    uam_media_request(a, r.blue, 0);
    run_to(&r, 480);
    CHECK(rd(&r, 2, 3, 1) == UAM_OK, "back");
    run_to(&r, 600);
    SAW("a1=OK@400;a!-@460;a!blue@471;a2=OK:bb/1@580;", "what was written stays");

    /* What is in already: nothing happens, to the request waiting either. The last asked for
     * counts. */
    CHECK(rd(&r, 1, 0, 1) == UAM_OK, "one");
    uam_media_request(a, r.red, 605);
    uam_media_request(a, r.blue, 610);
    run_to(&r, 720);
    SAW("a1=OK:40/1@700;", "no change");

    /* Asked for inside done; at once is the next tick. */
    r.p->then = then_change;
    CHECK(rd(&r, 1, 0, 1) == UAM_OK, "one");
    run_to(&r, 840);
    SAW("a1=OK:40/1@820;a!green@821;", "the tick after");

    /* A reset leaves what is in, and the request. */
    uam_media_request(a, r.red, 900);
    CHECK(uam_machine_reset(r.m, 0x80000000u) == UAM_OK && uam_media_now(a) == r.green
          && uam_media_pending(a, NULL, NULL), "a reset");
    run_to(&r, 910);
    SAW("a!red@900;", "made all the same");

    /* Another drive's media are not its. */
    REFUSED(uam_media_request(a, r.one, 0) == UAM_ERR_INVALID,
            "disk.a: one is not one of its media (red, blue, green)");
    REFUSED(uam_media_change(a, r.one) == UAM_ERR_INVALID, "disk.a: one is not one of its media");
    CHECK(!uam_media_pending(a, NULL, NULL), "a refused one does not stand");
    uam_world_free(r.w);
}

static void test_outside(void)
{
    rig r = rig_new(100, 0);
    uam_media *a = &r.p->a;
    uam_blockdev *bd = NULL;
    uint64_t when = 0;
    run_to(&r, 50);
    const uint64_t at = digest(r.m);
    uam_snapshot *s = NULL;
    CHECK(uam_media_change(a, r.blue) == UAM_OK && uam_media_asked(a, &bd, &when) && bd == r.blue
          && when == 51 && uam_media_now(a) == r.red, "asked for");
    CHECK(digest(r.m) == at && uam_snapshot_take(r.m, &s) == UAM_OK, "in no snapshot");
    CHECK(rd(&r, 1, 0, 1) == UAM_OK, "one waiting");
    run_to(&r, 53);
    SAW("a1=FAULT@51;a!blue@51;", "entered at the next tick");
    CHECK(!uam_media_asked(a, NULL, NULL), "entered");

    /* The later of two; the run's request for the same tick first; a later one still made. */
    CHECK(uam_media_change(a, r.red) == UAM_OK && uam_media_change(a, NULL) == UAM_OK, "two");
    uam_media_request(a, r.green, 54);
    run_to(&r, 56);
    SAW("a!green@54;a!-@54;", "the request, then the last from outside");
    uam_media_request(a, r.green, 70);
    CHECK(uam_media_change(a, r.red) == UAM_OK, "asked for");
    run_to(&r, 80);
    SAW("a!red@57;a!green@70;", "both");

    CHECK(uam_media_change(a, NULL) == UAM_OK && uam_snapshot_restore(r.m, s) == UAM_OK
          && !uam_media_asked(a, NULL, NULL) && uam_media_now(a) == r.red, "dropped by a restore");
    run_to(&r, 60);
    SAW("", "never entered");
    uam_snapshot_free(s);
    uam_world_free(r.w);
}

/* ---- in a slot ----------------------------------------------------------------------------- */

static void test_slot(void)
{
    rig r = rig_add(uam_world_new(), "main", 100, 0);
    uam_slot *s = uam_slot_add(r.m, "slot0");
    CHECK(uam_slot_occupant(s, &r.p->dev) == UAM_OK && uam_slot_initial(s, &r.p->dev) == UAM_OK,
          "in a slot");
    tm_sealed(r.m);
    events[0] = 0;
    CHECK(rd(&r, 1, 0, 1) == UAM_OK, "one");
    uam_slot_request(s, NULL, 20);
    uam_media_request(&r.p->a, r.blue, 50);
    run_to(&r, 200);
    SAW("", "out of its slot it is told nothing");
    CHECK(uam_media_now(&r.p->a) == r.blue && !uam_media_waiting(&r.p->a), "blue is in");
    uam_slot_request(s, &r.p->dev, 0);
    run_to(&r, 210);
    CHECK(rd(&r, 2, 0, 1) == UAM_OK, "back in the slot");
    run_to(&r, 320);
    SAW("a2=OK:40/1@310;", "blue's");
    r.p->keeps = true;
    CHECK(rd(&r, 3, 0, 1) == UAM_OK, "one waiting");
    log_capture();
    uam_slot_request(s, NULL, 0);
    run_to(&r, 330);
    const char *log = log_release();
    CHECK(strstr(log, "slot0: disk left a request waiting on its drive disk.a: its detach op "
                      "cancels them (uam_media_cancel, media.h)"), "logged:\n%s", log);
    uam_world_free(r.w);
}

/* ---- what is refused ----------------------------------------------------------------------- */

static void test_refusals(void)
{
    rig r = rig_add(uam_world_new(), "main", 0, 0);
    uam_media x = { 0 };
    uam_media *a = &r.p->a;
    uam_blockdev *more = store(r.w, "more", 4, 0);
    REFUSED((uam_media_init(&x, &r.p->dev, "a", SS, done_a, NULL, r.p), !x.d),
            "making the drive \"a\" of disk: its device has one of that name");
    REFUSED((uam_media_init(&x, &r.p->dev, "a.b", SS, done_a, NULL, r.p), !x.d),
            "a drive's name is [a-z0-9_-]+");
    REFUSED((uam_media_init(&x, &r.p->dev, "", SS, done_a, NULL, r.p), !x.d),
            "a drive's name is [a-z0-9_-]+");
    REFUSED((uam_media_init(&x, &r.p->dev, "c", 0, done_a, NULL, r.p), !x.d), "sectors of 0 bytes");
    REFUSED((uam_media_init(&x, &r.p->dev, "c", SS, NULL, NULL, r.p), !x.d), "no `done`");
    REFUSED((uam_media_init(&x, NULL, "c", SS, done_a, NULL, r.p), !x.d), "placed in no machine");
    /* A drive that was refused refuses everything, and hurts nothing. */
    CHECK(!uam_media_now(&x) && !uam_media_waiting(&x) && !uam_media_count(&x)
          && uam_media_read(&x, 0, 0, 1) == UAM_ERR_INVALID
          && uam_media_request(&x, NULL, 0) == UAM_ERR_INVALID
          && uam_media_change(&x, NULL) == UAM_ERR_INVALID && !uam_media_asked(&x, NULL, NULL),
          "nothing");
    uam_media_cancel(&x);
    uam_media_set_latency(&x, 1, 1);
    REFUSED(uam_media_declare(&x, more, false) == UAM_ERR_INVALID, "the drive is missing");

    uam_world *w2 = uam_world_new();
    uam_blockdev *far = uam_blockdev_create_memory(w2, "far", 4, SS);
    uam_blockdev *wide = uam_blockdev_create_memory(r.w, "wide", 4, 1024);
    REFUSED(uam_media_declare(a, NULL, false) == UAM_ERR_INVALID, "disk.a: declaring ?");
    REFUSED(uam_media_declare(a, far, false) == UAM_ERR_INVALID,
            "disk.a: far is a store of another world");
    REFUSED(uam_media_declare(a, r.one, false) == UAM_ERR_INVALID,
            "disk.a: one is taken by main/disk already");
    REFUSED(uam_media_declare(a, r.red, false) == UAM_ERR_INVALID, "disk.a: red is taken by");
    REFUSED(uam_media_declare(a, wide, false) == UAM_ERR_INVALID,
            "disk.a: wide has sectors of 1024 bytes, the drive of 512");
    REFUSED(uam_media_declare(a, more, true) == UAM_ERR_INVALID,
            "disk.a: more cannot be in at power-on: red is");
    REFUSED(uam_media_request(a, r.blue, 0) == UAM_ERR_INVALID, "disk.a: a request before the "
            "world is sealed (uam_media_declare says what is in at power-on)");
    REFUSED(uam_media_change(a, r.blue) == UAM_ERR_INVALID, "disk.a: a change before the world");
    REFUSED(uam_machine_remove_device(r.m, &r.p->dev) != UAM_OK,
            "removing main/disk: it has a drive (media.h)");
    CHECK(uam_media_count(a) == 3 && uam_media_now(a) == r.red, "none of them changed it");
    tm_sealed(r.m);
    REFUSED(uam_media_declare(a, more, false) == UAM_ERR_SEALED,
            "disk.a: declaring more: the world is sealed");
    REFUSED((uam_media_set_latency(a, 5, 0), true), "disk.a: setting its latency: the world is sealed");
    REFUSED((uam_media_init(&x, &r.p->dev, "c", SS, done_a, NULL, r.p), !x.d), "the world is sealed");
    uam_world_free(w2);
    uam_world_free(r.w);

    r = rig_add(uam_world_new(), "main", 0, 0);
    uam_clock_set_hz(uam_machine_clock(r.m), 1000000);
    CHECK(uam_world_add_threaded_runner(r.w, "runner", NULL) && uam_world_seal(r.w) == UAM_OK,
          "on threads");
    REFUSED(uam_media_change(&r.p->a, NULL) == UAM_ERR_ILLEGAL,
            "disk.a: a change from outside on threads is refused, as live input is");
    CHECK(uam_media_request(&r.p->a, NULL, 0) == UAM_OK, "a request is the run's");
    uam_world_free(r.w);
}

/* ---- snapshots ----------------------------------------------------------------------------- */

/* From a state with requests in flight, a change to come and a medium out that was written to,
 * over others, and into a fresh machine: the same digest, and the same events after it. */
static void test_snapshot(void)
{
    for (unsigned from = 0; from < 3; from++) {   /* what is in: none, red, blue */
        rig r = rig_new(100, 10);
        uam_blockdev *const in[3] = { NULL, r.red, r.blue };
        CHECK(wrb(&r, 8, 5, 0xC5) == UAM_OK, "a write to red");
        run_to(&r, 150);
        uam_media_request(&r.p->a, in[from], 160);
        run_to(&r, 200);
        if (from) {
            CHECK(rd(&r, 1, 0, 2) == UAM_OK && wrb(&r, 2, 6, 0xDD) == UAM_OK
                  && rd(&r, 3, 6, 1) == UAM_OK && rd(&r, 4, 5, 1) == UAM_OK, "four in flight");
        }
        /* (320: the tick the first ones end at, all of them, asked for before the change) */
        const unsigned at_ = from == 2 ? 320 : 350;
        uam_media_request(&r.p->a, r.green, at_);
        run_to(&r, 260);
        if (from)
            CHECK(rd(&r, 5, 1, 1) == UAM_OK, "one the change ends");
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(r.m, &s) == UAM_OK, "a snapshot: %s", uam_snapshot_error());
        const uint64_t at = uam_snapshot_digest(s);
        events[0] = 0;
        run_to(&r, 500);
        char want[sizeof(events)];
        snprintf(want, sizeof(want), "%s", events);
        static const char *const is[3] = { "a!green@350;",
            "a1=OK:10/2@320;a2=OK@320;a3=OK:dd/1@320;a4=OK:c5/1@320;a5=FAULT@350;a!green@350;",
            "a1=OK:40/2@320;a2=OK@320;a3=OK:dd/1@320;a4=OK:45/1@320;a5=FAULT@320;a!green@320;" };
        CHECK(!strcmp(want, is[from]), "from %u: %s", from, want);
        const uint64_t end = digest(r.m);
        for (unsigned past = 0; past < 5; past++) {
            char what[64];
            snprintf(what, sizeof(what), "from %u, past %u", from, past);
            if (past == 1) {   /* more in flight, another medium in */
                CHECK(!from || (wrb(&r, 1, 6, 1) == UAM_OK && rd(&r, 2, 6, 1) == UAM_OK), "%s", what);
                uam_media_request(&r.p->a, NULL, 0);
            }
            if (past == 2) {   /* every medium written to */
                uint8_t junk[SS];
                memset(junk, 0x66, SS);
                CHECK(uam_blockdev_write(r.red, 5, junk, 1) == UAM_OK
                      && uam_blockdev_write(r.blue, 1, junk, 1) == UAM_OK
                      && uam_blockdev_write(r.one, 1, junk, 1) == UAM_OK, "%s", what);
            }
            if (past == 3)
                run_to(&r, 600);
            events[0] = 0;
            CHECK(uam_snapshot_restore(r.m, s) == UAM_OK, "%s: %s", what, uam_snapshot_error());
            CHECK(!events[0], "%s: a restore calls nothing: %s", what, events);
            CHECK(digest(r.m) == at && uam_media_now(&r.p->a) == in[from], "%s: as it was", what);
            CHECK(held(r.red, 5) == 0xC5 && held(r.blue, 1) == 0x41 && held(r.one, 1) == 0xA1,
                  "%s: every medium as it was", what);
            if (past != 4)
                run_to(&r, past ? 500 : 320 + past);
            if (past && past != 4) {
                CHECK(!strcmp(events, want), "%s: saw %s, want %s", what, events, want);
                CHECK(digest(r.m) == end, "%s: the same end", what);
            }
        }
        for (unsigned was = 0; was < 3; was++) {   /* a fresh one, sealed or run on */
            rig f = rig_new(100, 10);
            uam_media_request(&f.p->a, was == 2 ? f.green : NULL, was ? 0 : 1000);
            CHECK(rd(&f, 77, 0, 1) == UAM_OK, "in flight");
            run_to(&f, 20);
            CHECK(uam_media_change(&f.p->a, f.blue) == UAM_OK, "asked for from outside");
            CHECK(uam_snapshot_restore(f.m, s) == UAM_OK && digest(f.m) == at, "fresh: as it was");
            events[0] = 0;
            run_to(&f, 500);
            CHECK(!strcmp(events, want) && digest(f.m) == end, "fresh %u: saw %s, want %s", was,
                  events, want);
            uam_world_free(f.w);
        }
        uam_snapshot_free(s);
        uam_world_free(r.w);
    }
}

/* The drives of a snapshot are the machine's: their media, by name and order. */
static uam_snapshot *snap_of(const char *const *names, unsigned n, unsigned initial, unsigned b,
                             uam_world **w, uam_machine **m)
{
    *w = uam_world_new();
    *m = machine(*w, "main");
    probe *p = probe_new(*m, "disk", 5, 0);
    for (unsigned k = 0; k < n; k++)
        CHECK(uam_media_declare(&p->a, uam_blockdev_create_memory(*w, names[k], 8, SS), k + 1 == initial)
              == UAM_OK, "a medium");
    for (unsigned k = 0; k < b; k++)
        CHECK(uam_media_declare(&p->b, uam_blockdev_create_memory(*w, k ? "b1" : "b0", 8, SS), !k)
              == UAM_OK, "b's");
    tm_sealed(*m);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(*m, &s) == UAM_OK, "a snapshot");
    return s;
}

static void test_other_media(void)
{
    static const char *const xy[] = { "x", "y" }, *const yx[] = { "y", "x" };
    static const struct { const char *const *names; unsigned n, initial, b; const char *why; } to[] = {
        { xy, 2, 1, 2, NULL },                       /* the same */
        { xy, 2, 2, 2, NULL },                       /* another in at power-on: state */
        { xy, 2, 0, 2, NULL },                       /* none */
        { yx, 2, 1, 2, "the names of the media" },
        { xy, 1, 1, 2, "a drive's state" },          /* (or its marker, read as a store's) */
    };
    uam_world *w, *w2;
    uam_machine *m, *m2;
    uam_snapshot *s = snap_of(xy, 2, 1, 2, &w, &m);
    for (unsigned i = 0; i < UAM_ARRAY_LEN(to); i++) {
        uam_snapshot *own = snap_of(to[i].names, to[i].n, to[i].initial, to[i].b, &w2, &m2);
        log_capture();
        const uam_status st = uam_snapshot_restore(m2, s);
        log_release();
        CHECK((st == UAM_OK) == !to[i].why, "%u: %s: %s", i, uam_status_str(st), uam_snapshot_error());
        if (st == UAM_OK)
            CHECK(digest(m2) == uam_snapshot_digest(s)
                  && uam_media_now(uam_machine_find_media(m2, "disk.a"))
                     == uam_media_at(uam_machine_find_media(m2, "disk.a"), 0), "%u: the same", i);
        else if (i == 3)
            CHECK(strstr(uam_snapshot_error(), to[i].why), "%u: %s", i, uam_snapshot_error());
        uam_snapshot_free(own);
        uam_world_free(w2);
    }
    uam_snapshot_free(s);
    uam_world_free(w);

    /* Every number of media on both drives, each the other's neighbour in the record. */
    for (unsigned a = 0; a < 3; a++)
        for (unsigned b = 0; b < 3; b++)
            for (unsigned in = 0; in <= a; in++) {
                s = snap_of(xy, a, in, b, &w, &m);
                probe *p = probe_of(uam_machine_find(m, "disk"));
                uam_media_request(&p->b, NULL, 0);
                uam_media_request(&p->a, NULL, 40);
                uam_machine_run(m, 9);
                uam_media_read(&p->a, 1, 0, 1);
                uam_snapshot *t = NULL;
                CHECK(uam_snapshot_take(m, &t) == UAM_OK, "a second");
                CHECK(uam_snapshot_restore(m, s) == UAM_OK && digest(m) == uam_snapshot_digest(s)
                      && !uam_media_pending(&p->a, NULL, NULL) && !uam_media_waiting(&p->a)
                      && !uam_media_now(&p->b) == !b, "a %u (%u in), b %u: %s", a, in, b,
                      uam_snapshot_error());
                CHECK(uam_snapshot_restore(m, t) == UAM_OK && digest(m) == uam_snapshot_digest(t)
                      && uam_media_pending(&p->a, NULL, NULL)
                      && uam_media_waiting(&p->a) == (in != 0) && !uam_media_now(&p->b),
                      "a %u (%u in), b %u, later: %s", a, in, b, uam_snapshot_error());
                uam_snapshot_free(s);
                uam_snapshot_free(t);
                uam_world_free(w);
            }
}

/* A device that keeps one store and saves it itself, as a controller without the base. */
typedef struct plain { uam_device dev; uam_blockdev *bd; } plain;
static void plain_save(uam_brick *b, uam_state_writer *w)
{
    uam_blockdev_save(UAM_CONTAINER_OF(uam_device_of(b), plain, dev)->bd, w);
}
static void plain_restore(uam_brick *b, uam_state_reader *r)
{
    uam_blockdev_load(UAM_CONTAINER_OF(uam_device_of(b), plain, dev)->bd, r);
}
typedef struct based { uam_device dev; uam_media a; } based;
static void based_save(uam_brick *b, uam_state_writer *w)
{
    uam_media_save(&UAM_CONTAINER_OF(uam_device_of(b), based, dev)->a, w);
}
static void based_restore(uam_brick *b, uam_state_reader *r)
{
    uam_media_restore(&UAM_CONTAINER_OF(uam_device_of(b), based, dev)->a, r);
}
static void no_done(void *ctx, uint32_t tag, uam_status st, const uint8_t *data, uint32_t len)
{
    (void)ctx, (void)tag, (void)st, (void)data, (void)len;
}

/* A drive of one medium at rest: byte for byte what such a controller saves. */
static void test_bare(void)
{
    static const uam_device_ops ops[2] = {
        { .brick = { .kind = UAM_KIND_DEVICE, .type = "test-one", .save = plain_save,
                     .restore = plain_restore } },
        { .brick = { .kind = UAM_KIND_DEVICE, .type = "test-one", .save = based_save,
                     .restore = based_restore } },
    };
    uam_world *w[2];
    uam_machine *m[2];
    uam_snapshot *s[2] = { NULL, NULL };
    uam_media *a = NULL;
    for (unsigned k = 0; k < 2; k++) {
        w[k] = uam_world_new();
        m[k] = machine(w[k], "main");
        uam_blockdev *bd = store(w[k], "disk", 5, 0x21);
        if (!k) {
            plain *p = uam_device_new(m[k], "ctl", sizeof(*p), &ops[k]);
            p->bd = bd;
            CHECK(uam_backend_take(&bd->backend, &p->dev.brick) == UAM_OK, "taken");
        } else {
            based *p = uam_device_new(m[k], "ctl", sizeof(*p), &ops[k]);
            uam_media_init(&p->a, &p->dev, "a", SS, no_done, NULL, p);
            CHECK(uam_media_declare(&p->a, bd, true) == UAM_OK, "declared");
            a = &p->a;
        }
        tm_sealed(m[k]);
        uam_machine_run(m[k], 7);
        CHECK(uam_snapshot_take(m[k], &s[k]) == UAM_OK, "a snapshot");
    }
    CHECK(uam_snapshot_digest(s[0]) == uam_snapshot_digest(s[1]), "the same bytes");
    uam_media_request(a, NULL, 0);
    uam_machine_run(m[1], 5);
    CHECK(!uam_media_now(a) && uam_snapshot_restore(m[1], s[0]) == UAM_OK
          && uam_media_now(a) && digest(m[1]) == uam_snapshot_digest(s[1]),
          "a snapshot of the other: its medium in, nothing pending: %s", uam_snapshot_error());
    uam_media_request(a, NULL, 50);
    uam_media_request(a, uam_media_at(a, 0), 0);
    uam_machine_run(m[1], 5);
    CHECK(uam_snapshot_restore(m[1], s[1]) == UAM_OK && digest(m[1]) == uam_snapshot_digest(s[1]),
          "after a request that changed nothing");
    for (unsigned k = 0; k < 2; k++) {
        uam_snapshot_free(s[k]);
        uam_world_free(w[k]);
    }
}

/* A world of two: a partial restore finds the machine a request was made in, a change asked of
 * or a medium written to. */
static void test_partial(void)
{
    uam_world *w = uam_world_new();
    rig x = rig_add(w, "x", 30, 0), y = rig_add(w, "y", 30, 0);
    CHECK(uam_clock_set_hz(uam_machine_clock(x.m), 1000000) == UAM_OK
          && uam_clock_set_hz(uam_machine_clock(y.m), 1000000) == UAM_OK
          && uam_world_seal(w) == UAM_OK, "sealed");
    CHECK(!uam_world_run(w, uam_machine_world_span(x.m, 50)), "a run");
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(w, &ws) == UAM_OK, "a world snapshot");
    const uint64_t at = uam_world_snapshot_digest(ws);
    for (unsigned k = 0; k < 4; k++) {
        unsigned n = 9;
        if (k == 0)
            uam_media_request(&x.p->a, x.blue, 0);
        if (k == 1)
            CHECK(uam_media_change(&x.p->a, NULL) == UAM_OK, "asked for");
        if (k == 2) {
            uam_media_request(&y.p->a, y.green, 60);
            CHECK(!uam_world_run(w, uam_machine_world_span(x.m, 100)), "a run");
        }
        CHECK(uam_world_snapshot_restore_changed(w, ws, &n) == UAM_OK, "restored");
        CHECK(n == (k == 2 ? 2 : k < 2), "%u: %u machines restored", k, n);
        CHECK(uam_media_now(&x.p->a) == x.red && uam_media_now(&y.p->a) == y.red
              && !uam_media_pending(&x.p->a, NULL, NULL) && !uam_media_asked(&x.p->a, NULL, NULL),
              "%u: as they were", k);
        uam_world_snapshot *t = NULL;
        CHECK(uam_world_snapshot_take(w, &t) == UAM_OK && uam_world_snapshot_digest(t) == at,
              "%u: the state it was", k);
        uam_world_snapshot_free(t);
        CHECK(uam_world_snapshot_restore(w, ws) == UAM_OK, "%u: the baseline again", k);
    }
    uam_world_snapshot_free(ws);
    uam_world_free(w);
}

/* A machine asleep with nothing armed, in a world: a change asked of it waits for the world to wake
 * it, and a restore drops that too. No host loop here: the run wakes it for the change alone, once. */
static void test_asleep(void)
{
    uam_world *w = uam_world_new();
    rig x = rig_add(w, "x", 30, 0), y = rig_add(w, "y", 30, 0);
    CHECK(uam_clock_set_hz(uam_machine_clock(x.m), 1000000) == UAM_OK
          && uam_clock_set_hz(uam_machine_clock(y.m), 1000000) == UAM_OK
          && uam_world_seal(w) == UAM_OK, "sealed");
    static const uint32_t sleep[2] = { 0x10500073u, 0xFFDFF06Fu };        /* wfi; j .-4 */
    CHECK(uam_space_load_bytes(uam_machine_space(x.m), 0x80000000u, sleep, sizeof(sleep)) == UAM_OK,
          "asleep");
    CHECK(!uam_world_run(w, uam_machine_world_span(y.m, 50)), "a run");
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(w, &ws) == UAM_OK, "a world snapshot");
    uam_media *a = &x.p->a;
    uam_blockdev *bd = NULL;
    uint64_t when = 0;
    for (unsigned k = 0; k < 2; k++) {   /* restored before it enters; then not */
        CHECK(uam_media_change(a, x.blue) == UAM_OK && uam_media_asked(a, &bd, &when)
              && bd == x.blue && when == UINT64_MAX, "waits to be woken: %llu", (unsigned long long)when);
        if (!k)
            CHECK(uam_world_snapshot_restore(w, ws) == UAM_OK && !uam_media_asked(a, NULL, NULL),
                  "dropped by a restore");
        CHECK(!uam_world_run(w, uam_machine_world_span(y.m, 100 * (k + 1))), "a run");
        CHECK(uam_media_now(a) == (k ? x.blue : x.red) && !uam_media_asked(a, NULL, NULL),
              "%u: what is in", k);
    }
    uam_world_snapshot_free(ws);
    uam_world_free(w);
}

/* ---- the test device ----------------------------------------------------------------------- */

#define DISK UINT64_C(0x10000000)

typedef struct disks {
    uam_world   *w;
    uam_machine *m;
    uam_device  *d;
    int          irq;
} disks;

static disks *g_d;
static void irq_seen(void *ctx, unsigned k, int level)
{
    (void)ctx, (void)k;
    g_d->irq = level;
}

static void wr(const disks *d, uint32_t off, uint32_t v)
{
    CHECK(uam_bus_write(uam_machine_bus(d->m), DISK + off, 4, UAM_ACC_LE, v) == UAM_OK, "a register write");
}
static uint32_t rdr(const disks *d, uint32_t off)
{
    uint64_t v = 0;
    CHECK(uam_bus_read(uam_machine_bus(d->m), DISK + off, 4, UAM_ACC_LE, &v) == UAM_OK, "a register read");
    return (uint32_t)v;
}

static disks disks_new(void)
{
    disks d = { .w = uam_world_new() };
    d.m = machine(d.w, "main");
    d.d = test_disk_add(d.m, "");
    uam_brick *far = tm_receiver(d.m, "far", irq_seen, NULL, 1);
    CHECK(d.d && far && uam_space_map_device(uam_machine_space(d.m), d.d, DISK, TEST_DISK_SIZE, NULL)
          == UAM_OK && uam_wire_named(d.m, "disk0:irq", "far:in0") == UAM_OK, "the disk");
    return d;
}

static void ask(const disks *d, uint32_t op, uint32_t w, uint32_t lba, uint32_t n)
{
    wr(d, TEST_DISK_SECTOR_NO, lba);
    wr(d, TEST_DISK_COUNT, n);
    wr(d, TEST_DISK_CMD, op | w << 4);
}

static void test_device(void)
{
    disks d = disks_new();
    g_d = &d;
    tm_sealed(d.m);
    CHECK(rdr(&d, TEST_DISK_STATUS) == TEST_DISK_IN && rdr(&d, TEST_DISK_MEDIUM) == 1
          && rdr(&d, TEST_DISK_SECTORS) == 64, "red is in");
    wr(&d, TEST_DISK_CTRL, 1);
    wr(&d, TEST_DISK_DATA + 512, 0x11223344);
    ask(&d, TEST_DISK_WRITE, 1, 9, 1);
    wr(&d, TEST_DISK_DATA + 512, 0);
    ask(&d, TEST_DISK_READ, 2, 9, 2);
    CHECK(rdr(&d, TEST_DISK_STATUS) == (TEST_DISK_IN | 2 << 8) && !d.irq, "two waiting");
    uam_machine_run(d.m, 341);
    CHECK(rdr(&d, TEST_DISK_RESULT + 4) == 1 && !rdr(&d, TEST_DISK_RESULT + 8) && d.irq, "one ended");
    wr(&d, TEST_DISK_STATUS, 3);
    CHECK(!d.irq, "acknowledged");
    uam_machine_run(d.m, 60);
    CHECK(rdr(&d, TEST_DISK_RESULT + 8) == 1 && rdr(&d, TEST_DISK_DATA + 1024) == 0x11223344, "read back");
    ask(&d, TEST_DISK_READ, 3, 0, 2);
    CHECK(rdr(&d, TEST_DISK_RESULT + 12) == 3, "beyond the window");
    for (unsigned k = 0; k < 9; k++)
        ask(&d, TEST_DISK_READ, k == 8, 0, 1);
    CHECK(rdr(&d, TEST_DISK_RESULT + 4) == 3 && !rdr(&d, TEST_DISK_RESULT), "the ninth");
    wr(&d, TEST_DISK_CMD, TEST_DISK_CANCEL);
    CHECK(!(rdr(&d, TEST_DISK_STATUS) >> 8), "dropped");
    wr(&d, TEST_DISK_DELAY, 20);
    wr(&d, TEST_DISK_MEDIUM, 2);
    uam_machine_run(d.m, 21);
    CHECK(rdr(&d, TEST_DISK_MEDIUM) == 2 && rdr(&d, TEST_DISK_SECTORS) == 40
          && rdr(&d, TEST_DISK_CHANGES) == 1 && (rdr(&d, TEST_DISK_STATUS) & 2), "blue");
    uam_world_free(d.w);
}

/* What the script does at tick t: a write, a read behind it, a change with one waiting, a write
 * to the other medium, the first medium back and read. */
static void step(const disks *d, unsigned t)
{
    switch (t) {
    case 3:   wr(d, TEST_DISK_DATA, 0xAAAA5555); ask(d, TEST_DISK_WRITE, 0, 7, 1); break;
    case 5:   ask(d, TEST_DISK_READ, 1, 7, 1); break;
    case 20:  wr(d, TEST_DISK_DELAY, 345); wr(d, TEST_DISK_MEDIUM, 2); break;
    case 50:  ask(d, TEST_DISK_READ, 2, 0, 1); break;
    case 370: wr(d, TEST_DISK_DATA, 0xBBBB6666); ask(d, TEST_DISK_WRITE, 0, 7, 1);
              wr(d, TEST_DISK_DELAY, 360); wr(d, TEST_DISK_MEDIUM, 1); break;
    case 735: ask(d, TEST_DISK_READ, 3, 7, 1); break;
    default:  break;
    }
}

#define SCRIPT_END 1100u

static void test_device_cut(void)
{
    uint64_t end = 0;
    for (unsigned cut = 0; cut < SCRIPT_END; cut += cut < 400 ? 3 : 7) {
        disks d = disks_new(), f = disks_new();
        g_d = &d;
        tm_sealed(d.m);
        tm_sealed(f.m);
        uam_snapshot *snap = NULL;
        for (unsigned pass = 0; pass < 3; pass++) {
            const disks *x = pass == 2 ? &f : &d;
            unsigned t = 0;
            if (pass) {
                CHECK(uam_snapshot_restore(x->m, snap) == UAM_OK, "restored: %s", uam_snapshot_error());
                t = cut;
            }
            for (; t < SCRIPT_END; t++) {
                if (!pass && t == cut)
                    CHECK(uam_snapshot_take(d.m, &snap) == UAM_OK, "taken");
                step(x, t);
                uam_machine_run(x->m, 1);
            }
            CHECK(rdr(x, TEST_DISK_RESULT + 4) == 1 && rdr(x, TEST_DISK_DATA + 512) == 0xAAAA5555
                  && rdr(x, TEST_DISK_RESULT + 8) == 2 && rdr(x, TEST_DISK_RESULT) == 1
                  && rdr(x, TEST_DISK_RESULT + 12) == 1 && rdr(x, TEST_DISK_DATA + 1536) == 0xAAAA5555
                  && rdr(x, TEST_DISK_CHANGES) == 2, "cut %u pass %u: the script", cut, pass);
            const uint64_t e = digest(x->m);
            end = end ? end : e;
            CHECK(e == end, "cut %u pass %u: another end", cut, pass);
        }
        uam_snapshot_free(snap);
        uam_world_free(d.w);
        uam_world_free(f.w);
        if (n_failed)
            return;
    }
}

int main(void)
{
    uam_log_set_threshold(UAM_LOG_ERROR);
    test_requests();
    test_changes();
    test_outside();
    test_slot();
    test_refusals();
    test_snapshot();
    test_other_media();
    test_bare();
    test_partial();
    test_asleep();
    test_device();
    test_device_cut();
    printf("test_media: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
