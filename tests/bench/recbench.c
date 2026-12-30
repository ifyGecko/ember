/*
 * recbench.c - What a recorder costs per entry, and a replayer per entry (uam/record.h,
 * REDESIGN 23.8; stage B1's bar: at most 30 ns an entry placed, nothing unplaced).
 *
 * A sealed machine of one 6502 hart (which never runs) with a device that takes a chardev
 * and accepts every byte. Each iteration puts one byte into the stream at the machine's time
 * now, then moves the machine's time one tick on and fires what is due, as the run loop does
 * between two host polls:
 *
 *   plain    no recorder: the byte enters at once (the stream as every run has it)
 *   record   a recorder watching the stream: the byte is kept, its timer armed for the next
 *            tick, where it enters and is written to the log (/dev/null, or --log FILE)
 *   replay   the log `record` wrote, replayed: per entry its timer fires, the byte enters,
 *            the next entry's timer is armed (the iteration puts nothing in)
 *
 * The cost of an entry is the row's time less `plain`'s (the stream entry and the tick are in
 * both). Each row is timed --runs times over N entries; the best run is printed in
 * nanoseconds an entry, the spread (worst less best, in percent of the best) beside it.
 *
 * With --message BYTES the entry is a message of that payload a hub sends a link node's port
 * (uam/link.h, REDESIGN 25.7), in three rows for a hub that keeps no time (`free`: at once) and
 * three for one of exact time (`exact`: due the next tick, all time granted): recorded at the
 * node's gate, replayed from the log with no hub.
 *
 * With --tool the entry is one event of an input stream (uam/input.h): `plain` puts it into the
 * stream as a source does, `tool` enters it as a tool does (uam_input_enter: at the next tick, by
 * a timer), `record` the same under a recorder, `replay` that log (REDESIGN 26.9).
 *
 *   taskset -c 4 build/tests/recbench [--runs N] [--entries N] [--message BYTES | --tool]
 *                                     [--log FILE]
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "uam/chardev.h"
#include "uam/device.h"
#include "uam/host.h"
#include "uam/input.h"
#include "uam/isa/m6502.h"
#include "uam/link.h"
#include "uam/machine_core.h"
#include "uam/record.h"
#include "uam/sched.h"
#include "uam/world.h"

typedef struct sink {
    uam_device   dev;
    uam_chardev *cd;
    uam_input   *in;       /* --tool */
    uint64_t     got;
} sink;

static size_t sink_can(void *ctx) { (void)ctx; return 4096; }
static void sink_rx(void *ctx, const uint8_t *b, size_t n) { (void)b; ((sink *)ctx)->got += n; }

static void sink_ev(void *ctx, const uam_input_event *ev, size_t n)
{
    (void)ev;
    ((sink *)ctx)->got += n;
}

static void sink_seal(uam_brick *b)
{
    sink *s = UAM_CONTAINER_OF(uam_device_of(b), sink, dev);
    uam_chardev_set_frontend(s->cd, sink_can, sink_rx, s);
    if (s->in)
        uam_input_set_frontend(s->in, NULL, sink_ev, s);
}

static void sink_destroy(uam_brick *b)
{
    sink *s = UAM_CONTAINER_OF(uam_device_of(b), sink, dev);
    uam_chardev_set_frontend(s->cd, NULL, NULL, NULL);
    if (s->in)
        uam_input_set_frontend(s->in, NULL, NULL, NULL);
}

static uam_status sink_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)d; (void)off; (void)size;
    *val = 0;
    return UAM_OK;
}

static uam_status sink_write(uam_device *d, uint64_t off, unsigned size, uint64_t val)
{
    (void)d; (void)off; (void)size; (void)val;
    return UAM_OK;
}

static const uam_device_ops sink_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "bench,sink", .seal = sink_seal,
               .flags = UAM_BRICK_STATELESS,
               .destroy = sink_destroy },
    .read = sink_read, .write = sink_write,
};

typedef enum { PLAIN, RECORD, REPLAY, TOOL, N_MODES } mode;
static const char *const mode_name[] = { "plain", "record", "replay", "tool" };

static bool tool;              /* --tool */

static long payload = -1;      /* --message */
static uam_link_sync sync_of;

static bool hub_send(void *ctx, unsigned at, const uam_link_msg *m)
{
    (void)ctx; (void)at; (void)m;
    return true;
}
static void hub_report(void *ctx, uint64_t reached, uint64_t quiet, uint64_t received)
{
    (void)ctx; (void)reached; (void)quiet; (void)received;
}
static const uam_link_transport hub_ops = { .type = "bench", .send = hub_send,
                                            .report = hub_report };
static bool msg_can(void *ctx) { (void)ctx; return true; }
static void msg_rx(void *ctx, const uam_link_msg *m) { (void)m; ((sink *)ctx)->got++; }

typedef struct rig {
    uam_world   *w;
    uam_machine *m;
    sink        *s;
    uam_chardev *cd;
    uam_link_node *n;
} rig;

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static bool make(rig *g, mode md, const char *log)
{
    g->w = uam_world_new();
    g->m = uam_machine_new(g->w, "main");
    uam_hart *h = uam_machine_add_hart(g->m, "hart0", &uam_isa_m6502);
    if (!h || uam_m6502_configure(h, &uam_m6502_nmos) != UAM_OK)
        return false;
    g->cd = uam_chardev_open(g->w, "tty", "null");
    g->s = uam_device_new(g->m, "sink", sizeof(sink), &sink_ops);
    if (!g->cd || !g->s)
        return false;
    g->s->cd = g->cd;
    if (tool && !(g->s->in = uam_input_tool_open(g->w, "input")))
        return false;
    uam_recorder *r = md == RECORD ? uam_world_add_recorder(g->w, "rec", log) : NULL;
    uam_replayer *p = md == REPLAY ? uam_world_add_replayer(g->w, "rep", log) : NULL;
    if (payload >= 0) {
        g->n = uam_link_node_create("n0");
        uam_link_port *lp = uam_link_node_add_port(g->n, "p0", "b", 1000);
        uam_link_port_set_frontend(lp, msg_can, msg_rx, NULL, g->s);
        if (uam_link_node_bind(g->n, g->m, 1000000000u) != UAM_OK)
            return false;
        if (p && uam_replayer_connect(p, g->n) != UAM_OK)
            return false;
        if (!p) {
            uam_link_node_set_sync(g->n, sync_of, UAM_LINK_UNIT_HZ);
            uam_link_node_set_transport(g->n, &hub_ops, NULL);
            uam_link_node_grant(g->n, UAM_LINK_NEVER);
        }
    }
    if ((md == RECORD && !r) || (md == REPLAY && !p) || uam_world_seal(g->w) != UAM_OK)
        return false;
    if (r && (uam_recorder_watch(r, tool ? &g->s->in->backend : &g->cd->backend) != UAM_OK
              || uam_recorder_begin(r, UAM_RECORD_POWER_ON) != UAM_OK))
        return false;
    char why[256];
    if (p && uam_replayer_begin(p, UAM_RECORD_POWER_ON, why, sizeof(why)) != UAM_OK) {
        fprintf(stderr, "recbench: replay refused: %s\n", why);
        return false;
    }
    return true;
}

/* N entries: ns an entry. */
static double run(mode md, long n, const char *log)
{
    rig g = { 0 };
    if (!make(&g, md, log)) {
        fprintf(stderr, "recbench: cannot set up %s\n", mode_name[md]);
        exit(1);
    }
    uam_sched *sc = &g.m->sched;
    uam_backend *b = &g.cd->backend;
    const uint8_t c = 'x';
    static uint8_t data[65536];
    uam_link_msg msg = { .src = 1, .len = (uint32_t)(payload > 0 ? payload : 0), .data = data };
    const uam_input_event ev = { 0, UAM_INPUT_KEY, UAM_KEY_A, 1 };
    uint8_t evb[UAM_INPUT_EVENT_SIZE];
    uam_input_encode(&ev, 1, evb);
    const double t0 = now_s();
    for (long i = 0; i < n; i++) {
        if (g.n && md != REPLAY) {
            msg.time = (uam_sched_now(sc) + 1) * 1000;   /* a tick is 1000 units */
            uam_link_node_input(g.n, 0, &msg);
        } else if (tool && md == PLAIN)
            uam_stream_input(&g.s->in->backend, uam_sched_now(sc), evb, sizeof(evb));
        else if (tool && md != REPLAY)
            uam_input_enter(g.s->in, &ev, 1, NULL);
        else if (md != REPLAY)
            uam_stream_input(b, uam_sched_now(sc), &c, 1);
        uam_sched_skip_to(sc, uam_sched_now(sc) + 1);
        uam_sched_run_due(sc);
    }
    if (g.n && md == RECORD) {
        uam_sched_skip_to(sc, uam_sched_now(sc) + 1);
        uam_sched_run_due(sc);
    }
    const double t1 = now_s();
    if ((long)g.s->got != n) {
        fprintf(stderr, "recbench: %s: %llu of %ld entered\n", mode_name[md],
                (unsigned long long)g.s->got, n);
        exit(1);
    }
    if (md == RECORD) {
        /* The closing record, as the end of a run writes it. */
        uam_recorder_end((uam_recorder *)(void *)uam_world_find(g.w, "/rec"));
    }
    uam_world_free(g.w);
    if (g.n)
        uam_link_node_destroy(g.n);
    return (t1 - t0) * 1e9 / (double)n;
}

static void rows(const char *what, int runs, long n, const char *log)
{
    double best[N_MODES], worst[N_MODES];
    const int last = tool ? TOOL : REPLAY;
    for (int md = PLAIN; md <= last; md++) {
        best[md] = 1e30;
        worst[md] = 0;
    }
    for (int k = 0; k < runs; k++)
        for (int md = PLAIN; md <= last; md++) {
            const double t = run((mode)md, n, log);
            best[md] = t < best[md] ? t : best[md];
            worst[md] = t > worst[md] ? t : worst[md];
        }
    for (int md = PLAIN; md <= last; md++)
        printf("%s%s\t%.2f ns/entry\tspread %.0f%%\t%s\n", what, mode_name[md], best[md],
               100.0 * (worst[md] - best[md]) / best[md],
               md == PLAIN ? "(the stream entry and the tick)" : "");
    printf("%srecord\t%.2f ns/entry over plain\n", what, best[RECORD] - best[PLAIN]);
    printf("%sreplay\t%.2f ns/entry over plain\n", what, best[REPLAY] - best[PLAIN]);
    if (tool)
        printf("%stool\t%.2f ns/entry over plain\n", what, best[TOOL] - best[PLAIN]);
}

int main(int argc, char **argv)
{
    int runs = 7;
    long n = 2000000;
    const char *log = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--runs") && i + 1 < argc)
            runs = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--entries") && i + 1 < argc)
            n = atol(argv[++i]);
        else if (!strcmp(argv[i], "--message") && i + 1 < argc)
            payload = atol(argv[++i]);
        else if (!strcmp(argv[i], "--tool"))
            tool = true;
        else if (!strcmp(argv[i], "--log") && i + 1 < argc)
            log = argv[++i];
        else {
            fprintf(stderr, "usage: recbench [--runs N] [--entries N] [--message BYTES | --tool] "
                    "[--log FILE]\n");
            return 2;
        }
    }
    if (tool && payload >= 0) {
        fprintf(stderr, "recbench: --message or --tool, not both\n");
        return 2;
    }
    if (payload > 65536) {
        fprintf(stderr, "recbench: a message of at most 65536 bytes\n");
        return 2;
    }
    char tmp[64] = "";
    if (!log) {
        snprintf(tmp, sizeof(tmp), "/tmp/recbench.XXXXXX");
        int fd = mkstemp(tmp);
        if (fd < 0) {
            perror("mkstemp");
            return 1;
        }
        close(fd);
        log = tmp;
    }
    uam_log_set_threshold(UAM_LOG_ERROR);
    if (payload < 0)
        rows(tool ? "event " : "", runs, n, log);
    else
        for (sync_of = UAM_LINK_FREE; sync_of <= UAM_LINK_EXACT; sync_of += UAM_LINK_EXACT)
            rows(sync_of == UAM_LINK_FREE ? "free " : "exact ", runs, n, log);
    if (tmp[0])
        unlink(tmp);
    return 0;
}
