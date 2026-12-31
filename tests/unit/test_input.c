/*
 * test_input.c - Input streams (uam/input.h, REDESIGN 23.9; stage B5): the class, the
 * events' encoding, the scripted input file, the 8042's glue, recording and replaying.
 *
 * The encoding: a fixed list of events encodes to fixed bytes (so a host of another byte
 * order is held to them) and decodes back; decoding stops at an event of no kind and at
 * the bytes of part of one, and a stream takes no more than the whole events before them.
 * ember's key names: each code has one, and the name gives the code back.
 *
 * The script: a test device ("keyrec") takes the stream and keeps every event with its
 * time; it prints a prompt to its console at a time of its own timer. A script of every
 * form (expect, wait with and without units, at, down, up, press, type, button, click,
 * move, wheel, axis, device) gives the events at the times the grammar says, the same in
 * two runs, on the interpreter and the JIT, and in a world of two on the turn and the
 * threaded runner; each refusal names the file, the line and what is wrong. A snapshot taken mid-script restores to the same state, in the machine and
 * in a fresh world, and the run goes on to the uncut run's state; a script that differs is
 * refused by the restore; a snapshot without the script's record leaves it where it was,
 * its wait armed again.
 *
 * The 8042 (rv32-test -o kbd=1, tests/firmware/kbdtest.c, argv[1]): a guest reads the
 * script's keys as set-1 scan codes and the pointer's events as mouse reports, on the
 * interpreter and the JIT, the console's output and the state the same.
 *
 * Recording: a live test source (events at host-chosen polls, a burst larger than the
 * queue among them) under a recorder, its frontend taking a few events at a time; the
 * replay gives the recording's digests at every pause point, for one machine and a world of
 * two on the turn runner, the world of two replayed on the threaded runner too. A recorder
 * names the scripted input file in its log by its spec and digest; a replay with another
 * script is refused. Refusals: a watch of no script, of a begun one, of a console opened
 * after the stream; UAM_NEED_DETERMINISTIC takes the script and refuses the live source.
 *
 * Events from tools: an event line parsed alone gives the script's events; a session entered
 * from outside gives the same events at the same ticks with a recorder, without one and
 * replayed, the replay's state the recording's; what waits is in no snapshot and a restore drops it; a stream not
 * entered into changes nothing; every refusal. (Entered at any poll, on harts in rounds and
 * machines asleep: test_record.)
 */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "test_boards.h"
#include "test_machine.h"
#include "uam/boards.h"
#include "uam/host.h"
#include "uam/input.h"
#include "uam/isa/riscv.h"
#include "uam/loader.h"
#include "uam/record.h"
#include "uam/snapshot.h"
#include "uam/world.h"

static int n_checks, n_failed;
static const char *where = "";

#define CHECK(cond, ...) do {                                              \
        n_checks++;                                                        \
        if (!(cond)) {                                                     \
            n_failed++;                                                    \
            fprintf(stderr, "FAIL %s:%d (%s): ", __FILE__, __LINE__, where); \
            fprintf(stderr, __VA_ARGS__);                                  \
            fprintf(stderr, "\n");                                         \
        }                                                                  \
    } while (0)

#define ULL(x) ((unsigned long long)(x))

static uint64_t mix(uint64_t h, uint64_t v)
{
    h = (h ^ v) * UINT64_C(0x9E3779B97F4A7C15);
    return h ^ (h >> 29);
}

/* ---- the encoding ----------------------------------------------------------------------- */

static void test_encoding(void)
{
    where = "the encoding";
    static const uam_input_event ev[] = {
        { 0, UAM_INPUT_KEY, UAM_KEY_A, 1 },
        { 3, UAM_INPUT_BUTTON, 2, 0 },
        { 255, UAM_INPUT_MOTION, UAM_MOTION_Y, -5 },
        { 1, UAM_INPUT_AXIS, 65535, INT32_MIN },
        { 7, UAM_INPUT_KEY, UAM_KEY_KP_ENTER, 0x12345678 },
    };
    static const uint8_t want[] = {
        0x00, 0x01, 0x01, 0x00, 0x01, 0x00, 0x00, 0x00,
        0x03, 0x02, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xff, 0x03, 0x01, 0x00, 0xfb, 0xff, 0xff, 0xff,
        0x01, 0x04, 0xff, 0xff, 0x00, 0x00, 0x00, 0x80,
        0x07, 0x01, 0x69, 0x00, 0x78, 0x56, 0x34, 0x12,
    };
    enum { N = sizeof(ev) / sizeof(ev[0]) };
    uint8_t buf[N * UAM_INPUT_EVENT_SIZE + 16];
    CHECK(uam_input_encode(ev, N, buf) == sizeof(want), "the length");
    CHECK(!memcmp(buf, want, sizeof(want)), "the bytes (host-independent)");
    uam_input_event back[N + 2];
    CHECK(uam_input_decode(want, sizeof(want), back, N + 2) == N, "decoded whole");
    CHECK(!memcmp(back, ev, sizeof(ev)), "decoded back");
    CHECK(uam_input_decode(want, sizeof(want) - 1, back, N) == N - 1, "part of one: not taken");
    CHECK(uam_input_decode(want, sizeof(want), back, 2) == 2, "at most max");
    memcpy(buf, want, sizeof(want));
    buf[2 * UAM_INPUT_EVENT_SIZE + 1] = 0;   /* the third of no kind */
    CHECK(uam_input_decode(buf, sizeof(want), back, N) == 2, "stops at kind 0");
    buf[2 * UAM_INPUT_EVENT_SIZE + 1] = 5;
    CHECK(uam_input_decode(buf, sizeof(want), back, N) == 2, "stops at kind 5");

    where = "key names";
    unsigned named = 0;
    for (unsigned k = 1; k < UAM_KEY_COUNT; k++) {
        const char *n = uam_key_name(k);
        named += n != NULL;
        CHECK(n && uam_key_from_name(n) == (uam_key)k, "key %u (%s)", k, n ? n : "no name");
    }
    CHECK(named == UAM_KEY_COUNT - 1, "%u of %u keys named", named, UAM_KEY_COUNT - 1);
    CHECK(!uam_key_name(0) && !uam_key_name(UAM_KEY_COUNT), "no name for 0, COUNT");
    CHECK(uam_key_from_name("nokey") == UAM_KEY_NONE && !uam_key_from_name(NULL), "unknown");
    CHECK(UAM_KEY_Z == 26 && UAM_KEY_9 == 36 && UAM_KEY_F1 == 65 && UAM_KEY_KP_ENTER == 105,
          "the numbering");
}

/* ---- keyrec: a frontend that keeps every event with its time --------------------------- */

#define KEYREC_PROMPT_AT 3000u   /* its timer prints the prompt then */
#define KEYREC_LOG       96u
#define KEYREC_REFILL    50u     /* limited: 4 more events every this many ticks */

typedef struct rec_ev {
    uint64_t        time;
    uam_input_event ev;
} rec_ev;

typedef struct keyrec {
    uam_device   dev;
    uam_input   *in;
    uam_chardev *cd;        /* the console it prints its prompt to (NULL: none) */
    bool         limited;   /* takes 4 events a refill (else any number) */
    /* state */
    uint64_t     hash, count;
    uint32_t     budget;
    uam_timer    prompt, refill;
    /* not state: the first events, for a test to read */
    rec_ev       log[KEYREC_LOG];
    unsigned     n_log;
} keyrec;

static keyrec *keyrec_of(uam_brick *b) { return UAM_CONTAINER_OF(uam_device_of(b), keyrec, dev); }

static uam_clock *keyrec_clock(keyrec *k) { return uam_machine_clock(k->dev.brick.machine); }

static size_t keyrec_can(void *ctx)
{
    const keyrec *k = ctx;
    return k->budget;
}

static void keyrec_rx(void *ctx, const uam_input_event *ev, size_t n)
{
    keyrec *k = ctx;
    const uint64_t now = uam_clock_now(keyrec_clock(k));
    for (size_t i = 0; i < n; i++) {
        uint8_t e[UAM_INPUT_EVENT_SIZE];
        uam_input_encode(&ev[i], 1, e);
        uint64_t v = 0;
        memcpy(&v, e, sizeof(v));
        k->hash = mix(mix(k->hash, now), v);
        k->count++;
        if (k->n_log < KEYREC_LOG)
            k->log[k->n_log++] = (rec_ev){ now, ev[i] };
    }
    if (k->limited)
        k->budget -= (uint32_t)n;
}

static size_t keyrec_cd_can(void *ctx) { (void)ctx; return 0; }
static void keyrec_cd_rx(void *ctx, const uint8_t *b, size_t n) { (void)ctx; (void)b; (void)n; }

static void keyrec_prompt(void *ctx)
{
    keyrec *k = ctx;
    static const char text[] = "boot\r\nready> ";
    uam_chardev_write(k->cd, text, sizeof(text) - 1);
}

static void keyrec_refill(void *ctx)
{
    keyrec *k = ctx;
    if (k->budget < 16)
        k->budget += 4;
    uam_clock_arm(keyrec_clock(k), &k->refill, uam_clock_now(keyrec_clock(k)) + KEYREC_REFILL);
    uam_input_accept_input(k->in);
}

static void keyrec_seal(uam_brick *b)
{
    keyrec *k = keyrec_of(b);
    if (k->cd)
        uam_chardev_set_frontend(k->cd, keyrec_cd_can, keyrec_cd_rx, k);
    if (k->in)
        uam_input_set_frontend(k->in, k->limited ? keyrec_can : NULL, keyrec_rx, k);
}

static void keyrec_reset(uam_brick *b, uam_reset_kind kind)
{
    (void)kind;
    keyrec *k = keyrec_of(b);
    k->hash = k->count = 0;
    k->budget = k->limited ? 4 : 0;
    if (k->cd)
        uam_clock_arm(keyrec_clock(k), &k->prompt, KEYREC_PROMPT_AT);
    if (k->limited)
        uam_clock_arm(keyrec_clock(k), &k->refill, KEYREC_REFILL);
}

static void keyrec_destroy(uam_brick *b)
{
    keyrec *k = keyrec_of(b);
    if (k->in)
        uam_input_set_frontend(k->in, NULL, NULL, NULL);
}

static void keyrec_save(uam_brick *b, uam_state_writer *w)
{
    keyrec *k = keyrec_of(b);
    uam_state_put_u64(w, k->hash);
    uam_state_put_u64(w, k->count);
    uam_state_put_u32(w, k->budget);
    uam_state_put_timer(w, &k->prompt);
    uam_state_put_timer(w, &k->refill);
}

static void keyrec_restore(uam_brick *b, uam_state_reader *r)
{
    keyrec *k = keyrec_of(b);
    k->hash = uam_state_get_u64(r);
    k->count = uam_state_get_u64(r);
    k->budget = uam_state_get_u32(r);
    uam_state_get_timer(r, &k->prompt);
    uam_state_get_timer(r, &k->refill);
    k->n_log = 0;
}

static uam_status keyrec_read(uam_device *d, uint64_t off, unsigned size, uint64_t *val)
{
    (void)off; (void)size;
    *val = UAM_CONTAINER_OF(d, keyrec, dev)->count;
    return UAM_OK;
}

static const uam_device_ops keyrec_ops = {
    .brick = { .kind = UAM_KIND_DEVICE, .type = "test,keyrec", .seal = keyrec_seal,
               .reset = keyrec_reset, .destroy = keyrec_destroy, .save = keyrec_save,
               .restore = keyrec_restore },
    .read = keyrec_read,
};

/* A machine `name` of w: RAM with `j .`, a keyrec taking `in` and printing to `cd`. */
static uam_machine *spin_machine(uam_world *w, const char *name, uam_input *in, uam_chardev *cd,
                                 bool limited, bool jit, uint64_t hz, keyrec **out)
{
    uam_machine *m = uam_machine_new(w, name);
    if (!m || !uam_machine_add_hart(m, "hart0", &uam_isa_rv32))
        return NULL;
    if (hz)
        uam_clock_set_hz(uam_machine_clock(m), hz);
    uam_bus_map_ram(uam_machine_bus(m), "ram", 0, 1u << 12);
    static const uint32_t spin = 0x0000006Fu;   /* jal x0, 0 */
    memcpy(uam_bus_region(uam_machine_bus(m), "ram")->host, &spin, sizeof(spin));
    keyrec *k = uam_device_new(m, "keyrec", sizeof(keyrec), &keyrec_ops);
    if (!k)
        return NULL;
    k->in = in;
    k->cd = cd;
    k->limited = limited;
    uam_timer_init(&k->prompt, keyrec_prompt, k);
    uam_timer_init(&k->refill, keyrec_refill, k);
    uam_space_map_device(uam_machine_space(m), &k->dev, 0x10000, 0x10, NULL);
    uam_machine_set_reset_pc(m, 0);
    if (jit)
        uam_machine_set_jit(m, true);
    *out = k;
    return m;
}

static uint64_t digest_of_machine(uam_machine *m)
{
    uam_snapshot *s = NULL;
    if (uam_snapshot_take(m, &s) != UAM_OK)
        return 0;
    const uint64_t d = uam_snapshot_digest(s);
    uam_snapshot_free(s);
    return d;
}

static void run_until(uam_machine *m, uint64_t t)
{
    uam_machine_set_max_time(m, t);
    const uam_stop_reason why = uam_machine_run(m, 0);
    CHECK(why == UAM_STOP_TIME_LIMIT, "run to %llu: stopped by %s", ULL(t),
          uam_stop_reason_str(why));
}

/* ---- the script --------------------------------------------------------------------------- */

static const char every_form[] =
    "# every form\n"
    "\n"
    "expect ready>\\x20\n"
    "press a\n"
    "wait 100\n"
    "down left-shift b\r\n"
    "up b left-shift\n"
    "at 20000\n"
    "type A!\\n\n"
    "button 0 down\n"
    "move 3 -4\n"
    "wheel -1\n"
    "axis 7 -100\n"
    "device 2\n"
    "click 1\n"
    "wait 1us\n"
    "press f12\n"
    "wait 3 ns\n"
    "press g\n"
    "wait 1s\n"
    "press z\n";

#define K(dev, key, v)  { dev, UAM_INPUT_KEY, UAM_KEY_##key, v }
static const rec_ev every_want[] = {
    { 3000, K(0, A, 1) }, { 3000, K(0, A, 0) },
    { 3100, K(0, LEFT_SHIFT, 1) }, { 3100, K(0, B, 1) }, { 3100, K(0, B, 0) },
    { 3100, K(0, LEFT_SHIFT, 0) },
    { 20000, K(0, LEFT_SHIFT, 1) }, { 20000, K(0, A, 1) }, { 20000, K(0, A, 0) },
    { 20000, K(0, LEFT_SHIFT, 0) }, { 20000, K(0, LEFT_SHIFT, 1) }, { 20000, K(0, 1, 1) },
    { 20000, K(0, 1, 0) }, { 20000, K(0, LEFT_SHIFT, 0) }, { 20000, K(0, ENTER, 1) },
    { 20000, K(0, ENTER, 0) },
    { 20000, { 0, UAM_INPUT_BUTTON, 0, 1 } },
    { 20000, { 0, UAM_INPUT_MOTION, UAM_MOTION_X, 3 } },
    { 20000, { 0, UAM_INPUT_MOTION, UAM_MOTION_Y, -4 } },
    { 20000, { 0, UAM_INPUT_MOTION, UAM_MOTION_WHEEL, -1 } },
    { 20000, { 0, UAM_INPUT_AXIS, 7, -100 } },
    { 20000, { 2, UAM_INPUT_BUTTON, 1, 1 } }, { 20000, { 2, UAM_INPUT_BUTTON, 1, 0 } },
    { 20100, K(2, F12, 1) }, { 20100, K(2, F12, 0) },
    { 20101, K(2, G, 1) }, { 20101, K(2, G, 0) },
};
#undef K
enum { EVERY_N = sizeof(every_want) / sizeof(every_want[0]), EVERY_END = 40000 };

/* A world of one machine taking the script `text`, its prompt on "/console"; held: held from
 * before sealing. */
static uam_machine *script_machine(uam_world *w, const char *text, bool jit, bool held,
                                   uam_input **in, keyrec **k)
{
    char why[300] = "";
    uam_chardev *cd = uam_chardev_null_create(w, "console");
    *in = cd ? uam_input_script_create(w, "input", text, strlen(text), "t.txt", why,
                                       sizeof(why)) : NULL;
    CHECK(*in, "the script: %s", why);
    if (!*in)
        return NULL;
    CHECK(uam_input_script_watch(*in, cd) == UAM_OK, "the console watched");
    if (held)
        uam_input_hold(*in, true);
    uam_machine *m = spin_machine(w, "main", *in, cd, false, jit, 0, k);
    CHECK(m && uam_world_seal(w) == UAM_OK, "sealed");
    return m && uam_backend_taker(&(*in)->backend) ? m : NULL;
}

static void test_script_forms(bool jit)
{
    where = jit ? "every form, JIT" : "every form, interpreter";
    uint64_t hash[2] = { 0 }, state[2] = { 0 };
    for (unsigned run = 0; run < 2; run++) {
        uam_world *w = uam_world_new();
        uam_input *in;
        keyrec *k;
        uam_machine *m = script_machine(w, every_form, jit, false, &in, &k);
        if (!m) {
            uam_world_free(w);
            return;
        }
        run_until(m, EVERY_END);
        CHECK(k->n_log == EVERY_N, "%u events (want %u)", k->n_log, (unsigned)EVERY_N);
        for (unsigned i = 0; i < EVERY_N && i < k->n_log; i++)
            CHECK(k->log[i].time == every_want[i].time
                  && !memcmp(&k->log[i].ev, &every_want[i].ev, sizeof(uam_input_event)),
                  "event %u: time %llu dev %u kind %u code %u value %d (want %llu %u %u %u %d)",
                  i, ULL(k->log[i].time), k->log[i].ev.device, k->log[i].ev.kind,
                  k->log[i].ev.code, k->log[i].ev.value, ULL(every_want[i].time),
                  every_want[i].ev.device, every_want[i].ev.kind, every_want[i].ev.code,
                  every_want[i].ev.value);
        CHECK(uam_input_script_left(in) == 2, "the last wait and press left (%zu)",
              uam_input_script_left(in));
        /* the last wait: 1 s at the default 100 MHz */
        run_until(m, 20101 + UINT64_C(100000000) + 1);
        CHECK(k->n_log == EVERY_N + 2 && k->log[EVERY_N].time == 20101 + UINT64_C(100000000),
              "after a second: %u events, the last at %llu", k->n_log,
              ULL(k->log[k->n_log - 1].time));
        CHECK(uam_input_script_left(in) == 0, "ended");
        hash[run] = k->hash;
        state[run] = digest_of_machine(m);
        uam_world_free(w);
    }
    CHECK(hash[0] == hash[1] && state[0] == state[1], "two runs: the same events and state");
}

/* The interpreter and the JIT: the same events and state. */
static void test_script_backends(void)
{
    where = "interpreter and JIT";
    uint64_t hash[2], state[2];
    for (unsigned jit = 0; jit < 2; jit++) {
        uam_world *w = uam_world_new();
        uam_input *in;
        keyrec *k;
        uam_machine *m = script_machine(w, every_form, jit, false, &in, &k);
        if (!m) {
            uam_world_free(w);
            return;
        }
        run_until(m, EVERY_END);
        hash[jit] = k->hash;
        state[jit] = digest_of_machine(m);
        uam_world_free(w);
    }
    CHECK(hash[0] == hash[1] && state[0] == state[1], "the same events and state");
}

static void refused(const char *text, const char *want)
{
    char why[300] = "";
    uam_world *w = uam_world_new();
    uam_input *in = uam_input_script_create(w, "input", text, strlen(text), "t.txt", why,
                                            sizeof(why));
    CHECK(!in && strstr(why, want), "'%s': refused with '%s' (got '%s')", text, want, why);
    CHECK(!uam_world_find(w, "/input"), "'%s': nothing left open", text);
    uam_world_free(w);
}

static void test_script_refusals(void)
{
    where = "the script's refusals";
    refused("press a\nsend x\n", "t.txt:2: expected expect, wait, at, frame, on, poll, down, up, press, type");
    refused("waitx 5\n", "t.txt:1: expected expect, wait");
    refused("press\n", "t.txt:1: no key named");
    refused("press a nokey\n", "t.txt:1: no key is called 'nokey'");
    refused("type a\\xc3\n", "no key of a US layout types the character 0xc3");
    refused("button 1 sideways\n", "expected 'button N down' or 'button N up'");
    refused("button 70000 down\n", "expected 'button N down'");
    refused("click\n", "no button named");
    refused("click x\n", "expected 'click N...'");
    refused("move 1\n", "expected 'move DX DY'");
    refused("move 1 2 3\n", "expected 'move DX DY'");
    refused("move 1 99999999999\n", "expected 'move DX DY'");
    refused("wheel\n", "expected 'wheel D'");
    refused("axis 1\n", "expected 'axis N VALUE'");
    refused("device 256\n", "expected 'device N'");
    refused("wait\n", "t.txt:1: a time is N");
    refused("wait 5 min\n", "not '5 min'");
    refused("wait -5\n", "a time is N");
    refused("at 99999999999999999999\n", "past the horizon");
    char why[300] = "";
    uam_world *w = uam_world_new();
    CHECK(!uam_input_script_open(w, "input", "/nonexistent/keys.txt", why, sizeof(why))
          && strstr(why, "/nonexistent/keys.txt: cannot be read"), "a missing file: %s", why);
    /* The watch's refusals. */
    uam_input *a = uam_input_script_create(w, "a", "expect x\n", 9, "a", why, sizeof(why));
    uam_chardev *cd = uam_chardev_null_create(w, "console");
    CHECK(a && cd, "opened");
    if (a && cd) {
        CHECK(uam_input_script_watch(a, cd) == UAM_ERR_INVALID, "a console opened after");
        CHECK(uam_input_script_watch(a, NULL) == UAM_ERR_INVALID, "no console, an expect");
    }
    uam_input *b = uam_input_script_create(w, "b", "press a\n", 8, "b", why, sizeof(why));
    CHECK(b && uam_input_script_watch(b, NULL) == UAM_OK, "no console, no expect");
    CHECK(uam_input_script_watch(NULL, cd) == UAM_ERR_INVALID, "not a script");
    CHECK(!uam_input_script_create(w, "b", "press a\n", 8, "b", why, sizeof(why)),
          "a name taken");
    uam_world_free(w);
}

/* A world of two, each machine with its own script and console: the turn runner and the
 * threaded runner give the same events at the same times. */
static void test_script_world(void)
{
    where = "a world of two, turn and threaded runners";
    uint64_t hash[2][2] = { { 0 } }, state[2][2] = { { 0 } };
    unsigned n[2][2] = { { 0 } };
    for (unsigned thr = 0; thr < 2; thr++) {
        uam_world *w = uam_world_new();
        uam_machine *m[2] = { NULL, NULL };
        keyrec *k[2] = { NULL, NULL };
        for (unsigned i = 0; i < 2; i++) {
            char cn[8], in_name[8], why[300] = "";
            snprintf(cn, sizeof(cn), "c%u", i);
            snprintf(in_name, sizeof(in_name), "i%u", i);
            uam_chardev *cd = uam_chardev_null_create(w, cn);
            uam_input *in = uam_input_script_create(w, in_name, every_form, strlen(every_form),
                                                    "t.txt", why, sizeof(why));
            CHECK(cd && in && uam_input_script_watch(in, cd) == UAM_OK, "machine %u's script",
                  i);
            m[i] = spin_machine(w, i ? "b" : "a", in, cd, false, i == 1, 0, &k[i]);
        }
        if (thr) {
            const uam_threaded_runner_config cfg = { .threads = 2 };
            CHECK(uam_world_add_threaded_runner(w, "threads", &cfg) != NULL, "threaded runner");
        }
        CHECK(m[0] && m[1] && uam_world_seal(w) == UAM_OK, "sealed");
        if (!m[0] || !m[1]) {
            uam_world_free(w);
            return;
        }
        uam_world_run(w, uam_machine_world_span(m[0], EVERY_END));
        for (unsigned i = 0; i < 2; i++) {
            hash[thr][i] = k[i]->hash;
            n[thr][i] = k[i]->n_log;
            state[thr][i] = digest_of_machine(m[i]);
        }
        uam_world_free(w);
    }
    for (unsigned i = 0; i < 2; i++)
        CHECK(n[0][i] == EVERY_N && n[1][i] == EVERY_N && hash[0][i] == hash[1][i]
              && state[0][i] == state[1][i], "machine %u: %u events on the turn runner, %u on "
              "threads, the same: %d", i, n[0][i], n[1][i], hash[0][i] == hash[1][i]);
}

/* ---- snapshots ---------------------------------------------------------------------------- */

static void test_script_snapshots(bool jit)
{
    where = jit ? "snapshots mid-script, JIT" : "snapshots mid-script, interpreter";
    /* the whole run */
    uam_world *w = uam_world_new();
    uam_input *in;
    keyrec *k;
    uam_machine *m = script_machine(w, every_form, jit, false, &in, &k);
    if (!m) {
        uam_world_free(w);
        return;
    }
    run_until(m, EVERY_END);
    const uint64_t whole = digest_of_machine(m), whole_hash = k->hash;
    uam_world_free(w);

    static const uint64_t cuts[] = { 1000, 3000, 3050, 3100, 15000, 20000, 20050, 20100 };
    for (size_t c = 0; c < sizeof(cuts) / sizeof(cuts[0]); c++) {
        w = uam_world_new();
        m = script_machine(w, every_form, jit, false, &in, &k);
        if (!m) {
            uam_world_free(w);
            return;
        }
        run_until(m, cuts[c]);
        uam_snapshot *s = NULL;
        CHECK(uam_snapshot_take(m, &s) == UAM_OK, "cut at %llu: taken: %s", ULL(cuts[c]),
              uam_snapshot_error());
        const size_t left = uam_input_script_left(in);
        /* on, then back, then on to the end */
        run_until(m, cuts[c] + 5000);
        CHECK(s && uam_snapshot_restore(m, s) == UAM_OK, "cut at %llu: restored: %s",
              ULL(cuts[c]), uam_snapshot_error());
        CHECK(uam_input_script_left(in) == left, "cut at %llu: the script's place back",
              ULL(cuts[c]));
        run_until(m, EVERY_END);
        CHECK(digest_of_machine(m) == whole && k->hash == whole_hash,
              "cut at %llu, restored in the machine: the whole run's state", ULL(cuts[c]));
        /* into a fresh world, the script held until restored */
        uam_world *w2 = uam_world_new();
        uam_input *in2;
        keyrec *k2;
        uam_machine *m2 = script_machine(w2, every_form, jit, true, &in2, &k2);
        CHECK(m2 && s && uam_snapshot_restore(m2, s) == UAM_OK, "cut at %llu: restored in a "
              "fresh world: %s", ULL(cuts[c]), uam_snapshot_error());
        if (m2) {
            uam_input_hold(in2, false);
            run_until(m2, EVERY_END);
            CHECK(digest_of_machine(m2) == whole && k2->hash == whole_hash,
                  "cut at %llu, restored in a fresh world: the whole run's state",
                  ULL(cuts[c]));
        }
        uam_world_free(w2);
        /* into a world whose script differs: refused when the snapshot holds a place */
        w2 = uam_world_new();
        m2 = script_machine(w2, "expect ready>\\x20\npress q\n", jit, true, &in2, &k2);
        if (m2 && s) {
            /* a script that began holds its place from its first step */
            const uam_status st = uam_snapshot_restore(m2, s);
            CHECK(st != UAM_OK && strstr(uam_snapshot_error(), "another script"),
                  "cut at %llu: another script refused: %s", ULL(cuts[c]),
                  uam_snapshot_error());
        }
        uam_world_free(w2);
        uam_snapshot_free(s);
        uam_world_free(w);
    }

    /* A snapshot without the script's record (taken while it is held, before it began)
     * restored mid-script: the script stays where it is, its wait armed again. */
    where = jit ? "a snapshot without the record, JIT" : "a snapshot without the record";
    w = uam_world_new();
    m = script_machine(w, "wait 5000\npress a\nwait 100\npress b\n", jit, true, &in, &k);
    if (!m) {
        uam_world_free(w);
        return;
    }
    uam_snapshot *s0 = NULL;
    CHECK(uam_snapshot_take(m, &s0) == UAM_OK, "taken while held");
    uam_input_hold(in, false);
    run_until(m, 4000);
    CHECK(s0 && uam_snapshot_restore(m, s0) == UAM_OK, "restored: %s", uam_snapshot_error());
    CHECK(uam_input_script_left(in) == 4, "the script where it was (%zu left)",
          uam_input_script_left(in));
    run_until(m, 4999);
    CHECK(k->n_log == 0, "nothing before its wait's end");
    run_until(m, 6000);
    CHECK(k->n_log == 4 && k->log[0].time == 5000 && k->log[2].time == 5100,
          "its wait armed again: %u events, at %llu and %llu", k->n_log,
          ULL(k->n_log ? k->log[0].time : 0), ULL(k->n_log > 2 ? k->log[2].time : 0));
    uam_snapshot_free(s0);
    uam_world_free(w);
}

/* ---- the 8042 ------------------------------------------------------------------------------ */

typedef struct out_buf {
    char   text[4096];
    size_t len;
} out_buf;

static void out_tap(void *ctx, const uint8_t *buf, size_t len)
{
    out_buf *o = ctx;
    for (size_t i = 0; i < len && o->len + 1 < sizeof(o->text); i++)
        o->text[o->len++] = (char)buf[i];
    o->text[o->len] = 0;
}

static const char kbd_script[] =
    "expect kbd: ready\n"
    "wait 1ms\n"
    "press a\n"
    "type Hi\n"
    "wait 100\n"
    "press enter\n"
    "expect prompt>\\x20\n"
    "button 0 down\n"
    "move 10 -3\n"
    "button 0 up\n"
    "wheel 5\n"
    "device 1\n"
    "press x\n"
    "device 0\n"
    "press escape\n";

static const char kbd_want[] =
    "kbd: ready\r\na:fa\r\n"
    "k:1e\r\nk:9e\r\nk:2a\r\nk:23\r\nk:a3\r\nk:aa\r\nk:17\r\nk:97\r\nk:1c\r\n"
    "kbd: prompt> k:9c\r\n"
    "a:09\r\na:00\r\na:00\r\na:09\r\na:0a\r\na:00\r\na:09\r\na:00\r\na:03\r\na:08\r\na:00\r\n"
    "a:00\r\nk:01\r\nkbd: 24 bytes\r\n";

static void test_i8042(const char *image)
{
    uint64_t state[2] = { 0 };
    for (unsigned jit = 0; jit < 2; jit++) {
        where = jit ? "the 8042, JIT" : "the 8042, interpreter";
        uam_world *w = uam_world_new();
        uam_chardev *cd = uam_chardev_null_create(w, "console");
        out_buf *o = calloc(1, sizeof(*o));
        CHECK(cd && o && uam_chardev_add_tap(cd, out_tap, o) >= 0, "the console");
        char why[300] = "";
        uam_input *in = uam_input_script_create(w, "input", kbd_script, strlen(kbd_script),
                                                "kbd.txt", why, sizeof(why));
        CHECK(in && uam_input_script_watch(in, cd) == UAM_OK, "the script: %s", why);
        uam_input_hold(in, true);
        uam_board_option opt = { "kbd", "1" };
        uam_board_config cfg = { .console = cd, .options = &opt, .n_options = 1 };
        const uam_board *b = uam_board_find("rv32-test");
        CHECK(b && b->build(w, &cfg) == UAM_OK && uam_world_seal(w) == UAM_OK, "built");
        uam_machine *m = uam_world_machine(w, 0);
        uam_hart *h = m ? uam_machine_default_hart(m) : NULL;
        uam_image_info info = { 0 };
        CHECK(h && uam_load_image(uam_hart_space(h), h, image, uam_machine_reset_pc(m), &info)
              == UAM_OK, "the image %s", image);
        if (!h || !in) {
            uam_world_free(w);
            free(o);
            return;
        }
        uam_machine_reset(m, info.entry);
        if (jit)
            CHECK(uam_machine_set_jit(m, true), "the JIT");
        CHECK(uam_backend_taker(&in->backend) == uam_machine_find(m, "i8042"),
              "the 8042 took /input");
        uam_input_hold(in, false);
        const uam_stop_reason why_stop = uam_machine_run(m, 5000000);
        CHECK(why_stop == UAM_STOP_REQUEST && uam_machine_stop_status(m) == 0,
              "the guest finished: %s", uam_stop_reason_str(why_stop));
        CHECK(!strcmp(o->text, kbd_want), "the guest read:\n%s\nwant:\n%s", o->text, kbd_want);
        state[jit] = digest_of_machine(m);
        uam_world_free(w);
        free(o);
    }
    where = "the 8042";
    CHECK(state[0] == state[1], "interpreter and JIT: the same state");
}

/* ---- recording ------------------------------------------------------------------------------ */

static uint64_t host_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static uint64_t rng_next(uint64_t *s)
{
    *s ^= *s << 13;
    *s ^= *s >> 7;
    *s ^= *s << 17;
    return *s;
}

/* The test live source: at a poll the host clock and a host-seeded generator pick whether
 * it gives, and what: a few events of every kind, or, the second time it gives, a burst
 * larger than the queue. */
typedef struct live_in {
    uam_input in;
    uint64_t  rng;
    unsigned  polls, given;
} live_in;

static int live_fd(uam_input *in) { (void)in; return -1; }

static void live_poll(uam_input *in)
{
    live_in *l = UAM_CONTAINER_OF(in, live_in, in);
    l->polls++;
    if (((host_ns() >> 6) ^ rng_next(&l->rng)) % 3 != 0 && l->polls % 2 != 0)
        return;
    static _Thread_local uam_input_event ev[UAM_INPUT_QUEUE + 40];
    const size_t n = ++l->given == 2 ? UAM_INPUT_QUEUE + 40 : 1 + rng_next(&l->rng) % 6;
    for (size_t i = 0; i < n; i++) {
        const uint64_t r = rng_next(&l->rng);
        ev[i] = (uam_input_event){ .device = (uint8_t)(r & 1), .kind = (uint8_t)(1 + (r >> 1) % 4),
                                   .code = (uint16_t)(r >> 8), .value = (int32_t)(r >> 32) };
    }
    uam_input_push(in, ev, n);
}

static const uam_input_ops live_ops = {
    .backend = { .brick = { .kind = UAM_KIND_BACKEND, .type = "input-test-live",
                            .flags = UAM_BRICK_NONDETERMINISTIC } },
    .fd = live_fd, .poll = live_poll,
};

typedef struct rig {
    uam_world    *w;
    unsigned      nm;
    uam_machine  *m[2];
    keyrec       *k[2];
    live_in      *src[2];
    uam_host     *host;
    uam_recorder *rec;
    uam_replayer *rep;
} rig;

enum { PLACE_NONE, PLACE_RECORDER, PLACE_REPLAYER };

static bool rig_make(rig *g, unsigned nm, int place, const char *log, bool threads, bool jit)
{
    memset(g, 0, sizeof(*g));
    g->w = uam_world_new();
    g->nm = nm;
    for (unsigned i = 0; i < nm; i++) {
        char name[8];
        snprintf(name, sizeof(name), "keys%u", i);
        g->src[i] = uam_input_new(g->w, name, sizeof(live_in), &live_ops);
        CHECK(g->src[i], "the source");
        g->src[i]->rng = host_ns() ^ ((uint64_t)getpid() << 32) ^ (i + 1) * 0x9E37u;
        g->src[i]->rng += !g->src[i]->rng;
        g->m[i] = spin_machine(g->w, nm == 1 ? "main" : i ? "b" : "a", &g->src[i]->in, NULL,
                               true, jit && i == 0, 1000000, &g->k[i]);
        CHECK(g->m[i], "machine %u", i);
    }
    if (threads) {
        const uam_threaded_runner_config cfg = { .threads = 2 };
        CHECK(uam_world_add_threaded_runner(g->w, "threads", &cfg) != NULL, "threaded runner");
    }
    if (place == PLACE_RECORDER)
        CHECK((g->rec = uam_world_add_recorder(g->w, "rec", log)) != NULL, "the recorder");
    if (place == PLACE_REPLAYER)
        CHECK((g->rep = uam_world_add_replayer(g->w, "rep", log)) != NULL, "the replayer");
    if (uam_world_seal(g->w) != UAM_OK) {
        CHECK(false, "sealed: %s", uam_world_fit_error(g->w) ? uam_world_fit_error(g->w) : "");
        uam_world_free(g->w);
        g->w = NULL;
        return false;
    }
    if (!threads) {
        g->host = uam_host_create();
        for (unsigned i = 0; i < nm; i++)
            CHECK(uam_host_add_input(g->host, &g->src[i]->in) == UAM_OK, "on the host loop");
        CHECK(uam_host_attach(g->host, g->w) == UAM_OK, "the host loop attached");
    }
    return true;
}

static void rig_free(rig *g)
{
    if (g->host)
        uam_host_destroy(g->host);
    uam_world_free(g->w);
    memset(g, 0, sizeof(*g));
}

static uint64_t world_digest(uam_world *w)
{
    uam_world_snapshot *ws = NULL;
    CHECK(uam_world_snapshot_take(w, &ws) == UAM_OK, "a snapshot: %s", uam_snapshot_error());
    const uint64_t d = ws ? uam_world_snapshot_digest(ws) : 0;
    if (ws) {
        uam_world_snapshot_forget(w, ws);
        uam_world_snapshot_free(ws);
    }
    return d;
}

#define NPAUSE 4
static const uint64_t pause_at[NPAUSE] = { 30000, 90000, 160000, 240000 };

static void run_pauses(rig *g, uint64_t *d)
{
    for (unsigned i = 0; i < NPAUSE; i++) {
        if (g->nm == 1)
            run_until(g->m[0], pause_at[i]);
        else
            CHECK(!uam_world_run(g->w, uam_machine_world_span(g->m[0], pause_at[i])),
                  "pause %u: the world's run ended before its bound", i);
        d[i] = world_digest(g->w);
    }
}

static char logdir[64];

static void test_record_live(unsigned nm)
{
    char wbuf[80];
    snprintf(wbuf, sizeof(wbuf), "a live source recorded, %s", nm == 1 ? "one machine"
                                                                         : "a world of two");
    where = wbuf;
    char log[128];
    snprintf(log, sizeof(log), "%s/live%u.log", logdir, nm);
    uint64_t rd[NPAUSE] = { 0 };
    rig g;
    if (!rig_make(&g, nm, PLACE_RECORDER, log, false, true))
        return;
    CHECK(uam_recorder_watch_all(g.rec) == nm, "the live sources watched");
    CHECK(uam_recorder_begin(g.rec, UAM_RECORD_POWER_ON) == UAM_OK, "begin");
    run_pauses(&g, rd);
    const uint64_t entries = uam_recorder_entries(g.rec);
    CHECK(uam_recorder_end(g.rec) == UAM_OK, "end");
    unsigned given = 0;
    uint64_t taken = 0;
    for (unsigned i = 0; i < nm; i++) {
        given += g.src[i]->given;
        taken += g.k[i]->count;
    }
    CHECK(given >= 2 * nm && entries > 2 && taken > UAM_INPUT_QUEUE, "the sources gave (%u "
          "times, %llu entries, %llu events taken)", given, ULL(entries), ULL(taken));
    rig_free(&g);

    for (unsigned thr = 0; thr < (nm > 1 ? 2u : 1u); thr++) {
        snprintf(wbuf, sizeof(wbuf), "a live source replayed, %s%s",
                 nm == 1 ? "one machine" : "a world of two", thr ? ", threads" : "");
        uint64_t pd[NPAUSE] = { 0 };
        if (!rig_make(&g, nm, PLACE_REPLAYER, log, thr, false) || !g.rep)
            return;
        char why[300];
        CHECK(uam_replayer_begin(g.rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK,
              "begin: %s", why);
        run_pauses(&g, pd);
        uam_replay_result res;
        uam_replayer_result(g.rep, &res);
        CHECK(res.agree && res.entered == entries, "agrees: %s (%llu of %llu)", res.why,
              ULL(res.entered), ULL(entries));
        for (unsigned i = 0; i < NPAUSE; i++)
            CHECK(pd[i] == rd[i], "pause %u: %016llx, recorded %016llx", i, ULL(pd[i]),
                  ULL(rd[i]));
        rig_free(&g);
    }
}

static bool read_all(const char *path, uint8_t **data, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    *data = malloc(n > 0 ? (size_t)n : 1);
    *len = *data ? fread(*data, 1, n > 0 ? (size_t)n : 0, f) : 0;
    fclose(f);
    return *data != NULL;
}

/* A recorder names the scripted input file; a replay with another script is refused; one
 * with the same replays to the same state. */
static void test_record_script(void)
{
    where = "a scripted input file under a recorder";
    char log[128];
    snprintf(log, sizeof(log), "%s/script.log", logdir);
    uam_world *w = uam_world_new();
    uam_input *in;
    keyrec *k;
    uam_recorder *rec = uam_world_add_recorder(w, "rec", log);
    uam_machine *m = script_machine(w, every_form, false, true, &in, &k);
    if (!m || !rec) {
        uam_world_free(w);
        return;
    }
    CHECK(uam_recorder_watch(rec, &in->backend) == UAM_ERR_INVALID, "not watched: scripted");
    CHECK(uam_recorder_watch_all(rec) == 1, "the console alone watched");
    CHECK(uam_recorder_script_spec(rec, &in->backend, "keys-spec.txt") == UAM_OK, "the spec");
    CHECK(uam_recorder_begin(rec, UAM_RECORD_POWER_ON) == UAM_OK, "begin");
    uam_input_hold(in, false);
    run_until(m, EVERY_END);
    const uint64_t state = digest_of_machine(m);
    const uint64_t digest = ((const uam_backend_ops *)(const void *)in->backend.brick.type)
                                ->digest(&in->backend);
    CHECK(uam_recorder_entries(rec) == 0 && uam_recorder_end(rec) == UAM_OK, "no entries");
    uam_world_free(w);
    uint8_t *data = NULL;
    size_t len = 0;
    CHECK(read_all(log, &data, &len), "the log read");
    bool named = false;
    for (size_t i = 0; data && i + 15 + 8 <= len && !named; i++)
        if (!memcmp(data + i, "\x05\x00input\x0d\x00keys-spec.txt", 22)) {
            uint64_t d = 0;
            for (unsigned b = 0; b < 8; b++)
                d |= (uint64_t)data[i + 22 + b] << (8 * b);
            named = d == digest;
        }
    CHECK(named, "the log names /input, its spec and digest");
    free(data);

    /* The same script replays; another is refused, naming the stream. */
    for (unsigned other = 0; other < 2; other++) {
        w = uam_world_new();
        uam_replayer *rep = uam_world_add_replayer(w, "rep", log);
        m = script_machine(w, other ? "press a\n" : every_form, false, true, &in, &k);
        if (!m || !rep) {
            uam_world_free(w);
            return;
        }
        char why[300] = "";
        const uam_status st = uam_replayer_begin(rep, UAM_RECORD_POWER_ON, why, sizeof(why));
        if (other) {
            CHECK(st != UAM_OK && strstr(why, "the scripted stream /input differs from the "
                                              "log's (keys-spec.txt)"), "refused: %s", why);
        } else {
            CHECK(st == UAM_OK, "begin: %s", why);
            uam_input_hold(in, false);
            run_until(m, EVERY_END);
            uam_replay_result res;
            uam_replayer_result(rep, &res);
            CHECK(res.agree && digest_of_machine(m) == state, "replayed: %s", res.why);
        }
        uam_world_free(w);
    }
}

/* What a stream takes: whole events of a kind; observers told; the class's answers. */
static void test_stream(void)
{
    where = "the stream";
    uam_world *w = uam_world_new();
    uam_input *in;
    keyrec *k;
    uam_machine *m = script_machine(w, "press a\n", false, true, &in, &k);
    if (!m) {
        uam_world_free(w);
        return;
    }
    CHECK(uam_brick_input(uam_world_find(w, "/input")) == in, "found as /input");
    CHECK(!uam_brick_input(uam_world_find(w, "/console")), "a chardev is not one");
    CHECK(!uam_backend_live(&in->backend), "a script is not live");
    CHECK(uam_world_require(w, UAM_NEED_DETERMINISTIC, "test") == UAM_OK, "deterministic");
    uint8_t buf[3 * UAM_INPUT_EVENT_SIZE];
    const uam_input_event ev[3] = { { 0, UAM_INPUT_KEY, UAM_KEY_C, 1 },
                                    { 0, UAM_INPUT_KEY, UAM_KEY_C, 0 },
                                    { 0, UAM_INPUT_KEY, UAM_KEY_D, 1 } };
    uam_input_encode(ev, 3, buf);
    buf[2 * UAM_INPUT_EVENT_SIZE + 1] = 9;   /* no kind */
    CHECK(uam_stream_input(&in->backend, 0, buf, sizeof(buf)) == 2 * UAM_INPUT_EVENT_SIZE,
          "two whole events taken, not the third");
    CHECK(uam_stream_input(&in->backend, 0, buf, 11) == UAM_INPUT_EVENT_SIZE, "part of one");
    CHECK(in->q_len == 3 && k->n_log == 0, "queued while held (%u)", in->q_len);
    CHECK(uam_input_room(in) == UAM_INPUT_QUEUE - 3, "room");
    uam_input_hold(in, false);
    CHECK(in->q_len == 0 && k->n_log == 5, "delivered, the script's two after (%u)", k->n_log);
    uam_world_free(w);

    /* A live source taken is refused by UAM_NEED_DETERMINISTIC, held it is not live. */
    rig g;
    if (!rig_make(&g, 1, PLACE_NONE, NULL, false, false))
        return;
    CHECK(uam_backend_live(&g.src[0]->in.backend), "live");
    CHECK(uam_world_require(g.w, UAM_NEED_DETERMINISTIC, "test") != UAM_OK, "refused");
    uam_input_hold(&g.src[0]->in, true);
    CHECK(!uam_backend_live(&g.src[0]->in.backend), "held: not live");
    rig_free(&g);
}

/* ---- events from tools (REDESIGN 26.6) ----------------------------------------------------- */

static void parse_no(const char *line, size_t max, const char *want)
{
    uam_input_event ev[8];
    size_t n = 7;
    uint8_t dev = 3;
    char why[300] = "";
    CHECK(uam_input_parse(line, &dev, ev, max, &n, why, sizeof(why)) == UAM_ERR_INVALID && !n
          && dev == 3 && strstr(why, want), "'%s': \"%s\", want \"%s\"", line, why, want);
}

static void test_parse(void)
{
    where = "event lines";
    /* every event line of every_form, one after the other: the script's events */
    char text[sizeof(every_form)];
    memcpy(text, every_form, sizeof(text));
    uint8_t dev = 0;
    unsigned at = 0;
    for (char *p = text, *nl; (nl = strchr(p, '\n')); p = nl + 1) {
        *nl = 0;
        if (nl > p && nl[-1] == '\r')
            nl[-1] = 0;
        uam_input_event ev[32];
        size_t n;
        char why[300];
        const uam_status st = uam_input_parse(p, &dev, ev, 32, &n, why, sizeof(why));
        if (!*p || *p == '#' || !strncmp(p, "wait", 4) || !strncmp(p, "at ", 3)
            || !strncmp(p, "expect", 6)) {
            CHECK(st == UAM_ERR_INVALID && strstr(why, "expected down"), "'%s': %s", p, why);
            continue;
        }
        CHECK(st == UAM_OK, "'%s': %s", p, why);
        for (size_t i = 0; i < n && at < EVERY_N; i++, at++)
            CHECK(!memcmp(&ev[i], &every_want[at].ev, sizeof(ev[i])), "'%s': event %zu", p, i);
    }
    CHECK(at == EVERY_N && dev == 2, "%u events, device %u", at, dev);
    parse_no("press nokey", 8, "nokey");
    parse_no("press", 8, "no key named");
    parse_no("down", 8, "no key named");
    parse_no("button 0", 8, "button");
    parse_no("button 0 held", 8, "button");
    parse_no("move 3", 8, "move");
    parse_no("move 3 4 5", 8, "move");
    parse_no("axis 70000 1", 8, "axis");
    parse_no("device 256", 8, "device");
    parse_no("wheel 1x", 8, "wheel");
    parse_no("press a b c", 4, "more than 4");
    parse_no("", 8, "expected down");
    uam_input_event one[2];
    size_t n;
    CHECK(uam_input_parse("press a", NULL, one, 2, &n, NULL, 0) == UAM_OK && n == 2
          && one[0].device == 0, "no device, no reason asked for");
}

/* What a tool enters at given ticks into machine m: one event, two entries of one tick, more
 * than the queue holds. */
static void tool_session(uam_input *in, uam_machine *m, keyrec *k)
{
    static uam_input_event many[UAM_INPUT_QUEUE + 60];
    for (unsigned i = 0; i < UAM_INPUT_QUEUE + 60; i++)
        many[i] = (uam_input_event){ 1, UAM_INPUT_AXIS, (uint16_t)i, (int32_t)i };
    const uam_input_event a = { 0, UAM_INPUT_KEY, UAM_KEY_A, 1 };
    uint64_t t = 0;
    run_until(m, 1000);
    CHECK(uam_input_enter(in, &a, 1, &t) == UAM_OK && t == 1001, "one: at %llu", ULL(t));
    CHECK(uam_input_asked(in, &t) == 1 && t == 1001 && !k->n_log, "asked for, not in");
    run_until(m, 1001);
    CHECK(!k->n_log, "nothing at the tick it was entered in");
    run_until(m, 2000);
    CHECK(k->n_log == 1 && k->log[0].time == 1001 && !uam_input_asked(in, NULL), "in at %llu",
          ULL(k->log[0].time));
    CHECK(uam_input_enter(in, &a, 1, NULL) == UAM_OK && uam_input_enter(in, many, 2, &t) == UAM_OK
          && t == 2001, "two in one tick: at %llu", ULL(t));
    run_until(m, 3000);
    CHECK(k->n_log == 4 && k->log[1].time == 2001 && k->log[3].time == 2001
          && k->log[1].ev.kind == UAM_INPUT_KEY && k->log[3].ev.code == 1, "both, in order");
    CHECK(uam_input_enter(in, many, UAM_INPUT_QUEUE + 60, &t) == UAM_OK && t == 3001, "a burst");
    CHECK(uam_input_enter(in, &a, 1, &t) == UAM_OK && t == UINT64_MAX, "behind it: not known yet");
    run_until(m, 3010);
    CHECK(uam_input_asked(in, NULL) == (k->limited ? 61 - (k->count - 4) : 0),
          "the queue full, the rest waiting: %zu", uam_input_asked(in, NULL));
    run_until(m, 20000);
    CHECK(k->count == UAM_INPUT_QUEUE + 65 && !uam_input_asked(in, NULL), "all of it: %llu",
          ULL(k->count));
}

/* The session without a recorder and with one: the same events at the same ticks, the same
 * state; the log replayed gives it again. */
static void test_tool_session(bool limited, bool jit)
{
    char wbuf[80], log[128];
    snprintf(wbuf, sizeof(wbuf), "a tool's session, %s, %s", limited ? "a slow device" : "a fast one",
             jit ? "JIT" : "interpreter");
    where = wbuf;
    snprintf(log, sizeof(log), "%s/tool.log", logdir);
    uint64_t hash[3] = { 0 }, state[3] = { 0 }, insns[3] = { 0 }, entries = 0;
    for (unsigned run = 0; run < 3; run++) {
        uam_world *w = uam_world_new();
        uam_input *in = uam_input_tool_open(w, "input");
        keyrec *k = NULL;
        uam_machine *m = spin_machine(w, "main", in, NULL, limited, jit, 0, &k);
        uam_recorder *rec = run == 1 ? uam_world_add_recorder(w, "rec", log) : NULL;
        uam_replayer *rep = run == 2 ? uam_world_add_replayer(w, "rep", log) : NULL;
        char why[300] = "";
        CHECK(in && m && uam_world_seal(w) == UAM_OK, "sealed");
        CHECK(!uam_backend_live(&in->backend), "not live");
        CHECK(!rec || (uam_recorder_watch_all(rec) == 1
                       && uam_recorder_begin(rec, UAM_RECORD_POWER_ON) == UAM_OK), "recording");
        CHECK(run < 2 || (rep && uam_replayer_begin(rep, UAM_RECORD_POWER_ON, why, sizeof(why))
                                 == UAM_OK), "replaying: %s", why);
        if (run < 2) {
            tool_session(in, m, k);
        } else {
            run_until(m, 100);
            CHECK(uam_input_refuses(in, why, sizeof(why)) && strstr(why, "follows its log"),
                  "refused while it follows its log: %s", why);
            CHECK(uam_input_enter(in, &every_want[0].ev, 1, NULL) == UAM_ERR_ILLEGAL, "so is one");
            run_until(m, 20000);
        }
        if (rec) {
            entries = uam_recorder_entries(rec);
            CHECK(uam_recorder_end(rec) == UAM_OK, "end");
        }
        if (rep) {
            uam_replay_result res;
            uam_replayer_result(rep, &res);
            CHECK(res.agree && res.entered == entries, "agrees: %s", res.why);
        }
        hash[run] = k->hash;
        state[run] = digest_of_machine(m);
        insns[run] = uam_hart_icount(uam_machine_hart(m, 0));
        uam_world_free(w);
    }
    /* (a snapshot under a recorder holds the log's place, so the states are the logs' only) */
    CHECK(hash[0] == hash[1] && insns[0] == insns[1], "a recorder changes nothing");
    CHECK(hash[1] == hash[2] && state[1] == state[2] && insns[1] == insns[2],
          "the replay is the run");
}

/* A stream placed and not entered into: the run of the machine without one, in a snapshot no
 * more than any stream is. */
static void test_tool_unused(void)
{
    where = "a tool's stream unused";
    uint64_t d[2] = { 0 };
    for (unsigned with = 0; with < 2; with++) {
        uam_world *w = uam_world_new();
        uam_input *in = with ? uam_input_tool_open(w, "input") : NULL;
        keyrec *k;
        uam_machine *m = spin_machine(w, "main", in, NULL, true, true, 0, &k);
        CHECK(m && uam_world_seal(w) == UAM_OK, "sealed");
        CHECK(uam_world_require(w, UAM_NEED_DETERMINISTIC, "test") == UAM_OK, "deterministic");
        run_until(m, 50000);
        d[with] = digest_of_machine(m);
        uam_world_free(w);
    }
    CHECK(d[0] == d[1], "the same digest");
}

/* The entry comes in after everything else of its tick, what was armed after it was entered
 * among it. */
typedef struct look {
    keyrec  *k;
    uint64_t seen, at;
} look;

static void look_fire(void *ctx)
{
    look *l = ctx;
    l->seen = l->k->count;
    l->at = uam_clock_now(keyrec_clock(l->k));
}

static void test_tool_order(void)
{
    where = "a tool's entry within its tick";
    uam_world *w = uam_world_new();
    uam_input *in = uam_input_tool_open(w, "input");
    look l = { .seen = 9 };
    uam_machine *m = spin_machine(w, "main", in, NULL, false, false, 0, &l.k);
    CHECK(m && uam_world_seal(w) == UAM_OK, "sealed");
    run_until(m, 1000);
    uint64_t t = 0;
    CHECK(uam_input_enter(in, &every_want[0].ev, 1, &t) == UAM_OK && t == 1001, "entered");
    uam_timer other;
    uam_timer_init(&other, look_fire, &l);
    uam_clock_arm(uam_machine_clock(m), &other, t);
    run_until(m, 1010);
    CHECK(l.at == 1001 && !l.seen && l.k->count == 1 && l.k->log[0].time == 1001,
          "a timer of the tick comes first (%llu seen at %llu)", ULL(l.seen), ULL(l.at));
    uam_world_free(w);
}

/* A poll, which the host times, does nothing to the stream: a frontend that has room and does
 * not say so is handed nothing by one. */
static void test_tool_polled(void)
{
    where = "a tool's stream polled";
    const uam_input_event a[2] = { { 0, UAM_INPUT_KEY, UAM_KEY_A, 1 },
                                   { 0, UAM_INPUT_KEY, UAM_KEY_A, 0 } };
    uam_world *w = uam_world_new();
    uam_input *in = uam_input_tool_open(w, "input");
    keyrec *k;
    uam_machine *m = spin_machine(w, "main", in, NULL, true, false, 0, &k);
    CHECK(m && uam_world_seal(w) == UAM_OK, "sealed");
    k->budget = 1;
    CHECK(uam_input_enter(in, a, 2, NULL) == UAM_OK, "entered");
    run_until(m, 10);
    CHECK(k->count == 1 && !uam_input_asked(in, NULL), "one taken, one queued");
    k->budget = 4;
    uam_input_poll(in);
    CHECK(k->count == 1, "a poll hands nothing over");
    uam_input_accept_input(in);
    CHECK(k->count == 2, "its room said, it is");
    uam_world_free(w);
}

/* What waits is in no snapshot, and a restore drops it. */
static void test_tool_snapshots(void)
{
    where = "a tool's entry and snapshots";
    const uam_input_event a = { 0, UAM_INPUT_KEY, UAM_KEY_A, 1 };
    uam_world *w = uam_world_new();
    uam_input *in = uam_input_tool_open(w, "input");
    keyrec *k;
    uam_machine *m = spin_machine(w, "main", in, NULL, false, false, 0, &k);
    CHECK(m && uam_world_seal(w) == UAM_OK, "sealed");
    run_until(m, 1000);
    uam_snapshot *s = NULL;
    CHECK(uam_snapshot_take(m, &s) == UAM_OK, "taken");
    const uint64_t d = digest_of_machine(m);
    CHECK(uam_input_enter(in, &a, 1, NULL) == UAM_OK && digest_of_machine(m) == d,
          "in no snapshot");
    CHECK(uam_snapshot_restore(m, s) == UAM_OK && !uam_input_asked(in, NULL), "dropped");
    run_until(m, 2000);
    CHECK(!k->count, "and it does not come");
    CHECK(uam_input_enter(in, &a, 1, NULL) == UAM_OK, "one after");
    run_until(m, 3000);
    CHECK(k->count == 1 && k->log[0].time == 2001, "comes in");
    uam_snapshot_free(s);
    uam_world_free(w);
}

static void enter_no(uam_input *in, uam_status want, const char *text)
{
    char why[320] = "";
    CHECK(uam_input_refuses(in, why, sizeof(why)) && strstr(why, text), "\"%s\", want \"%s\"", why,
          text);
    CHECK(uam_input_enter(in, &every_want[0].ev, 1, NULL) == want && !uam_input_asked(in, NULL),
          "nothing entered");
}

static void test_tool_refusals(void)
{
    where = "a tool's entry refused";
    const uam_input_event a = { 0, UAM_INPUT_KEY, UAM_KEY_A, 1 }, none = { 0, 0, 0, 0 };
    char log[128], why[300] = "";
    snprintf(log, sizeof(log), "%s/no.log", logdir);
    uam_world *w = uam_world_new();
    uam_input *in = uam_input_tool_open(w, "input"), *idle = uam_input_tool_open(w, "idle");
    keyrec *k;
    uam_machine *m = spin_machine(w, "main", in, NULL, false, false, 0, &k);
    enter_no(in, UAM_ERR_INVALID, "before the world is sealed");
    uam_recorder *rec = uam_world_add_recorder(w, "rec", log);
    CHECK(m && uam_world_seal(w) == UAM_OK, "sealed");
    enter_no(idle, UAM_ERR_INVALID, "no device");
    CHECK(uam_input_enter(in, &a, 0, NULL) == UAM_ERR_INVALID
          && uam_input_enter(NULL, &a, 1, NULL) == UAM_ERR_INVALID
          && uam_input_enter(in, NULL, 1, NULL) == UAM_ERR_INVALID
          && uam_input_enter(in, (uam_input_event[]){ a, none }, 2, NULL) == UAM_ERR_INVALID
          && !uam_input_asked(in, NULL), "no events, no stream, one of no kind");
    /* one waiting as a recorder that does not take the stream begins */
    CHECK(uam_input_enter(in, &a, 1, NULL) == UAM_OK, "entered");
    CHECK(uam_recorder_begin(rec, UAM_RECORD_POWER_ON) == UAM_ERR_INVALID, "begin refused");
    run_until(m, 10);
    CHECK(k->count == 1 && uam_recorder_begin(rec, UAM_RECORD_POWER_ON) == UAM_OK, "once it is in");
    enter_no(in, UAM_ERR_ILLEGAL, "does not watch the stream");
    CHECK(uam_recorder_end(rec) == UAM_OK, "end");
    CHECK(uam_input_enter(in, &a, 1, NULL) == UAM_OK, "taken after the end");
    uam_world_free(w);

    where = "a tool's entry on a scripted stream";
    for (unsigned recorded = 0; recorded < 2; recorded++) {
        w = uam_world_new();
        rec = recorded ? uam_world_add_recorder(w, "rec", log) : NULL;
        m = script_machine(w, "wait 500\npress b\nwait 5000\npress c\n", false, false, &in, &k);
        if (!m) {
            uam_world_free(w);
            return;
        }
        if (rec) {
            CHECK(uam_recorder_script_spec(rec, &in->backend, "t.txt") == UAM_OK, "spec");
            CHECK(uam_recorder_begin(rec, UAM_RECORD_POWER_ON) == UAM_OK, "begin");
            enter_no(in, UAM_ERR_ILLEGAL, "a script feeds it, which the log names and does not "
                     "record; record with --input tool");
        } else {
            run_until(m, 1000);
            CHECK(uam_input_enter(in, &a, 1, NULL) == UAM_OK, "beside the script");
            run_until(m, 10000);
            CHECK(k->n_log == 5 && k->log[2].time == 1001 && k->log[2].ev.code == UAM_KEY_A
                  && k->log[3].time == 5500, "between its events: %u", k->n_log);
        }
        uam_world_free(w);
    }

    where = "a tool's entry on threads";
    w = uam_world_new();
    uam_input *two[2];
    keyrec *k2[2];
    for (unsigned i = 0; i < 2; i++) {
        two[i] = uam_input_tool_open(w, i ? "i1" : "i0");
        CHECK(spin_machine(w, i ? "b" : "a", two[i], NULL, false, false, 0, &k2[i]), "machine");
    }
    CHECK(uam_world_add_threaded_runner(w, "threads", &(uam_threaded_runner_config){ .threads = 2 }),
          "the runner");
    CHECK(uam_world_seal(w) == UAM_OK, "sealed");
    enter_no(two[1], UAM_ERR_ILLEGAL, "input from a tool on threads is refused, as live input is "
             "(the turn runner takes it)");
    uam_world_free(w);

    /* Asked for before a recording begins: its first entry, at its tick. Before a replay: refused. */
    where = "a tool's entry before a log begins";
    uint64_t d = 0;
    for (unsigned rp = 0; rp < 3; rp++) {
        w = uam_world_new();
        in = uam_input_tool_open(w, "input");
        m = spin_machine(w, "main", in, NULL, false, false, 0, &k);
        rec = rp ? NULL : uam_world_add_recorder(w, "rec", log);
        uam_replayer *rep = rp ? uam_world_add_replayer(w, "rep", log) : NULL;
        CHECK(m && uam_world_seal(w) == UAM_OK, "sealed");
        if (rp != 1)
            CHECK(uam_input_enter(in, &a, 1, NULL) == UAM_OK, "entered");
        if (rec) {
            uint64_t t = 0;
            CHECK(uam_recorder_watch_all(rec) == 1
                  && uam_recorder_begin(rec, UAM_RECORD_POWER_ON) == UAM_OK, "begin");
            CHECK(uam_input_asked(in, &t) == 1 && t == 1, "still to come, at %llu", ULL(t));
            run_until(m, 100);
            CHECK(uam_recorder_entries(rec) == 1 && k->count == 1 && k->log[0].time == 1, "in");
            d = digest_of_machine(m);
            CHECK(uam_recorder_end(rec) == UAM_OK, "end");
        } else {
            const uam_status st = uam_replayer_begin(rep, UAM_RECORD_POWER_ON, why, sizeof(why));
            if (rp == 2) {
                CHECK(st == UAM_ERR_INVALID && strstr(why, "before the replay has not come in"),
                      "refused: %s", why);
            } else {
                CHECK(st == UAM_OK, "begin: %s", why);
                run_until(m, 100);
                CHECK(digest_of_machine(m) == d, "the replay is the run");
            }
        }
        uam_world_free(w);
    }
}

/* A replay ends as a tool acts (uam_record_tool_input); the entry then enters. */
static void test_tool_takes_over(void)
{
    where = "a tool takes over a replay";
    char log[128], why[300] = "";
    snprintf(log, sizeof(log), "%s/tool.log", logdir);
    uam_world *w = uam_world_new();
    uam_input *in = uam_input_tool_open(w, "input");
    keyrec *k;
    uam_machine *m = spin_machine(w, "main", in, NULL, false, true, 0, &k);
    uam_replayer *rep = uam_world_add_replayer(w, "rep", log);
    CHECK(m && rep && uam_world_seal(w) == UAM_OK
          && uam_replayer_begin(rep, UAM_RECORD_POWER_ON, why, sizeof(why)) == UAM_OK, "begin %s", why);
    run_until(m, 1500);
    CHECK(k->count == 1, "the log's first");
    uam_record_tool_input(w, "a test", "an entry");
    uint64_t t = 0;
    CHECK(uam_input_enter(in, &every_want[0].ev, 1, &t) == UAM_OK && t == 1501, "taken, at %llu", ULL(t));
    run_until(m, 10000);
    CHECK(k->count == 2, "the tool's, none of the log's after: %llu", ULL(k->count));
    uam_world_free(w);
}

int main(int argc, char **argv)
{
    uam_board_register(&test_board_rv32);
    snprintf(logdir, sizeof(logdir), "%s/uam-input-XXXXXX",
             getenv("TMPDIR") && *getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp");
    if (!mkdtemp(logdir)) {
        fprintf(stderr, "test_input: cannot make %s: %s\n", logdir, strerror(errno));
        return 1;
    }
    test_encoding();
    test_script_forms(false);
    test_script_forms(true);
    test_script_backends();
    test_script_refusals();
    test_script_world();
    test_script_snapshots(false);
    test_script_snapshots(true);
    test_stream();
    test_record_script();
    test_record_live(1);
    test_record_live(2);
    test_parse();
    test_tool_unused();
    test_tool_order();
    test_tool_polled();
    test_tool_snapshots();
    test_tool_refusals();
    test_tool_session(true, false);
    test_tool_session(true, true);
    test_tool_session(false, true);
    test_tool_takes_over();   /* (that session's log) */
    if (argc > 1)
        test_i8042(argv[1]);
    else
        fprintf(stderr, "test_input: no kbdtest image: the 8042 left out\n");
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", logdir);
    if (system(cmd) != 0)
        fprintf(stderr, "test_input: %s left\n", logdir);
    printf("test_input: %d checks, %d failed\n", n_checks, n_failed);
    return n_failed ? 1 : 0;
}
