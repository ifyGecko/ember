/*
 * test_spu_mfc.c - The SPU's memory flow controller (devices/spu_mfc.c), driven through the
 * channels by instructions of spu_asm.h, on the interpreter and the JIT.
 *
 * What is expected is written out from the CBEA, Version 1.02 (sections 7, 9.1 to 9.4, 9.10,
 * 9.12), and uam/dev/spu_mfc.h where the CBEA leaves it open:
 *
 *   - every opcode of 16 bits: a command or not, for the SPU's queue and for the proxy one
 *   - gets and puts of every size with every modifier, wrapping the local store, across
 *     4 GiB, to and from a device; the parameters, which do not persist
 *   - each alignment and command error of Table 7-6, what a refusal holds up, and the ways on
 *   - tag status: mask, the three conditions, the count, cancelling, the event
 *   - lists: small elements, zero ones, stall and acknowledge, elements changed at a stall,
 *     what a fence, a barrier and another tag do behind a stalled one
 *   - the atomic commands: what loses a reservation and what does not, status and event
 *   - the storage control commands, sndsig, barrier, multisource synchronization
 *   - proxy commands: queue, tags, notices, one given from inside another's transfer; purge
 *   - a delay: to the tick, commands in order, a full queue that holds the SPU and its event
 *   - a RISC-V hart's lr/sc against a proxy command that completes between them
 *   - code: the SPU's and the other hart's, written by a get and a put
 *   - snapshots cut at every instruction and tick of a program, into the other backend
 *
 * All of it once more with the port end "map" joined to one that answers with the address
 * itself, a page at a time. Then, through a table of pages (tests/boards/iomap.c):
 *
 *   - misses at the first, a middle and the last page of a transfer, in a list, on each atomic
 *     command and on sdcrz: where, that nothing moved, what they hold up, and the ways on
 *   - a reservation held where the line lies: aliases, stores there, a page moved in between
 *   - a mapping changed between a command and its completion, which counts as it is then
 *   - a line in two answers, and an answer that breaks the port's contract
 *   - snapshots while the error stands
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_asm.h"
#include "test_machine.h"
#include "uam/clock.h"
#include "uam/dev/spu_mfc.h"
#include "uam/dma_map.h"
#include "uam/isa/riscv.h"
#include "uam/isa/spu.h"
#include "uam/snapshot.h"

#include "../boards/iomap.h"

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

#define EQ(got, want, what) do {                                           \
        uint64_t g_ = (got), w_ = (want);                                  \
        CHECK(g_ == w_, "%s: got 0x%llx want 0x%llx", what,                \
              (unsigned long long)g_, (unsigned long long)w_);             \
    } while (0)

#define LS_SIZE  0x40000u
#define CODE     0x100u
#define STEP     0x80u             /* where single instructions are put */
#define RAM_SIZE 0x10000u
#define REGS     0x20000u          /* the device in main storage */
#define LATE     0x30000u          /* RAM that is not there yet */
#define HIGH     UINT64_C(0xFFFFF000)   /* two pages, one on either side of 4 GiB */

enum { MSSYNC = 9, RD_MASK = 12, LSA = 16, EAH, EAL, SIZE, TAG, CMD, WR_MASK, UPDATE, STAT, STALL, ACK, ATOMIC };
enum { PUT = 0x20, GET = 0x40, B = 1, F = 2, L = 4, S = 8, R = 0x10, SNDSIG = 0xA0, GETLLAR = 0xD0, PUTLLC = 0xB4,
       PUTLLUC = 0xB0, PUTQLLUC = 0xB8, BARRIER = 0xC0, EIEIO = 0xC8, SYNC = 0xCC, SDCRZ = 0x89 };

static bool jit;   /* the backend under test */
static enum { MAP_OPEN, MAP_SAME, MAP_TABLE } map;   /* what "map" is joined to */

/* ---- a device in main storage, and the notices --------------------------------------------- */

typedef struct regs {
    uam_device dev;
    unsigned   n;                  /* accesses */
    uint64_t   off, val;           /* the last one's */
    unsigned   size;
    bool       write;
    uam_device *proxy_to;          /* a write at 0x80 gives this MFC a proxy command */
    uam_device *purge;             /* a write at 0x88 purges this one */
} regs;

static struct { unsigned error, proxy, start; uint64_t last_error, tags, last_start; uam_device *restart, *mend; } told;

static uam_status regs_read(uam_device *d, uint64_t off, unsigned size, uint64_t *v)
{
    regs *r = (regs *)d;
    r->n++;
    r->off = off; r->size = size; r->write = false;
    *v = UINT64_C(0x8899AABBCCDDEEFF) >> (64 - 8 * size);
    return UAM_OK;
}

static uam_status regs_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    regs *r = (regs *)d;
    r->n++;
    r->off = off; r->size = size; r->write = true; r->val = v;
    if (off == 0x80 && r->proxy_to) {
        const uam_spu_mfc_command c = { .opcode = GET, .tag = 9, .size = 16, .lsa = 0x9000, .ea = 0x900 };
        CHECK(uam_spu_mfc_proxy(r->proxy_to, &c), "a proxy command from inside a transfer");
    }
    if (off == 0x88 && r->purge)
        uam_spu_mfc_purge(r->purge);
    return UAM_OK;
}

static const uam_device_ops regs_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-regs", .flags = UAM_BRICK_STATELESS },
    .endian = UAM_ACC_BE, .read = regs_read, .write = regs_write,
};

static void on_error(void *ctx, uint64_t arg)
{
    told.error++;
    told.last_error = arg;
    if (told.restart)
        uam_spu_mfc_restart(told.restart, true);
    if (told.mend) {   /* the page that missed, at the frame of its own number, and on */
        const uam_spu_mfc_fault f = uam_spu_mfc_fault_of((uam_device *)ctx);
        test_iomap_set(told.mend, f.addr, f.addr & 0xF000, f.write ? TEST_IOMAP_WRITE : TEST_IOMAP_READ);
        uam_spu_mfc_restart((uam_device *)ctx, false);
    }
}
static void on_proxy(void *ctx, uint64_t arg) { (void)ctx; told.proxy++; told.tags = told.tags << 8 | arg; }
static void on_start(void *ctx, uint64_t arg) { (void)ctx; told.start++; told.last_start = arg; }
static const uam_port_notify_ops told_ops[3] = { { on_error }, { on_proxy }, { on_start } };

/* An address is its own translation, in pages of self.page bytes. */
static struct { uint32_t page, asks, bad; } self;
static bool map_same(void *ctx, const uam_dma_ask *ask, uam_dma_answer *out)
{
    (void)ctx;
    self.asks++;
    const uint32_t room = self.page - (uint32_t)(ask->addr & (self.page - 1));
    *out = (uam_dma_answer){ .paddr = ask->addr, .len = self.asks == self.bad ? 0 : ask->len < room ? ask->len : room };
    return true;
}
static const uam_port_dma_map_ops map_same_ops = { map_same };

/* ---- machines --------------------------------------------------------------------------------- */

typedef struct rig {
    uam_machine *m;
    uam_space   *main;
    uam_device  *mfc;
    regs        *r;
    uam_device  *iomap;
} rig;

static uam_hart *spu(const rig *t) { return uam_machine_hart(t->m, 0); }
static uint64_t now(const rig *t) { return uam_clock_now(uam_machine_clock(t->m)); }

/* An SPU with its MFC, main storage with a device in it, and with `riscv` a hart there. */
static rig rig_on(bool on_jit, const uam_spu_mfc_config *cfg, bool riscv)
{
    rig t = { .m = tm_new(&uam_isa_spu) };
    if (!t.m)
        exit(1);
    if (on_jit)
        CHECK(uam_machine_set_jit(t.m, true), "JIT");
    uam_space *ls = uam_machine_space(t.m);
    CHECK(uam_space_map_ram(ls, "ls", 0, LS_SIZE) == UAM_OK, "the local store");
    t.main = uam_space_new(t.m, "memory");
    const uam_map_attrs off = { .disabled = true };
    CHECK(uam_space_map_ram(t.main, "ram", 0, RAM_SIZE) == UAM_OK
          && uam_space_map_rom(t.main, "rom", RAM_SIZE, 0x1000, "ROM", 3) == UAM_OK
          && uam_space_map_ram(t.main, "high", HIGH, 0x2000) == UAM_OK
          && uam_space_map_ram_ex(t.main, "late", LATE, 0x1000, &off, NULL) == UAM_OK, "main storage");
    t.r = uam_device_new(t.m, "regs", sizeof(*t.r), &regs_ops);
    CHECK(t.r && uam_space_map_device(t.main, &t.r->dev, REGS, 0x100, NULL) == UAM_OK, "the device");
    uam_spu_mfc_config c = cfg ? *cfg : (uam_spu_mfc_config){ 0 };
    c.local = ls;
    c.main = t.main;
    if (!(t.mfc = uam_spu_mfc_create(t.m, "mfc", &c)))
        exit(1);
    uam_brick *n = tm_receiver(t.m, "told", NULL, NULL, 0);
    uam_port_offer_notify(n, "error", &told_ops[0], t.mfc);
    uam_port_offer_notify(n, "proxy", &told_ops[1], NULL);
    uam_port_offer_notify(n, "start", &told_ops[2], NULL);
    CHECK(uam_port_join_named(t.m, "hart0:mfc", "mfc:mfc") == UAM_OK
          && uam_port_join_named(t.m, "mfc:events", "hart0:events") == UAM_OK
          && uam_port_join_named(t.m, "mfc:error", "told:error") == UAM_OK
          && uam_port_join_named(t.m, "mfc:proxy", "told:proxy") == UAM_OK
          && uam_port_join_named(t.m, "mfc:start", "told:start") == UAM_OK, "join");
    uam_port_offer_dma_map(n, "same", &map_same_ops, NULL);
    CHECK((t.iomap = test_iomap_create(t.m, "iomap")) != NULL, "the table");
    if (map != MAP_OPEN)
        CHECK(uam_port_join_named(t.m, "mfc:map", map == MAP_SAME ? "told:same" : "iomap:dma-map") == UAM_OK, "join");
    self.page = 0x1000, self.asks = self.bad = 0;
    if (riscv) {
        uam_hart *h = uam_machine_add_hart(t.m, "hart1", &uam_isa_rv32);
        CHECK(h && uam_hart_set_space(h, t.main) == UAM_OK, "the other hart");
        uam_hart_set_reset_pc(h, 0x1000);
    }
    memset(&told, 0, sizeof(told));
    tm_seal_at(t.m, CODE);
    return t;
}
static rig rig_new(const uam_spu_mfc_config *cfg) { return rig_on(jit, cfg, false); }

static void ls_word(const rig *t, uint32_t a, uint32_t w)
{
    const uint8_t b[4] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w };
    CHECK(uam_space_load_bytes(uam_machine_space(t->m), a, b, 4) == UAM_OK, "a word at 0x%x", a);
}
static void main_word(const rig *t, uint64_t a, uint32_t w)   /* little-endian: for the RISC-V hart */
{
    const uint8_t b[4] = { (uint8_t)w, (uint8_t)(w >> 8), (uint8_t)(w >> 16), (uint8_t)(w >> 24) };
    CHECK(uam_space_load_bytes(t->main, a, b, 4) == UAM_OK, "a word at 0x%llx", (unsigned long long)a);
}

/* n bytes at a are the pattern of `seed`, each byte of its place. */
static uint8_t pat(unsigned seed, uint32_t i) { return (uint8_t)(seed * 37 + i * 11 + (i >> 8) * 5 + 1); }
static void fill(uam_space *s, uint64_t a, uint32_t n, unsigned seed)
{
    uint8_t *b = malloc(n + 1);
    for (uint32_t i = 0; i < n; i++)
        b[i] = pat(seed, i);
    CHECK(!n || uam_space_load_bytes(s, a, b, n) == UAM_OK, "fill");
    free(b);
}
static bool holds(uam_space *s, uint64_t a, uint32_t n, unsigned seed)
{
    uint8_t *b = malloc(n + 1);
    bool same = !n || uam_space_dma_read(s, NULL, a, b, n) == UAM_OK;
    for (uint32_t i = 0; i < n; i++)
        same &= b[i] == pat(seed, i);
    free(b);
    return same;
}
static uam_space *ls(const rig *t) { return uam_machine_space(t->m); }
static uint8_t byte(uam_space *s, uint64_t a)
{
    uint8_t b = 0;
    CHECK(uam_space_dma_read(s, NULL, a, &b, 1) == UAM_OK, "read a byte");
    return b;
}

static void step(const rig *t, uint32_t insn)
{
    ls_word(t, STEP, insn);
    uam_hart_set_pc(spu(t), STEP);
    EQ(uam_machine_run(t->m, 1), UAM_STOP_INSN_LIMIT, "one instruction");
    EQ(uam_hart_pc(spu(t)), STEP + 4, "done");
}
static uint32_t get(const rig *t, unsigned n) { return (uint32_t)uam_cpu_reg_read(uam_machine_cpu(t->m, 0), 16 * n + 12, 32); }
static void set(const rig *t, unsigned n, uint32_t v) { uam_cpu_reg_write(uam_machine_cpu(t->m, 0), 16 * n + 12, 32, v); }
static uint32_t rd(const rig *t, unsigned ch) { set(t, 60, 0x60606060); step(t, spu_rdch(60, (int)ch)); return get(t, 60); }
static uint32_t cnt(const rig *t, unsigned ch) { set(t, 61, 0x61616161); step(t, spu_rchcnt(61, (int)ch)); return get(t, 61); }
static void wr(const rig *t, unsigned ch, uint32_t v) { set(t, 62, v); step(t, spu_wrch(62, (int)ch)); }
static void wait_ticks(const rig *t, unsigned n) { while (n--) step(t, spu_nop(0)); }

/* A command: seven instructions, the last of them the one that gives it. */
static void cmd(const rig *t, unsigned op, uint32_t tag, uint32_t lsa, uint64_t ea, uint32_t size)
{
    wr(t, LSA, lsa);
    wr(t, EAH, (uint32_t)(ea >> 32));
    wr(t, EAL, (uint32_t)ea);
    wr(t, SIZE, size);
    wr(t, TAG, tag);
    wr(t, CMD, op);
}
/* The done tags of `mask`, asked for at once. */
static uint32_t tags(const rig *t, uint32_t mask) { wr(t, WR_MASK, mask); wr(t, UPDATE, 0); return rd(t, STAT); }
static uam_spu_mfc_fault fault(const rig *t) { return uam_spu_mfc_fault_of(t->mfc); }

/* ---- opcodes ------------------------------------------------------------------------------------ */

/* Tables 7-2 to 7-5: c the SPU's queue takes it, p the proxy one. */
static const struct { uint8_t op; bool c, p; } opcodes[] = {
    { 0x20, 1, 1 }, { 0x28, 0, 1 }, { 0x30, 1, 1 }, { 0x22, 1, 1 }, { 0x21, 1, 1 }, { 0x2A, 0, 1 }, { 0x29, 0, 1 },
    { 0x32, 1, 1 }, { 0x31, 1, 1 }, { 0x24, 1, 0 }, { 0x34, 1, 0 }, { 0x26, 1, 0 }, { 0x25, 1, 0 }, { 0x36, 1, 0 },
    { 0x35, 1, 0 }, { 0x40, 1, 1 }, { 0x48, 0, 1 }, { 0x42, 1, 1 }, { 0x41, 1, 1 }, { 0x4A, 0, 1 }, { 0x49, 0, 1 },
    { 0x44, 1, 0 }, { 0x46, 1, 0 }, { 0x45, 1, 0 }, { 0x80, 1, 1 }, { 0x81, 1, 1 }, { 0x89, 1, 1 }, { 0x8D, 1, 1 },
    { 0x8F, 1, 1 }, { 0xA0, 1, 1 }, { 0xA2, 1, 1 }, { 0xA1, 1, 1 }, { 0xC0, 1, 1 }, { 0xC8, 1, 1 }, { 0xCC, 1, 1 },
    { 0xD0, 1, 0 }, { 0xB4, 1, 0 }, { 0xB0, 1, 0 }, { 0xB8, 1, 0 },
};

static void test_opcodes(void)
{
    rig t = rig_new(NULL);
    unsigned n = 0;
    for (uint32_t op = 0; op < 0x10000; op += op < 0x200 ? 1 : 0x91) {
        bool c = false, p = false;
        for (unsigned i = 0; i < sizeof(opcodes) / sizeof(opcodes[0]); i++)
            if (opcodes[i].op == op)
                c = opcodes[i].c, p = opcodes[i].p;
        for (unsigned proxy = 0; proxy < 2; proxy++) {
            /* 4 bytes for a signal; nothing, or an empty list, for the rest */
            const uint32_t size = (op & ~3u) == SNDSIG ? 4 : 0;
            if (proxy) {
                const uam_spu_mfc_command q = { .opcode = (uint16_t)op, .size = size, .lsa = 0x3000, .ea = 0x3000 };
                CHECK(uam_spu_mfc_proxy(t.mfc, &q), "room");
            } else {
                cmd(&t, op | 0x12340000, 0, 0x3000, 0x3000, size);
            }
            const uam_spu_mfc_fault f = fault(&t);
            EQ(f.error, (proxy ? p : c) ? UAM_SPU_MFC_OK : UAM_SPU_MFC_BAD_OPCODE, "taken or not");
            if (f.error) {
                n++;
                CHECK(f.proxy == proxy && f.command.opcode == op && f.command.class_id == (proxy ? 0 : 0x1234),
                      "0x%x: the command refused", op);
                uam_spu_mfc_restart(t.mfc, true);
            }
            EQ(fault(&t).error, UAM_SPU_MFC_OK, "and on");
        }
        if (op == GETLLAR || op == PUTLLC || op == PUTLLUC)
            rd(&t, ATOMIC);
    }
    EQ(told.error, n, "each was told of");
    tm_free(t.m);
}

/* ---- gets and puts --------------------------------------------------------------------------------- */

static void test_transfers(void)
{
    rig t = rig_new(NULL);
    static const uint32_t sizes[] = { 0, 1, 2, 4, 8, 16, 48, 128, 0x1010, 0x4000 };
    static const uint8_t mods[] = { 0, B, F, R, R | B, R | F };
    for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++)
        for (unsigned k = 0; k < sizeof(mods); k++) {
            const uint32_t n = sizes[i], at = n && n < 16 ? 16 - n : 0;   /* the last place it may have */
            fill(ls(&t), 0x8000 + at - 1 + !at, n + 2, 1);
            fill(t.main, 0x4000, 0x4100, 2);
            fill(ls(&t), 0x8000 + at, n, 3 + k);
            cmd(&t, PUT | mods[k], k, 0x8000 + at, 0x4000 + at, n);
            CHECK(holds(t.main, 0x4000 + at, n, 3 + k), "put of %u", n);
            EQ(byte(t.main, 0x4000 + at + n), pat(2, at + n), "nothing behind it");
            CHECK(!at || byte(t.main, 0x4000 + at - 1) == pat(2, at - 1), "nor before it");
            if (mods[k] & R)
                continue;
            fill(ls(&t), 0x10000, 0x4100, 9);
            cmd(&t, GET | mods[k], k, 0x10000 + at, 0x4000 + at, n);
            CHECK(holds(ls(&t), 0x10000 + at, n, 3 + k), "get of %u", n);
            EQ(byte(ls(&t), 0x10000 + at + n), pat(9, at + n), "nothing behind it");
            EQ(tags(&t, 1u << k), 1u << k, "done");
        }
    EQ(fault(&t).error, UAM_SPU_MFC_OK, "all of them right");

    /* the end of the local store, and addresses past it */
    fill(t.main, 0x100, 0x40, 20);
    cmd(&t, GET, 0, LS_SIZE - 0x20, 0x100, 0x40);
    uint8_t a[0x20], b[0x20];
    uam_space_dma_read(ls(&t), NULL, LS_SIZE - 0x20, a, 0x20);
    uam_space_dma_read(ls(&t), NULL, 0, b, 0x20);
    CHECK(a[0] == pat(20, 0) && a[0x1F] == pat(20, 0x1F) && b[0] == pat(20, 0x20) && b[0x1F] == pat(20, 0x3F), "wraps");
    cmd(&t, GET, 0, 0xFFF45000, 0x100, 0x40);
    CHECK(holds(ls(&t), 0x5000, 0x40, 20), "modulo its size");

    /* 64 bits of effective address, and the high half is not kept */
    fill(ls(&t), 0x6000, 0x100, 21);
    cmd(&t, PUT, 0, 0x6000, HIGH + 0xF80, 0x100);
    CHECK(holds(t.main, HIGH + 0xF80, 0x100, 21), "across 4 GiB");
    main_word(&t, 0x20, 0x11223344);
    main_word(&t, UINT64_C(0x100000020), 0x55667788);
    cmd(&t, GET, 0, 0x7000, UINT64_C(0x100000020), 4);
    EQ(byte(ls(&t), 0x7000), 0x88, "above");
    wr(&t, LSA, 0x7000), wr(&t, EAL, 0x20), wr(&t, SIZE, 4), wr(&t, TAG, 0), wr(&t, CMD, GET);
    EQ(byte(ls(&t), 0x7000), 0x44, "and below, with no MFC_EAH");
    wr(&t, EAL, 0x20), wr(&t, CMD, GET);
    EQ(byte(ls(&t), 0x7000), 0x44, "no size either: nothing is moved");
    EQ(fault(&t).error, UAM_SPU_MFC_OK, "which is no error");

    /* a device: one access, big-endian; ROM is read */
    for (unsigned n = 1; n <= 8; n *= 2) {
        t.r->n = 0;
        cmd(&t, GET, 0, 0x7008, REGS + 8, n);
        CHECK(t.r->n == 1 && t.r->size == n && t.r->off == 8 && !t.r->write, "one read of %u", n);
        EQ(byte(ls(&t), 0x7008), 0x88, "its first byte");
        EQ(byte(ls(&t), 0x7008 + n - 1), 0x88 + 0x11 * (n - 1), "and its last");
        t.r->n = 0;
        cmd(&t, PUT, 0, 0x7008, REGS + 0x18, n);
        CHECK(t.r->n == 1 && t.r->size == n && t.r->off == 0x18 && t.r->write, "one write of %u", n);
        EQ(t.r->val, UINT64_C(0x8899AABBCCDDEEFF) >> (64 - 8 * n), "the value");
    }
    cmd(&t, GET, 0, 0x7000, RAM_SIZE, 16);
    EQ(byte(ls(&t), 0x7000), 'R', "ROM");
    tm_free(t.m);
}

/* ---- errors --------------------------------------------------------------------------------------------- */

static void test_errors(void)
{
    static const struct { uint32_t op, tag, lsa; uint64_t ea; uint32_t size; uam_spu_mfc_error e; } bad[] = {
        { GET, 32, 0x1000, 0x1000, 16, UAM_SPU_MFC_BAD_TAG },
        { PUT, 0x80000001, 0x1000, 0x1000, 16, UAM_SPU_MFC_BAD_TAG },
        { BARRIER, 32, 0, 0, 0, UAM_SPU_MFC_BAD_TAG },
        { GET, 1, 0x1000, 0x1000, 3, UAM_SPU_MFC_BAD_SIZE },
        { GET, 1, 0x1000, 0x1000, 24, UAM_SPU_MFC_BAD_SIZE },
        { PUT, 1, 0x1000, 0x1000, 0x4010, UAM_SPU_MFC_BAD_SIZE },
        { PUT, 1, 0x1000, 0x1000, 0x80000010, UAM_SPU_MFC_BAD_SIZE },
        { SNDSIG, 1, 0x1000, 0x1000, 8, UAM_SPU_MFC_BAD_SIZE },
        { SNDSIG | B, 1, 0x1000, 0x1000, 0, UAM_SPU_MFC_BAD_SIZE },
        { SDCRZ, 1, 0, 0x1000, 0x4001, UAM_SPU_MFC_BAD_SIZE },
        { GET | L, 1, 0x1000, 0x1000, 12, UAM_SPU_MFC_BAD_SIZE },
        { PUT | L, 1, 0x1000, 0x1000, 0x4008, UAM_SPU_MFC_BAD_SIZE },
        { GET, 1, 0x1001, 0x1001, 2, UAM_SPU_MFC_BAD_LSA },
        { GET, 1, 0x1002, 0x1002, 4, UAM_SPU_MFC_BAD_LSA },
        { PUT, 1, 0x1004, 0x1004, 8, UAM_SPU_MFC_BAD_LSA },
        { PUT, 1, 0x1008, 0x1008, 16, UAM_SPU_MFC_BAD_LSA },
        { GET | L, 1, 0x1000, 0x1004, 8, UAM_SPU_MFC_BAD_LSA },        /* the list's address */
        { GET, 1, 0x1000, 0x1004, 4, UAM_SPU_MFC_BAD_EA },
        { PUT, 1, 0x1000, 0x1008, 16, UAM_SPU_MFC_BAD_EA },
        { SNDSIG, 1, 0x1008, 0x1000, 4, UAM_SPU_MFC_BAD_EA },
        { GET, 1, 0x1000, 0x18000, 16, UAM_SPU_MFC_NO_STORAGE },
        { GET, 1, 0x1000, 0x18000, 4, UAM_SPU_MFC_NO_STORAGE },
        { PUT, 1, 0x1000, UINT64_C(0x500000000), 16, UAM_SPU_MFC_NO_STORAGE },
        { PUT, 1, 0x1000, RAM_SIZE, 4, UAM_SPU_MFC_NO_STORAGE },       /* ROM */
        { PUT, 1, 0x1000, REGS, 16, UAM_SPU_MFC_NO_STORAGE },          /* too much for a device */
        { GETLLAR, 0, 0x1000, 0x18000, 0, UAM_SPU_MFC_NO_STORAGE },
        { PUTLLUC, 0, 0x1000, REGS, 0, UAM_SPU_MFC_NO_STORAGE },
        { PUTQLLUC, 1, 0x1000, 0x18000, 0, UAM_SPU_MFC_NO_STORAGE },
        { SDCRZ, 1, 0, 0x18000, 1, UAM_SPU_MFC_NO_STORAGE },
    };
    for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        rig t = rig_new(NULL);
        t.r->n = 0;
        cmd(&t, bad[i].op, bad[i].tag, bad[i].lsa, bad[i].ea, bad[i].size);
        const uam_spu_mfc_fault f = fault(&t);
        CHECK(f.error == bad[i].e, "error %u: %s, not %s", i, uam_spu_mfc_error_name(f.error),
              uam_spu_mfc_error_name(bad[i].e));
        CHECK(told.error == 1 && told.last_error == bad[i].e && !f.proxy, "told of");
        CHECK(f.command.opcode == bad[i].op && f.command.tag == bad[i].tag && f.command.lsa == bad[i].lsa
              && f.command.size == bad[i].size && !t.r->n, "error %u: the command", i);
        EQ(cnt(&t, CMD), 15, "it keeps its place");
        /* others are taken, and wait: another tag's, a proxy one, an atomic one */
        cmd(&t, GET, 5, 0x2000, 0x100, 16);
        cmd(&t, PUTLLC, 0, 0x2000, 0x100, 0);
        const uam_spu_mfc_command p = { .opcode = GET, .tag = 6, .size = 16, .lsa = 0x2000, .ea = 0x100 };
        CHECK(uam_spu_mfc_proxy(t.mfc, &p), "a proxy command");
        EQ(cnt(&t, CMD), 13, "queued");
        EQ(cnt(&t, ATOMIC), 0, "the atomic one is not done");
        EQ(tags(&t, 1u << 5 | 1u << 7), 1u << 7, "nor is the get");
        EQ(uam_spu_mfc_proxy_tags(t.mfc), 1u << 6, "nor the proxy one");
        uam_spu_mfc_restart(t.mfc, false);
        EQ(told.error, 2, "tried again, refused again");
        uam_spu_mfc_restart(t.mfc, true);
        EQ(fault(&t).error, UAM_SPU_MFC_OK, "dropped");
        EQ(cnt(&t, CMD), 16, "all done");
        EQ(rd(&t, ATOMIC), 1, "the atomic one too");
        EQ(tags(&t, UINT32_MAX), UINT32_MAX, "every tag");
        CHECK(!uam_spu_mfc_proxy_tags(t.mfc) && told.proxy == 1, "and the proxy one");
        uam_spu_mfc_restart(t.mfc, true);
        EQ(told.error, 2, "nothing to restart");
        tm_free(t.m);
    }

    /* what was missing is mapped, and the command tried again */
    rig t = rig_new(NULL);
    fill(ls(&t), 0x1000, 0x20, 4);
    cmd(&t, PUT, 3, 0x1000, LATE, 0x20);
    EQ(fault(&t).error, UAM_SPU_MFC_NO_STORAGE, "not there yet");
    CHECK(uam_space_region_enable(t.main, uam_space_region(t.main, "late"), true) == UAM_OK, "map it");
    uam_spu_mfc_restart(t.mfc, false);
    CHECK(holds(t.main, LATE, 0x20, 4) && tags(&t, 8) == 8, "done");

    /* an element in the middle of a list */
    ls_word(&t, 0x3000, 16), ls_word(&t, 0x3004, 0x200);
    ls_word(&t, 0x3008, 16), ls_word(&t, 0x300C, 0x18000);
    ls_word(&t, 0x3010, 16), ls_word(&t, 0x3014, 0x210);
    fill(t.main, 0x200, 0x20, 5);
    fill(ls(&t), 0x4000, 0x40, 6);
    cmd(&t, GET | L, 4, 0x4000, 0x3000, 24);
    uam_spu_mfc_fault f = fault(&t);
    CHECK(f.error == UAM_SPU_MFC_NO_STORAGE && f.command.list == 0x3008 && f.command.size == 16
          && f.command.lsa == 0x4010 && holds(ls(&t), 0x4000, 16, 5), "at the second element");
    ls_word(&t, 0x3008, 0);
    uam_spu_mfc_restart(t.mfc, false);
    CHECK(holds(ls(&t), 0x4000, 0x20, 5) && tags(&t, 16) == 16, "skipped, and to the end");
    ls_word(&t, 0x3008, 0x00010010);
    cmd(&t, GET | L, 4, 0x4000, 0x3000, 24);
    EQ(fault(&t).error, UAM_SPU_MFC_BAD_SIZE, "a reserved bit of an element");
    uam_spu_mfc_purge(t.mfc);
    CHECK(!fault(&t).error && tags(&t, 16) == 16, "purged");

    /* the notice may restart it at once */
    told.restart = t.mfc;
    cmd(&t, GET, 40, 0x1000, 0, 16);
    CHECK(!fault(&t).error && cnt(&t, CMD) == 16, "dropped inside the notice");
    tm_free(t.m);
}

/* ---- the tag status ------------------------------------------------------------------------------------- */

static void test_tags(void)
{
    const uam_spu_mfc_config slow = { .delay = 1000 };
    rig t = rig_new(&slow);
    EQ(cnt(&t, STAT), 0, "no status to begin with");
    EQ(cnt(&t, UPDATE), 1, "an update may be asked for");
    wr(&t, WR_MASK, 0xF0);
    EQ(rd(&t, RD_MASK), 0xF0, "the mask");
    wr(&t, UPDATE, 0);
    EQ(cnt(&t, STAT), 1, "at once");
    EQ(rd(&t, STAT), 0xF0, "nothing is outstanding");
    EQ(cnt(&t, STAT), 0, "read once");
    cmd(&t, GET, 4, 0x1000, 0x100, 16);
    cmd(&t, GET, 5, 0x1000, 0x100, 16);
    EQ(tags(&t, 0x70), 0x40, "two are");
    wr(&t, UPDATE, 2);
    EQ(cnt(&t, STAT), 0, "all of them: not yet");
    wr(&t, UPDATE, 0);
    EQ(rd(&t, STAT), 0x40, "cancelled by an immediate one");
    wr(&t, UPDATE, 1);
    EQ(rd(&t, STAT), 0x40, "any: at once");
    wr(&t, WR_MASK, 0x30);
    wr(&t, 2, UINT32_MAX), wr(&t, 1, UAM_SPU_EVENT_TG);
    wr(&t, UPDATE, 1);
    CHECK(!cnt(&t, STAT) && !cnt(&t, 0), "any of the two: not yet");
    wait_ticks(&t, 1000);
    EQ(cnt(&t, STAT), 1, "now");
    EQ(rd(&t, 0), UAM_SPU_EVENT_TG, "with the event");
    EQ(rd(&t, STAT), 0x10, "the first of them, as it was then");
    EQ(tags(&t, 0x30), 0x30, "and now both");
    wr(&t, 2, UINT32_MAX);
    wr(&t, UPDATE, 0), wr(&t, UPDATE, 0);
    EQ(rd(&t, 0), UAM_SPU_EVENT_TG, "one asked for is an event");
    wr(&t, 2, UINT32_MAX);
    wr(&t, UPDATE, 0);
    EQ(cnt(&t, 0), 0, "not while the last has not been read");
    rd(&t, STAT);
    wr(&t, WR_MASK, 0), wr(&t, UPDATE, 2);
    EQ(rd(&t, STAT), 0, "all of none");
    wr(&t, UPDATE, 1);
    EQ(cnt(&t, STAT), 0, "any of none: never");
    wr(&t, WR_MASK, 2);
    EQ(rd(&t, STAT), 2, "until the mask has one");
    /* the condition 3 is reserved: the SPU stops there */
    set(&t, 5, 3);
    ls_word(&t, STEP, spu_wrch(5, UPDATE));
    uam_hart_set_pc(spu(&t), STEP);
    EQ(uam_machine_run(t.m, 4), UAM_STOP_DEADLOCK, "stops");
    CHECK(uam_spu_status(spu(&t)) & UAM_SPU_STATUS_CHANNEL, "at an invalid channel");
    tm_free(t.m);
}

/* ---- lists --------------------------------------------------------------------------------------------------- */

static void element(const rig *t, uint32_t at, uint32_t size, uint32_t eal)
{
    ls_word(t, at, size);
    ls_word(t, at + 4, eal);
}
#define STALLS UINT32_C(0x80000000)

static void test_lists(void)
{
    rig t = rig_new(NULL);
    /* small elements lie where their address lies in the quadword */
    fill(t.main, 0x1000, 0x400, 7);
    fill(ls(&t), 0x4000, 0x100, 8);
    element(&t, 0x3000, 4, 0x1004);
    element(&t, 0x3008, 1, 0x101F);
    element(&t, 0x3010, 0, 0x7);
    element(&t, 0x3018, 0x20, 0x1040);
    element(&t, 0x3020, 8 | STALLS, 0x1088);      /* the last one's bit is ignored */
    cmd(&t, GET | L, 2, 0x4000, 0x3000, 40);
    EQ(fault(&t).error, UAM_SPU_MFC_OK, "a list");
    EQ(tags(&t, 4), 4, "done");
    EQ(cnt(&t, STALL), 0, "no stall");
    for (uint32_t i = 0; i < 0x50; i++) {
        const int from = i >= 4 && i < 8 ? (int)i : i == 0x1F ? 0x1F : i >= 0x20 && i < 0x40 ? (int)(0x40 + i - 0x20)
                         : i >= 0x48 ? (int)(0x88 + i - 0x48) : -1;
        CHECK(byte(ls(&t), 0x4000 + i) == (from < 0 ? pat(8, i) : pat(7, (uint32_t)from)), "byte 0x%x", i);
    }
    /* and out again, scattered, above 4 GiB, an element across its page there */
    element(&t, 0x3000, 0x20, 0x40);
    element(&t, 0x3008, 2, 0x82);
    fill(ls(&t), 0x5000, 0x20, 9);
    fill(ls(&t), 0x5022, 2, 10);
    cmd(&t, PUT | L | R, 2, 0x5000, UINT64_C(0x100003000), 16);
    CHECK(holds(t.main, UINT64_C(0x100000040), 0x20, 9) && holds(t.main, UINT64_C(0x100000082), 2, 10), "a put list");

    /* a stall: what is behind it waits, or does not */
    fill(ls(&t), 0x4000, 0x100, 8);
    element(&t, 0x3000, 16, 0x1000);
    element(&t, 0x3008, 16 | STALLS, 0x1010);
    element(&t, 0x3010, 16 | STALLS, 0x1020);
    element(&t, 0x3018, 16, 0x1030);
    wr(&t, 2, UINT32_MAX), wr(&t, 1, UAM_SPU_EVENT_SN);
    cmd(&t, GET | L, 3, 0x4000, 0x3000, 32);
    CHECK(holds(ls(&t), 0x4000, 0x20, 7) && byte(ls(&t), 0x4020) == pat(8, 0x20), "two of them");
    EQ(rd(&t, 0), UAM_SPU_EVENT_SN, "the event");
    wr(&t, 2, UINT32_MAX);
    cmd(&t, GET, 3, 0x6000, 0x1000, 16);          /* the tag's, unordered: passes */
    CHECK(holds(ls(&t), 0x6000, 16, 7), "passes");
    cmd(&t, GET | F, 3, 0x6100, 0x1000, 16);      /* a fence: waits */
    cmd(&t, GET, 3, 0x6200, 0x1000, 16);          /* not ordered behind the fence: passes */
    CHECK(byte(ls(&t), 0x6100) != pat(7, 0) && holds(ls(&t), 0x6200, 16, 7), "a fence");
    cmd(&t, GET | B, 3, 0x6300, 0x1000, 16);      /* a barrier, and what follows of its tag */
    cmd(&t, GET, 3, 0x6400, 0x1000, 16);
    CHECK(byte(ls(&t), 0x6300) != pat(7, 0) && byte(ls(&t), 0x6400) != pat(7, 0), "a barrier");
    cmd(&t, GET | B, 4, 0x6500, 0x1000, 16);      /* another tag's */
    CHECK(holds(ls(&t), 0x6500, 16, 7), "another tag passes");
    cmd(&t, BARRIER, 4, 0, 0, 0);                 /* of the queue */
    cmd(&t, GET, 4, 0x6600, 0x1000, 16);
    CHECK(byte(ls(&t), 0x6600) != pat(7, 0), "nothing passes the queue's");
    const uam_spu_mfc_command p = { .opcode = GET | B, .tag = 3, .size = 16, .lsa = 0x6700, .ea = 0x1000 };
    CHECK(uam_spu_mfc_proxy(t.mfc, &p) && holds(ls(&t), 0x6700, 16, 7), "but for the other queue");
    EQ(cnt(&t, CMD), 16 - 6, "six are queued");
    EQ(tags(&t, 0xFF), 0xE7, "of two tags");
    EQ(cnt(&t, STALL), 1, "the stall's status");
    EQ(rd(&t, STALL), 8, "its tag");
    EQ(cnt(&t, STALL), 0, "read once");
    wr(&t, ACK, 4);
    EQ(cnt(&t, CMD), 16 - 6, "a tag that is not stalled");
    element(&t, 0x3018, 16, 0x1080);              /* the elements behind a stall may change */
    wr(&t, ACK, 3);
    CHECK(holds(ls(&t), 0x4000, 0x30, 7) && byte(ls(&t), 0x4030) == pat(8, 0x30), "the third, and it stalls again");
    EQ(rd(&t, 0), UAM_SPU_EVENT_SN, "a second event");
    EQ(rd(&t, STALL), 8, "again");
    wr(&t, ACK, 3);
    EQ(byte(ls(&t), 0x4030), pat(7, 0x80), "the changed element");
    for (uint32_t a = 0x6000; a <= 0x6700; a += 0x100)
        CHECK(holds(ls(&t), a, 16, 7), "the get to 0x%x", a);
    EQ(cnt(&t, CMD), 16, "all done");
    EQ(tags(&t, 0xFF), 0xFF, "every tag");

    /* two tags at a stall: one status, one event until it is read */
    element(&t, 0x3000, 0 | STALLS, 0);
    element(&t, 0x3008, 0, 0);
    wr(&t, 2, UINT32_MAX);
    cmd(&t, GET | L, 0, 0, 0x3000, 16);
    cmd(&t, PUT | L, 31, 0, 0x3000, 16);
    EQ(rd(&t, STALL), 0x80000001, "both");
    uam_spu_mfc_purge(t.mfc);
    CHECK(cnt(&t, STALL) == 0 && tags(&t, UINT32_MAX) == UINT32_MAX, "purged");
    tm_free(t.m);
}

/* ---- the atomic commands -------------------------------------------------------------------------------------- */

static void test_atomics(void)
{
    rig t = rig_new(NULL);
    EQ(cnt(&t, ATOMIC), 0, "no status to begin with");
    fill(t.main, 0x1000, 0x100, 1);
    cmd(&t, PUTLLC, 0, 0x4000, 0x1000, 0);
    EQ(rd(&t, ATOMIC), 1, "no reservation");
    CHECK(holds(t.main, 0x1000, 0x100, 1), "nothing is written");
    wr(&t, 1, UAM_SPU_EVENT_LR);
    /* the low 7 bits of both addresses do not count, nor do the tag and the size */
    cmd(&t, GETLLAR, 77, 0x4013, 0x1044, 5);
    EQ(cnt(&t, ATOMIC), 1, "done at once");
    EQ(rd(&t, ATOMIC), 4, "getllar");
    CHECK(holds(ls(&t), 0x4000, 0x80, 1), "the line");
    fill(ls(&t), 0x4000, 0x80, 2);
    cmd(&t, PUTLLC, 0, 0x4000, 0x1000, 0);
    EQ(rd(&t, ATOMIC), 0, "putllc");
    CHECK(holds(t.main, 0x1000, 0x80, 2) && byte(t.main, 0x1080) == pat(1, 0x80), "the line, and no more");
    cmd(&t, PUTLLC, 0, 0x4000, 0x1000, 0);
    EQ(rd(&t, ATOMIC), 1, "once");
    EQ(cnt(&t, 0), 0, "no event for what the SPU did itself");

    /* what loses it */
    const uint8_t x = 0xEE;
    for (unsigned how = 0; how < 10; how++) {
        fill(ls(&t), 0x4000, 0x80, 3);
        cmd(&t, GETLLAR, 0, 0x4800, 0x1000, 0);
        rd(&t, ATOMIC);
        bool lost = true;
        switch (how) {
        case 0: uam_space_write(t.main, 0x1000, 4, UAM_ACC_LE, 1); break;          /* as a hart's store */
        case 1: uam_space_write(t.main, 0x107F, 1, UAM_ACC_LE, 1); break;
        case 2: uam_space_dma_write(t.main, NULL, 0x1040, &x, 1); break;
        case 3: uam_space_dma_write(t.main, &t.r->dev, 0x0FF0, (uint8_t[0x20]){ 0 }, 0x20); break;
        case 4: uam_spu_mfc_break_reservation(t.mfc); break;
        case 5: lost = false; uam_space_write(t.main, 0x1080, 4, UAM_ACC_LE, 1); break;
        case 6: lost = false; uam_space_dma_write(t.main, &t.r->dev, 0x0F80, (uint8_t[0x80]){ 0 }, 0x80); break;
        case 7: lost = false; uam_space_dma_read(t.main, &t.r->dev, 0x1000, (uint8_t[0x80]){ 0 }, 0x80); break;
        case 8: lost = false; cmd(&t, PUT, 0, 0x5000, 0x1000, 16); break;          /* its own */
        default: {
            uint64_t v;
            lost = false;
            uam_space_read(t.main, 0x1000, 8, UAM_ACC_LE, &v);
        }
        }
        EQ(cnt(&t, 0), lost, "the event");
        if (lost)
            EQ(rd(&t, 0), UAM_SPU_EVENT_LR, "is LR");
        wr(&t, 2, UINT32_MAX);
        cmd(&t, PUTLLC, 0, 0x4000, 0x1000, 0);
        CHECK(rd(&t, ATOMIC) == lost, "case %u: putllc", how);
        CHECK(holds(t.main, 0x1000, 0x80, 3) == !lost, "case %u: the line", how);
        uam_space_write(t.main, 0x1000, 4, UAM_ACC_LE, 1);
        EQ(cnt(&t, 0), 0, "no reservation, no event");
    }

    /* one at a time: another line's takes its place, and a putllc to another line fails */
    cmd(&t, GETLLAR, 0, 0x4800, 0x1000, 0);
    cmd(&t, GETLLAR, 0, 0x4800, 0x2000, 0);
    EQ(cnt(&t, 0), 0, "replaced, no event");
    uam_space_write(t.main, 0x1000, 4, UAM_ACC_LE, 1);
    EQ(cnt(&t, 0), 0, "the first line does not matter");
    cmd(&t, PUTLLC, 0, 0x4000, 0x1000, 0);
    EQ(rd(&t, ATOMIC), 1, "the wrong line; and the status is the last one's");
    cmd(&t, PUTLLC, 0, 0x4000, 0x2000, 0);
    EQ(rd(&t, ATOMIC), 1, "which gave it up");

    /* unconditional, at once and queued */
    fill(ls(&t), 0x4000, 0x80, 5);
    cmd(&t, PUTLLUC, 0, 0x4000, 0x3000, 0);
    CHECK(rd(&t, ATOMIC) == 2 && holds(t.main, 0x3000, 0x80, 5), "putlluc");
    cmd(&t, PUTQLLUC, 6, 0x4000, 0x3100, 0);
    CHECK(cnt(&t, ATOMIC) == 0 && tags(&t, 0x40) == 0x40 && holds(t.main, 0x3100, 0x80, 5), "putqlluc");
    element(&t, 0x5000, 0 | STALLS, 0);
    element(&t, 0x5008, 0, 0);
    cmd(&t, GET | L, 6, 0, 0x5000, 16);
    cmd(&t, PUTQLLUC, 6, 0x4000, 0x3200, 0);
    cmd(&t, PUTLLUC, 6, 0x4000, 0x3300, 0);
    CHECK(byte(t.main, 0x3200) == 0 && holds(t.main, 0x3300, 0x80, 5) && rd(&t, ATOMIC) == 2, "one queued, one not");
    wr(&t, ACK, 6);
    CHECK(holds(t.main, 0x3200, 0x80, 5), "with a fence");
    tm_free(t.m);
}

/* ---- the rest --------------------------------------------------------------------------------------------------- */

static void test_others(void)
{
    rig t = rig_new(NULL);
    fill(t.main, 0x1000, 0x400, 1);
    cmd(&t, SDCRZ, 1, 0, 0x10FF, 2);
    CHECK(byte(t.main, 0x107F) == pat(1, 0x7F) && byte(t.main, 0x1200) == pat(1, 0x200), "sdcrz: not outside");
    for (uint32_t i = 0x80; i < 0x200; i++)
        CHECK(byte(t.main, 0x1000 + i) == (i < 0x180 ? 0 : pat(1, i)), "sdcrz: 0x%x", i);
    cmd(&t, SDCRZ, 1, 0, 0x1000, 0);
    EQ(byte(t.main, 0x1000), pat(1, 0), "none of nothing");
    static const uint8_t hints[] = { 0x80, 0x81, 0x8D, 0x8F };
    for (unsigned i = 0; i < 4; i++)
        cmd(&t, hints[i], 1, 0, 0x18003, 7);
    CHECK(!fault(&t).error && tags(&t, 2) == 2, "hints, anywhere");
    ls_word(&t, 0x2004, 0xCAFEF00D);
    cmd(&t, SNDSIG, 1, 0x2004, REGS + 0x14, 4);
    CHECK(t.r->n == 1 && t.r->val == 0xCAFEF00D && t.r->off == 0x14 && t.r->size == 4, "sndsig");
    wr(&t, 1, UAM_SPU_EVENT_MS);
    wr(&t, MSSYNC, 0);
    CHECK(cnt(&t, MSSYNC) == 1 && rd(&t, 0) == UAM_SPU_EVENT_MS, "multisource synchronization");
    tm_free(t.m);
}

static void test_proxy(void)
{
    const uam_spu_mfc_config slow = { .delay = 50, .proxy_queue = 3 };
    rig t = rig_new(&slow);
    fill(t.main, 0x900, 0x100, 4);
    uam_spu_mfc_command c = { .opcode = GET | S, .tag = 1, .size = 16, .lsa = 0x4000, .ea = 0x900 };
    EQ(uam_spu_mfc_proxy_free(t.mfc), 3, "room");
    CHECK(uam_spu_mfc_proxy(t.mfc, &c), "one");
    c.opcode = GET; c.tag = 2; c.lsa = 0x5000;
    CHECK(uam_spu_mfc_proxy(t.mfc, &c) && uam_spu_mfc_proxy(t.mfc, &c) && !uam_spu_mfc_proxy(t.mfc, &c), "three");
    CHECK(uam_spu_mfc_proxy_free(t.mfc) == 0 && uam_spu_mfc_proxy_tags(t.mfc) == 6, "full");
    EQ(cnt(&t, CMD), 16, "the SPU's queue is another");
    EQ(tags(&t, 6), 6, "and so are its tags");
    wait_ticks(&t, 50);
    CHECK(uam_spu_mfc_proxy_free(t.mfc) == 3 && !uam_spu_mfc_proxy_tags(t.mfc) && holds(ls(&t), 0x4000, 16, 4), "done");
    CHECK(told.proxy == 3 && told.tags == 0x010202 && told.start == 1 && told.last_start == 1, "told of");
    /* forgotten */
    CHECK(uam_spu_mfc_proxy(t.mfc, &c), "one more");
    cmd(&t, GET, 0, 0x7000, 0x900, 16);
    uam_spu_mfc_purge(t.mfc);
    wait_ticks(&t, 100);
    CHECK(told.proxy == 3 && byte(ls(&t), 0x7000) == 0 && uam_spu_mfc_proxy_free(t.mfc) == 3, "purged");
    tm_free(t.m);

    /* a transfer whose device gives another command, and one whose device purges */
    t = rig_new(NULL);
    fill(t.main, 0x900, 0x100, 4);
    t.r->proxy_to = t.r->purge = t.mfc;
    cmd(&t, PUT, 0, 0, REGS + 0x80, 4);
    CHECK(holds(ls(&t), 0x9000, 16, 4) && told.proxy == 1 && tags(&t, 1) == 1, "one inside another");
    cmd(&t, PUT, 0, 8, REGS + 0x88, 4);
    CHECK(cnt(&t, CMD) == 16 && tags(&t, 1) == 1, "a purge inside a command");
    element(&t, 0x3000, 4, REGS + 0x88);
    element(&t, 0x3008, 4, REGS + 0x90);
    t.r->n = 0;
    cmd(&t, PUT | L, 0, 0, 0x3000, 16);
    CHECK(t.r->n == 1 && cnt(&t, CMD) == 16, "and inside a list, which ends there");
    tm_free(t.m);
}

/* A command is done `delay` ticks after it, those of one tag or none in order. */
static void test_delay(void)
{
    const uam_spu_mfc_config slow = { .delay = 40, .queue = 2 };
    rig t = rig_new(&slow);
    fill(t.main, 0x100, 0x20, 4);
    for (unsigned n = 40; n-- > 38;) {               /* the 40th instruction after the wrch sees it */
        fill(ls(&t), 0x4000, 16, 9);
        cmd(&t, GET, 0, 0x4000, 0x100, 16);
        wait_ticks(&t, n);
        step(&t, spu_lqa(5, 0x4000 / 4));
        EQ(uam_cpu_reg_read(uam_machine_cpu(t.m, 0), 16 * 5, 8), pat(9, 15), "not yet");
        step(&t, spu_lqa(5, 0x4000 / 4));
        EQ(uam_cpu_reg_read(uam_machine_cpu(t.m, 0), 16 * 5, 8), pat(n == 39 ? 4 : 9, 15), "to the tick");
        wait_ticks(&t, 5);
    }
    /* the parameters are taken with the command, the data when it is done */
    cmd(&t, PUT, 0, 0x4000, 0x200, 16);
    wr(&t, LSA, 0x8000);
    fill(ls(&t), 0x4000, 16, 5);
    wait_ticks(&t, 40);
    CHECK(holds(t.main, 0x200, 16, 5), "the data of its time");
    /* a list goes on as long after its acknowledge */
    element(&t, 0x3000, 0 | STALLS, 0);
    element(&t, 0x3008, 16, 0x110);
    cmd(&t, GET | L, 0, 0x5000, 0x3000, 16);
    wait_ticks(&t, 41);
    EQ(rd(&t, STALL), 1, "stalled");
    wait_ticks(&t, 50);
    wr(&t, ACK, 0);
    wait_ticks(&t, 40);
    EQ(byte(ls(&t), 0x5000), 0, "not yet");
    wait_ticks(&t, 1);
    EQ(byte(ls(&t), 0x5000), pat(4, 16), "now");
    /* a full queue holds the SPU, and frees it with an event */
    static const uint32_t give[] = { GET, GET, GET };
    uint32_t a = CODE;
    ls_word(&t, a, spu_il(3, UAM_SPU_EVENT_QV)); a += 4;
    ls_word(&t, a, spu_wrch(3, 1)); a += 4;
    for (unsigned i = 0; i < 3; i++) {
        ls_word(&t, a, spu_il(4, 0x100)); a += 4;
        ls_word(&t, a, spu_wrch(4, EAL)); a += 4;
        ls_word(&t, a, spu_il(4, 0x6000 + 0x100 * (int)i)); a += 4;
        ls_word(&t, a, spu_wrch(4, LSA)); a += 4;
        ls_word(&t, a, spu_il(4, 16)); a += 4;
        ls_word(&t, a, spu_wrch(4, SIZE)); a += 4;
        ls_word(&t, a, spu_il(4, (int)give[i])); a += 4;
        ls_word(&t, a, spu_wrch(4, CMD)); a += 4;
    }
    ls_word(&t, a, spu_rchcnt(10, 0)); a += 4;
    ls_word(&t, a, spu_stop(1));
    uam_hart_set_pc(spu(&t), CODE);
    const uint64_t from = now(&t);
    EQ(uam_machine_run(t.m, 1000), UAM_STOP_DEADLOCK, "to the stop");
    CHECK(holds(ls(&t), 0x6000, 16, 4) && holds(ls(&t), 0x6100, 16, 4) && holds(ls(&t), 0x6200, 16, 4), "all three");
    EQ(get(&t, 10), 1, "the queue's event");
    /* The first is given by the tenth instruction, whose tick has passed when it acts, and done
     * 40 on; that lets the third in, an instruction of a tick, done 40 after it. */
    EQ(now(&t) - from, 10 + 40 + 1 + 40, "in time");
    tm_free(t.m);
}

/* ---- another hart ------------------------------------------------------------------------------------------------ */

/* lr.w a0, (a1); 20 nops; sc.w a2, a3, (a1), with a proxy put done between them. */
static void test_reservations(void)
{
    static const struct { uint32_t ea; bool lost; } at[] = {
        { 0x2000, true }, { 0x2010, true }, { 0x2070, true }, { 0x2080, false }, { 0x1F80, false },
        { 0x4000, true },    /* the same place of another page */
        { 0x4080, false },
    };
    for (unsigned i = 0; i < 7; i++)
        for (unsigned when = 0; when < 2; when++) {
            const uam_spu_mfc_config slow = { .delay = when ? 100 : 12 };   /* after both, or between */
            rig t = rig_on(jit, &slow, true);
            ls_word(&t, CODE, spu_stop(0));
            uint32_t a = 0x1000;
            main_word(&t, a, 0x000025B7), a += 4;      /* lui a1, 2 */
            main_word(&t, a, 0x000056B7), a += 4;      /* lui a3, 5 */
            main_word(&t, a, 0x1005A52F), a += 4;      /* lr.w a0, (a1) */
            for (unsigned k = 0; k < 20; k++, a += 4)
                main_word(&t, a, 0x00000013);
            main_word(&t, a, 0x18D5A62F), a += 4;      /* sc.w a2, a3, (a1) */
            main_word(&t, a, 0x0000006F);              /* j . */
            const uam_spu_mfc_command c = { .opcode = PUT, .size = 16, .lsa = 0x4000, .ea = at[i].ea };
            CHECK(uam_spu_mfc_proxy(t.mfc, &c), "a put");
            EQ(uam_machine_run(t.m, 200), UAM_STOP_INSN_LIMIT, "run");
            EQ(told.proxy, 1, "the put is done");
            uint8_t v[4];
            uam_space_dma_read(t.main, NULL, 0x2000, v, 4);
            const bool stored = v[1] == 0x50;
            const bool over = when && at[i].ea == 0x2000;   /* the put came last */
            CHECK(stored == (over ? false : when ? true : !at[i].lost), "put to 0x%x, %u: %s", at[i].ea, when,
                  stored ? "stored" : "not stored");
            tm_free(t.m);
        }
    /* only the harts of the space are asked */
    rig t = rig_on(jit, NULL, true);
    uam_reservation *r = &uam_machine_cpu(t.m, 1)->resv;
    *r = (uam_reservation){ .valid = true, .addr = 0x2FFC, .size = 4 };
    uam_space_break_reservations(uam_machine_space(t.m), 0x2F80, 0x80);
    CHECK(r->valid, "another space");
    uam_space_break_reservations(t.main, 0x2F80, 0);
    uam_space_break_reservations(t.main, 0x3000, 0xF80);
    CHECK(r->valid, "nothing, and all but the line");
    uam_space_break_reservations(t.main, 0x2FFF, 1);
    CHECK(!r->valid, "its last byte");
    r->valid = true;
    uam_space_break_reservations(t.main, 0x7F00, 0x1000);
    CHECK(!r->valid, "a page's worth");
    tm_free(t.m);
}

/* Code that a get writes under the SPU, which runs it before and after. */
static void test_code(void)
{
    rig t = rig_new(NULL);
    const uint32_t body[] = { spu_il(10, 1), spu_bi(0, 0), 0, 0 }, other[] = { spu_il(10, 2), spu_bi(0, 0), 0, 0 };
    for (unsigned k = 0; k < 4; k++) {
        ls_word(&t, 0x2000 + 4 * k, body[k]);
        ls_word(&t, 0x3000 + 4 * k, other[k]);
    }
    cmd(&t, PUT, 0, 0x3000, 0x500, 16);
    set(&t, 20, 0x2000), set(&t, 21, 0x500), set(&t, 22, 16), set(&t, 23, GET);
    uint32_t a = CODE;
    ls_word(&t, a, spu_brsl(0, (0x2000 - (int)a) / 4)), a += 4;
    ls_word(&t, a, spu_ori(11, 10, 0)), a += 4;
    ls_word(&t, a, spu_wrch(20, LSA)), a += 4;
    ls_word(&t, a, spu_wrch(21, EAL)), a += 4;
    ls_word(&t, a, spu_wrch(22, SIZE)), a += 4;
    ls_word(&t, a, spu_wrch(23, CMD)), a += 4;
    ls_word(&t, a, spu_brsl(0, (0x2000 - (int)a) / 4)), a += 4;
    ls_word(&t, a, spu_stop(1));
    uam_hart_set_pc(spu(&t), CODE);
    EQ(uam_machine_run(t.m, 1000), UAM_STOP_DEADLOCK, "to the stop");
    CHECK(get(&t, 11) == 1 && get(&t, 10) == 2, "the code before and after");
    tm_free(t.m);
}

/* ---- snapshots ------------------------------------------------------------------------------------------------------ */

static uint64_t digest(uam_machine *m)
{
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "take");
    const uint64_t d = s ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    return d;
}

/* A get, a put with a fence, a list that stalls twice, an atomic pair with a wait for the
 * list between them, waits for tags and stalls, a full queue. */
static const uam_spu_mfc_config snap_cfg = { .delay = 23, .queue = 3 };

static void load_all(const rig *t)
{
    fill(t->main, 0x1000, 0x200, 6);
    element(t, 0x3000, 16 | STALLS, 0x1000);
    element(t, 0x3008, 4 | STALLS, 0x1024);
    element(t, 0x3010, 32, 0x1040);
    static const struct { uint8_t ch; int v; } w[] = {
        { WR_MASK, 0x7 }, { 1, UAM_SPU_EVENT_TG | UAM_SPU_EVENT_SN | UAM_SPU_EVENT_QV },
        { LSA, 0x4000 }, { EAL, 0x1000 }, { SIZE, 128 }, { CMD, GET },
        { LSA, 0x4000 }, { EAL, 0x1100 }, { SIZE, 128 }, { CMD, PUT | F },
        { LSA, 0x5000 }, { EAL, 0x3000 }, { SIZE, 24 }, { TAG, 1 }, { CMD, GET | L },
        { LSA, 0x6000 }, { EAL, 0x1100 }, { TAG, 1 }, { SIZE, 16 }, { CMD, GET | B },   /* waits for room */
        { LSA, 0x7000 }, { EAL, 0x1180 }, { CMD, GETLLAR }, { 128, ATOMIC }, { 128, STALL },
        { ACK, 1 }, { UPDATE, 2 }, { 128, STALL }, { 128, 0 }, { ACK, 1 }, { 128, STAT },
        { LSA, 0x7000 }, { EAL, 0x1180 }, { CMD, PUTLLC }, { 128, ATOMIC },
    };
    uint32_t a = CODE;
    int into = 10;
    for (unsigned i = 0; i < sizeof(w) / sizeof(w[0]); i++) {
        if (w[i].ch == 128) {
            ls_word(t, a, spu_rdch(into++, w[i].v)), a += 4;
        } else {
            ls_word(t, a, spu_ila(3, w[i].v)), a += 4;
            ls_word(t, a, spu_wrch(3, w[i].ch)), a += 4;
        }
    }
    ls_word(t, a, spu_stop(1));
    uam_hart_set_pc(spu(t), CODE);
}

static void test_snapshots(void)
{
    rig t = rig_new(&snap_cfg);
    load_all(&t);
    EQ(uam_machine_run(t.m, 1000), UAM_STOP_DEADLOCK, "to the stop");
    EQ(uam_spu_status(spu(&t)), 0x00010002, "stopped");
    EQ(told.error, 0, "without an error");
    CHECK(get(&t, 10) == 4 && get(&t, 11) == 2 && get(&t, 12) == 2 && get(&t, 14) == 7 && get(&t, 15) == 0,
          "what it read: %x %x %x %x %x", get(&t, 10), get(&t, 11), get(&t, 12), get(&t, 14), get(&t, 15));
    CHECK(holds(t.main, 0x1100, 0x80, 6) && holds(ls(&t), 0x6000, 16, 6) && holds(ls(&t), 0x5000, 16, 6), "the data");
    const uint64_t end = uam_hart_icount(spu(&t)), ticks = now(&t), want = digest(t.m);
    tm_free(t.m);
    rig o = rig_on(!jit, &snap_cfg, false);
    for (unsigned by_time = 0; by_time < 2; by_time++)
        for (uint64_t cut = 0; cut < (by_time ? ticks : end); cut++) {
            t = rig_new(&snap_cfg);
            load_all(&t);
            if (by_time) {
                uam_machine_set_max_time(t.m, cut);
                uam_machine_run(t.m, 0);
            } else if (cut) {
                uam_machine_run(t.m, cut);
            }
            uam_snapshot *s = NULL;
            CHECK(uam_snapshot_take(t.m, &s) == UAM_OK && s, "take");
            tm_free(t.m);
            CHECK(uam_snapshot_restore(o.m, s) == UAM_OK, "restore");
            EQ(uam_machine_run(o.m, 1000), UAM_STOP_DEADLOCK, "to the end");
            EQ(now(&o), ticks, "at the same tick");
            CHECK(digest(o.m) == want, "cut at %llu (%s): another end", (unsigned long long)cut, by_time ? "tick" : "insn");
            uam_snapshot_free(s);
        }

    /* a reservation is one after a restore, and an error an error; a smaller queue refuses */
    t = rig_new(&snap_cfg);
    cmd(&t, GETLLAR, 0, 0x4000, 0x1000, 0);
    cmd(&t, GET, 33, 0x4000, 0x1000, 16);
    wait_ticks(&t, 30);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(t.m, &s) == UAM_OK, "take");
    CHECK(uam_snapshot_restore(o.m, s) == UAM_OK, "restore");
    EQ(fault(&o).error, UAM_SPU_MFC_BAD_TAG, "the error");
    wr(&o, 1, UAM_SPU_EVENT_LR);
    uam_space_write(o.main, 0x1000, 4, UAM_ACC_LE, 1);
    EQ(cnt(&o, 0), 1, "the reservation, lost");
    uam_spu_mfc_restart(o.mfc, true);
    EQ(cnt(&o, CMD), 3, "and on");
    fprintf(stderr, "test_spu_mfc: a refused restore follows\n");
    for (unsigned i = 0; i < 2; i++)
        cmd(&t, GET, i, 0x4000, 0x1000, 16);
    uam_snapshot_free(s);
    CHECK(uam_snapshot_take(t.m, &s) == UAM_OK, "take");
    const uam_spu_mfc_config small = { .delay = 23, .queue = 1 };
    rig q = rig_new(&small);
    CHECK(uam_snapshot_restore(q.m, s) != UAM_OK, "no room for them");
    uam_snapshot_free(s);
    tm_free(q.m);
    tm_free(t.m);
    /* a reset forgets it all */
    CHECK(uam_machine_reset(o.m, CODE) == UAM_OK && cnt(&o, CMD) == 3 && cnt(&o, STAT) == 0 && rd(&o, RD_MASK) == 0, "reset");
    tm_free(o.m);
}

/* ---- translated addresses ------------------------------------------------------------------------------------------- */

#define VA UINT64_C(0x7F0000040000)   /* page i of it at frame FRAME(i) */
#define FRAME(i) (0x4000u + ((i) * 3 % 8 << 12))

static void page_in(const rig *t, unsigned i, unsigned how)
{
    CHECK(test_iomap_set(t->iomap, VA + 0x1000 * i, FRAME(i), how), "a page");
}
static uint64_t lies(uint64_t ea) { return FRAME((ea - VA) >> 12) + (ea & 0xFFF); }
/* [ea, ea + n), through its pages, is the pattern of `seed` */
static bool there(const rig *t, uint64_t ea, uint32_t n, unsigned seed_)
{
    bool all = true;
    for (uint32_t i = 0; i < n; i++)
        all &= byte(t->main, lies(ea + i)) == pat(seed_, i);
    return all;
}
static void put_there(const rig *t, uint64_t ea, uint32_t n, unsigned seed_)
{
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t b = pat(seed_, i);
        uam_space_load_bytes(t->main, lies(ea + i), &b, 1);
    }
}
/* The error is a miss there, told of n times by now. */
static void missed(const rig *t, uint64_t ea, bool write, uint32_t code, unsigned n, const char *what)
{
    const uam_spu_mfc_fault f = fault(t);
    CHECK(f.error == UAM_SPU_MFC_NO_TRANSLATION && told.error == n && told.last_error == UAM_SPU_MFC_NO_TRANSLATION,
          "%s: %s, %u times", what, uam_spu_mfc_error_name(f.error), told.error);
    CHECK(f.addr == ea && f.write == write && f.code == code, "%s: a %s of 0x%llx, code %u", what,
          f.write ? "write" : "read", (unsigned long long)f.addr, f.code);
}

static void test_misses(void)
{
    /* 16 KiB from the middle of a page: five pages */
    static const unsigned holes[] = { 0, 2, 4 };
    for (unsigned c = 0; c < 24; c++) {
        const bool put = c & 1, proxy = c & 2, drop = c & 4;
        const unsigned hole = holes[c / 8];
        const uint64_t ea = VA + 0x800;
        rig t = rig_new(NULL);
        put_there(&t, ea, 0x4000, 1);
        fill(ls(&t), 0x8000, 0x4000, 2);
        for (unsigned i = 0; i < 5; i++)
            if (i != hole)
                page_in(&t, i, put ? TEST_IOMAP_WRITE : TEST_IOMAP_READ);
        const uam_spu_mfc_command q = { .opcode = put ? PUT : GET, .tag = 3, .size = 0x4000, .lsa = 0x8000, .ea = ea };
        if (proxy)
            CHECK(uam_spu_mfc_proxy(t.mfc, &q), "room");
        else
            cmd(&t, q.opcode, 3, 0x8000, ea, 0x4000);
        const uint64_t at = hole ? VA + 0x1000 * hole : ea;
        missed(&t, at, put, TEST_IOMAP_NONE, 1, "a transfer");
        CHECK(fault(&t).proxy == proxy && fault(&t).command.ea == ea && fault(&t).command.size == 0x4000, "the command");
        CHECK(there(&t, ea, 0x4000, 1) && holds(ls(&t), 0x8000, 0x4000, 2), "nothing moved");
        cmd(&t, GET, 4, 0x2000, VA + 0x1000 * (hole ? 0 : 1), 16);
        EQ(tags(&t, 0x10), 0, "the next waits");
        uam_spu_mfc_restart(t.mfc, false);
        missed(&t, at, put, TEST_IOMAP_NONE, 2, "again");
        if (!drop)
            page_in(&t, hole, put ? TEST_IOMAP_WRITE : TEST_IOMAP_READ);
        uam_spu_mfc_restart(t.mfc, drop);
        const uam_spu_mfc_fault f = fault(&t);
        CHECK(!f.error && !f.addr && !f.write && !f.code && told.error == 2, "and on");
        CHECK(tags(&t, 0x18) == 0x18 && !uam_spu_mfc_proxy_tags(t.mfc) && told.proxy == proxy, "both done");
        CHECK(there(&t, ea, 0x4000, put && !drop ? 2 : 1) && holds(ls(&t), 0x8000, 0x4000, put || drop ? 2 : 1), "moved");
        tm_free(t.m);
    }
}

/* Small ones, a device, what asks nothing, sdcrz, and an error's other ends. */
static void test_map_small(void)
{
    rig t = rig_new(NULL);
    page_in(&t, 0, TEST_IOMAP_READ);
    CHECK(test_iomap_set(t.iomap, VA + 0x9000, REGS, TEST_IOMAP_WRITE), "the device's page");
    put_there(&t, VA + 0x40, 16, 3);
    cmd(&t, GET, 0, 0x1000, VA + 0x40, 16);
    CHECK(holds(ls(&t), 0x1000, 16, 3), "read");
    cmd(&t, PUT, 0, 0x1004, VA + 0x44, 4);
    missed(&t, VA + 0x44, true, TEST_IOMAP_READ_ONLY, 1, "read only");
    page_in(&t, 0, TEST_IOMAP_WRITE);
    uam_spu_mfc_restart(t.mfc, false);
    EQ(fault(&t).error, UAM_SPU_MFC_OK, "written");
    ls_word(&t, 0x2004, 0xCAFEF00D);
    cmd(&t, SNDSIG, 1, 0x2004, VA + 0x9014, 4);
    CHECK(t.r->n == 1 && t.r->off == 0x14 && t.r->val == 0xCAFEF00D && t.r->write && t.r->size == 4, "a device");
    cmd(&t, GET, 1, 0x2010, VA + 0x9010, 16);
    EQ(fault(&t).error, UAM_SPU_MFC_NO_STORAGE, "translated, but too much for it");
    CHECK(!fault(&t).addr && !fault(&t).code, "which is no miss");
    uam_spu_mfc_restart(t.mfc, true);
    /* the checks of Table 7-6 come first; nothing is asked for what moves nothing */
    cmd(&t, GET, 1, 0x1000, VA + 0x5004, 16);
    EQ(fault(&t).error, UAM_SPU_MFC_BAD_EA, "the alignment");
    uam_spu_mfc_restart(t.mfc, true);
    told.error = 0;
    static const uint8_t none[] = { GET, PUT, SDCRZ, 0x80, 0x81, 0x8D, 0x8F, BARRIER, EIEIO, SYNC };
    for (unsigned i = 0; i < sizeof(none); i++)
        cmd(&t, none[i], 1, 0x1000, VA + 0x5000, 0);
    cmd(&t, 0x80, 1, 0, VA + 0x5000, 128);
    EQ(told.error, 0, "nothing missed");

    /* sdcrz, the second of whose blocks is in another page */
    put_there(&t, VA + 0xF80, 0x100, 4);
    cmd(&t, SDCRZ, 1, 0, VA + 0xFFF, 2);
    missed(&t, VA + 0x1000, true, TEST_IOMAP_NONE, 1, "sdcrz");
    CHECK(there(&t, VA + 0xF80, 0x100, 4), "neither block");
    page_in(&t, 1, TEST_IOMAP_WRITE);
    uam_spu_mfc_restart(t.mfc, false);
    bool zeros = true;
    for (uint32_t i = 0; i < 0x100; i++)
        zeros &= byte(t.main, lies(VA + 0xF80 + i)) == 0;
    CHECK(zeros && !fault(&t).error, "both");

    /* mended inside the notice; a purge; a reset */
    told.mend = t.iomap;
    told.error = 0;
    fill(t.main, 0x4FF0, 0x20, 5);
    cmd(&t, GET, 2, 0x5000, UINT64_C(0x900004FF0), 0x20);
    CHECK(told.error == 2 && holds(ls(&t), 0x5000, 0x20, 5) && tags(&t, 4) == 4, "two pages, each mended when told");
    told.mend = NULL;
    cmd(&t, GET, 2, 0x5000, VA + 0x7000, 0x20);
    CHECK(fault(&t).error == UAM_SPU_MFC_NO_TRANSLATION, "a miss");
    uam_spu_mfc_purge(t.mfc);
    CHECK(!fault(&t).error && !fault(&t).addr && tags(&t, 4) == 4, "purged");
    cmd(&t, GET, 2, 0x5000, VA + 0x7000, 0x20);
    CHECK(uam_machine_reset(t.m, CODE) == UAM_OK && !fault(&t).error && cnt(&t, CMD) == 16, "reset");
    tm_free(t.m);
}

static void test_map_lists(void)
{
    rig t = rig_new(NULL);
    CHECK(test_iomap_set(t.iomap, VA + 0x9000, REGS, TEST_IOMAP_WRITE), "the device's page");
    page_in(&t, 0, TEST_IOMAP_WRITE);
    fill(ls(&t), 0x4000, 0x100, 2);
    put_there(&t, VA + 0xFF0, 0x20, 1);
    element(&t, 0x3000, 4, (uint32_t)VA + 0x9000);
    element(&t, 0x3008, 0x20, (uint32_t)VA + 0xFF0);
    element(&t, 0x3010, 4, (uint32_t)VA + 0x9008);
    cmd(&t, PUT | L, 5, 0x4000, (VA & ~UINT64_C(0xFFFFFFFF)) | 0x3000, 24);
    missed(&t, VA + 0x1000, true, TEST_IOMAP_NONE, 1, "the second element");
    const uam_spu_mfc_fault f = fault(&t);
    CHECK(f.command.list == 0x3008 && f.command.size == 16 && f.command.lsa == 0x4010, "its place");
    CHECK(t.r->n == 1 && t.r->off == 0 && there(&t, VA + 0xFF0, 0x20, 1), "the first is done, of the second nothing");
    uam_spu_mfc_restart(t.mfc, false);
    CHECK(t.r->n == 1 && told.error == 2, "not repeated");
    page_in(&t, 1, TEST_IOMAP_WRITE);
    uam_spu_mfc_restart(t.mfc, false);
    CHECK(!fault(&t).error && tags(&t, 32) == 32 && t.r->n == 2 && t.r->off == 8, "each element once");
    for (uint32_t i = 0; i < 0x20; i++)
        CHECK(byte(t.main, lies(VA + 0xFF0 + i)) == pat(2, 0x10 + i), "byte 0x%x", i);
    tm_free(t.m);
}

static void test_map_atomics(void)
{
    rig t = rig_new(NULL);
    const uint64_t line = VA + 0x2100;
    put_there(&t, line, 0x80, 1);
    wr(&t, 1, UAM_SPU_EVENT_LR);
    cmd(&t, PUTLLC, 0, 0x4000, line, 0);
    CHECK(rd(&t, ATOMIC) == 1 && !told.error, "no reservation: nothing is asked");
    cmd(&t, GETLLAR, 0, 0x4000, line + 9, 0);
    missed(&t, line, false, TEST_IOMAP_NONE, 1, "getllar");
    EQ(cnt(&t, ATOMIC), 0, "not done");
    page_in(&t, 2, TEST_IOMAP_READ);
    uam_spu_mfc_restart(t.mfc, false);
    CHECK(rd(&t, ATOMIC) == 4 && holds(ls(&t), 0x4000, 0x80, 1), "now");
    fill(ls(&t), 0x4000, 0x80, 2);
    cmd(&t, PUTLLC, 0, 0x4000, line, 0);
    missed(&t, line, true, TEST_IOMAP_READ_ONLY, 2, "putllc");
    CHECK(there(&t, line, 0x80, 1) && !cnt(&t, 0), "nothing written, nothing lost");
    page_in(&t, 2, TEST_IOMAP_WRITE);
    uam_spu_mfc_restart(t.mfc, false);
    CHECK(rd(&t, ATOMIC) == 0 && there(&t, line, 0x80, 2), "the reservation outlived the error");
    static const uint8_t puts[] = { PUTLLUC, PUTQLLUC };
    for (unsigned i = 0; i < 2; i++) {
        put_there(&t, VA + 0x3000 + 0x1000 * i, 0x80, 3);
        cmd(&t, puts[i], 6, 0x4000, VA + 0x3000 + 0x1000 * i, 0);
        missed(&t, VA + 0x3000 + 0x1000 * i, true, TEST_IOMAP_NONE, 3 + i, "a put");
        CHECK(there(&t, VA + 0x3000 + 0x1000 * i, 0x80, 3), "nothing written");
        page_in(&t, 3 + i, TEST_IOMAP_WRITE);
        uam_spu_mfc_restart(t.mfc, false);
        CHECK(there(&t, VA + 0x3000 + 0x1000 * i, 0x80, 2) && !fault(&t).error, "now");
        if (!i)
            EQ(rd(&t, ATOMIC), 2, "putlluc");
    }

    /* the reservation is of the line where it lies */
    const uint64_t alias = UINT64_C(0x5000), other = VA + 0x5100;
    CHECK(test_iomap_set(t.iomap, alias, FRAME(2), TEST_IOMAP_WRITE), "a second address of it");
    page_in(&t, 5, TEST_IOMAP_WRITE);
    for (unsigned how = 0; how < 8; how++) {
        unsigned fails = 0;
        bool lost = false;
        uint64_t to = line;
        put_there(&t, line, 0x80, 1);
        put_there(&t, other, 0x80, 1);
        fill(ls(&t), 0x4000, 0x80, 7);
        wr(&t, 2, UINT32_MAX);
        cmd(&t, GETLLAR, 0, 0x4800, line, 0);
        rd(&t, ATOMIC);
        switch (how) {
        case 0: break;
        case 1: to = alias + 0x100; break;
        case 2: lost = true, fails = 1; uam_space_write(t.main, lies(line) + 4, 4, UAM_ACC_LE, 1); break;
        case 3: lost = true, fails = 1; uam_space_dma_write(t.main, &t.r->dev, lies(line), (uint8_t[1]){ 0 }, 1); break;
        case 4: uam_space_write(t.main, line & 0xFFFF, 4, UAM_ACC_LE, 1); break;   /* its number, elsewhere */
        case 5: fails = 1; test_iomap_set(t.iomap, line, FRAME(5), TEST_IOMAP_WRITE); break;   /* moved */
        case 6:                                                     /* and back */
            test_iomap_set(t.iomap, line, FRAME(5), TEST_IOMAP_WRITE);
            page_in(&t, 2, TEST_IOMAP_WRITE);
            break;
        default: fails = 1; to = other; break;
        }
        CHECK(cnt(&t, 0) == lost, "case %u: the event", how);
        if (lost)
            EQ(rd(&t, 0), UAM_SPU_EVENT_LR, "is LR");
        cmd(&t, PUTLLC, 0, 0x4000, to, 0);
        EQ(rd(&t, ATOMIC), fails, "putllc");
        CHECK(holds(t.main, lies(line), 0x80, 7) == !fails, "case %u: the line", how);
        CHECK(there(&t, other, 0x80, 1), "case %u: the other line", how);
        CHECK(!fault(&t).error, "case %u: no error", how);
        page_in(&t, 2, TEST_IOMAP_WRITE);
    }
    /* lost while a putllc stands refused: it fails, and asks nothing more */
    cmd(&t, GETLLAR, 0, 0x4800, line, 0);
    rd(&t, ATOMIC);
    page_in(&t, 2, TEST_IOMAP_OUT);
    cmd(&t, PUTLLC, 0, 0x4000, line, 0);
    CHECK(fault(&t).error == UAM_SPU_MFC_NO_TRANSLATION && !cnt(&t, ATOMIC), "refused");
    uam_space_write(t.main, lies(line), 4, UAM_ACC_LE, 1);
    uam_spu_mfc_restart(t.mfc, false);
    CHECK(!fault(&t).error && rd(&t, ATOMIC) == 1, "failed");
    tm_free(t.m);
}

/* A mapping counts as it is when the command is done. */
static void test_map_late(void)
{
    const uam_spu_mfc_config slow = { .delay = 40 };
    rig t = rig_new(&slow);
    fill(t.main, 0x8000, 16, 1);
    fill(t.main, 0x9000, 16, 2);
    test_iomap_set(t.iomap, VA, 0x8000, TEST_IOMAP_READ);
    cmd(&t, GET, 0, 0x4000, VA, 16);
    wait_ticks(&t, 20);
    test_iomap_set(t.iomap, VA, 0x9000, TEST_IOMAP_READ);
    wait_ticks(&t, 21);
    CHECK(holds(ls(&t), 0x4000, 16, 2), "the later one");
    cmd(&t, GET, 0, 0x4000, VA, 16);
    cmd(&t, GET, 1, 0x5000, VA + 0x3000, 16);     /* not there when it is given */
    wait_ticks(&t, 20);
    CHECK(!told.error, "nothing is asked before");
    test_iomap_set(t.iomap, VA, 0, TEST_IOMAP_OUT);
    test_iomap_set(t.iomap, VA + 0x3000, 0x9000, TEST_IOMAP_READ);
    wait_ticks(&t, 30);
    missed(&t, VA, false, TEST_IOMAP_NONE, 1, "taken out meanwhile");
    test_iomap_set(t.iomap, VA, 0x8000, TEST_IOMAP_READ);
    uam_spu_mfc_restart(t.mfc, false);
    CHECK(holds(ls(&t), 0x4000, 16, 1) && holds(ls(&t), 0x5000, 16, 2) && !fault(&t).error, "both");
    tm_free(t.m);
}

/* A line lies in one answer; an answer of nothing stops the run. */
static void test_map_answers(void)
{
    rig t = rig_new(NULL);
    self.page = 64;
    fill(t.main, 0x1000, 0x200, 1);
    cmd(&t, GET, 0, 0x4010, 0x1030, 16);
    CHECK(!fault(&t).error && byte(ls(&t), 0x4010) == pat(1, 0x30), "less than a line");
    static const struct { uint8_t op; uint32_t ea, size, at; } c[] = {
        { GET, 0x1000, 0x80, 0x1040 }, { PUT, 0x1030, 0x20, 0x1040 }, { GETLLAR, 0x1000, 0, 0x1040 },
        { PUTLLUC, 0x1080, 0, 0x10C0 }, { PUTQLLUC, 0x1080, 0, 0x10C0 }, { SDCRZ, 0x1101, 1, 0x1140 },
    };
    for (unsigned i = 0; i < 6; i++) {
        const uint32_t ea = c[i].ea;
        cmd(&t, c[i].op, 0, 0x4000 + (ea & 15), ea, c[i].size);
        missed(&t, c[i].at, c[i].op != GET && c[i].op != GETLLAR, 0, i + 1, "a line divided");
        uam_spu_mfc_restart(t.mfc, true);
    }
    CHECK(holds(t.main, 0x1000, 0x200, 1), "nothing written");
    self.page = 128;
    cmd(&t, GET, 0, 0x4000, 0x1000, 0x200);
    CHECK(holds(ls(&t), 0x4000, 0x200, 1) && !fault(&t).error, "pages of a line");
    /* an answer of no bytes */
    fprintf(stderr, "test_spu_mfc: a refused answer follows\n");
    self.bad = self.asks + 1;
    ls_word(&t, CODE, spu_ila(3, 0x1000)), ls_word(&t, CODE + 4, spu_wrch(3, EAL)), ls_word(&t, CODE + 8, spu_ila(3, 16));
    ls_word(&t, CODE + 12, spu_wrch(3, SIZE)), ls_word(&t, CODE + 16, spu_ila(3, GET)), ls_word(&t, CODE + 20, spu_wrch(3, CMD));
    ls_word(&t, CODE + 24, spu_br(0));
    uam_hart_set_pc(spu(&t), CODE);
    EQ(uam_machine_run(t.m, 100), UAM_STOP_ERROR, "the run stops");
    EQ(uam_hart_pc(spu(&t)), CODE + 24, "behind the command");
    EQ(fault(&t).error, UAM_SPU_MFC_NO_TRANSLATION, "which stands refused");
    uam_spu_mfc_restart(t.mfc, false);
    CHECK(!fault(&t).error && holds(ls(&t), 0, 16, 1), "and can be done");
    tm_free(t.m);
}

static void test_map_snapshots(void)
{
    static const uam_spu_mfc_config slow = { .delay = 9 };
    rig t = rig_on(jit, &slow, false), o = rig_on(!jit, &slow, false);
    page_in(&t, 0, TEST_IOMAP_WRITE);
    put_there(&t, VA + 0xFC0, 0x80, 3);
    fill(ls(&t), 0x4000, 0x200, 4);
    element(&t, 0x3000, 0x10, (uint32_t)VA + 0x100);
    element(&t, 0x3008, 0x80, (uint32_t)VA + 0xFC0);
    cmd(&t, PUT | L, 5, 0x4000, (VA & ~UINT64_C(0xFFFFFFFF)) | 0x3000, 16);
    cmd(&t, GET, 6, 0x5000, VA + 0xFC0, 0x80);
    const uint64_t before = digest(t.m);
    uam_snapshot *early = NULL, *s = NULL;
    CHECK(uam_snapshot_take(t.m, &early) == UAM_OK, "take");
    wait_ticks(&t, 20);
    missed(&t, VA + 0x1000, true, TEST_IOMAP_NONE, 1, "a list");
    CHECK(uam_snapshot_take(t.m, &s) == UAM_OK, "take");
    const uint64_t standing = digest(t.m);
    uint64_t end[2];
    for (unsigned k = 0; k < 2; k++) {
        const rig *x = k ? &o : &t;
        if (k) {
            /* the machine it goes into stands at a miss of its own */
            cmd(&o, GET, 1, 0x100, 0x12340, 16);
            wait_ticks(&o, 20);
            CHECK(uam_snapshot_restore(o.m, s) == UAM_OK, "restore");
            told.error = 1;
            missed(&o, VA + 0x1000, true, TEST_IOMAP_NONE, 1, "restored");
            CHECK(fault(&o).command.list == 0x3008, "its place");
            EQ(digest(o.m), standing, "and taken again the same");
        }
        page_in(x, 1, TEST_IOMAP_WRITE);
        uam_spu_mfc_restart(x->mfc, false);
        CHECK(!fault(x).error && tags(x, 0x60) == 0x60, "both done");
        for (uint32_t i = 0; i < 0x80; i++)
            CHECK(byte(x->main, lies(VA + 0xFC0 + i)) == pat(4, 0x10 + i) && byte(ls(x), 0x5000 + i) == pat(4, 0x10 + i),
                  "byte 0x%x", i);
        end[k] = digest(x->m);
    }
    EQ(end[1], end[0], "the same end");
    /* into one that stands at a miss, a state with none */
    CHECK(uam_snapshot_restore(t.m, s) == UAM_OK && uam_snapshot_restore(t.m, early) == UAM_OK, "back");
    CHECK(!fault(&t).error && !fault(&t).addr, "no error");
    EQ(digest(t.m), before, "as it was");
    uam_snapshot_free(s);
    uam_snapshot_free(early);
    tm_free(t.m);
    tm_free(o.m);
}

static void test_refusals(void)
{
    fprintf(stderr, "test_spu_mfc: five refusals follow\n");
    uam_machine *m = tm_new(&uam_isa_spu), *n = tm_new(&uam_isa_spu);
    uam_space *a = uam_machine_space(m), *b = uam_machine_space(n);
    const uam_spu_mfc_config bad[] = { { .local = a }, { .local = a, .main = b }, { .local = a, .main = a, .queue = 65 },
                                       { .local = a, .main = a, .local_size = 0x3000 } };
    for (unsigned i = 0; i < 4; i++)
        CHECK(!uam_spu_mfc_create(m, "mfc", &bad[i]), "refused");
    const uam_spu_mfc_config good = { .local = a, .main = a };
    CHECK(uam_spu_mfc_create(m, "mfc", &good), "taken");
    CHECK(uam_world_seal(uam_machine_world(m)) != UAM_OK, "but not without the hart's events");
    tm_free(m);
    tm_free(n);
}

int main(void)
{
    for (unsigned b = 0; b < 4; b++) {
        jit = b & 1;
        map = b & 2 ? MAP_SAME : MAP_OPEN;
        test_opcodes();
        test_transfers();
        test_errors();
        test_tags();
        test_lists();
        test_atomics();
        test_others();
        test_proxy();
        test_delay();
        test_reservations();
        test_code();
        test_snapshots();
        test_refusals();
        CHECK(map == MAP_SAME || !self.asks, "nobody is asked");
        printf("test_spu_mfc: %s%s done, %d checks, %d failed\n", jit ? "jit" : "interpreter", map ? ", joined" : "",
               n_checks, n_failed);
    }
    for (unsigned b = 0; b < 2; b++) {
        jit = b;
        map = MAP_TABLE;
        test_misses();
        test_map_small();
        test_map_lists();
        test_map_atomics();
        test_map_late();
        test_map_snapshots();
        map = MAP_SAME;
        test_map_answers();
        printf("test_spu_mfc: %s, translated, done, %d checks, %d failed\n", jit ? "jit" : "interpreter", n_checks, n_failed);
    }
    return n_failed != 0;
}
