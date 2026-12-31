/*
 * test_cut.c - A run cut anywhere ends where the whole run ends (REDESIGN 19.16).
 *
 * One row of the identity gate's table (tools/identity.sh: a board, an image, the
 * runner's arguments), of one hart or of several on cycle clocks (whose rounds of time,
 * REDESIGN 19.9, must not depend on the backend or the cut either), is built here as
 * uam-run builds it, run to its end in one call of uam_machine_run, and then again cut at
 * seeded points, each way on the interpreter and on the JIT:
 *
 *   limits     the run in pieces of seeded lengths (instruction limits, which fall inside
 *              blocks), some of them a single instruction long;
 *   snapshots  at seeded points a snapshot taken and restored at once, the run continued
 *              from it (with --ahead, the run first let go on for a seeded stretch, then
 *              the snapshot restored and the console's output since cut back);
 *   hooks      pc hooks that only return (blocks end at their pcs) at pcs the limits run
 *              stopped at, the run in one piece;
 *   mixed      the three together, the backend switched at every cut.
 *
 * Each must end as the whole run does: the stop reason and status, the first hart's pc and
 * instruction count (with several harts, every hart's pc, instruction count, cycles and
 * state), the clock's now, the console's output, the hart's state as -d prints
 * it, and the digest of the whole guest state (what uam-run --state-digest prints): a
 * hook's note that it ran is state only while the hart stands at its arrival, so the hooks
 * and mixed runs are held to the whole run in full too. The points are a function of the
 * row's name and the whole run's length, so two runs of the test do the same cuts and
 * print the same lines.
 *
 *   test_cut [--ahead] [--seed N] [--pin DIGEST] NAME BOARD IMAGE [-o KEY=VALUE]...
 *            [--raw-base A] [--entry A] [--caches kept] [--quantum N] [--image NAME=PATH]
 *
 * --pin: the whole run's digest must be DIGEST (hex), on either backend and any host: the
 * ending of a row recorded once (the rows of several harts on cycle clocks, whose
 * interleaving is the rounds' and must not move).
 *
 * --seed N (not 0): other points, the same for every run with that N (a sweep over several
 * seeds finds what one row's own points miss).
 *
 * --ahead is how a fuzz harness restores (into a machine that ran on, its translations and
 * links kept): the cut suite runs every row with it too (the `ahead-` rows). The Book E row
 * ends alike since its interrupt poll no longer moves the time base its timers were last
 * looked at (fit_tb, wdt_tb; REDESIGN 12.1). The x86 row that turned x2APIC mode on in the
 * stretch (its APIC's page left off) ends alike since x86_restored.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/boards.h"
#include "uam/host.h"
#include "uam/loader.h"
#include "uam/machine.h"
#include "uam/snapshot.h"
#include "uam/world.h"

#include "../boards/test_boards.h"

static int  failures, checks;
static bool ahead;   /* --ahead */
static uint64_t seed_mix;   /* --seed N: other points (0, the default: the row's own) */

/* ---- the row ------------------------------------------------------------------------- */

#define MAX_OPTS 8u

typedef struct row {
    const char      *name, *board, *image;
    uam_board_option opts[MAX_OPTS];
    size_t           n_opts;
    uam_board_image  images[MAX_OPTS];
    size_t           n_images;
    bool             have_raw_base, have_entry, kept;
    uint64_t         raw_base, entry;
    uint32_t         quantum;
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
            if (!eq || r->n_opts == MAX_OPTS)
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
        } else if (!strcmp(a, "--quantum")) {
            r->quantum = (uint32_t)strtoul(v, NULL, 0);
        } else if (!strcmp(a, "--image")) {
            const char *eq = strchr(v, '=');
            if (!eq || r->n_images == MAX_OPTS)
                return false;
            r->images[r->n_images++] = (uam_board_image){ strndup(v, (size_t)(eq - v)), eq + 1 };
        } else {
            return false;   /* an argument the gate's rows do not use */
        }
    }
    return true;
}

/* The keys and image names parse_row copied. */
static void row_free(row *r)
{
    for (size_t i = 0; i < r->n_opts; i++)
        free((char *)r->opts[i].key);
    for (size_t i = 0; i < r->n_images; i++)
        free((char *)r->images[i].name);
    r->n_opts = r->n_images = 0;
}

/* ---- a machine of the row, its console captured ------------------------------------- */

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
            fprintf(stderr, "test_cut: out of memory\n");
            exit(2);
        }
        r->out = p;
        r->cap = cap;
    }
    memcpy(r->out + r->len, buf, len);
    r->len += len;
}

/* As uam-run builds it: the board, --caches, sealing, the image, the reset at its entry,
 * the backend, the runner's livelock bound. */
static bool build(run *r, const row *rw, bool jit)
{
    *r = (run){ 0 };
    r->w = uam_world_new();
    uam_chardev *cd = r->w ? uam_chardev_null_create(r->w, "console") : NULL;
    if (!cd || uam_chardev_add_tap(cd, console_tap, r) < 0)
        return false;
    uam_board_config cfg = { .console = cd, .options = rw->opts, .n_options = rw->n_opts,
                             .images = rw->images, .n_images = rw->n_images };
    const uam_board *b = uam_board_find(rw->board);
    if (!b || b->build(r->w, &cfg) != UAM_OK || uam_world_nmachines(r->w) != 1)
        return false;
    r->m = uam_world_machine(r->w, 0);
    for (unsigned i = 0; rw->kept && i < uam_machine_nharts(r->m); i++)
        if (uam_hart_set_caches(uam_machine_hart(r->m, i), UAM_CACHES_KEPT) != UAM_OK)
            return false;
    if (uam_world_seal(r->w) != UAM_OK)
        return false;
    uam_hart *h = uam_machine_default_hart(r->m);
    uam_image_info info = { 0 };
    if (uam_load_image(uam_hart_space(h), h, rw->image,
                       rw->have_raw_base ? rw->raw_base : uam_machine_reset_pc(r->m), &info) != UAM_OK)
        return false;
    uam_machine_reset(r->m, rw->have_entry ? rw->entry : info.entry);
    if (jit && !uam_machine_set_jit(r->m, true))
        return false;
    uam_machine_set_max_stall(r->m, UAM_DEFAULT_MAX_STALL);
    if (rw->quantum)
        uam_machine_set_quantum(r->m, rw->quantum);
    return true;
}

static void destroy(run *r)
{
    uam_world_free(r->w);
    free(r->out);
    *r = (run){ 0 };
}

/* ---- how a run ended ------------------------------------------------------------------ */

typedef struct ending {
    uam_stop_reason why;
    int64_t         status;
    uint64_t        pc, icount, now, digest, out_len, out_hash, dump_hash;
    uint64_t        harts_hash;   /* every hart's pc, instruction count and cycles */
} ending;

static uint64_t fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 1099511628211ULL;
    return h;
}

/* Every hart's instructions together: what uam_machine_run's limit counts. */
static uint64_t machine_icount(uam_machine *m)
{
    uint64_t n = 0;
    for (unsigned i = 0; i < uam_machine_nharts(m); i++)
        n += uam_hart_icount(uam_machine_hart(m, i));
    return n;
}

static ending ending_of(run *r, uam_stop_reason why)
{
    uam_hart *h = uam_machine_default_hart(r->m);
    ending e = { .why = why, .status = uam_machine_stop_status(r->m), .pc = uam_hart_pc(h),
                 .icount = uam_hart_icount(h), .now = uam_clock_now(uam_machine_clock(r->m)),
                 .out_len = r->len, .out_hash = fnv(r->out, r->len) };
    char *dump = NULL;
    size_t dump_len = 0;
    FILE *f = open_memstream(&dump, &dump_len);
    if (f) {
        for (unsigned i = 0; i < uam_machine_nharts(r->m); i++) {
            uam_hart *k = uam_machine_hart(r->m, i);
            uam_cpu_fp_fold(uam_hart_cpu(k));   /* the float status as -d shows it */
            uam_hart_isa(k)->dump_state(uam_hart_cpu(k), f);
            fprintf(f, "%u: pc=%" PRIx64 " icount=%" PRIu64 " cycles=%" PRIu64 "\n", i,
                    uam_hart_pc(k), uam_hart_icount(k), uam_hart_cycles(k));
        }
        fclose(f);
        e.dump_hash = fnv((const uint8_t *)dump, dump_len);
    }
    free(dump);
    e.harts_hash = 0;
    for (unsigned i = 0; i < uam_machine_nharts(r->m); i++) {
        uam_hart *k = uam_machine_hart(r->m, i);
        const uint64_t v[3] = { uam_hart_pc(k), uam_hart_icount(k), uam_hart_cycles(k) };
        e.harts_hash = fnv((const uint8_t *)v, sizeof(v)) ^ (e.harts_hash * 31);
    }
    uam_snapshot *s = NULL;
    if (uam_snapshot_take(r->m, &s) == UAM_OK) {
        e.digest = uam_snapshot_digest(s);
        uam_snapshot_free(s);
    }
    return e;
}

static bool same_ending(const ending *a, const ending *b)
{
    return a->why == b->why && a->status == b->status && a->pc == b->pc
        && a->icount == b->icount && a->now == b->now && a->digest == b->digest
        && a->out_len == b->out_len && a->out_hash == b->out_hash
        && a->dump_hash == b->dump_hash && a->harts_hash == b->harts_hash;
}

static void print_ending(const char *what, const ending *e)
{
    fprintf(stderr, "    %-8s %s status=%" PRId64 " pc=0x%" PRIx64 " icount=%" PRIu64
            " now=%" PRIu64 " digest=%016" PRIx64 " console=%" PRIu64 "/%016" PRIx64
            " -d=%016" PRIx64 " harts=%016" PRIx64 "\n", what, uam_stop_reason_str(e->why),
            e->status, e->pc, e->icount, e->now, e->digest, e->out_len, e->out_hash,
            e->dump_hash, e->harts_hash);
}

/* ---- seeded points ------------------------------------------------------------------- */

static uint64_t rng;
static uint64_t rnd(void)
{
    uint64_t x = rng;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng = x;
    return x * 0x2545F4914F6CDD1DULL;
}
static uint64_t below(uint64_t n) { return n ? rnd() % n : 0; }

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* k distinct points in [1, n), sorted; fewer if n is small. */
static unsigned points(uint64_t n, unsigned k, uint64_t *p)
{
    unsigned m = 0;
    for (unsigned t = 0; t < 8 * k && m < k && n > 1; t++) {
        uint64_t v = 1 + below(n - 1);
        bool dup = false;
        for (unsigned i = 0; i < m; i++)
            dup |= p[i] == v;
        if (!dup)
            p[m++] = v;
    }
    qsort(p, m, sizeof(*p), cmp_u64);
    return m;
}

/* ---- the cuts ------------------------------------------------------------------------- */

#define N_LIMITS  12u
#define N_SNAPS   4u
#define N_HOOKS   6u
#define MAX_PCS   64u

enum { CUT_LIMITS = 1, CUT_SNAPS = 2, CUT_HOOKS = 4, CUT_SWITCH = 8 };

static uint64_t stop_pcs[MAX_PCS];   /* where the interpreter's limits run stopped */
static unsigned n_stop_pcs;
static uint64_t hook_pcs[N_HOOKS];   /* the hooks of the hooks and mixed runs, from them */
static unsigned n_hook_pcs;

static uam_hook_action nop_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    (void)cpu; (void)pc;
    (*(uint64_t *)ctx)++;
    return UAM_HOOK_CONTINUE;
}

/* Run to the end in pieces: up to each limit point (and a few single instructions after
 * some), with a snapshot round trip at each snapshot point, hooks placed before the run,
 * the backend switched at every cut. `total` is the whole run's instruction count. */
static ending cut_run(const row *rw, bool jit, unsigned how, uint64_t total, uint64_t seed,
                      uint64_t *n_cuts, uint64_t *hook_hits)
{
    run r;
    if (!build(&r, rw, jit)) {
        fprintf(stderr, "test_cut: %s: cannot build the machine\n", rw->name);
        exit(2);
    }
    rng = seed;
    uint64_t lim[N_LIMITS + N_SNAPS], snap_at[N_SNAPS];
    unsigned n_lim = how & CUT_LIMITS ? points(total, N_LIMITS, lim) : 0;
    unsigned n_snap = how & CUT_SNAPS ? points(total, N_SNAPS, snap_at) : 0;
    *hook_hits = 0;
    if (how & CUT_HOOKS)
        for (unsigned i = 0; i < n_hook_pcs; i++)
            if (uam_machine_add_pc_hook(r.m, hook_pcs[i], nop_hook, hook_hits) != UAM_OK) {
                fprintf(stderr, "test_cut: %s: cannot place a pc hook\n", rw->name);
                exit(2);
            }
    /* every cut point, each a limit or a snapshot */
    uint64_t at[N_LIMITS + N_SNAPS];
    bool is_snap[N_LIMITS + N_SNAPS];
    unsigned n = 0;
    for (unsigned i = 0, j = 0; i < n_lim || j < n_snap;) {
        bool s = j < n_snap && (i == n_lim || snap_at[j] < lim[i]);
        at[n] = s ? snap_at[j++] : lim[i++];
        is_snap[n++] = s;
    }
    const unsigned nharts = uam_machine_nharts(r.m);
    uam_stop_reason why = UAM_STOP_INSN_LIMIT;
    bool on_jit = jit;
    *n_cuts = 0;
    for (unsigned k = 0; k < n && why == UAM_STOP_INSN_LIMIT; k++) {
        uint64_t ic = machine_icount(r.m);
        if (at[k] > ic)
            why = uam_machine_run(r.m, at[k] - ic);
        if (why != UAM_STOP_INSN_LIMIT)
            break;
        (*n_cuts)++;
        if (!jit && how == CUT_LIMITS && n_stop_pcs < MAX_PCS)   /* each hart's in turn */
            stop_pcs[n_stop_pcs++] = uam_hart_pc(uam_machine_hart(r.m, k % nharts));
        if (how & CUT_SWITCH) {
            on_jit = !on_jit;
            uam_machine_set_jit(r.m, on_jit);
        }
        if (is_snap[k]) {
            uam_snapshot *s = NULL;
            if (uam_snapshot_take(r.m, &s) != UAM_OK) {
                fprintf(stderr, "test_cut: %s: cannot take a snapshot\n", rw->name);
                exit(2);
            }
            const size_t len = r.len;
            /* --ahead: on for a while (to the end, perhaps) before going back */
            if (ahead)
                (void)uam_machine_run(r.m, 1 + below(total / 8 + 1));
            if (uam_snapshot_restore(r.m, s) != UAM_OK) {
                fprintf(stderr, "test_cut: %s: cannot restore a snapshot\n", rw->name);
                exit(2);
            }
            uam_snapshot_free(s);
            r.len = len;
            (*n_cuts)++;
        } else if (below(3) == 0) {
            /* a few single instructions */
            for (unsigned s = 1 + (unsigned)below(3); s-- && why == UAM_STOP_INSN_LIMIT;) {
                why = uam_machine_run(r.m, 1);
                (*n_cuts)++;
            }
        }
    }
    if (why == UAM_STOP_INSN_LIMIT)
        why = uam_machine_run(r.m, 0);
    ending e = ending_of(&r, why);
    destroy(&r);
    return e;
}

static ending whole_run(const row *rw, bool jit)
{
    run r;
    if (!build(&r, rw, jit)) {
        fprintf(stderr, "test_cut: %s: cannot build the machine\n", rw->name);
        exit(2);
    }
    ending e = ending_of(&r, uam_machine_run(r.m, 0));
    destroy(&r);
    return e;
}

static void check(const row *rw, const char *what, const ending *want, const ending *got)
{
    checks++;
    if (same_ending(want, got))
        return;
    failures++;
    fprintf(stderr, "FAIL %s: %s ends elsewhere than the whole run\n", rw->name, what);
    print_ending("whole", want);
    print_ending("cut", got);
}

static int run_row(const row *rw, const char *pin);

int main(int argc, char **argv)
{
    row rw = { 0 };
    const char *pin = NULL;
    for (;;) {
        if (argc > 1 && !strcmp(argv[1], "--ahead")) {
            ahead = true;
            argv++;
            argc--;
        } else if (argc > 2 && !strcmp(argv[1], "--seed")) {
            seed_mix = strtoull(argv[2], NULL, 0);
            argv += 2;
            argc -= 2;
        } else if (argc > 2 && !strcmp(argv[1], "--pin")) {
            pin = argv[2];
            argv += 2;
            argc -= 2;
        } else {
            break;
        }
    }
    if (!parse_row(argc, argv, &rw)) {
        fprintf(stderr, "usage: test_cut [--ahead] [--seed N] [--pin DIGEST] NAME BOARD IMAGE "
                "[-o KEY=VALUE]... [--raw-base A] [--entry A] [--caches kept] [--quantum N] "
                "[--image NAME=PATH]\n");
        row_free(&rw);
        return 2;
    }
    const int rc = run_row(&rw, pin);
    row_free(&rw);
    return rc;
}

/* The row's whole runs, then its cut runs against them: the exit status. */
static int run_row(const row *rw, const char *pin)
{
    uam_boards_register_stock();
    uam_board_register(&test_board_x86_64);
    uam_board_register(&test_board_rv32);
    uam_board_register(&test_board_spu_mfc);
    uam_board_register(&test_board_ppc64_spu);
    uam_board_register(&test_board_arm_view);
    uam_board_register(&test_board_mips_view);
    uam_board_register(&test_board_rv32_mips);
    uam_board_register(&test_board_rv32_gfx);
    uam_board_register(&test_board_m6502);
    uam_board_register(&test_board_z80);

    const ending whole = whole_run(rw, false), whole_jit = whole_run(rw, true);
    uint64_t total = 0;   /* every hart's instructions in the whole run */
    {
        run r;
        if (!build(&r, rw, false)) {
            fprintf(stderr, "test_cut: %s: cannot build the machine\n", rw->name);
            return 2;
        }
        (void)uam_machine_run(r.m, 0);
        total = machine_icount(r.m);
        destroy(&r);
    }
    check(rw, "the JIT's whole run", &whole, &whole_jit);
    if (whole.why != UAM_STOP_REQUEST && whole.why != UAM_STOP_HALT) {
        fprintf(stderr, "FAIL %s: the whole run did not end (%s)\n", rw->name,
                uam_stop_reason_str(whole.why));
        return 1;
    }
    printf("test_cut: %s: %" PRIu64 " instructions, status %" PRId64 ", now %" PRIu64
           ", digest %016" PRIx64 "\n", rw->name, whole.icount, whole.status, whole.now,
           whole.digest);
    if (pin) {
        checks++;
        if (strtoull(pin, NULL, 16) != whole.digest) {
            failures++;
            fprintf(stderr, "FAIL %s: the whole run's digest %016" PRIx64 " is not the one "
                    "recorded, %s\n", rw->name, whole.digest, pin);
        }
    }

    uint64_t seed = fnv((const uint8_t *)rw->name, strlen(rw->name));
    if (seed_mix)
        seed = fnv((const uint8_t *)&seed_mix, sizeof(seed_mix)) ^ seed;
    static const struct { const char *name; unsigned how; } cuts[] = {
        { "limits", CUT_LIMITS }, { "snapshots", CUT_SNAPS }, { "hooks", CUT_HOOKS },
        { "mixed", CUT_LIMITS | CUT_SNAPS | CUT_HOOKS | CUT_SWITCH },
    };
    for (unsigned c = 0; c < sizeof(cuts) / sizeof(cuts[0]); c++) {
        if (cuts[c].how == CUT_HOOKS) {   /* the hooks: pcs the limits run stopped at */
            rng = seed ^ 0x5bd1e995u;
            for (n_hook_pcs = 0; n_hook_pcs < N_HOOKS && n_stop_pcs; n_hook_pcs++)
                hook_pcs[n_hook_pcs] = stop_pcs[below(n_stop_pcs)];
        }
        for (int jit = 0; jit < 2; jit++) {
            uint64_t n_cuts = 0, hits = 0;
            ending e = cut_run(rw, jit, cuts[c].how, total, seed + 7 * c, &n_cuts, &hits);
            char what[64];
            snprintf(what, sizeof(what), "%s on the %s", cuts[c].name, jit ? "JIT" : "interpreter");
            check(rw, what, &whole, &e);
            printf("test_cut: %s: %-9s %-6s %3" PRIu64 " cuts, %6" PRIu64 " hook arrivals\n",
                   rw->name, cuts[c].name, jit ? "jit" : "interp", n_cuts, hits);
            /* the same cuts on the two backends: the hooks are reached as often */
            static uint64_t interp_hits;
            if (jit && hits != interp_hits) {
                failures++;
                fprintf(stderr, "FAIL %s: %s: %" PRIu64 " hook arrivals, the interpreter's %"
                        PRIu64 "\n", rw->name, what, hits, interp_hits);
            }
            checks += jit;
            interp_hits = hits;
        }
    }
    printf("test_cut: %s: %d/%d checks passed\n", rw->name, checks - failures, checks);
    return failures ? 1 : 0;
}
