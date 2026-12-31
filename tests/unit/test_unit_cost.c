/*
 * test_unit_cost.c - Unit-cost equivalence (REDESIGN 19.16): a hart on a cycle clock that
 * charges one cycle per instruction, at the root's rate, keeps the time the instruction
 * clock keeps.
 *
 * One single-hart row of the identity gate's table (as test_cut.c takes it) is built as
 * uam-run builds it and run to its end five ways:
 *
 *   insn       the row as it is (the instruction clock);
 *   node       the hart on a clock node of ratio 1/1, "<hart>.clock" (still the instruction
 *              clock: a snapshot's timers then name their clocks as a cycle machine's do);
 *   unit       -o clock=unit (boards.h), on the interpreter;
 *   insn-jit   the row on the JIT;
 *   unit-jit   -o clock=unit on the JIT, in its cycle form (REDESIGN 19.7).
 *
 * Each must end as the insn run does: the stop reason and status, the hart's pc and
 * instruction count, the clock's now, the console's output and the hart's state as -d
 * prints it; the unit runs' cycles equal their now; unit-jit ends as insn-jit does and as
 * unit does, cycles included, and ran blocks natively. The snapshots taken at the end are
 * compared record by record with the node run's, but for the records of time ("sched",
 * "timeline", "clock/..."), which a cycle machine writes differently by design (19.13), and
 * with every region byte for byte. (The digest of the whole state covers those records, so
 * it differs by construction.)
 *
 *   test_unit_cost NAME BOARD IMAGE [-o KEY=VALUE]... [--raw-base A] [--entry A]
 *                  [--caches kept]
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "uam/boards.h"
#include "uam/clock.h"
#include "uam/host.h"
#include "uam/loader.h"
#include "uam/machine.h"
#include "uam/snapshot.h"
#include "uam/world.h"

#include "../boards/test_boards.h"

static int failures, checks;

/* ---- the row ------------------------------------------------------------------------- */

#define MAX_OPTS 9u

typedef struct row {
    const char      *name, *board, *image;
    uam_board_option opts[MAX_OPTS];
    size_t           n_opts;
    bool             have_raw_base, have_entry, kept;
    uint64_t         raw_base, entry;
} row;

static bool parse_row(int argc, char **argv, row *r)
{
    if (argc < 4)
        return false;
    *r = (row){ .name = argv[1], .board = argv[2], .image = argv[3] };
    for (int i = 4; i < argc; i++) {
        if (i + 1 >= argc)
            return false;
        const char *a = argv[i], *v = argv[++i];
        if (!strcmp(a, "-o")) {
            const char *eq = strchr(v, '=');
            if (!eq || r->n_opts == MAX_OPTS - 1)
                return false;
            char *key = strndup(v, (size_t)(eq - v));
            r->opts[r->n_opts++] = (uam_board_option){ key, eq + 1 };
        } else if (!strcmp(a, "--raw-base")) {
            r->have_raw_base = true;
            r->raw_base = strtoull(v, NULL, 0);
        } else if (!strcmp(a, "--entry")) {
            r->have_entry = true;
            r->entry = strtoull(v, NULL, 0);
        } else if (!strcmp(a, "--caches")) {
            r->kept = !strcmp(v, "kept");
        } else {
            return false;   /* an argument the gate's single-hart rows do not use */
        }
    }
    return true;
}

/* The keys parse_row copied. */
static void row_free(row *r)
{
    for (size_t i = 0; i < r->n_opts; i++)
        free((char *)r->opts[i].key);
    r->n_opts = 0;
}

/* ---- a machine of the row, its console captured ------------------------------------- */

enum way { INSN, NODE, UNIT, UNIT_JIT, INSN_JIT, N_WAYS };
static const char *const way_name[N_WAYS] = { "insn", "node", "unit", "unit-jit", "insn-jit" };

typedef struct run {
    uam_world   *w;
    uam_machine *m;
    uint8_t     *out;
    size_t       len, cap;
} run;

static void console_tap(void *ctx, const uint8_t *buf, size_t len)
{
    run *r = ctx;
    if (r->len + len > r->cap) {
        size_t cap = r->cap ? 2 * r->cap : 4096;
        while (cap < r->len + len)
            cap *= 2;
        uint8_t *p = realloc(r->out, cap);
        if (!p) {
            fprintf(stderr, "test_unit_cost: out of memory\n");
            exit(2);
        }
        r->out = p;
        r->cap = cap;
    }
    memcpy(r->out + r->len, buf, len);
    r->len += len;
}

/* As uam-run builds it (test_cut.c), the way's clock placed. */
static bool build(run *r, const row *rw, enum way way)
{
    *r = (run){ 0 };
    r->w = uam_world_new();
    uam_chardev *cd = r->w ? uam_chardev_null_create(r->w, "console") : NULL;
    if (!cd || uam_chardev_add_tap(cd, console_tap, r) < 0)
        return false;
    uam_board_option opts[MAX_OPTS];
    memcpy(opts, rw->opts, sizeof(opts));
    size_t n = rw->n_opts;
    if (way == UNIT || way == UNIT_JIT)
        opts[n++] = (uam_board_option){ "clock", "unit" };
    uam_board_config cfg = { .console = cd, .options = opts, .n_options = n };
    const uam_board *b = uam_board_find(rw->board);
    if (!b || b->build(r->w, &cfg) != UAM_OK || uam_world_nmachines(r->w) != 1)
        return false;
    r->m = uam_world_machine(r->w, 0);
    uam_hart *h = uam_machine_default_hart(r->m);
    if (way == NODE) {
        char name[96];
        snprintf(name, sizeof(name), "%s.clock", uam_brick_name(uam_hart_brick(h)));
        uam_clock *c = uam_clock_node(r->m, name, uam_machine_clock(r->m), 1, 1);
        if (!c || uam_hart_set_clock(h, c) != UAM_OK)
            return false;
    }
    for (unsigned i = 0; rw->kept && i < uam_machine_nharts(r->m); i++)
        if (uam_hart_set_caches(uam_machine_hart(r->m, i), UAM_CACHES_KEPT) != UAM_OK)
            return false;
    if (uam_world_seal(r->w) != UAM_OK)
        return false;
    uam_image_info info = { 0 };
    if (uam_load_image(uam_hart_space(h), h, rw->image,
                       rw->have_raw_base ? rw->raw_base : uam_machine_reset_pc(r->m), &info) != UAM_OK)
        return false;
    uam_machine_reset(r->m, rw->have_entry ? rw->entry : info.entry);
    if ((way == UNIT_JIT || way == INSN_JIT) && !uam_machine_set_jit(r->m, true))
        return false;
    uam_machine_set_max_stall(r->m, UAM_DEFAULT_MAX_STALL);
    return true;
}

/* ---- how a run ended ------------------------------------------------------------------ */

typedef struct ending {
    uam_stop_reason why;
    int64_t         status;
    uint64_t        pc, icount, now, cycles, out_len, out_hash, dump_hash, native;
    uint8_t        *snap;      /* the snapshot file's bytes */
    size_t          snap_len;
} ending;

static uint64_t fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 1099511628211ULL;
    return h;
}

static uint8_t *slurp(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    rewind(f);
    uint8_t *p = n > 0 ? malloc((size_t)n) : NULL;
    if (p && fread(p, 1, (size_t)n, f) != (size_t)n) {
        free(p);
        p = NULL;
    }
    fclose(f);
    *len = p ? (size_t)n : 0;
    return p;
}

static ending run_way(const row *rw, enum way way)
{
    run r;
    if (!build(&r, rw, way)) {
        fprintf(stderr, "test_unit_cost: %s: cannot build the machine (%s)\n", rw->name,
                way_name[way]);
        exit(2);
    }
    const uam_stop_reason why = uam_machine_run(r.m, 0);
    uam_hart *h = uam_machine_default_hart(r.m);
    ending e = { .why = why, .status = uam_machine_stop_status(r.m), .pc = uam_hart_pc(h),
                 .icount = uam_hart_icount(h), .now = uam_clock_now(uam_machine_clock(r.m)),
                 .cycles = uam_hart_cycles(h), .out_len = r.len, .out_hash = fnv(r.out, r.len) };
    uam_exec_stats st;
    uam_hart_get_stats(h, &st);
    e.native = st.blocks_native;
    char *dump = NULL;
    size_t dump_len = 0;
    FILE *f = open_memstream(&dump, &dump_len);
    if (f) {
        uam_hart_isa(h)->dump_state(uam_hart_cpu(h), f);
        fclose(f);
        e.dump_hash = fnv((const uint8_t *)dump, dump_len);
    }
    free(dump);
    uam_snapshot *s = NULL;
    char path[256];
    const char *tmp = getenv("TMPDIR");
    snprintf(path, sizeof(path), "%s/test_unit_cost.XXXXXX", tmp && *tmp ? tmp : "/tmp");
    const int fd = mkstemp(path);
    if (fd >= 0) {
        close(fd);
        if (uam_snapshot_take(r.m, &s) == UAM_OK && uam_snapshot_save(s, path) == UAM_OK)
            e.snap = slurp(path, &e.snap_len);
        unlink(path);
    }
    uam_snapshot_free(s);
    uam_world_free(r.w);
    free(r.out);
    return e;
}

/* ---- the snapshot files, record by record --------------------------------------------- */

typedef struct cur {
    const uint8_t *p;
    size_t         n, at;
    bool           bad;
} cur;

static uint64_t get(cur *c, unsigned bytes)
{
    uint64_t v = 0;
    if (c->at + bytes > c->n) {
        c->bad = true;
        return 0;
    }
    for (unsigned i = 0; i < bytes; i++)
        v |= (uint64_t)c->p[c->at + i] << (8 * i);
    c->at += bytes;
    return v;
}

static void skip(cur *c, uint64_t bytes)
{
    if (c->at + bytes > c->n)
        c->bad = true;
    else
        c->at += bytes;
}

static void skip_str(cur *c) { skip(c, get(c, 2)); }

/* Past the header (format 5: a world of one machine) and the machine's brick list to its
 * state stream: its place and length; the pc, icount and now. */
static bool to_state(cur *c, uint64_t hdr[3], size_t *state_at, size_t *state_len)
{
    skip(c, 16);   /* magic, version, flags */
    skip_str(c);   /* board */
    skip(c, 12);   /* machine count, world time */
    skip(c, (size_t)get(c, 8));   /* the world's state (none) */
    skip_str(c);   /* machine */
    for (uint64_t i = 0, n = get(c, 4); i < n && !c->bad; i++) {
        skip(c, 1);
        skip_str(c);
        skip_str(c);
    }
    for (uint64_t i = 0, n = get(c, 4); i < n && !c->bad; i++) {
        skip_str(c);
        skip_str(c);
    }
    for (int i = 0; i < 3; i++)
        hdr[i] = get(c, 8);
    *state_len = (size_t)get(c, 8);
    *state_at = c->at;
    skip(c, *state_len);
    return !c->bad;
}

/* The next record that is not one of time: its name and payload; false at the end. */
static bool next_record(cur *c, const uint8_t **name, size_t *name_len, const uint8_t **pl,
                        size_t *pl_len)
{
    while (c->at < c->n && !c->bad) {
        const size_t nl = (size_t)get(c, 2);
        const uint8_t *nm = c->p + c->at;
        skip(c, nl);
        const size_t len = (size_t)get(c, 8);
        const uint8_t *p = c->p + c->at;
        skip(c, len);
        if (c->bad)
            return false;
        if ((nl == 5 && !memcmp(nm, "sched", 5)) || (nl == 8 && !memcmp(nm, "timeline", 8))
            || (nl > 6 && !memcmp(nm, "clock/", 6)))
            continue;
        *name = nm;
        *name_len = nl;
        *pl = p;
        *pl_len = len;
        return true;
    }
    return false;
}

static bool same_snapshot(const row *rw, const char *what, const ending *a, const ending *b)
{
    if (!a->snap || !b->snap) {
        fprintf(stderr, "FAIL %s: %s: no snapshot\n", rw->name, what);
        return false;
    }
    cur ca = { a->snap, a->snap_len, 0, false }, cb = { b->snap, b->snap_len, 0, false };
    uint64_t ha[3], hb[3];
    size_t sa, la, sb, lb;
    if (!to_state(&ca, ha, &sa, &la) || !to_state(&cb, hb, &sb, &lb)) {
        fprintf(stderr, "FAIL %s: %s: a snapshot file cut short\n", rw->name, what);
        return false;
    }
    if (memcmp(ha, hb, sizeof(ha))) {
        fprintf(stderr, "FAIL %s: %s: the snapshots' pc, icount, now differ\n", rw->name, what);
        return false;
    }
    /* the regions: from the end of the state to the checksum */
    const size_t ra = ca.at, rb = cb.at;
    if (a->snap_len - ra != b->snap_len - rb
        || memcmp(a->snap + ra, b->snap + rb, a->snap_len - ra - 8)) {
        fprintf(stderr, "FAIL %s: %s: the snapshots' regions differ\n", rw->name, what);
        return false;
    }
    cur sa_c = { a->snap + sa, la, 0, false }, sb_c = { b->snap + sb, lb, 0, false };
    for (;;) {
        const uint8_t *na, *nb, *pa, *pb;
        size_t nla, nlb, pla, plb;
        const bool ga = next_record(&sa_c, &na, &nla, &pa, &pla);
        const bool gb = next_record(&sb_c, &nb, &nlb, &pb, &plb);
        if (!ga && !gb)
            return !sa_c.bad && !sb_c.bad;
        if (ga != gb || nla != nlb || memcmp(na, nb, nla)) {
            fprintf(stderr, "FAIL %s: %s: the snapshots' records differ in their names (%.*s, "
                    "%.*s)\n", rw->name, what, ga ? (int)nla : 1, ga ? (const char *)na : "-",
                    gb ? (int)nlb : 1, gb ? (const char *)nb : "-");
            return false;
        }
        if (pla != plb || memcmp(pa, pb, pla)) {
            fprintf(stderr, "FAIL %s: %s: record %.*s differs\n", rw->name, what, (int)nla,
                    (const char *)na);
            return false;
        }
    }
}

static void print_ending(const char *what, const ending *e)
{
    fprintf(stderr, "    %-8s %s status=%" PRId64 " pc=0x%" PRIx64 " icount=%" PRIu64
            " now=%" PRIu64 " cycles=%" PRIu64 " console=%" PRIu64 "/%016" PRIx64
            " -d=%016" PRIx64 "\n", what, uam_stop_reason_str(e->why), e->status, e->pc,
            e->icount, e->now, e->cycles, e->out_len, e->out_hash, e->dump_hash);
}

static void check(const row *rw, enum way base, enum way way, const ending *want,
                  const ending *got, const ending *snap_ref)
{
    checks++;
    bool ok = got->why == want->why && got->status == want->status && got->pc == want->pc
           && got->icount == want->icount && got->now == want->now
           && got->out_len == want->out_len && got->out_hash == want->out_hash
           && got->dump_hash == want->dump_hash;
    if (way == UNIT || way == UNIT_JIT)
        ok = ok && got->cycles == got->now;
    if (way == UNIT_JIT)   /* the JIT's cycle form ran */
        ok = ok && got->native > 0;
    if (base == UNIT)      /* to the cycle */
        ok = ok && got->cycles == want->cycles;
    if (!ok) {
        fprintf(stderr, "FAIL %s: the %s run ends elsewhere than the %s run\n",
                rw->name, way_name[way], way_name[base]);
        print_ending(way_name[base], want);
        print_ending(way_name[way], got);
    }
    if (snap_ref && !same_snapshot(rw, way_name[way], snap_ref, got))
        ok = false;
    failures += !ok;
}

static int run_row(const row *rw);

int main(int argc, char **argv)
{
    row rw = { 0 };
    if (!parse_row(argc, argv, &rw)) {
        fprintf(stderr, "usage: test_unit_cost NAME BOARD IMAGE [-o KEY=VALUE]... "
                "[--raw-base A] [--entry A] [--caches kept]\n");
        row_free(&rw);
        return 2;
    }
    const int rc = run_row(&rw);
    row_free(&rw);
    return rc;
}

/* The row's runs on each way, compared: the exit status. */
static int run_row(const row *rw)
{
    uam_boards_register_stock();
    uam_board_register(&test_board_x86_64);
    uam_board_register(&test_board_rv32);
    uam_board_register(&test_board_spu_mfc);
    uam_board_register(&test_board_ppc64_spu);
    uam_board_register(&test_board_arm_view);
    uam_board_register(&test_board_mips_view);

    ending e[N_WAYS];
    for (int w = 0; w < N_WAYS; w++)
        e[w] = run_way(rw, (enum way)w);
    if (e[INSN].why != UAM_STOP_REQUEST && e[INSN].why != UAM_STOP_HALT) {
        fprintf(stderr, "FAIL %s: the run did not end (%s)\n", rw->name,
                uam_stop_reason_str(e[INSN].why));
        return 1;
    }
    check(rw, INSN, NODE, &e[INSN], &e[NODE], NULL);
    check(rw, INSN, UNIT, &e[INSN], &e[UNIT], &e[NODE]);
    check(rw, INSN, INSN_JIT, &e[INSN], &e[INSN_JIT], NULL);
    check(rw, INSN_JIT, UNIT_JIT, &e[INSN_JIT], &e[UNIT_JIT], &e[NODE]);
    check(rw, UNIT, UNIT_JIT, &e[UNIT], &e[UNIT_JIT], NULL);
    printf("test_unit_cost: %s: %" PRIu64 " instructions, now %" PRIu64 ", %" PRIu64
           " cycles: %d/%d ways alike\n", rw->name, e[INSN].icount, e[INSN].now,
           e[UNIT].cycles, checks - failures, checks);
    for (int w = 0; w < N_WAYS; w++)
        free(e[w].snap);
    return failures ? 1 : 0;
}
