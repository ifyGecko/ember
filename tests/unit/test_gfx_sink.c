/*
 * test_gfx_sink.c - Streams of 3D calls leaving a machine: the sinks (uam/gfx_sink.h), the class of
 * backend, and a device's capture (uam/dev/gfx_capture.h) with the tests' gfxtoy.
 *
 * The digest does not depend on how the bytes are cut; a file holds them. A pipe: a slow reader is
 * waited for and misses nothing; one that stops reading, or closes, ends the stream once, with a
 * warning, and nothing waits after it; opening waits for a reader, and gives up. The specs.
 *
 * A machine that writes a stream has the state, the DMA transfers and the time of one that does
 * not. A snapshot restored into the machine that ran on: one RESET, and the stream shows the frames
 * the machine shows. One device a stream, and no recorder watches one. A device that draws nothing
 * refuses the other's snapshot.
 */
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "test_machine.h"
#include "gfxtoy.h"
#include "uam/clock.h"
#include "uam/dev/gfx_capture.h"
#include "uam/gfx_ir.h"
#include "uam/isa/riscv.h"
#include "uam/record.h"
#include "uam/snapshot.h"
#include "uam/world.h"

static int n_checks, n_failed;

#define CHECK(cond, ...) do {                                  \
        n_checks++;                                            \
        if (!(cond)) {                                         \
            n_failed++;                                        \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                      \
            fputc('\n', stderr);                               \
        }                                                      \
    } while (0)
#define ULL(x) ((unsigned long long)(x))

static char dir_buf[4096];
static const char *in_dir(const char *name)
{
    static char path[4][4200];
    static unsigned k;
    k = (k + 1) % 4;
    snprintf(path[k], sizeof path[k], "%s/%s", dir_buf, name);
    return path[k];
}

/* What is refused is said in an error line, what is given up in a warning; those here are
 * expected. */
static void quiet(bool on) { uam_log_set_threshold(on ? (uam_log_level)-1 : UAM_LOG_WARN); }

static double seconds(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static uint8_t *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    uint8_t *b = malloc(1 << 22);
    *n = f ? fread(b, 1, 1 << 22, f) : 0;
    if (f)
        fclose(f);
    return b;
}

/* ---- the sinks ------------------------------------------------------------------------------ */

#define TOTAL 1000000u
static uint8_t bytes[TOTAL];

typedef struct reader {
    const char *path;
    size_t      stop;       /* after so many bytes: it closes, or with `hold` stays and reads no more */
    bool        slow, hold;
    int         late_ms;    /* it opens so late */
    atomic_bool leave;      /* set by the main thread while it waits */
    size_t      n;
    bool        same;
} reader;

static void nap(int ms)
{
    const struct timespec t = { ms / 1000, ms % 1000 * 1000000L };
    nanosleep(&t, NULL);
}

static void *read_it(void *ctx)
{
    reader *r = ctx;
    uint8_t buf[50000];
    nap(r->late_ms);
    const int fd = open(r->path, O_RDONLY);
    r->same = true;
    while (r->n < r->stop) {
        const size_t want = r->stop - r->n < sizeof buf ? r->stop - r->n : sizeof buf;
        const ssize_t n = read(fd, buf, want);
        if (n <= 0)
            break;
        r->same &= r->n + (size_t)n <= TOTAL && !memcmp(buf, bytes + r->n, (size_t)n);
        r->n += (size_t)n;
        if (r->slow)
            nap(15);
    }
    while (r->hold && !r->leave)
        nap(5);
    close(fd);
    return NULL;
}

/* The bytes, cut anyhow; whether the sink took them all. */
static bool pour(uam_gfx_sink *k)
{
    bool ok = true;
    for (size_t i = 0, n; i < TOTAL; i += n) {
        n = 1 + (i * 7919) % 30000;
        n = n < TOTAL - i ? n : TOTAL - i;
        ok = uam_gfx_sink_write(k, bytes + i, n);
        if (i % 3 == 0)
            ok &= uam_gfx_sink_flush(k);
    }
    return ok;
}

static void test_sinks(void)
{
    for (uint32_t i = 0; i < TOTAL; i++)
        bytes[i] = (uint8_t)(i * 2654435761u >> 13);
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_world *w = uam_machine_world(m);
    uint64_t n = 0, d = 0, d2 = 0;

    uam_gfx_sink *a = uam_gfx_sink_open(w, "a", "digest"), *b = uam_gfx_sink_open(w, "b", "digest");
    CHECK(a && b && uam_brick_gfx_sink(uam_world_find(w, "/a")) == a, "/a");
    CHECK(pour(a) && uam_gfx_sink_write(b, bytes, TOTAL), "digests");
    CHECK(uam_gfx_sink_digest_get(a, &n, &d) && n == TOTAL && uam_gfx_sink_digest_get(b, NULL, &d2)
          && d == d2, "one digest however it is cut");
    uam_gfx_sink_write(b, "", 1);
    uam_gfx_sink_digest_get(b, NULL, &d2);
    CHECK(d != d2, "a 0 more is another digest");
    CHECK(!uam_backend_live(&a->backend) && uam_stream_add_observer(&a->backend,
          (uam_stream_observer_fn)NULL, NULL) < 0 && !uam_stream_input(&a->backend, 0, "x", 1),
          "output only");
    CHECK(!uam_brick_gfx_sink(NULL) && !uam_gfx_sink_write(NULL, "x", 1) && !uam_gfx_sink_flush(NULL)
          && !uam_gfx_sink_digest_get(NULL, &n, &d), "none");

    uam_gfx_sink *f = uam_gfx_sink_file_create(w, "f", in_dir("bytes"));
    CHECK(f && pour(f) && !uam_gfx_sink_digest_get(f, &n, &d), "a file");
    uam_backend_close(&f->backend);
    size_t got;
    uint8_t *back = slurp(in_dir("bytes"), &got);
    CHECK(got == TOTAL && !memcmp(back, bytes, TOTAL), "the file holds them: %zu", got);
    free(back);

    const char *fifo = in_dir("fifo");
    char path[4200], spec[4300];
    snprintf(path, sizeof path, "%s", fifo);
    CHECK(mkfifo(path, 0600) == 0, "mkfifo");
    pthread_t th;

    /* slow, and late to open */
    reader slow = { .path = path, .stop = TOTAL + 1, .slow = true, .late_ms = 150 };
    pthread_create(&th, NULL, read_it, &slow);
    uam_gfx_sink *p = uam_gfx_sink_pipe_create(w, "p1", path, 20000);
    CHECK(p, "a reader that is late is waited for");
    if (p) {
        CHECK(pour(p) && !p->closed, "a slow reader is waited for");
        uam_backend_close(&p->backend);
    }
    pthread_join(th, NULL);
    CHECK(slow.n == TOTAL && slow.same, "it has them all: %zu", slow.n);

    quiet(true);
    /* one that stops reading */
    reader stuck = { .path = path, .stop = 100000, .hold = true };
    pthread_create(&th, NULL, read_it, &stuck);
    p = uam_gfx_sink_pipe_create(w, "p2", path, 400);
    CHECK(p, "open");
    if (p) {
        const double t0 = seconds();
        CHECK(!pour(p) && p->closed, "it is given up");
        const double t1 = seconds();
        CHECK(t1 - t0 >= 0.39, "after the time it has: %.2f s", t1 - t0);
        CHECK(!uam_gfx_sink_write(p, bytes, 10) && !uam_gfx_sink_flush(p), "for good");
        uam_backend_close(&p->backend);
    }
    stuck.leave = true;
    pthread_join(th, NULL);
    CHECK(stuck.same, "what it had was right");

    /* one that closes */
    reader gone = { .path = path, .stop = 100000 };
    pthread_create(&th, NULL, read_it, &gone);
    p = uam_gfx_sink_pipe_create(w, "p3", path, 20000);
    CHECK(p, "open");
    if (p) {
        const double t0 = seconds();
        CHECK(!pour(p) && p->closed && seconds() - t0 < 15, "it closed");
        uam_backend_close(&p->backend);
    }
    pthread_join(th, NULL);

    /* refused */
    CHECK(!uam_gfx_sink_pipe_create(w, "p4", path, 50), "no reader comes");
    CHECK(!uam_gfx_sink_pipe_create(w, "p4", in_dir("bytes"), 50), "a file is no FIFO");
    CHECK(!uam_gfx_sink_file_create(w, "p4", path), "a FIFO is no file");
    static const char *const bad[] = { "", "digest:", "file:", "pipe:", "window", "fd:1",
                                       "file:/nonexistent/x" };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(bad); i++)
        CHECK(!uam_gfx_sink_open(w, "p4", bad[i]), "'%s'", bad[i]);
    static const char *const times[] = { "0", "x", "", "-1", "5s", "100000" };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(times); i++) {
        snprintf(spec, sizeof spec, "pipe:%s,timeout=%s", path, times[i]);
        CHECK(!uam_gfx_sink_open(w, "p4", spec), "'%s'", spec);
    }
    CHECK(!uam_gfx_sink_open(w, "a", "digest"), "a name that is taken");
    quiet(false);
    tm_free(m);
}

/* ---- a device ------------------------------------------------------------------------------------- */

#define RAM_SIZE 0x100000u
#define TOY      0x10000000u
#define COLOR    0x10000u
#define CODE     0x60000u
#define VERTS    0x70000u

typedef struct rig {
    uam_machine *m;
    uam_device  *toy;
    uint8_t     *ram;
    uint64_t     dma;       /* a chain over the transfers */
} rig;

static void dma_observer(void *ctx, const uam_access *acc, const struct uam_region *region,
                         uint64_t addr, size_t len, bool is_write, uam_status st)
{
    rig *r = ctx;
    (void)acc; (void)region;
    const uint64_t v[] = { addr, len, is_write, (uint64_t)st };
    for (unsigned i = 0; i < 4; i++)
        r->dma = (r->dma ^ v[i]) * 0x100000001B3u;
}

static rig *rig_new(const char *sink, bool only)
{
    rig *r = calloc(1, sizeof *r);
    r->m = tm_new(&uam_isa_rv32);
    uam_space *s = uam_machine_space(r->m);
    uam_space_map_ram(s, "ram", 0, RAM_SIZE);
    uam_gfx_sink *k = sink ? uam_gfx_sink_open(uam_machine_world(r->m), "gfx", sink) : NULL;
    CHECK(!sink || k, "%s", sink);
    r->toy = test_gfxtoy_create(r->m, "gfxtoy", NULL, k, only);
    CHECK(!k || uam_backend_taker(&k->backend) == &r->toy->brick, "the device takes the stream");
    uam_space_map_device(s, r->toy, TOY, GFXTOY_SIZE, NULL);
    tm_seal_at(r->m, 0);
    r->ram = uam_bus_region(uam_machine_bus(r->m), "ram")->host;
    const uint32_t spin = 0x0000006Fu;
    memcpy(r->ram, &spin, 4);
    uam_space_add_dma_observer(s, dma_observer, r);
    return r;
}
static void rig_free(rig *r)
{
    tm_free(r->m);
    free(r);
}

static void wr(rig *r, uint32_t off, uint32_t v)
{
    uam_space_write(uam_machine_space(r->m), TOY + off, 4, UAM_ACC_LE, v);
}
static void go(rig *r, uint32_t command)
{
    uint64_t v = GFXTOY_BUSY;
    wr(r, GFXTOY_STATUS, GFXTOY_DONE | GFXTOY_ERROR);
    wr(r, GFXTOY_COMMAND, command);
    while (v & GFXTOY_BUSY) {
        uam_machine_set_max_time(r->m, uam_clock_now(uam_machine_clock(r->m)) + 50);
        uam_machine_run(r->m, 0);
        uam_space_read(uam_machine_space(r->m), TOY + GFXTOY_STATUS, 4, UAM_ACC_LE, &v);
    }
    CHECK(!(v & GFXTOY_ERROR), "command %u: an error", command);
}

static void set_up(rig *r)
{
    const uam_gfx_ins vp = { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .mask = 15,
        .src = { { .file = UAM_GFX_FILE_INPUT, .swz = UAM_GFX_XYZW } } };
    const uam_gfx_ins fp = { .op = UAM_GFX_OP_MOV, .file = UAM_GFX_FILE_OUTPUT, .mask = 15,
        .src = { { .file = UAM_GFX_FILE_CONST, .swz = UAM_GFX_XYZW } } };
    memcpy(r->ram + CODE, &vp, sizeof vp);      /* the tests' hosts are little-endian */
    memcpy(r->ram + CODE + 0x100, &fp, sizeof fp);
    wr(r, GFXTOY_COLOR_ADDR, COLOR);
    wr(r, GFXTOY_COLOR_PITCH, 256);
    wr(r, GFXTOY_COLOR_SIZE, GFXTOY_WH(64u, 48u));
    wr(r, GFXTOY_COLOR_FORMAT, GFXTOY_FMT(UAM_GFX_A8R8G8B8, UAM_GFX_LINEAR, 0));
    wr(r, GFXTOY_CLEAR_COLOR, 0xFF203040u);
    wr(r, GFXTOY_CLEAR_WHAT, 1);
    wr(r, GFXTOY_VERTEX_ADDR, VERTS);
    wr(r, GFXTOY_VERTEX_STRIDE, 16);
    wr(r, GFXTOY_VERTEX_COUNT, 3);
    wr(r, GFXTOY_INPUT(0), (uint32_t)UAM_GFX_V_F32 << 16 | 4u << 24);
    wr(r, GFXTOY_CODE_SIZE, 1);
    wr(r, GFXTOY_CODE_ADDR, CODE);
    go(r, GFXTOY_LOAD_VERTEX);
    wr(r, GFXTOY_CODE_ADDR, CODE + 0x100);
    go(r, GFXTOY_LOAD_FRAGMENT);
    go(r, GFXTOY_CLEAR);
}

/* A triangle more on what is there, in a colour and a place of its number; the picture shown. */
static uint64_t frame(rig *r, unsigned i)
{
    const float x = (float)(i * 7 % 10) / 10 - 0.8f, y = (float)(i * 3 % 10) / 10 - 0.8f;
    const float v[12] = { x, y, 0, 1, x + 0.9f, y, 0, 1, x, y + 0.9f, 0, 1 };
    const float c[4] = { (float)(i % 5) / 4, (float)(i % 3) / 2, (float)(i % 7) / 6, 1 };
    memcpy(r->ram + VERTS, v, sizeof v);
    for (unsigned k = 0; k < 4; k++) {
        uint32_t b;
        memcpy(&b, &c[k], 4);
        wr(r, GFXTOY_CONST(0) + 4 * k, b);
    }
    go(r, GFXTOY_DRAW);
    go(r, GFXTOY_PRESENT);
    uint64_t h = 0xCBF29CE484222325u;
    for (uint32_t k = 0; k < 64 * 48 * 4; k++)
        h = (h ^ r->ram[COLOR + k]) * 0x100000001B3u;
    return h;
}

static uint64_t digest(rig *r)
{
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(r->m, &s) == UAM_OK, "a snapshot");
    const uint64_t d = s ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    return d;
}

/* The frames a stream shows, as frame() hashes them. */
typedef struct replay {
    uam_gfx_reader *rd;
    uam_gfx        *g;
    uint64_t        hash[64];
    unsigned        n, resets;
} replay;
static void on_reset(void *ctx) { ((replay *)ctx)->resets++; }
static void on_clear(void *ctx, const uam_gfx_state *s, unsigned what, const float rgba[4], uint32_t zs)
{
    uam_gfx_clear(((replay *)ctx)->g, s, what, rgba, zs);
}
static void on_draw(void *ctx, const uam_gfx_state *s, const uam_gfx_program *vp,
                    const uam_gfx_program *fp, const uam_gfx_consts *k, const uam_gfx_draw_info *d)
{
    uam_gfx_draw(((replay *)ctx)->g, s, vp, fp, k, d, NULL);
}
static void on_present(void *ctx, uint64_t time, const uam_gfx_surface *s)
{
    replay *p = ctx;
    const uam_gfx_mem m = uam_gfx_reader_mem(p->rd);
    static uint8_t px[64 * 48 * 4];
    (void)time;
    CHECK(s->addr == COLOR && m.read(m.ctx, COLOR, px, sizeof px), "the shown surface");
    uint64_t h = 0xCBF29CE484222325u;
    for (uint32_t k = 0; k < sizeof px; k++)
        h = (h ^ px[k]) * 0x100000001B3u;
    if (p->n < 64)
        p->hash[p->n++] = h;
}
static replay play(const char *path)
{
    replay p = { 0 };
    size_t n;
    uint8_t *b = slurp(path, &n);
    p.rd = uam_gfx_reader_create(&(uam_gfx_player){ .ctx = &p, .reset = on_reset, .clear = on_clear,
        .draw = on_draw, .present = on_present });
    const uam_gfx_mem m = uam_gfx_reader_mem(p.rd);
    p.g = uam_gfx_create(&m);
    CHECK(uam_gfx_reader_feed(p.rd, b, n) == UAM_OK && uam_gfx_reader_ended(p.rd), "%s: %s", path,
          uam_gfx_reader_error(p.rd) ? uam_gfx_reader_error(p.rd) : "not ended");
    CHECK(!uam_gfx_reader_unknown(p.rd), "bytes it never gave");
    uam_gfx_destroy(p.g);
    uam_gfx_reader_destroy(p.rd);
    free(b);
    return p;
}

static void test_device(void)
{
    char spec[4300];
    snprintf(spec, sizeof spec, "file:%s", in_dir("a.gfx"));
    rig *r = rig_new(spec, false), *plain = rig_new(NULL, false);
    uint64_t want[64];
    unsigned n = 0;
    set_up(r);
    set_up(plain);
    for (unsigned i = 0; i < 10; i++) {
        want[n] = frame(r, i);
        CHECK(frame(plain, i) == want[n], "frame %u", i);
        n++;
    }
    CHECK(r->dma == plain->dma && r->dma, "the DMA transfers");
    CHECK(digest(r) == digest(plain), "the state");
    CHECK(uam_clock_now(uam_machine_clock(r->m)) == uam_clock_now(uam_machine_clock(plain->m)), "the time");

    /* On, back, and on another way: the reader's picture is the machine's. */
    uam_snapshot *s = NULL, *other = NULL;
    CHECK(uam_snapshot_take(r->m, &s) == UAM_OK, "a snapshot");
    for (unsigned i = 10; i < 16; i++)
        want[n++] = frame(r, i);
    for (unsigned k = 0; k < 2; k++) {      /* twice, and nothing in between: one RESET */
        uam_machine_set_max_time(r->m, 0);
        CHECK(uam_snapshot_restore(r->m, s) == UAM_OK, "restore");
    }
    for (unsigned i = 20; i < 26; i++) {
        want[n] = frame(r, i);
        CHECK(frame(plain, i) == want[n], "frame %u, restored", i);
        n++;
    }
    CHECK(digest(r) == digest(plain), "the state, restored");
    CHECK(uam_snapshot_take(plain->m, &other) == UAM_OK, "a snapshot of the other");
    CHECK(uam_snapshot_restore(r->m, other) == UAM_OK, "one of a machine with no stream fits");
    uam_snapshot_free(other);
    uam_snapshot_free(s);

    /* one device a stream */
    quiet(true);
    uam_gfx_sink *k = uam_brick_gfx_sink(uam_world_find(uam_machine_world(r->m), "/gfx"));
    CHECK(uam_gfx_capture_to(NULL, r->toy, uam_machine_space(r->m), k) == UAM_ERR_INVALID, "no context");
    uam_machine *m2 = tm_new(&uam_isa_rv32);
    CHECK(!test_gfxtoy_create(m2, "second", NULL, k, false), "a stream that is taken");
    tm_free(m2);
    quiet(false);
    rig_free(r);
    rig_free(plain);

    const replay p = play(in_dir("a.gfx"));
    CHECK(p.n == n && p.resets == 1, "%u frames of %u, %u resets", p.n, n, p.resets);
    for (unsigned i = 0; i < n && i < p.n; i++)
        CHECK(p.hash[i] == want[i], "frame %u of the stream", i);

    /* A device that draws nothing: the same pictures, in the reader. */
    snprintf(spec, sizeof spec, "file:%s", in_dir("b.gfx"));
    r = rig_new(spec, true);
    plain = rig_new(NULL, false);
    set_up(r);
    set_up(plain);
    n = 0;
    const uint64_t blank = frame(r, 0);
    want[n++] = frame(plain, 0);
    for (unsigned i = 1; i < 12; i++) {
        CHECK(frame(r, i) == blank, "it draws");
        want[n++] = frame(plain, i);
    }
    quiet(true);
    CHECK(uam_snapshot_take(plain->m, &s) == UAM_OK && uam_snapshot_restore(r->m, s) != UAM_OK,
          "it is another machine");
    uam_snapshot_free(s);
    quiet(false);
    rig_free(r);
    rig_free(plain);
    const replay q = play(in_dir("b.gfx"));
    CHECK(q.n == n && !q.resets, "%u frames of %u", q.n, n);
    for (unsigned i = 0; i < n && i < q.n; i++)
        CHECK(q.hash[i] == want[i], "frame %u, drawn by the reader alone", i);
}

/* A recorder does not watch one a device took: nothing enters it. */
static void test_recorder(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_world *w = uam_machine_world(m);
    uam_space *s = uam_machine_space(m);
    char spec[4300];
    snprintf(spec, sizeof spec, "file:%s", in_dir("c.gfx"));
    uam_space_map_ram(s, "ram", 0, RAM_SIZE);
    uam_gfx_sink *k = uam_gfx_sink_open(w, "gfx", spec);
    uam_space_map_device(s, test_gfxtoy_create(m, "gfxtoy", NULL, k, false), TOY, GFXTOY_SIZE, NULL);
    uam_recorder *rec = uam_world_add_recorder(w, "rec", "/dev/null");
    tm_seal_at(m, 0);
    CHECK(k && uam_backend_taker(&k->backend) && rec, "a stream that is taken, a recorder");
    quiet(true);
    CHECK(rec && k && uam_recorder_watch_all(rec) == 0
          && uam_recorder_watch(rec, &k->backend) != UAM_OK, "a recorder does not watch it");
    quiet(false);
    tm_free(m);
}

int main(void)
{
    const char *t = getenv("TMPDIR");
    snprintf(dir_buf, sizeof dir_buf, "%s/uam-gfx-sink-XXXXXX", t && *t ? t : "/tmp");
    if (!mkdtemp(dir_buf)) {
        perror(dir_buf);
        return 1;
    }
    test_sinks();
    test_device();
    test_recorder();
    static const char *const files[] = { "bytes", "fifo", "a.gfx", "b.gfx", "c.gfx" };
    for (unsigned i = 0; i < UAM_ARRAY_LEN(files); i++)
        unlink(in_dir(files[i]));
    rmdir(dir_buf);
    printf("test_gfx_sink: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed != 0;
}
