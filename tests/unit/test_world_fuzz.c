/*
 * test_world_fuzz.c - The fuzz harness on a board of several machines (REDESIGN 21.8):
 * pair-test (tests/boards/test_boards.c) with fuzzpair-a.elf under test on machine a and
 * fuzzpair-b.elf beside it on b (tests/firmware/fuzzpair.c).
 *
 *   verdicts     each planted input's verdict: ok, the bug only the two machines reach
 *                together (crash-fault), b's own stop (crash-peer, naming b, its status and
 *                reason in the detail), every machine waiting (hang), a's budget (timeout),
 *                the crash pc (crash-oracle);
 *   determinism  the inputs run again and again in a seeded order: each gives the same
 *                verdict, detail, instruction count and coverage map every time, whatever
 *                ran before it, on the interpreter and on the JIT, and the two backends
 *                agree;
 *   restore      after each of many inputs the world restored as the harness restores it
 *                (uam_world_snapshot_restore_changed) holds the begin snapshot's state: the
 *                digest of a snapshot taken then equals the begin snapshot's. Some restores
 *                leave b as it stood (an input that asks b nothing) and some restore it;
 *   coverage     a's only: b's blocks never reach the map (b runs code a never does);
 *   refusals     a route into b, a mem: route in b's space.
 *
 *   test_world_fuzz FUZZPAIR-A.ELF FUZZPAIR-B.ELF
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "uam/fuzz.h"
#include "uam/host.h"
#include "uam/loader.h"
#include "uam/machine.h"
#include "uam/snapshot.h"
#include "uam/world.h"

#include "../boards/test_boards.h"

static int failures, checks;

#define CHECK(c, ...)                                                    \
    do {                                                                 \
        checks++;                                                        \
        if (!(c)) {                                                      \
            failures++;                                                  \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);         \
            fprintf(stderr, __VA_ARGS__);                                \
            fputc('\n', stderr);                                         \
        }                                                                \
    } while (0)

#define MAP_SIZE 65536u

static const char *img_a, *img_b;

typedef struct planted {
    const char      *data;
    size_t           len;
    uam_fuzz_verdict verdict;
} planted;

static const planted inputs[] = {
    { "hello", 5, UAM_FUZZ_OK },
    { "Q\x01", 2, UAM_FUZZ_OK },
    { "Q\x09", 2, UAM_FUZZ_CRASH_FAULT },    /* b answers 0x42 */
    { "P!", 2, UAM_FUZZ_CRASH_PEER },        /* b stops with status 0x51 */
    { "W", 1, UAM_FUZZ_HANG },
    { "L", 1, UAM_FUZZ_TIMEOUT },
    { "FUZ?", 4, UAM_FUZZ_CRASH_ORACLE },
    { "Q\x0a", 2, UAM_FUZZ_OK },             /* b answers 0x49: news, no bug */
    { "", 0, UAM_FUZZ_OK },
    { "ok", 2, UAM_FUZZ_OK },
};
#define N_INPUTS (sizeof(inputs) / sizeof(inputs[0]))

typedef struct seen {
    bool             have;
    uam_fuzz_verdict verdict;
    uint64_t         detail, insns, map_hash;
} seen;

static bool seen_eq(const seen *x, const seen *y)
{
    return x->have == y->have && x->verdict == y->verdict && x->detail == y->detail
        && x->insns == y->insns && x->map_hash == y->map_hash;
}

static uint64_t fnv(const uint8_t *p, size_t n)
{
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++)
        h = (h ^ p[i]) * 1099511628211ULL;
    return h;
}

static uint64_t symbol(const char *path, const char *name)
{
    uint64_t v = 0, sz;
    const char *why;
    CHECK(uam_elf_symbol(path, name, &v, &sz, &why) == UAM_OK, "%s: %s", name, why ? why : "?");
    return v;
}

typedef struct rig {
    uam_world   *w;
    uam_machine *a, *b;
    uam_fuzz    *f;
} rig;

static bool rig_open(rig *r, bool jit, const uint64_t *crash_pc)
{
    *r = (rig){ 0 };
    r->w = uam_world_new();
    uam_board_image images[2] = { { "a", img_a }, { "b", img_b } };
    uam_board_config cfg = { .images = images, .n_images = 2 };
    if (!r->w || test_board_pair.build(r->w, &cfg) != UAM_OK || uam_world_nmachines(r->w) != 2
        || uam_world_seal(r->w) != UAM_OK)
        return false;
    r->a = uam_world_machine(r->w, 0);
    r->b = uam_world_machine(r->w, 1);
    for (unsigned k = 0; k < 2; k++) {
        uam_machine *m = uam_world_machine(r->w, k);
        if (jit && !uam_machine_set_jit(m, true))
            return false;
        uam_machine_set_chain(m, jit);
        uam_machine_set_max_stall(m, UAM_DEFAULT_MAX_STALL);
    }
    uam_fuzz_config fc = { .begin_pc = symbol(img_a, "fuzz_iteration"), .iter_insns = 200000,
                           .boot_insns = 1000000, .crash_exc = UAM_FUZZ_EXC_DEFAULT,
                           .crash_pcs = crash_pc, .n_crash_pcs = crash_pc ? 1 : 0,
                           .map_size = MAP_SIZE, .hart = uam_machine_default_hart(r->a) };
    char err[300];
    r->f = uam_fuzz_create(r->a, &fc, err, sizeof(err));
    CHECK(r->f != NULL, "create: %s", err);
    if (!r->f)
        return false;
    CHECK(uam_fuzz_set_block_coverage(r->f) == UAM_OK, "coverage");
    CHECK(uam_fuzz_select_route(r->f, "uart0", err, sizeof(err)) == UAM_OK, "route: %s", err);
    uam_fuzz_result br;
    CHECK(uam_fuzz_boot(r->f, &br) == UAM_OK, "boot (%s)", uam_stop_reason_str(br.stop));
    return uam_fuzz_world_snapshot(r->f) != NULL;
}

static void rig_close(rig *r)
{
    uam_fuzz_destroy(r->f);
    uam_world_free(r->w);
    *r = (rig){ 0 };
}

/* The begin snapshot's state, checked after a restore as the harness does it. */
static void check_restore(rig *r, unsigned *kept, unsigned *restored)
{
    const uam_world_snapshot *ws = uam_fuzz_world_snapshot(r->f);
    unsigned n = 0;
    CHECK(uam_world_snapshot_restore_changed(r->w, ws, &n) == UAM_OK, "restore_changed");
    *restored += n;
    *kept += 2 - n;
    uam_world_snapshot *now = NULL;
    CHECK(uam_world_snapshot_take(r->w, &now) == UAM_OK, "take");
    if (now) {
        CHECK(uam_world_snapshot_digest(now) == uam_world_snapshot_digest(ws),
              "partial restore (%u of 2 machines restored): digest %016" PRIx64 ", the begin "
              "snapshot's %016" PRIx64, n, uam_world_snapshot_digest(now),
              uam_world_snapshot_digest(ws));
        uam_world_snapshot_forget(r->w, now);
        uam_world_snapshot_free(now);
    }
    /* the begin snapshot the baseline again (taking `now` moved it there) */
    CHECK(uam_world_snapshot_restore(r->w, ws) == UAM_OK, "restore");
}

static void run_backend(bool jit, seen *all, bool digests)
{
    const char *bk = jit ? "jit" : "interp";
    const uint64_t panic = symbol(img_a, "fuzz_panic");
    rig r;
    CHECK(rig_open(&r, jit, &panic), "%s: open", bk);
    if (!r.f) {
        rig_close(&r);
        return;
    }
    seen mine[N_INPUTS] = { 0 };
    uint32_t lcg = 12345;
    unsigned kept = 0, restored = 0;
    const unsigned rounds = digests ? 300 : 600;
    for (unsigned it = 0; it < rounds; it++) {
        lcg = lcg * 1103515245u + 12345u;
        const unsigned k = (lcg >> 16) % N_INPUTS;
        const planted *p = &inputs[k];
        uam_fuzz_result res;
        CHECK(uam_fuzz_run_one(r.f, (const uint8_t *)p->data, p->len, &res) == UAM_OK,
              "%s: run %u", bk, k);
        /* whose it is, whatever the iteration before was */
        const bool of_one = res.verdict == UAM_FUZZ_CRASH_FAULT || res.verdict == UAM_FUZZ_CRASH_ORACLE;
        CHECK(res.verdict == UAM_FUZZ_OK || res.hart == (of_one ? uam_fuzz_hart(r.f) : NULL),
              "%s: input %u at exec %u: %s names %s", bk, k, it, uam_fuzz_verdict_str(res.verdict),
              res.hart ? "a hart" : "no hart");
        size_t sz;
        const uint8_t *map = uam_fuzz_map(r.f, &sz);
        const seen s = { true, res.verdict, res.detail, res.insns, fnv(map, sz) };
        if (!mine[k].have) {
            mine[k] = s;
            CHECK(res.verdict == p->verdict, "%s: input %u: %s, expected %s", bk, k,
                  uam_fuzz_verdict_str(res.verdict), uam_fuzz_verdict_str(p->verdict));
            if (p->verdict == UAM_FUZZ_CRASH_PEER) {
                CHECK(res.peer == 1 && res.peer_name && !strcmp(res.peer_name, "b")
                      && res.peer_stop == UAM_STOP_REQUEST && res.peer_status == 0x51
                      && res.detail == UAM_FUZZ_PEER_DETAIL(1, UAM_STOP_REQUEST, 0x51),
                      "%s: peer verdict: machine %u (%s), %s, status %lld, detail %#llx", bk,
                      res.peer, res.peer_name ? res.peer_name : "?",
                      uam_stop_reason_str(res.peer_stop), (long long)res.peer_status,
                      (unsigned long long)res.detail);
                CHECK(uam_fuzz_exit_status(res.verdict) == UAM_FUZZ_EXIT_CRASH_PEER
                      && !strcmp(uam_fuzz_verdict_str(res.verdict), "crash-peer"), "peer names");
            }
            if (p->verdict == UAM_FUZZ_HANG)
                CHECK(res.detail == UAM_STOP_DEADLOCK, "%s: hang detail %llu", bk,
                      (unsigned long long)res.detail);
        } else {
            CHECK(seen_eq(&mine[k], &s), "%s: input %u at exec %u: %s detail %#llx "
                  "insns %llu map %016llx; first %s detail %#llx insns %llu map %016llx", bk, k,
                  it, uam_fuzz_verdict_str(s.verdict), (unsigned long long)s.detail,
                  (unsigned long long)s.insns, (unsigned long long)s.map_hash,
                  uam_fuzz_verdict_str(mine[k].verdict), (unsigned long long)mine[k].detail,
                  (unsigned long long)mine[k].insns, (unsigned long long)mine[k].map_hash);
        }
        if (digests)
            check_restore(&r, &kept, &restored);
    }
    if (digests) {
        CHECK(kept > 0 && restored > kept, "%s: restores: %u machines restored, %u left as they "
              "stood (both kinds wanted)", bk, restored, kept);
        printf("%s: %u execs, digests equal; %u machines restored, %u left as they stood\n", bk,
               rounds, restored, kept);
    }
    for (unsigned k = 0; k < N_INPUTS; k++)
        if (all[k].have)
            CHECK(seen_eq(&all[k], &mine[k]), "input %u: the backends differ", k);
        else
            all[k] = mine[k];
    rig_close(&r);
}

/* Coverage is a's alone: the harness places its instruments in a, none in b (b pays no
 * instrumentation, and its blocks never reach the map). */
static void check_peer_pays_nothing(void)
{
    rig r;
    if (!rig_open(&r, false, NULL)) {
        CHECK(false, "open");
        rig_close(&r);
        return;
    }
    CHECK(uam_machine_ninstruments(r.b) == 0 && uam_machine_find_instrument(r.a, "fuzz-cov"),
          "coverage is placed in a alone (b has %u instruments)", uam_machine_ninstruments(r.b));
    rig_close(&r);
}

static void check_refusals(void)
{
    rig r;
    if (!rig_open(&r, false, NULL)) {
        CHECK(false, "open");
        rig_close(&r);
        return;
    }
    char err[400] = "";
    CHECK(uam_fuzz_select_route(r.f, "b/uart0", err, sizeof(err)) != UAM_OK
          && strstr(err, "machine b"), "a route into b refused: %s", err);
    err[0] = 0;
    CHECK(uam_fuzz_select_route(r.f, "mem:0x80001000,space=b/bus", err, sizeof(err)) != UAM_OK
          && strstr(err, "machine b"), "a mem: route in b's space refused: %s", err);
    err[0] = 0;
    CHECK(uam_fuzz_select_route(r.f, "a/uart0", err, sizeof(err)) == UAM_OK,
          "a/uart0 taken: %s", err);
    rig_close(&r);
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: test_world_fuzz FUZZPAIR-A.ELF FUZZPAIR-B.ELF\n");
        return 2;
    }
    img_a = argv[1];
    img_b = argv[2];
    seen all[N_INPUTS] = { 0 };
    run_backend(false, all, false);
    run_backend(true, all, false);
    run_backend(false, all, true);
    run_backend(true, all, true);
    check_peer_pays_nothing();
    check_refusals();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
