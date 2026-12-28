/*
 * test_spu_chan.c - The SPU's channels (isa/spu/spu_chan.c) on the interpreter and the JIT, its
 * programs assembled by spu_asm.h.
 *
 * What is expected is written out from the CBEA, Version 1.02 (sections 8.6, 8.7, 9), and the
 * SPU ISA, Version 1.2 (11). An instruction is a tick here, so times are exact too:
 *
 *   - every channel number, read, written and counted, with nothing behind the ports
 *   - a device behind both ports: values, counts, an rdch and a wrch that wait and are woken
 *     by a timer of the device's, the attempts counted, a channel it has not, one it answers
 *     against the channel map
 *   - the mailboxes, their depths, counts, status register and notices; the signals, replacing
 *     and collecting; what wakes a hart that waits for each
 *   - events: pending, mask, acknowledge and the count of channel 0, phantom events included
 *   - the decrementer: values, its event to the tick, stopping it, a divided clock
 *   - two harts that pass values through their mailboxes, on the instruction clock and on
 *     cycle clocks of different rates
 *   - snapshots cut at every instruction and while the hart waits, into the other backend
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "spu_asm.h"
#include "test_machine.h"
#include "uam/clock.h"
#include "uam/isa/spu.h"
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

#define EQ(got, want, what) do {                                           \
        uint64_t g_ = (got), w_ = (want);                                  \
        CHECK(g_ == w_, "%s: got 0x%llx want 0x%llx", what,                \
              (unsigned long long)g_, (unsigned long long)w_);             \
    } while (0)

#define LS_SIZE 0x40000u
#define CODE    0x100u

static bool jit;   /* the backend under test */

/* ---- a device behind the ports ---------------------------------------------------------- */

/*
 * Channel 40 is read: the device puts 0x100, 0x101, ... in it at the ticks `at` says, one at a
 * time. Channel 41 is written: it takes one value and is free again 50 ticks later. Channel 42
 * is read and written and never blocks. Of the memory flow controller's: 16 to 20, 22, 26
 * keep what is written; 21 takes one command and is free 30 ticks later; 24 has the last
 * command 20 ticks after it, with an event; 12 is what 22 was given.
 */
typedef struct far {
    uam_device dev;
    uint32_t   value, count40, count41, seen41, reg42, seen21, count21, count24;
    uint32_t   reg[32];
    uam_timer  put40, free41, free21, tag;
    uam_spu_port_events_ref events;
} far;

static far *far_of(uam_brick *b) { return (far *)uam_device_of(b); }
static uint64_t now_of(far *f) { return uam_clock_now(uam_machine_clock(f->dev.brick.machine)); }
static void arm(far *f, uam_timer *t, uint64_t when) { uam_clock_arm(uam_machine_clock(f->dev.brick.machine), t, when); }

static void put40(void *ctx)
{
    far *f = ctx;
    f->value++;
    f->count40 = 1;
    uam_spu_call_events(&f->events, 0);
}
static void free41(void *ctx) { ((far *)ctx)->count41 = 1; uam_spu_call_events(&((far *)ctx)->events, 0); }
static void free21(void *ctx) { ((far *)ctx)->count21 = 1; uam_spu_call_events(&((far *)ctx)->events, UAM_SPU_EVENT_QV); }
static void tag(void *ctx) { ((far *)ctx)->count24 = 1; uam_spu_call_events(&((far *)ctx)->events, UAM_SPU_EVENT_TG); }

static uint32_t far_count(void *ctx, unsigned ch)
{
    const far *f = ctx;
    switch (ch) {
    case 40: return f->count40;
    case 41: return f->count41;
    case 42: return 1;
    case 21: return f->count21;
    case 24: return f->count24;
    case 9: case 23: case 25: case 27: return 0;
    default: return ch < 32;
    }
}

static uam_spu_channel_result far_read(void *ctx, unsigned ch, uint32_t *v)
{
    far *f = ctx;
    switch (ch) {
    case 40:
        if (!f->count40)
            return UAM_SPU_CHANNEL_BLOCK;
        f->count40 = 0;
        *v = f->value;
        return UAM_SPU_CHANNEL_DONE;
    case 42: *v = f->reg42; return UAM_SPU_CHANNEL_DONE;
    case 12: *v = f->reg[22]; return UAM_SPU_CHANNEL_DONE;
    case 24:
        if (!f->count24)
            return UAM_SPU_CHANNEL_BLOCK;
        f->count24 = 0;
        *v = f->reg[21];
        return UAM_SPU_CHANNEL_DONE;
    default: return UAM_SPU_CHANNEL_INVALID;
    }
}

static uam_spu_channel_result far_write(void *ctx, unsigned ch, uint32_t v)
{
    far *f = ctx;
    switch (ch) {
    case 41:
        if (!f->count41)
            return UAM_SPU_CHANNEL_BLOCK;
        f->count41 = 0;
        f->seen41 = f->seen41 * 3 + v;
        arm(f, &f->free41, now_of(f) + 50);
        return UAM_SPU_CHANNEL_DONE;
    case 42: f->reg42 = v; return UAM_SPU_CHANNEL_DONE;
    case 21:
        if (!f->count21)
            return UAM_SPU_CHANNEL_BLOCK;
        f->count21 = 0;
        f->seen21++;
        f->reg[21] = v;
        arm(f, &f->free21, now_of(f) + 30);
        arm(f, &f->tag, now_of(f) + 20);
        return UAM_SPU_CHANNEL_DONE;
    case 26: return UAM_SPU_CHANNEL_BLOCK;   /* which the channel map does not let it */
    default:
        if (ch >= 32)
            return UAM_SPU_CHANNEL_INVALID;
        f->reg[ch] = v;
        return UAM_SPU_CHANNEL_DONE;
    }
}

static const uam_spu_port_channel_ops far_channels = { .count = far_count, .read = far_read, .write = far_write };

static void far_reset(uam_brick *b, uam_reset_kind kind)
{
    far *f = far_of(b);
    (void)kind;
    f->value = 0xFF;
    f->count41 = f->count21 = 1;
}

static void far_save(uam_brick *b, uam_state_writer *w)
{
    far *f = far_of(b);
    const uint32_t v[] = { f->value, f->count40, f->count41, f->seen41, f->reg42, f->seen21, f->count21, f->count24 };
    for (unsigned k = 0; k < 8; k++)
        uam_state_put_u32(w, v[k]);
    for (unsigned k = 0; k < 32; k++)
        uam_state_put_u32(w, f->reg[k]);
    uam_state_put_timer(w, &f->put40);
    uam_state_put_timer(w, &f->free41);
    uam_state_put_timer(w, &f->free21);
    uam_state_put_timer(w, &f->tag);
}

static void far_restore(uam_brick *b, uam_state_reader *r)
{
    far *f = far_of(b);
    uint32_t *const v[] = { &f->value, &f->count40, &f->count41, &f->seen41, &f->reg42, &f->seen21, &f->count21, &f->count24 };
    for (unsigned k = 0; k < 8; k++)
        *v[k] = uam_state_get_u32(r);
    for (unsigned k = 0; k < 32; k++)
        f->reg[k] = uam_state_get_u32(r);
    uam_state_get_timer(r, &f->put40);
    uam_state_get_timer(r, &f->free41);
    uam_state_get_timer(r, &f->free21);
    uam_state_get_timer(r, &f->tag);
}

static const uam_device_ops far_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-far", .reset = far_reset, .save = far_save, .restore = far_restore },
};

/* what the notify ends were last given, and how often */
static struct { unsigned n[3]; uint64_t arg[3]; } told;
static void told_0(void *ctx, uint64_t arg) { (void)ctx; told.n[0]++; told.arg[0] = arg; }
static void told_1(void *ctx, uint64_t arg) { (void)ctx; told.n[1]++; told.arg[1] = arg; }
static void told_2(void *ctx, uint64_t arg) { (void)ctx; told.n[2]++; told.arg[2] = arg; }
static const uam_port_notify_ops told_ops[3] = { { told_0 }, { told_1 }, { told_2 } };

/* ---- machines ---------------------------------------------------------------------------- */

static uam_hart *hart(uam_machine *m) { return uam_machine_hart(m, 0); }
static uint64_t now(uam_machine *m) { return uam_clock_now(uam_machine_clock(m)); }

/* A machine, with the device behind the ports for `f`. */
static uam_machine *machine_on(bool on_jit, const uam_spu_config *cfg, far **f)
{
    uam_machine *m = tm_new(&uam_isa_spu);
    if (!m)
        exit(1);
    if (on_jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ls", 0, LS_SIZE) == UAM_OK, "map the local store");
    if (cfg)
        CHECK(uam_spu_configure(hart(m), cfg) == UAM_OK, "configure");
    if (f) {
        *f = (far *)uam_device_new(m, "far", sizeof(**f), &far_ops);
        if (!*f)
            exit(1);
        uam_timer_init(&(*f)->put40, put40, *f);
        uam_timer_init(&(*f)->free41, free41, *f);
        uam_timer_init(&(*f)->free21, free21, *f);
        uam_timer_init(&(*f)->tag, tag, *f);
        uam_brick *b = &(*f)->dev.brick;
        uam_spu_offer_channel(b, "mfc", &far_channels, *f);
        uam_spu_offer_channel(b, "more", &far_channels, *f);
        uam_spu_need_events(b, "events", &(*f)->events, UAM_PORT_REQUIRED);
        CHECK(uam_port_join_named(m, "hart0:mfc", "far:mfc") == UAM_OK
              && uam_port_join_named(m, "hart0:channel", "far:more") == UAM_OK
              && uam_port_join_named(m, "far:events", "hart0:events") == UAM_OK, "join the channels");
    }
    uam_brick *t = tm_receiver(m, "told", NULL, NULL, 0);
    uam_port_offer_notify(t, "inbox", &told_ops[0], NULL);
    uam_port_offer_notify(t, "outbox", &told_ops[1], NULL);
    uam_port_offer_notify(t, "outbox-intr", &told_ops[2], NULL);
    CHECK(uam_port_join_named(m, "hart0:inbox-read", "told:inbox") == UAM_OK
          && uam_port_join_named(m, "hart0:outbox-written", "told:outbox") == UAM_OK
          && uam_port_join_named(m, "hart0:outbox-intr-written", "told:outbox-intr") == UAM_OK, "join the notices");
    memset(&told, 0, sizeof(told));
    return tm_seal_at(m, CODE);
}

static uam_machine *machine(far **f) { return machine_on(jit, NULL, f); }

static void put32(uam_machine *m, uint32_t a, uint32_t w)
{
    const uint8_t b[4] = { (uint8_t)(w >> 24), (uint8_t)(w >> 16), (uint8_t)(w >> 8), (uint8_t)w };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, 4) == UAM_OK, "load a word at 0x%x", a);
}

static void load(uam_machine *m, uint32_t a, const uint32_t *code, size_t size)
{
    for (unsigned k = 0; k < size / 4; k++)
        put32(m, a + 4 * k, code[k]);
}
#define LOAD(m, a, ...) do { const uint32_t c_[] = { __VA_ARGS__ }; load(m, a, c_, sizeof(c_)); } while (0)

/* Register n's preferred slot; the rest of it is checked to be zeros. */
static uint32_t get(uam_machine *m, unsigned n)
{
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    CHECK(!uam_cpu_reg_read(cpu, 16 * n, 64) && !uam_cpu_reg_read(cpu, 16 * n + 8, 32), "register %u's other slots", n);
    return (uint32_t)uam_cpu_reg_read(cpu, 16 * n + 12, 32);
}

/* All ones but for the preferred slot. */
static void set(uam_machine *m, unsigned n, uint32_t v)
{
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    uam_cpu_reg_write(cpu, 16 * n, 64, UINT64_MAX);
    uam_cpu_reg_write(cpu, 16 * n + 8, 64, (uint64_t)v << 32 | UINT32_MAX);
}

/* Execute one instruction. */
static void step(uam_machine *m, uint32_t insn)
{
    put32(m, 0x80, insn);
    uam_hart_set_pc(hart(m), 0x80);
    EQ(uam_machine_run(m, 1), UAM_STOP_INSN_LIMIT, "one instruction");
    EQ(uam_hart_pc(hart(m)), 0x84, "done");
}
static uint32_t rd(uam_machine *m, unsigned ch) { set(m, 60, 0x60606060); step(m, spu_rdch(60, (int)ch)); return get(m, 60); }
static uint32_t cnt(uam_machine *m, unsigned ch) { set(m, 61, 0x61616161); step(m, spu_rchcnt(61, (int)ch)); return get(m, 61); }
static void wr(uam_machine *m, unsigned ch, uint32_t v) { set(m, 62, v); step(m, spu_wrch(62, (int)ch)); }

/* ---- every channel number ------------------------------------------------------------------ */

/* The CBEA's Table 9-2, for the hart's own channels: r, w, blocking in capitals; the count
 * after reset. */
static const struct { uint8_t ch; char way; uint8_t count; } own[] = {
    { 0, 'R', 0 }, { 1, 'w', 1 }, { 2, 'w', 1 }, { 3, 'R', 0 }, { 4, 'R', 0 }, { 7, 'w', 1 }, { 8, 'r', 1 },
    { 11, 'r', 1 }, { 13, 'r', 1 }, { 14, 'w', 1 }, { 15, 'r', 1 }, { 28, 'W', 1 }, { 29, 'R', 4 }, { 30, 'W', 1 },
};

static void test_map(void)
{
    for (unsigned ch = 0; ch < 128; ch++) {
        char way = 0;
        uint32_t count = 0;
        for (unsigned k = 0; k < sizeof(own) / sizeof(own[0]); k++)
            if (own[k].ch == ch) {
                way = own[k].way;
                count = ch == 29 ? 0 : own[k].count;
            }
        for (unsigned write = 0; write < 2; write++) {
            uam_machine *m = machine(NULL);
            EQ(cnt(m, ch), count, "the count from reset, 0 for no channel");
            set(m, 5, 0x1234);
            put32(m, CODE, write ? spu_wrch(5, (int)ch) : spu_rdch(5, (int)ch));
            put32(m, CODE + 4, spu_stop(1));
            uam_hart_set_pc(hart(m), CODE);
            const uint64_t before = uam_hart_icount(hart(m));
            EQ(uam_machine_run(m, 10), UAM_STOP_DEADLOCK, "to the end");
            const bool exists = way && (write ? (way | 32) == 'w' : (way | 32) == 'r');
            const bool waits = exists && !count;
            const uint32_t want = !exists ? UAM_SPU_STATUS_CHANNEL : waits ? UAM_SPU_STATUS_RUNNING
                                                                         : UAM_SPU_STATUS_STOPPED | 1u << 16;
            CHECK((uam_spu_status(hart(m)) & ~8u) == want, "channel %u %s: status %08x want %08x", ch,
                  write ? "written" : "read", uam_spu_status(hart(m)), want);
            EQ(uam_hart_pc(hart(m)), exists && !waits ? CODE + 8 : CODE, "where it stands");
            EQ(uam_hart_icount(hart(m)) - before, exists && !waits ? 2 : 1, "its instructions");
            tm_free(m);
        }
    }
}

/* ---- the device's channels ------------------------------------------------------------------ */

static void test_device(void)
{
    far *f;
    uam_machine *m = machine(&f);
    /* a read that waits: at tick 1 it finds nothing; woken at tick 1000; the attempt again */
    LOAD(m, CODE, spu_ila(3, 7), spu_rdch(4, 40), spu_rchcnt(5, 40), spu_stop(2));
    arm(f, &f->put40, 1000);
    EQ(uam_machine_run(m, 2), UAM_STOP_INSN_LIMIT, "to the wait");
    EQ(uam_hart_pc(hart(m)), CODE + 4, "it waits at the instruction");
    EQ(now(m), 2, "the attempt took a tick");
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "woken, to the stop");
    EQ(uam_spu_status(hart(m)), 0x00020002, "the stop");
    EQ(get(m, 4), 0x100, "the value");
    EQ(get(m, 5), 0, "the count behind it");
    EQ(uam_hart_icount(hart(m)), 5, "the instruction that waited counts for each of its two attempts");
    EQ(now(m), 1003, "nothing of the wait is executed");

    /* one that does not wait */
    f->count40 = 1;
    const uint64_t t = uam_hart_icount(hart(m));
    EQ(uam_spu_run(hart(m), CODE + 4), UAM_OK, "again");
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "to the stop");
    EQ(uam_hart_icount(hart(m)) - t, 3, "one attempt");

    /* writes to a full channel: 4 of them, 50 ticks apart */
    LOAD(m, 0x200, spu_ila(3, 4), spu_wrch(3, 41), spu_ai(3, 3, -1), spu_brnz(3, -2), spu_stop(3));
    EQ(uam_spu_run(hart(m), 0x200), UAM_OK, "start");
    const uint64_t t0 = now(m), n0 = uam_hart_icount(hart(m));
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "to the stop");
    EQ(f->seen41, ((4 * 3 + 3) * 3 + 2) * 3 + 1, "each value once, in order");
    EQ(uam_hart_icount(hart(m)) - n0, 1 + 4 * 3 + 3 + 1, "three of the four waited");
    /* the run goes on to the device's last timer, 50 ticks after the last write */
    CHECK(now(m) - t0 >= 200 && now(m) - t0 < 210, "50 ticks apart: %llu", (unsigned long long)(now(m) - t0));

    /* channels that do not block, and the memory flow controller's */
    EQ(uam_spu_run(hart(m), 0), UAM_OK, "start");
    wr(m, 42, 0xCAFE0042);
    EQ(rd(m, 42), 0xCAFE0042, "read back");
    EQ(cnt(m, 42), 1, "its count");
    EQ(cnt(m, 43), 0, "a channel it has not");
    for (unsigned ch = 16; ch < 23; ch++)
        wr(m, ch, 0x10000 + ch);
    CHECK(f->reg[16] == 0x10010 && f->reg[17] == 0x10011 && f->reg[18] == 0x10012 && f->reg[19] == 0x10013
          && f->reg[20] == 0x10014 && f->seen21 == 1, "a command");
    EQ(rd(m, 12), 0x10016, "the tag mask");
    EQ(cnt(m, 21), 0, "the queue is full");
    LOAD(m, 0x300, spu_rdch(4, 24), spu_wrch(4, 21), spu_stop(4));
    uam_hart_set_pc(hart(m), 0x300);
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "a tag status and another command");
    EQ(get(m, 4), 0x10015, "the tag status");
    EQ(f->seen21, 2, "the second command");

    /* what the device refuses, and what the channel map does: a write to a read channel, a read
     * of a written one, neither shown to the device, and a wait on one that never blocks */
    static const struct { uint8_t ch; bool write; } bad[] = { { 43, false }, { 43, true }, { 24, true }, { 16, false }, { 26, true } };
    for (unsigned k = 0; k < 5; k++) {
        set(m, 5, 0x55);
        put32(m, 0x400, bad[k].write ? spu_wrch(5, bad[k].ch) : spu_rdch(5, bad[k].ch));
        EQ(uam_spu_run(hart(m), 0x400), UAM_OK, "start");
        EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "an invalid channel stops the hart");
        EQ(uam_spu_status(hart(m)), UAM_SPU_STATUS_CHANNEL, "its status");
        EQ(uam_hart_pc(hart(m)), 0x400, "its pc");
        EQ(uam_cpu_reg_read(uam_machine_cpu(m, 0), 16 * 5 + 12, 32), 0x55, "RT is as it was");
    }
    tm_free(m);
}

/* ---- mailboxes and signals ------------------------------------------------------------------- */

static void test_mailboxes(void)
{
    static const uam_spu_config deep = { .name = "deep", .ls_size = LS_SIZE, .inbox = 16, .outbox = 3, .outbox_intr = 2 };
    uam_machine *m = machine(NULL);
    uam_hart *h = hart(m);
    uint32_t v = 0;
    EQ(uam_spu_mailbox_status(h), 0x000400, "4 entries free, none written");
    CHECK(!uam_spu_outbox_get(h, &v) && !uam_spu_outbox_intr_get(h, &v), "empty");
    for (uint32_t round = 0; round < 7; round++) {   /* around the queue's end */
        for (uint32_t k = 0; k < 4; k++)
            CHECK(uam_spu_inbox_put(h, round * 16 + k), "put %u", k);
        CHECK(!uam_spu_inbox_put(h, 99), "full");
        EQ(uam_spu_mailbox_status(h), 0x000000, "none free");
        EQ(cnt(m, 29), 4, "entries to read");
        for (uint32_t k = 0; k < 3; k++) {
            EQ(rd(m, 29), round * 16 + k, "in order");
            EQ(told.arg[0], 3 - k, "the notice: the entries left");
        }
        EQ(uam_spu_mailbox_status(h), 0x000300, "three free");
        EQ(rd(m, 29), round * 16 + 3, "the last");
    }
    EQ(told.n[0], 28, "a notice for each read");
    wr(m, 28, 0xAA);
    wr(m, 30, 0xBB);
    EQ(cnt(m, 28), 0, "full");
    EQ(cnt(m, 30), 0, "full");
    EQ(uam_spu_mailbox_status(h), 0x010401, "one in each");
    CHECK(told.n[1] == 1 && told.arg[1] == 1 && told.n[2] == 1 && told.arg[2] == 1, "the notices of the writes");
    CHECK(uam_spu_outbox_get(h, &v) && v == 0xAA && uam_spu_outbox_intr_get(h, &v) && v == 0xBB, "read");
    EQ(uam_spu_mailbox_status(h), 0x000400, "empty again");

    /* waiting for each: a deadlock until the other side acts */
    LOAD(m, 0x200, spu_rdch(3, 29), spu_wrch(3, 28), spu_wrch(3, 28), spu_wrch(3, 30), spu_wrch(3, 30),
         spu_rdch(4, 3), spu_rdch(5, 4), spu_stop(5));
    uam_hart_set_pc(h, 0x200);
    const uint64_t n = uam_hart_icount(h);
    static const uint32_t waits[] = { 0x200, 0x208, 0x210, 0x214, 0x218 };
    for (unsigned k = 0; k < 5; k++) {
        EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "it waits");
        EQ(uam_hart_pc(h), waits[k], "at the instruction");
        EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "still");
        switch (k) {
        case 0: CHECK(uam_spu_inbox_put(h, 0x77), "put"); break;
        case 1: CHECK(uam_spu_outbox_get(h, &v) && v == 0x77, "get"); break;
        case 2: CHECK(uam_spu_outbox_intr_get(h, &v) && v == 0x77, "get"); break;
        case 3: uam_spu_signal(h, 2, 0x22); EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "the other signal does not wake it");
                EQ(uam_hart_pc(h), waits[k], "at the instruction"); uam_spu_signal(h, 1, 0x11); break;
        default: break;
        }
        if (k == 3) {   /* the second signal is there already */
            EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "to the stop");
            break;
        }
    }
    EQ(uam_spu_status(h), 0x00050002, "stopped");
    EQ(uam_hart_icount(h) - n, 8 + 4, "each wait is one more attempt");
    CHECK(get(m, 4) == 0x11 && get(m, 5) == 0x22, "the signals");
    tm_free(m);

    m = machine_on(jit, &deep, NULL);
    h = hart(m);
    EQ(uam_spu_mailbox_status(h), 0x001000, "16 deep");
    for (uint32_t k = 0; k < 16; k++)
        CHECK(uam_spu_inbox_put(h, k), "put %u", k);
    CHECK(!uam_spu_inbox_put(h, 16), "full");
    EQ(cnt(m, 29), 16, "its count");
    EQ(cnt(m, 28), 3, "3 deep");
    EQ(cnt(m, 30), 2, "2 deep");
    wr(m, 28, 1), wr(m, 28, 2), wr(m, 30, 3);
    EQ(cnt(m, 28), 1, "one free");
    EQ(uam_spu_mailbox_status(h), 0x010002, "the status");
    CHECK(uam_spu_outbox_get(h, &v) && v == 1 && uam_spu_outbox_get(h, &v) && v == 2, "in order");
    tm_free(m);
}

static void test_signals(void)
{
    static const uam_spu_config cfg = { .name = "or", .ls_size = LS_SIZE, .signal_or = UAM_SPU_SIGNAL_OR_2 };
    uam_machine *m = machine_on(jit, &cfg, NULL);
    uam_hart *h = hart(m);
    EQ(uam_spu_signal_modes(h), UAM_SPU_SIGNAL_OR_2, "the modes from reset");
    for (unsigned n = 1; n <= 2; n++) {
        EQ(cnt(m, 2 + n), 0, "no signal");
        uam_spu_signal(h, n, 0x0F01);
        uam_spu_signal(h, n, 0xF010);
        EQ(cnt(m, 2 + n), 1, "the count is 1 at most");
        EQ(uam_spu_signal_value(h, n), n == 1 ? 0xF010 : 0xFF11, "replaced or collected");
        EQ(rd(m, 2 + n), n == 1 ? 0xF010 : 0xFF11, "read");
        EQ(cnt(m, 2 + n), 0, "taken");
        EQ(uam_spu_signal_value(h, n), 0, "and gone");
        uam_spu_signal(h, n, 0x4000);
        EQ(rd(m, 2 + n), 0x4000, "nothing of the last one");
        uam_spu_signal(h, n, 0);
        EQ(cnt(m, 2 + n), 1, "a signal of 0 is one");
        EQ(rd(m, 2 + n), 0, "read");
    }
    uam_spu_set_signal_modes(h, UAM_SPU_SIGNAL_OR_1);
    uam_spu_signal(h, 1, 1), uam_spu_signal(h, 1, 2), uam_spu_signal(h, 2, 1), uam_spu_signal(h, 2, 2);
    CHECK(rd(m, 3) == 3 && rd(m, 4) == 2, "the modes changed");
    CHECK(uam_machine_reset(m, CODE) == UAM_OK, "reset");
    EQ(uam_spu_signal_modes(h), UAM_SPU_SIGNAL_OR_2, "the model's again");
    tm_free(m);
}

/* ---- events ------------------------------------------------------------------------------------ */

static void test_events(void)
{
    uam_machine *m = machine(NULL);
    uam_hart *h = hart(m);
    uint32_t v;
    wr(m, 1, 0xFFFFE004);
    EQ(rd(m, 11), 0xFFFFE004, "the mask reads as written");
    wr(m, 1, 0);

    /* each of the hart's own, and those raised from outside; masked they pend and do not count */
    for (unsigned bit = 0; bit < 32; bit++) {
        const uint32_t e = UINT32_C(1) << bit;
        switch (e) {
        case UAM_SPU_EVENT_MB: uam_spu_inbox_put(h, 1); break;
        case UAM_SPU_EVENT_LE: wr(m, 28, 1); uam_spu_outbox_get(h, &v); break;
        case UAM_SPU_EVENT_ME: wr(m, 30, 1); uam_spu_outbox_intr_get(h, &v); break;
        case UAM_SPU_EVENT_S1: uam_spu_signal(h, 1, 1); break;
        case UAM_SPU_EVENT_S2: uam_spu_signal(h, 2, 1); break;
        case UAM_SPU_EVENT_TM: wr(m, 7, 0x80000000); break;   /* from 0: the top bit rises */
        default: uam_spu_raise_events(h, e); break;
        }
        EQ(cnt(m, 0), 0, "a masked event does not count");
        wr(m, 1, 0xFFFFFFFF);   /* a mask that enables what pends */
        EQ(cnt(m, 0), (e & UAM_SPU_EVENTS) != 0, "enabled, a pending one does");
        if (e & UAM_SPU_EVENTS) {
            EQ(rd(m, 0), e, "the event");
            EQ(cnt(m, 0), 0, "reading takes the count");
            uam_spu_raise_events(h, 0);
            EQ(cnt(m, 0), 0, "though it still pends");
            wr(m, 2, ~e);
            EQ(cnt(m, 0), 1, "an acknowledge that leaves one counts it anew");
            EQ(rd(m, 0), e, "still the event");
            wr(m, 1, 0);
            wr(m, 2, e);        /* acknowledged while masked */
            wr(m, 1, 0xFFFFFFFF);
            EQ(cnt(m, 0), 0, "gone");
        }
        wr(m, 1, 0);
        if (e == UAM_SPU_EVENT_MB)
            rd(m, 29);
    }
    rd(m, 3), rd(m, 4);

    /* only a count that leaves 0 is an event */
    wr(m, 1, UAM_SPU_EVENT_MB | UAM_SPU_EVENT_S1);
    uam_spu_inbox_put(h, 1);
    wr(m, 2, UAM_SPU_EVENT_MB);
    EQ(rd(m, 0), 0, "a phantom event: counted, then acknowledged");
    uam_spu_inbox_put(h, 2);
    EQ(cnt(m, 0), 0, "a second entry is none");
    rd(m, 29), rd(m, 29);
    uam_spu_inbox_put(h, 3);
    EQ(rd(m, 0), UAM_SPU_EVENT_MB, "the first after an empty mailbox is");
    uam_spu_signal(h, 1, 1);
    EQ(rd(m, 0), UAM_SPU_EVENT_MB | UAM_SPU_EVENT_S1, "both pend until they are acknowledged");
    uam_spu_signal(h, 1, 1);
    EQ(cnt(m, 0), 0, "a signal onto a signal is none");
    wr(m, 1, UAM_SPU_EVENT_S1);
    EQ(cnt(m, 0), 1, "writing the mask counts what pends under it");
    EQ(rd(m, 0), UAM_SPU_EVENT_S1, "the masked one is not shown");
    wr(m, 2, UAM_SPU_EVENTS);

    rd(m, 3);
    /* waiting for an event; a disabled one does not wake */
    LOAD(m, 0x200, spu_rdch(3, 0), spu_stop(6));
    uam_hart_set_pc(h, 0x200);
    uam_spu_raise_events(h, UAM_SPU_EVENT_A);
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "it waits");
    EQ(uam_hart_pc(h), 0x200, "at the instruction");
    EQ(cnt(m, 0), 0, "moved elsewhere, it does not wait");
    uam_hart_set_pc(h, 0x200);
    uam_spu_signal(h, 1, 1);
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "woken");
    EQ(uam_spu_status(h), 0x00060002, "stopped");
    EQ(get(m, 3), UAM_SPU_EVENT_S1, "the event");
    CHECK(uam_machine_reset(m, CODE) == UAM_OK, "reset");
    EQ(rd(m, 11), 0, "no mask after a reset");
    wr(m, 1, 0xFFFFFFFF);
    EQ(cnt(m, 0), 0, "and nothing pending");
    tm_free(m);
}

/* ---- the decrementer ------------------------------------------------------------------------------ */

static void test_decrementer(void)
{
    uam_machine *m = machine(NULL);
    uam_hart *h = hart(m);
    EQ(rd(m, 8), 0, "0 from reset");
    EQ(rd(m, 8), 0, "and it does not count");
    wr(m, 7, 1000);
    EQ(rd(m, 8), 999, "an instruction on");
    EQ(rd(m, 8), 998, "and another");
    /* unmasked: an event 101 ticks after the write of 100, for one who waits */
    LOAD(m, 0x200, spu_ila(3, 100), spu_ila(4, UAM_SPU_EVENT_TM), spu_wrch(4, 1), spu_wrch(3, 7), spu_rdch(5, 0),
         spu_rdch(6, 8), spu_stop(1));
    uam_hart_set_pc(h, 0x200);
    const uint64_t t = now(m);
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "to the stop");
    EQ(get(m, 5), UAM_SPU_EVENT_TM, "the event");
    /* An instruction acts at the end of its tick: the write at t + 4. 100 - 101 is all ones
     * at t + 105, where the rdch goes on; two instructions later the value is two less. */
    EQ(now(m), t + 4 + 101 + 3, "to the tick");
    EQ(get(m, 6), 0xFFFFFFFD, "it counts on below 0");

    /* running code finds it counted at the same tick: a loop that polls the count */
    EQ(uam_spu_run(h, 0x300), UAM_OK, "start");
    LOAD(m, 0x300, spu_wrch(4, 2), spu_wrch(3, 7), spu_ai(7, 7, 1), spu_rchcnt(5, 0), spu_brz(5, -2), spu_rdch(6, 8),
         spu_stop(2));
    set(m, 7, 0);
    EQ(uam_machine_run(m, 1000), UAM_STOP_DEADLOCK, "to the stop");
    /* the poll of pass n is 3n - 1 ticks after the write; the first at 101 or later is pass 34 */
    EQ(uam_cpu_reg_read(uam_machine_cpu(m, 0), 16 * 7 + 12, 32), 34, "the passes");
    EQ(get(m, 6), (uint32_t)(100 - (3 * 34 - 1) - 2), "the value then");

    /* a value of 0: an event after one interval; the top bit rising with the write: at once */
    EQ(uam_spu_run(h, 0), UAM_OK, "start");
    EQ(rd(m, 0), UAM_SPU_EVENT_TM, "the loop's event");
    wr(m, 2, UAM_SPU_EVENT_TM);
    EQ(cnt(m, 0), 0, "none");
    wr(m, 7, 5);
    wr(m, 7, 0);
    EQ(cnt(m, 0), 1, "after one interval");
    EQ(rd(m, 0), UAM_SPU_EVENT_TM, "the event");
    wr(m, 2, UAM_SPU_EVENT_TM);
    wr(m, 7, 0xF0000000);
    EQ(cnt(m, 0), 0, "the top bit was 1 already");
    wr(m, 7, 0x70000000);
    EQ(cnt(m, 0), 0, "it falls");
    wr(m, 7, 0xF0000000);
    EQ(cnt(m, 0), 1, "it rises");
    rd(m, 0);
    wr(m, 2, UAM_SPU_EVENT_TM);

    /* stopped by an acknowledge while masked, and only then; it keeps its value */
    wr(m, 7, 500);
    wr(m, 2, UAM_SPU_EVENT_TM);
    CHECK(rd(m, 8) != rd(m, 8), "an acknowledge while enabled does not stop it");
    wr(m, 1, 0);
    CHECK(rd(m, 8) != rd(m, 8), "nor does the mask");
    wr(m, 2, UAM_SPU_EVENTS & ~UAM_SPU_EVENT_TM);
    CHECK(rd(m, 8) != rd(m, 8), "nor another event's");
    const uint32_t last = rd(m, 8);
    wr(m, 2, UAM_SPU_EVENT_TM);
    const uint32_t kept = rd(m, 8);
    EQ(kept, last - 1, "stopped with its value");
    EQ(rd(m, 8), kept, "for good");
    wr(m, 1, UAM_SPU_EVENT_TM);
    LOAD(m, 0x400, spu_rdch(5, 0), spu_stop(3));
    uam_hart_set_pc(h, 0x400);
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "no event ever");
    EQ(uam_hart_pc(h), 0x400, "it waits");
    tm_free(m);

    /* a masked event is there when it is asked for, 2^32 ticks after the last one too */
    m = machine(NULL);
    h = hart(m);
    wr(m, 7, 10);
    LOAD(m, 0x400, spu_br(0));
    uam_hart_set_pc(h, 0x400);
    EQ(uam_machine_run(m, 50), UAM_STOP_INSN_LIMIT, "time passes");
    wr(m, 1, UAM_SPU_EVENT_TM);
    EQ(rd(m, 0), UAM_SPU_EVENT_TM, "it pended");
    wr(m, 2, UAM_SPU_EVENT_TM);
    LOAD(m, 0x500, spu_rdch(5, 0), spu_rdch(6, 8), spu_stop(4));
    uam_hart_set_pc(h, 0x500);
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "to the next one");
    EQ(uam_spu_status(h), 0x00040002, "stopped");
    EQ(now(m), 1 + 11 + (UINT64_C(1) << 32) + 3, "2^32 ticks after the first");
    EQ(get(m, 6), 0xFFFFFFFD, "the value");
    tm_free(m);

    static const uam_spu_config slow = { .name = "slow", .ls_size = LS_SIZE, .dec_div = 8 };
    m = machine_on(jit, &slow, NULL);
    h = hart(m);
    LOAD(m, CODE, spu_ila(3, 9), spu_ila(4, UAM_SPU_EVENT_TM), spu_wrch(4, 1), spu_wrch(3, 7), spu_rdch(5, 0), spu_stop(1));
    EQ(uam_machine_run(m, 100), UAM_STOP_DEADLOCK, "to the stop");
    EQ(now(m), 8 * 10 + 2, "10 counts of 8 ticks from tick 0's");
    tm_free(m);
}

/* ---- snapshots ------------------------------------------------------------------------------------- */

static uint64_t digest(uam_machine *m)
{
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "take");
    const uint64_t d = s ? uam_snapshot_digest(s) : 0;
    uam_snapshot_free(s);
    return d;
}

/* A program that waits for the device, the decrementer and a full channel, and uses the rest. */
static void load_all(uam_machine *m, far *f)
{
    LOAD(m, CODE, spu_ila(3, UAM_SPU_EVENT_TM | UAM_SPU_EVENT_TG), spu_wrch(3, 1), spu_ila(4, 60), spu_wrch(4, 7),
         spu_rdch(10, 0), spu_wrch(3, 2), spu_rdch(11, 40), spu_wrch(11, 41), spu_wrch(4, 41), spu_wrch(11, 22),
         spu_wrch(11, 21), spu_rdch(12, 0), spu_rdch(13, 24), spu_wrch(3, 21), spu_rdch(14, 29), spu_wrch(14, 28),
         spu_rdch(15, 3), spu_wrch(3, 14), spu_rdch(16, 15), spu_rdch(17, 8), spu_stop(0x99));
    arm(f, &f->put40, 300);
    uam_spu_inbox_put(hart(m), 0x1111);
    uam_spu_inbox_put(hart(m), 0x2222);
    uam_spu_signal(hart(m), 1, 0x3333);
}

static void test_snapshots(void)
{
    far *f;
    uam_machine *m = machine(&f);
    load_all(m, f);
    EQ(uam_machine_run(m, 1000), UAM_STOP_DEADLOCK, "to the stop");
    EQ(uam_spu_status(hart(m)), 0x00990002, "stopped");
    const uint64_t end = uam_hart_icount(hart(m)), t = now(m), want = digest(m);
    EQ(end, 21 + 5, "five of them waited");
    CHECK(get(m, 10) == UAM_SPU_EVENT_TM && get(m, 11) == 0x100 && get(m, 12) == UAM_SPU_EVENT_TG
          && get(m, 13) == 0x100 && get(m, 14) == 0x1111 && get(m, 15) == 0x3333, "what it read");
    tm_free(m);
    far *g;
    uam_machine *o = machine_on(!jit, NULL, &g);
    for (unsigned cut = 0; cut <= end; cut++) {
        m = machine(&f);
        load_all(m, f);
        if (cut)
            uam_machine_run(m, cut);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "take");
        tm_free(m);
        CHECK(uam_snapshot_restore(o, s) == UAM_OK, "restore at %u", cut);
        EQ(uam_machine_run(o, 1000), UAM_STOP_DEADLOCK, "to the end");
        EQ(now(o), t, "at the same tick");
        CHECK(digest(o) == want, "cut at %u: another end", cut);
        uam_snapshot_free(s);
    }
    /* in the middle of a wait, by time */
    for (uint64_t at = 10; at < t; at += 13) {
        m = machine(&f);
        load_all(m, f);
        uam_machine_set_max_time(m, at);
        EQ(uam_machine_run(m, 0), UAM_STOP_TIME_LIMIT, "to the cut");
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "take");
        tm_free(m);
        CHECK(uam_snapshot_restore(o, s) == UAM_OK, "restore at tick %llu", (unsigned long long)at);
        EQ(uam_machine_run(o, 1000), UAM_STOP_DEADLOCK, "to the end");
        CHECK(digest(o) == want, "cut at tick %llu: another end", (unsigned long long)at);
        uam_snapshot_free(s);
    }
    /* mailboxes partly read, the modes, a mask; and refused by other depths */
    CHECK(uam_machine_reset(o, CODE) == UAM_OK, "reset");
    uam_spu_set_signal_modes(hart(o), UAM_SPU_SIGNAL_OR_1);
    for (uint32_t k = 1; k <= 4; k++)
        uam_spu_inbox_put(hart(o), k);
    rd(o, 29), rd(o, 29);
    uam_spu_inbox_put(hart(o), 5);
    wr(o, 28, 6), wr(o, 1, 0x1FFF);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(o, &s) == UAM_OK, "take");
    m = machine(&f);
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore");
    CHECK(rd(m, 29) == 3 && rd(m, 29) == 4 && rd(m, 29) == 5 && cnt(m, 29) == 0, "the mailbox");
    uint32_t v = 0;
    CHECK(uam_spu_outbox_get(hart(m), &v) && v == 6, "the outbound one");
    EQ(uam_spu_signal_modes(hart(m)), UAM_SPU_SIGNAL_OR_1, "the modes");
    EQ(rd(m, 11), 0x1FFF, "the mask");
    tm_free(m);
    fprintf(stderr, "test_spu_chan: a refused restore follows\n");
    static const uam_spu_config other = { .name = "other", .ls_size = LS_SIZE, .inbox = 2 };
    m = machine_on(jit, &other, &f);
    CHECK(uam_snapshot_restore(m, s) != UAM_OK, "another depth refuses it");
    tm_free(m);
    uam_snapshot_free(s);
    tm_free(o);
}

/* ---- two harts --------------------------------------------------------------------------------------- */

/* What each hart writes to its outbound mailbox goes to the other's inbound one. */
static void relay(void *ctx, uint64_t arg)
{
    uam_hart **pair = ctx;
    uint32_t v = 0;
    CHECK(arg == 1 && uam_spu_outbox_get(pair[0], &v) && uam_spu_inbox_put(pair[1], v), "relay a value");
}
static const uam_port_notify_ops relay_ops = { .notify = relay };

static void test_two(bool cycles)
{
    uam_machine *m = tm_new(&uam_isa_spu);
    uam_hart *h1 = m ? uam_machine_add_hart(m, "hart1", &uam_isa_spu) : NULL;
    uam_space *s1 = m ? uam_space_new(m, "ls1") : NULL;
    if (!h1 || !s1)
        exit(1);
    uam_hart *way[2][2] = { { hart(m), h1 }, { h1, hart(m) } };
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ls", 0, LS_SIZE) == UAM_OK
          && uam_space_map_ram(s1, "ls", 0, LS_SIZE) == UAM_OK && uam_hart_set_space(h1, s1) == UAM_OK, "map");
    uam_brick *b = tm_receiver(m, "relay", NULL, NULL, 0);
    uam_port_offer_notify(b, "a", &relay_ops, way[0]);
    uam_port_offer_notify(b, "b", &relay_ops, way[1]);
    CHECK(uam_port_join_named(m, "hart0:outbox-written", "relay:a") == UAM_OK
          && uam_port_join_named(m, "hart1:outbox-written", "relay:b") == UAM_OK, "join");
    if (cycles) {
        uam_clock *c0 = uam_cycle_clock(m, "c0", uam_machine_clock(m), 1, 2),
                  *c1 = uam_cycle_clock(m, "c1", uam_machine_clock(m), 1, 5);
        CHECK(c0 && c1 && uam_hart_set_clock(hart(m), c0) == UAM_OK && uam_hart_set_clock(h1, c1) == UAM_OK, "clocks");
    }
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    tm_seal_at(m, CODE);
    /* hart 0 sends 200 values and adds up the answers; hart 1 answers each with its double */
    LOAD(m, CODE, spu_ila(3, 200), spu_il(5, 0), spu_wrch(3, 28), spu_rdch(4, 29), spu_a(5, 5, 4), spu_ai(3, 3, -1),
         spu_brnz(3, -4), spu_stop(1));
    const uint32_t other[] = { spu_rdch(4, 29), spu_a(4, 4, 4), spu_wrch(4, 28), spu_br(-3) };
    for (unsigned k = 0; k < 4; k++) {
        const uint8_t w[4] = { (uint8_t)(other[k] >> 24), (uint8_t)(other[k] >> 16), (uint8_t)(other[k] >> 8), (uint8_t)other[k] };
        CHECK(uam_space_load_bytes(s1, CODE + 4 * k, w, 4) == UAM_OK, "the second hart's code");
    }
    EQ(uam_machine_run(m, 100000), UAM_STOP_DEADLOCK, "one stops, the other waits");
    EQ(uam_spu_status(hart(m)), 0x00010002, "the first");
    EQ(uam_cpu_reg_read(uam_machine_cpu(m, 0), 16 * 5 + 12, 32), 200 * 201, "the sum of the answers");
    EQ(uam_hart_pc(h1), CODE, "the second waits for more");
    /* each waited for each value: one attempt more a value, or none where it was there already */
    CHECK(uam_hart_icount(h1) <= 200 * 5 + 1, "nothing spins: %llu", (unsigned long long)uam_hart_icount(h1));
    tm_free(m);
}

static void test_refusals(void)
{
    uam_machine *m = tm_new(&uam_isa_spu);
    const uam_spu_config bad[] = { { .ls_size = LS_SIZE, .inbox = 17 }, { .ls_size = LS_SIZE, .outbox = 17 },
                                   { .ls_size = LS_SIZE, .outbox_intr = 17 }, { .ls_size = LS_SIZE, .signal_or = 4 } };
    for (unsigned k = 0; k < 4; k++)
        EQ(uam_spu_configure(hart(m), &bad[k]), UAM_ERR_INVALID, "a malformed model");
    uint32_t v = 0;
    CHECK(!uam_spu_inbox_put(NULL, 1) && !uam_spu_outbox_get(NULL, &v) && !uam_spu_outbox_intr_get(NULL, &v)
          && !uam_spu_mailbox_status(NULL) && !uam_spu_signal_value(NULL, 1) && !uam_spu_signal_modes(NULL), "no hart");
    uam_spu_signal(NULL, 1, 1), uam_spu_set_signal_modes(NULL, 1), uam_spu_raise_events(NULL, 1);
    uam_spu_signal(hart(m), 0, 1), uam_spu_signal(hart(m), 3, 1);
    tm_free(m);
}

int main(void)
{
    for (unsigned b = 0; b < 2; b++) {
        jit = b;
        test_map();
        test_device();
        test_mailboxes();
        test_signals();
        test_events();
        test_decrementer();
        test_snapshots();
        test_two(false);
        test_two(true);
        test_refusals();
        printf("test_spu_chan: %s done, %d checks, %d failed\n", b ? "jit" : "interpreter", n_checks, n_failed);
    }
    return n_failed != 0;
}
