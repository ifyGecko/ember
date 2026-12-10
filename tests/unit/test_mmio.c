/*
 * test_mmio.c - Per-register MMIO rules (uam/mmio_rule.h, uam_board_add_mmio_rules):
 * rule parsing, every policy, set/clear masks, register width and narrow accesses,
 * priorities (over catch-all windows and holes, under real devices, later rules
 * winning), the input stream, snapshots, rules as instruments placed and removed before
 * and after sealing and between snapshots, and a guest reading a rule through the interpreter and the JIT on a
 * big-endian CPU.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/boards.h"
#include "uam/dev/unimp.h"
#include "uam/isa/mips32.h"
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

/* ---- parsing ------------------------------------------------------------- */

static void test_parse(void)
{
    uam_mmio_rule r;
    char err[128];
    CHECK(uam_mmio_rule_parse("0x18040000=fixed:0x1", &r, err, sizeof(err)) == UAM_OK, "fixed");
    EQ64(r.addr, 0x18040000, "addr");
    EQ64(r.size, 4, "size defaults to the width");
    EQ64(r.width, 0, "width left at its default");
    EQ64(r.policy, UAM_MMIO_FIXED, "policy");
    EQ64(r.value, 1, "value");

    CHECK(uam_mmio_rule_parse("0x18020000+0x100=echo,set=0x60,clear=0x1", &r, err, sizeof(err))
          == UAM_OK, "echo with masks");
    EQ64(r.size, 0x100, "size");
    EQ64(r.policy, UAM_MMIO_ECHO, "echo");
    EQ64(r.set, 0x60, "set");
    EQ64(r.clear, 1, "clear");

    CHECK(uam_mmio_rule_parse("4096=input,width=1", &r, err, sizeof(err)) == UAM_OK, "input");
    EQ64(r.addr, 4096, "decimal address");
    EQ64(r.size, 1, "size follows width");
    EQ64(r.policy, UAM_MMIO_INPUT, "input policy");
    CHECK(uam_mmio_rule_parse("0x0+8=zero,width=8", &r, err, sizeof(err)) == UAM_OK, "zero");
    CHECK(uam_mmio_rule_parse("0x10+0x10=fault", &r, err, sizeof(err)) == UAM_OK, "fault");

    static const char *const bad[] = {
        "0x1000", "=zero", "0x1000=fixed", "0x1000=fixed:", "0x1000=maybe", "0x1002=zero",
        "0x1000+6=zero", "0x1000+0=zero", "0x1000=zero,width=3", "0x1000=zero,width=16",
        "0x1000=zero,colour=1", "0x1000=zero,set", "zz=zero", "0x1000+q=zero",
        "0xfffffffffffffffc+8=zero", "0x1000=fixed:-1",
    };
    for (size_t i = 0; i < UAM_ARRAY_LEN(bad); i++) {
        err[0] = 0;
        CHECK(uam_mmio_rule_parse(bad[i], &r, err, sizeof(err)) == UAM_ERR_INVALID && err[0],
              "'%s' refused with a reason", bad[i]);
    }

    char d[96];
    uam_mmio_rule f = { .policy = UAM_MMIO_FIXED, .value = 0x80, .set = 1 };
    uam_mmio_rule_describe(&f, d, sizeof(d));
    CHECK(!strcmp(d, "fixed 0x80 set=0x1"), "describe: '%s'", d);
}

/* ---- a machine ------------------------------------------------------------ */

#define DEV_PHYS   0x1F000000u   /* a real device: reads 0xDEC0DE */
#define BLOCK_PHYS 0x1F000000u   /* a catch-all window over the whole block */

static uam_status real_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size;
    *val = 0xDEC0DE;
    return UAM_OK;
}

static uam_status real_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_OK;
}

static const uam_device_ops real_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,real", .flags = UAM_BRICK_STATELESS },
    .endian = UAM_ACC_BE, .read = real_read, .write = real_write,
};

static uam_machine *build(void)
{
    uam_machine *m = tm_new_order(&uam_isa_mips32, true);
    CHECK(m, "machine init");
    if (!m)
        exit(1);
    uam_machine_set_board_name(m, "mmio-test");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1u << 20) == UAM_OK, "map ram");
    uam_device *real = uam_device_new(m, "real", sizeof(*real), &real_ops);
    CHECK(real, "place the device");
    CHECK(uam_space_map_device(uam_machine_space(m), real, DEV_PHYS, 0x100, NULL) == UAM_OK,
          "map real device");
    uam_device *win = uam_unimp_create(m, "block", BLOCK_PHYS);
    CHECK(win != NULL, "place the device");
    CHECK(uam_space_map_device(uam_machine_space(m), win, BLOCK_PHYS, 0x10000,
                               &(uam_map_attrs){ .prio = UAM_PRIO_BACKGROUND }) == UAM_OK,
          "map catch-all window");
    return m;
}

/* What a big-endian CPU reads (the bus adapts device byte order for it). */
static uint64_t rd(uam_machine *m, uint64_t pa, unsigned size, uam_status *st)
{
    uint64_t v = 0;
    uam_status s = uam_bus_read(uam_machine_bus(m), pa, size, UAM_ACC_BE, &v);
    if (st)
        *st = s;
    return v;
}

static uam_status wr(uam_machine *m, uint64_t pa, unsigned size, uint64_t v)
{
    return uam_bus_write(uam_machine_bus(m), pa, size, UAM_ACC_BE, v);
}

static void parse_all(const char *const *specs, size_t n, uam_mmio_rule *out)
{
    char err[128];
    for (size_t i = 0; i < n; i++)
        CHECK(uam_mmio_rule_parse(specs[i], &out[i], err, sizeof(err)) == UAM_OK, "parse '%s': %s",
              specs[i], err);
}

static int exhausted_calls;
static void on_exhausted(void *ctx) { (void)ctx; exhausted_calls++; }

static void test_policies(void)
{
    uam_machine *m = build();
    static const char *const specs[] = {
        "0x1F001000=fixed:0x12345678",              /* 0: in the catch-all window */
        "0x1F002000+0x10=echo,set=0x1",             /* 1 */
        "0x1F002008=zero",                          /* 2: overrides rule 1 there */
        "0x1F000000+0x10=fixed:0x55",               /* 3: under the real device */
        "0x1F003000+0x100=fault",                   /* 4 */
        "0x10000000=fixed:0xA5A5,width=2",          /* 5: an unmapped hole */
        "0x1F004000+4=input,width=1",               /* 6 */
        "0x1F004010=input",                         /* 7 */
        "0x1F005000=fixed:0xFF00,clear=0xF000,set=0x3", /* 8 */
    };
    uam_mmio_rule rules[UAM_ARRAY_LEN(specs)];
    parse_all(specs, UAM_ARRAY_LEN(specs), rules);
    uam_mmio_input *in = uam_mmio_input_create();
    static const uint8_t bytes[] = { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77 };
    uam_mmio_input_set(in, bytes, sizeof(bytes));
    uam_mmio_input_on_exhausted(in, on_exhausted, NULL);
    CHECK(uam_board_add_mmio_rules(m, NULL, rules, UAM_ARRAY_LEN(rules), in) == UAM_OK, "add rules");
    tm_seal_at(m, 0x80000000u);

    uam_status st;
    /* FIXED, as the CPU sees it, whole and in parts (big-endian byte lanes) */
    EQ64(rd(m, 0x1F001000, 4, &st), 0x12345678, "fixed word");
    CHECK(st == UAM_OK, "fixed read ok");
    EQ64(rd(m, 0x1F001000, 1, NULL), 0x12, "fixed: byte 0 is the most significant (BE)");
    EQ64(rd(m, 0x1F001003, 1, NULL), 0x78, "fixed: byte 3");
    EQ64(rd(m, 0x1F001002, 2, NULL), 0x5678, "fixed: low halfword");
    CHECK(wr(m, 0x1F001000, 4, 0) == UAM_OK, "write to fixed is dropped");
    EQ64(rd(m, 0x1F001000, 4, NULL), 0x12345678, "fixed unchanged");
    EQ64(rd(m, 0x1F001004, 4, NULL), 0, "next to the rule: the catch-all window (RAZ)");

    /* ECHO with set, per register, narrow writes merging */
    EQ64(rd(m, 0x1F002000, 4, NULL), 1, "echo before any write: set bit only");
    wr(m, 0x1F002000, 4, 0xF0);
    EQ64(rd(m, 0x1F002000, 4, NULL), 0xF1, "echo + set");
    wr(m, 0x1F002004, 4, 0xAABBCC00);
    wr(m, 0x1F002005, 1, 0x99);
    EQ64(rd(m, 0x1F002004, 4, NULL), 0xAA99CC01, "narrow write merges into its register");
    EQ64(rd(m, 0x1F002000, 4, NULL), 0xF1, "registers are separate");
    wr(m, 0x1F002008, 4, 0x1234);
    EQ64(rd(m, 0x1F002008, 4, NULL), 0, "later rule wins where rules overlap");
    wr(m, 0x1F00200C, 4, 0x1234);
    EQ64(rd(m, 0x1F00200C, 4, NULL), 0x1235, "the earlier rule still answers elsewhere");

    /* priorities against real devices */
    EQ64(rd(m, 0x1F000000, 4, NULL), 0xDEC0DE, "a real device wins over a rule");

    /* FAULT */
    rd(m, 0x1F003010, 4, &st);
    CHECK(st != UAM_OK, "fault rule: read is a bus error");
    CHECK(wr(m, 0x1F003010, 4, 1) != UAM_OK, "fault rule: write is a bus error");

    /* an unmapped hole, 2-byte registers */
    EQ64(rd(m, 0x10000000, 2, NULL), 0xA5A5, "rule fills an unmapped hole");
    rd(m, 0x10000004, 4, &st);
    CHECK(st != UAM_OK, "beyond the rule the hole still faults");

    /* set and clear */
    EQ64(rd(m, 0x1F005000, 4, NULL), 0x0F03, "(value & ~clear) | set");

    /* INPUT: width 1 takes one byte per register read, width 4 takes four (LE order) */
    EQ64(rd(m, 0x1F004000, 1, NULL), 0x11, "input byte 0");
    EQ64(rd(m, 0x1F004001, 1, NULL), 0x22, "input byte 1");
    EQ64(rd(m, 0x1F004010, 4, NULL), 0x66554433, "input word: first byte least significant");
    EQ64(uam_mmio_input_pos(in), 6, "six bytes consumed");
    CHECK(exhausted_calls == 0 && !uam_mmio_input_exhausted(in), "not exhausted yet");
    EQ64(rd(m, 0x1F004010, 4, NULL), 0x77, "last byte, then zeros");
    CHECK(exhausted_calls == 1 && uam_mmio_input_exhausted(in), "exhaustion reported once");
    EQ64(rd(m, 0x1F004000, 1, NULL), 0, "exhausted: 0");
    CHECK(exhausted_calls == 1, "and only once");
    uam_mmio_input_set(in, bytes, 2);
    EQ64(rd(m, 0x1F004002, 1, NULL), 0x11, "a new input starts over");

    /* counters */
    uam_mmio_rule got;
    uint64_t reads = 0, writes = 0;
    uam_instrument *r0 = uam_machine_find_instrument(m, "rule0-0x1f001000");
    CHECK(uam_mmio_rule_info(r0, &got, &reads, &writes) && got.addr == 0x1F001000,
          "rule 0 found by its name");
    EQ64(reads, 5, "reads counted");
    EQ64(writes, 1, "writes counted");
    CHECK(r0 && uam_machine_find(m, "rule0-0x1f001000") == &r0->brick
          && uam_brick_kind(&r0->brick) == UAM_KIND_INSTRUMENT && uam_instrument_altering(r0)
          && uam_instrument_target(r0) == uam_space_brick(uam_machine_space(m)),
          "a rule is an altering instrument on the space");
    CHECK(!uam_mmio_rule_info(NULL, NULL, NULL, NULL), "no rule, no info");

    tm_free(m);
    uam_mmio_input_free(in);
}

/* Echo values and the input position come back with a snapshot. */
static void test_snapshot(void)
{
    uam_machine *m = build();
    static const char *const specs[] = { "0x1F002000+0x10=echo", "0x1F004000=input,width=1" };
    uam_mmio_rule rules[2];
    parse_all(specs, 2, rules);
    uam_mmio_input *in = uam_mmio_input_create();
    static const uint8_t bytes[] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    uam_mmio_input_set(in, bytes, sizeof(bytes));
    CHECK(uam_board_add_mmio_rules(m, NULL, rules, 2, in) == UAM_OK, "add rules");
    tm_seal_at(m, 0x80000000u);

    wr(m, 0x1F002004, 4, 0x1111);
    rd(m, 0x1F004000, 1, NULL);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "take (rules and the input stream save state)");
    wr(m, 0x1F002004, 4, 0x2222);
    wr(m, 0x1F002008, 4, 0x3333);
    uint64_t a = rd(m, 0x1F004000, 1, NULL), b = rd(m, 0x1F004000, 1, NULL);
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore");
    EQ64(rd(m, 0x1F002004, 4, NULL), 0x1111, "echo value restored");
    EQ64(rd(m, 0x1F002008, 4, NULL), 0, "register written after the snapshot forgotten");
    EQ64(uam_mmio_input_pos(in), 1, "input position restored");
    EQ64(rd(m, 0x1F004000, 1, NULL), a, "same input again");
    EQ64(rd(m, 0x1F004000, 1, NULL), b, "and the next");

    /* fuzz loop shape: restore, feed a new input, run */
    static const uint8_t other[] = { 0x7F };
    CHECK(uam_snapshot_restore(m, s) == UAM_OK, "restore again");
    uam_mmio_input_set(in, other, 1);
    EQ64(rd(m, 0x1F004000, 1, NULL), 0x7F, "input set after a restore is read from the start");

    /* a machine without the same rules refuses the snapshot */
    uam_machine *other_m = tm_seal_at(build(), 0x80000000u);
    CHECK(uam_snapshot_restore(other_m, s) == UAM_ERR_INVALID, "rules are part of the machine");
    tm_free(other_m);

    uam_snapshot_free(s);
    tm_free(m);
    uam_mmio_input_free(in);
}

/* Rules placed and removed once sealed, at the priority given, and placed before
 * sealing; a snapshot lists them and refuses a machine with
 * another set, naming the rule. */
static void test_attach(void)
{
    uam_machine *m = tm_seal_at(build(), 0x80000000u);
    uam_space *as = uam_machine_space(m);
    uam_brick *asb = uam_space_brick(as);
    uam_mmio_rule r;
    CHECK(uam_mmio_rule_parse("0x1F001000=fixed:0x42", &r, NULL, 0) == UAM_OK, "parse");
    EQ64(rd(m, 0x1F001000, 4, NULL), 0, "before: the catch-all window");
    uam_instrument *late = uam_mmio_rule_create(m, "late", asb, &r, UAM_PRIO_STUB, NULL);
    CHECK(late, "placed after sealing");
    EQ64(rd(m, 0x1F001000, 4, NULL), 0x42, "it answers at once");
    CHECK(uam_space_region(as, "late") && uam_region_info_of(uam_space_region(as, "late")).prio
          == UAM_PRIO_STUB, "as a region of its name and priority");
    fprintf(stderr, "(expected rule errors follow)\n");
    CHECK(!uam_mmio_rule_create(m, "late", asb, &r, UAM_PRIO_STUB + 1, NULL),
          "a name placed already refused");
    CHECK(!uam_mmio_rule_create(m, "ram", asb, &r, UAM_PRIO_STUB + 1, NULL),
          "a region's name refused");
    CHECK(!uam_mmio_rule_create(m, "late2", asb, &r, UAM_PRIO_STUB, NULL),
          "an overlap at its priority refused");
    CHECK(!uam_machine_find(m, "late2") && !uam_space_region(as, "late2"),
          "a refused rule leaves nothing");
    CHECK(!uam_mmio_rule_create(m, "late3", uam_machine_find(m, "hart0"), &r, UAM_PRIO_STUB + 2,
                                NULL), "a hart is no target");

    uam_snapshot *with = NULL, *without = NULL;
    CHECK(uam_snapshot_take(m, &with) == UAM_OK, "a snapshot with the rule");
    uam_instrument_remove(late);
    CHECK(!uam_machine_find_instrument(m, "late"), "removed");
    EQ64(rd(m, 0x1F001000, 4, NULL), 0, "the window answers again");
    CHECK(!uam_space_region(as, "late"), "no region");
    CHECK(uam_snapshot_take(m, &without) == UAM_OK, "a snapshot without it");
    CHECK(uam_snapshot_restore(m, with) == UAM_ERR_INVALID
          && strstr(uam_snapshot_error(), "\"late\""),
          "a snapshot with a rule the machine does not have refused, naming it");
    late = uam_mmio_rule_create(m, "late", NULL, &r, UAM_PRIO_STUB, NULL);
    CHECK(late && uam_instrument_target(late) == asb, "placed again, on the first space");
    CHECK(uam_snapshot_restore(m, without) == UAM_ERR_INVALID
          && strstr(uam_snapshot_error(), "\"late\""),
          "a snapshot without a rule the machine has refused, naming it");
    CHECK(uam_snapshot_restore(m, with) == UAM_OK, "the snapshot with it restores");
    uam_snapshot_free(with);
    uam_snapshot_free(without);
    tm_free(m);

    /* Unsealed: placed on the space before the machine is sealed, answering after. */
    m = build();
    late = uam_mmio_rule_create(m, "early", uam_space_brick(uam_machine_space(m)), &r,
                                UAM_PRIO_STUB, NULL);
    CHECK(late, "placed before sealing");
    tm_seal_at(m, 0x80000000u);
    EQ64(rd(m, 0x1F001000, 4, NULL), 0x42, "and answering once sealed");
    uam_instrument_remove(late);
    EQ64(rd(m, 0x1F001000, 4, NULL), 0, "removed");
    tm_free(m);
}

static void test_refusals(void)
{
    uam_machine *m = build();
    uam_mmio_rule r = { .addr = 0x1F006000, .size = 4, .policy = UAM_MMIO_INPUT };
    fprintf(stderr, "(expected rule errors follow)\n");
    CHECK(uam_board_add_mmio_rules(m, NULL, &r, 1, NULL) == UAM_ERR_INVALID, "input rule needs a stream");
    uam_mmio_rule odd = { .addr = 0x1F006001, .size = 4, .policy = UAM_MMIO_ZERO };
    CHECK(uam_board_add_mmio_rules(m, NULL, &odd, 1, NULL) == UAM_ERR_INVALID, "misaligned rule refused");
    CHECK(uam_board_add_mmio_rules(m, NULL, &odd, UAM_MAX_MMIO_RULES + 1, NULL) == UAM_ERR_INVALID,
          "too many rules refused");
    tm_free(m);
}

/*
 * The CPU's view: a guest loads the FIXED register (kseg1) and stores it to RAM, on
 * the interpreter and on the JIT (whose MMIO accesses go through its slow path).
 *   lui t0, 0xBF00 ; lw t1, 0x1000(t0) ; lbu t2, 0x1003(t0) ; lui t3, 0x8001
 *   sw t1, 0(t3) ; sw t2, 4(t3) ; b . ; nop
 */
static void test_guest(void)
{
    for (int jit = 0; jit < 2; jit++) {
        uam_machine *m = build();
        uam_mmio_rule r;
        CHECK(uam_mmio_rule_parse("0x1F001000=fixed:0x12345678", &r, NULL, 0) == UAM_OK, "parse");
        CHECK(uam_board_add_mmio_rules(m, NULL, &r, 1, NULL) == UAM_OK, "add rule");
        static const uint32_t prog[] = {
            0x3C08BF00u, 0x8D091000u, 0x910A1003u, 0x3C0B8001u,
            0xAD690000u, 0xAD6A0004u, 0x1000FFFFu, 0x00000000u,
        };
        for (size_t i = 0; i < UAM_ARRAY_LEN(prog); i++) {
            uint8_t b[4] = { (uint8_t)(prog[i] >> 24), (uint8_t)(prog[i] >> 16),
                             (uint8_t)(prog[i] >> 8), (uint8_t)prog[i] };
            uam_bus_load_bytes(uam_machine_bus(m), 4 * i, b, 4);
        }
        tm_seal_at(m, 0x80000000u);
        if (jit)
            CHECK(uam_machine_set_jit(m, true), "jit");
        uam_machine_run(m, 100);
        EQ64(rd(m, 0x10000, 4, NULL), 0x12345678, jit ? "jit: lw of the rule" : "interp: lw of the rule");
        EQ64(rd(m, 0x10004, 4, NULL), 0x78, jit ? "jit: lbu of byte 3" : "interp: lbu of byte 3");
        tm_free(m);
    }
}

int main(void)
{
    test_parse();
    test_policies();
    test_snapshot();
    test_attach();
    test_refusals();
    test_guest();
    printf("test_mmio: %d/%d checks passed\n", n_checks - n_failed, n_checks);
    return n_failed ? 1 : 0;
}
