/*
 * test_backends.c - Stream input (uam/backend.h): one way in, uam_stream_input, stamped with
 * the time on the clock of the machine whose device took the stream, and its observers;
 * what a stream holds undelivered saved with the machine ("backend/NAME", only when there is
 * something), a script's place mid-way with it, held input kept, and the refusals.
 *
 * The machine is an RV32 hart with RAM, a one-byte serial port on the console chardev and a test NIC
 * on a netdev. Its program copies every byte the serial port receives, and the first byte of
 * every frame the NIC receives, to an output buffer in RAM.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/backend.h"
#include "uam/blockdev.h"
#include "uam/boards.h"
#include "uam/host.h"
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

#define EQ64(got, want, what) do {                                         \
        uint64_t g_ = (got), w_ = (want);                                  \
        CHECK(g_ == w_, "%s: got 0x%llx want 0x%llx", what,                \
              (unsigned long long)g_, (unsigned long long)w_);             \
    } while (0)

/* ---- a NIC: one frame at a time --------------------------------------------------------- */

/* Register 0 reads 1 while it holds a frame; register 4 reads the frame's first byte and
 * lets it go, which takes the next queued one. */
typedef struct nic {
    uam_device  dev;
    uam_netdev *nd;
    bool        full;
    uint8_t     first;
} nic;

static bool nic_can(void *ctx) { return !((nic *)ctx)->full; }

static void nic_rx(void *ctx, const uint8_t *frame, size_t len)
{
    nic *n = ctx;
    n->full = true;
    n->first = len ? frame[0] : 0;
}

static uam_status nic_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    nic *n = UAM_CONTAINER_OF(d, nic, dev);
    if (off == 0) {
        *val = n->full;
    } else {
        *val = n->first;
        n->full = false;
        uam_netdev_accept_input(n->nd);
    }
    return UAM_OK;
}

static uam_status nic_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_OK;
}

static void nic_seal(uam_brick *b)
{
    nic *n = UAM_CONTAINER_OF(uam_device_of(b), nic, dev);
    uam_netdev_set_frontend(n->nd, nic_can, nic_rx, NULL, n);
}

static void nic_destroy(uam_brick *b)
{
    nic *n = UAM_CONTAINER_OF(uam_device_of(b), nic, dev);
    uam_netdev_set_frontend(n->nd, NULL, NULL, NULL, NULL);
}

static void nic_save(uam_brick *b, uam_state_writer *w)
{
    nic *n = UAM_CONTAINER_OF(uam_device_of(b), nic, dev);
    uam_state_put_bool(w, n->full);
    uam_state_put_u8(w, n->first);
}

static void nic_restore(uam_brick *b, uam_state_reader *r)
{
    nic *n = UAM_CONTAINER_OF(uam_device_of(b), nic, dev);
    n->full = uam_state_get_bool(r);
    n->first = uam_state_get_u8(r);
}

static const uam_device_ops nic_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,nic", .seal = nic_seal,
               .destroy = nic_destroy, .save = nic_save, .restore = nic_restore },
    .read = nic_read, .write = nic_write,
};

/* ---- a serial port: one byte at a time ------------------------------------------------------ */

/* Register 5 reads 1 while it holds a byte; register 0 reads the byte and lets it go, which
 * takes the next one from the chardev's ring. */
typedef struct serial {
    uam_device   dev;
    uam_chardev *cd;
    bool         full;
    uint8_t      byte;
} serial;

static size_t serial_can(void *ctx) { return !((serial *)ctx)->full; }

static void serial_rx(void *ctx, const uint8_t *buf, size_t len)
{
    serial *p = ctx;
    if (len) {
        p->full = true;
        p->byte = buf[0];
    }
}

static uam_status serial_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)size;
    serial *p = UAM_CONTAINER_OF(d, serial, dev);
    if (off == 5) {
        *val = p->full;
    } else if (off == 0) {
        *val = p->byte;
        p->full = false;
        uam_chardev_accept_input(p->cd);
    } else {
        *val = 0;
    }
    return UAM_OK;
}

static void serial_seal(uam_brick *b)
{
    serial *p = UAM_CONTAINER_OF(uam_device_of(b), serial, dev);
    uam_chardev_set_frontend(p->cd, serial_can, serial_rx, p);
}

static void serial_destroy(uam_brick *b)
{
    serial *p = UAM_CONTAINER_OF(uam_device_of(b), serial, dev);
    uam_chardev_set_frontend(p->cd, NULL, NULL, NULL);
}

static void serial_save(uam_brick *b, uam_state_writer *w)
{
    serial *p = UAM_CONTAINER_OF(uam_device_of(b), serial, dev);
    uam_state_put_bool(w, p->full);
    uam_state_put_u8(w, p->byte);
}

static void serial_restore(uam_brick *b, uam_state_reader *r)
{
    serial *p = UAM_CONTAINER_OF(uam_device_of(b), serial, dev);
    p->full = uam_state_get_bool(r);
    p->byte = uam_state_get_u8(r);
}

static const uam_device_ops serial_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,serial", .seal = serial_seal,
               .destroy = serial_destroy, .save = serial_save, .restore = serial_restore },
    .read = serial_read, .write = nic_write,
};

/* ---- the machine ------------------------------------------------------------------------- */

#define UART_BASE 0x10000000u
#define NIC_BASE  0x10001000u
#define RAM_BASE  0x80000000u
#define OUT_BASE  0x80010000u
#define OUT_REG   6u            /* t1: where the next byte goes */

static uint32_t rv_u(unsigned rd, uint32_t imm) { return (imm & 0xFFFFF000u) | rd << 7 | 0x37; }
static uint32_t rv_i(unsigned f3, unsigned op, unsigned rd, unsigned rs1, int32_t imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}
static uint32_t rv_sb(unsigned rs2, unsigned rs1, int32_t imm)
{
    uint32_t o = (uint32_t)imm;
    return ((o >> 5) & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | (o & 31) << 7 | 0x23;
}
static uint32_t rv_b(unsigned f3, unsigned rs1, unsigned rs2, int32_t off)
{
    uint32_t o = (uint32_t)off;
    return ((o >> 12) & 1) << 31 | ((o >> 5) & 0x3F) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12
         | ((o >> 1) & 0xF) << 8 | ((o >> 11) & 1) << 7 | 0x63;
}
static uint32_t rv_jal(unsigned rd, int32_t off)
{
    uint32_t o = (uint32_t)off;
    return ((o >> 20) & 1) << 31 | ((o >> 1) & 0x3FF) << 21 | ((o >> 11) & 1) << 20
         | ((o >> 12) & 0xFF) << 12 | rd << 7 | 0x6F;
}

/*
 *   0x00 lui  t0, UART         0x04 lui  t4, NIC          0x08 lui  t1, OUT
 * loop:
 *   0x0c lbu  t2, 5(t0)        LSR
 *   0x10 andi t2, t2, 1
 *   0x14 beq  t2, x0, nic
 *   0x18 lbu  t3, 0(t0)        RBR
 *   0x1c sb   t3, 0(t1)
 *   0x20 addi t1, t1, 1
 * nic:
 *   0x24 lw   t2, 0(t4)
 *   0x28 beq  t2, x0, loop
 *   0x2c lw   t3, 4(t4)
 *   0x30 sb   t3, 0(t1)
 *   0x34 addi t1, t1, 1
 *   0x38 jal  x0, loop
 */
static void load_program(uam_machine *m)
{
    const uint32_t prog[] = {
        rv_u(5, UART_BASE), rv_u(29, NIC_BASE), rv_u(6, OUT_BASE),
        rv_i(4, 0x03, 7, 5, 5), rv_i(7, 0x13, 7, 7, 1), rv_b(0, 7, 0, 0x24 - 0x14),
        rv_i(4, 0x03, 28, 5, 0), rv_sb(28, 6, 0), rv_i(0, 0x13, 6, 6, 1),
        rv_i(2, 0x03, 7, 29, 0), rv_b(0, 7, 0, 0x0c - 0x28),
        rv_i(2, 0x03, 28, 29, 4), rv_sb(28, 6, 0), rv_i(0, 0x13, 6, 6, 1),
        rv_jal(0, 0x0c - 0x38),
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(prog); i++) {
        uint8_t b[4] = { (uint8_t)prog[i], (uint8_t)(prog[i] >> 8), (uint8_t)(prog[i] >> 16),
                         (uint8_t)(prog[i] >> 24) };
        CHECK(uam_bus_load_bytes(uam_machine_bus(m), RAM_BASE + 4 * i, b, 4) == UAM_OK, "load");
    }
}

typedef struct rig {
    uam_machine *m;
    uam_chardev *cd;
    uam_netdev  *nd;
    serial      *uart;
    nic         *nic;
} rig;

/* The machine, its console (cd, opened by the caller in w as "console") and a NIC on
 * netdev "eth0", sealed at the program's start. */
static rig build(uam_world *w, uam_chardev *cd, bool jit)
{
    rig r = { .cd = cd };
    r.m = uam_machine_new(w, "main");
    CHECK(r.m && uam_machine_add_hart(r.m, "hart0", &uam_isa_rv32), "a machine");
    uam_machine_set_board_name(r.m, "backend-test");
    CHECK(uam_bus_map_ram(uam_machine_bus(r.m), "ram", RAM_BASE, 0x20000) == UAM_OK, "ram");
    load_program(r.m);
    r.nd = uam_netdev_null_create(w, "eth0");
    r.uart = uam_device_new(r.m, "serial0", sizeof(serial), &serial_ops);
    if (r.uart)
        r.uart->cd = cd;
    r.nic = uam_device_new(r.m, "nic0", sizeof(nic), &nic_ops);
    CHECK(r.nd && r.uart && r.nic, "the devices");
    r.nic->nd = r.nd;
    CHECK(uam_space_map_device(uam_machine_space(r.m), &r.uart->dev, UART_BASE, 8, NULL) == UAM_OK
          && uam_space_map_device(uam_machine_space(r.m), &r.nic->dev, NIC_BASE, 8, NULL) == UAM_OK,
          "mapped");
    tm_seal_at(r.m, RAM_BASE);
    if (jit)
        uam_machine_set_jit(r.m, true);
    return r;
}

/* What the program copied out so far. */
static size_t output(rig *r, char *buf, size_t cap)
{
    uint32_t end = (uint32_t)uam_cpu_reg_read(uam_machine_cpu(r->m, 0), OUT_REG * 4, 32);
    size_t n = end > OUT_BASE ? end - OUT_BASE : 0;
    if (n >= cap)
        n = cap - 1;
    const uam_region *ram = uam_bus_region(uam_machine_bus(r->m), "ram");
    memcpy(buf, ram->host + (OUT_BASE - RAM_BASE), n);
    buf[n] = 0;
    return n;
}

/* ---- stamped input, observers ------------------------------------------------------------ */

typedef struct seen {
    unsigned calls;
    uint64_t time;
    char     data[64];
    size_t   len;
    uam_backend *from;
} seen;

static void observe(void *ctx, uam_backend *b, uint64_t time, const uint8_t *data, size_t len)
{
    seen *s = ctx;
    s->calls++;
    s->time = time;
    s->from = b;
    s->len = len < sizeof(s->data) ? len : sizeof(s->data) - 1;
    memcpy(s->data, data, s->len);
    s->data[s->len] = 0;
}

/* Every byte and frame enters through uam_stream_input with the time of the taker's
 * machine; observers see what the stream takes, with that time, in the order added. */
static void test_stream_input(bool jit)
{
    const char *mode = jit ? "jit" : "interp";
    uam_world *w = uam_world_new();
    uam_chardev *cd = uam_chardev_null_create(w, "console");
    seen sc = { 0 }, sc2 = { 0 }, sn = { 0 };
    int id = cd ? uam_stream_add_observer(&cd->backend, observe, &sc) : -1;
    CHECK(id >= 0 && uam_stream_add_observer(&cd->backend, observe, &sc2) >= 0, "observers added");
    EQ64(uam_backend_now(&cd->backend), 0, "not taken: time 0");
    EQ64(uam_stream_input(&cd->backend, uam_backend_now(&cd->backend), "a", 1), 1, "queued");
    CHECK(sc.calls == 1 && sc.time == 0 && !strcmp(sc.data, "a") && sc.from == &cd->backend
          && sc2.calls == 1, "%s: both observers saw it, at 0", mode);

    rig r = build(w, cd, jit);
    CHECK(uam_stream_add_observer(&r.nd->backend, observe, &sn) >= 0, "a netdev observer");
    uam_machine_run(r.m, 500);
    char out[64];
    output(&r, out, sizeof(out));
    CHECK(!strcmp(out, "a"), "%s: the byte queued before sealing is delivered (%s)", mode, out);
    const uint64_t now = uam_clock_now(uam_machine_clock(r.m));
    CHECK(now > 0 && uam_backend_now(&cd->backend) == now && uam_backend_now(&r.nd->backend) == now,
          "%s: the time is the taker's machine's", mode);
    EQ64(uam_stream_input(&cd->backend, uam_backend_now(&cd->backend), "bc", 2), 2, "queued");
    CHECK(sc.calls == 2 && sc.time == now && !strcmp(sc.data, "bc"), "%s: stamped now", mode);
    uam_stream_remove_observer(&cd->backend, id);
    uam_stream_input(&cd->backend, now, "d", 1);
    CHECK(sc.calls == 2 && sc2.calls == 3, "%s: a removed observer is not called", mode);

    EQ64(uam_stream_input(&r.nd->backend, 1234, "xyz", 3), 3, "a frame");
    CHECK(sn.calls == 1 && sn.time == 1234 && !strcmp(sn.data, "xyz"), "%s: the frame seen", mode);
    static uint8_t big[UAM_NETDEV_MTU + 1];
    EQ64(uam_stream_input(&r.nd->backend, now, big, sizeof(big)), 0, "a frame too long");
    EQ64(sn.calls, 1, "a frame the line refuses is not seen");
    uam_machine_run(r.m, 500);
    output(&r, out, sizeof(out));
    CHECK(!strcmp(out, "abxcd"), "%s: delivered as without observers (%s)", mode, out);

    /* A full ring takes what fits, and observers see that much. */
    static uint8_t fill[UAM_CHARDEV_RXBUF + 10];
    memset(fill, 'f', sizeof(fill));
    size_t took = uam_stream_input(&cd->backend, now, fill, sizeof(fill));
    CHECK(took < sizeof(fill) && took > 0 && sc2.len == (took < 63 ? took : 63) && sc2.calls == 4,
          "%s: a full ring takes %zu, observers told so", mode, took);
    uam_world_free(w);
}

/* A store takes no input and no observer. */
static void test_store(void)
{
    char path[] = "/tmp/uam-test-backends-XXXXXX";
    int fd = mkstemp(path);
    static uint8_t img[1024];
    CHECK(fd >= 0 && write(fd, img, sizeof(img)) == (ssize_t)sizeof(img), "an image");
    if (fd >= 0)
        close(fd);
    uam_world *w = uam_world_new();
    uam_blockdev *bd = uam_blockdev_open_file(w, "disk", path, 512, UAM_BLK_READONLY);
    seen s = { 0 };
    CHECK(bd && uam_stream_add_observer(&bd->backend, observe, &s) < 0
          && uam_stream_input(&bd->backend, 0, "x", 1) == 0, "a store is no stream");
    uam_world_free(w);
    unlink(path);
}

/* Whether the file at path holds `len` bytes `b` at `off`. */
static bool file_has(const char *path, long off, const void *b, size_t len)
{
    uint8_t got[2048];
    FILE *f = fopen(path, "rb");
    const bool ok = f && len <= sizeof(got) && fseek(f, off, SEEK_SET) == 0
                    && fread(got, 1, len, f) == len && !memcmp(got, b, len);
    if (f)
        fclose(f);
    return ok;
}

/* A store in host memory: zeros until written, volatile, and what it refuses. */
static void test_memory(void)
{
    uam_world *w = uam_world_new();
    uam_blockdev *bd = uam_blockdev_create_memory(w, "mem", 1000, 1024);
    static uint8_t buf[70 * 1024], pat[1024];
    memset(buf, 0xFF, sizeof(buf));
    memset(pat, 0x5A, sizeof(pat));
    CHECK(bd && bd->sectors == 1000 && bd->sector_size == 1024
          && uam_backend_store_mode(&bd->backend) == UAM_STORE_VOLATILE, "volatile");
    if (!bd)
        return;
    CHECK(uam_blockdev_read(bd, 930, buf, 70) == UAM_OK, "read before a write");
    unsigned other = 0;
    for (size_t i = 0; i < sizeof(buf); i++)
        other += buf[i] != 0;
    CHECK(!other, "zeros: %u bytes are not", other);
    uint64_t a = 1, b = 2;
    CHECK(uam_blockdev_identity(bd, &a) == UAM_OK && uam_blockdev_write(bd, 999, pat, 1) == UAM_OK
          && uam_blockdev_write(bd, 63, pat, 1) == UAM_OK
          && uam_blockdev_identity(bd, &b) == UAM_OK && a == b, "the zeros are its identity");
    CHECK(uam_blockdev_read(bd, 990, buf, 10) == UAM_OK && buf[8 * 1024] == 0
          && !memcmp(buf + 9 * 1024, pat, 1024), "the last sector");
    CHECK(uam_blockdev_read(bd, 991, buf, 10) != UAM_OK
          && uam_blockdev_write(bd, 1000, pat, 1) != UAM_OK, "beyond it");
    uam_blockdev *huge = uam_blockdev_create_memory(w, "huge", UINT64_C(1) << 33, 512);
    CHECK(huge && uam_blockdev_write(huge, (UINT64_C(1) << 33) - 1, pat, 1) == UAM_OK
          && uam_blockdev_read(huge, (UINT64_C(1) << 33) - 2, buf, 2) == UAM_OK && !buf[511]
          && buf[512] == 0x5A, "4 TiB, one written");
    CHECK(!uam_blockdev_create_memory(w, "z", 0, 512), "refused");
    CHECK(!uam_blockdev_create_memory(w, "z", 8, 100), "refused");
    CHECK(!uam_blockdev_create_memory(w, "z", 8, 0), "refused");
    CHECK(!uam_blockdev_create_memory(w, "z", 8, 65536), "refused");
    CHECK(!uam_blockdev_create_memory(w, "z", UINT64_MAX / 512, 512), "refused");
    CHECK(!uam_blockdev_create_memory(w, "mem", 8, 512), "refused");
    uam_world_free(w);
}

/* A store's modes: volatile unless asked, the file never changed; written through when
 * asked; read-only. Its identity: what it held when it was opened. */
static void test_store_modes(void)
{
    enum { SECTORS = 300, SS = 512 };
    char path[] = "/tmp/uam-test-stores-XXXXXX";
    int fd = mkstemp(path);
    static uint8_t img[SECTORS * SS + 100];   /* (a tail short of a sector: not the store's) */
    for (size_t i = 0; i < sizeof(img); i++)
        img[i] = (uint8_t)(i / SS + i);
    CHECK(fd >= 0 && write(fd, img, sizeof(img)) == (ssize_t)sizeof(img), "an image");
    if (fd >= 0)
        close(fd);
    uint8_t sec[SS], buf[4 * SS];
    memset(sec, 0xC7, sizeof(sec));
    uint64_t id = 0, id2 = 0;

    uam_world *w = uam_world_new();
    uam_blockdev *bd = uam_blockdev_open_file(w, "disk", path, SS, 0);
    CHECK(bd && bd->sectors == SECTORS
          && uam_backend_store_mode(&bd->backend) == UAM_STORE_VOLATILE, "volatile by default");
    CHECK(uam_blockdev_write(bd, 7, sec, 1) == UAM_OK && uam_blockdev_flush(bd) == UAM_OK,
          "a write is taken");
    CHECK(uam_blockdev_read(bd, 5, buf, 4) == UAM_OK && !memcmp(buf, img + 5 * SS, 2 * SS)
          && !memcmp(buf + 2 * SS, sec, SS) && !memcmp(buf + 3 * SS, img + 8 * SS, SS),
          "reads over the written sector and around it");
    CHECK(uam_blockdev_identity(bd, &id) == UAM_OK, "its identity, after a write");
    CHECK(uam_blockdev_write(bd, 8, sec, 1) == UAM_OK
          && uam_blockdev_identity(bd, &id2) == UAM_OK && id2 == id, "the same after another");
    uam_world_free(w);
    CHECK(file_has(path, 7 * SS, img + 7 * SS, 2 * SS), "the file is as it was");

    w = uam_world_new();
    bd = uam_blockdev_open_file(w, "other", path, SS, UAM_BLK_READONLY);
    CHECK(bd && uam_blockdev_write(bd, 7, sec, 1) == UAM_ERR_ILLEGAL, "read-only refuses writes");
    CHECK(uam_blockdev_identity(bd, &id2) == UAM_OK && id2 == id,
          "one image has one identity, whatever the mode and the name");
    uam_world_free(w);

    w = uam_world_new();
    bd = uam_blockdev_open_file(w, "disk", path, SS, UAM_BLK_WRITE_THROUGH);
    uam_blockdev *late = uam_blockdev_open_file(w, "late", path, SS, UAM_BLK_WRITE_THROUGH);
    CHECK(bd && late && uam_backend_store_mode(&bd->backend) == UAM_STORE_PERSISTENT,
          "written through when asked");
    CHECK(uam_blockdev_identity(bd, &id2) == UAM_OK && id2 == id, "its identity before a write");
    CHECK(uam_blockdev_write(bd, 7, sec, 1) == UAM_OK && file_has(path, 7 * SS, sec, SS),
          "a write reaches the file");
    CHECK(uam_blockdev_identity(bd, &id2) == UAM_OK && id2 == id, "the answer is kept");
    CHECK(uam_blockdev_write(late, 8, sec, 1) == UAM_OK
          && uam_blockdev_identity(late, &id2) == UAM_ERR_ILLEGAL,
          "asked after a write through: what it held is gone");
    uam_world_free(w);

    w = uam_world_new();
    bd = uam_blockdev_open_file(w, "disk", path, SS, 0);
    CHECK(bd && uam_blockdev_identity(bd, &id2) == UAM_OK && id2 != id,
          "another image, another identity");
    CHECK(truncate(path, 299 * SS) == 0, "a sector less");
    CHECK(!uam_blockdev_open_file(w, "both", path, SS, UAM_BLK_READONLY | UAM_BLK_WRITE_THROUGH),
          "read-only and written through: refused");
    CHECK(!uam_blockdev_open_file(w, "flag", path, SS, 1u << 2), "an unknown flag: refused");
    CHECK(!uam_blockdev_open_file(w, "none", "/nonexistent/image", SS, 0), "no file: refused");
    uam_blockdev *cut = uam_blockdev_open_file(w, "cut", path, SS, 0);
    CHECK(truncate(path, SS) == 0 && cut && uam_blockdev_identity(cut, &id2) == UAM_ERR_FAULT,
          "an image cut while it is open: reading it fails");
    uam_world_free(w);

    /* The board's option KEY-mode. */
    static const struct { const char *mode; uam_status st; uam_store_mode is; } modes[] = {
        { NULL, UAM_OK, UAM_STORE_VOLATILE },     { "volatile", UAM_OK, UAM_STORE_VOLATILE },
        { "rw", UAM_OK, UAM_STORE_PERSISTENT },   { "ro", UAM_OK, UAM_STORE_READ_ONLY },
        { "rwx", UAM_ERR_INVALID, 0 },
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(modes); i++) {
        w = uam_world_new();
        uam_machine *m = uam_machine_new(w, "main");
        const uam_board_option o[] = { { "disk", path }, { "disk-mode", modes[i].mode } };
        const uam_board_config cfg = { .options = o, .n_options = modes[i].mode ? 2 : 1 };
        bd = NULL;
        const uam_status st = uam_board_open_disk(m, &cfg, "disk", SS, &bd);
        CHECK(st == modes[i].st && !bd == (st != UAM_OK)
              && (!bd || uam_backend_store_mode(&bd->backend) == modes[i].is),
              "disk-mode %s", modes[i].mode ? modes[i].mode : "absent");
        uam_world_free(w);
    }
    unlink(path);
}

/* ---- queued input is state ----------------------------------------------------------------- */

/* More than the UART's FIFO holds. */
#define LONG "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz"

static char scratch[256];

static const char *snap_path(void)
{
    const char *d = getenv("TMPDIR");
    snprintf(scratch, sizeof(scratch), "%s/uam-test-backends-%d.snap", d && *d ? d : "/tmp",
             (int)getpid());
    return scratch;
}

/* Whether the saved snapshot s holds a record called `rec`. */
static bool holds(const uam_snapshot *s, const char *rec)
{
    const char *path = snap_path();
    bool found = false;
    if (uam_snapshot_save(s, path) == UAM_OK) {
        FILE *f = fopen(path, "rb");
        static char buf[1 << 22];
        size_t n = f ? fread(buf, 1, sizeof(buf), f) : 0;
        if (f)
            fclose(f);
        size_t k = strlen(rec);
        for (size_t i = 0; i + k <= n && !found; i++)
            found = !memcmp(buf + i, rec, k);
    }
    unlink(path);
    return found;
}

static void frames(rig *r, const char *firsts)
{
    for (const char *p = firsts; *p; p++)
        EQ64(uam_stream_input(&r->nd->backend, uam_backend_now(&r->nd->backend), p, 1), 1, "frame");
}

/* A string console half taken and frames queued: the snapshot holds both; a restore in the
 * same machine, and in another world whose console has no input of its own, finishes with
 * the output of the run that went on. */
static void test_queued(bool jit)
{
    const char *mode = jit ? "jit" : "interp";
    uam_world *w = uam_world_new();
    rig r = build(w, uam_chardev_buffer_create(w, "console", NULL, LONG, strlen(LONG)), jit);
    frames(&r, "123456789");
    uam_machine_run(r.m, 40);
    CHECK(r.cd->rx_len > 0 && r.cd->rx_len < strlen(LONG) && r.nd->q_len > 0,
          "%s: input half taken (%zu bytes, %u frames queued)", mode, r.cd->rx_len, r.nd->q_len);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(r.m, &s) == UAM_OK, "%s: take", mode);
    CHECK(holds(s, "backend/console") && holds(s, "backend/eth0"), "%s: both records", mode);
    uam_machine_run(r.m, 3000);
    char full[128], again[128];
    output(&r, full, sizeof(full));
    EQ64(strlen(full), strlen(LONG) + 9, "everything delivered");
    for (int i = 0; i < 2; i++) {
        CHECK(uam_snapshot_restore(r.m, s) == UAM_OK, "%s: restore", mode);
        uam_machine_run(r.m, 3000);
        output(&r, again, sizeof(again));
        CHECK(!strcmp(full, again), "%s: restored in place, the same output (%s, %s)", mode,
              full, again);
    }
    uam_world *w2 = uam_world_new();
    rig r2 = build(w2, uam_chardev_null_create(w2, "console"), !jit);
    CHECK(uam_snapshot_restore(r2.m, s) == UAM_OK, "%s: restored in another world", mode);
    uam_machine_run(r2.m, 3000);
    output(&r2, again, sizeof(again));
    CHECK(!strcmp(full, again), "%s: another world, the same output (%s, %s)", mode, full, again);
    uam_world_free(w2);
    uam_snapshot_free(s);
    uam_world_free(w);
}

/* Nothing queued: no record, the stream the snapshot saved before streams were state. */
static void test_nothing_queued(void)
{
    uam_world *w = uam_world_new();
    rig r = build(w, uam_chardev_null_create(w, "console"), false);
    uam_machine_run(r.m, 200);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(r.m, &s) == UAM_OK && !holds(s, "backend/"), "no record");
    uam_world *w2 = uam_world_new();
    rig r2 = build(w2, NULL, false);
    uam_machine_run(r2.m, 200);
    uam_snapshot *s2 = NULL;
    CHECK(uam_snapshot_take(r2.m, &s2) == UAM_OK, "take");
    CHECK(s && s2 && uam_snapshot_digest(s) == uam_snapshot_digest(s2),
          "the same state as a machine with no console at all");

    /* A restore of it empties a queue; a held stream keeps what it holds. */
    uam_stream_input(&r.cd->backend, 0, "zz", 2);
    frames(&r, "56");
    CHECK(uam_snapshot_restore(r.m, s) == UAM_OK && r.cd->rx_len == 0 && r.nd->q_len == 0,
          "restored without the record: emptied");
    uam_chardev_hold(r.cd, true);
    uam_stream_input(&r.cd->backend, 0, "hh", 2);
    uam_snapshot *sh = NULL;
    CHECK(uam_snapshot_take(r.m, &sh) == UAM_OK && !holds(sh, "backend/"),
          "held input is not the machine's: no record");
    CHECK(uam_snapshot_restore(r.m, s) == UAM_OK && r.cd->rx_len == 2, "held input kept");
    uam_snapshot_free(sh);
    uam_snapshot_free(s2);
    uam_snapshot_free(s);
    uam_world_free(w2);
    uam_world_free(w);
}

/* A snapshot that holds a queue goes only where the stream is: a world without it, with a
 * stream of the other class under the name, or with one no device takes, is refused by
 * name; held input follows what the snapshot queued. */
static void test_refusals(void)
{
    uam_world *w = uam_world_new();
    rig r = build(w, uam_chardev_buffer_create(w, "console", NULL, LONG, strlen(LONG)), false);
    uam_machine_run(r.m, 40);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(r.m, &s) == UAM_OK && holds(s, "backend/console") && r.cd->rx_len,
          "a queue saved");
    const size_t queued = r.cd->rx_len;

    uam_world *w2 = uam_world_new();
    rig r2 = build(w2, NULL, false);
    fprintf(stderr, "(expected snapshot errors follow)\n");
    CHECK(uam_snapshot_restore(r2.m, s) != UAM_OK && strstr(uam_snapshot_error(), "/console")
          && strstr(uam_snapshot_error(), "does not have"), "no such stream: %s",
          uam_snapshot_error());
    uam_world_free(w2);

    w2 = uam_world_new();
    uam_netdev *odd = uam_netdev_null_create(w2, "console");
    r2 = build(w2, NULL, false);
    CHECK(odd && uam_snapshot_restore(r2.m, s) != UAM_OK
          && strstr(uam_snapshot_error(), "/console is a netdev"), "another class: %s",
          uam_snapshot_error());
    uam_world_free(w2);

    w2 = uam_world_new();
    uam_chardev *idle = uam_chardev_null_create(w2, "console");
    r2 = build(w2, NULL, false);
    CHECK(idle && uam_snapshot_restore(r2.m, s) != UAM_OK
          && strstr(uam_snapshot_error(), "no device of machine main"), "not taken: %s",
          uam_snapshot_error());
    uam_world_free(w2);

    /* Held (a run that starts from the snapshot): its own input after the snapshot's. */
    w2 = uam_world_new();
    uam_chardev *mine = uam_chardev_buffer_create(w2, "console", NULL, "xyz", 3);
    uam_chardev_hold(mine, true);
    r2 = build(w2, mine, false);
    CHECK(uam_snapshot_restore(r2.m, s) == UAM_OK && mine->rx_len == queued + 3,
          "held: the snapshot's queue, then the run's own");
    uam_chardev_hold(mine, false);
    uam_machine_run(r2.m, 3000);
    char out[128];
    output(&r2, out, sizeof(out));
    CHECK(!strncmp(out, LONG, strlen(LONG)) && !strcmp(out + strlen(LONG), "xyz"),
          "delivered in that order (%s)", out);
    uam_world_free(w2);
    uam_snapshot_free(s);
    uam_world_free(w);
}

/* A script mid-way: its place is in the snapshot, and a restore puts it back, in the same
 * world and in another with the same script; another script, or none, is refused. */
static void test_script_place(void)
{
    static const uam_chardev_step steps[] = {
        { UAM_CHARDEV_SEND, "ab", 2 }, { UAM_CHARDEV_EXPECT, "go", 2 }, { UAM_CHARDEV_SEND, "cd", 2 },
    };
    uam_world *w = uam_world_new();
    rig r = build(w, uam_chardev_script_create(w, "console", NULL, steps, 3), false);
    uam_machine_run(r.m, 300);
    uam_chardev_write(r.cd, "g", 1);   /* the guest's output, half the prompt */
    uam_snapshot *s = NULL;
    CHECK(r.cd->rx_len == 0 && uam_snapshot_take(r.m, &s) == UAM_OK
          && holds(s, "backend/console"), "nothing queued, the script mid-way: a record");
    uam_chardev_write(r.cd, "o", 1);
    uam_machine_run(r.m, 300);
    char full[128], again[128];
    output(&r, full, sizeof(full));
    CHECK(!strcmp(full, "abcd"), "the script ran (%s)", full);
    CHECK(uam_snapshot_restore(r.m, s) == UAM_OK, "restore");
    uam_chardev_write(r.cd, "o", 1);
    uam_machine_run(r.m, 300);
    output(&r, again, sizeof(again));
    CHECK(!strcmp(again, "abcd"), "the script was put back: the prompt completes (%s)", again);

    uam_world *w2 = uam_world_new();
    uam_chardev *same = uam_chardev_script_create(w2, "console", NULL, steps, 3);
    uam_chardev_hold(same, true);
    rig r2 = build(w2, same, true);
    CHECK(same->rx_len == 2 && uam_snapshot_restore(r2.m, s) == UAM_OK && same->rx_len == 0,
          "the same script, held: put back, its own start dropped");
    uam_chardev_hold(same, false);
    uam_chardev_write(same, "o", 1);
    uam_machine_run(r2.m, 300);
    output(&r2, again, sizeof(again));
    CHECK(!strcmp(again, "abcd"), "another world: the same output (%s)", again);
    uam_world_free(w2);

    static const uam_chardev_step other[] = {
        { UAM_CHARDEV_SEND, "ab", 2 }, { UAM_CHARDEV_EXPECT, "go", 2 }, { UAM_CHARDEV_SEND, "ce", 2 },
    };
    w2 = uam_world_new();
    r2 = build(w2, uam_chardev_script_create(w2, "console", NULL, other, 3), false);
    fprintf(stderr, "(expected snapshot errors follow)\n");
    CHECK(uam_snapshot_restore(r2.m, s) != UAM_OK && strstr(uam_snapshot_error(), "/console")
          && strstr(uam_snapshot_error(), "another script"), "another script: %s",
          uam_snapshot_error());
    uam_world_free(w2);
    w2 = uam_world_new();
    r2 = build(w2, uam_chardev_null_create(w2, "console"), false);
    CHECK(uam_snapshot_restore(r2.m, s) != UAM_OK
          && strstr(uam_snapshot_error(), "(chardev-null) has no such source"), "no script: %s",
          uam_snapshot_error());
    uam_world_free(w2);
    uam_snapshot_free(s);
    uam_world_free(w);
}

int main(void)
{
    test_stream_input(false);
    test_stream_input(true);
    test_store();
    test_memory();
    test_store_modes();
    test_queued(false);
    test_queued(true);
    test_nothing_queued();
    test_refusals();
    test_script_place();
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
