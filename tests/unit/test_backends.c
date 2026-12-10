/*
 * test_backends.c - Stream input (uam/backend.h): one way in, uam_stream_input, stamped with
 * the time on the clock of the machine whose device took the stream, and its observers.
 *
 * The machine is an RV32 hart with RAM, a 16550 UART on the console chardev and a test NIC
 * on a netdev. Its program copies every byte the UART receives, and the first byte of
 * every frame the NIC receives, to an output buffer in RAM.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/backend.h"
#include "uam/blockdev.h"
#include "uam/dev/uart16550.h"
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
    uam_device  *uart;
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
    r.uart = uam_uart16550_create(r.m, "uart0", cd);
    r.nic = uam_device_new(r.m, "nic0", sizeof(nic), &nic_ops);
    CHECK(r.nd && r.uart && r.nic, "the devices");
    r.nic->nd = r.nd;
    CHECK(uam_space_map_device(uam_machine_space(r.m), r.uart, UART_BASE, 8, NULL) == UAM_OK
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

int main(void)
{
    test_stream_input(false);
    test_stream_input(true);
    test_store();
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
