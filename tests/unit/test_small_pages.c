/*
 * test_small_pages.c - Mappings and rights finer than the core's 4 KiB page: what the
 * executors keep of an answer (the JIT's data-TLB, translated code and the marks that find
 * writes to it) holds for the part it was given for and no further.
 *
 *   AVR32B   pages of 1 KiB: neighbours in one 4 KiB mapped to unrelated frames, with other
 *            rights, or not at all; under a larger page that also matches; code across them,
 *            rewritten and remapped; a tlbw between two loads; a snapshot restored
 *   AVR32A   the MPU's sixteenths of a region, 256 bytes in the least
 *   8051     a code-bank window of 1 KiB, whose 4 KiB begins in the common area
 *
 * Every case runs on the interpreter and on the JIT, against values written here.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../../isa/avr32/avr32.h"
#include "../../isa/avr32/avr32_op.h"
#include "test_machine.h"
#include "uam/guard.h"
#include "uam/isa/avr32.h"
#include "uam/isa/mcs51.h"
#include "uam/snapshot.h"

static int n_checks, n_failed;
static const char *on = "interp";

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__, on);  \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)
#define EQ(got, want, ...) do {                                            \
        const unsigned long long g_ = (got), w_ = (want);                  \
        char what_[96];                                                    \
        snprintf(what_, sizeof(what_), __VA_ARGS__);                       \
        CHECK(g_ == w_, "%s: got 0x%llx want 0x%llx", what_, g_, w_);      \
    } while (0)

/* ---- AVR32 ----------------------------------------------------------------------------- */

#define P1    0x80000000u    /* AVR32B: untranslated */
#define CODE  0x00001000u    /* the test's own code */
#define EVBA  0x00004000u
#define SPIN  0xC008u        /* rjmp . */
#define TLBW  0xD663u
static uint32_t MOVI(unsigned rd, unsigned k8) { return 0x3000u | (k8 & 0xFF) << 4 | rd; }
static uint32_t MOVL(unsigned rd, unsigned k16) { return 0xE0600000u | rd << 16 | k16; }   /* 32 bits */
static uint32_t LDW(unsigned rd, unsigned rp) { return 0x6000u | rp << 9 | rd; }
static uint32_t STW(unsigned rp, unsigned rs) { return 0x8100u | rp << 9 | rs; }

static uint32_t reg(uam_machine *m, unsigned n)
{
    return (uint32_t)uam_cpu_reg_read(uam_machine_cpu(m, 0), A32_REG_OFF(n), 32);
}
static void setr(uam_machine *m, unsigned n, uint32_t v)
{
    uam_cpu_reg_write(uam_machine_cpu(m, 0), A32_REG_OFF(n), 32, v);
}
static uint32_t put(uam_machine *m, uint32_t pa, uint32_t w, unsigned len)
{
    uint8_t b[4];
    for (unsigned i = 0; i < len; i++)
        b[i] = (uint8_t)(w >> (8 * (len - 1 - i)));
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa, b, len) == UAM_OK, "load at 0x%x", (unsigned)pa);
    return pa + len;
}
static uint32_t mem(uam_machine *m, uint32_t pa)
{
    uint64_t v = 0;
    uam_bus_read(uam_machine_bus(m), pa, 4, UAM_ACC_BE, &v);
    return (uint32_t)v;
}
static void run(uam_machine *m, uint32_t pc, uint64_t n)
{
    uam_machine_cpu(m, 0)->pc = pc;
    uam_machine_run(m, n);
}
static uint32_t pc(uam_machine *m) { return (uint32_t)uam_machine_cpu(m, 0)->pc; }

/* A machine in supervisor mode, every event a branch to itself. */
static uam_machine *avr32(const uam_avr32_config *cfg, bool jit)
{
    uam_machine *m = tm_new(&uam_isa_avr32);
    if (!m || uam_avr32_configure(uam_machine_hart(m, 0), cfg) != UAM_OK)
        exit(1);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 0x100000) == UAM_OK, "map RAM");
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    const uint32_t base = cfg->arch == UAM_AVR32_B ? P1 : 0;
    tm_seal_at(m, base + CODE);
    for (uint32_t i = 0; i < 0x400; i += 2)
        put(m, EVBA + i, SPIN, 2);
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    a32_st(cpu)->evba = base + EVBA;
    avr32_sr_write(cpu, 1u << 22);
    setr(m, 13, base + 0x10000);
    return m;
}

/* The end of a case: under the JIT, native code ran. */
static void done(uam_machine *m, bool jit)
{
    if (jit)
        CHECK(uam_machine_exec(m, 0)->stats.blocks_native > 0, "the JIT ran the code");
    tm_free(m);
}

/* Entry i of a TLB: a global page of size sz (0 1 KiB, 1 4 KiB, 2 64 KiB), rights ap (4
 * application, 2 write, 1 execute). */
static void map(uam_machine *m, bool itlb, unsigned i, uint32_t va, uint32_t pa, unsigned sz,
                unsigned ap, bool dirty)
{
    avr32_state *s = a32_st(uam_machine_cpu(m, 0));
    (itlb ? s->itlb : s->dtlb)[i] = (avr32_tlb_entry){
        .hi = va | 1u << 9, .lo = pa | 1u << 8 | ap << 4 | sz << 2 | (dirty ? 2u : 0) };
    s->mmucr |= 1;
    uam_cpu_xlate_changed(uam_machine_cpu(m, 0));
}

#define VA 0x00400000u
/* Four frames in no order, at offsets of their 4 KiB other than the page's. */
static const uint32_t frame[4] = { 0x30C00, 0x31400, 0x30400, 0x32800 };

static void map_data(uam_machine *m)
{
    for (unsigned k = 0; k < 4; k++) {
        map(m, false, k, VA + 0x400 * k, frame[k], 0, 2, true);
        put(m, frame[k] + 0x10, 0x11111111u * (k + 1), 4);
    }
}

/* Loads through r1..r4 into r5..r8, twice over. */
static uint32_t four_loads(uam_machine *m, uint32_t a)
{
    for (unsigned n = 0; n < 8; n++)
        a = put(m, a, LDW(5 + n % 4, 1 + n % 4), 2);
    return a;
}

static void test_data(bool jit)
{
    uam_machine *m = avr32(&uam_avr32b_ref, jit);
    map_data(m);
    for (unsigned k = 0; k < 4; k++)
        setr(m, 1 + k, VA + 0x400 * k + 0x10);
    put(m, four_loads(m, CODE), SPIN, 2);
    run(m, P1 + CODE, 9);
    for (unsigned k = 0; k < 4; k++)
        EQ(reg(m, 5 + k), 0x11111111u * (k + 1), "load from 1 KiB page %u", k);

    uint32_t a = CODE + 0x100;
    for (unsigned n = 0; n < 8; n++)
        a = put(m, a, STW(1 + n % 4, 5 + (n + 1) % 4), 2);
    a = four_loads(m, a);
    put(m, a, SPIN, 2);
    run(m, P1 + CODE + 0x100, 17);
    for (unsigned k = 0; k < 4; k++) {
        EQ(mem(m, frame[k] + 0x10), 0x11111111u * ((k + 1) % 4 + 1), "store to 1 KiB page %u", k);
        EQ(reg(m, 5 + k), 0x11111111u * ((k + 1) % 4 + 1), "and loaded back");
    }
    done(m, jit);
}

/* An access in the first page twice, then the same one in page k: the event it raises. */
static void after_neighbour(bool jit, bool store, unsigned k, uint32_t event, const char *what)
{
    uam_machine *m = avr32(&uam_avr32b_ref, jit);
    map(m, false, 0, VA, 0x30000, 0, 2, true);
    map(m, false, 1, VA + 0x400, 0x30400, 0, 0, true);      /* no write */
    map(m, false, 2, VA + 0x800, 0x30800, 0, 2, false);     /* clean */
    setr(m, 1, VA + 0x20);                                  /* VA + 0xC00: nothing */
    setr(m, 2, VA + 0x400 * k + 0x20);
    uint32_t a = CODE;
    for (unsigned n = 0; n < 3; n++)
        a = put(m, a, store ? STW(1 + n / 2, 5) : LDW(5, 1 + n / 2), 2);
    put(m, a, SPIN, 2);
    run(m, P1 + CODE, 8);
    EQ(pc(m), P1 + EVBA + event, "%s", what);
    done(m, jit);
}

/* A 1 KiB page inside a page of 64 KiB: both match, and only there. */
static void test_overlap(bool jit)
{
    uam_machine *m = avr32(&uam_avr32b_ref, jit);
    map(m, false, 0, VA, 0x30000, 2, 2, true);
    map(m, false, 1, VA + 0x800, 0x40000, 0, 2, true);
    put(m, 0x30010, 0xCAFE, 4);
    setr(m, 1, VA + 0x10);
    setr(m, 2, VA + 0x810);
    uint32_t a = put(m, CODE, LDW(5, 1), 2);
    a = put(m, a, LDW(6, 1), 2);
    a = put(m, a, LDW(7, 2), 2);
    put(m, a, SPIN, 2);
    run(m, P1 + CODE, 8);
    EQ(reg(m, 6), 0xCAFE, "the 64 KiB page beside the small one");
    EQ(pc(m), P1 + EVBA + EV_TLB_MULTI, "two entries match in the small one");
    done(m, jit);
}

/* A tlbw between two loads of one 1 KiB page. */
static void test_tlbw(bool jit)
{
    uam_machine *m = avr32(&uam_avr32b_ref, jit);
    map_data(m);
    avr32_state *s = a32_st(uam_machine_cpu(m, 0));
    s->mmucr = (s->mmucr & ~(63u << 14)) | 1u << 14;        /* DRP: entry 1 */
    s->tlbehi = (VA + 0x400) | 1u << 9;
    s->tlbelo = 0x33400 | 1u << 8 | 2u << 4 | 2u;
    put(m, 0x33410, 0xABCD1234u, 4);
    setr(m, 1, VA + 0x410);
    setr(m, 2, VA + 0x10);
    uint32_t a = put(m, CODE, LDW(5, 1), 2);
    a = put(m, a, LDW(5, 1), 2);
    a = put(m, a, TLBW, 2);
    a = put(m, a, LDW(6, 1), 2);
    a = put(m, a, LDW(7, 2), 2);
    put(m, a, SPIN, 2);
    run(m, P1 + CODE, 8);
    EQ(reg(m, 5), 0x22222222u, "before tlbw");
    EQ(reg(m, 6), 0xABCD1234u, "after it: the new frame");
    EQ(reg(m, 7), 0x11111111u, "its neighbour as it was");
    done(m, jit);
}

/* A routine over the end of a 1 KiB page, an instruction of 32 bits across it: r5 = k,
 * r6 = 0x1200 + k, r7 = k + 1. Its bytes at pa0 (the end of a frame) and pa1. */
static void routine(uam_machine *m, uint32_t pa0, uint32_t pa1, unsigned k)
{
    const uint32_t w = MOVL(6, 0x1200 + k);
    put(m, pa0 + 0x3FC, MOVI(5, k), 2);
    put(m, pa0 + 0x3FE, w >> 16, 2);
    put(m, pa1, w & 0xFFFF, 2);
    put(m, pa1 + 2, MOVI(7, k + 1), 2);
    put(m, pa1 + 4, SPIN, 2);
}
static void ran(uam_machine *m, unsigned a, unsigned b, const char *what)
{
    setr(m, 5, 0);
    setr(m, 6, 0);
    setr(m, 7, 0);
    run(m, VA + 0x3FC, 4);
    EQ(reg(m, 5), a, "%s: before the boundary", what);
    EQ(reg(m, 6), 0x1200 + b, "%s: across it", what);
    EQ(reg(m, 7), b + 1, "%s: behind it", what);
}
/* The guest stores the halfwords of w at pa (through P1). */
static void guest_store(uam_machine *m, uint32_t pa, uint32_t w)
{
    setr(m, 1, P1 + pa);
    setr(m, 2, w);
    put(m, put(m, CODE + 0x200, STW(1, 2), 2), SPIN, 2);
    run(m, P1 + CODE + 0x200, 2);
}

static void test_code(bool jit)
{
    enum { F0 = 0x30C00, F1 = 0x30400, G0 = 0x30800, G1 = 0x31000 };
    CHECK(avr32_decode(MOVL(6, 1)) == A32_MOV_RI_32, "mov r6, imm in 32 bits");
    uam_machine *m = avr32(&uam_avr32b_ref, jit);
    map(m, true, 0, VA, F0, 0, 1, true);
    map(m, true, 1, VA + 0x400, F1, 0, 1, true);
    routine(m, F0, F1, 1);
    routine(m, G0, G1, 0x41);
    ran(m, 1, 1, "code in two frames");
    ran(m, 1, 1, "again");
    guest_store(m, F1, (MOVL(6, 0x1207) & 0xFFFF) << 16 | MOVI(7, 8));
    ran(m, 1, 7, "the second frame rewritten");
    guest_store(m, F0 + 0x3FC, MOVI(5, 9) << 16 | MOVL(6, 0) >> 16);
    ran(m, 9, 7, "the first frame rewritten");
    map(m, true, 0, VA, G0, 0, 1, true);
    ran(m, 0x41, 7, "the first page moved inside its 4 KiB");
    map(m, true, 1, VA + 0x400, G1, 0, 1, true);
    ran(m, 0x41, 0x41, "the second page moved");
    map(m, true, 0, VA, F0, 0, 1, true);
    map(m, true, 1, VA + 0x400, F1, 0, 1, true);
    ran(m, 9, 7, "both back");
    map(m, true, 1, VA + 0x400, F1, 0, 0, true);
    setr(m, 5, 0);
    run(m, VA + 0x3FC, 4);
    EQ(reg(m, 5), 9, "up to a page without execute");
    EQ(pc(m), P1 + EVBA + EV_ITLB_PROT, "then the fetch is refused");
    done(m, jit);
}

static void test_restore(bool jit)
{
    uam_machine *m = avr32(&uam_avr32b_ref, jit);
    map_data(m);
    for (unsigned k = 0; k < 4; k++)
        setr(m, 1 + k, VA + 0x400 * k + 0x10);
    put(m, four_loads(m, CODE), SPIN, 2);
    map(m, true, 0, VA, 0x35C00, 0, 1, true);
    map(m, true, 1, VA + 0x400, 0x35400, 0, 1, true);
    routine(m, 0x35C00, 0x35400, 1);
    routine(m, 0x35800, 0x35000, 0x21);
    run(m, P1 + CODE, 9);
    ran(m, 1, 1, "at the snapshot");
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK && s, "take");
    for (int round = 0; round < 2 && s; round++) {
        map(m, false, 1, VA + 0x400, 0x36000, 0, 2, true);
        put(m, 0x36010, 0x77777777u, 4);
        map(m, true, 0, VA, 0x35800, 0, 1, true);
        map(m, true, 1, VA + 0x400, 0x35000, 0, 1, true);
        for (unsigned k = 0; k < 4; k++)
            setr(m, 1 + k, VA + 0x400 * k + 0x10);
        run(m, P1 + CODE, 9);
        EQ(reg(m, 6), 0x77777777u, "round %d: the other frame", round);
        ran(m, 0x21, 0x21, "the other code");
        CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore");
        for (unsigned k = 0; k < 4; k++)
            setr(m, 1 + k, VA + 0x400 * k + 0x10);
        run(m, P1 + CODE, 9);
        for (unsigned k = 0; k < 4; k++)
            EQ(reg(m, 5 + k), 0x11111111u * (k + 1), "round %d: restored, page %u", round, k);
        ran(m, 1, 1, "restored");
    }
    uam_snapshot_free(s);
    done(m, jit);
}

/* What watches a virtual range is split where the frames part (into more pieces than the
 * range has pages). */
static void test_guard(bool jit)
{
    uam_machine *m = avr32(&uam_avr32b_ref, jit);
    map_data(m);
    char err[256] = "";
    uam_instrument *set = uam_guard_set_create(m, "g", uam_space_brick(uam_hart_space(uam_machine_hart(m, 0))));
    const uam_guard_spec g = { .addr = VA + 0x3F0, .len = 0xC00, .dir = UAM_GUARD_READ,
                               .action = UAM_GUARD_STOP, .name = "z" };
    CHECK(set && uam_guard_add(set, &g, err, sizeof(err)) > 0, "guard: %s", err);
    put(m, put(m, CODE, LDW(5, 1), 2), SPIN, 2);
    for (unsigned k = 0; k < 4; k++) {
        setr(m, 1, VA + 0x400 * k + 0x10);
        uam_machine_cpu(m, 0)->pc = P1 + CODE;
        EQ(uam_machine_run(m, 8), k ? UAM_STOP_GUARD : UAM_STOP_INSN_LIMIT, "a load from page %u", k);
    }
    tm_free(m);
}

/* The MPU: region 1 is 4 KiB at 0x20000, its even sixteenths AP 3 (read, write, execute),
 * its odd ones AP 0 (read). */
static uam_machine *mpu(bool jit, unsigned log2_size)
{
    uam_machine *m = avr32(&uam_avr32a_ref, jit);
    avr32_state *s = a32_st(uam_machine_cpu(m, 0));
    s->mpuar[0] = 0 | 16u << 1 | 1;                         /* 128 KiB at 0 */
    s->mpuar[1] = 0x20000u | (log2_size - 1) << 1 | 1;
    s->mpupsr[1] = 0xAAAA;
    s->mpuapra = 3 | 3u << 4;
    s->mpuaprb = 3 | 0u << 4;
    s->mpucr = 1;
    uam_cpu_xlate_changed(uam_machine_cpu(m, 0));
    return m;
}

static void test_mpu(bool jit)
{
    for (unsigned log = 12; log <= 17; log++) {
        const uint32_t sixteenth = (1u << log) / 16;
        uam_machine *m = mpu(jit, log);
        setr(m, 1, 0x20010);
        setr(m, 2, 0x20010 + sixteenth);
        setr(m, 5, 0x5555);
        uint32_t a = put(m, CODE, STW(1, 5), 2);
        a = put(m, a, STW(1, 5), 2);
        a = put(m, a, LDW(6, 2), 2);
        a = put(m, a, STW(2, 5), 2);
        put(m, a, SPIN, 2);
        put(m, 0x20010 + sixteenth, 0x1234, 4);
        run(m, CODE, 8);
        EQ(mem(m, 0x20010), 0x5555, "2^%u: a store the sixteenth allows", log);
        EQ(reg(m, 6), 0x1234, "2^%u: a load from the next", log);
        EQ(pc(m), EVBA + EV_DTLB_PROT_W, "2^%u: a store to it is refused", log);
        EQ(mem(m, 0x20010 + sixteenth), 0x1234, "2^%u: and does nothing", log);
        done(m, jit);

        m = mpu(jit, log);
        put(m, 0x20000 + sixteenth - 4, MOVI(5, 1), 2);
        put(m, 0x20000 + sixteenth - 2, MOVI(6, 2), 2);
        put(m, 0x20000 + sixteenth, MOVI(7, 3), 2);
        setr(m, 7, 0);
        run(m, 0x20000 + sixteenth - 4, 4);
        EQ(reg(m, 6), 2, "2^%u: code up to the boundary", log);
        EQ(reg(m, 7), 0, "2^%u: and no further", log);
        EQ(pc(m), EVBA + EV_ITLB_PROT, "2^%u: the fetch is refused", log);
        /* the rights turned round */
        a32_st(uam_machine_cpu(m, 0))->mpupsr[1] = 0;
        uam_cpu_xlate_changed(uam_machine_cpu(m, 0));
        put(m, 0x20002 + sixteenth, SPIN, 2);
        avr32_sr_write(uam_machine_cpu(m, 0), 1u << 22);
        run(m, 0x20000 + sixteenth - 4, 4);
        EQ(reg(m, 7), 3, "2^%u: every sixteenth executes", log);
        done(m, jit);
    }
}

/* What a translation says of its size: smaller than a page only where the 4 KiB is not one. */
static void test_shift(void)
{
    uam_machine *m = mpu(false, 13);
    uam_cpu *cpu = uam_machine_cpu(m, 0);
    uam_xlate x = { 0 };
    CHECK(cpu->isa->translate(cpu, 0x20000, UAM_XLATE_LOAD, &x) == UAM_OK, "MPU load");
    EQ(x.page_shift, 9, "mixed sixteenths of 512 bytes");
    a32_st(cpu)->mpupsr[1] = 0xFF00;
    x = (uam_xlate){ 0 };
    CHECK(cpu->isa->translate(cpu, 0x20000, UAM_XLATE_LOAD, &x) == UAM_OK, "MPU load");
    EQ(x.page_shift, 0, "eight alike are a page");
    tm_free(m);
    m = avr32(&uam_avr32b_ref, false);
    cpu = uam_machine_cpu(m, 0);
    map(m, false, 0, VA, 0x30000, 2, 2, true);
    map(m, false, 1, VA + 0x1800, 0x40000, 0, 2, true);
    x = (uam_xlate){ 0 };
    CHECK(cpu->isa->translate(cpu, VA, UAM_XLATE_LOAD, &x) == UAM_OK, "a large page");
    EQ(x.page_shift, 0, "of 64 KiB, no small one in its 4 KiB");
    x = (uam_xlate){ 0 };
    CHECK(cpu->isa->translate(cpu, VA + 0x1000, UAM_XLATE_LOAD, &x) == UAM_OK, "a large page");
    EQ(x.page_shift, 10, "beside a small one");
    tm_free(m);
}

/* ---- 8051: a window of 1 KiB at 0xFC00 ------------------------------------------------- */

static uint8_t iram(uam_machine *m, unsigned a) { return uam_mcs51_iram_read(uam_machine_hart(m, 0), (uint8_t)a); }
static void bytes(uam_machine *m, uint32_t a, const uint8_t *b, size_t n)
{
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, n) == UAM_OK, "load at 0x%x", (unsigned)a);
}

static void test_bank(bool jit)
{
    uam_mcs51_config c = uam_mcs51_8052_ref;
    c.bank_from = 0xFC00;
    uam_machine *m = tm_new(&uam_isa_mcs51);
    if (!m || uam_mcs51_configure(uam_machine_hart(m, 0), &c) != UAM_OK)
        exit(1);
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "code", 0, 0x20000) == UAM_OK, "map code");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "sfr", UAM_MCS51_SFR_BASE, 0x1000) == UAM_OK, "map SFRs");
    if (jit)
        CHECK(uam_machine_set_jit(m, true), "JIT");
    tm_seal_at(m, 0x100);
    uam_hart *h = uam_machine_hart(m, 0);
    /* MOVC from the common area twice, then from the window. */
    static const uint8_t movc[] = {
        0x90, 0xF8, 0x10, 0xE4, 0x93, 0xF8,                 /* MOV DPTR,#F810; CLR A; MOVC A,@A+DPTR; MOV R0,A */
        0xE4, 0x93, 0xF9,                                   /* again, into R1 */
        0x90, 0xFC, 0x10, 0xE4, 0x93, 0xFA,                 /* and from FC10 into R2 */
        0x80, 0xFE };
    bytes(m, 0x100, movc, sizeof(movc));
    bytes(m, 0xF810, &(uint8_t){ 0x5A }, 1);
    for (unsigned b = 0; b < 4; b++)                        /* banks 0x44..0x47: one 4 KiB of the bus */
        bytes(m, 0x11000 + 0x400 * b + 0x10, &(uint8_t){ (uint8_t)(0xA0 + b) }, 1);
    for (unsigned b = 0; b < 4; b++) {
        uam_mcs51_set_code_bank(h, 0x3F, 0x44 + b);
        run(m, 0x100, 12);
        EQ(iram(m, 1), 0x5A, "MOVC from the common area");
        EQ(iram(m, 2), 0xA0 + b, "MOVC from bank %u", b);
    }
    /* Code that runs from the common area into the window: MOV R3,#1; MOV R4,#n; SJMP $. */
    bytes(m, 0xFBFE, (const uint8_t[]){ 0x7B, 0x01 }, 2);
    for (unsigned b = 0; b < 4; b++)
        bytes(m, 0x11000 + 0x400 * b, (const uint8_t[]){ 0x7C, (uint8_t)(0x10 + b), 0x80, 0xFE }, 4);
    for (unsigned n = 0; n < 8; n++) {
        const unsigned b = n * 3 % 4;
        uam_mcs51_set_code_bank(h, 0x44 + b, 0x3F);
        run(m, n & 1 ? 0xFC00 : 0xFBFE, 4);
        EQ(iram(m, 4), 0x10 + b, "code of bank %u", b);
    }
    bytes(m, 0x11000 + 0x401, &(uint8_t){ 0x99 }, 1);        /* bank 0x45 rewritten */
    uam_mcs51_set_code_bank(h, 0x45, 0x3F);
    run(m, 0xFBFE, 4);
    EQ(iram(m, 4), 0x99, "its rewritten code");
    done(m, jit);
}

int main(void)
{
    for (int jit = 0; jit < 2; jit++) {
        on = jit ? "jit" : "interp";
        test_data(jit);
        after_neighbour(jit, true, 1, EV_DTLB_PROT_W, "a store to a page without write");
        after_neighbour(jit, true, 2, EV_DTLB_MOD, "a store to a clean page");
        after_neighbour(jit, false, 3, EV_DTLB_MISS_R, "a load where nothing maps");
        test_overlap(jit);
        test_tlbw(jit);
        test_code(jit);
        test_restore(jit);
        test_guard(jit);
        test_mpu(jit);
        test_bank(jit);
    }
    test_shift();
    printf("test_small_pages: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
