/*
 * test_code_pages.c - Translated code sees its own writes wherever its bytes are mapped:
 * in a region that does not hold its 4 KiB page's base, that is not page-aligned, that
 * shares the page with devices or other memory, through an alias at another offset, and
 * across changes of the map (REDESIGN 23.18).
 *
 * A translation keeps, per bus page its bytes lie on, a generation the bus gives for that
 * page; a write to code bytes, or a change of what the page maps, must change it. Each
 * case below runs on the interpreter and the JIT, on an instruction clock, a cycle clock
 * and a bus-timed cycle clock (the 6502), with chaining on:
 *
 *   rewrite   a loop calls a routine four times and rewrites the routine's immediate
 *             between the calls (through the routine's own address, or through another
 *             mapping of the same bytes): the four results are the four immediates.
 *     page         the routine in RAM that is its whole page (what always held)
 *     subpage      1 KiB of RAM between devices, the code in it (its page's base a device)
 *     base-ram     the page's base in another RAM region, the code in its neighbour
 *     unaligned    an 8 KiB RAM region not page-aligned: code in the region's second page
 *                  on a bus page wholly the region's (the JIT's inline stores reach it)
 *     unaligned-x  the same, the routine across the region's page boundary inside one
 *                  bus page
 *     two-rams     a routine that starts in one RAM region and ends in the next, in one
 *                  page, rewritten in the second
 *     alias        an alias at an offset that is no multiple of a page, rewritten through
 *                  the aliased RAM's own address
 *     alias-sub    a sub-page alias between devices, rewritten through the RAM's address
 *     rv32         the subpage case on a 32-bit ISA (RV32I)
 *   map       the test changes the map between runs of a routine call:
 *     rom-move     a ROM with contents moved by one page: the routine's address now shows
 *                  another page of the ROM
 *     enable       a RAM region over the routine enabled (the page becomes split) and
 *                  disabled again
 *     split-stays  a RAM region over the routine disabled where the page stays split
 *                  (a device at its base): the region below shows its own routine
 *     restore      a snapshot restore puts back the routine as it was taken, after it was
 *                  rewritten and run
 *   unaligned-restore  stores to both pages of an unaligned region that one bus page
 *             shows, after a snapshot take: the restore puts both back (what a store
 *             writes is tracked in each of the region's pages); on the 6502 and RV32I
 *   unaligned-lazy  pages that fill themselves on first access (uam_bus_lazy_arm): a
 *             load from an unaligned region's second page, on a bus page whose first part
 *             is filled, sees the fill (RV32I)
 *
 * `test_code_pages -v` prints each case's results.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/bus.h"
#include "uam/clock.h"
#include "uam/isa/m6502.h"
#include "uam/isa/riscv.h"
#include "uam/snapshot.h"

static int n_checks, n_failed;
static bool verbose;

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

/* ---- a device that is only there (reads 0, ignores writes) ---------------------------- */

static uam_status dev_read(uam_device *d, uint64_t off, unsigned size, uint64_t *v)
{
    (void)d; (void)off; (void)size;
    *v = 0;
    return UAM_OK;
}

static uam_status dev_write(uam_device *d, uint64_t off, unsigned size, uint64_t v)
{
    (void)d; (void)off; (void)size; (void)v;
    return UAM_OK;
}

static void dev_destroy(uam_brick *brick) { (void)brick; }

static const uam_device_ops dev_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "filler", .flags = UAM_BRICK_STATELESS,
               .destroy = dev_destroy },
    .read = dev_read, .write = dev_write,
};

/* A machine has at most a few; each is gone before the next machine is made. */
static uam_device g_dev[8];
static char g_dev_name[8][16];
static unsigned n_dev;

static void map_dev(uam_machine *m, uint64_t base, uint64_t size)
{
    const unsigned k = n_dev++ % 8;
    uam_device_init(&g_dev[k], &dev_ops, "filler");
    snprintf(g_dev_name[k], sizeof(g_dev_name[k]), "dev%u", k);
    CHECK(uam_bus_map_mmio(uam_machine_bus(m), g_dev_name[k], base, size, &g_dev[k]) == UAM_OK,
          "a device at 0x%llx", (unsigned long long)base);
}

static void map_ram(uam_machine *m, const char *name, uint64_t base, uint64_t size)
{
    CHECK(uam_bus_map_ram(uam_machine_bus(m), name, base, size) == UAM_OK, "RAM %s", name);
}

static uam_region *region(uam_machine *m, uint64_t addr)
{
    return (uam_region *)uam_bus_find(uam_machine_bus(m), addr);
}

static void load(uam_machine *m, uint64_t a, const void *b, size_t n)
{
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, n) == UAM_OK, "load at 0x%llx",
          (unsigned long long)a);
}

static uint64_t rd(uam_machine *m, uint64_t a, unsigned size)
{
    uint64_t v = 0;
    CHECK(uam_bus_read(uam_machine_bus(m), a, size, UAM_ACC_LE, &v) == UAM_OK, "read 0x%llx",
          (unsigned long long)a);
    return v;
}

/* ---- executors and clocks --------------------------------------------------------------- */

enum { CK_INSN, CK_CYCLE, CK_BUS, N_CK };
static const char *const ck_name[N_CK] = { "insn", "cycle", "bus" };

typedef struct variant {
    bool     jit;
    unsigned clock;
} variant;

static const char *vname(const variant *v)
{
    static char s[32];
    snprintf(s, sizeof(s), "%s/%s", v->jit ? "jit" : "interp", ck_name[v->clock]);
    return s;
}

static void set_clock(uam_machine *m, unsigned ck)
{
    if (ck == CK_INSN)
        return;
    uam_hart *h = uam_machine_hart(m, 0);
    uam_clock *root = uam_machine_clock(m);
    CHECK(uam_clock_set_hz(root, 1000000) == UAM_OK, "the clock");
    uam_clock *hc = uam_cycle_clock(m, "hart0.clock", root, 1, 1);
    CHECK(hc && uam_hart_set_clock(h, hc) == UAM_OK && uam_hart_set_unit_cost(h, false) == UAM_OK,
          "a cycle clock");
    if (ck == CK_BUS)
        CHECK(uam_hart_set_bus_timing(h, true) == UAM_OK, "bus timing");
}

static uam_machine *seal(uam_machine *m, const variant *v, uint64_t entry)
{
    tm_seal_at(m, entry);
    if (v->jit)
        CHECK(uam_machine_set_jit(m, true), "the JIT");
    return m;
}

/* ---- the 6502 --------------------------------------------------------------------------- */

/*
 * Every 6502 machine: RAM at 0x0000-0x0FFF (zero page, stack), the program at 0x2000 in RAM
 * of its own page, the results at 0x3000 (RAM of its own page); each case maps the routine's
 * memory in 0x4000-0xBFFF.
 */
enum { M_MAIN = 0x2000, M_RES = 0x3000 };

static uam_machine *m6502_new(unsigned ck)
{
    uam_machine *m = tm_new(&uam_isa_m6502);
    if (!m)
        exit(1);
    CHECK(uam_m6502_configure(uam_machine_hart(m, 0), &uam_m6502_nmos) == UAM_OK, "configure");
    set_clock(m, ck);
    map_ram(m, "low", 0x0000, 0x1000);
    map_ram(m, "main", M_MAIN, 0x1000);
    map_ram(m, "results", M_RES, 0x1000);
    return m;
}

/* The loop: call the routine at r (LDA #imm; RTS, the immediate at r + lead + 1), store A
 * in results[x], write A + 0x11 to a data byte beside the immediate (w + 0x40: another
 * line of the same memory, so that a store's fast path may hold the page) and then to w
 * (the immediate, through whichever address), four times; then stay. */
static void m6502_loop(uam_machine *m, uint16_t r, unsigned lead, uint16_t w)
{
    const uint16_t d = w + 0x40;
    const uint8_t prog[] = {
        0xA2, 0x00,                          /* 2000 LDX #0 */
        0x20, r & 0xFF, r >> 8,              /* 2002 JSR r */
        0x9D, M_RES & 0xFF, M_RES >> 8,      /* 2005 STA results,X */
        0x18,                                /* 2008 CLC */
        0x69, 0x11,                          /* 2009 ADC #$11 */
        0x8D, d & 0xFF, d >> 8,              /* 200B STA d */
        0x8D, w & 0xFF, w >> 8,              /* 200E STA w */
        0xE8,                                /* 2011 INX */
        0xE0, 0x04,                          /* 2012 CPX #4 */
        0xD0, 0xEC,                          /* 2014 BNE 2002 */
        0x4C, 0x16, 0x20,                    /* 2016 JMP 2016 */
    };
    load(m, M_MAIN, prog, sizeof(prog));
    uint8_t rt[8];
    memset(rt, 0xEA, lead);   /* NOPs */
    rt[lead] = 0xA9;
    rt[lead + 1] = 0x11;
    rt[lead + 2] = 0x60;
    load(m, r, rt, lead + 3);
}

static void expect_loop(uam_machine *m, const char *what, const variant *v, uint64_t at,
                        unsigned size)
{
    uam_machine_run(m, 400);
    unsigned got[4];
    for (unsigned i = 0; i < 4; i++)
        got[i] = (unsigned)rd(m, at + i * size, size);
    if (verbose)
        printf("%-12s %-12s %02x %02x %02x %02x\n", what, vname(v), got[0], got[1], got[2], got[3]);
    for (unsigned i = 0; i < 4; i++)
        CHECK(got[i] == 0x11u * (i + 1), "%s on %s: call %u returned 0x%x, not 0x%x (the routine's "
              "code as it was before)", what, vname(v), i + 1, got[i], 0x11u * (i + 1));
}

typedef void (*layout_fn)(uam_machine *m);

static void lay_page(uam_machine *m)
{
    map_ram(m, "code", 0x5000, 0x1000);
}

static void lay_subpage(uam_machine *m)
{
    map_dev(m, 0x5000, 0x400);
    map_ram(m, "code", 0x5400, 0x400);
    map_dev(m, 0x5800, 0x800);
}

static void lay_base_ram(uam_machine *m)
{
    map_ram(m, "a", 0x5000, 0x400);
    map_ram(m, "code", 0x5400, 0x400);
    map_dev(m, 0x5800, 0x800);
}

static void lay_unaligned(uam_machine *m)
{
    map_ram(m, "code", 0x5400, 0x2000);   /* 0x5400-0x73FF: 0x6000-0x6FFF shows its 0x0C00-0x1BFF */
}

static void lay_two_rams(uam_machine *m)
{
    map_ram(m, "a", 0x5000, 0x500);
    map_ram(m, "b", 0x5500, 0x100);
    map_dev(m, 0x5600, 0xA00);
}

static void lay_alias(uam_machine *m)
{
    map_ram(m, "store", 0x8000, 0x2000);
    CHECK(uam_bus_map_alias(uam_machine_bus(m), "window", 0x6000, 0x1000, region(m, 0x8000), 0x100,
                            NULL) == UAM_OK, "the alias");
}

static void lay_alias_sub(uam_machine *m)
{
    map_ram(m, "store", 0x8000, 0x1000);
    map_dev(m, 0x5000, 0x400);
    CHECK(uam_bus_map_alias(uam_machine_bus(m), "window", 0x5400, 0x400, region(m, 0x8000), 0, NULL)
          == UAM_OK, "the alias");
    map_dev(m, 0x5800, 0x800);
}

static const struct {
    const char *name;
    layout_fn   lay;
    uint16_t    r;      /* the routine */
    unsigned    lead;   /* NOPs before its LDA */
    uint16_t    w;      /* where its immediate is written */
} rewrite_case[] = {
    { "page",        lay_page,      0x5480, 0, 0x5481 },
    { "subpage",     lay_subpage,   0x5480, 0, 0x5481 },
    { "base-ram",    lay_base_ram,  0x5480, 0, 0x5481 },
    { "unaligned",   lay_unaligned, 0x6500, 0, 0x6501 },
    { "unaligned-x", lay_unaligned, 0x63FE, 2, 0x6401 },
    { "two-rams",    lay_two_rams,  0x54FE, 2, 0x5501 },
    { "alias",       lay_alias,     0x6F80, 0, 0x9081 },
    { "alias-sub",   lay_alias_sub, 0x5480, 0, 0x8081 },
};

static void test_rewrite_6502(const variant *v)
{
    for (size_t c = 0; c < sizeof(rewrite_case) / sizeof(rewrite_case[0]); c++) {
        uam_machine *m = m6502_new(v->clock);
        rewrite_case[c].lay(m);
        m6502_loop(m, rewrite_case[c].r, rewrite_case[c].lead, rewrite_case[c].w);
        seal(m, v, M_MAIN);
        expect_loop(m, rewrite_case[c].name, v, M_RES, 1);
        tm_free(m);
    }
}

/* The call: JSR r; STA results; stay. Run from the start, the result returned. */
static void m6502_call(uam_machine *m, uint16_t r)
{
    const uint8_t prog[] = {
        0x20, r & 0xFF, r >> 8,              /* 2000 JSR r */
        0x8D, M_RES & 0xFF, M_RES >> 8,      /* 2003 STA results */
        0x4C, 0x06, 0x20,                    /* 2006 JMP 2006 */
    };
    load(m, M_MAIN, prog, sizeof(prog));
}

static unsigned call_once(uam_machine *m)
{
    const uint8_t zero = 0;
    load(m, M_RES, &zero, 1);
    CHECK(uam_machine_reset(m, M_MAIN) == UAM_OK, "reset");
    uam_machine_run(m, 100);
    return (unsigned)rd(m, M_RES, 1);
}

static void expect_call(uam_machine *m, const char *what, const variant *v, unsigned want)
{
    unsigned got = call_once(m);
    if (verbose)
        printf("%-12s %-12s %02x\n", what, vname(v), got);
    CHECK(got == want, "%s on %s: the call returned 0x%x, not 0x%x", what, vname(v), got, want);
}

static const uint8_t ret11[] = { 0xA9, 0x11, 0x60 }, ret22[] = { 0xA9, 0x22, 0x60 };

static void test_map_6502(const variant *v)
{
    /* rom-move: a ROM made with its contents, moved by one page */
    {
        uam_machine *m = m6502_new(v->clock);
        uint8_t rom[0x2000];
        memset(rom, 0xEA, sizeof(rom));
        memcpy(rom + 0x100, ret11, 3);
        memcpy(rom + 0x1100, ret22, 3);
        CHECK(uam_bus_map_rom(uam_machine_bus(m), "rom", 0x5000, sizeof(rom), rom, sizeof(rom)) == UAM_OK,
              "the ROM");
        m6502_call(m, 0x6100);
        seal(m, v, M_MAIN);
        expect_call(m, "rom-move", v, 0x22);   /* 0x6100: the ROM's 0x1100 */
        CHECK(uam_bus_region_move(uam_machine_bus(m), region(m, 0x5000), 0x6000) == UAM_OK, "move");
        expect_call(m, "rom-move", v, 0x11);   /* 0x6100: the ROM's 0x100 now */
        CHECK(uam_bus_region_move(uam_machine_bus(m), region(m, 0x6000), 0x5000) == UAM_OK, "move back");
        expect_call(m, "rom-move", v, 0x22);
        tm_free(m);
    }
    /* enable: a RAM region over the routine, enabled, then disabled */
    {
        uam_machine *m = m6502_new(v->clock);
        map_ram(m, "under", 0x5000, 0x1000);
        uam_region *over = NULL;
        const uam_map_attrs at = { .prio = 1, .disabled = true };
        CHECK(uam_bus_map_ram_ex(uam_machine_bus(m), "over", 0x5400, 0x100, &at, &over) == UAM_OK, "over");
        load(m, 0x5400, ret11, 3);
        uam_bus_region_store(uam_machine_bus(m), over, 0, ret22, 3);
        m6502_call(m, 0x5400);
        seal(m, v, M_MAIN);
        expect_call(m, "enable", v, 0x11);
        CHECK(uam_bus_region_enable(uam_machine_bus(m), over, true) == UAM_OK, "enable");
        expect_call(m, "enable", v, 0x22);
        CHECK(uam_bus_region_enable(uam_machine_bus(m), over, false) == UAM_OK, "disable");
        expect_call(m, "enable", v, 0x11);
        tm_free(m);
    }
    /* split-stays: a device at the page's base, a RAM region over the routine disabled; the
     * region below was written last (its generation the page's highest) */
    {
        uam_machine *m = m6502_new(v->clock);
        map_dev(m, 0x5000, 0x100);
        map_ram(m, "under", 0x5100, 0xF00);
        uam_region *under = region(m, 0x5100), *over = NULL;
        const uam_map_attrs at = { .prio = 1 };
        CHECK(uam_bus_map_ram_ex(uam_machine_bus(m), "over", 0x5400, 0x100, &at, &over) == UAM_OK, "over");
        load(m, 0x5400, ret22, 3);
        uam_bus_region_store(uam_machine_bus(m), under, 0x300, ret11, 3);
        m6502_call(m, 0x5400);
        seal(m, v, M_MAIN);
        expect_call(m, "split-stays", v, 0x22);
        CHECK(uam_bus_region_enable(uam_machine_bus(m), over, false) == UAM_OK, "disable");
        expect_call(m, "split-stays", v, 0x11);
        CHECK(uam_bus_region_enable(uam_machine_bus(m), over, true) == UAM_OK, "enable");
        expect_call(m, "split-stays", v, 0x22);
        tm_free(m);
    }
    /* restore: the routine rewritten after a take, then restored */
    {
        uam_machine *m = m6502_new(v->clock);
        lay_subpage(m);
        load(m, 0x5480, ret11, 3);
        m6502_call(m, 0x5480);
        seal(m, v, M_MAIN);
        expect_call(m, "restore", v, 0x11);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take");
        CHECK(uam_bus_write(uam_machine_bus(m), 0x5481, 1, UAM_ACC_LE, 0x22) == UAM_OK, "rewrite");
        expect_call(m, "restore", v, 0x22);
        CHECK(s && uam_snapshot_restore(m, s) == UAM_OK, "restore");
        expect_call(m, "restore", v, 0x11);
        uam_snapshot_free(s);
        tm_free(m);
    }
    /* unaligned-restore: stores to both of an unaligned region's pages a bus page shows,
     * after a take: a restore puts both back (the JIT's inline stores must not reach the
     * second before it is marked written) */
    {
        uam_machine *m = m6502_new(v->clock);
        lay_unaligned(m);
        const uint8_t prog[] = {
            0xA9, 0xAA,                      /* 2000 LDA #$AA */
            0x8D, 0x00, 0x60,                /* 2002 STA $6000 (the region's first page) */
            0x8D, 0x00, 0x65,                /* 2005 STA $6500 (its second) */
            0x8D, 0x00, 0x60,                /* 2008 STA $6000 */
            0x8D, 0x00, 0x65,                /* 200B STA $6500 */
            0x4C, 0x0E, 0x20,                /* 200E JMP 200E */
        };
        load(m, M_MAIN, prog, sizeof(prog));
        seal(m, v, M_MAIN);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take");
        for (unsigned k = 0; k < 2; k++) {
            uam_machine_run(m, 50);
            CHECK(rd(m, 0x6000, 1) == 0xAA && rd(m, 0x6500, 1) == 0xAA, "unaligned-restore on %s: the stores",
                  vname(v));
            CHECK(s && uam_snapshot_restore(m, s) == UAM_OK, "restore");
            unsigned a = (unsigned)rd(m, 0x6000, 1), b = (unsigned)rd(m, 0x6500, 1);
            if (verbose)
                printf("%-12s %-12s %02x %02x\n", "unaligned-rs", vname(v), a, b);
            CHECK(a == 0 && b == 0, "unaligned-restore on %s, run %u: restored 0x%x 0x%x, not 0 0", vname(v),
                  k + 1, a, b);
        }
        uam_snapshot_free(s);
        tm_free(m);
    }
}

/* ---- RV32I -------------------------------------------------------------------------------- */

static uint32_t rv_i(unsigned op, unsigned f3, unsigned rd, unsigned rs1, int imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}
static uint32_t rv_addi(unsigned rd, unsigned rs1, int imm) { return rv_i(0x13, 0, rd, rs1, imm); }
static uint32_t rv_jalr(unsigned rd, unsigned rs1, int imm) { return rv_i(0x67, 0, rd, rs1, imm); }
static uint32_t rv_lw(unsigned rd, unsigned rs1, int imm) { return rv_i(0x03, 2, rd, rs1, imm); }
static uint32_t rv_lui(unsigned rd, uint32_t imm20) { return imm20 << 12 | rd << 7 | 0x37; }
static uint32_t rv_add(unsigned rd, unsigned rs1, unsigned rs2)
{
    return rs2 << 20 | rs1 << 15 | rd << 7 | 0x33;
}
static uint32_t rv_sw(unsigned rs2, unsigned rs1, int imm)
{
    uint32_t u = (uint32_t)imm & 0xFFF;
    return (u >> 5) << 25 | rs2 << 20 | rs1 << 15 | 2u << 12 | (u & 0x1F) << 7 | 0x23;
}
static uint32_t rv_bne(unsigned rs1, unsigned rs2, int off)
{
    uint32_t u = (uint32_t)off & 0x1FFF;
    return ((u >> 12) & 1) << 31 | ((u >> 5) & 0x3F) << 25 | rs2 << 20 | rs1 << 15 | 1u << 12
           | ((u >> 1) & 0xF) << 8 | ((u >> 11) & 1) << 7 | 0x63;
}
enum { X0 = 0, RA = 1, T0 = 5, S0 = 8, S1 = 9, A0 = 10, S2 = 18, S3 = 19 };

static void test_rewrite_rv32(const variant *v)
{
    enum { MAIN = 0x80000000u, RES = 0x80001000u, R = 0x80002400u };
    uam_machine *m = tm_new(&uam_isa_rv32);
    if (!m)
        exit(1);
    map_ram(m, "main", MAIN, 0x1000);
    map_ram(m, "results", RES, 0x1000);
    map_dev(m, 0x80002000u, 0x400);
    map_ram(m, "code", R, 0x400);
    map_dev(m, 0x80002800u, 0x800);
    const uint32_t prog[] = {
        rv_lui(S0, RES >> 12),               /* 00 */
        rv_lui(S1, 0x80002),                 /* 04 */
        rv_addi(S1, S1, 0x400),              /* 08 s1 = the routine */
        rv_addi(S2, X0, 4),                  /* 0c */
        rv_lw(S3, S1, 0),                    /* 10 its first instruction */
        rv_lui(T0, 0x01100),                 /* 14 0x11 in an I-type's immediate */
        rv_jalr(RA, S1, 0),                  /* 18 L: call it */
        rv_sw(A0, S0, 0),                    /* 1c */
        rv_addi(S0, S0, 4),                  /* 20 */
        rv_add(S3, S3, T0),                  /* 24 */
        rv_sw(S3, S1, 0x40),                 /* 28 a data word beside it */
        rv_sw(S3, S1, 0),                    /* 2c rewrite its immediate */
        rv_addi(S2, S2, -1),                 /* 30 */
        rv_bne(S2, X0, -0x1C),               /* 34 to L */
        0x0000006Fu,                         /* 38 jal x0, 0: stay */
    };
    const uint32_t rt[] = { rv_addi(A0, X0, 0x11), rv_jalr(X0, RA, 0) };
    load(m, MAIN, prog, sizeof(prog));
    load(m, R, rt, sizeof(rt));
    seal(m, v, MAIN);
    expect_loop(m, "rv32", v, RES, 4);
    tm_free(m);
}

/* unaligned-restore on RV32I: as the 6502's */
static void test_restore_rv32(const variant *v)
{
    enum { MAIN = 0x80000000u, DATA = 0x80003400u, PG = 0x80004000u };
    uam_machine *m = tm_new(&uam_isa_rv32);
    if (!m)
        exit(1);
    map_ram(m, "main", MAIN, 0x1000);
    map_ram(m, "data", DATA, 0x2000);   /* 0x80003400-0x800053FF: PG shows two of its pages */
    enum { T1 = 6, T2 = 7, T3 = 28 };
    const uint32_t prog[] = {
        rv_lui(T1, PG >> 12),
        rv_addi(T2, X0, 0xAA),
        rv_addi(T3, X0, 20),
        rv_sw(T2, T1, 0),                    /* L: the region's first page */
        rv_sw(T2, T1, 0x500),                /* its second */
        rv_addi(T3, T3, -1),
        rv_bne(T3, X0, -0xC),                /* to L */
        0x0000006Fu,                         /* jal x0, 0: stay */
    };
    load(m, MAIN, prog, sizeof(prog));
    seal(m, v, MAIN);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take");
    for (unsigned k = 0; k < 2; k++) {
        uam_machine_run(m, 200);
        CHECK(rd(m, PG, 4) == 0xAA && rd(m, PG + 0x500, 4) == 0xAA, "rv32 unaligned-restore on %s: the stores",
              vname(v));
        CHECK(s && uam_snapshot_restore(m, s) == UAM_OK, "restore");
        unsigned a = (unsigned)rd(m, PG, 4), b = (unsigned)rd(m, PG + 0x500, 4);
        if (verbose)
            printf("%-12s %-12s %02x %02x\n", "rv32-rs", vname(v), a, b);
        CHECK(a == 0 && b == 0, "rv32 unaligned-restore on %s, run %u: restored 0x%x 0x%x, not 0 0", vname(v),
              k + 1, a, b);
    }
    uam_snapshot_free(s);
    tm_free(m);
}

/* unaligned-lazy on RV32I: RAM pages that fill themselves on first access (uam_bus_lazy_arm);
 * the region's first page filled by a store, a load from its second (on the same bus
 * page) sees the fill */
static void test_lazy_rv32(const variant *v)
{
    enum { MAIN = 0x80000000u, RES = 0x80001000u, DATA = 0x80003400u, PG = 0x80004000u };
    uam_machine *m = tm_new(&uam_isa_rv32);
    if (!m)
        exit(1);
    map_ram(m, "main", MAIN, 0x1000);
    map_ram(m, "results", RES, 0x1000);
    map_ram(m, "data", DATA, 0x2000);
    enum { T1 = 6, T2 = 7, T3 = 28, T4 = 29, T5 = 30 };
    const uint32_t prog[] = {
        rv_lui(T1, PG >> 12),
        rv_addi(T2, X0, 0xAA),
        rv_addi(T3, X0, 20),
        rv_sw(T2, T1, 0),                    /* L: fills the region's first page */
        rv_lw(T4, T1, 0),
        rv_lw(T5, T1, 0x500),                /* its second */
        rv_addi(T3, T3, -1),
        rv_bne(T3, X0, -0x10),               /* to L */
        rv_lui(S0, RES >> 12),
        rv_sw(T5, S0, 0),
        0x0000006Fu,                         /* jal x0, 0: stay */
    };
    load(m, MAIN, prog, sizeof(prog));
    seal(m, v, MAIN);
    uam_bus *bus = uam_machine_bus(m);
    static const uint8_t pat[4] = { 0xDE, 0xAD, 0xBE, 0xEF };
    CHECK(uam_bus_written_track(bus) == UAM_OK, "written tracking");
    uam_bus_written_merge(bus);
    CHECK(uam_bus_lazy_arm(bus, pat, NULL, NULL) == UAM_OK, "lazy pages");
    uam_machine_run(m, 400);
    unsigned got = (unsigned)rd(m, RES, 4);
    if (verbose)
        printf("%-12s %-12s %08x\n", "rv32-lazy", vname(v), got);
    CHECK(got == 0xEFBEADDEu, "rv32 unaligned-lazy on %s: the load saw 0x%x, not the fill", vname(v), got);
    tm_free(m);
}

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++)
        if (!strcmp(argv[i], "-v"))
            verbose = true;
    for (unsigned j = 0; j < 2; j++)
        for (unsigned ck = 0; ck < N_CK; ck++) {
            const variant v = { .jit = j, .clock = ck };
            test_rewrite_6502(&v);
            test_map_6502(&v);
            if (ck == CK_INSN) {
                test_rewrite_rv32(&v);
                test_restore_rv32(&v);
                test_lazy_rv32(&v);
            }
        }
    printf("test_code_pages: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
