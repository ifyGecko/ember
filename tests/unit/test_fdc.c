/*
 * test_fdc.c - The disks of the floppy controller's drives (uam/dev/fdc.h on uam/media.h,
 * REDESIGN 25.13 S6b), driven through its registers without a guest. What a drive may hold and
 * what declaring refuses, each with its line; a disk put in by the run and from outside it: the
 * disk-change flag, the geometry and the write protection that follow it, what was written to a
 * disk while it is out; an empty drive; a change under a transfer through the FIFO, of that
 * drive and of the other; snapshots of each state restored over the others and into a fresh
 * machine; the bytes a drive with one disk saves, which are those of its store alone.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/blockdev.h"
#include "uam/dev/fdc.h"
#include "uam/dev/i8237.h"
#include "uam/isa/riscv.h"
#include "uam/port.h"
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

/* ---- the machine ---------------------------------------------------------------------------- */

#define SS   512u
#define REGS 0x10000000u
#define DIR  0x10001000u

typedef struct rig {
    uam_world   *w;
    uam_machine *m;
    uam_device  *fdc;
    uam_media   *a, *b;
} rig;

/* A machine whose hart spins (`j .`) with a controller at REGS and DIR, drives empty. */
static rig rig_open(void)
{
    static const uint8_t spin[4] = { 0x6f, 0, 0, 0 };
    rig r = { .m = tm_new(&uam_isa_rv32) };
    r.w = uam_machine_world(r.m);
    uam_space *sp = uam_machine_space(r.m);
    uam_device *dma = uam_i8237_create(r.m, "dma", sp);
    r.fdc = uam_fdc_create(r.m, "fdc");
    CHECK(dma && r.fdc && uam_port_join_named(r.m, "fdc:dma", "dma:ch2") == UAM_OK
          && uam_space_map_rom(sp, "rom", 0x80000000u, 0x1000, spin, 4) == UAM_OK
          && uam_space_map_device(sp, uam_fdc_regs(r.fdc), REGS, 6, NULL) == UAM_OK
          && uam_space_map_device(sp, uam_fdc_dir(r.fdc), DIR, 1, &(uam_map_attrs){ .name = "dir" })
             == UAM_OK, "a controller");
    r.a = uam_fdc_drive(r.fdc, 0);
    r.b = uam_fdc_drive(r.fdc, 1);
    uam_machine_set_reset_pc(r.m, 0x80000000u);
    return r;
}

/* A store in memory of a disk of `sectors`; the first byte of sector k is base + k. */
static uam_blockdev *disk(uam_world *w, const char *name, uint64_t sectors, uint8_t base)
{
    uam_blockdev *bd = uam_blockdev_create_memory(w, name, sectors, SS);
    uint8_t s[SS] = { 0 };
    if (!bd)
        exit(1);
    for (uint64_t k = 0; k < 64; k++) {
        s[0] = (uint8_t)(base + k);
        CHECK(uam_blockdev_write(bd, k, s, 1) == UAM_OK, "its contents");
    }
    return bd;
}

static unsigned held(uam_blockdev *bd, uint64_t lba, unsigned at)
{
    uint8_t s[SS] = { 0 };
    CHECK(uam_blockdev_read(bd, lba, s, 1) == UAM_OK, "a read of the store");
    return s[at];
}

static void wr(const rig *r, uint64_t at, uint8_t v)
{
    CHECK(uam_bus_write(uam_machine_bus(r->m), at, 1, UAM_ACC_LE, v) == UAM_OK, "a write");
}
static uint8_t rd(const rig *r, uint64_t at)
{
    uint64_t v = 0;
    CHECK(uam_bus_read(uam_machine_bus(r->m), at, 1, UAM_ACC_LE, &v) == UAM_OK, "a read");
    return (uint8_t)v;
}

static void cmd(const rig *r, const uint8_t *b, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        wr(r, REGS + 5, b[i]);
}
#define CMD(r, ...) cmd(r, (const uint8_t[]){ __VA_ARGS__ }, sizeof((const uint8_t[]){ __VA_ARGS__ }))

/* The result bytes, as one text ("40 01 00 .."). */
static const char *result(const rig *r)
{
    static char t[64];
    t[0] = 0;
    for (unsigned i = 0; i < 16 && (rd(r, REGS + 4) & 0xF0) == 0xD0; i++)
        snprintf(t + strlen(t), sizeof(t) - strlen(t), "%s%02x", i ? " " : "", rd(r, REGS + 5));
    return t;
}
#define RESULT(r, want, ...) do {                                          \
        const char *is_ = result(r);                                       \
        CHECK(!strncmp(is_, want, strlen(want)), __VA_ARGS__);             \
        if (strncmp(is_, want, strlen(want)))                              \
            fprintf(stderr, "    \"%s\", want \"%s\"\n", is_, want);       \
    } while (0)

/* Out of reset, data through the FIFO, both drives at cylinder 0 with their flags as they are. */
static void start(const rig *r)
{
    wr(r, REGS + 2, 0x0C);
    for (unsigned i = 0; i < 4; i++) {
        CMD(r, 0x08);
        RESULT(r, "c", "the reset interrupt");
    }
    CMD(r, 0x03, 0xDF, 0x03);
}

static bool changed(const rig *r, unsigned drive)
{
    wr(r, REGS + 2, (uint8_t)(0x0C | drive));
    return rd(r, DIR) & 0x80;
}
static void seek(const rig *r, unsigned drive, uint8_t cyl)
{
    CMD(r, 0x0F, (uint8_t)drive, cyl);
    CMD(r, 0x08);
    result(r);
}
static uint8_t st3(const rig *r, unsigned drive)
{
    CMD(r, 0x04, (uint8_t)drive);
    return (uint8_t)strtoul(result(r), NULL, 16);
}
/* READ or WRITE DATA of one sector, up to its data. */
static void ask(const rig *r, bool write, unsigned drive, uint8_t c, uint8_t h, uint8_t s)
{
    CMD(r, write ? 0x45 : 0x46, (uint8_t)(h << 2 | drive), c, h, s, 2, s, 0x1B, 0xFF);
}
static uint8_t take(const rig *r, unsigned n)
{
    const uint8_t first = rd(r, REGS + 5);
    for (unsigned i = 1; i < n; i++)
        rd(r, REGS + 5);
    return first;
}
static void give(const rig *r, uint8_t v, unsigned n)
{
    for (unsigned i = 0; i < n; i++)
        wr(r, REGS + 5, v);
}

static void step(const rig *r, uint64_t n) { uam_machine_run(r->m, n); }
/* Drive d to bd (NULL: empty), by a request of the run's. */
static void put(const rig *r, uam_media *d, uam_blockdev *bd)
{
    CHECK(uam_media_request(d, bd, 0) == UAM_OK, "asked for");
    step(r, 3);
    CHECK(uam_media_now(d) == bd, "made");
}

static uint64_t digest(const rig *r)
{
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(r->m, &s) == UAM_OK, "a snapshot: %s", uam_snapshot_error());
    const uint64_t d = uam_snapshot_digest(s);
    uam_snapshot_free(s);
    return d;
}

/* ---- declaring ------------------------------------------------------------------------------ */

#define REFUSED(expr, want, line) do {                                     \
        log_capture();                                                     \
        const uam_status st_ = (expr);                                     \
        const char *l_ = log_release();                                    \
        CHECK(st_ == (want) && strstr(l_, line), "%s: %s; wanted \"%s\", logged:\n%s", #expr, \
              uam_status_str(st_), line, l_);                              \
    } while (0)

static void test_declare(void)
{
    rig r = rig_open();
    uam_blockdev *red = disk(r.w, "red", 2880, 0), *odd = disk(r.w, "odd", 1000, 0);
    uam_blockdev *big = uam_blockdev_create_memory(r.w, "big", 720, 2048);
    uam_blockdev *late = disk(r.w, "late", 720, 0);
    CHECK(!strcmp(uam_media_name(r.a), "fdc.a") && !strcmp(uam_media_name(r.b), "fdc.b")
          && !uam_fdc_drive(r.fdc, 2), "two drives, a and b");
    REFUSED(uam_fdc_declare(r.fdc, 2, red, true), UAM_ERR_INVALID,
            "fdc: declaring red for drive 2: it has drives 0 and 1");
    REFUSED(uam_fdc_declare(r.fdc, 0, odd, true), UAM_ERR_INVALID,
            "fdc: declaring odd for drive 0: no floppy has its size");
    REFUSED(uam_fdc_declare(r.fdc, 0, big, true), UAM_ERR_INVALID, "fdc.a: big has sectors of 2048");
    REFUSED(uam_fdc_declare(r.fdc, 0, NULL, true), UAM_ERR_INVALID, "fdc.a: declaring ?");
    CHECK(uam_media_count(r.a) == 0 && uam_fdc_declare(r.fdc, 0, red, true) == UAM_OK, "declared");
    REFUSED(uam_fdc_declare(r.fdc, 1, red, true), UAM_ERR_INVALID, "is taken by main/fdc already");
    REFUSED(uam_fdc_declare(r.fdc, 0, late, true), UAM_ERR_INVALID, "red is");
    tm_sealed(r.m);
    REFUSED(uam_fdc_declare(r.fdc, 0, late, false), UAM_ERR_SEALED,
            "fdc.a: declaring late: the world is sealed");
    REFUSED(uam_media_request(r.a, late, 0), UAM_ERR_INVALID, "late");
    log_capture();
    const uam_status st = uam_media_change(r.a, NULL);   /* (in the log and in snapshots now) */
    const char *said = log_release();
    CHECK(st == UAM_OK && !*said, "a change after sealing is a change: %s", said);
    uam_world_free(r.w);
}

/* ---- changes -------------------------------------------------------------------------------- */

static void test_changes(void)
{
    char path[64];
    snprintf(path, sizeof(path), "%.40s/uam-test-fdc-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    int fd = mkstemp(path);
    CHECK(fd >= 0 && !ftruncate(fd, 720 * SS), "an image");
    close(fd);
    rig r = rig_open();
    uam_blockdev *red = disk(r.w, "red", 2880, 0x10), *blue = disk(r.w, "blue", 1440, 0x80);
    uam_blockdev *tab = uam_blockdev_open_file(r.w, "tab", path, SS, UAM_BLK_READONLY);
    CHECK(tab && uam_fdc_declare(r.fdc, 0, red, true) == UAM_OK
          && uam_fdc_declare(r.fdc, 0, blue, false) == UAM_OK
          && uam_fdc_declare(r.fdc, 0, tab, false) == UAM_OK, "three disks");
    tm_sealed(r.m);
    start(&r);
    CHECK(changed(&r, 0) && !changed(&r, 1), "power-on: a disk in shows as a change");
    seek(&r, 0, 0);
    CHECK(!changed(&r, 0), "a step clears it");
    ask(&r, false, 0, 0, 1, 1);
    CHECK(take(&r, SS) == 0x10 + 18, "red, 18 sectors a track");
    RESULT(&r, "44 80 00", "the end of the track");

    put(&r, r.a, blue);
    CHECK(changed(&r, 0) && !changed(&r, 1), "blue: the change shows, of that drive");
    CHECK(changed(&r, 0), "until a step");
    ask(&r, false, 0, 0, 1, 1);
    CHECK(take(&r, SS) == 0x80 + 9, "blue, 9 sectors a track");
    RESULT(&r, "44 80 00", "the end of the track");
    CMD(&r, 0x07, 0);
    CHECK(!changed(&r, 0), "a recalibration clears it");
    ask(&r, false, 0, 0, 0, 10);
    RESULT(&r, "40 04 00", "no sector 10 on blue");
    ask(&r, true, 0, 0, 0, 3);
    give(&r, 0x5A, SS);
    RESULT(&r, "40 80 00", "written");

    put(&r, r.a, NULL);
    CHECK(changed(&r, 0) && st3(&r, 0) == 0x30, "empty: no sides, no tab");
    seek(&r, 0, 0);
    CHECK(changed(&r, 0), "a step with no disk in clears nothing");
    ask(&r, false, 0, 0, 0, 1);
    RESULT(&r, "40 01 00", "a read of nothing");
    CMD(&r, 0x4A, 0);
    RESULT(&r, "40 01 00", "nor an address mark");
    CMD(&r, 0x4D, 0, 2, 9, 0x1B, 0xF6);
    RESULT(&r, "40 01 00", "nor anything to format");

    CHECK(uam_media_change(r.a, tab) == UAM_OK, "from outside");
    step(&r, 3);
    CHECK(uam_media_now(r.a) == tab && changed(&r, 0), "it shows as well");
    CHECK(st3(&r, 0) == 0x78, "two sides, write-protected");
    ask(&r, true, 0, 0, 0, 1);
    RESULT(&r, "40 02 00", "not writable");

    put(&r, r.a, blue);
    seek(&r, 0, 0);
    CHECK(st3(&r, 0) == 0x38, "no tab");
    ask(&r, false, 0, 0, 0, 3);
    CHECK(take(&r, SS) == 0x5A, "what was written stayed with blue");
    result(&r);
    put(&r, r.a, blue);
    CHECK(!changed(&r, 0), "the disk that is in, again: nothing");
    uam_machine_reset(r.m, 0x80000000u);
    CHECK(uam_media_now(r.a) == blue, "a reset moves no disk");
    start(&r);
    CHECK(changed(&r, 0), "and the drive tells of the one it finds");
    uam_world_free(r.w);
    unlink(path);
}

/* ---- under a transfer ----------------------------------------------------------------------- */

static void test_under_way(void)
{
    for (unsigned k = 0; k < 6; k++) {
        const bool write = k & 1, other = k >= 4, empty = k >= 2;
        rig r = rig_open();
        uam_blockdev *red = disk(r.w, "red", 2880, 0x10), *blue = disk(r.w, "blue", 1440, 0x80);
        uam_blockdev *one = disk(r.w, "one", 720, 0x40);
        CHECK(uam_fdc_declare(r.fdc, 0, red, true) == UAM_OK
              && uam_fdc_declare(r.fdc, 0, blue, false) == UAM_OK
              && uam_fdc_declare(r.fdc, 1, one, true) == UAM_OK, "disks");
        tm_sealed(r.m);
        start(&r);
        ask(&r, write, 0, 0, 0, 2);
        if (write)
            give(&r, 0x77, 100);
        else
            CHECK(take(&r, 100) == 0x11, "sector 2 of red");
        put(&r, other ? r.b : r.a, empty ? NULL : blue);
        if (other) {
            CHECK((rd(&r, REGS + 4) & 0xB0) == 0xB0, "%u: the transfer goes on", k);
            if (write)
                give(&r, 0x78, SS - 100);
            else
                take(&r, SS - 100);
            RESULT(&r, "40 80 00", "%u: to its end", k);
            CHECK(!write || (held(red, 1, 0) == 0x77 && held(red, 1, 511) == 0x78), "written");
        } else {
            RESULT(&r, "40 01 00", "%u: the command ends", k);
            CHECK(held(red, 1, 0) == 0x11 && held(blue, 1, 0) == 0x81, "%u: no disk is written", k);
            CHECK(rd(&r, REGS + 4) == 0x80 && changed(&r, 0), "%u: ready for the next", k);
        }
        uam_world_free(r.w);
    }
}

/* ---- snapshots ------------------------------------------------------------------------------ */

typedef struct disks { rig r; uam_blockdev *red, *blue, *one; } disks;

static disks disks_new(void)
{
    disks d = { .r = rig_open() };
    d.red = disk(d.r.w, "red", 2880, 0x10);
    d.blue = disk(d.r.w, "blue", 1440, 0x80);
    d.one = disk(d.r.w, "one", 720, 0x40);
    CHECK(uam_fdc_declare(d.r.fdc, 0, d.red, true) == UAM_OK
          && uam_fdc_declare(d.r.fdc, 0, d.blue, false) == UAM_OK
          && uam_fdc_declare(d.r.fdc, 1, d.one, true) == UAM_OK, "disks");
    tm_sealed(d.r.m);
    return d;
}

/* State k of a machine: red in, blue in and written to, both drives empty, a transfer from blue
 * under way with a change asked for. */
static void bring_to(const disks *d, unsigned k)
{
    start(&d->r);
    if (k == 1 || k == 3)
        put(&d->r, d->r.a, d->blue);
    if (k == 1) {
        seek(&d->r, 0, 0);
        ask(&d->r, true, 0, 0, 0, 3);
        give(&d->r, 0x5A, SS);
        result(&d->r);
    }
    if (k == 2) {
        put(&d->r, d->r.a, NULL);
        put(&d->r, d->r.b, NULL);
    }
    if (k == 3) {
        ask(&d->r, false, 0, 0, 0, 4);
        take(&d->r, 30);
        CHECK(uam_media_request(d->r.a, NULL, uam_clock_now(uam_machine_clock(d->r.m)) + 50)
              == UAM_OK, "a change asked for");
    }
}

/* What a guest sees of both drives from here on, a change that stands made. */
static const char *looks(const disks *d)
{
    static char t[256];
    const rig *r = &d->r;
    snprintf(t, sizeof(t), "dir %d %d msr %02x", changed(r, 0), changed(r, 1), rd(r, REGS + 4));
    step(r, 100);
    snprintf(t + strlen(t), sizeof(t) - strlen(t), " later %d msr %02x", changed(r, 0),
             rd(r, REGS + 4));
    snprintf(t + strlen(t), sizeof(t) - strlen(t), " [%s]", result(r));
    CMD(r, 0x03, 0xDF, 0x03);
    snprintf(t + strlen(t), sizeof(t) - strlen(t), " st3 %02x %02x", st3(r, 0), st3(r, 1));
    ask(r, false, 0, 0, 0, 3);
    if ((rd(r, REGS + 4) & 0x20))
        snprintf(t + strlen(t), sizeof(t) - strlen(t), " data %02x", take(r, SS));
    snprintf(t + strlen(t), sizeof(t) - strlen(t), " [%s]", result(r));
    return t;
}

static void test_snapshots(void)
{
    static const char *const want[4] = {
        "dir 1 1 msr 80 later 1 msr 80 [] st3 38 39 data 12 [40 80 00 01 00 01 02]",
        "dir 0 1 msr 80 later 0 msr 80 [] st3 38 39 data 5a [40 80 00 01 00 01 02]",
        "dir 1 1 msr 80 later 1 msr 80 [] st3 30 31 [40 01 00 00 00 03 02]",
        "dir 1 1 msr f0 later 1 msr d0 [40 01 00 00 00 04 02] st3 30 39 [40 01 00 00 00 03 02]",
    };
    for (unsigned from = 0; from < 4; from++) {
        disks d = disks_new();
        bring_to(&d, from);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(d.r.m, &s) == UAM_OK, "taken: %s", uam_snapshot_error());
        const uam_blockdev *a = uam_media_now(d.r.a), *b = uam_media_now(d.r.b);
        const uint64_t at = uam_snapshot_digest(s);
        const char *is = looks(&d);
        CHECK(!strcmp(is, want[from]), "state %u: %s", from, is);
        const uint64_t end = digest(&d.r);
        CHECK(uam_snapshot_restore(d.r.m, s) == UAM_OK && digest(&d.r) == at
              && uam_media_now(d.r.a) == a && uam_media_now(d.r.b) == b, "%u: as it was", from);
        is = looks(&d);
        CHECK(!strcmp(is, want[from]) && digest(&d.r) == end, "%u, restored: %s", from, is);
        for (unsigned over = 0; over < 5; over++) {   /* other machines, in every state, and new */
            disks o = disks_new();
            if (over < 4)
                bring_to(&o, over);
            CHECK(uam_snapshot_restore(o.r.m, s) == UAM_OK && digest(&o.r) == at, "%u over %u: %s",
                  from, over, uam_snapshot_error());
            CHECK(uam_media_now(o.r.a) == (a == d.red ? o.red : a == d.blue ? o.blue : NULL)
                  && uam_media_now(o.r.b) == (b ? o.one : NULL), "%u over %u: its disks", from, over);
            is = looks(&o);
            CHECK(!strcmp(is, want[from]) && digest(&o.r) == end, "%u over %u: %s", from, over, is);
            uam_world_free(o.r.w);
        }
        uam_snapshot_free(s);
        uam_world_free(d.r.w);
    }
}

/* ---- the bytes ------------------------------------------------------------------------------ */

/* The controller's own part: 32 flags and registers, the command, the results, the place in the
 * sector buffer and the buffer, the line; a length of 8 before each array. */
#define OWN (8 + 32 + 8 + 9 + 8 + 10 + 4 + 8 + 512 + 1)

/* What save writes, between two marks. */
static uint8_t *saved(uam_brick *b, uam_blockdev *bd, size_t *len)
{
    uam_state_writer *w = uam_state_writer_new(NULL);
    uam_state_begin(w, "x");
    size_t from, to;
    uam_state_writer_data(w, &from);
    if (b)
        b->type->save(b, w);
    else
        uam_blockdev_save(bd, w);
    const uint8_t *data = uam_state_writer_data(w, &to);
    uint8_t *v = malloc(to - from + 1);
    memcpy(v, data + from, to - from);
    *len = to - from;
    uam_state_end(w);
    uam_state_writer_free(w);
    return v;
}

static void test_bytes(void)
{
    char path[64];
    snprintf(path, sizeof(path), "%.40s/uam-test-fdc-XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    int fd = mkstemp(path);
    CHECK(fd >= 0 && !ftruncate(fd, 2880 * SS), "an image");
    close(fd);
    uint8_t *none = NULL;
    size_t n_none = 0;
    /* no disk; one in a, volatile, read-only and written through; one in b; one in each */
    for (unsigned k = 0; k < 6; k++) {
        rig r = rig_open();
        const unsigned flags = k == 2 ? UAM_BLK_READONLY : k == 3 ? UAM_BLK_WRITE_THROUGH : 0;
        uam_blockdev *bd[2] = { NULL, NULL };
        for (unsigned i = 0; i < 2; i++)
            if (i ? k >= 4 : k && k != 4) {
                bd[i] = uam_blockdev_open_file(r.w, i ? "two" : "one", path, SS, flags);
                CHECK(uam_fdc_declare(r.fdc, i, bd[i], true) == UAM_OK, "a disk");
            }
        tm_sealed(r.m);
        start(&r);
        for (unsigned i = 0; i < 2; i++)   /* (the change flags down) */
            seek(&r, i, 0);
        uint8_t one[SS];
        memset(one, 0x33, SS);
        for (unsigned i = 0; i < 2; i++)
            if (bd[i] && !flags)
                CHECK(uam_blockdev_write(bd[i], 7 + i, one, 1) == UAM_OK, "written to");
        size_t n, at = OWN;
        uint8_t *v = saved(&r.fdc->brick, NULL, &n);
        if (!k) {
            none = v;
            n_none = n;
            CHECK(n == OWN, "no disk: the controller alone: %zu", n);
        } else {
            CHECK(n >= OWN && !memcmp(v, none, n_none), "%u: the controller's own part", k);
            for (unsigned i = 0; i < 2; i++) {
                size_t len = 0;
                uint8_t *s = bd[i] ? saved(NULL, bd[i], &len) : NULL;
                CHECK(at + len <= n && (!len || !memcmp(v + at, s, len)), "%u: store %u", k, i);
                at += len;
                free(s);
            }
            CHECK(at == n, "%u: and nothing else: %zu of %zu", k, at, n);
            CHECK(!flags || n == OWN, "%u: a store that keeps nothing in memory adds nothing", k);
            free(v);
        }
        uam_world_free(r.w);
    }
    free(none);

    /* A read-only disk alone in a, two in b: each reads its own part back. */
    for (unsigned k = 0; k < 4; k++) {
        rig r = rig_open();
        uam_blockdev *ro = uam_blockdev_open_file(r.w, "ro", path, SS, UAM_BLK_READONLY);
        uam_blockdev *x = disk(r.w, "x", 720, 1), *y = disk(r.w, "y", 1440, 2);
        CHECK(uam_fdc_declare(r.fdc, 0, ro, true) == UAM_OK && uam_fdc_declare(r.fdc, 1, x, true)
              == UAM_OK && uam_fdc_declare(r.fdc, 1, y, false) == UAM_OK, "three disks");
        tm_sealed(r.m);
        put(&r, r.a, k & 1 ? NULL : ro);
        put(&r, r.b, k & 2 ? y : x);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(r.m, &s) == UAM_OK, "taken");
        put(&r, r.a, k & 1 ? ro : NULL);
        put(&r, r.b, NULL);
        CHECK(uam_snapshot_restore(r.m, s) == UAM_OK && digest(&r) == uam_snapshot_digest(s)
              && uam_media_now(r.a) == (k & 1 ? NULL : ro) && uam_media_now(r.b) == (k & 2 ? y : x),
              "%u: each drive as it was: %s", k, uam_snapshot_error());
        uam_snapshot_free(s);
        uam_world_free(r.w);
    }
    unlink(path);
}

int main(void)
{
    uam_log_set_threshold(UAM_LOG_ERROR);
    test_declare();
    test_changes();
    test_under_way();
    test_snapshots();
    test_bytes();
    printf("test_fdc: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
