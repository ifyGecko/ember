/*
 * test_cov_group.c - Coverage by group (uam/cov.h "Groups", uam_fuzz_config.group_by).
 *
 * Two RV32 harts and two MIPS32 harts, each ISA's code in a space of its own, run the same
 * pcs: three blocks with a compare in each of the first two, then a loop. For each grouping, on
 * the interpreter and the JIT, the buckets a fuzz iteration sets are the ones the documented
 * formula (docs/fuzz-formats.md "Groups of harts", written out here again) gives for each
 * hart's path in its group: for ember's blocks, for a site list and for a site at a boundary pc,
 * which its hook counts; and so are the sites of the compares. By hart no two harts share a
 * bucket, by ISA those of one ISA share all, shared is the map of a machine told nothing.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test_machine.h"
#include "uam/cmp.h"
#include "uam/fuzz.h"
#include "uam/isa/mips32.h"
#include "uam/isa/riscv.h"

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

enum { NH = 4, MAP = 4096, P0 = 0x100, P1 = 0x110, P2 = 0x120 };

static const char *const by_name[] = { "isa", "hart", "shared" };
static const char *const bk_name[] = { "interp", "jit", "jit-nochain" };
/* groups by isa, by hart, shared; the fuzz target hart 0, then hart 2 */
static const unsigned want_group[2][3][NH] = {
    { { 0, 0, 1, 1 }, { 0, 1, 2, 3 }, { 0, 0, 0, 0 } },
    { { 1, 1, 0, 0 }, { 1, 2, 0, 3 }, { 0, 0, 0, 0 } },
};

/* ---- the formula, as documented ------------------------------------------ */

static uint64_t doc_k(unsigned g) { return g * UINT64_C(0xD6E8FEB86659FD93); }

static uint64_t doc_mix(uint64_t v)
{
    v ^= v >> 33;
    v *= UINT64_C(0xff51afd7ed558ccd);
    return v ^ v >> 33;
}

static uint32_t doc_turn(uint32_t v, unsigned g, uint32_t mask)
{
    const uint64_t k = doc_k(g);
    return g ? ((v ^ (uint32_t)k) * ((uint32_t)(k >> 32) | 1)) & mask : v;
}

static void test_formula(void)
{
    static uint8_t seen[MAP];
    static uint32_t cell[256][64];
    for (unsigned g = 0; g < 256; g++) {
        memset(seen, 0, sizeof(seen));
        unsigned distinct = 0;
        for (uint32_t v = 0; v < MAP; v++) {
            uint32_t a = v, b = v;
            uam_cov_group_ab(g, MAP - 1, &a, &b);
            CHECK(a == doc_turn(v, g, MAP - 1) && b == (v ? a : 0) && a < MAP,
                  "group %u: A %u, B %u of %u", g, a, b, v);
            distinct += !seen[a];
            seen[a] = 1;
            if (v < 64)
                cell[g][v] = a;
        }
        CHECK(distinct == MAP, "group %u: %u of %u indices", g, distinct, MAP);
        CHECK(uam_cov_group_pc(0x80001234, g) == (0x80001234 ^ doc_k(g)), "group %u: a pc", g);
        CHECK(uam_cov_block_hash(uam_cov_group_pc(0x80001234, g))
              == (uint32_t)doc_mix(0x80001234 ^ doc_k(g)), "group %u: a block", g);
    }
    /* no two groups' sites lie on each other, on a map as small as they come */
    unsigned worst = 0;
    for (unsigned g = 0; g < 256; g++)
        for (unsigned h = 0; h < g; h++) {
            unsigned same = 0;
            for (unsigned v = 0; v < 64; v++)
                same += cell[g][v] == cell[h][v];
            worst = same > worst ? same : worst;
        }
    CHECK(worst <= 16, "two groups share %u of 64 sites' buckets", worst);
}

/* ---- the machine ---------------------------------------------------------- */

static uint32_t rv_beq(unsigned a, unsigned b, uint32_t off)
{
    return ((off >> 5) & 0x3F) << 25 | b << 20 | a << 15 | ((off >> 1) & 0xF) << 8 | 0x63;
}

static uam_status no_input(void *ctx, uam_machine *m, const uint8_t *data, size_t len)
{
    (void)ctx, (void)m, (void)data, (void)len;
    return UAM_OK;
}

static uam_machine *machine(int bk)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m && uam_machine_add_harts(m, &uam_isa_rv32, 1) == UAM_OK
          && uam_machine_add_harts(m, &uam_isa_mips32, 2) == UAM_OK, "four harts");
    uam_space *other = uam_space_new(m, "other");
    CHECK(other && uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x10000) == UAM_OK
          && uam_space_map_ram(other, "ram2", 0, 0x10000) == UAM_OK, "memory");
    for (unsigned i = 0; i < NH; i++) {
        uam_hart *h = uam_machine_hart(m, i);
        if (i >= 2)
            CHECK(uam_hart_set_space(h, other) == UAM_OK && uam_hart_set_big_endian(h, false) == UAM_OK,
                  "hart %u", i);
        uam_hart_set_reset_pc(h, P0);
    }
    const uint32_t rv = rv_beq(5, 6, 0x10), mips[2] = { 4u << 26 | 5u << 21 | 6u << 16 | 3, 0 };
    const uint32_t rv_loop = 0x6F, mips_loop[2] = { 0x1000FFFFu, 0 };
    uam_space_load_bytes(uam_machine_space(m), P0, &rv, 4);
    uam_space_load_bytes(uam_machine_space(m), P1, &rv, 4);
    uam_space_load_bytes(uam_machine_space(m), P2, &rv_loop, 4);
    uam_space_load_bytes(other, P0, mips, 8);
    uam_space_load_bytes(other, P1, mips, 8);
    uam_space_load_bytes(other, P2, mips_loop, 8);
    uam_machine_set_quantum(m, 50);
    CHECK(tm_seal(m), "seal");
    if (bk)
        CHECK(uam_machine_set_jit(m, true), "jit");
    uam_machine_set_chain(m, bk == 1);
    return m;
}

typedef struct setup {
    uam_group_by by;
    bool         list;      /* a site list, P0 a boundary's; else blocks */
    int          of;        /* the fuzz target: hart 0, or (1) hart 2 */
    int          only;      /* cov_hart, or -1 */
} setup;

static const uam_cov_site sites[3] = { { P0, 7, 300 }, { P1, 8, 1234 }, { P2, 9, 77 } };

/* The buckets hart i's path sets in group g. */
static void path(uint8_t *map, unsigned g, bool list, bool skip_first)
{
    static const uint32_t pc[4] = { P0, P1, P2, P2 };
    uint32_t prev = 0;
    for (unsigned k = skip_first; k < 4; k++) {
        uint32_t a, b;
        if (list) {
            const uam_cov_site *s = &sites[k < 3 ? k : 2];
            a = doc_turn(s->a, g, MAP - 1);
            b = doc_turn(s->b, g, MAP - 1);
        } else {
            a = (uint32_t)doc_mix(pc[k] ^ doc_k(g)) & (MAP - 1);
            b = a >> 1;
        }
        map[(a ^ prev) & (MAP - 1)] = 1;
        prev = b;
    }
}

static uam_fuzz *harness(uam_machine *m, const setup *s)
{
    static const uint64_t never = 0xFFF0;
    uam_fuzz_config cfg = { .begin_pc = P0, .end_pcs = &never, .n_end_pcs = 1, .iter_insns = 2000,
                            .boot_insns = 1000, .map_size = MAP, .group_by = s->by,
                            .hart = s->of ? uam_machine_hart(m, 2) : NULL,
                            .cov_hart = s->only < 0 ? NULL : uam_machine_hart(m, (unsigned)s->only) };
    char err[256] = "";
    uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
    CHECK(f, "create: %s", err);
    uam_fuzz_add_route(f, "none", no_input, NULL);
    uam_fuzz_select_route(f, "none", NULL, 0);
    const uam_cov_block_opts o = { .mask = 0 };
    CHECK((s->list ? uam_fuzz_set_sites(f, sites, 3, "sites", err, sizeof(err))
                   : uam_fuzz_set_block_coverage_ex(f, &o, "blocks")) == UAM_OK, "coverage: %s", err);
    CHECK(uam_fuzz_set_cmp(f, UAM_FUZZ_CMP_LOG) == UAM_OK, "compare logging");
    return f;
}

static void test_map(int bk, const setup *s)
{
    char what[96];
    snprintf(what, sizeof(what), "%s, %s, by %s, target %d, only %d", bk_name[bk],
             s->list ? "sites" : "blocks", by_name[s->by], s->of ? 2 : 0, s->only);
    uam_machine *m = machine(bk);
    uam_fuzz *f = harness(m, s);
    const unsigned *g = want_group[s->of][s->by];
    static const unsigned n_groups[3] = { 2, NH, 1 };
    CHECK(uam_fuzz_ngroups(f) == n_groups[s->by] && uam_fuzz_grouping(f) == s->by, "%s: %u groups", what,
          uam_fuzz_ngroups(f));
    for (unsigned i = 0; i < NH; i++)
        CHECK(uam_fuzz_group(f, uam_machine_hart(m, i)) == g[i], "%s: hart %u is in group %u", what, i,
              uam_fuzz_group(f, uam_machine_hart(m, i)));

    /* what each hart sets, and all of them: the target stands past its begin, the hook of
     * which counted a site there before the iteration; another hart's arrival at a begin counts
     * only where the begin is anyone's (no hart named) */
    static uint8_t each[NH][MAP], all[MAP];
    memset(each, 0, sizeof(each));
    memset(all, 0, sizeof(all));
    for (unsigned i = 0; i < NH; i++) {
        if (s->only >= 0 && (unsigned)s->only != i)
            continue;
        path(each[i], s->only >= 0 ? 0 : g[i], s->list, s->list && (s->of || i == 0));
        for (unsigned k = 0; k < MAP; k++)
            all[k] |= each[i][k];
    }
    for (unsigned i = 0; i < NH && s->only < 0 && !s->list; i++)
        for (unsigned j = 0; j < i; j++) {
            unsigned same = 0, n = 0;
            for (unsigned k = 0; k < MAP; k++)
                same += each[i][k] & each[j][k], n += each[i][k];
            CHECK(same == (g[i] == g[j] ? n : 0), "%s: harts %u and %u share %u of %u buckets", what,
                  i, j, same, n);
        }

    uam_fuzz_result r;
    CHECK(uam_fuzz_boot(f, &r) == UAM_OK, "%s: boot", what);
    static uint8_t first[MAP];
    for (int run = 0; run < 4; run++) {
        if (run == 2) {   /* one cut short in between leaves nothing behind */
            uam_fuzz_set_iter_insns(f, 60);
            CHECK(uam_fuzz_run_one(f, NULL, 0, &r) == UAM_OK, "%s: a short run", what);
            uam_fuzz_set_iter_insns(f, 2000);
        }
        const bool log = run == 1 || run == 3;
        if (log)
            CHECK(uam_fuzz_cmp_arm(f), "arm");
        CHECK(uam_fuzz_run_one(f, NULL, 0, &r) == UAM_OK && r.verdict == UAM_FUZZ_TIMEOUT, "%s: run",
              what);
        size_t n;
        const uint8_t *map = uam_fuzz_map(f, &n);
        unsigned wrong = 0;
        for (unsigned k = 0; k < MAP; k++)
            wrong += (map[k] != 0) != all[k];
        CHECK(n == MAP && !wrong, "%s: run %d: %u buckets are not the formula's", what, run, wrong);
        if (!run)
            memcpy(first, map, MAP);
        CHECK(!memcmp(first, map, MAP), "%s: run %d counts otherwise", what, run);
        if (!log)
            continue;
        /* the compares: each group's own sites, and no others */
        size_t n_log;
        const uam_cmp_entry *e = uam_fuzz_cmp_log(f, &n_log, NULL);
        unsigned found = 0, distinct = 0;
        for (unsigned i = 0; i < NH; i++) {
            bool again = false;
            for (unsigned j = 0; j < i; j++)
                again |= g[j] == g[i];
            for (unsigned p = 0; p < 2 && !again; p++) {
                const uint32_t site = uam_cmp_site((p ? P1 : P0) ^ doc_k(g[i]), 0);
                bool hit = false;
                for (size_t k = 0; k < n_log; k++)
                    hit |= e[k].site == site;
                distinct++;
                found += hit;
            }
        }
        CHECK(found == distinct && n_log == distinct, "%s: %u of %u compare sites, %zu logged", what,
              found, distinct, n_log);
    }
    uam_fuzz_destroy(f);
    tm_free(m);
}

/* The instruments alone, both or (blocks false) the compares' only: groups set, set again and
 * taken back between runs, each time what is counted from then on follows. */
static void test_instruments(int bk, bool blocks)
{
    uam_machine *m = machine(bk);
    static uint8_t map[MAP], want[MAP];
    uam_cov_state cs;
    uam_cov_state_init(&cs, map, MAP, NULL);
    const uam_cov_block_opts o = { .mask = MAP - 1 };
    uam_instrument *cov = blocks ? uam_coverage_create_blocks(m, "cov", NULL, &cs, &o) : NULL;
    uam_cmp_state *log = uam_cmp_state_create(0);
    uam_instrument *cmp = uam_cmp_create(m, "cmp", NULL, log);
    CHECK(!cov == !blocks && cmp, "coverage and compare logging");
    uam_cmp_set_logging(log, true);
    for (int k = 0; k < 4; k++) {
        unsigned g[NH];
        const uam_group_by by = k == 0 ? UAM_GROUP_BY_SHARED : k == 1 ? UAM_GROUP_BY_HART
                              : k == 2 ? UAM_GROUP_BY_ISA : UAM_GROUP_BY_SHARED;
        const unsigned n = uam_cov_groups(m, by, NULL, g);
        CHECK(n == (by == UAM_GROUP_BY_SHARED ? 1 : by == UAM_GROUP_BY_HART ? NH : 2)
              && !memcmp(g, want_group[0][by], sizeof(g)), "by %s: %u groups", by_name[by], n);
        CHECK(!cov || uam_coverage_set_groups(cov, g) == UAM_OK, "set");
        uam_cmp_set_groups(cmp, g);
        uam_cmp_reset(log);
        memset(want, 0, sizeof(want));
        memset(map, 0, sizeof(map));
        for (unsigned i = 0; i < NH; i++) {
            if (cov) {
                path(want, g[i], false, false);
                uam_cov_reset_prev(uam_coverage_state(cov, i));
            }
            uam_hart_set_pc(uam_machine_hart(m, i), P0);
        }
        uam_machine_run(m, 2000);
        unsigned wrong = 0;
        for (unsigned j = 0; j < MAP; j++)
            wrong += (map[j] != 0) != want[j];
        CHECK(!wrong, "%s: by %s: %u buckets are not the formula's", bk_name[bk], by_name[by], wrong);
        size_t n_log;
        const uam_cmp_entry *e = uam_cmp_log(log, &n_log, NULL);
        unsigned known = 0;
        for (size_t j = 0; j < n_log; j++)
            for (unsigned q = 0; q < 2 * n; q++)
                known += e[j].site == uam_cmp_site((q & 1 ? P1 : P0) ^ doc_k(q / 2), 0);
        CHECK(n_log == 2 * n && known == 2 * n, "%s: by %s: %zu compares logged, %u known", bk_name[bk],
              by_name[by], n_log, known);
    }
    unsigned none[NH] = { 0 };
    CHECK(uam_coverage_set_groups(NULL, none) != UAM_OK && uam_coverage_set_groups(cov, NULL) != UAM_OK,
          "refused");
    tm_free(m);
    uam_cmp_state_destroy(log);
}

/* A fuzz peer is told a group in a byte: 256 harts by hart, and not one more. */
static void test_too_many(void)
{
    for (unsigned n = 256; n <= 257; n++) {
        uam_machine *m = tm_new(&uam_isa_rv32);
        CHECK(m && uam_machine_add_harts(m, &uam_isa_rv32, n - 1) == UAM_OK, "%u harts", n);
        CHECK(uam_space_map_ram(uam_machine_space(m), "ram", 0, 0x1000) == UAM_OK && tm_seal(m), "seal");
        for (int by = 0; by < 3; by++) {
            uam_fuzz_config cfg = { .begin_pc = P0, .map_size = MAP, .group_by = (uam_group_by)by };
            char err[256] = "";
            uam_fuzz *f = uam_fuzz_create(m, &cfg, err, sizeof(err));
            const bool refused = by == UAM_GROUP_BY_HART && n > 256;
            CHECK(!f == refused && (!refused || (strstr(err, "257 groups") && strstr(err, "at most 256"))),
                  "%u harts by %s: %s", n, by_name[by], f ? "taken" : err);
            uam_fuzz_destroy(f);
        }
        tm_free(m);
    }
}

int main(void)
{
    test_formula();
    for (int bk = 0; bk < 3; bk++) {
        for (int by = 0; by < 3; by++)
            for (int list = 0; list < 2; list++)
                for (int of = 0; of < 2; of++)
                    test_map(bk, &(setup){ (uam_group_by)by, list, of, -1 });
        /* on one hart alone there is nothing to tell apart: its plain pcs, whatever its group */
        for (int by = 0; by < 3; by++)
            test_map(bk, &(setup){ (uam_group_by)by, false, 0, 3 });
        test_instruments(bk, true);
        test_instruments(bk, false);
    }
    test_too_many();
    printf("%d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
