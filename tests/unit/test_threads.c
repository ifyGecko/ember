/*
 * test_threads.c - Two machines on two host threads share no mutable state.
 *
 * One machine is run by one thread at a time; machines on different threads must not
 * meet anywhere in the library. Each part below has two threads start together (a
 * barrier) and each build, run and tear down machines of its own, then checks that each
 * thread's result equals a run of the same work on one thread afterwards:
 *
 *   - PowerPC, two processors per machine, a loop of tlbie (the invalidation reaches
 *     every processor of the machine, and only those);
 *   - Xtensa, whose decoder index is built by the first lift in the process: the two
 *     threads lift for the first time at once (this part runs first);
 *   - a guarded heap per machine, allocating, freeing and listing the machine's heaps;
 *   - rule sets parsed and fired at once (log and dump actions);
 *   - a monitor per machine with a command the board offered before it existed;
 *   - a UDP network backend per thread, receiving frames whose bytes are checked;
 *   - two machines logging at once, stamped, stderr captured to a file: every line is one
 *     whole line of one machine, each machine's in its own order (some lines longer than
 *     the log's buffer);
 *   - two worlds sealed and freed at once, many times.
 *
 * Then the process-wide tables: a board registration while a sealed world is alive is
 * refused, and a second owner of the raw terminal (stdin on a pseudo-terminal) is
 * refused, whichever of two threads asks first.
 *
 * Run under the thread sanitizer (the build is in docs/threads.md) it reports any state
 * the two threads share; as a plain run it checks the results.
 */
#define _XOPEN_SOURCE 700  /* posix_openpt, grantpt, unlockpt, ptsname */
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "test_machine.h"
#include "uam/heap.h"
#include "uam/host.h"
#include "uam/isa/ppc.h"
#include "uam/isa/riscv.h"
#include "uam/isa/xtensa.h"
#include "uam/monitor.h"
#include "uam/rules.h"

static atomic_int n_checks, n_failed;

#define CHECK(cond, ...) do {                                              \
        atomic_fetch_add(&n_checks, 1);                                    \
        if (!(cond)) {                                                     \
            atomic_fetch_add(&n_failed, 1);                                \
            fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);           \
            fprintf(stderr, __VA_ARGS__);                                  \
            fputc('\n', stderr);                                           \
        }                                                                  \
    } while (0)

static bool g_jit;   /* the parts that run guest code: under the JIT too */

/* ---- two threads at once ------------------------------------------------------- */

typedef uint64_t (*work_fn)(int idx);

typedef struct worker {
    pthread_t          t;
    work_fn            fn;
    int                idx;
    uint64_t           result;
    pthread_barrier_t *start;
} worker;

static void *worker_main(void *arg)
{
    worker *w = arg;
    pthread_barrier_wait(w->start);
    w->result = w->fn(w->idx);
    return NULL;
}

/* fn(0) and fn(1) on two threads at once, then each again on this thread: the results
 * must agree. */
static void pair(const char *what, work_fn fn)
{
    pthread_barrier_t start;
    pthread_barrier_init(&start, NULL, 2);
    worker w[2];
    for (int i = 0; i < 2; i++) {
        w[i] = (worker){ .fn = fn, .idx = i, .start = &start };
        CHECK(pthread_create(&w[i].t, NULL, worker_main, &w[i]) == 0, "%s: thread", what);
    }
    for (int i = 0; i < 2; i++)
        pthread_join(w[i].t, NULL);
    pthread_barrier_destroy(&start);
    for (int i = 0; i < 2; i++) {
        const uint64_t alone = fn(i);
        CHECK(w[i].result == alone, "%s: thread %d ended in 0x%llx, alone in 0x%llx", what, i,
              (unsigned long long)w[i].result, (unsigned long long)alone);
    }
}

static uint64_t fnv(uint64_t h, const void *p, size_t n)
{
    const uint8_t *b = p;
    for (size_t i = 0; i < n; i++)
        h = (h ^ b[i]) * 0x100000001B3ull;
    return h;
}

/* Every processor's registers, pc and instruction count. */
static uint64_t digest(uam_machine *m, uint64_t h)
{
    for (unsigned i = 0; i < uam_machine_ncpus(m); i++) {
        const uam_cpu *c = uam_machine_cpu(m, i);
        h = fnv(h, c->regfile, c->regfile_size);
        h = fnv(h, &c->pc, sizeof(c->pc));
        h = fnv(h, &c->icount, sizeof(c->icount));
    }
    return h;
}

static void load(uam_machine *m, uint64_t pa, const uint32_t *w, size_t n, bool be)
{
    for (size_t i = 0; i < n; i++) {
        const uint32_t v = w[i];
        uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
        if (be) {
            const uint8_t r[4] = { b[3], b[2], b[1], b[0] };
            memcpy(b, r, 4);
        }
        CHECK(uam_bus_load_bytes(uam_machine_bus(m), pa + 4 * i, b, 4) == UAM_OK, "load word");
    }
}

static void jit_on(uam_machine *m)
{
    if (g_jit)
        for (unsigned i = 0; i < uam_machine_ncpus(m); i++)
            uam_hart_set_jit(uam_machine_hart(m, i), true);
}

/* ---- Xtensa: the first lift in the process, on both threads -------------------------- */

#define XT_RAM  0x40000000u
#define XT_CODE 0x40001000u

static uint32_t xt_rri8(unsigned op0, unsigned r, unsigned s, unsigned t, unsigned imm8)
{
    return (imm8 & 0xFF) << 16 | r << 12 | s << 8 | t << 4 | op0;
}
static uint32_t XT_ADDI(unsigned t, unsigned s, int imm) { return xt_rri8(2, 0xC, s, t, (unsigned)imm); }
static uint32_t XT_ADD(unsigned r, unsigned s, unsigned t) { return 0x800000u | r << 12 | s << 8 | t << 4; }
static uint32_t XT_J(uint32_t pc, uint32_t to) { return ((to - pc - 4) & 0x3FFFF) << 6 | 0x06; }

static uint32_t xt_put(uam_machine *m, uint32_t a, uint32_t w)
{
    const uint8_t b[3] = { (uint8_t)w, (uint8_t)(w >> 8), (uint8_t)(w >> 16) };
    CHECK(uam_bus_load_bytes(uam_machine_bus(m), a, b, 3) == UAM_OK, "load at 0x%x", (unsigned)a);
    return a + 3;
}

static uint64_t xtensa_work(int idx)
{
    uam_machine *m = tm_new(&uam_isa_xtensa);
    CHECK(m, "xtensa: init");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", XT_RAM, 1u << 20) == UAM_OK, "xtensa: ram");
    jit_on(m);
    tm_seal_at(m, XT_CODE);
    const uam_xtensa_config *cfg = uam_xtensa_config_of(uam_machine_hart(m, 0));
    for (unsigned v = 0; v < UAM_XT_VEC__COUNT; v++) {
        const uint32_t a = cfg->vecbase + cfg->vec[v];
        xt_put(m, a, XT_J(a, a));
    }
    uint32_t a = XT_CODE;
    a = xt_put(m, a, XT_ADDI(2, 2, 1 + idx));
    a = xt_put(m, a, XT_ADDI(3, 3, 5));
    a = xt_put(m, a, XT_ADD(4, 2, 3));
    xt_put(m, a, XT_J(a, XT_CODE));
    uam_machine_run(m, 300000);
    const uint64_t h = digest(m, 0xCBF29CE484222325ull);
    tm_free(m);
    return h;
}

/* ---- PowerPC: tlbie on two processors per machine ------------------------------- */

#define PPC_CODE 0x1000u

static const uam_isa *g_ppc = &uam_isa_ppc32;   /* the descriptor of the next machines */

static uam_machine *ppc_machine(int idx)
{
    uam_machine *m = tm_new(g_ppc);
    CHECK(m, "ppc: init");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1u << 20) == UAM_OK, "ppc: ram");
    CHECK(uam_machine_add_harts(m, g_ppc, 1) == UAM_OK, "ppc: a second processor");
    jit_on(m);
    for (uint32_t v = 0x100; v <= 0x1F00; v += 0x100)
        load(m, v, &(uint32_t){ 0x48000000u }, 1, true);   /* b . */
    const uint32_t p[] = {
        0x38630000u | (uint32_t)(1 + idx),   /* addi r3,r3,1+idx */
        0x7C001A64u,                         /* tlbie r3 */
        0x38840003u,                         /* addi r4,r4,3 */
        0x4BFFFFF4u,                         /* b PPC_CODE */
        0x48000000u,                         /* b . (PPC_CODE + 0x10) */
    };
    load(m, PPC_CODE, p, UAM_ARRAY_LEN(p), true);
    tm_seal_at(m, PPC_CODE);
    return m;
}

static uint64_t ppc_work(int idx)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (int round = 0; round < 10; round++) {
        uam_machine *m = ppc_machine(idx);
        uam_machine_run(m, 40000);
        h = digest(m, h);
        tm_free(m);
    }
    return h;
}

/* Translation changes of a processor: whole (xlate_gen) and of one page (xlate_pages). */
static uint64_t xlate_moves(const uam_cpu *cpu)
{
    return (uint64_t)cpu->xlate_gen + cpu->xlate_pages;
}

/* The invalidation reaches the machine's other processor (spinning, so nothing else
 * changes its translations) and no processor of another machine. */
static void test_ppc_broadcast(void)
{
    uam_machine *a = ppc_machine(0);
    uam_machine *b = ppc_machine(0);
    uam_cpu *a1 = uam_machine_cpu(a, 1);
    if (g_ppc == &uam_isa_ppc64)            /* processor 1 maps the pages named: slbmte r5,r6 */
        load(a, PPC_CODE + 0x10, (const uint32_t[]){ 0x7CA03324u, 0x48000000u }, 2, true);
    uam_ppc_set_gpr(uam_machine_hart(a, 1), 5, 0);
    uam_ppc_set_gpr(uam_machine_hart(a, 1), 6, 1u << 27);
    a1->pc = PPC_CODE + 0x10;
    const uint64_t a1_moves = xlate_moves(a1);
    const uint64_t b0_moves = xlate_moves(uam_machine_cpu(b, 0));
    const uint64_t b1_moves = xlate_moves(uam_machine_cpu(b, 1));
    uam_machine_run(a, 20000);        /* turns of both */
    CHECK(xlate_moves(a1) != a1_moves, "ppc: tlbie on processor 0 reaches processor 1");
    CHECK(xlate_moves(uam_machine_cpu(b, 0)) == b0_moves && xlate_moves(uam_machine_cpu(b, 1)) == b1_moves,
          "ppc: tlbie stays in its machine");
    tm_free(a);
    tm_free(b);
}

/* ---- an RV32 machine: heaps, rules, the monitor ------------------------------------ */

enum { RZ = 0, RA0 = 10, RT5 = 30 };
static uint32_t RV_ADDI(unsigned rd, unsigned rs1, int32_t imm)
{
    return ((uint32_t)imm & 0xFFF) << 20 | rs1 << 15 | rd << 7 | 0x13;
}
static uint32_t RV_J(uint32_t at, uint32_t to)
{
    uint32_t o = to - at;
    return (o >> 20 & 1) << 31 | (o >> 1 & 0x3FF) << 21 | (o >> 11 & 1) << 20
         | (o >> 12 & 0xFF) << 12 | 0x6F;
}

/* 00 addi a0,a0,1+idx; 04 addi t5,t5,3; 08 j 0 */
static uam_machine *rv_machine(int idx)
{
    uam_machine *m = tm_new(&uam_isa_rv32);
    CHECK(m, "rv32: init");
    CHECK(uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1u << 20) == UAM_OK, "rv32: ram");
    const uint32_t p[] = { RV_ADDI(RA0, RA0, 1 + idx), RV_ADDI(RT5, RT5, 3), RV_J(8, 0) };
    load(m, 0, p, UAM_ARRAY_LEN(p), false);
    jit_on(m);
    tm_seal_at(m, 0);
    return m;

}

#define ARENA      0x10000u
#define ARENA_SIZE 0x4000u

static uint64_t heap_work(int idx)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (int round = 0; round < 200; round++) {
        uam_machine *m = rv_machine(idx);
        uam_heap_opts o = UAM_HEAP_OPTS_INIT;
        o.base = ARENA;
        o.size = ARENA_SIZE;
        o.phys = true;
        char err[256];
        uam_instrument *hp = uam_heap_create(m, idx ? "one" : "zero", NULL, &o, err, sizeof(err));
        CHECK(hp != NULL, "heap: create: %s", err);
        if (!hp) {
            tm_free(m);
            continue;
        }
        uint64_t blk[8];
        for (unsigned i = 0; i < 8; i++) {
            blk[i] = uam_heap_alloc(hp, 16 + 8 * i + (uint64_t)idx, 0, i);
            CHECK(blk[i] != 0, "heap: alloc");
            CHECK(uam_bus_write(uam_machine_bus(m), blk[i], 4, 0, i) == UAM_OK, "heap: store into a block");
        }
        for (unsigned i = 0; i < 8; i += 2)
            CHECK(uam_heap_free(hp, blk[i], 100 + i), "heap: free");
        const unsigned n = uam_machine_ninstruments(m);
        CHECK(n == 1 && uam_machine_instrument_at(m, 0) == hp,
              "heap: the machine has %u instruments, not its heap", n);
        uam_heap_stats st;
        uam_heap_get_stats(hp, &st);
        h = fnv(h, &st, sizeof(st));
        h = fnv(h, blk, sizeof(blk));
        uam_instrument_remove(hp);
        CHECK(uam_machine_ninstruments(m) == 0, "heap: gone from its machine");
        tm_free(m);
    }
    return h;
}

static uint64_t rules_work(int idx)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (int round = 0; round < 100; round++) {
        uam_machine *m = rv_machine(idx);
        uam_instrument *rs = uam_rules_create(m, "threads", NULL);
        CHECK(rs != NULL, "rules: set");
        if (!rs) {
            tm_free(m);
            continue;
        }
        FILE *out = tmpfile();
        CHECK(out != NULL, "rules: tmpfile");
        if (out)
            uam_rules_set_log(rs, out);
        static const char *const text[] = {
            "pc=0x4,name=l,log a0 t5 a0+t5 a0*2+t5 [p:0x0]:4 [p:0x4]:2 pc",
            "pc=0x8,count=3,name=d,dump p:0x0 12,dump p:0x4 2*4",
            "pc=0x0,name=c,if a0>0x20,log a0 t5 a0-t5",
        };
        char err[256];
        for (size_t i = 0; i < UAM_ARRAY_LEN(text); i++)
            CHECK(uam_rules_add(rs, text[i], err, sizeof(err)) >= 0, "rules: '%s': %s", text[i], err);
        uam_machine_run(m, 600);
        if (out) {
            char buf[65536];
            rewind(out);
            const size_t n = fread(buf, 1, sizeof(buf), out);
            CHECK(n > 0 && n < sizeof(buf), "rules: %zu bytes of log", n);
            h = fnv(h, buf, n);
            fclose(out);
        }
        h = digest(m, h);
        tm_free(m);
    }
    return h;
}

static void whoami(uam_monitor_call *c, void *ctx)
{
    uam_monitor_print(c, "machine %d", *(const int *)ctx);
}

static uint64_t monitor_work(int idx)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (int round = 0; round < 100; round++) {
        uam_machine *m = rv_machine(idx);
        uam_host *host = uam_host_create();
        CHECK(host != NULL, "monitor: host");
        CHECK(uam_monitor_offer_command(m, "whoami", "", "which machine", 0, whoami, &idx) == UAM_OK,
              "monitor: offer");
        CHECK(uam_monitor_offer_command(m, idx ? "only-one" : "only-zero", "", "", 0, whoami, &idx)
              == UAM_OK, "monitor: offer");
        uam_monitor *mon = host ? uam_monitor_create(m, host, NULL) : NULL;
        CHECK(mon != NULL, "monitor: create");
        if (mon) {
            char *out = NULL;
            CHECK(uam_monitor_execute(mon, "whoami", &out) == UAM_OK, "monitor: whoami");
            char want[32];
            snprintf(want, sizeof(want), "machine %d", idx);
            CHECK(out && strstr(out, want), "monitor: whoami answered '%s'", out ? out : "");
            h = fnv(h, out ? out : "", out ? strlen(out) : 0);
            free(out);
            out = NULL;
            CHECK(uam_monitor_execute(mon, idx ? "only-zero" : "only-one", &out) != UAM_OK,
                  "monitor: another machine's command");
            free(out);
            uam_monitor_destroy(mon);
        }
        uam_host_destroy(host);
        tm_free(m);
    }
    return h;
}

/* ---- UDP backends -------------------------------------------------------------- */

typedef struct rx_check {
    int      idx;
    unsigned got, bad;
    uint64_t h;
} rx_check;

static size_t frame_len(unsigned seq) { return 60 + (seq * 37u) % 1400u; }
static uint8_t frame_byte(int idx, unsigned seq, size_t i)
{
    return (uint8_t)(idx * 101 + seq * 7 + i);
}

static bool rx_can(void *ctx) { (void)ctx; return true; }
static void rx_frame(void *ctx, const uint8_t *f, size_t len)
{
    rx_check *r = ctx;
    const unsigned seq = r->got++;
    bool ok = len == frame_len(seq);
    for (size_t i = 0; ok && i < len; i++)
        ok = f[i] == frame_byte(r->idx, seq, i);
    r->bad += !ok;
    r->h = fnv(r->h, f, len);
}

static uint64_t udp_work(int idx)
{
    rx_check r = { .idx = idx, .h = 0xCBF29CE484222325ull };
    int tx = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t al = sizeof(a);
    CHECK(tx >= 0 && bind(tx, (struct sockaddr *)&a, sizeof(a)) == 0
          && getsockname(tx, (struct sockaddr *)&a, &al) == 0, "udp: sender socket");
    uam_world *w = uam_world_new();   /* each thread's own */
    uam_netdev *nd = w ? uam_netdev_udp_create(w, "udp", 0, "127.0.0.1", ntohs(a.sin_port)) : NULL;
    CHECK(nd != NULL, "udp: backend");
    if (tx < 0 || !nd) {
        if (tx >= 0)
            close(tx);
        uam_world_free(w);
        return 0;
    }
    uam_netdev_set_frontend(nd, rx_can, rx_frame, NULL, &r);
    struct sockaddr_in to = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    al = sizeof(to);
    CHECK(getsockname(uam_netdev_fd(nd), (struct sockaddr *)&to, &al) == 0, "udp: backend port");
    to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    uint8_t f[1500];
    unsigned sent = 0;
    for (int burst = 0; burst < 100; burst++) {
        for (int k = 0; k < 8; k++, sent++) {
            const size_t len = frame_len(sent);
            for (size_t i = 0; i < len; i++)
                f[i] = frame_byte(idx, sent, i);
            CHECK(sendto(tx, f, len, 0, (struct sockaddr *)&to, sizeof(to)) == (ssize_t)len, "udp: send");
        }
        for (int tries = 0; r.got < sent && tries < 200; tries++) {
            struct pollfd p = { .fd = uam_netdev_fd(nd), .events = POLLIN };
            poll(&p, 1, 10);
            uam_netdev_poll(nd);
        }
    }
    CHECK(r.got == sent && r.bad == 0, "udp: %u of %u frames, %u with wrong bytes", r.got, sent, r.bad);
    uam_world_free(w);   /* the backend with it */
    close(tx);
    return r.h;
}

/* ---- the log: two machines logging at once ------------------------------------------ */

typedef struct log_ctx {
    int      idx;
    unsigned n;
} log_ctx;

/* Every fifth line is longer than the log's own buffer (built again in one that fits). */
static int log_pad(unsigned seq) { return seq % 5 == 4 ? 900 : 10 + (int)(seq % 50); }

/* What pads machine idx's lines: its own letter (filled in by main, before any thread). */
static char g_fill[2][1000];

static const char *log_fill(int idx) { return g_fill[idx]; }

static uam_hook_action log_hook(void *ctx, uam_cpu *cpu, uint64_t pc)
{
    log_ctx *l = ctx;
    (void)cpu;
    (void)pc;
    uam_log(UAM_LOG_WARN, "threads", "machine %d line %u %.*s", l->idx, l->n, log_pad(l->n),
            log_fill(l->idx));
    l->n++;
    return UAM_HOOK_CONTINUE;
}

#define LOG_ROUNDS 300u
static atomic_uint g_log_lines;   /* what one run of log_work logs */

static uint64_t log_work(int idx)
{
    uam_machine *m = rv_machine(idx);
    log_ctx l = { .idx = idx };
    CHECK(uam_machine_add_pc_hook(m, 4, log_hook, &l) == UAM_OK, "log: hook");
    uam_machine_run(m, 3 * LOG_ROUNDS);
    const uint64_t h = digest(m, fnv(0xCBF29CE484222325ull, &l.n, sizeof(l.n)));
    atomic_store(&g_log_lines, l.n);
    tm_free(m);
    return h;
}

/* The pair with stderr captured; then every captured line must be one whole line of one
 * machine, and each machine's lines in its own order, twice over (on two threads, then
 * alone). */
static void test_log_lines(const char *what)
{
    FILE *cap = tmpfile();
    CHECK(cap != NULL, "%s: tmpfile", what);
    if (!cap)
        return;
    const bool stamp = uam_log_get_stamp();
    uam_log_set_stamp(true);
    fflush(stderr);
    const int saved = dup(STDERR_FILENO);
    dup2(fileno(cap), STDERR_FILENO);
    pair(what, log_work);
    fflush(stderr);
    dup2(saved, STDERR_FILENO);
    close(saved);
    uam_log_set_stamp(stamp);

    const unsigned per_run = atomic_load(&g_log_lines);
    unsigned seen[2] = { 0, 0 }, bad = 0;
    static char line[4096];
    rewind(cap);
    while (fgets(line, sizeof(line), cap)) {
        unsigned long long ic;
        int mi, off = -1;
        unsigned seq;
        const size_t len = strlen(line);
        if (sscanf(line, "@%llu [warn] threads: machine %d line %u %n", &ic, &mi, &seq, &off) != 3
            || off < 0 || (mi != 0 && mi != 1) || len == 0 || line[len - 1] != '\n') {
            if (bad++ < 3)
                fprintf(stderr, "%s: not a whole line: %.120s\n", what, line);
            continue;
        }
        const int pad = log_pad(seq);
        bool ok = seq == seen[mi] % per_run && (size_t)off + (size_t)pad + 1 == len;
        for (int i = 0; ok && i < pad; i++)
            ok = line[off + i] == log_fill(mi)[0];
        if (!ok && bad++ < 3)
            fprintf(stderr, "%s: machine %d line %u out of place or broken: %.120s\n", what, mi,
                    seq, line);
        seen[mi]++;
    }
    fclose(cap);
    CHECK(per_run >= LOG_ROUNDS - 1, "%s: %u lines a run", what, per_run);
    CHECK(bad == 0, "%s: %u broken or misplaced lines", what, bad);
    CHECK(seen[0] == 2 * per_run && seen[1] == 2 * per_run,
          "%s: %u and %u lines, not %u each", what, seen[0], seen[1], 2 * per_run);
}

/* ---- worlds sealed and freed at once ------------------------------------------------ */

static uint64_t seal_work(int idx)
{
    uint64_t h = 0xCBF29CE484222325ull;
    for (int round = 0; round < 300; round++) {
        uam_machine *m = rv_machine(idx);
        CHECK(m && uam_world_sealed(uam_machine_world(m)), "seal: sealed");
        uam_machine_run(m, 30);
        h = digest(m, h);
        tm_free(m);
    }
    return h;
}

/* ---- the board registry ---------------------------------------------------------------- */

static uam_status no_build(uam_world *w, const uam_board_config *cfg)
{
    (void)w;
    (void)cfg;
    return UAM_ERR_INVALID;
}

static const uam_board threads_board = { "threads-test", "a board no world builds", no_build };

static void test_registry(void)
{
    /* A world that is not sealed, and one whose sealing was refused, hold nothing back. */
    uam_machine *open = tm_new(&uam_isa_rv32);
    uam_world *refused = uam_world_new();
    CHECK(refused && uam_machine_new(refused, "main"), "registry: a machine without a hart");
    CHECK(refused && uam_world_seal(refused) != UAM_OK, "registry: its sealing is refused");
    CHECK(uam_board_register(&threads_board) == UAM_OK, "registry: registered");

    uam_machine *m = rv_machine(0);   /* sealed and alive */
    CHECK(uam_board_register(&threads_board) == UAM_ERR_SEALED,
          "registry: a registration with a sealed world alive is refused");
    uam_machine *m2 = rv_machine(1);
    tm_free(m);
    CHECK(uam_board_register(&threads_board) == UAM_ERR_SEALED, "registry: one sealed world left");
    tm_free(m2);
    CHECK(uam_board_register(&threads_board) == UAM_OK, "registry: none sealed alive: replaced");
    CHECK(uam_board_find("threads-test") == &threads_board, "registry: found");
    uam_world_free(refused);
    tm_free(open);
}

/* ---- the raw terminal ------------------------------------------------------------------ */

static pthread_barrier_t g_raw_start;

static void *raw_worker(void *arg)
{
    uam_world **w = arg;
    *w = uam_world_new();
    pthread_barrier_wait(&g_raw_start);
    if (!uam_chardev_stdio_create(*w, "console", UAM_STDIO_RAW)) {
        uam_world_free(*w);
        *w = NULL;
    }
    return NULL;
}

/* stdin on a pseudo-terminal: one stdio backend has it raw at a time. */
static void test_raw_terminal(void)
{
    const int master = posix_openpt(O_RDWR | O_NOCTTY);
    const char *path = master >= 0 && grantpt(master) == 0 && unlockpt(master) == 0
                       ? ptsname(master) : NULL;
    const int slave = path ? open(path, O_RDWR | O_NOCTTY) : -1;
    CHECK(slave >= 0, "raw: a pseudo-terminal");
    if (slave < 0) {
        if (master >= 0)
            close(master);
        return;
    }
    const int saved = dup(STDIN_FILENO);
    dup2(slave, STDIN_FILENO);

    uam_world *a = uam_world_new(), *b = uam_world_new();
    CHECK(uam_chardev_stdio_create(a, "console", UAM_STDIO_RAW) != NULL, "raw: the first owner");
    CHECK(uam_chardev_stdio_create(b, "console", UAM_STDIO_RAW) == NULL, "raw: a second owner is refused");
    CHECK(uam_world_find(b, "/console") == NULL, "raw: the refused backend is not in its world");
    CHECK(uam_chardev_stdio_create(b, "out", UAM_STDIO_OUTPUT) != NULL, "raw: output only is not refused");
    uam_world_free(a);
    CHECK(uam_chardev_stdio_create(b, "console", UAM_STDIO_RAW) != NULL, "raw: the owner gone, taken again");
    uam_world_free(b);

    /* Two threads asking at once: one owner. */
    for (int round = 0; round < 50; round++) {
        uam_world *w[2] = { NULL, NULL };
        pthread_t t[2];
        pthread_barrier_init(&g_raw_start, NULL, 2);
        for (int i = 0; i < 2; i++)
            pthread_create(&t[i], NULL, raw_worker, &w[i]);
        for (int i = 0; i < 2; i++)
            pthread_join(t[i], NULL);
        pthread_barrier_destroy(&g_raw_start);
        CHECK((w[0] != NULL) + (w[1] != NULL) == 1, "raw: %d owners at once in round %d",
              (w[0] != NULL) + (w[1] != NULL), round);
        uam_world_free(w[0]);
        uam_world_free(w[1]);
    }

    dup2(saved, STDIN_FILENO);
    close(saved);
    close(slave);
    close(master);
}

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    memset(g_fill[0], 'a', sizeof(g_fill[0]));
    memset(g_fill[1], 'b', sizeof(g_fill[1]));
    /* First: no Xtensa instruction has been decoded in this process yet. */
    pair("xtensa", xtensa_work);
    pair("ppc", ppc_work);
    test_ppc_broadcast();
    g_ppc = &uam_isa_ppc64;
    pair("ppc64", ppc_work);
    test_ppc_broadcast();
    g_ppc = &uam_isa_ppc32;
    pair("heap", heap_work);
    pair("rules", rules_work);
    pair("monitor", monitor_work);
    pair("udp", udp_work);
    test_log_lines("log");
    pair("seal", seal_work);
    test_registry();
    test_raw_terminal();
    /* The parts that run guest code, again under the JIT (where the host has one). */
    uam_machine *probe = rv_machine(0);
    g_jit = uam_machine_set_jit(probe, true);
    tm_free(probe);
    if (g_jit) {
        pair("xtensa jit", xtensa_work);
        pair("ppc jit", ppc_work);
        test_ppc_broadcast();
        g_ppc = &uam_isa_ppc64;
        pair("ppc64 jit", ppc_work);
        test_ppc_broadcast();
        g_ppc = &uam_isa_ppc32;
        pair("rules jit", rules_work);
        test_log_lines("log jit");
        pair("seal jit", seal_work);
    }
    printf("test_threads: %d checks, %d failed%s\n", atomic_load(&n_checks), atomic_load(&n_failed),
           g_jit ? "" : " (no JIT on this host)");
    return atomic_load(&n_failed) ? 1 : 0;
}
