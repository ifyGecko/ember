/*
 * test_space.c - A machine's address spaces (uam/space.h, uam/hart.h): a further space
 * placed, named, found and listed, and refused after sealing; a hart set to a space of
 * another machine refused at sealing, naming both; two harts of one ISA, each in a space
 * of its own with its own RAM at one address, running different programs; and a store
 * shared by two spaces, where a value one hart writes is read by the other and code one
 * hart overwrites through its space is translated again for the hart running it through
 * the other, on the interpreter and on the JIT; a snapshot of a machine of two spaces
 * through a file, which keeps the shared store once and is refused by a machine whose
 * second space or one of its regions is named otherwise, or whose region has a store of
 * its own where the snapshot's shares one; the record of an access (uam_device_access): a
 * hart's load and store name the hart, a tool's access and a debugger's peek name no
 * master, a tool's access a device makes while serving one names no master either and
 * leaves the outer record as it was, and a device's DMA names the device and its board
 * bits.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "test_machine.h"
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

/* ---- what the log said ---------------------------------------------------------------- */

static FILE *log_file;
static int   saved_stderr = -1;

static void log_capture(void)
{
    fflush(stderr);
    log_file = tmpfile();
    saved_stderr = dup(2);
    dup2(fileno(log_file), 2);
}

/* The text logged since log_capture (static buffer). */
static const char *log_release(void)
{
    static char buf[4096];
    fflush(stderr);
    dup2(saved_stderr, 2);
    close(saved_stderr);
    rewind(log_file);
    size_t n = fread(buf, 1, sizeof(buf) - 1, log_file);
    buf[n] = '\0';
    fclose(log_file);
    return buf;
}

/* ---- RV32 ---------------------------------------------------------------------------- */

enum { RZ = 0, RA = 1, T0 = 5, T1, T2, S0 = 8, S1, T3 = 28, T4, T5 };

static uint32_t rv_i(unsigned op, unsigned f3, unsigned rd, unsigned rs1, int32_t imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | f3 << 12 | rd << 7 | op;
}
static uint32_t rv_s(unsigned f3, unsigned rs2, unsigned rs1, int32_t off)
{
    return ((uint32_t)off >> 5 & 0x7F) << 25 | rs2 << 20 | rs1 << 15 | f3 << 12
         | ((uint32_t)off & 0x1F) << 7 | 0x23;
}
static uint32_t ADDI(unsigned rd, unsigned rs, int32_t v)   { return rv_i(0x13, 0, rd, rs, v); }
static uint32_t LUI(unsigned rd, uint32_t imm20)            { return imm20 << 12 | rd << 7 | 0x37; }
static uint32_t SW(unsigned rs2, int32_t off, unsigned rs1) { return rv_s(2, rs2, rs1, off); }
static uint32_t LW(unsigned rd, int32_t off, unsigned rs1)  { return rv_i(0x03, 2, rd, rs1, off); }
static uint32_t JALR(unsigned rd, unsigned rs, int32_t off) { return rv_i(0x67, 0, rd, rs, off); }
static uint32_t BNE(unsigned a, unsigned b, int32_t o)
{
    uint32_t u = (uint32_t)o;
    return (u >> 12 & 1) << 31 | (u >> 5 & 0x3F) << 25 | b << 20 | a << 15 | 1u << 12
         | (u >> 1 & 0xF) << 8 | (u >> 11 & 1) << 7 | 0x63;
}
static uint32_t JAL(unsigned rd, int32_t o)
{
    uint32_t u = (uint32_t)o;
    return (u >> 20 & 1) << 31 | (u >> 1 & 0x3FF) << 21 | (u >> 11 & 1) << 20
         | (u >> 12 & 0xFF) << 12 | rd << 7 | 0x6F;
}

/* Copy words into a space (little-endian host and guest). */
static void put(uam_space *s, uint64_t at, const uint32_t *w, size_t n)
{
    CHECK(uam_space_load_bytes(s, at, w, n * 4) == UAM_OK, "loading 0x%llx", (unsigned long long)at);
}

static uint32_t peek32(uam_space *s, uint64_t at)
{
    uint64_t v = 0;
    CHECK(uam_space_read(s, at, 4, UAM_ACC_LE | UAM_ACC_DEBUG, &v) == UAM_OK,
          "reading 0x%llx", (unsigned long long)at);
    return (uint32_t)v;
}

/* ---- placing ------------------------------------------------------------------------- */

static void test_place(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(uam_machine_nspaces(m) == 1, "one space by default, not %u", uam_machine_nspaces(m));
    CHECK(uam_machine_space_at(m, 0) == uam_machine_space(m), "the first space is the machine's");
    uam_space *b = uam_space_new(m, "dsp");
    CHECK(b && b != uam_machine_space(m), "a further space is placed");
    CHECK(uam_machine_nspaces(m) == 2 && uam_machine_space_at(m, 1) == b
          && !uam_machine_space_at(m, 2), "spaces listed in the order placed");
    uam_brick *found = uam_machine_find(m, "dsp");
    CHECK(found && uam_brick_kind(found) == UAM_KIND_SPACE && uam_brick_space(found) == b,
          "found by its name, a space");
    CHECK(!strcmp(uam_brick_type_name(found), "bus"), "of the space brick type");
    CHECK(uam_hart_space(uam_machine_hart(m, 0)) == uam_machine_space(m),
          "a hart executes in the first space by default");

    log_capture();
    uam_space *dup = uam_space_new(m, "hart0");
    const char *log = log_release();
    CHECK(!dup && strstr(log, "taken"), "a name taken is refused: %s", log);

    uam_space_map_ram(b, "ram", 0x1000, 0x1000);
    CHECK(uam_space_region(b, "ram") && !uam_space_region(uam_machine_space(m), "ram"),
          "a region is the space's own");
    tm_sealed(m);
    log_capture();
    uam_space *late = uam_space_new(m, "late");
    uam_status st = uam_hart_set_space(uam_machine_hart(m, 0), b);
    log = log_release();
    CHECK(!late && strstr(log, "sealed"), "placing a space after sealing is refused: %s", log);
    CHECK(st == UAM_ERR_SEALED, "setting a hart's space after sealing is refused");
    CHECK(uam_machine_nspaces(m) == 2, "nothing placed after sealing");
    tm_free(m);

    /* The machine's first space is placed ahead of a further one asked for first. */
    uam_world *w = uam_world_new();
    uam_machine *m2 = uam_machine_new(w, "main");
    uam_space *s = uam_space_new(m2, "x");
    CHECK(s && uam_machine_nspaces(m2) == 2 && uam_machine_space_at(m2, 1) == s
          && !strcmp(uam_brick_name(uam_machine_next(m2, NULL)), "bus"),
          "the default space first");
    uam_world_free(w);
}

static void test_other_machine(void)
{
    uam_world *w = uam_world_new();
    uam_machine *m1 = uam_machine_new(w, "one"), *m2 = uam_machine_new(w, "two");
    uam_hart *h = uam_machine_add_hart(m1, "hart0", &uam_isa_rv32);
    uam_machine_add_hart(m2, "hart0", &uam_isa_rv32);
    uam_space *s2 = uam_space_new(m2, "far");
    CHECK(uam_hart_set_space(h, s2) == UAM_OK, "recorded before sealing");
    log_capture();
    uam_status st = uam_world_seal(w);
    const char *log = log_release();
    CHECK(st != UAM_OK, "a hart in another machine's space is refused");
    CHECK(strstr(log, "one/hart0") && strstr(log, "two/far"), "the refusal names both: %s", log);

    log_capture();
    uam_world *w2 = uam_world_new();
    uam_machine *a = uam_machine_new(w2, "a"), *bm = uam_machine_new(w2, "b");
    uam_machine_add_hart(a, "hart0", &uam_isa_rv32);
    uam_machine_add_hart(bm, "hart0", &uam_isa_rv32);
    uam_space_map_ram(uam_machine_space(bm), "ram", 0, 0x1000);
    st = uam_space_map_shared(uam_machine_space(a), "x", 0, 0x1000, uam_machine_space(bm), "ram",
                              NULL);
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && strstr(log, "a/bus") && strstr(log, "b/bus"),
          "sharing a store of another machine is refused, naming both: %s", log);
    log_capture();
    st = uam_space_map_shared(uam_machine_space(bm), "y", 0x2000, 0x800, uam_machine_space(bm),
                              "ram", NULL);
    uam_status st2 = uam_space_map_shared(uam_machine_space(bm), "z", 0x4000, 0x1000,
                                          uam_machine_space(bm), "none", NULL);
    log = log_release();
    CHECK(st == UAM_ERR_INVALID && st2 == UAM_ERR_INVALID, "a part of a store, or no region, "
          "is refused: %s", log);
    uam_world_free(w2);
    uam_world_free(w);
}

/* ---- two harts, two spaces ------------------------------------------------------------ */

#define PROG   0x80000000u   /* each hart's own RAM, at one address in each space */
#define SH_A   0x90000000u   /* the shared store, as hart0's space has it */
#define SH_B   0xA0000000u   /* ... and hart1's */
#define FUNC   0x100u        /* in the shared store: a function hart1 calls */
#define VALUE  0x200u        /* in the shared store: a word hart0 writes, hart1 copies */
#define OUT    0x1000u       /* in hart1's RAM: what it saw */

typedef enum mode { INTERP, JIT } mode;

/*
 * hart0, in the first space:
 *     lui s0, SH_A ; sw zero, 0x204(s0)          its data TLB knows the shared page early
 *     t1 = 0, t2 = 4096 ; delay: t1++ ; bne t1, t2, delay
 *     t5 = (addi t0, zero, 2) ; sw t5, FUNC(s0)   overwrite hart1's function
 *     t3 = 0x55 ; sw t3, VALUE(s0)
 *     end: jal zero, end
 * hart1, in its own space:
 *     lui s0, SH_B ; lui s1, PROG + 1 page
 *     loop: jalr ra, FUNC(s0) ; sw t0, 0(s1) ; lw t3, VALUE(s0) ; sw t3, 4(s1) ; jal loop
 * FUNC: addi t0, zero, 1 ; jalr zero, 0(ra)
 */
static void two_spaces(mode md)
{
    const char *mn = md == JIT ? "jit" : "interp";
    uam_world *w = uam_world_new();
    uam_machine *m = uam_machine_new(w, "main");
    uam_machine_add_harts(m, &uam_isa_rv32, 2);
    uam_space *a = uam_machine_space(m), *b = uam_space_new(m, "b");
    uam_hart *h0 = uam_machine_hart(m, 0), *h1 = uam_machine_hart(m, 1);
    CHECK(uam_hart_set_space(h1, b) == UAM_OK, "%s: hart1 set to space b", mn);
    CHECK(uam_hart_space(h1) == b && uam_hart_space(h0) == a, "%s: each hart's space", mn);

    uam_space_map_ram(a, "ram", PROG, 0x2000);
    uam_space_map_ram(b, "ram", PROG, 0x2000);
    uam_space_map_ram(a, "shared", SH_A, 0x1000);
    CHECK(uam_space_map_shared(b, "shared", SH_B, 0x1000, a, "shared", NULL) == UAM_OK,
          "%s: the store mapped into b", mn);

    const uint32_t newfn = ADDI(T0, RZ, 2);
    const uint32_t p0[] = {
        LUI(S0, SH_A >> 12), SW(RZ, VALUE + 4, S0),
        ADDI(T1, RZ, 0), LUI(T2, 1),
        /* 0x10 delay */ ADDI(T1, T1, 1), BNE(T1, T2, -4),
        /* 0x18 */ LUI(T5, (newfn + 0x800) >> 12), ADDI(T5, T5, (int32_t)(newfn << 20) >> 20),
        SW(T5, FUNC, S0), ADDI(T3, RZ, 0x55), SW(T3, VALUE, S0),
        /* end */ JAL(RZ, 0),
    };
    const uint32_t p1[] = {
        LUI(S0, SH_B >> 12), LUI(S1, (PROG + OUT) >> 12),
        /* 0x08 loop */ JALR(RA, S0, FUNC), SW(T0, 0, S1), LW(T3, VALUE, S0), SW(T3, 4, S1),
        JAL(RZ, -16),
    };
    const uint32_t fn[] = { ADDI(T0, RZ, 1), JALR(RZ, RA, 0) };
    put(a, PROG, p0, sizeof(p0) / 4);
    put(b, PROG, p1, sizeof(p1) / 4);
    put(a, SH_A + FUNC, fn, 2);
    CHECK(peek32(b, SH_B + FUNC) == fn[0], "%s: one store, seen from b", mn);

    uam_machine_set_reset_pc(m, PROG);
    CHECK(uam_world_seal(w) == UAM_OK, "%s: sealed", mn);
    CHECK(uam_hart_cpu(h1)->bus == uam_space_bus(b) && uam_hart_cpu(h0)->bus == uam_space_bus(a),
          "%s: each processor bound to its space's bus", mn);
    if (md == JIT) {
        CHECK(uam_hart_set_jit(h0, true) && uam_hart_set_jit(h1, true), "jit on");
    }
    uam_machine_set_quantum(m, 64);
    uam_machine_run(m, 400000);

    uint64_t s0a = uam_cpu_reg_read(uam_hart_cpu(h0), S0 * 4, 32);
    uint64_t s0b = uam_cpu_reg_read(uam_hart_cpu(h1), S0 * 4, 32);
    CHECK(s0a == SH_A && s0b == SH_B, "%s: each hart ran its own program (s0 %llx, %llx)", mn,
          (unsigned long long)s0a, (unsigned long long)s0b);
    CHECK(peek32(b, PROG + OUT + 4) == 0x55, "%s: hart1 read what hart0 wrote (%#x)", mn,
          peek32(b, PROG + OUT + 4));
    CHECK(peek32(b, PROG + OUT) == 2, "%s: hart1 runs the function hart0 rewrote (t0 %u)", mn,
          peek32(b, PROG + OUT));
    CHECK(peek32(a, PROG + OUT) == 0 && peek32(a, SH_A + VALUE) == 0x55,
          "%s: hart0's RAM is its own", mn);
    uam_world_free(w);
}

/* ---- snapshots ------------------------------------------------------------------------ */

/* Where a test's files go: $TMPDIR, else /tmp. */
static const char *scratch_dir(void)
{
    const char *t = getenv("TMPDIR");
    return t && *t ? t : "/tmp";
}

/* A machine of two harts in two spaces, "bus" and `bname`, each with RAM "ram" (b's
 * named `rname`) and the store "shared" seen from both (b's a store of its own when
 * `own`), each hart in a loop writing its own RAM and the shared store. */
static uam_machine *build2(const char *bname, const char *rname, bool own)
{
    uam_world *w = uam_world_new();
    uam_machine *m = uam_machine_new(w, "main");
    uam_machine_set_board_name(m, "space-test");
    uam_machine_add_harts(m, &uam_isa_rv32, 2);
    uam_space *a = uam_machine_space(m), *b = uam_space_new(m, bname);
    uam_hart_set_space(uam_machine_hart(m, 1), b);
    uam_space_map_ram(a, "ram", PROG, 0x2000);
    uam_space_map_ram(b, rname, PROG, 0x2000);
    uam_space_map_ram(a, "shared", SH_A, 0x1000);
    if (own)
        uam_space_map_ram(b, "shared", SH_B, 0x1000);
    else
        uam_space_map_shared(b, "shared", SH_B, 0x1000, a, "shared", NULL);
    /* lui s0, SH ; lui s1, PROG + 1 page ; loop: addi t0, t0, 1 ; sw t0, 0(s1) ;
     * sw t0, off(s0) ; jal loop */
    const uint32_t p0[] = { LUI(S0, SH_A >> 12), LUI(S1, (PROG + OUT) >> 12), ADDI(T0, T0, 1),
                            SW(T0, 0, S1), SW(T0, 0x10, S0), JAL(RZ, -12) };
    const uint32_t p1[] = { LUI(S0, SH_B >> 12), LUI(S1, (PROG + OUT) >> 12), ADDI(T0, T0, 3),
                            SW(T0, 0, S1), SW(T0, 0x20, S0), JAL(RZ, -12) };
    put(a, PROG, p0, 6);
    put(b, PROG, p1, 6);
    uam_machine_set_reset_pc(m, PROG);
    if (uam_world_seal(w) != UAM_OK) {
        uam_world_free(w);
        return NULL;
    }
    /* Under the JIT the stores take the inline path: what a restore undoes is what the
     * dirty tracking of each space saw. */
    uam_hart_set_jit(uam_machine_hart(m, 0), true);
    uam_hart_set_jit(uam_machine_hart(m, 1), true);
    return m;
}

static void test_snapshot(void)
{
    char path[512];
    snprintf(path, sizeof(path), "%s/uam-test-space-%d.snap", scratch_dir(), (int)getpid());
    uam_machine *m = build2("b", "ram", false);
    CHECK(m, "snapshot: the machine of two spaces seals");
    if (!m)
        return;
    uam_space *a = uam_machine_space(m), *b = uam_machine_space_at(m, 1);
    uam_machine_run(m, 5000);
    const uint32_t a_out = peek32(a, PROG + OUT), b_out = peek32(b, PROG + OUT);
    const uint32_t sh0 = peek32(a, SH_A + 0x10), sh1 = peek32(b, SH_B + 0x20);
    CHECK(a_out && b_out && sh0 && sh1, "snapshot: both harts ran");
    uam_snapshot *taken = NULL;
    CHECK(uam_snapshot_take(m, &taken) == UAM_OK, "snapshot: taken");
    uam_snapshot_info in = { 0 };
    if (taken)
        uam_snapshot_get_info(taken, &in);
    CHECK(in.mem_bytes == 0x2000 + 0x2000 + 0x1000, "snapshot: the shared store counted once "
          "(%llu bytes)", (unsigned long long)in.mem_bytes);
    CHECK(taken && uam_snapshot_save(taken, path) == UAM_OK, "snapshot: saved");

    uam_machine_run(m, 5000);
    CHECK(peek32(b, PROG + OUT) != b_out && peek32(a, SH_A + 0x20) != sh1, "snapshot: moved on");
    uam_snapshot *loaded = NULL;
    CHECK(uam_snapshot_load(path, &loaded) == UAM_OK, "snapshot: loaded");
    CHECK(loaded && taken && uam_snapshot_digest(loaded) == uam_snapshot_digest(taken),
          "snapshot: the file holds what was taken");
    CHECK(loaded && uam_snapshot_restore(m, loaded) == UAM_OK, "snapshot: restored");
    CHECK(peek32(a, PROG + OUT) == a_out && peek32(b, PROG + OUT) == b_out,
          "snapshot: each space's own RAM back");
    CHECK(peek32(a, SH_A + 0x10) == sh0 && peek32(b, SH_B + 0x20) == sh1
          && peek32(a, SH_A + 0x20) == sh1, "snapshot: the shared store back, seen from both");
    for (int k = 0; k < 2; k++) {   /* again: only what was written since is put back */
        uam_machine_run(m, 5000);
        CHECK(peek32(b, PROG + OUT) != b_out && peek32(b, SH_B + 0x10) != sh0,
              "snapshot: runs on after the restore");
        CHECK(loaded && uam_snapshot_restore(m, loaded) == UAM_OK, "snapshot: restored again");
        CHECK(peek32(a, PROG + OUT) == a_out && peek32(b, PROG + OUT) == b_out
              && peek32(a, SH_A + 0x10) == sh0 && peek32(a, SH_A + 0x20) == sh1,
              "snapshot: every space back again");
    }
    uam_snapshot_forget(m, taken);
    uam_snapshot_free(taken);
    tm_free(m);

    /* Machines that differ. */
    struct { const char *bname, *rname; bool own; const char *want; } other[] = {
        { "c", "ram", false, "\"c\"" },
        { "b", "ram1", false, "'b/ram' at 0x80000000 (0x2000 bytes), machine 'b/ram1'" },
        { "b", "ram", true, "(b/shared) differs: in the snapshot it shares the store of "
                            "bus/shared, in the machine it has a store of its own" },
    };
    for (size_t i = 0; i < sizeof(other) / sizeof(other[0]); i++) {
        log_capture();
        uam_machine *o = build2(other[i].bname, other[i].rname, other[i].own);
        uam_status st = o && loaded ? uam_snapshot_restore(o, loaded) : UAM_ERR_INVALID;
        const char *log = log_release();
        CHECK(o && st == UAM_ERR_INVALID && strstr(uam_snapshot_error(), other[i].want),
              "snapshot: refused by machine %zu: \"%s\" (log: %s)", i, uam_snapshot_error(), log);
        tm_free(o);
    }
    uam_snapshot_free(loaded);

    /* A file of format version 2 is refused, as one of version 1 is. */
    FILE *f = fopen(path, "r+b");
    if (f) {
        fseek(f, 8, SEEK_SET);
        fputc(2, f);
        fclose(f);
    }
    log_capture();
    uam_snapshot *v2 = NULL;
    uam_status st = uam_snapshot_load(path, &v2);
    log_release();
    CHECK(f && st == UAM_ERR_INVALID && !v2 && strstr(uam_snapshot_error(), "format version 2"),
          "snapshot: version 2 refused: %s", uam_snapshot_error());
    remove(path);
}

/* ---- the record of an access ---------------------------------------------------------- */

#define DEV    0x10000000u   /* device "rec" */
#define INNER  0x10001000u   /* device "inner", which "rec" reads while serving a write */
#define RAMA   0x80000000u
#define BOARD_BITS (0x5u << 12)

typedef struct seen_acc {
    int        n;            /* accesses seen */
    bool       got;          /* the record was there */
    uam_brick *master;
    unsigned   attrs;
} seen_acc;

typedef struct rec_dev {
    uam_device dev;
    uam_space *space;
    seen_acc   read, write, peek, sync, inner;
    bool       outer_kept;   /* after the nested access, its own record is unchanged */
    bool       dma_done;
} rec_dev;

static rec_dev *rec_of(uam_device *d) { return (rec_dev *)d; }

static void note(seen_acc *s, const uam_device *d)
{
    const uam_access *a = uam_device_access(d);
    s->n++;
    s->got = a != NULL;
    s->master = a ? a->master : NULL;
    s->attrs = a ? a->attrs : 0;
}

static uam_device *inner_dev;   /* "inner" notes into rec's `inner` */
static rec_dev    *the_rec;

static uam_status rec_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    if (d == inner_dev)
        note(&the_rec->inner, d);
    else
        note(&rec_of(d)->read, d);
    *val = 0x1234;
    return UAM_OK;
}

static uam_status rec_peek(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    note(&rec_of(d)->peek, d);
    *val = 0x4321;
    return UAM_OK;
}

static uam_status rec_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)off; (void)size;
    rec_dev *r = rec_of(d);
    note(&r->write, d);
    if (val == 1) {         /* pass it on, as a bridge does */
        uint64_t v;
        const uam_access before = *uam_device_access(d);
        uam_space_read(r->space, INNER, 4, UAM_ACC_LE, &v);
        const uam_access *after = uam_device_access(d);
        r->outer_kept = after && after->master == before.master && after->attrs == before.attrs
                        && !uam_device_access(inner_dev);
    } else if (val == 2) {  /* DMA of its own */
        const uint32_t z = 0xABCD;
        r->dma_done = uam_space_dma_write(r->space, d, RAMA + 0x100, &z, 4) == UAM_OK;
    }
    return UAM_OK;
}

static void rec_sync(uam_device *d, uint64_t t)
{
    (void)t;
    if (d != inner_dev)
        note(&rec_of(d)->sync, d);
}

static const uam_device_ops rec_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test-rec", .flags = UAM_BRICK_STATELESS },
    .read = rec_read, .write = rec_write, .peek = rec_peek, .sync = rec_sync,
};

typedef struct dma_seen {
    int        n;
    uam_brick *master;
    unsigned   attrs;
} dma_seen;

static void on_dma(void *ctx, const uam_access *acc, const struct uam_region *r, uint64_t addr,
                   size_t len, bool write, uam_status st)
{
    (void)r; (void)addr; (void)len; (void)write; (void)st;
    dma_seen *d = ctx;
    d->n++;
    d->master = acc->master;
    d->attrs = acc->attrs;
}

static void test_access(void)
{
    CHECK(!(UAM_ACC_STATE & (UAM_ACC_IR_MASK | UAM_ACC_FETCH | UAM_ACC_DEBUG))
          && UAM_ACC_STATE == 0xFC00u, "access: the state bits are 10 to 15, free of the others");

    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_space *s = uam_machine_space(m);
    rec_dev *r = uam_device_new(m, "rec", sizeof(*r), &rec_ops);
    rec_dev *in = uam_device_new(m, "inner", sizeof(*in), &rec_ops);
    CHECK(r && in, "access: the devices placed");
    the_rec = r;
    inner_dev = &in->dev;
    r->space = s;
    uam_space_map_device(s, &r->dev, DEV, 0x1000, NULL);
    uam_space_map_device(s, &in->dev, INNER, 0x1000, NULL);
    uam_space_map_ram(s, "ram", RAMA, 0x2000);

    log_capture();
    uam_status bad = uam_device_set_access_bits(&r->dev, UAM_ACC_USER);
    const char *log = log_release();
    CHECK(bad == UAM_ERR_INVALID && strstr(log, "UAM_ACC_BOARD"), "access: bits outside "
          "UAM_ACC_BOARD refused: %s", log);
    CHECK(uam_device_set_access_bits(&r->dev, BOARD_BITS) == UAM_OK
          && uam_device_access_bits(&r->dev) == BOARD_BITS
          && uam_device_access_bits(&in->dev) == 0, "access: a device's board bits");
    dma_seen ds = {0};
    uam_space_add_dma_observer(s, on_dma, &ds);

    /* lui s0, DEV ; lw t0, 0(s0) ; addi t1, zero, 1 ; sw t1, 4(s0) ; addi t1, zero, 2 ;
     * sw t1, 8(s0) ; end: jal end */
    const uint32_t prog[] = { LUI(S0, DEV >> 12), LW(T0, 0, S0), ADDI(T1, RZ, 1), SW(T1, 4, S0),
                              ADDI(T1, RZ, 2), SW(T1, 8, S0), JAL(RZ, 0) };
    put(s, RAMA, prog, 7);
    uam_machine_set_reset_pc(m, RAMA);
    tm_sealed(m);
    log_capture();
    bad = uam_device_set_access_bits(&r->dev, 0);
    log = log_release();
    CHECK(bad == UAM_ERR_SEALED, "access: setting the bits after sealing refused: %s", log);

    CHECK(!uam_device_access(&r->dev), "access: no record outside an access");
    uam_machine_run(m, 100);
    uam_brick *hart = uam_machine_find(m, "hart0");
    CHECK(r->read.n == 1 && r->read.got && r->read.master == hart,
          "access: a hart's load names the hart (%d, %p)", r->read.n, (void *)r->read.master);
    CHECK((r->read.attrs & UAM_ACC_LE) && !(r->read.attrs & UAM_ACC_DEBUG),
          "access: with the flags the space was given (%#x)", r->read.attrs);
    CHECK(r->sync.n == 3 && r->sync.got && r->sync.master == hart, "access: the sync before "
          "each op sees the record (%d)", r->sync.n);
    CHECK(r->write.n == 2 && r->write.got && r->write.master == hart,
          "access: a hart's store names the hart");
    CHECK(r->inner.n == 1 && r->inner.got && !r->inner.master && !(r->inner.attrs & UAM_ACC_STATE),
          "access: a tool's access made while serving one names no master");
    CHECK(r->outer_kept, "access: after the nested access, the outer record is the one seen");
    CHECK(r->dma_done && ds.n == 1 && ds.master == &r->dev.brick && ds.attrs == BOARD_BITS,
          "access: DMA names the device mastering it, with its bits (%d, %#x)", ds.n, ds.attrs);
    CHECK(!uam_device_access(&r->dev) && !uam_device_access(&in->dev),
          "access: no record after the run");

    /* A tool's accesses. */
    uint64_t v = 0;
    memset(&r->read, 0, sizeof(r->read));
    CHECK(uam_space_read(s, DEV, 4, UAM_ACC_LE, &v) == UAM_OK && v == 0x1234,
          "access: a tool's read");
    CHECK(r->read.n == 1 && r->read.got && !r->read.master, "access: a tool names no master");
    CHECK(uam_space_read(s, DEV, 4, UAM_ACC_LE | UAM_ACC_DEBUG, &v) == UAM_OK && v == 0x4321,
          "access: a debugger's read is a peek");
    CHECK(r->peek.n == 1 && r->peek.got && !r->peek.master && (r->peek.attrs & UAM_ACC_DEBUG),
          "access: a peek's record: no master, the debug flag (%#x)", r->peek.attrs);
    memset(&r->write, 0, sizeof(r->write));
    memset(&r->inner, 0, sizeof(r->inner));
    CHECK(uam_space_write(s, DEV + 4, 4, UAM_ACC_LE, 1) == UAM_OK, "access: a tool's write");
    CHECK(r->write.got && !r->write.master && r->inner.got && !r->inner.master && r->outer_kept,
          "access: a tool's write passed on names no master either");
    uam_space_dma_write(s, NULL, RAMA + 0x200, &v, 4);
    CHECK(ds.n == 2 && !ds.master && ds.attrs == 0, "access: a tool's DMA names no master");
    tm_free(m);
}

/* A device placed in no machine (a register view): its record comes through the machine
 * whose spaces map it; a second machine's space mapping it is refused; a bus outside any
 * machine teaches it nothing. */
static void test_view(void)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    uam_machine *other = tm_new(&uam_isa_rv32);
    static rec_dev view;
    uam_device_init(&view.dev, &rec_ops, "view");
    CHECK(!view.dev.home, "view: no machine before it is mapped");
    uam_bus bare;
    uam_bus_init(&bare);
    CHECK(uam_bus_map_mmio(&bare, "view", DEV, 0x1000, &view.dev) == UAM_OK && !view.dev.home,
          "view: a bus outside any machine maps it and teaches it nothing");
    uint64_t v = 0;
    memset(&view.read, 0, sizeof(view.read));
    CHECK(uam_bus_read(&bare, DEV, 4, UAM_ACC_LE, &v) == UAM_OK && view.read.n == 1
          && !view.read.got, "view: through that bus, no record");
    uam_bus_fini(&bare);

    CHECK(uam_bus_map_mmio(uam_machine_bus(m), "view", DEV, 0x1000, &view.dev) == UAM_OK
          && view.dev.home == m, "view: a space of a machine maps it: that machine");
    memset(&view.read, 0, sizeof(view.read));
    CHECK(uam_space_read(uam_machine_space(m), DEV, 4, UAM_ACC_LE, &v) == UAM_OK
          && view.read.n == 1 && view.read.got && !view.read.master,
          "view: its record, through its machine's space");
    CHECK(!uam_device_access(&view.dev), "view: no record outside an access");
    log_capture();
    uam_status st = uam_bus_map_mmio(uam_machine_bus(other), "view", DEV, 0x1000, &view.dev);
    const char *log = log_release();
    CHECK(st == UAM_ERR_INVALID && strstr(log, "view") && view.dev.home == m,
          "view: a second machine's space mapping it is refused: %s", log);
    log_capture();
    uam_bus_set_unmapped(uam_machine_bus(other), &view.dev);
    log = log_release();
    CHECK(uam_machine_bus(other)->unmapped != &view.dev && strstr(log, "view"),
          "view: nor answers another machine's unmapped accesses: %s", log);
    tm_free(other);
    tm_free(m);
}

int main(void)
{
    test_place();
    test_other_machine();
    two_spaces(INTERP);
    two_spaces(JIT);
    test_snapshot();
    test_access();
    test_view();
    printf("test_space: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
